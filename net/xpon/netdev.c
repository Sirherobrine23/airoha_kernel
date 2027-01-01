// SPDX-License-Identifier: GPL-2.0-only
/*
 * Asynchronous net_device attachment, RFC 2863 carrier/dormant status
 * reporting and ethtool integration for net/xpon.
 */

#include <linux/bob.h>
#include <linux/ethtool.h>
#include <linux/netdevice.h>
#include <linux/property.h>
#include <linux/slab.h>

#include "internal.h"

static DEFINE_MUTEX(xpon_netlinks_lock);
static LIST_HEAD(xpon_netlinks);

static void xpon_netlink_release(struct kref *ref)
{
	struct xpon_netdev_link *link =
		container_of(ref, struct xpon_netdev_link, ref);

	fwnode_handle_put(link->xpon_fwnode);
	dev_put(link->netdev);
	kfree_rcu(link, rcu);
}

static void xpon_netlink_bind_pair(struct xpon_device *xpon,
				   struct xpon_netdev_link *link)
{
	mutex_lock(&xpon->mode_lock);
	if (!READ_ONCE(xpon->unregistering) && !rcu_access_pointer(xpon->netlink) &&
	    !link->xpon) {
		kref_get(&link->ref);
		WRITE_ONCE(link->xpon, xpon);
		rcu_assign_pointer(xpon->netlink, link);
		xpon_sysfs_refresh_links(xpon);
	}
	mutex_unlock(&xpon->mode_lock);

	xpon_config_refresh_from_netdev(xpon);
	xpon_schedule_reconcile(xpon);
	xpon_queue_event(xpon, XPON_EVENT_READINESS);
}

void xpon_netdev_bind_device(struct xpon_device *xpon)
{
	struct fwnode_handle *fwnode = xpon_fwnode(xpon);
	struct xpon_netdev_link *link, *match = NULL;

	if (!fwnode)
		return;

	mutex_lock(&xpon_netlinks_lock);
	list_for_each_entry(link, &xpon_netlinks, list) {
		if (!link->xpon && link->xpon_fwnode == fwnode) {
			kref_get(&link->ref);
			match = link;
			break;
		}
	}
	mutex_unlock(&xpon_netlinks_lock);

	if (match) {
		xpon_netlink_bind_pair(xpon, match);
		kref_put(&match->ref, xpon_netlink_release);
	}
}

void xpon_netdev_unbind_device(struct xpon_device *xpon)
{
	struct xpon_netdev_link *link;

	mutex_lock(&xpon_netlinks_lock);
	mutex_lock(&xpon->mode_lock);
	link = rcu_dereference_protected(xpon->netlink,
					 lockdep_is_held(&xpon->mode_lock));
	if (link) {
		rcu_assign_pointer(xpon->netlink, NULL);
		WRITE_ONCE(link->xpon, NULL);
	}
	mutex_unlock(&xpon->mode_lock);
	mutex_unlock(&xpon_netlinks_lock);

	if (link) {
		synchronize_rcu();
		netif_carrier_off(link->netdev);
		netif_dormant_off(link->netdev);
		kref_put(&link->ref, xpon_netlink_release);
	}
}

struct xpon_netdev_link *xpon_netdev_get_link(struct xpon_device *xpon)
{
	struct xpon_netdev_link *link;

	if (!xpon)
		return NULL;
	rcu_read_lock();
	link = rcu_dereference(xpon->netlink);
	if (link && !kref_get_unless_zero(&link->ref))
		link = NULL;
	rcu_read_unlock();
	return link;
}

void xpon_netdev_put_link(struct xpon_netdev_link *link)
{
	if (link)
		kref_put(&link->ref, xpon_netlink_release);
}

struct xpon_netdev_link *
xpon_netdev_attach_fwnode(struct fwnode_handle *xpon_fwnode,
			  struct net_device *netdev,
			  const struct xpon_netdev_ops *ops,
			  void *priv)
{
	struct xpon_netdev_link *link;
	struct xpon_device *xpon;

	if (!xpon_fwnode || !netdev || !ops)
		return ERR_PTR(-EINVAL);

	link = kzalloc(sizeof(*link), GFP_KERNEL);
	if (!link)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&link->list);
	kref_init(&link->ref);
	link->xpon_fwnode = fwnode_handle_get(xpon_fwnode);
	link->netdev = netdev;
	dev_hold(netdev);
	link->ops = ops;
	link->priv = priv;

	netif_carrier_off(netdev);
	netif_dormant_off(netdev);

	mutex_lock(&xpon_netlinks_lock);
	list_add_tail(&link->list, &xpon_netlinks);
	mutex_unlock(&xpon_netlinks_lock);

	/* Bind immediately if the xPON MAC device is already registered */
	xpon = xpon_find_by_fwnode(xpon_fwnode);
	if (xpon) {
		xpon_netlink_bind_pair(xpon, link);
		xpon_device_put(xpon);
	}

	return link;
}
EXPORT_SYMBOL_GPL(xpon_netdev_attach_fwnode);

