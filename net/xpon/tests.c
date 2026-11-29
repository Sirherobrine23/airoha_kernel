// SPDX-License-Identifier: GPL-2.0-only
/* Lifecycle and identity tests using a provider without hardware. */

#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/etherdevice.h>
#include <linux/optical_frontend.h>
#include <linux/property.h>
#include <linux/rtnetlink.h>

#include "internal.h"

struct xpon_test_context {
	struct device *parent;
	struct net_device *netdev;
	struct xpon_device *xpon;
};

static netdev_tx_t xpon_test_xmit(struct xpon_device *xpon, struct sk_buff *skb,
				  const struct xpon_endpoint_config *config)
{
	kfree_skb(skb);
	return NETDEV_TX_OK;
}

static netdev_tx_t xpon_test_parent_xmit(struct sk_buff *skb,
					 struct net_device *dev)
{
	kfree_skb(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops xpon_test_netdev_ops = {
	.ndo_start_xmit = xpon_test_parent_xmit,
};

static int xpon_test_get_limits(struct xpon_device *xpon,
				enum xpon_mode mode,
				struct xpon_device_limits *limits)
{
	if (mode == XPON_MODE_EPON) {
		limits->max_links = 2;
		limits->max_endpoints = 2;
		limits->max_queues = 2;
	}
	return 0;
}

static const struct xpon_device_ops xpon_test_ops = {
	.get_limits = xpon_test_get_limits,
	.xmit = xpon_test_xmit,
};

static int xpon_test_init(struct kunit *test)
{
	struct xpon_test_context *ctx;

	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	test->priv = ctx;
	ctx->parent = root_device_register("xpon-kunit");
	if (IS_ERR(ctx->parent))
		return PTR_ERR(ctx->parent);
	ctx->netdev =
		alloc_netdev(0, "xpon-test%d", NET_NAME_ENUM, ether_setup);
	if (!ctx->netdev) {
		ret = -ENOMEM;
		goto parent;
	}
	ctx->netdev->netdev_ops = &xpon_test_netdev_ops;
	eth_hw_addr_random(ctx->netdev);
	ret = register_netdev(ctx->netdev);
	if (ret)
		goto free;
	ctx->xpon = xpon_device_alloc(ctx->parent, 0);
	if (IS_ERR(ctx->xpon)) {
		ret = PTR_ERR(ctx->xpon);
		goto unregister;
	}
	ret = xpon_device_setup(ctx->xpon, ctx->netdev, &xpon_test_ops,
				NULL, XPON_MODE_EPON,
				XPON_MODE_EPON | XPON_MODE_GPON);
	if (!ret)
		ret = xpon_device_register_allocated(ctx->xpon);
	if (!ret)
		return 0;
	xpon_device_free(ctx->xpon);
unregister:
	unregister_netdev(ctx->netdev);
free:
	free_netdev(ctx->netdev);
parent:
	root_device_unregister(ctx->parent);
	return ret;
}

static void xpon_test_exit(struct kunit *test)
{
	struct xpon_test_context *ctx = test->priv;

	xpon_device_unregister(ctx->xpon);
	unregister_netdev(ctx->netdev);
	free_netdev(ctx->netdev);
	root_device_unregister(ctx->parent);
}

static struct xpon_endpoint_config xpon_test_config(u32 id, u16 wire)
{
	return (struct xpon_endpoint_config){
		.id = id,
		.type = XPON_ENDPOINT_LLID,
		.wire_id = wire,
		.link_id = 1,
		.enabled = true,
	};
}

static void xpon_test_duplicate_wire(struct kunit *test)
{
	struct xpon_test_context *ctx = test->priv;
	struct xpon_endpoint_config first = xpon_test_config(1, 7);
	struct xpon_endpoint_config second = xpon_test_config(2, 7);
	int a, b;

	rtnl_lock();
	a = xpon_endpoint_set(ctx->xpon, &first);
	b = xpon_endpoint_set(ctx->xpon, &second);
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, a, 0);
	KUNIT_EXPECT_EQ(test, b, -EEXIST);
}

static void xpon_test_capacity(struct kunit *test)
{
	struct xpon_test_context *ctx = test->priv;
	int ret[3], i;

	rtnl_lock();
	for (i = 0; i < 3; i++) {
		struct xpon_endpoint_config cfg =
			xpon_test_config(i + 1, i + 7);

		ret[i] = xpon_endpoint_set(ctx->xpon, &cfg);
	}
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, ret[0], 0);
	KUNIT_EXPECT_EQ(test, ret[1], 0);
	KUNIT_EXPECT_EQ(test, ret[2], -ENOSPC);
}

