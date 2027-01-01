/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_XPON_INTERNAL_H
#define _NET_XPON_INTERNAL_H

#include <linux/bob.h>
#include <linux/device.h>
#include <linux/hwmon.h>
#include <linux/kref.h>
#include <linux/leds.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <net/net_namespace.h>
#include <net/xpon.h>
#include <net/xpon/oam.h>
#include <net/xpon/omci.h>
#include <net/xpon/phy.h>
#include <net/xpon/ploam.h>
#include <net/xpon/ploam_msg.h>

#define XPON_MAX_MODES			32
#define XPON_MAX_UNIS			16
#define XPON_MAX_TCONTS_SW		64
#define XPON_MAX_LLIDS_SW		32
#define XPON_SYSFS_RX_QUEUE_MAX		64

struct xpon_device;
struct xpon_omci_ctx;
struct xpon_oam_ctx;

struct xpon_bob_path {
	struct xpon_device *xpon;
	struct fwnode_handle *fwnode;
	struct bob_sub *sub;
	struct bob_device *bob;
	bool ready;
	bool active;
};

struct xpon_uni {
	struct device_node *node;
	bool admin_enabled;
	bool admin_pending;
};

struct xpon_endpoint {
	struct xpon_device *xpon;
	struct net_device *netdev;
	struct xpon_endpoint_config config;
};

struct xpon_netdev_link {
	struct list_head list;
	struct kref ref;
	struct rcu_head rcu;
	struct fwnode_handle *xpon_fwnode;
	struct net_device *netdev;
	const struct xpon_netdev_ops *ops;
	void *priv;
	struct xpon_device *xpon;
	bool admin_up;
};

/**
 * struct xpon_ctrl_channel - pluggable control transport for OMCI or OAM
 *
 * Supports three mutually exclusive owners (KERNEL, NETLINK, SYSFS) plus
 * optional passive monitoring.
 */
struct xpon_ctrl_channel {
	struct xpon_device *xpon;
	const char *name;
	bool is_omci;

	struct mutex owner_lock;
	u8 owner;			/* enum xpon_ctrl_owner_uapi */
	bool fallback_to_kernel;
	struct net *nl_net;
	u32 nl_portid;

	/* In-kernel engine handler */
	void (*kernel_rx)(struct xpon_device *xpon, struct sk_buff *skb,
			  u16 port_id, u32 flags);

	/* Sysfs Agent RX queue (bounded, wakes poll via sysfs_notify) */
	spinlock_t rx_lock;
	struct sk_buff_head sysfs_rx_q;
	struct sk_buff_head kernel_rx_q;
	struct work_struct kernel_rx_work;

	atomic64_t sequence;
	atomic64_t rx_packets;
	atomic64_t rx_bytes;
	atomic64_t rx_dropped;
	atomic64_t tx_packets;
	atomic64_t tx_bytes;
	atomic64_t tx_errors;
};

struct xpon_ctrl_skb_cb {
	u64 sequence;
	u32 flags;
	u16 port_id;
};
#define XPON_CTRL_CB(_skb) ((struct xpon_ctrl_skb_cb *)&((_skb)->cb[0]))

struct xpon_ploam_state {
	struct mutex lock;
	bool active;
	bool is_xgs;
	u8 state;
	u16 onu_id;
	u32 eqd;
	u32 byte_delay;
	u8 bit_delay;
	u16 omcc_gem_port;
	bool omcc_valid;
	u32 ber_interval_ms;
	u32 to1_failures;
	u32 rx_messages;
	u32 tx_messages;
	u32 rx_drops;
	u32 rx_rejected;
	u32 key_exchanges;
	u32 key_switch_superframe;
	u8 active_key_index;
	u8 aes_key[16];
	struct gpon_ploam_msg dedup_prev;
	bool dedup_prev_valid;
	u8 dedup_same_cnt;
	u8 rei_seq;
	u8 xgs_reg_seq;
	bool xgs_keys_ready;
	struct delayed_work to1_work;
	struct delayed_work to2_work;
	/* upstream held dark in O7 until hold_work ends it */
	struct delayed_work hold_work;
	bool hold;
	bool identity_hold;	/* setting the serial ends it too */
	unsigned long o5_since;
	u8 quick_deacts;
};