void xpon_netdev_detach(struct xpon_netdev_link *link)
{
	struct xpon_device *xpon;

	if (IS_ERR_OR_NULL(link))
		return;

	mutex_lock(&xpon_netlinks_lock);
	list_del_init(&link->list);
	xpon = link->xpon;
	if (xpon)
		xpon_device_get(xpon);
	mutex_unlock(&xpon_netlinks_lock);

	if (xpon) {
		xpon_netdev_unbind_device(xpon);
		xpon_schedule_reconcile(xpon);
		xpon_device_put(xpon);
	}

	kref_put(&link->ref, xpon_netlink_release);
}
EXPORT_SYMBOL_GPL(xpon_netdev_detach);

int xpon_netdev_open(struct xpon_netdev_link *link)
{
	struct xpon_device *xpon;

	if (IS_ERR_OR_NULL(link))
		return 0;

	WRITE_ONCE(link->admin_up, true);
	xpon = READ_ONCE(link->xpon);
	if (xpon) {
		xpon_netdev_update_carrier(xpon);
		xpon_schedule_reconcile(xpon);
	} else {
		netif_carrier_off(link->netdev);
	}
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_netdev_open);

void xpon_netdev_stop(struct xpon_netdev_link *link)
{
	struct xpon_device *xpon;

	if (IS_ERR_OR_NULL(link))
		return;

	WRITE_ONCE(link->admin_up, false);
	netif_carrier_off(link->netdev);
	netif_dormant_off(link->netdev);

	xpon = READ_ONCE(link->xpon);
	if (xpon)
		xpon_schedule_reconcile(xpon);
}
EXPORT_SYMBOL_GPL(xpon_netdev_stop);

void xpon_netdev_update_carrier(struct xpon_device *xpon)
{
	struct xpon_netdev_link *link;
	struct xpon_state st;
	unsigned long flags;

	link = xpon_netdev_get_link(xpon);
	if (!link || !link->netdev) {
		xpon_netdev_put_link(link);
		return;
	}

	spin_lock_irqsave(&xpon->state_lock, flags);
	st = xpon->state;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (!st.carrier || st.dormant) {
		netif_carrier_off(link->netdev);
		netif_dormant_off(link->netdev);
	} else {
		netif_dormant_off(link->netdev);
		netif_carrier_on(link->netdev);
	}
	xpon_netdev_put_link(link);
}

static unsigned int xpon_llid_limit(const struct xpon_device *xpon)
{
	return min_t(unsigned int, xpon->limits.max_llids, XPON_MAX_LLIDS_SW);
}

bool xpon_netdev_llid_registered(struct xpon_netdev_link *link, u8 channel)
{
	struct xpon_device *xpon;
	unsigned int i, limit;

	if (IS_ERR_OR_NULL(link))
		return false;
	xpon = READ_ONCE(link->xpon);
	if (!xpon || READ_ONCE(xpon->unregistering))
		return false;
	limit = xpon_llid_limit(xpon);
	for (i = 0; i < limit; i++) {
		struct xpon_llid_info *llid = &xpon->llids[i];

		if (smp_load_acquire(&llid->state) == XPON_LINK_REGISTERED &&
		    READ_ONCE(llid->hw_channel) == channel)
			return true;
	}
	return false;
}
EXPORT_SYMBOL_GPL(xpon_netdev_llid_registered);

int xpon_netdev_ctrl_xmit(struct xpon_device *xpon, struct sk_buff *skb,
			  u16 port_id, u8 channel, u32 flags)
{
	struct xpon_netdev_link *link = xpon_netdev_get_link(xpon);
	int ret;

	if (!link || !link->ops->ctrl_xmit) {
		xpon_netdev_put_link(link);
		dev_kfree_skb_any(skb);
		return -ENODEV;
	}
	if (flags & XPON_CTRL_F_OAM) {
		struct xpon_llid_info *llid;

		if (!port_id || port_id > xpon_llid_limit(xpon))
			goto bad_link;
		llid = &xpon->llids[port_id - 1];
		if (smp_load_acquire(&llid->state) != XPON_LINK_REGISTERED)
			goto bad_link;
		channel = READ_ONCE(llid->hw_channel);
		/* IEEE descriptors select the LLID by channel, not the GEM field. */
		port_id = 0;
	}
	ret = link->ops->ctrl_xmit(link->netdev, skb, port_id, channel, flags);
	xpon_netdev_put_link(link);
	return ret;
bad_link:
	xpon_netdev_put_link(link);
	dev_kfree_skb_any(skb);
	return -ENOLINK;
}

