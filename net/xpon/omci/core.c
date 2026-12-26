// SPDX-License-Identifier: GPL-2.0-only
/*
 * In-kernel ITU-T G.988 OMCI engine attached to xpon->omci_chan.
 *
 * Handles baseline (48-byte, device ID 0x0a) and extended (device ID 0x0b)
 * OMCI PDUs, duplicate retransmission detection, MIB reset/upload/get/set/
 * create/delete, SyncTime, Reboot, Dying Gasp alarm, and Sysfs Agent commands.
 */

#include <linux/crc32.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <net/xpon/diag.h>

#include "internal.h"

static void omci_bump_sync(struct xpon_omci_ctx *ctx)
{
	ctx->mib_sync = (ctx->mib_sync + 1) & 0xff;
	if (!ctx->mib_sync)
		ctx->mib_sync = 1;
}

static void omci_send_pdu(struct xpon_omci_ctx *ctx, u8 *pdu, size_t len,
			  u16 port_id, bool extended, bool faked, u8 orig_rc)
{
	u16 gem = port_id ? port_id : ctx->omcc_gem_port;

	dev_dbg(ctx->xpon->parent,
		"xpon%u: OMCI_TX len=%zu gem=%u ext=%u pdu=%*phN\n",
		ctx->xpon->id, len, gem, extended, (int)min_t(size_t, len, 64),
		pdu);
	xpon_diag_omci_tx(ctx->xpon, gem, pdu, len, faked, orig_rc);
	/*
	 * GPON MAC hardware appends the 4-byte OMCI CRC-32 / MIC on transmit
	 * when QDMA_ETH_TXMSG_OAM_MASK is set, so pass 44-byte baseline PDUs
	 * and (10 + body_len)-byte extended PDUs without a trailing MIC.
	 */
	xpon_ctrl_tx(&ctx->xpon->omci_chan, pdu, len, gem,
		     XPON_CTRL_F_OMCI | (extended ? XPON_CTRL_F_EXTENDED : 0));
}

static bool omci_result_can_be_faked(u8 rc)
{
	switch (rc) {
	case OMCI_RC_NOT_SUPPORTED:
	case OMCI_RC_UNKNOWN_ME:
	case OMCI_RC_UNKNOWN_INST:
	case OMCI_RC_INST_EXISTS:
		return true;
	default:
		return false;
	}
}

static bool omci_should_fake_result(const struct xpon_omci_ctx *ctx,
				    u16 class_id, u8 rc,
				    bool permissive, bool fake)
{
	const struct omci_me_class_desc *desc;

	if (!omci_result_can_be_faked(rc))
		return false;

	if (class_id == OMCI_ME_SOFTWARE_IMAGE && rc == OMCI_RC_UNKNOWN_INST)
		return false;

	desc = omci_find_class_profile(ctx->profile_effective, class_id);
	if (desc && (desc->flags & (OMCI_ME_F_DATAPATH | OMCI_ME_F_NO_FAKE)))
		return false;

	return fake || permissive ||
	       !!(ctx->profile_quirks & OMCI_OLT_QUIRK_FAKE_UNSUPPORTED_OK);
}

/*
 * The CTC vendor MEs exist only while the CTC extension is on. With it off,
 * answer them as unknown MEs, as an ONU without CTC support does. An
 * "unknown instance" or a faked OK says the ONU knows the class.
 */
static bool omci_ctc_hidden(const struct xpon_omci_ctx *ctx, u16 class_id)
{
	const struct omci_me_class_desc *desc =
		omci_find_class_profile(ctx->profile_effective, class_id);

	return desc && (desc->flags & OMCI_ME_F_CTC) &&
	       !READ_ONCE(ctx->xpon->cfg.ctc_extension);
}

static void omci_note_fake_response(struct xpon_omci_ctx *ctx, u8 mt,
				    u16 class_id, u16 entity_id, u8 orig_rc,
				    bool permissive, bool fake)
{
	const struct omci_me_class_desc *desc =
		omci_find_class_profile(ctx->profile_effective, class_id);

	ctx->fake_responses++;
	ctx->last_faked = true;
	ctx->last_orig_rc = orig_rc;
	dev_info_ratelimited(ctx->xpon->parent,
			     "xpon%u: OMCI fake OK: mt=%u class=%u(%s) inst=0x%04x orig_rc=%u (profile=%s fake=%u perm=%u)\n",
			     ctx->xpon->id, mt, class_id,
			     desc ? desc->name : "unknown", entity_id, orig_rc,
			     xpon_omci_profile_name(ctx->profile_effective),
			     fake, permissive);
}

