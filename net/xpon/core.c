// SPDX-License-Identifier: GPL-2.0-only
/*
 * Generic xPON core
 *
 * GPON, EPON and XGS-PON use different registration and management wire
 * protocols, but share one datapath object, optical state and set of system
 * consumers. Protocol providers translate their native state into this core.
 */

#include <linux/err.h>
#include <linux/etherdevice.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/optical_frontend.h>
#include <linux/slab.h>
#include <linux/rtnetlink.h>
#include <linux/property.h>
#include <linux/string.h>
#include <net/net_namespace.h>
#include <net/xpon.h>

#include "internal.h"

static LIST_HEAD(xpon_devices);
static DEFINE_MUTEX(xpon_devices_lock);

static void xpon_opticals_unsubscribe(struct xpon_device *xpon)
{
	u16 i;

	for (i = 0; i < xpon->num_optical; i++) {
		struct xpon_optical_path *path = xpon->opticals[i];

		if (path->sub) {
			optical_frontend_unsubscribe(path->sub);
			path->sub = NULL;
		}
	}
}

static void xpon_opticals_cleanup(struct xpon_device *xpon)
{
	u16 i;

	xpon_opticals_unsubscribe(xpon);
	for (i = 0; i < xpon->num_optical; i++) {
		struct xpon_optical_path *path = xpon->opticals[i];

		if (path->dev)
			put_device(path->dev);
		if (path->frontend)
			optical_frontend_put(path->frontend);
		fwnode_handle_put(path->fwnode);
		kfree(path);
	}
	kfree(xpon->opticals);
	xpon->opticals = NULL;
	xpon->num_optical = 0;
}

static void xpon_release(struct kref *ref)
{
	struct xpon_device *xpon = container_of(ref, struct xpon_device, ref);

	xa_destroy(&xpon->endpoints);
	xa_destroy(&xpon->rx_endpoints);
	xa_destroy(&xpon->pending_endpoints);
	xpon_opticals_cleanup(xpon);
	kfree(xpon->links);
	kfree(xpon->owned_priv);
	kfree(xpon);
}

static void xpon_notify_work(struct work_struct *work)
{
	struct xpon_device *xpon = container_of(work, struct xpon_device,
					       notify_work);
	struct xpon_notifier_info info;
	unsigned long flags, changed;

	spin_lock_irqsave(&xpon->state_lock, flags);
	changed = xpon->pending_events;
	if (!changed) {
		spin_unlock_irqrestore(&xpon->state_lock, flags);
		return;
	}

	info.xpon = xpon;
	info.changed = changed;
	info.old = xpon->notify_old;
	info.new = xpon->state;
	xpon->notify_old = xpon->state;
	xpon->pending_events = 0;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	rtnl_lock();
	if (!xpon->unregistering)
		xpon_endpoints_update_carrier(xpon);
	rtnl_unlock();
	xpon_leds_update(xpon, &info.new);
	xpon_sysfs_notify(xpon, changed);
	xpon_genl_notify(xpon, changed);
	blocking_notifier_call_chain(&xpon->notifier, changed, &info);
}

static void xpon_queue_event(struct xpon_device *xpon, unsigned long changed)
{
	unsigned long flags;

	if (!xpon)
		return;

	spin_lock_irqsave(&xpon->state_lock, flags);
	xpon->pending_events |= changed;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	schedule_work(&xpon->notify_work);
}

/**
 * xpon_device_alloc() - allocate a generic xPON instance and private area
 * @parent: hardware device owning the instance
 * @priv_size: size of the driver-private area, or zero for external ownership
 *
 * The private area is freed only after the last endpoint reference goes away.
 * The caller must call xpon_device_free() if registration never succeeds,
 * otherwise xpon_device_unregister() after quiescing the hardware.
 */
struct xpon_device *xpon_device_alloc(struct device *parent, int priv_size)
{
	struct xpon_device *xpon;

	if (!parent || priv_size < 0)
		return ERR_PTR(-EINVAL);
	xpon = kzalloc(sizeof(*xpon), GFP_KERNEL);
	if (!xpon)
		return ERR_PTR(-ENOMEM);
	if (priv_size) {
		xpon->owned_priv = kzalloc(priv_size, GFP_KERNEL);
		if (!xpon->owned_priv) {
			kfree(xpon);
			return ERR_PTR(-ENOMEM);
		}
		xpon->priv = xpon->owned_priv;
	}
	INIT_LIST_HEAD(&xpon->list);
	kref_init(&xpon->ref);
	xa_init(&xpon->endpoints);
	xa_init(&xpon->rx_endpoints);
	xpon_endpoint_work_init(xpon);
	xpon_uni_work_init(xpon);
	spin_lock_init(&xpon->state_lock);
	mutex_init(&xpon->mode_lock);
	xpon_activation_init(xpon);
	INIT_WORK(&xpon->notify_work, xpon_notify_work);
	BLOCKING_INIT_NOTIFIER_HEAD(&xpon->notifier);
	xpon->parent = parent;
	return xpon;
}
EXPORT_SYMBOL_GPL(xpon_device_alloc);

