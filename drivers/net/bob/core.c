// SPDX-License-Identifier: GPL-2.0-only
/*
 * BOSA-on-Board (BoB) optical frontend core subsystem.
 *
 * Models soldered analog optical frontends (LDD/LA, APD controllers, BoB MCUs)
 * independently from PHYLIB/phylink and digital xPON PHYs, with asynchronous
 * consumer subscriptions, declarative mode/rate capability matching, and
 * normalized telemetry.
 */

#include <linux/bob.h>
#include <linux/debugfs.h>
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
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

struct bob_device {
	struct device dev;
	struct device *provider;
	struct device *hwmon_dev;
	struct dentry *debugfs;
	const struct bob_desc *desc;
	const struct bob_ops *ops;
	void *drvdata;

	struct list_head list;
	struct mutex op_lock;
	bool registered;
	bool ready;

	struct bob_mode mode;
	bool mode_valid;

	struct bob_telemetry telem_cache;
	unsigned long telem_expires;
	bool telem_cache_valid;

	int id;
};

struct bob_sub {
	struct list_head list;
	struct kref ref;
	struct fwnode_handle *fwnode;
	const struct bob_consumer_ops *ops;
	void *priv;

	/* Serializes callbacks with each other, unregister and unsubscribe. */
	struct mutex cb_lock;
	struct work_struct work;
	struct bob_device *bound;
	struct bob_device *notified;
	bool pending_attach;
	bool pending_ready;
	u32 pending_events;
	bool unsubscribed;
};

static DEFINE_IDA(bob_ida);
static DEFINE_MUTEX(bobs_lock);
static LIST_HEAD(bob_devices);
static LIST_HEAD(bob_subs);
static struct dentry *bob_debugfs_root;

const char *bob_protocol_name(enum bob_protocol protocol)
{
	switch (protocol) {
	case BOB_PROTO_ETHERNET:
		return "ethernet";
	case BOB_PROTO_GPON:
		return "gpon";
	case BOB_PROTO_EPON:
		return "epon";
	case BOB_PROTO_XGPON:
		return "xgpon";
	case BOB_PROTO_XGSPON:
		return "xgspon";
	case BOB_PROTO_XEPON:
		return "xepon";
	case BOB_PROTO_NGPON2:
		return "ngpon2";
	case BOB_PROTO_25GSPON:
		return "25gspon";
	case BOB_PROTO_50GPON:
		return "50gpon";
	case BOB_PROTO_25GEPON:
		return "25gepon";
	case BOB_PROTO_50GEPON:
		return "50gepon";
	case BOB_PROTO_UNSPEC:
	default:
		return "unspecified";
	}
}
EXPORT_SYMBOL_GPL(bob_protocol_name);

static bool bob_mode_matches(const struct bob_mode *cap,
			     const struct bob_mode *req)
{
	if (cap->protocol != req->protocol)
		return false;
	if (cap->tx_rate_mbps && req->tx_rate_mbps &&
	    cap->tx_rate_mbps != req->tx_rate_mbps)
		return false;
	if (cap->rx_rate_mbps && req->rx_rate_mbps &&
	    cap->rx_rate_mbps != req->rx_rate_mbps)
		return false;
	return true;
}

static ssize_t vendor_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct bob_device *bob = container_of(dev, struct bob_device, dev);

	return sysfs_emit(buf, "%s\n", bob->desc->vendor_name ?: "unknown");
}
static DEVICE_ATTR_RO(vendor);

static ssize_t model_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct bob_device *bob = container_of(dev, struct bob_device, dev);

	return sysfs_emit(buf, "%s\n",
			  bob->desc->part_number ?: bob->desc->name);
}
static DEVICE_ATTR_RO(model);

static ssize_t type_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct bob_device *bob = container_of(dev, struct bob_device, dev);

	return sysfs_emit(buf, "%s\n", bob->desc->type ?: "bob");
}
static DEVICE_ATTR_RO(type);

static ssize_t capabilities_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct bob_device *bob = container_of(dev, struct bob_device, dev);

	return sysfs_emit(buf, "0x%08x\n", bob->desc->capabilities);
}
static DEVICE_ATTR_RO(capabilities);