static void omci_send_ani_g_test_result(struct xpon_omci_ctx *ctx,
					u16 tid, u8 mt_byte, u8 dev_id,
					u16 entity_id, u16 port_id,
					bool extended)
{
	struct xpon_optical_telemetry t = {};
	u8 pdu[XPON_OMCI_BASELINE_NO_MIC_LEN] = {};
	u8 *body;
	size_t pdu_len;
	s16 voltage_20mv, rx_dbuw, tx_dbuw, temp_256;
	u16 bias_2ua;

	xpon_optical_get_telemetry(ctx->xpon, &t);

	/*
	 * ITU-T G.988 §9.2.1 / §A.3.39 ANI-G optical line supervision test
	 * result: five 3-byte (type, be16 value) records using the request TID.
	 */
	voltage_20mv = clamp_t(s32, t.voltage_uv / 20000U, -32768, 32767);
	rx_dbuw = omci_nw_to_dbuw_2e3(t.rx_power_nw);
	tx_dbuw = omci_nw_to_dbuw_2e3(t.tx_power_nw);
	bias_2ua = min_t(u32, t.bias_ua / 2U, U16_MAX);
	temp_256 = clamp_t(s32, (s32)div_s64((s64)t.temp_mc * 256LL, 1000),
			   -32768, 32767);

	put_unaligned_be16(tid, &pdu[0]);
	pdu[2] = (mt_byte & 0x80) | OMCI_MT_TEST_RESULT;
	pdu[3] = dev_id;
	put_unaligned_be16(OMCI_ME_ANI_G, &pdu[4]);
	put_unaligned_be16(entity_id, &pdu[6]);

	if (extended) {
		put_unaligned_be16(15, &pdu[8]);
		body = &pdu[XPON_OMCI_EXT_HDR_LEN];
		pdu_len = XPON_OMCI_EXT_HDR_LEN + 15;
	} else {
		body = &pdu[8];
		pdu[40] = 0x00;
		pdu[41] = 0x00;
		pdu[42] = 0x00;
		pdu[43] = 0x28;
		pdu_len = XPON_OMCI_BASELINE_NO_MIC_LEN;
	}

	body[0] = OMCI_ANI_G_TEST_VOLTAGE;
	put_unaligned_be16((u16)voltage_20mv, &body[1]);
	body[3] = OMCI_ANI_G_TEST_RX_POWER;
	put_unaligned_be16((u16)rx_dbuw, &body[4]);
	body[6] = OMCI_ANI_G_TEST_TX_POWER;
	put_unaligned_be16((u16)tx_dbuw, &body[7]);
	body[9] = OMCI_ANI_G_TEST_BIAS_CURRENT;
	put_unaligned_be16(bias_2ua, &body[10]);
	body[12] = OMCI_ANI_G_TEST_TEMPERATURE;
	put_unaligned_be16((u16)temp_256, &body[13]);

	omci_send_pdu(ctx, pdu, pdu_len, port_id, extended, false, 0);
}

