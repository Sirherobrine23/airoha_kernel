// SPDX-License-Identifier: GPL-2.0-only
/*
 * Unified ANI/UNI VLAN and forwarding rule store backed by HW offload
 * with granular per-rule hw_flags and software fallback support.
 *
 * Rules can be installed by userspace (Netlink or Sysfs), in-kernel OMCI,
 * or in-kernel OAM, and are delegated to MAC/Ethernet hardware offload.
 */

#include <linux/slab.h>

#include "internal.h"

void xpon_datapath_ensure_init(struct xpon_device *xpon)
{
	if (!xpon || smp_load_acquire(&xpon->dp_inited))
		return;

	mutex_lock(&xpon->prov_lock);
	if (!xpon->dp_inited) {
		spin_lock_init(&xpon->dp_lock);
		INIT_LIST_HEAD(&xpon->vlan_filters);
		xa_init(&xpon->ani_map);
		INIT_LIST_HEAD(&xpon->gem_maps);
		xa_init(&xpon->queue_maps);
		xa_init(&xpon->ds_maps);
		INIT_LIST_HEAD(&xpon->epon_cls);
		xa_init(&xpon->port_llid_maps);
		xa_init(&xpon->llid_queues);
		xa_init(&xpon->meters);
		INIT_LIST_HEAD(&xpon->us_policers);
		xpon_vlan_init_locked(xpon);
		xpon_mapping_init_locked(xpon);
		smp_store_release(&xpon->dp_inited, true);
	}
	mutex_unlock(&xpon->prov_lock);
}

static u32 xpon_rule_legacy_hw_flags(const struct xpon_rule *rule)
{
	u32 flags = 0;
	bool has_vlan_action = rule->action.drop || rule->action.pop_tags ||
			       rule->action.push_outer ||
			       rule->action.push_inner ||
			       rule->action.rewrite_outer ||
			       rule->action.rewrite_inner;

	if (!rule->action.drop && rule->dir != XPON_UAPI_RULE_DOWNSTREAM &&
	    (rule->wire_id || rule->tcont_alloc_id))
		flags |= XPON_RULE_HW_CLASSIFY;
	if (has_vlan_action && rule->dir != XPON_UAPI_RULE_DOWNSTREAM)
		flags |= XPON_RULE_HW_VLAN_TX;
	if (has_vlan_action && rule->dir != XPON_UAPI_RULE_UPSTREAM)
		flags |= XPON_RULE_HW_VLAN_RX;
	return flags;
}

static int xpon_rule_hw_program(struct xpon_device *xpon,
				const struct xpon_rule *rule, bool add,
				u32 *hw_flags)
{
	struct xpon_netdev_link *link;
	u32 flags = 0;
	int ret = -EOPNOTSUPP;

	if (xpon->ops->program_rule) {
		ret = xpon->ops->program_rule(xpon, rule, add, &flags);
		if (hw_flags)
			*hw_flags = (ret == 0 && add) ? flags : 0;
		return ret;
	}

	link = xpon_netdev_get_link(xpon);
	if (link && link->ops->program_rule) {
		ret = link->ops->program_rule(link->netdev, rule, add, &flags);
		xpon_netdev_put_link(link);
		if (hw_flags)
			*hw_flags = (ret == 0 && add) ? flags : 0;
		return ret;
	}
	if (xpon->ops->offload_rule) {
		if (link)
			xpon_netdev_put_link(link);
		ret = xpon->ops->offload_rule(xpon, rule, add);
		if (hw_flags)
			*hw_flags = (ret == 0 && add) ?
				    xpon_rule_legacy_hw_flags(rule) : 0;
		return ret;
	}
	if (link && link->ops->offload_rule) {
		ret = link->ops->offload_rule(link->netdev, rule, add);
		xpon_netdev_put_link(link);
		if (hw_flags)
			*hw_flags = (ret == 0 && add) ?
				    xpon_rule_legacy_hw_flags(rule) : 0;
		return ret;
	}
	if (link)
		xpon_netdev_put_link(link);

	if (hw_flags)
		*hw_flags = 0;
	return ret;
}

int xpon_dp_hw_program_filter(struct xpon_device *xpon,
			      const struct xpon_vlan_filter *filter, bool add)
{
	struct xpon_netdev_link *link;
	int ret = -EOPNOTSUPP;

	if (xpon->ops->program_filter)
		return xpon->ops->program_filter(xpon, filter, add);
	link = xpon_netdev_get_link(xpon);
	if (link) {
		if (link->ops->program_filter)
			ret = link->ops->program_filter(link->netdev, filter, add);
		xpon_netdev_put_link(link);
	}
	return ret;
}

