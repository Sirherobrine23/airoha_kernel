// SPDX-License-Identifier: GPL-2.0-only
/* Logical Ethernet endpoints bound to GEM ports or EPON LLIDs. */

#include <linux/etherdevice.h>
#include <linux/rtnetlink.h>
#include <net/pkt_cls.h>

#include "internal.h"

static unsigned long xpon_ep_rx_key(u8 type, u16 wire_id)
{
	return ((unsigned long)type << 16) | wire_id;
}

static u16 xpon_ep_rx_id(const struct xpon_endpoint_config *cfg)
{
	return cfg->type == XPON_ENDPOINT_LLID ? cfg->link_id : cfg->wire_id;
}

static bool xpon_endpoint_ready(struct xpon_endpoint *ep)
{
	struct xpon_device *xpon = ep->xpon;
	unsigned long flags;
	bool ready;

	spin_lock_irqsave(&xpon->state_lock, flags);
	ready = ep->config.enabled && xpon->state.carrier && !xpon->state.dormant;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (!ready)
		return false;

	if (ep->config.type == XPON_ENDPOINT_LLID) {
		struct xpon_llid_info *l;

		if (!ep->config.link_id || ep->config.link_id > XPON_MAX_LLIDS_SW)
			return false;
		l = &xpon->llids[ep->config.link_id - 1];
		ready = smp_load_acquire(&l->state) == XPON_LINK_REGISTERED;
	}
	return ready;
}

static netdev_tx_t xpon_endpoint_xmit(struct sk_buff *skb,
				      struct net_device *dev)
{
	struct xpon_endpoint *ep = netdev_priv(dev);
	struct xpon_netdev_link *link;
	unsigned int len = skb->len;
	netdev_tx_t ret;

	if (!xpon_endpoint_ready(ep)) {
		dev_kfree_skb_any(skb);
		dev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}

	rcu_read_lock();
	link = rcu_dereference(ep->xpon->netlink);
	if (!link || !link->ops->data_xmit) {
		rcu_read_unlock();
		dev_kfree_skb_any(skb);
		dev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}

	ret = link->ops->data_xmit(link->netdev, skb, &ep->config);
	rcu_read_unlock();
	if (ret == NETDEV_TX_OK)
		dev_sw_netstats_tx_add(dev, 1, len);
	return ret;
}

static int xpon_endpoint_open(struct net_device *dev)
{
	struct xpon_endpoint *ep = netdev_priv(dev);
	struct net_device *lower = xpon_device_netdev(ep->xpon);
	int ret;

	if (lower) {
		ret = dev_open(lower, NULL);
		if (ret)
			return ret;
	}
	if (xpon_endpoint_ready(ep))
		netif_carrier_on(dev);
	else
		netif_carrier_off(dev);
	netif_start_queue(dev);
	return 0;
}

static int xpon_endpoint_stop(struct net_device *dev)
{
	netif_stop_queue(dev);
	return 0;
}

static int xpon_endpoint_setup_tc(struct net_device *dev,
				  enum tc_setup_type type, void *type_data)
{
	struct xpon_endpoint *ep = netdev_priv(dev);
	struct net_device *lower = xpon_device_netdev(ep->xpon);

	if (!lower || !lower->netdev_ops->ndo_setup_tc)
		return -EOPNOTSUPP;
	return lower->netdev_ops->ndo_setup_tc(lower, type, type_data);
}

static const struct net_device_ops xpon_endpoint_ops = {
	.ndo_open = xpon_endpoint_open,
	.ndo_stop = xpon_endpoint_stop,
	.ndo_start_xmit = xpon_endpoint_xmit,
	.ndo_get_stats64 = dev_get_tstats64,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_setup_tc = xpon_endpoint_setup_tc,
};

static void xpon_endpoint_destructor(struct net_device *dev)
{
	struct xpon_endpoint *ep = netdev_priv(dev);

	xpon_device_put(ep->xpon);
}