static void omci_handle_rx(struct xpon_device *xpon, struct sk_buff *skb,
			   u16 port_id, u32 flags)
{
	struct xpon_omci_ctx *ctx = xpon->omci;
	const u8 *req = skb->data;
	size_t req_len = skb->len;
	u16 tid, class_id, entity_id;
	u8 mt_byte, mt, dev_id, onu_type, cfg_veip_slot;
	bool extended, ar, permissive, fake, became_op = false;
	bool send_ani_g_test_res = false;
	bool rsp_faked = false;
	u8 rsp_orig_rc = 0;
	const u8 *content;
	size_t content_len, rsp_max, rsp_len;
	u8 *rsp;
	u8 *rc_out;

	if (!ctx || req_len < 12)
		goto out_free;

	tid = get_unaligned_be16(&req[0]);
	mt_byte = req[2];
	mt = mt_byte & 0x1f;
	ar = !!(mt_byte & BIT(6));
	dev_id = req[3];
	class_id = get_unaligned_be16(&req[4]);
	entity_id = get_unaligned_be16(&req[6]);

	xpon_diag_omci_rx(xpon, port_id, req, req_len);
	dev_dbg(xpon->parent,
		"xpon%u: OMCI_RX len=%zu gem=%u tid=0x%04x mt=0x%02x class=%u inst=0x%04x pdu=%*phN\n",
		xpon->id, req_len, port_id, tid, mt_byte, class_id, entity_id,
		(int)min_t(size_t, req_len, 64), req);

	extended = (dev_id == XPON_OMCI_EXTENDED_DEV_ID);
	if (extended) {
		if (req_len < XPON_OMCI_EXT_HDR_LEN)
			goto out_free;
		content_len = get_unaligned_be16(&req[8]);
		if (XPON_OMCI_EXT_HDR_LEN + content_len > req_len)
			goto out_free;
		content = &req[XPON_OMCI_EXT_HDR_LEN];
		rsp_max = XPON_OMCI_PDU_MAX - XPON_OMCI_EXT_HDR_LEN - XPON_OMCI_MIC_LEN;
	} else if (dev_id == XPON_OMCI_BASELINE_DEV_ID) {
		if (req_len < XPON_OMCI_BASELINE_NO_MIC_LEN)
			goto out_free;
		content = &req[8];
		content_len = 32;
		rsp_max = 32;
	} else {
		goto out_free;
	}

	if (!ar)
		goto out_free;

	rsp = kzalloc(XPON_OMCI_PDU_MAX, GFP_KERNEL);
	if (!rsp)
		goto out_free;

	mutex_lock(&xpon->cfg_lock);
	permissive = xpon->cfg.omci_permissive;
	fake = xpon->cfg.omci_fake;
	onu_type = xpon->cfg.onu_type;
	cfg_veip_slot = xpon->cfg.veip_slot;
	mutex_unlock(&xpon->cfg_lock);

	mutex_lock(&ctx->lock);

	/* Duplicate transaction check */
	if (ctx->last_valid && ctx->last_tid == tid && ctx->last_rsp_len) {
		ctx->duplicates++;
		memcpy(rsp, ctx->last_rsp, ctx->last_rsp_len);
		rsp_len = ctx->last_rsp_len;
		rsp_faked = ctx->last_faked;
		rsp_orig_rc = ctx->last_orig_rc;
		mutex_unlock(&ctx->lock);
		omci_send_pdu(ctx, rsp, rsp_len, port_id, extended,
			      rsp_faked, rsp_orig_rc);
		if (mt == OMCI_MT_TEST && class_id == OMCI_ME_ANI_G &&
		    rsp[extended ? XPON_OMCI_EXT_HDR_LEN : 8] == OMCI_RC_OK)
			omci_send_ani_g_test_result(ctx, tid, mt_byte, dev_id,
						    entity_id, port_id,
						    extended);
		kfree(rsp);
		goto out_free;
	}

	/* Build common response header (preserve DB bit 7, set AK=1, AR=0) */
	put_unaligned_be16(tid, &rsp[0]);
	rsp[2] = (mt_byte & 0x80) | BIT(5) | mt;
	rsp[3] = dev_id;
	put_unaligned_be16(class_id, &rsp[4]);
	put_unaligned_be16(entity_id, &rsp[6]);

	if (extended) {
		rc_out = &rsp[XPON_OMCI_EXT_HDR_LEN];
		rsp_len = XPON_OMCI_EXT_HDR_LEN + 1;
	} else {
		rc_out = &rsp[8];
		rsp[40] = 0x00;
		rsp[41] = 0x00;
		rsp[42] = 0x00;
		rsp[43] = 0x28; /* Baseline OMCI trailer length = 40 */
		rsp_len = XPON_OMCI_BASELINE_NO_MIC_LEN;
	}

	*rc_out = OMCI_RC_OK;
	ctx->last_faked = false;
	ctx->last_orig_rc = 0;

	if (onu_type == XPON_ONU_TYPE_HGU &&
	    cfg_veip_slot == XPON_VEIP_SLOT_AUTO &&
	    ctx->veip_slot_detected == XPON_VEIP_SLOT_AUTO)
		omci_mib_autodetect_veip_slot(ctx, mt, class_id, entity_id,
					      content, content_len);

	if (omci_ctc_hidden(ctx, class_id)) {
		ctx->unsupported++;
		*rc_out = OMCI_RC_UNKNOWN_ME;
		goto respond;
	}

	switch (mt) {
	case OMCI_MT_MIB_RESET:
		mutex_unlock(&ctx->lock);
		xpon_omci_mib_reset(xpon);
		mutex_lock(&ctx->lock);
		ctx->mib_sync = 0;
		*rc_out = OMCI_RC_OK;
		break;

	case OMCI_MT_MIB_UPLOAD: {
		u16 count = omci_mib_prepare_upload(ctx);

		put_unaligned_be16(count, rc_out);
		if (extended)
			rsp_len = XPON_OMCI_EXT_HDR_LEN + 2;
		break;
	}

	case OMCI_MT_MIB_UPLOAD_NEXT: {
		u16 seq = get_unaligned_be16(&content[0]);

		if (seq < ctx->upload_count && ctx->upload_items) {
			struct omci_upload_item *it = &ctx->upload_items[seq];

			put_unaligned_be16(it->class_id, rc_out);
			put_unaligned_be16(it->entity_id, rc_out + 2);
			put_unaligned_be16(it->attr_mask, rc_out + 4);
			memcpy(rc_out + 6, it->data,
			       min_t(size_t, it->data_len, rsp_max - 6));
			if (extended)
				rsp_len = XPON_OMCI_EXT_HDR_LEN + 6 + it->data_len;
			if (seq + 1 == ctx->upload_count && !ctx->operational) {
				ctx->operational = true;
				became_op = true;
			}
		} else {
			*rc_out = OMCI_RC_PARAM_ERR;
		}
		break;
	}

	case OMCI_MT_CREATE: {
		const struct omci_me_class_desc *desc =
			omci_find_class_profile(ctx->profile_effective, class_id);
		struct omci_me_obj *obj = omci_mib_find(ctx, class_id, entity_id);

		if (obj && !obj->seeded) {
			if (ctx->profile_quirks & OMCI_OLT_QUIRK_ALLOW_SET_CREATE) {
				/* Profile explicitly allows overwrite on CREATE */
			} else if (omci_should_fake_result(ctx, class_id,
							   OMCI_RC_INST_EXISTS,
							   permissive, fake)) {
				omci_note_fake_response(ctx, mt, class_id,
							entity_id,
							OMCI_RC_INST_EXISTS,
							permissive, fake);
			} else {
				*rc_out = OMCI_RC_INST_EXISTS;
				break;
			}
		}
		if (!desc) {
			ctx->unsupported++;
			if (omci_should_fake_result(ctx, class_id,
						    OMCI_RC_UNKNOWN_ME,
						    permissive, fake)) {
				omci_note_fake_response(ctx, mt, class_id,
							entity_id,
							OMCI_RC_UNKNOWN_ME,
							permissive, fake);
			} else {
				*rc_out = OMCI_RC_UNKNOWN_ME;
				break;
			}
		}
		if (!obj) {
			obj = omci_mib_create_obj(ctx, class_id, entity_id);
			if (!obj) {
				*rc_out = OMCI_RC_PROC_ERR;
				break;
			}
		}
		obj->origin = OMCI_ME_ORIGIN_OLT;
		obj->seeded = false;
		omci_mib_apply_attrs(ctx, obj, 0xffff, content, content_len, true);
		omci_bump_sync(ctx);
		if (!ctx->operational) {
			ctx->operational = true;
			became_op = true;
		}
		*rc_out = OMCI_RC_OK;
		break;
	}

	case OMCI_MT_DELETE: {
		int ret = omci_mib_delete_obj(ctx, class_id, entity_id);

		if (ret == -ENOENT) {
			if (omci_should_fake_result(ctx, class_id,
						    OMCI_RC_UNKNOWN_INST,
						    permissive, fake)) {
				omci_note_fake_response(ctx, mt, class_id,
							entity_id,
							OMCI_RC_UNKNOWN_INST,
							permissive, fake);
				omci_bump_sync(ctx);
				*rc_out = OMCI_RC_OK;
			} else {
				*rc_out = OMCI_RC_UNKNOWN_INST;
			}
		} else {
			omci_bump_sync(ctx);
			*rc_out = OMCI_RC_OK;
		}
		break;
	}

	case OMCI_MT_SET: {
		const struct omci_me_class_desc *desc =
			omci_find_class_profile(ctx->profile_effective, class_id);
		u16 mask = get_unaligned_be16(&content[0]);
		struct omci_me_obj *obj = omci_mib_find(ctx, class_id, entity_id);

		if (!obj) {
			u8 orig_rc = desc ? OMCI_RC_UNKNOWN_INST :
					    OMCI_RC_UNKNOWN_ME;

			if (ctx->profile_quirks & OMCI_OLT_QUIRK_ALLOW_SET_CREATE) {
				obj = omci_mib_create_obj(ctx, class_id, entity_id);
			} else if (omci_should_fake_result(ctx, class_id, orig_rc,
							   permissive, fake)) {
				if (!desc)
					ctx->unsupported++;
				omci_note_fake_response(ctx, mt, class_id,
							entity_id, orig_rc,
							permissive, fake);
				obj = omci_mib_create_obj(ctx, class_id, entity_id);
			} else {
				if (!desc)
					ctx->unsupported++;
				*rc_out = orig_rc;
				break;
			}
		}
		if (!obj) {
			*rc_out = OMCI_RC_PROC_ERR;
			break;
		}
		if (!obj->seeded && obj->origin == OMCI_ME_ORIGIN_DEFAULT)
			obj->origin = OMCI_ME_ORIGIN_OLT;
		omci_mib_apply_attrs(ctx, obj, mask, content + 2,
				     content_len > 2 ? content_len - 2 : 0,
				     false);
		omci_bump_sync(ctx);
		if (!ctx->operational) {
			ctx->operational = true;
			became_op = true;
		}
		*rc_out = OMCI_RC_OK;
		break;
	}

	case OMCI_MT_GET:
	case OMCI_MT_GET_CURRENT_DATA: {
		const struct omci_me_class_desc *desc =
			omci_find_class_profile(ctx->profile_effective, class_id);
		u16 req_mask = get_unaligned_be16(&content[0]);
		struct omci_me_obj *obj = omci_mib_find(ctx, class_id, entity_id);
		u16 out_mask = 0;
		size_t out_len = 0;

		if (!obj) {
			u8 orig_rc = desc ? OMCI_RC_UNKNOWN_INST :
					    OMCI_RC_UNKNOWN_ME;

			if (!desc)
				ctx->unsupported++;
			if (class_id == OMCI_ME_SOFTWARE_IMAGE &&
			    entity_id >= 2) {
				/*
				 * Per ITU-T G.988, an ONU exposes two Software
				 * Image instances (0 and 1). Some OLTs (such
				 * as Genexis) probe instance 2 during
				 * discovery and expect OMCI_RC_ATTR_FAILED
				 * with the failed-attribute execution mask set.
				 */
				*rc_out = OMCI_RC_ATTR_FAILED;
				if (!extended)
					put_unaligned_be16(req_mask,
							   rc_out + 30);
			} else if (omci_should_fake_result(ctx, class_id,
							   orig_rc, permissive,
							   fake)) {
				omci_note_fake_response(ctx, mt, class_id,
							entity_id, orig_rc,
							permissive, fake);
				*rc_out = OMCI_RC_OK;
				put_unaligned_be16(req_mask, rc_out + 1);
				if (extended)
					rsp_len = XPON_OMCI_EXT_HDR_LEN + 3;
			} else {
				*rc_out = orig_rc;
			}
			break;
		}
		/* Baseline GET reserves bytes 36..39 for optional/exec masks (25B data max) */
		omci_mib_pack_attrs(ctx, obj, req_mask, rc_out + 3,
				    extended ? (rsp_max > 3 ? rsp_max - 3 : 0) : 25,
				    &out_mask, &out_len);
		if (req_mask && out_mask != req_mask && !extended) {
			/*
			 * ITU-T G.988 baseline Get response carries the
			 * failed-attribute execution mask at content offset 30
			 * (bytes 38..39) when any requested attribute could
			 * not be packed.
			 */
			*rc_out = OMCI_RC_ATTR_FAILED;
			put_unaligned_be16(out_mask, rc_out + 1);
			put_unaligned_be16(req_mask & ~out_mask, rc_out + 30);
		} else {
			*rc_out = OMCI_RC_OK;
			put_unaligned_be16(out_mask, rc_out + 1);
		}
		if (extended)
			rsp_len = XPON_OMCI_EXT_HDR_LEN + 3 + out_len;
		/*
		 * On reconnect to the same OLT (e.g. Nokia/ALCL), the OLT
		 * queries ME 2 (ONU-Data) mib_sync and skips MIB reset/CREATE
		 * if it still matches.  Re-apply cached GEM/VLAN rules to
		 * hardware and restore operational state here (after PLOAM
		 * Assign_Alloc-ID/Encrypted_Port-ID have already run).
		 */
		if (class_id == OMCI_ME_ONU_DATA && ctx->mib_sync &&
		    !ctx->operational) {
			omci_mib_replay_provisioning(ctx);
			ctx->operational = true;
			became_op = true;
		}
		break;
	}

	case OMCI_MT_GET_ALL_ALARMS:
		put_unaligned_be16(0, rc_out);
		if (extended)
			rsp_len = XPON_OMCI_EXT_HDR_LEN + 2;
		break;

	case OMCI_MT_SYNC_TIME:
		*rc_out = OMCI_RC_OK;
		rc_out[1] = 0;
		if (extended)
			rsp_len = XPON_OMCI_EXT_HDR_LEN + 2;
		break;

	case OMCI_MT_TEST: {
		const struct omci_me_class_desc *desc =
			omci_find_class_profile(ctx->profile_effective, class_id);
		struct omci_me_obj *obj = omci_mib_find(ctx, class_id, entity_id);
		u8 test_type = content_len ? content[0] : 0;

		if (!obj) {
			u8 orig_rc = desc ? OMCI_RC_UNKNOWN_INST :
					    OMCI_RC_UNKNOWN_ME;

			if (!desc)
				ctx->unsupported++;
			if (omci_should_fake_result(ctx, class_id, orig_rc,
						    permissive, fake)) {
				omci_note_fake_response(ctx, mt, class_id,
							entity_id, orig_rc,
							permissive, fake);
				*rc_out = OMCI_RC_OK;
			} else {
				*rc_out = orig_rc;
			}
			break;
		}

		if (class_id == OMCI_ME_ANI_G &&
		    test_type == OMCI_TEST_TYPE_SELF_TEST) {
			*rc_out = OMCI_RC_OK;
			send_ani_g_test_res = true;
			break;
		}

		ctx->unsupported++;
		if (omci_should_fake_result(ctx, class_id,
					    OMCI_RC_NOT_SUPPORTED,
					    permissive, fake)) {
			omci_note_fake_response(ctx, mt, class_id, entity_id,
						OMCI_RC_NOT_SUPPORTED,
						permissive, fake);
			*rc_out = OMCI_RC_OK;
		} else {
			*rc_out = OMCI_RC_NOT_SUPPORTED;
		}
		break;
	}

	case OMCI_MT_REBOOT:
		dev_warn(xpon->parent,
			 "xpon%u: OMCI Reboot requested (class=%u inst=0x%04x)\n",
			 xpon->id, class_id, entity_id);
		*rc_out = OMCI_RC_OK;
		break;

	default:
		ctx->unsupported++;
		if (omci_should_fake_result(ctx, class_id,
					    OMCI_RC_NOT_SUPPORTED,
					    permissive, fake)) {
			omci_note_fake_response(ctx, mt, class_id, entity_id,
						OMCI_RC_NOT_SUPPORTED,
						permissive, fake);
			*rc_out = OMCI_RC_OK;
		} else {
			*rc_out = OMCI_RC_NOT_SUPPORTED;
		}
		break;
	}

respond:
	if (mt != OMCI_MT_MIB_UPLOAD && mt != OMCI_MT_MIB_UPLOAD_NEXT &&
	    mt != OMCI_MT_GET_ALL_ALARMS && *rc_out != OMCI_RC_OK) {
		const struct omci_me_class_desc *err_desc =
			omci_find_class_profile(ctx->profile_effective, class_id);

		if (mt == OMCI_MT_CREATE || mt == OMCI_MT_SET ||
		    mt == OMCI_MT_DELETE)
			dev_warn_ratelimited(xpon->parent,
					     "xpon%u: OMCI error rsp: mt=%u class=%u(%s) inst=0x%04x rc=%u\n",
					     xpon->id, mt, class_id,
					     err_desc ? err_desc->name : "unknown",
					     entity_id, *rc_out);
		else
			dev_dbg(xpon->parent,
				"xpon%u: OMCI error rsp: mt=%u class=%u(%s) inst=0x%04x rc=%u\n",
				xpon->id, mt, class_id,
				err_desc ? err_desc->name : "unknown",
				entity_id, *rc_out);
	}

	if (extended) {
		size_t body_len = rsp_len - XPON_OMCI_EXT_HDR_LEN;

		put_unaligned_be16(body_len, &rsp[8]);
	}

	ctx->responses++;
	ctx->last_tid = tid;
	ctx->last_valid = true;
	ctx->last_rsp_len = rsp_len;
	memcpy(ctx->last_rsp, rsp, rsp_len);
	rsp_faked = ctx->last_faked;
	rsp_orig_rc = ctx->last_orig_rc;

	mutex_unlock(&ctx->lock);

	if (became_op)
		xpon_set_omci_operational(xpon, true);

	omci_send_pdu(ctx, rsp, rsp_len, port_id, extended,
		      rsp_faked, rsp_orig_rc);
	if (send_ani_g_test_res)
		omci_send_ani_g_test_result(ctx, tid, mt_byte, dev_id,
					    entity_id, port_id, extended);
	kfree(rsp);
	xpon_queue_event(xpon, XPON_EVENT_OMCI);
out_free:
	dev_kfree_skb_any(skb);
}

