// SPDX-License-Identifier: GPL-2.0-only
/*
 * Unified Generic Netlink interface ("xpon", v3) for the entire xPON stack.
 *
 * Covers device discovery, mode switching, 1:1 config, global HW/SW state,
 * superframe/EqD/ToD/FEC/PM counters, optical DDMI, global & per-port crypto,
 * ITU-T PLOAM/T-CONT/GEM, IEEE EPON LLID/REPORT, UNIs, logical endpoints,
 * ANI/UNI offload rules, OMCI (status/MIB/bind/tx/rx), and OAM (status/bind/tx/rx).
 */

#include <linux/kernel.h>
#include <linux/netlink.h>
#include <linux/skbuff.h>
#include <linux/time64.h>
#include <net/genetlink.h>
#include <net/netlink.h>

#include "internal.h"

enum xpon_mcgrp_idx {
	XPON_MCGRP_IDX_EVENTS = 0,
	XPON_MCGRP_IDX_OMCI,
	XPON_MCGRP_IDX_OAM,
	XPON_MCGRP_IDX_MONITOR,
};

static const struct genl_multicast_group xpon_mcgrps[] = {
	[XPON_MCGRP_IDX_EVENTS]  = { .name = XPON_MCGRP_EVENTS },
	[XPON_MCGRP_IDX_OMCI]    = { .name = XPON_MCGRP_OMCI },
	[XPON_MCGRP_IDX_OAM]     = { .name = XPON_MCGRP_OAM },
	[XPON_MCGRP_IDX_MONITOR] = { .name = XPON_MCGRP_MONITOR },
};

static const struct nla_policy xpon_genl_policy[XPON_ATTR_MAX + 1] = {
	[XPON_ATTR_DEV_ID]		= { .type = NLA_U32 },
	[XPON_ATTR_IFINDEX]		= { .type = NLA_U32 },
	[XPON_ATTR_NAME]		= { .type = NLA_NUL_STRING, .len = IFNAMSIZ },
	[XPON_ATTR_TECH]		= { .type = NLA_U8 },
	[XPON_ATTR_RX_RATE_MBPS]	= { .type = NLA_U32 },
	[XPON_ATTR_TX_RATE_MBPS]	= { .type = NLA_U32 },
	[XPON_ATTR_MODE_FLAGS]		= { .type = NLA_U32 },
	[XPON_ATTR_CONFIG_KEY]		= { .type = NLA_U16 },
	[XPON_ATTR_CONFIG_VALUE]	= { .type = NLA_BINARY, .len = XPON_MAX_CONFIG_LEN },
	[XPON_ATTR_CONFIG_SOURCE]	= { .type = NLA_U8 },
	[XPON_ATTR_PORT_ID]		= { .type = NLA_U16 },
	[XPON_ATTR_PORT_TYPE]		= { .type = NLA_U8 },
	[XPON_ATTR_ALLOC_ID]		= { .type = NLA_U16 },
	[XPON_ATTR_ME_ID]		= { .type = NLA_U16 },
	[XPON_ATTR_TCONT_ME_ID]		= { .type = NLA_U16 },
	[XPON_ATTR_POLICY]		= { .type = NLA_U8 },
	[XPON_ATTR_GEM_PORT_ID]		= { .type = NLA_U16 },
	[XPON_ATTR_GEM_DIR]		= { .type = NLA_U8 },
	[XPON_ATTR_GEM_TYPE]		= { .type = NLA_U8 },
	[XPON_ATTR_ID]			= { .type = NLA_U32 },
	[XPON_ATTR_TYPE]		= { .type = NLA_U8 },
	[XPON_ATTR_WIRE_ID]		= { .type = NLA_U16 },
	[XPON_ATTR_SCHEDULER_ID]	= { .type = NLA_U16 },
	[XPON_ATTR_LINK_ID]		= { .type = NLA_U32 },
	[XPON_ATTR_QUEUE]		= { .type = NLA_U8 },
	[XPON_ATTR_ENABLED]		= { .type = NLA_U8 },
	[XPON_ATTR_REPORT_SET]		= { .type = NLA_U8 },
	[XPON_ATTR_REPORT_SETS]		= { .type = NLA_U8 },
	[XPON_ATTR_THRESHOLD_TQ]	= { .type = NLA_U32 },
	[XPON_ATTR_RULE_ORIGIN]		= { .type = NLA_U8 },
	[XPON_ATTR_RULE_DIR]		= { .type = NLA_U8 },
	[XPON_ATTR_RULE_PRIORITY]	= { .type = NLA_U16 },
	[XPON_ATTR_UNI_ID]		= { .type = NLA_U16 },
	[XPON_ATTR_MATCH_TAG_COUNT]	= { .type = NLA_U8 },
	[XPON_ATTR_MATCH_OUTER_TPID]	= { .type = NLA_U16 },
	[XPON_ATTR_MATCH_OUTER_VID]	= { .type = NLA_U16 },
	[XPON_ATTR_MATCH_OUTER_PCP]	= { .type = NLA_U8 },
	[XPON_ATTR_MATCH_INNER_TPID]	= { .type = NLA_U16 },
	[XPON_ATTR_MATCH_INNER_VID]	= { .type = NLA_U16 },
	[XPON_ATTR_MATCH_INNER_PCP]	= { .type = NLA_U8 },
	[XPON_ATTR_MATCH_ETHERTYPE]	= { .type = NLA_U16 },
	[XPON_ATTR_ACT_DROP]		= { .type = NLA_U8 },
	[XPON_ATTR_ACT_POP_TAGS]	= { .type = NLA_U8 },
	[XPON_ATTR_ACT_PUSH_OUTER]	= { .type = NLA_U8 },
	[XPON_ATTR_ACT_OUTER_TPID]	= { .type = NLA_U16 },
	[XPON_ATTR_ACT_OUTER_VID]	= { .type = NLA_U16 },
	[XPON_ATTR_ACT_OUTER_PCP]	= { .type = NLA_U8 },
	[XPON_ATTR_ACT_PUSH_INNER]	= { .type = NLA_U8 },
	[XPON_ATTR_ACT_INNER_TPID]	= { .type = NLA_U16 },
	[XPON_ATTR_ACT_INNER_VID]	= { .type = NLA_U16 },
	[XPON_ATTR_ACT_INNER_PCP]	= { .type = NLA_U8 },
	[XPON_ATTR_FLAGS]		= { .type = NLA_U32 },
	[XPON_ATTR_FRAME]		= { .type = NLA_BINARY, .len = XPON_OMCI_PDU_MAX },
	[XPON_ATTR_CLASS_ID]		= { .type = NLA_U16 },
	[XPON_ATTR_ENTITY_ID]		= { .type = NLA_U16 },
	[XPON_ATTR_ATTR_MASK]		= { .type = NLA_U16 },
	[XPON_ATTR_ATTR_DATA]		= { .type = NLA_BINARY, .len = 256 },
	[XPON_ATTR_FALLBACK_KERNEL]	= { .type = NLA_U8 },
	[XPON_ATTR_VEIP_SLOT]		= { .type = NLA_U8 },
	[XPON_ATTR_TOD_SUPERFRAME]	= { .type = NLA_U32 },
	[XPON_ATTR_TOD_SEC]		= { .type = NLA_U64 },
	[XPON_ATTR_TOD_NSEC]		= { .type = NLA_U32 },
	[XPON_ATTR_GPON_ALARMS]		= { .type = NLA_U32 },
	[XPON_ATTR_REBOOT_IMAGE]	= { .type = NLA_U8 },
	[XPON_ATTR_REBOOT_DEPTH]	= { .type = NLA_U8 },
	[XPON_ATTR_REPORT_QUEUE_BITMAP]	= { .type = NLA_U8 },
	[XPON_ATTR_REPORT_MODE]		= { .type = NLA_U8 },
	[XPON_ATTR_RULE_HW_FLAGS]	= { .type = NLA_U32 },
	[XPON_ATTR_RULE_MATCH_CAPS]	= { .type = NLA_U64 },
	[XPON_ATTR_RULE_ACT_CAPS]	= { .type = NLA_U64 },
	[XPON_ATTR_FILTER_CAPS]		= { .type = NLA_U32 },
	[XPON_ATTR_MATCH_OUTER_DEI]	= { .type = NLA_U8 },
	[XPON_ATTR_MATCH_INNER_DEI]	= { .type = NLA_U8 },
	[XPON_ATTR_ACT_OUTER_DEI]	= { .type = NLA_U8 },
	[XPON_ATTR_ACT_INNER_DEI]	= { .type = NLA_U8 },
	[XPON_ATTR_ANI_ID]		= { .type = NLA_U16 },
	[XPON_ATTR_METER_ID]		= { .type = NLA_U16 },
	[XPON_ATTR_DSCP_MAP]		= { .type = NLA_BINARY, .len = XPON_DSCP_MAP_SIZE },
	[XPON_ATTR_PCP_MODE]		= { .type = NLA_U8 },
	[XPON_ATTR_IGMP_MODE]		= { .type = NLA_U8 },
	[XPON_ATTR_IGMP_TCI]		= { .type = NLA_U16 },
	[XPON_ATTR_DS_VLAN_MODE]	= { .type = NLA_U8 },
	[XPON_ATTR_DS_UNMATCH_ACT]	= { .type = NLA_U8 },
	[XPON_ATTR_RULE_HIT_PACKETS]	= { .type = NLA_U64 },
	[XPON_ATTR_RULE_HIT_BYTES]	= { .type = NLA_U64 },
};

static struct genl_family xpon_genl_family;

static struct xpon_device *genl_resolve_dev(struct nlattr **attrs)
{
	if (attrs[XPON_ATTR_DEV_ID])
		return xpon_find_by_id(nla_get_u32(attrs[XPON_ATTR_DEV_ID]));
	if (attrs[XPON_ATTR_IFINDEX])
		return xpon_find_by_ifindex(nla_get_u32(attrs[XPON_ATTR_IFINDEX]));
	/* Default to device 0 if single-device system omits ID */
	return xpon_find_by_id(0);
}

