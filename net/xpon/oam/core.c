// SPDX-License-Identifier: GPL-2.0-only
/*
 * In-kernel IEEE 802.3ah OAM engine for EPON / XEPON attached to xpon->oam_chan.
 *
 * Implements standard 802.3ah Discovery/Information FSM, keepalive timer,
 * Dying Gasp notification, Loopback Control (0x04), Event Notification (0x01),
 * Variable Request/Response (0x02/0x03), and pluggable OUI extension dispatch (CTC).
 */

#include <linux/etherdevice.h>
#include <linux/if_ether.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "internal.h"

static const u8 oam_slow_proto_mac[ETH_ALEN] = { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x02 };

u16 xpon_oam_chip_model(struct xpon_device *xpon)
{
	if (of_machine_is_compatible("airoha,an7583"))
		return 0x7583;
	if (of_machine_is_compatible("airoha,an7581") ||
	    of_machine_is_compatible("econet,en7581"))
		return 0x7581;
	if (of_machine_is_compatible("airoha,en7580") ||
	    of_machine_is_compatible("econet,en7580"))
		return 0x7580;
	if (of_machine_is_compatible("airoha,an7552"))
		return 0x7552;
	if (of_machine_is_compatible("airoha,en7528") ||
	    of_machine_is_compatible("econet,en7528"))
		return 0x7528;
	if (of_machine_is_compatible("airoha,en7523") ||
	    of_machine_is_compatible("econet,en7523"))
		return 0x7523;

	if (xpon && xpon->desc && xpon->desc->name) {
		if (strstr(xpon->desc->name, "7583"))
			return 0x7583;
		if (strstr(xpon->desc->name, "7581"))
			return 0x7581;
		if (strstr(xpon->desc->name, "7580"))
			return 0x7580;
		if (strstr(xpon->desc->name, "7552"))
			return 0x7552;
		if (strstr(xpon->desc->name, "7528"))
			return 0x7528;
	}

	return 0x7523;
}

bool xpon_oam_get_dev_mac(struct xpon_device *xpon, u8 mac[ETH_ALEN])
{
	struct net_device *ndev;
	bool ok = false;

	mutex_lock(&xpon->mode_lock);
	ndev = xpon_device_netdev(xpon);
	if (ndev)
		dev_hold(ndev);
	mutex_unlock(&xpon->mode_lock);

	if (ndev) {
		ether_addr_copy(mac, ndev->dev_addr);
		ok = is_valid_ether_addr(mac);
		dev_put(ndev);
	}
	return ok;
}

int xpon_oam_send_pdu(struct xpon_oam_ctx *ctx, u16 link_id,
		      u16 flags, u8 code, const u8 *payload, size_t len)
{
	struct xpon_device *xpon = ctx->xpon;
	struct oam_link_ctx *lc = NULL;
	u8 src_mac[ETH_ALEN] = {};
	u8 *frame;
	size_t max_pdu = OAM_MAX_PDU_SIZE;
	size_t pos = 0;
	bool critical = !!(flags & (OAM_FLAG_DYING_GASP | OAM_FLAG_LINK_FAULT |
				    OAM_FLAG_CRITICAL_EVENT));
	int ret;

	if (link_id >= 1 && link_id <= OAM_MAX_LINKS) {
		mutex_lock(&xpon->prov_lock);
		ether_addr_copy(src_mac, xpon->llids[link_id - 1].mac_addr);
		mutex_unlock(&xpon->prov_lock);
	}
	if (!is_valid_ether_addr(src_mac))
		xpon_oam_get_dev_mac(xpon, src_mac);

	mutex_lock(&ctx->lock);
	if (link_id >= 1 && link_id <= OAM_MAX_LINKS) {
		lc = &ctx->links[link_id - 1];
		if (lc->max_pdu_size >= 64 && lc->max_pdu_size <= OAM_MAX_PDU_SIZE)
			max_pdu = lc->max_pdu_size;
	}
	if (22 + len > max_pdu) {
		mutex_unlock(&ctx->lock);
		return -EMSGSIZE;
	}
	if (lc && !critical) {
		/* IEEE 802.3ah 57.3.2.2.2: rate-limit non-critical OAMPDUs to 10 pps */
		unsigned long now = jiffies;

		if (time_after_eq(now, lc->tx_window_start + HZ)) {
			lc->tx_window_start = now;
			lc->tx_window_count = 0;
		}
		if (lc->tx_window_count >= OAM_MAX_TX_PPS) {
			mutex_unlock(&ctx->lock);
			return -EAGAIN;
		}
		lc->tx_window_count++;
	}
	mutex_unlock(&ctx->lock);

	frame = kzalloc(max_t(size_t, 60, 18 + len), GFP_KERNEL);
	if (!frame)
		return -ENOMEM;

	memcpy(&frame[0], oam_slow_proto_mac, ETH_ALEN);
	if (is_valid_ether_addr(src_mac))
		ether_addr_copy(&frame[6], src_mac);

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
		mutex_lock(&ctx->lock);
		lc->last_tx = jiffies;
		mutex_unlock(&ctx->lock);
		atomic64_inc(&lc->tx_oam);
	}
	return ret;
}

