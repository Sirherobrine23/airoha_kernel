// SPDX-License-Identifier: GPL-2.0-only
/*
 * Vendor-neutral digital xPON PHY (PCS/PMA/SerDes) core subsystem.
 *
 * Provides declarative PON mode/rate matching, asynchronous fwnode
 * subscriptions, optional fallback status polling for PHYs without hardware
 * link IRQs, and standardized framing/counter operations for net/xpon.
 */

#include <linux/device.h>
#include <linux/device/class.h>
#include <linux/device/devres.h>
#include <linux/err.h>
#include <linux/idr.h>
#include <linux/jiffies.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <net/xpon/phy.h>

#define XPON_PHY_DEFAULT_POLL_MS	250

struct xpon_phy {
	struct device dev;
	struct device *provider;
	const struct xpon_phy_desc *desc;
	const struct xpon_phy_ops *ops;
	void *drvdata;

	struct list_head list;
	struct mutex op_lock;
	bool registered;
	bool powered;

	struct xpon_link_mode mode;
	bool mode_valid;

	struct delayed_work poll_work;
	struct xpon_phy_status last_status;
	bool last_status_valid;

	int id;
};

struct xpon_phy_sub {
	struct list_head list;
	struct kref ref;
	struct fwnode_handle *fwnode;
	const struct xpon_phy_consumer_ops *ops;
	void *priv;

	struct mutex cb_lock;
	struct work_struct work;
	struct xpon_phy *bound;
	struct xpon_phy *notified;
	bool pending_attach;
	u32 pending_events;
	bool unsubscribed;
};

static DEFINE_IDA(xpon_phy_ida);
static DEFINE_MUTEX(xpon_phys_lock);
static LIST_HEAD(xpon_phys);
static LIST_HEAD(xpon_phy_subs);

const char *xpon_tech_name(enum xpon_tech tech)
{
	switch (tech) {
	case XPON_TECH_GPON:
		return "gpon";
	case XPON_TECH_EPON:
		return "epon";
	case XPON_TECH_XGPON:
		return "xgpon";
	case XPON_TECH_XGSPON:
		return "xgspon";
	case XPON_TECH_XEPON:
		return "xepon";
	case XPON_TECH_NGPON2:
		return "ngpon2";
	case XPON_TECH_25GSPON:
		return "25gspon";
	case XPON_TECH_50GPON:
		return "50gpon";
	case XPON_TECH_25GEPON:
		return "25gepon";
	case XPON_TECH_50GEPON:
		return "50gepon";
	case XPON_TECH_UNSPEC:
	default:
		return "unspecified";
	}
}
EXPORT_SYMBOL_GPL(xpon_tech_name);

static ssize_t name_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct xpon_phy *phy = container_of(dev, struct xpon_phy, dev);

	return sysfs_emit(buf, "%s\n", phy->desc->name);
}
static DEVICE_ATTR_RO(name);

static ssize_t capabilities_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct xpon_phy *phy = container_of(dev, struct xpon_phy, dev);

	return sysfs_emit(buf, "0x%08x\n", phy->desc->capabilities);
}
static DEVICE_ATTR_RO(capabilities);

static ssize_t supported_modes_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct xpon_phy *phy = container_of(dev, struct xpon_phy, dev);
	ssize_t len = 0;
	size_t i;

	for (i = 0; i < phy->desc->num_modes; i++) {
		const struct xpon_link_mode *m = &phy->desc->modes[i];

		len += sysfs_emit_at(buf, len, "%s%s(%u/%u)",
				     len ? " " : "",
				     xpon_tech_name(m->tech),
				     m->rx_rate_mbps, m->tx_rate_mbps);
	}
	return len + sysfs_emit_at(buf, len, "\n");
}
static DEVICE_ATTR_RO(supported_modes);

static ssize_t mode_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct xpon_phy *phy = container_of(dev, struct xpon_phy, dev);
	struct xpon_link_mode mode;
	int ret;

	ret = xpon_phy_get_mode(phy, &mode);
	if (ret == -ENODATA)
		return sysfs_emit(buf, "unspecified\n");
	if (ret)
		return ret;

	return sysfs_emit(buf, "%s(%u/%u)\n", xpon_tech_name(mode.tech),
			  mode.rx_rate_mbps, mode.tx_rate_mbps);
}
static DEVICE_ATTR_RO(mode);