struct xpon_config {
	u8 onu_type;
	u8 onu_type_src;
	struct xpon_identity id;
	u8 sn_src;
	u8 vendor_src;
	u8 passwd_src;
	u8 reg_id_src;
	u8 loid_src;
	u8 loid_pw_src;
	u8 equip_src;
	u8 hw_ver_src;
	u8 sw_ver_src[2];
	u8 omcc_version;
	u8 omcc_ver_src;
	u8 veip_slot;
	u8 veip_slot_src;
	u8 olt_profile;
	u8 olt_profile_src;
	u8 olt_profile_force;
	u8 olt_profile_force_src;
	bool ctc_extension;
	bool dying_gasp;
	bool olt_reboot;
	bool omci_permissive;
	bool omci_fake;
};

struct xpon_device {
	struct list_head list;
	struct kref ref;
	u32 id;
	bool registered;
	bool unregistering;

	struct device *parent;
	struct fwnode_handle *fwnode;
	struct device *class_dev;
	const struct xpon_mac_desc *desc;
	const struct xpon_mac_ops *ops;
	void *priv;

	/* Asynchronously bound companions */
	struct xpon_netdev_link *netlink;
	struct fwnode_handle *phy_fwnode;
	struct xpon_phy_sub *phy_sub;
	struct xpon_phy *phy;
	struct xpon_bob_path **bobs;
	u16 num_bobs;
	struct device *hwmon_dev;	/* optional K2K hwmon handle (BoB/SFP/board) */
	struct notifier_block hwmon_nb;

	/* Effective modes = MAC ∩ PHY ∩ BoB */
	struct xpon_link_mode avail_modes[XPON_MAX_MODES];
	size_t num_avail_modes;
	struct xpon_mac_limits limits;

	/* Serializes mode transitions, readiness barrier and dependency attach */
	struct mutex mode_lock;
	struct work_struct reconcile_work;
	bool hw_started;
	bool mode_selected;
	bool bob_traffic_up;

	/* 1:1 Config */
	struct mutex cfg_lock;
	struct xpon_config cfg;

	/* Provisioning & status tables */
	struct mutex prov_lock;
	struct xarray tconts;		/* key: alloc_id -> struct xpon_tcont_info* */
	struct xarray gems;		/* key: gem_port_id -> struct xpon_gem_info* */
	struct xarray rules;		/* key: rule id -> struct xpon_rule* */
	struct xarray endpoints;	/* key: endpoint id -> struct xpon_endpoint* */
	struct xarray rx_endpoints;	/* key: (type<<16)|wire_id -> endpoint* */
	struct xpon_llid_info llids[XPON_MAX_LLIDS_SW];
	struct xpon_crypto_status crypto;
	u32 next_rule_id;

	/*
	 * Generic datapath state tables (lazily initialized on first use via
	 * xpon_datapath_ensure_init() under prov_lock; lock order:
	 * mode_lock -> prov_lock -> dp_lock).
	 */
	bool dp_inited;
	unsigned int dp_batch_depth;
	spinlock_t dp_lock;
	struct xpon_vlan_cfg vlan_cfg;
	struct list_head vlan_filters;	/* struct xpon_vlan_filter RCU entries */
	struct xarray ani_map;		/* key: gem_port_id -> xpon_ani_map_entry* */
	struct list_head gem_maps;	/* struct xpon_gem_map_rule RCU entries */
	struct xarray queue_maps;	/* key: gem_port_id -> xpon_queue_map_rule* */
	struct xarray ds_maps;		/* key: gem_port_id -> xpon_ds_map_rule* */
	struct list_head epon_cls;	/* struct xpon_epon_cls_rule RCU entries */
	u32 next_epon_cls_id;
	struct xarray port_llid_maps;	/* key: uni_id -> xpon_port_llid_map* */
	struct xarray llid_queues;	/* key: link_id -> xpon_llid_queue_cfg* */
	struct xarray meters;		/* key: meter_id -> xpon_meter_cfg* */
	struct list_head us_policers;	/* struct xpon_us_vlan_policer RCU entries */