int xpon_omci_init(struct xpon_device *xpon)
{
	struct xpon_omci_ctx *ctx;
	int ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->xpon = xpon;
	ctx->veip_slot_effective = XPON_VEIP_SLOT_AUTO;
	ctx->veip_slot_detected = XPON_VEIP_SLOT_AUTO;
	mutex_init(&ctx->lock);
	xa_init(&ctx->mib);
	xpon->omci = ctx;

	ret = xpon_ctrl_init(&xpon->omci_chan, xpon, "omci", true,
			     omci_handle_rx);
	if (ret) {
		xpon->omci = NULL;
		kfree(ctx);
		return ret;
	}

	omci_mib_init_baseline(ctx);
	xpon_omci_profile_refresh(ctx);
	omci_mib_sync_ctc_extension(ctx);
	return 0;
}

void xpon_omci_cleanup(struct xpon_device *xpon)
{
	struct xpon_omci_ctx *ctx = xpon->omci;

	xpon_ctrl_cleanup(&xpon->omci_chan);
	if (!ctx)
		return;

	mutex_lock(&ctx->lock);
	omci_mib_clear(ctx);
	mutex_unlock(&ctx->lock);
	xa_destroy(&ctx->mib);

	xpon->omci = NULL;
	kfree(ctx);
}

