// SPDX-License-Identifier: GPL-2.0-only
/*
 * Airoha/EcoNet FE/QDMA/PPE xPON service table glue.
 *
 * Delegates VLAN parsing, matching, validation, apply, and restore to
 * net/xpon (match.c/vlan.c) while keeping Airoha-specific service slots,
 * cookie buckets, and PPE safety guards local.
 */

#include <linux/errno.h>
#include <linux/if_vlan.h>
#include <linux/string.h>
#include <net/xpon/datapath.h>

#include "airoha_eth.h"

const struct airoha_xpon_service_cfg *
airoha_xpon_match_service(const struct airoha_xpon_service_table *table, bool vlan_valid,
			  u16 vlan_id, bool pcp_valid, u8 pcp)
{
	const struct airoha_xpon_service_cfg *best = NULL;
	int best_score = -1;
	int i;

	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		const struct airoha_xpon_service_cfg *service;
		int score;

		service = &table->rules[i];
		if (!service->valid)
			continue;
		if (!service->vlan_valid && !service->pcp_valid) {
			if (service->default_service && best_score < 0) {
				best = service;
				best_score = 0;
			}
			continue;
		}
		if (service->vlan_valid && (!vlan_valid || service->vlan_id != vlan_id))
			continue;
		if (service->pcp_valid && (!pcp_valid || service->pcp != pcp))
			continue;
		score = (service->vlan_valid ? 2 : 0) + (service->pcp_valid ? 1 : 0);
		if (score > best_score) {
			best = service;
			best_score = score;
			if (best_score == 3)
				break;
		}
	}

	return best;
}

static unsigned int airoha_xpon_vlan_mode_tags(u8 tag_mode)
{
	if (tag_mode == XPON_VLAN_UNTAGGED)
		return 0;
	if (tag_mode == XPON_VLAN_DOUBLE_TAG)
		return 2;
	return 1;
}

static void airoha_xpon_rule_to_match(const struct xpon_vlan_rule *src,
				      struct xpon_vlan_match *dst)
{
	memset(dst, 0, sizeof(*dst));
	dst->tag_count = airoha_xpon_vlan_mode_tags(src->tag_mode);
	dst->outer_tpid = src->tpid;
	dst->outer_tpid_mode = src->tpid ? XPON_TPID_MATCH_CUSTOM :
					   XPON_TPID_MATCH_ANY;
	if (src->tci_mask & VLAN_VID_MASK)
		dst->outer_vid = src->tci & VLAN_VID_MASK;
	else
		dst->outer_vid = XPON_VID_ANY;
	if (src->tci_mask & VLAN_PRIO_MASK)
		dst->outer_pcp = FIELD_GET(VLAN_PRIO_MASK, src->tci);
	else
		dst->outer_pcp = XPON_PCP_ANY;
	if (src->tci_mask & VLAN_CFI_MASK) {
		dst->outer_dei_valid = true;
		dst->outer_dei = !!(src->tci & VLAN_CFI_MASK);
	}

	dst->inner_tpid = src->inner_tpid;
	dst->inner_tpid_mode = src->inner_tpid ? XPON_TPID_MATCH_CUSTOM :
						 XPON_TPID_MATCH_ANY;
	if (src->inner_tci_mask & VLAN_VID_MASK)
		dst->inner_vid = src->inner_tci & VLAN_VID_MASK;
	else
		dst->inner_vid = XPON_VID_ANY;
	if (src->inner_tci_mask & VLAN_PRIO_MASK)
		dst->inner_pcp = FIELD_GET(VLAN_PRIO_MASK, src->inner_tci);
	else
		dst->inner_pcp = XPON_PCP_ANY;
	if (src->inner_tci_mask & VLAN_CFI_MASK) {
		dst->inner_dei_valid = true;
		dst->inner_dei = !!(src->inner_tci & VLAN_CFI_MASK);
	}
}

static void airoha_xpon_rule_to_action(const struct xpon_vlan_rule *src,
				       struct xpon_vlan_action *dst)
{
	memset(dst, 0, sizeof(*dst));
	dst->drop = src->drop;
	dst->pop_tags = src->pop_tags;
	dst->new_outer_vid = XPON_VID_ANY;
	dst->new_outer_pcp = XPON_PCP_PRESERVE;
	dst->new_inner_vid = XPON_VID_ANY;
	dst->new_inner_pcp = XPON_PCP_PRESERVE;
	dst->new_outer_vid_mode = XPON_VID_ACT_PRESERVE;
	dst->new_outer_pcp_mode = XPON_PCP_ACT_PRESERVE;
	dst->new_inner_vid_mode = XPON_VID_ACT_PRESERVE;
	dst->new_inner_pcp_mode = XPON_PCP_ACT_PRESERVE;

