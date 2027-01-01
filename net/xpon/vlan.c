// SPDX-License-Identifier: GPL-2.0-only
/*
 * Vendor-agnostic xPON VLAN translation, inversion, filtering (ITU-T G.988
 * ME 84 / ME 171), DSCP-to-PCP mapping, PCP drop-precedence decode/encode,
 * IGMP tagging, undo/restore, and software fallback engine.
 */

#include <linux/errno.h>
#include <linux/export.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/rculist.h>
#include <linux/rcupdate.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <net/xpon/datapath.h>

#include "internal.h"

#define XPON_VLAN_FILTER_VID_MASK	0x0fff
#define XPON_VLAN_FILTER_PCP_MASK	0xe000
#define XPON_VLAN_FILTER_TCI_MASK	0xefff

struct xpon_vlan_filter_entry {
	struct list_head list;
	struct rcu_head rcu;
	struct xpon_vlan_filter filter;
};

static void xpon_vlan_filter_free_rcu(struct rcu_head *head)
{
	struct xpon_vlan_filter_entry *entry =
		container_of(head, struct xpon_vlan_filter_entry, rcu);

	kfree(entry);
}

static void xpon_vlan_port_cfg_default(struct xpon_vlan_port_cfg *pcfg)
{
	memset(pcfg, 0, sizeof(*pcfg));
	pcfg->input_tpid = ETH_P_8021Q;
	pcfg->output_tpid = ETH_P_8021Q;
	pcfg->ds_mode = XPON_DS_MODE_INVERSE;
	pcfg->ds_mode_mask = XPON_DS_MASK_ALL;
	pcfg->ds_unmatch = XPON_DS_UNMATCH_FORWARD;
	pcfg->enable_default_rule = true;
}

static const struct xpon_vlan_port_cfg *
xpon_vlan_port_cfg_ptr(const struct xpon_vlan_cfg *cfg, u16 uni_id)
{
	if (uni_id >= 1 && uni_id <= XPON_DP_MAX_UNIS)
		return &cfg->uni_port_cfg[uni_id - 1];
	return &cfg->default_port_cfg;
}

static void xpon_vlan_snapshot_cfg(struct xpon_device *xpon,
				   struct xpon_vlan_cfg *cfg)
{
	spin_lock_bh(&xpon->dp_lock);
	*cfg = xpon->vlan_cfg;
	spin_unlock_bh(&xpon->dp_lock);
}

void xpon_vlan_init_locked(struct xpon_device *xpon)
{
	struct xpon_vlan_cfg *cfg = &xpon->vlan_cfg;
	unsigned int i;

	memset(cfg, 0, sizeof(*cfg));
	cfg->vlan_enable = true;
	cfg->uni_filter_enable = true;
	cfg->pcp_mode = XPON_PCP_MODE_8P0D;

	for (i = 0; i < XPON_DSCP_MAP_SIZE; i++)
		cfg->dscp_map[i] = i >> 3;

	xpon_vlan_port_cfg_default(&cfg->default_port_cfg);
	for (i = 0; i < XPON_DP_MAX_UNIS; i++)
		xpon_vlan_port_cfg_default(&cfg->uni_port_cfg[i]);
}

static void xpon_vlan_filter_clear_internal(struct xpon_device *xpon);

void xpon_vlan_cleanup(struct xpon_device *xpon)
{
	xpon_vlan_filter_clear_internal(xpon);
}

static bool xpon_vlan_tpid_valid(__be16 tpid, u8 mode, bool is_match)
{
	if (!tpid)
		return true;
	if (is_match && mode == XPON_TPID_MATCH_CUSTOM)
		return true;
	if (!is_match && mode == XPON_TPID_ACT_CUSTOM)
		return true;
	return eth_type_vlan(tpid);
}

static bool xpon_vlan_has_legacy_rewrite(const struct xpon_vlan_action *act,
					 bool outer)
{
	if (act->pop_tags || act->push_outer || act->push_inner)
		return false;

	if (outer) {
		return act->new_outer_tpid ||
		       (act->new_outer_vid &&
			act->new_outer_vid != XPON_VID_ANY) ||
		       (act->new_outer_pcp &&
			act->new_outer_pcp != XPON_PCP_PRESERVE) ||
		       act->new_outer_tpid_mode != XPON_TPID_ACT_DEFAULT ||
		       act->new_outer_vid_mode != XPON_VID_ACT_VALUE ||
		       act->new_outer_pcp_mode != XPON_PCP_ACT_VALUE ||
		       act->new_outer_dei != XPON_DEI_ACT_PRESERVE;
	}

	return act->new_inner_tpid ||
	       (act->new_inner_vid && act->new_inner_vid != XPON_VID_ANY) ||
	       (act->new_inner_pcp &&
		act->new_inner_pcp != XPON_PCP_PRESERVE) ||
	       act->new_inner_tpid_mode != XPON_TPID_ACT_DEFAULT ||
	       act->new_inner_vid_mode != XPON_VID_ACT_VALUE ||
	       act->new_inner_pcp_mode != XPON_PCP_ACT_VALUE ||
	       act->new_inner_dei != XPON_DEI_ACT_PRESERVE;
}

/**
 * xpon_vlan_validate_rule - validate a rule's VLAN match and action fields
 * @rule: rule to validate
 *
 * Accepts wildcard sentinels (XPON_TAG_COUNT_ANY, XPON_VID_ANY, XPON_PCP_ANY)
 * and zero-initialized extended fields from legacy callers.
 *
 * Returns 0 if valid, or a negative errno (-EINVAL, -EOPNOTSUPP).
 */
int xpon_vlan_validate_rule(const struct xpon_rule *rule)
{
	const struct xpon_vlan_match *m;
	const struct xpon_vlan_action *a;
	unsigned int in_tags, out_tags;

	if (!rule)
		return -EINVAL;

	if (rule->dir != XPON_UAPI_RULE_UPSTREAM &&
	    rule->dir != XPON_UAPI_RULE_DOWNSTREAM &&
	    rule->dir != XPON_UAPI_RULE_BIDIR)
		return -EINVAL;

	if (rule->ext_match_count > XPON_MAX_CLS_MATCHES)
		return -EINVAL;
	if (rule->ext_match_count && !rule->ext_match)
		return -EINVAL;

	m = &rule->match;
	a = &rule->action;

	if (m->tag_count > XPON_MAX_TAGS && m->tag_count != XPON_TAG_COUNT_ANY)
		return -EOPNOTSUPP;

	if (m->outer_tpid_mode > XPON_TPID_MATCH_CUSTOM ||
	    m->inner_tpid_mode > XPON_TPID_MATCH_CUSTOM)
		return -EINVAL;

	if (!xpon_vlan_tpid_valid(m->outer_tpid, m->outer_tpid_mode, true) ||
	    !xpon_vlan_tpid_valid(m->inner_tpid, m->inner_tpid_mode, true))
		return -EOPNOTSUPP;

	if (m->outer_vid > VLAN_VID_MASK && m->outer_vid != XPON_VID_ANY)
		return -EINVAL;
	if (m->inner_vid > VLAN_VID_MASK && m->inner_vid != XPON_VID_ANY)
		return -EINVAL;

	if (m->outer_pcp > 7 && m->outer_pcp != XPON_PCP_ANY)
		return -EINVAL;
	if (m->inner_pcp > 7 && m->inner_pcp != XPON_PCP_ANY)
		return -EINVAL;

	if ((m->outer_dei_valid && m->outer_dei > 1) ||
	    (m->inner_dei_valid && m->inner_dei > 1))
		return -EINVAL;

	if (a->new_outer_tpid_mode > XPON_TPID_ACT_CUSTOM ||
	    a->new_inner_tpid_mode > XPON_TPID_ACT_CUSTOM ||
	    a->new_outer_vid_mode > XPON_VID_ACT_PRESERVE ||
	    a->new_inner_vid_mode > XPON_VID_ACT_PRESERVE ||
	    a->new_outer_pcp_mode > XPON_PCP_ACT_PRESERVE ||
	    a->new_inner_pcp_mode > XPON_PCP_ACT_PRESERVE ||
	    a->new_outer_dei > XPON_DEI_ACT_COPY_OUTER ||
	    a->new_inner_dei > XPON_DEI_ACT_COPY_OUTER)
		return -EINVAL;

	if (!xpon_vlan_tpid_valid(a->new_outer_tpid, a->new_outer_tpid_mode,
				  false) ||
	    !xpon_vlan_tpid_valid(a->new_inner_tpid, a->new_inner_tpid_mode,
				  false))
		return -EOPNOTSUPP;

	if (a->new_outer_vid_mode == XPON_VID_ACT_VALUE &&
	    a->new_outer_vid > VLAN_VID_MASK &&
	    a->new_outer_vid != XPON_VID_ANY)
		return -EINVAL;
	if (a->new_inner_vid_mode == XPON_VID_ACT_VALUE &&
	    a->new_inner_vid > VLAN_VID_MASK &&
	    a->new_inner_vid != XPON_VID_ANY)
		return -EINVAL;

	if (a->new_outer_pcp_mode == XPON_PCP_ACT_VALUE &&
	    a->new_outer_pcp > 7 && a->new_outer_pcp != XPON_PCP_PRESERVE)
		return -EINVAL;
	if (a->new_inner_pcp_mode == XPON_PCP_ACT_VALUE &&
	    a->new_inner_pcp > 7 && a->new_inner_pcp != XPON_PCP_PRESERVE)
		return -EINVAL;

	if (a->drop)
		return 0;

	if (m->tag_count == XPON_TAG_COUNT_ANY) {
		if (a->pop_tags > XPON_MAX_TAGS)
			return -EINVAL;
		return 0;
	}

	in_tags = m->tag_count;
	if (a->pop_tags > in_tags)
		return -EINVAL;

	out_tags = in_tags - a->pop_tags + !!a->push_inner + !!a->push_outer;
	if (out_tags > XPON_MAX_TAGS)
		return -EOPNOTSUPP;

	if (in_tags < 1 &&
	    (a->new_outer_tpid_mode == XPON_TPID_ACT_COPY_INNER ||
	     a->new_inner_tpid_mode == XPON_TPID_ACT_COPY_INNER ||
	     a->new_outer_vid_mode == XPON_VID_ACT_COPY_INNER ||
	     a->new_inner_vid_mode == XPON_VID_ACT_COPY_INNER ||
	     a->new_outer_pcp_mode == XPON_PCP_ACT_COPY_INNER ||
	     a->new_inner_pcp_mode == XPON_PCP_ACT_COPY_INNER ||
	     a->new_outer_dei == XPON_DEI_ACT_COPY_INNER ||
	     a->new_inner_dei == XPON_DEI_ACT_COPY_INNER))
		return -EINVAL;

	if (in_tags < 2 &&
	    (a->new_outer_tpid_mode == XPON_TPID_ACT_COPY_OUTER ||
	     a->new_inner_tpid_mode == XPON_TPID_ACT_COPY_OUTER ||
	     a->new_outer_vid_mode == XPON_VID_ACT_COPY_OUTER ||
	     a->new_inner_vid_mode == XPON_VID_ACT_COPY_OUTER ||
	     a->new_outer_pcp_mode == XPON_PCP_ACT_COPY_OUTER ||
	     a->new_inner_pcp_mode == XPON_PCP_ACT_COPY_OUTER ||
	     a->new_outer_dei == XPON_DEI_ACT_COPY_OUTER ||
	     a->new_inner_dei == XPON_DEI_ACT_COPY_OUTER))
		return -EINVAL;

	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_validate_rule);

