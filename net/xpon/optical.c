// SPDX-License-Identifier: GPL-2.0-only
/*
 * Unified optical frontend bridge for net/xpon.
 *
 * Subscribes asynchronously to one or more BoB devices described by `bobs`
 * (or legacy `optical-frontends`) and falls back to kernel-to-kernel hwmon
 * reads for SFP cages or board sensors.
 */

#include <linux/bob.h>
#include <linux/hwmon.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/slab.h>

#include "internal.h"

void xpon_mode_to_bob_mode(const struct xpon_link_mode *in,
			   struct bob_mode *out)
{
	memset(out, 0, sizeof(*out));
	out->rx_rate_mbps = in->rx_rate_mbps;
	out->tx_rate_mbps = in->tx_rate_mbps;
	out->flags = BOB_MODE_F_BURST_TX;

	switch (in->tech) {
	case XPON_TECH_GPON:
		out->protocol = BOB_PROTO_GPON;
		break;
	case XPON_TECH_EPON:
		out->protocol = BOB_PROTO_EPON;
		break;
	case XPON_TECH_XGPON:
		out->protocol = BOB_PROTO_XGPON;
		break;
	case XPON_TECH_XGSPON:
		out->protocol = BOB_PROTO_XGSPON;
		break;
	case XPON_TECH_XEPON:
		out->protocol = BOB_PROTO_XEPON;
		break;
	case XPON_TECH_NGPON2:
		out->protocol = BOB_PROTO_NGPON2;
		break;
	case XPON_TECH_25GSPON:
		out->protocol = BOB_PROTO_25GSPON;
		break;
	case XPON_TECH_50GPON:
		out->protocol = BOB_PROTO_50GPON;
		break;
	case XPON_TECH_25GEPON:
		out->protocol = BOB_PROTO_25GEPON;
		break;
	case XPON_TECH_50GEPON:
		out->protocol = BOB_PROTO_50GEPON;
		break;
	default:
		out->protocol = BOB_PROTO_UNSPEC;
		break;
	}
}

static int xpon_hwmon_event_cb(struct notifier_block *nb, unsigned long action,
			       void *data)
{
	struct xpon_device *xpon = container_of(nb, struct xpon_device, hwmon_nb);

	xpon_queue_event(xpon, XPON_EVENT_OPTICAL);
	return NOTIFY_OK;
}

void xpon_optical_attach_hwmon(struct xpon_device *xpon, struct device *parent)
{
	struct device *hdev;

	if (!parent || xpon->hwmon_dev)
		return;

	hdev = hwmon_device_get_by_parent(parent);
	if (!hdev)
		return;

	xpon->hwmon_dev = hdev;
	xpon->hwmon_nb.notifier_call = xpon_hwmon_event_cb;
	hwmon_register_notifier(hdev, &xpon->hwmon_nb);
}

void xpon_optical_detach_hwmon(struct xpon_device *xpon)
{
	if (!xpon->hwmon_dev)
		return;

	hwmon_unregister_notifier(xpon->hwmon_dev, &xpon->hwmon_nb);
	hwmon_device_put(xpon->hwmon_dev);
	xpon->hwmon_dev = NULL;
}

static int xpon_bob_tx_pause(void *priv, bool pause)
{
	struct xpon_device *xpon = priv;

	if (!xpon->ops->set_tx_pause)
		return 0;

	return xpon->ops->set_tx_pause(xpon, pause);
}

static void xpon_bob_attached(void *priv, struct bob_device *bob)
{
	struct xpon_bob_path *path = priv;
	struct xpon_device *xpon = path->xpon;

	mutex_lock(&xpon->mode_lock);
	if (!READ_ONCE(xpon->unregistering)) {
		unsigned long flags;

		spin_lock_irqsave(&xpon->state_lock, flags);
		path->bob = bob_get(bob);
		spin_unlock_irqrestore(&xpon->state_lock, flags);
		if (xpon->ops->set_tx_pause)
			bob_set_tx_pause_cb(bob, xpon_bob_tx_pause, xpon);
		xpon_optical_attach_hwmon(xpon, bob_get_provider(bob));
		xpon_sysfs_refresh_links(xpon);
	}
	mutex_unlock(&xpon->mode_lock);

	xpon_schedule_reconcile(xpon);
	xpon_queue_event(xpon, XPON_EVENT_OPTICAL | XPON_EVENT_READINESS);
}

