// SPDX-License-Identifier: GPL-2.0-only
/*
 * In-kernel IEEE 802.3ah OAM engine for EPON / XEPON attached to xpon->oam_chan.
 *
 * Implements standard 802.3ah Discovery/Information FSM, keepalive timer,
 * Dying Gasp notification, and pluggable OUI extension dispatch (CTC).
 */

#include <linux/etherdevice.h>
#include <linux/if_ether.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "internal.h"

static const u8 oam_slow_proto_mac[ETH_ALEN] = { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x02 };

int xpon_oam_send_pdu(struct xpon_oam_ctx *ctx, u16 link_id,
		      u16 flags, u8 code, const u8 *payload, size_t len)
{
	struct xpon_device *xpon = ctx->xpon;
	struct net_device *ndev = xpon_device_netdev(xpon);
	struct oam_link_ctx *lc = NULL;
	u8 src_mac[ETH_ALEN] = {};
	u8 *frame;
	size_t max_pdu = OAM_MAX_PDU_SIZE;
	size_t pos = 0;
	bool critical = !!(flags & (OAM_FLAG_DYING_GASP | OAM_FLAG_LINK_FAULT |
				    OAM_FLAG_CRITICAL_EVENT));
	int ret;

	if (link_id >= 1 && link_id <= OAM_MAX_LINKS) {
		lc = &ctx->links[link_id - 1];
		if (lc->max_pdu_size >= 64 && lc->max_pdu_size <= OAM_MAX_PDU_SIZE)
			max_pdu = lc->max_pdu_size;
		/* IEEE 802.3ah 57.3.2.2.2: rate-limit non-critical OAMPDUs to 10 pps */
		if (!critical) {
			unsigned long now = jiffies;

			if (time_after_eq(now, lc->tx_window_start + HZ)) {
				lc->tx_window_start = now;
				lc->tx_window_count = 0;
			}
			if (lc->tx_window_count >= OAM_MAX_TX_PPS)
				return -EAGAIN;
			lc->tx_window_count++;
		}
	}

	if (18 + len > max_pdu)
		return -EMSGSIZE;

	frame = kzalloc(max_t(size_t, 60, 18 + len), GFP_KERNEL);
	if (!frame)
		return -ENOMEM;

	memcpy(&frame[0], oam_slow_proto_mac, ETH_ALEN);
	if (link_id >= 1 && link_id <= OAM_MAX_LINKS) {
		mutex_lock(&xpon->prov_lock);
		ether_addr_copy(src_mac, xpon->llids[link_id - 1].mac_addr);
		mutex_unlock(&xpon->prov_lock);
	}
	if (is_valid_ether_addr(src_mac))
		ether_addr_copy(&frame[6], src_mac);
	else if (ndev)
		ether_addr_copy(&frame[6], ndev->dev_addr);

	put_unaligned_be16(ETH_P_SLOW, &frame[12]);
	frame[14] = XPON_OAM_SUBTYPE;
	put_unaligned_be16(flags, &frame[15]);
	frame[17] = code;
	pos = 18;

	if (payload && len) {
		memcpy(&frame[pos], payload, len);
		pos += len;
	}
	if (pos < 60)
		pos = 60;

	ret = xpon_ctrl_tx(&xpon->oam_chan, frame, pos, link_id, XPON_CTRL_F_OAM);
	kfree(frame);
	if (!ret && lc) {
		lc->last_tx = jiffies;
		atomic64_inc(&lc->tx_oam);
	}
	return ret;
}

static void oam_build_local_info(struct xpon_oam_ctx *ctx,
				 struct oam_link_ctx *lc)
{
	u8 prev[16];
	u8 *tlv = lc->local_info;

	memcpy(prev, tlv, sizeof(prev));
	tlv[0] = 1;
	tlv[1] = 16;
	tlv[2] = 1;
	put_unaligned_be16(lc->local_rev, &tlv[3]);
	tlv[5] = 0; /* Parser forwarding, mux forwarding. */
	tlv[6] = 0; /* Passive mode per IEEE 802.3ah / CTC ONU requirements. */
	put_unaligned_be16(OAM_MAX_PDU_SIZE, &tlv[7]);
	memset(&tlv[9], ctx->xpon->cfg.ctc_extension ? 0x11 : 0, 3);
	put_unaligned_be32(1, &tlv[12]);
	if (prev[0] == 1 && (memcmp(&prev[5], &tlv[5], 11) != 0)) {
		lc->local_rev++;
		put_unaligned_be16(lc->local_rev, &tlv[3]);
	}
}

