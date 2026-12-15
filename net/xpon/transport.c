// SPDX-License-Identifier: GPL-2.0-only
/*
 * Pluggable control transport (OMCI and OAM) with three mutually exclusive
 * ownership modes:
 *   - KERNEL  (default): in-kernel protocol engine processes RX/TX
 *   - NETLINK: userspace daemon via Generic Netlink (auto-cleanup on crash)
 *   - SYSFS:   Sysfs Agent using shell-friendly "<port_id> <hex>\n" + poll()
 */

#include <linux/ctype.h>
#include <linux/etherdevice.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/string.h>

#include <net/xpon/diag.h>

#include "internal.h"

static void xpon_ctrl_kernel_rx_work(struct work_struct *work)
{
	struct xpon_ctrl_channel *ch =
		container_of(work, struct xpon_ctrl_channel, kernel_rx_work);
	struct sk_buff *skb;

	while ((skb = skb_dequeue(&ch->kernel_rx_q)) != NULL) {
		struct xpon_ctrl_skb_cb cb = *XPON_CTRL_CB(skb);

		mutex_lock(&ch->owner_lock);
		if (ch->owner == XPON_CTRL_OWNER_KERNEL && ch->kernel_rx)
			ch->kernel_rx(ch->xpon, skb, cb.port_id, cb.flags);
		else
			dev_kfree_skb_any(skb);
		mutex_unlock(&ch->owner_lock);
	}
}

int xpon_ctrl_init(struct xpon_ctrl_channel *ch, struct xpon_device *xpon,
		   const char *name, bool is_omci,
		   void (*kernel_rx)(struct xpon_device *, struct sk_buff *,
				     u16, u32))
{
	memset(ch, 0, sizeof(*ch));
	ch->xpon = xpon;
	ch->name = name;
	ch->is_omci = is_omci;
	ch->owner = XPON_CTRL_OWNER_KERNEL;
	ch->fallback_to_kernel = true;
	ch->kernel_rx = kernel_rx;
	mutex_init(&ch->owner_lock);
	spin_lock_init(&ch->rx_lock);
	skb_queue_head_init(&ch->sysfs_rx_q);
	skb_queue_head_init(&ch->kernel_rx_q);
	INIT_WORK(&ch->kernel_rx_work, xpon_ctrl_kernel_rx_work);
	return 0;
}

void xpon_ctrl_cleanup(struct xpon_ctrl_channel *ch)
{
	mutex_lock(&ch->owner_lock);
	ch->kernel_rx = NULL;
	ch->nl_net = NULL;
	ch->nl_portid = 0;
	mutex_unlock(&ch->owner_lock);

	cancel_work_sync(&ch->kernel_rx_work);
	skb_queue_purge(&ch->kernel_rx_q);
	skb_queue_purge(&ch->sysfs_rx_q);
}

int xpon_ctrl_set_owner(struct xpon_ctrl_channel *ch, u8 owner,
			struct net *nl_net, u32 nl_portid,
			bool fallback_to_kernel)
{
	if (owner > XPON_CTRL_OWNER_SYSFS)
		return -EINVAL;

	mutex_lock(&ch->owner_lock);
	if (owner == XPON_CTRL_OWNER_NETLINK) {
		if (!nl_net || !nl_portid) {
			mutex_unlock(&ch->owner_lock);
			return -EINVAL;
		}
		if (ch->owner == XPON_CTRL_OWNER_NETLINK &&
		    (ch->nl_portid != nl_portid || ch->nl_net != nl_net)) {
			mutex_unlock(&ch->owner_lock);
			return -EBUSY;
		}
		ch->nl_net = nl_net;
		ch->nl_portid = nl_portid;
		ch->fallback_to_kernel = fallback_to_kernel;
	} else {
		ch->nl_net = NULL;
		ch->nl_portid = 0;
		ch->fallback_to_kernel = true;
	}

	if (ch->owner != owner) {
		skb_queue_purge(&ch->sysfs_rx_q);
		skb_queue_purge(&ch->kernel_rx_q);
		WRITE_ONCE(ch->owner, owner);
	}
	mutex_unlock(&ch->owner_lock);

	if (ch->is_omci && ch->xpon)
		xpon_sync_netdev_state(ch->xpon);

	return 0;
}

