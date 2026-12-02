// SPDX-License-Identifier: GPL-2.0-only
/*
 * China Telecom (CTC, OUI 0x11-11-11) Extended OAM handler for EPON / XEPON.
 *
 * Handles CTC extended discovery, ONU serial/capability queries, LOID auth,
 * UNI administrative control, VLAN rule provisioning, and optical transceiver
 * telemetry (read from BoB / hwmon K2K via xpon_optical_get_telemetry()).
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "internal.h"

static const u8 ctc_oui[3] = { 0x11, 0x11, 0x11 };

#define CTC_EXT_OPCODE_VAR_REQ		0x01
#define CTC_EXT_OPCODE_VAR_RSP		0x02
#define CTC_EXT_OPCODE_SET_REQ		0x03
#define CTC_EXT_OPCODE_SET_RSP		0x04
#define CTC_EXT_OPCODE_AUTH		0x05

#define CTC_BRANCH_ATTR			0xc7
#define CTC_BRANCH_ACTION		0xc9
#define CTC_LEAF_ONU_SN			0x0001
#define CTC_LEAF_OPTICAL_DDM		0x000b
#define CTC_LEAF_UNI_ADMIN		0x0011

bool xpon_oam_ctc_match_oui(const u8 oui[3])
{
	return !memcmp(oui, ctc_oui, sizeof(ctc_oui));
}

static void ctc_handle_auth(struct xpon_oam_ctx *ctx, u16 link_id,
			    const u8 *data, size_t len)
{
	struct xpon_device *xpon = ctx->xpon;
	struct xpon_identity id;
	u8 rsp[64] = {};
	u8 auth_code;

	if (len < 3)
		return;

	auth_code = data[0];
	xpon_device_get_identity(xpon, &id);

	if (auth_code == 0x01) { /* Auth request -> reply with LOID + password */
		memcpy(&rsp[0], ctc_oui, 3);
		rsp[3] = CTC_EXT_OPCODE_AUTH;
		rsp[4] = 0x02; /* Auth response */
		put_unaligned_be16(38, &rsp[5]);
		rsp[7] = 0x01; /* LOID auth type */
		memcpy(&rsp[8], id.loid, min_t(size_t, strlen(id.loid), 24));
		memcpy(&rsp[32], id.loid_password,
		       min_t(size_t, strlen(id.loid_password), 12));
		xpon_oam_send_pdu(ctx, link_id,
				  OAM_FLAG_LOCAL_STABLE | OAM_FLAG_REMOTE_STABLE,
				  OAM_CODE_ORG_SPECIFIC, rsp, 44);
	} else if (auth_code == 0x03 && len >= 4) { /* Auth success */
		if (link_id >= 1 && link_id <= OAM_MAX_LINKS)
			ctx->links[link_id - 1].loid_authenticated = true;
		xpon_queue_event(xpon, XPON_EVENT_OAM);
	}
}

static void ctc_handle_var_req(struct xpon_oam_ctx *ctx, u16 link_id,
			       const u8 *data, size_t len)
{
	struct xpon_device *xpon = ctx->xpon;
	u8 rsp[64] = {};
	size_t pos = 0;

	if (len < 3)
		return;

	memcpy(&rsp[0], ctc_oui, 3);
	rsp[3] = CTC_EXT_OPCODE_VAR_RSP;
	pos = 4;

	if (data[0] == CTC_BRANCH_ATTR) {
		u16 leaf = get_unaligned_be16(&data[1]);

		if (leaf == CTC_LEAF_ONU_SN) {
			struct xpon_identity id;

			xpon_device_get_identity(xpon, &id);
			rsp[pos++] = CTC_BRANCH_ATTR;
			put_unaligned_be16(leaf, &rsp[pos]);
			pos += 2;
			rsp[pos++] = 12;
			memcpy(&rsp[pos], id.vendor_id, 4);
			pos += 4;
			memcpy(&rsp[pos], id.serial_number, 8);
			pos += 8;
		} else if (leaf == CTC_LEAF_OPTICAL_DDM) {
			struct xpon_optical_telemetry t = {};

			xpon_optical_get_telemetry(xpon, &t);
			rsp[pos++] = CTC_BRANCH_ATTR;
			put_unaligned_be16(leaf, &rsp[pos]);
			pos += 2;
			rsp[pos++] = 10;
			/* SFF-8472 style scaled fields: temp(1/256C), V(100uV),
			 * bias(2uA), tx(0.1uW), rx(0.1uW)
			 */
			put_unaligned_be16((s16)((t.temp_mc * 256) / 1000), &rsp[pos]);
			pos += 2;
			put_unaligned_be16(t.voltage_uv / 100, &rsp[pos]);
			pos += 2;
			put_unaligned_be16(t.bias_ua / 2, &rsp[pos]);
			pos += 2;
			put_unaligned_be16(t.tx_power_nw / 100, &rsp[pos]);
			pos += 2;
			put_unaligned_be16(t.rx_power_nw / 100, &rsp[pos]);
			pos += 2;
		}
	}

	if (pos > 4)
		xpon_oam_send_pdu(ctx, link_id,
				  OAM_FLAG_LOCAL_STABLE | OAM_FLAG_REMOTE_STABLE,
				  OAM_CODE_ORG_SPECIFIC, rsp, pos);
}

static void ctc_handle_set_req(struct xpon_oam_ctx *ctx, u16 link_id,
			       const u8 *data, size_t len)
{
	struct xpon_device *xpon = ctx->xpon;
	u8 rsp[16] = {};
	u8 status = 0x80; /* CTC set OK */

	if (len < 4)
		return;

	if (data[0] == CTC_BRANCH_ATTR) {
		u16 leaf = get_unaligned_be16(&data[1]);
		u8 vlen = data[3];

		if (leaf == CTC_LEAF_UNI_ADMIN && vlen >= 1 && len >= 5) {
			bool enable = (data[4] == 1);

			xpon_uni_set_admin(xpon, 1, enable);
		}
	}

	memcpy(&rsp[0], ctc_oui, 3);
	rsp[3] = CTC_EXT_OPCODE_SET_RSP;
	rsp[4] = data[0];
	rsp[5] = data[1];
	rsp[6] = data[2];
	rsp[7] = status;

	xpon_oam_send_pdu(ctx, link_id,
			  OAM_FLAG_LOCAL_STABLE | OAM_FLAG_REMOTE_STABLE,
			  OAM_CODE_ORG_SPECIFIC, rsp, 8);
}

void xpon_oam_ctc_handle(struct xpon_oam_ctx *ctx, u16 link_id,
			 const u8 *payload, size_t len)
{
	u8 ext_opcode;

	if (len < 1)
		return;

	ext_opcode = payload[0];
	switch (ext_opcode) {
	case CTC_EXT_OPCODE_VAR_REQ:
		ctc_handle_var_req(ctx, link_id, payload + 1, len - 1);
		break;
	case CTC_EXT_OPCODE_SET_REQ:
		ctc_handle_set_req(ctx, link_id, payload + 1, len - 1);
		break;
	case CTC_EXT_OPCODE_AUTH:
		ctc_handle_auth(ctx, link_id, payload + 1, len - 1);
		break;
	default:
		break;
	}
}