static bool xpon_vlan_tpid_match_overlap(__be16 ta, u8 ma, __be16 tb, u8 mb)
{
	__be16 eff_a = ta, eff_b = tb;

	if (ma == XPON_TPID_MATCH_ANY && !ta)
		return true;
	if (mb == XPON_TPID_MATCH_ANY && !tb)
		return true;

	if (ma == XPON_TPID_MATCH_8100)
		eff_a = htons(ETH_P_8021Q);
	if (mb == XPON_TPID_MATCH_8100)
		eff_b = htons(ETH_P_8021Q);

	if (eff_a && eff_b)
		return eff_a == eff_b;

	if (ma == XPON_TPID_MATCH_INPUT && mb == XPON_TPID_MATCH_OUTPUT)
		return false;
	if (ma == XPON_TPID_MATCH_OUTPUT && mb == XPON_TPID_MATCH_INPUT)
		return false;

	return true;
}

/**
 * xpon_vlan_rules_overlap - check whether two VLAN match specs can both hit
 * @a: first VLAN match
 * @b: second VLAN match
 */
bool xpon_vlan_rules_overlap(const struct xpon_vlan_match *a,
			     const struct xpon_vlan_match *b)
{
	if (!a || !b)
		return false;

	if (a->tag_count != XPON_TAG_COUNT_ANY &&
	    b->tag_count != XPON_TAG_COUNT_ANY &&
	    a->tag_count != b->tag_count)
		return false;

	if (a->ethertype && b->ethertype && a->ethertype != b->ethertype)
		return false;

	if (a->tag_count == 0 || b->tag_count == 0)
		return true;

	if (!xpon_vlan_tpid_match_overlap(a->outer_tpid, a->outer_tpid_mode,
					  b->outer_tpid, b->outer_tpid_mode))
		return false;
	if (a->outer_vid != XPON_VID_ANY && b->outer_vid != XPON_VID_ANY &&
	    a->outer_vid != b->outer_vid)
		return false;
	if (a->outer_pcp != XPON_PCP_ANY && b->outer_pcp != XPON_PCP_ANY &&
	    a->outer_pcp != b->outer_pcp)
		return false;
	if (a->outer_dei_valid && b->outer_dei_valid &&
	    a->outer_dei != b->outer_dei)
		return false;

	if (a->tag_count == 1 || b->tag_count == 1)
		return true;

	if (!xpon_vlan_tpid_match_overlap(a->inner_tpid, a->inner_tpid_mode,
					  b->inner_tpid, b->inner_tpid_mode))
		return false;
	if (a->inner_vid != XPON_VID_ANY && b->inner_vid != XPON_VID_ANY &&
	    a->inner_vid != b->inner_vid)
		return false;
	if (a->inner_pcp != XPON_PCP_ANY && b->inner_pcp != XPON_PCP_ANY &&
	    a->inner_pcp != b->inner_pcp)
		return false;
	if (a->inner_dei_valid && b->inner_dei_valid &&
	    a->inner_dei != b->inner_dei)
		return false;

	return true;
}
EXPORT_SYMBOL_GPL(xpon_vlan_rules_overlap);

struct xpon_vlan_tag_spec {
	__be16 tpid;
	u16 vid;
	u8 pcp;
	u8 dei;
	u8 tpid_mode;
	u8 vid_mode;
	u8 pcp_mode;
	u8 dei_mode;
	bool dei_valid;
};

static void xpon_vlan_tag_spec_any(struct xpon_vlan_tag_spec *s)
{
	memset(s, 0, sizeof(*s));
	s->vid = XPON_VID_ANY;
	s->pcp = XPON_PCP_ANY;
	s->tpid_mode = XPON_TPID_MATCH_ANY;
}

static void xpon_vlan_match_to_spec(const struct xpon_vlan_match *m, bool outer,
				    struct xpon_vlan_tag_spec *s)
{
	xpon_vlan_tag_spec_any(s);
	if (outer) {
		s->tpid = m->outer_tpid;
		s->tpid_mode = m->outer_tpid_mode;
		s->vid = m->outer_vid;
		s->pcp = m->outer_pcp;
		s->dei_valid = m->outer_dei_valid;
		s->dei = m->outer_dei;
	} else {
		s->tpid = m->inner_tpid;
		s->tpid_mode = m->inner_tpid_mode;
		s->vid = m->inner_vid;
		s->pcp = m->inner_pcp;
		s->dei_valid = m->inner_dei_valid;
		s->dei = m->inner_dei;
	}
}

static void xpon_vlan_action_to_spec(const struct xpon_vlan_action *a,
				     bool outer, struct xpon_vlan_tag_spec *s)
{
	memset(s, 0, sizeof(*s));
	if (outer) {
		s->tpid = a->new_outer_tpid;
		s->tpid_mode = a->new_outer_tpid_mode;
		s->vid = a->new_outer_vid;
		s->vid_mode = a->new_outer_vid_mode;
		s->pcp = a->new_outer_pcp;
		s->pcp_mode = a->new_outer_pcp_mode;
		s->dei_mode = a->new_outer_dei;
	} else {
		s->tpid = a->new_inner_tpid;
		s->tpid_mode = a->new_inner_tpid_mode;
		s->vid = a->new_inner_vid;
		s->vid_mode = a->new_inner_vid_mode;
		s->pcp = a->new_inner_pcp;
		s->pcp_mode = a->new_inner_pcp_mode;
		s->dei_mode = a->new_inner_dei;
	}
}

/* Port of SDK calc_down_sub_filter(): compute DS match tag from US action */
static void xpon_vlan_calc_down_filter(const struct xpon_vlan_match *up_m,
				       const struct xpon_vlan_tag_spec *act,
				       u8 ds_mask,
				       struct xpon_vlan_tag_spec *out)
{
	struct xpon_vlan_tag_spec in_inner, in_outer;

	xpon_vlan_tag_spec_any(out);
	xpon_vlan_match_to_spec(up_m, false, &in_inner);
	xpon_vlan_match_to_spec(up_m, true, &in_outer);

	if (ds_mask & XPON_DS_MASK_TPID) {
		switch (act->tpid_mode) {
		case XPON_TPID_ACT_8100:
			out->tpid_mode = XPON_TPID_MATCH_8100;
			out->tpid = htons(ETH_P_8021Q);
			break;
		case XPON_TPID_ACT_INPUT:
			out->tpid_mode = XPON_TPID_MATCH_INPUT;
			break;
		case XPON_TPID_ACT_OUTPUT:
			out->tpid_mode = XPON_TPID_MATCH_OUTPUT;
			break;
		case XPON_TPID_ACT_COPY_INNER:
			if (up_m->tag_count >= 2) {
				out->tpid_mode = in_inner.tpid_mode;
				out->tpid = in_inner.tpid;
			} else if (up_m->tag_count == 1) {
				out->tpid_mode = in_outer.tpid_mode;
				out->tpid = in_outer.tpid;
			}
			break;
		case XPON_TPID_ACT_COPY_OUTER:
			if (up_m->tag_count >= 1) {
				out->tpid_mode = in_outer.tpid_mode;
				out->tpid = in_outer.tpid;
			}
			break;
		case XPON_TPID_ACT_CUSTOM:
		case XPON_TPID_ACT_DEFAULT:
		default:
			if (act->tpid) {
				out->tpid = act->tpid;
				out->tpid_mode = (act->tpid == htons(ETH_P_8021Q)) ?
						 XPON_TPID_MATCH_8100 :
						 XPON_TPID_MATCH_CUSTOM;
			}
			break;
		}
	}

	if (ds_mask & XPON_DS_MASK_PCP) {
		switch (act->pcp_mode) {
		case XPON_PCP_ACT_COPY_INNER:
			out->pcp = (up_m->tag_count >= 2) ? in_inner.pcp :
				   (up_m->tag_count == 1 ? in_outer.pcp : XPON_PCP_ANY);
			break;
		case XPON_PCP_ACT_COPY_OUTER:
			out->pcp = (up_m->tag_count >= 1) ? in_outer.pcp : XPON_PCP_ANY;
			break;
		case XPON_PCP_ACT_FROM_DSCP:
		case XPON_PCP_ACT_PRESERVE:
			out->pcp = XPON_PCP_ANY;
			break;
		case XPON_PCP_ACT_VALUE:
		default:
			out->pcp = (act->pcp <= 7) ? act->pcp : XPON_PCP_ANY;
			break;
		}
	}

	if (ds_mask & XPON_DS_MASK_DEI) {
		switch (act->dei_mode) {
		case XPON_DEI_ACT_SET_0:
			out->dei_valid = true;
			out->dei = 0;
			break;
		case XPON_DEI_ACT_SET_1:
			out->dei_valid = true;
			out->dei = 1;
			break;
		case XPON_DEI_ACT_COPY_INNER:
			if (up_m->tag_count >= 2) {
				out->dei_valid = in_inner.dei_valid;
				out->dei = in_inner.dei;
			} else if (up_m->tag_count == 1) {
				out->dei_valid = in_outer.dei_valid;
				out->dei = in_outer.dei;
			}
			break;
		case XPON_DEI_ACT_COPY_OUTER:
			if (up_m->tag_count >= 1) {
				out->dei_valid = in_outer.dei_valid;
				out->dei = in_outer.dei;
			}
			break;
		case XPON_DEI_ACT_PRESERVE:
		default:
			out->dei_valid = false;
			break;
		}
	}

	if (ds_mask & XPON_DS_MASK_VID) {
		switch (act->vid_mode) {
		case XPON_VID_ACT_COPY_INNER:
			out->vid = (up_m->tag_count >= 2) ? in_inner.vid :
				   (up_m->tag_count == 1 ? in_outer.vid : XPON_VID_ANY);
			break;
		case XPON_VID_ACT_COPY_OUTER:
			out->vid = (up_m->tag_count >= 1) ? in_outer.vid : XPON_VID_ANY;
			break;
		case XPON_VID_ACT_PRESERVE:
			out->vid = XPON_VID_ANY;
			break;
		case XPON_VID_ACT_VALUE:
		default:
			out->vid = (act->vid <= VLAN_VID_MASK) ? act->vid : XPON_VID_ANY;
			break;
		}
	}
}

/* Port of SDK calc_down_sub_treat(): compute DS treatment tag from US match */
static void xpon_vlan_calc_down_treat(const struct xpon_vlan_tag_spec *orig,
				      bool copy_from_outer,
				      struct xpon_vlan_tag_spec *act)
{
	memset(act, 0, sizeof(*act));
	act->vid = XPON_VID_ANY;
	act->pcp = XPON_PCP_PRESERVE;

	switch (orig->tpid_mode) {
	case XPON_TPID_MATCH_8100:
		act->tpid_mode = XPON_TPID_ACT_8100;
		act->tpid = htons(ETH_P_8021Q);
		break;
	case XPON_TPID_MATCH_INPUT:
		act->tpid_mode = XPON_TPID_ACT_INPUT;
		break;
	case XPON_TPID_MATCH_OUTPUT:
		act->tpid_mode = XPON_TPID_ACT_OUTPUT;
		break;
	case XPON_TPID_MATCH_CUSTOM:
		act->tpid_mode = XPON_TPID_ACT_CUSTOM;
		act->tpid = orig->tpid;
		break;
	case XPON_TPID_MATCH_ANY:
	default:
		if (orig->tpid) {
			act->tpid = orig->tpid;
			act->tpid_mode = XPON_TPID_ACT_CUSTOM;
		} else {
			act->tpid_mode = XPON_TPID_ACT_DEFAULT;
		}
		break;
	}

	if (orig->vid != XPON_VID_ANY && orig->vid <= VLAN_VID_MASK) {
		act->vid_mode = XPON_VID_ACT_VALUE;
		act->vid = orig->vid;
	} else {
		act->vid_mode = copy_from_outer ? XPON_VID_ACT_COPY_OUTER :
						  XPON_VID_ACT_COPY_INNER;
	}

	if (orig->pcp != XPON_PCP_ANY && orig->pcp <= 7) {
		act->pcp_mode = XPON_PCP_ACT_VALUE;
		act->pcp = orig->pcp;
	} else {
		act->pcp_mode = XPON_PCP_ACT_PRESERVE;
		act->pcp = XPON_PCP_PRESERVE;
	}