void xpon_device_free(struct xpon_device *xpon)
{
	if (!xpon || WARN_ON_ONCE(xpon->registered))
		return;
	xpon_device_put(xpon);
}
EXPORT_SYMBOL_GPL(xpon_device_free);

bool xpon_device_has_vlan_ops(struct xpon_device *xpon)
{
	return xpon && xpon->ops && xpon->ops->validate_vlans &&
	       xpon->ops->replace_vlan && xpon->ops->delete_vlan;
}
EXPORT_SYMBOL_GPL(xpon_device_has_vlan_ops);

enum xpon_vlan_domain xpon_device_vlan_domain(struct xpon_device *xpon)
{
	return xpon && xpon->ops ? xpon->ops->vlan_domain :
				 XPON_VLAN_DOMAIN_UNI;
}
EXPORT_SYMBOL_GPL(xpon_device_vlan_domain);

int xpon_device_validate_vlans(struct xpon_device *xpon,
			       const struct xpon_vlan_config *configs, size_t count)
{
	if (count && !configs)
		return -EINVAL;
	if (!xpon_device_has_vlan_ops(xpon))
		return count ? -EOPNOTSUPP : 0;
	return xpon->ops->validate_vlans(xpon, configs, count);
}
EXPORT_SYMBOL_GPL(xpon_device_validate_vlans);

int xpon_device_replace_vlan(struct xpon_device *xpon,
			     const struct xpon_vlan_config *config)
{
	if (!config || !config->cookie)
		return -EINVAL;
	if (!xpon_device_has_vlan_ops(xpon))
		return -EOPNOTSUPP;
	return xpon->ops->replace_vlan(xpon, config);
}
EXPORT_SYMBOL_GPL(xpon_device_replace_vlan);

int xpon_device_delete_vlan(struct xpon_device *xpon, u32 cookie)
{
	if (!cookie)
		return -EINVAL;
	if (!xpon_device_has_vlan_ops(xpon))
		return -EOPNOTSUPP;
	return xpon->ops->delete_vlan(xpon, cookie);
}
EXPORT_SYMBOL_GPL(xpon_device_delete_vlan);

/* Describe the board's optical paths in optical-frontend-names. */
static unsigned long xpon_optical_named_modes(const char *name,
					      unsigned long all_modes)
{
	if (!name || !strcmp(name, "pon"))
		return all_modes;
	if (!strcmp(name, "gpon"))
		return XPON_MODE_GPON | XPON_MODE_EPON;
	if (!strcmp(name, "xgspon"))
		return XPON_MODE_XGPON | XPON_MODE_XGSPON |
		       XPON_MODE_XEPON | XPON_MODE_NGPON2;
	if (!strcmp(name, "epon"))
		return XPON_MODE_EPON;
	if (!strcmp(name, "xgpon"))
		return XPON_MODE_XGPON;
	if (!strcmp(name, "xepon"))
		return XPON_MODE_XEPON;
	if (!strcmp(name, "ngpon2"))
		return XPON_MODE_NGPON2;

	return 0;
}

static struct xpon_optical_path *
xpon_optical_for_mode(struct xpon_device *xpon, enum xpon_mode mode)
{
	u16 i;

	for (i = 0; i < xpon->num_optical; i++) {
		struct xpon_optical_path *path = xpon->opticals[i];

		if (path->modes & XPON_MODE_CAP(mode))
			return path;
	}
	return NULL;
}

/* Update while holding mode_lock. No provider is reconfigured here. */
static void xpon_opticals_set_active(struct xpon_device *xpon,
				     struct xpon_optical_path *selected)
{
	u16 i;

	for (i = 0; i < xpon->num_optical; i++)
		WRITE_ONCE(xpon->opticals[i]->active,
			   xpon->opticals[i] == selected);
}

static struct xpon_optical_path *xpon_optical_current(struct xpon_device *xpon)
{
	u16 i;

	for (i = 0; i < xpon->num_optical; i++) {
		struct xpon_optical_path *path = xpon->opticals[i];

		if (READ_ONCE(path->active))
			return path;
	}
	return NULL;
}

