// SPDX-License-Identifier: GPL-2.0-only
/*
 * Table-driven ITU-T G.988 OMCI MIB store, baseline entity seeding,
 * live ANI-G optical telemetry (via BoB / hwmon K2K), and provisioning bridge
 * into net/xpon (T-CONT, GEM, UNIs, and ANI/UNI HW offload rules).
 */

#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/netdevice.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "internal.h"

/* Convert optical power in nW to millidB relative to 1 mW (0.001 dBm) using
 * a 16-segment integer LUT for 10*log10(1 + k/16), accurate to ~0.002 dB.
 */
static s32 omci_nw_to_millidbm(u32 power_nw)
{
	static const u16 log10_lut[17] = {
		0, 263, 512, 746, 969, 1181, 1383, 1576,
		1761, 1938, 2109, 2272, 2430, 2583, 2730, 2872, 3010,
	};
	u64 p = power_nw, scaled;
	u32 idx, rem;
	s32 frac_mdb;
	int shifts = 0;

	/* Normalize p into [1000000, 2000000) (i.e. [1 mW, 2 mW)) */
	while (p < 1000000ULL && shifts > -30) {
		p <<= 1;
		shifts--;
	}
	while (p >= 2000000ULL && shifts < 20) {
		p >>= 1;
		shifts++;
	}

	scaled = (p - 1000000ULL) * 16ULL;
	idx = div_u64(scaled, 1000000U);
	rem = (u32)(scaled - (u64)idx * 1000000ULL);
	frac_mdb = log10_lut[idx] +
		   (s32)div_u64((u64)(log10_lut[idx + 1] - log10_lut[idx]) * rem,
				1000000U);

	return (s32)div_s64((s64)shifts * 30103LL, 10) + frac_mdb;
}

/* Convert optical power in nW to OMCI 0.002 dBm (2s complement s16). */
s16 omci_nw_to_dbm_2e3(u32 power_nw)
{
	if (!power_nw)
		return -32768; /* -inf / no signal */

	return clamp_t(s32, omci_nw_to_millidbm(power_nw) / 2, -32768, 32767);
}

/* Convert optical power in nW to OMCI 0.002 dBuW (2s complement s16).
 * 0 dBm = 1 mW = 1000 uW = +30.000 dBuW.
 */
s16 omci_nw_to_dbuw_2e3(u32 power_nw)
{
	if (!power_nw)
		return -32768; /* -inf / no signal */

	return clamp_t(s32, (omci_nw_to_millidbm(power_nw) + 30000) / 2,
		       -32768, 32767);
}

struct omci_me_obj *omci_mib_find(struct xpon_omci_ctx *ctx,
				  u16 class_id, u16 entity_id)
{
	return xa_load(&ctx->mib, omci_mib_key(class_id, entity_id));
}

struct omci_me_obj *omci_mib_create_obj(struct xpon_omci_ctx *ctx,
					u16 class_id, u16 entity_id)
{
	const struct omci_me_class_desc *desc;
	struct omci_me_obj *obj;
	u16 off = 0;
	u8 i;

	obj = omci_mib_find(ctx, class_id, entity_id);
	if (obj)
		return obj;

	desc = omci_find_class_profile(ctx->profile_effective, class_id);

	obj = kzalloc(sizeof(*obj), GFP_KERNEL);
	if (!obj)
		return NULL;

	obj->class_id = class_id;
	obj->entity_id = entity_id;

	if (desc) {
		for (i = 0; i < desc->num_attrs; i++) {
			u8 idx = desc->attrs[i].bit - 1;
			u8 sz = desc->attrs[i].size;

			if (idx >= OMCI_ME_MAX_ATTRS ||
			    off + sz > OMCI_ME_DATA_MAX)
				continue;
			obj->attr_off[idx] = off;
			obj->attr_len[idx] = sz;
			off += sz;
		}
	}

	if (xa_err(xa_store(&ctx->mib, omci_mib_key(class_id, entity_id),
			    obj, GFP_KERNEL))) {
		kfree(obj);
		return NULL;
	}

	ctx->mib_objects++;
	return obj;
}

int omci_mib_write_attr(struct omci_me_obj *obj, u8 attr_idx,
			const void *val, u8 len)
{
	u8 sz;

	if (attr_idx >= OMCI_ME_MAX_ATTRS)
		return -EINVAL;
	sz = obj->attr_len[attr_idx];
	if (!sz)
		return -ENOENT;
	memset(&obj->data[obj->attr_off[attr_idx]], 0, sz);
	memcpy(&obj->data[obj->attr_off[attr_idx]], val, min(sz, len));
	obj->present_mask |= BIT(15 - attr_idx);
	return 0;
}

int omci_mib_read_attr(struct omci_me_obj *obj, u8 attr_idx,
		       void *buf, u8 buf_len)
{
	u8 sz;

	if (attr_idx >= OMCI_ME_MAX_ATTRS)
		return -EINVAL;
	sz = obj->attr_len[attr_idx];
	if (!sz || buf_len < sz)
		return -EINVAL;
	memcpy(buf, &obj->data[obj->attr_off[attr_idx]], sz);
	return sz;
}

static void omci_mib_refresh_dynamic(struct xpon_omci_ctx *ctx,
				     struct omci_me_obj *obj)
{
	struct xpon_device *xpon = ctx->xpon;

	if (obj->class_id == OMCI_ME_ANI_G) {
		struct xpon_optical_telemetry t = {};
		__be16 rx_dbm, tx_dbm;

		if (!xpon_optical_get_telemetry(xpon, &t)) {
			rx_dbm = cpu_to_be16((u16)omci_nw_to_dbm_2e3(t.rx_power_nw));
			tx_dbm = cpu_to_be16((u16)omci_nw_to_dbm_2e3(t.tx_power_nw));
			omci_mib_write_attr(obj, 9, &rx_dbm, 2);   /* attr 10 */
			omci_mib_write_attr(obj, 13, &tx_dbm, 2);  /* attr 14 */
		}
	} else if (obj->class_id == OMCI_ME_ONU_DATA) {
		u8 sync = ctx->mib_sync & 0xff;

		omci_mib_write_attr(obj, 0, &sync, 1);
	} else if (obj->class_id == OMCI_ME_IP_HOST_CFG) {
		struct net_device *ndev = xpon_device_netdev(xpon);

		if (ndev)
			omci_mib_write_attr(obj, 1, ndev->dev_addr, ETH_ALEN);
	} else if (obj->class_id == OMCI_ME_MAC_BRIDGE_CFG) {
		struct net_device *ndev = xpon_device_netdev(xpon);

		if (ndev)
			omci_mib_write_attr(obj, 0, ndev->dev_addr, ETH_ALEN);
	} else if (obj->class_id == OMCI_ME_ONU2_G) {
		__be32 uptime = cpu_to_be32(
			(u32)div_u64(ktime_to_ms(ktime_get_boottime()), 10));

		omci_mib_write_attr(obj, 9, &uptime, 4);
	} else if (obj->class_id == OMCI_ME_CTC_LOID_AUTH) {
		struct xpon_identity id;

		xpon_device_get_identity(xpon, &id);
		omci_mib_write_attr(obj, 1, id.loid, strnlen(id.loid, 24));
		omci_mib_write_attr(obj, 2, id.loid_password,
				    strnlen(id.loid_password, 12));
	}
}

int omci_mib_pack_attrs(struct xpon_omci_ctx *ctx, struct omci_me_obj *obj,
			u16 req_mask, u8 *out, size_t max_len,
			u16 *out_mask, size_t *out_len)
{
	size_t pos = 0;
	u16 packed = 0;
	u8 i;

	omci_mib_refresh_dynamic(ctx, obj);

	for (i = 0; i < OMCI_ME_MAX_ATTRS; i++) {
		u16 bit = BIT(15 - i);
		u8 sz = obj->attr_len[i];

		if (!(req_mask & bit))
			continue;
		if (!sz)
			continue;
		if (pos + sz > max_len)
			break;
		memcpy(out + pos, &obj->data[obj->attr_off[i]], sz);
		pos += sz;
		packed |= bit;
	}

	*out_mask = packed;
	*out_len = pos;
	return 0;
}

static void omci_ext_vlan_store_row(struct omci_me_obj *obj, const u8 row[16])
{
	bool is_delete = !memchr_inv(row + 8, 0xff, 8);
	u8 i;

	/* Ignore all-zero no-op rows */
	if (!memchr_inv(row, 0, 16))
		return;

	for (i = 0; i < obj->ext_vlan_count; i++) {
		if (!memcmp(obj->ext_vlan_rules[i], row, 8)) {
			if (is_delete) {
				if (i + 1 < obj->ext_vlan_count)
					memcpy(obj->ext_vlan_rules[i],
					       obj->ext_vlan_rules[obj->ext_vlan_count - 1],
					       16);
				obj->ext_vlan_count--;
			} else {
				memcpy(obj->ext_vlan_rules[i], row, 16);
			}
			return;
		}
	}

	if (!is_delete && obj->ext_vlan_count < OMCI_EXT_VLAN_MAX_RULES)
		memcpy(obj->ext_vlan_rules[obj->ext_vlan_count++], row, 16);
}

int omci_mib_apply_attrs(struct xpon_omci_ctx *ctx, struct omci_me_obj *obj,
			 u16 mask, const u8 *in, size_t in_len, bool is_create)
{
	const struct omci_me_class_desc *desc =
		omci_find_class_profile(ctx->profile_effective, obj->class_id);
	size_t pos = 0;
	u8 i;

	if (!desc) {
		/* Unknown/vendor ME: accept permissively if configured */
		return 0;
	}

	for (i = 0; i < desc->num_attrs; i++) {
		u8 idx = desc->attrs[i].bit - 1;
		u16 bit = BIT(15 - idx);
		u8 sz = desc->attrs[i].size;

		if (is_create) {
			if (!desc->attrs[i].set_by_create)
				continue;
		} else {
			if (!(mask & bit))
				continue;
		}

		if (pos + sz > in_len)
			break;
		omci_mib_write_attr(obj, idx, in + pos, sz);
		if (obj->class_id == OMCI_ME_EXT_VLAN_TAG_OP && idx == 5 &&
		    sz == 16)
			omci_ext_vlan_store_row(obj, in + pos);
		pos += sz;
	}

	/* Handle OLT-G detection */
	if (obj->class_id == OMCI_ME_OLT_G) {
		u8 vid[4] = {}, eq[20] = {}, ver[14] = {};

		if (omci_mib_read_attr(obj, 0, vid, sizeof(vid)) > 0) {
			memcpy(ctx->olt_g.vendor_id, vid, 4);
			ctx->olt_g.vendor_id[4] = '\0';
		}
		if (omci_mib_read_attr(obj, 1, eq, sizeof(eq)) > 0) {
			memcpy(ctx->olt_g.equipment_id, eq, 20);
			ctx->olt_g.equipment_id[20] = '\0';
		}
		if (omci_mib_read_attr(obj, 2, ver, sizeof(ver)) > 0) {
			memcpy(ctx->olt_g.version, ver, 14);
			ctx->olt_g.version[14] = '\0';
		}
		ctx->olt_g.valid = true;
		xpon_omci_profile_refresh(ctx);
	}

	omci_mib_apply_provisioning(ctx, obj, false);
	return 0;
}

static bool omci_read_be16(struct omci_me_obj *obj, u8 attr_idx, u16 *out)
{
	__be16 raw = 0;

	if (omci_mib_read_attr(obj, attr_idx, &raw, 2) != 2)
		return false;
	*out = be16_to_cpu(raw);
	return true;
}

static bool omci_resolve_iwtp(struct xpon_omci_ctx *ctx, u16 iwtp_id,
			      bool multicast, u16 *gem_port_id, u16 *alloc_id)
{
	struct omci_me_obj *iwtp, *ctp, *tcont;
	u16 ctp_id = 0, tcont_id = 0, port = 0, aid = 0xffff;

	iwtp = omci_mib_find(ctx, multicast ? OMCI_ME_MCAST_GEM_IWTP :
					      OMCI_ME_GEM_IWTP, iwtp_id);
	if (!iwtp)
		iwtp = omci_mib_find(ctx, OMCI_ME_GEM_IWTP, iwtp_id);
	if (!iwtp || !omci_read_be16(iwtp, 0, &ctp_id))
		return false;

	ctp = omci_mib_find(ctx, OMCI_ME_GEM_PORT_CTP, ctp_id);
	if (!ctp || !omci_read_be16(ctp, 0, &port))
		return false;

	if (omci_read_be16(ctp, 1, &tcont_id)) {
		tcont = omci_mib_find(ctx, OMCI_ME_TCONT, tcont_id);
		if (tcont)
			omci_read_be16(tcont, 0, &aid);
	}
	if (!multicast && (aid == 0xffff || aid == 0x00ff))
		return false;

	*gem_port_id = port;
	*alloc_id = (aid == 0xffff || aid == 0x00ff) ? 0 : aid;
	return true;
}

