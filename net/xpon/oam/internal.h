/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_XPON_OAM_INTERNAL_H
#define _NET_XPON_OAM_INTERNAL_H

#include <linux/mutex.h>
#include <linux/workqueue.h>
#include "../internal.h"

#define OAM_MAX_LINKS			XPON_MAX_LLIDS_SW
#define OAM_KEEPALIVE_MS		1000
#define OAM_PEER_TIMEOUT_MS		5000
#define OAM_AUTH_TIMEOUT_MS		10000
#define OAM_MAX_PDU_SIZE		1518
#define OAM_MAX_TX_PPS			10

#define OAM_MAX_VLAN_RULES		16
#define OAM_MAX_MC_VIDS			16
#define OAM_MAX_MC_ENTRIES		64
#define OAM_MAX_ALARMS			32

struct xpon_oam_ctx;

struct oam_sla_service {
	u8 queue_num;
	u16 fixed_pkt_size;
	u16 fixed_bw;
	u16 guaranteed_bw;
	u16 best_effort_bw;
	u8 wrr_weight;
};

struct oam_link_ctx {
	struct xpon_oam_ctx *ctx;
	u16 link_id;
	bool up;
	enum xpon_oam_disc_state state;
	u8 remote_oui[3];
	u32 remote_vendor_info;
	const char *ext_name;
	bool loid_authenticated;
	bool auth_pending;
	bool auth_failed;
	u8 auth_failure_code;
	u8 auth_ops_seen;
	struct delayed_work auth_timeout_work;
	bool loopback_active;
	atomic64_t rx_oam;
	atomic64_t tx_oam;
	u16 local_rev;
	u16 max_pdu_size;
	bool rx_seen;
	unsigned long last_rx;
	unsigned long last_tx;
	unsigned long tx_window_start;
	u8 tx_window_count;
	u16 tx_event_seq;
	u16 rx_event_seq;
	bool rx_event_seen;
	u8 local_info[16];
	u8 remote_info[16];
	bool remote_valid;
	bool local_satisfied;
	u16 remote_flags;
	bool churn_valid;
	u8 churn_index;
	u8 churn_key[16];
	u8 churn_key_len;
	u32 generation;
	u8 ctc_version;
	u8 ctc_info[32];
	u8 ctc_info_len;
	bool ctc_info_pending;

	bool sla_active;
	u8 sla_sched_scheme;
	u8 sla_high_pri_bound;
	u32 sla_cycle_len;
	u8 sla_services_num;
	struct oam_sla_service sla_services[8];
	u16 queue_weights[8];
	u8 queue_count;
};

struct oam_uni_cfg {
	u8 vlan_mode;
	u32 vlan_def_tag;
	u8 vlan_rule_count;
	u32 vlan_old_tags[OAM_MAX_VLAN_RULES];
	u32 vlan_new_tags[OAM_MAX_VLAN_RULES];
	u32 applied_rule_ids[OAM_MAX_VLAN_RULES * 2 + 2];
	u8 applied_rule_count;

	u8 us_policing_active;
	u32 us_cir;
	u32 us_cbs;
	u32 us_ebs;
	u8 ds_rl_active;
	u32 ds_cir;
	u32 ds_pir;

	u16 mc_vids[OAM_MAX_MC_VIDS];
	u8 mc_vid_count;
	u8 mc_tag_strip;
	u8 mc_switch_num;
	u16 mc_switch_mc_vid[8];
	u16 mc_switch_iptv_vid[8];
	u32 mc_rule_ids[8];
	u8 mc_rule_count;
	u8 mc_max_groups;

	bool pm_enabled;
	u32 pm_period;
};

struct oam_mc_entry {
	u8 type;
	u16 port_id;
	u16 vid;
	u8 mac[ETH_ALEN];
	u8 ip[16];
};

struct oam_alarm_cfg {
	u16 alarm_id;
	u32 admin_state;
	u32 set_thresh;
	u32 clear_thresh;
};

struct xpon_oam_ctx {
	struct xpon_device *xpon;
	struct mutex lock;
	bool active;
	struct oam_link_ctx links[OAM_MAX_LINKS];
	struct oam_uni_cfg unis[XPON_MAX_UNIS];
	struct delayed_work keepalive_work;
	struct delayed_work tx_power_work;

	u32 holdover_state;
	u32 holdover_time_ms;

	u8 mc_switch;
	bool mc_fast_leave;
	struct oam_mc_entry mc_entries[OAM_MAX_MC_ENTRIES];
	u8 mc_entry_count;

	bool pon_pm_enabled;
	u32 pon_pm_period;

	struct oam_alarm_cfg alarms[OAM_MAX_ALARMS];
	u8 alarm_count;
};

int xpon_oam_send_pdu(struct xpon_oam_ctx *ctx, u16 link_id,
		      u16 flags, u8 code, const u8 *payload, size_t len);
int xpon_oam_send_event(struct xpon_oam_ctx *ctx, u16 link_id,
			u8 event_type, const u8 *tlv_data, size_t tlv_len);
bool xpon_oam_get_dev_mac(struct xpon_device *xpon, u8 mac[ETH_ALEN]);
u16 xpon_oam_chip_model(struct xpon_device *xpon);

/* ctc.c */
bool xpon_oam_ctc_match_oui(const u8 oui[3]);
void xpon_oam_ctc_handle(struct xpon_oam_ctx *ctx, u16 link_id,
			 const u8 *payload, size_t len);
void xpon_oam_ctc_info(struct oam_link_ctx *lc, const u8 *tlv, size_t len);
void xpon_oam_ctc_auth_timeout(struct work_struct *work);
void xpon_oam_ctc_reset_link(struct oam_link_ctx *lc);
void xpon_oam_ctc_tx_power_work(struct work_struct *work);

#endif /* _NET_XPON_OAM_INTERNAL_H */