static void xpon_optical_attached(void *priv, struct optical_frontend *frontend)
{
	struct xpon_optical_path *path = priv;
	struct xpon_device *xpon = path->xpon;
	struct device *fe_dev;
	unsigned long flags;
	bool active;

	fe_dev = get_device(optical_frontend_get_device(frontend));
	if (!fe_dev)
		return;

	mutex_lock(&xpon->mode_lock);
	if (READ_ONCE(xpon->unregistering)) {
		mutex_unlock(&xpon->mode_lock);
		put_device(fe_dev);
		return;
	}

	optical_frontend_get(frontend);
	spin_lock_irqsave(&xpon->state_lock, flags);
	path->frontend = frontend;
	path->dev = fe_dev;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	active = READ_ONCE(path->active);
	if (active) {
		xpon_sysfs_optical_changed(xpon, NULL);
		if (xpon->ops && xpon->ops->optical_attached) {
			int ret = xpon->ops->optical_attached(xpon, frontend);

			if (ret)
				dev_warn(xpon->parent,
					 "failed to initialize attached optical frontend: %d\n",
					 ret);
		}
	}
	mutex_unlock(&xpon->mode_lock);

	if (active) {
		xpon_activation_optical_changed(xpon);
		xpon_queue_event(xpon, XPON_EVENT_OPTICAL);
	}
}

static void xpon_optical_ready(void *priv, struct optical_frontend *frontend)
{
	struct xpon_optical_path *path = priv;
	struct xpon_device *xpon = path->xpon;
	bool active = false;

	mutex_lock(&xpon->mode_lock);
	if (!READ_ONCE(xpon->unregistering) && READ_ONCE(path->active) &&
	    READ_ONCE(path->frontend) == frontend) {
		active = true;
		if (xpon->ops && xpon->ops->optical_ready)
			xpon->ops->optical_ready(xpon, frontend);
	}
	mutex_unlock(&xpon->mode_lock);

	if (active) {
		xpon_activation_optical_changed(xpon);
		xpon_queue_event(xpon, XPON_EVENT_OPTICAL);
	}
}

static void xpon_optical_detaching(void *priv, struct optical_frontend *frontend)
{
	struct xpon_optical_path *path = priv;
	struct xpon_device *xpon = path->xpon;
	struct optical_frontend *old_fe = NULL;
	struct device *old_dev = NULL;
	unsigned long flags;
	bool active;

	mutex_lock(&xpon->mode_lock);
	active = READ_ONCE(path->active);
	if (active && xpon->ops && xpon->ops->optical_detaching)
		xpon->ops->optical_detaching(xpon, frontend);

	spin_lock_irqsave(&xpon->state_lock, flags);
	if (path->frontend == frontend) {
		old_fe = path->frontend;
		old_dev = path->dev;
		path->frontend = NULL;
		path->dev = NULL;
	}
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (active && old_dev)
		xpon_sysfs_optical_changed(xpon, old_dev);
	mutex_unlock(&xpon->mode_lock);

	if (active) {
		xpon_activation_optical_changed(xpon);
		xpon_queue_event(xpon, XPON_EVENT_OPTICAL);
	}
	if (old_dev)
		put_device(old_dev);
	if (old_fe)
		optical_frontend_put(old_fe);
}

static const struct optical_frontend_consumer_ops xpon_optical_consumer_ops = {
	.attached = xpon_optical_attached,
	.ready = xpon_optical_ready,
	.detaching = xpon_optical_detaching,
};

static int xpon_optical_resolve_fwnode(struct device *dev, const char *name,
				       struct fwnode_handle **out_fwnode)
{
	struct fwnode_reference_args args;
	struct fwnode_handle *fwnode;
	int index = 0;
	int ret;

	*out_fwnode = NULL;
	fwnode = dev_fwnode(dev);
	if (!fwnode)
		return 0;

	if (name) {
		index = fwnode_property_match_string(
			fwnode, "optical-frontend-names", name);
		if (index < 0) {
			if (index == -EINVAL || index == -ENODATA ||
			    index == -ENOENT)
				return 0;
			return index;
		}
	}

	ret = fwnode_property_get_reference_args(fwnode, "optical-frontends",
						 "#optical-frontend-cells",
						 0, index, &args);
	if (ret) {
		if (ret == -ENOENT)
			return 0;
		return ret;
	}

	if (args.nargs) {
		fwnode_handle_put(args.fwnode);
		return -EINVAL;
	}

	*out_fwnode = args.fwnode;
	return 0;
}

/* Parse the board's declared optical paths from firmware without blocking
 * registration on LDDLA probe order. Frontends attach asynchronously once
 * xpon_opticals_subscribe() runs.
 */