bool xpon_netdev_rx_ctrl(struct xpon_netdev_link *link, struct sk_buff *skb,
			 u16 port_id, u8 channel, u32 flags)
{
	struct xpon_device *xpon;

	if (IS_ERR_OR_NULL(link) || !skb)
		return false;

	xpon = READ_ONCE(link->xpon);
	if (!xpon || READ_ONCE(xpon->unregistering))
		return false;

	if (!(flags & (XPON_CTRL_F_OMCI | XPON_CTRL_F_OAM)))
		flags |= xpon_mode_is_ieee(xpon) ? XPON_CTRL_F_OAM :
						   XPON_CTRL_F_OMCI;

	if (flags & XPON_CTRL_F_OMCI) {
		xpon_ctrl_rx(&xpon->omci_chan, skb, port_id, flags);
		return true;
	}
	if (flags & XPON_CTRL_F_OAM) {
		unsigned int i, limit = xpon_llid_limit(xpon);

		/* The descriptor contains a hardware channel, not a local link ID. */
		for (i = 0; i < limit; i++) {
			struct xpon_llid_info *llid = &xpon->llids[i];

			if (smp_load_acquire(&llid->state) == XPON_LINK_REGISTERED &&
			    READ_ONCE(llid->hw_channel) == channel) {
				port_id = i + 1;
				break;
			}
		}
		if (i == limit) {
			dev_kfree_skb_any(skb);
			return true;
		}
		xpon_ctrl_rx(&xpon->oam_chan, skb, port_id, flags);
		return true;
	}
	return false;
}
EXPORT_SYMBOL_GPL(xpon_netdev_rx_ctrl);

bool xpon_netdev_rx_data(struct xpon_netdev_link *link, struct sk_buff *skb,
			 u16 wire_id, u8 channel)
{
	struct xpon_device *xpon;
	u8 ep_type;

	if (IS_ERR_OR_NULL(link) || !skb)
		return false;

	xpon = READ_ONCE(link->xpon);
	if (!xpon || READ_ONCE(xpon->unregistering))
		return false;

	ep_type = xpon_mode_is_ieee(xpon) ? XPON_ENDPOINT_LLID :
					    XPON_ENDPOINT_GEM;
	if (ep_type == XPON_ENDPOINT_LLID) {
		unsigned int i, limit = xpon_llid_limit(xpon);

		for (i = 0; i < limit; i++) {
			struct xpon_llid_info *llid = &xpon->llids[i];

			if (smp_load_acquire(&llid->state) == XPON_LINK_REGISTERED &&
			    READ_ONCE(llid->hw_channel) == channel) {
				/* Use the stable local ID across OLT LLID reassignment. */
				wire_id = i + 1;
				break;
			}
		}
		if (i == limit) {
			dev_kfree_skb_any(skb);
			return true;
		}
	}
	return xpon_endpoint_deliver(xpon, ep_type, wire_id, skb);
}
EXPORT_SYMBOL_GPL(xpon_netdev_rx_data);

int xpon_netdev_sw_tx(struct xpon_netdev_link *link, struct sk_buff *skb,
		      struct xpon_pkt_ctx *ctx, struct xpon_vlan_undo *undo)
{
	struct xpon_device *xpon;
	int ret = 0;

	if (IS_ERR_OR_NULL(link) || !skb || !ctx)
		return 0;

	rcu_read_lock();
	xpon = READ_ONCE(link->xpon);
	if (xpon && !READ_ONCE(xpon->unregistering)) {
		if (!ctx->dir)
			ctx->dir = XPON_UAPI_RULE_UPSTREAM;
		ret = xpon_vlan_sw_tx(xpon, skb, ctx, undo);
	}
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_netdev_sw_tx);

int xpon_netdev_sw_rx(struct xpon_netdev_link *link, struct sk_buff *skb,
		      struct xpon_pkt_ctx *ctx)
{
	struct xpon_device *xpon;
	int ret = 0;

	if (IS_ERR_OR_NULL(link) || !skb || !ctx)
		return 0;

	rcu_read_lock();
	xpon = READ_ONCE(link->xpon);
	if (xpon && !READ_ONCE(xpon->unregistering)) {
		if (!ctx->dir)
			ctx->dir = XPON_UAPI_RULE_DOWNSTREAM;
		ret = xpon_vlan_sw_rx(xpon, skb, ctx);
	}
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_netdev_sw_rx);

