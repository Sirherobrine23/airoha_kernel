/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_XPON_H
#define _NET_XPON_H

#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/ethtool.h>
#include <linux/kconfig.h>
#include <linux/netdevice.h>
#include <linux/types.h>
#include <net/xpon/datapath.h>
#include <net/xpon/phy.h>
#include <uapi/linux/xpon.h>

struct bob_device;
struct device;
struct fwnode_handle;
struct led_classdev;
struct net_device;
struct netlink_ext_ack;
struct notifier_block;
struct sk_buff;
struct xpon_device;
struct xpon_netdev_link;
struct xpon_ploam_hw_ops;

/* Events broadcast by net/xpon */
#define XPON_EVENT_READINESS		BIT(0)
#define XPON_EVENT_MODE			BIT(1)
#define XPON_EVENT_REGISTRATION		BIT(2)
#define XPON_EVENT_CARRIER		BIT(3)
#define XPON_EVENT_OPTICAL		BIT(4)
#define XPON_EVENT_CRYPTO		BIT(5)
#define XPON_EVENT_TCONT		BIT(6)
#define XPON_EVENT_GEM			BIT(7)
#define XPON_EVENT_LINK			BIT(8)
#define XPON_EVENT_ENDPOINT		BIT(9)
#define XPON_EVENT_RULE			BIT(10)
#define XPON_EVENT_OMCI			BIT(11)
#define XPON_EVENT_OAM			BIT(12)
#define XPON_EVENT_CONFIG		BIT(13)
#define XPON_EVENT_ALARM		BIT(14)
#define XPON_EVENT_REBOOT		BIT(15)

/* GPON / XGS-PON TC layer alarm flags (XPON_ATTR_GPON_ALARMS) */
#define XPON_GPON_ALARM_LOS		BIT(0)
#define XPON_GPON_ALARM_LOF		BIT(1)
#define XPON_GPON_ALARM_LCDG		BIT(2)
#define XPON_GPON_ALARM_SF		BIT(3)
#define XPON_GPON_ALARM_SD		BIT(4)
#define XPON_GPON_ALARM_RDI		BIT(5)
#define XPON_GPON_ALARM_SUF		BIT(6)
#define XPON_GPON_ALARM_MEM		BIT(7)
#define XPON_GPON_ALARM_DACT		BIT(8)
#define XPON_GPON_ALARM_DIS		BIT(9)
#define XPON_GPON_ALARM_MIS		BIT(10)
#define XPON_GPON_ALARM_PEE		BIT(11)
#define XPON_GPON_ALARM_ROGUE		BIT(12)

/* MAC capabilities */
#define XPON_MAC_CAP_HW_MIC		BIT(0)
#define XPON_MAC_CAP_CRYPTO		BIT(1)
#define XPON_MAC_CAP_TOD		BIT(2)
#define XPON_MAC_CAP_DYING_GASP		BIT(3)
#define XPON_MAC_CAP_OFFLOAD_RULES	BIT(4)
#define XPON_MAC_CAP_ENDPOINTS		BIT(5)
#define XPON_MAC_CAP_REPORT		BIT(6)
#define XPON_MAC_CAP_LINK_ADMIN		BIT(7)
#define XPON_MAC_CAP_SUPERFRAME		BIT(8)
#define XPON_MAC_CAP_AES128		BIT(9)
#define XPON_MAC_CAP_QOS_TRTCM		BIT(10)
#define XPON_MAC_CAP_LOOPBACK		BIT(11)
#define XPON_MAC_CAP_HOLDOVER		BIT(12)
#define XPON_MAC_CAP_BC_KEY		BIT(13)

/* Control frame flags */
#define XPON_CTRL_F_MIC_PRESENT		BIT(0)
#define XPON_CTRL_F_MIC_VALID		BIT(1)
#define XPON_CTRL_F_CRC_ERROR		BIT(2)
#define XPON_CTRL_F_EXTENDED		BIT(3)
#define XPON_CTRL_F_OMCI		BIT(4)
#define XPON_CTRL_F_OAM			BIT(5)