	if (src->push_outer ||
	    (!src->pop_tags && !src->push_inner &&
	     (src->new_tpid || src->new_tci_mask))) {
		if (src->push_outer)
			dst->push_outer = true;
		else
			dst->rewrite_outer = true;

		if (src->new_tpid) {
			dst->new_outer_tpid = src->new_tpid;
			dst->new_outer_tpid_mode =
				src->new_tpid == htons(ETH_P_8021Q) ?
				XPON_TPID_ACT_8100 : XPON_TPID_ACT_CUSTOM;
		}
		if (src->new_tci_mask & VLAN_VID_MASK) {
			dst->new_outer_vid = src->new_tci & VLAN_VID_MASK;
			dst->new_outer_vid_mode = XPON_VID_ACT_VALUE;
		}
		if (src->new_tci_mask & VLAN_PRIO_MASK) {
			dst->new_outer_pcp = FIELD_GET(VLAN_PRIO_MASK,
						       src->new_tci);
			dst->new_outer_pcp_mode = XPON_PCP_ACT_VALUE;
		}
		if (src->new_tci_mask & VLAN_CFI_MASK)
			dst->new_outer_dei = (src->new_tci & VLAN_CFI_MASK) ?
					     XPON_DEI_ACT_SET_1 :
					     XPON_DEI_ACT_SET_0;
	}

	if (src->push_inner) {
		dst->push_inner = true;
		if (src->new_inner_tpid) {
			dst->new_inner_tpid = src->new_inner_tpid;
			dst->new_inner_tpid_mode =
				src->new_inner_tpid == htons(ETH_P_8021Q) ?
				XPON_TPID_ACT_8100 : XPON_TPID_ACT_CUSTOM;
		}
		if (src->new_inner_tci_mask & VLAN_VID_MASK) {
			dst->new_inner_vid = src->new_inner_tci & VLAN_VID_MASK;
			dst->new_inner_vid_mode = XPON_VID_ACT_VALUE;
		}
		if (src->new_inner_tci_mask & VLAN_PRIO_MASK) {
			dst->new_inner_pcp = FIELD_GET(VLAN_PRIO_MASK,
						       src->new_inner_tci);
			dst->new_inner_pcp_mode = XPON_PCP_ACT_VALUE;
		}
		if (src->new_inner_tci_mask & VLAN_CFI_MASK)
			dst->new_inner_dei =
				(src->new_inner_tci & VLAN_CFI_MASK) ?
				XPON_DEI_ACT_SET_1 : XPON_DEI_ACT_SET_0;
	}
}

static bool airoha_xpon_vlan_overlap(const struct xpon_vlan_rule *a,
				     const struct xpon_vlan_rule *b)
{
	struct xpon_vlan_match ma, mb;

	airoha_xpon_rule_to_match(a, &ma);
	airoha_xpon_rule_to_match(b, &mb);
	return xpon_vlan_rules_overlap(&ma, &mb);
}

static bool airoha_xpon_vlan_action_equal(const struct xpon_vlan_rule *a,
					  const struct xpon_vlan_rule *b)
{
	return a->drop == b->drop && a->pop_tags == b->pop_tags &&
	       a->push_outer == b->push_outer && a->new_tpid == b->new_tpid &&
	       a->new_tci == b->new_tci && a->new_tci_mask == b->new_tci_mask &&
	       a->push_inner == b->push_inner &&
	       a->new_inner_tpid == b->new_inner_tpid &&
	       a->new_inner_tci == b->new_inner_tci &&
	       a->new_inner_tci_mask == b->new_inner_tci_mask;
}

static int airoha_xpon_vlan_check_rule(const struct xpon_vlan_rule *rule, u8 dir)
{
	struct xpon_rule generic = {
		.dir = dir,
	};

	if (rule->tag_mode > XPON_VLAN_UNTAGGED)
		return -EOPNOTSUPP;
	if ((rule->tci & ~rule->tci_mask) ||
	    (rule->new_tci & ~rule->new_tci_mask) ||
	    (rule->inner_tci & ~rule->inner_tci_mask) ||
	    (rule->new_inner_tci & ~rule->new_inner_tci_mask))
		return -EINVAL;
	if ((rule->tpid && !eth_type_vlan(rule->tpid)) ||
	    (rule->new_tpid && !eth_type_vlan(rule->new_tpid)) ||
	    (rule->inner_tpid && !eth_type_vlan(rule->inner_tpid)) ||
	    (rule->new_inner_tpid && !eth_type_vlan(rule->new_inner_tpid)))
		return -EOPNOTSUPP;

	airoha_xpon_rule_to_match(rule, &generic.match);
	airoha_xpon_rule_to_action(rule, &generic.action);
	return xpon_vlan_validate_rule(&generic);
}