static bool omci_install_rule(struct xpon_omci_ctx *ctx, u32 *rule_seq,
			      u16 uni_id, u16 gem_port_id, u16 alloc_id,
			      u16 match_vid, u8 match_pcp, bool has_rewrite,
			      u16 treat_vid, u8 treat_pcp, bool drop)
{
	struct xpon_rule rule = {};

	rule.origin = XPON_UAPI_RULE_OMCI;
	rule.dir = XPON_UAPI_RULE_BIDIR;
	rule.priority = (match_vid < 4096) ? 100 : 200;
	rule.uni_id = uni_id;
	rule.wire_id = gem_port_id;
	rule.tcont_alloc_id = alloc_id;
	rule.queue = (match_pcp < 8) ? match_pcp : 0;

	rule.match.tag_count = (match_vid < 4096) ? 1 : 0;
	rule.match.outer_vid = (match_vid < 4096) ? match_vid : 0xffff;
	rule.match.outer_pcp = (match_pcp < 8) ? match_pcp : 0xff;
	rule.match.inner_vid = 0xffff;
	rule.match.inner_pcp = 0xff;

	if (drop) {
		rule.action.drop = true;
	} else if (has_rewrite && treat_vid < 4096 && treat_vid != match_vid) {
		rule.action.pop_tags = (match_vid < 4096) ? 1 : 0;
		rule.action.push_outer = true;
		rule.action.new_outer_tpid = cpu_to_be16(0x8100);
		rule.action.new_outer_vid = treat_vid;
		rule.action.new_outer_pcp = (treat_pcp < 8) ? treat_pcp : 0xff;
	}

	if (xpon_rule_has_duplicate(ctx->xpon, &rule))
		return true;

	rule.id = 0x10000000U | (++(*rule_seq) & 0x0fffffffU);
	if (!xpon_rule_apply(ctx->xpon, &rule)) {
		dev_dbg(ctx->xpon->parent,
			"xpon%u: OMCI rule GEM=%u alloc=%u vid=%u pcp=%u%s\n",
			ctx->xpon->id, gem_port_id, alloc_id,
			rule.match.outer_vid, rule.match.outer_pcp,
			rule.action.push_outer ? " (rewrite)" : "");
		return true;
	}
	return false;
}

static void omci_install_mcast_rule(struct xpon_omci_ctx *ctx, u32 *rule_seq,
				    u16 gem_port_id, u16 mc_vid)
{
	struct xpon_rule rule = {};

	rule.origin = XPON_UAPI_RULE_OMCI;
	rule.dir = XPON_UAPI_RULE_DOWNSTREAM;
	rule.priority = (mc_vid < 4096) ? 120 : 220;
	rule.wire_id = gem_port_id;
	rule.match.tag_count = (mc_vid < 4096) ? 1 : 0;
	rule.match.outer_vid = (mc_vid < 4096) ? mc_vid : 0xffff;
	rule.match.outer_pcp = 0xff;
	rule.match.inner_vid = 0xffff;
	rule.match.inner_pcp = 0xff;

	if (xpon_rule_has_duplicate(ctx->xpon, &rule))
		return;

	rule.id = 0x10000000U | (++(*rule_seq) & 0x0fffffffU);
	xpon_rule_apply(ctx->xpon, &rule);
}

/* ITU-T G.988 Table 9.3.11-1: ME 84 (VLAN Tagging Filter Data) */
enum omci_vf_mode {
	OMCI_VF_NONE = 0,
	OMCI_VF_DISCARD_TAGGED,
	OMCI_VF_POSITIVE_VID,
	OMCI_VF_NEGATIVE_VID,
	OMCI_VF_POSITIVE_PBIT,
	OMCI_VF_NEGATIVE_PBIT,
	OMCI_VF_POSITIVE_TCI,
	OMCI_VF_NEGATIVE_TCI,
};

struct omci_vlan_filter {
	enum omci_vf_mode mode;
	bool allow_untagged;
	u8 count;
	u16 tci[12];
};

static void omci_vlan_filter_read(struct xpon_omci_ctx *ctx, u16 port_id,
				  struct omci_vlan_filter *vf)
{
	struct omci_me_obj *obj;
	u8 list[24] = {}, fwd_op = 0, num = 0, i;
	bool have_fwd_op;

	memset(vf, 0, sizeof(*vf));
	vf->mode = OMCI_VF_NONE;
	vf->allow_untagged = true;

	if (!port_id)
		return;

	obj = omci_mib_find(ctx, OMCI_ME_VLAN_TAG_FILTER, port_id);
	if (!obj)
		return;

	if (omci_mib_read_attr(obj, 0, list, sizeof(list)) == sizeof(list)) {
		omci_mib_read_attr(obj, 2, &num, 1);
		if (num > 12)
			num = 12;
		vf->count = num;
		for (i = 0; i < num; i++)
			vf->tci[i] = get_unaligned_be16(&list[i * 2]);
	}

	have_fwd_op = (omci_mib_read_attr(obj, 1, &fwd_op, 1) == 1);
	if (!have_fwd_op)
		fwd_op = vf->count ? 0x10 : 0x00;

	switch (fwd_op) {
	case 0x00:
		vf->mode = OMCI_VF_NONE;
		vf->allow_untagged = true;
		break;
	case 0x01:
		vf->mode = OMCI_VF_DISCARD_TAGGED;
		vf->allow_untagged = true;
		break;
	case 0x02:
	case 0x15:
		vf->mode = OMCI_VF_NONE;
		vf->allow_untagged = false;
		break;
	case 0x03:
	case 0x0f:
	case 0x16:
	case 0x1c:
		vf->mode = OMCI_VF_POSITIVE_VID;
		vf->allow_untagged = true;
		break;
	case 0x04:
	case 0x10:
	case 0x17:
	case 0x1d:
		vf->mode = OMCI_VF_POSITIVE_VID;
		vf->allow_untagged = false;
		break;
	case 0x05:
		vf->mode = OMCI_VF_NEGATIVE_VID;
		vf->allow_untagged = true;
		break;
	case 0x06:
		vf->mode = OMCI_VF_NEGATIVE_VID;
		vf->allow_untagged = false;
		break;
	case 0x07:
	case 0x11:
	case 0x18:
	case 0x1e:
		vf->mode = OMCI_VF_POSITIVE_PBIT;
		vf->allow_untagged = true;
		break;
	case 0x08:
	case 0x12:
	case 0x19:
	case 0x1f:
		vf->mode = OMCI_VF_POSITIVE_PBIT;
		vf->allow_untagged = false;
		break;
	case 0x09:
		vf->mode = OMCI_VF_NEGATIVE_PBIT;
		vf->allow_untagged = true;
		break;
	case 0x0a:
		vf->mode = OMCI_VF_NEGATIVE_PBIT;
		vf->allow_untagged = false;
		break;
	case 0x0b:
	case 0x13:
	case 0x1a:
	case 0x20:
		vf->mode = OMCI_VF_POSITIVE_TCI;
		vf->allow_untagged = true;
		break;
	case 0x0c:
	case 0x14:
	case 0x1b:
	case 0x21:
		vf->mode = OMCI_VF_POSITIVE_TCI;
		vf->allow_untagged = false;
		break;
	case 0x0d:
		vf->mode = OMCI_VF_NEGATIVE_TCI;
		vf->allow_untagged = true;
		break;
	case 0x0e:
		vf->mode = OMCI_VF_NEGATIVE_TCI;
		vf->allow_untagged = false;
		break;
	default:
		vf->mode = vf->count ? OMCI_VF_POSITIVE_VID : OMCI_VF_NONE;
		vf->allow_untagged = true;
		break;
	}
}

static bool omci_vf_is_positive_vid(const struct omci_vlan_filter *vf)
{
	return vf->mode == OMCI_VF_POSITIVE_VID ||
	       vf->mode == OMCI_VF_POSITIVE_TCI;
}

static bool omci_vf_allows_tagged(const struct omci_vlan_filter *vf,
				  u16 vid, u8 pcp)
{
	u8 i;

	switch (vf->mode) {
	case OMCI_VF_NONE:
		return true;
	case OMCI_VF_DISCARD_TAGGED:
		return false;
	case OMCI_VF_POSITIVE_VID:
		for (i = 0; i < vf->count; i++)
			if ((vf->tci[i] & 0x0fff) == vid)
				return true;
		return false;
	case OMCI_VF_NEGATIVE_VID:
		for (i = 0; i < vf->count; i++)
			if ((vf->tci[i] & 0x0fff) == vid)
				return false;
		return true;
	case OMCI_VF_POSITIVE_PBIT:
		if (pcp >= 8)
			return vf->count > 0;
		for (i = 0; i < vf->count; i++)
			if (((vf->tci[i] >> 13) & 0x7) == pcp)
				return true;
		return false;
	case OMCI_VF_NEGATIVE_PBIT:
		if (pcp >= 8)
			return true;
		for (i = 0; i < vf->count; i++)
			if (((vf->tci[i] >> 13) & 0x7) == pcp)
				return false;
		return true;
	case OMCI_VF_POSITIVE_TCI:
		for (i = 0; i < vf->count; i++) {
			u16 f_vid = vf->tci[i] & 0x0fff;
			u8 f_pcp = (vf->tci[i] >> 13) & 0x7;

			if (f_vid == vid && (pcp >= 8 || f_pcp == pcp))
				return true;
		}
		return false;
	case OMCI_VF_NEGATIVE_TCI:
		for (i = 0; i < vf->count; i++) {
			u16 f_vid = vf->tci[i] & 0x0fff;
			u8 f_pcp = (vf->tci[i] >> 13) & 0x7;

			if (f_vid == vid && pcp < 8 && f_pcp == pcp)
				return false;
		}
		return true;
	}
	return true;
}

/*
 * When a MAC bridge has multiple WAN ports (e.g. one GEM per service) and this
 * WAN port has no positive ME 84 filter, avoid stealing a VID that another
 * unicast WAN port on the same bridge explicitly claims via ME 84.
 */
static bool omci_bridge_other_wan_claims_vid(struct xpon_omci_ctx *ctx,
					     u16 bridge_id, u16 wan_port_id,
					     u16 vid)
{
	struct omci_me_obj *other;
	unsigned long idx;

	if (!bridge_id || !vid || vid >= 4095)
		return false;

	xa_for_each(&ctx->mib, idx, other) {
		struct omci_vlan_filter other_flt;
		u16 o_bridge = 0;
		u8 o_type = 0;

		if (other->class_id != OMCI_ME_MAC_BRIDGE_PORT ||
		    other->entity_id == wan_port_id)
			continue;
		if (!omci_read_be16(other, 0, &o_bridge) ||
		    o_bridge != bridge_id ||
		    omci_mib_read_attr(other, 2, &o_type, 1) != 1)
			continue;
		if (o_type != 3 && o_type != 5)
			continue;

		omci_vlan_filter_read(ctx, other->entity_id, &other_flt);
		if (omci_vf_is_positive_vid(&other_flt) &&
		    omci_vf_allows_tagged(&other_flt, vid, 0xff))
			return true;
	}
	return false;
}

static bool omci_vid_list_has(const u16 *list, u8 count, u16 vid)
{
	u8 i;

	for (i = 0; i < count; i++)
		if (list[i] == vid)
			return true;
	return false;
}

static void omci_vid_list_add(u16 *list, u8 *count, u8 max, u16 vid)
{
	if (vid && vid < 4095 && *count < max &&
	    !omci_vid_list_has(list, *count, vid))
		list[(*count)++] = vid;
}