	/* UNIs from DT (xpon-unis) */
	u8 uni_count;
	struct xpon_uni unis[XPON_MAX_UNIS];
	struct work_struct uni_work;

	/* State & notifications */
	spinlock_t state_lock;
	struct xpon_state state;
	bool omci_operational;
	u8 reboot_image;
	u8 reboot_depth;
	u32 active_rules;
	u32 pending_events;
	struct work_struct notify_work;
	struct work_struct dying_gasp_work;
	struct blocking_notifier_head notifier;

	/* Registration watchdog: light present, no registration */
	struct delayed_work regwd_work;
	unsigned int regwd_stuck_s;
	unsigned int regwd_limit_s;
	u32 regwd_restarts;
	bool regwd_retry;	/* a restart failed to start again */

	/* LEDs */
	struct led_classdev *pon_led;
	struct led_classdev *los_led;
	struct led_classdev *fiber_led;
	bool pon_led_owned;
	bool los_led_owned;
	bool fiber_led_owned;
	u8 pon_led_mode;
	u8 los_led_mode;

	/* Protocol layers */
	struct xpon_ploam_state ploam;
	struct xpon_ctrl_channel omci_chan;
	struct xpon_ctrl_channel oam_chan;
	struct xpon_omci_ctx *omci;
	struct xpon_oam_ctx *oam;
};

extern struct class xpon_class;

static inline struct fwnode_handle *xpon_fwnode(struct xpon_device *xpon)
{
	return xpon->fwnode ? xpon->fwnode : dev_fwnode(xpon->parent);
}

/* core.c */
struct xpon_device *xpon_find_by_id(u32 id);
struct xpon_device *xpon_find_by_ifindex(u32 ifindex);
struct xpon_device *xpon_find_by_fwnode(struct fwnode_handle *fwnode);
int xpon_for_each_device(int (*fn)(struct xpon_device *xpon, void *arg),
			 void *arg);
void xpon_device_get(struct xpon_device *xpon);
void xpon_device_put(struct xpon_device *xpon);
void xpon_queue_event(struct xpon_device *xpon, u32 events);
void xpon_schedule_reconcile(struct xpon_device *xpon);
int xpon_set_mode(struct xpon_device *xpon, const struct xpon_link_mode *mode);
void xpon_sync_netdev_state(struct xpon_device *xpon);
void xpon_refresh_optical_signal(struct xpon_device *xpon);
void xpon_set_omci_operational(struct xpon_device *xpon, bool operational);
void xpon_set_active_rules(struct xpon_device *xpon, u32 count);
struct bob_device *xpon_active_bob(struct xpon_device *xpon);
struct xpon_phy *xpon_get_phy_ref(struct xpon_device *xpon);
struct bob_device *xpon_get_active_bob_ref(struct xpon_device *xpon);
int xpon_clear_rogue_onu(struct xpon_device *xpon);
bool xpon_mode_is_itu(struct xpon_device *xpon);
bool xpon_mode_is_ieee(struct xpon_device *xpon);
const char *xpon_readiness_name(enum xpon_hw_readiness r);
const char *xpon_registration_name(enum xpon_registration_state s);
const char *xpon_onu_type_name(u8 onu_type);
const char *xpon_ctrl_owner_name(u8 owner);
const char *xpon_crypto_mode_name(u8 mode);
const char *xpon_crypto_state_name(u8 state);
const char *xpon_gem_dir_name(u8 dir);
const char *xpon_gem_type_name(u8 type);