void xpon_omci_channel_changed(struct xpon_device *xpon, u16 onu_id,
			       u16 gem_port_id, bool up)
{
	struct xpon_omci_ctx *ctx = xpon->omci;

	if (!ctx)
		return;

	mutex_lock(&ctx->lock);
	ctx->channel_up = up;
	ctx->onu_id = up ? onu_id : 0;
	ctx->omcc_gem_port = up ? gem_port_id : 0;
	ctx->last_valid = false;
	if (!up) {
		ctx->operational = false;
		ctx->veip_slot_detected = XPON_VEIP_SLOT_AUTO;
		omci_mib_sync_veip_slot(ctx);
	}
	mutex_unlock(&ctx->lock);

	if (!up)
		xpon_set_omci_operational(xpon, false);
	xpon_queue_event(xpon, XPON_EVENT_OMCI);
}

void xpon_omci_onu_type_changed(struct xpon_device *xpon)
{
	struct xpon_omci_ctx *ctx = xpon->omci;

	if (!ctx)
		return;

	mutex_lock(&ctx->lock);
	ctx->veip_slot_detected = XPON_VEIP_SLOT_AUTO;
	omci_mib_init_baseline(ctx);
	xpon_omci_profile_refresh(ctx);
	omci_mib_sync_ctc_extension(ctx);
	mutex_unlock(&ctx->lock);
	xpon_queue_event(xpon, XPON_EVENT_OMCI);
}