static bool omci_ext_vlan_matches_path(struct omci_me_obj *ev,
				       u16 lan_port_id, u16 wan_port_id,
				       u16 uni_id, u8 uni_tp_type,
				       u16 mapper_id, u16 iwtp_id,
				       bool *is_wan_side)
{
	u8 assoc_type = 0;
	u16 assoc_ptr = 0;

	if (omci_mib_read_attr(ev, 0, &assoc_type, 1) != 1 ||
	    !omci_read_be16(ev, 6, &assoc_ptr))
		return false;

	*is_wan_side = false;
	switch (assoc_type) {
	case 0: /* MAC bridge port */
		if (lan_port_id && assoc_ptr == lan_port_id)
			return true;
		if (wan_port_id && assoc_ptr == wan_port_id) {
			*is_wan_side = true;
			return true;
		}
		return false;
	case 1: /* IEEE 802.1p mapper (G.988 §9.3.13) */
		if (mapper_id && assoc_ptr == mapper_id) {
			*is_wan_side = true;
			return true;
		}
		return false;
	case 2: /* PPTP Ethernet UNI */
		return uni_tp_type == 1 && assoc_ptr == uni_id;
	case 3: /* IP host config data */
		return uni_tp_type == 2 && assoc_ptr == uni_id;
	case 5: /* GEM IWTP */
		if (iwtp_id && assoc_ptr == iwtp_id) {
			*is_wan_side = true;
			return true;
		}
		return false;
	case 10: /* VEIP */
		return uni_tp_type == 11 && assoc_ptr == uni_id;
	default:
		return false;
	}
}

static bool omci_vlan_tag_op_matches_path(struct omci_me_obj *vop,
					  u16 lan_port_id, u16 wan_port_id,
					  u16 uni_id, u8 uni_tp_type,
					  u16 mapper_id, u16 iwtp_id)
{
	u8 assoc_type = 0;
	u16 assoc_ptr = vop->entity_id;

	if (omci_mib_read_attr(vop, 3, &assoc_type, 1) == 1)
		omci_read_be16(vop, 4, &assoc_ptr);

	switch (assoc_type) {
	case 0: /* Default / PPTP Ethernet UNI (G.988 §9.3.12) */
		return uni_tp_type == 1 && assoc_ptr == uni_id;
	case 1: /* IP host config data */
		return uni_tp_type == 2 && assoc_ptr == uni_id;
	case 2: /* IEEE 802.1p mapper */
		return mapper_id && assoc_ptr == mapper_id;
	case 3: /* MAC bridge port */
		return (lan_port_id && assoc_ptr == lan_port_id) ||
		       (wan_port_id && assoc_ptr == wan_port_id);
	case 5: /* GEM IWTP */
		return iwtp_id && assoc_ptr == iwtp_id;
	case 10: /* VEIP */
		return uni_tp_type == 11 && assoc_ptr == uni_id;
	default:
		return false;
	}
}

static bool omci_stage_path_rules(struct xpon_omci_ctx *ctx, u32 *rule_seq,
				  u16 bridge_id, u16 lan_port_id,
				  u16 wan_port_id, u16 uni_id, u8 uni_tp_type,
				  u16 mapper_id, u16 iwtp_id,
				  u16 gem_port_id, u16 alloc_id, u8 pcp)
{
	struct omci_vlan_filter wan_flt, lan_flt;
	struct omci_me_obj *obj;
	unsigned long idx;
	u16 covered_vids[32];
	u16 discarded_vids[32];
	u8 n_covered = 0, n_discarded = 0;
	bool saw_evtocd_specific = false;
	bool installed = false;

	omci_vlan_filter_read(ctx, wan_port_id, &wan_flt);
	omci_vlan_filter_read(ctx, lan_port_id, &lan_flt);

	/*
	 * 1. Extended VLAN Tagging Operation (ME 171) evaluated FIRST and
	 * intersected with WAN/LAN ME 84 filters (series semantics per G.988)
	 * so UNI-side VLAN rules only bind to the GEM/WAN port that permits
	 * their bridge-side VID.
	 */
	xa_for_each(&ctx->mib, idx, obj) {
		bool is_wan_ev = false;
		u8 i;

		if (obj->class_id != OMCI_ME_EXT_VLAN_TAG_OP ||
		    !obj->ext_vlan_count)
			continue;
		if (!omci_ext_vlan_matches_path(obj, lan_port_id, wan_port_id,
						uni_id, uni_tp_type, mapper_id,
						iwtp_id, &is_wan_ev))
			continue;

		for (i = 0; i < obj->ext_vlan_count; i++) {
			const u8 *e = obj->ext_vlan_rules[i];
			u32 w0 = get_unaligned_be32(&e[0]);
			u32 w1 = get_unaligned_be32(&e[4]);
			u32 w2 = get_unaligned_be32(&e[8]);
			u32 w3 = get_unaligned_be32(&e[12]);
			u8 f_out_p = (w0 >> 28) & 0xf;
			u8 f_in_p = (w1 >> 28) & 0xf;
			u16 f_in_vid = (w1 >> 15) & 0x1fff;
			u8 rm = (w2 >> 30) & 0x3;
			u8 t_in_p = (w3 >> 16) & 0xf;
			u16 t_in_vid = (w3 >> 3) & 0x1fff;

			if (rm == 3) {
				if (f_in_vid < 4095 &&
				    (f_in_p == 8 || f_in_p == 14))
					omci_vid_list_add(discarded_vids,
							  &n_discarded,
							  ARRAY_SIZE(discarded_vids),
							  f_in_vid);
				continue; /* Discard row */
			}

			if (f_out_p == 15 && f_in_p == 15) {
				/* Untagged -> push tag: expose network VID for pon0.<VID> */
				if (t_in_p < 15 && t_in_vid < 4095) {
					u8 out_pcp = (t_in_p < 8) ? t_in_p : 0xff;

					saw_evtocd_specific = true;
					if (!omci_vf_allows_tagged(&wan_flt, t_in_vid, out_pcp) ||
					    !omci_vf_allows_tagged(&lan_flt, t_in_vid, out_pcp))
						continue;
					if (!omci_vf_is_positive_vid(&wan_flt) &&
					    omci_bridge_other_wan_claims_vid(ctx, bridge_id,
									     wan_port_id,
									     t_in_vid))
						continue;
					if (pcp < 8 && out_pcp < 8 && out_pcp != pcp)
						continue;

					if (omci_install_rule(ctx, rule_seq,
							      uni_id & 0xff,
							      gem_port_id, alloc_id,
							      t_in_vid, pcp, false,
							      0xffff, 0xff, false)) {
						installed = true;
						omci_vid_list_add(covered_vids,
								  &n_covered,
								  ARRAY_SIZE(covered_vids),
								  t_in_vid);
					}
				} else if ((ctx->profile_quirks &
					    OMCI_OLT_QUIRK_ZTE_VLAN_TAG_MODE) &&
					   rm == 0) {
					if (!wan_flt.allow_untagged ||
					    !lan_flt.allow_untagged)
						continue;
					if (omci_install_rule(ctx, rule_seq,
							      uni_id & 0xff,
							      gem_port_id, alloc_id,
							      0xffff, pcp, false,
							      0xffff, 0xff, false))
						installed = true;
				}
			} else if (f_in_vid < 4095) {
				bool rw = (rm == 1 && t_in_p < 15 &&
					   t_in_vid < 4095 &&
					   t_in_vid != f_in_vid);
				u16 bridge_vid = (rw && !is_wan_ev) ?
						 t_in_vid : f_in_vid;
				u8 in_pcp = (f_in_p < 8) ? f_in_p : 0xff;
				u8 out_pcp = (t_in_p < 8) ? t_in_p : in_pcp;
				u8 mpcp = (f_in_p < 8) ? f_in_p : pcp;

				saw_evtocd_specific = true;
				if (rm == 1 && t_in_p == 15) {
					/* Tag stripped -> untagged on bridge */
					if (!wan_flt.allow_untagged ||
					    !lan_flt.allow_untagged)
						continue;
				} else {
					if (!omci_vf_allows_tagged(&wan_flt, bridge_vid, out_pcp))
						continue;
					if (!omci_vf_allows_tagged(&lan_flt, bridge_vid, out_pcp) &&
					    !(rw && omci_vf_allows_tagged(&lan_flt, f_in_vid, in_pcp)))
						continue;
					if (!omci_vf_is_positive_vid(&wan_flt) &&
					    omci_bridge_other_wan_claims_vid(ctx, bridge_id,
									     wan_port_id,
									     bridge_vid))
						continue;
				}
				if (pcp < 8 && out_pcp < 8 && out_pcp != pcp)
					continue;

				if (omci_install_rule(ctx, rule_seq, uni_id & 0xff,
						      gem_port_id, alloc_id,
						      f_in_vid, mpcp, rw,
						      rw ? t_in_vid : 0xffff,
						      (t_in_p < 8) ? t_in_p : 0xff,
						      false)) {
					installed = true;
					omci_vid_list_add(covered_vids,
							  &n_covered,
							  ARRAY_SIZE(covered_vids),
							  bridge_vid);
				}
			} else if (t_in_p < 15 && t_in_vid < 4095) {
				u8 out_pcp = (t_in_p < 8) ? t_in_p :
					     ((f_in_p < 8) ? f_in_p : 0xff);

				saw_evtocd_specific = true;
				if (!omci_vf_allows_tagged(&wan_flt, t_in_vid, out_pcp) ||
				    !omci_vf_allows_tagged(&lan_flt, t_in_vid, out_pcp))
					continue;
				if (!omci_vf_is_positive_vid(&wan_flt) &&
				    omci_bridge_other_wan_claims_vid(ctx, bridge_id,
								     wan_port_id,
								     t_in_vid))
					continue;
				if (pcp < 8 && out_pcp < 8 && out_pcp != pcp)
					continue;

				if (omci_install_rule(ctx, rule_seq, uni_id & 0xff,
						      gem_port_id, alloc_id,
						      t_in_vid, pcp, false,
						      0xffff, 0xff, false)) {
					installed = true;
					omci_vid_list_add(covered_vids,
							  &n_covered,
							  ARRAY_SIZE(covered_vids),
							  t_in_vid);
				}
			}
		}
	}

	/* 1b. Legacy VLAN Tagging Operation Configuration Data (ME 78) */
	xa_for_each(&ctx->mib, idx, obj) {
		u8 us_mode = 0, vpcp;
		u16 us_tci = 0, vid;

		if (obj->class_id != OMCI_ME_VLAN_TAG_OP_CFG)
			continue;
		if (!omci_vlan_tag_op_matches_path(obj, lan_port_id,
						   wan_port_id, uni_id,
						   uni_tp_type, mapper_id,
						   iwtp_id))
			continue;
		if (omci_mib_read_attr(obj, 0, &us_mode, 1) != 1 ||
		    (us_mode != 1 && us_mode != 2) ||
		    !omci_read_be16(obj, 1, &us_tci))
			continue;

		vid = us_tci & 0x0fff;
		vpcp = (us_tci >> 13) & 0x7;
		if (!vid || vid >= 4095)
			continue;

		saw_evtocd_specific = true;
		if (!omci_vf_allows_tagged(&wan_flt, vid, vpcp) ||
		    !omci_vf_allows_tagged(&lan_flt, vid, vpcp))
			continue;
		if (!omci_vf_is_positive_vid(&wan_flt) &&
		    omci_bridge_other_wan_claims_vid(ctx, bridge_id,
						     wan_port_id, vid))
			continue;
		if (pcp < 8 && vpcp != pcp)
			continue;
		if (omci_vid_list_has(covered_vids, n_covered, vid) ||
		    omci_vid_list_has(discarded_vids, n_discarded, vid))
			continue;

		if (omci_install_rule(ctx, rule_seq, uni_id & 0xff,
				      gem_port_id, alloc_id, vid, pcp,
				      false, 0xffff, 0xff, false)) {
			installed = true;
			omci_vid_list_add(covered_vids, &n_covered,
					  ARRAY_SIZE(covered_vids), vid);
		}
	}

	/*
	 * 2. VLAN Tagging Filter Data (ME 84): intersect WAN and LAN bridge
	 * port filters instead of taking their union, and skip VIDs already
	 * covered (or explicitly discarded) by ME 171/ME 78 above.
	 */
	if (omci_vf_is_positive_vid(&wan_flt)) {
		u8 i;

		for (i = 0; i < wan_flt.count; i++) {
			u16 vid = wan_flt.tci[i] & 0x0fff;
			u8 vpcp = (wan_flt.mode == OMCI_VF_POSITIVE_TCI) ?
				  ((wan_flt.tci[i] >> 13) & 0x7) : 0xff;
			u8 mpcp;

			if (!vid || vid >= 4095)
				continue;
			if (pcp < 8 && vpcp < 8 && vpcp != pcp)
				continue;
			mpcp = (vpcp < 8) ? vpcp : pcp;
			if (!omci_vf_allows_tagged(&lan_flt, vid, mpcp))
				continue;
			if (omci_vid_list_has(covered_vids, n_covered, vid) ||
			    omci_vid_list_has(discarded_vids, n_discarded, vid))
				continue;

			if (omci_install_rule(ctx, rule_seq, uni_id & 0xff,
					      gem_port_id, alloc_id,
					      vid, mpcp, false, 0xffff, 0xff,
					      false))
				installed = true;
		}
	} else if (omci_vf_is_positive_vid(&lan_flt)) {
		u8 i;

		for (i = 0; i < lan_flt.count; i++) {
			u16 vid = lan_flt.tci[i] & 0x0fff;
			u8 vpcp = (lan_flt.mode == OMCI_VF_POSITIVE_TCI) ?
				  ((lan_flt.tci[i] >> 13) & 0x7) : 0xff;
			u8 mpcp;

			if (!vid || vid >= 4095)
				continue;
			if (pcp < 8 && vpcp < 8 && vpcp != pcp)
				continue;
			mpcp = (vpcp < 8) ? vpcp : pcp;
			if (!omci_vf_allows_tagged(&wan_flt, vid, mpcp))
				continue;
			if (omci_bridge_other_wan_claims_vid(ctx, bridge_id,
							     wan_port_id, vid))
				continue;
			if (omci_vid_list_has(covered_vids, n_covered, vid) ||
			    omci_vid_list_has(discarded_vids, n_discarded, vid))
				continue;

			if (omci_install_rule(ctx, rule_seq, uni_id & 0xff,
					      gem_port_id, alloc_id,
					      vid, mpcp, false, 0xffff, 0xff,
					      false))
				installed = true;
		}
	}

	/*
	 * 3. Transparent fallback ONLY when neither ME 84 nor specific ME 171
	 * rules restricted tagged VLANs on this path (or both sides allow
	 * untagged-only forwarding with no tagged VLANs).
	 */
	if (!installed && !saw_evtocd_specific &&
	    ((wan_flt.mode == OMCI_VF_NONE && lan_flt.mode == OMCI_VF_NONE) ||
	     (wan_flt.mode == OMCI_VF_DISCARD_TAGGED &&
	      wan_flt.allow_untagged && lan_flt.allow_untagged))) {
		if (omci_install_rule(ctx, rule_seq, uni_id & 0xff,
				      gem_port_id, alloc_id,
				      0xffff, pcp, false, 0xffff, 0xff, false))
			installed = true;
	}

	return installed;
}

