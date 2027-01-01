// SPDX-License-Identifier: GPL-2.0-only
/*
 * Vendor-agnostic xPON mapping and classification engine.
 *
 * Manages GEM-to-ANI mappings, GPON/XGS upstream flow-to-GEM rules,
 * GEM-to-T-CONT/priority-queue mappings, downstream GEM mappings,
 * generic trTCM/policer meters, upstream VLAN policer bindings,
 * EPON/XEPON L2/L3/L4 classification rules, UNI-to-LLID bindings,
 * and LLID queue weight/scheduler configuration.
 *
 * Locking & RCU rules:
 * - Writers acquire xpon->prov_lock (allowing sleeping allocations and
 *   hardware callbacks) and take xpon->dp_lock only around list_head
 *   RCU updates (lock order: mode_lock -> prov_lock -> dp_lock).
 * - Hot-path readers check smp_load_acquire(&xpon->dp_inited) and run
 *   locklessly under rcu_read_lock().
 * - All stored entries are treated as immutable once published; updates
 *   replace entries atomically and reclaim old entries via kfree_rcu().
 */

#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/rculist.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "internal.h"

#define XPON_GEM_MAP_ALL_FLAGS	(XPON_GEM_MAP_F_TAG_FLAG | \
				 XPON_GEM_MAP_F_UNI_ID | \
				 XPON_GEM_MAP_F_ANI_ID | \
				 XPON_GEM_MAP_F_VID | \
				 XPON_GEM_MAP_F_DSCP | \
				 XPON_GEM_MAP_F_PCP | \
				 XPON_GEM_MAP_F_GEM_PORT)

struct xpon_ani_map_node {
	struct rcu_head rcu;
	struct xpon_ani_map_entry entry;
};

struct xpon_gem_map_node {
	struct list_head list;
	struct rcu_head rcu;
	struct xpon_gem_map_rule rule;
};

struct xpon_queue_map_node {
	struct rcu_head rcu;
	struct xpon_queue_map_rule rule;
};

struct xpon_ds_map_node {
	struct rcu_head rcu;
	struct xpon_ds_map_rule rule;
};

struct xpon_meter_node {
	struct rcu_head rcu;
	struct xpon_meter_cfg cfg;
};

struct xpon_us_policer_node {
	struct list_head list;
	struct rcu_head rcu;
	struct xpon_us_vlan_policer policer;
};

struct xpon_epon_cls_node {
	struct list_head list;
	struct rcu_head rcu;
	struct xpon_epon_cls_rule rule;
};

struct xpon_port_llid_map_node {
	struct rcu_head rcu;
	struct xpon_port_llid_map map;
};

struct xpon_llid_queue_node {
	struct rcu_head rcu;
	struct xpon_llid_queue_cfg cfg;
};

/* ==========================================================================
 * 1. GEM <-> ANI mapping
 * ========================================================================== */

int xpon_ani_map_add(struct xpon_device *xpon, u16 gem_port_id, u16 ani_id)
{
	struct xpon_ani_map_node *old, *node;
	u16 i;
	int ret;

	if (!xpon || gem_port_id == XPON_WIRE_ID_ANY || ani_id == XPON_ANI_ANY)
		return -EINVAL;

	xpon_datapath_ensure_init(xpon);

	mutex_lock(&xpon->prov_lock);
	old = xa_load(&xpon->ani_map, gem_port_id);
	if (old) {
		for (i = 0; i < old->entry.ani_count; i++) {
			if (old->entry.ani_ids[i] == ani_id) {
				mutex_unlock(&xpon->prov_lock);
				return 0;
			}
		}
		if (old->entry.ani_count >= XPON_GEM_MAX_ANIS) {
			mutex_unlock(&xpon->prov_lock);
			return -ENOSPC;
		}
	}

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node) {
		mutex_unlock(&xpon->prov_lock);
		return -ENOMEM;
	}

	if (old)
		node->entry = old->entry;
	else
		node->entry.gem_port_id = gem_port_id;

	node->entry.ani_ids[node->entry.ani_count++] = ani_id;

	ret = xa_err(xa_store(&xpon->ani_map, gem_port_id, node, GFP_KERNEL));
	if (ret) {
		kfree(node);
		mutex_unlock(&xpon->prov_lock);
		return ret;
	}

	if (old)
		kfree_rcu(old, rcu);
	mutex_unlock(&xpon->prov_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_ani_map_add);

int xpon_ani_map_del(struct xpon_device *xpon, u16 gem_port_id, u16 ani_id)
{
	struct xpon_ani_map_node *old, *node;
	u16 i, dst = 0;
	bool found = false;
	int ret;

	if (!xpon || gem_port_id == XPON_WIRE_ID_ANY || ani_id == XPON_ANI_ANY)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	mutex_lock(&xpon->prov_lock);
	old = xa_load(&xpon->ani_map, gem_port_id);
	if (!old) {
		mutex_unlock(&xpon->prov_lock);
		return -ENOENT;
	}

	for (i = 0; i < old->entry.ani_count; i++) {
		if (old->entry.ani_ids[i] == ani_id) {
			found = true;
			break;
		}
	}
	if (!found) {
		mutex_unlock(&xpon->prov_lock);
		return -ENOENT;
	}

	if (old->entry.ani_count == 1) {
		xa_erase(&xpon->ani_map, gem_port_id);
		kfree_rcu(old, rcu);
		mutex_unlock(&xpon->prov_lock);
		return 0;
	}

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node) {
		mutex_unlock(&xpon->prov_lock);
		return -ENOMEM;
	}
	node->entry.gem_port_id = gem_port_id;
	for (i = 0; i < old->entry.ani_count; i++) {
		if (old->entry.ani_ids[i] != ani_id)
			node->entry.ani_ids[dst++] = old->entry.ani_ids[i];
	}
	node->entry.ani_count = dst;

	ret = xa_err(xa_store(&xpon->ani_map, gem_port_id, node, GFP_KERNEL));
	if (ret) {
		kfree(node);
		mutex_unlock(&xpon->prov_lock);
		return ret;
	}

	kfree_rcu(old, rcu);
	mutex_unlock(&xpon->prov_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_ani_map_del);

