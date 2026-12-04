// SPDX-License-Identifier: GPL-2.0-only
/* China Telecom extended OAM: bounded variable requests, LOID and churning. */

#include <linux/etherdevice.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/random.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "internal.h"

static const u8 ctc_oui[3] = { 0x11, 0x11, 0x11 };

#define CTC_VAR_REQ		0x01
#define CTC_VAR_RSP		0x02
#define CTC_SET_REQ		0x03
#define CTC_SET_RSP		0x04
#define CTC_AUTH		0x05
#define CTC_CHURNING		0x09
#define CTC_STD_ATTR		0x07
#define CTC_STD_ACTION		0x09
#define CTC_EXT_ATTR		0xc7
#define CTC_OBJECT_V1		0x36
#define CTC_OBJECT_V2		0x37
#define CTC_LEAF_ONU_SN		0x0001
#define CTC_LEAF_OPTICAL_DDM	0x0005
#define CTC_LEAF_PHY_ADMIN	0x0025
#define CTC_LEAF_PHY_CONTROL	0x0005
#define CTC_SET_OK		0x80
#define CTC_BAD_PARAMETER	0x86
#define CTC_NO_RESOURCE		0x87

bool xpon_oam_ctc_match_oui(const u8 oui[3])
{
	return !memcmp(oui, ctc_oui, sizeof(ctc_oui));
}

/* CTC extended discovery uses an organization-specific Information TLV.
 * Advertise the 2.0 dialect implemented here; do not echo arbitrary versions.
 */
void xpon_oam_ctc_info(struct oam_link_ctx *lc, const u8 *tlv, size_t len)
{
	static const u8 offer[] = { 0xfe, 11, 0x11, 0x11, 0x11, 1, 0,
				    0x11, 0x11, 0x11, 0x20 };

	if (len < 7 || (len - 7) % 4)
		return;
	if (len > 7) {
		memcpy(lc->ctc_info, offer, sizeof(offer));
		lc->ctc_info_len = sizeof(offer);
	} else {
		memcpy(lc->ctc_info, offer, 7);
		lc->ctc_info[1] = 7;
		lc->ctc_info[5] = tlv[5] == 1 && tlv[6] == 0x20;
		lc->ctc_info[6] = tlv[6];
		lc->ctc_info_len = 7;
	}
}

static void ctc_reply(struct xpon_oam_ctx *ctx, u16 link_id,
		      const u8 *rsp, size_t len)
{
	xpon_oam_send_pdu(ctx, link_id,
			  OAM_FLAG_LOCAL_STABLE | OAM_FLAG_REMOTE_STABLE,
			  OAM_CODE_ORG_SPECIFIC, rsp, len);
}

static void ctc_handle_auth(struct xpon_oam_ctx *ctx, u16 link_id,
			    const u8 *data, size_t len)
{
	struct xpon_identity id;
	u8 rsp[44] = {};
	u16 size;

	if (len < 3)
		return;
	size = get_unaligned_be16(&data[1]);
	if (size > len - 3)
		return;

	if (data[0] == 1 && size == 1) {
		xpon_device_get_identity(ctx->xpon, &id);
		memcpy(rsp, ctc_oui, 3);
		rsp[3] = CTC_AUTH;
		rsp[4] = 2;
		if (data[3] != 1) {
			put_unaligned_be16(2, &rsp[5]);
			rsp[7] = 2; /* NAK, desired authentication type is LOID. */
			rsp[8] = 1;
			ctc_reply(ctx, link_id, rsp, 9);
		} else {
			/* Auth_Data is type(1) + LOID(24) + password(12). */
			put_unaligned_be16(37, &rsp[5]);
			rsp[7] = 1;
			memcpy(&rsp[8], id.loid, strnlen(id.loid, 24));
			memcpy(&rsp[32], id.loid_password,
			       strnlen(id.loid_password, 12));
			ctc_reply(ctx, link_id, rsp, sizeof(rsp));
		}
		memzero_explicit(&id, sizeof(id));
		memzero_explicit(rsp, sizeof(rsp));
	} else if ((data[0] == 3 && !size) || (data[0] == 4 && size == 1)) {
		mutex_lock(&ctx->lock);
		ctx->links[link_id - 1].loid_authenticated = data[0] == 3;
		mutex_unlock(&ctx->lock);
		xpon_queue_event(ctx->xpon, XPON_EVENT_OAM);
	}
}

