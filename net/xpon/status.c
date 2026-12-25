// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hardware and software status reporting & resource tables (T-CONT, GEM,
 * encryption, superframe, EqD, ONU-ID, LLID) for net/xpon.
 */

#include <linux/slab.h>
#include <net/xpon/diag.h>

#include "internal.h"

int xpon_status_get_hw(struct xpon_device *xpon, struct xpon_hw_status *hw,
		       struct xpon_phy_status *phy_st,
		       struct xpon_phy_stats *phy_pm)
{
	struct xpon_ploam_status ploam_st;
	struct xpon_phy *phy;

	if (hw) {
		memset(hw, 0, sizeof(*hw));
		if (xpon->ops->get_hw_status)
			xpon->ops->get_hw_status(xpon, hw);

		/* Fill software-known ONU-ID / EqD if MAC did not populate them */
		xpon_ploam_get_status(xpon, &ploam_st);
		if (!(hw->valid & XPON_HW_F_ONU_ID) && ploam_st.onu_id != 0xffff) {
			hw->onu_id = ploam_st.onu_id;
			hw->valid |= XPON_HW_F_ONU_ID;
		}
		if (!(hw->valid & XPON_HW_F_EQD) && ploam_st.eqd) {
			hw->eqd = ploam_st.eqd;
			hw->valid |= XPON_HW_F_EQD;
		}
	}

	phy = READ_ONCE(xpon->phy);
	if (phy_st) {
		memset(phy_st, 0, sizeof(*phy_st));
		if (phy)
			xpon_phy_get_status(phy, phy_st);
	}

	if (phy_pm) {
		memset(phy_pm, 0, sizeof(*phy_pm));
		if (phy)
			xpon_phy_get_stats(phy, phy_pm,
					   XPON_PHY_STAT_F_BIP |
					   XPON_PHY_STAT_F_FEC_RX |
					   XPON_PHY_STAT_F_RX_FRAMES |
					   XPON_PHY_STAT_F_TX_FRAMES);
	}

	return 0;
}

int xpon_status_get_crypto(struct xpon_device *xpon,
			   struct xpon_crypto_status *st)
{
	struct xpon_ploam_status ploam_st;

	memset(st, 0, sizeof(*st));

	mutex_lock(&xpon->prov_lock);
	*st = xpon->crypto;
	mutex_unlock(&xpon->prov_lock);

	xpon_ploam_get_status(xpon, &ploam_st);
	if (ploam_st.key_exchanges && !st->key_exchanges)
		st->key_exchanges = ploam_st.key_exchanges;
	if (ploam_st.key_switch_superframe && !st->key_switch_superframe)
		st->key_switch_superframe = ploam_st.key_switch_superframe;
	if (ploam_st.key_exchanges)
		st->active_key_index = ploam_st.active_key_index;

	/* Allow the MAC driver to overlay live hardware encryption state. */
	if (xpon->ops->get_crypto_status)
		xpon->ops->get_crypto_status(xpon, st);

	return 0;
}

static int xpon_alloc_tcont_slot_locked(struct xpon_device *xpon, u16 alloc_id)
{
	struct xpon_tcont_info *t;
	unsigned long idx;
	u16 max_slots = xpon->limits.max_tconts ?: XPON_MAX_TCONTS_SW;
	u16 slot;

	t = xa_load(&xpon->tconts, alloc_id);
	if (t)
		return t->hw_slot;

	/* Reserve hardware T-CONT slot 0 for the OMCC default Alloc-ID (ONU-ID). */
	for (slot = 1; slot < max_slots; slot++) {
		bool used = false;

		xa_for_each(&xpon->tconts, idx, t) {
			if (t->hw_slot == slot) {
				used = true;
				break;
			}
		}
		if (!used)
			return slot;
	}
	return -ENOSPC;
}