int xpon_ani_map_get(struct xpon_device *xpon, u16 gem_port_id,
		     struct xpon_ani_map_entry *out)
{
	struct xpon_ani_map_node *node;

	if (!xpon || !out || gem_port_id == XPON_WIRE_ID_ANY)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	rcu_read_lock();
	node = xa_load(&xpon->ani_map, gem_port_id);
	if (node)
		*out = node->entry;
	rcu_read_unlock();

	return node ? 0 : -ENOENT;
}
EXPORT_SYMBOL_GPL(xpon_ani_map_get);

static void xpon_ani_map_clear_locked(struct xpon_device *xpon)
{
	struct xpon_ani_map_node *node;
	unsigned long idx;

	xa_for_each(&xpon->ani_map, idx, node) {
		xa_erase(&xpon->ani_map, idx);
		kfree_rcu(node, rcu);
	}
}

void xpon_ani_map_clear(struct xpon_device *xpon)
{
	if (!xpon || !smp_load_acquire(&xpon->dp_inited))
		return;

	mutex_lock(&xpon->prov_lock);
	xpon_ani_map_clear_locked(xpon);
	mutex_unlock(&xpon->prov_lock);
}
EXPORT_SYMBOL_GPL(xpon_ani_map_clear);

/* ==========================================================================
 * 2. GPON/XGS upstream flow -> GEM mapping
 * ========================================================================== */

static void xpon_gem_map_normalize(struct xpon_gem_map_rule *r)
{
	r->match_flags &= XPON_GEM_MAP_ALL_FLAGS;
	if (!(r->match_flags & XPON_GEM_MAP_F_TAG_FLAG))
		r->tag_flag = 0;
	else
		r->tag_flag = !!r->tag_flag;
	if (!(r->match_flags & XPON_GEM_MAP_F_UNI_ID))
		r->uni_id = XPON_UNI_ANY;
	if (!(r->match_flags & XPON_GEM_MAP_F_ANI_ID))
		r->ani_id = XPON_ANI_ANY;
	if (!(r->match_flags & XPON_GEM_MAP_F_VID))
		r->vid = 0;
	if (!(r->match_flags & XPON_GEM_MAP_F_DSCP))
		r->dscp = 0;
	if (!(r->match_flags & XPON_GEM_MAP_F_PCP))
		r->pcp = 0;
	r->specificity = hweight16(r->match_flags);
}

static bool xpon_gem_map_equal(const struct xpon_gem_map_rule *a,
			       const struct xpon_gem_map_rule *b)
{
	return a->match_flags == b->match_flags &&
	       a->gem_port_id == b->gem_port_id &&
	       a->tag_flag == b->tag_flag &&
	       a->uni_id == b->uni_id &&
	       a->ani_id == b->ani_id &&
	       a->vid == b->vid &&
	       a->dscp == b->dscp &&
	       a->pcp == b->pcp;
}

static bool xpon_gem_map_is_less_specific(const struct xpon_gem_map_rule *cur,
					  const struct xpon_gem_map_rule *cand)
{
	if (cur->specificity >= cand->specificity)
		return false;
	if (cur->gem_port_id != cand->gem_port_id)
		return false;
	if (cur->match_flags & ~cand->match_flags)
		return false;

	if ((cur->match_flags & XPON_GEM_MAP_F_TAG_FLAG) &&
	    cur->tag_flag != cand->tag_flag)
		return false;
	if ((cur->match_flags & XPON_GEM_MAP_F_UNI_ID) &&
	    cur->uni_id != cand->uni_id)
		return false;
	if ((cur->match_flags & XPON_GEM_MAP_F_ANI_ID) &&
	    cur->ani_id != cand->ani_id)
		return false;
	if ((cur->match_flags & XPON_GEM_MAP_F_VID) &&
	    cur->vid != cand->vid)
		return false;
	if ((cur->match_flags & XPON_GEM_MAP_F_DSCP) &&
	    cur->dscp != cand->dscp)
		return false;
	if ((cur->match_flags & XPON_GEM_MAP_F_PCP) &&
	    cur->pcp != cand->pcp)
		return false;

	return true;
}

static int xpon_gem_map_validate(const struct xpon_gem_map_rule *rule)
{
	u16 flags;

	if (!rule || rule->gem_port_id == XPON_WIRE_ID_ANY)
		return -EINVAL;

	flags = rule->match_flags & XPON_GEM_MAP_ALL_FLAGS;
	if ((flags & XPON_GEM_MAP_F_TAG_FLAG) && rule->tag_flag > 1)
		return -EINVAL;
	if ((flags & XPON_GEM_MAP_F_VID) && rule->vid > 4095)
		return -EINVAL;
	if ((flags & XPON_GEM_MAP_F_DSCP) && rule->dscp > 63)
		return -EINVAL;
	if ((flags & XPON_GEM_MAP_F_PCP) && rule->pcp > 7)
		return -EINVAL;

	return 0;
}