static int put_dev_ident(struct sk_buff *msg, struct xpon_device *xpon)
{
	struct net_device *ndev = xpon_device_netdev(xpon);

	if (nla_put_u32(msg, XPON_ATTR_DEV_ID, xpon->id))
		return -EMSGSIZE;
	if (ndev && nla_put_u32(msg, XPON_ATTR_IFINDEX, ndev->ifindex))
		return -EMSGSIZE;
	if (xpon->desc && xpon->desc->name &&
	    nla_put_string(msg, XPON_ATTR_NAME, xpon->desc->name))
		return -EMSGSIZE;
	return 0;
}

static int fill_dev_msg(struct sk_buff *msg, struct xpon_device *xpon,
			u32 portid, u32 seq, int flags, u8 cmd)
{
	struct xpon_datapath_caps dp_caps = {};
	void *hdr;
	struct nlattr *modes_nest;
	size_t i;

	hdr = genlmsg_put(msg, portid, seq, &xpon_genl_family, flags, cmd);
	if (!hdr)
		return -EMSGSIZE;

	if (put_dev_ident(msg, xpon))
		goto err;

	xpon_datapath_get_caps(xpon, &dp_caps);

	mutex_lock(&xpon->mode_lock);
	if (nla_put_u8(msg, XPON_ATTR_TECH, xpon->state.mode.tech) ||
	    nla_put_u32(msg, XPON_ATTR_RX_RATE_MBPS, xpon->state.mode.rx_rate_mbps) ||
	    nla_put_u32(msg, XPON_ATTR_TX_RATE_MBPS, xpon->state.mode.tx_rate_mbps) ||
	    nla_put_u32(msg, XPON_ATTR_MODE_FLAGS, xpon->state.mode.flags) ||
	    nla_put_u32(msg, XPON_ATTR_CAPABILITIES, xpon->limits.capabilities) ||
	    nla_put_u16(msg, XPON_ATTR_MAX_TCONTS, xpon->limits.max_tconts) ||
	    nla_put_u16(msg, XPON_ATTR_MAX_GEMS, xpon->limits.max_gems) ||
	    nla_put_u16(msg, XPON_ATTR_MAX_LINKS, xpon->limits.max_llids) ||
	    nla_put_u16(msg, XPON_ATTR_MAX_ENDPOINTS, xpon->limits.max_endpoints) ||
	    nla_put_u8(msg, XPON_ATTR_MAX_QUEUES, xpon->limits.max_queues) ||
	    nla_put_u8(msg, XPON_ATTR_MAX_REPORT_SETS, xpon->limits.max_report_sets) ||
	    nla_put_u8(msg, XPON_ATTR_UNI_COUNT, xpon->uni_count) ||
	    nla_put_u8(msg, XPON_ATTR_ONU_TYPE, xpon->cfg.onu_type) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_RULE_MATCH_CAPS,
			      dp_caps.rule_match_caps, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_RULE_ACT_CAPS,
			      dp_caps.rule_action_caps, XPON_ATTR_PAD) ||
	    nla_put_u32(msg, XPON_ATTR_FILTER_CAPS, dp_caps.filter_caps)) {
		mutex_unlock(&xpon->mode_lock);
		goto err;
	}

	modes_nest = nla_nest_start(msg, XPON_ATTR_AVAILABLE_MODES);
	if (!modes_nest) {
		mutex_unlock(&xpon->mode_lock);
		goto err;
	}
	for (i = 0; i < xpon->num_avail_modes; i++) {
		struct nlattr *m = nla_nest_start(msg, i + 1);

		if (!m) {
			mutex_unlock(&xpon->mode_lock);
			goto err;
		}
		if (nla_put_u8(msg, XPON_MODE_ATTR_TECH, xpon->avail_modes[i].tech) ||
		    nla_put_u32(msg, XPON_MODE_ATTR_RX_RATE_MBPS,
				xpon->avail_modes[i].rx_rate_mbps) ||
		    nla_put_u32(msg, XPON_MODE_ATTR_TX_RATE_MBPS,
				xpon->avail_modes[i].tx_rate_mbps) ||
		    nla_put_u32(msg, XPON_MODE_ATTR_FLAGS,
				xpon->avail_modes[i].flags)) {
			mutex_unlock(&xpon->mode_lock);
			goto err;
		}
		nla_nest_end(msg, m);
	}
	nla_nest_end(msg, modes_nest);
	mutex_unlock(&xpon->mode_lock);

	genlmsg_end(msg, hdr);
	return 0;

err:
	genlmsg_cancel(msg, hdr);
	return -EMSGSIZE;
}

static int xpon_nl_dev_get(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct sk_buff *msg;
	int ret;

	if (!xpon)
		return -ENODEV;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		xpon_device_put(xpon);
		return -ENOMEM;
	}

	ret = fill_dev_msg(msg, xpon, info->snd_portid, info->snd_seq, 0,
			   XPON_CMD_DEV_GET);
	xpon_device_put(xpon);
	if (ret) {
		nlmsg_free(msg);
		return ret;
	}
	return genlmsg_reply(msg, info);
}

struct dev_dump_ctx {
	struct sk_buff *skb;
	struct netlink_callback *cb;
	int idx;
	int start;
};

static int dev_dump_cb(struct xpon_device *xpon, void *arg)
{
	struct dev_dump_ctx *d = arg;
	int ret;

	if (d->idx < d->start) {
		d->idx++;
		return 0;
	}
	ret = fill_dev_msg(d->skb, xpon, NETLINK_CB(d->cb->skb).portid,
			   d->cb->nlh->nlmsg_seq, NLM_F_MULTI,
			   XPON_CMD_DEV_GET);
	if (ret)
		return ret;
	d->idx++;
	return 0;
}

static int xpon_nl_dev_dump(struct sk_buff *skb, struct netlink_callback *cb)
{
	struct dev_dump_ctx d = {
		.skb = skb,
		.cb = cb,
		.start = cb->args[0],
	};

	xpon_for_each_device(dev_dump_cb, &d);
	cb->args[0] = d.idx;
	return skb->len;
}

static int xpon_nl_mode_set(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_link_mode mode = {};
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_TECH]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}

	mode.tech = nla_get_u8(info->attrs[XPON_ATTR_TECH]);
	if (info->attrs[XPON_ATTR_RX_RATE_MBPS])
		mode.rx_rate_mbps = nla_get_u32(info->attrs[XPON_ATTR_RX_RATE_MBPS]);
	if (info->attrs[XPON_ATTR_TX_RATE_MBPS])
		mode.tx_rate_mbps = nla_get_u32(info->attrs[XPON_ATTR_TX_RATE_MBPS]);
	if (info->attrs[XPON_ATTR_MODE_FLAGS])
		mode.flags = nla_get_u32(info->attrs[XPON_ATTR_MODE_FLAGS]);

	ret = xpon_set_mode(xpon, &mode);
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_tod_set(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_tod tod = {};
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_TOD_SEC] ||
	    !info->attrs[XPON_ATTR_TOD_NSEC]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}

	if (info->attrs[XPON_ATTR_TOD_SUPERFRAME])
		tod.superframe = nla_get_u32(info->attrs[XPON_ATTR_TOD_SUPERFRAME]);
	tod.seconds = nla_get_u64(info->attrs[XPON_ATTR_TOD_SEC]);
	tod.nanoseconds = nla_get_u32(info->attrs[XPON_ATTR_TOD_NSEC]);
	if (tod.nanoseconds >= NSEC_PER_SEC) {
		xpon_device_put(xpon);
		return -EINVAL;
	}

	ret = xpon_set_tod(xpon, &tod);
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_config_get(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct sk_buff *msg;
	void *hdr;
	u8 val[XPON_MAX_CONFIG_LEN];
	size_t len = sizeof(val);
	u8 src = 0;
	u16 key;
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_CONFIG_KEY]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}
	key = nla_get_u16(info->attrs[XPON_ATTR_CONFIG_KEY]);
	ret = xpon_config_get(xpon, key, val, &len, &src);
	if (ret) {
		xpon_device_put(xpon);
		return ret;
	}

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		xpon_device_put(xpon);
		return -ENOMEM;
	}
	hdr = genlmsg_put_reply(msg, info, &xpon_genl_family, 0,
				XPON_CMD_CONFIG_GET);
	if (!hdr || put_dev_ident(msg, xpon) ||
	    nla_put_u16(msg, XPON_ATTR_CONFIG_KEY, key) ||
	    nla_put(msg, XPON_ATTR_CONFIG_VALUE, len, val) ||
	    nla_put_u8(msg, XPON_ATTR_CONFIG_SOURCE, src)) {
		nlmsg_free(msg);
		xpon_device_put(xpon);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	xpon_device_put(xpon);
	return genlmsg_reply(msg, info);
}

static int xpon_nl_config_set(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_CONFIG_KEY] ||
	    !info->attrs[XPON_ATTR_CONFIG_VALUE]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}

	ret = xpon_config_set(xpon,
			      nla_get_u16(info->attrs[XPON_ATTR_CONFIG_KEY]),
			      nla_data(info->attrs[XPON_ATTR_CONFIG_VALUE]),
			      nla_len(info->attrs[XPON_ATTR_CONFIG_VALUE]),
			      XPON_CFG_SRC_NETLINK);
	xpon_device_put(xpon);
	return ret;
}

