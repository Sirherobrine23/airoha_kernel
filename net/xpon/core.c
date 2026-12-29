// SPDX-License-Identifier: GPL-2.0-only
/*
 * Generic xPON core subsystem.
 *
 * Coordinates MAC, net_device, digital xPON PHY and analog BoB/SFP devices
 * asynchronously so Ethernet and PON drivers never fail probe due to probe
 * ordering or deferred optical calibration.
 */

#include <linux/bob.h>
#include <linux/ctype.h>
#include <linux/err.h>
#include <linux/etherdevice.h>
#include <linux/idr.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <linux/time64.h>
#include <net/xpon.h>
#include <net/xpon/diag.h>

#include "internal.h"

static DEFINE_IDA(xpon_ida);
static DEFINE_MUTEX(xpon_list_lock);
static LIST_HEAD(xpon_devices);

const struct xpon_diag_ops __rcu *xpon_diag_ops;
EXPORT_SYMBOL_GPL(xpon_diag_ops);

static DEFINE_MUTEX(xpon_diag_lock);

int xpon_diag_register(const struct xpon_diag_ops *ops)
{
	if (!ops)
		return -EINVAL;
	mutex_lock(&xpon_diag_lock);
	if (rcu_dereference_protected(xpon_diag_ops,
				      lockdep_is_held(&xpon_diag_lock))) {
		mutex_unlock(&xpon_diag_lock);
		return -EBUSY;
	}
	rcu_assign_pointer(xpon_diag_ops, ops);
	mutex_unlock(&xpon_diag_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_diag_register);

void xpon_diag_unregister(const struct xpon_diag_ops *ops)
{
	mutex_lock(&xpon_diag_lock);
	if (rcu_dereference_protected(xpon_diag_ops,
				      lockdep_is_held(&xpon_diag_lock)) == ops)
		RCU_INIT_POINTER(xpon_diag_ops, NULL);
	mutex_unlock(&xpon_diag_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(xpon_diag_unregister);

ssize_t xpon_diag_dump_devices(char *buf, size_t len, bool mask_secrets)
{
	struct xpon_device *xpon;
	ssize_t pos = 0;

	mutex_lock(&xpon_list_lock);
	list_for_each_entry(xpon, &xpon_devices, list) {
		struct xpon_ploam_status pst = {};
		struct xpon_omci_status ost = {};
		struct xpon_identity id = {};
		struct xpon_tcont_info *t;
		struct xpon_gem_info *g;
		unsigned long idx;

		xpon_ploam_get_status(xpon, &pst);
		xpon_omci_get_status(xpon, &ost);
		xpon_device_get_identity(xpon, &id);

		struct net_device *ndev = xpon_device_netdev(xpon);
		char sn_buf[24];

		if (mask_secrets) {
			strscpy(sn_buf, "[masked]", sizeof(sn_buf));
		} else if (id.valid & XPON_ID_F_SN) {
			if (isprint(id.serial_number[0]) &&
			    isprint(id.serial_number[1]) &&
			    isprint(id.serial_number[2]) &&
			    isprint(id.serial_number[3]))
				scnprintf(sn_buf, sizeof(sn_buf),
					  "%.4s%02X%02X%02X%02X",
					  id.serial_number,
					  id.serial_number[4],
					  id.serial_number[5],
					  id.serial_number[6],
					  id.serial_number[7]);
			else
				scnprintf(sn_buf, sizeof(sn_buf), "%8phN",
					  id.serial_number);
		} else {
			strscpy(sn_buf, "(unset)", sizeof(sn_buf));
		}

		pos += scnprintf(buf + pos, len - pos,
				 "=== xpon%u (%s) ===\n"
				 "state=O%u onu_id=%u eqd=%u to1_fails=%u ploam_rx=%u ploam_tx=%u\n"
				 "omci_owner=%s channel_up=%u operational=%u omcc=%u mib_sync=%u mib_objects=%u\n"
				 "profile=%s quirks=0x%x olt_vendor=%.4s rx=%llu tx=%llu rsp=%llu dup=%llu unsup=%llu fake=%llu\n"
				 "serial=%s vendor=%.4s equip=%.20s hw=%.14s sw0=%.14s sw1=%.14s\n",
				 xpon->id,
				 ndev ? netdev_name(ndev) : "xpon",
				 pst.state, pst.onu_id, pst.eqd, pst.to1_failures,
				 pst.rx_messages, pst.tx_messages,
				 xpon_ctrl_owner_name(ost.owner),
				 ost.channel_up, ost.operational,
				 ost.omcc_gem_port, ost.mib_sync,
				 ost.mib_objects,
				 xpon_omci_profile_name(ost.profile_effective),
				 ost.profile_quirks,
				 ost.olt_g.vendor_id[0] ? ost.olt_g.vendor_id : "none",
				 ost.rx_packets, ost.tx_packets,
				 ost.responses, ost.duplicates,
				 ost.unsupported, ost.fake_responses,
				 sn_buf,
				 id.vendor_id, id.equipment_id,
				 id.hw_version, id.sw_version[0],
				 id.sw_version[1]);

		mutex_lock(&xpon->prov_lock);
		xa_for_each(&xpon->tconts, idx, t)
			pos += scnprintf(buf + pos, len - pos,
					 "  T-CONT alloc=%u slot=%u me=0x%04x active=%u gems=%u\n",
					 t->alloc_id, t->hw_slot, t->me_id,
					 t->hw_active, t->gem_count);
		xa_for_each(&xpon->gems, idx, g)
			pos += scnprintf(buf + pos, len - pos,
					 "  GEM port=%u alloc=%u dir=%u enc=%u\n",
					 g->gem_port_id, g->tcont_alloc_id,
					 g->direction,
					 g->crypto.status != XPON_UAPI_CRYPTO_OFF);
		mutex_unlock(&xpon->prov_lock);
	}
	mutex_unlock(&xpon_list_lock);
	return pos;
}
EXPORT_SYMBOL_GPL(xpon_diag_dump_devices);

const char *xpon_readiness_name(enum xpon_hw_readiness r)
{
	switch (r) {
	case XPON_HW_WAIT_NETDEV:
		return "wait_netdev";
	case XPON_HW_WAIT_PHY:
		return "wait_phy";
	case XPON_HW_WAIT_OPTICAL:
		return "wait_optical";
	case XPON_HW_CALIBRATING:
		return "calibrating";
	case XPON_HW_READY:
		return "ready";
	case XPON_HW_ACTIVE:
		return "active";
	case XPON_HW_FAULTED:
		return "faulted";
	default:
		return "unknown";
	}
}

const char *xpon_registration_name(enum xpon_registration_state s)
{
	switch (s) {
	case XPON_REGISTRATION_DOWN:
		return "down";
	case XPON_REGISTRATION_DISCOVERY:
		return "discovery";
	case XPON_REGISTRATION_RANGING:
		return "ranging";
	case XPON_REGISTRATION_REGISTERING:
		return "registering";
	case XPON_REGISTRATION_OPERATIONAL:
		return "operational";
	case XPON_REGISTRATION_POPUP:
		return "popup";
	case XPON_REGISTRATION_EMERGENCY_STOP:
		return "emergency_stop";
	default:
		return "unknown";
	}
}

const char *xpon_onu_type_name(u8 onu_type)
{
	switch (onu_type) {
	case XPON_ONU_TYPE_SFU:
		return "sfu";
	case XPON_ONU_TYPE_HGU:
		return "hgu";
	case XPON_ONU_TYPE_MDU:
		return "mdu";
	case XPON_ONU_TYPE_SBU:
		return "sbu";
	case XPON_ONU_TYPE_MTU:
		return "mtu";
	case XPON_ONU_TYPE_CBU:
		return "cbu";
	default:
		return "other";
	}
}

const char *xpon_ctrl_owner_name(u8 owner)
{
	switch (owner) {
	case XPON_CTRL_OWNER_KERNEL:
		return "kernel";
	case XPON_CTRL_OWNER_NETLINK:
		return "netlink";
	case XPON_CTRL_OWNER_SYSFS:
		return "sysfs";
	default:
		return "unknown";
	}
}

const char *xpon_crypto_mode_name(u8 mode)
{
	switch (mode) {
	case XPON_UAPI_CRYPTO_GPON_AES128_CTR:
		return "gpon-aes128-ctr";
	case XPON_UAPI_CRYPTO_XGSPON_AES128_CTR:
		return "xgspon-aes128-ctr";
	case XPON_UAPI_CRYPTO_EPON_TRIPLE_CHURN:
		return "epon-triple-churn";
	case XPON_UAPI_CRYPTO_EPON_AES128:
		return "epon-aes128";
	default:
		return "none";
	}
}

const char *xpon_crypto_state_name(u8 state)
{
	switch (state) {
	case XPON_UAPI_CRYPTO_PENDING:
		return "pending";
	case XPON_UAPI_CRYPTO_ACTIVE:
		return "active";
	case XPON_UAPI_CRYPTO_ERROR:
		return "error";
	default:
		return "off";
	}
}

const char *xpon_gem_dir_name(u8 dir)
{
	switch (dir) {
	case XPON_UAPI_GEM_DIR_UNI_TO_ANI:
		return "uni-to-ani";
	case XPON_UAPI_GEM_DIR_ANI_TO_UNI:
		return "ani-to-uni";
	case XPON_UAPI_GEM_DIR_BIDIR:
		return "bidir";
	default:
		return "unknown";
	}
}

const char *xpon_gem_type_name(u8 type)
{
	switch (type) {
	case XPON_UAPI_GEM_UNICAST:
		return "unicast";
	case XPON_UAPI_GEM_MULTICAST:
		return "multicast";
	case XPON_UAPI_GEM_BROADCAST:
		return "broadcast";
	case XPON_UAPI_GEM_OMCC:
		return "omcc";
	default:
		return "unknown";
	}
}

bool xpon_mode_is_itu(struct xpon_device *xpon)
{
	unsigned long flags;
	enum xpon_tech tech;

	spin_lock_irqsave(&xpon->state_lock, flags);
	tech = xpon->state.mode.tech;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return xpon_tech_is_itu(tech);
}

bool xpon_mode_is_ieee(struct xpon_device *xpon)
{
	unsigned long flags;
	enum xpon_tech tech;

	spin_lock_irqsave(&xpon->state_lock, flags);
	tech = xpon->state.mode.tech;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return xpon_tech_is_ieee(tech);
}

static void xpon_release(struct kref *ref)
{
	struct xpon_device *xpon = container_of(ref, struct xpon_device, ref);

	xa_destroy(&xpon->tconts);
	xa_destroy(&xpon->gems);
	xa_destroy(&xpon->rules);
	xa_destroy(&xpon->endpoints);
	xa_destroy(&xpon->rx_endpoints);
	ida_free(&xpon_ida, xpon->id);
	kfree(xpon);
}

void xpon_device_get(struct xpon_device *xpon)
{
	if (xpon)
		kref_get(&xpon->ref);
}

void xpon_device_put(struct xpon_device *xpon)
{
	if (xpon)
		kref_put(&xpon->ref, xpon_release);
}

struct xpon_device *xpon_find_by_id(u32 id)
{
	struct xpon_device *xpon, *found = NULL;

	mutex_lock(&xpon_list_lock);
	list_for_each_entry(xpon, &xpon_devices, list) {
		if (!READ_ONCE(xpon->unregistering) && xpon->id == id) {
			xpon_device_get(xpon);
			found = xpon;
			break;
		}
	}
	mutex_unlock(&xpon_list_lock);
	return found;
}

int xpon_for_each_device(int (*fn)(struct xpon_device *xpon, void *arg),
			 void *arg)
{
	struct xpon_device *xpon;
	int ret = 0;

	mutex_lock(&xpon_list_lock);
	list_for_each_entry(xpon, &xpon_devices, list) {
		if (READ_ONCE(xpon->unregistering))
			continue;
		ret = fn(xpon, arg);
		if (ret)
			break;
	}
	mutex_unlock(&xpon_list_lock);
	return ret;
}

struct xpon_device *xpon_find_by_ifindex(u32 ifindex)
{
	struct xpon_device *xpon, *found = NULL;

	mutex_lock(&xpon_list_lock);
	list_for_each_entry(xpon, &xpon_devices, list) {
		if (!READ_ONCE(xpon->unregistering) && xpon->netlink &&
		    xpon->netlink->netdev &&
		    xpon->netlink->netdev->ifindex == ifindex) {
			xpon_device_get(xpon);
			found = xpon;
			break;
		}
	}
	mutex_unlock(&xpon_list_lock);
	return found;
}

struct xpon_device *xpon_find_by_fwnode(struct fwnode_handle *fwnode)
{
	struct xpon_device *xpon, *found = NULL;

	if (!fwnode)
		return NULL;

	mutex_lock(&xpon_list_lock);
	list_for_each_entry(xpon, &xpon_devices, list) {
		if (!READ_ONCE(xpon->unregistering) &&
		    xpon_fwnode(xpon) == fwnode) {
			xpon_device_get(xpon);
			found = xpon;
			break;
		}
	}
	mutex_unlock(&xpon_list_lock);
	return found;
}

void xpon_queue_event(struct xpon_device *xpon, u32 events)
{
	unsigned long flags;

	if (!xpon || !events || READ_ONCE(xpon->unregistering))
		return;

	spin_lock_irqsave(&xpon->state_lock, flags);
	xpon->pending_events |= events;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	schedule_work(&xpon->notify_work);
}

void xpon_schedule_reconcile(struct xpon_device *xpon)
{
	if (xpon && !READ_ONCE(xpon->unregistering))
		schedule_work(&xpon->reconcile_work);
}

struct bob_device *xpon_active_bob(struct xpon_device *xpon)
{
	u16 i;

	for (i = 0; i < xpon->num_bobs; i++) {
		if (xpon->bobs[i]->active && xpon->bobs[i]->bob)
			return xpon->bobs[i]->bob;
	}
	for (i = 0; i < xpon->num_bobs; i++) {
		if (xpon->bobs[i]->bob)
			return xpon->bobs[i]->bob;
	}
	return NULL;
}

struct xpon_phy *xpon_get_phy_ref(struct xpon_device *xpon)
{
	struct xpon_phy *phy;
	unsigned long flags;

	if (!xpon)
		return NULL;

	spin_lock_irqsave(&xpon->state_lock, flags);
	phy = xpon->phy ? xpon_phy_get(xpon->phy) : NULL;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return phy;
}

struct bob_device *xpon_get_active_bob_ref(struct xpon_device *xpon)
{
	struct bob_device *bob = NULL;
	unsigned long flags;
	u16 i;

	if (!xpon)
		return NULL;

	spin_lock_irqsave(&xpon->state_lock, flags);
	if (xpon->bobs) {
		for (i = 0; i < xpon->num_bobs; i++) {
			if (xpon->bobs[i] && xpon->bobs[i]->active &&
			    xpon->bobs[i]->bob) {
				bob = bob_get(xpon->bobs[i]->bob);
				break;
			}
		}
		if (!bob) {
			for (i = 0; i < xpon->num_bobs; i++) {
				if (xpon->bobs[i] && xpon->bobs[i]->bob) {
					bob = bob_get(xpon->bobs[i]->bob);
					break;
				}
			}
		}
	}
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return bob;
}

/* Recompute effective modes = MAC ∩ PHY ∩ (union of ready BoBs). Caller holds mode_lock. */
static void xpon_recompute_modes_locked(struct xpon_device *xpon)
{
	size_t i, n = 0;

	for (i = 0; i < xpon->desc->num_modes && n < XPON_MAX_MODES; i++) {
		const struct xpon_link_mode *m = &xpon->desc->modes[i];

		if (xpon->phy && !xpon_phy_supports_mode(xpon->phy, m))
			continue;
		if (xpon->num_bobs && !xpon_optical_select_bob(xpon, m))
			continue;
		xpon->avail_modes[n++] = *m;
	}

	xpon->num_avail_modes = n;

	/* Select a default mode if none is selected or the current one vanished. */
	if (n && (!xpon->mode_selected ||
		  !xpon_link_mode_matches(&xpon->avail_modes[0],
					  &xpon->state.mode))) {
		bool keep = false;

		if (xpon->mode_selected) {
			for (i = 0; i < n; i++) {
				if (xpon_link_mode_matches(&xpon->avail_modes[i],
							   &xpon->state.mode)) {
					keep = true;
					break;
				}
			}
		}
		if (!keep) {
			unsigned long flags;

			spin_lock_irqsave(&xpon->state_lock, flags);
			xpon->state.mode = xpon->avail_modes[0];
			spin_unlock_irqrestore(&xpon->state_lock, flags);
			xpon->mode_selected = true;
		}
	}
}

static enum xpon_hw_readiness xpon_compute_readiness_locked(struct xpon_device *xpon)
{
	u16 i;
	bool any_bob_attached = false, any_bob_ready = false;

	if (READ_ONCE(xpon->state.rogue_onu))
		return XPON_HW_FAULTED;
	if (!xpon->netlink || !xpon->netlink->netdev)
		return XPON_HW_WAIT_NETDEV;
	if (xpon->phy_fwnode && !xpon->phy)
		return XPON_HW_WAIT_PHY;

	if (xpon->num_bobs) {
		for (i = 0; i < xpon->num_bobs; i++) {
			if (xpon->bobs[i]->bob)
				any_bob_attached = true;
			if (xpon->bobs[i]->bob && xpon->bobs[i]->ready)
				any_bob_ready = true;
		}
		if (!any_bob_attached)
			return XPON_HW_WAIT_OPTICAL;
		if (!any_bob_ready)
			return XPON_HW_CALIBRATING;
	}

	return xpon->hw_started ? XPON_HW_ACTIVE : XPON_HW_READY;
}

/* Caller holds mode_lock. */
static void xpon_hw_stop_locked(struct xpon_device *xpon)
{
	struct bob_device *bob = xpon_active_bob(xpon);
	unsigned long flags;
	unsigned int i;

	if (!xpon->hw_started)
		return;

	xpon_ploam_stop(xpon);
	xpon_omci_channel_changed(xpon, 0xffff, 0, false);
	for (i = 0; i < XPON_MAX_LLIDS_SW; i++)
		xpon_oam_link_changed(xpon, i + 1, false);

	/* Always silence optical TX in both BoB and PHY */
	if (xpon->phy)
		xpon_phy_set_tx_enable(xpon->phy, false);
	if (bob) {
		xpon->bob_traffic_up = false;
		bob_set_link_state(bob, false);
		bob_tx_enable(bob, false);
	}

	if (xpon->ops->stop)
		xpon->ops->stop(xpon);

	if (xpon->phy) {
		xpon_phy_power_off(xpon->phy);
		xpon_phy_shutdown(xpon->phy);
	}

	xpon->hw_started = false;
	xpon_status_clear_tables(xpon);

	spin_lock_irqsave(&xpon->state_lock, flags);
	xpon->state.registration = XPON_REGISTRATION_DOWN;
	xpon->state.carrier = false;
	xpon->state.dormant = false;
	xpon->omci_operational = false;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
}

/* Caller holds mode_lock. */
static int xpon_hw_start_locked(struct xpon_device *xpon)
{
	struct xpon_link_mode mode;
	struct bob_device *bob;
	struct bob_mode bmode;
	struct xpon_identity id;
	unsigned long flags;
	u16 i;
	int ret;

	if (xpon->hw_started)
		return 0;
	if (READ_ONCE(xpon->state.rogue_onu))
		return -EPERM;

	spin_lock_irqsave(&xpon->state_lock, flags);
	mode = xpon->state.mode;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (mode.tech == XPON_TECH_UNSPEC)
		return -EINVAL;

	if (xpon->desc->get_limits) {
		ret = xpon->desc->get_limits(xpon, &mode, &xpon->limits);
		if (ret)
			return ret;
	}

	/* Always silence optical TX before configuring BoB, MAC or PHY */
	if (xpon->phy)
		xpon_phy_set_tx_enable(xpon->phy, false);

	/* 1. Select & configure BoB (if present) */
	bob = xpon_optical_select_bob(xpon, &mode);
	spin_lock_irqsave(&xpon->state_lock, flags);
	for (i = 0; i < xpon->num_bobs; i++)
		xpon->bobs[i]->active = (xpon->bobs[i]->bob == bob && bob != NULL);
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (bob) {
		bob_tx_enable(bob, false);
		xpon_mode_to_bob_mode(&mode, &bmode);
		ret = bob_set_mode(bob, &bmode);
		if (ret && ret != -EOPNOTSUPP)
			return ret;
	}

	/* 2. Prepare MAC / WAN mux (and reset) BEFORE PHY enters PON mode */
	if (xpon->ops->prepare_mode) {
		ret = xpon->ops->prepare_mode(xpon, &mode);
		if (ret)
			return ret;
	}

	/* 3. Init & power on digital xPON PHY */
	if (xpon->phy) {
		ret = xpon_phy_init(xpon->phy);
		if (ret)
			return ret;
		ret = xpon_phy_set_mode(xpon->phy, &mode);
		if (ret)
			goto err_phy;
		ret = xpon_phy_power_on(xpon->phy);
		if (ret)
			goto err_phy;

		/* Keep TX silenced after PHY power-on until authorized */
		xpon_phy_set_tx_enable(xpon->phy, false);

		/* Coordinated BoB burst-timing calibration (e.g., EN7570/71 TGEN) */
		if (bob && (bob_get_desc(bob)->capabilities & BOB_CAP_TX_TIMING_CAL) &&
		    (xpon_phy_get_desc(xpon->phy)->capabilities & XPON_PHY_CAP_TX_CALIB_MODE)) {
			if (!xpon_phy_set_tx_mode(xpon->phy, XPON_PHY_TX_CALIB_PRBS)) {
				bob_tx_timing_calibrate(bob);
				xpon_phy_set_tx_mode(xpon->phy, XPON_PHY_TX_BURST);
			}
		}
	}

	/* 4. Notify attached Ethernet netdev of active PON mode */
	if (xpon->netlink && xpon->netlink->ops->set_mode) {
		ret = xpon->netlink->ops->set_mode(xpon->netlink->netdev, &mode);
		if (ret)
			goto err_phy_off;
	}

	/* 5. Program identity and start MAC */
	xpon_device_get_identity(xpon, &id);
	if (xpon->ops->set_identity)
		xpon->ops->set_identity(xpon, &id);

	if (xpon->ops->start) {
		ret = xpon->ops->start(xpon);
		if (ret)
			goto err_phy_off;
	}

	xpon->hw_started = true;

	/*
	 * 6. Start shared ITU-T PLOAM FSM (keeps optical TX gated until O3
	 * Upstream_Overhead for GPON, or releases TX in O2_3 for XGS-PON).
	 * IEEE EPON/XEPON and drivers without PLOAM FSM release TX here.
	 */
	if (xpon_tech_is_itu(mode.tech) && xpon->ops->ploam_ops) {
		xpon_ploam_start(xpon, mode.tech == XPON_TECH_XGSPON ||
				 mode.tech == XPON_TECH_XGPON ||
				 mode.tech == XPON_TECH_NGPON2);
	} else {
		if (bob)
			bob_tx_enable(bob, true);
		if (xpon->phy)
			xpon_phy_set_tx_enable(xpon->phy, true);
		if (bob)
			bob_tx_rearm(bob);
	}

	dev_info(xpon->parent, "xpon%u: started %s (%u/%u Mbps)\n",
		 xpon->id, xpon_tech_name(mode.tech),
		 mode.rx_rate_mbps, mode.tx_rate_mbps);

	return 0;

err_phy_off:
	if (xpon->phy)
		xpon_phy_power_off(xpon->phy);
err_phy:
	if (xpon->phy)
		xpon_phy_shutdown(xpon->phy);
	return ret;
}

static void xpon_reconcile_work(struct work_struct *work)
{
	struct xpon_device *xpon = container_of(work, struct xpon_device,
						reconcile_work);
	enum xpon_hw_readiness next_r, old_r;
	bool want_up;
	unsigned long flags;
	int ret;

	mutex_lock(&xpon->mode_lock);
	if (READ_ONCE(xpon->unregistering)) {
		xpon_hw_stop_locked(xpon);
		mutex_unlock(&xpon->mode_lock);
		return;
	}

	xpon_recompute_modes_locked(xpon);
	next_r = xpon_compute_readiness_locked(xpon);
	want_up = xpon->netlink && xpon->netlink->admin_up;

	if (next_r < XPON_HW_READY || next_r == XPON_HW_FAULTED) {
		/* A required dependency disappeared or faulted: stop gracefully */
		xpon_hw_stop_locked(xpon);
	} else if (want_up && !xpon->hw_started) {
		ret = xpon_hw_start_locked(xpon);
		if (ret) {
			dev_err(xpon->parent, "xPON bring-up failed: %d\n", ret);
			next_r = XPON_HW_FAULTED;
		} else {
			next_r = XPON_HW_ACTIVE;
		}
	} else if (!want_up && xpon->hw_started) {
		xpon_hw_stop_locked(xpon);
		next_r = XPON_HW_READY;
	} else if (xpon->hw_started) {
		next_r = XPON_HW_ACTIVE;
	}

	spin_lock_irqsave(&xpon->state_lock, flags);
	old_r = xpon->state.readiness;
	xpon->state.readiness = next_r;
	xpon->state.admin_up = want_up;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	mutex_unlock(&xpon->mode_lock);

	xpon_sync_netdev_state(xpon);
	if (old_r != next_r)
		xpon_queue_event(xpon, XPON_EVENT_READINESS | XPON_EVENT_CARRIER);
}

int xpon_set_mode(struct xpon_device *xpon, const struct xpon_link_mode *mode)
{
	struct xpon_link_mode old_mode;
	enum xpon_hw_readiness next_r;
	bool supported = false;
	bool was_started, want_start;
	unsigned long flags;
	size_t i;
	int ret = 0;

	if (!xpon || !mode || mode->tech == XPON_TECH_UNSPEC)
		return -EINVAL;

	mutex_lock(&xpon->mode_lock);
	xpon_recompute_modes_locked(xpon);
	for (i = 0; i < xpon->num_avail_modes; i++) {
		if (xpon_link_mode_matches(&xpon->avail_modes[i], mode)) {
			supported = true;
			break;
		}
	}
	/* Allow pre-configuring a MAC-supported mode even before PHY/BoB attach */
	if (!supported && !xpon->num_avail_modes) {
		for (i = 0; i < xpon->desc->num_modes; i++) {
			if (xpon_link_mode_matches(&xpon->desc->modes[i], mode)) {
				supported = true;
				break;
			}
		}
	}
	if (!supported) {
		mutex_unlock(&xpon->mode_lock);
		return -EOPNOTSUPP;
	}

	spin_lock_irqsave(&xpon->state_lock, flags);
	old_mode = xpon->state.mode;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	was_started = xpon->hw_started;
	if (was_started)
		xpon_hw_stop_locked(xpon);

	spin_lock_irqsave(&xpon->state_lock, flags);
	xpon->state.mode = *mode;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	xpon->mode_selected = true;

	next_r = xpon_compute_readiness_locked(xpon);
	want_start = next_r != XPON_HW_FAULTED &&
		     (was_started ||
		      (xpon->netlink && xpon->netlink->admin_up &&
		       next_r >= XPON_HW_READY));

	if (want_start) {
		ret = xpon_hw_start_locked(xpon);
		if (ret) {
			dev_err(xpon->parent,
				"xpon%u: failed to start mode %s: %d\n",
				xpon->id, xpon_tech_name(mode->tech), ret);
			next_r = XPON_HW_FAULTED;

			/*
			 * If the previous mode was running, roll back so a
			 * failed mode switch does not leave the PON link dead.
			 */
			if (was_started && old_mode.tech != XPON_TECH_UNSPEC &&
			    !xpon_link_mode_matches(&old_mode, mode)) {
				spin_lock_irqsave(&xpon->state_lock, flags);
				xpon->state.mode = old_mode;
				spin_unlock_irqrestore(&xpon->state_lock, flags);

				if (!xpon_hw_start_locked(xpon))
					next_r = XPON_HW_ACTIVE;
			}
		} else {
			next_r = XPON_HW_ACTIVE;
		}

		spin_lock_irqsave(&xpon->state_lock, flags);
		xpon->state.readiness = next_r;
		spin_unlock_irqrestore(&xpon->state_lock, flags);
	} else if (was_started) {
		spin_lock_irqsave(&xpon->state_lock, flags);
		xpon->state.readiness = next_r;
		spin_unlock_irqrestore(&xpon->state_lock, flags);
	}
	mutex_unlock(&xpon->mode_lock);

	xpon_sync_netdev_state(xpon);
	xpon_queue_event(xpon, XPON_EVENT_MODE | XPON_EVENT_READINESS);
	return ret;
}

static void xpon_phy_attached(void *priv, struct xpon_phy *phy)
{
	struct xpon_device *xpon = priv;

	mutex_lock(&xpon->mode_lock);
	if (!READ_ONCE(xpon->unregistering)) {
		unsigned long flags;

		spin_lock_irqsave(&xpon->state_lock, flags);
		xpon->phy = xpon_phy_get(phy);
		spin_unlock_irqrestore(&xpon->state_lock, flags);
		xpon_sysfs_refresh_links(xpon);
	}
	mutex_unlock(&xpon->mode_lock);

	xpon_schedule_reconcile(xpon);
	xpon_queue_event(xpon, XPON_EVENT_READINESS);
}

static void xpon_update_optical_signal(struct xpon_device *xpon,
				       const struct xpon_phy_status *st)
{
	struct bob_device *bob = xpon_active_bob(xpon);
	struct xpon_phy_status pst = {};
	struct bob_state bs = {};
	bool los, sd, prev_los, cur_carrier;
	unsigned long flags;

	if (!st && xpon->phy && !xpon_phy_get_status(xpon->phy, &pst))
		st = &pst;
	if (bob)
		bob_get_state(bob, &bs);

	/* Combine LOS from both PHY and BoB (driver-agnostic GPIO ownership) */
	los = (st && (st->valid & XPON_PHY_STATUS_F_LOS) && st->los) ||
	      ((bs.valid & BOB_STATE_F_RX_LOS) && bs.rx_los);
	sd = !los;

	spin_lock_irqsave(&xpon->state_lock, flags);
	prev_los = xpon->state.los;
	cur_carrier = xpon->state.carrier;
	xpon->state.los = los;
	xpon->state.signal_detect = sd;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	/* The activation FSM comes first: TO2 gives a popup only 100 ms. */
	if (xpon_mode_is_itu(xpon))
		xpon_ploam_notify_signal(xpon, sd);

	xpon_sync_netdev_state(xpon);
	xpon_queue_event(xpon, XPON_EVENT_OPTICAL | XPON_EVENT_CARRIER);

	/* Reading the optical levels is slow I2C; only the tracer wants them. */
	if (los != prev_los && rcu_access_pointer(xpon_diag_ops)) {
		struct xpon_optical_telemetry telem = {};

		xpon_optical_get_telemetry(xpon, &telem);
		xpon_diag_link(xpon, los, cur_carrier,
			       telem.rx_power_nw, telem.tx_power_nw);
	}
}

void xpon_refresh_optical_signal(struct xpon_device *xpon)
{
	if (!xpon || READ_ONCE(xpon->unregistering))
		return;
	xpon_update_optical_signal(xpon, NULL);
}

static void xpon_phy_event_cb(void *priv, struct xpon_phy *phy, u32 events,
			      const struct xpon_phy_status *st)
{
	struct xpon_device *xpon = priv;
	struct xpon_phy_status pst = {};

	if (events & XPON_PHY_EVENT_ROGUE_ONU) {
		bool rogue = false;

		if (!st && !xpon_phy_get_status(phy, &pst))
			st = &pst;
		/*
		 * Keep rogue unchanged (default false) on failed status reads:
		 * never falsely latch rogue on an I/O error, nor clear an
		 * active latch without hardware confirmation.
		 */
		if (st && (st->valid & XPON_PHY_STATUS_F_ROGUE_ONU)) {
			rogue = st->rogue_onu;
			xpon_report_rogue_onu(xpon, rogue);
		}
	}

	xpon_update_optical_signal(xpon, st);
}

static void xpon_phy_detaching(void *priv, struct xpon_phy *phy)
{
	struct xpon_device *xpon = priv;
	struct xpon_phy *old = NULL;

	mutex_lock(&xpon->mode_lock);
	if (xpon->phy == phy) {
		unsigned long flags;

		xpon_hw_stop_locked(xpon);
		spin_lock_irqsave(&xpon->state_lock, flags);
		old = xpon->phy;
		xpon->phy = NULL;
		spin_unlock_irqrestore(&xpon->state_lock, flags);
		xpon_sysfs_refresh_links(xpon);
	}
	mutex_unlock(&xpon->mode_lock);

	if (old)
		xpon_phy_put(old);

	xpon_schedule_reconcile(xpon);
	xpon_queue_event(xpon, XPON_EVENT_READINESS);
}

static const struct xpon_phy_consumer_ops xpon_phy_consumer_ops = {
	.attached = xpon_phy_attached,
	.event = xpon_phy_event_cb,
	.detaching = xpon_phy_detaching,
};

static int xpon_phy_bind_init(struct xpon_device *xpon)
{
	struct fwnode_handle *fwnode = xpon_fwnode(xpon);
	struct fwnode_reference_args args;
	int ret;

	if (!fwnode)
		return 0;

	ret = fwnode_property_get_reference_args(fwnode, "xpon-phys",
						 "#xpon-phy-cells", 0, 0, &args);
	if (ret)
		ret = fwnode_property_get_reference_args(fwnode, "phys",
							 "#xpon-phy-cells", 0, 0, &args);
	if (ret)
		ret = fwnode_property_get_reference_args(fwnode, "phys",
							 "#phy-cells", 0, 0, &args);
	if (ret)
		return 0;

	xpon->phy_fwnode = args.fwnode;
	xpon->phy_sub = xpon_phy_subscribe_fwnode(xpon->phy_fwnode,
						  &xpon_phy_consumer_ops, xpon);
	if (IS_ERR(xpon->phy_sub)) {
		xpon->phy_sub = NULL;
		return PTR_ERR(xpon->phy_sub);
	}
	return 0;
}

static void xpon_notify_work(struct work_struct *work)
{
	struct xpon_device *xpon = container_of(work, struct xpon_device,
						notify_work);
	struct xpon_state st;
	unsigned long flags;
	u32 changed;

	spin_lock_irqsave(&xpon->state_lock, flags);
	changed = xpon->pending_events;
	xpon->pending_events = 0;
	st = xpon->state;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (!changed)
		return;

	if (changed & (XPON_EVENT_REGISTRATION | XPON_EVENT_READINESS |
		       XPON_EVENT_OPTICAL)) {
		struct bob_device *bob = NULL;
		bool traffic_up;

		mutex_lock(&xpon->mode_lock);
		if (xpon->hw_started)
			bob = xpon_active_bob(xpon);
		/*
		 * Mirror vendor traffic_status_refresh(): report link-up to
		 * the BoB as soon as PON registration becomes operational
		 * (GPON/XGS-PON O5 or EPON registered, and across brief O6
		 * popups) rather than waiting for OMCI rules / netdev carrier.
		 * Burst-mode BoBs such as EN7571 rev 2 latch their converged
		 * bias/mod DACs into open-loop on this transition.
		 */
		traffic_up = bob && st.readiness == XPON_HW_ACTIVE && !st.los &&
			     (st.registration == XPON_REGISTRATION_OPERATIONAL ||
			      (xpon->bob_traffic_up &&
			       st.registration == XPON_REGISTRATION_POPUP));
		if (bob && traffic_up != xpon->bob_traffic_up) {
			xpon->bob_traffic_up = traffic_up;
			bob_set_link_state(bob, traffic_up);
		}
		mutex_unlock(&xpon->mode_lock);
	}

	xpon_leds_update(xpon, &st);
	xpon_sysfs_notify_state(xpon, changed);
	xpon_genl_notify_event(xpon, changed);
	blocking_notifier_call_chain(&xpon->notifier, changed, xpon);
}

void xpon_sync_netdev_state(struct xpon_device *xpon)
{
	struct xpon_state st;
	unsigned long flags;
	bool carrier = false, prev_carrier;
	bool omci_op;
	u32 rules;
	u8 omci_owner = READ_ONCE(xpon->omci_chan.owner);

	spin_lock_irqsave(&xpon->state_lock, flags);
	st = xpon->state;
	prev_carrier = st.carrier;
	omci_op = xpon->omci_operational;
	rules = xpon->active_rules;

	/*
	 * Only assert netdev carrier once the PON link is fully operational
	 * (GPON/XGS-PON O5 or EPON registered). When the in-kernel OMCI agent
	 * owns the OMCC on an ITU-T link, also require OMCI operational and at
	 * least one provisioned forwarding rule so LuCI/netifd never sees the
	 * WAN interface as active during O2/O3/O4 or before service bring-up.
	 */
	if (st.readiness == XPON_HW_ACTIVE && !st.los &&
	    st.registration == XPON_REGISTRATION_OPERATIONAL) {
		if (xpon_tech_is_itu(st.mode.tech) &&
		    omci_owner == XPON_CTRL_OWNER_KERNEL && xpon->omci)
			carrier = omci_op && rules > 0;
		else
			carrier = true;
	}
	xpon->state.carrier = carrier;
	xpon->state.dormant = false;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (carrier != prev_carrier) {
		dev_dbg(xpon->parent,
			"xpon%u: link %s (reg=%s omci=%u rules=%u)\n",
			xpon->id, carrier ? "up" : "down",
			xpon_registration_name(st.registration),
			omci_op, rules);
		/*
		 * No optical levels here: the PLOAM FSM reports registration
		 * changes with its lock held, and reading them is slow I2C.
		 */
		xpon_diag_link(xpon, st.los, carrier, 0, 0);
	}

	xpon_netdev_update_carrier(xpon);
	xpon_endpoints_update_carrier(xpon);
}

void xpon_set_omci_operational(struct xpon_device *xpon, bool operational)
{
	unsigned long flags;
	bool changed;

	if (!xpon)
		return;

	spin_lock_irqsave(&xpon->state_lock, flags);
	changed = (xpon->omci_operational != operational);
	xpon->omci_operational = operational;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (changed) {
		xpon_sync_netdev_state(xpon);
		xpon_queue_event(xpon, XPON_EVENT_CARRIER | XPON_EVENT_OMCI);
	}
}

void xpon_set_active_rules(struct xpon_device *xpon, u32 count)
{
	unsigned long flags;
	bool changed;

	if (!xpon)
		return;

	spin_lock_irqsave(&xpon->state_lock, flags);
	changed = ((xpon->active_rules > 0) != (count > 0));
	xpon->active_rules = count;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (changed) {
		xpon_sync_netdev_state(xpon);
		xpon_queue_event(xpon, XPON_EVENT_CARRIER);
	}
}

void xpon_report_registration(struct xpon_device *xpon,
			      enum xpon_registration_state state)
{
	unsigned long flags;

	if (!xpon)
		return;

	spin_lock_irqsave(&xpon->state_lock, flags);
	if (xpon->state.registration == state) {
		spin_unlock_irqrestore(&xpon->state_lock, flags);
		return;
	}
	xpon->state.registration = state;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	xpon_sync_netdev_state(xpon);
	xpon_queue_event(xpon, XPON_EVENT_REGISTRATION | XPON_EVENT_CARRIER);
}
EXPORT_SYMBOL_GPL(xpon_report_registration);

void xpon_report_llid(struct xpon_device *xpon, u16 link_id, u16 llid,
		      const u8 *mac_addr, u8 state, bool admin_enabled,
		      u8 hw_channel)
{
	struct xpon_llid_info *info;
	bool was_reg, now_reg;

	if (!xpon || !link_id || link_id > XPON_MAX_LLIDS_SW)
		return;

	mutex_lock(&xpon->prov_lock);
	info = &xpon->llids[link_id - 1];
	was_reg = info->state == XPON_LINK_REGISTERED;
	info->link_id = link_id;
	info->llid = llid;
	info->admin_enabled = admin_enabled;
	info->hw_channel = hw_channel;
	if (mac_addr)
		ether_addr_copy(info->mac_addr, mac_addr);
	now_reg = state == XPON_LINK_REGISTERED;
	if (!now_reg)
		memset(&info->crypto, 0, sizeof(info->crypto));
	/* Publish metadata before lockless TX/RX readers observe REGISTERED. */
	smp_store_release(&info->state, state);
	mutex_unlock(&xpon->prov_lock);

	if (was_reg != now_reg)
		xpon_oam_link_changed(xpon, link_id, now_reg);

	xpon_endpoints_update_carrier(xpon);
	xpon_queue_event(xpon, XPON_EVENT_LINK);
}
EXPORT_SYMBOL_GPL(xpon_report_llid);

void xpon_report_omcc(struct xpon_device *xpon, u16 onu_id,
		      u16 gem_port_id, bool up)
{
	struct xpon_gem_info omcc_gem = {};

	if (!xpon)
		return;

	if (up) {
		omcc_gem.gem_port_id = gem_port_id;
		omcc_gem.tcont_alloc_id = onu_id;
		omcc_gem.direction = XPON_UAPI_GEM_DIR_BIDIR;
		omcc_gem.type = XPON_UAPI_GEM_OMCC;
		omcc_gem.hw_active = true;
		xpon_gem_set(xpon, &omcc_gem, true);
	}
	xpon_omci_channel_changed(xpon, onu_id, gem_port_id, up);
	xpon_queue_event(xpon, XPON_EVENT_OMCI | XPON_EVENT_GEM);
}
EXPORT_SYMBOL_GPL(xpon_report_omcc);

/*
 * Registration watchdog. Light present but no registration for
 * XPON_REGWD_MIN_S restarts the PON: MAC and PHY, the path boot and an
 * admin down/up take, so the PHY is calibrated again from scratch. It
 * covers an ONU left in O1/O2/O3 after a LOS (a PHY that never relocks on
 * the short reconnect, a signal event lost in a race, a TO1 loop the OLT
 * never answers), which otherwise only a reboot cleared. The vendor SDK
 * resets MAC and PHY after 20 TO1 expiries for the same reason.
 * The limit doubles after each restart, up to XPON_REGWD_MAX_S, and goes
 * back to the minimum at O5. Emergency stop never counts: that is the OLT
 * (Disable_Serial_Number) or our own hold keeping upstream dark on purpose.
 */
#define XPON_REGWD_POLL_S	10
#define XPON_REGWD_MIN_S	120
#define XPON_REGWD_MAX_S	960

static void xpon_regwd_work(struct work_struct *work)
{
	struct xpon_device *xpon = container_of(to_delayed_work(work),
						struct xpon_device, regwd_work);
	enum xpon_registration_state reg;
	unsigned long flags;
	bool los;

	if (READ_ONCE(xpon->unregistering))
		return;

	if (!xpon_mode_is_itu(xpon) || READ_ONCE(xpon->state.rogue_onu)) {
		xpon->regwd_stuck_s = 0;
		xpon->regwd_retry = false;
		goto again;
	}

	spin_lock_irqsave(&xpon->state_lock, flags);
	reg = xpon->state.registration;
	los = xpon->state.los;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (!xpon->regwd_limit_s)
		xpon->regwd_limit_s = XPON_REGWD_MIN_S;

	/* We stopped it, so keep trying until it runs again */
	if (READ_ONCE(xpon->hw_started))
		xpon->regwd_retry = false;
	else if (xpon->regwd_retry)
		xpon_schedule_reconcile(xpon);

	if (reg == XPON_REGISTRATION_OPERATIONAL) {
		xpon->regwd_stuck_s = 0;
		xpon->regwd_limit_s = XPON_REGWD_MIN_S;
	} else if (!READ_ONCE(xpon->hw_started) || los ||
		   reg == XPON_REGISTRATION_EMERGENCY_STOP) {
		xpon->regwd_stuck_s = 0;
	} else {
		xpon->regwd_stuck_s += XPON_REGWD_POLL_S;
	}

	if (xpon->regwd_stuck_s >= xpon->regwd_limit_s) {
		int ret;

		mutex_lock(&xpon->mode_lock);
		/* it may have registered, switched mode, faulted or stopped while we waited */
		spin_lock_irqsave(&xpon->state_lock, flags);
		reg = xpon->state.registration;
		los = xpon->state.los;
		spin_unlock_irqrestore(&xpon->state_lock, flags);
		xpon->regwd_stuck_s = 0;
		if (!xpon->hw_started || READ_ONCE(xpon->unregistering) || los ||
		    !xpon_mode_is_itu(xpon) ||
		    READ_ONCE(xpon->state.rogue_onu) ||
		    reg == XPON_REGISTRATION_OPERATIONAL ||
		    reg == XPON_REGISTRATION_EMERGENCY_STOP) {
			mutex_unlock(&xpon->mode_lock);
			goto again;
		}

		dev_warn(xpon->parent,
			 "xpon%u: light but no registration for %u s (state %u), restarting the PON (restart %u)\n",
			 xpon->id, xpon->regwd_limit_s, reg,
			 xpon->regwd_restarts + 1);
		xpon->regwd_limit_s = min(xpon->regwd_limit_s * 2,
					  (unsigned int)XPON_REGWD_MAX_S);
		xpon->regwd_restarts++;

		xpon_hw_stop_locked(xpon);
		ret = xpon_hw_start_locked(xpon);
		if (ret == -EPERM) {
			dev_warn(xpon->parent,
				 "xpon%u: PON restart blocked (%d), stopping retries\n",
				 xpon->id, ret);
			xpon->regwd_retry = false;
		} else if (ret) {
			dev_err(xpon->parent,
				"xpon%u: PON restart failed (%d), retrying every %u s\n",
				xpon->id, ret, XPON_REGWD_POLL_S);
			xpon->regwd_retry = true;
		}
		mutex_unlock(&xpon->mode_lock);

		xpon_schedule_reconcile(xpon);
		xpon_sync_netdev_state(xpon);
		xpon_queue_event(xpon, XPON_EVENT_READINESS |
				 XPON_EVENT_REGISTRATION | XPON_EVENT_CARRIER);
	}

again:
	if (!READ_ONCE(xpon->unregistering))
		schedule_delayed_work(&xpon->regwd_work,
				      XPON_REGWD_POLL_S * HZ);
}

static void xpon_dying_gasp_work(struct work_struct *work)
{
	struct xpon_device *xpon =
		container_of(work, struct xpon_device, dying_gasp_work);

	if (READ_ONCE(xpon->unregistering) || !READ_ONCE(xpon->cfg.dying_gasp))
		return;

	if (xpon_mode_is_itu(xpon))
		xpon_omci_send_dying_gasp(xpon);
	else if (xpon_mode_is_ieee(xpon))
		xpon_oam_send_dying_gasp(xpon);

	if (xpon->ops->send_dying_gasp)
		xpon->ops->send_dying_gasp(xpon);
	/* after the frames, so the log never delays them */
	dev_warn(xpon->parent, "xpon%u: dying-gasp interrupt\n", xpon->id);
}

void xpon_report_dying_gasp(struct xpon_device *xpon)
{
	if (!xpon || READ_ONCE(xpon->unregistering) ||
	    !READ_ONCE(xpon->cfg.dying_gasp))
		return;

	/*
	 * Send GPON PLOAM Dying Gasp immediately from hardirq context while
	 * bulk capacitors still hold power; defer OMCI/OAM frames (which
	 * allocate skbs and take mutex/BH locks) to the high-priority WQ.
	 */
	if (xpon_mode_is_itu(xpon))
		xpon_ploam_gpon_notify_dying_gasp(xpon);

	queue_work(system_highpri_wq, &xpon->dying_gasp_work);
}
EXPORT_SYMBOL_GPL(xpon_report_dying_gasp);

void xpon_report_alarms(struct xpon_device *xpon, u32 alarms, u32 mask)
{
	unsigned long flags;
	u32 prev, next;

	if (!xpon || READ_ONCE(xpon->unregistering))
		return;

	spin_lock_irqsave(&xpon->state_lock, flags);
	prev = xpon->state.gpon_alarms;
	next = (prev & ~mask) | (alarms & mask);
	xpon->state.gpon_alarms = next;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (prev != next)
		xpon_queue_event(xpon, XPON_EVENT_ALARM);
}
EXPORT_SYMBOL_GPL(xpon_report_alarms);

void xpon_report_rogue_onu(struct xpon_device *xpon, bool rogue)
{
	struct xpon_phy *phy;
	struct bob_device *bob;
	unsigned long flags;
	bool changed;

	if (!xpon || READ_ONCE(xpon->unregistering))
		return;

	mutex_lock(&xpon->mode_lock);
	phy = xpon_get_phy_ref(xpon);
	bob = xpon_get_active_bob_ref(xpon);

	spin_lock_irqsave(&xpon->state_lock, flags);
	changed = xpon->state.rogue_onu != rogue;
	xpon->state.rogue_onu = rogue;
	if (rogue) {
		xpon->state.gpon_alarms |= XPON_GPON_ALARM_ROGUE;
		xpon->state.readiness = XPON_HW_FAULTED;
	} else {
		xpon->state.gpon_alarms &= ~XPON_GPON_ALARM_ROGUE;
	}
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	/*
	 * Notify PLOAM FSM before silencing PHY/BoB TX so GPON O5 can transmit
	 * its PEE indication while the transmitter is still enabled.
	 */
	if (changed && xpon_mode_is_itu(xpon))
		xpon_ploam_set_rogue(xpon, rogue);

	if (rogue) {
		if (phy)
			xpon_phy_set_tx_enable(phy, false);
		if (bob)
			bob_tx_enable(bob, false);
	}

	xpon_phy_put(phy);
	bob_put(bob);
	mutex_unlock(&xpon->mode_lock);

	if (rogue && changed)
		dev_err(xpon->parent,
			"xpon%u: rogue ONU detected, TX disabled and reactivation blocked\n",
			xpon->id);

	xpon_schedule_reconcile(xpon);
	xpon_queue_event(xpon, XPON_EVENT_OPTICAL | XPON_EVENT_ALARM |
			       XPON_EVENT_READINESS);
}
EXPORT_SYMBOL_GPL(xpon_report_rogue_onu);

int xpon_clear_rogue_onu(struct xpon_device *xpon)
{
	struct bob_device *bob;
	struct bob_state bs = {};
	enum xpon_hw_readiness next_r;
	unsigned long flags;
	bool was_rogue;
	int ret;

	if (!xpon)
		return -EINVAL;

	mutex_lock(&xpon->mode_lock);
	if (READ_ONCE(xpon->unregistering)) {
		mutex_unlock(&xpon->mode_lock);
		return -ENODEV;
	}

	was_rogue = READ_ONCE(xpon->state.rogue_onu);
	if (was_rogue && xpon->hw_started)
		xpon_hw_stop_locked(xpon);

	bob = xpon_get_active_bob_ref(xpon);
	if (bob) {
		ret = bob_get_state(bob, &bs);
		if (!ret && (bs.valid & BOB_STATE_F_ROGUE_ONU) && bs.rogue_onu) {
			ret = bob_tx_rearm(bob);
			if (ret && ret != -EOPNOTSUPP) {
				bob_put(bob);
				mutex_unlock(&xpon->mode_lock);
				return ret;
			}
			memset(&bs, 0, sizeof(bs));
			ret = bob_get_state(bob, &bs);
			if (!ret && (bs.valid & BOB_STATE_F_ROGUE_ONU) &&
			    bs.rogue_onu) {
				bob_put(bob);
				mutex_unlock(&xpon->mode_lock);
				return -EBUSY;
			}
		}
		bob_put(bob);
	}

	spin_lock_irqsave(&xpon->state_lock, flags);
	xpon->state.rogue_onu = false;
	xpon->state.gpon_alarms &= ~XPON_GPON_ALARM_ROGUE;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	next_r = xpon_compute_readiness_locked(xpon);
	spin_lock_irqsave(&xpon->state_lock, flags);
	xpon->state.readiness = next_r;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	xpon_ploam_set_rogue(xpon, false);
	mutex_unlock(&xpon->mode_lock);

	if (was_rogue)
		dev_info(xpon->parent,
			 "xpon%u: rogue ONU fault cleared, scheduling recovery\n",
			 xpon->id);

	xpon_schedule_reconcile(xpon);
	xpon_queue_event(xpon, XPON_EVENT_OPTICAL | XPON_EVENT_ALARM |
			       XPON_EVENT_READINESS);
	return 0;
}

void xpon_report_reboot(struct xpon_device *xpon, u8 image, u8 depth)
{
	unsigned long flags;

	if (!xpon || READ_ONCE(xpon->unregistering))
		return;

	spin_lock_irqsave(&xpon->state_lock, flags);
	xpon->reboot_image = image;
	xpon->reboot_depth = depth;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	xpon_queue_event(xpon, XPON_EVENT_REBOOT);
}
EXPORT_SYMBOL_GPL(xpon_report_reboot);

int xpon_set_tod(struct xpon_device *xpon, const struct xpon_tod *tod)
{
	if (!xpon || !tod || tod->nanoseconds >= NSEC_PER_SEC)
		return -EINVAL;
	if (!xpon->ops->set_tod)
		return -EOPNOTSUPP;

	return xpon->ops->set_tod(xpon, tod);
}
EXPORT_SYMBOL_GPL(xpon_set_tod);

int xpon_tcont_set_qos(struct xpon_device *xpon, const struct xpon_tcont_qos *qos)
{
	if (!xpon || !qos)
		return -EINVAL;
	if (xpon->ops->set_tcont_qos)
		return xpon->ops->set_tcont_qos(xpon, qos);
	if (xpon->netlink && xpon->netlink->ops->set_tcont_qos)
		return xpon->netlink->ops->set_tcont_qos(xpon->netlink->netdev,
							 qos);
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(xpon_tcont_set_qos);

int xpon_set_tcont_qos(struct xpon_device *xpon, const struct xpon_tcont_qos *qos)
{
	return xpon_tcont_set_qos(xpon, qos);
}
EXPORT_SYMBOL_GPL(xpon_set_tcont_qos);

int xpon_set_tcont_trtcm(struct xpon_device *xpon,
			 const struct xpon_tcont_trtcm *trtcm)
{
	if (!xpon || !trtcm)
		return -EINVAL;
	if (xpon->ops->set_tcont_trtcm)
		return xpon->ops->set_tcont_trtcm(xpon, trtcm);
	if (xpon->netlink && xpon->netlink->ops->set_tcont_trtcm)
		return xpon->netlink->ops->set_tcont_trtcm(xpon->netlink->netdev,
							   trtcm);
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(xpon_set_tcont_trtcm);

int xpon_set_broadcast_key(struct xpon_device *xpon, u8 key_index,
			   const u8 *key, size_t len, bool valid)
{
	if (!xpon)
		return -EINVAL;
	if (!xpon->ops->set_broadcast_key)
		return -EOPNOTSUPP;
	return xpon->ops->set_broadcast_key(xpon, key_index, key, len, valid);
}
EXPORT_SYMBOL_GPL(xpon_set_broadcast_key);

int xpon_queue_set_drop(struct xpon_device *xpon,
			const struct xpon_queue_drop_cfg *cfg)
{
	if (!xpon || !cfg)
		return -EINVAL;
	if (xpon->ops->set_queue_drop)
		return xpon->ops->set_queue_drop(xpon, cfg);
	if (xpon->netlink && xpon->netlink->ops->set_queue_drop)
		return xpon->netlink->ops->set_queue_drop(xpon->netlink->netdev,
							  cfg);
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(xpon_queue_set_drop);

void xpon_report_event(struct xpon_device *xpon, u32 events)
{
	xpon_queue_event(xpon, events);
}
EXPORT_SYMBOL_GPL(xpon_report_event);

struct xpon_device *xpon_device_alloc(struct device *parent,
				      const struct xpon_mac_desc *desc,
				      const struct xpon_mac_ops *ops,
				      void *priv)
{
	struct xpon_device *xpon;
	int id;

	if (!parent || !desc || !desc->name || !desc->modes ||
	    !desc->num_modes || !ops)
		return ERR_PTR(-EINVAL);

	xpon = kzalloc(sizeof(*xpon), GFP_KERNEL);
	if (!xpon)
		return ERR_PTR(-ENOMEM);

	id = ida_alloc(&xpon_ida, GFP_KERNEL);
	if (id < 0) {
		kfree(xpon);
		return ERR_PTR(id);
	}

	INIT_LIST_HEAD(&xpon->list);
	kref_init(&xpon->ref);
	xpon->id = id;
	xpon->parent = parent;
	xpon->fwnode = dev_fwnode(parent);
	xpon->desc = desc;
	xpon->ops = ops;
	xpon->priv = priv;

	mutex_init(&xpon->mode_lock);
	mutex_init(&xpon->prov_lock);
	spin_lock_init(&xpon->state_lock);
	xa_init(&xpon->tconts);
	xa_init(&xpon->gems);
	xa_init(&xpon->rules);
	xa_init(&xpon->endpoints);
	xa_init(&xpon->rx_endpoints);
	BLOCKING_INIT_NOTIFIER_HEAD(&xpon->notifier);

	INIT_WORK(&xpon->reconcile_work, xpon_reconcile_work);
	INIT_WORK(&xpon->notify_work, xpon_notify_work);
	INIT_WORK(&xpon->dying_gasp_work, xpon_dying_gasp_work);
	INIT_DELAYED_WORK(&xpon->regwd_work, xpon_regwd_work);

	xpon->state.mode = desc->modes[0];
	xpon->mode_selected = true;
	xpon->state.readiness = XPON_HW_WAIT_NETDEV;
	xpon->state.los = true;

	xpon_config_init(xpon);
	xpon_ploam_init(xpon);
	return xpon;
}
EXPORT_SYMBOL_GPL(xpon_device_alloc);

void xpon_device_set_fwnode(struct xpon_device *xpon,
			    struct fwnode_handle *fwnode)
{
	if (!xpon || xpon->registered)
		return;
	xpon->fwnode = fwnode;
}
EXPORT_SYMBOL_GPL(xpon_device_set_fwnode);

int xpon_device_register(struct xpon_device *xpon)
{
	int ret;

	if (!xpon || xpon->registered)
		return -EINVAL;

	xpon_config_load_fw(xpon);

	ret = xpon_unis_init(xpon);
	if (ret)
		return ret;

	ret = xpon_omci_init(xpon);
	if (ret)
		goto err_unis;

	ret = xpon_oam_init(xpon);
	if (ret)
		goto err_omci;

	ret = xpon_sysfs_register(xpon);
	if (ret)
		goto err_oam;

	mutex_lock(&xpon_list_lock);
	list_add_tail(&xpon->list, &xpon_devices);
	xpon->registered = true;
	mutex_unlock(&xpon_list_lock);

	/* Bind companions asynchronously — never fail MAC probe if absent */
	xpon_leds_try_bind(xpon);
	xpon_netdev_bind_device(xpon);
	xpon_phy_bind_init(xpon);
	xpon_optical_init(xpon);
	xpon_schedule_reconcile(xpon);
	schedule_delayed_work(&xpon->regwd_work, XPON_REGWD_POLL_S * HZ);

	dev_info(xpon->parent, "xpon%u (%s) registered\n",
		 xpon->id, xpon->desc->name);
	return 0;

err_oam:
	xpon_oam_cleanup(xpon);
err_omci:
	xpon_omci_cleanup(xpon);
err_unis:
	xpon_unis_cleanup(xpon);
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_device_register);

void xpon_device_unregister(struct xpon_device *xpon)
{
	if (!xpon || !xpon->registered)
		return;

	WRITE_ONCE(xpon->unregistering, true);

	mutex_lock(&xpon_list_lock);
	list_del_init(&xpon->list);
	xpon->registered = false;
	mutex_unlock(&xpon_list_lock);

	/* first, as it queues reconcile_work */
	cancel_delayed_work_sync(&xpon->regwd_work);
	cancel_work_sync(&xpon->reconcile_work);
	cancel_work_sync(&xpon->dying_gasp_work);

	if (xpon->phy_sub) {
		xpon_phy_unsubscribe(xpon->phy_sub);
		xpon->phy_sub = NULL;
	}
	fwnode_handle_put(xpon->phy_fwnode);
	xpon->phy_fwnode = NULL;

	mutex_lock(&xpon->mode_lock);
	xpon_hw_stop_locked(xpon);
	if (xpon->phy) {
		struct xpon_phy *old;
		unsigned long flags;

		spin_lock_irqsave(&xpon->state_lock, flags);
		old = xpon->phy;
		xpon->phy = NULL;
		spin_unlock_irqrestore(&xpon->state_lock, flags);
		xpon_phy_put(old);
	}
	mutex_unlock(&xpon->mode_lock);

	xpon_optical_cleanup(xpon);
	xpon_netdev_unbind_device(xpon);
	xpon_endpoints_cleanup(xpon);
	xpon_rules_cleanup(xpon);
	xpon_oam_cleanup(xpon);
	xpon_omci_cleanup(xpon);
	xpon_ploam_cleanup(xpon);
	xpon_unis_cleanup(xpon);
	cancel_work_sync(&xpon->notify_work);
	xpon_leds_cleanup(xpon);
	xpon_sysfs_unregister(xpon);
	xpon_status_clear_tables(xpon);
}
EXPORT_SYMBOL_GPL(xpon_device_unregister);

void xpon_device_free(struct xpon_device *xpon)
{
	if (xpon)
		xpon_device_put(xpon);
}
EXPORT_SYMBOL_GPL(xpon_device_free);

int xpon_device_set_leds(struct xpon_device *xpon,
			 struct led_classdev *pon, struct led_classdev *los,
			 struct led_classdev *fiber)
{
	if (!xpon)
		return -EINVAL;
	xpon->pon_led = pon;
	xpon->los_led = los;
	xpon->fiber_led = fiber;
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_device_set_leds);

void *xpon_device_priv(struct xpon_device *xpon)
{
	return xpon ? xpon->priv : NULL;
}
EXPORT_SYMBOL_GPL(xpon_device_priv);

struct device *xpon_device_dev(struct xpon_device *xpon)
{
	return xpon ? xpon->class_dev : NULL;
}
EXPORT_SYMBOL_GPL(xpon_device_dev);

struct net_device *xpon_device_netdev(struct xpon_device *xpon)
{
	return (xpon && xpon->netlink) ? xpon->netlink->netdev : NULL;
}
EXPORT_SYMBOL_GPL(xpon_device_netdev);

struct xpon_phy *xpon_device_phy(struct xpon_device *xpon)
{
	return xpon ? READ_ONCE(xpon->phy) : NULL;
}
EXPORT_SYMBOL_GPL(xpon_device_phy);

struct bob_device *xpon_device_bob(struct xpon_device *xpon)
{
	return xpon ? xpon_active_bob(xpon) : NULL;
}
EXPORT_SYMBOL_GPL(xpon_device_bob);

void xpon_device_get_mode(struct xpon_device *xpon,
			  struct xpon_link_mode *mode)
{
	unsigned long flags;

	if (!xpon || !mode)
		return;
	spin_lock_irqsave(&xpon->state_lock, flags);
	*mode = xpon->state.mode;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
}
EXPORT_SYMBOL_GPL(xpon_device_get_mode);

void xpon_device_get_identity(struct xpon_device *xpon,
			      struct xpon_identity *id)
{
	if (!xpon || !id)
		return;
	mutex_lock(&xpon->cfg_lock);
	*id = xpon->cfg.id;
	mutex_unlock(&xpon->cfg_lock);
}
EXPORT_SYMBOL_GPL(xpon_device_get_identity);

static int __init xpon_subsys_init(void)
{
	int ret;

	ret = xpon_sysfs_init();
	if (ret)
		return ret;

	ret = xpon_genl_init();
	if (ret) {
		xpon_sysfs_exit();
		return ret;
	}

	return 0;
}

static void __exit xpon_subsys_exit(void)
{
	xpon_genl_exit();
	xpon_sysfs_exit();
}

subsys_initcall(xpon_subsys_init);
module_exit(xpon_subsys_exit);

MODULE_DESCRIPTION("Generic xPON subsystem");
MODULE_LICENSE("GPL");
