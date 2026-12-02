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

/* Helper to convert optical power in nW to OMCI 0.002 dBm (2s complement s16).
 * Uses a compact integer log10 approximation so no floating point is needed.
 */
static s16 nw_to_omci_dbm_2e3(u32 power_nw)
{
	/* Reference: 1 mW = 1,000,000 nW = 0 dBm.
	 * Each factor of 2 is ~3.0103 dB = 1505 units of 0.002 dB.
	 */
	s32 dbm_milli;
	u64 p = power_nw;
	int shifts = 0;

	if (!power_nw)
		return -32768; /* -inf / no signal */

	/* Normalize p into [1000000, 2000000) (i.e. [1mW, 2mW)) */
	while (p < 1000000ULL && shifts > -30) {
		p <<= 1;
		shifts--;
	}
	while (p >= 2000000ULL && shifts < 20) {
		p >>= 1;
		shifts++;
	}

	/* Linear interpolation for 10*log10(p / 1e6) inside [1, 2): ~0..3.010 dB */
	dbm_milli = shifts * 3010 +
		    (s32)div_u64((p - 1000000ULL) * 3010ULL, 1000000U);
	return clamp_t(s32, dbm_milli / 2, -32768, 32767);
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
	if (!desc)
		desc = omci_find_class(class_id);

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
			rx_dbm = cpu_to_be16((u16)nw_to_omci_dbm_2e3(t.rx_power_nw));
			tx_dbm = cpu_to_be16((u16)nw_to_omci_dbm_2e3(t.tx_power_nw));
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

	if (!desc)
		desc = omci_find_class(obj->class_id);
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

static void omci_install_rule(struct xpon_omci_ctx *ctx, u32 *rule_seq,
			      u16 uni_id, u16 gem_port_id, u16 alloc_id,
			      u16 match_vid, u8 match_pcp, bool has_rewrite,
			      u16 treat_vid, u8 treat_pcp, bool drop)
{
	struct xpon_rule rule = {};

	rule.id = 0x10000000U | (++(*rule_seq) & 0x0fffffffU);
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

	if (!xpon_rule_apply(ctx->xpon, &rule))
		dev_dbg(ctx->xpon->parent,
			"xpon%u: OMCI rule GEM=%u alloc=%u vid=%u pcp=%u%s\n",
			ctx->xpon->id, gem_port_id, alloc_id,
			rule.match.outer_vid, rule.match.outer_pcp,
			rule.action.push_outer ? " (rewrite)" : "");
}

static bool omci_ext_vlan_matches_path(struct omci_me_obj *ev,
				       u16 lan_port_id, u16 wan_port_id,
				       u16 uni_id, u8 uni_tp_type,
				       u16 mapper_id)
{
	u8 assoc_type = 0;
	u16 assoc_ptr = 0;

	if (omci_mib_read_attr(ev, 0, &assoc_type, 1) != 1 ||
	    !omci_read_be16(ev, 6, &assoc_ptr))
		return false;

	switch (assoc_type) {
	case 0: /* MAC bridge port */
		return (lan_port_id && assoc_ptr == lan_port_id) ||
		       (wan_port_id && assoc_ptr == wan_port_id);
	case 2: /* PPTP Ethernet UNI */
		return uni_tp_type == 1 && assoc_ptr == uni_id;
	case 3: /* IEEE 802.1p mapper */
		return mapper_id && assoc_ptr == mapper_id;
	case 10: /* VEIP */
		return uni_tp_type == 11 && assoc_ptr == uni_id;
	default:
		return false;
	}
}

static bool omci_stage_path_rules(struct xpon_omci_ctx *ctx, u32 *rule_seq,
				  u16 lan_port_id, u16 wan_port_id,
				  u16 uni_id, u8 uni_tp_type, u16 mapper_id,
				  u16 gem_port_id, u16 alloc_id, u8 pcp)
{
	struct omci_me_obj *obj;
	unsigned long idx;
	bool installed = false;

	/* 1. VLAN Tagging Filter Data (ME 84) on WAN or LAN bridge port */
	xa_for_each(&ctx->mib, idx, obj) {
		u8 list[24], num = 0, i;

		if (obj->class_id != OMCI_ME_VLAN_TAG_FILTER)
			continue;
		if (obj->entity_id != wan_port_id &&
		    obj->entity_id != lan_port_id)
			continue;
		if (omci_mib_read_attr(obj, 0, list, sizeof(list)) != sizeof(list))
			continue;
		omci_mib_read_attr(obj, 2, &num, 1);
		if (num > 12)
			num = 12;
		for (i = 0; i < num; i++) {
			u16 tci = get_unaligned_be16(&list[i * 2]);
			u16 vid = tci & 0x0fff;

			if (vid && vid < 4095) {
				omci_install_rule(ctx, rule_seq, uni_id & 0xff,
						  gem_port_id, alloc_id,
						  vid, pcp, false, 0xffff, 0xff,
						  false);
				installed = true;
			}
		}
	}

	/* 2. Extended VLAN Tagging Operation (ME 171) */
	xa_for_each(&ctx->mib, idx, obj) {
		u8 i;

		if (obj->class_id != OMCI_ME_EXT_VLAN_TAG_OP ||
		    !obj->ext_vlan_count)
			continue;
		if (!omci_ext_vlan_matches_path(obj, lan_port_id, wan_port_id,
						uni_id, uni_tp_type, mapper_id))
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

			if (rm == 3)
				continue; /* Discard row */

			if (f_out_p == 15 && f_in_p == 15) {
				/* Untagged -> push tag: expose network VID for pon0.<VID> */
				if (t_in_p < 15 && t_in_vid < 4095) {
					omci_install_rule(ctx, rule_seq,
							  uni_id & 0xff,
							  gem_port_id, alloc_id,
							  t_in_vid, pcp, false,
							  0xffff, 0xff, false);
					installed = true;
				} else if ((ctx->profile_quirks &
					    OMCI_OLT_QUIRK_ZTE_VLAN_TAG_MODE) &&
					   rm == 0) {
					omci_install_rule(ctx, rule_seq,
							  uni_id & 0xff,
							  gem_port_id, alloc_id,
							  0xffff, pcp, false,
							  0xffff, 0xff, false);
					installed = true;
				}
			} else if (f_in_vid < 4095) {
				bool rw = (rm == 1 && t_in_p < 15 &&
					   t_in_vid < 4095 &&
					   t_in_vid != f_in_vid);
				u8 mpcp = (f_in_p < 8) ? f_in_p : pcp;

				omci_install_rule(ctx, rule_seq, uni_id & 0xff,
						  gem_port_id, alloc_id,
						  f_in_vid, mpcp, rw,
						  rw ? t_in_vid : 0xffff,
						  (t_in_p < 8) ? t_in_p : 0xff,
						  false);
				installed = true;
			} else if (t_in_p < 15 && t_in_vid < 4095) {
				omci_install_rule(ctx, rule_seq, uni_id & 0xff,
						  gem_port_id, alloc_id,
						  t_in_vid, pcp, false,
						  0xffff, 0xff, false);
				installed = true;
			}
		}
	}

	/* 3. Transparent fallback if no VLAN filter/ext-vlan was attached */
	if (!installed) {
		omci_install_rule(ctx, rule_seq, uni_id & 0xff,
				  gem_port_id, alloc_id,
				  0xffff, pcp, false, 0xffff, 0xff, false);
		installed = true;
	}

	return installed;
}

