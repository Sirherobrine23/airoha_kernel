// SPDX-License-Identifier: GPL-2.0-only
/*
 * China Telecom (CTC 2.1 / 3.0) extended OAM:
 *  - Discovery negotiation, LOID authentication with timeout/gate
 *  - Triple-churning (3B/9B) and AES-128 (16B) key exchange
 *  - DBA threshold GET/SET (queue_bitmap / report_mode)
 *  - Variable GET/SET: identity, optical DDM, Holdover, TxPowerSupplyControl,
 *    VLAN, Multicast, SLA/Policing/Queue QoS, PM counters, Alarms, Reset/AutoNeg
 */

#include <linux/bob.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/netdevice.h>
#include <linux/random.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "internal.h"

static const u8 ctc_oui[3] = { 0x11, 0x11, 0x11 };

#define CTC_VAR_REQ			0x01
#define CTC_VAR_RSP			0x02
#define CTC_SET_REQ			0x03
#define CTC_SET_RSP			0x04
#define CTC_AUTH			0x05
#define CTC_CHURNING			0x09
#define CTC_DBA				0x0a

#define CTC_STD_ATTR			0x07
#define CTC_STD_ACTION			0x09
#define CTC_EXT_ATTR			0xc7
#define CTC_EXT_ACTION			0xc9
#define CTC_OBJECT_V1			0x36
#define CTC_OBJECT_V2			0x37

#define CTC_OBJ_PORT			0x0001
#define CTC_OBJ_LLID			0x0003
#define CTC_OBJ_PON_IF			0x0004
#define CTC_OBJ_ONU			0xffff

/* Standard 0x07 attributes & 0x09 actions */
#define CTC_LEAF_PHY_ADMIN		0x0025
#define CTC_LEAF_FEC_ABILITY		0x0139
#define CTC_LEAF_FEC_MODE		0x013a
#define CTC_LEAF_PHY_CONTROL		0x0005
#define CTC_LEAF_AUTONEG_RESTART	0x000b

/* Extended 0xC7 attributes */
#define CTC_LEAF_ONU_SN			0x0001
#define CTC_LEAF_FW_VER			0x0002
#define CTC_LEAF_CHIPSET_ID		0x0003
#define CTC_LEAF_ONU_CAP1		0x0004
#define CTC_LEAF_OPTICAL_DDM		0x0005
#define CTC_LEAF_SERVICE_SLA		0x0006
#define CTC_LEAF_ONU_CAP2		0x0007
#define CTC_LEAF_HOLDOVER		0x0008
#define CTC_LEAF_ONU_CAP3		0x000c
#define CTC_LEAF_ETH_LINK		0x0011
#define CTC_LEAF_ETH_US_POLICING	0x0013
#define CTC_LEAF_ETH_DS_RATELIMIT	0x0016
#define CTC_LEAF_VLAN			0x0021
#define CTC_LEAF_CLASS_MARKING		0x0031
#define CTC_LEAF_ADD_DEL_MC_VLAN	0x0041
#define CTC_LEAF_MC_TAG_OPER		0x0042
#define CTC_LEAF_MC_SWITCH		0x0043
#define CTC_LEAF_MC_CONTROL		0x0044
#define CTC_LEAF_GROUP_NUM_MAX		0x0045
#define CTC_LEAF_FAST_LEAVE_ABILITY	0x0046
#define CTC_LEAF_FAST_LEAVE_STATE	0x0047
#define CTC_LEAF_LLID_QUEUE_V3		0x0051
#define CTC_LEAF_LLID_QUEUE_V2		0x0071
#define CTC_LEAF_ALARM_ADMIN_STATE	0x0081
#define CTC_LEAF_ALARM_THRESHOLD	0x0082
#define CTC_LEAF_TX_POWER_CTRL		0x00a1
#define CTC_LEAF_PM_STATUS		0x00b1
#define CTC_LEAF_PM_CURRENT		0x00b2
#define CTC_LEAF_PM_HISTORY		0x00b3

/* Extended 0xC9 actions */
#define CTC_LEAF_RESET_ONU		0x0001
#define CTC_LEAF_FAST_LEAVE_CTRL	0x0048

#define CTC_PORT_ALL_V1			0x00ff
#define CTC_PORT_ALL_V2			0xffff

#define CTC_SET_OK			0x80
#define CTC_BAD_PARAMETER		0x86
#define CTC_NO_RESOURCE			0x87

#define CTC_VLAN_TRANSPARENT		0x00
#define CTC_VLAN_TAG			0x01
#define CTC_VLAN_TRANSLATION		0x02
#define CTC_VLAN_N1_AGG			0x03
#define CTC_VLAN_TRUNK			0x04

#define CTC_ACTION_DEL			0x00
#define CTC_ACTION_ADD			0x01
#define CTC_ACTION_CLEAR		0x02
#define CTC_ACTION_LIST			0x03

#define CTC_MC_TAG_NO_STRIP		0x00
#define CTC_MC_TAG_STRIP		0x01
#define CTC_MC_TAG_SWITCH		0x02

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

void xpon_oam_ctc_reset_link(struct oam_link_ctx *lc)
{
	lc->loid_authenticated = false;
	lc->auth_pending = false;
	lc->auth_failed = false;
	lc->auth_failure_code = 0;
	lc->auth_ops_seen = 0;
	lc->sla_active = false;
	lc->sla_services_num = 0;
	lc->queue_count = 0;
}

void xpon_oam_ctc_auth_timeout(struct work_struct *work)
{
	struct oam_link_ctx *lc =
		container_of(work, struct oam_link_ctx, auth_timeout_work.work);
	struct xpon_oam_ctx *ctx = lc->ctx;

	if (!ctx)
		return;

	mutex_lock(&ctx->lock);
	if (!lc->up || !lc->auth_pending) {
		mutex_unlock(&ctx->lock);
		return;
	}
	lc->auth_pending = false;
	lc->loid_authenticated = false;
	mutex_unlock(&ctx->lock);

	xpon_queue_event(ctx->xpon, XPON_EVENT_OAM);
}

static void ctc_set_tx_power(struct xpon_device *xpon, bool enable)
{
	struct xpon_phy *phy;
	struct bob_device *bob;
	unsigned long flags;
	bool rogue;

	mutex_lock(&xpon->mode_lock);
	spin_lock_irqsave(&xpon->state_lock, flags);
	rogue = xpon->state.rogue_onu;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (enable && (rogue || !xpon->hw_started)) {
		mutex_unlock(&xpon->mode_lock);
		return;
	}

	phy = xpon_get_phy_ref(xpon);
	bob = xpon_get_active_bob_ref(xpon);
	if (enable) {
		if (bob)
			bob_tx_enable(bob, true);
		if (phy)
			xpon_phy_set_tx_enable(phy, true);
	} else {
		if (phy)
			xpon_phy_set_tx_enable(phy, false);
		if (bob)
			bob_tx_enable(bob, false);
	}
	xpon_phy_put(phy);
	bob_put(bob);
	mutex_unlock(&xpon->mode_lock);
}