	if (orig->dei_valid)
		act->dei_mode = orig->dei ? XPON_DEI_ACT_SET_1 :
					    XPON_DEI_ACT_SET_0;
	else
		act->dei_mode = XPON_DEI_ACT_PRESERVE;
}

static void xpon_vlan_apply_spec_to_match(const struct xpon_vlan_tag_spec *s,
					  bool outer, struct xpon_vlan_match *m)
{
	if (outer) {
		m->outer_tpid = s->tpid;
		m->outer_tpid_mode = s->tpid_mode;
		m->outer_vid = s->vid;
		m->outer_pcp = s->pcp;
		m->outer_dei_valid = s->dei_valid;
		m->outer_dei = s->dei;
	} else {
		m->inner_tpid = s->tpid;
		m->inner_tpid_mode = s->tpid_mode;
		m->inner_vid = s->vid;
		m->inner_pcp = s->pcp;
		m->inner_dei_valid = s->dei_valid;
		m->inner_dei = s->dei;
	}
}

static void xpon_vlan_apply_spec_to_action(const struct xpon_vlan_tag_spec *s,
					   bool outer,
					   struct xpon_vlan_action *a)
{
	if (outer) {
		a->new_outer_tpid = s->tpid;
		a->new_outer_tpid_mode = s->tpid_mode;
		a->new_outer_vid = s->vid;
		a->new_outer_vid_mode = s->vid_mode;
		a->new_outer_pcp = s->pcp;
		a->new_outer_pcp_mode = s->pcp_mode;
		a->new_outer_dei = s->dei_mode;
	} else {
		a->new_inner_tpid = s->tpid;
		a->new_inner_tpid_mode = s->tpid_mode;
		a->new_inner_vid = s->vid;
		a->new_inner_vid_mode = s->vid_mode;
		a->new_inner_pcp = s->pcp;
		a->new_inner_pcp_mode = s->pcp_mode;
		a->new_inner_dei = s->dei_mode;
	}
}

/**
 * xpon_vlan_invert_rule - generate a downstream inverse rule from an US rule
 * @up: upstream rule
 * @pcfg: optional port config controlling ds_mode and ds_mode_mask
 * @down: output downstream rule
 *
 * Returns 0 on success, -ENOENT if the upstream rule drops packets (no
 * inverse downstream rule applies), or negative errno on invalid input.
 */
int xpon_vlan_invert_rule(const struct xpon_rule *up,
			  const struct xpon_vlan_port_cfg *pcfg,
			  struct xpon_rule *down)
{
	struct xpon_vlan_tag_spec orig[XPON_MAX_TAGS];
	struct xpon_vlan_tag_spec post[XPON_MAX_TAGS];
	struct xpon_vlan_tag_spec tmp;
	const struct xpon_vlan_match *um;
	const struct xpon_vlan_action *ua;
	struct xpon_vlan_match *dm;
	struct xpon_vlan_action *da;
	unsigned int in_tags, pop, rem, out_tags, idx;
	bool rw_outer, rw_inner;
	u8 ds_mode = pcfg ? pcfg->ds_mode : XPON_DS_MODE_INVERSE;
	u8 ds_mask = pcfg ? pcfg->ds_mode_mask : XPON_DS_MASK_ALL;
	int ret;

	if (!up || !down)
		return -EINVAL;

	ret = xpon_vlan_validate_rule(up);
	if (ret)
		return ret;

	if (up->action.drop)
		return -ENOENT;

	um = &up->match;
	ua = &up->action;

	*down = *up;
	down->id = 0;
	down->dir = XPON_UAPI_RULE_DOWNSTREAM;
	down->offloaded = false;
	down->hw_flags = 0;
	down->ext_match = NULL;
	down->ext_match_count = 0;

	dm = &down->match;
	da = &down->action;
	memset(dm, 0, sizeof(*dm));
	memset(da, 0, sizeof(*da));
	dm->tag_count = XPON_TAG_COUNT_ANY;
	dm->outer_vid = XPON_VID_ANY;
	dm->outer_pcp = XPON_PCP_ANY;
	dm->inner_vid = XPON_VID_ANY;
	dm->inner_pcp = XPON_PCP_ANY;
	dm->ethertype = um->ethertype;
	da->new_outer_vid = XPON_VID_ANY;
	da->new_outer_pcp = XPON_PCP_PRESERVE;
	da->new_inner_vid = XPON_VID_ANY;
	da->new_inner_pcp = XPON_PCP_PRESERVE;

	if (um->tag_count == XPON_TAG_COUNT_ANY) {
		if (ds_mode == XPON_DS_MODE_DISCARD_ALL)
			da->drop = true;
		return 0;
	}

	in_tags = um->tag_count;
	pop = ua->pop_tags;
	rem = in_tags - pop;
	rw_outer = ua->rewrite_outer || xpon_vlan_has_legacy_rewrite(ua, true);
	rw_inner = ua->rewrite_inner || xpon_vlan_has_legacy_rewrite(ua, false);

	/* Original tag stack: [0] = outer, [1] = inner */
	xpon_vlan_tag_spec_any(&orig[0]);
	xpon_vlan_tag_spec_any(&orig[1]);
	if (in_tags >= 1)
		xpon_vlan_match_to_spec(um, true, &orig[0]);
	if (in_tags >= 2)
		xpon_vlan_match_to_spec(um, false, &orig[1]);

	/* Compute post-TX tag stack (matches what arrives downstream) */
	xpon_vlan_tag_spec_any(&post[0]);
	xpon_vlan_tag_spec_any(&post[1]);
	out_tags = 0;

	if (!pop && !ua->push_outer && !ua->push_inner) {
		/* In-place rewrite or transparent */
		out_tags = in_tags;
		if (in_tags >= 1) {
			if (rw_outer) {
				xpon_vlan_action_to_spec(ua, true, &tmp);
				xpon_vlan_calc_down_filter(um, &tmp, ds_mask,
							   &post[0]);
			} else {
				post[0] = orig[0];
			}
		}
		if (in_tags >= 2) {
			if (rw_inner) {
				xpon_vlan_action_to_spec(ua, false, &tmp);
				xpon_vlan_calc_down_filter(um, &tmp, ds_mask,
							   &post[1]);
			} else {
				post[1] = orig[1];
			}
		}
	} else {
		struct xpon_vlan_tag_spec stack[XPON_MAX_TAGS];
		unsigned int i, n = 0;

		/* Surviving original tags (outer popped first) */
		for (i = pop; i < in_tags && n < XPON_MAX_TAGS; i++)
			stack[n++] = orig[i];

		/* Insert inner tag */
		if (ua->push_inner && n < XPON_MAX_TAGS) {
			xpon_vlan_action_to_spec(ua, false, &tmp);
			if (rem && !ua->push_outer) {
				/* Inserted underneath outer surviving tag */
				xpon_vlan_calc_down_filter(um, &tmp, ds_mask,
							   &stack[1]);
			} else {
				/* Inserted on top */
				for (i = n; i > 0; i--)
					stack[i] = stack[i - 1];
				xpon_vlan_calc_down_filter(um, &tmp, ds_mask,
							   &stack[0]);
			}
			n++;
		}

		/* Insert outer tag on top */
		if (ua->push_outer && n < XPON_MAX_TAGS) {
			xpon_vlan_action_to_spec(ua, true, &tmp);
			for (i = n; i > 0; i--)
				stack[i] = stack[i - 1];
			xpon_vlan_calc_down_filter(um, &tmp, ds_mask,
						   &stack[0]);
			n++;
		}

		out_tags = n;
		for (i = 0; i < n; i++)
			post[i] = stack[i];
	}

	dm->tag_count = out_tags;
	if (out_tags >= 1)
		xpon_vlan_apply_spec_to_match(&post[0], true, dm);
	if (out_tags >= 2)
		xpon_vlan_apply_spec_to_match(&post[1], false, dm);

	switch (ds_mode) {
	case XPON_DS_MODE_TRANSPARENT:
		return 0;
	case XPON_DS_MODE_DISCARD_ALL:
		da->drop = true;
		return 0;
	case XPON_DS_MODE_STRIP:
		da->pop_tags = out_tags ? 1 : 0;
		return 0;
	case XPON_DS_MODE_INVERSE:
	default:
		break;
	}

	/* Compute inverse action to restore original tag stack */
	if (!pop && !ua->push_outer && !ua->push_inner) {
		if (in_tags >= 1 && rw_outer) {
			da->rewrite_outer = true;
			xpon_vlan_calc_down_treat(&orig[0], false, &tmp);
			xpon_vlan_apply_spec_to_action(&tmp, true, da);
		}
		if (in_tags >= 2 && rw_inner) {
			da->rewrite_inner = true;
			xpon_vlan_calc_down_treat(&orig[1], false, &tmp);
			xpon_vlan_apply_spec_to_action(&tmp, false, da);
		}
		return 0;
	}

	/*
	 * When US inserted a tag underneath a single surviving tag, DS arrives
	 * as [surviving, pushed_inner]. Pop both and re-push the original
	 * tag(s) back in order (the surviving tag sits at DS outer index [0]).
	 */
	if (rem == 1 && ua->push_inner && !ua->push_outer) {
		da->pop_tags = out_tags;
		da->push_outer = true;
		xpon_vlan_calc_down_treat(&orig[0], pop == 0, &tmp);
		xpon_vlan_apply_spec_to_action(&tmp, true, da);
		if (pop == 1 && in_tags >= 2) {
			da->push_inner = true;
			xpon_vlan_calc_down_treat(&orig[1], true, &tmp);
			xpon_vlan_apply_spec_to_action(&tmp, false, da);
		}
		return 0;
	}

	/* Pop all tags added upstream. */
	da->pop_tags = (ua->push_outer ? 1 : 0) + (ua->push_inner ? 1 : 0);
	if (da->pop_tags > out_tags)
		da->pop_tags = out_tags;

	/* Re-push tags popped upstream */
	if (pop == 1) {
		da->push_outer = true;
		xpon_vlan_calc_down_treat(&orig[0], false, &tmp);
		xpon_vlan_apply_spec_to_action(&tmp, true, da);
	} else if (pop == 2) {
		idx = 0;
		da->push_outer = true;
		xpon_vlan_calc_down_treat(&orig[idx], false, &tmp);
		xpon_vlan_apply_spec_to_action(&tmp, true, da);
		da->push_inner = true;
		xpon_vlan_calc_down_treat(&orig[1], true, &tmp);
		xpon_vlan_apply_spec_to_action(&tmp, false, da);
	}

	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_invert_rule);

static bool xpon_vlan_tpid_matches(const struct xpon_vlan_tag *tag,
				   __be16 match_tpid, u8 mode,
				   const struct xpon_vlan_port_cfg *pcfg)
{
	__be16 want;

	switch (mode) {
	case XPON_TPID_MATCH_8100:
		return tag->tpid == htons(ETH_P_8021Q);
	case XPON_TPID_MATCH_INPUT:
		want = htons(pcfg && pcfg->input_tpid ? pcfg->input_tpid :
							ETH_P_8021Q);
		return tag->tpid == want;
	case XPON_TPID_MATCH_OUTPUT:
		want = htons(pcfg && pcfg->output_tpid ? pcfg->output_tpid :
							 ETH_P_8021Q);
		return tag->tpid == want;
	case XPON_TPID_MATCH_CUSTOM:
		return !match_tpid || tag->tpid == match_tpid;
	case XPON_TPID_MATCH_ANY:
	default:
		return !match_tpid || tag->tpid == match_tpid;
	}
}