static ssize_t status_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct xpon_phy *phy = container_of(dev, struct xpon_phy, dev);
	struct xpon_phy_status st;
	int ret;

	ret = xpon_phy_get_status(phy, &st);
	if (ret)
		return ret;

	return sysfs_emit(buf,
			  "ready=%u los=%u sd=%u rx_lock=%u tx_en=%u fec_ds=%u fec_us=%u\n",
			  st.ready, st.los, st.signal_detect, st.rx_lock,
			  st.tx_enabled, st.fec_ds, st.fec_us);
}
static DEVICE_ATTR_RO(status);

static struct attribute *xpon_phy_attrs[] = {
	&dev_attr_name.attr,
	&dev_attr_capabilities.attr,
	&dev_attr_supported_modes.attr,
	&dev_attr_mode.attr,
	&dev_attr_status.attr,
	NULL,
};

#define XPON_PHY_DEBUG_LINE_LEN	73

static bool xpon_phy_has_debug_stats(const struct xpon_phy *phy)
{
	return phy->ops->get_sset_count && phy->ops->get_strings &&
	       phy->ops->get_debug_stats;
}

static ssize_t debug_stats_read(struct file *filp, struct kobject *kobj,
				const struct bin_attribute *attr, char *buf,
				loff_t off, size_t count)
{
	struct xpon_phy *phy = container_of(kobj_to_dev(kobj),
					    struct xpon_phy, dev);
	size_t total, idx, written = 0;
	u8 *names = NULL;
	u64 *values = NULL;
	u32 rem;
	int cnt, ret;

	if (off < 0 || !count)
		return 0;

	cnt = xpon_phy_get_sset_count(phy);
	if (cnt == -EOPNOTSUPP || cnt == 0)
		return 0;
	if (cnt < 0)
		return cnt;
	if (off >= (loff_t)cnt * XPON_PHY_DEBUG_LINE_LEN)
		return 0;

	ret = xpon_phy_get_debug_stats(phy, &names, &values, &total);
	if (ret)
		return ret;
	if (off >= (loff_t)total * XPON_PHY_DEBUG_LINE_LEN)
		goto out;

	idx = div_u64_rem((u64)off, XPON_PHY_DEBUG_LINE_LEN, &rem);
	while (written < count && idx < total) {
		char line[XPON_PHY_DEBUG_LINE_LEN + 1];
		size_t chunk;

		scnprintf(line, sizeof(line), "%-31.31s: %20llu 0x%016llx\n",
			  names + idx * ETH_GSTRING_LEN,
			  values[idx], values[idx]);
		chunk = min_t(size_t, count - written,
			      XPON_PHY_DEBUG_LINE_LEN - rem);
		memcpy(buf + written, line + rem, chunk);
		written += chunk;
		rem = 0;
		idx++;
	}

out:
	kfree(names);
	kfree(values);
	return written;
}
static BIN_ATTR_RO(debug_stats, 0);

static const struct bin_attribute *const xpon_phy_bin_attrs[] = {
	&bin_attr_debug_stats,
	NULL,
};

static umode_t xpon_phy_bin_attr_is_visible(struct kobject *kobj,
					    const struct bin_attribute *attr,
					    int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct xpon_phy *phy = container_of(dev, struct xpon_phy, dev);

	if (attr == &bin_attr_debug_stats)
		return xpon_phy_has_debug_stats(phy) ? 0444 : 0;

	return 0;
}

static const struct attribute_group xpon_phy_group = {
	.attrs = xpon_phy_attrs,
	.bin_attrs = xpon_phy_bin_attrs,
	.is_bin_visible = xpon_phy_bin_attr_is_visible,
};

static const struct attribute_group *xpon_phy_groups[] = {
	&xpon_phy_group,
	NULL,
};

static void xpon_phy_dev_release(struct device *dev)
{
	struct xpon_phy *phy = container_of(dev, struct xpon_phy, dev);

	ida_free(&xpon_phy_ida, phy->id);
	kfree(phy);
}

static const struct class xpon_phy_class = {
	.name = "xpon_phy",
	.dev_release = xpon_phy_dev_release,
	.dev_groups = xpon_phy_groups,
};