void xpon_ctrl_handle_nl_release(struct xpon_ctrl_channel *ch,
				 struct net *net, u32 portid)
{
	bool released = false;

	mutex_lock(&ch->owner_lock);
	if (ch->owner == XPON_CTRL_OWNER_NETLINK &&
	    ch->nl_net == net && ch->nl_portid == portid) {
		ch->nl_net = NULL;
		ch->nl_portid = 0;
		WRITE_ONCE(ch->owner, ch->fallback_to_kernel ?
			   XPON_CTRL_OWNER_KERNEL : XPON_CTRL_OWNER_SYSFS);
		released = true;
	}
	mutex_unlock(&ch->owner_lock);

	if (released)
		xpon_queue_event(ch->xpon, ch->is_omci ? XPON_EVENT_OMCI :
							 XPON_EVENT_OAM);
}

void xpon_ctrl_rx(struct xpon_ctrl_channel *ch, struct sk_buff *skb,
		  u16 port_id, u32 flags)
{
	u8 owner = READ_ONCE(ch->owner);
	u64 seq;

	if (!ch || !skb)
		return;

	if (ch->is_omci) {
		xpon_diag_frame(ch->xpon, false, XPON_DIAG_FRAME_OMCI,
				port_id, NULL, skb->len, skb);
		if (owner != XPON_CTRL_OWNER_KERNEL && skb_headlen(skb) >= 10)
			xpon_diag_omci_rx(ch->xpon, port_id, skb->data,
					  skb_headlen(skb));
	} else {
		xpon_diag_frame(ch->xpon, false, XPON_DIAG_FRAME_EPON_OAM,
				port_id, NULL, skb->len, skb);
	}

	seq = atomic64_inc_return(&ch->sequence);
	atomic64_inc(&ch->rx_packets);
	atomic64_add(skb->len, &ch->rx_bytes);

	XPON_CTRL_CB(skb)->sequence = seq;
	XPON_CTRL_CB(skb)->port_id = port_id;
	XPON_CTRL_CB(skb)->flags = flags;

	/* Always deliver passive copy to monitor multicast group (and owner if NL) */
	xpon_genl_deliver_ctrl(ch, skb, port_id, flags,
			       owner == XPON_CTRL_OWNER_NETLINK, true);

	if (owner == XPON_CTRL_OWNER_NETLINK) {
		dev_kfree_skb_any(skb);
		return;
	}

	if (owner == XPON_CTRL_OWNER_SYSFS) {
		unsigned long irqflags;
		bool queued = false;

		spin_lock_irqsave(&ch->rx_lock, irqflags);
		if (skb_queue_len(&ch->sysfs_rx_q) < XPON_SYSFS_RX_QUEUE_MAX) {
			__skb_queue_tail(&ch->sysfs_rx_q, skb);
			queued = true;
		}
		spin_unlock_irqrestore(&ch->rx_lock, irqflags);

		if (queued) {
			xpon_sysfs_notify_ctrl_rx(ch);
		} else {
			atomic64_inc(&ch->rx_dropped);
			dev_kfree_skb_any(skb);
		}
		return;
	}

	/* Default: OWNER_KERNEL */
	if (skb_queue_len(&ch->kernel_rx_q) >= 256) {
		atomic64_inc(&ch->rx_dropped);
		dev_kfree_skb_any(skb);
		return;
	}
	skb_queue_tail(&ch->kernel_rx_q, skb);
	schedule_work(&ch->kernel_rx_work);
}