static void omci_stage_mapper_rules(struct xpon_omci_ctx *ctx, u32 *rule_seq,
				    u16 bridge_id, u16 lan_port_id,
				    u16 wan_port_id, u16 uni_id, u8 uni_tp_type,
				    struct omci_me_obj *mapper,
				    bool *any_installed)
{
	u16 iwtps[8] = {};
	u16 unique_iwtp = 0;
	bool all_same = true;
	int p;

	for (p = 0; p < 8; p++) {
		u16 ptr = 0;

		if (omci_read_be16(mapper, 1 + p, &ptr) &&
		    ptr && ptr != 0xffff) {
			iwtps[p] = ptr;
			if (!unique_iwtp)
				unique_iwtp = ptr;
			else if (unique_iwtp != ptr)
				all_same = false;
		}
	}

	if (!unique_iwtp)
		return;

	if (all_same) {
		u16 gem = 0, alloc = 0;

		if (omci_resolve_iwtp(ctx, unique_iwtp, false, &gem, &alloc)) {
			if (omci_stage_path_rules(ctx, rule_seq, bridge_id,
						  lan_port_id, wan_port_id,
						  uni_id, uni_tp_type,
						  mapper->entity_id, unique_iwtp,
						  gem, alloc, 0xff))
				*any_installed = true;
		}
		return;
	}

	for (p = 0; p < 8; p++) {
		u16 gem = 0, alloc = 0;

		if (!iwtps[p])
			continue;
		if (omci_resolve_iwtp(ctx, iwtps[p], false, &gem, &alloc)) {
			if (omci_stage_path_rules(ctx, rule_seq, bridge_id,
						  lan_port_id, wan_port_id,
						  uni_id, uni_tp_type,
						  mapper->entity_id, iwtps[p],
						  gem, alloc, (u8)p))
				*any_installed = true;
		}
	}
}

static void omci_mib_reconcile_services(struct xpon_omci_ctx *ctx)
{
	struct omci_me_obj *lan_port, *wan_port, *obj;
	unsigned long idx1, idx2;
	u32 rule_seq = 0;
	bool any = false;

	xpon_rules_clear_origin(ctx->xpon, XPON_UAPI_RULE_OMCI);

	/* Pass 1: MAC Bridge Port (ME 47) unicast graphs */
	xa_for_each(&ctx->mib, idx1, lan_port) {
		u16 bridge_id = 0, uni_id = 0;
		u8 lan_type = 0;

		if (lan_port->class_id != OMCI_ME_MAC_BRIDGE_PORT)
			continue;
		if (!omci_read_be16(lan_port, 0, &bridge_id) ||
		    omci_mib_read_attr(lan_port, 2, &lan_type, 1) != 1 ||
		    !omci_read_be16(lan_port, 3, &uni_id))
			continue;
		/* PPTP Eth UNI (1), IP Host (2), or VEIP (11) */
		if (lan_type != 1 && lan_type != 2 && lan_type != 11)
			continue;

		xa_for_each(&ctx->mib, idx2, wan_port) {
			u16 w_bridge = 0, tp_ptr = 0;
			u8 w_type = 0;

			if (wan_port->class_id != OMCI_ME_MAC_BRIDGE_PORT ||
			    wan_port == lan_port)
				continue;
			if (!omci_read_be16(wan_port, 0, &w_bridge) ||
			    w_bridge != bridge_id ||
			    omci_mib_read_attr(wan_port, 2, &w_type, 1) != 1 ||
			    !omci_read_be16(wan_port, 3, &tp_ptr))
				continue;

			/*
			 * Only unicast GEM IWTP (5) and 802.1p Mapper (3) carry
			 * bidirectional/upstream traffic; Multicast GEM IWTP (6)
			 * is downstream-only and handled exclusively by Pass 4.
			 */
			if (w_type == 5) {
				u16 gem = 0, alloc = 0;

				if (omci_resolve_iwtp(ctx, tp_ptr, false, &gem,
						      &alloc)) {
					if (omci_stage_path_rules(ctx, &rule_seq,
								  bridge_id,
								  lan_port->entity_id,
								  wan_port->entity_id,
								  uni_id, lan_type,
								  0, tp_ptr,
								  gem, alloc, 0xff))
						any = true;
				}
			} else if (w_type == 3) {
				struct omci_me_obj *mapper;

				mapper = omci_mib_find(ctx,
						       OMCI_ME_IEEE_8021P_MAPPER,
						       tp_ptr);
				if (mapper)
					omci_stage_mapper_rules(ctx, &rule_seq,
								bridge_id,
								lan_port->entity_id,
								wan_port->entity_id,
								uni_id, lan_type,
								mapper, &any);
			}
		}
	}

	/* Pass 2: Direct 802.1p Mapper -> VEIP/PPTP (without MAC bridge) */
	if (!any) {
		xa_for_each(&ctx->mib, idx1, obj) {
			u16 tp_ptr = 0;
			u8 tp_type = 0;

			if (obj->class_id != OMCI_ME_IEEE_8021P_MAPPER)
				continue;
			if (!omci_read_be16(obj, 0, &tp_ptr) ||
			    !tp_ptr || tp_ptr == 0xffff)
				continue;
			omci_mib_read_attr(obj, 12, &tp_type, 1);
			omci_stage_mapper_rules(ctx, &rule_seq, 0, 0, 0, tp_ptr,
						tp_type == 10 ? 11 : 1, obj,
						&any);
		}
	}

	/* Pass 3: Fallback — any active bidirectional GEM Port CTP with valid T-CONT */
	if (!any) {
		xa_for_each(&ctx->mib, idx1, obj) {
			struct omci_me_obj *tcont;
			u16 port = 0, tcont_ptr = 0, alloc = 0xffff;
			u8 dir = 3;

			if (obj->class_id != OMCI_ME_GEM_PORT_CTP)
				continue;
			if (!omci_read_be16(obj, 0, &port) ||
			    !omci_read_be16(obj, 1, &tcont_ptr))
				continue;
			omci_mib_read_attr(obj, 2, &dir, 1);
			if (dir == 2) /* downstream-only multicast */
				continue;
			tcont = omci_mib_find(ctx, OMCI_ME_TCONT, tcont_ptr);
			if (!tcont || !omci_read_be16(tcont, 0, &alloc) ||
			    alloc == 0xffff || alloc == 0x00ff)
				continue;
			omci_install_rule(ctx, &rule_seq, 0, port, alloc,
					  0xffff, 0xff, false, 0xffff, 0xff,
					  false);
		}
	}

	/* Pass 4: Downstream Multicast GEM IWTP (ME 281) + MCast Ops Profile (ME 309) */
	xa_for_each(&ctx->mib, idx1, obj) {
		struct omci_me_obj *mprof, *mc_port;
		u16 gem = 0, alloc = 0, mc_vid = 0xffff;
		u8 ds_tci[3] = {};
		bool emitted = false;

		if (obj->class_id != OMCI_ME_MCAST_GEM_IWTP)
			continue;
		if (!omci_resolve_iwtp(ctx, obj->entity_id, true, &gem, &alloc))
			continue;

		xa_for_each(&ctx->mib, idx2, mprof) {
			if (mprof->class_id != OMCI_ME_MCAST_OPS_PROFILE)
				continue;
			if (omci_mib_read_attr(mprof, 15, ds_tci, 3) == 3 &&
			    ds_tci[0] != 0) {
				u16 v = get_unaligned_be16(&ds_tci[1]) & 0x0fff;

				if (v && v < 4095) {
					mc_vid = v;
					break;
				}
			}
		}

		if (mc_vid < 4095) {
			omci_install_mcast_rule(ctx, &rule_seq, gem, mc_vid);
			continue;
		}

		/* Also honor ME 84 attached to a w_type=6 bridge port */
		xa_for_each(&ctx->mib, idx2, mc_port) {
			struct omci_vlan_filter mc_flt;
			u16 tp_ptr = 0;
			u8 w_type = 0, i;

			if (mc_port->class_id != OMCI_ME_MAC_BRIDGE_PORT)
				continue;
			if (omci_mib_read_attr(mc_port, 2, &w_type, 1) != 1 ||
			    w_type != 6 ||
			    !omci_read_be16(mc_port, 3, &tp_ptr) ||
			    tp_ptr != obj->entity_id)
				continue;

			omci_vlan_filter_read(ctx, mc_port->entity_id, &mc_flt);
			if (!omci_vf_is_positive_vid(&mc_flt))
				continue;
			for (i = 0; i < mc_flt.count; i++) {
				u16 v = mc_flt.tci[i] & 0x0fff;

				if (v && v < 4095) {
					omci_install_mcast_rule(ctx, &rule_seq,
								gem, v);
					emitted = true;
				}
			}
		}

		if (!emitted)
			omci_install_mcast_rule(ctx, &rule_seq, gem, 0xffff);
	}
}

static void omci_mib_apply_gem_ctp(struct xpon_omci_ctx *ctx,
				   struct omci_me_obj *obj, bool removed)
{
	struct xpon_device *xpon = ctx->xpon;
	__be16 raw_port = 0, raw_tcont_ptr = 0;
	u8 dir = XPON_UAPI_GEM_DIR_BIDIR;
	struct xpon_gem_info gem = {};
	struct omci_me_obj *tcont_obj;

	if (omci_mib_read_attr(obj, 0, &raw_port, 2) != 2)
		return;
	omci_mib_read_attr(obj, 1, &raw_tcont_ptr, 2);
	omci_mib_read_attr(obj, 2, &dir, 1);

	gem.gem_port_id = be16_to_cpu(raw_port);
	gem.me_id = obj->entity_id;
	gem.tcont_me_id = be16_to_cpu(raw_tcont_ptr);
	gem.direction = dir ? dir : XPON_UAPI_GEM_DIR_BIDIR;
	gem.type = (gem.direction == XPON_UAPI_GEM_DIR_ANI_TO_UNI) ?
		   XPON_UAPI_GEM_MULTICAST : XPON_UAPI_GEM_UNICAST;