void xpon_oam_ctc_tx_power_work(struct work_struct *work)
{
	struct xpon_oam_ctx *ctx =
		container_of(work, struct xpon_oam_ctx, tx_power_work.work);

	ctc_set_tx_power(ctx->xpon, true);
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
	struct oam_link_ctx *lc = &ctx->links[link_id - 1];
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
		mutex_lock(&ctx->lock);
		if (!lc->up) {
			mutex_unlock(&ctx->lock);
			return;
		}
		lc->auth_pending = true;
		lc->auth_failed = false;
		lc->auth_ops_seen = 0;
		mod_delayed_work(system_wq, &lc->auth_timeout_work,
				 msecs_to_jiffies(OAM_AUTH_TIMEOUT_MS));
		mutex_unlock(&ctx->lock);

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
		cancel_delayed_work_sync(&lc->auth_timeout_work);
		mutex_lock(&ctx->lock);
		if (!lc->up) {
			mutex_unlock(&ctx->lock);
			return;
		}
		lc->auth_pending = false;
		if (data[0] == 3) {
			lc->loid_authenticated = true;
			lc->auth_failed = false;
			lc->auth_failure_code = 0;
		} else {
			lc->loid_authenticated = false;
			lc->auth_failed = true;
			lc->auth_failure_code = data[3];
		}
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
	u8 rsp[22] = { 0x11, 0x11, 0x11, CTC_CHURNING, 1 };
	size_t key_len;
	u32 generation;
	int ret;

	if (len < 2 || data[0] != 0 || data[1] > 1 || !xpon->ops->set_llid_key)
		return;
	xpon_device_get_mode(xpon, &mode);
	if (len >= 3 && data[2] == 16) {
		if (!(xpon->limits.capabilities & XPON_MAC_CAP_AES128))
			return;
		key_len = 16;
	} else {
		key_len = mode.tech == XPON_TECH_XEPON ? 9 : 3;
	}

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

static void ctc_decode_tag(u32 tag, __be16 *tpid, u16 *vid, u8 *pcp)
{
	*tpid = cpu_to_be16((tag >> 16) ? (tag >> 16) : ETH_P_8021Q);
	*pcp = (tag >> 13) & 0x7;
	*vid = tag & 0xfff;
}

static void ctc_fill_match_tag(struct xpon_vlan_match *m, u32 tag,
			       bool match_pcp)
{
	__be16 tpid;
	u16 vid;
	u8 pcp;

	ctc_decode_tag(tag, &tpid, &vid, &pcp);
	memset(m, 0, sizeof(*m));
	m->tag_count = 1;
	m->outer_tpid_mode = (tpid == cpu_to_be16(ETH_P_8021Q)) ?
			     XPON_TPID_MATCH_8100 : XPON_TPID_MATCH_CUSTOM;
	m->outer_tpid = tpid;
	m->outer_vid = vid;
	m->outer_pcp = match_pcp ? pcp : XPON_PCP_ANY;
	m->inner_vid = XPON_VID_ANY;
	m->inner_pcp = XPON_PCP_ANY;
}

static void ctc_fill_action_push(struct xpon_vlan_action *a, u32 tag,
				 u8 pop_tags)
{
	__be16 tpid;
	u16 vid;
	u8 pcp;

	ctc_decode_tag(tag, &tpid, &vid, &pcp);
	memset(a, 0, sizeof(*a));
	a->pop_tags = pop_tags;
	a->push_outer = true;
	a->new_outer_tpid_mode = (tpid == cpu_to_be16(ETH_P_8021Q)) ?
				 XPON_TPID_ACT_8100 : XPON_TPID_ACT_CUSTOM;
	a->new_outer_tpid = tpid;
	a->new_outer_vid_mode = XPON_VID_ACT_VALUE;
	a->new_outer_vid = vid;
	a->new_outer_pcp_mode = XPON_PCP_ACT_VALUE;
	a->new_outer_pcp = pcp;
	a->new_outer_dei = XPON_DEI_ACT_SET_0;
}

static u8 ctc_apply_class_marking(struct xpon_device *xpon, u16 uni,
				  const u8 *value, size_t len)
{
	u8 act, num, i;
	size_t off = 2;

	if (len < 1)
		return CTC_BAD_PARAMETER;
	act = value[0];
	if (act == CTC_ACTION_CLEAR) {
		xpon_epon_cls_clear_uni(xpon, uni);
		return CTC_SET_OK;
	}
	if (len < 2)
		return CTC_BAD_PARAMETER;
	num = value[1];
	if (act == CTC_ACTION_DEL) {
		xpon_epon_cls_clear_uni(xpon, uni);
		return CTC_SET_OK;
	}
	if (act != CTC_ACTION_ADD)
		return CTC_BAD_PARAMETER;

	for (i = 0; i < num; i++) {
		struct xpon_epon_cls_rule cls = {};
		u8 prec, rlen, q, pcp_mark, n_match, j;
		size_t entry_end;

		if (len - off < 2)
			return CTC_BAD_PARAMETER;
		prec = value[off++];
		rlen = value[off++];
		if (rlen < 3 || len - off < rlen)
			return CTC_BAD_PARAMETER;
		entry_end = off + rlen;
		q = value[off++];
		pcp_mark = value[off++];
		n_match = value[off++];
		if (n_match > XPON_MAX_CLS_MATCHES ||
		    entry_end - off < (size_t)n_match * 8)
			return CTC_BAD_PARAMETER;

		cls.uni_id = uni;
		cls.llid = XPON_WIRE_ID_ANY;
		cls.precedence = prec;
		cls.queue = min_t(u8, q, 7);
		cls.pcp = (pcp_mark < 8) ? pcp_mark : XPON_PCP_PRESERVE;

		for (j = 0; j < n_match; j++) {
			struct xpon_match_entry *me = &cls.matches[cls.match_count];
			u8 field = value[off];
			const u8 *val = &value[off + 1];
			u8 op = value[off + 7];

			off += 8;
			switch (op) {
			case 0: me->op = XPON_MATCH_OP_NEVER; break;
			case 1: me->op = XPON_MATCH_OP_EQ; break;
			case 2: me->op = XPON_MATCH_OP_NEQ; break;
			case 3: me->op = XPON_MATCH_OP_LT; break;
			case 4: me->op = XPON_MATCH_OP_GT; break;
			case 5: me->op = XPON_MATCH_OP_EXISTS; break;
			case 6: me->op = XPON_MATCH_OP_NOT_EXIST; break;
			case 7: me->op = XPON_MATCH_OP_ALWAYS; break;
			default: return CTC_BAD_PARAMETER;
			}
			switch (field) {
			case 0x00:
				me->field = XPON_MATCH_DMAC;
				memcpy(me->mac, val, ETH_ALEN);
				break;
			case 0x01:
				me->field = XPON_MATCH_SMAC;
				memcpy(me->mac, val, ETH_ALEN);
				break;
			case 0x02:
				me->field = XPON_MATCH_OUTER_PCP;
				me->v8 = val[5] & 0x7;
				break;
			case 0x03:
				me->field = XPON_MATCH_OUTER_VID;
				me->v16 = get_unaligned_be16(&val[4]) & 0xfff;
				break;
			case 0x04:
				me->field = XPON_MATCH_ETHERTYPE;
				me->be16 = cpu_to_be16(get_unaligned_be16(&val[4]));
				break;
			case 0x05:
				me->field = XPON_MATCH_DIP4;
				memcpy(&me->ip4, &val[2], 4);
				break;
			case 0x06:
				me->field = XPON_MATCH_SIP4;
				memcpy(&me->ip4, &val[2], 4);
				break;
			case 0x07:
				me->field = XPON_MATCH_IP_PROTO;
				me->v8 = val[5];
				break;
			case 0x08:
				me->field = XPON_MATCH_DSCP4;
				me->v8 = val[5] & 0x3f;
				break;
			case 0x09:
				me->field = XPON_MATCH_DSCP6;
				me->v8 = val[5] & 0x3f;
				break;
			case 0x0a:
				me->field = XPON_MATCH_SPORT;
				me->be16 = cpu_to_be16(get_unaligned_be16(&val[4]));
				break;
			case 0x0b:
				me->field = XPON_MATCH_DPORT;
				me->be16 = cpu_to_be16(get_unaligned_be16(&val[4]));
				break;
			case 0x0c:
				me->field = XPON_MATCH_IP_VER;
				me->v8 = val[5];
				break;
			case 0x0d:
				me->field = XPON_MATCH_FLOWLABEL;
				me->v32 = ((u32)val[3] << 16) |
					  ((u32)val[4] << 8) | val[5];
				break;
			default:
				continue;
			}
			cls.match_count++;
		}
		off = entry_end;
		xpon_epon_cls_add(xpon, &cls, NULL);
	}
	return CTC_SET_OK;
}

static void ctc_clear_uni_vlan_rules(struct xpon_oam_ctx *ctx,
				     struct oam_uni_cfg *uc)
{
	u32 ids[ARRAY_SIZE(uc->applied_rule_ids)];
	u8 i, cnt;

	mutex_lock(&ctx->lock);
	cnt = min_t(u8, uc->applied_rule_count, ARRAY_SIZE(ids));
	for (i = 0; i < cnt; i++) {
		ids[i] = uc->applied_rule_ids[i];
		uc->applied_rule_ids[i] = 0;
	}
	uc->applied_rule_count = 0;
	mutex_unlock(&ctx->lock);

	for (i = 0; i < cnt; i++) {
		if (ids[i])
			xpon_rule_delete(ctx->xpon, ids[i]);
	}
}

static void ctc_clear_uni_mc_rules(struct xpon_oam_ctx *ctx,
				   struct oam_uni_cfg *uc)
{
	u32 ids[ARRAY_SIZE(uc->mc_rule_ids)];
	u8 i, cnt;

	mutex_lock(&ctx->lock);
	cnt = min_t(u8, uc->mc_rule_count, ARRAY_SIZE(ids));
	for (i = 0; i < cnt; i++) {
		ids[i] = uc->mc_rule_ids[i];
		uc->mc_rule_ids[i] = 0;
	}
	uc->mc_rule_count = 0;
	mutex_unlock(&ctx->lock);

	for (i = 0; i < cnt; i++) {
		if (ids[i])
			xpon_rule_delete(ctx->xpon, ids[i]);
	}
}

static u32 ctc_next_oam_rule_id(struct xpon_device *xpon)
{
	u32 id;

	mutex_lock(&xpon->prov_lock);
	id = ++xpon->next_rule_id;
	if (!id)
		id = ++xpon->next_rule_id;
	mutex_unlock(&xpon->prov_lock);
	return id;
}

static u8 ctc_apply_vlan_uni(struct xpon_oam_ctx *ctx, u16 link_id, u16 uni,
			     u8 mode, const u8 *value, size_t len)
{
	struct xpon_device *xpon = ctx->xpon;
	struct oam_uni_cfg *uc;
	struct xpon_rule rule = {};
	u32 new_ids[OAM_MAX_VLAN_RULES * 2 + 2] = {};
	u32 old_tags[OAM_MAX_VLAN_RULES] = {};
	u32 new_tags[OAM_MAX_VLAN_RULES] = {};
	u32 def_tag = 0;
	u16 wire_id = link_id;
	u8 i, n = 0, new_cnt = 0;

	if (!uni || uni > XPON_MAX_UNIS)
		return CTC_BAD_PARAMETER;

	if (mode != CTC_VLAN_TRANSPARENT && len < 5)
		return CTC_BAD_PARAMETER;
	if (mode != CTC_VLAN_TRANSPARENT && mode != CTC_VLAN_TAG &&
	    mode != CTC_VLAN_TRANSLATION && mode != CTC_VLAN_N1_AGG &&
	    mode != CTC_VLAN_TRUNK)
		return CTC_NO_RESOURCE;

	mutex_lock(&xpon->prov_lock);
	if (link_id >= 1 && link_id <= OAM_MAX_LINKS &&
	    xpon->llids[link_id - 1].llid)
		wire_id = xpon->llids[link_id - 1].llid;
	mutex_unlock(&xpon->prov_lock);

	uc = &ctx->unis[uni - 1];
	xpon_rule_batch_begin(xpon);
	ctc_clear_uni_vlan_rules(ctx, uc);

	if (mode == CTC_VLAN_TRANSPARENT) {
		xpon_rule_batch_commit(xpon);
		mutex_lock(&ctx->lock);
		uc->vlan_mode = mode;
		uc->vlan_def_tag = 0;
		uc->vlan_rule_count = 0;
		mutex_unlock(&ctx->lock);
		return CTC_SET_OK;
	}

	def_tag = get_unaligned_be32(&value[1]);

	rule.origin = XPON_UAPI_RULE_OAM;
	rule.uni_id = uni;
	rule.ani_id = XPON_ANI_ANY;
	rule.wire_id = wire_id;
	rule.priority = 100;

	if (mode == CTC_VLAN_TAG) {
		/* US untagged -> push default tag */
		memset(&rule.match, 0, sizeof(rule.match));
		rule.match.tag_count = 0;
		rule.match.outer_vid = XPON_VID_ANY;
		rule.match.outer_pcp = XPON_PCP_ANY;
		rule.match.inner_vid = XPON_VID_ANY;
		rule.match.inner_pcp = XPON_PCP_ANY;
		ctc_fill_action_push(&rule.action, def_tag, 0);
		rule.dir = XPON_UAPI_RULE_UPSTREAM;
		rule.id = ctc_next_oam_rule_id(xpon);
		if (!xpon_rule_apply(xpon, &rule) && new_cnt < ARRAY_SIZE(new_ids))
			new_ids[new_cnt++] = rule.id;

		/* DS matching default tag -> pop tag */
		ctc_fill_match_tag(&rule.match, def_tag, false);
		memset(&rule.action, 0, sizeof(rule.action));
		rule.action.pop_tags = 1;
		rule.dir = XPON_UAPI_RULE_DOWNSTREAM;
		rule.id = ctc_next_oam_rule_id(xpon);
		if (!xpon_rule_apply(xpon, &rule) && new_cnt < ARRAY_SIZE(new_ids))
			new_ids[new_cnt++] = rule.id;
	} else if (mode == CTC_VLAN_TRANSLATION) {
		n = min_t(size_t, (len - 5) / 8, OAM_MAX_VLAN_RULES);
		for (i = 0; i < n; i++) {
			u32 old_tag = get_unaligned_be32(&value[5 + i * 8]);
			u32 new_tag = get_unaligned_be32(&value[5 + i * 8 + 4]);

			old_tags[i] = old_tag;
			new_tags[i] = new_tag;

			/* US: old_vid -> new_vid */
			ctc_fill_match_tag(&rule.match, old_tag, false);
			ctc_fill_action_push(&rule.action, new_tag, 1);
			rule.dir = XPON_UAPI_RULE_UPSTREAM;
			rule.id = ctc_next_oam_rule_id(xpon);
			if (!xpon_rule_apply(xpon, &rule) &&
			    new_cnt < ARRAY_SIZE(new_ids))
				new_ids[new_cnt++] = rule.id;

			/* DS: new_vid -> old_vid */
			ctc_fill_match_tag(&rule.match, new_tag, false);
			ctc_fill_action_push(&rule.action, old_tag, 1);
			rule.dir = XPON_UAPI_RULE_DOWNSTREAM;
			rule.id = ctc_next_oam_rule_id(xpon);
			if (!xpon_rule_apply(xpon, &rule) &&
			    new_cnt < ARRAY_SIZE(new_ids))
				new_ids[new_cnt++] = rule.id;
		}
	} else if (mode == CTC_VLAN_N1_AGG) {
		size_t off = 5;
		u16 n_agg, t;

		if (len < 7) {
			xpon_rule_batch_commit(xpon);
			return CTC_BAD_PARAMETER;
		}
		n_agg = get_unaligned_be16(&value[off]);
		off += 2;
		for (t = 0; t < n_agg; t++) {
			u16 n_entries, j;
			u32 target_tag, first_agg = 0;

			if (len - off < 6)
				break;
			n_entries = get_unaligned_be16(&value[off]);
			target_tag = get_unaligned_be32(&value[off + 2]);
			off += 6;
			for (j = 0; j < n_entries; j++) {
				u32 agg_tag;

				if (len - off < 4)
					break;
				agg_tag = get_unaligned_be32(&value[off]);
				off += 4;
				if (!j)
					first_agg = agg_tag;
				if (n < OAM_MAX_VLAN_RULES) {
					old_tags[n] = agg_tag;
					new_tags[n] = target_tag;
					n++;
				}
				/* US: agg_tag -> target_tag */
				ctc_fill_match_tag(&rule.match, agg_tag, false);
				ctc_fill_action_push(&rule.action, target_tag, 1);
				rule.dir = XPON_UAPI_RULE_UPSTREAM;
				rule.id = ctc_next_oam_rule_id(xpon);
				if (!xpon_rule_apply(xpon, &rule) &&
				    new_cnt < ARRAY_SIZE(new_ids))
					new_ids[new_cnt++] = rule.id;
			}
			if (n_entries && first_agg) {
				/* DS: target_tag -> first_agg */
				ctc_fill_match_tag(&rule.match, target_tag, false);
				ctc_fill_action_push(&rule.action, first_agg, 1);
				rule.dir = XPON_UAPI_RULE_DOWNSTREAM;
				rule.id = ctc_next_oam_rule_id(xpon);
				if (!xpon_rule_apply(xpon, &rule) &&
				    new_cnt < ARRAY_SIZE(new_ids))
					new_ids[new_cnt++] = rule.id;
			}
		}
	} else if (mode == CTC_VLAN_TRUNK) {
		/* Untagged default tag handling in trunk mode */
		if (def_tag & 0xfff) {
			memset(&rule.match, 0, sizeof(rule.match));
			rule.match.tag_count = 0;
			rule.match.outer_vid = XPON_VID_ANY;
			rule.match.outer_pcp = XPON_PCP_ANY;
			rule.match.inner_vid = XPON_VID_ANY;
			rule.match.inner_pcp = XPON_PCP_ANY;
			ctc_fill_action_push(&rule.action, def_tag, 0);
			rule.dir = XPON_UAPI_RULE_UPSTREAM;
			rule.id = ctc_next_oam_rule_id(xpon);
			if (!xpon_rule_apply(xpon, &rule) &&
			    new_cnt < ARRAY_SIZE(new_ids))
				new_ids[new_cnt++] = rule.id;

			ctc_fill_match_tag(&rule.match, def_tag, false);
			memset(&rule.action, 0, sizeof(rule.action));
			rule.action.pop_tags = 1;
			rule.dir = XPON_UAPI_RULE_DOWNSTREAM;
			rule.id = ctc_next_oam_rule_id(xpon);
			if (!xpon_rule_apply(xpon, &rule) &&
			    new_cnt < ARRAY_SIZE(new_ids))
				new_ids[new_cnt++] = rule.id;
		}
		n = min_t(size_t, (len - 5) / 4, OAM_MAX_VLAN_RULES);
		for (i = 0; i < n; i++) {
			u32 trunk_tag = get_unaligned_be32(&value[5 + i * 4]);

			old_tags[i] = trunk_tag;
			ctc_fill_match_tag(&rule.match, trunk_tag, false);
			memset(&rule.action, 0, sizeof(rule.action));
			rule.dir = XPON_UAPI_RULE_BIDIR;
			rule.id = ctc_next_oam_rule_id(xpon);
			if (!xpon_rule_apply(xpon, &rule) &&
			    new_cnt < ARRAY_SIZE(new_ids))
				new_ids[new_cnt++] = rule.id;
		}
	}

	xpon_rule_batch_commit(xpon);

	mutex_lock(&ctx->lock);
	uc->vlan_mode = mode;
	uc->vlan_def_tag = def_tag;
	uc->vlan_rule_count = n;
	memcpy(uc->vlan_old_tags, old_tags, sizeof(old_tags));
	memcpy(uc->vlan_new_tags, new_tags, sizeof(new_tags));
	memcpy(uc->applied_rule_ids, new_ids, sizeof(new_ids));
	uc->applied_rule_count = new_cnt;
	mutex_unlock(&ctx->lock);
	return CTC_SET_OK;
}

static u8 ctc_apply_tcont_qos(struct xpon_oam_ctx *ctx, struct oam_link_ctx *lc,
			      u16 link_id)
{
	struct xpon_device *xpon = ctx->xpon;
	struct xpon_tcont_qos qos = {};
	struct xpon_llid_queue_cfg lq = {};
	bool apply_lq = false;
	u8 i;

	mutex_lock(&xpon->prov_lock);
	qos.hw_slot = (link_id >= 1 && link_id <= OAM_MAX_LINKS) ?
		      xpon->llids[link_id - 1].hw_channel : 0;
	mutex_unlock(&xpon->prov_lock);

	mutex_lock(&ctx->lock);
	if (lc->sla_active) {
		u64 cir_kbps = 0, pir_kbps = 0;
		u8 sp_mask = 0;

		if (lc->sla_sched_scheme == 1)
			qos.mode = XPON_QOS_SCHED_WRR;
		else if (lc->sla_sched_scheme == 2)
			qos.mode = XPON_QOS_SCHED_SP_WRR;
		else
			qos.mode = XPON_QOS_SCHED_SP;
		for (i = 0; i < lc->sla_services_num && i < 8; i++) {
			const struct oam_sla_service *s = &lc->sla_services[i];
			u8 q = min_t(u8, s->queue_num, 7);
			u64 cir_u = (u64)s->fixed_bw + s->guaranteed_bw;
			u64 pir_u = cir_u + s->best_effort_bw;

			qos.weights[q] = s->wrr_weight;
			if (qos.mode == XPON_QOS_SCHED_SP_WRR &&
			    s->wrr_weight >= lc->sla_high_pri_bound)
				sp_mask |= BIT(q);
			cir_kbps += cir_u * 256ULL;
			pir_kbps += pir_u * 256ULL;
		}
		if (qos.mode == XPON_QOS_SCHED_SP_WRR)
			qos.sp_queues = min_t(u8, hweight8(sp_mask), 7);
		qos.cir_kbps = min_t(u64, cir_kbps, U32_MAX);
		qos.pir_kbps = min_t(u64, pir_kbps, U32_MAX);
		qos.cbs_bytes = cir_kbps ? min_t(u64, cir_kbps * 16ULL, U32_MAX) : 0;
		qos.pbs_bytes = pir_kbps ? min_t(u64, pir_kbps * 32ULL, U32_MAX) : 0;
	} else if (lc->queue_count) {
		lq.link_id = link_id;
		lq.sched_mode = XPON_QOS_SCHED_WRR;
		lq.num_queues = min_t(u8, lc->queue_count, XPON_MAX_LLID_QUEUES);
		apply_lq = true;

		qos.mode = XPON_QOS_SCHED_WRR;
		for (i = 0; i < 8; i++) {
			qos.weights[i] = min_t(u16, lc->queue_weights[i], 255);
			if (i < lq.num_queues) {
				lq.queues[i].pri_queue = i;
				lq.queues[i].hw_queue = i;
				lq.queues[i].weight = qos.weights[i];
			}
		}
	}
	mutex_unlock(&ctx->lock);

	if (apply_lq)
		xpon_llid_queue_set(xpon, &lq);

	if (xpon_tcont_set_qos(xpon, &qos) == -EOPNOTSUPP)
		return CTC_SET_OK;
	return CTC_SET_OK;
}

static void ctc_fill_pm_counters(struct xpon_device *xpon, u16 uni,
				 bool is_pon, u8 *out)
{
	u64 ds_octets = 0, us_octets = 0, ds_pkts = 0, us_pkts = 0;
	u64 ds_crc = 0, us_crc = 0, ds_drop = 0, us_drop = 0;
	u64 ds_err = 0, us_err = 0, ds_mc = 0, us_mc = 0;
	u64 ds_bc = 0, us_bc = 0;

	if (is_pon) {
		struct xpon_port_stats st = {};
		struct xpon_hw_status hw = {};

		if (xpon->ops->get_llid_stats &&
		    !xpon->ops->get_llid_stats(xpon, 1, &st)) {
			ds_pkts = st.rx_packets;
			ds_octets = st.rx_bytes;
			us_pkts = st.tx_packets;
			us_octets = st.tx_bytes;
		}
		if (xpon->ops->get_hw_status &&
		    !xpon->ops->get_hw_status(xpon, &hw))
			ds_crc = hw.rx_crc_errors;
	} else if (uni >= 1 && uni <= xpon->uni_count) {
		struct net_device *dev = xpon_uni_get_netdev(xpon, uni);

		if (dev) {
			struct rtnl_link_stats64 ks = {};

			dev_get_stats(dev, &ks);
			/* On UNI ports, RX is upstream and TX is downstream. */
			us_octets = ks.rx_bytes;
			ds_octets = ks.tx_bytes;
			us_pkts = ks.rx_packets;
			ds_pkts = ks.tx_packets;
			us_crc = ks.rx_crc_errors;
			us_drop = ks.rx_dropped;
			ds_drop = ks.tx_dropped;
			us_err = ks.rx_errors;
			ds_err = ks.tx_errors;
			us_mc = ks.multicast;
			dev_put(dev);
		}
	}

	memset(out, 0, 304);
	/* 38 x 64-bit BE counters per CTC 3.0 PerformanceMonitorData */
	put_unaligned_be64(ds_drop, &out[0 * 8]);   /* dsDropEvents */
	put_unaligned_be64(us_drop, &out[1 * 8]);   /* usDropEvents */
	put_unaligned_be64(ds_octets, &out[2 * 8]); /* dsOctets */
	put_unaligned_be64(us_octets, &out[3 * 8]); /* usOctets */
	put_unaligned_be64(ds_pkts, &out[4 * 8]);   /* dsFrames */
	put_unaligned_be64(us_pkts, &out[5 * 8]);   /* usFrames */
	put_unaligned_be64(ds_bc, &out[6 * 8]);     /* dsBroadcastFrames */
	put_unaligned_be64(us_bc, &out[7 * 8]);     /* usBroadcastFrames */
	put_unaligned_be64(ds_mc, &out[8 * 8]);     /* dsMulticastFrames */
	put_unaligned_be64(us_mc, &out[9 * 8]);     /* usMulticastFrames */
	put_unaligned_be64(ds_crc, &out[10 * 8]);   /* dsCrcErroredFrames */
	put_unaligned_be64(us_crc, &out[11 * 8]);   /* usCrcErroredFrames */
	put_unaligned_be64(ds_drop, &out[32 * 8]);  /* dsDiscards */
	put_unaligned_be64(us_drop, &out[33 * 8]);  /* usDiscards */
	put_unaligned_be64(ds_err, &out[34 * 8]);   /* dsErrors */
	put_unaligned_be64(us_err, &out[35 * 8]);   /* usErrors */
}

static u8 ctc_get_variable(struct xpon_oam_ctx *ctx, u16 link_id, u16 uni,
			   bool is_pon, u8 branch, u16 leaf,
			   u8 *value, size_t *out_len)
{
	struct xpon_device *xpon = ctx->xpon;
	struct oam_link_ctx *lc = &ctx->links[link_id - 1];

	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ONU_SN) {
		struct xpon_identity id;
		u8 mac[ETH_ALEN] = {};

		xpon_device_get_identity(xpon, &id);
		memcpy(value, id.vendor_id, 4);
		memcpy(value + 4, id.equipment_id, strnlen(id.equipment_id, 4));
		mutex_lock(&xpon->prov_lock);
		ether_addr_copy(mac, xpon->llids[0].mac_addr);
		mutex_unlock(&xpon->prov_lock);
		if (!is_valid_ether_addr(mac))
			xpon_oam_get_dev_mac(xpon, mac);
		if (is_valid_ether_addr(mac))
			ether_addr_copy(value + 8, mac);
		memcpy(value + 14, id.hw_version, strnlen(id.hw_version, 8));
		memcpy(value + 22, id.sw_version[0],
		       min_t(size_t, strnlen(id.sw_version[0],
					     sizeof(id.sw_version[0])), 16));
		memzero_explicit(&id, sizeof(id));
		*out_len = 38;
		return 0;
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
		*out_len = vlen;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_CHIPSET_ID) {
		/* CTC ChipsetID (10B): VendorID(2), ChipModel(2), Rev(1), Date(3), pad(2) */
		value[0] = 'A';
		value[1] = 'I';
		put_unaligned_be16(xpon_oam_chip_model(xpon), &value[2]);
		value[4] = 0x01;
		value[5] = 0x26;
		value[6] = 0x01;
		value[7] = 0x01;
		*out_len = 10;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ONU_CAP1) {
		u8 unis = min_t(unsigned int, xpon->uni_count ?: 1, 8);
		u64 ge_bitmap = (1ULL << unis) - 1;

		value[0] = 0x01; /* GE supported */
		value[1] = unis;
		put_unaligned_be64(ge_bitmap, &value[2]);
		value[21] = 8; /* US queues */
		value[22] = 8; /* QueueMaxPerPort US */
		value[23] = 8; /* DS queues */
		value[24] = 8; /* QueueMaxPerPort DS */
		*out_len = 26;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ONU_CAP2) {
		u8 unis = min_t(unsigned int, xpon->uni_count ?: 1, 8);
		u8 onu_type;

		mutex_lock(&xpon->cfg_lock);
		onu_type = xpon->cfg.onu_type;
		mutex_unlock(&xpon->cfg_lock);
		put_unaligned_be32(onu_type == XPON_ONU_TYPE_HGU ? 1 : 0, &value[0]);
		value[4] = xpon->limits.max_llids > 1 ? 1 : 0;
		value[6] = 1; /* NumPONIf */
		value[8] = 1; /* NumIfType */
		put_unaligned_be32(0, &value[9]); /* GE */
		put_unaligned_be16(unis, &value[13]);
		*out_len = 16;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ONU_CAP3) {
		value[0] = 1; /* IPv6Supported */
		value[1] = 1; /* PowerSupplyControl: TX supported */
		value[2] = 8; /* ServiceSLA supported (8 queues) */
		*out_len = 3;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_OPTICAL_DDM) {
		struct xpon_optical_telemetry t = {};

		if (xpon_optical_get_telemetry(xpon, &t))
			return CTC_NO_RESOURCE;
		if (t.valid & BOB_TELEM_F_TEMP)
			put_unaligned_be16((s16)clamp_t(s64,
				div_s64((s64)t.temp_mc * 256, 1000), -32768, 32767),
				value);
		if (t.valid & BOB_TELEM_F_VOLTAGE)
			put_unaligned_be16(min_t(u32, t.voltage_uv / 100, 65535),
					   value + 2);
		if (t.valid & BOB_TELEM_F_BIAS)
			put_unaligned_be16(min_t(u32, t.bias_ua / 2, 65535),
					   value + 4);
		if (t.valid & BOB_TELEM_F_TX_POWER)
			put_unaligned_be16(min_t(u32, t.tx_power_nw / 100, 65535),
					   value + 6);
		if (t.valid & BOB_TELEM_F_RX_POWER)
			put_unaligned_be16(min_t(u32, t.rx_power_nw / 100, 65535),
					   value + 8);
		*out_len = 10;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_HOLDOVER) {
		mutex_lock(&ctx->lock);
		put_unaligned_be32(ctx->holdover_state, &value[0]);
		put_unaligned_be32(ctx->holdover_time_ms, &value[4]);
		mutex_unlock(&ctx->lock);
		*out_len = 8;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_SERVICE_SLA) {
		u8 i;

		mutex_lock(&ctx->lock);
		value[0] = lc->sla_active ? 1 : 0;
		if (!lc->sla_active) {
			mutex_unlock(&ctx->lock);
			*out_len = 1;
			return 0;
		}
		value[1] = lc->sla_sched_scheme;
		value[2] = lc->sla_high_pri_bound;
		put_unaligned_be32(lc->sla_cycle_len, &value[3]);
		value[7] = lc->sla_services_num;
		for (i = 0; i < lc->sla_services_num && i < 8; i++) {
			u8 *p = &value[8 + i * 10];

			p[0] = lc->sla_services[i].queue_num;
			put_unaligned_be16(lc->sla_services[i].fixed_pkt_size, &p[1]);
			put_unaligned_be16(lc->sla_services[i].fixed_bw, &p[3]);
			put_unaligned_be16(lc->sla_services[i].guaranteed_bw, &p[5]);
			put_unaligned_be16(lc->sla_services[i].best_effort_bw, &p[7]);
			p[9] = lc->sla_services[i].wrr_weight;
		}
		*out_len = 8 + lc->sla_services_num * 10;
		mutex_unlock(&ctx->lock);
		return 0;
	}
	if (branch == CTC_EXT_ATTR &&
	    (leaf == CTC_LEAF_LLID_QUEUE_V3 || leaf == CTC_LEAF_LLID_QUEUE_V2)) {
		u8 i;

		mutex_lock(&ctx->lock);
		if (!lc->queue_count) {
			mutex_unlock(&ctx->lock);
			return CTC_NO_RESOURCE;
		}
		value[0] = lc->queue_count;
		for (i = 0; i < lc->queue_count && i < 8; i++) {
			put_unaligned_be16(i, &value[1 + i * 4]);
			put_unaligned_be16(lc->queue_weights[i], &value[3 + i * 4]);
		}
		*out_len = 1 + lc->queue_count * 4;
		mutex_unlock(&ctx->lock);
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ETH_LINK &&
	    uni && uni <= xpon->uni_count) {
		value[0] = READ_ONCE(xpon->unis[uni - 1].admin_enabled) ? 1 : 0;
		*out_len = 1;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ETH_US_POLICING &&
	    uni && uni <= xpon->uni_count) {
		struct oam_uni_cfg *uc = &ctx->unis[uni - 1];

		mutex_lock(&ctx->lock);
		value[0] = uc->us_policing_active;
		if (!uc->us_policing_active) {
			*out_len = 1;
		} else {
			value[1] = (uc->us_cir >> 16) & 0xff;
			value[2] = (uc->us_cir >> 8) & 0xff;
			value[3] = uc->us_cir & 0xff;
			value[4] = (uc->us_cbs >> 16) & 0xff;
			value[5] = (uc->us_cbs >> 8) & 0xff;
			value[6] = uc->us_cbs & 0xff;
			value[7] = (uc->us_ebs >> 16) & 0xff;
			value[8] = (uc->us_ebs >> 8) & 0xff;
			value[9] = uc->us_ebs & 0xff;
			*out_len = 10;
		}
		mutex_unlock(&ctx->lock);
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ETH_DS_RATELIMIT &&
	    uni && uni <= xpon->uni_count) {
		struct oam_uni_cfg *uc = &ctx->unis[uni - 1];

		mutex_lock(&ctx->lock);
		value[0] = uc->ds_rl_active;
		if (!uc->ds_rl_active) {
			*out_len = 1;
		} else {
			value[1] = (uc->ds_cir >> 16) & 0xff;
			value[2] = (uc->ds_cir >> 8) & 0xff;
			value[3] = uc->ds_cir & 0xff;
			value[4] = (uc->ds_pir >> 16) & 0xff;
			value[5] = (uc->ds_pir >> 8) & 0xff;
			value[6] = uc->ds_pir & 0xff;
			*out_len = 7;
		}
		mutex_unlock(&ctx->lock);
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_VLAN &&
	    uni && uni <= xpon->uni_count) {
		struct oam_uni_cfg *uc = &ctx->unis[uni - 1];
		u8 i;

		mutex_lock(&ctx->lock);
		value[0] = uc->vlan_mode;
		if (uc->vlan_mode == CTC_VLAN_TRANSPARENT) {
			*out_len = 1;
		} else if (uc->vlan_mode == CTC_VLAN_TAG) {
			put_unaligned_be32(uc->vlan_def_tag, &value[1]);
			*out_len = 5;
		} else if (uc->vlan_mode == CTC_VLAN_TRANSLATION) {
			put_unaligned_be32(uc->vlan_def_tag, &value[1]);
			for (i = 0; i < uc->vlan_rule_count; i++) {
				put_unaligned_be32(uc->vlan_old_tags[i],
						   &value[5 + i * 8]);
				put_unaligned_be32(uc->vlan_new_tags[i],
						   &value[5 + i * 8 + 4]);
			}
			*out_len = 5 + uc->vlan_rule_count * 8;
		} else if (uc->vlan_mode == CTC_VLAN_TRUNK) {
			put_unaligned_be32(uc->vlan_def_tag, &value[1]);
			for (i = 0; i < uc->vlan_rule_count; i++)
				put_unaligned_be32(uc->vlan_old_tags[i],
						   &value[5 + i * 4]);
			*out_len = 5 + uc->vlan_rule_count * 4;
		} else {
			mutex_unlock(&ctx->lock);
			return CTC_NO_RESOURCE;
		}
		mutex_unlock(&ctx->lock);
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ADD_DEL_MC_VLAN &&
	    uni && uni <= xpon->uni_count) {
		struct oam_uni_cfg *uc = &ctx->unis[uni - 1];
		u8 i;

		mutex_lock(&ctx->lock);
		value[0] = CTC_ACTION_LIST;
		for (i = 0; i < uc->mc_vid_count; i++)
			put_unaligned_be16(uc->mc_vids[i], &value[1 + i * 2]);
		*out_len = 1 + uc->mc_vid_count * 2;
		mutex_unlock(&ctx->lock);
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_MC_TAG_OPER &&
	    uni && uni <= xpon->uni_count) {
		struct oam_uni_cfg *uc = &ctx->unis[uni - 1];
		u8 i;

		mutex_lock(&ctx->lock);
		value[0] = uc->mc_tag_strip;
		if (uc->mc_tag_strip == CTC_MC_TAG_SWITCH) {
			value[1] = uc->mc_switch_num;
			for (i = 0; i < uc->mc_switch_num && i < 8; i++) {
				put_unaligned_be16(uc->mc_switch_mc_vid[i],
						   &value[2 + i * 4]);
				put_unaligned_be16(uc->mc_switch_iptv_vid[i],
						   &value[4 + i * 4]);
			}
			*out_len = 2 + uc->mc_switch_num * 4;
		} else {
			*out_len = 1;
		}
		mutex_unlock(&ctx->lock);
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_MC_SWITCH) {
		mutex_lock(&ctx->lock);
		value[0] = ctx->mc_switch;
		mutex_unlock(&ctx->lock);
		*out_len = 1;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_MC_CONTROL) {
		u8 i, cnt = 0, type;
		size_t pos = 3;

		mutex_lock(&ctx->lock);
		if (!ctx->mc_entry_count) {
			mutex_unlock(&ctx->lock);
			return CTC_NO_RESOURCE;
		}
		type = ctx->mc_entries[0].type;
		value[0] = CTC_ACTION_LIST;
		value[1] = type;
		for (i = 0; i < ctx->mc_entry_count && cnt < 10; i++) {
			const struct oam_mc_entry *e = &ctx->mc_entries[i];

			if (e->type != type)
				continue;
			put_unaligned_be16(e->port_id, &value[pos]);
			pos += 2;
			if (type == 0 || type == 1 || type == 3) {
				put_unaligned_be16(e->vid, &value[pos]);
				memcpy(&value[pos + 2], e->mac, ETH_ALEN);
				pos += 8;
			} else if (type == 2) {
				memcpy(&value[pos], e->mac, ETH_ALEN);
				memcpy(&value[pos + 6], e->ip, 4);
				pos += 10;
			} else if (type == 4) {
				put_unaligned_be16(e->vid, &value[pos]);
				memcpy(&value[pos + 2], e->ip, 16);
				pos += 18;
			} else if (type == 5) {
				memcpy(&value[pos], e->mac, ETH_ALEN);
				memcpy(&value[pos + 6], e->ip, 16);
				pos += 22;
			}
			cnt++;
		}
		value[2] = cnt;
		mutex_unlock(&ctx->lock);
		*out_len = pos;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_GROUP_NUM_MAX &&
	    uni && uni <= xpon->uni_count) {
		mutex_lock(&ctx->lock);
		value[0] = ctx->unis[uni - 1].mc_max_groups;
		mutex_unlock(&ctx->lock);
		*out_len = 1;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_FAST_LEAVE_ABILITY) {
		u32 cnt = lc->ctc_version >= 0x30 ? 6 : 4;

		put_unaligned_be32(cnt, &value[0]);
		put_unaligned_be32(0x00000000, &value[4]);
		put_unaligned_be32(0x00000001, &value[8]);
		put_unaligned_be32(0x00000010, &value[12]);
		put_unaligned_be32(0x00000011, &value[16]);
		if (cnt == 6) {
			put_unaligned_be32(0x00000002, &value[20]);
			put_unaligned_be32(0x00000003, &value[24]);
		}
		*out_len = 4 + cnt * 4;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_FAST_LEAVE_STATE) {
		mutex_lock(&ctx->lock);
		put_unaligned_be32(ctx->mc_fast_leave ? 2 : 1, value);
		mutex_unlock(&ctx->lock);
		*out_len = 4;
		return 0;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_PM_STATUS &&
	    (is_pon || (uni && uni <= xpon->uni_count))) {
		bool en;
		u32 period;

		mutex_lock(&ctx->lock);
		en = is_pon ? ctx->pon_pm_enabled : ctx->unis[uni - 1].pm_enabled;
		period = is_pon ? ctx->pon_pm_period : ctx->unis[uni - 1].pm_period;
		mutex_unlock(&ctx->lock);
		put_unaligned_be16(en ? 2 : 1, &value[0]);
		put_unaligned_be32(period, &value[2]);
		*out_len = 6;
		return 0;
	}
	if (branch == CTC_EXT_ATTR &&
	    (leaf == CTC_LEAF_PM_CURRENT || leaf == CTC_LEAF_PM_HISTORY) &&
	    (is_pon || (uni && uni <= xpon->uni_count))) {
		ctc_fill_pm_counters(xpon, uni, is_pon, value);
		*out_len = 304;
		return 0;
	}
	if (branch == CTC_STD_ATTR && leaf == CTC_LEAF_PHY_ADMIN &&
	    uni && uni <= xpon->uni_count) {
		put_unaligned_be32(READ_ONCE(xpon->unis[uni - 1].admin_enabled) ? 2 : 1,
				   value);
		*out_len = 4;
		return 0;
	}
	if (branch == CTC_STD_ATTR && leaf == CTC_LEAF_FEC_ABILITY) {
		put_unaligned_be32(xpon->ops->set_llid_fec ? 2 : 3, value);
		*out_len = 4;
		return 0;
	}
	if (branch == CTC_STD_ATTR && leaf == CTC_LEAF_FEC_MODE) {
		bool enabled = false;

		if (!xpon->ops->get_llid_fec ||
		    xpon->ops->get_llid_fec(xpon, link_id, &enabled))
			return CTC_NO_RESOURCE;
		put_unaligned_be32(enabled ? 2 : 3, value);
		*out_len = 4;
		return 0;
	}
	return CTC_BAD_PARAMETER;
}