static void xpon_bob_ready(void *priv, struct bob_device *bob)
{
	struct xpon_bob_path *path = priv;
	struct xpon_device *xpon = path->xpon;

	mutex_lock(&xpon->mode_lock);
	if (!READ_ONCE(xpon->unregistering) && path->bob == bob)
		path->ready = true;
	mutex_unlock(&xpon->mode_lock);

	xpon_schedule_reconcile(xpon);
	xpon_queue_event(xpon, XPON_EVENT_OPTICAL | XPON_EVENT_READINESS);
}

static void xpon_bob_event(void *priv, struct bob_device *bob, u32 events)
{
	struct xpon_bob_path *path = priv;
	struct xpon_device *xpon = path->xpon;

	if (events & BOB_EVENT_ROGUE_ONU) {
		struct bob_state bs = {};

		if (!bob_get_state(bob, &bs) &&
		    (bs.valid & BOB_STATE_F_ROGUE_ONU))
			xpon_report_rogue_onu(xpon, bs.rogue_onu);
	}
	if (events & BOB_EVENT_LOS)
		xpon_refresh_optical_signal(xpon);
	if (events & (BOB_EVENT_LOS | BOB_EVENT_TX_FAULT | BOB_EVENT_ROGUE_ONU))
		xpon_schedule_reconcile(xpon);
	xpon_queue_event(xpon, XPON_EVENT_OPTICAL);
}

static void xpon_bob_detaching(void *priv, struct bob_device *bob)
{
	struct xpon_bob_path *path = priv;
	struct xpon_device *xpon = path->xpon;
	struct bob_device *old = NULL;

	mutex_lock(&xpon->mode_lock);
	if (path->bob == bob) {
		unsigned long flags;

		spin_lock_irqsave(&xpon->state_lock, flags);
		old = path->bob;
		path->bob = NULL;
		path->ready = false;
		path->active = false;
		spin_unlock_irqrestore(&xpon->state_lock, flags);
		xpon_optical_detach_hwmon(xpon);
		xpon_sysfs_refresh_links(xpon);
	}
	mutex_unlock(&xpon->mode_lock);

	if (old) {
		bob_set_tx_pause_cb(old, NULL, NULL);
		bob_put(old);
	}

	xpon_schedule_reconcile(xpon);
	xpon_queue_event(xpon, XPON_EVENT_OPTICAL | XPON_EVENT_READINESS);
}

static const struct bob_consumer_ops xpon_bob_consumer_ops = {
	.attached = xpon_bob_attached,
	.ready = xpon_bob_ready,
	.event = xpon_bob_event,
	.detaching = xpon_bob_detaching,
};

static int xpon_count_fwnode_refs(struct fwnode_handle *fwnode,
				  const char *prop, const char *nargs_prop)
{
	struct fwnode_reference_args args;
	int count = 0;

	while (!fwnode_property_get_reference_args(fwnode, prop, nargs_prop,
						   0, count, &args)) {
		fwnode_handle_put(args.fwnode);
		count++;
	}
	return count;
}

int xpon_optical_init(struct xpon_device *xpon)
{
	struct fwnode_handle *fwnode = xpon_fwnode(xpon);
	const char *prop = "bobs";
	const char *nargs_prop = "#bob-cells";
	int count, i;

	if (!fwnode)
		return 0;

	count = xpon_count_fwnode_refs(fwnode, prop, nargs_prop);
	if (count <= 0) {
		prop = "optical-frontends";
		nargs_prop = "#optical-frontend-cells";
		count = xpon_count_fwnode_refs(fwnode, prop, nargs_prop);
	}
	if (count <= 0)
		return 0;

	xpon->bobs = kcalloc(count, sizeof(*xpon->bobs), GFP_KERNEL);
	if (!xpon->bobs)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		struct fwnode_reference_args args;
		struct xpon_bob_path *path;
		int ret;

		ret = fwnode_property_get_reference_args(fwnode, prop,
							 nargs_prop, 0, i,
							 &args);
		if (ret)
			continue;

		path = kzalloc(sizeof(*path), GFP_KERNEL);
		if (!path) {
			fwnode_handle_put(args.fwnode);
			return -ENOMEM;
		}

		path->xpon = xpon;
		path->fwnode = args.fwnode;
		path->sub = bob_subscribe_fwnode(path->fwnode,
						 &xpon_bob_consumer_ops, path);
		if (IS_ERR(path->sub))
			path->sub = NULL;

		unsigned long flags;

		spin_lock_irqsave(&xpon->state_lock, flags);
		xpon->bobs[xpon->num_bobs++] = path;
		spin_unlock_irqrestore(&xpon->state_lock, flags);
	}

	return 0;
}