	tcont_obj = omci_mib_find(ctx, OMCI_ME_TCONT, gem.tcont_me_id);
	if (tcont_obj) {
		__be16 a = 0;

		if (omci_mib_read_attr(tcont_obj, 0, &a, 2) == 2) {
			u16 aid = be16_to_cpu(a);

			if (aid != 0xffff && aid != 0x00ff)
				gem.tcont_alloc_id = aid;
		}
	}
	xpon_gem_set(xpon, &gem, !removed);
}

static void omci_mib_detect_veip_from_obj(struct xpon_omci_ctx *ctx,
					  struct omci_me_obj *obj)
{
	struct xpon_device *xpon = ctx->xpon;
	u8 onu_type, cfg_slot, type = 0, cand = XPON_VEIP_SLOT_AUTO;
	u16 ptr = 0;

	if (ctx->veip_slot_detected != XPON_VEIP_SLOT_AUTO)
		return;

	mutex_lock(&xpon->cfg_lock);
	onu_type = xpon->cfg.onu_type;
	cfg_slot = xpon->cfg.veip_slot;
	mutex_unlock(&xpon->cfg_lock);

	if (onu_type != XPON_ONU_TYPE_HGU || cfg_slot != XPON_VEIP_SLOT_AUTO)
		return;

	switch (obj->class_id) {
	case OMCI_ME_MAC_BRIDGE_PORT:
		if (omci_mib_read_attr(obj, 2, &type, 1) == 1 && type == 11 &&
		    omci_read_be16(obj, 3, &ptr) && (ptr & 0xff) == 0x01)
			cand = ptr >> 8;
		break;

	case OMCI_ME_EXT_VLAN_TAG_OP:
		if (omci_mib_read_attr(obj, 0, &type, 1) == 1 && type == 10 &&
		    omci_read_be16(obj, 6, &ptr) && (ptr & 0xff) == 0x01)
			cand = ptr >> 8;
		break;

	case OMCI_ME_VLAN_TAG_OP_CFG:
		if (omci_mib_read_attr(obj, 3, &type, 1) == 1 && type == 10 &&
		    omci_read_be16(obj, 4, &ptr) && (ptr & 0xff) == 0x01)
			cand = ptr >> 8;
		break;

	case OMCI_ME_IEEE_8021P_MAPPER:
		if (omci_mib_read_attr(obj, 12, &type, 1) == 1 && type == 10 &&
		    omci_read_be16(obj, 0, &ptr) && (ptr & 0xff) == 0x01)
			cand = ptr >> 8;
		break;

	default:
		return;
	}

	if (!xpon_omci_veip_slot_valid(cand))
		return;

	ctx->veip_slot_detected = cand;
	if (cand == ctx->veip_slot_effective)
		return;

	dev_dbg(xpon->parent,
		"xpon%u: OMCI auto-switched VEIP slot 0x%02x -> 0x%02x (port 0x%04x) from class=%u inst=0x%04x\n",
		xpon->id, ctx->veip_slot_effective, cand,
		xpon_omci_veip_port_id(cand), obj->class_id, obj->entity_id);
	omci_mib_sync_veip_slot(ctx);
}

static void omci_mib_apply_tcont(struct xpon_omci_ctx *ctx,
				 struct omci_me_obj *obj, bool removed,
				 bool rebind_gems)
{
	struct xpon_device *xpon = ctx->xpon;
	struct omci_me_obj *gem_obj;
	__be16 raw_alloc = 0;
	unsigned long idx;
	u16 alloc_id;
	u8 policy = 0;

	if (omci_mib_read_attr(obj, 0, &raw_alloc, 2) != 2)
		return;
	omci_mib_read_attr(obj, 2, &policy, 1);
	alloc_id = be16_to_cpu(raw_alloc);
	if (alloc_id == 0xffff || alloc_id == 0x00ff)
		return;

	xpon_tcont_set(xpon, alloc_id, obj->entity_id, policy, !removed);

	if (!rebind_gems)
		return;

	/*
	 * OLTs may create GEM Port Network CTP (ME 268) before programming
	 * T-CONT (ME 262) alloc_id. Re-apply any GEM CTP pointing to this
	 * T-CONT so its hardware and software tcont_alloc_id stays bound.
	 */
	xa_for_each(&ctx->mib, idx, gem_obj) {
		__be16 raw_tcont_ptr = 0;

		if (gem_obj->class_id != OMCI_ME_GEM_PORT_CTP)
			continue;
		if (omci_mib_read_attr(gem_obj, 1, &raw_tcont_ptr, 2) != 2)
			continue;
		if (be16_to_cpu(raw_tcont_ptr) == obj->entity_id)
			omci_mib_apply_gem_ctp(ctx, gem_obj, false);
	}
}

void omci_mib_apply_provisioning(struct xpon_omci_ctx *ctx,
				 struct omci_me_obj *obj, bool removed)
{
	struct xpon_device *xpon = ctx->xpon;

	switch (obj->class_id) {
	case OMCI_ME_TCONT:
		omci_mib_apply_tcont(ctx, obj, removed, true);
		omci_mib_reconcile_services(ctx);
		break;

	case OMCI_ME_GEM_PORT_CTP:
		omci_mib_apply_gem_ctp(ctx, obj, removed);
		omci_mib_reconcile_services(ctx);
		break;

	case OMCI_ME_PPTP_ETH_UNI: {
		u8 admin = 0;
		u16 uni_id = (ctx->profile_quirks &
			      OMCI_OLT_QUIRK_FULL_UNI_ENTITY_ID) ?
			     obj->entity_id : (obj->entity_id & 0xff);

		if ((ctx->profile_quirks & OMCI_OLT_QUIRK_IGNORE_UNSUPPORTED_UNI) &&
		    (obj->entity_id & 0xff) > xpon->uni_count)
			break;
		if (!removed && omci_mib_read_attr(obj, 4, &admin, 1) == 1)
			/* G.988: admin state 0=unlock(up), 1=lock(down) */
			xpon_uni_set_admin(xpon, uni_id, admin == 0);
		omci_mib_reconcile_services(ctx);
		break;
	}

	case OMCI_ME_MAC_BRIDGE_SVC: {
		if (removed) {
			omci_mib_delete_obj(ctx, OMCI_ME_MAC_BRIDGE_CFG,
					    obj->entity_id);
		} else {
			struct omci_me_obj *cfg;

			cfg = omci_mib_create_obj(ctx, OMCI_ME_MAC_BRIDGE_CFG,
						  obj->entity_id);
			if (cfg) {
				struct net_device *ndev = xpon_device_netdev(xpon);

				if (ndev)
					omci_mib_write_attr(cfg, 0, ndev->dev_addr,
							    ETH_ALEN);
			}
		}
		break;
	}

	case OMCI_ME_MAC_BRIDGE_PORT: {
		static const u16 port_children[] = {
			OMCI_ME_MAC_BRIDGE_PORT_DESIG,
			OMCI_ME_MAC_BRIDGE_PORT_FILTER,
			OMCI_ME_MAC_BRIDGE_PORT_TABLE,
			OMCI_ME_MAC_BRIDGE_PORT_PREASS,
		};
		size_t i;

		for (i = 0; i < ARRAY_SIZE(port_children); i++) {
			if (removed)
				omci_mib_delete_obj(ctx, port_children[i],
						    obj->entity_id);
			else
				omci_mib_create_obj(ctx, port_children[i],
						    obj->entity_id);
		}
		if (!removed)
			omci_mib_detect_veip_from_obj(ctx, obj);
		omci_mib_reconcile_services(ctx);
		break;
	}

	case OMCI_ME_GEM_IWTP:
	case OMCI_ME_MCAST_GEM_IWTP:
	case OMCI_ME_IEEE_8021P_MAPPER:
	case OMCI_ME_VLAN_TAG_FILTER:
	case OMCI_ME_VLAN_TAG_OP_CFG:
	case OMCI_ME_EXT_VLAN_TAG_OP:
	case OMCI_ME_VEIP:
		if (!removed)
			omci_mib_detect_veip_from_obj(ctx, obj);
		omci_mib_reconcile_services(ctx);
		break;

	case OMCI_ME_UNI_G: {
		u8 admin = 0;

		if (!removed && omci_mib_read_attr(obj, 1, &admin, 1) == 1)
			dev_dbg(xpon->parent,
				"xpon%u: OMCI UNI-G 0x%04x admin=%u\n",
				xpon->id, obj->entity_id, admin);
		break;
	}

	case OMCI_ME_MCAST_OPS_PROFILE: {
		u8 ver = 0, func = 0, fast_leave = 0;

		if (!removed) {
			omci_mib_read_attr(obj, 0, &ver, 1);
			omci_mib_read_attr(obj, 1, &func, 1);
			omci_mib_read_attr(obj, 2, &fast_leave, 1);
			dev_dbg(xpon->parent,
				"xpon%u: OMCI MCast Ops Profile 0x%04x igmp_ver=%u func=%u fast_leave=%u\n",
				xpon->id, obj->entity_id, ver, func, fast_leave);
		}
		omci_mib_reconcile_services(ctx);
		break;
	}

	case OMCI_ME_MCAST_SUB_CFG_INFO: {
		u8 me_type = 0;
		u16 prof_ptr = 0;

		if (!removed) {
			omci_mib_read_attr(obj, 0, &me_type, 1);
			omci_read_be16(obj, 1, &prof_ptr);
			dev_dbg(xpon->parent,
				"xpon%u: OMCI MCast Sub Cfg 0x%04x me_type=%u profile=0x%04x\n",
				xpon->id, obj->entity_id, me_type, prof_ptr);
		}
		omci_mib_reconcile_services(ctx);
		break;
	}

	case OMCI_ME_TIME_STATUS_MSG: {
		u8 domain = 0, clock_cls = 0;
		__be16 utc_off = 0;

		if (!removed) {
			omci_mib_read_attr(obj, 0, &domain, 1);
			omci_mib_read_attr(obj, 2, &utc_off, 2);
			omci_mib_read_attr(obj, 4, &clock_cls, 1);
			dev_dbg(xpon->parent,
				"xpon%u: OMCI Time Status Msg domain=%u utc_off=%u clock_class=%u\n",
				xpon->id, domain, be16_to_cpu(utc_off), clock_cls);
		}
		break;
	}

	case OMCI_ME_CTC_LOID_AUTH: {
		u8 status = 0;

		if (!removed && omci_mib_read_attr(obj, 3, &status, 1) == 1)
			dev_info(xpon->parent,
				 "xpon%u: OMCI CTC LOID auth status=%u\n",
				 xpon->id, status);
		break;
	}

	case OMCI_ME_GAL_ETH_PROFILE: {
		u16 max_payload = 0;

		if (!removed && omci_read_be16(obj, 0, &max_payload))
			dev_dbg(xpon->parent,
				"xpon%u: OMCI GAL Ethernet profile 0x%04x max_payload=%u\n",
				xpon->id, obj->entity_id, max_payload);
		break;
	}

	case OMCI_ME_TRAFFIC_DESCRIPTOR: {
		__be32 cir = 0, pir = 0, cbs = 0, pbs = 0;
		u8 cmode = 0, mtype = 0;

		if (!removed) {
			omci_mib_read_attr(obj, 0, &cir, 4);
			omci_mib_read_attr(obj, 1, &pir, 4);
			omci_mib_read_attr(obj, 2, &cbs, 4);
			omci_mib_read_attr(obj, 3, &pbs, 4);
			omci_mib_read_attr(obj, 4, &cmode, 1);
			omci_mib_read_attr(obj, 7, &mtype, 1);
			dev_dbg(xpon->parent,
				"xpon%u: OMCI Traffic Descriptor 0x%04x cir=%u pir=%u cbs=%u pbs=%u colour=%u meter=%u\n",
				xpon->id, obj->entity_id, be32_to_cpu(cir),
				be32_to_cpu(pir), be32_to_cpu(cbs),
				be32_to_cpu(pbs), cmode, mtype);
		}
		break;
	}

	case OMCI_ME_IP_HOST_CFG: {
		u8 opts = 0, ip[4] = {}, mask[4] = {}, gw[4] = {};

		if (!removed) {
			omci_mib_read_attr(obj, 0, &opts, 1);
			omci_mib_read_attr(obj, 3, ip, 4);
			omci_mib_read_attr(obj, 4, mask, 4);
			omci_mib_read_attr(obj, 5, gw, 4);
			dev_dbg(xpon->parent,
				"xpon%u: OMCI IP Host Config 0x%04x opts=%#x ip=%pI4 mask=%pI4 gw=%pI4\n",
				xpon->id, obj->entity_id, opts, ip, mask, gw);
		}
		break;
	}

	default:
		break;
	}
}