static int fill_state_msg(struct sk_buff *msg, struct xpon_device *xpon,
			  u32 portid, u32 seq, int flags, u8 cmd, u32 changed)
{
	struct xpon_state st;
	u8 reboot_image, reboot_depth;
	unsigned long irqflags;
	void *hdr;

	spin_lock_irqsave(&xpon->state_lock, irqflags);
	st = xpon->state;
	reboot_image = xpon->reboot_image;
	reboot_depth = xpon->reboot_depth;
	spin_unlock_irqrestore(&xpon->state_lock, irqflags);

	hdr = genlmsg_put(msg, portid, seq, &xpon_genl_family, flags, cmd);
	if (!hdr)
		return -EMSGSIZE;

	if (put_dev_ident(msg, xpon) ||
	    nla_put_u8(msg, XPON_ATTR_HW_READINESS, st.readiness) ||
	    nla_put_u8(msg, XPON_ATTR_TECH, st.mode.tech) ||
	    nla_put_u32(msg, XPON_ATTR_RX_RATE_MBPS, st.mode.rx_rate_mbps) ||
	    nla_put_u32(msg, XPON_ATTR_TX_RATE_MBPS, st.mode.tx_rate_mbps) ||
	    nla_put_u8(msg, XPON_ATTR_REGISTRATION, st.registration) ||
	    nla_put_u8(msg, XPON_ATTR_ADMIN_UP, st.admin_up) ||
	    nla_put_u8(msg, XPON_ATTR_CARRIER, st.carrier) ||
	    nla_put_u8(msg, XPON_ATTR_SIGNAL_DETECT, st.signal_detect) ||
	    nla_put_u8(msg, XPON_ATTR_LOS, st.los) ||
	    nla_put_u8(msg, XPON_ATTR_ROGUE_ONU, st.rogue_onu) ||
	    nla_put_u32(msg, XPON_ATTR_GPON_ALARMS, st.gpon_alarms))
		goto err;

	if (changed && nla_put_u32(msg, XPON_ATTR_CHANGED, changed))
		goto err;
	if ((changed & XPON_EVENT_REBOOT) &&
	    (nla_put_u8(msg, XPON_ATTR_REBOOT_IMAGE, reboot_image) ||
	     nla_put_u8(msg, XPON_ATTR_REBOOT_DEPTH, reboot_depth)))
		goto err;

	genlmsg_end(msg, hdr);
	return 0;

err:
	genlmsg_cancel(msg, hdr);
	return -EMSGSIZE;
}

static int xpon_nl_state_get(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct sk_buff *msg;
	int ret;

	if (!xpon)
		return -ENODEV;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		xpon_device_put(xpon);
		return -ENOMEM;
	}
	ret = fill_state_msg(msg, xpon, info->snd_portid, info->snd_seq, 0,
			     XPON_CMD_STATE_GET, 0);
	xpon_device_put(xpon);
	if (ret) {
		nlmsg_free(msg);
		return ret;
	}
	return genlmsg_reply(msg, info);
}

static int xpon_nl_hw_status_get(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_hw_status hw = {};
	struct xpon_phy_status pst = {};
	struct xpon_phy_stats pm = {};
	struct sk_buff *msg;
	void *hdr;

	if (!xpon)
		return -ENODEV;

	xpon_status_get_hw(xpon, &hw, &pst, &pm);
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		xpon_device_put(xpon);
		return -ENOMEM;
	}
	hdr = genlmsg_put_reply(msg, info, &xpon_genl_family, 0,
				XPON_CMD_HW_STATUS_GET);
	if (!hdr || put_dev_ident(msg, xpon) ||
	    nla_put_u32(msg, XPON_ATTR_HW_VALID, hw.valid) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_SUPERFRAME, hw.superframe, XPON_ATTR_PAD) ||
	    nla_put_u16(msg, XPON_ATTR_ONU_ID, hw.onu_id) ||
	    nla_put_u32(msg, XPON_ATTR_EQD, hw.eqd) ||
	    nla_put_u8(msg, XPON_ATTR_TOD_SYNCED, hw.tod_synced) ||
	    nla_put_u32(msg, XPON_ATTR_TOD_SUPERFRAME, hw.tod.superframe) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_TOD_SEC, hw.tod.seconds, XPON_ATTR_PAD) ||
	    nla_put_u32(msg, XPON_ATTR_TOD_NSEC, hw.tod.nanoseconds) ||
	    nla_put_u8(msg, XPON_ATTR_FEC_DS, pst.fec_ds) ||
	    nla_put_u8(msg, XPON_ATTR_FEC_US, pst.fec_us) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_BIP_ERRORS, pm.bip_errors, XPON_ATTR_PAD) ||
	    nla_put_u32(msg, XPON_ATTR_FEC_CORR_BYTES, pm.fec_corrected_bytes) ||
	    nla_put_u32(msg, XPON_ATTR_FEC_CORR_CW, pm.fec_corrected_cw) ||
	    nla_put_u32(msg, XPON_ATTR_FEC_UNCORR_CW, pm.fec_uncorrectable_cw) ||
	    nla_put_u32(msg, XPON_ATTR_FEC_TOTAL_CW, pm.fec_total_cw) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_RX_FRAMES, hw.rx_frames ? hw.rx_frames : pm.rx_frames, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_TX_FRAMES, hw.tx_frames ? hw.tx_frames : pm.tx_frames, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_RX_CRC_ERRORS, hw.rx_crc_errors, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_RX_HEC_ERRORS, hw.rx_hec_errors, XPON_ATTR_PAD) ||
	    nla_put_u32(msg, XPON_ATTR_RX_LOF, pm.rx_lof) ||
	    nla_put_u32(msg, XPON_ATTR_FIFO_ERRORS, hw.fifo_errors)) {
		nlmsg_free(msg);
		xpon_device_put(xpon);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	xpon_device_put(xpon);
	return genlmsg_reply(msg, info);
}

static int xpon_nl_telemetry_get(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_optical_telemetry t = {};
	struct sk_buff *msg;
	void *hdr;
	int ret;

	if (!xpon)
		return -ENODEV;
	ret = xpon_optical_get_telemetry(xpon, &t);
	if (ret) {
		xpon_device_put(xpon);
		return ret;
	}

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		xpon_device_put(xpon);
		return -ENOMEM;
	}
	hdr = genlmsg_put_reply(msg, info, &xpon_genl_family, 0,
				XPON_CMD_TELEMETRY_GET);
	if (!hdr || put_dev_ident(msg, xpon) ||
	    nla_put_u32(msg, XPON_ATTR_TELEM_VALID, t.valid) ||
	    nla_put_s32(msg, XPON_ATTR_TEMP_MC, t.temp_mc) ||
	    nla_put_s32(msg, XPON_ATTR_BOSA_TEMP_MC, t.bosa_temp_mc) ||
	    nla_put_u32(msg, XPON_ATTR_VOLTAGE_UV, t.voltage_uv) ||
	    nla_put_u32(msg, XPON_ATTR_BIAS_UA, t.bias_ua) ||
	    nla_put_u32(msg, XPON_ATTR_TX_POWER_NW, t.tx_power_nw) ||
	    nla_put_u32(msg, XPON_ATTR_RX_POWER_NW, t.rx_power_nw) ||
	    nla_put_u32(msg, XPON_ATTR_OPTICAL_ALARMS, t.alarms) ||
	    nla_put_u8(msg, XPON_ATTR_LOS, t.los) ||
	    nla_put_u8(msg, XPON_ATTR_TX_FAULT, t.tx_fault) ||
	    nla_put_u8(msg, XPON_ATTR_ROGUE_ONU, t.rogue_onu)) {
		nlmsg_free(msg);
		xpon_device_put(xpon);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	xpon_device_put(xpon);
	return genlmsg_reply(msg, info);
}

static int xpon_nl_crypto_get(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_crypto_status cs = {};
	struct sk_buff *msg;
	void *hdr;

	if (!xpon)
		return -ENODEV;
	xpon_status_get_crypto(xpon, &cs);

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		xpon_device_put(xpon);
		return -ENOMEM;
	}
	hdr = genlmsg_put_reply(msg, info, &xpon_genl_family, 0,
				XPON_CMD_CRYPTO_GET);
	if (!hdr || put_dev_ident(msg, xpon) ||
	    nla_put_u8(msg, XPON_ATTR_CRYPTO_MODE, cs.mode) ||
	    nla_put_u8(msg, XPON_ATTR_CRYPTO_STATE, cs.state) ||
	    nla_put_u8(msg, XPON_ATTR_CRYPTO_KEY_IDX, cs.active_key_index) ||
	    nla_put_u32(msg, XPON_ATTR_CRYPTO_SWITCH_SF, cs.key_switch_superframe) ||
	    nla_put_u32(msg, XPON_ATTR_CRYPTO_EXCHANGES, cs.key_exchanges) ||
	    nla_put_u8(msg, XPON_ATTR_CRYPTO_PLOAM_IK, cs.ploam_ik_active) ||
	    nla_put_u8(msg, XPON_ATTR_CRYPTO_OMCC_IK, cs.omcc_ik_active)) {
		nlmsg_free(msg);
		xpon_device_put(xpon);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	xpon_device_put(xpon);
	return genlmsg_reply(msg, info);
}

static int xpon_nl_ploam_get(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_ploam_status ps = {};
	struct sk_buff *msg;
	void *hdr;

	if (!xpon)
		return -ENODEV;
	xpon_ploam_get_status(xpon, &ps);

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		xpon_device_put(xpon);
		return -ENOMEM;
	}
	hdr = genlmsg_put_reply(msg, info, &xpon_genl_family, 0,
				XPON_CMD_PLOAM_GET);
	if (!hdr || put_dev_ident(msg, xpon) ||
	    nla_put_u8(msg, XPON_ATTR_PLOAM_STATE, ps.state) ||
	    nla_put_u16(msg, XPON_ATTR_ONU_ID, ps.onu_id) ||
	    nla_put_u32(msg, XPON_ATTR_EQD, ps.eqd) ||
	    nla_put_u32(msg, XPON_ATTR_PLOAM_TO1_FAILS, ps.to1_failures) ||
	    nla_put_u32(msg, XPON_ATTR_PLOAM_RX_MSGS, ps.rx_messages) ||
	    nla_put_u32(msg, XPON_ATTR_PLOAM_TX_MSGS, ps.tx_messages) ||
	    nla_put_u32(msg, XPON_ATTR_PLOAM_DROPS, ps.rx_drops) ||
	    nla_put_u32(msg, XPON_ATTR_CRYPTO_EXCHANGES, ps.key_exchanges) ||
	    nla_put_u32(msg, XPON_ATTR_CRYPTO_SWITCH_SF, ps.key_switch_superframe) ||
	    nla_put_u8(msg, XPON_ATTR_CRYPTO_KEY_IDX, ps.active_key_index)) {
		nlmsg_free(msg);
		xpon_device_put(xpon);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	xpon_device_put(xpon);
	return genlmsg_reply(msg, info);
}