static void xpon_phy_sub_release(struct kref *ref)
{
	struct xpon_phy_sub *sub = container_of(ref, struct xpon_phy_sub, ref);

	fwnode_handle_put(sub->fwnode);
	kfree(sub);
}

static void xpon_phy_sub_work(struct work_struct *work)
{
	struct xpon_phy_sub *sub = container_of(work, struct xpon_phy_sub, work);
	struct xpon_phy_status status = {};
	struct xpon_phy *phy;
	bool do_attach;
	u32 events;

	mutex_lock(&sub->cb_lock);
	mutex_lock(&xpon_phys_lock);
	if (sub->unsubscribed) {
		mutex_unlock(&xpon_phys_lock);
		mutex_unlock(&sub->cb_lock);
		return;
	}
	phy = sub->bound;
	do_attach = sub->pending_attach;
	events = sub->pending_events;
	sub->pending_attach = false;
	sub->pending_events = 0;
	if (phy)
		get_device(&phy->dev);
	mutex_unlock(&xpon_phys_lock);

	if (phy) {
		if (do_attach && sub->notified != phy) {
			sub->notified = phy;
			if (sub->ops->attached)
				sub->ops->attached(sub->priv, phy);
		}
		if (events && sub->notified == phy && sub->ops->event) {
			if (!xpon_phy_get_status(phy, &status))
				sub->ops->event(sub->priv, phy, events, &status);
		}
		put_device(&phy->dev);
	}
	mutex_unlock(&sub->cb_lock);
}

static void xpon_phy_poll_work(struct work_struct *work)
{
	struct xpon_phy *phy = container_of(to_delayed_work(work),
					    struct xpon_phy, poll_work);
	struct xpon_phy_status cur;
	u32 events = 0;
	u32 interval;
	bool active;
	int ret;

	mutex_lock(&phy->op_lock);
	active = phy->registered && phy->powered;
	if (!active) {
		mutex_unlock(&phy->op_lock);
		return;
	}
	memset(&cur, 0, sizeof(cur));
	ret = phy->ops->get_status ? phy->ops->get_status(phy, &cur) : -EOPNOTSUPP;
	if (!ret) {
		if (!phy->last_status_valid) {
			events = XPON_PHY_EVENT_LINK | XPON_PHY_EVENT_LOS |
				 XPON_PHY_EVENT_FEC;
		} else {
			if (cur.ready != phy->last_status.ready ||
			    cur.rx_lock != phy->last_status.rx_lock)
				events |= XPON_PHY_EVENT_LINK;
			if (cur.los != phy->last_status.los ||
			    cur.signal_detect != phy->last_status.signal_detect)
				events |= XPON_PHY_EVENT_LOS;
			if (cur.fec_ds != phy->last_status.fec_ds ||
			    cur.fec_us != phy->last_status.fec_us)
				events |= XPON_PHY_EVENT_FEC;
		}
		phy->last_status = cur;
		phy->last_status_valid = true;
	}
	interval = phy->desc->poll_interval_ms ?: XPON_PHY_DEFAULT_POLL_MS;
	mutex_unlock(&phy->op_lock);

	if (events)
		xpon_phy_notify_event(phy, events);

	if (READ_ONCE(phy->powered) && READ_ONCE(phy->registered))
		mod_delayed_work(system_wq, &phy->poll_work,
				 msecs_to_jiffies(interval));
}

static void xpon_phy_unregister(void *data)
{
	struct xpon_phy *phy = data;

	mutex_lock(&phy->op_lock);
	phy->registered = false;
	phy->powered = false;
	mutex_unlock(&phy->op_lock);

	cancel_delayed_work_sync(&phy->poll_work);

	mutex_lock(&xpon_phys_lock);
	list_del_init(&phy->list);
	for (;;) {
		struct xpon_phy_sub *sub, *found = NULL;

		list_for_each_entry(sub, &xpon_phy_subs, list) {
			if (sub->bound == phy) {
				found = sub;
				sub->bound = NULL;
				sub->pending_attach = false;
				sub->pending_events = 0;
				kref_get(&sub->ref);
				break;
			}
		}
		if (!found)
			break;

		mutex_unlock(&xpon_phys_lock);
		cancel_work_sync(&found->work);
		mutex_lock(&found->cb_lock);
		if (found->notified == phy) {
			found->notified = NULL;
			if (!found->unsubscribed && found->ops->detaching)
				found->ops->detaching(found->priv, phy);
		}
		mutex_unlock(&found->cb_lock);
		kref_put(&found->ref, xpon_phy_sub_release);
		mutex_lock(&xpon_phys_lock);
	}
	mutex_unlock(&xpon_phys_lock);

	device_unregister(&phy->dev);
}