int omci_mib_delete_obj(struct xpon_omci_ctx *ctx, u16 class_id, u16 entity_id)
{
	struct omci_me_obj *obj;

	obj = xa_erase(&ctx->mib, omci_mib_key(class_id, entity_id));
	if (!obj)
		return -ENOENT;

	omci_mib_apply_provisioning(ctx, obj, true);
	kfree(obj);
	if (ctx->mib_objects)
		ctx->mib_objects--;
	return 0;
}

void omci_mib_clear(struct xpon_omci_ctx *ctx)
{
	struct omci_me_obj *obj;
	unsigned long idx;

	xa_for_each(&ctx->mib, idx, obj) {
		xa_erase(&ctx->mib, idx);
		kfree(obj);
	}
	ctx->mib_objects = 0;
	kfree(ctx->upload_items);
	ctx->upload_items = NULL;
	ctx->upload_count = 0;
}

static u8 omci_mib_resolve_veip_slot(struct xpon_omci_ctx *ctx)
{
	struct xpon_device *xpon = ctx->xpon;
	u8 cfg_slot;

	mutex_lock(&xpon->cfg_lock);
	cfg_slot = xpon->cfg.veip_slot;
	mutex_unlock(&xpon->cfg_lock);

	if (xpon_omci_veip_slot_valid(cfg_slot))
		return cfg_slot;
	if (xpon_omci_veip_slot_valid(ctx->veip_slot_detected))
		return ctx->veip_slot_detected;
	return xpon_omci_profile_veip_slot(ctx->profile_effective);
}

static void omci_mib_erase_obj_raw(struct xpon_omci_ctx *ctx,
				   u16 class_id, u16 entity_id)
{
	struct omci_me_obj *obj;

	obj = xa_erase(&ctx->mib, omci_mib_key(class_id, entity_id));
	if (!obj)
		return;

	kfree(obj);
	if (ctx->mib_objects)
		ctx->mib_objects--;
}

static void omci_mib_erase_veip(struct xpon_omci_ctx *ctx, u8 veip_slot)
{
	u16 slot_id, port_id;

	if (!xpon_omci_veip_slot_valid(veip_slot))
		return;

	slot_id = xpon_omci_veip_slot_id(veip_slot);
	port_id = xpon_omci_veip_port_id(veip_slot);

	if (xpon_omci_veip_slot_has_card(veip_slot)) {
		omci_mib_erase_obj_raw(ctx, OMCI_ME_CARDHOLDER, slot_id);
		omci_mib_erase_obj_raw(ctx, OMCI_ME_CIRCUIT_PACK, slot_id);
	}
	omci_mib_erase_obj_raw(ctx, OMCI_ME_VEIP, port_id);
	/* Preserve physical GbE UNI-G when VEIP shares integrated slot 1. */
	if (veip_slot != 0x01)
		omci_mib_erase_obj_raw(ctx, OMCI_ME_UNI_G, port_id);
}

static void omci_mib_seed_veip(struct xpon_omci_ctx *ctx, u8 veip_slot)
{
	struct omci_me_obj *obj;
	u16 slot_id = xpon_omci_veip_slot_id(veip_slot);
	u16 port_id = xpon_omci_veip_port_id(veip_slot);
	u8 u8v;

	if (xpon_omci_veip_slot_has_card(veip_slot)) {
		/* Cardholder + Circuit Pack for VEIP (type 48) */
		obj = omci_mib_create_obj(ctx, OMCI_ME_CARDHOLDER, slot_id);
		if (obj) {
			obj->seeded = true;
			u8v = 48;
			omci_mib_write_attr(obj, 0, &u8v, 1);
			omci_mib_write_attr(obj, 1, &u8v, 1);
			u8v = 1;
			omci_mib_write_attr(obj, 2, &u8v, 1);
		}
		obj = omci_mib_create_obj(ctx, OMCI_ME_CIRCUIT_PACK, slot_id);
		if (obj) {
			obj->seeded = true;
			u8v = 48;
			omci_mib_write_attr(obj, 0, &u8v, 1);
			u8v = 1;
			omci_mib_write_attr(obj, 1, &u8v, 1);
		}
	}
	obj = omci_mib_create_obj(ctx, OMCI_ME_VEIP, port_id);
	if (obj) {
		obj->seeded = true;
		u8v = 0;
		omci_mib_write_attr(obj, 0, &u8v, 1); /* unlocked */
		omci_mib_write_attr(obj, 1, &u8v, 1); /* enabled */
	}
	if (veip_slot != 0x01) {
		obj = omci_mib_create_obj(ctx, OMCI_ME_UNI_G, port_id);
		if (obj) {
			obj->seeded = true;
			u8v = 0;
			omci_mib_write_attr(obj, 1, &u8v, 1); /* unlocked */
			u8v = 2; /* Both OMCI and non-OMCI (G.988 §9.2.2) */
			omci_mib_write_attr(obj, 2, &u8v, 1);
		}
	}
}

void omci_mib_sync_veip_slot(struct xpon_omci_ctx *ctx)
{
	struct xpon_device *xpon = ctx->xpon;
	u8 old_slot = ctx->veip_slot_effective;
	u8 new_slot = XPON_VEIP_SLOT_AUTO;
	bool mib_changed = false;
	u8 onu_type;

	mutex_lock(&xpon->cfg_lock);
	onu_type = xpon->cfg.onu_type;
	mutex_unlock(&xpon->cfg_lock);

	if (onu_type != XPON_ONU_TYPE_HGU) {
		if (xpon_omci_veip_slot_valid(old_slot)) {
			omci_mib_erase_veip(ctx, old_slot);
			mib_changed = true;
		}
		ctx->veip_slot_effective = XPON_VEIP_SLOT_AUTO;
	} else {
		new_slot = omci_mib_resolve_veip_slot(ctx);
		if (old_slot == new_slot) {
			if (!omci_mib_find(ctx, OMCI_ME_VEIP,
					   xpon_omci_veip_port_id(new_slot))) {
				omci_mib_seed_veip(ctx, new_slot);
				mib_changed = true;
			}
		} else {
			omci_mib_erase_veip(ctx, old_slot);
			omci_mib_seed_veip(ctx, new_slot);
			mib_changed = true;
			ctx->veip_slot_effective = new_slot;
			dev_dbg(xpon->parent,
				"xpon%u: OMCI VEIP slot updated: 0x%02x -> 0x%02x (slot=0x%04x port=0x%04x)\n",
				xpon->id, old_slot, new_slot,
				xpon_omci_veip_slot_id(new_slot),
				xpon_omci_veip_port_id(new_slot));
		}
	}

	if (mib_changed) {
		kfree(ctx->upload_items);
		ctx->upload_items = NULL;
		ctx->upload_count = 0;
		ctx->last_valid = false;
		if (ctx->channel_up)
			omci_mib_reconcile_services(ctx);
	}
}

bool omci_mib_autodetect_veip_slot(struct xpon_omci_ctx *ctx, u8 mt,
				   u16 class_id, u16 entity_id,
				   const u8 *content, size_t content_len)
{
	u8 cand = XPON_VEIP_SLOT_AUTO;
	u8 hi = entity_id >> 8;

	/*
	 * Only react to mutating operations targeting VEIP equipment MEs so
	 * read-only GET probes never teleport or erase an active VEIP slot.
	 * Referencing MEs (Bridge Port, EVTOCD, VLAN Tag Op, 802.1p Mapper)
	 * are handled from parsed attributes in omci_mib_detect_veip_from_obj().
	 */
	if (ctx->veip_slot_detected != XPON_VEIP_SLOT_AUTO)
		return false;

	switch (class_id) {
	case OMCI_ME_VEIP:
		if ((mt == OMCI_MT_SET || mt == OMCI_MT_CREATE) &&
		    (entity_id & 0xff) == 0x01)
			cand = hi;
		break;

	case OMCI_ME_CARDHOLDER:
		if (mt == OMCI_MT_SET && (hi == 0x00 || hi == 0x01) &&
		    content_len >= 3) {
			u16 mask = get_unaligned_be16(&content[0]);
			size_t off = (mask & BIT(15)) ? 1 : 0;

			if ((mask & BIT(14)) && content_len >= 3 + off &&
			    content[2 + off] == 48 &&
			    xpon_omci_veip_slot_has_card(entity_id & 0xff))
				cand = entity_id & 0xff;
		}
		break;

	case OMCI_ME_CIRCUIT_PACK:
		if (hi == 0x00 || hi == 0x01) {
			u8 slot = entity_id & 0xff;

			if (!xpon_omci_veip_slot_has_card(slot))
				break;
			if (mt == OMCI_MT_CREATE && content_len >= 1 &&
			    content[0] == 48) {
				cand = slot;
			} else if (mt == OMCI_MT_SET && content_len >= 3) {
				u16 mask = get_unaligned_be16(&content[0]);

				if ((mask & BIT(15)) && content[2] == 48)
					cand = slot;
			}
		}
		break;

	default:
		return false;
	}

	if (!xpon_omci_veip_slot_valid(cand))
		return false;

	ctx->veip_slot_detected = cand;
	if (cand == ctx->veip_slot_effective)
		return false;

	dev_dbg(ctx->xpon->parent,
		"xpon%u: OMCI auto-switched VEIP slot 0x%02x -> 0x%02x (port 0x%04x) on mt=%u class=%u inst=0x%04x\n",
		ctx->xpon->id, ctx->veip_slot_effective, cand,
		xpon_omci_veip_port_id(cand), mt, class_id, entity_id);
	omci_mib_sync_veip_slot(ctx);
	return true;
}