/* netdev.c */
void xpon_netdev_bind_device(struct xpon_device *xpon);
void xpon_netdev_unbind_device(struct xpon_device *xpon);
struct xpon_netdev_link *xpon_netdev_get_link(struct xpon_device *xpon);
void xpon_netdev_put_link(struct xpon_netdev_link *link);
void xpon_netdev_update_carrier(struct xpon_device *xpon);
int xpon_netdev_ctrl_xmit(struct xpon_device *xpon, struct sk_buff *skb,
			  u16 port_id, u8 channel, u32 flags);

/* optical.c */
int xpon_optical_init(struct xpon_device *xpon);
void xpon_optical_cleanup(struct xpon_device *xpon);
void xpon_optical_attach_hwmon(struct xpon_device *xpon, struct device *parent);
void xpon_optical_detach_hwmon(struct xpon_device *xpon);
int xpon_optical_get_telemetry(struct xpon_device *xpon,
			       struct xpon_optical_telemetry *out);
struct bob_device *xpon_optical_select_bob(struct xpon_device *xpon,
					   const struct xpon_link_mode *mode);
void xpon_mode_to_bob_mode(const struct xpon_link_mode *in,
			   struct bob_mode *out);

/* config.c */
void xpon_config_init(struct xpon_device *xpon);
void xpon_config_load_fw(struct xpon_device *xpon);
void xpon_config_refresh_from_netdev(struct xpon_device *xpon);
int xpon_config_get(struct xpon_device *xpon, u16 key, void *buf,
		    size_t *len, u8 *src);
int xpon_config_set(struct xpon_device *xpon, u16 key, const void *val,
		    size_t len, u8 src);
int xpon_parse_mode_string(const char *str, struct xpon_link_mode *mode);

/* status.c */
int xpon_status_get_hw(struct xpon_device *xpon, struct xpon_hw_status *hw,
		       struct xpon_phy_status *phy_st,
		       struct xpon_phy_stats *phy_pm);
int xpon_status_get_crypto(struct xpon_device *xpon,
			   struct xpon_crypto_status *st);
void xpon_status_clear_tables(struct xpon_device *xpon);

/* transport.c */
int xpon_ctrl_init(struct xpon_ctrl_channel *ch, struct xpon_device *xpon,
		   const char *name, bool is_omci,
		   void (*kernel_rx)(struct xpon_device *, struct sk_buff *,
				     u16, u32));
void xpon_ctrl_cleanup(struct xpon_ctrl_channel *ch);
int xpon_ctrl_set_owner(struct xpon_ctrl_channel *ch, u8 owner,
			struct net *nl_net, u32 nl_portid,
			bool fallback_to_kernel);
void xpon_ctrl_handle_nl_release(struct xpon_ctrl_channel *ch,
				 struct net *net, u32 portid);
void xpon_ctrl_rx(struct xpon_ctrl_channel *ch, struct sk_buff *skb,
		  u16 port_id, u32 flags);
int xpon_ctrl_tx(struct xpon_ctrl_channel *ch, const void *data, size_t len,
		 u16 port_id, u32 flags);
ssize_t xpon_ctrl_sysfs_pop_rx(struct xpon_ctrl_channel *ch, char *buf,
			       size_t buf_len);
ssize_t xpon_ctrl_sysfs_push_tx(struct xpon_ctrl_channel *ch, const char *buf,
				size_t count);

/* endpoint.c */
int xpon_endpoint_set(struct xpon_device *xpon,
		      const struct xpon_endpoint_config *cfg);
int xpon_endpoint_delete(struct xpon_device *xpon, u32 id);
void xpon_endpoints_cleanup(struct xpon_device *xpon);
void xpon_endpoints_update_carrier(struct xpon_device *xpon);
bool xpon_endpoint_deliver(struct xpon_device *xpon, u8 type, u16 wire_id,
			   struct sk_buff *skb);