static void oam_build_local_info(struct xpon_oam_ctx *ctx,
				 struct oam_link_ctx *lc)
{
	struct xpon_device *xpon = ctx->xpon;
	u8 prev[16];
	u8 *tlv = lc->local_info;
	u8 oam_cfg;

	memcpy(prev, tlv, sizeof(prev));
	tlv[0] = 1;
	tlv[1] = 16;
	tlv[2] = 1;
	put_unaligned_be16(lc->local_rev, &tlv[3]);

	/*
	 * IEEE 802.3ah 57.5.2.1.2 State:
	 *  bits 1:0 = Parser Action (00=forward, 01=loopback, 10=discard)
	 *  bit 2    = Multiplexer Action (0=forward, 1=discard)
	 */
	tlv[5] = lc->loopback_active ? 0x05 : 0x00;

	/*
	 * IEEE 802.3ah 57.5.2.1.3 OAM Configuration:
	 *  bit 0: 0 = Passive mode (CTC ONU requirement)
	 *  bit 2: Remote Loopback support
	 *  bit 3: Link Events support
	 *  bit 4: Variable Retrieval support
	 */
	oam_cfg = BIT(3) | BIT(4);
	if (xpon->ops->set_llid_loopback)
		oam_cfg |= BIT(2);
	tlv[6] = oam_cfg;