static struct xpon_vlan_rule
airoha_xpon_vlan_downstream(const struct xpon_vlan_config *config)
{
	const struct xpon_vlan_rule *up = &config->upstream;

	if (config->downstream_valid)
		return config->downstream;

	/* Even transparent downstream must not be captured by another inverse. */
	return (struct xpon_vlan_rule) {
		.tag_mode = up->tag_mode,
		.inner_tpid = up->inner_tpid,
		.inner_tci = up->inner_tci,
		.inner_tci_mask = up->inner_tci_mask,
		.tpid = up->new_tpid ?: up->tpid,
		.tci = (up->tci & ~up->new_tci_mask) | up->new_tci,
		.tci_mask = up->tci_mask | up->new_tci_mask,
	};
}

int airoha_xpon_vlan_validate(const struct xpon_vlan_config *configs, size_t count)
{
	size_t i, j;
	int ret;

	if (count > AIROHA_XPON_MAX_SERVICES)
		return -ENOSPC;

	if (count && !configs)
		return -EINVAL;

	for (i = 0; i < count; i++) {
		const struct xpon_vlan_config *a = &configs[i];

		if (!a->cookie || (!a->sw_only && a->wire_id >= U16_MAX))
			return -EINVAL;

		/* SW-only guard entries are validated by net/xpon directly. */
		if (a->sw_only) {
			for (j = 0; j < i; j++)
				if (a->cookie == configs[j].cookie)
					return -EEXIST;
			continue;
		}

		if (!a->downstream_only) {
			ret = airoha_xpon_vlan_check_rule(&a->upstream,
							  XPON_UAPI_RULE_UPSTREAM);
			if (ret)
				return ret;
		}

		if (a->downstream_valid) {
			ret = airoha_xpon_vlan_check_rule(&a->downstream,
							  XPON_UAPI_RULE_DOWNSTREAM);
			if (ret)
				return ret;
		}

		for (j = 0; j < i; j++) {
			const struct xpon_vlan_config *b = &configs[j];
			struct xpon_vlan_rule down_a, down_b;

			if (a->cookie == b->cookie)
				return -EEXIST;

			if (b->sw_only)
				continue;

			/* pon0 has no ingress UNI metadata: never guess between UNIs. */
			if (!a->downstream_only && !b->downstream_only &&
			    airoha_xpon_vlan_overlap(&a->upstream, &b->upstream) &&
			    (a->port_id != b->port_id || a->priority == b->priority) &&
			    (a->wire_id != b->wire_id ||
			     !airoha_xpon_vlan_action_equal(&a->upstream, &b->upstream)))
				return -EOPNOTSUPP;

			if ((!a->downstream_valid && (a->downstream_only || a->upstream.drop)) ||
			    (!b->downstream_valid && (b->downstream_only || b->upstream.drop)))
				continue;

			down_a = airoha_xpon_vlan_downstream(a);
			down_b = airoha_xpon_vlan_downstream(b);
			if (a->wire_id == b->wire_id &&
			    airoha_xpon_vlan_overlap(&down_a, &down_b) &&
			    !airoha_xpon_vlan_action_equal(&down_a, &down_b))
				return -EOPNOTSUPP;
		}
	}

	return 0;
}

static bool airoha_xpon_vlan_matches(const struct xpon_vlan_rule *rule,
				     const struct airoha_xpon_vlan_packet *packet)
{
	unsigned int tags = airoha_xpon_vlan_mode_tags(rule->tag_mode);

	if (packet->tags != tags)
		return false;

	if (!tags)
		return true;

	if ((rule->tpid && packet->tpid[0] != rule->tpid) ||
	    ((packet->tci[0] ^ rule->tci) & rule->tci_mask))
		return false;

	return tags == 1 ||
	       ((!rule->inner_tpid || packet->tpid[1] == rule->inner_tpid) &&
		!((packet->tci[1] ^ rule->inner_tci) & rule->inner_tci_mask));
}