static int xpon_nl_tcont_dump(struct sk_buff *skb, struct netlink_callback *cb)
{
	struct xpon_device *xpon = xpon_find_by_id(0);
	struct xpon_tcont_info *tc;
	unsigned long idx = cb->args[0];

	if (!xpon)
		return 0;

	mutex_lock(&xpon->prov_lock);
	xa_for_each_start(&xpon->tconts, idx, tc, idx) {
		void *hdr = genlmsg_put(skb, NETLINK_CB(cb->skb).portid,
					cb->nlh->nlmsg_seq, &xpon_genl_family,
					NLM_F_MULTI, XPON_CMD_TCONT_GET);
		if (!hdr)
			break;
		if (put_dev_ident(skb, xpon) ||
		    nla_put_u16(skb, XPON_ATTR_ALLOC_ID, tc->alloc_id) ||
		    nla_put_u16(skb, XPON_ATTR_ME_ID, tc->me_id) ||
		    nla_put_u16(skb, XPON_ATTR_HW_SLOT, tc->hw_slot) ||
		    nla_put_u8(skb, XPON_ATTR_POLICY, tc->policy) ||
		    nla_put_u8(skb, XPON_ATTR_HW_ACTIVE, tc->hw_active) ||
		    nla_put_u16(skb, XPON_ATTR_GEM_COUNT, tc->gem_count)) {
			genlmsg_cancel(skb, hdr);
			break;
		}
		genlmsg_end(skb, hdr);
		cb->args[0] = idx + 1;
	}
	mutex_unlock(&xpon->prov_lock);
	xpon_device_put(xpon);
	return skb->len;
}

static int xpon_nl_tcont_set(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	u16 alloc_id, me_id = 0;
	u8 policy = 0;
	bool valid = true;
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_ALLOC_ID]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}
	alloc_id = nla_get_u16(info->attrs[XPON_ATTR_ALLOC_ID]);
	if (info->attrs[XPON_ATTR_ME_ID])
		me_id = nla_get_u16(info->attrs[XPON_ATTR_ME_ID]);
	if (info->attrs[XPON_ATTR_POLICY])
		policy = nla_get_u8(info->attrs[XPON_ATTR_POLICY]);
	if (info->attrs[XPON_ATTR_ENABLED])
		valid = !!nla_get_u8(info->attrs[XPON_ATTR_ENABLED]);

	ret = xpon_tcont_set(xpon, alloc_id, me_id, policy, valid);
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_gem_dump(struct sk_buff *skb, struct netlink_callback *cb)
{
	struct xpon_device *xpon = xpon_find_by_id(0);
	struct xpon_gem_info *g;
	unsigned long idx = cb->args[0];

	if (!xpon)
		return 0;

	mutex_lock(&xpon->prov_lock);
	xa_for_each_start(&xpon->gems, idx, g, idx) {
		struct xpon_port_stats st = g->stats;
		void *hdr = genlmsg_put(skb, NETLINK_CB(cb->skb).portid,
					cb->nlh->nlmsg_seq, &xpon_genl_family,
					NLM_F_MULTI, XPON_CMD_GEM_GET);
		if (!hdr)
			break;
		if (xpon->ops->get_gem_stats)
			xpon->ops->get_gem_stats(xpon, g->gem_port_id, &st);
		if (put_dev_ident(skb, xpon) ||
		    nla_put_u16(skb, XPON_ATTR_GEM_PORT_ID, g->gem_port_id) ||
		    nla_put_u16(skb, XPON_ATTR_ME_ID, g->me_id) ||
		    nla_put_u16(skb, XPON_ATTR_ALLOC_ID, g->tcont_alloc_id) ||
		    nla_put_u16(skb, XPON_ATTR_TCONT_ME_ID, g->tcont_me_id) ||
		    nla_put_u8(skb, XPON_ATTR_GEM_DIR, g->direction) ||
		    nla_put_u8(skb, XPON_ATTR_GEM_TYPE, g->type) ||
		    nla_put_u8(skb, XPON_ATTR_CRYPTO_STATE, g->crypto.status) ||
		    nla_put_u8(skb, XPON_ATTR_CRYPTO_MODE, g->crypto.mode) ||
		    nla_put_u8(skb, XPON_ATTR_CRYPTO_DIR, g->crypto.direction) ||
		    nla_put_u8(skb, XPON_ATTR_CRYPTO_KEY_IDX, g->crypto.key_index) ||
		    nla_put_u8(skb, XPON_ATTR_HW_ACTIVE, g->hw_active) ||
		    nla_put_u32(skb, XPON_ATTR_NETDEV_IFINDEX, g->endpoint_ifindex) ||
		    nla_put_u64_64bit(skb, XPON_ATTR_RX_PACKETS, st.rx_packets, XPON_ATTR_PAD) ||
		    nla_put_u64_64bit(skb, XPON_ATTR_RX_BYTES, st.rx_bytes, XPON_ATTR_PAD) ||
		    nla_put_u64_64bit(skb, XPON_ATTR_TX_PACKETS, st.tx_packets, XPON_ATTR_PAD) ||
		    nla_put_u64_64bit(skb, XPON_ATTR_TX_BYTES, st.tx_bytes, XPON_ATTR_PAD)) {
			genlmsg_cancel(skb, hdr);
			break;
		}
		genlmsg_end(skb, hdr);
		cb->args[0] = idx + 1;
	}
	mutex_unlock(&xpon->prov_lock);
	xpon_device_put(xpon);
	return skb->len;
}

static int xpon_nl_gem_set(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_gem_info g = {};
	bool valid = true;
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_GEM_PORT_ID]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}
	g.gem_port_id = nla_get_u16(info->attrs[XPON_ATTR_GEM_PORT_ID]);
	if (info->attrs[XPON_ATTR_ME_ID])
		g.me_id = nla_get_u16(info->attrs[XPON_ATTR_ME_ID]);
	if (info->attrs[XPON_ATTR_ALLOC_ID])
		g.tcont_alloc_id = nla_get_u16(info->attrs[XPON_ATTR_ALLOC_ID]);
	if (info->attrs[XPON_ATTR_GEM_DIR])
		g.direction = nla_get_u8(info->attrs[XPON_ATTR_GEM_DIR]);
	else
		g.direction = XPON_UAPI_GEM_DIR_BIDIR;
	if (info->attrs[XPON_ATTR_GEM_TYPE])
		g.type = nla_get_u8(info->attrs[XPON_ATTR_GEM_TYPE]);
	if (info->attrs[XPON_ATTR_ENABLED])
		valid = !!nla_get_u8(info->attrs[XPON_ATTR_ENABLED]);

	ret = xpon_gem_set(xpon, &g, valid);
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_link_dump(struct sk_buff *skb, struct netlink_callback *cb)
{
	struct xpon_device *xpon = xpon_find_by_id(0);
	int i;

	if (!xpon)
		return 0;

	for (i = cb->args[0]; i < XPON_MAX_LLIDS_SW; i++) {
		struct xpon_llid_info snap;
		struct xpon_port_stats st = {};
		void *hdr;

		mutex_lock(&xpon->prov_lock);
		snap = xpon->llids[i];
		mutex_unlock(&xpon->prov_lock);

		if (!snap.link_id)
			continue;
		hdr = genlmsg_put(skb, NETLINK_CB(cb->skb).portid,
				  cb->nlh->nlmsg_seq, &xpon_genl_family,
				  NLM_F_MULTI, XPON_CMD_LINK_GET);
		if (!hdr)
			break;
		if (xpon->ops->get_llid_stats)
			xpon->ops->get_llid_stats(xpon, snap.link_id, &st);
		if (put_dev_ident(skb, xpon) ||
		    nla_put_u32(skb, XPON_ATTR_LINK_ID, snap.link_id) ||
		    nla_put_u16(skb, XPON_ATTR_WIRE_ID, snap.llid) ||
		    nla_put(skb, XPON_ATTR_MAC_ADDR, ETH_ALEN, snap.mac_addr) ||
		    nla_put_u8(skb, XPON_ATTR_LINK_STATE, snap.state) ||
		    nla_put_u8(skb, XPON_ATTR_ENABLED, snap.admin_enabled) ||
		    nla_put_u32(skb, XPON_ATTR_RTT_TQ, snap.rtt_tq) ||
		    nla_put_u32(skb, XPON_ATTR_TIME_DRIFT, snap.time_drift) ||
		    nla_put_u8(skb, XPON_ATTR_CRYPTO_STATE, snap.crypto.status) ||
		    nla_put_u8(skb, XPON_ATTR_CRYPTO_MODE, snap.crypto.mode) ||
		    (st.valid &&
		     (nla_put_u64_64bit(skb, XPON_ATTR_RX_PACKETS,
					st.rx_packets, XPON_ATTR_PAD) ||
		      nla_put_u64_64bit(skb, XPON_ATTR_RX_BYTES,
					st.rx_bytes, XPON_ATTR_PAD) ||
		      nla_put_u64_64bit(skb, XPON_ATTR_TX_PACKETS,
					st.tx_packets, XPON_ATTR_PAD) ||
		      nla_put_u64_64bit(skb, XPON_ATTR_TX_BYTES,
					st.tx_bytes, XPON_ATTR_PAD)))) {
			genlmsg_cancel(skb, hdr);
			break;
		}
		genlmsg_end(skb, hdr);
		cb->args[0] = i + 1;
	}
	xpon_device_put(xpon);
	return skb->len;
}