static void xpon_endpoint_setup(struct net_device *dev)
{
	ether_setup(dev);
	dev->netdev_ops = &xpon_endpoint_ops;
	dev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	dev->needs_free_netdev = true;
	dev->priv_destructor = xpon_endpoint_destructor;
	dev->lltx = true;
	dev->netns_immutable = true;
}

int xpon_endpoint_set(struct xpon_device *xpon,
		      const struct xpon_endpoint_config *cfg)
{
	struct xpon_endpoint_config resolved = *cfg;
	struct xpon_endpoint *ep;
	struct net_device *ndev, *lower;
	char name[IFNAMSIZ];
	unsigned long rx_key;
	int ret;

	ASSERT_RTNL();
	if (!xpon || !cfg || !cfg->id)
		return -EINVAL;

	if (xpon->ops->resolve_endpoint) {
		ret = xpon->ops->resolve_endpoint(xpon, &resolved);
		if (ret)
			return ret;
	}

	rx_key = xpon_ep_rx_key(resolved.type, xpon_ep_rx_id(&resolved));
	ep = xa_load(&xpon->endpoints, resolved.id);
	if (ep) {
		unsigned long old_key =
			xpon_ep_rx_key(ep->config.type, xpon_ep_rx_id(&ep->config));
		struct xpon_endpoint *dup = xa_load(&xpon->rx_endpoints, rx_key);

		if (dup && dup != ep)
			return -EEXIST;
		if (old_key != rx_key)
			xa_erase(&xpon->rx_endpoints, old_key);
		ret = xa_err(xa_store(&xpon->rx_endpoints, rx_key, ep, GFP_KERNEL));
		if (ret) {
			if (old_key != rx_key)
				xa_store(&xpon->rx_endpoints, old_key, ep, GFP_KERNEL);
			return ret;
		}
		ep->config = resolved;
		xpon_endpoints_update_carrier(xpon);
		xpon_queue_event(xpon, XPON_EVENT_ENDPOINT);
		return 0;
	}

	if (xa_load(&xpon->rx_endpoints, rx_key))
		return -EEXIST;

	scnprintf(name, sizeof(name), "pon%u_%s%u", xpon->id,
		  resolved.type == XPON_ENDPOINT_LLID ? "llid" : "gem",
		  xpon_ep_rx_id(&resolved));
	ndev = alloc_netdev(sizeof(*ep), name, NET_NAME_PREDICTABLE,
			    xpon_endpoint_setup);
	if (!ndev)
		return -ENOMEM;

	ep = netdev_priv(ndev);
	ep->xpon = xpon;
	ep->netdev = ndev;
	ep->config = resolved;
	xpon_device_get(xpon);

	lower = xpon_device_netdev(xpon);
	if (lower) {
		eth_hw_addr_set(ndev, lower->dev_addr);
		ndev->mtu = lower->mtu;
	} else {
		eth_hw_addr_random(ndev);
	}

	ret = register_netdevice(ndev);
	if (ret) {
		free_netdev(ndev);
		return ret;
	}

	ret = xa_err(xa_store(&xpon->endpoints, resolved.id, ep, GFP_KERNEL));
	if (ret) {
		unregister_netdevice(ndev);
		return ret;
	}
	ret = xa_err(xa_store(&xpon->rx_endpoints, rx_key, ep, GFP_KERNEL));
	if (ret) {
		xa_erase(&xpon->endpoints, resolved.id);
		unregister_netdevice(ndev);
		return ret;
	}

	/* Link GEM or LLID table entry to this endpoint if present */
	if (resolved.type == XPON_ENDPOINT_GEM) {
		struct xpon_gem_info *gem;

		mutex_lock(&xpon->prov_lock);
		gem = xa_load(&xpon->gems, resolved.wire_id);
		if (gem)
			gem->endpoint_ifindex = ndev->ifindex;
		mutex_unlock(&xpon->prov_lock);
	} else if (resolved.type == XPON_ENDPOINT_LLID &&
		   resolved.link_id && resolved.link_id <= XPON_MAX_LLIDS_SW) {
		mutex_lock(&xpon->prov_lock);
		xpon->llids[resolved.link_id - 1].endpoint_ifindex = ndev->ifindex;
		mutex_unlock(&xpon->prov_lock);
	}

	xpon_endpoints_update_carrier(xpon);
	xpon_queue_event(xpon, XPON_EVENT_ENDPOINT);
	return 0;
}