static int xpon_opticals_init(struct xpon_device *xpon)
{
	struct device *dev = xpon->parent;
	struct fwnode_handle *dev_node = dev_fwnode(dev);
	struct xpon_optical_path *path;
	struct fwnode_handle *fe_node;
	const char **names = NULL;
	unsigned long modes;
	int named, count, ret, i, j;

	if (!dev_node)
		return 0;

	named = fwnode_property_string_array_count(dev_node,
						   "optical-frontend-names");
	if (named < 0 && named != -EINVAL && named != -ENOENT &&
	    named != -ENODATA)
		return named;
	if (named > 0) {
		names = kcalloc(named, sizeof(*names), GFP_KERNEL);
		if (!names)
			return -ENOMEM;
		ret = fwnode_property_read_string_array(dev_node,
							"optical-frontend-names",
							names, named);
		if (ret < 0) {
			kfree(names);
			return ret;
		}
		count = named;
	} else {
		/* Without named paths, retain the DT's first unnamed provider. */
		count = 1;
	}

	xpon->opticals = kcalloc(count, sizeof(*xpon->opticals), GFP_KERNEL);
	if (!xpon->opticals) {
		kfree(names);
		return -ENOMEM;
	}

	for (i = 0; i < count; i++) {
		const char *name = names ? names[i] : NULL;

		modes = xpon_optical_named_modes(name, xpon->modes);
		if (!modes) {
			ret = dev_err_probe(dev, -EINVAL,
				"unsupported optical frontend name %s\n",
				name ?: "<none>");
			goto out_free;
		}
		/* A protocol must never silently select the first of two BOBs. */
		for (j = 0; j < xpon->num_optical; j++) {
			if (xpon->opticals[j]->modes & modes) {
				ret = dev_err_probe(dev, -EINVAL,
					"optical path %s overlaps another path\n",
					name ?: "<none>");
				goto out_free;
			}
		}

		ret = xpon_optical_resolve_fwnode(dev, name, &fe_node);
		if (ret) {
			ret = dev_err_probe(dev, ret,
					    "failed to resolve optical frontend %s\n",
					    name ?: "pon");
			goto out_free;
		}
		if (!fe_node) {
			if (name) {
				ret = dev_err_probe(dev, -EINVAL,
					"optical frontend %s is not referenced\n", name);
				goto out_free;
			}
			continue;
		}

		path = kzalloc(sizeof(*path), GFP_KERNEL);
		if (!path) {
			fwnode_handle_put(fe_node);
			ret = -ENOMEM;
			goto out_free;
		}
		path->xpon = xpon;
		path->fwnode = fe_node;
		path->modes = modes;
		xpon->opticals[xpon->num_optical++] = path;
	}

	if (xpon->num_optical &&
	    !xpon_optical_for_mode(xpon, xpon->state.mode)) {
		ret = dev_err_probe(dev, -EINVAL,
				"no optical path supports initial PON mode\n");
		goto out_free;
	}

	xpon_opticals_set_active(xpon,
			xpon_optical_for_mode(xpon, xpon->state.mode));
	ret = 0;
out_free:
	kfree(names);
	return ret;
}

static int xpon_opticals_subscribe(struct xpon_device *xpon)
{
	u16 i;

	for (i = 0; i < xpon->num_optical; i++) {
		struct xpon_optical_path *path = xpon->opticals[i];
		struct optical_frontend_sub *sub;

		sub = optical_frontend_subscribe_fwnode(path->fwnode,
						&xpon_optical_consumer_ops,
						path);
		if (IS_ERR(sub)) {
			xpon_opticals_unsubscribe(xpon);
			return PTR_ERR(sub);
		}
		path->sub = sub;
	}

	return 0;
}

/**
 * xpon_device_setup() - configure a device allocated with xpon_device_alloc()
 *
 * @priv may point to externally managed driver state or be NULL, in which case
 * xpon_device_priv() exposes the private bytes allocated with the device.
 */
int xpon_device_setup(struct xpon_device *xpon, struct net_device *netdev,
		      const struct xpon_device_ops *ops, void *priv,
		      enum xpon_mode mode, unsigned long modes)
{
	if (!xpon || !netdev || !ops || !xpon_mode_valid(mode) ||
	    (modes & ~((unsigned long)XPON_MODE_MASK)) ||
	    !(modes & XPON_MODE_CAP(mode)) || xpon->registered ||
	    (xpon->owned_priv && priv && priv != xpon->owned_priv))
		return -EINVAL;

	xpon->netdev = netdev;
	xpon->ops = ops;
	if (priv)
		xpon->priv = priv;
	xpon->modes = modes;
	xpon->state.mode = mode;
	xpon->state.registration = XPON_REGISTRATION_DOWN;
	xpon->notify_old = xpon->state;
	xpon->configured = true;
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_device_setup);

/* Build a stable capability table before touching hardware. Preallocating the
 * largest LLID table avoids kfree/realloc while switching between GPON (no
 * LLIDs) and EPON. A provider may omit get_limits only if it uses no links,
 * endpoints or queues. A failing advertised mode makes registration fail.
 */
static int xpon_mode_limits_init(struct xpon_device *xpon)
{
	struct xpon_device_limits limits;
	unsigned long modes = xpon->modes;
	unsigned int bit;
	int ret;

	xpon->link_capacity = 0;
	for_each_set_bit(bit, &modes, BITS_PER_LONG) {
		memset(&limits, 0, sizeof(limits));
		if (xpon->ops->get_limits) {
			ret = xpon->ops->get_limits(xpon, BIT(bit), &limits);
			if (ret)
				return ret;
		}
		if (limits.max_endpoints && !limits.max_queues)
			return -EINVAL;
		xpon->mode_limits[bit] = limits;
		xpon->link_capacity = max(xpon->link_capacity,
					  limits.max_links);
	}
	xpon->limits = xpon->mode_limits[__ffs(xpon->state.mode)];
	return 0;
}