static u16 oam_info_flags(struct oam_link_ctx *lc)
{
	u16 flags = lc->local_satisfied ? OAM_FLAG_LOCAL_STABLE :
					OAM_FLAG_LOCAL_EVALUATING;

	/* Mirror both peer Evaluating and Stable bits per IEEE 802.3ah 57.4.2.1. */
	if (lc->remote_valid) {
		if (lc->remote_flags & OAM_FLAG_LOCAL_EVALUATING)
			flags |= OAM_FLAG_REMOTE_EVALUATING;
		if (lc->remote_flags & OAM_FLAG_LOCAL_STABLE)
			flags |= OAM_FLAG_REMOTE_STABLE;
	}
	return flags;
}

static void oam_send_info_tlv(struct xpon_oam_ctx *ctx, u16 link_id,
			      struct oam_link_ctx *lc, u16 flags)
{
	u8 tlv[72] = {};
	size_t len = 16;

	oam_build_local_info(ctx, lc);
	memcpy(tlv, lc->local_info, 16);
	if (lc->remote_valid) {
		memcpy(&tlv[16], lc->remote_info, 16);
		tlv[16] = 2; /* Echo the peer's Local Information as Remote Information. */
		len += 16;
	}
	if (ctx->xpon->cfg.ctc_extension && lc->ctc_info_pending &&
	    lc->ctc_info_len && len + lc->ctc_info_len + 1 <= sizeof(tlv)) {
		memcpy(&tlv[len], lc->ctc_info, lc->ctc_info_len);
		len += lc->ctc_info_len;
		lc->ctc_info_pending = false;
	}
	xpon_oam_send_pdu(ctx, link_id, flags, OAM_CODE_INFORMATION, tlv, len + 1);
}

static void oam_reset_discovery(struct oam_link_ctx *lc)
{
	lc->generation++;
	lc->churn_valid = false;
	lc->ctc_info_len = 0;
	lc->ctc_info_pending = false;
	lc->ctc_version = 0;
	lc->max_pdu_size = OAM_MAX_PDU_SIZE;
	memzero_explicit(lc->churn_key, sizeof(lc->churn_key));
	lc->state = XPON_OAM_DISC_PASSIVE_WAIT;
	lc->loid_authenticated = false;
	lc->remote_valid = false;
	lc->local_satisfied = false;
	lc->remote_flags = 0;
	lc->rx_seen = false;
	lc->last_rx = 0;
	lc->last_tx = 0;
	lc->ext_name = NULL;
	memset(lc->remote_info, 0, sizeof(lc->remote_info));
	memset(lc->remote_oui, 0, sizeof(lc->remote_oui));
	lc->remote_vendor_info = 0;
}

static bool oam_parse_info(struct xpon_oam_ctx *ctx, struct oam_link_ctx *lc,
			   const u8 *payload, size_t len, u16 flags)
{
	const u8 *local = NULL;
	const u8 *ctc = NULL;
	u16 peer_max_pdu;
	size_t pos = 0;

	while (pos < len && payload[pos]) {
		u8 type = payload[pos], size;

		if (len - pos < 2)
			return false;
		size = payload[pos + 1];
		if (size < 2 || size > len - pos)
			return false;
		if (type == 1 || type == 2) {
			if (size != 16 || payload[pos + 2] != 1)
				return false;
			if (type == 1)
				local = &payload[pos];
		} else if (type == 0xfe && size >= 7 &&
			   xpon_oam_ctc_match_oui(&payload[pos + 2])) {
			ctc = &payload[pos];
		}
		pos += size;
	}
	if (!local)
		return false;

	/*
	 * IEEE 802.3ah 57.3.2.1.2: local_satisfied evaluates the peer's Local
	 * Information TLV (version, max OAMPDU size, mode), not an exact echo
	 * of our own Local Information TLV.
	 */
	peer_max_pdu = get_unaligned_be16(&local[7]) & 0x07ff;
	if (peer_max_pdu < 64)
		peer_max_pdu = 64;
	lc->max_pdu_size = min_t(u16, peer_max_pdu, OAM_MAX_PDU_SIZE);
	lc->local_satisfied = (local[2] == 1 && peer_max_pdu >= 64);

	memcpy(lc->remote_info, local, 16);
	memcpy(lc->remote_oui, &local[9], 3);
	lc->remote_vendor_info = get_unaligned_be32(&local[12]);
	lc->remote_valid = true;
	lc->remote_flags = flags;
	if (ctc && ctx->xpon->cfg.ctc_extension) {
		lc->ext_name = "ctc";
		xpon_oam_ctc_info(lc, ctc, ctc[1]);
	} else if (xpon_oam_ctc_match_oui(lc->remote_oui)) {
		lc->ext_name = "ctc";
	}
	if (lc->local_satisfied && (flags & OAM_FLAG_LOCAL_STABLE))
		lc->state = XPON_OAM_DISC_SEND_ANY;
	else if (lc->local_satisfied)
		lc->state = XPON_OAM_DISC_SEND_LOCAL_REMOTE_OK;
	else
		lc->state = XPON_OAM_DISC_SEND_LOCAL_REMOTE;
	return true;
}

