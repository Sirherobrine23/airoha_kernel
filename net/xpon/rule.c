// SPDX-License-Identifier: GPL-2.0-only
/*
 * Unified ANI/UNI VLAN and forwarding rule store backed by HW offload.
 *
 * Rules can be installed by userspace (Netlink or Sysfs), in-kernel OMCI,
 * or in-kernel OAM, and are delegated to MAC/Ethernet hardware offload.
 */

#include <linux/slab.h>

#include "internal.h"

static int xpon_rule_hw_program(struct xpon_device *xpon,
				const struct xpon_rule *rule, bool add)
{
	struct xpon_netdev_link *link = READ_ONCE(xpon->netlink);

	if (xpon->ops->offload_rule)
		return xpon->ops->offload_rule(xpon, rule, add);
	if (link && link->ops->offload_rule)
		return link->ops->offload_rule(link->netdev, rule, add);
	return -EOPNOTSUPP;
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
		    rule->wire_id == in->wire_id &&
		    rule->tcont_alloc_id == in->tcont_alloc_id &&
		    rule->queue == in->queue &&
		    !memcmp(&rule->match, &in->match, sizeof(rule->match)) &&
		    !memcmp(&rule->action, &in->action, sizeof(rule->action))) {
			found = true;
			break;
		}
	}
	mutex_unlock(&xpon->prov_lock);
	return found;
}

int xpon_rule_apply(struct xpon_device *xpon, const struct xpon_rule *in)
{
	struct xpon_rule *rule, *existing;
	struct xpon_tcont_info *t;
	u32 id;
	int ret;

	if (!xpon || !in || in->dir < XPON_UAPI_RULE_UPSTREAM ||
	    in->dir > XPON_UAPI_RULE_BIDIR)
		return -EINVAL;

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
			if (in->origin == XPON_UAPI_RULE_OMCI)
				return -ENOENT;
			xpon_tcont_set(xpon, in->tcont_alloc_id, 0, 0, true);
		}
	}

	mutex_lock(&xpon->prov_lock);
	id = in->id ? in->id : ++xpon->next_rule_id;
	if (!id)
		id = ++xpon->next_rule_id;

	existing = xa_load(&xpon->rules, id);
	if (existing && existing->offloaded)
		xpon_rule_hw_program(xpon, existing, false);

	rule = existing ?: kzalloc(sizeof(*rule), GFP_KERNEL);
	if (!rule) {
		mutex_unlock(&xpon->prov_lock);
		return -ENOMEM;
	}

	*rule = *in;
	rule->id = id;
	if (rule->tcont_alloc_id) {
		t = xa_load(&xpon->tconts, rule->tcont_alloc_id);
		if (t)
			rule->tcont_hw_slot = t->hw_slot;
	}
	ret = xpon_rule_hw_program(xpon, rule, true);
	if (ret && ret != -EOPNOTSUPP) {
		if (!existing)
			kfree(rule);
		mutex_unlock(&xpon->prov_lock);
		return ret;
	}
	rule->offloaded = (ret == 0);

	if (!existing) {
		ret = xa_err(xa_store(&xpon->rules, id, rule, GFP_KERNEL));
		if (ret) {
			if (rule->offloaded)
				xpon_rule_hw_program(xpon, rule, false);
			kfree(rule);
			mutex_unlock(&xpon->prov_lock);
			return ret;
		}
	}
	{
		u32 count = xpon_rules_count_locked(xpon);

		mutex_unlock(&xpon->prov_lock);
		xpon_set_active_rules(xpon, count);
	}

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
	if (rule->offloaded)
		xpon_rule_hw_program(xpon, rule, false);
	kfree(rule);
	count = xpon_rules_count_locked(xpon);
	mutex_unlock(&xpon->prov_lock);

	xpon_set_active_rules(xpon, count);
	xpon_queue_event(xpon, XPON_EVENT_RULE);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_rule_delete);

int xpon_rules_clear_origin(struct xpon_device *xpon, u8 origin)
{
	struct xpon_rule *rule;
	unsigned long idx;
	u32 count;

	mutex_lock(&xpon->prov_lock);
	xa_for_each(&xpon->rules, idx, rule) {
		if (rule->origin != origin)
			continue;
		if (rule->offloaded)
			xpon_rule_hw_program(xpon, rule, false);
		xa_erase(&xpon->rules, idx);
		kfree(rule);
	}
	count = xpon_rules_count_locked(xpon);
	mutex_unlock(&xpon->prov_lock);

	xpon_set_active_rules(xpon, count);
	xpon_queue_event(xpon, XPON_EVENT_RULE);
	return 0;
}

void xpon_rules_cleanup(struct xpon_device *xpon)
{
	struct xpon_rule *rule;
	unsigned long idx;

	mutex_lock(&xpon->prov_lock);
	xa_for_each(&xpon->rules, idx, rule) {
		if (rule->offloaded)
			xpon_rule_hw_program(xpon, rule, false);
		xa_erase(&xpon->rules, idx);
		kfree(rule);
	}
	mutex_unlock(&xpon->prov_lock);
	xpon_set_active_rules(xpon, 0);
}