/* rule.c */
void xpon_datapath_ensure_init(struct xpon_device *xpon);
void xpon_rules_cleanup(struct xpon_device *xpon);
int xpon_rules_clear_origin(struct xpon_device *xpon, u8 origin);
bool xpon_rule_has_duplicate(struct xpon_device *xpon,
			     const struct xpon_rule *in);
int xpon_dp_hw_program_filter(struct xpon_device *xpon,
			      const struct xpon_vlan_filter *filter, bool add);
int xpon_dp_hw_program_meter(struct xpon_device *xpon,
			     const struct xpon_meter_cfg *meter, bool add);

/* vlan.c */
void xpon_vlan_init_locked(struct xpon_device *xpon);
void xpon_vlan_cleanup(struct xpon_device *xpon);

/* mapping.c */
void xpon_mapping_init_locked(struct xpon_device *xpon);
void xpon_mapping_cleanup(struct xpon_device *xpon);

/* uni.c */
int xpon_unis_init(struct xpon_device *xpon);
void xpon_unis_cleanup(struct xpon_device *xpon);
struct net_device *xpon_uni_get_netdev(struct xpon_device *xpon, u16 uni_id);

/* leds.c */
void xpon_leds_try_bind(struct xpon_device *xpon);
void xpon_leds_cleanup(struct xpon_device *xpon);
void xpon_leds_update(struct xpon_device *xpon, const struct xpon_state *st);

/* ploam/fsm.c */
void xpon_ploam_init(struct xpon_device *xpon);
void xpon_ploam_cleanup(struct xpon_device *xpon);
void xpon_ploam_start(struct xpon_device *xpon, bool is_xgs);
void xpon_ploam_stop(struct xpon_device *xpon);
void xpon_ploam_serial_set(struct xpon_device *xpon);
void xpon_ploam_set_rogue(struct xpon_device *xpon, bool rogue);
void xpon_ploam_get_status(struct xpon_device *xpon,
			   struct xpon_ploam_status *st);

/* omci/ */
#ifdef CONFIG_XPON_OMCI
int xpon_omci_init(struct xpon_device *xpon);
void xpon_omci_cleanup(struct xpon_device *xpon);
void xpon_omci_channel_changed(struct xpon_device *xpon, u16 onu_id,
			       u16 gem_port_id, bool up);
void xpon_omci_onu_type_changed(struct xpon_device *xpon);
void xpon_omci_config_changed(struct xpon_device *xpon);
void xpon_omci_veip_slot_changed(struct xpon_device *xpon);
void xpon_omci_reconcile(struct xpon_device *xpon);
void xpon_omci_get_status(struct xpon_device *xpon,
			  struct xpon_omci_status *st);
int xpon_omci_mib_get(struct xpon_device *xpon, u16 class_id, u16 entity_id,
		      u16 *attr_mask, u8 *data, size_t *len);
int xpon_omci_mib_set(struct xpon_device *xpon, u16 class_id, u16 entity_id,
		      u16 attr_mask, const u8 *data, size_t len);
int xpon_omci_mib_del(struct xpon_device *xpon, u16 class_id, u16 entity_id);
void xpon_omci_mib_reset(struct xpon_device *xpon);
int xpon_omci_send_dying_gasp(struct xpon_device *xpon);
char *xpon_omci_mib_dump_text(struct xpon_device *xpon, bool rules, size_t *len);
int xpon_omci_ctl_cmd(struct xpon_device *xpon, const char *cmd);
#else
static inline int xpon_omci_init(struct xpon_device *xpon) { return 0; }
static inline void xpon_omci_cleanup(struct xpon_device *xpon) {}
static inline void xpon_omci_channel_changed(struct xpon_device *xpon,
					     u16 onu_id, u16 gem, bool up) {}