enum xpon_hw_readiness {
	XPON_HW_WAIT_NETDEV = XPON_UAPI_HW_WAIT_NETDEV,
	XPON_HW_WAIT_PHY = XPON_UAPI_HW_WAIT_PHY,
	XPON_HW_WAIT_OPTICAL = XPON_UAPI_HW_WAIT_OPTICAL,
	XPON_HW_CALIBRATING = XPON_UAPI_HW_CALIBRATING,
	XPON_HW_READY = XPON_UAPI_HW_READY,
	XPON_HW_ACTIVE = XPON_UAPI_HW_ACTIVE,
	XPON_HW_FAULTED = XPON_UAPI_HW_FAULTED,
};

struct xpon_tod {
	u32 superframe;
	u64 seconds;
	u32 nanoseconds;
};

#define XPON_ID_F_SN			BIT(0)
#define XPON_ID_F_VENDOR		BIT(1)
#define XPON_ID_F_PASSWORD		BIT(2)
#define XPON_ID_F_REG_ID		BIT(3)
#define XPON_ID_F_LOID			BIT(4)
#define XPON_ID_F_LOID_PW		BIT(5)
#define XPON_ID_F_EQUIP_ID		BIT(6)
#define XPON_ID_F_HW_VER		BIT(7)
#define XPON_ID_F_SW_VER_0		BIT(8)
#define XPON_ID_F_SW_VER_1		BIT(9)

struct xpon_identity {
	u32 valid;
	u8 serial_number[XPON_SN_LEN];
	u8 vendor_id[XPON_VENDOR_ID_LEN];
	u8 password[XPON_PASSWORD_LEN];
	u8 reg_id[XPON_REG_ID_LEN];
	char loid[XPON_LOID_LEN + 1];
	char loid_password[XPON_LOID_PW_LEN + 1];
	char equipment_id[XPON_EQUIP_ID_LEN + 1];
	char hw_version[XPON_VERSION_LEN + 1];
	char sw_version[2][XPON_VERSION_LEN + 1];
};

struct xpon_port_stats {
	u64 rx_packets;
	u64 rx_bytes;
	u64 tx_packets;
	u64 tx_bytes;
	bool valid;
};

#define XPON_HW_F_SUPERFRAME		BIT(0)
#define XPON_HW_F_ONU_ID		BIT(1)
#define XPON_HW_F_EQD			BIT(2)
#define XPON_HW_F_TOD			BIT(3)
#define XPON_HW_F_COUNTERS		BIT(4)

struct xpon_hw_status {
	u32 valid;
	u64 superframe;
	u16 onu_id;
	u32 eqd;
	u32 eqd_byte_delay;
	u8 eqd_bit_delay;
	struct xpon_tod tod;
	bool tod_synced;
	u64 rx_frames;
	u64 tx_frames;
	u64 rx_crc_errors;
	u64 rx_hec_errors;
	/* rx_hec_errors split: corrected 1-bit, corrected 2-bit, uncorrectable */
	u32 rx_hec_1bit;
	u32 rx_hec_2bit;
	u32 rx_hec_uc;
	u32 fifo_errors;
};

struct xpon_crypto_status {
	u8 mode;		/* enum xpon_crypto_mode_uapi */
	u8 state;		/* enum xpon_crypto_state_uapi */
	u8 active_key_index;
	u32 key_switch_superframe;
	u32 key_exchanges;
	bool ploam_ik_active;
	bool omcc_ik_active;
};

struct xpon_crypto_port_info {
	u16 port_id;		/* GEM Port-ID or 1-based local IEEE link ID */
	u8 port_type;		/* enum xpon_endpoint_type */
	u8 status;		/* enum xpon_crypto_state_uapi */
	u8 mode;		/* enum xpon_crypto_mode_uapi */
	u8 direction;		/* enum xpon_crypto_dir_uapi */
	u8 key_index;
};