static u8 ctc_set_variable(struct xpon_oam_ctx *ctx, u16 link_id, u16 uni,
			   bool all_ports, bool is_pon, u8 branch, u16 leaf,
			   const u8 *value, size_t len)
{
	struct xpon_device *xpon = ctx->xpon;
	struct oam_link_ctx *lc = &ctx->links[link_id - 1];
	unsigned int i;

	if (branch == CTC_STD_ACTION && leaf == CTC_LEAF_PHY_CONTROL) {
		u32 state;

		if (len != 4)
			return CTC_BAD_PARAMETER;
		state = get_unaligned_be32(value);
		if (state != 1 && state != 2)
			return CTC_BAD_PARAMETER;
		if (all_ports) {
			for (i = 1; i <= xpon->uni_count; i++)
				xpon_uni_set_admin(xpon, i, state == 2);
			return CTC_SET_OK;
		}
		return xpon_uni_set_admin(xpon, uni, state == 2) ?
			CTC_BAD_PARAMETER : CTC_SET_OK;
	}
	if (branch == CTC_STD_ACTION && leaf == CTC_LEAF_AUTONEG_RESTART) {
		u16 start = all_ports ? 1 : uni;
		u16 end = all_ports ? xpon->uni_count : uni;
		bool any_ok = false;

		if (!start || end > xpon->uni_count)
			return CTC_BAD_PARAMETER;
		for (i = start; i <= end; i++) {
			struct net_device *dev = xpon_uni_get_netdev(xpon, i);

			if (!dev)
				continue;
			rtnl_lock();
			if (dev->ethtool_ops && dev->ethtool_ops->nway_reset)
				any_ok |= !dev->ethtool_ops->nway_reset(dev);
			rtnl_unlock();
			dev_put(dev);
		}
		return any_ok ? CTC_SET_OK : CTC_NO_RESOURCE;
	}
	if (branch == CTC_STD_ATTR && leaf == CTC_LEAF_FEC_MODE) {
		u32 mode;

		if (len != 4 || !xpon->ops->set_llid_fec)
			return CTC_BAD_PARAMETER;
		mode = get_unaligned_be32(value);
		if (mode != 2 && mode != 3)
			return CTC_BAD_PARAMETER;
		return xpon->ops->set_llid_fec(xpon, link_id, mode == 2) ?
			CTC_NO_RESOURCE : CTC_SET_OK;
	}
	if (branch == CTC_EXT_ACTION && leaf == CTC_LEAF_RESET_ONU) {
		xpon_report_reboot(xpon, 0, 1);
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_HOLDOVER) {
		u32 state, time_ms;

		if (len != 8)
			return CTC_BAD_PARAMETER;
		state = get_unaligned_be32(&value[0]);
		time_ms = get_unaligned_be32(&value[4]);
		if ((state != 1 && state != 2) ||
		    time_ms < 50 || time_ms > 1000)
			return CTC_BAD_PARAMETER;
		if (!xpon->ops->set_holdover ||
		    xpon->ops->set_holdover(xpon, state == 2, time_ms))
			return CTC_NO_RESOURCE;
		mutex_lock(&ctx->lock);
		ctx->holdover_state = state;
		ctx->holdover_time_ms = time_ms;
		mutex_unlock(&ctx->lock);
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_TX_POWER_CTRL) {
		u8 onu_mac[ETH_ALEN] = {};
		const u8 *target_mac;
		u32 action;
		bool enable;

		if (len == 10 || len == 14) {
			action = get_unaligned_be32(&value[0]);
			target_mac = &value[4];
		} else if (len == 12) {
			action = get_unaligned_be16(&value[0]);
			target_mac = &value[2];
		} else {
			return CTC_BAD_PARAMETER;
		}
		mutex_lock(&xpon->prov_lock);
		ether_addr_copy(onu_mac, xpon->llids[0].mac_addr);
		mutex_unlock(&xpon->prov_lock);
		if (!is_valid_ether_addr(onu_mac))
			xpon_oam_get_dev_mac(xpon, onu_mac);
		if (is_broadcast_ether_addr(target_mac) ||
		    ether_addr_equal(target_mac, onu_mac)) {
			enable = (action == 0);
			cancel_delayed_work_sync(&ctx->tx_power_work);
			ctc_set_tx_power(xpon, enable);
			if (!enable && action < 65535)
				schedule_delayed_work(&ctx->tx_power_work,
						      msecs_to_jiffies(action * 1000U));
		}
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_SERVICE_SLA) {
		u8 num;

		if (len < 1)
			return CTC_BAD_PARAMETER;
		if (!value[0]) {
			mutex_lock(&ctx->lock);
			lc->sla_active = false;
			mutex_unlock(&ctx->lock);
			return ctc_apply_tcont_qos(ctx, lc, link_id);
		}
		if (len < 8)
			return CTC_BAD_PARAMETER;
		num = value[7];
		if (num > 8 || len < 8 + num * 10)
			return CTC_BAD_PARAMETER;

		mutex_lock(&ctx->lock);
		lc->sla_active = true;
		lc->sla_sched_scheme = value[1];
		lc->sla_high_pri_bound = value[2];
		lc->sla_cycle_len = get_unaligned_be32(&value[3]);
		lc->sla_services_num = num;
		for (i = 0; i < num; i++) {
			const u8 *p = &value[8 + i * 10];

			lc->sla_services[i].queue_num = p[0];
			lc->sla_services[i].fixed_pkt_size = get_unaligned_be16(&p[1]);
			lc->sla_services[i].fixed_bw = get_unaligned_be16(&p[3]);
			lc->sla_services[i].guaranteed_bw = get_unaligned_be16(&p[5]);
			lc->sla_services[i].best_effort_bw = get_unaligned_be16(&p[7]);
			lc->sla_services[i].wrr_weight = p[9];
		}
		mutex_unlock(&ctx->lock);
		return ctc_apply_tcont_qos(ctx, lc, link_id);
	}
	if (branch == CTC_EXT_ATTR &&
	    (leaf == CTC_LEAF_LLID_QUEUE_V3 || leaf == CTC_LEAF_LLID_QUEUE_V2)) {
		u8 num;

		if (len < 1)
			return CTC_BAD_PARAMETER;
		num = value[0];
		if (num < 1 || num > 8 || len < 1 + num * 4)
			return CTC_BAD_PARAMETER;
		mutex_lock(&ctx->lock);
		lc->queue_count = num;
		for (i = 0; i < num; i++) {
			u16 q = get_unaligned_be16(&value[1 + i * 4]);
			u16 w = get_unaligned_be16(&value[3 + i * 4]);

			if (q < 8)
				lc->queue_weights[q] = w;
		}
		mutex_unlock(&ctx->lock);
		return ctc_apply_tcont_qos(ctx, lc, link_id);
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ETH_US_POLICING &&
	    uni && uni <= xpon->uni_count) {
		struct oam_uni_cfg *uc;
		u16 start = all_ports ? 1 : uni;
		u16 end = all_ports ? xpon->uni_count : uni;

		if (len < 1 || (value[0] && len < 10))
			return CTC_BAD_PARAMETER;
		for (i = start; i <= end; i++) {
			struct xpon_meter_cfg meter = {
				.meter_id = i, /* 1-based; 0 means unset */
				.uni_id = i,
				.vid = XPON_VID_ANY,
				.dir = XPON_UAPI_RULE_UPSTREAM,
			};

			mutex_lock(&ctx->lock);
			uc = &ctx->unis[i - 1];
			uc->us_policing_active = value[0];
			if (value[0]) {
				uc->us_cir = ((u32)value[1] << 16) |
					     ((u32)value[2] << 8) | value[3];
				uc->us_cbs = ((u32)value[4] << 16) |
					     ((u32)value[5] << 8) | value[6];
				uc->us_ebs = ((u32)value[7] << 16) |
					     ((u32)value[8] << 8) | value[9];
				meter.cir_kbps = uc->us_cir;
				meter.pir_kbps = uc->us_cir;
				meter.cbs_bytes = uc->us_cbs;
				meter.pbs_bytes = uc->us_cbs + uc->us_ebs;
			}
			mutex_unlock(&ctx->lock);
			if (value[0])
				xpon_meter_set(xpon, &meter);
			else
				xpon_meter_del(xpon, meter.meter_id);
		}
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ETH_DS_RATELIMIT &&
	    uni && uni <= xpon->uni_count) {
		struct oam_uni_cfg *uc;
		u16 start = all_ports ? 1 : uni;
		u16 end = all_ports ? xpon->uni_count : uni;

		if (len < 1 || (value[0] && len < 7))
			return CTC_BAD_PARAMETER;
		for (i = start; i <= end; i++) {
			struct xpon_meter_cfg meter = {
				.meter_id = 0x100 + i, /* 1-based DS range */
				.uni_id = i,
				.vid = XPON_VID_ANY,
				.dir = XPON_UAPI_RULE_DOWNSTREAM,
			};

			mutex_lock(&ctx->lock);
			uc = &ctx->unis[i - 1];
			uc->ds_rl_active = value[0];
			if (value[0]) {
				uc->ds_cir = ((u32)value[1] << 16) |
					     ((u32)value[2] << 8) | value[3];
				uc->ds_pir = ((u32)value[4] << 16) |
					     ((u32)value[5] << 8) | value[6];
				meter.cir_kbps = uc->ds_cir;
				meter.pir_kbps = max(uc->ds_pir, uc->ds_cir);
				meter.cbs_bytes = min_t(u64,
							(u64)meter.cir_kbps * 16ULL,
							U32_MAX);
				meter.pbs_bytes = min_t(u64,
							(u64)meter.pir_kbps * 32ULL,
							U32_MAX);
			}
			mutex_unlock(&ctx->lock);
			if (value[0])
				xpon_meter_set(xpon, &meter);
			else
				xpon_meter_del(xpon, meter.meter_id);
		}
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_CLASS_MARKING &&
	    uni && uni <= xpon->uni_count) {
		u16 start = all_ports ? 1 : uni;
		u16 end = all_ports ? xpon->uni_count : uni;
		u8 ret = CTC_SET_OK;

		for (i = start; i <= end; i++) {
			ret = ctc_apply_class_marking(xpon, i, value, len);
			if (ret != CTC_SET_OK)
				return ret;
		}
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_VLAN &&
	    uni && uni <= xpon->uni_count) {
		u16 start = all_ports ? 1 : uni;
		u16 end = all_ports ? xpon->uni_count : uni;
		u8 ret = CTC_SET_OK;

		if (len < 1)
			return CTC_BAD_PARAMETER;
		for (i = start; i <= end; i++) {
			ret = ctc_apply_vlan_uni(ctx, link_id, i, value[0],
						 value, len);
			if (ret != CTC_SET_OK)
				return ret;
		}
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ADD_DEL_MC_VLAN &&
	    uni && uni <= xpon->uni_count) {
		struct oam_uni_cfg *uc = &ctx->unis[uni - 1];
		u8 act, j, k;
		size_t n;

		if (len < 1)
			return CTC_BAD_PARAMETER;
		act = value[0];
		n = (len - 1) / 2;
		mutex_lock(&ctx->lock);
		if (act == CTC_ACTION_CLEAR) {
			uc->mc_vid_count = 0;
		} else if (act == CTC_ACTION_ADD) {
			for (j = 0; j < n; j++) {
				u16 vid = get_unaligned_be16(&value[1 + j * 2]);
				bool dup = false;

				for (k = 0; k < uc->mc_vid_count; k++)
					if (uc->mc_vids[k] == vid)
						dup = true;
				if (!dup && uc->mc_vid_count < OAM_MAX_MC_VIDS)
					uc->mc_vids[uc->mc_vid_count++] = vid;
			}
		} else if (act == CTC_ACTION_DEL) {
			for (j = 0; j < n; j++) {
				u16 vid = get_unaligned_be16(&value[1 + j * 2]);

				for (k = 0; k < uc->mc_vid_count; k++) {
					if (uc->mc_vids[k] == vid) {
						uc->mc_vids[k] = uc->mc_vids[--uc->mc_vid_count];
						break;
					}
				}
			}
		} else {
			mutex_unlock(&ctx->lock);
			return CTC_BAD_PARAMETER;
		}
		mutex_unlock(&ctx->lock);
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_MC_TAG_OPER &&
	    uni && uni <= xpon->uni_count) {
		struct oam_uni_cfg *uc = &ctx->unis[uni - 1];
		u16 mc_vids[8] = {}, iptv_vids[8] = {};
		u32 new_ids[8] = {};
		u16 wire_id = link_id;
		u8 num = 0, new_cnt = 0;

		if (len < 1 || value[0] > CTC_MC_TAG_SWITCH)
			return CTC_BAD_PARAMETER;
		if (value[0] == CTC_MC_TAG_SWITCH) {
			if (len < 2 || value[1] > 8 || len < 2 + value[1] * 4)
				return CTC_BAD_PARAMETER;
			num = value[1];
			for (i = 0; i < num; i++) {
				mc_vids[i] = get_unaligned_be16(&value[2 + i * 4]);
				iptv_vids[i] = get_unaligned_be16(&value[4 + i * 4]);
			}
		} else if (value[0] == CTC_MC_TAG_STRIP) {
			mutex_lock(&ctx->lock);
			num = min_t(u8, uc->mc_vid_count, ARRAY_SIZE(mc_vids));
			for (i = 0; i < num; i++)
				mc_vids[i] = uc->mc_vids[i];
			mutex_unlock(&ctx->lock);
		}

		ctc_clear_uni_mc_rules(ctx, uc);

		mutex_lock(&xpon->prov_lock);
		if (link_id >= 1 && link_id <= OAM_MAX_LINKS &&
		    xpon->llids[link_id - 1].llid)
			wire_id = xpon->llids[link_id - 1].llid;
		mutex_unlock(&xpon->prov_lock);

		for (i = 0; i < num && new_cnt < ARRAY_SIZE(new_ids); i++) {
			struct xpon_rule rule = {
				.origin = XPON_UAPI_RULE_OAM,
				.dir = XPON_UAPI_RULE_DOWNSTREAM,
				.priority = 90,
				.uni_id = uni,
				.wire_id = wire_id,
			};

			memset(&rule.match, 0xff, sizeof(rule.match));
			rule.match.tag_count = 1;
			rule.match.outer_tpid = cpu_to_be16(ETH_P_8021Q);
			rule.match.outer_vid = mc_vids[i];
			rule.match.inner_tpid = 0;
			rule.match.ethertype = 0;
			rule.action.pop_tags = 1;
			if (value[0] == CTC_MC_TAG_SWITCH) {
				rule.action.push_outer = true;
				rule.action.new_outer_tpid = cpu_to_be16(ETH_P_8021Q);
				rule.action.new_outer_vid = iptv_vids[i];
				rule.action.new_outer_pcp = 0xff;
			}
			rule.id = ctc_next_oam_rule_id(xpon);
			if (!xpon_rule_apply(xpon, &rule))
				new_ids[new_cnt++] = rule.id;
		}

		mutex_lock(&ctx->lock);
		uc->mc_tag_strip = value[0];
		uc->mc_switch_num = (value[0] == CTC_MC_TAG_SWITCH) ? num : 0;
		for (i = 0; i < uc->mc_switch_num; i++) {
			uc->mc_switch_mc_vid[i] = mc_vids[i];
			uc->mc_switch_iptv_vid[i] = iptv_vids[i];
		}
		memcpy(uc->mc_rule_ids, new_ids, sizeof(new_ids));
		uc->mc_rule_count = new_cnt;
		mutex_unlock(&ctx->lock);
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_MC_SWITCH) {
		if (len < 1 || value[0] > 1)
			return CTC_BAD_PARAMETER;
		mutex_lock(&ctx->lock);
		if (ctx->mc_switch != value[0]) {
			ctx->mc_entry_count = 0;
			ctx->mc_fast_leave = false;
		}
		ctx->mc_switch = value[0];
		mutex_unlock(&ctx->lock);
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_MC_CONTROL) {
		u8 act, type, num, j;
		size_t off = 3, per_len;

		if (len < 1)
			return CTC_BAD_PARAMETER;
		act = value[0];
		if (act == CTC_ACTION_CLEAR) {
			mutex_lock(&ctx->lock);
			ctx->mc_entry_count = 0;
			mutex_unlock(&ctx->lock);
			return CTC_SET_OK;
		}
		if (len < 3)
			return CTC_BAD_PARAMETER;
		type = value[1];
		num = value[2];
		if (type <= 1 || type == 3)
			per_len = 10;
		else if (type == 2)
			per_len = 12;
		else if (type == 4)
			per_len = 20;
		else if (type == 5)
			per_len = 24;
		else
			return CTC_BAD_PARAMETER;
		if (len < 3 + num * per_len)
			return CTC_BAD_PARAMETER;

		mutex_lock(&ctx->lock);
		for (j = 0; j < num; j++) {
			struct oam_mc_entry e = { .type = type };
			u8 k;

			e.port_id = get_unaligned_be16(&value[off]);
			if (type <= 1 || type == 3) {
				e.vid = get_unaligned_be16(&value[off + 2]);
				memcpy(e.mac, &value[off + 4], ETH_ALEN);
			} else if (type == 2) {
				memcpy(e.mac, &value[off + 2], ETH_ALEN);
				memcpy(e.ip, &value[off + 8], 4);
			} else if (type == 4) {
				e.vid = get_unaligned_be16(&value[off + 2]);
				memcpy(e.ip, &value[off + 4], 16);
			} else {
				memcpy(e.mac, &value[off + 2], ETH_ALEN);
				memcpy(e.ip, &value[off + 8], 16);
			}
			off += per_len;
			if (act == CTC_ACTION_ADD) {
				if (ctx->mc_entry_count < OAM_MAX_MC_ENTRIES)
					ctx->mc_entries[ctx->mc_entry_count++] = e;
			} else if (act == CTC_ACTION_DEL) {
				for (k = 0; k < ctx->mc_entry_count; k++) {
					if (!memcmp(&ctx->mc_entries[k], &e, sizeof(e))) {
						ctx->mc_entries[k] =
							ctx->mc_entries[--ctx->mc_entry_count];
						break;
					}
				}
			}
		}
		mutex_unlock(&ctx->lock);
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_GROUP_NUM_MAX &&
	    uni && uni <= xpon->uni_count) {
		if (len < 1)
			return CTC_BAD_PARAMETER;
		mutex_lock(&ctx->lock);
		ctx->unis[uni - 1].mc_max_groups = value[0];
		mutex_unlock(&ctx->lock);
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ACTION && leaf == CTC_LEAF_FAST_LEAVE_CTRL) {
		u32 active;

		if (len != 4)
			return CTC_BAD_PARAMETER;
		active = get_unaligned_be32(value);
		if (active != 1 && active != 2)
			return CTC_BAD_PARAMETER;
		mutex_lock(&ctx->lock);
		ctx->mc_fast_leave = (active == 2);
		mutex_unlock(&ctx->lock);
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_PM_STATUS &&
	    (is_pon || (uni && uni <= xpon->uni_count))) {
		u16 en;
		u32 period;

		if (len != 6)
			return CTC_BAD_PARAMETER;
		en = get_unaligned_be16(&value[0]);
		period = get_unaligned_be32(&value[2]);
		if (en != 1 && en != 2)
			return CTC_BAD_PARAMETER;
		mutex_lock(&ctx->lock);
		if (is_pon) {
			ctx->pon_pm_enabled = (en == 2);
			ctx->pon_pm_period = period;
		} else {
			ctx->unis[uni - 1].pm_enabled = (en == 2);
			ctx->unis[uni - 1].pm_period = period;
		}
		mutex_unlock(&ctx->lock);
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ALARM_ADMIN_STATE) {
		u16 aid;
		u32 st;
		bool found = false;

		if (len != 6)
			return CTC_BAD_PARAMETER;
		aid = get_unaligned_be16(&value[0]);
		st = get_unaligned_be32(&value[2]);
		mutex_lock(&ctx->lock);
		for (i = 0; i < ctx->alarm_count; i++) {
			if (ctx->alarms[i].alarm_id == aid) {
				ctx->alarms[i].admin_state = st;
				found = true;
				break;
			}
		}
		if (!found && ctx->alarm_count < OAM_MAX_ALARMS) {
			ctx->alarms[ctx->alarm_count].alarm_id = aid;
			ctx->alarms[ctx->alarm_count].admin_state = st;
			ctx->alarm_count++;
		}
		mutex_unlock(&ctx->lock);
		return CTC_SET_OK;
	}
	if (branch == CTC_EXT_ATTR && leaf == CTC_LEAF_ALARM_THRESHOLD) {
		u16 aid;
		u32 s_th, c_th;
		bool found = false;

		if (len != 10)
			return CTC_BAD_PARAMETER;
		aid = get_unaligned_be16(&value[0]);
		s_th = get_unaligned_be32(&value[2]);
		c_th = get_unaligned_be32(&value[6]);
		mutex_lock(&ctx->lock);
		for (i = 0; i < ctx->alarm_count; i++) {
			if (ctx->alarms[i].alarm_id == aid) {
				ctx->alarms[i].set_thresh = s_th;
				ctx->alarms[i].clear_thresh = c_th;
				found = true;
				break;
			}
		}
		if (!found && ctx->alarm_count < OAM_MAX_ALARMS) {
			ctx->alarms[ctx->alarm_count].alarm_id = aid;
			ctx->alarms[ctx->alarm_count].set_thresh = s_th;
			ctx->alarms[ctx->alarm_count].clear_thresh = c_th;
			ctx->alarm_count++;
		}
		mutex_unlock(&ctx->lock);
		return CTC_SET_OK;
	}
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
	bool all_ports = false, is_pon = false;
	bool auth_failed;
	u16 uni = 0;
	u8 *rsp, *val_buf;

	mutex_lock(&ctx->lock);
	max_rsp = clamp_t(size_t, lc->max_pdu_size ? lc->max_pdu_size : OAM_MAX_PDU_SIZE,
			  64, OAM_MAX_PDU_SIZE) - 22;
	if (set && lc->auth_pending && lc->auth_ops_seen < 255)
		lc->auth_ops_seen++;
	auth_failed = lc->auth_failed;
	mutex_unlock(&ctx->lock);

	rsp = kzalloc(max_rsp, GFP_KERNEL);
	val_buf = kzalloc(384, GFP_KERNEL);
	if (!rsp || !val_buf) {
		kfree(rsp);
		kfree(val_buf);
		return;
	}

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
			is_pon = false;
			if (leaf == CTC_OBJ_PORT) {
				if (size == 5) {
					is_pon = (instance == 0);
					all_ports = (instance == CTC_PORT_ALL_V1);
					uni = (all_ports || is_pon) ? 0 : instance;
					if (all_ports)
						uni = 1;
				} else if ((instance >> 24) == 0) {
					is_pon = true;
					uni = 0;
				} else if ((instance >> 24) == 1) {
					u16 port = instance & 0xffff;

					all_ports = (port == CTC_PORT_ALL_V2);
					uni = all_ports ? 1 : port;
				} else {
					uni = 0;
				}
			} else if (leaf == CTC_OBJ_PON_IF) {
				is_pon = true;
				uni = 0;
			} else {
				uni = 0;
			}
			memcpy(pending_obj, &data[off], size);
			pending_obj_len = size;
			off += size;
			continue;
		}

		off += 3;
		if (set) {
			size_t vlen = 0;
			u8 code;

			if (!ctc_is_zero_arg_action(branch, leaf)) {
				if (off >= len)
					break;
				width = data[off++];
				if (width == 0)
					vlen = 128;
				else if (width < 128)
					vlen = width;
				if (len - off < vlen)
					break;
			}
			if (pos + pending_obj_len + 4 + 1 > max_rsp)
				break;
			if (pending_obj_len) {
				memcpy(&rsp[pos], pending_obj, pending_obj_len);
				pos += pending_obj_len;
				pending_obj_len = 0;
			}
			code = auth_failed ? CTC_NO_RESOURCE :
			       ctc_set_variable(ctx, link_id, uni, all_ports,
						is_pon, branch, leaf,
						&data[off], vlen);
			rsp[pos++] = branch;
			put_unaligned_be16(leaf, &rsp[pos]);
			pos += 2;
			rsp[pos++] = code;
			off += vlen;
		} else {
			size_t vlen = 0, voff = 0;
			u8 err;

			memset(val_buf, 0, 384);
			err = ctc_get_variable(ctx, link_id, uni, is_pon,
					       branch, leaf, val_buf, &vlen);
			if (err) {
				if (pos + pending_obj_len + 4 + 1 > max_rsp)
					break;
				if (pending_obj_len) {
					memcpy(&rsp[pos], pending_obj,
					       pending_obj_len);
					pos += pending_obj_len;
					pending_obj_len = 0;
				}
				rsp[pos++] = branch;
				put_unaligned_be16(leaf, &rsp[pos]);
				pos += 2;
				rsp[pos++] = err;
				continue;
			}
			do {
				size_t chunk = min_t(size_t, vlen - voff, 127);

				if (pos + pending_obj_len + 4 + chunk + 1 > max_rsp)
					break;
				if (pending_obj_len) {
					memcpy(&rsp[pos], pending_obj,
					       pending_obj_len);
					pos += pending_obj_len;
					pending_obj_len = 0;
				}
				rsp[pos++] = branch;
				put_unaligned_be16(leaf, &rsp[pos]);
				pos += 2;
				rsp[pos++] = chunk;
				if (chunk)
					memcpy(&rsp[pos], &val_buf[voff], chunk);
				pos += chunk;
				voff += chunk;
			} while (voff < vlen);
		}
	}
	if (pos > 4) {
		rsp[pos++] = 0;
		ctc_reply(ctx, link_id, rsp, pos);
	}
	kfree(rsp);
	kfree(val_buf);
}