void xpon_omci_config_changed(struct xpon_device *xpon)
{
	struct xpon_omci_ctx *ctx = xpon->omci;

	if (!ctx)
		return;

	mutex_lock(&ctx->lock);
	xpon_omci_profile_refresh(ctx);
	omci_mib_refresh_identity(ctx);
	omci_mib_sync_ctc_extension(ctx);
	mutex_unlock(&ctx->lock);
	xpon_queue_event(xpon, XPON_EVENT_OMCI);
}

void xpon_omci_veip_slot_changed(struct xpon_device *xpon)
{
	struct xpon_omci_ctx *ctx = xpon->omci;

	if (!ctx)
		return;

	mutex_lock(&ctx->lock);
	ctx->veip_slot_detected = XPON_VEIP_SLOT_AUTO;
	omci_mib_sync_veip_slot(ctx);
	mutex_unlock(&ctx->lock);
	xpon_queue_event(xpon, XPON_EVENT_OMCI);
}

void xpon_omci_reconcile(struct xpon_device *xpon)
{
	struct xpon_omci_ctx *ctx = xpon->omci;

	if (!ctx)
		return;

	mutex_lock(&ctx->lock);
	if (ctx->channel_up && ctx->mib_sync)
		omci_mib_replay_provisioning(ctx);
	mutex_unlock(&ctx->lock);
}

