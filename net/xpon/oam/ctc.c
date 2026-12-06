// SPDX-License-Identifier: GPL-2.0-only
/* China Telecom extended OAM: bounded variable requests, LOID and churning. */

#include <linux/bob.h>
#include <linux/etherdevice.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/random.h>
#include <linux/slab.h>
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
#define CTC_DBA			0x0a

#define CTC_STD_ATTR		0x07
#define CTC_STD_ACTION		0x09
#define CTC_EXT_ATTR		0xc7
#define CTC_EXT_ACTION		0xc9
#define CTC_OBJECT_V1		0x36
#define CTC_OBJECT_V2		0x37

#define CTC_OBJ_PORT		0x0001
#define CTC_OBJ_LLID		0x0003
#define CTC_OBJ_PON_IF		0x0004
#define CTC_OBJ_ONU		0xffff

#define CTC_LEAF_ONU_SN		0x0001
#define CTC_LEAF_FW_VER		0x0002
#define CTC_LEAF_CHIPSET_ID	0x0003
#define CTC_LEAF_ONU_CAP1	0x0004
#define CTC_LEAF_OPTICAL_DDM	0x0005
#define CTC_LEAF_ONU_CAP2	0x0007
#define CTC_LEAF_ONU_CAP3	0x000c
#define CTC_LEAF_ETH_LINK	0x0011
#define CTC_LEAF_RESET_ONU	0x0001
#define CTC_LEAF_PHY_ADMIN	0x0025
#define CTC_LEAF_FEC_ABILITY	0x0139
#define CTC_LEAF_FEC_MODE	0x013a
#define CTC_LEAF_PHY_CONTROL	0x0005
#define CTC_LEAF_AUTONEG_RESTART 0x000b

#define CTC_PORT_ALL_V1		0x00ff
#define CTC_PORT_ALL_V2		0xffff

#define CTC_SET_OK		0x80
#define CTC_BAD_PARAMETER	0x86
#define CTC_NO_RESOURCE		0x87

bool xpon_oam_ctc_match_oui(const u8 oui[3])
{
	return !memcmp(oui, ctc_oui, sizeof(ctc_oui));
}

static bool ctc_version_supported(u8 ver)
{
	switch (ver) {
	case 0x01:
	case 0x13:
	case 0x20:
	case 0x21:
	case 0x30:
		return true;
	default:
		return false;
	}
}

/*
 * CTC extended discovery uses an organization-specific Information TLV (0xfe).
 * Offer CTC 0x01/0x13/0x20/0x21/0x30 matching the SDK and accept any supported
 * version selected by the OLT.
 */