static inline void xpon_omci_onu_type_changed(struct xpon_device *xpon) {}
static inline void xpon_omci_config_changed(struct xpon_device *xpon) {}
static inline void xpon_omci_veip_slot_changed(struct xpon_device *xpon) {}
static inline void xpon_omci_get_status(struct xpon_device *xpon,
					struct xpon_omci_status *st)
{
	memset(st, 0, sizeof(*st));
}
static inline int xpon_omci_mib_get(struct xpon_device *xpon, u16 c, u16 e,
				    u16 *m, u8 *d, size_t *l) { return -EOPNOTSUPP; }
static inline int xpon_omci_mib_set(struct xpon_device *xpon, u16 c, u16 e,
				    u16 m, const u8 *d, size_t l) { return -EOPNOTSUPP; }
static inline int xpon_omci_mib_del(struct xpon_device *xpon, u16 c, u16 e) { return -EOPNOTSUPP; }
static inline void xpon_omci_mib_reset(struct xpon_device *xpon) {}
static inline int xpon_omci_send_dying_gasp(struct xpon_device *xpon) { return -EOPNOTSUPP; }
static inline char *xpon_omci_mib_dump_text(struct xpon_device *xpon, bool r, size_t *l) { *l = 0; return NULL; }
static inline int xpon_omci_ctl_cmd(struct xpon_device *xpon, const char *c) { return -EOPNOTSUPP; }
#endif

/* oam/ */
#ifdef CONFIG_XPON_OAM
int xpon_oam_init(struct xpon_device *xpon);
void xpon_oam_cleanup(struct xpon_device *xpon);
void xpon_oam_link_changed(struct xpon_device *xpon, u16 link_id, bool up);
void xpon_oam_get_status(struct xpon_device *xpon, struct xpon_oam_status *st);
int xpon_oam_get_link_status(struct xpon_device *xpon, u16 link_id,
			     struct xpon_oam_link_status *st);
int xpon_oam_send_dying_gasp(struct xpon_device *xpon);
int xpon_oam_ctl_cmd(struct xpon_device *xpon, const char *cmd);
#else
static inline int xpon_oam_init(struct xpon_device *xpon) { return 0; }
static inline void xpon_oam_cleanup(struct xpon_device *xpon) {}
static inline void xpon_oam_link_changed(struct xpon_device *xpon, u16 id, bool up) {}
static inline void xpon_oam_get_status(struct xpon_device *xpon, struct xpon_oam_status *st)
{
	memset(st, 0, sizeof(*st));
}
static inline int xpon_oam_get_link_status(struct xpon_device *xpon, u16 id,
					   struct xpon_oam_link_status *st) { return -EOPNOTSUPP; }
static inline int xpon_oam_send_dying_gasp(struct xpon_device *xpon) { return -EOPNOTSUPP; }
static inline int xpon_oam_ctl_cmd(struct xpon_device *xpon, const char *c) { return -EOPNOTSUPP; }
#endif

/* genl.c */
int xpon_genl_init(void);
void xpon_genl_exit(void);
void xpon_genl_notify_event(struct xpon_device *xpon, u32 events);
void xpon_genl_deliver_ctrl(struct xpon_ctrl_channel *ch, struct sk_buff *skb,
			    u16 port_id, u32 flags, bool to_owner, bool to_mon);

/* sysfs.c */
int xpon_sysfs_init(void);
void xpon_sysfs_exit(void);
int xpon_sysfs_register(struct xpon_device *xpon);
void xpon_sysfs_unregister(struct xpon_device *xpon);
void xpon_sysfs_notify_state(struct xpon_device *xpon, u32 events);
void xpon_sysfs_notify_ctrl_rx(struct xpon_ctrl_channel *ch);
void xpon_sysfs_refresh_links(struct xpon_device *xpon);

#endif /* _NET_XPON_INTERNAL_H */