struct xpon_phy *devm_xpon_phy_register(struct device *dev,
					const struct xpon_phy_desc *desc,
					const struct xpon_phy_ops *ops,
					void *drvdata)
{
	struct fwnode_handle *fwnode;
	struct xpon_phy_sub *sub;
	struct xpon_phy *phy;
	int ret;

	if (!dev || !desc || !desc->name || !ops || !desc->modes ||
	    !desc->num_modes)
		return ERR_PTR(-EINVAL);

	phy = kzalloc(sizeof(*phy), GFP_KERNEL);
	if (!phy)
		return ERR_PTR(-ENOMEM);

	phy->id = ida_alloc(&xpon_phy_ida, GFP_KERNEL);
	if (phy->id < 0) {
		ret = phy->id;
		kfree(phy);
		return ERR_PTR(ret);
	}

	INIT_LIST_HEAD(&phy->list);
	mutex_init(&phy->op_lock);
	INIT_DELAYED_WORK(&phy->poll_work, xpon_phy_poll_work);
	phy->provider = dev;
	phy->desc = desc;
	phy->ops = ops;
	phy->drvdata = drvdata;
	phy->registered = true;

	device_initialize(&phy->dev);
	phy->dev.class = &xpon_phy_class;
	phy->dev.parent = dev;
	device_set_node(&phy->dev, dev_fwnode(dev));
	dev_set_name(&phy->dev, "xpon_phy%d", phy->id);

	ret = device_add(&phy->dev);
	if (ret) {
		put_device(&phy->dev);
		return ERR_PTR(ret);
	}

	ret = devm_add_action_or_reset(dev, xpon_phy_unregister, phy);
	if (ret)
		return ERR_PTR(ret);

	fwnode = dev_fwnode(dev);
	mutex_lock(&xpon_phys_lock);
	list_add_tail(&phy->list, &xpon_phys);
	list_for_each_entry(sub, &xpon_phy_subs, list) {
		if (!sub->unsubscribed && !sub->bound && fwnode &&
		    sub->fwnode == fwnode) {
			sub->bound = phy;
			sub->pending_attach = true;
			schedule_work(&sub->work);
		}
	}
	mutex_unlock(&xpon_phys_lock);

	return phy;
}
EXPORT_SYMBOL_GPL(devm_xpon_phy_register);

void xpon_phy_notify_event(struct xpon_phy *phy, u32 events)
{
	struct xpon_phy_sub *sub;

	if (!phy || !events)
		return;

	mutex_lock(&xpon_phys_lock);
	list_for_each_entry(sub, &xpon_phy_subs, list) {
		if (!sub->unsubscribed && sub->bound == phy) {
			sub->pending_events |= events;
			schedule_work(&sub->work);
		}
	}
	mutex_unlock(&xpon_phys_lock);
}
EXPORT_SYMBOL_GPL(xpon_phy_notify_event);

struct xpon_phy_sub *
xpon_phy_subscribe_fwnode(struct fwnode_handle *fwnode,
			  const struct xpon_phy_consumer_ops *ops,
			  void *priv)
{
	struct xpon_phy_sub *sub;
	struct xpon_phy *phy;

	if (!fwnode || !ops)
		return ERR_PTR(-EINVAL);

	sub = kzalloc(sizeof(*sub), GFP_KERNEL);
	if (!sub)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&sub->list);
	kref_init(&sub->ref);
	mutex_init(&sub->cb_lock);
	INIT_WORK(&sub->work, xpon_phy_sub_work);
	sub->fwnode = fwnode_handle_get(fwnode);
	sub->ops = ops;
	sub->priv = priv;

	mutex_lock(&xpon_phys_lock);
	list_add_tail(&sub->list, &xpon_phy_subs);
	list_for_each_entry(phy, &xpon_phys, list) {
		if (dev_fwnode(phy->provider) == fwnode) {
			sub->bound = phy;
			sub->pending_attach = true;
			schedule_work(&sub->work);
			break;
		}
	}
	mutex_unlock(&xpon_phys_lock);

	return sub;
}
EXPORT_SYMBOL_GPL(xpon_phy_subscribe_fwnode);