int xpon_dp_hw_program_meter(struct xpon_device *xpon,
			     const struct xpon_meter_cfg *meter, bool add)
{
	struct xpon_netdev_link *link;
	int ret = -EOPNOTSUPP;

	if (xpon->ops->program_meter)
		return xpon->ops->program_meter(xpon, meter, add);
	link = xpon_netdev_get_link(xpon);
	if (link) {
		if (link->ops->program_meter)
			ret = link->ops->program_meter(link->netdev, meter, add);
		xpon_netdev_put_link(link);
	}
	return ret;
}

static void xpon_rule_free_rcu(struct xpon_rule *rule)
{
	if (!rule)
		return;
	if (rule->ext_match)
		kfree_rcu_mightsleep(rule->ext_match);
	kfree_rcu_mightsleep(rule);
}

static void xpon_rule_free(struct xpon_rule *rule)
{
	if (!rule)
		return;
	kfree(rule->ext_match);
	kfree(rule);
}

static u32 xpon_rules_count_locked(struct xpon_device *xpon)
{
	struct xpon_rule *rule;
	unsigned long idx;
	u32 count = 0;

	xa_for_each(&xpon->rules, idx, rule)
		count++;
	return count;
}

static bool xpon_ext_match_equal(const struct xpon_rule *a,
				 const struct xpon_rule *b)
{
	if (a->ext_match_count != b->ext_match_count)
		return false;
	if (!a->ext_match_count)
		return true;
	if (!a->ext_match || !b->ext_match)
		return false;
	return !memcmp(a->ext_match, b->ext_match,
		       a->ext_match_count * sizeof(*a->ext_match));
}

static bool xpon_vlan_match_equal(const struct xpon_vlan_match *a,
				  const struct xpon_vlan_match *b)
{
	return a->tag_count == b->tag_count &&
	       a->outer_tpid == b->outer_tpid &&
	       a->outer_vid == b->outer_vid &&
	       a->outer_pcp == b->outer_pcp &&
	       a->inner_tpid == b->inner_tpid &&
	       a->inner_vid == b->inner_vid &&
	       a->inner_pcp == b->inner_pcp &&
	       a->ethertype == b->ethertype &&
	       a->outer_tpid_mode == b->outer_tpid_mode &&
	       a->inner_tpid_mode == b->inner_tpid_mode &&
	       a->outer_dei_valid == b->outer_dei_valid &&
	       (!a->outer_dei_valid || a->outer_dei == b->outer_dei) &&
	       a->inner_dei_valid == b->inner_dei_valid &&
	       (!a->inner_dei_valid || a->inner_dei == b->inner_dei);
}

static bool xpon_vlan_action_equal(const struct xpon_vlan_action *a,
				   const struct xpon_vlan_action *b)
{
	return a->drop == b->drop &&
	       a->pop_tags == b->pop_tags &&
	       a->push_outer == b->push_outer &&
	       a->new_outer_tpid == b->new_outer_tpid &&
	       a->new_outer_vid == b->new_outer_vid &&
	       a->new_outer_pcp == b->new_outer_pcp &&
	       a->push_inner == b->push_inner &&
	       a->new_inner_tpid == b->new_inner_tpid &&
	       a->new_inner_vid == b->new_inner_vid &&
	       a->new_inner_pcp == b->new_inner_pcp &&
	       a->rewrite_outer == b->rewrite_outer &&
	       a->rewrite_inner == b->rewrite_inner &&
	       a->new_outer_tpid_mode == b->new_outer_tpid_mode &&
	       a->new_inner_tpid_mode == b->new_inner_tpid_mode &&
	       a->new_outer_vid_mode == b->new_outer_vid_mode &&
	       a->new_inner_vid_mode == b->new_inner_vid_mode &&
	       a->new_outer_pcp_mode == b->new_outer_pcp_mode &&
	       a->new_inner_pcp_mode == b->new_inner_pcp_mode &&
	       a->new_outer_dei == b->new_outer_dei &&
	       a->new_inner_dei == b->new_inner_dei;
}