void omci_mib_init_baseline(struct xpon_omci_ctx *ctx)
{
	struct xpon_device *xpon = ctx->xpon;
	struct omci_me_obj *obj;
	struct xpon_identity id;
	u8 onu_type, omcc_ver, u8v;
	__be16 u16v;
	u16 max_tconts, i;
	unsigned int unis;

	omci_mib_clear(ctx);
	xpon_device_get_identity(xpon, &id);

	mutex_lock(&xpon->cfg_lock);
	onu_type = xpon->cfg.onu_type;
	omcc_ver = xpon->cfg.omcc_version;
	mutex_unlock(&xpon->cfg_lock);

	max_tconts = min_t(u16, xpon->limits.max_tconts ? xpon->limits.max_tconts : 8, 16);
	unis = xpon_uni_count(xpon);

	/* ME 2: ONU Data */
	obj = omci_mib_create_obj(ctx, OMCI_ME_ONU_DATA, 0);
	if (obj) {
		u8v = 0;
		omci_mib_write_attr(obj, 0, &u8v, 1);
	}

	/* ME 256: ONU-G */
	obj = omci_mib_create_obj(ctx, OMCI_ME_ONU_G, 0);
	if (obj) {
		omci_mib_write_attr(obj, 0, id.vendor_id, 4);
		omci_mib_write_attr(obj, 1, id.hw_version,
				    strnlen(id.hw_version, 14));
		omci_mib_write_attr(obj, 2, id.serial_number, 8);
		u8v = 0; /* Priority controlled */
		omci_mib_write_attr(obj, 3, &u8v, 1);
		omci_mib_write_attr(obj, 6, &u8v, 1); /* Admin unlocked */
		omci_mib_write_attr(obj, 7, &u8v, 1); /* Oper enabled */
		omci_mib_write_attr(obj, 9, id.loid, strnlen(id.loid, 24));
		omci_mib_write_attr(obj, 10, id.loid_password,
				    strnlen(id.loid_password, 12));
	}

	/* ME 257: ONU2-G */
	obj = omci_mib_create_obj(ctx, OMCI_ME_ONU2_G, 0);
	if (obj) {
		omci_mib_write_attr(obj, 0, id.equipment_id,
				    strnlen(id.equipment_id, 20));
		omci_mib_write_attr(obj, 1, &omcc_ver, 1);
		u8v = 1; /* AES-128 */
		omci_mib_write_attr(obj, 3, &u8v, 1);
		omci_mib_write_attr(obj, 4, &u8v, 1);
		u16v = cpu_to_be16(64);
		omci_mib_write_attr(obj, 5, &u16v, 2);
		u8v = max_tconts;
		omci_mib_write_attr(obj, 6, &u8v, 1);
		u16v = cpu_to_be16(xpon->limits.max_gems ?
				   xpon->limits.max_gems : 64);
		omci_mib_write_attr(obj, 8, &u16v, 2);
		u16v = cpu_to_be16(0x007f); /* G.988 Connectivity capability */
		omci_mib_write_attr(obj, 10, &u16v, 2);
		u16v = cpu_to_be16(1); /* Priority queue scale factor */
		omci_mib_write_attr(obj, 13, &u16v, 2);
	}

	/* ME 7: Software Images 0 & 1 */
	for (i = 0; i < 2; i++) {
		obj = omci_mib_create_obj(ctx, OMCI_ME_SOFTWARE_IMAGE, i);
		if (obj) {
			omci_mib_write_attr(obj, 0, id.sw_version[i],
					    strnlen(id.sw_version[i], 14));
			u8v = (i == 0) ? 1 : 0;
			omci_mib_write_attr(obj, 1, &u8v, 1); /* committed */
			omci_mib_write_attr(obj, 2, &u8v, 1); /* active */
			u8v = 1;
			omci_mib_write_attr(obj, 3, &u8v, 1); /* valid */
		}
	}

	/* ME 131: OLT-G */
	omci_mib_create_obj(ctx, OMCI_ME_OLT_G, 0);

	/* ME 263: ANI-G (slot 0x8001) */
	obj = omci_mib_create_obj(ctx, OMCI_ME_ANI_G, 0x8001);
	if (obj) {
		u8v = 1;
		omci_mib_write_attr(obj, 0, &u8v, 1); /* SR ind */
		u16v = cpu_to_be16(max_tconts);
		omci_mib_write_attr(obj, 1, &u16v, 2);
		u16v = cpu_to_be16(48);
		omci_mib_write_attr(obj, 2, &u16v, 2); /* GEM block len */
	}

	/* ME 262: T-CONTs (0x8001..0x8000+N) & ME 277: Upstream Priority Queues */
	for (i = 0; i < max_tconts; i++) {
		u16 tcont_id = 0x8001 + i;

		obj = omci_mib_create_obj(ctx, OMCI_ME_TCONT, tcont_id);
		if (obj) {
			u16v = cpu_to_be16(0xffff);
			omci_mib_write_attr(obj, 0, &u16v, 2);
			u8v = 1;
			omci_mib_write_attr(obj, 2, &u8v, 1);
		}
		obj = omci_mib_create_obj(ctx, OMCI_ME_PRIORITY_QUEUE,
					  0x8000 + i);
		if (obj) {
			__be32 rel = cpu_to_be32(((u32)tcont_id << 16) | 0);

			u8v = 0;
			omci_mib_write_attr(obj, 0, &u8v, 1);
			u16v = cpu_to_be16(0x0080);
			omci_mib_write_attr(obj, 1, &u16v, 2);
			omci_mib_write_attr(obj, 2, &u16v, 2);
			omci_mib_write_attr(obj, 5, &rel, 4);
		}
	}

	/*
	 * Always expose physical GbE UNIs on slot 1 (0x0101..0x010N): both SFU
	 * and real HGU ONTs (e.g. MitraStar / TP-Link / Huawei / Nokia) carry
	 * Cardholder 0x0101 + CircuitPack 0x0101 + PPTP-Eth-UNI 0x0101..N, and
	 * ISP OLTs (e.g. Vivo) SET CircuitPack/PPTP-Eth-UNI 0x0101 even on HGU
	 * profiles.  HGU additionally exposes VEIP on slot 10 (0x010a / 0x0a01).
	 */
	{
		unsigned int cnt = unis ? unis : 1;

		/* Cardholder + Circuit Pack for GbE UNIs (type 47) */
		obj = omci_mib_create_obj(ctx, OMCI_ME_CARDHOLDER, 0x0101);
		if (obj) {
			u8v = 47;
			omci_mib_write_attr(obj, 0, &u8v, 1);
			omci_mib_write_attr(obj, 1, &u8v, 1);
			u8v = cnt;
			omci_mib_write_attr(obj, 2, &u8v, 1);
		}
		obj = omci_mib_create_obj(ctx, OMCI_ME_CIRCUIT_PACK, 0x0101);
		if (obj) {
			u8v = 47;
			omci_mib_write_attr(obj, 0, &u8v, 1);
			u8v = cnt;
			omci_mib_write_attr(obj, 1, &u8v, 1);
		}
		for (i = 1; i <= cnt; i++) {
			obj = omci_mib_create_obj(ctx, OMCI_ME_PPTP_ETH_UNI,
						  0x0100 + i);
			if (obj) {
				u8v = 47;
				omci_mib_write_attr(obj, 0, &u8v, 1);
				omci_mib_write_attr(obj, 1, &u8v, 1);
				u8v = 0;
				omci_mib_write_attr(obj, 4, &u8v, 1);
				omci_mib_write_attr(obj, 5, &u8v, 1);
				u16v = cpu_to_be16(1518);
				omci_mib_write_attr(obj, 7, &u16v, 2);
			}
			obj = omci_mib_create_obj(ctx, OMCI_ME_UNI_G,
						  0x0100 + i);
			if (obj) {
				u8v = 0;
				omci_mib_write_attr(obj, 1, &u8v, 1); /* unlocked */
				omci_mib_write_attr(obj, 2, &u8v, 1); /* OMCI only */
			}
		}
	}

	if (onu_type == XPON_ONU_TYPE_HGU) {
		u8 veip_slot = omci_mib_resolve_veip_slot(ctx);

		ctx->veip_slot_effective = veip_slot;
		omci_mib_seed_veip(ctx, veip_slot);
	} else {
		ctx->veip_slot_effective = XPON_VEIP_SLOT_AUTO;
	}

	/* ME 133: ONU Power Shedding */
	omci_mib_create_obj(ctx, OMCI_ME_ONU_POWER_SHEDDING, 0);

	/* ME 287: OMCI self-description (excluded from MIB upload) */
	omci_mib_create_obj(ctx, OMCI_ME_OMCI, 0);

	/* ME 440: Time Status Message */
	omci_mib_create_obj(ctx, OMCI_ME_TIME_STATUS_MSG, 0);

	/* ME 134: IP Host Config Data (baseline instance 0 for OLT management queries) */
	obj = omci_mib_create_obj(ctx, OMCI_ME_IP_HOST_CFG, 0);
	if (obj) {
		struct net_device *ndev = xpon_device_netdev(xpon);
		u8 zero4[4] = {};

		u8v = 0;
		omci_mib_write_attr(obj, 0, &u8v, 1);
		if (ndev)
			omci_mib_write_attr(obj, 1, ndev->dev_addr, ETH_ALEN);
		omci_mib_write_attr(obj, 3, zero4, 4);
		omci_mib_write_attr(obj, 4, zero4, 4);
		omci_mib_write_attr(obj, 5, zero4, 4);
		omci_mib_write_attr(obj, 8, zero4, 4);
		omci_mib_write_attr(obj, 9, zero4, 4);
		omci_mib_write_attr(obj, 10, zero4, 4);
	}

	{
		unsigned long idx;

		xa_for_each(&ctx->mib, idx, obj)
			obj->seeded = true;
	}

	omci_mib_refresh_identity(ctx);
	ctx->mib_sync = 0;
}

static struct omci_me_obj *
omci_mib_seed_profile_obj(struct xpon_omci_ctx *ctx, u8 profile,
			  u16 class_id, u16 entity_id)
{
	struct omci_me_obj *obj = omci_mib_create_obj(ctx, class_id, entity_id);

	if (obj) {
		obj->seeded = true;
		obj->owner_profile = profile;
	}
	return obj;
}

static void omci_mib_seed_zte(struct xpon_omci_ctx *ctx, u8 profile)
{
	struct xpon_identity id;
	struct omci_me_obj *obj;

	xpon_device_get_identity(ctx->xpon, &id);
	obj = omci_mib_seed_profile_obj(ctx, profile, OMCI_ME_ZTE_EXT_ONU_G, 0);
	if (obj)
		omci_mib_write_attr(obj, 2, id.equipment_id,
				    min_t(size_t, strnlen(id.equipment_id, 14), 14));
}

static void omci_mib_seed_huawei(struct xpon_omci_ctx *ctx, u8 profile)
{
	struct xpon_identity id;
	struct omci_me_obj *obj;
	size_t len, pos = 0;
	u8 parts, p = 0;
	__be16 u16v;

	xpon_device_get_identity(ctx->xpon, &id);

	omci_mib_seed_profile_obj(ctx, profile, OMCI_ME_HUAWEI_MGMT, 0);
	omci_mib_seed_profile_obj(ctx, profile, OMCI_ME_HUAWEI_VOIP_IMG, 0);

	obj = omci_mib_seed_profile_obj(ctx, profile, OMCI_ME_HUAWEI_QUEUE,
					0x0101);
	if (obj) {
		u16v = cpu_to_be16(0x0201);
		omci_mib_write_attr(obj, 0, &u16v, 2);
	}

	obj = omci_mib_seed_profile_obj(ctx, profile,
					OMCI_ME_HUAWEI_PRODUCT_ID, 0);
	if (obj) {
		len = strnlen(id.equipment_id, XPON_EQUIP_ID_LEN);
		parts = len ? DIV_ROUND_UP(len, 25) : 1;
		omci_mib_write_attr(obj, 0, &parts, 1);
		while (pos < len && p < 15) {
			u8 chunk = min_t(size_t, len - pos, 25);

			omci_mib_write_attr(obj, 1 + p, id.equipment_id + pos,
					    chunk);
			pos += chunk;
			p++;
		}
	}
}

static void omci_mib_seed_nokia(struct xpon_omci_ctx *ctx, u8 profile)
{
	struct xpon_device *xpon = ctx->xpon;
	struct xpon_identity id;
	struct omci_me_obj *obj;
	u8 u8v, i;
	u8 sn_buf[12] = {};

	xpon_device_get_identity(xpon, &id);

	obj = omci_mib_seed_profile_obj(ctx, profile,
					OMCI_ME_NOKIA_OPTICAL_SUP, 0x8001);
	if (obj) {
		u8v = 1;
		omci_mib_write_attr(obj, 0, &u8v, 1);
		omci_mib_write_attr(obj, 2, &u8v, 1);
		omci_mib_write_attr(obj, 4, &u8v, 1);
		omci_mib_write_attr(obj, 6, &u8v, 1);
		omci_mib_write_attr(obj, 8, &u8v, 1);
	}

	obj = omci_mib_seed_profile_obj(ctx, profile,
					OMCI_ME_NOKIA_ONT_GENERIC_V2, 0);
	if (obj) {
		memcpy(sn_buf, id.vendor_id, 4);
		memcpy(sn_buf + 4, id.serial_number, 8);
		omci_mib_write_attr(obj, 9, sn_buf, sizeof(sn_buf));
	}

	for (i = 0; i < (xpon->uni_count ? xpon->uni_count : 1); i++)
		omci_mib_seed_profile_obj(ctx, profile,
					  OMCI_ME_NOKIA_UNI_SUPP_V2,
					  0x0101 + i);
}

void omci_mib_reconcile_profile(struct xpon_omci_ctx *ctx, u8 old_profile,
				u8 new_profile)
{
	struct omci_me_obj *obj;
	unsigned long idx;

	if (old_profile != new_profile) {
		/* An identical class ID can have different layouts across OLTs. */
		xa_for_each(&ctx->mib, idx, obj) {
			const struct omci_me_class_desc *old_desc, *new_desc;

			old_desc = omci_find_class_profile(old_profile, obj->class_id);
			new_desc = omci_find_class_profile(new_profile, obj->class_id);
			if (old_desc != new_desc ||
			    (old_profile && obj->owner_profile == old_profile)) {
				xa_erase(&ctx->mib, idx);
				kfree(obj);
				if (ctx->mib_objects)
					ctx->mib_objects--;
			}
		}
		/* Do not serve an upload snapshot built with the old layouts. */
		kfree(ctx->upload_items);
		ctx->upload_items = NULL;
		ctx->upload_count = 0;
		ctx->last_valid = false;
	}

	switch (new_profile) {
	case XPON_OLT_PROFILE_ZTE:
		omci_mib_seed_zte(ctx, new_profile);
		break;
	case XPON_OLT_PROFILE_HUAWEI:
		omci_mib_seed_huawei(ctx, new_profile);
		break;
	case XPON_OLT_PROFILE_NOKIA_ALCL:
		omci_mib_seed_nokia(ctx, new_profile);
		break;
	default:
		break;
	}
}

/*
 * Synchronize ONU-G, ONU2-G, and Software Image MIB attributes from the active
 * xPON identity configuration. Called during baseline initialization and on
 * runtime identity/configuration updates.
 */