static void ctc_handle_churning(struct xpon_oam_ctx *ctx, u16 link_id,
				const u8 *data, size_t len)
{
	struct xpon_device *xpon = ctx->xpon;
	struct oam_link_ctx *lc = &ctx->links[link_id - 1];
	struct xpon_link_mode mode;
	u8 rsp[15] = { 0x11, 0x11, 0x11, CTC_CHURNING, 1 };
	size_t key_len;
	u32 generation;
	int ret;

	if (len < 2 || data[0] || data[1] > 1 || !xpon->ops->set_llid_key)
		return;
	xpon_device_get_mode(xpon, &mode);
	key_len = mode.tech == XPON_TECH_XEPON ? 9 : 3;
	rsp[5] = data[1] ^ 1;
	mutex_lock(&ctx->lock);
	generation = lc->generation;
	if (lc->churn_valid && lc->churn_index == rsp[5] &&
	    lc->churn_key_len == key_len)
		memcpy(&rsp[6], lc->churn_key, key_len);
	else
		get_random_bytes(&rsp[6], key_len);
	mutex_unlock(&ctx->lock);

	/* Program the inactive key before exposing it to the OLT. */
	ret = xpon->ops->set_llid_key(xpon, link_id, rsp[5], &rsp[6], key_len);
	if (ret)
		goto out;
	mutex_lock(&ctx->lock);
	if (generation != lc->generation || !lc->up) {
		mutex_unlock(&ctx->lock);
		goto out;
	}
	memcpy(lc->churn_key, &rsp[6], key_len);
	lc->churn_key_len = key_len;
	lc->churn_index = rsp[5];
	lc->churn_valid = true;
	mutex_unlock(&ctx->lock);
	ctc_reply(ctx, link_id, rsp, 6 + key_len);
out:
	memzero_explicit(rsp, sizeof(rsp));
}

static u8 ctc_get_variable(struct xpon_device *xpon, u16 uni, u8 branch,
			   u16 leaf, u8 *value)
{
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ONU_SN) {
		struct xpon_identity id;
		struct net_device *ndev = xpon_device_netdev(xpon);

		xpon_device_get_identity(xpon, &id);
		memcpy(value, id.vendor_id, 4);
		memcpy(value + 4, id.equipment_id, strnlen(id.equipment_id, 4));
		if (ndev)
			ether_addr_copy(value + 8, ndev->dev_addr);
		memcpy(value + 14, id.hw_version, strnlen(id.hw_version, 8));
		memcpy(value + 22, id.sw_version[0],
		       strnlen(id.sw_version[0], sizeof(id.sw_version[0])));
		memzero_explicit(&id, sizeof(id));
		return 38;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_OPTICAL_DDM) {
		struct xpon_optical_telemetry t = {};

		if (xpon_optical_get_telemetry(xpon, &t))
			return CTC_NO_RESOURCE;
		put_unaligned_be16((s16)clamp_t(s64, div_s64((s64)t.temp_mc * 256, 1000),
						-32768, 32767), value);
		put_unaligned_be16(min_t(u32, t.voltage_uv / 100, 65535), value + 2);
		put_unaligned_be16(min_t(u32, t.bias_ua / 2, 65535), value + 4);
		put_unaligned_be16(min_t(u32, t.tx_power_nw / 100, 65535), value + 6);
		put_unaligned_be16(min_t(u32, t.rx_power_nw / 100, 65535), value + 8);
		return 10;
	}
	if (branch == CTC_STD_ATTR && leaf == CTC_LEAF_PHY_ADMIN &&
	    uni && uni <= xpon->uni_count) {
		put_unaligned_be32(READ_ONCE(xpon->unis[uni - 1].admin_enabled) ? 1 : 2,
				   value);
		return 4;
	}
	return CTC_BAD_PARAMETER;
}

static u8 ctc_set_variable(struct xpon_device *xpon, u16 uni, u8 branch,
			   u16 leaf, const u8 *value, size_t len)
{
	if (branch == CTC_STD_ACTION && leaf == CTC_LEAF_PHY_CONTROL) {
		u32 state;

		if (len != 4)
			return CTC_BAD_PARAMETER;
		state = get_unaligned_be32(value);
		if (state != 1 && state != 2)
			return CTC_BAD_PARAMETER;
		return xpon_uni_set_admin(xpon, uni, state == 1) ?
			CTC_BAD_PARAMETER : CTC_SET_OK;
	}
	return CTC_BAD_PARAMETER;
}

/* GET uses descriptors (3 bytes), SET uses containers (4 + width bytes).
 * Object contexts are echoed so responses retain the requested UNI identity.
 */
static void ctc_handle_variables(struct xpon_oam_ctx *ctx, u16 link_id,
				 const u8 *data, size_t len, bool set)
{
	u8 rsp[238] = { 0x11, 0x11, 0x11, 0 };
	size_t pos = 4, off = 0;
	u16 uni = 0;

	rsp[3] = set ? CTC_SET_RSP : CTC_VAR_RSP;
	while (off < len && data[off]) {
		u8 branch = data[off], width;
		u16 leaf;

		if (len - off < 3)
			return;
		leaf = get_unaligned_be16(&data[off + 1]);
		if (branch == CTC_OBJECT_V1 || branch == CTC_OBJECT_V2) {
			size_t size = branch == CTC_OBJECT_V1 ? 5 : 8;
			u32 instance;

			if (len - off < size || data[off + 3] != size - 4 || leaf != 1)
				return;
			instance = size == 5 ? data[off + 4] :
				   get_unaligned_be32(&data[off + 4]);
			/* v2 instance: Ethernet type(8), frame(8), slot(8), port(8). */
			uni = size == 5 ? instance :
				((instance >> 24) == 1 ? instance & 0xff : 0);
			if (pos + size >= sizeof(rsp))
				break;
			memcpy(&rsp[pos], &data[off], size);
			pos += size;
			off += size;
			continue;
		}
		if (pos + 4 + 64 >= sizeof(rsp))
			break;
		rsp[pos++] = branch;
		put_unaligned_be16(leaf, &rsp[pos]);
		pos += 2;
		off += 3;
		if (set) {
			if (off >= len)
				return;
			width = data[off++];
			if (width > 128 || len - off < width)
				return;
			rsp[pos++] = ctc_set_variable(ctx->xpon, uni, branch, leaf,
						      &data[off], width);
			off += width;
		} else {
			memset(&rsp[pos + 1], 0, 64);
			width = ctc_get_variable(ctx->xpon, uni, branch, leaf,
						 &rsp[pos + 1]);
			rsp[pos++] = width;
			if (width < 128)
				pos += width;
		}
	}
	if (pos > 4) {
		rsp[pos++] = 0;
		ctc_reply(ctx, link_id, rsp, pos);
	}
}