struct xpon_tcont_info {
	u16 alloc_id;
	u16 me_id;
	u16 hw_slot;
	u8 policy;
	bool hw_active;
	u16 gem_count;
};

struct xpon_gem_info {
	u16 gem_port_id;
	u16 me_id;
	u16 tcont_alloc_id;
	u16 tcont_me_id;
	u8 direction;		/* enum xpon_gem_direction_uapi */
	u8 type;		/* enum xpon_gem_type_uapi */
	struct xpon_crypto_port_info crypto;
	bool hw_active;
	int endpoint_ifindex;
	struct xpon_port_stats stats;
};

struct xpon_llid_info {
	u16 link_id;		/* 1-based local link ID */
	u16 llid;		/* wire LLID assigned by OLT */
	u8 mac_addr[ETH_ALEN];
	u8 state;		/* enum xpon_link_state */
	bool admin_enabled;
	u32 rtt_tq;
	u32 time_drift;
	u8 hw_channel;
	int endpoint_ifindex;
	struct xpon_crypto_port_info crypto;
	u64 rx_oam;
	u64 tx_oam;
};

enum xpon_report_mode {
	XPON_REPORT_MODE_DEFAULT = 0,
	XPON_REPORT_MODE_QL_FIXED,
	XPON_REPORT_MODE_QL_MULTI_SET,
};

struct xpon_report_config {
	u32 threshold_tq;
	u8 sets;
	u8 set;
	u8 queue;
	u8 queue_bitmap;
	u8 report_mode;		/* enum xpon_report_mode */
};

enum xpon_qos_sched_mode {
	XPON_QOS_SCHED_SP = 0,
	XPON_QOS_SCHED_WRR,
	XPON_QOS_SCHED_SP_WRR,
};

struct xpon_tcont_qos {
	u16 hw_slot;
	u16 alloc_id;
	u8 mode;		/* enum xpon_qos_sched_mode */
	u8 sp_queues;		/* strict-priority queue count in SP_WRR */
	u8 weights[8];		/* WRR weights per queue (0..7) */
	u32 cir_kbps;		/* Committed Information Rate (0 = unlimited) */
	u32 pir_kbps;		/* Peak Information Rate (0 = unlimited) */
	u32 cbs_bytes;		/* Committed Burst Size */
	u32 pbs_bytes;		/* Peak Burst Size */
	u8 colour_mode;		/* 0 = colour-blind, 1 = colour-aware */
};

struct xpon_tcont_trtcm {
	u16 hw_slot;
	u16 alloc_id;
	u32 cir_kbps;		/* Committed Information Rate (0 = unlimited) */
	u32 pir_kbps;		/* Peak Information Rate (0 = unlimited) */
	u32 cbs_bytes;		/* Committed Burst Size */
	u32 pbs_bytes;		/* Peak Burst Size */
	u8 colour_mode;		/* 0 = colour-blind, 1 = colour-aware */
};

struct xpon_queue_drop_cfg {
	u16 hw_slot;
	u8 queue;
	bool enable;
	u32 green_min_bytes;
	u32 green_max_bytes;
	u32 yellow_min_bytes;
	u32 yellow_max_bytes;
	u8 drop_prob;		/* 0..100% */
};

struct xpon_endpoint_config {
	u32 id;
	u16 wire_id;
	u16 scheduler_id;
	u32 link_id;
	u8 type;		/* enum xpon_endpoint_type */
	u8 channel;
	u8 queue;
	bool enabled;
};

static inline bool
xpon_endpoint_same_binding(const struct xpon_endpoint_config *a,
			   const struct xpon_endpoint_config *b)
{
	return a->id == b->id && a->wire_id == b->wire_id &&
	       a->scheduler_id == b->scheduler_id && a->link_id == b->link_id &&
	       a->type == b->type && a->channel == b->channel &&
	       a->queue == b->queue && a->enabled == b->enabled;
}