static bool xpon_vlan_match_key(const struct xpon_vlan_match *m,
				const struct xpon_pkt_key *key,
				const struct xpon_vlan_port_cfg *pcfg)
{
	if (m->tag_count != XPON_TAG_COUNT_ANY && m->tag_count != key->tag_count)
		return false;

	if (m->ethertype && m->ethertype != key->ethertype)
		return false;

	if (m->tag_count == 0)
		return true;

	if (key->tag_count >= 1) {
		const struct xpon_vlan_tag *t = &key->tags[0];

		if (!xpon_vlan_tpid_matches(t, m->outer_tpid,
					    m->outer_tpid_mode, pcfg))
			return false;
		if (m->outer_vid != XPON_VID_ANY && t->vid != m->outer_vid)
			return false;
		if (m->outer_pcp != XPON_PCP_ANY && t->pcp != m->outer_pcp)
			return false;
		if (m->outer_dei_valid && t->dei != m->outer_dei)
			return false;
	} else if (m->outer_vid != XPON_VID_ANY ||
		   m->outer_pcp != XPON_PCP_ANY ||
		   m->outer_dei_valid ||
		   m->outer_tpid ||
		   m->outer_tpid_mode != XPON_TPID_MATCH_ANY) {
		return false;
	}

	if (key->tag_count >= 2) {
		const struct xpon_vlan_tag *t = &key->tags[1];

		if (!xpon_vlan_tpid_matches(t, m->inner_tpid,
					    m->inner_tpid_mode, pcfg))
			return false;
		if (m->inner_vid != XPON_VID_ANY && t->vid != m->inner_vid)
			return false;
		if (m->inner_pcp != XPON_PCP_ANY && t->pcp != m->inner_pcp)
			return false;
		if (m->inner_dei_valid && t->dei != m->inner_dei)
			return false;
	} else if (m->inner_vid != XPON_VID_ANY ||
		   m->inner_pcp != XPON_PCP_ANY ||
		   m->inner_dei_valid ||
		   m->inner_tpid ||
		   m->inner_tpid_mode != XPON_TPID_MATCH_ANY) {
		return false;
	}

	return true;
}

static u32 xpon_vlan_match_complexity(const struct xpon_rule *rule)
{
	const struct xpon_vlan_match *m = &rule->match;
	u32 score = 0;

	if (m->tag_count != XPON_TAG_COUNT_ANY)
		score++;
	if (m->ethertype)
		score += 2;
	if (m->outer_tpid || m->outer_tpid_mode != XPON_TPID_MATCH_ANY)
		score++;
	if (m->outer_vid != XPON_VID_ANY)
		score += 2;
	if (m->outer_pcp != XPON_PCP_ANY)
		score++;
	if (m->outer_dei_valid)
		score++;
	if (m->inner_tpid || m->inner_tpid_mode != XPON_TPID_MATCH_ANY)
		score++;
	if (m->inner_vid != XPON_VID_ANY)
		score += 2;
	if (m->inner_pcp != XPON_PCP_ANY)
		score++;
	if (m->inner_dei_valid)
		score++;
	if (rule->ext_match_count)
		score += xpon_match_specificity(rule->ext_match,
						rule->ext_match_count);
	return score;
}

/**
 * xpon_vlan_lookup - find best matching rule for a parsed packet
 * @xpon: xPON device
 * @key: parsed packet key
 * @ctx: packet metadata context (dir, uni_id, ani_id, wire_id)
 * @out: output copy of winning rule (ext_match cleared to avoid dangling ptr)
 *
 * Returns 1 if a rule matched, 0 if no rule matched, or negative errno.
 */
int xpon_vlan_lookup(struct xpon_device *xpon, const struct xpon_pkt_key *key,
		     const struct xpon_pkt_ctx *ctx, struct xpon_rule *out)
{
	struct xpon_vlan_port_cfg pcfg;
	struct xpon_rule *rule, *best = NULL;
	bool best_specific = false;
	u32 best_score = 0;
	unsigned long idx;

	if (!xpon || !key || !ctx || !out)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return 0;

	spin_lock_bh(&xpon->dp_lock);
	pcfg = *xpon_vlan_port_cfg_ptr(&xpon->vlan_cfg, ctx->uni_id);
	spin_unlock_bh(&xpon->dp_lock);

	rcu_read_lock();
	xa_for_each(&xpon->rules, idx, rule) {
		bool is_specific;
		u32 score;

		if (rule->dir != XPON_UAPI_RULE_BIDIR && rule->dir != ctx->dir)
			continue;

		if (rule->ani_id && rule->ani_id != XPON_ANI_ANY &&
		    ctx->ani_id != XPON_ANI_ANY && rule->ani_id != ctx->ani_id)
			continue;

		if (ctx->dir == XPON_UAPI_RULE_DOWNSTREAM &&
		    rule->wire_id && rule->wire_id != XPON_WIRE_ID_ANY &&
		    ctx->wire_id != XPON_WIRE_ID_ANY &&
		    rule->wire_id != ctx->wire_id)
			continue;

		is_specific = (rule->uni_id != XPON_UNI_ANY);
		if (is_specific) {
			if (rule->uni_id != ctx->uni_id)
				continue;
		} else {
			if (ctx->uni_id != XPON_UNI_ANY &&
			    !pcfg.enable_default_rule)
				continue;
		}

		if (!xpon_vlan_match_key(&rule->match, key, &pcfg))
			continue;
		if (rule->ext_match_count &&
		    !xpon_match_eval(rule->ext_match, rule->ext_match_count,
				     key, ctx))
			continue;

		score = xpon_vlan_match_complexity(rule);
		if (!best ||
		    (is_specific && !best_specific) ||
		    (is_specific == best_specific &&
		     (rule->priority < best->priority ||
		      (rule->priority == best->priority && score > best_score)))) {
			best = rule;
			best_specific = is_specific;
			best_score = score;
		}
	}
	if (best) {
		*out = *best;
		out->ext_match = NULL;
		out->ext_match_count = 0;
	}
	rcu_read_unlock();

	return best ? 1 : 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_lookup);

static __be16 xpon_vlan_resolve_tpid(u8 mode, __be16 explicit_tpid,
				     const struct xpon_pkt_key *key,
				     const struct xpon_vlan_port_cfg *pcfg,
				     __be16 fallback)
{
	switch (mode) {
	case XPON_TPID_ACT_8100:
		return htons(ETH_P_8021Q);
	case XPON_TPID_ACT_INPUT:
		return htons(pcfg && pcfg->input_tpid ? pcfg->input_tpid :
							ETH_P_8021Q);
	case XPON_TPID_ACT_OUTPUT:
		return htons(pcfg && pcfg->output_tpid ? pcfg->output_tpid :
							 ETH_P_8021Q);
	case XPON_TPID_ACT_COPY_INNER:
		if (key->tag_count >= 2)
			return key->tags[1].tpid;
		if (key->tag_count == 1)
			return key->tags[0].tpid;
		return fallback;
	case XPON_TPID_ACT_COPY_OUTER:
		if (key->tag_count >= 1)
			return key->tags[0].tpid;
		return fallback;
	case XPON_TPID_ACT_CUSTOM:
		return explicit_tpid ?: fallback;
	case XPON_TPID_ACT_DEFAULT:
	default:
		return explicit_tpid ?: fallback;
	}
}

