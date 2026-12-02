// SPDX-License-Identifier: GPL-2.0-only
/* Physical subscriber UNI inventory (DT `xpon-unis`) and admin control. */

#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/rtnetlink.h>

#include "internal.h"

struct net_device *xpon_uni_get_netdev(struct xpon_device *xpon, u16 uni_id)
{
	struct device_node *np;
	struct net_device *dev;

	if (!xpon || !uni_id || uni_id > xpon->uni_count)
		return NULL;

	np = xpon->unis[uni_id - 1].node;
	if (!np)
		return NULL;

	rcu_read_lock();
	for_each_netdev_rcu(&init_net, dev) {
		if (dev->dev.of_node == np) {
			dev_hold(dev);
			rcu_read_unlock();
			return dev;
		}
	}
	rcu_read_unlock();
	return NULL;
}

static void xpon_uni_work_fn(struct work_struct *work)
{
	struct xpon_device *xpon = container_of(work, struct xpon_device,
						uni_work);
	u16 i;

	for (i = 0; i < xpon->uni_count; i++) {
		struct net_device *dev;
		bool enable;

		if (!xchg(&xpon->unis[i].admin_pending, false))
			continue;
		enable = READ_ONCE(xpon->unis[i].admin_enabled);

		dev = xpon_uni_get_netdev(xpon, i + 1);
		if (!dev)
			continue;

		rtnl_lock();
		if (enable)
			dev_open(dev, NULL);
		else
			dev_close(dev);
		rtnl_unlock();
		dev_put(dev);
	}
}

int xpon_unis_init(struct xpon_device *xpon)
{
	struct device_node *np = to_of_node(xpon_fwnode(xpon));
	const char *prop = "xpon-unis";
	int count, i;

	INIT_WORK(&xpon->uni_work, xpon_uni_work_fn);
	if (!np)
		return 0;

	count = of_count_phandle_with_args(np, prop, NULL);
	if (count <= 0) {
		prop = "omci-ethernets";
		count = of_count_phandle_with_args(np, prop, NULL);
	}
	if (count <= 0)
		return 0;

	if (count > XPON_MAX_UNIS)
		count = XPON_MAX_UNIS;

	for (i = 0; i < count; i++) {
		struct device_node *uni_np = of_parse_phandle(np, prop, i);

		if (!uni_np || !of_device_is_available(uni_np)) {
			of_node_put(uni_np);
			continue;
		}
		xpon->unis[xpon->uni_count].node = uni_np;
		xpon->unis[xpon->uni_count].admin_enabled = true;
		xpon->uni_count++;
	}

	return 0;
}

void xpon_unis_cleanup(struct xpon_device *xpon)
{
	u8 i;

	cancel_work_sync(&xpon->uni_work);
	for (i = 0; i < xpon->uni_count; i++) {
		of_node_put(xpon->unis[i].node);
		xpon->unis[i].node = NULL;
	}
	xpon->uni_count = 0;
}

int xpon_uni_set_admin(struct xpon_device *xpon, u16 uni_id, bool enabled)
{
	if (!xpon || !uni_id || uni_id > xpon->uni_count)
		return -ENOENT;

	WRITE_ONCE(xpon->unis[uni_id - 1].admin_enabled, enabled);
	WRITE_ONCE(xpon->unis[uni_id - 1].admin_pending, true);
	schedule_work(&xpon->uni_work);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_uni_set_admin);

unsigned int xpon_uni_count(struct xpon_device *xpon)
{
	return xpon ? xpon->uni_count : 0;
}
EXPORT_SYMBOL_GPL(xpon_uni_count);