int xpon_tcont_set(struct xpon_device *xpon, u16 alloc_id, u16 me_id,
		   u8 policy, bool valid)
{
	struct xpon_tcont_info *t;
	int slot, ret = 0;

	if (!xpon)
		return -EINVAL;

	mutex_lock(&xpon->prov_lock);
	t = xa_load(&xpon->tconts, alloc_id);
	if (!valid) {
		u16 old_me_id;

		if (!t) {
			mutex_unlock(&xpon->prov_lock);
			return 0;
		}
		old_me_id = t->me_id;
		if (xpon->ops->set_tcont)
			ret = xpon->ops->set_tcont(xpon, t->hw_slot, alloc_id, false);
		xa_erase(&xpon->tconts, alloc_id);
		kfree(t);
		mutex_unlock(&xpon->prov_lock);
		xpon_diag_tcont(xpon, alloc_id, old_me_id, false);
		xpon_queue_event(xpon, XPON_EVENT_TCONT);
		return ret;
	}

	slot = xpon_alloc_tcont_slot_locked(xpon, alloc_id);
	if (slot < 0) {
		mutex_unlock(&xpon->prov_lock);
		return slot;
	}

	if (!t) {
		t = kzalloc(sizeof(*t), GFP_KERNEL);
		if (!t) {
			mutex_unlock(&xpon->prov_lock);
			return -ENOMEM;
		}
		t->alloc_id = alloc_id;
		t->hw_slot = slot;
		ret = xa_err(xa_store(&xpon->tconts, alloc_id, t, GFP_KERNEL));
		if (ret) {
			kfree(t);
			mutex_unlock(&xpon->prov_lock);
			return ret;
		}
	}

	t->me_id = me_id;
	t->policy = policy;
	if (xpon->ops->set_tcont) {
		ret = xpon->ops->set_tcont(xpon, t->hw_slot, alloc_id, true);
		t->hw_active = !ret;
	} else {
		t->hw_active = true;
	}
	mutex_unlock(&xpon->prov_lock);

	xpon_diag_tcont(xpon, alloc_id, me_id, true);
	xpon_queue_event(xpon, XPON_EVENT_TCONT);
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_tcont_set);

int xpon_gem_set(struct xpon_device *xpon, const struct xpon_gem_info *gem,
		 bool valid)
{
	struct xpon_gem_info *entry;
	struct xpon_tcont_info *t;
	u16 gem_port_id, alloc_id;
	bool encrypted;
	u8 dir;
	int ret = 0;

	if (!xpon || !gem)
		return -EINVAL;

	mutex_lock(&xpon->prov_lock);
	entry = xa_load(&xpon->gems, gem->gem_port_id);
	if (!valid) {
		if (!entry) {
			mutex_unlock(&xpon->prov_lock);
			return 0;
		}
		if (xpon->ops->set_gem)
			ret = xpon->ops->set_gem(xpon, entry, false);
		t = xa_load(&xpon->tconts, entry->tcont_alloc_id);
		if (t && t->gem_count)
			t->gem_count--;
		xa_erase(&xpon->gems, gem->gem_port_id);
		kfree(entry);
		mutex_unlock(&xpon->prov_lock);
		xpon_diag_gem(xpon, gem->gem_port_id, 0, 0, false, false);
		xpon_queue_event(xpon, XPON_EVENT_GEM);
		return ret;
	}

	if (!entry) {
		entry = kzalloc(sizeof(*entry), GFP_KERNEL);
		if (!entry) {
			mutex_unlock(&xpon->prov_lock);
			return -ENOMEM;
		}
		*entry = *gem;
		entry->crypto.port_id = gem->gem_port_id;
		entry->crypto.port_type = XPON_ENDPOINT_GEM;
		ret = xa_err(xa_store(&xpon->gems, gem->gem_port_id, entry,
				      GFP_KERNEL));
		if (ret) {
			kfree(entry);
			mutex_unlock(&xpon->prov_lock);
			return ret;
		}
		t = xa_load(&xpon->tconts, entry->tcont_alloc_id);
		if (t)
			t->gem_count++;
	} else {
		u16 old_alloc = entry->tcont_alloc_id;
		struct xpon_crypto_port_info old_crypto = entry->crypto;
		int old_ifindex = entry->endpoint_ifindex;

		*entry = *gem;
		entry->endpoint_ifindex = old_ifindex;
		if (entry->crypto.status == XPON_UAPI_CRYPTO_OFF &&
		    old_crypto.status != XPON_UAPI_CRYPTO_OFF)
			entry->crypto = old_crypto;
		entry->crypto.port_id = gem->gem_port_id;
		entry->crypto.port_type = XPON_ENDPOINT_GEM;
		if (old_alloc != entry->tcont_alloc_id) {
			t = xa_load(&xpon->tconts, old_alloc);
			if (t && t->gem_count)
				t->gem_count--;
			t = xa_load(&xpon->tconts, entry->tcont_alloc_id);
			if (t)
				t->gem_count++;
		}
	}

	if (xpon->ops->set_gem) {
		ret = xpon->ops->set_gem(xpon, entry, true);
		entry->hw_active = !ret;
	} else {
		entry->hw_active = true;
	}
	gem_port_id = entry->gem_port_id;
	alloc_id = entry->tcont_alloc_id;
	dir = entry->direction;
	encrypted = (entry->crypto.status == XPON_UAPI_CRYPTO_ACTIVE);
	mutex_unlock(&xpon->prov_lock);

	xpon_diag_gem(xpon, gem_port_id, alloc_id, dir, encrypted, true);
	xpon_queue_event(xpon, XPON_EVENT_GEM);
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_gem_set);