static u16 xpon_vlan_resolve_tci(bool outer, const struct xpon_vlan_action *act,
				 const struct xpon_pkt_key *key,
				 const struct xpon_vlan_cfg *cfg,
				 u16 base_tci)
{
	u8 pcp_mode = outer ? act->new_outer_pcp_mode : act->new_inner_pcp_mode;
	u8 pcp_val = outer ? act->new_outer_pcp : act->new_inner_pcp;
	u8 vid_mode = outer ? act->new_outer_vid_mode : act->new_inner_vid_mode;
	u16 vid_val = outer ? act->new_outer_vid : act->new_inner_vid;
	u8 dei_mode = outer ? act->new_outer_dei : act->new_inner_dei;
	u16 vid = base_tci & VLAN_VID_MASK;
	u8 pcp = (base_tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
	u8 dei = (base_tci & VLAN_CFI_MASK) ? 1 : 0;

	switch (vid_mode) {
	case XPON_VID_ACT_COPY_INNER:
		if (key->tag_count >= 2)
			vid = key->tags[1].vid;
		else if (key->tag_count == 1)
			vid = key->tags[0].vid;
		break;
	case XPON_VID_ACT_COPY_OUTER:
		if (key->tag_count >= 1)
			vid = key->tags[0].vid;
		break;
	case XPON_VID_ACT_PRESERVE:
		break;
	case XPON_VID_ACT_VALUE:
	default:
		if (vid_val != XPON_VID_ANY && vid_val <= VLAN_VID_MASK)
			vid = vid_val;
		break;
	}

	switch (pcp_mode) {
	case XPON_PCP_ACT_COPY_INNER:
		if (key->tag_count >= 2)
			pcp = key->tags[1].pcp;
		else if (key->tag_count == 1)
			pcp = key->tags[0].pcp;
		break;
	case XPON_PCP_ACT_COPY_OUTER:
		if (key->tag_count >= 1)
			pcp = key->tags[0].pcp;
		break;
	case XPON_PCP_ACT_FROM_DSCP:
		if (cfg && key->l3_valid)
			pcp = cfg->dscp_map[key->dscp & 0x3f] & 0x7;
		break;
	case XPON_PCP_ACT_PRESERVE:
		break;
	case XPON_PCP_ACT_VALUE:
	default:
		if (pcp_val != XPON_PCP_PRESERVE && pcp_val <= 7)
			pcp = pcp_val;
		break;
	}

	switch (dei_mode) {
	case XPON_DEI_ACT_SET_0:
		dei = 0;
		break;
	case XPON_DEI_ACT_SET_1:
		dei = 1;
		break;
	case XPON_DEI_ACT_COPY_INNER:
		if (key->tag_count >= 2)
			dei = key->tags[1].dei;
		else if (key->tag_count == 1)
			dei = key->tags[0].dei;
		break;
	case XPON_DEI_ACT_COPY_OUTER:
		if (key->tag_count >= 1)
			dei = key->tags[0].dei;
		break;
	case XPON_DEI_ACT_PRESERVE:
	default:
		break;
	}

	return (vid & VLAN_VID_MASK) |
	       ((u16)(pcp & 0x7) << VLAN_PRIO_SHIFT) |
	       (dei ? VLAN_CFI_MASK : 0);
}

static int xpon_vlan_pop_one(struct sk_buff *skb)
{
	u16 popped_tci;

	if (skb_vlan_tag_present(skb)) {
		__vlan_hwaccel_clear_tag(skb);
		return 0;
	}

	skb_reset_mac_header(skb);
	return __skb_vlan_pop(skb, &popped_tci);
}

static int xpon_vlan_materialize_hwaccel(struct sk_buff *skb)
{
	int ret;

	if (!skb_vlan_tag_present(skb))
		return 0;

	skb_reset_mac_header(skb);
	ret = __vlan_insert_tag(skb, skb->vlan_proto, skb_vlan_tag_get(skb));
	if (ret)
		return ret;
	__vlan_hwaccel_clear_tag(skb);
	return 0;
}

static int xpon_vlan_push_one(struct sk_buff *skb, __be16 tpid, u16 tci)
{
	int ret;

	ret = xpon_vlan_materialize_hwaccel(skb);
	if (ret)
		return ret;

	skb_reset_mac_header(skb);
	ret = __vlan_insert_tag(skb, tpid, tci);
	if (ret)
		return ret;

	skb->protocol = tpid;
	if (skb->ip_summed == CHECKSUM_COMPLETE)
		skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

static int xpon_vlan_push_inner(struct sk_buff *skb, __be16 tpid, u16 tci)
{
	__be16 outer_tpid;
	u16 outer_tci;
	int ret;

	/* With an accelerated outer tag, inline insertion lands behind it. */
	if (skb_vlan_tag_present(skb)) {
		skb_reset_mac_header(skb);
		ret = __vlan_insert_tag(skb, tpid, tci);
		if (ret)
			return ret;
		skb->protocol = tpid;
		if (skb->ip_summed == CHECKSUM_COMPLETE)
			skb->ip_summed = CHECKSUM_NONE;
		return 0;
	}

	if (!pskb_may_pull(skb, VLAN_ETH_HLEN))
		return -EINVAL;

	outer_tpid = ((const struct ethhdr *)skb->data)->h_proto;
	if (!eth_type_vlan(outer_tpid))
		return -EINVAL;

	ret = skb_cow_head(skb, VLAN_HLEN);
	if (ret)
		return ret;

	skb_reset_mac_header(skb);
	ret = __skb_vlan_pop(skb, &outer_tci);
	if (ret)
		return ret;

	ret = xpon_vlan_push_one(skb, tpid, tci);
	if (ret) {
		__vlan_insert_tag(skb, outer_tpid, outer_tci);
		return ret;
	}

	return xpon_vlan_push_one(skb, outer_tpid, outer_tci);
}

static int xpon_vlan_rewrite_inline(struct sk_buff *skb, unsigned int tag_idx,
				    __be16 new_tpid, u16 new_tci)
{
	unsigned int offset;
	__be16 *tpid_p;
	__be16 *tci_p;

	offset = ETH_HLEN + tag_idx * VLAN_HLEN;
	if (skb_ensure_writable(skb, offset + VLAN_HLEN))
		return -ENOMEM;

	tpid_p = (__be16 *)(skb->data + offset - 2);
	tci_p = (__be16 *)(skb->data + offset);
	*tpid_p = new_tpid;
	*tci_p = htons(new_tci);

	if (tag_idx == 0)
		skb->protocol = new_tpid;
	if (skb->ip_summed == CHECKSUM_COMPLETE)
		skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

static void xpon_vlan_save_undo(struct sk_buff *skb,
				const struct xpon_pkt_key *key,
				struct xpon_vlan_undo *undo)
{
	memset(undo, 0, sizeof(*undo));
	undo->protocol = skb->protocol;
	undo->csum = skb->csum;
	undo->ip_summed = skb->ip_summed;
	undo->accelerated = skb_vlan_tag_present(skb);
	undo->orig_tags = key->tag_count;
	if (key->tag_count >= 1) {
		undo->orig_tpid[0] = key->tags[0].tpid;
		undo->orig_tci[0] = key->tags[0].tci;
	}
	if (key->tag_count >= 2) {
		undo->orig_tpid[1] = key->tags[1].tpid;
		undo->orig_tci[1] = key->tags[1].tci;
	}
}

/**
 * xpon_vlan_apply_action - apply a VLAN action to an skb with undo support
 * @skb: packet buffer with skb->data at the Ethernet header
 * @action: VLAN treatment to apply
 * @key: optional pre-parsed packet key (parsed internally if NULL)
 * @cfg: optional VLAN configuration for TPIDs and DSCP map
 * @uni_id: UNI index selecting port TPID configuration
 * @undo: optional output undo state for xpon_vlan_restore()
 *
 * Returns 0 on success, -EACCES if action->drop is set, or negative errno.
 */
int xpon_vlan_apply_action(struct sk_buff *skb,
			   const struct xpon_vlan_action *action,
			   const struct xpon_pkt_key *key,
			   const struct xpon_vlan_cfg *cfg,
			   u16 uni_id,
			   struct xpon_vlan_undo *undo)
{
	const struct xpon_vlan_port_cfg *pcfg = NULL;
	struct xpon_pkt_key local_key;
	unsigned int i, popped = 0, pushed = 0, remaining;
	bool rw_outer, rw_inner;
	int ret;

	if (!skb || !action)
		return -EINVAL;

	if (action->drop)
		return -EACCES;

	if (!key) {
		ret = xpon_pkt_parse(skb, NULL, &local_key);
		if (ret)
			return ret;
		key = &local_key;
	}

	if (cfg)
		pcfg = xpon_vlan_port_cfg_ptr(cfg, uni_id);

	if (undo)
		xpon_vlan_save_undo(skb, key, undo);

	/* In-place tag rewrite when no pop/push is requested. */
	if (!action->pop_tags && !action->push_outer && !action->push_inner) {
		rw_outer = action->rewrite_outer ||
			   xpon_vlan_has_legacy_rewrite(action, true);
		rw_inner = action->rewrite_inner ||
			   xpon_vlan_has_legacy_rewrite(action, false);

		if (rw_outer && key->tag_count >= 1) {
			__be16 tpid = xpon_vlan_resolve_tpid(
				action->new_outer_tpid_mode,
				action->new_outer_tpid, key, pcfg,
				key->tags[0].tpid);
			u16 tci = xpon_vlan_resolve_tci(true, action, key, cfg,
							key->tags[0].tci);

			if (skb_vlan_tag_present(skb)) {
				__vlan_hwaccel_put_tag(skb, tpid, tci);
			} else {
				ret = xpon_vlan_rewrite_inline(skb, 0, tpid,
							       tci);
				if (ret)
					return ret;
			}
		}

		if (rw_inner && key->tag_count >= 2) {
			unsigned int inline_idx = skb_vlan_tag_present(skb) ? 0 : 1;
			__be16 tpid = xpon_vlan_resolve_tpid(
				action->new_inner_tpid_mode,
				action->new_inner_tpid, key, pcfg,
				key->tags[1].tpid);
			u16 tci = xpon_vlan_resolve_tci(false, action, key, cfg,
							key->tags[1].tci);

			ret = xpon_vlan_rewrite_inline(skb, inline_idx, tpid,
						       tci);
			if (ret)
				return ret;
		}
		return 0;
	}

	for (i = 0; i < action->pop_tags && i < key->tag_count; i++) {
		ret = xpon_vlan_pop_one(skb);
		if (ret) {
			if (undo) {
				undo->popped = popped;
				undo->pushed = pushed;
			}
			return ret;
		}
		popped++;
	}

	remaining = key->tag_count - popped;
	if (action->push_inner) {
		__be16 tpid = xpon_vlan_resolve_tpid(
			action->new_inner_tpid_mode, action->new_inner_tpid,
			key, pcfg, htons(ETH_P_8021Q));
		u16 base = key->tag_count >= 2 ? key->tags[1].tci :
			   (key->tag_count == 1 ? key->tags[0].tci : 0);
		u16 tci = xpon_vlan_resolve_tci(false, action, key, cfg, base);

		if (remaining && !action->push_outer)
			ret = xpon_vlan_push_inner(skb, tpid, tci);
		else
			ret = xpon_vlan_push_one(skb, tpid, tci);
		if (ret) {
			if (undo) {
				undo->popped = popped;
				undo->pushed = pushed;
			}
			return ret;
		}
		pushed++;
	}

	if (action->push_outer) {
		__be16 fallback = key->tag_count >= 1 ? key->tags[0].tpid :
							htons(ETH_P_8021Q);
		__be16 tpid = xpon_vlan_resolve_tpid(
			action->new_outer_tpid_mode, action->new_outer_tpid,
			key, pcfg, fallback);
		u16 base = key->tag_count >= 1 ? key->tags[0].tci : 0;
		u16 tci = xpon_vlan_resolve_tci(true, action, key, cfg, base);

		ret = xpon_vlan_push_one(skb, tpid, tci);
		if (ret) {
			if (undo) {
				undo->popped = popped;
				undo->pushed = pushed;
			}
			return ret;
		}
		pushed++;
	}

	if (undo) {
		undo->popped = popped;
		undo->pushed = pushed;
	}

	if (!skb_vlan_tag_present(skb)) {
		struct ethhdr eth_buf;
		const struct ethhdr *eh;

		eh = skb_header_pointer(skb, 0, sizeof(eth_buf), &eth_buf);
		if (!eh)
			return -EINVAL;
		skb->protocol = eh->h_proto;
		if (skb->ip_summed == CHECKSUM_COMPLETE)
			skb->ip_summed = CHECKSUM_NONE;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_apply_action);

/**
 * xpon_vlan_restore - roll back skb VLAN modifications on NETDEV_TX_BUSY
 * @skb: packet buffer previously modified by xpon_vlan_apply_action()
 * @undo: saved undo state
 */
int xpon_vlan_restore(struct sk_buff *skb, const struct xpon_vlan_undo *undo)
{
	unsigned int cur_tags, i;
	int ret;

	if (!skb || !undo)
		return -EINVAL;

	if (undo->orig_tags < undo->popped)
		return -EINVAL;

	cur_tags = undo->orig_tags - undo->popped + undo->pushed;
	for (i = 0; i < cur_tags; i++) {
		ret = xpon_vlan_pop_one(skb);
		if (ret)
			return ret;
	}

	if (undo->orig_tags >= 2) {
		ret = xpon_vlan_push_one(skb, undo->orig_tpid[1],
					 undo->orig_tci[1]);
		if (ret)
			return ret;
	}

	if (undo->orig_tags >= 1) {
		if (undo->accelerated) {
			__vlan_hwaccel_put_tag(skb, undo->orig_tpid[0],
					       undo->orig_tci[0]);
		} else {
			ret = xpon_vlan_push_one(skb, undo->orig_tpid[0],
						 undo->orig_tci[0]);
			if (ret)
				return ret;
		}
	}

	skb->protocol = undo->protocol;
	skb->ip_summed = undo->ip_summed;
	skb->csum = undo->csum;

	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_restore);

/* DSCP->PBIT map, PCP decode/encode, IGMP config, port & device cfg */

int xpon_vlan_set_cfg(struct xpon_device *xpon,
		      const struct xpon_vlan_cfg *cfg)
{
	unsigned int i;

	if (!xpon || !cfg)
		return -EINVAL;
	if (cfg->pcp_mode > XPON_PCP_MODE_5P3D ||
	    cfg->igmp.mode > XPON_IGMP_TAG_REPLACE_VID)
		return -EINVAL;
	for (i = 0; i < XPON_DSCP_MAP_SIZE; i++) {
		if (cfg->dscp_map[i] > 7)
			return -EINVAL;
	}
	if (cfg->default_port_cfg.ds_mode > XPON_DS_MODE_DISCARD_ALL ||
	    cfg->default_port_cfg.ds_unmatch > XPON_DS_UNMATCH_DISCARD)
		return -EINVAL;
	for (i = 0; i < XPON_DP_MAX_UNIS; i++) {
		if (cfg->uni_port_cfg[i].ds_mode > XPON_DS_MODE_DISCARD_ALL ||
		    cfg->uni_port_cfg[i].ds_unmatch > XPON_DS_UNMATCH_DISCARD)
			return -EINVAL;
	}

	xpon_datapath_ensure_init(xpon);
	spin_lock_bh(&xpon->dp_lock);
	xpon->vlan_cfg = *cfg;
	spin_unlock_bh(&xpon->dp_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_set_cfg);

int xpon_vlan_get_cfg(struct xpon_device *xpon, struct xpon_vlan_cfg *cfg)
{
	if (!xpon || !cfg)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited)) {
		memset(cfg, 0, sizeof(*cfg));
		cfg->vlan_enable = true;
		cfg->uni_filter_enable = true;
		return 0;
	}
	xpon_vlan_snapshot_cfg(xpon, cfg);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_get_cfg);

int xpon_vlan_set_port_cfg(struct xpon_device *xpon, u16 uni_id,
			   const struct xpon_vlan_port_cfg *pcfg)
{
	if (!xpon || !pcfg || uni_id > XPON_DP_MAX_UNIS)
		return -EINVAL;
	if (pcfg->ds_mode > XPON_DS_MODE_DISCARD_ALL ||
	    pcfg->ds_unmatch > XPON_DS_UNMATCH_DISCARD)
		return -EINVAL;

	xpon_datapath_ensure_init(xpon);
	spin_lock_bh(&xpon->dp_lock);
	if (uni_id == XPON_UNI_ANY)
		xpon->vlan_cfg.default_port_cfg = *pcfg;
	else
		xpon->vlan_cfg.uni_port_cfg[uni_id - 1] = *pcfg;
	spin_unlock_bh(&xpon->dp_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_set_port_cfg);

int xpon_vlan_get_port_cfg(struct xpon_device *xpon, u16 uni_id,
			   struct xpon_vlan_port_cfg *pcfg)
{
	if (!xpon || !pcfg || uni_id > XPON_DP_MAX_UNIS)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited)) {
		xpon_vlan_port_cfg_default(pcfg);
		return 0;
	}
	spin_lock_bh(&xpon->dp_lock);
	*pcfg = *xpon_vlan_port_cfg_ptr(&xpon->vlan_cfg, uni_id);
	spin_unlock_bh(&xpon->dp_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_get_port_cfg);

int xpon_vlan_set_dscp_map(struct xpon_device *xpon,
			   const u8 map[XPON_DSCP_MAP_SIZE])
{
	unsigned int i;

	if (!xpon || !map)
		return -EINVAL;
	for (i = 0; i < XPON_DSCP_MAP_SIZE; i++) {
		if (map[i] > 7)
			return -EINVAL;
	}

	xpon_datapath_ensure_init(xpon);
	spin_lock_bh(&xpon->dp_lock);
	memcpy(xpon->vlan_cfg.dscp_map, map, XPON_DSCP_MAP_SIZE);
	spin_unlock_bh(&xpon->dp_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_set_dscp_map);

int xpon_vlan_get_dscp_map(struct xpon_device *xpon,
			   u8 map[XPON_DSCP_MAP_SIZE])
{
	unsigned int i;

	if (!xpon || !map)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited)) {
		for (i = 0; i < XPON_DSCP_MAP_SIZE; i++)
			map[i] = i >> 3;
		return 0;
	}
	spin_lock_bh(&xpon->dp_lock);
	memcpy(map, xpon->vlan_cfg.dscp_map, XPON_DSCP_MAP_SIZE);
	spin_unlock_bh(&xpon->dp_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_get_dscp_map);

u8 xpon_vlan_dscp_to_pcp(struct xpon_device *xpon, u8 dscp)
{
	u8 idx = dscp & 0x3f;
	u8 pcp;

	if (!xpon || !smp_load_acquire(&xpon->dp_inited))
		return idx >> 3;

	pcp = READ_ONCE(xpon->vlan_cfg.dscp_map[idx]);
	return pcp & 0x7;
}
EXPORT_SYMBOL_GPL(xpon_vlan_dscp_to_pcp);

int xpon_vlan_set_pcp_mode(struct xpon_device *xpon, u8 mode)
{
	if (!xpon || mode > XPON_PCP_MODE_5P3D)
		return -EINVAL;

	xpon_datapath_ensure_init(xpon);
	spin_lock_bh(&xpon->dp_lock);
	xpon->vlan_cfg.pcp_mode = mode;
	spin_unlock_bh(&xpon->dp_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_set_pcp_mode);

u8 xpon_vlan_get_pcp_mode(struct xpon_device *xpon)
{
	if (!xpon || !smp_load_acquire(&xpon->dp_inited))
		return XPON_PCP_MODE_8P0D;

	return READ_ONCE(xpon->vlan_cfg.pcp_mode);
}
EXPORT_SYMBOL_GPL(xpon_vlan_get_pcp_mode);

/**
 * xpon_vlan_pcp_decode - decode 802.1Q PCP into (priority, DEI)
 * @mode: enum xpon_pcp_mode (8P0D, 7P1D, 6P2D, 5P3D)
 * @pcp: 3-bit priority code point (0..7)
 * @prio: output 3-bit priority
 * @dei: output 1-bit drop eligible indicator
 */
void xpon_vlan_pcp_decode(u8 mode, u8 pcp, u8 *prio, u8 *dei)
{
	u8 p = pcp & 0x7;
	u8 d = 0;

	/* IEEE 802.1Q drop-precedence decoding (Table 6-3). */
	switch (mode) {
	case XPON_PCP_MODE_5P3D:
		if (p == 0) {
			d = 1;
		} else if (p == 1) {
			p = 0;
		}
		fallthrough;
	case XPON_PCP_MODE_6P2D:
		if (p == 2) {
			d = 1;
		} else if (p == 3) {
			p = 2;
		}
		fallthrough;
	case XPON_PCP_MODE_7P1D:
		if (p == 4) {
			d = 1;
		} else if (p == 5) {
			p = 4;
		}
		break;
	case XPON_PCP_MODE_8P0D:
	default:
		break;
	}

	if (prio)
		*prio = p;
	if (dei)
		*dei = d;
}
EXPORT_SYMBOL_GPL(xpon_vlan_pcp_decode);

/**
 * xpon_vlan_pcp_encode - encode (priority, DEI) into 802.1Q PCP
 * @mode: enum xpon_pcp_mode (8P0D, 7P1D, 6P2D, 5P3D)
 * @prio: 3-bit priority (0..7)
 * @dei: 1-bit drop eligible indicator (0..1)
 */
u8 xpon_vlan_pcp_encode(u8 mode, u8 prio, u8 dei)
{
	u8 p = prio & 0x7;
	bool d = !!dei;

	switch (mode) {
	case XPON_PCP_MODE_5P3D:
		if (p == 0 || p == 1)
			return d ? 0 : 1;
		fallthrough;
	case XPON_PCP_MODE_6P2D:
		if (p == 2 || p == 3)
			return d ? 2 : 3;
		fallthrough;
	case XPON_PCP_MODE_7P1D:
		if (p == 4 || p == 5)
			return d ? 4 : 5;
		break;
	case XPON_PCP_MODE_8P0D:
	default:
		break;
	}

	return p;
}
EXPORT_SYMBOL_GPL(xpon_vlan_pcp_encode);

int xpon_vlan_set_igmp_cfg(struct xpon_device *xpon,
			   const struct xpon_igmp_cfg *igmp)
{
	if (!xpon || !igmp || igmp->mode > XPON_IGMP_TAG_REPLACE_VID)
		return -EINVAL;

	xpon_datapath_ensure_init(xpon);
	spin_lock_bh(&xpon->dp_lock);
	xpon->vlan_cfg.igmp = *igmp;
	spin_unlock_bh(&xpon->dp_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_set_igmp_cfg);

int xpon_vlan_get_igmp_cfg(struct xpon_device *xpon,
			   struct xpon_igmp_cfg *igmp)
{
	if (!xpon || !igmp)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited)) {
		memset(igmp, 0, sizeof(*igmp));
		return 0;
	}
	spin_lock_bh(&xpon->dp_lock);
	*igmp = xpon->vlan_cfg.igmp;
	spin_unlock_bh(&xpon->dp_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_get_igmp_cfg);

/* ME 84 VLAN tagging filter table */

static bool xpon_vlan_filter_action_valid(u8 act)
{
	switch (act) {
	case XPON_VLAN_FILTER_ACT_BRIDGE:
	case XPON_VLAN_FILTER_ACT_DISCARD:
	case XPON_VLAN_FILTER_ACT_G_VID:
	case XPON_VLAN_FILTER_ACT_G_PBIT:
	case XPON_VLAN_FILTER_ACT_G_TCI:
	case XPON_VLAN_FILTER_ACT_H_VID:
	case XPON_VLAN_FILTER_ACT_H_PBIT:
	case XPON_VLAN_FILTER_ACT_H_TCI:
	case XPON_VLAN_FILTER_ACT_J_VID:
	case XPON_VLAN_FILTER_ACT_J_PBIT:
	case XPON_VLAN_FILTER_ACT_J_TCI:
		return true;
	default:
		return false;
	}
}

static int xpon_vlan_filter_validate(const struct xpon_vlan_filter *filter)
{
	if (!filter)
		return -EINVAL;
	if (filter->port_type != XPON_VLAN_FILTER_PORT_UNI &&
	    filter->port_type != XPON_VLAN_FILTER_PORT_ANI)
		return -EINVAL;
	if ((filter->frame_type & XPON_VLAN_FILTER_UNTAGGED) &&
	    filter->untagged_action != XPON_VLAN_FILTER_ACT_BRIDGE &&
	    filter->untagged_action != XPON_VLAN_FILTER_ACT_DISCARD)
		return -EINVAL;
	if ((filter->frame_type & XPON_VLAN_FILTER_TAGGED) &&
	    !xpon_vlan_filter_action_valid(filter->tagged_action))
		return -EINVAL;
	if (filter->num_entries > XPON_VLAN_FILTER_MAX_LIST)
		return -EINVAL;
	return 0;
}

static struct xpon_vlan_filter_entry *
xpon_vlan_filter_find_rcu(struct xpon_device *xpon, u16 port_id, u8 port_type)
{
	struct xpon_vlan_filter_entry *entry;

	list_for_each_entry_rcu(entry, &xpon->vlan_filters, list) {
		if (entry->filter.port_id == port_id &&
		    entry->filter.port_type == port_type)
			return entry;
	}
	return NULL;
}

int xpon_vlan_filter_set(struct xpon_device *xpon,
			 const struct xpon_vlan_filter *filter)
{
	struct xpon_vlan_filter_entry *new_entry, *old_entry = NULL;
	int ret;

	if (!xpon)
		return -EINVAL;
	ret = xpon_vlan_filter_validate(filter);
	if (ret)
		return ret;

	xpon_datapath_ensure_init(xpon);

	new_entry = kzalloc(sizeof(*new_entry), GFP_KERNEL);
	if (!new_entry)
		return -ENOMEM;

	new_entry->filter = *filter;
	new_entry->filter.hw_flags = 0;

	mutex_lock(&xpon->prov_lock);
	if (!xpon_dp_hw_program_filter(xpon, &new_entry->filter, true))
		new_entry->filter.hw_flags = XPON_RULE_HW_FILTER;

	spin_lock_bh(&xpon->dp_lock);
	old_entry = xpon_vlan_filter_find_rcu(xpon, filter->port_id,
					      filter->port_type);
	if (old_entry)
		list_replace_rcu(&old_entry->list, &new_entry->list);
	else
		list_add_tail_rcu(&new_entry->list, &xpon->vlan_filters);
	spin_unlock_bh(&xpon->dp_lock);
	mutex_unlock(&xpon->prov_lock);

	if (old_entry)
		call_rcu(&old_entry->rcu, xpon_vlan_filter_free_rcu);

	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_filter_set);

int xpon_vlan_filter_get(struct xpon_device *xpon, u16 port_id, u8 port_type,
			 struct xpon_vlan_filter *out)
{
	struct xpon_vlan_filter_entry *entry;
	int ret = -ENOENT;

	if (!xpon || !out)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	rcu_read_lock();
	entry = xpon_vlan_filter_find_rcu(xpon, port_id, port_type);
	if (entry) {
		*out = entry->filter;
		ret = 0;
	}
	rcu_read_unlock();

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_vlan_filter_get);

int xpon_vlan_filter_del(struct xpon_device *xpon, u16 port_id, u8 port_type)
{
	struct xpon_vlan_filter_entry *entry;
	struct xpon_vlan_filter old_copy;
	bool found = false;

	if (!xpon)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	mutex_lock(&xpon->prov_lock);
	spin_lock_bh(&xpon->dp_lock);
	entry = xpon_vlan_filter_find_rcu(xpon, port_id, port_type);
	if (entry) {
		old_copy = entry->filter;
		list_del_rcu(&entry->list);
		found = true;
	}
	spin_unlock_bh(&xpon->dp_lock);

	if (found && (old_copy.hw_flags & XPON_RULE_HW_FILTER))
		xpon_dp_hw_program_filter(xpon, &old_copy, false);
	mutex_unlock(&xpon->prov_lock);

	if (!found)
		return -ENOENT;

	call_rcu(&entry->rcu, xpon_vlan_filter_free_rcu);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_filter_del);

static void xpon_vlan_filter_clear_internal(struct xpon_device *xpon)
{
	struct xpon_vlan_filter_entry *entry, *tmp;
	LIST_HEAD(removed);

	if (!xpon)
		return;

	mutex_lock(&xpon->prov_lock);
	spin_lock_bh(&xpon->dp_lock);
	list_for_each_entry_safe(entry, tmp, &xpon->vlan_filters, list) {
		list_del_rcu(&entry->list);
		list_add_tail(&entry->list, &removed);
	}
	spin_unlock_bh(&xpon->dp_lock);

	list_for_each_entry_safe(entry, tmp, &removed, list) {
		if (entry->filter.hw_flags & XPON_RULE_HW_FILTER)
			xpon_dp_hw_program_filter(xpon, &entry->filter, false);
		list_del(&entry->list);
		call_rcu(&entry->rcu, xpon_vlan_filter_free_rcu);
	}
	mutex_unlock(&xpon->prov_lock);
}

void xpon_vlan_filter_clear(struct xpon_device *xpon)
{
	if (!xpon || !smp_load_acquire(&xpon->dp_inited))
		return;

	xpon_vlan_filter_clear_internal(xpon);
}
EXPORT_SYMBOL_GPL(xpon_vlan_filter_clear);

static bool xpon_vlan_filter_list_match(const struct xpon_vlan_filter *f,
					enum xpon_vlan_filter_gran gran,
					u16 tci)
{
	u16 mask, want;
	unsigned int i;

	switch (gran) {
	case XPON_VLAN_FILTER_GRAN_VID:
		mask = XPON_VLAN_FILTER_VID_MASK;
		break;
	case XPON_VLAN_FILTER_GRAN_PBIT:
		mask = XPON_VLAN_FILTER_PCP_MASK;
		break;
	case XPON_VLAN_FILTER_GRAN_TCI:
		mask = XPON_VLAN_FILTER_TCI_MASK;
		break;
	default:
		return false;
	}

	want = tci & mask;
	for (i = 0; i < f->num_entries; i++) {
		if ((f->tci_list[i] & mask) == want)
			return true;
	}
	return false;
}

static bool xpon_vlan_filter_eval_port(struct xpon_device *xpon, u16 port_id,
				       u8 port_type, u8 frame_bit, u16 tci,
				       enum xpon_vlan_filter_dir dir)
{
	const struct xpon_vlan_filter_entry *entry;
	bool allow = true;

	rcu_read_lock();
	entry = xpon_vlan_filter_find_rcu(xpon, port_id, port_type);
	if (!entry || (entry->filter.hw_flags & XPON_RULE_HW_FILTER) ||
	    !(entry->filter.frame_type & frame_bit)) {
		rcu_read_unlock();
		return true;
	}

	if (frame_bit == XPON_VLAN_FILTER_UNTAGGED) {
		allow = (entry->filter.untagged_action !=
			 XPON_VLAN_FILTER_ACT_DISCARD);
		rcu_read_unlock();
		return allow;
	}

	switch (entry->filter.tagged_action) {
	case XPON_VLAN_FILTER_ACT_BRIDGE:
		allow = true;
		break;
	case XPON_VLAN_FILTER_ACT_DISCARD:
		allow = false;
		break;
	case XPON_VLAN_FILTER_ACT_G_VID:
		if (dir == XPON_VLAN_FILTER_DIR_TX)
			allow = !xpon_vlan_filter_list_match(&entry->filter,
					XPON_VLAN_FILTER_GRAN_VID, tci);
		break;
	case XPON_VLAN_FILTER_ACT_G_PBIT:
		if (dir == XPON_VLAN_FILTER_DIR_TX)
			allow = !xpon_vlan_filter_list_match(&entry->filter,
					XPON_VLAN_FILTER_GRAN_PBIT, tci);
		break;
	case XPON_VLAN_FILTER_ACT_G_TCI:
		if (dir == XPON_VLAN_FILTER_DIR_TX)
			allow = !xpon_vlan_filter_list_match(&entry->filter,
					XPON_VLAN_FILTER_GRAN_TCI, tci);
		break;
	case XPON_VLAN_FILTER_ACT_H_VID:
		allow = xpon_vlan_filter_list_match(&entry->filter,
				XPON_VLAN_FILTER_GRAN_VID, tci);
		break;
	case XPON_VLAN_FILTER_ACT_H_PBIT:
		allow = xpon_vlan_filter_list_match(&entry->filter,
				XPON_VLAN_FILTER_GRAN_PBIT, tci);
		break;
	case XPON_VLAN_FILTER_ACT_H_TCI:
		allow = xpon_vlan_filter_list_match(&entry->filter,
				XPON_VLAN_FILTER_GRAN_TCI, tci);
		break;
	case XPON_VLAN_FILTER_ACT_J_VID:
		if (dir == XPON_VLAN_FILTER_DIR_TX)
			allow = xpon_vlan_filter_list_match(&entry->filter,
					XPON_VLAN_FILTER_GRAN_VID, tci);
		break;
	case XPON_VLAN_FILTER_ACT_J_PBIT:
		if (dir == XPON_VLAN_FILTER_DIR_TX)
			allow = xpon_vlan_filter_list_match(&entry->filter,
					XPON_VLAN_FILTER_GRAN_PBIT, tci);
		break;
	case XPON_VLAN_FILTER_ACT_J_TCI:
		if (dir == XPON_VLAN_FILTER_DIR_TX)
			allow = xpon_vlan_filter_list_match(&entry->filter,
					XPON_VLAN_FILTER_GRAN_TCI, tci);
		break;
	default:
		break;
	}
	rcu_read_unlock();

	return allow;
}

/**
 * xpon_vlan_filter_eval - evaluate ME 84 VLAN tagging filters for a packet
 * @xpon: xPON device
 * @skb: packet buffer
 * @ctx: packet context (dir, uni_id, ani_id, flags)
 * @key: optional pre-parsed packet key
 * @dir: filter direction relative to the evaluated port (RX or TX)
 *
 * Returns true if the packet is allowed (forward), false if discarded.
 */
bool xpon_vlan_filter_eval(struct xpon_device *xpon, struct sk_buff *skb,
			   const struct xpon_pkt_ctx *ctx,
			   const struct xpon_pkt_key *key,
			   enum xpon_vlan_filter_dir dir)
{
	struct xpon_pkt_key local_key;
	u8 frame_bit;
	u16 tci = 0;
	u8 port_type;
	u16 port_id;

	if (!xpon || !ctx)
		return true;
	if (!smp_load_acquire(&xpon->dp_inited))
		return true;
	if (ctx->flags & XPON_PKT_CTX_F_HW_FILTER_DONE)
		return true;

	if (!key) {
		if (!skb || xpon_pkt_parse(skb, ctx, &local_key))
			return true;
		key = &local_key;
	}

	if (key->tag_count == 0) {
		frame_bit = XPON_VLAN_FILTER_UNTAGGED;
	} else {
		frame_bit = XPON_VLAN_FILTER_TAGGED;
		tci = key->tags[0].tci;
	}

	if (ctx->dir == XPON_UAPI_RULE_UPSTREAM) {
		if (dir == XPON_VLAN_FILTER_DIR_RX) {
			if (!READ_ONCE(xpon->vlan_cfg.uni_filter_enable) ||
			    ctx->uni_id == XPON_UNI_ANY)
				return true;
			port_type = XPON_VLAN_FILTER_PORT_UNI;
			port_id = ctx->uni_id;
		} else {
			if (ctx->ani_id == XPON_ANI_ANY)
				return true;
			port_type = XPON_VLAN_FILTER_PORT_ANI;
			port_id = ctx->ani_id;
		}
	} else {
		if (dir == XPON_VLAN_FILTER_DIR_RX) {
			if (ctx->ani_id == XPON_ANI_ANY)
				return true;
			port_type = XPON_VLAN_FILTER_PORT_ANI;
			port_id = ctx->ani_id;
		} else {
			if (!READ_ONCE(xpon->vlan_cfg.uni_filter_enable) ||
			    ctx->uni_id == XPON_UNI_ANY)
				return true;
			port_type = XPON_VLAN_FILTER_PORT_UNI;
			port_id = ctx->uni_id;
		}
	}

	return xpon_vlan_filter_eval_port(xpon, port_id, port_type,
					  frame_bit, tci, dir);
}
EXPORT_SYMBOL_GPL(xpon_vlan_filter_eval);

/* Software fallback entrypoints */

static int xpon_vlan_apply_igmp_tag(struct sk_buff *skb,
				    const struct xpon_igmp_cfg *igmp,
				    const struct xpon_pkt_key *key,
				    struct xpon_vlan_undo *undo)
{
	struct xpon_vlan_action act = {
		.new_outer_vid = XPON_VID_ANY,
		.new_outer_pcp = XPON_PCP_PRESERVE,
		.new_inner_vid = XPON_VID_ANY,
		.new_inner_pcp = XPON_PCP_PRESERVE,
	};

	switch (igmp->mode) {
	case XPON_IGMP_TAG_TRANSPARENT:
		return 0;
	case XPON_IGMP_TAG_ADD:
		act.push_outer = true;
		act.new_outer_tpid_mode = XPON_TPID_ACT_8100;
		act.new_outer_vid_mode = XPON_VID_ACT_VALUE;
		act.new_outer_vid = igmp->tci & VLAN_VID_MASK;
		act.new_outer_pcp_mode = XPON_PCP_ACT_VALUE;
		act.new_outer_pcp = (igmp->tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
		act.new_outer_dei = (igmp->tci & VLAN_CFI_MASK) ?
				    XPON_DEI_ACT_SET_1 : XPON_DEI_ACT_SET_0;
		return xpon_vlan_apply_action(skb, &act, key, NULL,
					      XPON_UNI_ANY, undo);
	case XPON_IGMP_TAG_REPLACE_TCI:
		if (key->tag_count == 0)
			act.push_outer = true;
		else
			act.rewrite_outer = true;
		act.new_outer_tpid_mode = XPON_TPID_ACT_8100;
		act.new_outer_vid_mode = XPON_VID_ACT_VALUE;
		act.new_outer_vid = igmp->tci & VLAN_VID_MASK;
		act.new_outer_pcp_mode = XPON_PCP_ACT_VALUE;
		act.new_outer_pcp = (igmp->tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
		act.new_outer_dei = (igmp->tci & VLAN_CFI_MASK) ?
				    XPON_DEI_ACT_SET_1 : XPON_DEI_ACT_SET_0;
		return xpon_vlan_apply_action(skb, &act, key, NULL,
					      XPON_UNI_ANY, undo);
	case XPON_IGMP_TAG_REPLACE_VID:
		if (key->tag_count == 0) {
			act.push_outer = true;
			act.new_outer_pcp_mode = XPON_PCP_ACT_VALUE;
			act.new_outer_pcp = (igmp->tci & VLAN_PRIO_MASK) >>
					    VLAN_PRIO_SHIFT;
			act.new_outer_dei = (igmp->tci & VLAN_CFI_MASK) ?
					    XPON_DEI_ACT_SET_1 :
					    XPON_DEI_ACT_SET_0;
		} else {
			act.rewrite_outer = true;
			act.new_outer_pcp_mode = XPON_PCP_ACT_PRESERVE;
			act.new_outer_dei = XPON_DEI_ACT_PRESERVE;
		}
		act.new_outer_tpid_mode = XPON_TPID_ACT_8100;
		act.new_outer_vid_mode = XPON_VID_ACT_VALUE;
		act.new_outer_vid = igmp->tci & VLAN_VID_MASK;
		return xpon_vlan_apply_action(skb, &act, key, NULL,
					      XPON_UNI_ANY, undo);
	default:
		return -EINVAL;
	}
}

static int xpon_vlan_apply_pcp_decode(struct sk_buff *skb, u8 pcp_mode,
				      bool *decoded)
{
	struct xpon_pkt_key key;
	u8 prio, dei;
	u16 new_tci;
	int ret;

	*decoded = false;
	if (pcp_mode == XPON_PCP_MODE_8P0D)
		return 0;

	ret = xpon_pkt_parse(skb, NULL, &key);
	if (ret || !key.tag_count)
		return ret;

	xpon_vlan_pcp_decode(pcp_mode, key.tags[0].pcp, &prio, &dei);
	new_tci = (key.tags[0].tci & VLAN_VID_MASK) |
		  ((u16)(prio & 0x7) << VLAN_PRIO_SHIFT) |
		  (dei ? VLAN_CFI_MASK : 0);
	if (new_tci == key.tags[0].tci)
		return 0;

	if (skb_vlan_tag_present(skb)) {
		__vlan_hwaccel_put_tag(skb, key.tags[0].tpid, new_tci);
		*decoded = true;
		return 0;
	}
	ret = xpon_vlan_rewrite_inline(skb, 0, key.tags[0].tpid, new_tci);
	if (!ret)
		*decoded = true;
	return ret;
}

static bool xpon_vlan_action_modifies_pkt(const struct xpon_vlan_action *act)
{
	return act->drop || act->pop_tags || act->push_outer ||
	       act->push_inner || act->rewrite_outer || act->rewrite_inner ||
	       xpon_vlan_has_legacy_rewrite(act, true) ||
	       xpon_vlan_has_legacy_rewrite(act, false);
}

static int xpon_vlan_lookup_inverse(struct xpon_device *xpon,
				    const struct xpon_pkt_key *key,
				    const struct xpon_pkt_ctx *ctx,
				    const struct xpon_vlan_port_cfg *pcfg,
				    struct xpon_rule *out)
{
	struct xpon_rule *rule, inv, best;
	bool found = false, best_specific = false;
	u32 best_score = 0;
	unsigned long idx;

	rcu_read_lock();
	xa_for_each(&xpon->rules, idx, rule) {
		bool is_specific;
		u32 score;

		if (rule->dir != XPON_UAPI_RULE_UPSTREAM &&
		    rule->dir != XPON_UAPI_RULE_BIDIR)
			continue;
		if (rule->action.drop || rule->ext_match_count)
			continue;
		if (rule->ani_id && rule->ani_id != XPON_ANI_ANY &&
		    ctx->ani_id != XPON_ANI_ANY && rule->ani_id != ctx->ani_id)
			continue;
		if (rule->wire_id && rule->wire_id != XPON_WIRE_ID_ANY &&
		    ctx->wire_id != XPON_WIRE_ID_ANY &&
		    rule->wire_id != ctx->wire_id)
			continue;

		is_specific = (rule->uni_id != XPON_UNI_ANY);
		if (is_specific) {
			if (rule->uni_id != ctx->uni_id)
				continue;
		} else {
			if (ctx->uni_id != XPON_UNI_ANY &&
			    !pcfg->enable_default_rule)
				continue;
		}

		if (xpon_vlan_invert_rule(rule, pcfg, &inv))
			continue;
		if (!xpon_vlan_match_key(&inv.match, key, pcfg))
			continue;

		score = xpon_vlan_match_complexity(&inv);
		if (!found ||
		    (is_specific && !best_specific) ||
		    (is_specific == best_specific &&
		     (rule->priority < best.priority ||
		      (rule->priority == best.priority && score > best_score)))) {
			best = inv;
			best.hw_flags = rule->hw_flags;
			best_specific = is_specific;
			best_score = score;
			found = true;
		}
	}
	rcu_read_unlock();

	if (!found)
		return 0;

	*out = best;
	return 1;
}

/**
 * xpon_vlan_sw_tx - upstream software VLAN/filter fallback
 * @xpon: xPON device
 * @skb: packet buffer with skb->data at the Ethernet header
 * @ctx: packet metadata context (dir set to UPSTREAM internally)
 * @undo: optional undo state for NETDEV_TX_BUSY rollback
 *
 * Skips any action already marked offloaded in rule->hw_flags or ctx->flags.
 * Populates ctx->wire_id / ctx->queue with XPON_PKT_CTX_F_*_VALID when a
 * matching rule provides them and HW classification is not already done.
 *
 * Returns 1 if the skb was modified (and @undo is valid if non-NULL),
 * 0 if untouched, -EACCES to drop, or negative errno on error.
 */
int xpon_vlan_sw_tx(struct xpon_device *xpon, struct sk_buff *skb,
		    struct xpon_pkt_ctx *ctx, struct xpon_vlan_undo *undo)
{
	struct xpon_vlan_cfg cfg;
	struct xpon_pkt_key key;
	struct xpon_rule rule;
	bool modified = false;
	int ret;

	if (!xpon || !skb || !ctx)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return 0;

	xpon_vlan_snapshot_cfg(xpon, &cfg);
	if (!cfg.vlan_enable)
		return 0;

	ctx->dir = XPON_UAPI_RULE_UPSTREAM;

	ret = xpon_pkt_parse(skb, ctx, &key);
	if (ret)
		return ret;

	if (cfg.uni_filter_enable &&
	    !xpon_vlan_filter_eval(xpon, skb, ctx, &key,
				   XPON_VLAN_FILTER_DIR_RX))
		return -EACCES;

	if (!(ctx->flags & XPON_PKT_CTX_F_HW_VLAN_DONE)) {
		if (cfg.igmp.enable && (key.flags & XPON_PKT_F_IGMP) &&
		    cfg.igmp.mode != XPON_IGMP_TAG_TRANSPARENT) {
			ret = xpon_vlan_apply_igmp_tag(skb, &cfg.igmp, &key,
						       undo);
			if (ret)
				return ret;
			modified = true;
		} else {
			ret = xpon_vlan_lookup(xpon, &key, ctx, &rule);
			if (ret < 0)
				return ret;
			if (ret > 0) {
				if (rule.uni_id == XPON_UNI_ANY)
					ctx->flags |= XPON_PKT_CTX_F_DEFAULT_RULE;
				if (!(rule.hw_flags & XPON_RULE_HW_CLASSIFY) &&
				    !(ctx->flags & XPON_PKT_CTX_F_HW_CLASSIFY_DONE)) {
					if (rule.wire_id &&
					    rule.wire_id != XPON_WIRE_ID_ANY) {
						ctx->wire_id = rule.wire_id;
						ctx->flags |= XPON_PKT_CTX_F_WIRE_ID_VALID;
					}
					if (rule.queue != XPON_QUEUE_ANY) {
						ctx->queue = rule.queue;
						ctx->flags |= XPON_PKT_CTX_F_QUEUE_VALID;
					}
				}
				if (!(rule.hw_flags & XPON_RULE_HW_VLAN_TX) &&
				    xpon_vlan_action_modifies_pkt(&rule.action)) {
					ret = xpon_vlan_apply_action(skb,
						&rule.action, &key, &cfg,
						ctx->uni_id, undo);
					if (ret)
						return ret;
					modified = true;
				}
			}
		}

		if (cfg.pcp_mode != XPON_PCP_MODE_8P0D) {
			bool decoded = false;

			if (!modified && undo)
				xpon_vlan_save_undo(skb, &key, undo);
			ret = xpon_vlan_apply_pcp_decode(skb, cfg.pcp_mode,
							 &decoded);
			if (ret) {
				if (modified && undo)
					xpon_vlan_restore(skb, undo);
				return ret;
			}
			if (decoded)
				modified = true;
		}
	}

	if (ctx->ani_id != XPON_ANI_ANY &&
	    !(ctx->flags & XPON_PKT_CTX_F_HW_FILTER_DONE)) {
		const struct xpon_pkt_key *fkey = &key;
		struct xpon_pkt_key post_key;

		if (modified && !xpon_pkt_parse(skb, ctx, &post_key))
			fkey = &post_key;
		if (!xpon_vlan_filter_eval(xpon, skb, ctx, fkey,
					   XPON_VLAN_FILTER_DIR_TX)) {
			if (modified && undo)
				xpon_vlan_restore(skb, undo);
			return -EACCES;
		}
	}

	return modified ? 1 : 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_sw_tx);

/**
 * xpon_vlan_sw_rx - downstream software VLAN/filter fallback
 * @xpon: xPON device
 * @skb: packet buffer with skb->data at the Ethernet header
 * @ctx: packet metadata context (dir set to DOWNSTREAM internally)
 *
 * Skips any action already marked offloaded in rule->hw_flags or ctx->flags.
 * Returns 1 if the skb was modified, 0 if untouched, -EACCES to drop, or
 * negative errno on error.
 */
int xpon_vlan_sw_rx(struct xpon_device *xpon, struct sk_buff *skb,
		    struct xpon_pkt_ctx *ctx)
{
	const struct xpon_vlan_port_cfg *pcfg;
	struct xpon_vlan_cfg cfg;
	struct xpon_pkt_key key;
	struct xpon_rule rule;
	bool modified = false;
	int ret;

	if (!xpon || !skb || !ctx)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return 0;

	xpon_vlan_snapshot_cfg(xpon, &cfg);
	if (!cfg.vlan_enable)
		return 0;

	ctx->dir = XPON_UAPI_RULE_DOWNSTREAM;
	pcfg = xpon_vlan_port_cfg_ptr(&cfg, ctx->uni_id);

	ret = xpon_pkt_parse(skb, ctx, &key);
	if (ret)
		return ret;

	if (ctx->ani_id != XPON_ANI_ANY &&
	    !xpon_vlan_filter_eval(xpon, skb, ctx, &key,
				   XPON_VLAN_FILTER_DIR_RX))
		return -EACCES;

	if (!(ctx->flags & XPON_PKT_CTX_F_HW_VLAN_DONE)) {
		switch (pcfg->ds_mode) {
		case XPON_DS_MODE_DISCARD_ALL:
			return -EACCES;
		case XPON_DS_MODE_STRIP:
			if (key.tag_count > 0) {
				ret = xpon_vlan_pop_one(skb);
				if (ret)
					return ret;
				modified = true;
			}
			break;
		case XPON_DS_MODE_TRANSPARENT:
			break;
		case XPON_DS_MODE_INVERSE:
		default:
			ret = xpon_vlan_lookup(xpon, &key, ctx, &rule);
			if (ret < 0)
				return ret;
			if (ret > 0) {
				if (!(rule.hw_flags & XPON_RULE_HW_VLAN_RX) &&
				    xpon_vlan_action_modifies_pkt(&rule.action)) {
					ret = xpon_vlan_apply_action(skb,
						&rule.action, &key, &cfg,
						ctx->uni_id, NULL);
					if (ret)
						return ret;
					modified = true;
				}
			} else {
				ret = xpon_vlan_lookup_inverse(xpon, &key, ctx,
							       pcfg, &rule);
				if (ret > 0) {
					if (!(rule.hw_flags &
					      XPON_RULE_HW_VLAN_RX) &&
					    xpon_vlan_action_modifies_pkt(
						    &rule.action)) {
						ret = xpon_vlan_apply_action(
							skb, &rule.action, &key,
							&cfg, ctx->uni_id,
							NULL);
						if (ret)
							return ret;
						modified = true;
					}
				} else if (pcfg->ds_unmatch ==
					   XPON_DS_UNMATCH_DISCARD) {
					return -EACCES;
				}
			}
			break;
		}
	}

	if (cfg.uni_filter_enable && ctx->uni_id != XPON_UNI_ANY &&
	    !(ctx->flags & XPON_PKT_CTX_F_HW_FILTER_DONE)) {
		const struct xpon_pkt_key *fkey = &key;
		struct xpon_pkt_key post_key;

		if (modified && !xpon_pkt_parse(skb, ctx, &post_key))
			fkey = &post_key;
		if (!xpon_vlan_filter_eval(xpon, skb, ctx, fkey,
					   XPON_VLAN_FILTER_DIR_TX))
			return -EACCES;
	}

	return modified ? 1 : 0;
}
EXPORT_SYMBOL_GPL(xpon_vlan_sw_rx);