static void ctc_handle_dba(struct xpon_oam_ctx *ctx, u16 link_id,
			   const u8 *data, size_t len)
{
	struct xpon_device *xpon = ctx->xpon;
	struct xpon_report_config old[3][8], cfg = {};
	u16 threshold[3][8] = {};
	u8 rsp[80] = { 0x11, 0x11, 0x11, 0x0a };
	size_t pos = 4, off = 2;
	unsigned int set, queue, sets;
	bool ack = true;
	int ret;

	if (!len || (data[0] != 0 && data[0] != 2) ||
	    !xpon->ops->get_report || !xpon->ops->set_report)
		return;
	if (data[0] == 2) {
		if (len < 2 || data[1] < 2 || data[1] > 4)
			return;
		sets = data[1];
		/* Validate the whole request before touching hardware. The final
		 * report set is the implicit queue-length set and has no thresholds.
		 */
		for (set = 0; set < sets; set++) {
			u8 bitmap;

			if (off >= len)
				return;
			bitmap = data[off++];
			if (set == sets - 1 && bitmap)
				return;
			for (queue = 0; queue < 8; queue++) {
				if (!(bitmap & BIT(queue)))
					continue;
				if (len - off < 2)
					return;
				threshold[set][queue] = get_unaligned_be16(&data[off]);
				off += 2;
			}
		}
		for (set = 0; set < 3; set++) {
			for (queue = 0; queue < 8; queue++) {
				old[set][queue].set = set;
				old[set][queue].queue = queue;
				ret = xpon->ops->get_report(xpon, link_id, &old[set][queue]);
				if (ret)
					return;
			}
		}
		for (set = 0; set < 3 && ack; set++) {
			for (queue = 0; queue < 8; queue++) {
				cfg.set = set;
				cfg.queue = queue;
				cfg.sets = sets - 1;
				cfg.threshold_tq = threshold[set][queue];
				if (xpon->ops->set_report(xpon, link_id, &cfg)) {
					ack = false;
					break;
				}
			}
		}
		if (!ack) {
			for (set = 0; set < 3; set++)
				for (queue = 0; queue < 8; queue++)
					xpon->ops->set_report(xpon, link_id, &old[set][queue]);
		}
		rsp[pos++] = 3;
		rsp[pos++] = ack;
		memcpy(&rsp[pos], &data[1], off - 1);
		pos += off - 1;
	} else {
		ret = xpon->ops->get_report(xpon, link_id, &cfg);
		if (ret)
			return;
		sets = max_t(unsigned int, cfg.sets + 1, 2);
		rsp[pos++] = 1;
		rsp[pos++] = sets;
		for (set = 0; set < sets - 1; set++) {
			size_t bitmap_pos = pos++;

			for (queue = 0; queue < 8; queue++) {
				cfg.set = set;
				cfg.queue = queue;
				ret = xpon->ops->get_report(xpon, link_id, &cfg);
				if (ret)
					return;
				if (!cfg.threshold_tq)
					continue;
				rsp[bitmap_pos] |= BIT(queue);
				put_unaligned_be16(cfg.threshold_tq, &rsp[pos]);
				pos += 2;
			}
		}
		rsp[pos++] = 0;
	}
	ctc_reply(ctx, link_id, rsp, pos);
}

void xpon_oam_ctc_handle(struct xpon_oam_ctx *ctx, u16 link_id,
			 const u8 *payload, size_t len)
{
	if (!len || !link_id || link_id > OAM_MAX_LINKS)
		return;
	switch (payload[0]) {
	case CTC_VAR_REQ:
	case CTC_SET_REQ:
		ctc_handle_variables(ctx, link_id, payload + 1, len - 1,
				     payload[0] == CTC_SET_REQ);
		break;
	case CTC_AUTH:
		ctc_handle_auth(ctx, link_id, payload + 1, len - 1);
		break;
	case 0x0a:
		ctc_handle_dba(ctx, link_id, payload + 1, len - 1);
		break;
	case CTC_CHURNING:
		ctc_handle_churning(ctx, link_id, payload + 1, len - 1);
		break;
	default:
		break;
	}
}