bool xpon_rule_has_duplicate(struct xpon_device *xpon,
			     const struct xpon_rule *in)
{
	struct xpon_rule *rule;
	unsigned long idx;
	bool found = false;

	if (!xpon || !in)
		return false;

	mutex_lock(&xpon->prov_lock);
	xa_for_each(&xpon->rules, idx, rule) {
		if (rule->origin == in->origin &&
		    rule->dir == in->dir &&
		    rule->uni_id == in->uni_id &&
		    rule->ani_id == in->ani_id &&
		    rule->wire_id == in->wire_id &&
		    rule->tcont_alloc_id == in->tcont_alloc_id &&
		    rule->queue == in->queue &&
		    rule->meter_id == in->meter_id &&
		    xpon_vlan_match_equal(&rule->match, &in->match) &&
		    xpon_vlan_action_equal(&rule->action, &in->action) &&
		    xpon_ext_match_equal(rule, in)) {
			found = true;
			break;
		}
	}
	mutex_unlock(&xpon->prov_lock);
	return found;
}

void xpon_datapath_get_caps(struct xpon_device *xpon,
			    struct xpon_datapath_caps *caps)
{
	struct xpon_netdev_link *link;
	struct xpon_datapath_caps nd_caps = {};

	if (!caps)
		return;
	memset(caps, 0, sizeof(*caps));
	if (!xpon)
		return;

	caps->rule_match_caps = xpon->limits.rule_match_caps;
	caps->rule_action_caps = xpon->limits.rule_action_caps;
	caps->filter_caps = xpon->limits.filter_caps;

	link = xpon_netdev_get_link(xpon);
	if (link) {
		if (link->ops->get_datapath_caps &&
		    !link->ops->get_datapath_caps(link->netdev, &nd_caps)) {
			caps->rule_match_caps |= nd_caps.rule_match_caps;
			caps->rule_action_caps |= nd_caps.rule_action_caps;
			caps->filter_caps |= nd_caps.filter_caps;
		}
		xpon_netdev_put_link(link);
	}
}
EXPORT_SYMBOL_GPL(xpon_datapath_get_caps);

void xpon_rule_batch_begin(struct xpon_device *xpon)
{
	struct xpon_netdev_link *link;

	if (!xpon)
		return;

	xpon_datapath_ensure_init(xpon);
	mutex_lock(&xpon->prov_lock);
	if (xpon->dp_batch_depth++ == 0) {
		if (xpon->ops->batch_begin)
			xpon->ops->batch_begin(xpon);
		link = xpon_netdev_get_link(xpon);
		if (link) {
			if (link->ops->batch_begin)
				link->ops->batch_begin(link->netdev);
			xpon_netdev_put_link(link);
		}
	}
	mutex_unlock(&xpon->prov_lock);
}
EXPORT_SYMBOL_GPL(xpon_rule_batch_begin);

void xpon_rule_batch_commit(struct xpon_device *xpon)
{
	struct xpon_netdev_link *link;

	if (!xpon)
		return;

	mutex_lock(&xpon->prov_lock);
	if (!xpon->dp_batch_depth) {
		mutex_unlock(&xpon->prov_lock);
		return;
	}
	if (--xpon->dp_batch_depth == 0) {
		if (xpon->ops->batch_commit)
			xpon->ops->batch_commit(xpon);
		link = xpon_netdev_get_link(xpon);
		if (link) {
			if (link->ops->batch_commit)
				link->ops->batch_commit(link->netdev);
			xpon_netdev_put_link(link);
		}
	}
	mutex_unlock(&xpon->prov_lock);
}
EXPORT_SYMBOL_GPL(xpon_rule_batch_commit);

int xpon_rule_check(struct xpon_device *xpon, const struct xpon_rule *rule,
		    u32 *supported_hw_flags)
{
	struct xpon_netdev_link *link;
	int ret = -EOPNOTSUPP;

	if (!xpon || !rule || !supported_hw_flags)
		return -EINVAL;

	*supported_hw_flags = 0;
	if (xpon->ops->check_rule)
		return xpon->ops->check_rule(xpon, rule, supported_hw_flags);
	link = xpon_netdev_get_link(xpon);
	if (link) {
		if (link->ops->check_rule) {
			ret = link->ops->check_rule(link->netdev, rule,
						    supported_hw_flags);
		} else if (xpon->ops->offload_rule || link->ops->offload_rule) {
			*supported_hw_flags = xpon_rule_legacy_hw_flags(rule);
			ret = 0;
		}
		xpon_netdev_put_link(link);
		return ret;
	}
	if (xpon->ops->offload_rule) {
		*supported_hw_flags = xpon_rule_legacy_hw_flags(rule);
		return 0;
	}
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_rule_check);

