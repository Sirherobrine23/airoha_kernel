// SPDX-License-Identifier: GPL-2.0-only
/*
 * Passive loadable diagnostics module for net/xpon (xpon-diag.ko).
 *
 * Captures PLOAM RX/TX (GPON & XGS-PON), O-state transitions, OMCI RX/TX
 * (decoded action, class, entity, result, attribute masks, RTT stats, and
 * optional full hex PDU including Extended OMCI), T-CONT/GEM provisioning,
 * EPON OAM frames, and optical link events into an in-memory debugfs ring
 * buffer (/sys/kernel/debug/xpon-diag/trace), with optional dmesg mirroring
 * and a runtime-toggleable single packet capture interface (xponmon0).
 *
 * Changes nothing in protocol or datapath behavior.
 */

#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched/clock.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <net/xpon/diag.h>

#include "internal.h"

#define XPON_DIAG_BUF_KB_MIN	64U
#define XPON_DIAG_BUF_KB_MAX	4096U
#define XPON_DIAG_SNAP_SIZE	(32 * 1024)
#define XPON_DIAG_RTT_SLOTS	64
#define XPON_DIAG_ERR_SLOTS	32

/* Synthetic MAC addresses for OLT and ONU on xponmon0 */
static const u8 xpon_mon_mac_olt[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
static const u8 xpon_mon_mac_onu[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x02 };

/* Packed, magic-tagged version 2 header following ETH_P_802_EX1 (0x88B5). */
struct xpon_diag_monitor_header {
	u8 magic[2];		/* 'X', 'P' */
	u8 version;		/* XPON_DIAG_MON_VERSION (2) */
	u8 type;		/* enum xpon_diag_frame_type */
	u8 flags;		/* XPON_DIAG_MON_F_* */
	u8 reserved;
	__be16 port;
	__be32 device_id;
} __packed;

static bool monitor;
static DEFINE_MUTEX(diag_mon_lock);
static struct net_device __rcu *monitor_dev;

static unsigned int buf_kb = 256;
module_param(buf_kb, uint, 0444);
MODULE_PARM_DESC(buf_kb, "Ring buffer size in KiB (64..4096, default 256)");

static unsigned int ploam_log;
module_param(ploam_log, uint, 0644);
MODULE_PARM_DESC(ploam_log, "Max PLOAM messages to capture (0=unlimited, default 0)");

static unsigned int omci_log;
module_param(omci_log, uint, 0644);
MODULE_PARM_DESC(omci_log, "Max OMCI PDUs to capture (0=unlimited, default 0)");

static bool omci_dump = true;
module_param(omci_dump, bool, 0644);
MODULE_PARM_DESC(omci_dump, "Include full hex PDU dump for OMCI RX/TX (default on)");

static unsigned int omci_dump_max = XPON_OMCI_PDU_MAX;
module_param(omci_dump_max, uint, 0644);
MODULE_PARM_DESC(omci_dump_max, "Max OMCI PDU bytes to hex-dump (default 1980)");

static bool dmesg_log;
module_param(dmesg_log, bool, 0644);
MODULE_PARM_DESC(dmesg_log, "Mirror trace lines to kernel dmesg (default off to avoid UART lag)");

static bool mask = true;
module_param(mask, bool, 0644);
MODULE_PARM_DESC(mask, "Mask serial numbers and passwords in PLOAM traces (default on)");

struct diag_rtt_slot {
	u16 tid;
	u64 rx_ns;
	bool valid;
};

struct diag_err_slot {
	u16 class_id;
	u8 rc;
	bool faked;
	u32 count;
};

static DEFINE_SPINLOCK(diag_buf_lock);
static char *diag_buf;
static size_t diag_buf_size;
static size_t diag_head;
static size_t diag_used;

static struct diag_rtt_slot rtt_slots[XPON_DIAG_RTT_SLOTS];
static u64 omci_rtt_count;
static u64 omci_rtt_sum_us;
static u64 omci_rtt_max_us;
static struct diag_err_slot err_slots[XPON_DIAG_ERR_SLOTS];

static atomic_t cnt_ploam_rx, cnt_ploam_tx, cnt_omci_rx, cnt_omci_tx;
static atomic_t cnt_omci_err, cnt_omci_fake, cnt_tcont, cnt_gem;
static atomic_t cnt_oam_rx, cnt_oam_tx, cnt_link;
static struct dentry *diag_dir;

static netdev_tx_t diag_monitor_xmit(struct sk_buff *skb, struct net_device *dev)
{
	dev_core_stats_tx_dropped_inc(dev);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops diag_monitor_ops = {
	.ndo_start_xmit = diag_monitor_xmit,
};

static void diag_monitor_setup(struct net_device *dev)
{
	ether_setup(dev);
	dev->netdev_ops = &diag_monitor_ops;
	dev->flags |= IFF_NOARP;
	dev->priv_flags |= IFF_NO_QUEUE;
	dev->netns_immutable = true;
	dev->needs_free_netdev = true;
	eth_hw_addr_set(dev, xpon_mon_mac_onu);
}

static int diag_monitor_set_enabled(bool enable)
{
	struct net_device *dev;
	int ret = 0;

	mutex_lock(&diag_mon_lock);
	dev = rcu_dereference_protected(monitor_dev,
					lockdep_is_held(&diag_mon_lock));
	if (enable && !dev) {
		dev = alloc_netdev(0, "xponmon%d", NET_NAME_UNKNOWN,
				   diag_monitor_setup);
		if (!dev) {
			ret = -ENOMEM;
			goto out;
		}
		ret = register_netdev(dev);
		if (ret) {
			free_netdev(dev);
			goto out;
		}
		rcu_assign_pointer(monitor_dev, dev);
		monitor = true;
	} else if (!enable && dev) {
		RCU_INIT_POINTER(monitor_dev, NULL);
		monitor = false;
		synchronize_rcu();
		unregister_netdev(dev);
	}
out:
	mutex_unlock(&diag_mon_lock);
	return ret;
}

static int diag_monitor_param_set(const char *val,
				  const struct kernel_param *kp)
{
	bool enable;
	int ret;

	ret = kstrtobool(val, &enable);
	if (ret)
		return ret;
	if (!diag_buf) {
		/* Before module_init runs, just record desired boot state */
		monitor = enable;
		return 0;
	}
	return diag_monitor_set_enabled(enable);
}

static const struct kernel_param_ops diag_monitor_param_ops = {
	.set = diag_monitor_param_set,
	.get = param_get_bool,
};
module_param_cb(monitor, &diag_monitor_param_ops, &monitor, 0644);
MODULE_PARM_DESC(monitor, "Enable single packet capture interface xponmon0 (runtime toggleable)");

static void diag_monitor_frame(struct xpon_device *xpon, bool tx,
			       enum xpon_diag_frame_type type, u16 port,
			       const void *data, size_t len,
			       const struct sk_buff *orig)
{
	struct net_device *dev;
	struct xpon_diag_monitor_header *hdr;
	struct sk_buff *skb;
	struct ethhdr *eth;
	void *payload;
	u8 mflags = tx ? XPON_DIAG_MON_F_TX : 0;

	if (type == XPON_DIAG_FRAME_EPON_OAM) {
		if (tx)
			atomic_inc(&cnt_oam_tx);
		else
			atomic_inc(&cnt_oam_rx);
	}

	rcu_read_lock();
	dev = rcu_dereference(monitor_dev);
	if (!dev || !netif_running(dev)) {
		rcu_read_unlock();
		return;
	}

	skb = alloc_skb(NET_IP_ALIGN + ETH_HLEN + sizeof(*hdr) + len,
			GFP_ATOMIC);
	if (!skb)
		goto drop;

	skb_reserve(skb, NET_IP_ALIGN);
	eth = skb_put(skb, ETH_HLEN);
	if (tx) {
		ether_addr_copy(eth->h_source, xpon_mon_mac_onu);
		ether_addr_copy(eth->h_dest, xpon_mon_mac_olt);
	} else {
		ether_addr_copy(eth->h_source, xpon_mon_mac_olt);
		ether_addr_copy(eth->h_dest, xpon_mon_mac_onu);
	}
	eth->h_proto = htons(ETH_P_802_EX1);

	hdr = skb_put(skb, sizeof(*hdr));
	payload = skb_put(skb, len);
	if (orig) {
		if (skb_copy_bits(orig, 0, payload, len)) {
			kfree_skb(skb);
			goto drop;
		}
	} else {
		memcpy(payload, data, len);
	}

	if (type == XPON_DIAG_FRAME_OMCI && len >= 4 &&
	    ((const u8 *)payload)[3] == 0x0b)
		mflags |= XPON_DIAG_MON_F_EXTENDED;

	hdr->magic[0] = XPON_DIAG_MON_MAGIC0;
	hdr->magic[1] = XPON_DIAG_MON_MAGIC1;
	hdr->version = XPON_DIAG_MON_VERSION;
	hdr->type = type;
	hdr->flags = mflags;
	hdr->reserved = 0;
	hdr->port = htons(port);
	hdr->device_id = htonl(xpon ? xpon->id : 0);

	skb->protocol = eth_type_trans(skb, dev);
	__net_timestamp(skb);
	netif_rx(skb);
	rcu_read_unlock();
	return;

drop:
	dev_core_stats_rx_dropped_inc(dev);
	rcu_read_unlock();
}

static const char *gpon_ploam_down_name(u8 id)
{
	static const char * const names[] = {
		[1] = "Upstream_Overhead", [2] = "Serial_Number_Mask",
		[3] = "Assign_ONU-ID", [4] = "Ranging_Time",
		[5] = "Deactivate_ONU-ID", [6] = "Disable_SN",
		[8] = "Encrypted_Port-ID", [9] = "Request_Password",
		[10] = "Assign_Alloc-ID", [11] = "No_Message",
		[12] = "POPUP", [13] = "Request_Key",
		[14] = "Configure_Port-ID", [15] = "PEE",
		[16] = "Change_Power_Level", [17] = "PST",
		[18] = "BER_Interval", [19] = "Key_Switching_Time",
		[20] = "Extended_Burst_Length", [21] = "PON-ID",
		[22] = "Swift_POPUP", [23] = "Ranging_Adjustment",
		[24] = "Sleep_Allow",
	};

	return id < ARRAY_SIZE(names) && names[id] ? names[id] : "Unknown";
}

static const char *gpon_ploam_up_name(u8 id)
{
	static const char * const names[] = {
		[1] = "Serial_Number_ONU", [2] = "Password",
		[3] = "Dying_Gasp", [4] = "No_Message",
		[5] = "Encryption_Key", [6] = "PEE",
		[7] = "PST", [8] = "REI",
		[9] = "Acknowledge", [10] = "Sleep_Request",
	};

	return id < ARRAY_SIZE(names) && names[id] ? names[id] : "Unknown";
}

static const char *xgs_ploam_down_name(u8 id)
{
	static const char * const names[] = {
		[0x01] = "Burst_Profile",
		[0x03] = "Assign_ONU-ID",
		[0x04] = "Ranging_Time",
		[0x05] = "Deactivate_ONU-ID",
		[0x06] = "Disable_SN",
		[0x09] = "Request_Registration",
		[0x0a] = "Assign_Alloc-ID",
		[0x0d] = "Key_Control",
		[0x12] = "Sleep_Allow",
		[0x13] = "Calibration_Request",
		[0x14] = "Adjust_Tx_Wavelength",
		[0x15] = "Tuning_Control",
		[0x17] = "Sys_Profile",
		[0x18] = "Channel_Profile",
		[0x19] = "Protection_Control",
		[0x1a] = "Change_Power_Level",
		[0x1b] = "Power_Consumption_Inquire",
		[0x1c] = "Rate_Control",
		[0x1d] = "Reboot_ONU",
	};

	return id < ARRAY_SIZE(names) && names[id] ? names[id] : "Unknown";
}

static const char *xgs_ploam_up_name(u8 id)
{
	static const char * const names[] = {
		[0x01] = "Serial_Number_ONU",
		[0x02] = "Registration",
		[0x05] = "Key_Report",
		[0x09] = "Acknowledge",
		[0x10] = "Sleep_Request",
		[0x1a] = "Tuning_Response",
		[0x1b] = "Power_Consumption_Report",
	};

	return id < ARRAY_SIZE(names) && names[id] ? names[id] : "Unknown";
}

static const char *omci_action_name(u8 action)
{
	static const char * const names[] = {
		[4] = "Create", [6] = "Delete", [8] = "Set", [9] = "Get",
		[11] = "GetAllAlarms", [12] = "GetAllAlarmsNext",
		[13] = "MIBUpload", [14] = "MIBUploadNext",
		[15] = "MIBReset", [16] = "Alarm", [17] = "AVC",
		[18] = "Test", [19] = "StartSWDl", [20] = "DlSection",
		[21] = "EndSWDl", [22] = "ActivateSW", [23] = "CommitSW",
		[24] = "SyncTime", [25] = "Reboot", [26] = "GetNext",
		[27] = "TestResult", [28] = "GetCurrentData",
		[29] = "SetTable",
	};

	return action < ARRAY_SIZE(names) && names[action] ?
	       names[action] : "Unknown";
}

static const char *omci_rc_name(u8 rc)
{
	static const char * const names[] = {
		[0] = "OK", [1] = "ProcErr", [2] = "NotSupp",
		[3] = "ParamErr", [4] = "UnknownME", [5] = "UnknownInst",
		[6] = "Busy", [7] = "InstExists", [9] = "AttrFailed",
	};

	return rc < ARRAY_SIZE(names) && names[rc] ? names[rc] : "Err";
}

static const char *omci_class_name(u16 cls)
{
	switch (cls) {
	case 2: return "ONU-Data";
	case 5: return "Cardholder";
	case 6: return "CircuitPack";
	case 7: return "SoftwareImage";
	case 11: return "PPTP-Eth-UNI";
	case 45: return "MAC-Bridge-Svc";
	case 47: return "MAC-Bridge-Port";
	case 78: return "VLAN-Tag-Op";
	case 84: return "VLAN-Tag-Filter";
	case 130: return "802.1p-Mapper";
	case 131: return "OLT-G";
	case 133: return "ONU-Power-Shedding";
	case 134: return "IP-Host-Config";
	case 171: return "Ext-VLAN-Tag-Op";
	case 255: return "Genexis-Eth-PM4";
	case 256: return "ONU-G";
	case 257: return "ONU2-G";
	case 262: return "T-CONT";
	case 263: return "ANI-G";
	case 264: return "UNI-G";
	case 266: return "GEM-IWTP";
	case 268: return "GEM-Port-NCTP";
	case 277: return "Priority-Queue";
	case 278: return "Traffic-Scheduler";
	case 281: return "Mcast-GEM-IWTP";
	case 287: return "OMCI";
	case 309: return "Mcast-Ops-Profile";
	case 310: return "Mcast-Sub-Config";
	case 329: return "VEIP";
	case 340: return "BBF-TR069";
	case 350: return "Huawei-350";
	case 370: return "Huawei-370";
	case 373: return "Huawei-373";
	case 456: return "ONU-Mfg-Data";
	case 65305: return "Vendor-65305";
	case 65530: return "CTC-LOID-Auth";
	default: return "";
	}
}

/* ITU-T G.988 actions that carry an attribute mask at offset 8 (baseline) / 10 (extended). */
static bool omci_action_has_mask(u8 action, bool is_tx, u8 rc)
{
	if (!is_tx) {
		switch (action) {
		case 8:		/* Set */
		case 9:		/* Get */
		case 26:	/* GetNext */
		case 28:	/* GetCurrentData */
		case 29:	/* SetTable */
			return true;
		default:
			return false;
		}
	}

	switch (action) {
	case 9:		/* Get response */
	case 17:	/* AVC */
	case 26:	/* GetNext response */
	case 28:	/* GetCurrentData response */
		return true;
	case 8:		/* Set response carries failed/unsupported masks when rc==9 */
		return rc == 9;
	default:
		return false;
	}
}

static void diag_ring_puts_locked(const char *s, size_t n)
{
	size_t i;

	if (!diag_buf || !diag_buf_size)
		return;
	for (i = 0; i < n; i++) {
		diag_buf[diag_head] = s[i];
		diag_head++;
		if (diag_head >= diag_buf_size)
			diag_head = 0;
		if (diag_used < diag_buf_size)
			diag_used++;
	}
}

static void diag_ring_put_hex_locked(const u8 *data, size_t len)
{
	static const char hex[] = "0123456789abcdef";
	size_t i;
	char pair[2];

	for (i = 0; i < len; i++) {
		pair[0] = hex[(data[i] >> 4) & 0x0f];
		pair[1] = hex[data[i] & 0x0f];
		diag_ring_puts_locked(pair, 2);
	}
}

static void diag_append_with_hex(const u8 *hex_data, size_t hex_len,
				 const char *fmt, ...)
{
	char line[320];
	unsigned long flags;
	u64 ts = local_clock();
	unsigned long rem_ns = do_div(ts, NSEC_PER_SEC);
	va_list ap;
	int n, prefix;

	prefix = scnprintf(line, sizeof(line), "[%5llu.%06lu] ",
			   ts, rem_ns / 1000);
	va_start(ap, fmt);
	n = vscnprintf(line + prefix, sizeof(line) - prefix, fmt, ap);
	va_end(ap);
	n += prefix;

	if (dmesg_log) {
		if (hex_data && hex_len)
			pr_info("xpon-diag: %.*s%*phN\n", n - prefix,
				line + prefix,
				(int)min_t(size_t, hex_len, 64), hex_data);
		else
			pr_info("xpon-diag: %.*s\n", n - prefix, line + prefix);
	}

	spin_lock_irqsave(&diag_buf_lock, flags);
	diag_ring_puts_locked(line, n);
	if (hex_data && hex_len)
		diag_ring_put_hex_locked(hex_data, hex_len);
	if (!n || line[n - 1] != '\n')
		diag_ring_puts_locked("\n", 1);
	spin_unlock_irqrestore(&diag_buf_lock, flags);
}

static void diag_append(const char *fmt, ...)
{
	char line[320];
	unsigned long flags;
	u64 ts = local_clock();
	unsigned long rem_ns = do_div(ts, NSEC_PER_SEC);
	va_list ap;
	int n, prefix;

	prefix = scnprintf(line, sizeof(line), "[%5llu.%06lu] ",
			   ts, rem_ns / 1000);
	va_start(ap, fmt);
	n = vscnprintf(line + prefix, sizeof(line) - prefix, fmt, ap);
	va_end(ap);
	n += prefix;
	if (n < (int)sizeof(line) - 1 && line[n - 1] != '\n')
		line[n++] = '\n';

	if (dmesg_log)
		pr_info("xpon-diag: %.*s", n - prefix, line + prefix);

	spin_lock_irqsave(&diag_buf_lock, flags);
	diag_ring_puts_locked(line, n);
	spin_unlock_irqrestore(&diag_buf_lock, flags);
}

static void diag_record_omci_err(u16 cls, u8 rc, bool faked)
{
	unsigned long flags;
	int i, empty = -1;

	spin_lock_irqsave(&diag_buf_lock, flags);
	for (i = 0; i < XPON_DIAG_ERR_SLOTS; i++) {
		if (err_slots[i].count &&
		    err_slots[i].class_id == cls &&
		    err_slots[i].rc == rc &&
		    err_slots[i].faked == faked) {
			err_slots[i].count++;
			goto out;
		}
		if (!err_slots[i].count && empty < 0)
			empty = i;
	}
	if (empty >= 0) {
		err_slots[empty].class_id = cls;
		err_slots[empty].rc = rc;
		err_slots[empty].faked = faked;
		err_slots[empty].count = 1;
	}
out:
	spin_unlock_irqrestore(&diag_buf_lock, flags);
}

static void diag_ploam_rx(struct xpon_device *xpon, bool is_xgs, u8 state,
			  u16 onu_id, u8 msg_id, u8 seq_no,
			  const u8 *content, size_t len)
{
	u32 n, id = xpon ? xpon->id : 0;
	const char *mname;

	if (!is_xgs && msg_id == 11) /* No_Message */
		return;
	n = atomic_inc_return(&cnt_ploam_rx);
	if (ploam_log && n > ploam_log) {
		if (n == ploam_log + 1)
			diag_append("xpon%u [budget reached: ploam_log=%u]\n",
				    id, ploam_log);
		return;
	}

	mname = is_xgs ? xgs_ploam_down_name(msg_id) :
			 gpon_ploam_down_name(msg_id);

	/* Both GPON and XGS-PON carry serial numbers in Assign_ONU-ID (0x03) and Disable_SN (0x06) */
	if (mask && (msg_id == 0x03 || msg_id == 0x06)) {
		diag_append("xpon%u PLOAM_RX %sO%u onu=%u %s(0x%02x) seq=%u data=[masked]\n",
			    id, is_xgs ? "XGS " : "", state, onu_id,
			    mname, msg_id, seq_no);
		return;
	}
	diag_append("xpon%u PLOAM_RX %sO%u onu=%u %s(0x%02x) seq=%u data=%*phN\n",
		    id, is_xgs ? "XGS " : "", state, onu_id,
		    mname, msg_id, seq_no, (int)min_t(size_t, len, 16),
		    content);
}

static void diag_ploam_tx(struct xpon_device *xpon, bool is_xgs, u16 onu_id,
			  u8 msg_id, u8 seq_no, const u8 *content, size_t len,
			  int copies)
{
	u32 n = atomic_inc_return(&cnt_ploam_tx);
	u32 id = xpon ? xpon->id : 0;
	const char *mname;

	if (ploam_log && n > ploam_log) {
		if (n == ploam_log + 1)
			diag_append("xpon%u [budget reached: ploam_log=%u]\n",
				    id, ploam_log);
		return;
	}

	mname = is_xgs ? xgs_ploam_up_name(msg_id) :
			 gpon_ploam_up_name(msg_id);

	/*
	 * GPON: 0x01=Serial_Number_ONU, 0x02=Password, 0x05=Encryption_Key.
	 * XGS-PON: 0x01=Serial_Number_ONU, 0x02=Registration, 0x05=Key_Report.
	 */
	if (mask && (msg_id == 0x01 || msg_id == 0x02 || msg_id == 0x05)) {
		diag_append("xpon%u PLOAM_TX %sonu=%u %s(0x%02x) x%d seq=%u data=[masked]\n",
			    id, is_xgs ? "XGS " : "", onu_id, mname, msg_id,
			    copies, seq_no);
		return;
	}
	diag_append("xpon%u PLOAM_TX %sonu=%u %s(0x%02x) x%d seq=%u data=%*phN\n",
		    id, is_xgs ? "XGS " : "", onu_id, mname, msg_id, copies,
		    seq_no, (int)min_t(size_t, len, 16), content);
}

static void diag_ploam_state(struct xpon_device *xpon, bool is_xgs,
			     u8 old_state, u8 new_state, u16 onu_id, u32 eqd)
{
	diag_append("xpon%u STATE %sO%u -> O%u onu=%u eqd=%u\n",
		    xpon ? xpon->id : 0, is_xgs ? "XGS " : "",
		    old_state, new_state, onu_id, eqd);
}

static void diag_omci_rx(struct xpon_device *xpon, u16 gem_port,
			 const u8 *pdu, size_t len)
{
	u32 n = atomic_inc_return(&cnt_omci_rx);
	u32 id = xpon ? xpon->id : 0;
	u16 tid, cls, ent, attr_mask = 0;
	u8 mt, action, dev_id;
	bool has_mask;
	const char *cname;
	unsigned long flags;
	u64 now_ns = local_clock();
	char mask_str[20] = "";

	if (len < 10)
		return;

	tid = get_unaligned_be16(&pdu[0]);
	mt = pdu[2];
	action = mt & 0x1f;
	dev_id = pdu[3];
	cls = get_unaligned_be16(&pdu[4]);
	ent = get_unaligned_be16(&pdu[6]);

	/* Record RX timestamp for RTT tracking */
	spin_lock_irqsave(&diag_buf_lock, flags);
	rtt_slots[tid % XPON_DIAG_RTT_SLOTS].tid = tid;
	rtt_slots[tid % XPON_DIAG_RTT_SLOTS].rx_ns = now_ns;
	rtt_slots[tid % XPON_DIAG_RTT_SLOTS].valid = true;
	spin_unlock_irqrestore(&diag_buf_lock, flags);

	if (omci_log && n > omci_log) {
		if (n == omci_log + 1)
			diag_append("xpon%u [budget reached: omci_log=%u]\n",
				    id, omci_log);
		return;
	}

	has_mask = omci_action_has_mask(action, false, 0);
	if (has_mask) {
		if (dev_id == 0x0a && len >= 10)
			attr_mask = get_unaligned_be16(&pdu[8]);
		else if (dev_id == 0x0b && len >= 12)
			attr_mask = get_unaligned_be16(&pdu[10]);
		scnprintf(mask_str, sizeof(mask_str), " mask=0x%04x",
			  attr_mask);
	}
	cname = omci_class_name(cls);

	if (omci_dump) {
		size_t dlen = min_t(size_t, len,
				    clamp_t(size_t, omci_dump_max, 48,
					    XPON_OMCI_PDU_MAX));

		diag_append_with_hex(pdu, dlen,
				     "xpon%u OMCI_RX gem=%u tid=0x%04x %s(0x%02x) cls=%u%s%s%s inst=0x%04x%s pdu=",
				     id, gem_port, tid,
				     omci_action_name(action), mt, cls,
				     cname[0] ? "(" : "", cname,
				     cname[0] ? ")" : "", ent, mask_str);
	} else {
		diag_append("xpon%u OMCI_RX gem=%u tid=0x%04x %s(0x%02x) cls=%u%s%s%s inst=0x%04x%s\n",
			    id, gem_port, tid, omci_action_name(action), mt,
			    cls, cname[0] ? "(" : "", cname,
			    cname[0] ? ")" : "", ent, mask_str);
	}
}

static void diag_omci_tx(struct xpon_device *xpon, u16 gem_port,
			 const u8 *pdu, size_t len, bool faked, u8 orig_rc)
{
	u32 n = atomic_inc_return(&cnt_omci_tx);
	u32 id = xpon ? xpon->id : 0;
	u16 tid, cls, ent, rsp_mask = 0;
	u8 mt, action, dev_id, rc = 0;
	bool has_rc, has_mask;
	const char *cname;
	unsigned long flags;
	u64 now_ns = local_clock();
	char fake_str[36] = "";
	char mask_str[20] = "";

	if (len < 10)
		return;
	tid = get_unaligned_be16(&pdu[0]);
	mt = pdu[2];
	action = mt & 0x1f;
	has_rc = (action != 12 && action != 14 && action != 16 &&
		  action != 17 && action != 27);
	dev_id = pdu[3];
	cls = get_unaligned_be16(&pdu[4]);
	ent = get_unaligned_be16(&pdu[6]);
	if (dev_id == 0x0a && len >= 11) {
		if (has_rc)
			rc = pdu[8];
		rsp_mask = get_unaligned_be16(&pdu[has_rc ? 9 : 8]);
	} else if (dev_id == 0x0b && len >= 13) {
		if (has_rc)
			rc = pdu[10];
		rsp_mask = get_unaligned_be16(&pdu[has_rc ? 11 : 10]);
	}

	/* Compute OMCI RTT if matching RX TID was tracked */
	spin_lock_irqsave(&diag_buf_lock, flags);
	if (rtt_slots[tid % XPON_DIAG_RTT_SLOTS].valid &&
	    rtt_slots[tid % XPON_DIAG_RTT_SLOTS].tid == tid &&
	    now_ns >= rtt_slots[tid % XPON_DIAG_RTT_SLOTS].rx_ns) {
		u64 delta_us = div_u64(now_ns - rtt_slots[tid % XPON_DIAG_RTT_SLOTS].rx_ns, 1000);

		rtt_slots[tid % XPON_DIAG_RTT_SLOTS].valid = false;
		omci_rtt_count++;
		omci_rtt_sum_us += delta_us;
		if (delta_us > omci_rtt_max_us)
			omci_rtt_max_us = delta_us;
	}
	spin_unlock_irqrestore(&diag_buf_lock, flags);

	if (rc) {
		atomic_inc(&cnt_omci_err);
		diag_record_omci_err(cls, rc, false);
	}
	if (faked) {
		atomic_inc(&cnt_omci_fake);
		diag_record_omci_err(cls, orig_rc, true);
		scnprintf(fake_str, sizeof(fake_str), "[FAKED orig=%u(%s)]",
			  orig_rc, omci_rc_name(orig_rc));
	}
	if (omci_log && n > omci_log) {
		if (n == omci_log + 1)
			diag_append("xpon%u [budget reached: omci_log=%u]\n",
				    id, omci_log);
		return;
	}

	has_mask = omci_action_has_mask(action, true, rc);
	if (has_mask)
		scnprintf(mask_str, sizeof(mask_str), " mask=0x%04x", rsp_mask);

	cname = omci_class_name(cls);
	if (omci_dump) {
		size_t dlen = min_t(size_t, len,
				    clamp_t(size_t, omci_dump_max, 48,
					    XPON_OMCI_PDU_MAX));

		diag_append_with_hex(pdu, dlen,
				     "xpon%u OMCI_TX gem=%u tid=0x%04x %s cls=%u%s%s%s inst=0x%04x rc=%u(%s)%s%s pdu=",
				     id, gem_port, tid,
				     omci_action_name(action), cls,
				     cname[0] ? "(" : "", cname,
				     cname[0] ? ")" : "", ent, rc,
				     omci_rc_name(rc), fake_str, mask_str);
	} else {
		diag_append("xpon%u OMCI_TX gem=%u tid=0x%04x %s cls=%u%s%s%s inst=0x%04x rc=%u(%s)%s%s\n",
			    id, gem_port, tid, omci_action_name(action),
			    cls, cname[0] ? "(" : "", cname,
			    cname[0] ? ")" : "", ent, rc, omci_rc_name(rc),
			    fake_str, mask_str);
	}
}

static void diag_tcont(struct xpon_device *xpon, u16 alloc_id, u16 me_id,
		       bool active)
{
	atomic_inc(&cnt_tcont);
	diag_append("xpon%u TCONT alloc=%u me=0x%04x %s\n",
		    xpon ? xpon->id : 0, alloc_id, me_id,
		    active ? "ADD" : "DEL");
}

static void diag_gem(struct xpon_device *xpon, u16 gem_port, u16 alloc_id,
		     u8 dir, bool encrypted, bool active)
{
	atomic_inc(&cnt_gem);
	diag_append("xpon%u GEM port=%u alloc=%u dir=%u enc=%u %s\n",
		    xpon ? xpon->id : 0, gem_port, alloc_id, dir, encrypted,
		    active ? "ADD" : "DEL");
}

static void diag_link(struct xpon_device *xpon, bool los, bool carrier,
		      u32 rx_power_nw, u32 tx_power_nw)
{
	atomic_inc(&cnt_link);
	/* The caller passes no levels when it cannot read them there. */
	if (!rx_power_nw && !tx_power_nw) {
		diag_append("xpon%u LINK los=%u carrier=%u\n",
			    xpon ? xpon->id : 0, los, carrier);
		return;
	}
	diag_append("xpon%u LINK los=%u carrier=%u rx_nw=%u tx_nw=%u\n",
		    xpon ? xpon->id : 0, los, carrier,
		    rx_power_nw, tx_power_nw);
}

static const struct xpon_diag_ops xpon_diag_callbacks = {
	.frame = diag_monitor_frame,
	.ploam_rx = diag_ploam_rx,
	.ploam_tx = diag_ploam_tx,
	.ploam_state = diag_ploam_state,
	.omci_rx = diag_omci_rx,
	.omci_tx = diag_omci_tx,
	.tcont = diag_tcont,
	.gem = diag_gem,
	.link = diag_link,
};

struct diag_open_snap {
	char *data;
	size_t len;
};

static int diag_trace_open(struct inode *inode, struct file *f)
{
	struct diag_open_snap *snap;
	unsigned long flags;
	size_t used, start, first;

	if ((f->f_flags & O_ACCMODE) == O_WRONLY)
		return 0;

	snap = kzalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;

	snap->data = kvmalloc(diag_buf_size, GFP_KERNEL);
	if (!snap->data) {
		kfree(snap);
		return -ENOMEM;
	}

	spin_lock_irqsave(&diag_buf_lock, flags);
	used = diag_used;
	if (used && diag_buf) {
		start = (diag_head + diag_buf_size - used) % diag_buf_size;
		first = min(used, diag_buf_size - start);
		memcpy(snap->data, diag_buf + start, first);
		if (used > first)
			memcpy(snap->data + first, diag_buf, used - first);
	}
	spin_unlock_irqrestore(&diag_buf_lock, flags);

	snap->len = used;
	f->private_data = snap;
	return 0;
}

static int diag_trace_release(struct inode *inode, struct file *f)
{
	struct diag_open_snap *snap = f->private_data;

	if (snap) {
		kvfree(snap->data);
		kfree(snap);
		f->private_data = NULL;
	}
	return 0;
}

static ssize_t diag_trace_read(struct file *f, char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct diag_open_snap *snap = f->private_data;

	if (!snap)
		return 0;
	return simple_read_from_buffer(ubuf, count, ppos,
				       snap->data, snap->len);
}

static ssize_t diag_trace_write(struct file *f, const char __user *ubuf,
				size_t count, loff_t *ppos)
{
	unsigned long flags;

	spin_lock_irqsave(&diag_buf_lock, flags);
	diag_head = 0;
	diag_used = 0;
	memset(rtt_slots, 0, sizeof(rtt_slots));
	omci_rtt_count = 0;
	omci_rtt_sum_us = 0;
	omci_rtt_max_us = 0;
	memset(err_slots, 0, sizeof(err_slots));
	spin_unlock_irqrestore(&diag_buf_lock, flags);

	atomic_set(&cnt_ploam_rx, 0);
	atomic_set(&cnt_ploam_tx, 0);
	atomic_set(&cnt_omci_rx, 0);
	atomic_set(&cnt_omci_tx, 0);
	atomic_set(&cnt_omci_err, 0);
	atomic_set(&cnt_omci_fake, 0);
	atomic_set(&cnt_tcont, 0);
	atomic_set(&cnt_gem, 0);
	atomic_set(&cnt_oam_rx, 0);
	atomic_set(&cnt_oam_tx, 0);
	atomic_set(&cnt_link, 0);
	return count;
}

static const struct file_operations diag_trace_fops = {
	.owner = THIS_MODULE,
	.open = diag_trace_open,
	.read = diag_trace_read,
	.write = diag_trace_write,
	.release = diag_trace_release,
	.llseek = default_llseek,
};

static int diag_snapshot_open(struct inode *inode, struct file *f)
{
	struct diag_open_snap *snap;

	snap = kzalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;

	snap->data = kvzalloc(XPON_DIAG_SNAP_SIZE, GFP_KERNEL);
	if (!snap->data) {
		kfree(snap);
		return -ENOMEM;
	}

	snap->len = xpon_diag_dump_devices(snap->data, XPON_DIAG_SNAP_SIZE,
					   mask);
	f->private_data = snap;
	return 0;
}

static const struct file_operations diag_snapshot_fops = {
	.owner = THIS_MODULE,
	.open = diag_snapshot_open,
	.read = diag_trace_read,
	.release = diag_trace_release,
	.llseek = default_llseek,
};

static ssize_t diag_stats_read(struct file *f, char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct diag_err_slot errs[XPON_DIAG_ERR_SLOTS];
	unsigned long flags;
	u64 rtt_cnt, rtt_sum, rtt_max, rtt_avg = 0;
	char *buf;
	ssize_t len, ret;
	int i;

	buf = kzalloc(2048, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	spin_lock_irqsave(&diag_buf_lock, flags);
	rtt_cnt = omci_rtt_count;
	rtt_sum = omci_rtt_sum_us;
	rtt_max = omci_rtt_max_us;
	memcpy(errs, err_slots, sizeof(errs));
	spin_unlock_irqrestore(&diag_buf_lock, flags);

	if (rtt_cnt)
		rtt_avg = div64_u64(rtt_sum, rtt_cnt);

	len = scnprintf(buf, 2048,
			"ploam_rx=%d ploam_tx=%d omci_rx=%d omci_tx=%d omci_err=%d omci_fake=%d "
			"tcont=%d gem=%d oam_rx=%d oam_tx=%d link=%d "
			"omci_rtt_avg_us=%llu omci_rtt_max_us=%llu "
			"trace_bytes=%zu trace_cap=%zu monitor=%u\n",
			atomic_read(&cnt_ploam_rx), atomic_read(&cnt_ploam_tx),
			atomic_read(&cnt_omci_rx), atomic_read(&cnt_omci_tx),
			atomic_read(&cnt_omci_err), atomic_read(&cnt_omci_fake),
			atomic_read(&cnt_tcont), atomic_read(&cnt_gem),
			atomic_read(&cnt_oam_rx), atomic_read(&cnt_oam_tx),
			atomic_read(&cnt_link), rtt_avg, rtt_max,
			READ_ONCE(diag_used), diag_buf_size,
			READ_ONCE(monitor));

	for (i = 0; i < XPON_DIAG_ERR_SLOTS; i++) {
		const char *cname;

		if (!errs[i].count)
			continue;
		cname = omci_class_name(errs[i].class_id);
		len += scnprintf(buf + len, 2048 - len,
				 "omci_%s cls=%u%s%s%s rc=%u(%s) count=%u\n",
				 errs[i].faked ? "faked" : "err",
				 errs[i].class_id,
				 cname[0] ? "(" : "", cname,
				 cname[0] ? ")" : "",
				 errs[i].rc, omci_rc_name(errs[i].rc),
				 errs[i].count);
	}

	ret = simple_read_from_buffer(ubuf, count, ppos, buf, len);
	kfree(buf);
	return ret;
}

static const struct file_operations diag_stats_fops = {
	.owner = THIS_MODULE,
	.read = diag_stats_read,
	.llseek = default_llseek,
};

static ssize_t diag_mon_enable_read(struct file *f, char __user *ubuf,
				    size_t count, loff_t *ppos)
{
	char buf[4];
	int len = scnprintf(buf, sizeof(buf), "%u\n", READ_ONCE(monitor));

	return simple_read_from_buffer(ubuf, count, ppos, buf, len);
}

static ssize_t diag_mon_enable_write(struct file *f, const char __user *ubuf,
				     size_t count, loff_t *ppos)
{
	bool enable;
	int ret;

	ret = kstrtobool_from_user(ubuf, count, &enable);
	if (ret)
		return ret;
	ret = diag_monitor_set_enabled(enable);
	return ret ? ret : count;
}

static const struct file_operations diag_mon_enable_fops = {
	.owner = THIS_MODULE,
	.read = diag_mon_enable_read,
	.write = diag_mon_enable_write,
	.llseek = default_llseek,
};

static int __init xpon_diag_init(void)
{
	int ret;

	buf_kb = clamp_t(unsigned int, buf_kb, XPON_DIAG_BUF_KB_MIN,
			 XPON_DIAG_BUF_KB_MAX);
	diag_buf_size = (size_t)buf_kb * 1024;
	diag_buf = kvzalloc(diag_buf_size, GFP_KERNEL);
	if (!diag_buf)
		return -ENOMEM;

	if (monitor) {
		ret = diag_monitor_set_enabled(true);
		if (ret)
			goto free_buf;
	}

	ret = xpon_diag_register(&xpon_diag_callbacks);
	if (ret)
		goto unregister_mon;

	diag_dir = debugfs_create_dir("xpon-diag", NULL);
	if (!IS_ERR_OR_NULL(diag_dir)) {
		debugfs_create_file("trace", 0600, diag_dir, NULL,
				    &diag_trace_fops);
		debugfs_create_file("snapshot", 0400, diag_dir, NULL,
				    &diag_snapshot_fops);
		debugfs_create_file("stats", 0400, diag_dir, NULL,
				    &diag_stats_fops);
		debugfs_create_file("monitor_enable", 0600, diag_dir, NULL,
				    &diag_mon_enable_fops);
	}

	diag_append("xpon-diag loaded (buf_kb=%u omci_dump=%u dmesg_log=%u mask=%u monitor=%u)\n",
		    buf_kb, omci_dump, dmesg_log, mask, monitor);
	pr_info("xpon-diag: loaded (debugfs=/sys/kernel/debug/xpon-diag, buf_kb=%u, omci_dump=%u, dmesg_log=%u, mask=%u, monitor=%u)\n",
		buf_kb, omci_dump, dmesg_log, mask, monitor);
	return 0;

unregister_mon:
	diag_monitor_set_enabled(false);
free_buf:
	kvfree(diag_buf);
	diag_buf = NULL;
	return ret;
}

static void __exit xpon_diag_exit(void)
{
	xpon_diag_unregister(&xpon_diag_callbacks);
	diag_monitor_set_enabled(false);
	debugfs_remove_recursive(diag_dir);
	kvfree(diag_buf);
	diag_buf = NULL;
	pr_info("xpon-diag: unloaded\n");
}

module_init(xpon_diag_init);
module_exit(xpon_diag_exit);

MODULE_DESCRIPTION("Passive loadable xPON/PLOAM/OMCI diagnostics module");
MODULE_AUTHOR("Ifran Ali <khanu.i.i.k.2000@gmail.com>");
MODULE_LICENSE("GPL");