static void oam_handle_rx(struct xpon_device *xpon, struct sk_buff *skb,
			  u16 link_id, u32 ctrl_flags)
{
	struct xpon_oam_ctx *ctx = xpon->oam;
	const u8 *d = skb->data;
	size_t len = skb->len;
	struct oam_link_ctx *lc;
	u16 flags;
	u8 code;
	const u8 *payload;
	size_t plen;

	if (!ctx || len < 18 || (ctrl_flags & XPON_CTRL_F_CRC_ERROR) ||
	    !ether_addr_equal(d, oam_slow_proto_mac) ||
	    get_unaligned_be16(&d[12]) != ETH_P_SLOW || d[14] != XPON_OAM_SUBTYPE ||
	    link_id < 1 || link_id > OAM_MAX_LINKS)
		goto free_skb;

	flags = get_unaligned_be16(&d[15]);
	code = d[17];
	payload = &d[18];
	plen = len - 18;

	mutex_lock(&ctx->lock);
	lc = &ctx->links[link_id - 1];
	if (!lc->up)
		goto unlock;
	atomic64_inc(&lc->rx_oam);

	if (flags & (OAM_FLAG_DYING_GASP | OAM_FLAG_LINK_FAULT)) {
		oam_reset_discovery(lc);
		lc->state = XPON_OAM_DISC_FAULT;
		goto unlock;
	}

	switch (code) {
	case OAM_CODE_INFORMATION:
		if (!oam_parse_info(ctx, lc, payload, plen, flags))
			break;
		lc->rx_seen = true;
		lc->last_rx = jiffies;
		oam_send_info_tlv(ctx, link_id, lc, oam_info_flags(lc));
		break;
	case OAM_CODE_ORG_SPECIFIC:
		if (lc->state == XPON_OAM_DISC_SEND_ANY && plen >= 3 &&
		    xpon_oam_ctc_match_oui(payload) && xpon->cfg.ctc_extension) {
			lc->rx_seen = true;
			lc->last_rx = jiffies;
			lc->ext_name = "ctc";
			mutex_unlock(&ctx->lock);
			xpon_oam_ctc_handle(ctx, link_id, payload + 3, plen - 3);
			goto free_skb;
		}
		break;
	default:
		break;
	}
unlock:
	mutex_unlock(&ctx->lock);
	xpon_queue_event(xpon, XPON_EVENT_OAM);
free_skb:
	dev_kfree_skb_any(skb);
}

static void oam_keepalive_work(struct work_struct *work)
{
	struct xpon_oam_ctx *ctx =
		container_of(work, struct xpon_oam_ctx, keepalive_work.work);
	unsigned int i;
	bool any = false;

	mutex_lock(&ctx->lock);
	if (!ctx->active) {
		mutex_unlock(&ctx->lock);
		return;
	}
	for (i = 0; i < OAM_MAX_LINKS; i++) {
		struct oam_link_ctx *lc = &ctx->links[i];

		if (!lc->up)
			continue;
		any = true;
		if (READ_ONCE(ctx->xpon->oam_chan.owner) == XPON_CTRL_OWNER_KERNEL) {
			if (lc->rx_seen && time_after_eq(jiffies, lc->last_rx +
						msecs_to_jiffies(OAM_PEER_TIMEOUT_MS))) {
				oam_reset_discovery(lc);
				xpon_queue_event(ctx->xpon, XPON_EVENT_OAM);
			}
			/*
			 * IEEE 802.3ah 57.3.2.2.2: only send heartbeat Info
			 * OAMPDU after peer discovery starts and when no OAMPDU
			 * was sent during the past 1-second interval.
			 */
			if (lc->remote_valid &&
			    time_after_eq(jiffies, lc->last_tx +
					  msecs_to_jiffies(OAM_KEEPALIVE_MS)))
				oam_send_info_tlv(ctx, i + 1, lc, oam_info_flags(lc));
		}
	}
	if (any)
		schedule_delayed_work(&ctx->keepalive_work,
				      msecs_to_jiffies(OAM_KEEPALIVE_MS));
	mutex_unlock(&ctx->lock);
}

int xpon_oam_init(struct xpon_device *xpon)
{
	struct xpon_oam_ctx *ctx;
	int ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->xpon = xpon;
	mutex_init(&ctx->lock);
	INIT_DELAYED_WORK(&ctx->keepalive_work, oam_keepalive_work);
	xpon->oam = ctx;

	ret = xpon_ctrl_init(&xpon->oam_chan, xpon, "oam", false,
			     oam_handle_rx);
	if (ret) {
		xpon->oam = NULL;
		kfree(ctx);
		return ret;
	}
	return 0;
}