int xpon_rule_get_stats(struct xpon_device *xpon, u32 id,
			struct xpon_rule_stats *stats)
{
	struct xpon_netdev_link *link;
	struct xpon_rule *rule;
	int ret = -EOPNOTSUPP;

	if (!xpon || !id || !stats)
		return -EINVAL;

	memset(stats, 0, sizeof(*stats));

	mutex_lock(&xpon->prov_lock);
	rule = xa_load(&xpon->rules, id);
	if (!rule) {
		mutex_unlock(&xpon->prov_lock);
		return -ENOENT;
	}
	if (!(rule->hw_flags & XPON_RULE_HW_STATS)) {
		mutex_unlock(&xpon->prov_lock);
		return -EOPNOTSUPP;
	}

	if (xpon->ops->get_rule_stats) {
		ret = xpon->ops->get_rule_stats(xpon, id, stats);
	} else {
		link = xpon_netdev_get_link(xpon);
		if (link) {
			if (link->ops->get_rule_stats)
				ret = link->ops->get_rule_stats(link->netdev,
								id, stats);
			xpon_netdev_put_link(link);
		}
	}
	mutex_unlock(&xpon->prov_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_rule_get_stats);

int xpon_rule_apply(struct xpon_device *xpon, const struct xpon_rule *in)
{
	struct xpon_match_entry *ext_copy = NULL;
	struct xpon_rule *rule, *existing;
	struct xpon_tcont_info *t;
	u32 id, hw_flags = 0, count;
	int ret;

	if (!xpon || !in || in->dir < XPON_UAPI_RULE_UPSTREAM ||
	    in->dir > XPON_UAPI_RULE_BIDIR)
		return -EINVAL;

	if (in->ext_match_count > XPON_MAX_CLS_MATCHES ||
	    (in->ext_match_count && !in->ext_match))
		return -EINVAL;

	xpon_datapath_ensure_init(xpon);

	if (in->ext_match_count) {
		ext_copy = kmemdup(in->ext_match,
				   in->ext_match_count * sizeof(*ext_copy),
				   GFP_KERNEL);
		if (!ext_copy)
			return -ENOMEM;
	}

	/*
	 * Only manual/non-OMCI rules may auto-allocate a T-CONT slot; OMCI
	 * rules must bind to a T-CONT already assigned by the OLT (PLOAM
	 * Assign_Alloc-ID or OMCI SET on ME 262) so we never program an
	 * unassigned Alloc-ID into the GPON MAC on a shared PON port.
	 */
	if (in->tcont_alloc_id && in->tcont_alloc_id != 0xffff) {
		bool have_tcont;

		mutex_lock(&xpon->prov_lock);
		have_tcont = !!xa_load(&xpon->tconts, in->tcont_alloc_id);
		mutex_unlock(&xpon->prov_lock);
		if (!have_tcont) {
			if (in->origin == XPON_UAPI_RULE_OMCI) {
				kfree(ext_copy);
				return -ENOENT;
			}
			xpon_tcont_set(xpon, in->tcont_alloc_id, 0, 0, true);
		}
	}

	rule = kzalloc(sizeof(*rule), GFP_KERNEL);
	if (!rule) {
		kfree(ext_copy);
		return -ENOMEM;
	}

	mutex_lock(&xpon->prov_lock);
	id = in->id ? in->id : ++xpon->next_rule_id;
	if (!id)
		id = ++xpon->next_rule_id;

	existing = xa_load(&xpon->rules, id);
	if (existing && (existing->offloaded || existing->hw_flags))
		xpon_rule_hw_program(xpon, existing, false, NULL);

	*rule = *in;
	rule->id = id;
	rule->ext_match = ext_copy;
	rule->hw_flags = 0;
	rule->offloaded = false;
	if (rule->tcont_alloc_id) {
		t = xa_load(&xpon->tconts, rule->tcont_alloc_id);
		if (t)
			rule->tcont_hw_slot = t->hw_slot;
	}
	ret = xpon_rule_hw_program(xpon, rule, true, &hw_flags);
	if (ret && ret != -EOPNOTSUPP) {
		if (existing) {
			WRITE_ONCE(existing->hw_flags, 0);
			WRITE_ONCE(existing->offloaded, false);
		}
		mutex_unlock(&xpon->prov_lock);
		xpon_rule_free(rule);
		return ret;
	}
	rule->hw_flags = (ret == 0) ? hw_flags : 0;
	rule->offloaded = !!rule->hw_flags;

	ret = xa_err(xa_store(&xpon->rules, id, rule, GFP_KERNEL));
	if (ret) {
		if (rule->offloaded || rule->hw_flags)
			xpon_rule_hw_program(xpon, rule, false, NULL);
		if (existing) {
			WRITE_ONCE(existing->hw_flags, 0);
			WRITE_ONCE(existing->offloaded, false);
		}
		mutex_unlock(&xpon->prov_lock);
		xpon_rule_free(rule);
		return ret;
	}
	count = xpon_rules_count_locked(xpon);
	mutex_unlock(&xpon->prov_lock);

	/* RCU-safe reclaim for hot-path readers using rcu_read_lock() */
	xpon_rule_free_rcu(existing);
	xpon_set_active_rules(xpon, count);
	xpon_queue_event(xpon, XPON_EVENT_RULE);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_rule_apply);

int xpon_rule_delete(struct xpon_device *xpon, u32 id)
{
	struct xpon_rule *rule;
	u32 count;

	if (!xpon || !id)
		return -EINVAL;

	mutex_lock(&xpon->prov_lock);
	rule = xa_erase(&xpon->rules, id);
	if (!rule) {
		mutex_unlock(&xpon->prov_lock);
		return -ENOENT;
	}
	if (rule->offloaded || rule->hw_flags)
		xpon_rule_hw_program(xpon, rule, false, NULL);
	count = xpon_rules_count_locked(xpon);
	mutex_unlock(&xpon->prov_lock);

	xpon_rule_free_rcu(rule);
	xpon_set_active_rules(xpon, count);
	xpon_queue_event(xpon, XPON_EVENT_RULE);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_rule_delete);

int xpon_rule_flush_origin(struct xpon_device *xpon, u8 origin)
{
	struct xpon_netdev_link *link;
	struct xpon_rule *rule;
	unsigned long idx;
	bool hw_flushed = false;
	u32 count;

	if (!xpon)
		return -EINVAL;

	mutex_lock(&xpon->prov_lock);
	if (xpon->ops->flush_rules) {
		if (!xpon->ops->flush_rules(xpon, origin))
			hw_flushed = true;
	} else {
		link = xpon_netdev_get_link(xpon);
		if (link) {
			if (link->ops->flush_rules &&
			    !link->ops->flush_rules(link->netdev, origin))
				hw_flushed = true;
			xpon_netdev_put_link(link);
		}
	}

	xa_for_each(&xpon->rules, idx, rule) {
		if (origin != XPON_RULE_ORIGIN_ALL && rule->origin != origin)
			continue;
		if (!hw_flushed && (rule->offloaded || rule->hw_flags))
			xpon_rule_hw_program(xpon, rule, false, NULL);
		xa_erase(&xpon->rules, idx);
		xpon_rule_free_rcu(rule);
	}
	count = xpon_rules_count_locked(xpon);
	mutex_unlock(&xpon->prov_lock);

	xpon_set_active_rules(xpon, count);
	xpon_queue_event(xpon, XPON_EVENT_RULE);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_rule_flush_origin);

int xpon_rules_clear_origin(struct xpon_device *xpon, u8 origin)
{
	return xpon_rule_flush_origin(xpon, origin);
}

void xpon_rules_cleanup(struct xpon_device *xpon)
{
	struct xpon_rule *rule;
	unsigned long idx;

	mutex_lock(&xpon->prov_lock);
	xa_for_each(&xpon->rules, idx, rule) {
		if (rule->offloaded || rule->hw_flags)
			xpon_rule_hw_program(xpon, rule, false, NULL);
		xa_erase(&xpon->rules, idx);
		xpon_rule_free_rcu(rule);
	}
	mutex_unlock(&xpon->prov_lock);

	if (READ_ONCE(xpon->dp_inited)) {
		mutex_lock(&xpon->prov_lock);
		smp_store_release(&xpon->dp_inited, false);
		mutex_unlock(&xpon->prov_lock);
		/* Ensure all hot-path RCU readers have exited before freeing */
		synchronize_rcu();
		xpon_vlan_cleanup(xpon);
		xpon_mapping_cleanup(xpon);
		synchronize_rcu();
		mutex_lock(&xpon->prov_lock);
		xa_destroy(&xpon->ani_map);
		xa_destroy(&xpon->queue_maps);
		xa_destroy(&xpon->ds_maps);
		xa_destroy(&xpon->port_llid_maps);
		xa_destroy(&xpon->llid_queues);
		xa_destroy(&xpon->meters);
		mutex_unlock(&xpon->prov_lock);
	} else {
		synchronize_rcu();
	}
	xpon_set_active_rules(xpon, 0);
}