void xpon_omci_get_status(struct xpon_device *xpon, struct xpon_omci_status *st)
{
	struct xpon_omci_ctx *ctx = xpon->omci;

	memset(st, 0, sizeof(*st));
	st->owner = READ_ONCE(xpon->omci_chan.owner);
	st->rx_packets = atomic64_read(&xpon->omci_chan.rx_packets);
	st->rx_bytes = atomic64_read(&xpon->omci_chan.rx_bytes);
	st->rx_dropped = atomic64_read(&xpon->omci_chan.rx_dropped);
	st->tx_packets = atomic64_read(&xpon->omci_chan.tx_packets);
	st->tx_bytes = atomic64_read(&xpon->omci_chan.tx_bytes);
	st->tx_errors = atomic64_read(&xpon->omci_chan.tx_errors);

	mutex_lock(&xpon->cfg_lock);
	st->profile_configured = xpon->cfg.olt_profile;
	st->veip_slot_configured = xpon->cfg.veip_slot;
	mutex_unlock(&xpon->cfg_lock);

	if (!ctx)
		return;

	mutex_lock(&ctx->lock);
	st->channel_up = ctx->channel_up;
	st->operational = ctx->operational;
	st->onu_id = ctx->onu_id;
	st->omcc_gem_port = ctx->omcc_gem_port;
	st->mib_sync = ctx->mib_sync;
	st->mib_objects = ctx->mib_objects;
	st->profile_effective = ctx->profile_effective;
	st->profile_quirks = ctx->profile_quirks;
	st->veip_slot_effective = ctx->veip_slot_effective;
	st->olt_g = ctx->olt_g;
	st->responses = ctx->responses;
	st->duplicates = ctx->duplicates;
	st->unsupported = ctx->unsupported;
	st->fake_responses = ctx->fake_responses;
	mutex_unlock(&ctx->lock);
}