int xpon_ctrl_tx(struct xpon_ctrl_channel *ch, const void *data, size_t len,
		 u16 port_id, u32 flags)
{
	struct sk_buff *skb;
	size_t max_len;
	size_t alloc_len;
	int ret;

	if (!ch || !data || !len)
		return -EINVAL;
	max_len = ch->is_omci ? XPON_OMCI_PDU_MAX : XPON_OAM_FRAME_MAX;
	if (len > max_len)
		return -EMSGSIZE;

	if (!ch->is_omci && len < ETH_ZLEN)
		alloc_len = ETH_ZLEN;
	else
		alloc_len = len;

	skb = alloc_skb(alloc_len + NET_IP_ALIGN + 16, GFP_KERNEL);
	if (!skb) {
		atomic64_inc(&ch->tx_errors);
		return -ENOMEM;
	}

	skb_reserve(skb, 16);
	skb_put_data(skb, data, len);
	if (alloc_len > len)
		skb_put_zero(skb, alloc_len - len);

	flags |= ch->is_omci ? XPON_CTRL_F_OMCI : XPON_CTRL_F_OAM;
	ret = xpon_netdev_ctrl_xmit(ch->xpon, skb, port_id, 0, flags);
	if (ret) {
		atomic64_inc(&ch->tx_errors);
		return ret;
	}

	if (ch->is_omci) {
		xpon_diag_frame(ch->xpon, true, XPON_DIAG_FRAME_OMCI,
				port_id, data, len, NULL);
		if (READ_ONCE(ch->owner) != XPON_CTRL_OWNER_KERNEL)
			xpon_diag_omci_tx(ch->xpon, port_id, data, len,
					  false, 0);
	} else {
		xpon_diag_frame(ch->xpon, true, XPON_DIAG_FRAME_EPON_OAM,
				port_id, data, len, NULL);
	}

	atomic64_inc(&ch->tx_packets);
	atomic64_add(len, &ch->tx_bytes);
	return 0;
}

/*
 * Sysfs Agent RX pop: emits one queued frame as "<port_id> <hex>\n"
 * so OpenWrt shell scripts (ash/awk) can consume frames with poll()+cat.
 */
ssize_t xpon_ctrl_sysfs_pop_rx(struct xpon_ctrl_channel *ch, char *buf,
			       size_t buf_len)
{
	struct sk_buff *skb;
	unsigned long irqflags;
	ssize_t len = 0;
	u16 port_id;
	unsigned int i;

	spin_lock_irqsave(&ch->rx_lock, irqflags);
	skb = __skb_dequeue(&ch->sysfs_rx_q);
	spin_unlock_irqrestore(&ch->rx_lock, irqflags);

	if (!skb)
		return 0;

	port_id = XPON_CTRL_CB(skb)->port_id;
	len += scnprintf(buf, buf_len, "%u ", port_id);
	for (i = 0; i < skb->len && (size_t)len + 3 < buf_len; i++)
		len += scnprintf(buf + len, buf_len - len, "%02x", skb->data[i]);
	if ((size_t)len + 1 < buf_len)
		buf[len++] = '\n';

	dev_kfree_skb_any(skb);
	return len;
}

/*
 * Sysfs Agent TX push: accepts "<port_id> <hex_payload>\n" when owner == SYSFS.
 */
ssize_t xpon_ctrl_sysfs_push_tx(struct xpon_ctrl_channel *ch, const char *buf,
				size_t count)
{
	u8 *raw;
	const char *p = buf;
	char *end;
	unsigned long port_id;
	size_t hex_len, bin_len = 0;
	int ret;

	if (READ_ONCE(ch->owner) != XPON_CTRL_OWNER_SYSFS)
		return -EACCES;

	while (isspace(*p))
		p++;
	port_id = simple_strtoul(p, &end, 0);
	if (end == p || port_id > 0xffff)
		return -EINVAL;
	p = end;
	while (isspace(*p))
		p++;

	/* Strip trailing whitespace */
	hex_len = strlen(p);
	while (hex_len && isspace(p[hex_len - 1]))
		hex_len--;

	if (!hex_len || (hex_len & 1))
		return -EINVAL;

	bin_len = hex_len / 2;
	raw = kmalloc(bin_len, GFP_KERNEL);
	if (!raw)
		return -ENOMEM;

	if (hex2bin(raw, p, bin_len)) {
		kfree(raw);
		return -EINVAL;
	}

	ret = xpon_ctrl_tx(ch, raw, bin_len, (u16)port_id, 0);
	kfree(raw);
	return ret ? ret : count;
}