static void ctc_handle_dba(struct xpon_oam_ctx *ctx, u16 link_id,
			   const u8 *data, size_t len)
{
	struct xpon_device *xpon = ctx->xpon;
	struct xpon_report_config old[3][8] = {}, cfg = {};
	u16 threshold[3][8] = {};
	u8 bitmaps[3] = {};
	u8 rsp[80] = { 0x11, 0x11, 0x11, CTC_DBA };
	size_t pos = 4, off = 2;
	unsigned int set, queue, sets;
	bool ack = true;
	int ret;

	if (!len || (data[0] != 0 && data[0] != 2) ||
	    !xpon->ops->get_report || !xpon->ops->set_report)
		return;
	if (data[0] == 2) {
		struct oam_link_ctx *lc = &ctx->links[link_id - 1];
		unsigned int n_thresh;
		bool auth_failed;

		if (len < 2 || data[1] < 1 || data[1] > 4)
			return;
		sets = data[1];
		n_thresh = sets - 1;
		/*
		 * CTC Set_DBA_Request carries (sets - 1) {bitmap, thresholds}
		 * entries; the final queue-set is implicit total occupancy and
		 * has no bitmap byte on the wire.
		 */
		for (set = 0; set < n_thresh; set++) {
			u8 bitmap;

			if (off >= len)
				return;
			bitmap = data[off++];
			bitmaps[set] = bitmap;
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

		mutex_lock(&ctx->lock);
		auth_failed = lc->auth_failed;
		mutex_unlock(&ctx->lock);
		if (auth_failed) {
			ack = false;
			goto send_set_rsp;
		}

		if (!n_thresh) {
			cfg.set = 0;
			cfg.queue = 0;
			cfg.sets = 0;
			cfg.queue_bitmap = 0;
			cfg.report_mode = XPON_REPORT_MODE_QL_FIXED;
			cfg.threshold_tq = 0;
			if (xpon->ops->set_report(xpon, link_id, &cfg))
				ack = false;
		} else {
			for (set = 0; set < n_thresh; set++) {
				for (queue = 0; queue < 8; queue++) {
					old[set][queue].set = set;
					old[set][queue].queue = queue;
					ret = xpon->ops->get_report(xpon, link_id,
								    &old[set][queue]);
					if (ret)
						return;
					if (old[set][queue].report_mode ==
					    XPON_REPORT_MODE_DEFAULT)
						old[set][queue].report_mode =
							old[set][queue].sets > 1 ?
							XPON_REPORT_MODE_QL_MULTI_SET :
							XPON_REPORT_MODE_QL_FIXED;
				}
			}
			for (set = 0; set < n_thresh && ack; set++) {
				for (queue = 0; queue < 8; queue++) {
					cfg.set = set;
					cfg.queue = queue;
					cfg.sets = n_thresh;
					cfg.queue_bitmap = bitmaps[set];
					cfg.report_mode = sets > 2 ?
						XPON_REPORT_MODE_QL_MULTI_SET :
						XPON_REPORT_MODE_QL_FIXED;
					cfg.threshold_tq = threshold[set][queue];
					if (xpon->ops->set_report(xpon, link_id, &cfg)) {
						ack = false;
						break;
					}
				}
			}
			if (!ack) {
				for (set = 0; set < n_thresh; set++)
					for (queue = 0; queue < 8; queue++)
						xpon->ops->set_report(xpon, link_id,
								      &old[set][queue]);
			}
		}
send_set_rsp:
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
			u8 hw_bitmap = 0;

			cfg.set = set;
			cfg.queue = 0;
			if (!xpon->ops->get_report(xpon, link_id, &cfg))
				hw_bitmap = cfg.queue_bitmap;

			for (queue = 0; queue < 8; queue++) {
				cfg.set = set;
				cfg.queue = queue;
				ret = xpon->ops->get_report(xpon, link_id, &cfg);
				if (ret)
					return;
				if (!cfg.threshold_tq && !(hw_bitmap & BIT(queue)))
					continue;
				rsp[bitmap_pos] |= BIT(queue);
				put_unaligned_be16(cfg.threshold_tq, &rsp[pos]);
				pos += 2;
			}
		}
		/* Final queue-set is implicit total occupancy (0x00 bitmap). */
		rsp[pos++] = 0x00;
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
	case CTC_DBA:
		ctc_handle_dba(ctx, link_id, payload + 1, len - 1);
		break;
	case CTC_CHURNING:
		ctc_handle_churning(ctx, link_id, payload + 1, len - 1);
		break;
	default:
		break;
	}
}