void xpon_optical_cleanup(struct xpon_device *xpon)
{
	struct xpon_bob_path **bobs;
	unsigned long flags;
	u16 num_bobs, i;

	spin_lock_irqsave(&xpon->state_lock, flags);
	bobs = xpon->bobs;
	num_bobs = xpon->num_bobs;
	xpon->bobs = NULL;
	xpon->num_bobs = 0;
	spin_unlock_irqrestore(&xpon->state_lock, flags);

	for (i = 0; i < num_bobs; i++) {
		struct xpon_bob_path *path = bobs[i];
		struct bob_device *bob;

		if (path->sub) {
			bob_unsubscribe(path->sub);
			path->sub = NULL;
		}
		spin_lock_irqsave(&xpon->state_lock, flags);
		bob = path->bob;
		path->bob = NULL;
		path->active = false;
		spin_unlock_irqrestore(&xpon->state_lock, flags);
		if (bob) {
			bob_set_tx_pause_cb(bob, NULL, NULL);
			bob_put(bob);
		}
		fwnode_handle_put(path->fwnode);
		kfree(path);
	}
	kfree(bobs);
	xpon_optical_detach_hwmon(xpon);
}

struct bob_device *xpon_optical_select_bob(struct xpon_device *xpon,
					   const struct xpon_link_mode *mode)
{
	struct bob_mode bmode;
	u16 i;

	xpon_mode_to_bob_mode(mode, &bmode);
	for (i = 0; i < xpon->num_bobs; i++) {
		struct xpon_bob_path *path = xpon->bobs[i];

		if (path->bob && path->ready &&
		    bob_supports_mode(path->bob, &bmode))
			return path->bob;
	}
	return NULL;
}

static int xpon_optical_read_hwmon_k2k(struct device *hdev,
				       struct xpon_optical_telemetry *out)
{
	long val;

	if (!hdev)
		return -ENODEV;

	if (!hwmon_read(hdev, hwmon_temp, hwmon_temp_input, 0, &val)) {
		out->temp_mc = val;
		out->valid |= BOB_TELEM_F_TEMP;
	}
	if (!hwmon_read(hdev, hwmon_temp, hwmon_temp_input, 1, &val)) {
		out->bosa_temp_mc = val;
		out->valid |= BOB_TELEM_F_BOSA_TEMP;
	}
	if (!hwmon_read(hdev, hwmon_in, hwmon_in_input, 0, &val)) {
		out->voltage_uv = (u32)val * 1000U;
		out->valid |= BOB_TELEM_F_VOLTAGE;
	}
	if (!hwmon_read(hdev, hwmon_curr, hwmon_curr_input, 0, &val)) {
		out->bias_ua = (u32)val * 1000U;
		out->valid |= BOB_TELEM_F_BIAS;
	}
	if (!hwmon_read(hdev, hwmon_power, hwmon_power_input, 0, &val)) {
		out->tx_power_nw = (u32)val * 1000U;
		out->valid |= BOB_TELEM_F_TX_POWER;
	}
	if (!hwmon_read(hdev, hwmon_power, hwmon_power_input, 1, &val)) {
		out->rx_power_nw = (u32)val * 1000U;
		out->valid |= BOB_TELEM_F_RX_POWER;
	}

	out->present = out->valid != 0;
	out->ready = out->valid != 0;
	return out->valid ? 0 : -ENODATA;
}

int xpon_optical_get_telemetry(struct xpon_device *xpon,
			       struct xpon_optical_telemetry *out)
{
	struct bob_device *bob;
	struct bob_telemetry bt;
	struct bob_state bs;
	int ret;

	memset(out, 0, sizeof(*out));
	bob = xpon_active_bob(xpon);
	if (bob) {
		ret = bob_get_telemetry(bob, &bt);
		if (!ret) {
			out->valid = bt.valid;
			out->temp_mc = bt.temp_mc;
			out->bosa_temp_mc = bt.bosa_temp_mc;
			out->voltage_uv = bt.voltage_uv;
			out->bias_ua = bt.bias_ua;
			out->tx_power_nw = bt.tx_power_nw;
			out->rx_power_nw = bt.rx_power_nw;
			out->alarms = bt.alarms;
		}
		if (!bob_get_state(bob, &bs)) {
			out->present = bs.present;
			out->ready = bs.ready;
			out->los = bs.rx_los;
			out->tx_fault = bs.tx_fault;
			out->rogue_onu = bs.rogue_onu;
			out->tx_enabled = bs.tx_enabled;
		}
		return ret;
	}

	/* Fallback for SFP cages or board sensors via kernel-to-kernel hwmon */
	if (xpon->hwmon_dev)
		return xpon_optical_read_hwmon_k2k(xpon->hwmon_dev, out);

	return -ENODEV;
}