int airoha_xpon_vlan_lookup_tags(const struct airoha_xpon_vlan_table *table,
				 const struct airoha_xpon_vlan_packet *packet,
				 u16 wire_id, bool downstream,
				 struct xpon_vlan_config *config)
{
	const struct xpon_vlan_config *best = NULL;
	int i;

	for (i = 0; i < table->count; i++) {
		const struct xpon_vlan_config *candidate = &table->rules[i];
		const struct xpon_vlan_rule *rule;

		if (candidate->sw_only)
			continue;

		if ((wire_id != U16_MAX && wire_id != candidate->wire_id) ||
		    (downstream && !candidate->downstream_valid) ||
		    (!downstream && candidate->downstream_only))
			continue;

		rule = downstream ? &candidate->downstream : &candidate->upstream;
		if (!airoha_xpon_vlan_matches(rule, packet))
			continue;

		if (!best || candidate->priority < best->priority)
			best = candidate;
	}

	if (!best)
		return 0;

	*config = *best;
	return 1;
}

bool airoha_xpon_vlan_ppe_unsafe(const struct airoha_xpon_vlan_table *table,
				 bool tagged, __be16 proto, u16 tci,
				 u16 wire_id, bool downstream)
{
	struct airoha_xpon_vlan_packet packet = {
		.tpid[0] = proto,
		.tci[0] = tci,
		.tags = tagged,
	};
	int i;

	for (i = 0; i < table->count; i++) {
		const struct xpon_vlan_config *c = &table->rules[i];
		const struct xpon_vlan_rule *rule;

		if (!c->ppe_unsafe)
			continue;
		if (wire_id != U16_MAX && c->wire_id != U16_MAX &&
		    c->wire_id != wire_id)
			continue;
		if (downstream && !c->downstream_valid && !c->downstream_only)
			continue;
		if (!downstream && c->downstream_only)
			continue;

		/* Wildcard SW-only guard: skip PPE offload conservatively. */
		if (c->sw_only)
			return true;

		rule = downstream ? &c->downstream : &c->upstream;
		if (airoha_xpon_vlan_matches(rule, &packet))
			return true;
	}

	return false;
}

int airoha_xpon_vlan_lookup(const struct airoha_xpon_vlan_table *table,
			    __be16 tpid, u16 tci, u16 wire_id, bool downstream,
			    struct xpon_vlan_config *config)
{
	struct airoha_xpon_vlan_packet packet = {
		.tpid[0] = tpid, .tci[0] = tci, .tags = 1,
	};

	return airoha_xpon_vlan_lookup_tags(table, &packet, wire_id, downstream, config);
}

int airoha_xpon_vlan_select(const struct airoha_xpon_vlan_table *table,
			    struct sk_buff *skb, u16 wire_id, bool downstream,
			    struct xpon_vlan_config *config)
{
	struct airoha_xpon_vlan_packet packet = {};
	struct xpon_pkt_key key;
	int ret, i;

	if (!table->count)
		return 0;

	ret = xpon_pkt_parse(skb, NULL, &key);
	if (ret)
		return ret;

	packet.tags = key.tag_count;
	for (i = 0; i < key.tag_count && i < ARRAY_SIZE(packet.tpid); i++) {
		packet.tpid[i] = key.tags[i].tpid;
		packet.tci[i] = key.tags[i].tci;
	}

	return airoha_xpon_vlan_lookup_tags(table, &packet, wire_id, downstream, config);
}

int airoha_xpon_vlan_apply(struct sk_buff *skb, const struct xpon_vlan_rule *rule,
			   struct xpon_vlan_undo *undo)
{
	struct xpon_vlan_action action;
	struct xpon_pkt_key key;
	int ret;

	if (rule->drop)
		return -EACCES;

	ret = xpon_pkt_parse(skb, NULL, &key);
	if (ret)
		return ret;

	if (key.tag_count != airoha_xpon_vlan_mode_tags(rule->tag_mode))
		return -EINVAL;

	airoha_xpon_rule_to_action(rule, &action);
	return xpon_vlan_apply_action(skb, &action, &key, NULL,
				      XPON_UNI_ANY, undo);
}

int airoha_xpon_vlan_restore(struct sk_buff *skb,
			     const struct xpon_vlan_undo *undo)
{
	return xpon_vlan_restore(skb, undo);
}