	put_unaligned_be16(OAM_MAX_PDU_SIZE, &tlv[7]);
	if (xpon->cfg.ctc_extension) {
		memset(&tlv[9], 0x11, 3);
	} else {
		struct xpon_identity id;

		xpon_device_get_identity(xpon, &id);
		memcpy(&tlv[9], id.vendor_id, 3);
		memzero_explicit(&id, sizeof(id));
	}
	put_unaligned_be32((0x01U << 16) | xpon_oam_chip_model(xpon), &tlv[12]);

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

static size_t oam_prepare_info_tlv_locked(struct xpon_oam_ctx *ctx,
					  struct oam_link_ctx *lc,
					  u8 tlv[72], u16 *flags_out)
{
	size_t len = 16;

	memset(tlv, 0, 72);
	oam_build_local_info(ctx, lc);
	memcpy(tlv, lc->local_info, 16);
	if (lc->remote_valid) {
		memcpy(&tlv[16], lc->remote_info, 16);
		tlv[16] = 2; /* Echo the peer's Local Information as Remote Information. */
		len += 16;
	}
	if (ctx->xpon->cfg.ctc_extension && lc->ctc_info_pending &&
	    lc->ctc_info_len && len + lc->ctc_info_len + 1 <= 72) {
		memcpy(&tlv[len], lc->ctc_info, lc->ctc_info_len);
		len += lc->ctc_info_len;
		lc->ctc_info_pending = false;
	}
	*flags_out = oam_info_flags(lc);
	return len + 1;
}

int xpon_oam_send_event(struct xpon_oam_ctx *ctx, u16 link_id,
			u8 event_type, const u8 *tlv_data, size_t tlv_len)
{
	struct oam_link_ctx *lc;
	u8 *buf;
	u16 flags;
	size_t total;
	int ret;

	if (!ctx || link_id < 1 || link_id > OAM_MAX_LINKS || tlv_len > 253)
		return -EINVAL;

	total = 2 + 2 + tlv_len + 1;
	buf = kzalloc(total, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	mutex_lock(&ctx->lock);
	lc = &ctx->links[link_id - 1];
	if (!lc->up || lc->state != XPON_OAM_DISC_SEND_ANY) {
		mutex_unlock(&ctx->lock);
		kfree(buf);
		return -ENOLINK;
	}
	put_unaligned_be16(lc->tx_event_seq++, &buf[0]);
	buf[2] = event_type;
	buf[3] = 2 + tlv_len;
	if (tlv_data && tlv_len)
		memcpy(&buf[4], tlv_data, tlv_len);
	flags = oam_info_flags(lc);
	mutex_unlock(&ctx->lock);

	ret = xpon_oam_send_pdu(ctx, link_id, flags,
				OAM_CODE_EVENT_NOTIFICATION, buf, total);
	kfree(buf);
	return ret;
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
	lc->loopback_active = false;
	lc->remote_valid = false;
	lc->local_satisfied = false;
	lc->remote_flags = 0;
	lc->rx_seen = false;
	lc->last_rx = 0;
	lc->last_tx = 0;
	lc->rx_event_seen = false;
	lc->rx_event_seq = 0;
	lc->ext_name = NULL;
	memset(lc->remote_info, 0, sizeof(lc->remote_info));
	memset(lc->remote_oui, 0, sizeof(lc->remote_oui));
	lc->remote_vendor_info = 0;
	xpon_oam_ctc_reset_link(lc);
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

static void oam_handle_event_notification(struct oam_link_ctx *lc,
					  const u8 *payload, size_t plen)
{
	u16 seq;
	size_t pos = 2;

	if (plen < 2)
		return;

	seq = get_unaligned_be16(payload);
	lc->rx_seen = true;
	lc->last_rx = jiffies;
	if (lc->rx_event_seen && lc->rx_event_seq == seq)
		return;
	lc->rx_event_seen = true;
	lc->rx_event_seq = seq;

	while (pos < plen && payload[pos]) {
		u8 size;

		if (plen - pos < 2)
			break;
		size = payload[pos + 1];
		if (size < 2 || size > plen - pos)
			break;
		pos += size;
	}
}

static u8 oam_get_std_var(struct xpon_device *xpon, u16 link_id,
			  bool link_up, u8 branch, u16 leaf, u8 *val)
{
	struct xpon_port_stats stats = {};
	struct xpon_hw_status hw = {};
	bool fec = false;

	if (branch != 0x07)
		return 0xa1;

	switch (leaf) {
	case 0x0001: { /* aMACID */
		u8 mac[ETH_ALEN] = {};

		mutex_lock(&xpon->prov_lock);
		ether_addr_copy(mac, xpon->llids[link_id - 1].mac_addr);
		mutex_unlock(&xpon->prov_lock);
		if (!is_valid_ether_addr(mac))
			xpon_oam_get_dev_mac(xpon, mac);
		ether_addr_copy(val, mac);
		return ETH_ALEN;
	}
	case 0x0002: /* aFramesTransmittedOK */
	case 0x0005: /* aFramesReceivedOK */
	case 0x0008: /* aOctetsTransmittedOK */
	case 0x000e: /* aOctetsReceivedOK */
		if (!xpon->ops->get_llid_stats ||
		    xpon->ops->get_llid_stats(xpon, link_id, &stats))
			return 0xa3;
		if (leaf == 0x0002)
			put_unaligned_be64(stats.tx_packets, val);
		else if (leaf == 0x0005)
			put_unaligned_be64(stats.rx_packets, val);
		else if (leaf == 0x0008)
			put_unaligned_be64(stats.tx_bytes, val);
		else
			put_unaligned_be64(stats.rx_bytes, val);
		return 8;
	case 0x0006: /* aFrameCheckSequenceErrors */
		if (!xpon->ops->get_hw_status ||
		    xpon->ops->get_hw_status(xpon, &hw))
			return 0xa3;
		put_unaligned_be64(hw.rx_crc_errors, val);
		return 8;
	case 0x0025: /* aPhyAdminState */
		put_unaligned_be32(link_up ? 2 : 1, val);
		return 4;
	case 0x0139: /* aFECAbility */
		put_unaligned_be32(xpon->ops->set_llid_fec ? 2 : 3, val);
		return 4;
	case 0x013a: /* aFECmode */
		if (!xpon->ops->get_llid_fec ||
		    xpon->ops->get_llid_fec(xpon, link_id, &fec))
			return 0xa3;
		put_unaligned_be32(fec ? 2 : 3, val);
		return 4;
	default:
		return 0xa1;
	}
}

static void oam_handle_var_req(struct xpon_oam_ctx *ctx, u16 link_id,
			       const u8 *payload, size_t plen)
{
	struct oam_link_ctx *lc = &ctx->links[link_id - 1];
	size_t max_rsp, pos = 0, off = 0;
	bool link_up;
	u16 flags;
	u8 *rsp;

	mutex_lock(&ctx->lock);
	if (lc->state != XPON_OAM_DISC_SEND_ANY) {
		mutex_unlock(&ctx->lock);
		return;
	}
	lc->rx_seen = true;
	lc->last_rx = jiffies;
	link_up = lc->up;
	flags = oam_info_flags(lc);
	max_rsp = clamp_t(size_t, lc->max_pdu_size ? lc->max_pdu_size : OAM_MAX_PDU_SIZE,
			  64, OAM_MAX_PDU_SIZE) - 22;
	mutex_unlock(&ctx->lock);

	rsp = kzalloc(max_rsp, GFP_KERNEL);
	if (!rsp)
		return;

	while (off + 3 <= plen && payload[off]) {
		u8 branch = payload[off];
		u16 leaf = get_unaligned_be16(&payload[off + 1]);
		u8 width;

		off += 3;
		if (pos + 4 + 8 + 1 > max_rsp)
			break;
		rsp[pos++] = branch;
		put_unaligned_be16(leaf, &rsp[pos]);
		pos += 2;
		width = oam_get_std_var(ctx->xpon, link_id, link_up,
					branch, leaf, &rsp[pos + 1]);
		rsp[pos++] = width;
		if (width < 0x80)
			pos += width;
	}

	if (pos) {
		rsp[pos++] = 0;
		xpon_oam_send_pdu(ctx, link_id, flags, OAM_CODE_VAR_RESPONSE,
				  rsp, pos);
	}
	kfree(rsp);
}

static void oam_handle_loopback_ctrl(struct xpon_oam_ctx *ctx, u16 link_id,
				     const u8 *payload, size_t plen)
{
	struct xpon_device *xpon = ctx->xpon;
	struct oam_link_ctx *lc = &ctx->links[link_id - 1];
	u8 info_tlv[72];
	size_t info_len = 0;
	u16 info_flags = 0;
	bool enable, rollback = false;
	u32 generation;
	int ret = 0;

	if (plen < 1 || (payload[0] != 0x01 && payload[0] != 0x02))
		return;
	enable = (payload[0] == 0x01);

	mutex_lock(&ctx->lock);
	if (!lc->up || lc->state != XPON_OAM_DISC_SEND_ANY) {
		mutex_unlock(&ctx->lock);
		return;
	}
	lc->rx_seen = true;
	lc->last_rx = jiffies;
	generation = lc->generation;
	mutex_unlock(&ctx->lock);

	if (!xpon->ops->set_llid_loopback)
		return;
	ret = xpon->ops->set_llid_loopback(xpon, link_id, enable);
	if (ret)
		return;

	mutex_lock(&ctx->lock);
	if (generation == lc->generation && lc->up &&
	    lc->state == XPON_OAM_DISC_SEND_ANY) {
		lc->loopback_active = enable;
		info_len = oam_prepare_info_tlv_locked(ctx, lc, info_tlv,
						       &info_flags);
	} else if (enable) {
		rollback = true;
	}
	mutex_unlock(&ctx->lock);

	if (info_len)
		xpon_oam_send_pdu(ctx, link_id, info_flags,
				  OAM_CODE_INFORMATION, info_tlv, info_len);
	if (rollback)
		xpon->ops->set_llid_loopback(xpon, link_id, false);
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
		bool was_loop = lc->loopback_active;

		oam_reset_discovery(lc);
		lc->state = XPON_OAM_DISC_FAULT;
		mutex_unlock(&ctx->lock);
		if (was_loop && xpon->ops->set_llid_loopback)
			xpon->ops->set_llid_loopback(xpon, link_id, false);
		xpon_queue_event(xpon, XPON_EVENT_OAM);
		goto free_skb;
	}

	switch (code) {
	case OAM_CODE_INFORMATION: {
		u8 info_tlv[72];
		size_t info_len;
		u16 info_flags;

		if (!oam_parse_info(ctx, lc, payload, plen, flags))
			break;
		lc->rx_seen = true;
		lc->last_rx = jiffies;
		info_len = oam_prepare_info_tlv_locked(ctx, lc, info_tlv,
						       &info_flags);
		mutex_unlock(&ctx->lock);
		xpon_oam_send_pdu(ctx, link_id, info_flags,
				  OAM_CODE_INFORMATION, info_tlv, info_len);
		xpon_queue_event(xpon, XPON_EVENT_OAM);
		goto free_skb;
	}
	case OAM_CODE_EVENT_NOTIFICATION:
		oam_handle_event_notification(lc, payload, plen);
		break;
	case OAM_CODE_VAR_REQUEST:
		mutex_unlock(&ctx->lock);
		oam_handle_var_req(ctx, link_id, payload, plen);
		xpon_queue_event(xpon, XPON_EVENT_OAM);
		goto free_skb;
	case OAM_CODE_VAR_RESPONSE:
		lc->rx_seen = true;
		lc->last_rx = jiffies;
		break;
	case OAM_CODE_LOOPBACK_CTRL:
		mutex_unlock(&ctx->lock);
		oam_handle_loopback_ctrl(ctx, link_id, payload, plen);
		xpon_queue_event(xpon, XPON_EVENT_OAM);
		goto free_skb;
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
	unsigned long disable_loop_mask = 0;
	unsigned long send_info_mask = 0;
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
				if (lc->loopback_active && i < BITS_PER_LONG)
					disable_loop_mask |= BIT(i);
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
					  msecs_to_jiffies(OAM_KEEPALIVE_MS)) &&
			    i < BITS_PER_LONG)
				send_info_mask |= BIT(i);
		}
	}
	if (any)
		schedule_delayed_work(&ctx->keepalive_work,
				      msecs_to_jiffies(OAM_KEEPALIVE_MS));
	mutex_unlock(&ctx->lock);

	if (send_info_mask) {
		for_each_set_bit(i, &send_info_mask, OAM_MAX_LINKS) {
			u8 info_tlv[72];
			size_t info_len = 0;
			u16 info_flags = 0;

			mutex_lock(&ctx->lock);
			if (ctx->active && ctx->links[i].up &&
			    ctx->links[i].remote_valid)
				info_len = oam_prepare_info_tlv_locked(ctx,
						&ctx->links[i], info_tlv,
						&info_flags);
			mutex_unlock(&ctx->lock);
			if (info_len)
				xpon_oam_send_pdu(ctx, i + 1, info_flags,
						  OAM_CODE_INFORMATION,
						  info_tlv, info_len);
		}
	}

	if (disable_loop_mask && ctx->xpon->ops->set_llid_loopback) {
		for_each_set_bit(i, &disable_loop_mask, OAM_MAX_LINKS)
			ctx->xpon->ops->set_llid_loopback(ctx->xpon, i + 1, false);
	}
}