int xpon_omci_send_dying_gasp(struct xpon_device *xpon)
{
	struct xpon_omci_ctx *ctx = xpon->omci;
	u8 pdu[XPON_OMCI_BASELINE_NO_MIC_LEN] = {};
	u16 omcc_gem_port;
	bool up;

	if (!ctx)
		return -ENETDOWN;

	mutex_lock(&ctx->lock);
	up = ctx->channel_up;
	omcc_gem_port = ctx->omcc_gem_port;
	mutex_unlock(&ctx->lock);

	if (!up)
		return -ENETDOWN;

	/* Autonomous ONU-G Alarm notification (TID=0, MT=16, ME=256/0) */
	put_unaligned_be16(0, &pdu[0]);
	pdu[2] = OMCI_MT_ALARM;
	pdu[3] = XPON_OMCI_BASELINE_DEV_ID;
	put_unaligned_be16(OMCI_ME_ONU_G, &pdu[4]);
	put_unaligned_be16(0, &pdu[6]);
	pdu[8] = BIT(0); /* alarm 7, dying gasp: alarm 0 is the top bit (G.988 9.1.1) */
	pdu[43] = 0x28;

	omci_send_pdu(ctx, pdu, sizeof(pdu), omcc_gem_port, false, false, 0);
	return 0;
}

int xpon_omci_ctl_cmd(struct xpon_device *xpon, const char *cmd)
{
	if (!strncmp(cmd, "mib_reset", 9)) {
		xpon_omci_mib_reset(xpon);
		return 0;
	}
	if (!strncmp(cmd, "dying_gasp", 10))
		return xpon_omci_send_dying_gasp(xpon);
	if (!strncmp(cmd, "refresh_profile", 15)) {
		if (xpon->omci) {
			mutex_lock(&xpon->omci->lock);
			xpon_omci_profile_refresh(xpon->omci);
			mutex_unlock(&xpon->omci->lock);
		}
		return 0;
	}
	return -EINVAL;
}
