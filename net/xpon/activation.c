// SPDX-License-Identifier: GPL-2.0-only
/* GPON activation follows the administrative state of the PON netdevice. */

#include <linux/module.h>
#include <linux/netdevice.h>

#include "internal.h"

static void xpon_activation_changed(struct xpon_device *xpon)
{
	xpon_device_report_event(xpon, XPON_EVENT_ACTIVATION);
}

void xpon_activation_init(struct xpon_device *xpon)
{
	mutex_init(&xpon->activation_lock);
}

bool xpon_device_activation_allowed(struct xpon_device *xpon)
{
	return xpon && READ_ONCE(xpon->activation_admin_up) &&
	       xpon_optical_active_ready(xpon) &&
	       netif_running(xpon->netdev);
}
EXPORT_SYMBOL_GPL(xpon_device_activation_allowed);

static void xpon_activation_sync_locked(struct xpon_device *xpon)
{
	bool want;
	int ret;

	if (!xpon->activation_ops)
		return;

	want = xpon->activation_want_up && xpon_optical_active_ready(xpon);
	if (xpon->activation_admin_up == want)
		return;

	if (!want)
		WRITE_ONCE(xpon->activation_admin_up, false);

	ret = xpon->activation_ops->set_admin(xpon, want);
	if (ret)
		dev_err(xpon->parent,
			"failed to change PON administrative state: %d\n", ret);

	if (want) {
		if (!ret)
			WRITE_ONCE(xpon->activation_admin_up, true);
	} else {
		/* The provider must queue teardown, not wait for its FSM. */
		xpon->activation_ops->deactivate(xpon);
	}

	xpon_activation_changed(xpon);
}

int xpon_device_activation_attach(struct xpon_device *xpon,
				  const struct xpon_activation_ops *ops)
{
	int ret = 0;

	if (!xpon || !ops || !ops->set_admin || !ops->deactivate)
		return -EINVAL;

	mutex_lock(&xpon->activation_lock);
	if (xpon->activation_ops || !xpon->registered || xpon->unregistering) {
		ret = -EBUSY;
		goto out;
	}

	xpon->activation_want_up = netif_running(xpon->netdev);
	if (xpon->activation_want_up && xpon_optical_active_ready(xpon)) {
		ret = ops->set_admin(xpon, true);
		if (ret) {
			xpon->activation_want_up = false;
			goto out;
		}
		WRITE_ONCE(xpon->activation_admin_up, true);
	}
	xpon->activation_ops = ops;
	xpon_activation_changed(xpon);
out:
	mutex_unlock(&xpon->activation_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_device_activation_attach);

void xpon_device_activation_detach(struct xpon_device *xpon)
{
	if (!xpon)
		return;

	mutex_lock(&xpon->activation_lock);
	xpon->activation_want_up = false;
	if (xpon->activation_ops) {
		WRITE_ONCE(xpon->activation_admin_up, false);
		xpon->activation_ops->set_admin(xpon, false);
	}
	xpon->activation_ops = NULL;
	xpon_activation_changed(xpon);
	mutex_unlock(&xpon->activation_lock);
}
EXPORT_SYMBOL_GPL(xpon_device_activation_detach);

void xpon_activation_admin(struct xpon_device *xpon, bool up)
{
	mutex_lock(&xpon->activation_lock);
	xpon->activation_want_up = up;
	xpon_activation_sync_locked(xpon);
	mutex_unlock(&xpon->activation_lock);
}

void xpon_activation_optical_changed(struct xpon_device *xpon)
{
	mutex_lock(&xpon->activation_lock);
	xpon_activation_sync_locked(xpon);
	mutex_unlock(&xpon->activation_lock);
}