static int xpon_nl_link_set(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	int ret = -EOPNOTSUPP;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_LINK_ID] || !info->attrs[XPON_ATTR_ENABLED]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}
	if (xpon->ops->set_llid_admin)
		ret = xpon->ops->set_llid_admin(xpon,
				nla_get_u32(info->attrs[XPON_ATTR_LINK_ID]),
				!!nla_get_u8(info->attrs[XPON_ATTR_ENABLED]));
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_report_get(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_report_config cfg = {};
	struct sk_buff *msg;
	void *hdr;
	u16 link_id;
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!xpon->ops->get_report) {
		xpon_device_put(xpon);
		return -EOPNOTSUPP;
	}
	link_id = info->attrs[XPON_ATTR_LINK_ID] ?
		  nla_get_u32(info->attrs[XPON_ATTR_LINK_ID]) : 1;
	if (info->attrs[XPON_ATTR_REPORT_SET])
		cfg.set = nla_get_u8(info->attrs[XPON_ATTR_REPORT_SET]);
	if (info->attrs[XPON_ATTR_QUEUE])
		cfg.queue = nla_get_u8(info->attrs[XPON_ATTR_QUEUE]);

	ret = xpon->ops->get_report(xpon, link_id, &cfg);
	if (ret) {
		xpon_device_put(xpon);
		return ret;
	}
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		xpon_device_put(xpon);
		return -ENOMEM;
	}
	hdr = genlmsg_put_reply(msg, info, &xpon_genl_family, 0,
				XPON_CMD_REPORT_GET);
	if (!hdr || put_dev_ident(msg, xpon) ||
	    nla_put_u32(msg, XPON_ATTR_LINK_ID, link_id) ||
	    nla_put_u8(msg, XPON_ATTR_REPORT_SETS, cfg.sets) ||
	    nla_put_u8(msg, XPON_ATTR_REPORT_SET, cfg.set) ||
	    nla_put_u8(msg, XPON_ATTR_QUEUE, cfg.queue) ||
	    nla_put_u32(msg, XPON_ATTR_THRESHOLD_TQ, cfg.threshold_tq) ||
	    nla_put_u8(msg, XPON_ATTR_REPORT_QUEUE_BITMAP, cfg.queue_bitmap) ||
	    nla_put_u8(msg, XPON_ATTR_REPORT_MODE, cfg.report_mode)) {
		nlmsg_free(msg);
		xpon_device_put(xpon);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	xpon_device_put(xpon);
	return genlmsg_reply(msg, info);
}

static int xpon_nl_report_set(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_report_config cfg = {};
	u16 link_id;
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!xpon->ops->set_report) {
		xpon_device_put(xpon);
		return -EOPNOTSUPP;
	}
	link_id = info->attrs[XPON_ATTR_LINK_ID] ?
		  nla_get_u32(info->attrs[XPON_ATTR_LINK_ID]) : 1;
	if (info->attrs[XPON_ATTR_REPORT_SETS])
		cfg.sets = nla_get_u8(info->attrs[XPON_ATTR_REPORT_SETS]);
	if (info->attrs[XPON_ATTR_REPORT_SET])
		cfg.set = nla_get_u8(info->attrs[XPON_ATTR_REPORT_SET]);
	if (info->attrs[XPON_ATTR_QUEUE])
		cfg.queue = nla_get_u8(info->attrs[XPON_ATTR_QUEUE]);
	if (info->attrs[XPON_ATTR_THRESHOLD_TQ])
		cfg.threshold_tq = nla_get_u32(info->attrs[XPON_ATTR_THRESHOLD_TQ]);
	if (info->attrs[XPON_ATTR_REPORT_QUEUE_BITMAP])
		cfg.queue_bitmap = nla_get_u8(info->attrs[XPON_ATTR_REPORT_QUEUE_BITMAP]);
	if (info->attrs[XPON_ATTR_REPORT_MODE]) {
		cfg.report_mode = nla_get_u8(info->attrs[XPON_ATTR_REPORT_MODE]);
		if (cfg.report_mode > XPON_REPORT_MODE_QL_MULTI_SET) {
			xpon_device_put(xpon);
			return -EINVAL;
		}
	}

	ret = xpon->ops->set_report(xpon, link_id, &cfg);
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_uni_dump(struct sk_buff *skb, struct netlink_callback *cb)
{
	struct xpon_device *xpon = xpon_find_by_id(0);
	int i;

	if (!xpon)
		return 0;

	for (i = cb->args[0]; i < xpon->uni_count; i++) {
		struct net_device *ndev = xpon_uni_get_netdev(xpon, i + 1);
		void *hdr = genlmsg_put(skb, NETLINK_CB(cb->skb).portid,
					cb->nlh->nlmsg_seq, &xpon_genl_family,
					NLM_F_MULTI, XPON_CMD_UNI_GET);
		if (!hdr) {
			dev_put(ndev);
			break;
		}
		if (put_dev_ident(skb, xpon) ||
		    nla_put_u16(skb, XPON_ATTR_UNI_ID, i + 1) ||
		    nla_put_u8(skb, XPON_ATTR_ENABLED, xpon->unis[i].admin_enabled) ||
		    (ndev && nla_put_u32(skb, XPON_ATTR_NETDEV_IFINDEX, ndev->ifindex)) ||
		    (ndev && nla_put_string(skb, XPON_ATTR_NAME, ndev->name))) {
			dev_put(ndev);
			genlmsg_cancel(skb, hdr);
			break;
		}
		dev_put(ndev);
		genlmsg_end(skb, hdr);
		cb->args[0] = i + 1;
	}
	xpon_device_put(xpon);
	return skb->len;
}

static int xpon_nl_uni_set(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_UNI_ID] || !info->attrs[XPON_ATTR_ENABLED]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}
	ret = xpon_uni_set_admin(xpon,
				 nla_get_u16(info->attrs[XPON_ATTR_UNI_ID]),
				 !!nla_get_u8(info->attrs[XPON_ATTR_ENABLED]));
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_endpoint_set(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_endpoint_config cfg = {};
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_ID]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}
	cfg.id = nla_get_u32(info->attrs[XPON_ATTR_ID]);
	if (info->attrs[XPON_ATTR_TYPE])
		cfg.type = nla_get_u8(info->attrs[XPON_ATTR_TYPE]);
	if (cfg.type == XPON_ENDPOINT_LLID) {
		if (!info->attrs[XPON_ATTR_LINK_ID]) {
			xpon_device_put(xpon);
			return -EINVAL;
		}
		if (info->attrs[XPON_ATTR_WIRE_ID])
			cfg.wire_id = nla_get_u16(info->attrs[XPON_ATTR_WIRE_ID]);
	} else {
		if (!info->attrs[XPON_ATTR_WIRE_ID]) {
			xpon_device_put(xpon);
			return -EINVAL;
		}
		cfg.wire_id = nla_get_u16(info->attrs[XPON_ATTR_WIRE_ID]);
	}
	if (info->attrs[XPON_ATTR_SCHEDULER_ID])
		cfg.scheduler_id = nla_get_u16(info->attrs[XPON_ATTR_SCHEDULER_ID]);
	if (info->attrs[XPON_ATTR_LINK_ID])
		cfg.link_id = nla_get_u32(info->attrs[XPON_ATTR_LINK_ID]);
	if (info->attrs[XPON_ATTR_QUEUE])
		cfg.queue = nla_get_u8(info->attrs[XPON_ATTR_QUEUE]);
	cfg.enabled = info->attrs[XPON_ATTR_ENABLED] ?
		      !!nla_get_u8(info->attrs[XPON_ATTR_ENABLED]) : true;

	ret = xpon_endpoint_set(xpon, &cfg);
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_endpoint_del(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_ID]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}
	ret = xpon_endpoint_delete(xpon, nla_get_u32(info->attrs[XPON_ATTR_ID]));
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_endpoint_dump(struct sk_buff *skb, struct netlink_callback *cb)
{
	struct xpon_device *xpon = xpon_find_by_id(0);
	struct xpon_endpoint *ep;
	unsigned long idx = cb->args[0];

	if (!xpon)
		return 0;

	mutex_lock(&xpon->prov_lock);
	xa_for_each_start(&xpon->endpoints, idx, ep, idx) {
		void *hdr = genlmsg_put(skb, NETLINK_CB(cb->skb).portid,
					cb->nlh->nlmsg_seq, &xpon_genl_family,
					NLM_F_MULTI, XPON_CMD_ENDPOINT_GET);
		if (!hdr)
			break;
		if (put_dev_ident(skb, xpon) ||
		    nla_put_u32(skb, XPON_ATTR_ID, ep->config.id) ||
		    nla_put_u8(skb, XPON_ATTR_TYPE, ep->config.type) ||
		    nla_put_u16(skb, XPON_ATTR_WIRE_ID, ep->config.wire_id) ||
		    nla_put_u16(skb, XPON_ATTR_SCHEDULER_ID, ep->config.scheduler_id) ||
		    nla_put_u32(skb, XPON_ATTR_LINK_ID, ep->config.link_id) ||
		    nla_put_u8(skb, XPON_ATTR_QUEUE, ep->config.queue) ||
		    nla_put_u8(skb, XPON_ATTR_ENABLED, ep->config.enabled) ||
		    (ep->netdev && nla_put_u32(skb, XPON_ATTR_NETDEV_IFINDEX,
					       ep->netdev->ifindex))) {
			genlmsg_cancel(skb, hdr);
			break;
		}
		genlmsg_end(skb, hdr);
		cb->args[0] = idx + 1;
	}
	mutex_unlock(&xpon->prov_lock);
	xpon_device_put(xpon);
	return skb->len;
}