static void xpon_test_rebind_preserves_interface(struct kunit *test)
{
	struct xpon_test_context *ctx = test->priv;
	struct xpon_endpoint_config cfg = xpon_test_config(1, 7);
	struct xpon_endpoint *ep;
	int create, update, first = 0, second = 0;

	rtnl_lock();
	create = xpon_endpoint_set(ctx->xpon, &cfg);
	ep = xa_load(&ctx->xpon->endpoints, cfg.id);
	if (ep)
		first = ep->netdev->ifindex;
	cfg.queue = 1;
	update = xpon_endpoint_set(ctx->xpon, &cfg);
	ep = xa_load(&ctx->xpon->endpoints, cfg.id);
	if (ep)
		second = ep->netdev->ifindex;
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, create, 0);
	KUNIT_EXPECT_EQ(test, update, 0);
	KUNIT_EXPECT_GT(test, first, 0);
	KUNIT_EXPECT_EQ(test, first, second);
}

static void xpon_test_failed_update_preserves_binding(struct kunit *test)
{
	struct xpon_test_context *ctx = test->priv;
	struct xpon_endpoint_config cfg = xpon_test_config(1, 7), observed;
	int create, update, get;

	rtnl_lock();
	create = xpon_endpoint_set(ctx->xpon, &cfg);
	cfg.wire_id = 9;
	cfg.queue = 2;
	update = xpon_endpoint_set(ctx->xpon, &cfg);
	get = xpon_endpoint_get_config(ctx->xpon, 1, &observed);
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, create, 0);
	KUNIT_EXPECT_EQ(test, update, -EINVAL);
	KUNIT_EXPECT_EQ(test, get, 0);
	KUNIT_EXPECT_EQ(test, observed.wire_id, (u16)7);
	KUNIT_EXPECT_EQ(test, observed.queue, (u8)0);
}

static void xpon_test_remove(struct kunit *test)
{
	struct xpon_test_context *ctx = test->priv;
	struct xpon_endpoint_config cfg = xpon_test_config(1, 7), observed;
	int create, remove, get;
	bool empty;

	rtnl_lock();
	create = xpon_endpoint_set(ctx->xpon, &cfg);
	remove = xpon_endpoint_delete(ctx->xpon, 1);
	get = xpon_endpoint_get_config(ctx->xpon, 1, &observed);
	empty = xa_empty(&ctx->xpon->rx_endpoints);
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, create, 0);
	KUNIT_EXPECT_EQ(test, remove, 0);
	KUNIT_EXPECT_EQ(test, get, -ENOENT);
	KUNIT_EXPECT_TRUE(test, empty);
}

static void xpon_test_mode_with_endpoint(struct kunit *test)
{
	struct xpon_test_context *ctx = test->priv;
	struct xpon_endpoint_config cfg = xpon_test_config(1, 7);
	int create, change;

	rtnl_lock();
	create = xpon_endpoint_set(ctx->xpon, &cfg);
	change = xpon_device_set_mode(ctx->xpon, XPON_MODE_GPON);
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, create, 0);
	KUNIT_EXPECT_EQ(test, change, -EBUSY);
}