int xpon_device_set_leds(struct xpon_device *xpon,
			 struct led_classdev *pon, struct led_classdev *los,
			 struct led_classdev *fiber)
{
	if (!xpon || xpon->registered)
		return -EINVAL;
	xpon->pon_led = pon;
	xpon->los_led = los;
	xpon->fiber_led = fiber;
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_device_set_leds);

/**
 * xpon_device_register_allocated() - publish a configured xPON device
 *
 * On failure, the object remains caller-owned and must be freed. The driver
 * owns unwinding of hardware initialized by hw_prepare on later errors.
 */
int xpon_device_register_allocated(struct xpon_device *xpon)
{
	int ret;

	if (!xpon || xpon->registered || !xpon->configured ||
	    !xpon->netdev || !xpon->ops)
		return -EINVAL;

	ret = xpon_mode_limits_init(xpon);
	if (ret)
		return ret;
	ret = xpon_opticals_init(xpon);
	if (ret)
		goto err_optical;
	if (xpon->link_capacity) {
		xpon->links = kcalloc(xpon->link_capacity, sizeof(*xpon->links),
					 GFP_KERNEL);
		if (!xpon->links) {
			ret = -ENOMEM;
			goto err_optical;
		}
	}
	if (xpon->ops->hw_prepare) {
		ret = xpon->ops->hw_prepare(xpon, xpon->state.mode);
		if (ret)
			goto err_links;
	}
	ret = xpon_unis_init(xpon);
	if (ret)
		goto err_links;
	ret = xpon_leds_register(xpon);
	if (ret)
		goto err_uni;
	ret = xpon_sysfs_register(xpon);
	if (ret)
		goto err_uni;

	mutex_lock(&xpon_devices_lock);
	list_add_tail(&xpon->list, &xpon_devices);
	xpon->registered = true;
	mutex_unlock(&xpon_devices_lock);

	ret = xpon_opticals_subscribe(xpon);
	if (ret) {
		mutex_lock(&xpon_devices_lock);
		list_del_init(&xpon->list);
		xpon->registered = false;
		mutex_unlock(&xpon_devices_lock);
		xpon_sysfs_unregister(xpon);
		goto err_uni;
	}

	xpon_leds_update(xpon, &xpon->state);
	dev_info(xpon->parent, "registered xPON device for %s\n",
		 xpon->netdev->name);
	return 0;

err_uni:
	xpon_unis_cleanup(xpon);
err_links:
	kfree(xpon->links);
	xpon->links = NULL;
err_optical:
	xpon_opticals_cleanup(xpon);
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_device_register_allocated);

void xpon_device_unregister(struct xpon_device *xpon)
{
	if (!xpon)
		return;

	xpon_device_activation_detach(xpon);
	rtnl_lock();
	if (WARN_ON_ONCE(!xpon->registered)) {
		rtnl_unlock();
		return;
	}
	WRITE_ONCE(xpon->unregistering, true);
	mutex_lock(&xpon_devices_lock);
	list_del_init(&xpon->list);
	xpon->registered = false;
	mutex_unlock(&xpon_devices_lock);
	xpon_endpoints_cleanup(xpon);
	rtnl_unlock();
	xpon_opticals_unsubscribe(xpon);
	cancel_work_sync(&xpon->notify_work);
	xpon_uni_work_cleanup(xpon);
	xpon_endpoint_work_cleanup(xpon);
	xpon_sysfs_unregister(xpon);
	xpon_unis_cleanup(xpon);
	xpon_device_put(xpon);
}
EXPORT_SYMBOL_GPL(xpon_device_unregister);

struct device *xpon_device_dev(struct xpon_device *xpon)
{
	return xpon ? xpon->class_dev : NULL;
}
EXPORT_SYMBOL_GPL(xpon_device_dev);

struct net_device *xpon_device_netdev(struct xpon_device *xpon)
{
	return xpon ? xpon->netdev : NULL;
}
EXPORT_SYMBOL_GPL(xpon_device_netdev);

void *xpon_device_priv(struct xpon_device *xpon)
{
	return xpon ? xpon->priv : NULL;
}
EXPORT_SYMBOL_GPL(xpon_device_priv);

unsigned long xpon_device_modes(struct xpon_device *xpon)
{
	return xpon ? xpon->modes : 0;
}
EXPORT_SYMBOL_GPL(xpon_device_modes);

enum xpon_mode xpon_device_mode(struct xpon_device *xpon)
{
	return xpon ? READ_ONCE(xpon->state.mode) : XPON_MODE_GPON;
}
EXPORT_SYMBOL_GPL(xpon_device_mode);

/* Profile changes are staged for the next XEPON entry. This avoids
 * reprogramming PHY PLLs while an XEPON session is powered.
 */