/* Same rule from the classifier's point of view?  The cookie is not part of it. */
static bool airoha_xpon_rule_eq(const struct airoha_xpon_service_cfg *a,
				const struct airoha_xpon_service_cfg *b)
{
	return a->origin == b->origin &&
	       a->gem_port_id == b->gem_port_id && a->tcont == b->tcont &&
	       a->queue == b->queue &&
	       a->vlan_valid == b->vlan_valid &&
	       (!a->vlan_valid || a->vlan_id == b->vlan_id) &&
	       a->pcp_valid == b->pcp_valid &&
	       (!a->pcp_valid || a->pcp == b->pcp) &&
	       a->default_service == b->default_service &&
	       a->tag_untagged == b->tag_untagged &&
	       (!a->tag_untagged || (a->tag_tci == b->tag_tci &&
				     a->strip_downstream == b->strip_downstream));
}

/* Caller serializes access to the table. */
int airoha_xpon_find_cookie(const struct airoha_xpon_service_table *table,
			    u32 cookie)
{
	int i, j;

	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		if (!table->rules[i].valid)
			continue;
	
		for (j = 0; j < table->ncookies[i]; j++)
			if (table->cookies[i][j] == cookie)
				return i;
	}

	return -1;
}

void airoha_xpon_forget_cookie(struct airoha_xpon_service_table *table,
			       u32 cookie)
{
	int i, j;

	i = airoha_xpon_find_cookie(table, cookie);
	if (i < 0)
		return;

	for (j = 0; j < table->ncookies[i]; j++) {
		if (table->cookies[i][j] != cookie)
			continue;
	
		table->ncookies[i]--;
		table->cookies[i][j] = table->cookies[i][table->ncookies[i]];
		table->cookies[i][table->ncookies[i]] = 0;
		break;
	}

	if (!table->ncookies[i])
		memset(&table->rules[i], 0, sizeof(table->rules[i]));
}

/* Reclaim buckets fragmented by deleting cookies from shared rules. */
static bool airoha_xpon_compact_services(struct airoha_xpon_service_table *table)
{
	bool reclaimed = false;
	int i, j;

	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		if (!table->rules[i].valid)
			continue;
	
		for (j = i + 1; j < AIROHA_XPON_MAX_SERVICES; j++) {
			if (table->ncookies[i] == AIROHA_XPON_SVC_MAX_COOKIES)
				break;
	
			if (!table->rules[j].valid ||
			    !airoha_xpon_rule_eq(&table->rules[i], &table->rules[j]))
				continue;
	
			while (table->ncookies[j] &&
			       table->ncookies[i] < AIROHA_XPON_SVC_MAX_COOKIES) {
				u8 last = --table->ncookies[j];

				table->cookies[i][table->ncookies[i]++] =
					table->cookies[j][last];
				table->cookies[j][last] = 0;
			}
	
			if (!table->ncookies[j]) {
				memset(&table->rules[j], 0, sizeof(table->rules[j]));
				reclaimed = true;
			}
		}
	}

	return reclaimed;
}

/*
 * Choose the destination before detaching an existing cookie. A failed
 * replacement must leave both its previous rule and the default intact.
 * Full cookie buckets spill into another rule slot, as on the EcoNet path.
 */
int airoha_xpon_store_service(struct airoha_xpon_service_table *table,
			      const struct airoha_xpon_service_cfg *cfg)
{
	int old, empty, target, i;

retry:
	old = airoha_xpon_find_cookie(table, cfg->cookie);
	empty = -1;
	target = -1;

	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		if (empty < 0 &&
		    (!table->rules[i].valid || (i == old && table->ncookies[i] == 1)))
			empty = i;
	
		if (table->rules[i].valid &&
		    airoha_xpon_rule_eq(&table->rules[i], cfg) &&
		    (i == old || table->ncookies[i] < AIROHA_XPON_SVC_MAX_COOKIES)) {
			target = i;
			break;
		}
	}
	if (target < 0)
		target = empty;

	if (target < 0) {
		if (airoha_xpon_compact_services(table))
			goto retry;
	
		return -ENOSPC;
	}

	if (target != old || !airoha_xpon_rule_eq(&table->rules[target], cfg)) {
		airoha_xpon_forget_cookie(table, cfg->cookie);
		if (!table->rules[target].valid) {
			table->rules[target] = *cfg;
			table->rules[target].valid = true;
		}
		table->cookies[target][table->ncookies[target]++] = cfg->cookie;
	}

	if (cfg->default_service)
		for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++)
			if (i != target)
				table->rules[i].default_service = false;

	return 0;
}