void xpon_phy_unsubscribe(struct xpon_phy_sub *sub)
{
	if (IS_ERR_OR_NULL(sub))
		return;

	mutex_lock(&xpon_phys_lock);
	sub->unsubscribed = true;
	list_del_init(&sub->list);
	sub->bound = NULL;
	sub->pending_attach = false;
	sub->pending_events = 0;
	mutex_unlock(&xpon_phys_lock);

	cancel_work_sync(&sub->work);
	mutex_lock(&sub->cb_lock);
	sub->notified = NULL;
	mutex_unlock(&sub->cb_lock);

	kref_put(&sub->ref, xpon_phy_sub_release);
}
EXPORT_SYMBOL_GPL(xpon_phy_unsubscribe);

struct xpon_phy *xpon_phy_get(struct xpon_phy *phy)
{
	if (!phy)
		return NULL;
	get_device(&phy->dev);
	return phy;
}
EXPORT_SYMBOL_GPL(xpon_phy_get);

void xpon_phy_put(struct xpon_phy *phy)
{
	if (phy)
		put_device(&phy->dev);
}
EXPORT_SYMBOL_GPL(xpon_phy_put);

void *xpon_phy_get_drvdata(struct xpon_phy *phy)
{
	return phy ? phy->drvdata : NULL;
}
EXPORT_SYMBOL_GPL(xpon_phy_get_drvdata);

struct device *xpon_phy_get_device(struct xpon_phy *phy)
{
	return phy ? &phy->dev : NULL;
}
EXPORT_SYMBOL_GPL(xpon_phy_get_device);

struct device *xpon_phy_get_provider(struct xpon_phy *phy)
{
	return phy ? phy->provider : NULL;
}
EXPORT_SYMBOL_GPL(xpon_phy_get_provider);

const struct xpon_phy_desc *xpon_phy_get_desc(struct xpon_phy *phy)
{
	return phy ? phy->desc : NULL;
}
EXPORT_SYMBOL_GPL(xpon_phy_get_desc);

bool xpon_phy_supports_mode(struct xpon_phy *phy,
			    const struct xpon_link_mode *mode)
{
	size_t i;

	if (!phy || !mode)
		return false;

	for (i = 0; i < phy->desc->num_modes; i++) {
		if (xpon_link_mode_matches(&phy->desc->modes[i], mode))
			return true;
	}
	return false;
}
EXPORT_SYMBOL_GPL(xpon_phy_supports_mode);

int xpon_phy_init(struct xpon_phy *phy)
{
	int ret = 0;

	if (!phy)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->init)
		ret = phy->ops->init(phy);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_init);

void xpon_phy_shutdown(struct xpon_phy *phy)
{
	if (!phy)
		return;

	xpon_phy_power_off(phy);

	mutex_lock(&phy->op_lock);
	if (phy->registered && phy->ops->shutdown)
		phy->ops->shutdown(phy);
	mutex_unlock(&phy->op_lock);
}
EXPORT_SYMBOL_GPL(xpon_phy_shutdown);

int xpon_phy_set_mode(struct xpon_phy *phy, const struct xpon_link_mode *mode)
{
	int ret = 0;

	if (!phy || !mode || !xpon_phy_supports_mode(phy, mode))
		return -EOPNOTSUPP;

	mutex_lock(&phy->op_lock);
	if (!phy->registered) {
		ret = -ENODEV;
		goto out;
	}
	if (phy->ops->set_mode)
		ret = phy->ops->set_mode(phy, mode);
	if (!ret) {
		phy->mode = *mode;
		phy->mode_valid = true;
	}
out:
	mutex_unlock(&phy->op_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_set_mode);

int xpon_phy_get_mode(struct xpon_phy *phy, struct xpon_link_mode *mode)
{
	int ret = 0;

	if (!phy || !mode)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (!phy->mode_valid)
		ret = -ENODATA;
	else
		*mode = phy->mode;
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_get_mode);

int xpon_phy_power_on(struct xpon_phy *phy)
{
	bool start_poll = false;
	int ret = 0;

	if (!phy)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered) {
		ret = -ENODEV;
		goto out;
	}
	if (phy->ops->power_on)
		ret = phy->ops->power_on(phy);
	if (!ret) {
		phy->powered = true;
		phy->last_status_valid = false;
		if (!(phy->desc->capabilities & XPON_PHY_CAP_IRQ_EVENTS) &&
		    phy->ops->get_status)
			start_poll = true;
	}
out:
	mutex_unlock(&phy->op_lock);

	if (start_poll)
		mod_delayed_work(system_wq, &phy->poll_work, 0);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_power_on);