void omci_mib_refresh_identity(struct xpon_omci_ctx *ctx)
{
	struct xpon_device *xpon = ctx->xpon;
	struct xpon_identity id;
	struct omci_me_obj *obj;
	u8 omcc_ver;
	u8 i;

	xpon_device_get_identity(xpon, &id);
	mutex_lock(&xpon->cfg_lock);
	omcc_ver = xpon->cfg.omcc_version ? xpon->cfg.omcc_version : 0xa0;
	mutex_unlock(&xpon->cfg_lock);

	obj = omci_mib_find(ctx, OMCI_ME_ONU_G, 0);
	if (obj) {
		omci_mib_write_attr(obj, 0, id.vendor_id, XPON_VENDOR_ID_LEN);
		omci_mib_write_attr(obj, 1, id.hw_version,
				    strnlen(id.hw_version, XPON_VERSION_LEN));
		omci_mib_write_attr(obj, 2, id.serial_number, XPON_SN_LEN);
		omci_mib_write_attr(obj, 9, id.loid,
				    strnlen(id.loid, XPON_LOID_LEN));
		omci_mib_write_attr(obj, 10, id.loid_password,
				    strnlen(id.loid_password, XPON_LOID_PW_LEN));
	}

	obj = omci_mib_find(ctx, OMCI_ME_ONU2_G, 0);
	if (obj) {
		u8 equip[XPON_EQUIP_ID_LEN];

		/* Space-padded, as stock ONUs send it: Nokia OLTs compare all 20 bytes */
		memset(equip, ' ', sizeof(equip));
		memcpy(equip, id.equipment_id,
		       strnlen(id.equipment_id, sizeof(equip)));
		omci_mib_write_attr(obj, 0, equip, sizeof(equip));
		omci_mib_write_attr(obj, 1, &omcc_ver, 1);
	}

	for (i = 0; i < 2; i++) {
		u8 zero_hash[16] = {};

		obj = omci_mib_find(ctx, OMCI_ME_SOFTWARE_IMAGE, i);
		if (obj) {
			omci_mib_write_attr(obj, 0, id.sw_version[i],
					    strnlen(id.sw_version[i],
						    XPON_VERSION_LEN));
			omci_mib_write_attr(obj, 4, id.equipment_id,
					    strnlen(id.equipment_id,
						    XPON_EQUIP_ID_LEN));
			omci_mib_write_attr(obj, 5, zero_hash,
					    sizeof(zero_hash));
		}
	}
}

void omci_mib_sync_ctc_extension(struct xpon_omci_ctx *ctx)
{
	const struct omci_me_class_desc *desc;
	struct xpon_device *xpon = ctx->xpon;
	struct xpon_identity id;
	struct omci_me_obj *obj;
	bool enable;
	u8 onu_type, u8v;
	unsigned long idx;

	mutex_lock(&xpon->cfg_lock);
	enable = xpon->cfg.ctc_extension;
	onu_type = xpon->cfg.onu_type;
	mutex_unlock(&xpon->cfg_lock);

	if (enable) {
		xpon_device_get_identity(xpon, &id);

		obj = omci_mib_create_obj(ctx, OMCI_ME_CTC_OLT_LOCATION, 0);
		if (obj)
			obj->seeded = true;

		obj = omci_mib_create_obj(ctx, OMCI_ME_CTC_ONU_CAPABILITY, 0);
		if (obj) {
			obj->seeded = true;
			omci_mib_write_attr(obj, 0, "CTC ", 4);
			u8v = 0x30; /* CTC 3.0 */
			omci_mib_write_attr(obj, 1, &u8v, 1);
			u8v = (onu_type == XPON_ONU_TYPE_HGU) ? 1 : 0;
			omci_mib_write_attr(obj, 2, &u8v, 1);
			u8v = 0;
			omci_mib_write_attr(obj, 3, &u8v, 1);
		}

		obj = omci_mib_create_obj(ctx, OMCI_ME_CTC_LOID_AUTH, 0);
		if (obj) {
			obj->seeded = true;
			omci_mib_write_attr(obj, 0, "CTC ", 4);
			omci_mib_write_attr(obj, 1, id.loid,
					    strnlen(id.loid, 24));
			omci_mib_write_attr(obj, 2, id.loid_password,
					    strnlen(id.loid_password, 12));
			u8v = 0;
			omci_mib_write_attr(obj, 3, &u8v, 1);
		}
	} else {
		/* also what the OLT created, or the upload still lists it */
		xa_for_each(&ctx->mib, idx, obj) {
			desc = omci_find_class_profile(ctx->profile_effective,
						       obj->class_id);
			if (!desc || !(desc->flags & OMCI_ME_F_CTC))
				continue;
			xa_erase(&ctx->mib, idx);
			kfree(obj);
			if (ctx->mib_objects)
				ctx->mib_objects--;
		}
	}
}

u16 omci_mib_prepare_upload(struct xpon_omci_ctx *ctx)
{
	struct omci_me_obj *obj;
	unsigned long idx;
	u16 cap = 0, count = 0;
	struct omci_upload_item *items;

	kfree(ctx->upload_items);
	ctx->upload_items = NULL;
	ctx->upload_count = 0;

	/* Worst-case chunks: up to 16 per ME (e.g. Huawei 373 with 16 attrs) */
	xa_for_each(&ctx->mib, idx, obj)
		cap += 16;

	if (!cap)
		return 0;

	items = kcalloc(cap, sizeof(*items), GFP_KERNEL);
	if (!items)
		return 0;

	xa_for_each(&ctx->mib, idx, obj) {
		const struct omci_me_class_desc *desc =
			omci_find_class_profile(ctx->profile_effective, obj->class_id);
		u16 rem = obj->present_mask;

		if (desc && (desc->flags & OMCI_ME_F_NO_UPLOAD))
			continue;

		if (!rem) {
			if (count < cap) {
				items[count].class_id = obj->class_id;
				items[count].entity_id = obj->entity_id;
				count++;
			}
			continue;
		}
		while (rem && count < cap) {
			u16 out_mask = 0;
			size_t out_len = 0;

			omci_mib_pack_attrs(ctx, obj, rem,
					    items[count].data,
					    OMCI_UPLOAD_PAYLOAD_MAX,
					    &out_mask, &out_len);
			if (!out_mask)
				break;
			items[count].class_id = obj->class_id;
			items[count].entity_id = obj->entity_id;
			items[count].attr_mask = out_mask;
			items[count].data_len = out_len;
			count++;
			rem &= ~out_mask;
		}
	}

	ctx->upload_items = items;
	ctx->upload_count = count;
	return count;
}

int xpon_omci_mib_get(struct xpon_device *xpon, u16 class_id, u16 entity_id,
		      u16 *attr_mask, u8 *data, size_t *len)
{
	struct xpon_omci_ctx *ctx = xpon->omci;
	struct omci_me_obj *obj;
	u16 req_mask, out_mask = 0;
	size_t out_len = 0;

	if (!ctx)
		return -ENODEV;

	mutex_lock(&ctx->lock);
	obj = omci_mib_find(ctx, class_id, entity_id);
	if (!obj) {
		mutex_unlock(&ctx->lock);
		return -ENOENT;
	}
	req_mask = *attr_mask ? *attr_mask : obj->present_mask;
	omci_mib_pack_attrs(ctx, obj, req_mask, data, *len, &out_mask, &out_len);
	*attr_mask = out_mask;
	*len = out_len;
	mutex_unlock(&ctx->lock);
	return 0;
}

int xpon_omci_mib_set(struct xpon_device *xpon, u16 class_id, u16 entity_id,
		      u16 attr_mask, const u8 *data, size_t len)
{
	struct xpon_omci_ctx *ctx = xpon->omci;
	struct omci_me_obj *obj;

	if (!ctx)
		return -ENODEV;

	mutex_lock(&ctx->lock);
	obj = omci_mib_find(ctx, class_id, entity_id);
	if (!obj) {
		obj = omci_mib_create_obj(ctx, class_id, entity_id);
		if (!obj) {
			mutex_unlock(&ctx->lock);
			return -ENOMEM;
		}
		obj->origin = OMCI_ME_ORIGIN_LOCAL;
	}
	omci_mib_apply_attrs(ctx, obj, attr_mask, data, len, false);
	/*
	 * Per ITU-T G.988, mib_data_sync tracks only OLT-originated mutating
	 * OMCI requests. Incrementing it on local userspace writes would
	 * desynchronize the ONU from the OLT and force a MIB Reset on the
	 * next audit or reconnect.
	 */
	mutex_unlock(&ctx->lock);
	xpon_queue_event(xpon, XPON_EVENT_OMCI);
	return 0;
}

int xpon_omci_mib_del(struct xpon_device *xpon, u16 class_id, u16 entity_id)
{
	struct xpon_omci_ctx *ctx = xpon->omci;
	int ret;

	if (!ctx)
		return -ENODEV;

	mutex_lock(&ctx->lock);
	ret = omci_mib_delete_obj(ctx, class_id, entity_id);
	mutex_unlock(&ctx->lock);
	if (!ret)
		xpon_queue_event(xpon, XPON_EVENT_OMCI);
	return ret;
}

void omci_mib_replay_provisioning(struct xpon_omci_ctx *ctx)
{
	struct omci_me_obj *obj;
	unsigned long idx;

	xa_for_each(&ctx->mib, idx, obj) {
		if (obj->class_id == OMCI_ME_TCONT)
			omci_mib_apply_tcont(ctx, obj, false, false);
	}
	xa_for_each(&ctx->mib, idx, obj) {
		if (obj->class_id == OMCI_ME_GEM_PORT_CTP)
			omci_mib_apply_gem_ctp(ctx, obj, false);
	}
	omci_mib_reconcile_services(ctx);
}

void xpon_omci_mib_reset(struct xpon_device *xpon)
{
	struct xpon_omci_ctx *ctx = xpon->omci;

	if (!ctx)
		return;

	/*
	 * Clear OMCI-provisioned forwarding rules without wiping PLOAM-owned
	 * T-CONTs, OMCC GEM, or GEM encryption state.
	 */
	xpon_rules_clear_origin(xpon, XPON_UAPI_RULE_OMCI);

	mutex_lock(&ctx->lock);
	omci_mib_init_baseline(ctx);
	omci_mib_reconcile_profile(ctx, 0, ctx->profile_effective);
	omci_mib_sync_ctc_extension(ctx);
	ctx->operational = false;
	mutex_unlock(&ctx->lock);

	xpon_set_omci_operational(xpon, false);
	dev_dbg(xpon->parent, "xpon%u: OMCI MIB reset\n", xpon->id);
	xpon_queue_event(xpon, XPON_EVENT_OMCI);
}

/*
 * Render the full MIB index (one line per instance) or, when rules is true,
 * the raw Extended VLAN rule rows (ME 171). Returns a kvmalloc'd buffer that
 * the caller frees with kvfree(), since provisioned lines outgrow PAGE_SIZE.
 */
char *xpon_omci_mib_dump_text(struct xpon_device *xpon, bool rules,
			      size_t *len)
{
	struct xpon_omci_ctx *ctx = xpon->omci;
	struct omci_me_obj *obj;
	unsigned long idx;
	size_t size = 0, pos = 0;
	char *buf;
	u8 i;

	*len = 0;
	if (!ctx)
		return NULL;

	mutex_lock(&ctx->lock);
	xa_for_each(&ctx->mib, idx, obj)
		size += rules ? obj->ext_vlan_count * 64 : 128;
	buf = kvmalloc(size + 1, GFP_KERNEL);
	if (!buf) {
		mutex_unlock(&ctx->lock);
		return NULL;
	}
	xa_for_each(&ctx->mib, idx, obj) {
		const struct omci_me_class_desc *desc;

		if (rules) {
			for (i = 0; i < obj->ext_vlan_count; i++)
				pos += scnprintf(buf + pos, size + 1 - pos,
						 "entity=0x%04x rule=%16phN\n",
						 obj->entity_id,
						 obj->ext_vlan_rules[i]);
			continue;
		}
		desc = omci_find_class_profile(ctx->profile_effective,
					       obj->class_id);
		pos += scnprintf(buf + pos, size + 1 - pos,
				 "class=%u(%s) entity=0x%04x mask=0x%04x origin=%u\n",
				 obj->class_id, desc ? desc->name : "vendor",
				 obj->entity_id, obj->present_mask, obj->origin);
	}
	mutex_unlock(&ctx->lock);
	*len = pos;
	return buf;
}