static void xpon_test_queued_delete_wins(struct kunit *test)
{
	struct xpon_test_context *ctx = test->priv;
	struct xpon_endpoint_config cfg = xpon_test_config(1, 7), observed;
	int create, remove, get;

	/* The worker cannot acquire RTNL until both desired states are queued. */
	rtnl_lock();
	create = xpon_endpoint_queue(ctx->xpon, &cfg, false);
	remove = xpon_endpoint_queue(ctx->xpon, &cfg, true);
	rtnl_unlock();
	flush_work(&ctx->xpon->endpoint_work);
	rtnl_lock();
	get = xpon_endpoint_get_config(ctx->xpon, cfg.id, &observed);
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, create, 0);
	KUNIT_EXPECT_EQ(test, remove, 0);
	KUNIT_EXPECT_EQ(test, get, -ENOENT);
}

static void xpon_test_queued_config_is_copied(struct kunit *test)
{
	struct xpon_test_context *ctx = test->priv;
	struct xpon_endpoint_config cfg = xpon_test_config(1, 7), observed;
	int queue, get;

	rtnl_lock();
	queue = xpon_endpoint_queue(ctx->xpon, &cfg, false);
	cfg.wire_id = 9;
	rtnl_unlock();
	flush_work(&ctx->xpon->endpoint_work);
	rtnl_lock();
	get = xpon_endpoint_get_config(ctx->xpon, cfg.id, &observed);
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, queue, 0);
	KUNIT_EXPECT_EQ(test, get, 0);
	KUNIT_EXPECT_EQ(test, observed.wire_id, (u16)7);
}

static int xpon_test_activation_admin(struct xpon_device *xpon, bool up)
{
	return 0;
}

static void xpon_test_activation_deactivate(struct xpon_device *xpon)
{
}

static const struct xpon_activation_ops xpon_test_activation_ops = {
	.set_admin = xpon_test_activation_admin,
	.deactivate = xpon_test_activation_deactivate,
};

static void xpon_test_activation_policy(struct kunit *test)
{
	struct xpon_test_context *ctx = test->priv;
	struct xpon_device *xpon = ctx->xpon;
	int ret;

	KUNIT_ASSERT_EQ(test, xpon_device_activation_attach(xpon,
							    &xpon_test_activation_ops), 0);
	KUNIT_EXPECT_FALSE(test, xpon_device_activation_allowed(xpon));

	rtnl_lock();
	ret = dev_open(ctx->netdev, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, xpon_device_activation_allowed(xpon));

	rtnl_lock();
	dev_close(ctx->netdev);
	rtnl_unlock();
	KUNIT_EXPECT_FALSE(test, xpon_device_activation_allowed(xpon));

	rtnl_lock();
	ret = dev_open(ctx->netdev, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, xpon_device_activation_allowed(xpon));

	rtnl_lock();
	dev_close(ctx->netdev);
	rtnl_unlock();
	KUNIT_EXPECT_FALSE(test, xpon_device_activation_allowed(xpon));
	xpon_device_activation_detach(xpon);
}

#if IS_REACHABLE(CONFIG_OPTICAL_FRONTEND)
struct xpon_async_opt_ctx {
	struct completion attached_done;
	struct completion ready_done;
	int attached;
	int ready;
	int detaching;
	int admin_up;
	int admin_down;
	int deactivates;
	struct optical_frontend *last_fe;
};

static int xpon_async_opt_attached(struct xpon_device *xpon,
				   struct optical_frontend *frontend)
{
	struct xpon_async_opt_ctx *opt = xpon_device_priv(xpon);

	opt->attached++;
	opt->last_fe = frontend;
	return 0;
}

static void xpon_async_opt_ready(struct xpon_device *xpon,
				 struct optical_frontend *frontend)
{
	struct xpon_async_opt_ctx *opt = xpon_device_priv(xpon);

	opt->ready++;
	complete(&opt->ready_done);
}

static void xpon_async_opt_detaching(struct xpon_device *xpon,
				     struct optical_frontend *frontend)
{
	struct xpon_async_opt_ctx *opt = xpon_device_priv(xpon);

	opt->detaching++;
}

static const struct xpon_device_ops xpon_async_opt_ops = {
	.get_limits = xpon_test_get_limits,
	.xmit = xpon_test_xmit,
	.optical_attached = xpon_async_opt_attached,
	.optical_ready = xpon_async_opt_ready,
	.optical_detaching = xpon_async_opt_detaching,
};