struct xpon_vlan_match {
	u8 tag_count;		/* 0=untagged, 1=single, 2=double, 0xff=any */
	__be16 outer_tpid;
	u16 outer_vid;		/* 0xffff=any */
	u8 outer_pcp;		/* 0xff=any */
	__be16 inner_tpid;
	u16 inner_vid;		/* 0xffff=any */
	u8 inner_pcp;		/* 0xff=any */
	__be16 ethertype;
	/* Extended fields (zero-init safe for legacy callers) */
	u8 outer_tpid_mode;	/* enum xpon_tpid_match_mode */
	u8 inner_tpid_mode;	/* enum xpon_tpid_match_mode */
	bool outer_dei_valid;
	u8 outer_dei;		/* 0 or 1 when outer_dei_valid */
	bool inner_dei_valid;
	u8 inner_dei;		/* 0 or 1 when inner_dei_valid */
};

struct xpon_vlan_action {
	bool drop;
	u8 pop_tags;
	bool push_outer;
	__be16 new_outer_tpid;
	u16 new_outer_vid;
	u8 new_outer_pcp;	/* 0xff=preserve */
	bool push_inner;
	__be16 new_inner_tpid;
	u16 new_inner_vid;
	u8 new_inner_pcp;	/* 0xff=preserve */
	/* Extended fields (zero-init safe for legacy callers) */
	bool rewrite_outer;
	bool rewrite_inner;
	u8 new_outer_tpid_mode;	/* enum xpon_tpid_act_mode */
	u8 new_inner_tpid_mode;	/* enum xpon_tpid_act_mode */
	u8 new_outer_vid_mode;	/* enum xpon_vid_act_mode */
	u8 new_inner_vid_mode;	/* enum xpon_vid_act_mode */
	u8 new_outer_pcp_mode;	/* enum xpon_pcp_act_mode */
	u8 new_inner_pcp_mode;	/* enum xpon_pcp_act_mode */
	u8 new_outer_dei;	/* enum xpon_dei_act_mode */
	u8 new_inner_dei;	/* enum xpon_dei_act_mode */
};

struct xpon_rule {
	u32 id;
	u8 origin;		/* enum xpon_rule_origin_uapi */
	u8 dir;			/* enum xpon_rule_dir_uapi */
	u16 priority;
	u16 uni_id;		/* 0=any/HGU, 1..N=xpon-unis index */
	u16 wire_id;		/* GEM Port-ID or LLID */
	u16 tcont_alloc_id;
	u16 tcont_hw_slot;	/* Resolved hardware T-CONT channel (0..31) */
	u8 queue;
	struct xpon_vlan_match match;
	struct xpon_vlan_action action;
	bool offloaded;
	/* Extended datapath fields (zero-init safe) */
	u32 hw_flags;		/* XPON_RULE_HW_* achieved by HW offload */
	u16 ani_id;		/* 0=unset/any (treat 0 or XPON_ANI_ANY as any) */
	u16 meter_id;		/* 1-based; 0 or XPON_METER_ID_NONE = unset */
	u8 ext_match_count;
	const struct xpon_match_entry *ext_match;
};

struct xpon_optical_telemetry {
	u32 valid;
	s32 temp_mc;
	s32 bosa_temp_mc;
	u32 voltage_uv;
	u32 bias_ua;
	u32 tx_power_nw;
	u32 rx_power_nw;
	u32 alarms;
	bool present;
	bool ready;
	bool los;
	bool tx_fault;
	bool rogue_onu;
	bool tx_enabled;
};

struct xpon_state {
	enum xpon_hw_readiness readiness;
	struct xpon_link_mode mode;
	enum xpon_registration_state registration;
	bool admin_up;
	bool carrier;
	bool dormant;
	bool signal_detect;
	bool los;
	bool rogue_onu;
	u32 gpon_alarms;
};