static int xpon_nl_rule_new(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_rule r = {};
	int ret;

	if (!xpon)
		return -ENODEV;

	r.origin = XPON_UAPI_RULE_USER;
	r.dir = info->attrs[XPON_ATTR_RULE_DIR] ?
		nla_get_u8(info->attrs[XPON_ATTR_RULE_DIR]) : XPON_UAPI_RULE_BIDIR;
	r.match.tag_count = 0xff;
	r.match.outer_vid = 0xffff;
	r.match.outer_pcp = 0xff;
	r.match.inner_vid = 0xffff;
	r.match.inner_pcp = 0xff;
	r.action.new_outer_pcp = 0xff;
	r.action.new_inner_pcp = 0xff;

	if (info->attrs[XPON_ATTR_ID])
		r.id = nla_get_u32(info->attrs[XPON_ATTR_ID]);
	if (info->attrs[XPON_ATTR_RULE_PRIORITY])
		r.priority = nla_get_u16(info->attrs[XPON_ATTR_RULE_PRIORITY]);
	if (info->attrs[XPON_ATTR_UNI_ID])
		r.uni_id = nla_get_u16(info->attrs[XPON_ATTR_UNI_ID]);
	if (info->attrs[XPON_ATTR_ANI_ID])
		r.ani_id = nla_get_u16(info->attrs[XPON_ATTR_ANI_ID]);
	if (info->attrs[XPON_ATTR_METER_ID])
		r.meter_id = nla_get_u16(info->attrs[XPON_ATTR_METER_ID]);
	if (info->attrs[XPON_ATTR_WIRE_ID])
		r.wire_id = nla_get_u16(info->attrs[XPON_ATTR_WIRE_ID]);
	if (info->attrs[XPON_ATTR_ALLOC_ID])
		r.tcont_alloc_id = nla_get_u16(info->attrs[XPON_ATTR_ALLOC_ID]);
	if (info->attrs[XPON_ATTR_QUEUE])
		r.queue = nla_get_u8(info->attrs[XPON_ATTR_QUEUE]);

	if (info->attrs[XPON_ATTR_MATCH_TAG_COUNT])
		r.match.tag_count = nla_get_u8(info->attrs[XPON_ATTR_MATCH_TAG_COUNT]);
	if (info->attrs[XPON_ATTR_MATCH_OUTER_TPID])
		r.match.outer_tpid = cpu_to_be16(nla_get_u16(info->attrs[XPON_ATTR_MATCH_OUTER_TPID]));
	if (info->attrs[XPON_ATTR_MATCH_OUTER_VID])
		r.match.outer_vid = nla_get_u16(info->attrs[XPON_ATTR_MATCH_OUTER_VID]);
	if (info->attrs[XPON_ATTR_MATCH_OUTER_PCP])
		r.match.outer_pcp = nla_get_u8(info->attrs[XPON_ATTR_MATCH_OUTER_PCP]);
	if (info->attrs[XPON_ATTR_MATCH_OUTER_DEI]) {
		r.match.outer_dei_valid = true;
		r.match.outer_dei = !!nla_get_u8(info->attrs[XPON_ATTR_MATCH_OUTER_DEI]);
	}
	if (info->attrs[XPON_ATTR_MATCH_INNER_TPID])
		r.match.inner_tpid = cpu_to_be16(nla_get_u16(info->attrs[XPON_ATTR_MATCH_INNER_TPID]));
	if (info->attrs[XPON_ATTR_MATCH_INNER_VID])
		r.match.inner_vid = nla_get_u16(info->attrs[XPON_ATTR_MATCH_INNER_VID]);
	if (info->attrs[XPON_ATTR_MATCH_INNER_PCP])
		r.match.inner_pcp = nla_get_u8(info->attrs[XPON_ATTR_MATCH_INNER_PCP]);
	if (info->attrs[XPON_ATTR_MATCH_INNER_DEI]) {
		r.match.inner_dei_valid = true;
		r.match.inner_dei = !!nla_get_u8(info->attrs[XPON_ATTR_MATCH_INNER_DEI]);
	}
	if (info->attrs[XPON_ATTR_MATCH_ETHERTYPE])
		r.match.ethertype = cpu_to_be16(nla_get_u16(info->attrs[XPON_ATTR_MATCH_ETHERTYPE]));

	if (info->attrs[XPON_ATTR_ACT_DROP])
		r.action.drop = !!nla_get_u8(info->attrs[XPON_ATTR_ACT_DROP]);
	if (info->attrs[XPON_ATTR_ACT_POP_TAGS])
		r.action.pop_tags = nla_get_u8(info->attrs[XPON_ATTR_ACT_POP_TAGS]);
	if (info->attrs[XPON_ATTR_ACT_PUSH_OUTER])
		r.action.push_outer = !!nla_get_u8(info->attrs[XPON_ATTR_ACT_PUSH_OUTER]);
	if (info->attrs[XPON_ATTR_ACT_OUTER_TPID])
		r.action.new_outer_tpid = cpu_to_be16(nla_get_u16(info->attrs[XPON_ATTR_ACT_OUTER_TPID]));
	if (info->attrs[XPON_ATTR_ACT_OUTER_VID])
		r.action.new_outer_vid = nla_get_u16(info->attrs[XPON_ATTR_ACT_OUTER_VID]);
	if (info->attrs[XPON_ATTR_ACT_OUTER_PCP])
		r.action.new_outer_pcp = nla_get_u8(info->attrs[XPON_ATTR_ACT_OUTER_PCP]);
	if (info->attrs[XPON_ATTR_ACT_OUTER_DEI])
		r.action.new_outer_dei = nla_get_u8(info->attrs[XPON_ATTR_ACT_OUTER_DEI]);
	if (info->attrs[XPON_ATTR_ACT_PUSH_INNER])
		r.action.push_inner = !!nla_get_u8(info->attrs[XPON_ATTR_ACT_PUSH_INNER]);
	if (info->attrs[XPON_ATTR_ACT_INNER_TPID])
		r.action.new_inner_tpid = cpu_to_be16(nla_get_u16(info->attrs[XPON_ATTR_ACT_INNER_TPID]));
	if (info->attrs[XPON_ATTR_ACT_INNER_VID])
		r.action.new_inner_vid = nla_get_u16(info->attrs[XPON_ATTR_ACT_INNER_VID]);
	if (info->attrs[XPON_ATTR_ACT_INNER_PCP])
		r.action.new_inner_pcp = nla_get_u8(info->attrs[XPON_ATTR_ACT_INNER_PCP]);
	if (info->attrs[XPON_ATTR_ACT_INNER_DEI])
		r.action.new_inner_dei = nla_get_u8(info->attrs[XPON_ATTR_ACT_INNER_DEI]);

	ret = xpon_rule_apply(xpon, &r);
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_rule_del(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_ID]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}
	ret = xpon_rule_delete(xpon, nla_get_u32(info->attrs[XPON_ATTR_ID]));
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_rule_dump(struct sk_buff *skb, struct netlink_callback *cb)
{
	struct xpon_device *xpon = xpon_find_by_id(0);
	struct xpon_rule *r, snap;
	struct xpon_rule_stats rst;
	unsigned long idx = cb->args[0];

	if (!xpon)
		return 0;

	for (;;) {
		void *hdr;
		bool found = false;

		mutex_lock(&xpon->prov_lock);
		r = xa_find(&xpon->rules, &idx, ULONG_MAX, XA_PRESENT);
		if (r) {
			snap = *r;
			found = true;
		}
		mutex_unlock(&xpon->prov_lock);
		if (!found)
			break;

		memset(&rst, 0, sizeof(rst));
		if (snap.hw_flags & XPON_RULE_HW_STATS)
			xpon_rule_get_stats(xpon, snap.id, &rst);

		hdr = genlmsg_put(skb, NETLINK_CB(cb->skb).portid,
				  cb->nlh->nlmsg_seq, &xpon_genl_family,
				  NLM_F_MULTI, XPON_CMD_RULE_GET);
		if (!hdr)
			break;
		if (put_dev_ident(skb, xpon) ||
		    nla_put_u32(skb, XPON_ATTR_ID, snap.id) ||
		    nla_put_u8(skb, XPON_ATTR_RULE_ORIGIN, snap.origin) ||
		    nla_put_u8(skb, XPON_ATTR_RULE_DIR, snap.dir) ||
		    nla_put_u16(skb, XPON_ATTR_RULE_PRIORITY, snap.priority) ||
		    nla_put_u16(skb, XPON_ATTR_UNI_ID, snap.uni_id) ||
		    nla_put_u16(skb, XPON_ATTR_ANI_ID, snap.ani_id) ||
		    nla_put_u16(skb, XPON_ATTR_METER_ID, snap.meter_id) ||
		    nla_put_u16(skb, XPON_ATTR_WIRE_ID, snap.wire_id) ||
		    nla_put_u16(skb, XPON_ATTR_ALLOC_ID, snap.tcont_alloc_id) ||
		    nla_put_u8(skb, XPON_ATTR_QUEUE, snap.queue) ||
		    nla_put_u8(skb, XPON_ATTR_OFFLOADED, snap.offloaded) ||
		    nla_put_u32(skb, XPON_ATTR_RULE_HW_FLAGS, snap.hw_flags) ||
		    nla_put_u8(skb, XPON_ATTR_MATCH_TAG_COUNT, snap.match.tag_count) ||
		    nla_put_u16(skb, XPON_ATTR_MATCH_OUTER_TPID,
				be16_to_cpu(snap.match.outer_tpid)) ||
		    nla_put_u16(skb, XPON_ATTR_MATCH_OUTER_VID, snap.match.outer_vid) ||
		    nla_put_u8(skb, XPON_ATTR_MATCH_OUTER_PCP, snap.match.outer_pcp) ||
		    (snap.match.outer_dei_valid &&
		     nla_put_u8(skb, XPON_ATTR_MATCH_OUTER_DEI, snap.match.outer_dei)) ||
		    nla_put_u16(skb, XPON_ATTR_MATCH_INNER_TPID,
				be16_to_cpu(snap.match.inner_tpid)) ||
		    nla_put_u16(skb, XPON_ATTR_MATCH_INNER_VID, snap.match.inner_vid) ||
		    nla_put_u8(skb, XPON_ATTR_MATCH_INNER_PCP, snap.match.inner_pcp) ||
		    (snap.match.inner_dei_valid &&
		     nla_put_u8(skb, XPON_ATTR_MATCH_INNER_DEI, snap.match.inner_dei)) ||
		    nla_put_u16(skb, XPON_ATTR_MATCH_ETHERTYPE,
				be16_to_cpu(snap.match.ethertype)) ||
		    nla_put_u8(skb, XPON_ATTR_ACT_DROP, snap.action.drop) ||
		    nla_put_u8(skb, XPON_ATTR_ACT_POP_TAGS, snap.action.pop_tags) ||
		    nla_put_u8(skb, XPON_ATTR_ACT_PUSH_OUTER, snap.action.push_outer) ||
		    nla_put_u16(skb, XPON_ATTR_ACT_OUTER_TPID,
				be16_to_cpu(snap.action.new_outer_tpid)) ||
		    nla_put_u16(skb, XPON_ATTR_ACT_OUTER_VID, snap.action.new_outer_vid) ||
		    nla_put_u8(skb, XPON_ATTR_ACT_OUTER_PCP, snap.action.new_outer_pcp) ||
		    nla_put_u8(skb, XPON_ATTR_ACT_OUTER_DEI, snap.action.new_outer_dei) ||
		    nla_put_u8(skb, XPON_ATTR_ACT_PUSH_INNER, snap.action.push_inner) ||
		    nla_put_u16(skb, XPON_ATTR_ACT_INNER_TPID,
				be16_to_cpu(snap.action.new_inner_tpid)) ||
		    nla_put_u16(skb, XPON_ATTR_ACT_INNER_VID, snap.action.new_inner_vid) ||
		    nla_put_u8(skb, XPON_ATTR_ACT_INNER_PCP, snap.action.new_inner_pcp) ||
		    nla_put_u8(skb, XPON_ATTR_ACT_INNER_DEI, snap.action.new_inner_dei) ||
		    (rst.valid &&
		     (nla_put_u64_64bit(skb, XPON_ATTR_RULE_HIT_PACKETS,
					rst.packets, XPON_ATTR_PAD) ||
		      nla_put_u64_64bit(skb, XPON_ATTR_RULE_HIT_BYTES,
					rst.bytes, XPON_ATTR_PAD)))) {
			genlmsg_cancel(skb, hdr);
			break;
		}
		genlmsg_end(skb, hdr);
		if (idx == ULONG_MAX)
			break;
		idx++;
		cb->args[0] = idx;
	}
	xpon_device_put(xpon);
	return skb->len;
}