void xpon_report_port_crypto(struct xpon_device *xpon,
			     const struct xpon_crypto_port_info *info)
{
	if (!xpon || !info)
		return;

	mutex_lock(&xpon->prov_lock);
	if (info->port_type == XPON_ENDPOINT_GEM) {
		struct xpon_gem_info *gem = xa_load(&xpon->gems, info->port_id);

		if (gem) {
			gem->crypto = *info;
		} else {
			/* Track encryption state even if PLOAM announced it before OMCI */
			gem = kzalloc(sizeof(*gem), GFP_KERNEL);
			if (gem) {
				gem->gem_port_id = info->port_id;
				gem->direction = XPON_UAPI_GEM_DIR_BIDIR;
				gem->crypto = *info;
				if (xa_err(xa_store(&xpon->gems, info->port_id,
						    gem, GFP_KERNEL)))
					kfree(gem);
			}
		}
	} else if (info->port_type == XPON_ENDPOINT_LLID) {
		if (info->port_id && info->port_id <= XPON_MAX_LLIDS_SW)
			xpon->llids[info->port_id - 1].crypto = *info;
	}
	if (info->status == XPON_UAPI_CRYPTO_ACTIVE) {
		xpon->crypto.mode = info->mode;
		xpon->crypto.state = XPON_UAPI_CRYPTO_ACTIVE;
		xpon->crypto.active_key_index = info->key_index;
	}
	mutex_unlock(&xpon->prov_lock);

	xpon_queue_event(xpon, XPON_EVENT_CRYPTO |
			 (info->port_type == XPON_ENDPOINT_LLID ?
			  XPON_EVENT_LINK : XPON_EVENT_GEM));
}
EXPORT_SYMBOL_GPL(xpon_report_port_crypto);

void xpon_status_clear_tables(struct xpon_device *xpon)
{
	struct xpon_tcont_info *t;
	struct xpon_gem_info *g;
	unsigned long idx;

	mutex_lock(&xpon->prov_lock);
	xa_for_each(&xpon->gems, idx, g) {
		xa_erase(&xpon->gems, idx);
		kfree(g);
	}
	xa_for_each(&xpon->tconts, idx, t) {
		xa_erase(&xpon->tconts, idx);
		kfree(t);
	}
	memset(xpon->llids, 0, sizeof(xpon->llids));
	memset(&xpon->crypto, 0, sizeof(xpon->crypto));
	mutex_unlock(&xpon->prov_lock);
}

static bool xpon_mac_has_debug_stats(const struct xpon_device *xpon)
{
	return xpon->ops && xpon->ops->get_sset_count &&
	       xpon->ops->get_strings && xpon->ops->get_stats;
}

void xpon_debug_stats_free(struct xpon_debug_stats_snap *snap)
{
	unsigned int i;

	if (!snap)
		return;

	for (i = 0; i < snap->num_sections; i++) {
		kfree(snap->sections[i].names);
		kfree(snap->sections[i].values);
	}
	memset(snap, 0, sizeof(*snap));
}

size_t xpon_debug_stats_count(struct xpon_device *xpon, u32 comp_mask)
{
	struct xpon_phy *phy = NULL;
	struct bob_device *bob = NULL;
	size_t total = 0;
	int cnt;

	if (!xpon)
		return 0;

	mutex_lock(&xpon->mode_lock);
	if ((comp_mask & XPON_DEBUG_COMP_MAC) && !xpon->unregistering &&
	    xpon_mac_has_debug_stats(xpon)) {
		cnt = xpon->ops->get_sset_count(xpon);
		if (cnt > 0)
			total += cnt;
	}
	if (comp_mask & XPON_DEBUG_COMP_PHY)
		phy = xpon_phy_get(xpon->phy);
	if (comp_mask & XPON_DEBUG_COMP_BOB)
		bob = bob_get(xpon_active_bob(xpon));
	mutex_unlock(&xpon->mode_lock);

	if (phy) {
		cnt = xpon_phy_get_sset_count(phy);
		if (cnt > 0)
			total += cnt;
		xpon_phy_put(phy);
	}
	if (bob) {
		cnt = bob_get_sset_count(bob);
		if (cnt > 0)
			total += cnt;
		bob_put(bob);
	}

	return total;
}