static int xpon_async_opt_set_admin(struct xpon_device *xpon, bool up)
{
	struct xpon_async_opt_ctx *opt = xpon_device_priv(xpon);

	if (up) {
		opt->admin_up++;
		complete(&opt->attached_done);
	} else {
		opt->admin_down++;
	}
	return 0;
}

static void xpon_async_opt_deactivate(struct xpon_device *xpon)
{
	struct xpon_async_opt_ctx *opt = xpon_device_priv(xpon);

	opt->deactivates++;
}

static const struct xpon_activation_ops xpon_async_opt_act_ops = {
	.set_admin = xpon_async_opt_set_admin,
	.deactivate = xpon_async_opt_deactivate,
};

static int xpon_fake_fe_get_state(struct optical_frontend *frontend,
				  struct optical_frontend_state *state)
{
	state->present = true;
	state->ready = true;
	state->valid = OPTICAL_FRONTEND_STATE_F_PRESENT |
		       OPTICAL_FRONTEND_STATE_F_READY;
	return 0;
}

static const struct optical_frontend_desc xpon_fake_fe_desc = {
	.name = "xpon-kunit-lddla",
	.type = "lddla",
	.protocols = OPTICAL_FRONTEND_PROTO_GPON,
};

static const struct optical_frontend_ops xpon_fake_fe_ops = {
	.get_state = xpon_fake_fe_get_state,
};