struct xpon_mac_limits {
	u16 max_tconts;
	u16 max_gems;
	u16 max_llids;
	u16 max_endpoints;
	u8 max_queues;
	u8 max_report_sets;
	u32 capabilities;
	u64 rule_match_caps;	/* XPON_RULE_MATCH_CAP_* */
	u64 rule_action_caps;	/* XPON_RULE_ACT_CAP_* */
	u32 filter_caps;	/* XPON_FILTER_CAP_* */
};

struct xpon_mac_desc {
	const char *name;
	const struct xpon_link_mode *modes;
	size_t num_modes;
	int (*get_limits)(struct xpon_device *xpon,
			  const struct xpon_link_mode *mode,
			  struct xpon_mac_limits *limits);
};

struct xpon_mac_ops {
	int (*prepare_mode)(struct xpon_device *xpon,
			    const struct xpon_link_mode *mode);
	int (*start)(struct xpon_device *xpon);
	void (*stop)(struct xpon_device *xpon);

	int (*set_identity)(struct xpon_device *xpon,
			    const struct xpon_identity *id);
	int (*set_tod)(struct xpon_device *xpon, const struct xpon_tod *tod);
	int (*send_dying_gasp)(struct xpon_device *xpon);
	int (*set_dying_gasp_hw)(struct xpon_device *xpon, bool enable);
	int (*set_tx_pause)(struct xpon_device *xpon, bool pause);
	int (*set_holdover)(struct xpon_device *xpon, bool enable, u32 time_ms);
	int (*set_msk)(struct xpon_device *xpon, const u8 *msk, size_t len);

	int (*set_tcont)(struct xpon_device *xpon, u16 hw_slot,
			 u16 alloc_id, bool valid);
	int (*set_tcont_qos)(struct xpon_device *xpon,
			     const struct xpon_tcont_qos *qos);
	int (*set_tcont_trtcm)(struct xpon_device *xpon,
			       const struct xpon_tcont_trtcm *trtcm);
	int (*set_queue_drop)(struct xpon_device *xpon,
			      const struct xpon_queue_drop_cfg *cfg);
	int (*set_gem)(struct xpon_device *xpon, const struct xpon_gem_info *gem,
		       bool valid);
	int (*set_omcc)(struct xpon_device *xpon, u16 gem_port_id, bool valid);

	int (*set_llid_admin)(struct xpon_device *xpon, u16 link_id, bool enable);
	int (*set_llid_mac)(struct xpon_device *xpon, u16 link_id,
			    const u8 *mac_addr);
	int (*set_llid_loopback)(struct xpon_device *xpon, u16 link_id,
				 bool enable);
	int (*set_llid_key)(struct xpon_device *xpon, u16 link_id, u8 index,
			    const u8 *key, size_t len);
	int (*get_llid_fec)(struct xpon_device *xpon, u16 link_id, bool *enable);
	int (*set_llid_fec)(struct xpon_device *xpon, u16 link_id, bool enable);
	int (*get_llid_stats)(struct xpon_device *xpon, u16 link_id,
			      struct xpon_port_stats *stats);
	int (*get_report)(struct xpon_device *xpon, u16 link_id,
			  struct xpon_report_config *cfg);
	int (*set_report)(struct xpon_device *xpon, u16 link_id,
			  const struct xpon_report_config *cfg);

	int (*set_port_crypto)(struct xpon_device *xpon,
			       const struct xpon_crypto_port_info *cfg);
	int (*set_broadcast_key)(struct xpon_device *xpon, u8 key_index,
				 const u8 *key, size_t len, bool valid);

	int (*resolve_endpoint)(struct xpon_device *xpon,
				struct xpon_endpoint_config *ep);
	int (*offload_rule)(struct xpon_device *xpon,
			    const struct xpon_rule *rule, bool add);