int xpon_oam_init(struct xpon_device *xpon)
{
	struct xpon_oam_ctx *ctx;
	unsigned int i;
	int ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->xpon = xpon;
	mutex_init(&ctx->lock);
	INIT_DELAYED_WORK(&ctx->keepalive_work, oam_keepalive_work);
	INIT_DELAYED_WORK(&ctx->tx_power_work, xpon_oam_ctc_tx_power_work);
	ctx->holdover_state = 1;
	ctx->holdover_time_ms = 50;
	ctx->pon_pm_period = 900;
	for (i = 0; i < OAM_MAX_LINKS; i++) {
		ctx->links[i].ctx = ctx;
		ctx->links[i].link_id = i + 1;
		INIT_DELAYED_WORK(&ctx->links[i].auth_timeout_work,
				  xpon_oam_ctc_auth_timeout);
	}
	for (i = 0; i < XPON_MAX_UNIS; i++)
		ctx->unis[i].pm_period = 900;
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
	unsigned int i;

	xpon_ctrl_cleanup(&xpon->oam_chan);
	if (!ctx)
		return;

	mutex_lock(&ctx->lock);
	ctx->active = false;
	mutex_unlock(&ctx->lock);
	cancel_delayed_work_sync(&ctx->keepalive_work);
	cancel_delayed_work_sync(&ctx->tx_power_work);
	for (i = 0; i < OAM_MAX_LINKS; i++)
		cancel_delayed_work_sync(&ctx->links[i].auth_timeout_work);

	xpon->oam = NULL;
	kfree(ctx);
}