static ssize_t supported_modes_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct bob_device *bob = container_of(dev, struct bob_device, dev);
	const struct bob_mode *modes;
	size_t i, count;
	ssize_t len = 0;
	int ret;

	ret = bob_get_modes(bob, &modes, &count);
	if (ret)
		return ret;

	for (i = 0; i < count; i++) {
		len += sysfs_emit_at(buf, len, "%s%s(%u/%u)",
				     len ? " " : "",
				     bob_protocol_name(modes[i].protocol),
				     modes[i].rx_rate_mbps,
				     modes[i].tx_rate_mbps);
	}

	return len + sysfs_emit_at(buf, len, "\n");
}
static DEVICE_ATTR_RO(supported_modes);

static ssize_t mode_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct bob_device *bob = container_of(dev, struct bob_device, dev);
	struct bob_mode mode;
	int ret;

	ret = bob_get_mode(bob, &mode);
	if (ret == -ENODATA)
		return sysfs_emit(buf, "unspecified\n");
	if (ret)
		return ret;

	return sysfs_emit(buf, "%s(%u/%u)\n",
			  bob_protocol_name(mode.protocol),
			  mode.rx_rate_mbps, mode.tx_rate_mbps);
}
static DEVICE_ATTR_RO(mode);

#define BOB_STATE_ATTR(_name, _flag, _member) \
static ssize_t _name##_show(struct device *dev, \
			    struct device_attribute *attr, char *buf) \
{ \
	struct bob_device *bob = container_of(dev, struct bob_device, dev); \
	struct bob_state state; \
	int ret; \
\
	ret = bob_get_state(bob, &state); \
	if (ret == -EOPNOTSUPP) \
		return -ENODATA; \
	if (ret) \
		return ret; \
	if (!(state.valid & (_flag))) \
		return -ENODATA; \
	return sysfs_emit(buf, "%u\n", state._member); \
} \
static DEVICE_ATTR_RO(_name)

BOB_STATE_ATTR(present, BOB_STATE_F_PRESENT, present);
BOB_STATE_ATTR(ready, BOB_STATE_F_READY, ready);
BOB_STATE_ATTR(calibrated, BOB_STATE_F_CALIBRATED, calibrated);
BOB_STATE_ATTR(rx_los, BOB_STATE_F_RX_LOS, rx_los);
BOB_STATE_ATTR(tx_fault, BOB_STATE_F_TX_FAULT, tx_fault);
BOB_STATE_ATTR(tx_enabled, BOB_STATE_F_TX_ENABLED, tx_enabled);
BOB_STATE_ATTR(rogue_onu, BOB_STATE_F_ROGUE_ONU, rogue_onu);

static ssize_t alarms_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct bob_device *bob = container_of(dev, struct bob_device, dev);
	struct bob_telemetry telem;
	int ret;

	ret = bob_get_telemetry(bob, &telem);
	if (ret)
		return ret;
	if (!(telem.valid & BOB_TELEM_F_ALARMS))
		return -ENODATA;

	return sysfs_emit(buf, "0x%08x\n", telem.alarms);
}
static DEVICE_ATTR_RO(alarms);

static struct attribute *bob_attrs[] = {
	&dev_attr_vendor.attr,
	&dev_attr_model.attr,
	&dev_attr_type.attr,
	&dev_attr_capabilities.attr,
	&dev_attr_supported_modes.attr,
	&dev_attr_mode.attr,
	&dev_attr_present.attr,
	&dev_attr_ready.attr,
	&dev_attr_calibrated.attr,
	&dev_attr_rx_los.attr,
	&dev_attr_tx_fault.attr,
	&dev_attr_tx_enabled.attr,
	&dev_attr_rogue_onu.attr,
	&dev_attr_alarms.attr,
	NULL,
};

#define BOB_DEBUG_LINE_LEN	73

static bool bob_has_debug_stats(const struct bob_device *bob)
{
	return bob->ops->get_sset_count && bob->ops->get_strings &&
	       bob->ops->get_stats;
}