	/* Optional granular datapath offload callbacks */
	int (*check_rule)(struct xpon_device *xpon,
			  const struct xpon_rule *rule,
			  u32 *supported_hw_flags);
	int (*program_rule)(struct xpon_device *xpon,
			    const struct xpon_rule *rule, bool add,
			    u32 *hw_flags);
	int (*program_filter)(struct xpon_device *xpon,
			      const struct xpon_vlan_filter *filter, bool add);
	int (*program_meter)(struct xpon_device *xpon,
			     const struct xpon_meter_cfg *meter, bool add);
	void (*batch_begin)(struct xpon_device *xpon);
	void (*batch_commit)(struct xpon_device *xpon);
	int (*get_rule_stats)(struct xpon_device *xpon, u32 rule_id,
			      struct xpon_rule_stats *stats);
	int (*flush_rules)(struct xpon_device *xpon, u8 origin);

	/* Live hardware status & counter reports */
	int (*get_hw_status)(struct xpon_device *xpon,
			     struct xpon_hw_status *status);
	int (*get_crypto_status)(struct xpon_device *xpon,
				 struct xpon_crypto_status *status);
	int (*get_gem_stats)(struct xpon_device *xpon, u16 gem_port_id,
			     struct xpon_port_stats *stats);

	/* Optional callbacks for the shared ITU-T PLOAM FSM in net/xpon/ploam */
	const struct xpon_ploam_hw_ops *ploam_ops;
};

/**
 * struct xpon_netdev_ops - datapath bridge provided by the Ethernet driver
 *
 * The Ethernet driver (e.g., airoha_eth gdm2_pon) registers this via
 * xpon_netdev_attach_fwnode() independently of MAC/PHY/BoB probe order.
 */
struct xpon_netdev_ops {
	int (*ctrl_xmit)(struct net_device *netdev, struct sk_buff *skb,
			 u16 port_id, u8 channel, u32 flags);
	netdev_tx_t (*data_xmit)(struct net_device *netdev, struct sk_buff *skb,
				 const struct xpon_endpoint_config *ep);
	int (*set_mode)(struct net_device *netdev,
			const struct xpon_link_mode *mode);
	int (*offload_rule)(struct net_device *netdev,
			    const struct xpon_rule *rule, bool add);
	int (*set_tcont_qos)(struct net_device *netdev,
			     const struct xpon_tcont_qos *qos);
	int (*set_tcont_trtcm)(struct net_device *netdev,
			       const struct xpon_tcont_trtcm *trtcm);
	int (*set_queue_drop)(struct net_device *netdev,
			      const struct xpon_queue_drop_cfg *cfg);

	/* Optional granular datapath offload callbacks */
	int (*get_datapath_caps)(struct net_device *netdev,
				 struct xpon_datapath_caps *caps);
	int (*check_rule)(struct net_device *netdev,
			  const struct xpon_rule *rule,
			  u32 *supported_hw_flags);
	int (*program_rule)(struct net_device *netdev,
			    const struct xpon_rule *rule, bool add,
			    u32 *hw_flags);
	int (*program_filter)(struct net_device *netdev,
			      const struct xpon_vlan_filter *filter, bool add);
	int (*program_meter)(struct net_device *netdev,
			     const struct xpon_meter_cfg *meter, bool add);
	void (*batch_begin)(struct net_device *netdev);
	void (*batch_commit)(struct net_device *netdev);
	int (*get_rule_stats)(struct net_device *netdev, u32 rule_id,
			      struct xpon_rule_stats *stats);
	int (*flush_rules)(struct net_device *netdev, u8 origin);
};

#if IS_REACHABLE(CONFIG_XPON)
/* MAC driver registration */
struct xpon_device *xpon_device_alloc(struct device *parent,
				      const struct xpon_mac_desc *desc,
				      const struct xpon_mac_ops *ops,
				      void *priv);
void xpon_device_set_fwnode(struct xpon_device *xpon,
			    struct fwnode_handle *fwnode);