int xpon_gem_map_add(struct xpon_device *xpon,
		     const struct xpon_gem_map_rule *rule)
{
	struct xpon_gem_map_node *cur, *tmp, *node;
	struct xpon_queue_map_node *qnode;
	struct xpon_gem_map_rule norm;
	struct list_head *insert_before;
	int ret;

	if (!xpon)
		return -EINVAL;
	ret = xpon_gem_map_validate(rule);
	if (ret)
		return ret;

	norm = *rule;
	xpon_gem_map_normalize(&norm);

	xpon_datapath_ensure_init(xpon);

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;
	node->rule = norm;
	INIT_LIST_HEAD(&node->list);

	mutex_lock(&xpon->prov_lock);

	/* Multicast GEM ports do not accept upstream flow mappings. */
	qnode = xa_load(&xpon->queue_maps, norm.gem_port_id);
	if (qnode && qnode->rule.gem_type == XPON_UAPI_GEM_MULTICAST) {
		mutex_unlock(&xpon->prov_lock);
		kfree(node);
		return 0;
	}

	/* Check for exact duplicates before removing less-specific rules. */
	list_for_each_entry(cur, &xpon->gem_maps, list) {
		if (cur->rule.specificity == norm.specificity &&
		    xpon_gem_map_equal(&cur->rule, &norm)) {
			mutex_unlock(&xpon->prov_lock);
			kfree(node);
			return -EEXIST;
		}
	}

	spin_lock_bh(&xpon->dp_lock);
	/*
	 * Insert the more-specific rule before removing subsumed rules so
	 * concurrent RCU readers never observe a transient miss gap.
	 */
	insert_before = &xpon->gem_maps;
	list_for_each_entry(cur, &xpon->gem_maps, list) {
		if (cur->rule.specificity < norm.specificity) {
			insert_before = &cur->list;
			break;
		}
	}
	list_add_tail_rcu(&node->list, insert_before);

	list_for_each_entry_safe(cur, tmp, &xpon->gem_maps, list) {
		if (cur != node &&
		    xpon_gem_map_is_less_specific(&cur->rule, &norm)) {
			list_del_rcu(&cur->list);
			kfree_rcu(cur, rcu);
		}
	}
	spin_unlock_bh(&xpon->dp_lock);

	mutex_unlock(&xpon->prov_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_gem_map_add);

int xpon_gem_map_del(struct xpon_device *xpon,
		     const struct xpon_gem_map_rule *rule)
{
	struct xpon_gem_map_node *cur, *victim = NULL;
	struct xpon_gem_map_rule norm;

	if (!xpon || !rule)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	norm = *rule;
	xpon_gem_map_normalize(&norm);

	mutex_lock(&xpon->prov_lock);
	spin_lock_bh(&xpon->dp_lock);
	list_for_each_entry(cur, &xpon->gem_maps, list) {
		if (xpon_gem_map_equal(&cur->rule, &norm)) {
			list_del_rcu(&cur->list);
			victim = cur;
			break;
		}
	}
	spin_unlock_bh(&xpon->dp_lock);
	mutex_unlock(&xpon->prov_lock);

	if (!victim)
		return -ENOENT;
	kfree_rcu(victim, rcu);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_gem_map_del);

int xpon_gem_map_lookup(struct xpon_device *xpon,
			const struct xpon_pkt_key *key,
			const struct xpon_pkt_ctx *ctx, u16 *gem_port_id)
{
	struct xpon_gem_map_node *node;
	bool found = false;

	if (!xpon || !key || !gem_port_id)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	rcu_read_lock();
	list_for_each_entry_rcu(node, &xpon->gem_maps, list) {
		const struct xpon_gem_map_rule *r = &node->rule;
		u16 flags = r->match_flags;

		if ((flags & XPON_GEM_MAP_F_TAG_FLAG) &&
		    (!!r->tag_flag != (key->tag_count > 0)))
			continue;
		if ((flags & XPON_GEM_MAP_F_UNI_ID) &&
		    r->uni_id != XPON_UNI_ANY &&
		    (!ctx || ctx->uni_id != r->uni_id))
			continue;
		if ((flags & XPON_GEM_MAP_F_ANI_ID) &&
		    r->ani_id != XPON_ANI_ANY &&
		    (!ctx || ctx->ani_id != r->ani_id))
			continue;
		if ((flags & XPON_GEM_MAP_F_VID) &&
		    (key->tag_count == 0 || key->tags[0].vid != r->vid))
			continue;
		if ((flags & XPON_GEM_MAP_F_PCP) &&
		    (key->tag_count == 0 || key->tags[0].pcp != r->pcp))
			continue;
		if ((flags & XPON_GEM_MAP_F_DSCP) &&
		    (!key->l3_valid || key->dscp != r->dscp))
			continue;
		if ((flags & XPON_GEM_MAP_F_GEM_PORT) &&
		    (!ctx || ctx->wire_id != r->gem_port_id))
			continue;

		*gem_port_id = r->gem_port_id;
		found = true;
		break;
	}
	rcu_read_unlock();

	return found ? 0 : -ENOENT;
}
EXPORT_SYMBOL_GPL(xpon_gem_map_lookup);

static void xpon_gem_map_clear_locked(struct xpon_device *xpon)
{
	struct xpon_gem_map_node *cur, *tmp;

	spin_lock_bh(&xpon->dp_lock);
	list_for_each_entry_safe(cur, tmp, &xpon->gem_maps, list) {
		list_del_rcu(&cur->list);
		kfree_rcu(cur, rcu);
	}
	spin_unlock_bh(&xpon->dp_lock);
}

void xpon_gem_map_clear(struct xpon_device *xpon)
{
	if (!xpon || !smp_load_acquire(&xpon->dp_inited))
		return;

	mutex_lock(&xpon->prov_lock);
	xpon_gem_map_clear_locked(xpon);
	mutex_unlock(&xpon->prov_lock);
}
EXPORT_SYMBOL_GPL(xpon_gem_map_clear);

/* ==========================================================================
 * 3. GPON/XGS GEM -> PQ / T-CONT / queue mapping
 * ========================================================================== */

int xpon_queue_map_set(struct xpon_device *xpon,
		       const struct xpon_queue_map_rule *rule)
{
	struct xpon_queue_map_node *old, *node;
	int ret;

	if (!xpon || !rule || rule->gem_port_id == XPON_WIRE_ID_ANY)
		return -EINVAL;
	if (rule->pq_mode != XPON_PQ_MODE_DIRECT &&
	    rule->pq_mode != XPON_PQ_MODE_PCP)
		return -EINVAL;
	if (rule->queue > 7 &&
	    !(rule->pq_mode == XPON_PQ_MODE_PCP && rule->queue == XPON_QUEUE_ANY))
		return -EINVAL;
	if (rule->shaping_enable && rule->shaping_channel > 31)
		return -EINVAL;

	xpon_datapath_ensure_init(xpon);

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;
	node->rule = *rule;

	mutex_lock(&xpon->prov_lock);
	old = xa_load(&xpon->queue_maps, rule->gem_port_id);
	ret = xa_err(xa_store(&xpon->queue_maps, rule->gem_port_id, node,
			      GFP_KERNEL));
	if (ret) {
		kfree(node);
		mutex_unlock(&xpon->prov_lock);
		return ret;
	}
	if (old)
		kfree_rcu(old, rcu);
	mutex_unlock(&xpon->prov_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_queue_map_set);

int xpon_queue_map_get(struct xpon_device *xpon, u16 gem_port_id,
		       struct xpon_queue_map_rule *out)
{
	struct xpon_queue_map_node *node;

	if (!xpon || !out || gem_port_id == XPON_WIRE_ID_ANY)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	rcu_read_lock();
	node = xa_load(&xpon->queue_maps, gem_port_id);
	if (node)
		*out = node->rule;
	rcu_read_unlock();

	return node ? 0 : -ENOENT;
}
EXPORT_SYMBOL_GPL(xpon_queue_map_get);

int xpon_queue_map_del(struct xpon_device *xpon, u16 gem_port_id)
{
	struct xpon_queue_map_node *old;

	if (!xpon || gem_port_id == XPON_WIRE_ID_ANY)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	mutex_lock(&xpon->prov_lock);
	old = xa_erase(&xpon->queue_maps, gem_port_id);
	mutex_unlock(&xpon->prov_lock);

	if (!old)
		return -ENOENT;
	kfree_rcu(old, rcu);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_queue_map_del);

static void xpon_queue_map_clear_locked(struct xpon_device *xpon)
{
	struct xpon_queue_map_node *node;
	unsigned long idx;

	xa_for_each(&xpon->queue_maps, idx, node) {
		xa_erase(&xpon->queue_maps, idx);
		kfree_rcu(node, rcu);
	}
}

void xpon_queue_map_clear(struct xpon_device *xpon)
{
	if (!xpon || !smp_load_acquire(&xpon->dp_inited))
		return;

	mutex_lock(&xpon->prov_lock);
	xpon_queue_map_clear_locked(xpon);
	mutex_unlock(&xpon->prov_lock);
}
EXPORT_SYMBOL_GPL(xpon_queue_map_clear);

/* ==========================================================================
 * 4. GPON/XGS downstream GEM mapping
 * ========================================================================== */

int xpon_ds_map_set(struct xpon_device *xpon,
		    const struct xpon_ds_map_rule *rule)
{
	struct xpon_ds_map_node *old, *node;
	u8 i;
	int ret;

	if (!xpon || !rule || rule->gem_port_id == XPON_WIRE_ID_ANY)
		return -EINVAL;
	if (rule->uni_count > XPON_DP_MAX_UNIS)
		return -EINVAL;
	if (rule->queue > 7 && rule->queue != XPON_QUEUE_ANY)
		return -EINVAL;

	xpon_datapath_ensure_init(xpon);

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;
	node->rule = *rule;

	/* Keep uni_mask consistent when an explicit UNI list is supplied. */
	for (i = 0; i < node->rule.uni_count; i++) {
		u16 uid = node->rule.uni_ids[i];

		if (uid >= 1 && uid <= 32)
			node->rule.uni_mask |= BIT(uid - 1);
	}

	mutex_lock(&xpon->prov_lock);
	old = xa_load(&xpon->ds_maps, rule->gem_port_id);
	ret = xa_err(xa_store(&xpon->ds_maps, rule->gem_port_id, node,
			      GFP_KERNEL));
	if (ret) {
		kfree(node);
		mutex_unlock(&xpon->prov_lock);
		return ret;
	}
	if (old)
		kfree_rcu(old, rcu);
	mutex_unlock(&xpon->prov_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_ds_map_set);

int xpon_ds_map_lookup(struct xpon_device *xpon, u16 gem_port_id,
		       struct xpon_ds_map_rule *out)
{
	struct xpon_ds_map_node *node;

	if (!xpon || !out || gem_port_id == XPON_WIRE_ID_ANY)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	rcu_read_lock();
	node = xa_load(&xpon->ds_maps, gem_port_id);
	if (node)
		*out = node->rule;
	rcu_read_unlock();

	return node ? 0 : -ENOENT;
}
EXPORT_SYMBOL_GPL(xpon_ds_map_lookup);

int xpon_ds_map_get(struct xpon_device *xpon, u16 gem_port_id,
		    struct xpon_ds_map_rule *out)
{
	return xpon_ds_map_lookup(xpon, gem_port_id, out);
}
EXPORT_SYMBOL_GPL(xpon_ds_map_get);

int xpon_ds_map_del(struct xpon_device *xpon, u16 gem_port_id)
{
	struct xpon_ds_map_node *old;

	if (!xpon || gem_port_id == XPON_WIRE_ID_ANY)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	mutex_lock(&xpon->prov_lock);
	old = xa_erase(&xpon->ds_maps, gem_port_id);
	mutex_unlock(&xpon->prov_lock);

	if (!old)
		return -ENOENT;
	kfree_rcu(old, rcu);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_ds_map_del);

static void xpon_ds_map_clear_locked(struct xpon_device *xpon)
{
	struct xpon_ds_map_node *node;
	unsigned long idx;

	xa_for_each(&xpon->ds_maps, idx, node) {
		xa_erase(&xpon->ds_maps, idx);
		kfree_rcu(node, rcu);
	}
}

void xpon_ds_map_clear(struct xpon_device *xpon)
{
	if (!xpon || !smp_load_acquire(&xpon->dp_inited))
		return;

	mutex_lock(&xpon->prov_lock);
	xpon_ds_map_clear_locked(xpon);
	mutex_unlock(&xpon->prov_lock);
}
EXPORT_SYMBOL_GPL(xpon_ds_map_clear);

/* ==========================================================================
 * 5. Meters and GPON/XGS upstream VLAN policer rules
 * ========================================================================== */

static void xpon_us_policer_sync_meter_locked(struct xpon_device *xpon,
					      u16 meter_id, u8 hw_chan)
{
	struct xpon_us_policer_node *cur, *tmp, *repl;

	list_for_each_entry_safe(cur, tmp, &xpon->us_policers, list) {
		if (cur->policer.meter_id != meter_id ||
		    cur->policer.hw_chan == hw_chan)
			continue;

		repl = kzalloc(sizeof(*repl), GFP_KERNEL);
		if (!repl)
			break;
		repl->policer = cur->policer;
		repl->policer.hw_chan = hw_chan;
		INIT_LIST_HEAD(&repl->list);

		spin_lock_bh(&xpon->dp_lock);
		list_replace_rcu(&cur->list, &repl->list);
		spin_unlock_bh(&xpon->dp_lock);
		kfree_rcu(cur, rcu);
	}
}

int xpon_meter_set(struct xpon_device *xpon,
		   const struct xpon_meter_cfg *meter)
{
	struct xpon_meter_node *old, *node;
	int ret;

	if (!xpon || !meter || meter->meter_id == XPON_METER_ID_NONE)
		return -EINVAL;
	if (meter->vid != XPON_VID_ANY && meter->vid > 4095)
		return -EINVAL;

	xpon_datapath_ensure_init(xpon);

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;
	node->cfg = *meter;
	node->cfg.offloaded = false;

	mutex_lock(&xpon->prov_lock);
	old = xa_load(&xpon->meters, meter->meter_id);

	ret = xpon_dp_hw_program_meter(xpon, &node->cfg, true);
	if (ret && ret != -EOPNOTSUPP) {
		mutex_unlock(&xpon->prov_lock);
		kfree(node);
		return ret;
	}
	if (ret == 0)
		node->cfg.offloaded = true;
	else if (old && old->cfg.offloaded)
		xpon_dp_hw_program_meter(xpon, &old->cfg, false);

	ret = xa_err(xa_store(&xpon->meters, meter->meter_id, node,
			      GFP_KERNEL));
	if (ret) {
		if (node->cfg.offloaded)
			xpon_dp_hw_program_meter(xpon, &node->cfg, false);
		mutex_unlock(&xpon->prov_lock);
		kfree(node);
		return ret;
	}

	xpon_us_policer_sync_meter_locked(xpon, node->cfg.meter_id,
					  node->cfg.offloaded ?
					  node->cfg.hw_chan : 0);
	if (old)
		kfree_rcu(old, rcu);
	mutex_unlock(&xpon->prov_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_meter_set);

int xpon_meter_get(struct xpon_device *xpon, u16 meter_id,
		   struct xpon_meter_cfg *out)
{
	struct xpon_meter_node *node;

	if (!xpon || !out || meter_id == XPON_METER_ID_NONE)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	rcu_read_lock();
	node = xa_load(&xpon->meters, meter_id);
	if (node)
		*out = node->cfg;
	rcu_read_unlock();

	return node ? 0 : -ENOENT;
}
EXPORT_SYMBOL_GPL(xpon_meter_get);

int xpon_meter_del(struct xpon_device *xpon, u16 meter_id)
{
	struct xpon_meter_node *old;

	if (!xpon || meter_id == XPON_METER_ID_NONE)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	mutex_lock(&xpon->prov_lock);
	old = xa_erase(&xpon->meters, meter_id);
	if (!old) {
		mutex_unlock(&xpon->prov_lock);
		return -ENOENT;
	}
	if (old->cfg.offloaded)
		xpon_dp_hw_program_meter(xpon, &old->cfg, false);
	xpon_us_policer_sync_meter_locked(xpon, meter_id, 0);
	mutex_unlock(&xpon->prov_lock);

	kfree_rcu(old, rcu);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_meter_del);

static void xpon_meters_clear_locked(struct xpon_device *xpon)
{
	struct xpon_meter_node *node;
	unsigned long idx;

	xa_for_each(&xpon->meters, idx, node) {
		xa_erase(&xpon->meters, idx);
		if (node->cfg.offloaded)
			xpon_dp_hw_program_meter(xpon, &node->cfg, false);
		kfree_rcu(node, rcu);
	}
}

int xpon_us_policer_set(struct xpon_device *xpon,
			const struct xpon_us_vlan_policer *policer)
{
	struct xpon_us_policer_node *cur, *old = NULL, *node;
	struct xpon_meter_node *mnode;

	if (!xpon || !policer || policer->vid > 4095)
		return -EINVAL;

	xpon_datapath_ensure_init(xpon);

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;
	node->policer = *policer;
	INIT_LIST_HEAD(&node->list);

	mutex_lock(&xpon->prov_lock);
	if (policer->meter_id != XPON_METER_ID_NONE) {
		mnode = xa_load(&xpon->meters, policer->meter_id);
		if (mnode && mnode->cfg.offloaded)
			node->policer.hw_chan = mnode->cfg.hw_chan;
	}

	spin_lock_bh(&xpon->dp_lock);
	list_for_each_entry(cur, &xpon->us_policers, list) {
		if (cur->policer.uni_id == policer->uni_id &&
		    cur->policer.entry_id == policer->entry_id) {
			old = cur;
			break;
		}
	}
	if (old)
		list_replace_rcu(&old->list, &node->list);
	else
		list_add_tail_rcu(&node->list, &xpon->us_policers);
	spin_unlock_bh(&xpon->dp_lock);
	mutex_unlock(&xpon->prov_lock);

	if (old)
		kfree_rcu(old, rcu);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_us_policer_set);

int xpon_us_policer_del(struct xpon_device *xpon, u16 uni_id, u16 entry_id)
{
	struct xpon_us_policer_node *cur, *victim = NULL;

	if (!xpon)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	mutex_lock(&xpon->prov_lock);
	spin_lock_bh(&xpon->dp_lock);
	list_for_each_entry(cur, &xpon->us_policers, list) {
		if (cur->policer.uni_id == uni_id &&
		    cur->policer.entry_id == entry_id) {
			list_del_rcu(&cur->list);
			victim = cur;
			break;
		}
	}
	spin_unlock_bh(&xpon->dp_lock);
	mutex_unlock(&xpon->prov_lock);

	if (!victim)
		return -ENOENT;
	kfree_rcu(victim, rcu);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_us_policer_del);

int xpon_us_policer_lookup(struct xpon_device *xpon, u16 uni_id, u16 vid,
			   struct xpon_us_vlan_policer *out)
{
	struct xpon_us_policer_node *node;
	struct xpon_us_vlan_policer best = {};
	bool found = false;

	if (!xpon || !out)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	rcu_read_lock();
	list_for_each_entry_rcu(node, &xpon->us_policers, list) {
		if (node->policer.vid != vid)
			continue;
		if (node->policer.uni_id == uni_id) {
			best = node->policer;
			found = true;
			break;
		}
		if (node->policer.uni_id == XPON_UNI_ANY && !found) {
			best = node->policer;
			found = true;
		}
	}
	rcu_read_unlock();

	if (!found)
		return -ENOENT;
	*out = best;
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_us_policer_lookup);

static void xpon_us_policer_clear_locked(struct xpon_device *xpon)
{
	struct xpon_us_policer_node *cur, *tmp;

	spin_lock_bh(&xpon->dp_lock);
	list_for_each_entry_safe(cur, tmp, &xpon->us_policers, list) {
		list_del_rcu(&cur->list);
		kfree_rcu(cur, rcu);
	}
	spin_unlock_bh(&xpon->dp_lock);
}

void xpon_us_policer_clear(struct xpon_device *xpon)
{
	if (!xpon || !smp_load_acquire(&xpon->dp_inited))
		return;

	mutex_lock(&xpon->prov_lock);
	xpon_us_policer_clear_locked(xpon);
	mutex_unlock(&xpon->prov_lock);
}
EXPORT_SYMBOL_GPL(xpon_us_policer_clear);

/* ==========================================================================
 * 6. EPON/XEPON classifier, UNI <-> LLID map, and LLID queue weights
 * ========================================================================== */

static bool xpon_epon_cls_id_exists_locked(struct xpon_device *xpon, u32 id)
{
	struct xpon_epon_cls_node *cur;

	list_for_each_entry(cur, &xpon->epon_cls, list) {
		if (cur->rule.id == id)
			return true;
	}
	return false;
}

int xpon_epon_cls_add(struct xpon_device *xpon,
		      const struct xpon_epon_cls_rule *rule, u32 *out_id)
{
	struct xpon_epon_cls_node *cur, *old = NULL, *node;
	struct list_head *insert_before;
	u32 id, spec;

	if (!xpon || !rule)
		return -EINVAL;
	if (rule->match_count > XPON_MAX_CLS_MATCHES)
		return -EINVAL;
	if (rule->queue > 7 && rule->queue != XPON_QUEUE_ANY)
		return -EINVAL;
	if (rule->pcp > 7 && rule->pcp != XPON_PCP_PRESERVE)
		return -EINVAL;

	xpon_datapath_ensure_init(xpon);

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;
	node->rule = *rule;
	INIT_LIST_HEAD(&node->list);
	spec = xpon_match_specificity(node->rule.matches,
				      node->rule.match_count);

	mutex_lock(&xpon->prov_lock);
	id = rule->id;
	if (!id) {
		do {
			id = ++xpon->next_epon_cls_id;
			if (!id)
				id = ++xpon->next_epon_cls_id;
		} while (xpon_epon_cls_id_exists_locked(xpon, id));
	}
	node->rule.id = id;

	spin_lock_bh(&xpon->dp_lock);
	if (rule->id) {
		list_for_each_entry(cur, &xpon->epon_cls, list) {
			if (cur->rule.id == id) {
				list_del_rcu(&cur->list);
				old = cur;
				break;
			}
		}
	}

	/*
	 * Order by ascending precedence (0 = highest), breaking ties by
	 * descending match specificity so more specific predicates win.
	 */
	insert_before = &xpon->epon_cls;
	list_for_each_entry(cur, &xpon->epon_cls, list) {
		if (cur->rule.precedence > node->rule.precedence) {
			insert_before = &cur->list;
			break;
		}
		if (cur->rule.precedence == node->rule.precedence &&
		    xpon_match_specificity(cur->rule.matches,
					   cur->rule.match_count) < spec) {
			insert_before = &cur->list;
			break;
		}
	}
	list_add_tail_rcu(&node->list, insert_before);
	spin_unlock_bh(&xpon->dp_lock);
	mutex_unlock(&xpon->prov_lock);

	if (old)
		kfree_rcu(old, rcu);
	if (out_id)
		*out_id = id;
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_epon_cls_add);

int xpon_epon_cls_del(struct xpon_device *xpon, u32 id)
{
	struct xpon_epon_cls_node *cur, *victim = NULL;

	if (!xpon || !id)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	mutex_lock(&xpon->prov_lock);
	spin_lock_bh(&xpon->dp_lock);
	list_for_each_entry(cur, &xpon->epon_cls, list) {
		if (cur->rule.id == id) {
			list_del_rcu(&cur->list);
			victim = cur;
			break;
		}
	}
	spin_unlock_bh(&xpon->dp_lock);
	mutex_unlock(&xpon->prov_lock);

	if (!victim)
		return -ENOENT;
	kfree_rcu(victim, rcu);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_epon_cls_del);

static void xpon_epon_cls_clear_locked(struct xpon_device *xpon, u16 uni_id)
{
	struct xpon_epon_cls_node *cur, *tmp;

	spin_lock_bh(&xpon->dp_lock);
	list_for_each_entry_safe(cur, tmp, &xpon->epon_cls, list) {
		if (uni_id != XPON_UNI_ANY && cur->rule.uni_id != uni_id)
			continue;
		list_del_rcu(&cur->list);
		kfree_rcu(cur, rcu);
	}
	if (uni_id == XPON_UNI_ANY)
		xpon->next_epon_cls_id = 0;
	spin_unlock_bh(&xpon->dp_lock);
}

/* Clears rules for @uni_id, or all classification rules when XPON_UNI_ANY. */
int xpon_epon_cls_clear_uni(struct xpon_device *xpon, u16 uni_id)
{
	if (!xpon)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return 0;

	mutex_lock(&xpon->prov_lock);
	xpon_epon_cls_clear_locked(xpon, uni_id);
	mutex_unlock(&xpon->prov_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_epon_cls_clear_uni);

int xpon_epon_cls_lookup(struct xpon_device *xpon,
			 const struct xpon_pkt_key *key,
			 const struct xpon_pkt_ctx *ctx,
			 struct xpon_epon_cls_rule *out)
{
	struct xpon_epon_cls_node *node;
	bool found = false;

	if (!xpon || !key || !out)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	rcu_read_lock();
	list_for_each_entry_rcu(node, &xpon->epon_cls, list) {
		if (node->rule.uni_id != XPON_UNI_ANY &&
		    (!ctx || ctx->uni_id != node->rule.uni_id))
			continue;
		if (xpon_match_eval(node->rule.matches, node->rule.match_count,
				    key, ctx)) {
			*out = node->rule;
			found = true;
			break;
		}
	}
	rcu_read_unlock();

	return found ? 0 : -ENOENT;
}
EXPORT_SYMBOL_GPL(xpon_epon_cls_lookup);

int xpon_port_llid_map_set(struct xpon_device *xpon,
			   const struct xpon_port_llid_map *map)
{
	struct xpon_port_llid_map_node *old, *node;
	int ret;

	if (!xpon || !map || map->uni_id > XPON_DP_MAX_UNIS)
		return -EINVAL;

	xpon_datapath_ensure_init(xpon);

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;
	node->map = *map;

	mutex_lock(&xpon->prov_lock);
	old = xa_load(&xpon->port_llid_maps, map->uni_id);
	ret = xa_err(xa_store(&xpon->port_llid_maps, map->uni_id, node,
			      GFP_KERNEL));
	if (ret) {
		kfree(node);
		mutex_unlock(&xpon->prov_lock);
		return ret;
	}
	if (old)
		kfree_rcu(old, rcu);
	mutex_unlock(&xpon->prov_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_port_llid_map_set);

int xpon_port_llid_map_get(struct xpon_device *xpon, u16 uni_id,
			   struct xpon_port_llid_map *out)
{
	struct xpon_port_llid_map_node *node;

	if (!xpon || !out || uni_id > XPON_DP_MAX_UNIS)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	rcu_read_lock();
	node = xa_load(&xpon->port_llid_maps, uni_id);
	if (node)
		*out = node->map;
	rcu_read_unlock();

	return node ? 0 : -ENOENT;
}
EXPORT_SYMBOL_GPL(xpon_port_llid_map_get);

int xpon_port_llid_map_del(struct xpon_device *xpon, u16 uni_id)
{
	struct xpon_port_llid_map_node *old;

	if (!xpon || uni_id > XPON_DP_MAX_UNIS)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	mutex_lock(&xpon->prov_lock);
	old = xa_erase(&xpon->port_llid_maps, uni_id);
	mutex_unlock(&xpon->prov_lock);

	if (!old)
		return -ENOENT;
	kfree_rcu(old, rcu);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_port_llid_map_del);

static void xpon_port_llid_map_clear_locked(struct xpon_device *xpon)
{
	struct xpon_port_llid_map_node *node;
	unsigned long idx;

	xa_for_each(&xpon->port_llid_maps, idx, node) {
		xa_erase(&xpon->port_llid_maps, idx);
		kfree_rcu(node, rcu);
	}
}

static bool xpon_queue_is_sp(u8 weight)
{
	return weight == 0 || weight > 100;
}

static void xpon_sort_sp_queues(struct xpon_llid_queue_weight *q, u8 num)
{
	u8 i, j, max_idx;

	if (num < 2)
		return;

	for (i = 0; i < num - 1; i++) {
		if (!xpon_queue_is_sp(q[i].weight))
			continue;

		max_idx = i;
		for (j = i + 1; j < num; j++) {
			if (xpon_queue_is_sp(q[j].weight) &&
			    q[j].pri_queue > q[max_idx].pri_queue)
				max_idx = j;
		}
		if (max_idx != i)
			swap(q[i], q[max_idx]);
	}
}

int xpon_llid_queue_set(struct xpon_device *xpon,
			const struct xpon_llid_queue_cfg *cfg)
{
	struct xpon_llid_queue_node *old, *node;
	struct xpon_tcont_qos qos = {};
	u8 i, sp_idx, wrr_idx, sp_count = 0;
	int ret;

	if (!xpon || !cfg)
		return -EINVAL;
	if (!cfg->link_id || cfg->link_id > XPON_MAX_LLIDS_SW)
		return -EINVAL;
	if (cfg->num_queues > XPON_MAX_LLID_QUEUES)
		return -EINVAL;

	xpon_datapath_ensure_init(xpon);

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;
	node->cfg = *cfg;

	xpon_sort_sp_queues(node->cfg.queues, node->cfg.num_queues);

	if (node->cfg.num_queues > 0) {
		sp_idx = node->cfg.num_queues - 1;
		wrr_idx = 0;
		for (i = 0; i < node->cfg.num_queues; i++) {
			struct xpon_llid_queue_weight *w = &node->cfg.queues[i];

			if (xpon_queue_is_sp(w->weight)) {
				w->hw_queue = sp_idx--;
				qos.weights[w->hw_queue] = 0;
				sp_count++;
			} else {
				w->hw_queue = wrr_idx++;
				qos.weights[w->hw_queue] = w->weight;
			}
		}

		if (sp_count == node->cfg.num_queues) {
			node->cfg.sched_mode = XPON_QOS_SCHED_SP;
			node->cfg.sp_queues = sp_count;
		} else if (sp_count == 0) {
			node->cfg.sched_mode = XPON_QOS_SCHED_WRR;
			node->cfg.sp_queues = 0;
		} else {
			node->cfg.sched_mode = XPON_QOS_SCHED_SP_WRR;
			node->cfg.sp_queues = sp_count;
		}
	}

	qos.mode = node->cfg.sched_mode;
	qos.sp_queues = node->cfg.sp_queues;

	mutex_lock(&xpon->prov_lock);
	if (xpon->llids[cfg->link_id - 1].link_id == cfg->link_id) {
		qos.hw_slot = xpon->llids[cfg->link_id - 1].hw_channel;
		qos.alloc_id = xpon->llids[cfg->link_id - 1].llid;
	} else {
		qos.hw_slot = cfg->link_id - 1;
	}

	ret = xpon_set_tcont_qos(xpon, &qos);
	if (ret && ret != -EOPNOTSUPP) {
		mutex_unlock(&xpon->prov_lock);
		kfree(node);
		return ret;
	}

	old = xa_load(&xpon->llid_queues, cfg->link_id);
	ret = xa_err(xa_store(&xpon->llid_queues, cfg->link_id, node,
			      GFP_KERNEL));
	if (ret) {
		mutex_unlock(&xpon->prov_lock);
		kfree(node);
		return ret;
	}
	if (old)
		kfree_rcu(old, rcu);
	mutex_unlock(&xpon->prov_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_llid_queue_set);

int xpon_llid_queue_get(struct xpon_device *xpon, u16 link_id,
			struct xpon_llid_queue_cfg *out)
{
	struct xpon_llid_queue_node *node;

	if (!xpon || !out || !link_id || link_id > XPON_MAX_LLIDS_SW)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	if (!smp_load_acquire(&xpon->dp_inited))
		return -ENOENT;

	rcu_read_lock();
	node = xa_load(&xpon->llid_queues, link_id);
	if (node)
		*out = node->cfg;
	rcu_read_unlock();

	return node ? 0 : -ENOENT;
}
EXPORT_SYMBOL_GPL(xpon_llid_queue_get);

static void xpon_llid_queue_clear_all_locked(struct xpon_device *xpon)
{
	struct xpon_llid_queue_node *node;
	unsigned long idx;

	xa_for_each(&xpon->llid_queues, idx, node) {
		xa_erase(&xpon->llid_queues, idx);
		kfree_rcu(node, rcu);
	}
}

/* Clears queue config for @link_id, or all LLIDs when @link_id is 0. */
int xpon_llid_queue_clear(struct xpon_device *xpon, u16 link_id)
{
	struct xpon_llid_queue_node *old;

	if (!xpon || link_id > XPON_MAX_LLIDS_SW)
		return -EINVAL;
	if (!smp_load_acquire(&xpon->dp_inited))
		return link_id ? -ENOENT : 0;

	mutex_lock(&xpon->prov_lock);
	if (!link_id) {
		xpon_llid_queue_clear_all_locked(xpon);
		mutex_unlock(&xpon->prov_lock);
		return 0;
	}
	old = xa_erase(&xpon->llid_queues, link_id);
	mutex_unlock(&xpon->prov_lock);

	if (!old)
		return -ENOENT;
	kfree_rcu(old, rcu);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_llid_queue_clear);

/* ==========================================================================
 * 7. Lifecycle hooks (init, cleanup, reset)
 * ========================================================================== */

void xpon_mapping_init_locked(struct xpon_device *xpon)
{
	xpon->next_epon_cls_id = 0;
}

static void xpon_mapping_cleanup_locked(struct xpon_device *xpon)
{
	xpon_ani_map_clear_locked(xpon);
	xpon_gem_map_clear_locked(xpon);
	xpon_queue_map_clear_locked(xpon);
	xpon_ds_map_clear_locked(xpon);
	xpon_us_policer_clear_locked(xpon);
	xpon_meters_clear_locked(xpon);
	xpon_epon_cls_clear_locked(xpon, XPON_UNI_ANY);
	xpon_port_llid_map_clear_locked(xpon);
	xpon_llid_queue_clear_all_locked(xpon);
}

/*
 * Internal teardown called by xpon_rules_cleanup() after dp_inited has been
 * cleared and an RCU grace period has elapsed, so do not gate on dp_inited.
 */
void xpon_mapping_cleanup(struct xpon_device *xpon)
{
	if (!xpon)
		return;

	mutex_lock(&xpon->prov_lock);
	xpon_mapping_cleanup_locked(xpon);
	mutex_unlock(&xpon->prov_lock);
}

void xpon_mapping_reset(struct xpon_device *xpon)
{
	if (!xpon || !smp_load_acquire(&xpon->dp_inited))
		return;

	mutex_lock(&xpon->prov_lock);
	if (xpon->dp_inited)
		xpon_mapping_cleanup_locked(xpon);
	mutex_unlock(&xpon->prov_lock);
}
EXPORT_SYMBOL_GPL(xpon_mapping_reset);