void xpon_oam_cleanup(struct xpon_device *xpon)
{
	struct xpon_oam_ctx *ctx = xpon->oam;

	xpon_ctrl_cleanup(&xpon->oam_chan);
	if (!ctx)
		return;

	mutex_lock(&ctx->lock);
	ctx->active = false;
	mutex_unlock(&ctx->lock);
	cancel_delayed_work_sync(&ctx->keepalive_work);

	xpon->oam = NULL;
	kfree(ctx);
}

void xpon_oam_link_changed(struct xpon_device *xpon, u16 link_id, bool up)
{
	struct xpon_oam_ctx *ctx = xpon->oam;
	struct oam_link_ctx *lc;
	unsigned int i;

	if (!ctx || link_id < 1 || link_id > OAM_MAX_LINKS)
		return;

	mutex_lock(&ctx->lock);
	lc = &ctx->links[link_id - 1];
	lc->up = up;
	if (up) {
		ctx->active = true;
		oam_reset_discovery(lc);
		lc->local_rev = 1;
		schedule_delayed_work(&ctx->keepalive_work,
				      msecs_to_jiffies(200));
	} else {
		oam_reset_discovery(lc);
		lc->state = XPON_OAM_DISC_FAULT;
		ctx->active = false;
		for (i = 0; i < OAM_MAX_LINKS; i++)
			ctx->active |= ctx->links[i].up;
	}
	mutex_unlock(&ctx->lock);

	xpon_queue_event(xpon, XPON_EVENT_OAM);
}

void xpon_oam_get_status(struct xpon_device *xpon, struct xpon_oam_status *st)
{
	struct xpon_oam_ctx *ctx = xpon->oam;
	unsigned int i;

	memset(st, 0, sizeof(*st));
	st->owner = READ_ONCE(xpon->oam_chan.owner);
	st->rx_packets = atomic64_read(&xpon->oam_chan.rx_packets);
	st->tx_packets = atomic64_read(&xpon->oam_chan.tx_packets);
	st->rx_dropped = atomic64_read(&xpon->oam_chan.rx_dropped);
	st->tx_errors = atomic64_read(&xpon->oam_chan.tx_errors);

	if (!ctx)
		return;

	mutex_lock(&ctx->lock);
	st->active = ctx->active;
	for (i = 0; i < OAM_MAX_LINKS; i++) {
		if (ctx->links[i].up)
			st->active_links++;
	}
	mutex_unlock(&ctx->lock);
}

int xpon_oam_get_link_status(struct xpon_device *xpon, u16 link_id,
			     struct xpon_oam_link_status *st)
{
	struct xpon_oam_ctx *ctx = xpon->oam;
	struct oam_link_ctx *lc;

	if (!ctx || link_id < 1 || link_id > OAM_MAX_LINKS)
		return -EINVAL;

	memset(st, 0, sizeof(*st));
	mutex_lock(&ctx->lock);
	lc = &ctx->links[link_id - 1];
	st->link_id = link_id;
	st->state = lc->state;
	memcpy(st->remote_oui, lc->remote_oui, 3);
	st->remote_vendor_info = lc->remote_vendor_info;
	st->ext_name = lc->ext_name ? lc->ext_name : "none";
	st->loid_authenticated = lc->loid_authenticated;
	st->rx_oam = atomic64_read(&lc->rx_oam);
	st->tx_oam = atomic64_read(&lc->tx_oam);
	mutex_unlock(&ctx->lock);
	return 0;
}

int xpon_oam_send_dying_gasp(struct xpon_device *xpon)
{
	struct xpon_oam_ctx *ctx = xpon->oam;
	unsigned int i;

	if (!ctx)
		return -ENODEV;

	mutex_lock(&ctx->lock);
	for (i = 0; i < OAM_MAX_LINKS; i++) {
		if (ctx->links[i].up) {
			u16 flags = oam_info_flags(&ctx->links[i]) |
				    OAM_FLAG_DYING_GASP;
			int n;

			for (n = 0; n < 3; n++)
				xpon_oam_send_pdu(ctx, i + 1, flags,
						  OAM_CODE_INFORMATION, NULL, 0);
		}
	}
	mutex_unlock(&ctx->lock);
	return 0;
}

int xpon_oam_ctl_cmd(struct xpon_device *xpon, const char *cmd)
{
	if (!strncmp(cmd, "dying_gasp", 10))
		return xpon_oam_send_dying_gasp(xpon);
	return -EINVAL;
}