int xpon_device_register(struct xpon_device *xpon);
void xpon_device_unregister(struct xpon_device *xpon);
void xpon_device_free(struct xpon_device *xpon);

int xpon_device_set_leds(struct xpon_device *xpon,
			 struct led_classdev *pon, struct led_classdev *los,
			 struct led_classdev *fiber);

void *xpon_device_priv(struct xpon_device *xpon);
struct device *xpon_device_dev(struct xpon_device *xpon);
struct net_device *xpon_device_netdev(struct xpon_device *xpon);
struct xpon_phy *xpon_device_phy(struct xpon_device *xpon);
struct bob_device *xpon_device_bob(struct xpon_device *xpon);
void xpon_device_get_mode(struct xpon_device *xpon,
			  struct xpon_link_mode *mode);
void xpon_device_get_identity(struct xpon_device *xpon,
			      struct xpon_identity *id);

/* Driver-to-core state & event reporting */
void xpon_report_registration(struct xpon_device *xpon,
			      enum xpon_registration_state state);
void xpon_report_llid(struct xpon_device *xpon, u16 link_id, u16 llid,
		      const u8 *mac_addr, u8 state, bool admin_enabled,
		      u8 hw_channel);
void xpon_report_port_crypto(struct xpon_device *xpon,
			     const struct xpon_crypto_port_info *info);
void xpon_report_omcc(struct xpon_device *xpon, u16 onu_id,
		      u16 gem_port_id, bool up);
void xpon_report_dying_gasp(struct xpon_device *xpon);
void xpon_report_alarms(struct xpon_device *xpon, u32 alarms, u32 mask);
void xpon_report_rogue_onu(struct xpon_device *xpon, bool rogue);
void xpon_report_reboot(struct xpon_device *xpon, u8 image, u8 depth);
void xpon_report_event(struct xpon_device *xpon, u32 events);

/* Provisioning primitives shared by OMCI, OAM, Netlink and Sysfs */
int xpon_tcont_set(struct xpon_device *xpon, u16 alloc_id, u16 me_id,
		   u8 policy, bool valid);
int xpon_tcont_set_qos(struct xpon_device *xpon,
		       const struct xpon_tcont_qos *qos);
int xpon_set_tcont_qos(struct xpon_device *xpon,
		       const struct xpon_tcont_qos *qos);
int xpon_set_tcont_trtcm(struct xpon_device *xpon,
			 const struct xpon_tcont_trtcm *trtcm);
int xpon_set_broadcast_key(struct xpon_device *xpon, u8 key_index,
			   const u8 *key, size_t len, bool valid);
int xpon_queue_set_drop(struct xpon_device *xpon,
			const struct xpon_queue_drop_cfg *cfg);
int xpon_gem_set(struct xpon_device *xpon, const struct xpon_gem_info *gem,
		 bool valid);
int xpon_set_tod(struct xpon_device *xpon, const struct xpon_tod *tod);
int xpon_rule_apply(struct xpon_device *xpon, const struct xpon_rule *rule);
int xpon_rule_delete(struct xpon_device *xpon, u32 id);
int xpon_uni_set_admin(struct xpon_device *xpon, u16 uni_id, bool enabled);
unsigned int xpon_uni_count(struct xpon_device *xpon);

/* Ethernet driver (e.g. airoha_eth gdm2_pon) asynchronous attach & hooks */
struct xpon_netdev_link *
xpon_netdev_attach_fwnode(struct fwnode_handle *xpon_fwnode,
			  struct net_device *netdev,
			  const struct xpon_netdev_ops *ops,
			  void *priv);
void xpon_netdev_detach(struct xpon_netdev_link *link);
int xpon_netdev_open(struct xpon_netdev_link *link);
void xpon_netdev_stop(struct xpon_netdev_link *link);
bool xpon_netdev_rx_ctrl(struct xpon_netdev_link *link, struct sk_buff *skb,
			 u16 port_id, u8 channel, u32 flags);