enum xpon_xepon_profile xpon_device_xepon_profile(struct xpon_device *xpon)
{
	return xpon ? READ_ONCE(xpon->xepon_profile) : XPON_XEPON_10G_10G;
}
EXPORT_SYMBOL_GPL(xpon_device_xepon_profile);

int xpon_device_set_xepon_profile(struct xpon_device *xpon,
				  enum xpon_xepon_profile profile)
{
	int ret = 0;

	if (!xpon || profile > XPON_XEPON_1G_1G)
		return -EINVAL;
	mutex_lock(&xpon->mode_lock);
	if (!xpon->registered || xpon->unregistering ||
	    xpon->mode_changing || xpon->mode_faulted ||
	    READ_ONCE(xpon->state.mode) == XPON_MODE_XEPON ||
	    netif_running(xpon->netdev))
		ret = -EBUSY;
	else
		WRITE_ONCE(xpon->xepon_profile, profile);
	mutex_unlock(&xpon->mode_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_device_set_xepon_profile);

int xpon_device_get_limits(struct xpon_device *xpon,
			   struct xpon_device_limits *limits)
{
	unsigned long flags;

	if (!xpon || !limits || !xpon->registered)
		return -EINVAL;
	spin_lock_irqsave(&xpon->state_lock, flags);
	*limits = xpon->limits;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_device_get_limits);

int xpon_device_get_hw_mode(struct xpon_device *xpon, enum xpon_mode *mode)
{
	int ret;

	if (!xpon || !mode)
		return -EINVAL;
	if (!xpon->ops || !xpon->ops->get_mode)
		return -EOPNOTSUPP;
	mutex_lock(&xpon->mode_lock);
	ret = xpon->ops->get_mode(xpon, mode);
	if (!ret && !xpon_mode_valid(*mode))
		ret = -ERANGE;
	mutex_unlock(&xpon->mode_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_device_get_hw_mode);

struct optical_frontend *xpon_device_optical_frontend(struct xpon_device *xpon)
{
	struct xpon_optical_path *path;

	if (!xpon)
		return NULL;
	path = xpon_optical_current(xpon);
	return path ? READ_ONCE(path->frontend) : NULL;
}
EXPORT_SYMBOL_GPL(xpon_device_optical_frontend);

struct device *xpon_device_optical(struct xpon_device *xpon)
{
	struct xpon_optical_path *path;

	if (!xpon)
		return NULL;
	path = xpon_optical_current(xpon);
	return path ? READ_ONCE(path->dev) : NULL;
}
EXPORT_SYMBOL_GPL(xpon_device_optical);

struct optical_frontend *xpon_device_optical_frontend_for_mode(
				struct xpon_device *xpon, enum xpon_mode mode)
{
	struct xpon_optical_path *path;

	if (!xpon || !xpon_mode_valid(mode))
		return NULL;
	path = xpon_optical_for_mode(xpon, mode);
	return path ? READ_ONCE(path->frontend) : NULL;
}
EXPORT_SYMBOL_GPL(xpon_device_optical_frontend_for_mode);

struct optical_frontend *xpon_device_get_optical_frontend(
				struct xpon_device *xpon, enum xpon_mode mode)
{
	struct xpon_optical_path *path;
	struct optical_frontend *frontend = NULL;
	unsigned long flags;

	if (!xpon || !xpon_mode_valid(mode))
		return NULL;
	path = xpon_optical_for_mode(xpon, mode);
	if (!path)
		return NULL;

	spin_lock_irqsave(&xpon->state_lock, flags);
	if (path->frontend)
		frontend = optical_frontend_get(path->frontend);
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return frontend;
}
EXPORT_SYMBOL_GPL(xpon_device_get_optical_frontend);

bool xpon_optical_active_ready(struct xpon_device *xpon)
{
	struct xpon_optical_path *path;

	if (!xpon)
		return false;
	if (!xpon->num_optical)
		return true;
	path = xpon_optical_current(xpon);
	return path && READ_ONCE(path->frontend) != NULL;
}

bool xpon_device_optical_ready(struct xpon_device *xpon)
{
	return xpon_optical_active_ready(xpon);
}
EXPORT_SYMBOL_GPL(xpon_device_optical_ready);

bool xpon_device_mode_faulted(struct xpon_device *xpon)
{
	return !xpon || READ_ONCE(xpon->mode_faulted);
}
EXPORT_SYMBOL_GPL(xpon_device_mode_faulted);

static void xpon_commit_mode(struct xpon_device *xpon, enum xpon_mode mode)
{
	struct xpon_optical_path *prev = xpon_optical_current(xpon);
	struct xpon_optical_path *next = xpon_optical_for_mode(xpon, mode);
	enum xpon_mode old = READ_ONCE(xpon->state.mode);
	unsigned long flags;
	bool had_links;

	/* hw_pre_shutdown has drained the old provider. Still serialize against
	 * outstanding LLID reporters and readers of the state/limits snapshot.
	 */
	spin_lock_irqsave(&xpon->state_lock, flags);
	had_links = xpon->limits.max_links ||
		    xpon->mode_limits[__ffs(mode)].max_links;
	if (xpon->links)
		memset(xpon->links, 0,
		       xpon->link_capacity * sizeof(*xpon->links));
	xpon->limits = xpon->mode_limits[__ffs(mode)];
	WRITE_ONCE(xpon->state.mode, mode);
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	xpon_opticals_set_active(xpon, next);
	if (prev != next)
		xpon_sysfs_optical_changed(xpon, prev ? prev->dev : NULL);
	if (old != mode)
		xpon_queue_event(xpon, XPON_EVENT_MODE);
	if (had_links)
		xpon_queue_event(xpon, XPON_EVENT_LLID);
}

int xpon_device_set_mode(struct xpon_device *xpon, enum xpon_mode mode)
{
	enum xpon_mode old_mode, recovered;
	int ret = 0, fallback_ret;

	if (!xpon || !xpon_mode_valid(mode))
		return -EINVAL;
	mutex_lock(&xpon->mode_lock);
	if (xpon->unregistering || !xpon->registered ||
	    xpon->mode_changing || xpon->mode_faulted) {
		ret = -EBUSY;
		goto out;
	}
	if (!(xpon->modes & XPON_MODE_CAP(mode)) ||
	    (xpon->num_optical && !xpon_optical_for_mode(xpon, mode))) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (netif_running(xpon->netdev) || !xa_empty(&xpon->endpoints) ||
	    !xa_empty(&xpon->pending_endpoints)) {
		ret = -EBUSY;
		goto out;
	}
	old_mode = READ_ONCE(xpon->state.mode);
	if (old_mode == mode)
		goto out;

	/* Legacy set_mode implementations alone cannot safely change live
	 * protocol services; require an explicit teardown and recovery contract.
	 */
	if (!xpon->ops || !xpon->ops->hw_pre_shutdown ||
	    !xpon->ops->set_mode || !xpon->ops->hw_fallback) {
		ret = -EOPNOTSUPP;
		goto out;
	}

	xpon->transition_target = mode;
	xpon->mode_changing = true;
	xpon_device_report_carrier(xpon, false);
	xpon_device_report_registration(xpon, XPON_REGISTRATION_DOWN);
	ret = xpon->ops->hw_pre_shutdown(xpon, old_mode, mode);
	if (!ret)
		ret = xpon->ops->set_mode(xpon, mode);
	if (!ret) {
		xpon_commit_mode(xpon, mode);
		goto out_changing;
	}

	/* A failed teardown may already have modified the old hardware. The
	 * driver must either rebuild a safe mode or report unrecoverable failure.
	 */
	recovered = old_mode;
	fallback_ret = xpon->ops->hw_fallback(xpon, old_mode, mode,
					    &recovered);
	if (fallback_ret || !xpon_mode_valid(recovered) ||
	    !(xpon->modes & XPON_MODE_CAP(recovered)) ||
	    (xpon->num_optical && !xpon_optical_for_mode(xpon, recovered))) {
		WRITE_ONCE(xpon->mode_faulted, true);
		dev_err(xpon->parent,
			"xPON mode transition failed (%d), recovery failed (%d)\n",
			ret, fallback_ret ?: -EINVAL);
	} else {
		xpon_commit_mode(xpon, recovered);
		dev_warn(xpon->parent,
			 "xPON mode transition failed (%d), recovered mode %u\n",
			 ret, recovered);
	}

out_changing:
	xpon->mode_changing = false;
	xpon->transition_target = READ_ONCE(xpon->state.mode);
out:
	mutex_unlock(&xpon->mode_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_device_set_mode);

void xpon_device_report_registration(struct xpon_device *xpon,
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
	xpon->pending_events |= XPON_EVENT_REGISTRATION;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	schedule_work(&xpon->notify_work);
}
EXPORT_SYMBOL_GPL(xpon_device_report_registration);

void xpon_device_report_carrier(struct xpon_device *xpon, bool carrier)
{
	unsigned long flags;

	if (!xpon)
		return;

	spin_lock_irqsave(&xpon->state_lock, flags);
	if (xpon->state.carrier == carrier) {
		spin_unlock_irqrestore(&xpon->state_lock, flags);
		return;
	}
	xpon->state.carrier = carrier;
	xpon->pending_events |= XPON_EVENT_CARRIER;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	schedule_work(&xpon->notify_work);
}
EXPORT_SYMBOL_GPL(xpon_device_report_carrier);

void xpon_device_report_optical(struct xpon_device *xpon,
				bool signal_detect, bool los)
{
	unsigned long flags;
	unsigned long changed = 0;

	if (!xpon)
		return;

	spin_lock_irqsave(&xpon->state_lock, flags);
	if (!(xpon->state.valid & XPON_STATE_F_SIGNAL) ||
	    xpon->state.signal_detect != signal_detect)
		changed |= XPON_EVENT_SIGNAL;
	if (!(xpon->state.valid & XPON_STATE_F_LOS) || xpon->state.los != los)
		changed |= XPON_EVENT_LOS;
	xpon->state.valid |= XPON_STATE_F_SIGNAL | XPON_STATE_F_LOS;
	xpon->state.signal_detect = signal_detect;
	xpon->state.los = los;
	xpon->pending_events |= changed;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	if (changed)
		schedule_work(&xpon->notify_work);
}
EXPORT_SYMBOL_GPL(xpon_device_report_optical);

void xpon_device_report_event(struct xpon_device *xpon, unsigned long event)
{
	xpon_queue_event(xpon, event);
}
EXPORT_SYMBOL_GPL(xpon_device_report_event);

int xpon_device_register_notifier(struct xpon_device *xpon,
				  struct notifier_block *nb)
{
	if (!xpon || !nb)
		return -EINVAL;
	return blocking_notifier_chain_register(&xpon->notifier, nb);
}
EXPORT_SYMBOL_GPL(xpon_device_register_notifier);

int xpon_device_unregister_notifier(struct xpon_device *xpon,
				    struct notifier_block *nb)
{
	if (!xpon || !nb)
		return -EINVAL;
	return blocking_notifier_chain_unregister(&xpon->notifier, nb);
}
EXPORT_SYMBOL_GPL(xpon_device_unregister_notifier);

struct xpon_device *xpon_device_find_by_ifindex(u32 ifindex)
{
	struct xpon_device *xpon;

	mutex_lock(&xpon_devices_lock);
	list_for_each_entry(xpon, &xpon_devices, list) {
		if (dev_net(xpon->netdev) == &init_net &&
		    xpon->netdev->ifindex == ifindex) {
			kref_get(&xpon->ref);
			mutex_unlock(&xpon_devices_lock);
			return xpon;
		}
	}
	mutex_unlock(&xpon_devices_lock);
	return NULL;
}

void xpon_device_put(struct xpon_device *xpon)
{
	if (xpon)
		kref_put(&xpon->ref, xpon_release);
}

int xpon_oam_transmit(struct xpon_device *xpon, u32 id, const void *frame,
		      size_t len)
{
	const struct ethhdr *eth = frame;
	struct sk_buff *skb;
	bool registered;
	int ret;

	ASSERT_RTNL();
	if (!xpon->oam || !xpon->ops || !xpon->ops->oam_xmit)
		return -EOPNOTSUPP;
	if (!id || id > xpon->limits.max_links || len < ETH_HLEN + 4 ||
	    len > XPON_OAM_FRAME_MAX || eth->h_proto != htons(ETH_P_SLOW) ||
	    ((const u8 *)frame)[ETH_HLEN] != 3)
		return -EINVAL;
	spin_lock_bh(&xpon->state_lock);
	registered = xpon->links[id - 1].state == XPON_LINK_REGISTERED;
	spin_unlock_bh(&xpon->state_lock);
	if (!registered)
		return -ENOLINK;
	skb = alloc_skb(max_t(size_t, len, ETH_ZLEN) + NET_SKB_PAD, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;
	skb_reserve(skb, NET_SKB_PAD);
	skb_put_data(skb, frame, len);
	if (len < ETH_ZLEN)
		skb_put_zero(skb, ETH_ZLEN - len);
	skb->dev = xpon->netdev;
	skb_reset_mac_header(skb);
	skb->protocol = htons(ETH_P_SLOW);
	ret = xpon->ops->oam_xmit(xpon, skb, id);
	if (ret) {
		kfree_skb(skb);
	} else {
		spin_lock_bh(&xpon->state_lock);
		xpon->links[id - 1].tx_oam++;
		spin_unlock_bh(&xpon->state_lock);
	}
	return ret;
}

void xpon_link_report(struct xpon_device *xpon, u32 id, u16 llid, u8 state,
		      bool enabled)
{
	unsigned long flags;

	if (!xpon || !id)
		return;
	spin_lock_irqsave(&xpon->state_lock, flags);
	if (id > xpon->limits.max_links) {
		spin_unlock_irqrestore(&xpon->state_lock, flags);
		return;
	}
	xpon->links[id - 1].llid = llid;
	xpon->links[id - 1].state = state;
	xpon->links[id - 1].enabled = enabled;
	xpon->pending_events |= XPON_EVENT_LLID;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	schedule_work(&xpon->notify_work);
}
EXPORT_SYMBOL_GPL(xpon_link_report);

static int __init xpon_init(void)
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

static void __exit xpon_exit(void)
{
	xpon_genl_exit();
	xpon_sysfs_exit();
}

module_init(xpon_init);
module_exit(xpon_exit);

MODULE_DESCRIPTION("Generic xPON subsystem");
MODULE_LICENSE("GPL");