static void xpon_test_optical_async_lifecycle(struct kunit *test)
{
	struct xpon_async_opt_ctx opt = {};
	struct software_node fe_swnode = { .name = "kunit-lddla" };
	struct software_node_ref_args fe_ref[] = {
		SOFTWARE_NODE_REFERENCE(&fe_swnode),
	};
	const struct property_entry fe_props[] = {
		PROPERTY_ENTRY_U32("#optical-frontend-cells", 0),
		{}
	};
	const struct property_entry xpon_props[] = {
		PROPERTY_ENTRY_REF_ARRAY("optical-frontends", fe_ref),
		{}
	};
	struct software_node xpon_swnode = {
		.name = "kunit-xpon-async",
		.properties = xpon_props,
	};
	struct device *fe_dev, *cons_dev;
	struct net_device *netdev;
	struct xpon_device *xpon;
	struct optical_frontend *fe, *pinned;
	struct optical_frontend_state st;
	void *grp;
	int ret;

	init_completion(&opt.attached_done);
	init_completion(&opt.ready_done);
	fe_swnode.properties = fe_props;
	KUNIT_ASSERT_EQ(test, software_node_register(&fe_swnode), 0);
	ret = software_node_register(&xpon_swnode);
	if (ret) {
		software_node_unregister(&fe_swnode);
		KUNIT_FAIL(test, "software_node_register xpon failed: %d", ret);
	}

	cons_dev = root_device_register("xpon-async-cons");
	KUNIT_ASSERT_FALSE(test, IS_ERR(cons_dev));
	device_set_node(cons_dev, software_node_fwnode(&xpon_swnode));

	netdev = alloc_netdev(0, "xpon-async%d", NET_NAME_ENUM, ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, netdev);
	netdev->netdev_ops = &xpon_test_netdev_ops;
	eth_hw_addr_random(netdev);
	KUNIT_ASSERT_EQ(test, register_netdev(netdev), 0);

	/* Register xPON BEFORE the optical frontend exists: must not defer. */
	xpon = xpon_device_alloc(cons_dev, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(xpon));
	KUNIT_ASSERT_EQ(test, xpon_device_setup(xpon, netdev, &xpon_async_opt_ops,
						&opt, XPON_MODE_GPON,
						XPON_MODE_GPON), 0);
	KUNIT_ASSERT_EQ(test, xpon_device_register_allocated(xpon), 0);
	KUNIT_EXPECT_FALSE(test, xpon_device_optical_ready(xpon));
	KUNIT_EXPECT_PTR_EQ(test, xpon_device_optical_frontend(xpon), NULL);

	/* Opening the netdev holds activation off until LDDLA attaches. */
	KUNIT_ASSERT_EQ(test, xpon_device_activation_attach(xpon,
							    &xpon_async_opt_act_ops), 0);
	rtnl_lock();
	ret = dev_open(netdev, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, xpon_device_activation_allowed(xpon));
	KUNIT_EXPECT_EQ(test, opt.admin_up, 0);

	/* Now register the optical frontend asynchronously. */
	fe_dev = root_device_register("xpon-async-fe");
	KUNIT_ASSERT_FALSE(test, IS_ERR(fe_dev));
	device_set_node(fe_dev, software_node_fwnode(&fe_swnode));
	grp = devres_open_group(fe_dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, grp);
	fe = devm_optical_frontend_register(fe_dev, &xpon_fake_fe_desc,
					    &xpon_fake_fe_ops, &opt);
	KUNIT_ASSERT_FALSE(test, IS_ERR(fe));
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&opt.attached_done, HZ),
			0UL);

	KUNIT_EXPECT_EQ(test, opt.attached, 1);
	KUNIT_EXPECT_PTR_EQ(test, opt.last_fe, fe);
	KUNIT_EXPECT_TRUE(test, xpon_device_optical_ready(xpon));
	KUNIT_EXPECT_TRUE(test, xpon_device_activation_allowed(xpon));
	KUNIT_EXPECT_EQ(test, opt.admin_up, 1);

	pinned = xpon_device_get_optical_frontend(xpon, XPON_MODE_GPON);
	KUNIT_ASSERT_PTR_EQ(test, pinned, fe);
	KUNIT_EXPECT_EQ(test, optical_frontend_get_state(pinned, &st), 0);

	/* Notify async calibration readiness (e.g. ux3320_fw_cb). */
	optical_frontend_notify_ready(fe);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&opt.ready_done, HZ),
			0UL);
	KUNIT_EXPECT_EQ(test, opt.ready, 1);

	/* Unbind the optical frontend: detaches gracefully and gates TX. */
	devres_release_group(fe_dev, grp);
	KUNIT_EXPECT_EQ(test, opt.detaching, 1);
	KUNIT_EXPECT_FALSE(test, xpon_device_optical_ready(xpon));
	KUNIT_EXPECT_FALSE(test, xpon_device_activation_allowed(xpon));
	KUNIT_EXPECT_EQ(test, opt.deactivates, 1);
	KUNIT_EXPECT_EQ(test, optical_frontend_get_state(pinned, &st), -ENODEV);
	optical_frontend_put(pinned);

	rtnl_lock();
	dev_close(netdev);
	rtnl_unlock();
	xpon_device_unregister(xpon);
	unregister_netdev(netdev);
	free_netdev(netdev);
	device_set_node(fe_dev, NULL);
	root_device_unregister(fe_dev);
	device_set_node(cons_dev, NULL);
	root_device_unregister(cons_dev);
	software_node_unregister(&xpon_swnode);
	software_node_unregister(&fe_swnode);
}
#endif

static struct kunit_case xpon_test_cases[] = {
	KUNIT_CASE(xpon_test_duplicate_wire),
	KUNIT_CASE(xpon_test_capacity),
	KUNIT_CASE(xpon_test_rebind_preserves_interface),
	KUNIT_CASE(xpon_test_failed_update_preserves_binding),
	KUNIT_CASE(xpon_test_remove),
	KUNIT_CASE(xpon_test_mode_with_endpoint),
	KUNIT_CASE(xpon_test_queued_delete_wins),
	KUNIT_CASE(xpon_test_queued_config_is_copied),
	KUNIT_CASE(xpon_test_activation_policy),
#if IS_REACHABLE(CONFIG_OPTICAL_FRONTEND)
	KUNIT_CASE(xpon_test_optical_async_lifecycle),
#endif
	{}
};

static struct kunit_suite xpon_test_suite = {
	.name = "xpon-management",
	.init = xpon_test_init,
	.exit = xpon_test_exit,
	.test_cases = xpon_test_cases,
};

kunit_test_suite(xpon_test_suite);