/* ---------------- OMCI & OAM Commands + Pluggable Transport ---------------- */

static int xpon_nl_omci_get(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_omci_status st = {};
	struct sk_buff *msg;
	void *hdr;

	if (!xpon)
		return -ENODEV;
	xpon_omci_get_status(xpon, &st);

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		xpon_device_put(xpon);
		return -ENOMEM;
	}
	hdr = genlmsg_put_reply(msg, info, &xpon_genl_family, 0,
				XPON_CMD_OMCI_GET);
	if (!hdr || put_dev_ident(msg, xpon) ||
	    nla_put_u8(msg, XPON_ATTR_CTRL_OWNER, st.owner) ||
	    nla_put_u8(msg, XPON_ATTR_CHANNEL_UP, st.channel_up) ||
	    nla_put_u8(msg, XPON_ATTR_OPERATIONAL, st.operational) ||
	    nla_put_u16(msg, XPON_ATTR_ONU_ID, st.onu_id) ||
	    nla_put_u16(msg, XPON_ATTR_GEM_PORT_ID, st.omcc_gem_port) ||
	    nla_put_u16(msg, XPON_ATTR_MIB_SYNC, st.mib_sync) ||
	    nla_put_u32(msg, XPON_ATTR_MIB_OBJECTS, st.mib_objects) ||
	    nla_put_u8(msg, XPON_ATTR_OLT_PROFILE, st.profile_effective) ||
	    nla_put_u32(msg, XPON_ATTR_OLT_QUIRKS, st.profile_quirks) ||
	    (xpon_omci_veip_slot_valid(st.veip_slot_effective) &&
	     nla_put_u8(msg, XPON_ATTR_VEIP_SLOT, st.veip_slot_effective)) ||
	    nla_put_string(msg, XPON_ATTR_OLT_VENDOR, st.olt_g.vendor_id) ||
	    nla_put_string(msg, XPON_ATTR_OLT_EQUIP_ID, st.olt_g.equipment_id) ||
	    nla_put_string(msg, XPON_ATTR_OLT_VERSION, st.olt_g.version) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_RX_PACKETS, st.rx_packets, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_RX_BYTES, st.rx_bytes, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_RX_DROPPED, st.rx_dropped, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_TX_PACKETS, st.tx_packets, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_TX_BYTES, st.tx_bytes, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_TX_ERRORS, st.tx_errors, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_AGENT_RESPONSES, st.responses, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_AGENT_DUPLICATES, st.duplicates, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_AGENT_UNSUPPORTED, st.unsupported, XPON_ATTR_PAD)) {
		nlmsg_free(msg);
		xpon_device_put(xpon);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	xpon_device_put(xpon);
	return genlmsg_reply(msg, info);
}

static int xpon_nl_omci_mib_get(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	u8 data[256];
	size_t len = sizeof(data);
	u16 class_id, entity_id, mask = 0;
	struct sk_buff *msg;
	void *hdr;
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_CLASS_ID] || !info->attrs[XPON_ATTR_ENTITY_ID]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}
	class_id = nla_get_u16(info->attrs[XPON_ATTR_CLASS_ID]);
	entity_id = nla_get_u16(info->attrs[XPON_ATTR_ENTITY_ID]);
	if (info->attrs[XPON_ATTR_ATTR_MASK])
		mask = nla_get_u16(info->attrs[XPON_ATTR_ATTR_MASK]);

	ret = xpon_omci_mib_get(xpon, class_id, entity_id, &mask, data, &len);
	if (ret) {
		xpon_device_put(xpon);
		return ret;
	}
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		xpon_device_put(xpon);
		return -ENOMEM;
	}
	hdr = genlmsg_put_reply(msg, info, &xpon_genl_family, 0,
				XPON_CMD_OMCI_MIB_GET);
	if (!hdr || put_dev_ident(msg, xpon) ||
	    nla_put_u16(msg, XPON_ATTR_CLASS_ID, class_id) ||
	    nla_put_u16(msg, XPON_ATTR_ENTITY_ID, entity_id) ||
	    nla_put_u16(msg, XPON_ATTR_ATTR_MASK, mask) ||
	    nla_put(msg, XPON_ATTR_ATTR_DATA, len, data)) {
		nlmsg_free(msg);
		xpon_device_put(xpon);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	xpon_device_put(xpon);
	return genlmsg_reply(msg, info);
}

static int xpon_nl_omci_mib_set(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_CLASS_ID] || !info->attrs[XPON_ATTR_ENTITY_ID] ||
	    !info->attrs[XPON_ATTR_ATTR_MASK] || !info->attrs[XPON_ATTR_ATTR_DATA]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}
	ret = xpon_omci_mib_set(xpon,
				nla_get_u16(info->attrs[XPON_ATTR_CLASS_ID]),
				nla_get_u16(info->attrs[XPON_ATTR_ENTITY_ID]),
				nla_get_u16(info->attrs[XPON_ATTR_ATTR_MASK]),
				nla_data(info->attrs[XPON_ATTR_ATTR_DATA]),
				nla_len(info->attrs[XPON_ATTR_ATTR_DATA]));
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_omci_mib_del(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_CLASS_ID] || !info->attrs[XPON_ATTR_ENTITY_ID]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}
	ret = xpon_omci_mib_del(xpon,
				nla_get_u16(info->attrs[XPON_ATTR_CLASS_ID]),
				nla_get_u16(info->attrs[XPON_ATTR_ENTITY_ID]));
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_omci_mib_reset(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);

	if (!xpon)
		return -ENODEV;
	xpon_omci_mib_reset(xpon);
	xpon_device_put(xpon);
	return 0;
}

static int xpon_nl_ctrl_bind(struct genl_info *info, bool is_omci)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	bool fb = info->attrs[XPON_ATTR_FALLBACK_KERNEL] ?
		  !!nla_get_u8(info->attrs[XPON_ATTR_FALLBACK_KERNEL]) : true;
	int ret;

	if (!xpon)
		return -ENODEV;

	ret = xpon_ctrl_set_owner(is_omci ? &xpon->omci_chan : &xpon->oam_chan,
				  XPON_CTRL_OWNER_NETLINK,
				  genl_info_net(info), info->snd_portid, fb);
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_ctrl_unbind(struct genl_info *info, bool is_omci)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	int ret;

	if (!xpon)
		return -ENODEV;

	ret = xpon_ctrl_set_owner(is_omci ? &xpon->omci_chan : &xpon->oam_chan,
				  XPON_CTRL_OWNER_KERNEL, NULL, 0, true);
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_ctrl_tx(struct genl_info *info, bool is_omci)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	u16 port_id = 0;
	u32 flags = is_omci ? XPON_CTRL_F_OMCI : XPON_CTRL_F_OAM;
	int ret;

	if (!xpon)
		return -ENODEV;
	if (!info->attrs[XPON_ATTR_FRAME]) {
		xpon_device_put(xpon);
		return -EINVAL;
	}
	if (info->attrs[XPON_ATTR_PORT_ID])
		port_id = nla_get_u16(info->attrs[XPON_ATTR_PORT_ID]);
	else if (info->attrs[XPON_ATTR_LINK_ID])
		port_id = nla_get_u32(info->attrs[XPON_ATTR_LINK_ID]);
	if (info->attrs[XPON_ATTR_FLAGS])
		flags |= nla_get_u32(info->attrs[XPON_ATTR_FLAGS]);

	ret = xpon_ctrl_tx(is_omci ? &xpon->omci_chan : &xpon->oam_chan,
			   nla_data(info->attrs[XPON_ATTR_FRAME]),
			   nla_len(info->attrs[XPON_ATTR_FRAME]),
			   port_id, flags);
	xpon_device_put(xpon);
	return ret;
}

static int xpon_nl_omci_bind(struct sk_buff *skb, struct genl_info *info)
{
	return xpon_nl_ctrl_bind(info, true);
}

static int xpon_nl_omci_unbind(struct sk_buff *skb, struct genl_info *info)
{
	return xpon_nl_ctrl_unbind(info, true);
}

static int xpon_nl_omci_tx(struct sk_buff *skb, struct genl_info *info)
{
	return xpon_nl_ctrl_tx(info, true);
}