void xpon_oam_ctc_info(struct oam_link_ctx *lc, const u8 *tlv, size_t len)
{
	static const u8 offer[] = {
		0xfe, 27, 0x11, 0x11, 0x11, 1, 0,
		0x11, 0x11, 0x11, 0x01,
		0x11, 0x11, 0x11, 0x13,
		0x11, 0x11, 0x11, 0x20,
		0x11, 0x11, 0x11, 0x21,
		0x11, 0x11, 0x11, 0x30,
	};

	if (len < 7 || (len - 7) % 4)
		return;
	if (len > 7) {
		memcpy(lc->ctc_info, offer, sizeof(offer));
		lc->ctc_info_len = sizeof(offer);
		lc->ctc_info_pending = true;
	} else {
		bool ok = (tlv[5] == 1) && ctc_version_supported(tlv[6]);

		memcpy(lc->ctc_info, offer, 7);
		lc->ctc_info[1] = 7;
		lc->ctc_info[5] = ok ? 1 : 0;
		lc->ctc_info[6] = tlv[6];
		lc->ctc_info_len = 7;
		lc->ctc_info_pending = true;
		if (ok)
			lc->ctc_version = tlv[6];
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
	/* SDK quirk (FiberHome AN5516): Auth_Code=0x01 may send length=0x0101. */
	if (data[0] == 1 && size == 0x0101 && len >= 4)
		size = 1;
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

static bool ctc_is_zero_arg_action(u8 branch, u16 leaf)
{
	return (branch == CTC_STD_ACTION && leaf == CTC_LEAF_AUTONEG_RESTART) ||
	       (branch == CTC_EXT_ACTION && leaf == CTC_LEAF_RESET_ONU);
}

static u8 ctc_get_variable(struct xpon_device *xpon, u16 link_id, u16 uni,
			   u8 branch, u16 leaf, u8 *value)
{
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ONU_SN) {
		struct xpon_identity id;
		struct net_device *ndev = xpon_device_netdev(xpon);
		u8 mac[ETH_ALEN] = {};

		xpon_device_get_identity(xpon, &id);
		memcpy(value, id.vendor_id, 4);
		memcpy(value + 4, id.equipment_id, strnlen(id.equipment_id, 4));
		mutex_lock(&xpon->prov_lock);
		ether_addr_copy(mac, xpon->llids[0].mac_addr);
		mutex_unlock(&xpon->prov_lock);
		if (is_valid_ether_addr(mac))
			ether_addr_copy(value + 8, mac);
		else if (ndev)
			ether_addr_copy(value + 8, ndev->dev_addr);
		memcpy(value + 14, id.hw_version, strnlen(id.hw_version, 8));
		memcpy(value + 22, id.sw_version[0],
		       min_t(size_t, strnlen(id.sw_version[0], sizeof(id.sw_version[0])), 16));
		memzero_explicit(&id, sizeof(id));
		return 38;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_FW_VER) {
		struct xpon_identity id;
		size_t vlen;

		xpon_device_get_identity(xpon, &id);
		vlen = strnlen(id.sw_version[0], sizeof(id.sw_version[0]));
		if (!vlen) {
			memcpy(value, "1.0", 3);
			vlen = 3;
		} else {
			memcpy(value, id.sw_version[0], vlen);
		}
		memzero_explicit(&id, sizeof(id));
		return vlen;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_CHIPSET_ID) {
		/* CTC ChipsetID (10B): VendorID(2), ChipModel(2), Rev(1), Date(3), pad(2) */
		value[0] = 'A';
		value[1] = 'I';
		put_unaligned_be16(0x7523, &value[2]);
		value[4] = 0x01;
		value[5] = 0x26;
		value[6] = 0x01;
		value[7] = 0x01;
		return 10;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ONU_CAP1) {
		u8 unis = min_t(unsigned int, xpon->uni_count ?: 1, 8);
		u64 ge_bitmap = (1ULL << unis) - 1;

		/* ServiceSupported: bit 1 = GE supported */
		value[0] = 0x02;
		value[1] = unis;
		put_unaligned_be64(ge_bitmap, &value[2]);
		value[10] = 0; /* FE ports */
		/* value[11..18] = FE bitmap (0) */
		value[19] = 0; /* POTS */
		value[20] = 0; /* E1 */
		value[21] = 8; /* US queues */
		value[22] = 8; /* QueueMaxPerPort US */
		value[23] = 8; /* DS queues */
		value[24] = 8; /* QueueMaxPerPort DS */
		value[25] = 0; /* BatteryBackup */
		return 26;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ONU_CAP2) {
		u8 unis = min_t(unsigned int, xpon->uni_count ?: 1, 8);
		u8 onu_type;

		mutex_lock(&xpon->cfg_lock);
		onu_type = xpon->cfg.onu_type;
		mutex_unlock(&xpon->cfg_lock);
		/* ONUType(4): 0=SFU, 1=HGU */
		put_unaligned_be32(onu_type == XPON_ONU_TYPE_HGU ? 1 : 0, &value[0]);
		value[4] = xpon->limits.max_llids > 1 ? 1 : 0; /* MultiLLID */
		value[5] = 0; /* ProtectionType */
		value[6] = 1; /* NumPONIf */
		value[7] = 0; /* NumSlot */
		value[8] = 1; /* NumIfType */
		put_unaligned_be32(0, &value[9]); /* IfType 0 = GE */
		put_unaligned_be16(unis, &value[13]); /* NumPorts */
		value[15] = 0; /* BatteryBackup */
		return 16;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ONU_CAP3) {
		value[0] = 1; /* IPv6Supported */
		value[1] = 0; /* PowerSupplyControl */
		return 2;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_OPTICAL_DDM) {
		struct xpon_optical_telemetry t = {};

		if (xpon_optical_get_telemetry(xpon, &t))
			return CTC_NO_RESOURCE;
		if (t.valid & BOB_TELEM_F_TEMP)
			put_unaligned_be16((s16)clamp_t(s64, div_s64((s64)t.temp_mc * 256, 1000),
							-32768, 32767), value);
		if (t.valid & BOB_TELEM_F_VOLTAGE)
			put_unaligned_be16(min_t(u32, t.voltage_uv / 100, 65535), value + 2);
		if (t.valid & BOB_TELEM_F_BIAS)
			put_unaligned_be16(min_t(u32, t.bias_ua / 2, 65535), value + 4);
		if (t.valid & BOB_TELEM_F_TX_POWER)
			put_unaligned_be16(min_t(u32, t.tx_power_nw / 100, 65535), value + 6);
		if (t.valid & BOB_TELEM_F_RX_POWER)
			put_unaligned_be16(min_t(u32, t.rx_power_nw / 100, 65535), value + 8);
		return 10;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ETH_LINK &&
	    uni && uni <= xpon->uni_count) {
		value[0] = READ_ONCE(xpon->unis[uni - 1].admin_enabled) ? 1 : 0;
		return 1;
	}
	if (branch == CTC_STD_ATTR && leaf == CTC_LEAF_PHY_ADMIN &&
	    uni && uni <= xpon->uni_count) {
		/* IEEE 802.3 30.5.1.1.2 / CTC: 1 = disabled, 2 = enabled */
		put_unaligned_be32(READ_ONCE(xpon->unis[uni - 1].admin_enabled) ? 2 : 1,
				   value);
		return 4;
	}
	if (branch == CTC_STD_ATTR && leaf == CTC_LEAF_FEC_ABILITY) {
		/* IEEE 802.3 30.5.1.1.13: 2 = supported, 3 = unsupported */
		put_unaligned_be32(xpon->ops->set_llid_fec ? 2 : 3, value);
		return 4;
	}
	if (branch == CTC_STD_ATTR && leaf == CTC_LEAF_FEC_MODE) {
		bool enabled = false;

		if (!xpon->ops->get_llid_fec ||
		    xpon->ops->get_llid_fec(xpon, link_id, &enabled))
			return CTC_NO_RESOURCE;
		/* IEEE 802.3 30.5.1.1.14: 2 = enabled, 3 = disabled */
		put_unaligned_be32(enabled ? 2 : 3, value);
		return 4;
	}
	return CTC_BAD_PARAMETER;
}

static u8 ctc_set_variable(struct xpon_device *xpon, u16 link_id, u16 uni,
			   bool all_ports, u8 branch, u16 leaf,
			   const u8 *value, size_t len)
{
	if (branch == CTC_STD_ACTION && leaf == CTC_LEAF_PHY_CONTROL) {
		u32 state;

		if (len != 4)
			return CTC_BAD_PARAMETER;
		state = get_unaligned_be32(value);
		/* IEEE 802.3 30.5.1.2.1 / CTC: 1 = disable, 2 = enable */
		if (state != 1 && state != 2)
			return CTC_BAD_PARAMETER;
		if (all_ports) {
			unsigned int i;

			for (i = 1; i <= xpon->uni_count; i++)
				xpon_uni_set_admin(xpon, i, state == 2);
			return CTC_SET_OK;
		}
		return xpon_uni_set_admin(xpon, uni, state == 2) ?
			CTC_BAD_PARAMETER : CTC_SET_OK;
	}
	if (branch == CTC_STD_ATTR && leaf == CTC_LEAF_FEC_MODE) {
		u32 mode;

		if (len != 4 || !xpon->ops->set_llid_fec)
			return CTC_BAD_PARAMETER;
		mode = get_unaligned_be32(value);
		/* IEEE 802.3 30.5.1.1.14: 2 = enable, 3 = disable */
		if (mode != 2 && mode != 3)
			return CTC_BAD_PARAMETER;
		return xpon->ops->set_llid_fec(xpon, link_id, mode == 2) ?
			CTC_NO_RESOURCE : CTC_SET_OK;
	}
	if (branch == CTC_STD_ACTION && leaf == CTC_LEAF_AUTONEG_RESTART)
		return CTC_SET_OK;
	if (branch == CTC_EXT_ACTION && leaf == CTC_LEAF_RESET_ONU)
		return CTC_SET_OK;
	return CTC_BAD_PARAMETER;
}

/*
 * GET uses descriptors (3 bytes), SET uses containers (4 + width bytes, with
 * width == 0 encoding 128 bytes per IEEE 802.3ah 57.6.2.1, or 3 bytes for
 * zero-argument CTC Actions). Object contexts (0x36/0x37) are echoed only
 * before variables actually emitted under that context.
 */
static void ctc_handle_variables(struct xpon_oam_ctx *ctx, u16 link_id,
				 const u8 *data, size_t len, bool set)
{
	struct oam_link_ctx *lc = &ctx->links[link_id - 1];
	size_t max_rsp, pos = 4, off = 0;
	u8 pending_obj[8] = {};
	size_t pending_obj_len = 0;
	bool all_ports = false;
	u16 uni = 0;
	u8 *rsp;

	mutex_lock(&ctx->lock);
	max_rsp = clamp_t(size_t, lc->max_pdu_size ? lc->max_pdu_size : OAM_MAX_PDU_SIZE,
			  64, OAM_MAX_PDU_SIZE) - 18;
	mutex_unlock(&ctx->lock);

	rsp = kzalloc(max_rsp, GFP_KERNEL);
	if (!rsp)
		return;

	memcpy(rsp, ctc_oui, 3);
	rsp[3] = set ? CTC_SET_RSP : CTC_VAR_RSP;

	while (off < len && data[off]) {
		u8 branch = data[off], width;
		u16 leaf;

		if (len - off < 3)
			break;
		leaf = get_unaligned_be16(&data[off + 1]);
		if (branch == CTC_OBJECT_V1 || branch == CTC_OBJECT_V2) {
			size_t size = branch == CTC_OBJECT_V1 ? 5 : 8;
			u32 instance;

			if (len - off < size || data[off + 3] != size - 4)
				break;
			instance = size == 5 ? data[off + 4] :
				   get_unaligned_be32(&data[off + 4]);
			all_ports = false;
			if (leaf == CTC_OBJ_PORT) {
				if (size == 5) {
					all_ports = (instance == CTC_PORT_ALL_V1);
					uni = all_ports ? 1 : instance;
				} else if ((instance >> 24) == 1) {
					u16 port = instance & 0xffff;

					all_ports = (port == CTC_PORT_ALL_V2);
					uni = all_ports ? 1 : port;
				} else {
					uni = 0;
				}
			} else if (leaf == CTC_OBJ_LLID ||
				   leaf == CTC_OBJ_PON_IF ||
				   leaf == CTC_OBJ_ONU) {
				uni = 0;
			} else {
				uni = 0;
			}
			memcpy(pending_obj, &data[off], size);
			pending_obj_len = size;
			off += size;
			continue;
		}

		/* Ensure room for pending object + TLV header + up to 64B + end 0 */
		if (pos + pending_obj_len + 4 + 64 + 1 > max_rsp)
			break;
		if (pending_obj_len) {
			memcpy(&rsp[pos], pending_obj, pending_obj_len);
			pos += pending_obj_len;
			pending_obj_len = 0;
		}

		rsp[pos++] = branch;
		put_unaligned_be16(leaf, &rsp[pos]);
		pos += 2;
		off += 3;
		if (set) {
			size_t vlen = 0;

			if (!ctc_is_zero_arg_action(branch, leaf)) {
				if (off >= len)
					break;
				width = data[off++];
				if (width == 0)
					vlen = 128;
				else if (width < 128)
					vlen = width;
				else
					vlen = 0;
				if (len - off < vlen)
					break;
			}
			rsp[pos++] = ctc_set_variable(ctx->xpon, link_id, uni,
						      all_ports, branch, leaf,
						      &data[off], vlen);
			off += vlen;
		} else {
			memset(&rsp[pos + 1], 0, 64);
			width = ctc_get_variable(ctx->xpon, link_id, uni,
						 branch, leaf, &rsp[pos + 1]);
			rsp[pos++] = width;
			if (width < 128)
				pos += width;
		}
	}
	if (pos > 4) {
		rsp[pos++] = 0;
		ctc_reply(ctx, link_id, rsp, pos);
	}
	kfree(rsp);
}

static void ctc_handle_dba(struct xpon_oam_ctx *ctx, u16 link_id,
			   const u8 *data, size_t len)
{
	struct xpon_device *xpon = ctx->xpon;
	struct xpon_report_config old[3][8], cfg = {};
	u16 threshold[3][8] = {};
	u8 rsp[80] = { 0x11, 0x11, 0x11, CTC_DBA };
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
		/*
		 * CTC Set_DBA_Request carries (sets - 1) {bitmap, thresholds}
		 * entries; the final queue-set is implicit total occupancy and
		 * has no bitmap byte on the wire.
		 */
		for (set = 0; set < sets - 1; set++) {
			u8 bitmap;

			if (off >= len)
				return;
			bitmap = data[off++];
			for (queue = 0; queue < 8; queue++) {
				if (!(bitmap & BIT(queue)))
					continue;
				if (len - off < 2)
					return;
				threshold[set][queue] = get_unaligned_be16(&data[off]);
				off += 2;
			}
		}
		if (pos + 2 + (off - 1) > sizeof(rsp))
			return;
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
		sets = clamp_t(unsigned int, cfg.sets + 1, 1, 4);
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