static ssize_t debug_stats_read(struct file *filp, struct kobject *kobj,
				const struct bin_attribute *attr, char *buf,
				loff_t off, size_t count)
{
	struct bob_device *bob = container_of(kobj_to_dev(kobj),
					      struct bob_device, dev);
	size_t total, idx, written = 0;
	u8 *names = NULL;
	u64 *values = NULL;
	u32 rem;
	int cnt, ret;

	if (off < 0 || !count)
		return 0;

	cnt = bob_get_sset_count(bob);
	if (cnt == -EOPNOTSUPP || cnt == 0)
		return 0;
	if (cnt < 0)
		return cnt;
	if (off >= (loff_t)cnt * BOB_DEBUG_LINE_LEN)
		return 0;

	ret = bob_get_debug_stats(bob, &names, &values, &total);
	if (ret)
		return ret;
	if (off >= (loff_t)total * BOB_DEBUG_LINE_LEN)
		goto out;

	idx = div_u64_rem((u64)off, BOB_DEBUG_LINE_LEN, &rem);
	while (written < count && idx < total) {
		char line[BOB_DEBUG_LINE_LEN + 1];
		size_t chunk;

		scnprintf(line, sizeof(line), "%-31.31s: %20llu 0x%016llx\n",
			  names + idx * ETH_GSTRING_LEN,
			  values[idx], values[idx]);
		chunk = min_t(size_t, count - written,
			      BOB_DEBUG_LINE_LEN - rem);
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

static const struct bin_attribute *const bob_bin_attrs[] = {
	&bin_attr_debug_stats,
	NULL,
};

static umode_t bob_bin_attr_is_visible(struct kobject *kobj,
				       const struct bin_attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct bob_device *bob = container_of(dev, struct bob_device, dev);

	if (attr == &bin_attr_debug_stats)
		return bob_has_debug_stats(bob) ? 0444 : 0;

	return 0;
}

static umode_t bob_attr_is_visible(struct kobject *kobj,
				   struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct bob_device *bob = container_of(dev, struct bob_device, dev);
	u32 caps = bob->desc->capabilities;

	if (attr == &dev_attr_present.attr || attr == &dev_attr_ready.attr ||
	    attr == &dev_attr_calibrated.attr)
		return bob->ops->get_state ? 0444 : 0;
	if (attr == &dev_attr_rx_los.attr)
		return caps & BOB_CAP_RX_LOS ? 0444 : 0;
	if (attr == &dev_attr_tx_fault.attr)
		return caps & BOB_CAP_TX_FAULT ? 0444 : 0;
	if (attr == &dev_attr_tx_enabled.attr)
		return bob->ops->tx_enable || (caps & BOB_CAP_TX_DISABLE) ? 0444 : 0;
	if (attr == &dev_attr_rogue_onu.attr)
		return caps & BOB_CAP_ROGUE_ONU ? 0444 : 0;
	if (attr == &dev_attr_alarms.attr)
		return caps & BOB_CAP_ALARMS ? 0444 : 0;

	return 0444;
}

static const struct attribute_group bob_attr_group = {
	.attrs = bob_attrs,
	.bin_attrs = bob_bin_attrs,
	.is_visible = bob_attr_is_visible,
	.is_bin_visible = bob_bin_attr_is_visible,
};

static const struct attribute_group *bob_attr_groups[] = {
	&bob_attr_group,
	NULL,
};

static void bob_dev_release(struct device *dev)
{
	struct bob_device *bob = container_of(dev, struct bob_device, dev);

	ida_free(&bob_ida, bob->id);
	kfree(bob);
}

static const struct class bob_class = {
	.name = "bob",
	.dev_release = bob_dev_release,
	.dev_groups = bob_attr_groups,
};

static void bob_sub_release(struct kref *ref)
{
	struct bob_sub *sub = container_of(ref, struct bob_sub, ref);

	fwnode_handle_put(sub->fwnode);
	kfree(sub);
}

static void bob_sub_work(struct work_struct *work)
{
	struct bob_sub *sub = container_of(work, struct bob_sub, work);
	struct bob_device *bob;
	bool do_attach, do_ready;
	u32 events;

	mutex_lock(&sub->cb_lock);
	mutex_lock(&bobs_lock);
	if (sub->unsubscribed) {
		mutex_unlock(&bobs_lock);
		mutex_unlock(&sub->cb_lock);
		return;
	}
	bob = sub->bound;
	do_attach = sub->pending_attach;
	do_ready = sub->pending_ready;
	events = sub->pending_events;
	sub->pending_attach = false;
	sub->pending_ready = false;
	sub->pending_events = 0;
	if (bob)
		get_device(&bob->dev);
	mutex_unlock(&bobs_lock);

	if (bob) {
		if (do_attach && sub->notified != bob) {
			sub->notified = bob;
			if (sub->ops->attached)
				sub->ops->attached(sub->priv, bob);
		}
		if (do_ready && sub->notified == bob && sub->ops->ready)
			sub->ops->ready(sub->priv, bob);
		if (events && sub->notified == bob && sub->ops->event)
			sub->ops->event(sub->priv, bob, events);
		put_device(&bob->dev);
	}
	mutex_unlock(&sub->cb_lock);
}

static int bob_diag_show(struct seq_file *s, void *unused)
{
	struct bob_device *bob = s->private;

	mutex_lock(&bob->op_lock);
	if (bob->registered && bob->ops->diag_show)
		bob->ops->diag_show(bob, s);
	mutex_unlock(&bob->op_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(bob_diag);

static void bob_unregister(void *data)
{
	struct bob_device *bob = data;

	debugfs_remove_recursive(bob->debugfs);
	bob->debugfs = NULL;

	mutex_lock(&bob->op_lock);
	bob->registered = false;
	mutex_unlock(&bob->op_lock);

	mutex_lock(&bobs_lock);
	list_del_init(&bob->list);
	for (;;) {
		struct bob_sub *sub, *found = NULL;

		list_for_each_entry(sub, &bob_subs, list) {
			if (sub->bound == bob) {
				found = sub;
				sub->bound = NULL;
				sub->pending_attach = false;
				sub->pending_ready = false;
				sub->pending_events = 0;
				kref_get(&sub->ref);
				break;
			}
		}
		if (!found)
			break;

		mutex_unlock(&bobs_lock);
		cancel_work_sync(&found->work);
		mutex_lock(&found->cb_lock);
		if (found->notified == bob) {
			found->notified = NULL;
			if (!found->unsubscribed && found->ops->detaching)
				found->ops->detaching(found->priv, bob);
		}
		mutex_unlock(&found->cb_lock);
		kref_put(&found->ref, bob_sub_release);
		mutex_lock(&bobs_lock);
	}
	mutex_unlock(&bobs_lock);

	if (bob->desc->groups)
		sysfs_remove_groups(&bob->dev.kobj, bob->desc->groups);
	device_unregister(&bob->dev);
}

struct bob_device *devm_bob_register(struct device *dev,
				     const struct bob_desc *desc,
				     const struct bob_ops *ops,
				     void *drvdata)
{
	struct bob_device *bob;
	struct bob_sub *sub;
	struct fwnode_handle *fwnode;
	int ret;

	if (!dev || !desc || !desc->name || !ops)
		return ERR_PTR(-EINVAL);

	bob = kzalloc(sizeof(*bob), GFP_KERNEL);
	if (!bob)
		return ERR_PTR(-ENOMEM);

	bob->id = ida_alloc(&bob_ida, GFP_KERNEL);
	if (bob->id < 0) {
		ret = bob->id;
		kfree(bob);
		return ERR_PTR(ret);
	}

	INIT_LIST_HEAD(&bob->list);
	mutex_init(&bob->op_lock);
	bob->provider = dev;
	bob->desc = desc;
	bob->ops = ops;
	bob->drvdata = drvdata;
	bob->registered = true;
	bob->ready = !(desc->flags & BOB_DESC_F_ASYNC_CALIB);

	device_initialize(&bob->dev);
	bob->dev.class = &bob_class;
	bob->dev.parent = dev;
	device_set_node(&bob->dev, dev_fwnode(dev));
	dev_set_name(&bob->dev, "bob%d", bob->id);

	ret = device_add(&bob->dev);
	if (ret) {
		put_device(&bob->dev);
		return ERR_PTR(ret);
	}

	if (desc->groups) {
		ret = sysfs_create_groups(&bob->dev.kobj, desc->groups);
		if (ret) {
			device_unregister(&bob->dev);
			return ERR_PTR(ret);
		}
	}

	if (desc->flags & BOB_DESC_F_REGISTER_HWMON) {
		struct device *hdev = devm_bob_hwmon_register(bob);

		if (IS_ERR(hdev)) {
			dev_warn(dev, "bob: failed to register hwmon bridge: %ld\n",
				 PTR_ERR(hdev));
		} else {
			bob->hwmon_dev = hdev;
		}
	}

	if (bob_debugfs_root && ops->diag_show) {
		bob->debugfs = debugfs_create_dir(dev_name(&bob->dev),
						  bob_debugfs_root);
		debugfs_create_file("diag", 0444, bob->debugfs, bob,
				    &bob_diag_fops);
	}

	ret = devm_add_action_or_reset(dev, bob_unregister, bob);
	if (ret)
		return ERR_PTR(ret);

	fwnode = dev_fwnode(dev);
	mutex_lock(&bobs_lock);
	list_add_tail(&bob->list, &bob_devices);
	list_for_each_entry(sub, &bob_subs, list) {
		if (!sub->unsubscribed && !sub->bound && fwnode &&
		    sub->fwnode == fwnode) {
			sub->bound = bob;
			sub->pending_attach = true;
			sub->pending_ready = bob->ready;
			schedule_work(&sub->work);
		}
	}
	mutex_unlock(&bobs_lock);

	return bob;
}
EXPORT_SYMBOL_GPL(devm_bob_register);

struct bob_sub *bob_subscribe_fwnode(struct fwnode_handle *fwnode,
				     const struct bob_consumer_ops *ops,
				     void *priv)
{
	struct bob_device *bob;
	struct bob_sub *sub;

	if (!fwnode || !ops)
		return ERR_PTR(-EINVAL);

	sub = kzalloc(sizeof(*sub), GFP_KERNEL);
	if (!sub)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&sub->list);
	kref_init(&sub->ref);
	mutex_init(&sub->cb_lock);
	INIT_WORK(&sub->work, bob_sub_work);
	sub->fwnode = fwnode_handle_get(fwnode);
	sub->ops = ops;
	sub->priv = priv;

	mutex_lock(&bobs_lock);
	list_add_tail(&sub->list, &bob_subs);
	list_for_each_entry(bob, &bob_devices, list) {
		if (dev_fwnode(bob->provider) == fwnode) {
			sub->bound = bob;
			sub->pending_attach = true;
			sub->pending_ready = bob->ready;
			schedule_work(&sub->work);
			break;
		}
	}
	mutex_unlock(&bobs_lock);

	return sub;
}
EXPORT_SYMBOL_GPL(bob_subscribe_fwnode);

void bob_unsubscribe(struct bob_sub *sub)
{
	struct bob_device *bob;

	if (IS_ERR_OR_NULL(sub))
		return;

	mutex_lock(&bobs_lock);
	sub->unsubscribed = true;
	list_del_init(&sub->list);
	bob = sub->bound;
	sub->bound = NULL;
	sub->pending_attach = false;
	sub->pending_ready = false;
	sub->pending_events = 0;
	mutex_unlock(&bobs_lock);

	cancel_work_sync(&sub->work);
	mutex_lock(&sub->cb_lock);
	sub->notified = NULL;
	mutex_unlock(&sub->cb_lock);

	kref_put(&sub->ref, bob_sub_release);
}
EXPORT_SYMBOL_GPL(bob_unsubscribe);

void bob_notify_ready(struct bob_device *bob)
{
	struct bob_sub *sub;

	if (!bob)
		return;

	mutex_lock(&bobs_lock);
	bob->ready = true;
	list_for_each_entry(sub, &bob_subs, list) {
		if (!sub->unsubscribed && sub->bound == bob) {
			sub->pending_ready = true;
			schedule_work(&sub->work);
		}
	}
	mutex_unlock(&bobs_lock);
}
EXPORT_SYMBOL_GPL(bob_notify_ready);

void bob_notify_event(struct bob_device *bob, u32 events)
{
	struct bob_sub *sub;

	if (!bob || !events)
		return;

	mutex_lock(&bobs_lock);
	list_for_each_entry(sub, &bob_subs, list) {
		if (!sub->unsubscribed && sub->bound == bob) {
			sub->pending_events |= events;
			schedule_work(&sub->work);
		}
	}
	mutex_unlock(&bobs_lock);
}
EXPORT_SYMBOL_GPL(bob_notify_event);

struct bob_device *bob_get(struct bob_device *bob)
{
	if (!bob)
		return NULL;
	get_device(&bob->dev);
	return bob;
}
EXPORT_SYMBOL_GPL(bob_get);

void bob_put(struct bob_device *bob)
{
	if (bob)
		put_device(&bob->dev);
}
EXPORT_SYMBOL_GPL(bob_put);

void *bob_get_drvdata(struct bob_device *bob)
{
	return bob ? bob->drvdata : NULL;
}
EXPORT_SYMBOL_GPL(bob_get_drvdata);

struct bob_device *bob_from_dev(struct device *dev)
{
	if (!dev || dev->class != &bob_class)
		return NULL;
	return container_of(dev, struct bob_device, dev);
}
EXPORT_SYMBOL_GPL(bob_from_dev);

struct device *bob_get_device(struct bob_device *bob)
{
	return bob ? &bob->dev : NULL;
}
EXPORT_SYMBOL_GPL(bob_get_device);

struct device *bob_get_provider(struct bob_device *bob)
{
	return bob ? bob->provider : NULL;
}
EXPORT_SYMBOL_GPL(bob_get_provider);

struct device *bob_get_hwmon(struct bob_device *bob)
{
	return bob ? bob->hwmon_dev : NULL;
}
EXPORT_SYMBOL_GPL(bob_get_hwmon);

const struct bob_desc *bob_get_desc(struct bob_device *bob)
{
	return bob ? bob->desc : NULL;
}
EXPORT_SYMBOL_GPL(bob_get_desc);

int bob_get_modes(struct bob_device *bob, const struct bob_mode **modes,
		  size_t *num_modes)
{
	int ret = 0;

	if (!bob || !modes || !num_modes)
		return -EINVAL;

	mutex_lock(&bob->op_lock);
	if (!bob->registered) {
		ret = -ENODEV;
	} else if (bob->ops->get_modes) {
		ret = bob->ops->get_modes(bob, modes, num_modes);
	} else {
		*modes = bob->desc->modes;
		*num_modes = bob->desc->num_modes;
	}
	mutex_unlock(&bob->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_get_modes);

bool bob_supports_mode(struct bob_device *bob, const struct bob_mode *mode)
{
	const struct bob_mode *modes;
	size_t i, count;

	if (!bob || !mode || bob_get_modes(bob, &modes, &count))
		return false;

	for (i = 0; i < count; i++) {
		if (bob_mode_matches(&modes[i], mode))
			return true;
	}

	return false;
}
EXPORT_SYMBOL_GPL(bob_supports_mode);

int bob_set_mode(struct bob_device *bob, const struct bob_mode *mode)
{
	int ret = 0;

	if (!bob || !mode || mode->protocol == BOB_PROTO_UNSPEC)
		return -EINVAL;

	mutex_lock(&bob->op_lock);
	if (!bob->registered) {
		ret = -ENODEV;
		goto out;
	}
	if (bob->ops->set_mode)
		ret = bob->ops->set_mode(bob, mode);
	if (!ret) {
		bob->mode = *mode;
		bob->mode_valid = true;
		bob->telem_cache_valid = false;
	}
out:
	mutex_unlock(&bob->op_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bob_set_mode);

int bob_get_mode(struct bob_device *bob, struct bob_mode *mode)
{
	int ret = 0;

	if (!bob || !mode)
		return -EINVAL;

	mutex_lock(&bob->op_lock);
	if (!bob->registered)
		ret = -ENODEV;
	else if (!bob->mode_valid)
		ret = -ENODATA;
	else
		*mode = bob->mode;
	mutex_unlock(&bob->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_get_mode);

int bob_tx_enable(struct bob_device *bob, bool enable)
{
	int ret = 0;

	if (!bob)
		return -EINVAL;

	mutex_lock(&bob->op_lock);
	if (!bob->registered)
		ret = -ENODEV;
	else if (bob->ops->tx_enable)
		ret = bob->ops->tx_enable(bob, enable);
	if (!ret)
		bob->telem_cache_valid = false;
	mutex_unlock(&bob->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_tx_enable);

int bob_tx_rearm(struct bob_device *bob)
{
	int ret = -EOPNOTSUPP;

	if (!bob)
		return -EINVAL;

	mutex_lock(&bob->op_lock);
	if (!bob->registered)
		ret = -ENODEV;
	else if (bob->ops->tx_rearm)
		ret = bob->ops->tx_rearm(bob);
	mutex_unlock(&bob->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_tx_rearm);

int bob_tx_timing_calibrate(struct bob_device *bob)
{
	int ret = -EOPNOTSUPP;

	if (!bob)
		return -EINVAL;

	mutex_lock(&bob->op_lock);
	if (!bob->registered)
		ret = -ENODEV;
	else if (bob->ops->tx_timing_calibrate)
		ret = bob->ops->tx_timing_calibrate(bob);
	mutex_unlock(&bob->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_tx_timing_calibrate);

int bob_set_apd_enable(struct bob_device *bob, bool enable)
{
	int ret = -EOPNOTSUPP;

	if (!bob)
		return -EINVAL;

	mutex_lock(&bob->op_lock);
	if (!bob->registered)
		ret = -ENODEV;
	else if (bob->ops->set_apd_enable)
		ret = bob->ops->set_apd_enable(bob, enable);
	mutex_unlock(&bob->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_set_apd_enable);

int bob_get_state(struct bob_device *bob, struct bob_state *state)
{
	int ret = -EOPNOTSUPP;

	if (!bob || !state)
		return -EINVAL;

	memset(state, 0, sizeof(*state));
	mutex_lock(&bob->op_lock);
	if (!bob->registered) {
		ret = -ENODEV;
	} else if (bob->ops->get_state) {
		ret = bob->ops->get_state(bob, state);
		if (!ret && !(state->valid & BOB_STATE_F_READY)) {
			state->valid |= BOB_STATE_F_READY;
			state->ready = bob->ready;
		}
	}
	mutex_unlock(&bob->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_get_state);

int bob_get_telemetry(struct bob_device *bob, struct bob_telemetry *telem)
{
	int ret;

	if (!bob || !telem)
		return -EINVAL;

	memset(telem, 0, sizeof(*telem));
	mutex_lock(&bob->op_lock);
	if (!bob->registered) {
		ret = -ENODEV;
		goto out;
	}
	if (!bob->ops->get_telemetry) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (bob->desc->telemetry_cache_ms && bob->telem_cache_valid &&
	    time_before(jiffies, bob->telem_expires)) {
		*telem = bob->telem_cache;
		ret = 0;
		goto out;
	}

	ret = bob->ops->get_telemetry(bob, telem);
	if (!ret && bob->desc->telemetry_cache_ms) {
		bob->telem_cache = *telem;
		bob->telem_expires =
			jiffies + msecs_to_jiffies(bob->desc->telemetry_cache_ms);
		bob->telem_cache_valid = true;
	}
out:
	mutex_unlock(&bob->op_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bob_get_telemetry);

void bob_invalidate_telemetry(struct bob_device *bob)
{
	if (!bob)
		return;

	mutex_lock(&bob->op_lock);
	bob->telem_cache_valid = false;
	mutex_unlock(&bob->op_lock);
}
EXPORT_SYMBOL_GPL(bob_invalidate_telemetry);

int bob_read_page(struct bob_device *bob, u8 i2c_addr, u8 page,
		  u8 offset, void *buf, size_t len)
{
	int ret = -EOPNOTSUPP;

	if (!bob || !buf || !len)
		return -EINVAL;

	mutex_lock(&bob->op_lock);
	if (!bob->registered)
		ret = -ENODEV;
	else if (bob->ops->read_page)
		ret = bob->ops->read_page(bob, i2c_addr, page, offset, buf, len);
	mutex_unlock(&bob->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_read_page);

int bob_get_sset_count(struct bob_device *bob)
{
	int ret = -EOPNOTSUPP;

	if (!bob)
		return -EINVAL;

	mutex_lock(&bob->op_lock);
	if (!bob->registered)
		ret = -ENODEV;
	else if (bob_has_debug_stats(bob))
		ret = bob->ops->get_sset_count(bob);
	mutex_unlock(&bob->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_get_sset_count);

int bob_get_strings(struct bob_device *bob, u8 *data, size_t count)
{
	int cnt, ret = -EOPNOTSUPP;

	if (!bob || (!data && count))
		return -EINVAL;

	mutex_lock(&bob->op_lock);
	if (!bob->registered) {
		ret = -ENODEV;
	} else if (bob_has_debug_stats(bob)) {
		cnt = bob->ops->get_sset_count(bob);
		if (cnt < 0)
			ret = cnt;
		else if (count < (size_t)cnt)
			ret = -ENOSPC;
		else {
			if (cnt > 0)
				bob->ops->get_strings(bob, data);
			ret = cnt;
		}
	}
	mutex_unlock(&bob->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_get_strings);

int bob_get_stats(struct bob_device *bob, u64 *data, size_t count)
{
	int cnt, ret = -EOPNOTSUPP;

	if (!bob || (!data && count))
		return -EINVAL;

	mutex_lock(&bob->op_lock);
	if (!bob->registered) {
		ret = -ENODEV;
	} else if (bob_has_debug_stats(bob)) {
		cnt = bob->ops->get_sset_count(bob);
		if (cnt < 0) {
			ret = cnt;
		} else if (count < (size_t)cnt) {
			ret = -ENOSPC;
		} else if (cnt == 0) {
			ret = 0;
		} else {
			ret = bob->ops->get_stats(bob, data);
			if (!ret)
				ret = cnt;
		}
	}
	mutex_unlock(&bob->op_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_get_stats);

int bob_get_debug_stats(struct bob_device *bob, u8 **names, u64 **values,
			size_t *count)
{
	u8 *n = NULL;
	u64 *v = NULL;
	int cnt, ret = 0;

	if (!bob || !names || !values || !count)
		return -EINVAL;

	*names = NULL;
	*values = NULL;
	*count = 0;

	mutex_lock(&bob->op_lock);
	if (!bob->registered) {
		ret = -ENODEV;
		goto out_unlock;
	}
	if (!bob_has_debug_stats(bob)) {
		ret = -EOPNOTSUPP;
		goto out_unlock;
	}
	cnt = bob->ops->get_sset_count(bob);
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

	bob->ops->get_strings(bob, n);
	ret = bob->ops->get_stats(bob, v);
	if (ret)
		goto out_free;

	mutex_unlock(&bob->op_lock);
	*names = n;
	*values = v;
	*count = cnt;
	return 0;

out_free:
	kfree(n);
	kfree(v);
out_unlock:
	mutex_unlock(&bob->op_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bob_get_debug_stats);

static int __init bob_init(void)
{
	int ret;

	ret = class_register(&bob_class);
	if (ret)
		return ret;

	bob_debugfs_root = debugfs_create_dir("bob", NULL);
	return 0;
}

static void __exit bob_exit(void)
{
	debugfs_remove_recursive(bob_debugfs_root);
	class_unregister(&bob_class);
}

subsys_initcall(bob_init);
module_exit(bob_exit);

MODULE_DESCRIPTION("BOSA-on-Board (BoB) optical frontend subsystem");
MODULE_LICENSE("GPL");