int xpon_endpoint_delete(struct xpon_device *xpon, u32 id)
{
	struct xpon_endpoint *ep;

	ASSERT_RTNL();
	ep = xa_erase(&xpon->endpoints, id);
	if (!ep)
		return -ENOENT;

	xa_erase(&xpon->rx_endpoints,
		 xpon_ep_rx_key(ep->config.type, xpon_ep_rx_id(&ep->config)));
	synchronize_net();

	if (ep->config.type == XPON_ENDPOINT_GEM) {
		struct xpon_gem_info *gem;

		mutex_lock(&xpon->prov_lock);
		gem = xa_load(&xpon->gems, ep->config.wire_id);
		if (gem)
			gem->endpoint_ifindex = 0;
		mutex_unlock(&xpon->prov_lock);
	} else if (ep->config.type == XPON_ENDPOINT_LLID &&
		   ep->config.link_id && ep->config.link_id <= XPON_MAX_LLIDS_SW) {
		mutex_lock(&xpon->prov_lock);
		xpon->llids[ep->config.link_id - 1].endpoint_ifindex = 0;
		mutex_unlock(&xpon->prov_lock);
	}

	unregister_netdevice(ep->netdev);
	xpon_queue_event(xpon, XPON_EVENT_ENDPOINT);
	return 0;
}

void xpon_endpoints_cleanup(struct xpon_device *xpon)
{
	struct xpon_endpoint *ep;
	unsigned long idx;

	rtnl_lock();
	xa_for_each(&xpon->endpoints, idx, ep)
		xpon_endpoint_delete(xpon, idx);
	rtnl_unlock();
}

void xpon_endpoints_update_carrier(struct xpon_device *xpon)
{
	struct xpon_endpoint *ep;
	unsigned long idx;

	rcu_read_lock();
	xa_for_each(&xpon->endpoints, idx, ep) {
		if (ep->config.type == XPON_ENDPOINT_LLID && ep->config.link_id &&
		    ep->config.link_id <= XPON_MAX_LLIDS_SW)
			WRITE_ONCE(ep->config.wire_id,
				   READ_ONCE(xpon->llids[ep->config.link_id - 1].llid));
		if (xpon_endpoint_ready(ep))
			netif_carrier_on(ep->netdev);
		else
			netif_carrier_off(ep->netdev);
	}
	rcu_read_unlock();
}

bool xpon_endpoint_deliver(struct xpon_device *xpon, u8 type, u16 wire_id,
			   struct sk_buff *skb)
{
	struct xpon_endpoint *ep;

	rcu_read_lock();
	ep = xa_load(&xpon->rx_endpoints, xpon_ep_rx_key(type, wire_id));
	if (!ep || !netif_running(ep->netdev) || !xpon_endpoint_ready(ep)) {
		rcu_read_unlock();
		return false;
	}

	skb->dev = ep->netdev;
	skb->protocol = eth_type_trans(skb, ep->netdev);
	dev_sw_netstats_rx_add(ep->netdev, skb->len);
	netif_rx(skb);
	rcu_read_unlock();
	return true;
}

int xpon_endpoint_get_path(struct net_device *dev, struct net_device **lower,
			   struct xpon_endpoint_config *config)
{
	struct xpon_endpoint *ep;
	struct net_device *l;

	if (!dev || dev->netdev_ops != &xpon_endpoint_ops)
		return -EOPNOTSUPP;

	ep = netdev_priv(dev);
	l = xpon_device_netdev(ep->xpon);
	if (!l)
		return -ENODEV;

	*lower = l;
	*config = ep->config;
	return (ep->config.enabled && netif_running(dev)) ? 0 : -ENETDOWN;
}
EXPORT_SYMBOL_GPL(xpon_endpoint_get_path);