bool xpon_netdev_rx_data(struct xpon_netdev_link *link, struct sk_buff *skb,
			 u16 wire_id, u8 channel);
int xpon_netdev_sw_tx(struct xpon_netdev_link *link, struct sk_buff *skb,
		      struct xpon_pkt_ctx *ctx, struct xpon_vlan_undo *undo);
int xpon_netdev_sw_rx(struct xpon_netdev_link *link, struct sk_buff *skb,
		      struct xpon_pkt_ctx *ctx);
bool xpon_netdev_llid_registered(struct xpon_netdev_link *link, u8 channel);
int xpon_endpoint_get_path(struct net_device *dev, struct net_device **lower,
			   struct xpon_endpoint_config *config);

/* Standard ethtool helpers for the attached PON net_device */
int xpon_ethtool_get_link_ksettings(struct xpon_netdev_link *link,
				    struct ethtool_link_ksettings *cmd);
int xpon_ethtool_get_link_ext_state(struct xpon_netdev_link *link,
				    struct ethtool_link_ext_state_info *info);
int xpon_ethtool_get_module_info(struct xpon_netdev_link *link,
				 struct ethtool_modinfo *modinfo);
int xpon_ethtool_get_module_eeprom_by_page(struct xpon_netdev_link *link,
					   const struct ethtool_module_eeprom *page,
					   struct netlink_ext_ack *extack);
#else
static inline struct xpon_netdev_link *
xpon_netdev_attach_fwnode(struct fwnode_handle *xpon_fwnode,
			  struct net_device *netdev,
			  const struct xpon_netdev_ops *ops, void *priv)
{
	return NULL;
}

static inline void xpon_netdev_detach(struct xpon_netdev_link *link)
{
}

static inline int xpon_netdev_open(struct xpon_netdev_link *link)
{
	return 0;
}

static inline void xpon_netdev_stop(struct xpon_netdev_link *link)
{
}

static inline bool xpon_netdev_rx_ctrl(struct xpon_netdev_link *link,
				       struct sk_buff *skb, u16 port_id,
				       u8 channel, u32 flags)
{
	return false;
}

static inline bool xpon_netdev_rx_data(struct xpon_netdev_link *link,
				       struct sk_buff *skb, u16 wire_id,
				       u8 channel)
{
	return false;
}

static inline int xpon_netdev_sw_tx(struct xpon_netdev_link *link,
				    struct sk_buff *skb,
				    struct xpon_pkt_ctx *ctx,
				    struct xpon_vlan_undo *undo)
{
	return 0;
}

static inline int xpon_netdev_sw_rx(struct xpon_netdev_link *link,
				    struct sk_buff *skb,
				    struct xpon_pkt_ctx *ctx)
{
	return 0;
}

static inline int xpon_endpoint_get_path(struct net_device *dev,
					 struct net_device **lower,
					 struct xpon_endpoint_config *config)
{
	return -EOPNOTSUPP;
}

static inline bool xpon_netdev_llid_registered(struct xpon_netdev_link *link,
					      u8 channel)
{
	return false;
}

static inline int
xpon_ethtool_get_link_ksettings(struct xpon_netdev_link *link,
				struct ethtool_link_ksettings *cmd)
{
	return -EOPNOTSUPP;
}

static inline int
xpon_ethtool_get_link_ext_state(struct xpon_netdev_link *link,
				struct ethtool_link_ext_state_info *info)
{
	return -EOPNOTSUPP;
}

static inline int
xpon_ethtool_get_module_info(struct xpon_netdev_link *link,
			     struct ethtool_modinfo *modinfo)
{
	return -EOPNOTSUPP;
}

static inline int
xpon_ethtool_get_module_eeprom_by_page(struct xpon_netdev_link *link,
				       const struct ethtool_module_eeprom *page,
				       struct netlink_ext_ack *extack)
{
	return -EOPNOTSUPP;
}
#endif

#endif /* _NET_XPON_H */