int xpon_phy_power_off(struct xpon_phy *phy)
{
	int ret = 0;

	if (!phy)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	phy->powered = false;
	phy->last_status_valid = false;
	mutex_unlock(&phy->op_lock);

	cancel_delayed_work_sync(&phy->poll_work);

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->power_off)
		ret = phy->ops->power_off(phy);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_power_off);

int xpon_phy_reset_rx(struct xpon_phy *phy)
{
	int ret = -EOPNOTSUPP;

	if (!phy)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->reset_rx)
		ret = phy->ops->reset_rx(phy);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_reset_rx);

int xpon_phy_set_tx_enable(struct xpon_phy *phy, bool enable)
{
	int ret = 0;

	if (!phy)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->set_tx_enable)
		ret = phy->ops->set_tx_enable(phy, enable);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_set_tx_enable);

int xpon_phy_set_tx_mode(struct xpon_phy *phy, enum xpon_phy_tx_mode mode)
{
	int ret = -EOPNOTSUPP;

	if (!phy)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->set_tx_mode)
		ret = phy->ops->set_tx_mode(phy, mode);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_set_tx_mode);

int xpon_phy_set_gpon_overhead(struct xpon_phy *phy,
			       const struct xpon_phy_gpon_overhead *ovh)
{
	int ret = -EOPNOTSUPP;

	if (!phy || !ovh)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->set_gpon_overhead)
		ret = phy->ops->set_gpon_overhead(phy, ovh);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_set_gpon_overhead);

int xpon_phy_set_gpon_ext_preamble(struct xpon_phy *phy,
				   const struct xpon_phy_gpon_ext_preamble *ext)
{
	int ret = -EOPNOTSUPP;

	if (!phy || !ext)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->set_gpon_ext_preamble)
		ret = phy->ops->set_gpon_ext_preamble(phy, ext);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_set_gpon_ext_preamble);

int xpon_phy_set_gpon_state(struct xpon_phy *phy,
			    enum xpon_phy_gpon_state state)
{
	int ret = -EOPNOTSUPP;

	if (!phy)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->set_gpon_state)
		ret = phy->ops->set_gpon_state(phy, state);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_set_gpon_state);

int xpon_phy_set_gpon_bit_delay(struct xpon_phy *phy, u8 delay_bits)
{
	int ret = -EOPNOTSUPP;

	if (!phy)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->set_gpon_bit_delay)
		ret = phy->ops->set_gpon_bit_delay(phy, delay_bits);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_set_gpon_bit_delay);

int xpon_phy_set_burst_profile(struct xpon_phy *phy,
			       const struct xpon_phy_burst_profile *profile)
{
	int ret = -EOPNOTSUPP;

	if (!phy || !profile)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->set_burst_profile)
		ret = phy->ops->set_burst_profile(phy, profile);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_set_burst_profile);

int xpon_phy_set_epon_timing(struct xpon_phy *phy,
			     const struct xpon_phy_epon_timing *timing)
{
	int ret = -EOPNOTSUPP;

	if (!phy || !timing)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->set_epon_timing)
		ret = phy->ops->set_epon_timing(phy, timing);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_set_epon_timing);

int xpon_phy_get_status(struct xpon_phy *phy, struct xpon_phy_status *status)
{
	int ret = -EOPNOTSUPP;

	if (!phy || !status)
		return -EINVAL;

	memset(status, 0, sizeof(*status));
	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->get_status)
		ret = phy->ops->get_status(phy, status);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_get_status);

int xpon_phy_get_stats(struct xpon_phy *phy, struct xpon_phy_stats *stats,
		       u32 mask)
{
	int ret = -EOPNOTSUPP;

	if (!phy || !stats)
		return -EINVAL;

	memset(stats, 0, sizeof(*stats));
	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (phy->ops->get_stats)
		ret = phy->ops->get_stats(phy, stats, mask);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_get_stats);