int xpon_debug_stats_collect(struct xpon_device *xpon, u32 comp_mask,
			     struct xpon_debug_stats_snap *snap)
{
	bool multi = hweight32(comp_mask) > 1;
	struct xpon_phy *phy = NULL;
	struct bob_device *bob = NULL;
	int ret = 0;

	if (!xpon || !snap)
		return -EINVAL;

	memset(snap, 0, sizeof(*snap));

	mutex_lock(&xpon->mode_lock);
	if ((comp_mask & XPON_DEBUG_COMP_MAC) && !xpon->unregistering &&
	    xpon_mac_has_debug_stats(xpon)) {
		int cnt = xpon->ops->get_sset_count(xpon);

		if (cnt > 0) {
			u8 *n = kcalloc(cnt, ETH_GSTRING_LEN, GFP_KERNEL);
			u64 *v = kcalloc(cnt, sizeof(*v), GFP_KERNEL);

			if (!n || !v) {
				kfree(n);
				kfree(v);
				mutex_unlock(&xpon->mode_lock);
				return -ENOMEM;
			}
			xpon->ops->get_strings(xpon, n);
			ret = xpon->ops->get_stats(xpon, v);
			if (ret) {
				kfree(n);
				kfree(v);
				if (ret != -EOPNOTSUPP && ret != -ENODEV &&
				    (ret == -ENOMEM || !multi)) {
					mutex_unlock(&xpon->mode_lock);
					return ret;
				}
				ret = 0;
			} else {
				struct xpon_debug_stat_section *sec =
					&snap->sections[snap->num_sections++];

				sec->source = XPON_DEBUG_SOURCE_MAC;
				sec->count = cnt;
				sec->names = n;
				sec->values = v;
				snap->total += cnt;
			}
		} else if (cnt < 0 && cnt != -EOPNOTSUPP && cnt != -ENODEV &&
			   (cnt == -ENOMEM || !multi)) {
			mutex_unlock(&xpon->mode_lock);
			return cnt;
		}
	}
	if (comp_mask & XPON_DEBUG_COMP_PHY)
		phy = xpon_phy_get(xpon->phy);
	if (comp_mask & XPON_DEBUG_COMP_BOB)
		bob = bob_get(xpon_active_bob(xpon));
	mutex_unlock(&xpon->mode_lock);

	if (phy) {
		u8 *n = NULL;
		u64 *v = NULL;
		size_t c = 0;

		ret = xpon_phy_get_debug_stats(phy, &n, &v, &c);
		xpon_phy_put(phy);
		if (!ret && c) {
			struct xpon_debug_stat_section *sec =
				&snap->sections[snap->num_sections++];

			sec->source = XPON_DEBUG_SOURCE_PHY;
			sec->count = c;
			sec->names = n;
			sec->values = v;
			snap->total += c;
		} else {
			kfree(n);
			kfree(v);
			if (ret && ret != -EOPNOTSUPP && ret != -ENODEV &&
			    (ret == -ENOMEM || !multi))
				goto err_free;
			ret = 0;
		}
	}

	if (bob) {
		u8 *n = NULL;
		u64 *v = NULL;
		size_t c = 0;

		ret = bob_get_debug_stats(bob, &n, &v, &c);
		bob_put(bob);
		if (!ret && c) {
			struct xpon_debug_stat_section *sec =
				&snap->sections[snap->num_sections++];

			sec->source = XPON_DEBUG_SOURCE_BOB;
			sec->count = c;
			sec->names = n;
			sec->values = v;
			snap->total += c;
		} else {
			kfree(n);
			kfree(v);
			if (ret && ret != -EOPNOTSUPP && ret != -ENODEV &&
			    (ret == -ENOMEM || !multi))
				goto err_free;
			ret = 0;
		}
	}

	return 0;

err_free:
	xpon_debug_stats_free(snap);
	return ret;
}