static void omci_stage_mapper_rules(struct xpon_omci_ctx *ctx, u32 *rule_seq,
				    u16 lan_port_id, u16 wan_port_id,
				    u16 uni_id, u8 uni_tp_type,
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
			if (omci_stage_path_rules(ctx, rule_seq, lan_port_id,
						  wan_port_id, uni_id,
						  uni_tp_type, mapper->entity_id,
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
			if (omci_stage_path_rules(ctx, rule_seq, lan_port_id,
						  wan_port_id, uni_id,
						  uni_tp_type, mapper->entity_id,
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

	/* Pass 1: MAC Bridge Port (ME 47) graphs */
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

			if (w_type == 5 || w_type == 6) {
				u16 gem = 0, alloc = 0;
				bool mc = (w_type == 6);

				if (omci_resolve_iwtp(ctx, tp_ptr, mc, &gem,
						      &alloc)) {
					if (omci_stage_path_rules(ctx, &rule_seq,
								  lan_port->entity_id,
								  wan_port->entity_id,
								  uni_id, lan_type,
								  0, gem, alloc, 0xff))
						any = true;
				}
			} else if (w_type == 3) {
				struct omci_me_obj *mapper;

				mapper = omci_mib_find(ctx,
						       OMCI_ME_IEEE_8021P_MAPPER,
						       tp_ptr);
				if (mapper)
					omci_stage_mapper_rules(ctx, &rule_seq,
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
			omci_stage_mapper_rules(ctx, &rule_seq, 0, 0, tp_ptr,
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
		struct omci_me_obj *mprof;
		struct xpon_rule rule = {};
		u16 gem = 0, alloc = 0, mc_vid = 0xffff;
		u8 ds_tci[3] = {};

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

		rule.id = 0x10000000U | (++rule_seq & 0x0fffffffU);
		rule.origin = XPON_UAPI_RULE_OMCI;
		rule.dir = XPON_UAPI_RULE_DOWNSTREAM;
		rule.priority = (mc_vid < 4096) ? 120 : 220;
		rule.wire_id = gem;
		rule.match.tag_count = (mc_vid < 4096) ? 1 : 0;
		rule.match.outer_vid = mc_vid;
		rule.match.outer_pcp = 0xff;
		rule.match.inner_vid = 0xffff;
		rule.match.inner_pcp = 0xff;
		xpon_rule_apply(ctx->xpon, &rule);
	}
}

void omci_mib_apply_provisioning(struct xpon_omci_ctx *ctx,
				 struct omci_me_obj *obj, bool removed)
{
	struct xpon_device *xpon = ctx->xpon;

	switch (obj->class_id) {
	case OMCI_ME_TCONT: {
		__be16 raw_alloc = 0;
		u16 alloc_id;
		u8 policy = 0;

		if (omci_mib_read_attr(obj, 0, &raw_alloc, 2) != 2)
			return;
		omci_mib_read_attr(obj, 2, &policy, 1);
		alloc_id = be16_to_cpu(raw_alloc);
		if (alloc_id == 0xffff || alloc_id == 0x00ff)
			return;
		xpon_tcont_set(xpon, alloc_id, obj->entity_id, policy, !removed);
		omci_mib_reconcile_services(ctx);
		break;
	}

	case OMCI_ME_GEM_PORT_CTP: {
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
		omci_mib_reconcile_services(ctx);
		break;
	}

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

	/* Dynamic ONU type: HGU exposes VEIP (ME 329), SFU exposes PPTP Eth UNIs */
	if (onu_type == XPON_ONU_TYPE_HGU) {
		/* Cardholder + Circuit Pack for VEIP (type 48) */
		obj = omci_mib_create_obj(ctx, OMCI_ME_CARDHOLDER, 0x010a);
		if (obj) {
			u8v = 48;
			omci_mib_write_attr(obj, 0, &u8v, 1);
			omci_mib_write_attr(obj, 1, &u8v, 1);
			u8v = 1;
			omci_mib_write_attr(obj, 2, &u8v, 1);
		}
		obj = omci_mib_create_obj(ctx, OMCI_ME_CIRCUIT_PACK, 0x010a);
		if (obj) {
			u8v = 48;
			omci_mib_write_attr(obj, 0, &u8v, 1);
			u8v = 1;
			omci_mib_write_attr(obj, 1, &u8v, 1);
		}
		obj = omci_mib_create_obj(ctx, OMCI_ME_VEIP, 0x0a01);
		if (obj) {
			u8v = 0;
			omci_mib_write_attr(obj, 0, &u8v, 1); /* unlocked */
			omci_mib_write_attr(obj, 1, &u8v, 1); /* enabled */
		}
		obj = omci_mib_create_obj(ctx, OMCI_ME_UNI_G, 0x0a01);
		if (obj) {
			u8v = 0;
			omci_mib_write_attr(obj, 1, &u8v, 1); /* unlocked */
			omci_mib_write_attr(obj, 2, &u8v, 1); /* OMCI only */
		}
	} else {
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
	u8 onu_type, u8v, i;
	__be16 u16v;
	u8 sn_buf[12] = {};

	xpon_device_get_identity(xpon, &id);
	mutex_lock(&xpon->cfg_lock);
	onu_type = xpon->cfg.onu_type;
	mutex_unlock(&xpon->cfg_lock);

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

	/*
	 * Nokia GPON HGU/VEIP mode: pre-seed T-CONT 0x8000/0x8001, GEM
	 * CTP/IWTP 256/257, 802.1p mappers 1/2 and MAC bridge 1 -> VEIP.
	 */
	if (onu_type == XPON_ONU_TYPE_HGU) {
		static const u16 seed_tcont[2] = { 0x8000, 0x8001 };
		static const u16 seed_alloc[2] = { 256, 257 };
		static const u16 seed_mapper[2] = { 1, 2 };

		for (i = 0; i < 2; i++) {
			obj = omci_mib_seed_profile_obj(ctx, profile,
							OMCI_ME_TCONT,
							seed_tcont[i]);
			if (obj) {
				u16v = cpu_to_be16(seed_alloc[i]);
				omci_mib_write_attr(obj, 0, &u16v, 2);
			}

			obj = omci_mib_seed_profile_obj(ctx, profile,
							OMCI_ME_GEM_PORT_CTP,
							seed_alloc[i]);
			if (obj) {
				u16v = cpu_to_be16(seed_alloc[i]);
				omci_mib_write_attr(obj, 0, &u16v, 2);
				u16v = cpu_to_be16(seed_tcont[i]);
				omci_mib_write_attr(obj, 1, &u16v, 2);
				u8v = XPON_UAPI_GEM_DIR_BIDIR;
				omci_mib_write_attr(obj, 2, &u8v, 1);
				u16v = cpu_to_be16(seed_tcont[i]);
				omci_mib_write_attr(obj, 3, &u16v, 2);
			}

			obj = omci_mib_seed_profile_obj(ctx, profile,
							OMCI_ME_GEM_IWTP,
							seed_alloc[i]);
			if (obj) {
				u16v = cpu_to_be16(seed_alloc[i]);
				omci_mib_write_attr(obj, 0, &u16v, 2);
				u8v = 5; /* 802.1p mapper */
				omci_mib_write_attr(obj, 1, &u8v, 1);
				u16v = cpu_to_be16(seed_mapper[i]);
				omci_mib_write_attr(obj, 2, &u16v, 2);
				u16v = cpu_to_be16(0x0a01);
				omci_mib_write_attr(obj, 3, &u16v, 2);
			}

			obj = omci_mib_seed_profile_obj(ctx, profile,
							OMCI_ME_IEEE_8021P_MAPPER,
							seed_mapper[i]);
			if (obj) {
				u8 pbit;

				u16v = cpu_to_be16(0xffff);
				omci_mib_write_attr(obj, 0, &u16v, 2);
				u16v = cpu_to_be16(seed_alloc[i]);
				for (pbit = 0; pbit < 8; pbit++)
					omci_mib_write_attr(obj, 1 + pbit,
							    &u16v, 2);
			}
		}

		obj = omci_mib_seed_profile_obj(ctx, profile,
						OMCI_ME_MAC_BRIDGE_SVC, 1);
		if (obj) {
			u8v = 1;
			omci_mib_write_attr(obj, 0, &u8v, 1);
			omci_mib_write_attr(obj, 1, &u8v, 1);
			omci_mib_write_attr(obj, 2, &u8v, 1);
		}

		/* Bridge port 1 -> VEIP (TP type 11, 0x0a01) */
		obj = omci_mib_seed_profile_obj(ctx, profile,
						OMCI_ME_MAC_BRIDGE_PORT, 1);
		if (obj) {
			u16v = cpu_to_be16(1);
			omci_mib_write_attr(obj, 0, &u16v, 2);
			u8v = 1;
			omci_mib_write_attr(obj, 1, &u8v, 1);
			u8v = 11;
			omci_mib_write_attr(obj, 2, &u8v, 1);
			u16v = cpu_to_be16(0x0a01);
			omci_mib_write_attr(obj, 3, &u16v, 2);
		}

		/* Bridge port 2 -> 802.1p mapper 2 (HSI) */
		obj = omci_mib_seed_profile_obj(ctx, profile,
						OMCI_ME_MAC_BRIDGE_PORT, 2);
		if (obj) {
			u16v = cpu_to_be16(1);
			omci_mib_write_attr(obj, 0, &u16v, 2);
			u8v = 2;
			omci_mib_write_attr(obj, 1, &u8v, 1);
			u8v = 3;
			omci_mib_write_attr(obj, 2, &u8v, 1);
			u16v = cpu_to_be16(2);
			omci_mib_write_attr(obj, 3, &u16v, 2);
		}
	}
}

void omci_mib_reconcile_profile(struct xpon_omci_ctx *ctx, u8 old_profile,
				u8 new_profile)
{
	struct omci_me_obj *obj;
	unsigned long idx;

	if (old_profile && old_profile != new_profile) {
		xa_for_each(&ctx->mib, idx, obj) {
			if (obj->owner_profile == old_profile && obj->seeded) {
				xa_erase(&ctx->mib, idx);
				kfree(obj);
				if (ctx->mib_objects)
					ctx->mib_objects--;
			}
		}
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

void omci_mib_sync_ctc_extension(struct xpon_omci_ctx *ctx)
{
	static const u16 ctc_classes[] = {
		OMCI_ME_CTC_OLT_LOCATION,
		OMCI_ME_CTC_ONU_CAPABILITY,
		OMCI_ME_CTC_LOID_AUTH,
	};
	struct xpon_device *xpon = ctx->xpon;
	struct xpon_identity id;
	struct omci_me_obj *obj;
	bool enable;
	u8 onu_type, u8v;
	size_t i;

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
		for (i = 0; i < ARRAY_SIZE(ctc_classes); i++) {
			obj = xa_erase(&ctx->mib,
				       omci_mib_key(ctc_classes[i], 0));
			if (obj) {
				kfree(obj);
				if (ctx->mib_objects)
					ctx->mib_objects--;
			}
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
			omci_find_class(obj->class_id);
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
	}
	omci_mib_apply_attrs(ctx, obj, attr_mask, data, len, false);
	ctx->mib_sync = (ctx->mib_sync + 1) & 0xff;
	if (!ctx->mib_sync)
		ctx->mib_sync = 1;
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
	dev_info(xpon->parent, "xpon%u: OMCI MIB reset\n", xpon->id);
	xpon_queue_event(xpon, XPON_EVENT_OMCI);
}

ssize_t xpon_omci_mib_dump_text(struct xpon_device *xpon, char *buf, size_t len)
{
	struct xpon_omci_ctx *ctx = xpon->omci;
	struct omci_me_obj *obj;
	unsigned long idx;
	ssize_t pos = 0;

	if (!ctx)
		return 0;

	mutex_lock(&ctx->lock);
	xa_for_each(&ctx->mib, idx, obj) {
		const struct omci_me_class_desc *desc = omci_find_class(obj->class_id);

		if (pos >= len - 64)
			break;
		pos += scnprintf(buf + pos, len - pos,
				 "class=%u(%s) entity=0x%04x mask=0x%04x\n",
				 obj->class_id, desc ? desc->name : "vendor",
				 obj->entity_id, obj->present_mask);
	}
	mutex_unlock(&ctx->lock);
	return pos;
}