static int xpon_nl_oam_get(struct sk_buff *skb, struct genl_info *info)
{
	struct xpon_device *xpon = genl_resolve_dev(info->attrs);
	struct xpon_oam_status st = {};
	struct xpon_oam_link_status lst = {};
	struct sk_buff *msg;
	void *hdr;

	if (!xpon)
		return -ENODEV;
	xpon_oam_get_status(xpon, &st);
	xpon_oam_get_link_status(xpon, 1, &lst);

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		xpon_device_put(xpon);
		return -ENOMEM;
	}
	hdr = genlmsg_put_reply(msg, info, &xpon_genl_family, 0,
				XPON_CMD_OAM_GET);
	if (!hdr || put_dev_ident(msg, xpon) ||
	    nla_put_u8(msg, XPON_ATTR_CTRL_OWNER, st.owner) ||
	    nla_put_u8(msg, XPON_ATTR_CHANNEL_UP, st.active) ||
	    nla_put_u8(msg, XPON_ATTR_OAM_STATE, lst.state) ||
	    nla_put(msg, XPON_ATTR_OAM_REMOTE_OUI, 3, lst.remote_oui) ||
	    nla_put_string(msg, XPON_ATTR_OAM_EXT_NAME,
			   lst.ext_name ? lst.ext_name : "none") ||
	    nla_put_u64_64bit(msg, XPON_ATTR_RX_PACKETS, st.rx_packets, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_TX_PACKETS, st.tx_packets, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_RX_DROPPED, st.rx_dropped, XPON_ATTR_PAD) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_TX_ERRORS, st.tx_errors, XPON_ATTR_PAD)) {
		nlmsg_free(msg);
		xpon_device_put(xpon);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	xpon_device_put(xpon);
	return genlmsg_reply(msg, info);
}

static int xpon_nl_oam_bind(struct sk_buff *skb, struct genl_info *info)
{
	return xpon_nl_ctrl_bind(info, false);
}

static int xpon_nl_oam_unbind(struct sk_buff *skb, struct genl_info *info)
{
	return xpon_nl_ctrl_unbind(info, false);
}

static int xpon_nl_oam_tx(struct sk_buff *skb, struct genl_info *info)
{
	return xpon_nl_ctrl_tx(info, false);
}

static const struct genl_ops xpon_genl_ops[] = {
	{ .cmd = XPON_CMD_DEV_GET, .doit = xpon_nl_dev_get, .dumpit = xpon_nl_dev_dump },
	{ .cmd = XPON_CMD_MODE_SET, .doit = xpon_nl_mode_set, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_CONFIG_GET, .doit = xpon_nl_config_get },
	{ .cmd = XPON_CMD_CONFIG_SET, .doit = xpon_nl_config_set, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_TOD_SET, .doit = xpon_nl_tod_set, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_STATE_GET, .doit = xpon_nl_state_get },
	{ .cmd = XPON_CMD_HW_STATUS_GET, .doit = xpon_nl_hw_status_get },
	{ .cmd = XPON_CMD_TELEMETRY_GET, .doit = xpon_nl_telemetry_get },
	{ .cmd = XPON_CMD_CRYPTO_GET, .doit = xpon_nl_crypto_get },
	{ .cmd = XPON_CMD_PLOAM_GET, .doit = xpon_nl_ploam_get },
	{ .cmd = XPON_CMD_TCONT_GET, .dumpit = xpon_nl_tcont_dump },
	{ .cmd = XPON_CMD_TCONT_SET, .doit = xpon_nl_tcont_set, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_GEM_GET, .dumpit = xpon_nl_gem_dump },
	{ .cmd = XPON_CMD_GEM_SET, .doit = xpon_nl_gem_set, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_LINK_GET, .dumpit = xpon_nl_link_dump },
	{ .cmd = XPON_CMD_LINK_SET, .doit = xpon_nl_link_set, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_REPORT_GET, .doit = xpon_nl_report_get },
	{ .cmd = XPON_CMD_REPORT_SET, .doit = xpon_nl_report_set, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_UNI_GET, .dumpit = xpon_nl_uni_dump },
	{ .cmd = XPON_CMD_UNI_SET, .doit = xpon_nl_uni_set, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_ENDPOINT_NEW, .doit = xpon_nl_endpoint_set, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_ENDPOINT_GET, .dumpit = xpon_nl_endpoint_dump },
	{ .cmd = XPON_CMD_ENDPOINT_SET, .doit = xpon_nl_endpoint_set, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_ENDPOINT_DEL, .doit = xpon_nl_endpoint_del, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_RULE_NEW, .doit = xpon_nl_rule_new, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_RULE_GET, .dumpit = xpon_nl_rule_dump },
	{ .cmd = XPON_CMD_RULE_DEL, .doit = xpon_nl_rule_del, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_OMCI_GET, .doit = xpon_nl_omci_get },
	{ .cmd = XPON_CMD_OMCI_MIB_GET, .doit = xpon_nl_omci_mib_get },
	{ .cmd = XPON_CMD_OMCI_MIB_SET, .doit = xpon_nl_omci_mib_set, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_OMCI_MIB_DEL, .doit = xpon_nl_omci_mib_del, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_OMCI_MIB_RESET, .doit = xpon_nl_omci_mib_reset, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_OMCI_BIND, .doit = xpon_nl_omci_bind, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_OMCI_UNBIND, .doit = xpon_nl_omci_unbind, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_OMCI_TX, .doit = xpon_nl_omci_tx, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_OAM_GET, .doit = xpon_nl_oam_get },
	{ .cmd = XPON_CMD_OAM_BIND, .doit = xpon_nl_oam_bind, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_OAM_UNBIND, .doit = xpon_nl_oam_unbind, .flags = GENL_ADMIN_PERM },
	{ .cmd = XPON_CMD_OAM_TX, .doit = xpon_nl_oam_tx, .flags = GENL_ADMIN_PERM },
};

static struct genl_family xpon_genl_family = {
	.name = XPON_GENL_NAME,
	.version = XPON_GENL_VERSION,
	.maxattr = XPON_ATTR_MAX,
	.policy = xpon_genl_policy,
	.module = THIS_MODULE,
	.ops = xpon_genl_ops,
	.n_ops = ARRAY_SIZE(xpon_genl_ops),
	.mcgrps = xpon_mcgrps,
	.n_mcgrps = ARRAY_SIZE(xpon_mcgrps),
};

void xpon_genl_notify_event(struct xpon_device *xpon, u32 events)
{
	struct sk_buff *msg;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return;
	if (fill_state_msg(msg, xpon, 0, 0, 0, XPON_CMD_EVENT, events)) {
		nlmsg_free(msg);
		return;
	}
	genlmsg_multicast_allns(&xpon_genl_family, msg, 0,
				XPON_MCGRP_IDX_EVENTS);
}

void xpon_genl_deliver_ctrl(struct xpon_ctrl_channel *ch, struct sk_buff *skb,
			    u16 port_id, u32 flags, bool to_owner, bool to_mon)
{
	struct xpon_device *xpon = ch->xpon;
	struct sk_buff *msg;
	void *hdr;
	u8 cmd = ch->is_omci ? XPON_CMD_OMCI_RX : XPON_CMD_OAM_RX;

	if (!to_owner && !to_mon)
		return;

	msg = nlmsg_new(skb->len + 128, GFP_ATOMIC);
	if (!msg)
		return;

	hdr = genlmsg_put(msg, 0, 0, &xpon_genl_family, 0, cmd);
	if (!hdr || put_dev_ident(msg, xpon) ||
	    nla_put_u16(msg, XPON_ATTR_PORT_ID, port_id) ||
	    nla_put_u64_64bit(msg, XPON_ATTR_SEQUENCE, XPON_CTRL_CB(skb)->sequence,
			      XPON_ATTR_PAD) ||
	    nla_put_u32(msg, XPON_ATTR_FLAGS, flags) ||
	    nla_put(msg, XPON_ATTR_FRAME, skb->len, skb->data)) {
		nlmsg_free(msg);
		return;
	}
	genlmsg_end(msg, hdr);

	if (to_owner && ch->nl_net && ch->nl_portid) {
		struct sk_buff *copy = to_mon ? skb_clone(msg, GFP_ATOMIC) : msg;

		if (copy)
			genlmsg_unicast(ch->nl_net, copy, ch->nl_portid);
		if (!to_mon)
			return;
	}

	if (to_mon)
		genlmsg_multicast_allns(&xpon_genl_family, msg, 0,
					XPON_MCGRP_IDX_MONITOR);
	else
		nlmsg_free(msg);
}

struct nl_release_arg {
	struct net *net;
	u32 portid;
};

static int nl_release_cb(struct xpon_device *xpon, void *arg)
{
	struct nl_release_arg *r = arg;

	xpon_ctrl_handle_nl_release(&xpon->omci_chan, r->net, r->portid);
	xpon_ctrl_handle_nl_release(&xpon->oam_chan, r->net, r->portid);
	return 0;
}

static int xpon_nl_notifier_call(struct notifier_block *nb,
				 unsigned long event, void *ptr)
{
	struct netlink_notify *n = ptr;
	struct nl_release_arg arg;

	if (event != NETLINK_URELEASE || n->protocol != NETLINK_GENERIC)
		return NOTIFY_DONE;

	arg.net = n->net;
	arg.portid = n->portid;
	xpon_for_each_device(nl_release_cb, &arg);
	return NOTIFY_DONE;
}

static struct notifier_block xpon_nl_notifier = {
	.notifier_call = xpon_nl_notifier_call,
};

int xpon_genl_init(void)
{
	int ret;

	ret = genl_register_family(&xpon_genl_family);
	if (ret)
		return ret;

	ret = netlink_register_notifier(&xpon_nl_notifier);
	if (ret) {
		genl_unregister_family(&xpon_genl_family);
		return ret;
	}
	return 0;
}

void xpon_genl_exit(void)
{
	netlink_unregister_notifier(&xpon_nl_notifier);
	genl_unregister_family(&xpon_genl_family);
}