int xpon_ethtool_get_link_ksettings(struct xpon_netdev_link *link,
				    struct ethtool_link_ksettings *cmd)
{
	struct xpon_device *xpon;
	struct xpon_state st;
	unsigned long flags;

	if (IS_ERR_OR_NULL(link) || !cmd)
		return -EINVAL;

	memset(&cmd->base, 0, sizeof(cmd->base));
	cmd->base.port = PORT_FIBRE;
	cmd->base.duplex = DUPLEX_FULL;
	cmd->base.autoneg = AUTONEG_DISABLE;
	cmd->base.speed = SPEED_UNKNOWN;

	xpon = READ_ONCE(link->xpon);
	if (!xpon)
		return 0;

	spin_lock_irqsave(&xpon->state_lock, flags);
	st = xpon->state;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (st.carrier && st.mode.rx_rate_mbps) {
		if (st.mode.rx_rate_mbps >= 50000)
			cmd->base.speed = SPEED_50000;
		else if (st.mode.rx_rate_mbps >= 25000)
			cmd->base.speed = SPEED_25000;
		else if (st.mode.rx_rate_mbps >= 9900)
			cmd->base.speed = SPEED_10000;
		else if (st.mode.rx_rate_mbps >= 2400)
			cmd->base.speed = SPEED_2500;
		else
			cmd->base.speed = SPEED_1000;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(xpon_ethtool_get_link_ksettings);

int xpon_ethtool_get_link_ext_state(struct xpon_netdev_link *link,
				    struct ethtool_link_ext_state_info *info)
{
	struct xpon_device *xpon;
	struct xpon_state st;
	unsigned long flags;

	if (IS_ERR_OR_NULL(link) || !info)
		return -EINVAL;

	xpon = READ_ONCE(link->xpon);
	if (!xpon) {
		info->link_ext_state = ETHTOOL_LINK_EXT_STATE_LINK_LOGICAL_MISMATCH;
		return 0;
	}

	spin_lock_irqsave(&xpon->state_lock, flags);
	st = xpon->state;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (st.carrier && !st.dormant)
		return -ENODATA;

	switch (st.readiness) {
	case XPON_HW_WAIT_NETDEV:
	case XPON_HW_WAIT_PHY:
	case XPON_HW_WAIT_OPTICAL:
	case XPON_HW_CALIBRATING:
		info->link_ext_state = ETHTOOL_LINK_EXT_STATE_CALIBRATION_FAILURE;
		return 0;
	case XPON_HW_READY:
		return -ENODATA;
	case XPON_HW_FAULTED:
		info->link_ext_state = ETHTOOL_LINK_EXT_STATE_LINK_TRAINING_FAILURE;
		return 0;
	case XPON_HW_ACTIVE:
		if (st.los)
			info->link_ext_state = ETHTOOL_LINK_EXT_STATE_NO_CABLE;
		else if (st.registration == XPON_REGISTRATION_EMERGENCY_STOP)
			info->link_ext_state = ETHTOOL_LINK_EXT_STATE_MODULE;
		else
			info->link_ext_state = ETHTOOL_LINK_EXT_STATE_AUTONEG;
		return 0;
	}

	return -ENODATA;
}
EXPORT_SYMBOL_GPL(xpon_ethtool_get_link_ext_state);

int xpon_ethtool_get_module_info(struct xpon_netdev_link *link,
				 struct ethtool_modinfo *modinfo)
{
	struct xpon_device *xpon;
	struct bob_device *bob;

	if (IS_ERR_OR_NULL(link) || !modinfo)
		return -EINVAL;

	xpon = READ_ONCE(link->xpon);
	bob = xpon ? xpon_active_bob(xpon) : NULL;
	if (!bob || !(bob_get_desc(bob)->capabilities & BOB_CAP_EEPROM_PAGE))
		return -EOPNOTSUPP;

	modinfo->type = ETH_MODULE_SFF_8472;
	modinfo->eeprom_len = ETH_MODULE_SFF_8472_LEN;
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_ethtool_get_module_info);

int xpon_ethtool_get_module_eeprom_by_page(struct xpon_netdev_link *link,
					   const struct ethtool_module_eeprom *page,
					   struct netlink_ext_ack *extack)
{
	struct xpon_device *xpon;
	struct bob_device *bob;
	int ret;

	if (IS_ERR_OR_NULL(link) || !page)
		return -EINVAL;

	xpon = READ_ONCE(link->xpon);
	bob = xpon ? xpon_active_bob(xpon) : NULL;
	if (!bob)
		return -EOPNOTSUPP;

	ret = bob_read_page(bob, page->i2c_address, page->page,
			    page->offset, page->data, page->length);
	return ret ? ret : page->length;
}
EXPORT_SYMBOL_GPL(xpon_ethtool_get_module_eeprom_by_page);