int xpon_phy_take_bip(struct xpon_phy *phy, u32 *count)
{
	if (!phy || !count)
		return -EINVAL;
	if (!READ_ONCE(phy->registered))
		return -ENODEV;
	if (!phy->ops->take_bip)
		return -EOPNOTSUPP;
	return phy->ops->take_bip(phy, count);
}
EXPORT_SYMBOL_GPL(xpon_phy_take_bip);

int xpon_phy_get_sset_count(struct xpon_phy *phy)
{
	int ret = -EOPNOTSUPP;

	if (!phy)
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered)
		ret = -ENODEV;
	else if (xpon_phy_has_debug_stats(phy))
		ret = phy->ops->get_sset_count(phy);
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_get_sset_count);

int xpon_phy_get_strings(struct xpon_phy *phy, u8 *data, size_t count)
{
	int cnt, ret = -EOPNOTSUPP;

	if (!phy || (!data && count))
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered) {
		ret = -ENODEV;
	} else if (xpon_phy_has_debug_stats(phy)) {
		cnt = phy->ops->get_sset_count(phy);
		if (cnt < 0)
			ret = cnt;
		else if (count < (size_t)cnt)
			ret = -ENOSPC;
		else {
			if (cnt > 0)
				phy->ops->get_strings(phy, data);
			ret = cnt;
		}
	}
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_get_strings);

int xpon_phy_get_debug_values(struct xpon_phy *phy, u64 *data, size_t count)
{
	int cnt, ret = -EOPNOTSUPP;

	if (!phy || (!data && count))
		return -EINVAL;

	mutex_lock(&phy->op_lock);
	if (!phy->registered) {
		ret = -ENODEV;
	} else if (xpon_phy_has_debug_stats(phy)) {
		cnt = phy->ops->get_sset_count(phy);
		if (cnt < 0) {
			ret = cnt;
		} else if (count < (size_t)cnt) {
			ret = -ENOSPC;
		} else if (cnt == 0) {
			ret = 0;
		} else {
			ret = phy->ops->get_debug_stats(phy, data);
			if (!ret)
				ret = cnt;
		}
	}
	mutex_unlock(&phy->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_get_debug_values);

int xpon_phy_get_debug_stats(struct xpon_phy *phy, u8 **names, u64 **values,
			     size_t *count)
{
	u8 *n = NULL;
	u64 *v = NULL;
	int cnt, ret = 0;

	if (!phy || !names || !values || !count)
		return -EINVAL;

	*names = NULL;
	*values = NULL;
	*count = 0;

	mutex_lock(&phy->op_lock);
	if (!phy->registered) {
		ret = -ENODEV;
		goto out_unlock;
	}
	if (!xpon_phy_has_debug_stats(phy)) {
		ret = -EOPNOTSUPP;
		goto out_unlock;
	}
	cnt = phy->ops->get_sset_count(phy);
	if (cnt <= 0) {
		ret = cnt < 0 ? cnt : 0;
		goto out_unlock;
	}

	n = kcalloc(cnt, ETH_GSTRING_LEN, GFP_KERNEL);
	v = kcalloc(cnt, sizeof(*v), GFP_KERNEL);
	if (!n || !v) {
		ret = -ENOMEM;
		goto out_free;
	}

	phy->ops->get_strings(phy, n);
	ret = phy->ops->get_debug_stats(phy, v);
	if (ret)
		goto out_free;

	mutex_unlock(&phy->op_lock);
	*names = n;
	*values = v;
	*count = cnt;
	return 0;

out_free:
	kfree(n);
	kfree(v);
out_unlock:
	mutex_unlock(&phy->op_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_phy_get_debug_stats);

static int __init xpon_phy_core_init(void)
{
	return class_register(&xpon_phy_class);
}

static void __exit xpon_phy_core_exit(void)
{
	class_unregister(&xpon_phy_class);
}

subsys_initcall(xpon_phy_core_init);
module_exit(xpon_phy_core_exit);

MODULE_DESCRIPTION("Digital xPON PHY (PCS/PMA/SerDes) subsystem");
MODULE_LICENSE("GPL");