void xpon_oam_link_changed(struct xpon_device *xpon, u16 link_id, bool up)
{
	struct xpon_oam_ctx *ctx = xpon->oam;
	struct oam_link_ctx *lc;
	bool was_loop = false;
	unsigned int i;

	if (!ctx || link_id < 1 || link_id > OAM_MAX_LINKS)
		return;

	mutex_lock(&ctx->lock);
	lc = &ctx->links[link_id - 1];
	was_loop = lc->loopback_active;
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

	if (!up && was_loop && xpon->ops->set_llid_loopback)
		xpon->ops->set_llid_loopback(xpon, link_id, false);
	if (!up)
		cancel_delayed_work_sync(&lc->auth_timeout_work);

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
	st->loopback_active = lc->loopback_active;
	st->rx_oam = atomic64_read(&lc->rx_oam);
	st->tx_oam = atomic64_read(&lc->tx_oam);
	mutex_unlock(&ctx->lock);
	return 0;
}

int xpon_oam_send_dying_gasp(struct xpon_device *xpon)
{
	struct xpon_oam_ctx *ctx = xpon->oam;
	unsigned long dg_mask = 0;
	u16 dg_flags[OAM_MAX_LINKS] = {};
	unsigned int i;

	if (!ctx)
		return -ENODEV;

	mutex_lock(&ctx->lock);
	for (i = 0; i < OAM_MAX_LINKS && i < BITS_PER_LONG; i++) {
		if (ctx->links[i].up) {
			dg_mask |= BIT(i);
			dg_flags[i] = oam_info_flags(&ctx->links[i]) |
				      OAM_FLAG_DYING_GASP;
		}
	}
	mutex_unlock(&ctx->lock);

	for_each_set_bit(i, &dg_mask, OAM_MAX_LINKS) {
		int n;

		for (n = 0; n < 3; n++)
			xpon_oam_send_pdu(ctx, i + 1, dg_flags[i],
					  OAM_CODE_INFORMATION, NULL, 0);
	}
	return 0;
}

int xpon_oam_ctl_cmd(struct xpon_device *xpon, const char *cmd)
{
	if (!strncmp(cmd, "dying_gasp", 10))
		return xpon_oam_send_dying_gasp(xpon);
	return -EINVAL;
}
