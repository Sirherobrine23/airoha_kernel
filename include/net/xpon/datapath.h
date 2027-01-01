/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Vendor-agnostic xPON datapath contract.
 *
 * Defines packet keys/context, generic L2/L3/L4 matching, VLAN translation
 * and filtering (ME 171 / ME 84), flow/GEM/queue/DS/meter/LLID mapping,
 * granular hardware capability bitmasks, per-rule offload flags, and
 * optional vendor hardware callbacks.
 */
#ifndef _NET_XPON_DATAPATH_H
#define _NET_XPON_DATAPATH_H

#include <linux/bits.h>
#include <linux/if_ether.h>
#include <linux/in6.h>
#include <linux/list.h>
#include <linux/types.h>
#include <uapi/linux/xpon.h>

struct net_device;
struct sk_buff;
struct xpon_device;
struct xpon_rule;
struct xpon_vlan_match;
struct xpon_vlan_action;

/* Common limits and wildcard sentinels */
#define XPON_DP_MAX_UNIS		16
#define XPON_MAX_TAGS			2
#define XPON_DSCP_MAP_SIZE		64
#define XPON_VLAN_FILTER_MAX_LIST	12
#define XPON_MAX_CLS_MATCHES		19
#define XPON_GEM_MAX_ANIS		8
#define XPON_MAX_LLID_QUEUES		8

#define XPON_TAG_COUNT_ANY		0xff
#define XPON_VID_ANY			0xffff
#define XPON_PCP_ANY			0xff
#define XPON_PCP_PRESERVE		0xff
#define XPON_DEI_ANY			0xff
#define XPON_UNI_ANY			0
#define XPON_ANI_ANY			0xffff
#define XPON_WIRE_ID_ANY		0xffff
#define XPON_QUEUE_ANY			0xff
#define XPON_METER_ID_NONE		0xffff
#define XPON_RULE_ORIGIN_ALL		0xff

/* Packet classification flags (struct xpon_pkt_key.flags) */
#define XPON_PKT_F_IGMP			BIT(0)
#define XPON_PKT_F_MLD			BIT(1)
#define XPON_PKT_F_MULTICAST		BIT(2)
#define XPON_PKT_F_BROADCAST		BIT(3)
#define XPON_PKT_F_IPV4			BIT(4)
#define XPON_PKT_F_IPV6			BIT(5)
#define XPON_PKT_F_TCP			BIT(6)
#define XPON_PKT_F_UDP			BIT(7)
#define XPON_PKT_F_PPPOE		BIT(8)
#define XPON_PKT_F_VLAN_HWACCEL		BIT(9)

/* Packet context flags (struct xpon_pkt_ctx.flags) */
#define XPON_PKT_CTX_F_HW_CLASSIFY_DONE	BIT(0)
#define XPON_PKT_CTX_F_HW_VLAN_DONE	BIT(1)
#define XPON_PKT_CTX_F_HW_FILTER_DONE	BIT(2)
#define XPON_PKT_CTX_F_HW_METER_DONE	BIT(3)
#define XPON_PKT_CTX_F_DEFAULT_RULE	BIT(4)
#define XPON_PKT_CTX_F_WIRE_ID_VALID	BIT(5)
#define XPON_PKT_CTX_F_QUEUE_VALID	BIT(6)
#define XPON_PKT_CTX_F_PCP_VALID	BIT(7)

/* Per-rule hardware offload status flags (struct xpon_rule.hw_flags) */
#define XPON_RULE_HW_CLASSIFY		BIT(0)
#define XPON_RULE_HW_VLAN_TX		BIT(1)
#define XPON_RULE_HW_VLAN_RX		BIT(2)
#define XPON_RULE_HW_FILTER		BIT(3)
#define XPON_RULE_HW_METER		BIT(4)
#define XPON_RULE_HW_STATS		BIT(5)

/* Granular rule match capability bits (u64) */
#define XPON_RULE_MATCH_CAP_TAG_COUNT	BIT_ULL(0)
#define XPON_RULE_MATCH_CAP_OUTER_TPID	BIT_ULL(1)
#define XPON_RULE_MATCH_CAP_OUTER_VID	BIT_ULL(2)
#define XPON_RULE_MATCH_CAP_OUTER_PCP	BIT_ULL(3)
#define XPON_RULE_MATCH_CAP_OUTER_DEI	BIT_ULL(4)
#define XPON_RULE_MATCH_CAP_INNER_TPID	BIT_ULL(5)
#define XPON_RULE_MATCH_CAP_INNER_VID	BIT_ULL(6)
#define XPON_RULE_MATCH_CAP_INNER_PCP	BIT_ULL(7)
#define XPON_RULE_MATCH_CAP_INNER_DEI	BIT_ULL(8)
#define XPON_RULE_MATCH_CAP_ETHERTYPE	BIT_ULL(9)
#define XPON_RULE_MATCH_CAP_DMAC	BIT_ULL(10)
#define XPON_RULE_MATCH_CAP_SMAC	BIT_ULL(11)
#define XPON_RULE_MATCH_CAP_IP_VER	BIT_ULL(12)
#define XPON_RULE_MATCH_CAP_SIP4	BIT_ULL(13)
#define XPON_RULE_MATCH_CAP_DIP4	BIT_ULL(14)
#define XPON_RULE_MATCH_CAP_SIP6	BIT_ULL(15)
#define XPON_RULE_MATCH_CAP_DIP6	BIT_ULL(16)
#define XPON_RULE_MATCH_CAP_IP_PROTO	BIT_ULL(17)
#define XPON_RULE_MATCH_CAP_DSCP	BIT_ULL(18)
#define XPON_RULE_MATCH_CAP_FLOWLABEL	BIT_ULL(19)
#define XPON_RULE_MATCH_CAP_L4_PORT	BIT_ULL(20)
#define XPON_RULE_MATCH_CAP_PKT_FLAGS	BIT_ULL(21)
#define XPON_RULE_MATCH_CAP_UNI_ID	BIT_ULL(22)
#define XPON_RULE_MATCH_CAP_ANI_ID	BIT_ULL(23)
#define XPON_RULE_MATCH_CAP_WIRE_ID	BIT_ULL(24)
#define XPON_RULE_MATCH_CAP_WILDCARD	BIT_ULL(25)

/* Granular rule action capability bits (u64) */
#define XPON_RULE_ACT_CAP_DROP		BIT_ULL(0)
#define XPON_RULE_ACT_CAP_POP_1		BIT_ULL(1)
#define XPON_RULE_ACT_CAP_POP_2		BIT_ULL(2)
#define XPON_RULE_ACT_CAP_PUSH_OUTER	BIT_ULL(3)
#define XPON_RULE_ACT_CAP_PUSH_INNER	BIT_ULL(4)
#define XPON_RULE_ACT_CAP_REWRITE_OUTER	BIT_ULL(5)
#define XPON_RULE_ACT_CAP_REWRITE_INNER	BIT_ULL(6)
#define XPON_RULE_ACT_CAP_TPID_CUSTOM	BIT_ULL(7)
#define XPON_RULE_ACT_CAP_DEI_SET	BIT_ULL(8)
#define XPON_RULE_ACT_CAP_COPY_INNER	BIT_ULL(9)
#define XPON_RULE_ACT_CAP_COPY_OUTER	BIT_ULL(10)
#define XPON_RULE_ACT_CAP_PCP_FROM_DSCP	BIT_ULL(11)
#define XPON_RULE_ACT_CAP_CLASSIFY_Q	BIT_ULL(12)
#define XPON_RULE_ACT_CAP_CLASSIFY_WIRE	BIT_ULL(13)
#define XPON_RULE_ACT_CAP_CLASSIFY_TC	BIT_ULL(14)
#define XPON_RULE_ACT_CAP_METER		BIT_ULL(15)
#define XPON_RULE_ACT_CAP_DS_INVERSE	BIT_ULL(16)
#define XPON_RULE_ACT_CAP_DS_STRIP	BIT_ULL(17)
#define XPON_RULE_ACT_CAP_IGMP_TAG	BIT_ULL(18)
#define XPON_RULE_ACT_CAP_PCP_DECODE	BIT_ULL(19)
#define XPON_RULE_ACT_CAP_MULTI_TAG	BIT_ULL(20)

/* Granular VLAN filter (ME 84) capability bits (u32) */
#define XPON_FILTER_CAP_UNI_PORT	BIT(0)
#define XPON_FILTER_CAP_ANI_PORT	BIT(1)
#define XPON_FILTER_CAP_UNTAGGED_DROP	BIT(2)
#define XPON_FILTER_CAP_TAGGED_DROP	BIT(3)
#define XPON_FILTER_CAP_G_VID		BIT(4)
#define XPON_FILTER_CAP_G_PBIT		BIT(5)
#define XPON_FILTER_CAP_G_TCI		BIT(6)
#define XPON_FILTER_CAP_H_VID		BIT(7)
#define XPON_FILTER_CAP_H_PBIT		BIT(8)
#define XPON_FILTER_CAP_H_TCI		BIT(9)
#define XPON_FILTER_CAP_J_VID		BIT(10)
#define XPON_FILTER_CAP_J_PBIT		BIT(11)
#define XPON_FILTER_CAP_J_TCI		BIT(12)

/**
 * struct xpon_datapath_caps - hardware datapath offload capabilities
 * @rule_match_caps: Bitmask of XPON_RULE_MATCH_CAP_* supported in HW
 * @rule_action_caps: Bitmask of XPON_RULE_ACT_CAP_* supported in HW
 * @filter_caps: Bitmask of XPON_FILTER_CAP_* supported in HW
 */
struct xpon_datapath_caps {
	u64 rule_match_caps;
	u64 rule_action_caps;
	u32 filter_caps;
};

/**
 * enum xpon_match_op - comparison operator for generic match entries
 */
enum xpon_match_op {
	XPON_MATCH_OP_NEVER = 0,
	XPON_MATCH_OP_EQ,
	XPON_MATCH_OP_NEQ,
	XPON_MATCH_OP_LT,
	XPON_MATCH_OP_GT,
	XPON_MATCH_OP_EXISTS,
	XPON_MATCH_OP_NOT_EXIST,
	XPON_MATCH_OP_ALWAYS,
};

/**
 * enum xpon_match_field - L2/L3/L4 and metadata fields for packet matching
 */
enum xpon_match_field {
	XPON_MATCH_DMAC = 0,
	XPON_MATCH_SMAC,
	XPON_MATCH_ETHERTYPE,
	XPON_MATCH_OUTER_TPID,
	XPON_MATCH_OUTER_VID,
	XPON_MATCH_OUTER_PCP,
	XPON_MATCH_OUTER_DEI,
	XPON_MATCH_INNER_TPID,
	XPON_MATCH_INNER_VID,
	XPON_MATCH_INNER_PCP,
	XPON_MATCH_INNER_DEI,
	XPON_MATCH_TAG_COUNT,
	XPON_MATCH_IP_VER,
	XPON_MATCH_SIP4,
	XPON_MATCH_DIP4,
	XPON_MATCH_SIP6,
	XPON_MATCH_DIP6,
	XPON_MATCH_SIP6_PREFIX,
	XPON_MATCH_DIP6_PREFIX,
	XPON_MATCH_IP_PROTO,
	XPON_MATCH_DSCP4,
	XPON_MATCH_DSCP6,
	XPON_MATCH_FLOWLABEL,
	XPON_MATCH_SPORT,
	XPON_MATCH_DPORT,
	XPON_MATCH_PKT_FLAGS,
	XPON_MATCH_UNI_ID,
	XPON_MATCH_ANI_ID,

	__XPON_MATCH_FIELD_MAX,
};

/**
 * struct xpon_match_entry - single generic match predicate
 * @field: enum xpon_match_field
 * @op: enum xpon_match_op
 * @prefix_len: IPv6 prefix length in bits (0..128) for prefix fields
 * @reserved: padding, must be 0
 * @value: field comparison value
 */
struct xpon_match_entry {
	u8 field;
	u8 op;
	u8 prefix_len;
	u8 reserved;
	union {
		u8 v8;
		u16 v16;
		__be16 be16;
		u32 v32;
		__be32 ip4;
		u8 mac[ETH_ALEN];
		struct in6_addr ip6;
	};
};

/**
 * struct xpon_vlan_tag - parsed 802.1Q/802.1ad VLAN tag
 * @tpid: tag protocol identifier in network byte order
 * @vid: 12-bit VLAN identifier (0..4095)
 * @pcp: 3-bit priority code point (0..7)
 * @dei: 1-bit drop eligible indicator (0..1)
 * @tci: full 16-bit TCI in host byte order
 */
struct xpon_vlan_tag {
	__be16 tpid;
	u16 vid;
	u8 pcp;
	u8 dei;
	u16 tci;
};

/**
 * struct xpon_pkt_key - parsed packet header key for match/VLAN/mapping
 * @dmac: destination MAC address
 * @smac: source MAC address
 * @tag_count: number of parsed VLAN tags (0..XPON_MAX_TAGS)
 * @reserved: padding
 * @tags: parsed tags, [0] = outer, [1] = inner
 * @ethertype: innermost EtherType after VLAN tags (network byte order)
 * @ip_ver: IP version (0 if non-IP, 4, or 6)
 * @ip_proto: L4 protocol number
 * @dscp: 6-bit DSCP value (0..63)
 * @l3_valid: true when L3 header was parsed
 * @flowlabel: 20-bit IPv6 flow label
 * @sip4: IPv4 source address (network byte order)
 * @dip4: IPv4 destination address (network byte order)
 * @sip6: IPv6 source address
 * @dip6: IPv6 destination address
 * @sport: TCP/UDP source port (network byte order)
 * @dport: TCP/UDP destination port (network byte order)
 * @l4_valid: true when L4 port header was parsed
 * @flags: XPON_PKT_F_* bitmask
 */
struct xpon_pkt_key {
	u8 dmac[ETH_ALEN];
	u8 smac[ETH_ALEN];
	u8 tag_count;
	u8 reserved;
	struct xpon_vlan_tag tags[XPON_MAX_TAGS];
	__be16 ethertype;
	u8 ip_ver;
	u8 ip_proto;
	u8 dscp;
	bool l3_valid;
	u32 flowlabel;
	union {
		struct {
			__be32 sip4;
			__be32 dip4;
		};
		struct {
			struct in6_addr sip6;
			struct in6_addr dip6;
		};
	};
	__be16 sport;
	__be16 dport;
	bool l4_valid;
	u32 flags;
};

/**
 * struct xpon_pkt_ctx - per-packet datapath metadata context
 * @uni_dev: associated UNI net_device if known (may be NULL)
 * @uni_id: UNI index (XPON_UNI_ANY = unknown/HGU, 1..N = UNI index)
 * @ani_id: ANI index (XPON_ANI_ANY = unknown/any)
 * @wire_id: GEM Port-ID or LLID (XPON_WIRE_ID_ANY = unknown/any)
 * @dir: enum xpon_rule_dir_uapi (UPSTREAM or DOWNSTREAM)
 * @queue: resolved priority queue (valid when XPON_PKT_CTX_F_QUEUE_VALID)
 * @pcp: resolved PCP remark (valid when XPON_PKT_CTX_F_PCP_VALID)
 * @reserved: padding
 * @flags: XPON_PKT_CTX_F_* bitmask
 */
struct xpon_pkt_ctx {
	struct net_device *uni_dev;
	u16 uni_id;
	u16 ani_id;
	u16 wire_id;
	u8 dir;
	u8 queue;
	u8 pcp;
	u8 reserved;
	u32 flags;
};

/**
 * enum xpon_tpid_match_mode - TPID matching mode for VLAN rules
 */
enum xpon_tpid_match_mode {
	XPON_TPID_MATCH_ANY = 0,
	XPON_TPID_MATCH_8100,
	XPON_TPID_MATCH_INPUT,
	XPON_TPID_MATCH_OUTPUT,
	XPON_TPID_MATCH_CUSTOM,
};

/**
 * enum xpon_tpid_act_mode - TPID treatment mode for VLAN actions
 */
enum xpon_tpid_act_mode {
	XPON_TPID_ACT_DEFAULT = 0,
	XPON_TPID_ACT_8100,
	XPON_TPID_ACT_INPUT,
	XPON_TPID_ACT_OUTPUT,
	XPON_TPID_ACT_COPY_INNER,
	XPON_TPID_ACT_COPY_OUTER,
	XPON_TPID_ACT_CUSTOM,
};

/**
 * enum xpon_pcp_act_mode - PCP derivation mode for VLAN actions
 */
enum xpon_pcp_act_mode {
	XPON_PCP_ACT_VALUE = 0,
	XPON_PCP_ACT_COPY_INNER,
	XPON_PCP_ACT_COPY_OUTER,
	XPON_PCP_ACT_FROM_DSCP,
	XPON_PCP_ACT_PRESERVE,
};

/**
 * enum xpon_vid_act_mode - VID derivation mode for VLAN actions
 */
enum xpon_vid_act_mode {
	XPON_VID_ACT_VALUE = 0,
	XPON_VID_ACT_COPY_INNER,
	XPON_VID_ACT_COPY_OUTER,
	XPON_VID_ACT_PRESERVE,
};

/**
 * enum xpon_dei_act_mode - DEI treatment mode for VLAN actions
 */
enum xpon_dei_act_mode {
	XPON_DEI_ACT_PRESERVE = 0,
	XPON_DEI_ACT_SET_0,
	XPON_DEI_ACT_SET_1,
	XPON_DEI_ACT_COPY_INNER,
	XPON_DEI_ACT_COPY_OUTER,
};

/**
 * enum xpon_ds_vlan_mode - downstream VLAN handling mode
 */
enum xpon_ds_vlan_mode {
	XPON_DS_MODE_TRANSPARENT = 0,
	XPON_DS_MODE_INVERSE,
	XPON_DS_MODE_STRIP,
	XPON_DS_MODE_DISCARD_ALL,
};

/* Downstream inverse comparison mask bits */
#define XPON_DS_MASK_VID		BIT(0)
#define XPON_DS_MASK_DEI		BIT(1)
#define XPON_DS_MASK_PCP		BIT(2)
#define XPON_DS_MASK_TPID		BIT(3)
#define XPON_DS_MASK_ALL		(XPON_DS_MASK_VID | XPON_DS_MASK_DEI | \
					 XPON_DS_MASK_PCP | XPON_DS_MASK_TPID)

/**
 * enum xpon_ds_unmatch_act - downstream action when no rule matches
 */
enum xpon_ds_unmatch_act {
	XPON_DS_UNMATCH_FORWARD = 0,
	XPON_DS_UNMATCH_DISCARD,
};

/**
 * enum xpon_pcp_mode - PCP/DEI drop-precedence decode/encode mode
 */
enum xpon_pcp_mode {
	XPON_PCP_MODE_8P0D = 0,
	XPON_PCP_MODE_7P1D,
	XPON_PCP_MODE_6P2D,
	XPON_PCP_MODE_5P3D,
};

/**
 * enum xpon_igmp_tag_mode - upstream IGMP frame tagging mode
 */
enum xpon_igmp_tag_mode {
	XPON_IGMP_TAG_TRANSPARENT = 0,
	XPON_IGMP_TAG_ADD,
	XPON_IGMP_TAG_REPLACE_TCI,
	XPON_IGMP_TAG_REPLACE_VID,
};

/**
 * struct xpon_igmp_cfg - upstream IGMP tagging configuration
 * @enable: enable special IGMP tagging behavior
 * @mode: enum xpon_igmp_tag_mode
 * @tci: TCI (PCP/DEI/VID) in host byte order
 */
struct xpon_igmp_cfg {
	bool enable;
	u8 mode;
	u16 tci;
};

/**
 * struct xpon_vlan_port_cfg - per-port VLAN translation parameters
 * @input_tpid: configured input TPID (host order, 0 = 0x8100)
 * @output_tpid: configured output TPID (host order, 0 = 0x8100)
 * @ds_mode: enum xpon_ds_vlan_mode
 * @ds_mode_mask: bitmask of XPON_DS_MASK_* for inverse matching
 * @ds_unmatch: enum xpon_ds_unmatch_act
 * @enable_default_rule: fall back to uni_id=0 default rule on miss
 */
struct xpon_vlan_port_cfg {
	u16 input_tpid;
	u16 output_tpid;
	u8 ds_mode;
	u8 ds_mode_mask;
	u8 ds_unmatch;
	bool enable_default_rule;
};

/**
 * struct xpon_vlan_cfg - device-wide VLAN datapath configuration
 * @vlan_enable: master enable for SW VLAN engine
 * @uni_filter_enable: enable ME 84 VLAN tagging filter evaluation
 * @ani_map_enable: enable GEM<->ANI mapping checks
 * @ds_bcast_1_to_n: duplicate downstream broadcast frames to all mapped UNIs
 * @pcp_mode: enum xpon_pcp_mode
 * @dscp_map: 64-entry DSCP (0..63) to PCP (0..7) mapping table
 * @igmp: IGMP tagging settings
 * @default_port_cfg: default/HGU port config (uni_id == 0)
 * @uni_port_cfg: per-UNI port configs indexed by (uni_id - 1)
 */
struct xpon_vlan_cfg {
	bool vlan_enable;
	bool uni_filter_enable;
	bool ani_map_enable;
	bool ds_bcast_1_to_n;
	u8 pcp_mode;
	u8 dscp_map[XPON_DSCP_MAP_SIZE];
	struct xpon_igmp_cfg igmp;
	struct xpon_vlan_port_cfg default_port_cfg;
	struct xpon_vlan_port_cfg uni_port_cfg[XPON_DP_MAX_UNIS];
};

/**
 * struct xpon_vlan_undo - saved skb VLAN state for TX busy rollback
 * @protocol: original skb->protocol
 * @csum: original skb->csum
 * @ip_summed: original skb->ip_summed
 * @accelerated: true if outer tag was in skb->vlan_tci
 * @orig_tags: original parsed tag count
 * @popped: number of tags popped
 * @pushed: number of tags pushed
 * @orig_tpid: original TPIDs ([0] = outer, [1] = inner)
 * @orig_tci: original TCIs in host order ([0] = outer, [1] = inner)
 */
struct xpon_vlan_undo {
	__be16 protocol;
	__wsum csum;
	u8 ip_summed;
	bool accelerated;
	u8 orig_tags;
	u8 popped;
	u8 pushed;
	__be16 orig_tpid[XPON_MAX_TAGS];
	u16 orig_tci[XPON_MAX_TAGS];
};

/**
 * struct xpon_rule_stats - per-rule hardware/software hit counters
 * @packets: matched packet count
 * @bytes: matched byte count
 * @valid: true if hardware returned valid counters
 */
struct xpon_rule_stats {
	u64 packets;
	u64 bytes;
	bool valid;
};

/* VLAN tagging filter (ITU-T G.988 ME 84) */

enum xpon_vlan_filter_port_type {
	XPON_VLAN_FILTER_PORT_UNI = 0,
	XPON_VLAN_FILTER_PORT_ANI = 1,
};

#define XPON_VLAN_FILTER_UNTAGGED	BIT(0)
#define XPON_VLAN_FILTER_TAGGED		BIT(1)
#define XPON_VLAN_FILTER_BOTH		(XPON_VLAN_FILTER_UNTAGGED | \
					 XPON_VLAN_FILTER_TAGGED)

enum xpon_vlan_filter_action {
	XPON_VLAN_FILTER_ACT_BRIDGE = 0,
	XPON_VLAN_FILTER_ACT_DISCARD = 1,
	XPON_VLAN_FILTER_ACT_G_VID = 21,
	XPON_VLAN_FILTER_ACT_G_PBIT = 22,
	XPON_VLAN_FILTER_ACT_G_TCI = 23,
	XPON_VLAN_FILTER_ACT_H_VID = 31,
	XPON_VLAN_FILTER_ACT_H_PBIT = 32,
	XPON_VLAN_FILTER_ACT_H_TCI = 33,
	XPON_VLAN_FILTER_ACT_J_VID = 41,
	XPON_VLAN_FILTER_ACT_J_PBIT = 42,
	XPON_VLAN_FILTER_ACT_J_TCI = 43,
};

enum xpon_vlan_filter_gran {
	XPON_VLAN_FILTER_GRAN_VID = 0,
	XPON_VLAN_FILTER_GRAN_PBIT = 1,
	XPON_VLAN_FILTER_GRAN_TCI = 2,
};

enum xpon_vlan_filter_dir {
	XPON_VLAN_FILTER_DIR_RX = 0,
	XPON_VLAN_FILTER_DIR_TX = 1,
};

/**
 * struct xpon_vlan_filter - ME 84 VLAN tagging filter entry
 * @port_id: UNI index (1..N) or ANI index
 * @port_type: enum xpon_vlan_filter_port_type
 * @frame_type: XPON_VLAN_FILTER_UNTAGGED / _TAGGED / _BOTH
 * @untagged_action: XPON_VLAN_FILTER_ACT_BRIDGE or _DISCARD
 * @tagged_action: enum xpon_vlan_filter_action
 * @num_entries: valid entries in @tci_list (0..XPON_VLAN_FILTER_MAX_LIST)
 * @reserved: padding
 * @tci_list: TCI filter entries in host byte order
 * @hw_flags: XPON_RULE_HW_FILTER when offloaded to HW
 */
struct xpon_vlan_filter {
	u16 port_id;
	u8 port_type;
	u8 frame_type;
	u8 untagged_action;
	u8 tagged_action;
	u8 num_entries;
	u8 reserved;
	u16 tci_list[XPON_VLAN_FILTER_MAX_LIST];
	u32 hw_flags;
};

/* GEM <-> ANI mapping */

/**
 * struct xpon_ani_map_entry - GEM Port-ID to ANI port list mapping
 * @gem_port_id: GEM/XGEM Port-ID
 * @ani_count: valid entries in @ani_ids (0..XPON_GEM_MAX_ANIS)
 * @ani_ids: associated ANI port IDs
 */
struct xpon_ani_map_entry {
	u16 gem_port_id;
	u16 ani_count;
	u16 ani_ids[XPON_GEM_MAX_ANIS];
};

/* GPON/XGS-PON upstream flow -> GEM mapping */

#define XPON_GEM_MAP_F_TAG_FLAG		BIT(0)
#define XPON_GEM_MAP_F_UNI_ID		BIT(1)
#define XPON_GEM_MAP_F_ANI_ID		BIT(2)
#define XPON_GEM_MAP_F_VID		BIT(3)
#define XPON_GEM_MAP_F_DSCP		BIT(4)
#define XPON_GEM_MAP_F_PCP		BIT(5)
#define XPON_GEM_MAP_F_GEM_PORT		BIT(6)

/**
 * struct xpon_gem_map_rule - upstream traffic class to GEM Port-ID mapping
 * @match_flags: bitmask of XPON_GEM_MAP_F_* valid match criteria
 * @tag_flag: 0 = untagged, 1 = tagged (valid with XPON_GEM_MAP_F_TAG_FLAG)
 * @dscp: DSCP 0..63 (valid with XPON_GEM_MAP_F_DSCP)
 * @uni_id: UNI index (XPON_UNI_ANY = all UNIs)
 * @ani_id: ANI index (XPON_ANI_ANY = any)
 * @vid: VLAN ID 0..4095 (valid with XPON_GEM_MAP_F_VID)
 * @pcp: PCP 0..7 (valid with XPON_GEM_MAP_F_PCP)
 * @specificity: computed precedence score (higher = more specific)
 * @gem_port_id: target GEM/XGEM Port-ID
 * @hw_flags: XPON_RULE_HW_* offload status
 */
struct xpon_gem_map_rule {
	u16 match_flags;
	u8 tag_flag;
	u8 dscp;
	u16 uni_id;
	u16 ani_id;
	u16 vid;
	u8 pcp;
	u8 specificity;
	u16 gem_port_id;
	u16 hw_flags;
};

/* GPON/XGS-PON GEM -> PQ / T-CONT / queue mapping */

enum xpon_pq_mode {
	XPON_PQ_MODE_DIRECT = 0,
	XPON_PQ_MODE_PCP = 1,
};

/**
 * struct xpon_queue_map_rule - GEM Port-ID to T-CONT/priority-queue mapping
 * @gem_port_id: GEM/XGEM Port-ID
 * @alloc_id: parent T-CONT Alloc-ID
 * @gem_type: enum xpon_gem_type_uapi
 * @pq_mode: enum xpon_pq_mode
 * @queue: queue index (0..7)
 * @shaping_enable: enable traffic shaping on @shaping_channel
 * @shaping_channel: traffic shaping channel ID (0..31)
 * @reserved: padding
 */
struct xpon_queue_map_rule {
	u16 gem_port_id;
	u16 alloc_id;
	u8 gem_type;
	u8 pq_mode;
	u8 queue;
	bool shaping_enable;
	u8 shaping_channel;
	u8 reserved;
};

/* GPON/XGS-PON downstream mapping */

/**
 * struct xpon_ds_map_rule - downstream GEM Port-ID to UNI/queue/meter mapping
 * @gem_port_id: GEM/XGEM Port-ID
 * @pq_enable: enable downstream priority queue selection
 * @meter_enable: enable downstream metering/policing
 * @uni_mask: bitmap of target UNIs (bit i corresponds to uni_id i + 1)
 * @uni_ids: optional explicit UNI list when @uni_count > 0
 * @uni_count: number of valid entries in @uni_ids (0..XPON_DP_MAX_UNIS)
 * @queue: downstream queue index (0..7, XPON_QUEUE_ANY = unspecified)
 * @meter_id: downstream meter ID (XPON_METER_ID_NONE = none)
 * @weight: downstream scheduling weight
 */
struct xpon_ds_map_rule {
	u16 gem_port_id;
	bool pq_enable;
	bool meter_enable;
	u32 uni_mask;
	u16 uni_ids[XPON_DP_MAX_UNIS];
	u8 uni_count;
	u8 queue;
	u16 meter_id;
	u16 weight;
};

/* Policer / meter configuration and US VLAN policer binding */

/**
 * struct xpon_meter_cfg - generic trTCM/policer meter configuration
 * @meter_id: logical meter identifier
 * @uni_id: bound UNI index (XPON_UNI_ANY = global/unspecified)
 * @vid: bound VLAN ID (XPON_VID_ANY = any)
 * @dir: enum xpon_rule_dir_uapi
 * @colour_mode: 0 = colour-blind, 1 = colour-aware
 * @cir_kbps: committed information rate in kbps (0 = unlimited)
 * @pir_kbps: peak information rate in kbps (0 = unlimited)
 * @cbs_bytes: committed burst size in bytes
 * @pbs_bytes: peak burst size in bytes
 * @hw_chan: resolved hardware meter channel when @offloaded is true
 * @offloaded: true if programmed in hardware
 */
struct xpon_meter_cfg {
	u16 meter_id;
	u16 uni_id;
	u16 vid;
	u8 dir;
	u8 colour_mode;
	u32 cir_kbps;
	u32 pir_kbps;
	u32 cbs_bytes;
	u32 pbs_bytes;
	u8 hw_chan;
	bool offloaded;
};

/**
 * struct xpon_us_vlan_policer - upstream (UNI, VID) to meter binding
 * @uni_id: UNI index
 * @entry_id: policer entry index per UNI
 * @vid: matched VLAN ID
 * @meter_id: bound meter ID
 * @hw_chan: hardware channel slot if offloaded
 * @reserved: padding
 */
struct xpon_us_vlan_policer {
	u16 uni_id;
	u16 entry_id;
	u16 vid;
	u16 meter_id;
	u8 hw_chan;
	u8 reserved;
};

/* EPON/XEPON classification, UNI<->LLID and queue weight mapping */

/**
 * struct xpon_epon_cls_rule - EPON L2/L3/L4 QoS classification rule
 * @id: assigned rule ID (0 on add to auto-assign)
 * @uni_id: UNI index (XPON_UNI_ANY = all)
 * @llid: optional target LLID (XPON_WIRE_ID_ANY = do not override)
 * @precedence: rule precedence (0 = highest, 255 = lowest)
 * @queue: mapped priority queue (0..7)
 * @pcp: remark PCP value (0..7, XPON_PCP_PRESERVE = unchanged)
 * @match_count: number of valid entries in @matches (0..XPON_MAX_CLS_MATCHES)
 * @matches: generic match predicates (all must match)
 * @hw_flags: XPON_RULE_HW_* offload status
 */
struct xpon_epon_cls_rule {
	u32 id;
	u16 uni_id;
	u16 llid;
	u8 precedence;
	u8 queue;
	u8 pcp;
	u8 match_count;
	struct xpon_match_entry matches[XPON_MAX_CLS_MATCHES];
	u32 hw_flags;
};

/**
 * struct xpon_port_llid_map - UNI to LLID binding
 * @uni_id: UNI index
 * @default_llid: default LLID index/ID
 * @llid_mask: allowed LLID bitmap
 * @enable: true to enable this binding
 */
struct xpon_port_llid_map {
	u16 uni_id;
	u16 default_llid;
	u32 llid_mask;
	bool enable;
};

/**
 * struct xpon_llid_queue_weight - per-queue weight/SLA entry for an LLID
 * @pri_queue: logical priority queue index
 * @hw_queue: hardware queue index (0..7)
 * @weight: WRR weight (0 = strict priority when supported)
 * @sla_enable: enable SLA shaping on this queue
 */
struct xpon_llid_queue_weight {
	u8 pri_queue;
	u8 hw_queue;
	u8 weight;
	bool sla_enable;
};

/**
 * struct xpon_llid_queue_cfg - scheduler and queue weight config for an LLID
 * @link_id: 1-based local link ID
 * @sched_mode: enum xpon_qos_sched_mode
 * @sp_queues: strict-priority queue count in SP_WRR mode
 * @num_queues: valid entries in @queues (0..XPON_MAX_LLID_QUEUES)
 * @queues: queue weight entries
 */
struct xpon_llid_queue_cfg {
	u16 link_id;
	u8 sched_mode;
	u8 sp_queues;
	u8 num_queues;
	struct xpon_llid_queue_weight queues[XPON_MAX_LLID_QUEUES];
};

#if IS_REACHABLE(CONFIG_XPON)

/* match.c - packet parsing and generic predicate evaluation */
int xpon_pkt_parse(struct sk_buff *skb, const struct xpon_pkt_ctx *ctx,
		   struct xpon_pkt_key *key);
bool xpon_match_op(int cmp, enum xpon_match_op op);
bool xpon_match_entry_eval(const struct xpon_match_entry *entry,
			   const struct xpon_pkt_key *key,
			   const struct xpon_pkt_ctx *ctx);
bool xpon_match_eval(const struct xpon_match_entry *entries, size_t count,
		     const struct xpon_pkt_key *key,
		     const struct xpon_pkt_ctx *ctx);
u32 xpon_match_specificity(const struct xpon_match_entry *entries,
			   size_t count);

/* rule.c - rule lifecycle, batching, capabilities and stats */
void xpon_rule_batch_begin(struct xpon_device *xpon);
void xpon_rule_batch_commit(struct xpon_device *xpon);
int xpon_rule_check(struct xpon_device *xpon, const struct xpon_rule *rule,
		    u32 *supported_hw_flags);
int xpon_rule_get_stats(struct xpon_device *xpon, u32 id,
			struct xpon_rule_stats *stats);
int xpon_rule_flush_origin(struct xpon_device *xpon, u8 origin);
void xpon_datapath_get_caps(struct xpon_device *xpon,
			    struct xpon_datapath_caps *caps);

/* vlan.c - VLAN validation, inversion, actions, undo/restore, filters, SW fallback */
int xpon_vlan_validate_rule(const struct xpon_rule *rule);
bool xpon_vlan_rules_overlap(const struct xpon_vlan_match *a,
			     const struct xpon_vlan_match *b);
int xpon_vlan_invert_rule(const struct xpon_rule *up,
			  const struct xpon_vlan_port_cfg *pcfg,
			  struct xpon_rule *down);
int xpon_vlan_lookup(struct xpon_device *xpon, const struct xpon_pkt_key *key,
		     const struct xpon_pkt_ctx *ctx, struct xpon_rule *out);
int xpon_vlan_apply_action(struct sk_buff *skb,
			   const struct xpon_vlan_action *action,
			   const struct xpon_pkt_key *key,
			   const struct xpon_vlan_cfg *cfg,
			   u16 uni_id,
			   struct xpon_vlan_undo *undo);
int xpon_vlan_restore(struct sk_buff *skb, const struct xpon_vlan_undo *undo);
int xpon_vlan_sw_tx(struct xpon_device *xpon, struct sk_buff *skb,
		    struct xpon_pkt_ctx *ctx, struct xpon_vlan_undo *undo);
int xpon_vlan_sw_rx(struct xpon_device *xpon, struct sk_buff *skb,
		    struct xpon_pkt_ctx *ctx);

int xpon_vlan_set_cfg(struct xpon_device *xpon,
		      const struct xpon_vlan_cfg *cfg);
int xpon_vlan_get_cfg(struct xpon_device *xpon, struct xpon_vlan_cfg *cfg);
int xpon_vlan_set_port_cfg(struct xpon_device *xpon, u16 uni_id,
			   const struct xpon_vlan_port_cfg *pcfg);
int xpon_vlan_get_port_cfg(struct xpon_device *xpon, u16 uni_id,
			   struct xpon_vlan_port_cfg *pcfg);
int xpon_vlan_set_dscp_map(struct xpon_device *xpon,
			   const u8 map[XPON_DSCP_MAP_SIZE]);
int xpon_vlan_get_dscp_map(struct xpon_device *xpon,
			   u8 map[XPON_DSCP_MAP_SIZE]);
u8 xpon_vlan_dscp_to_pcp(struct xpon_device *xpon, u8 dscp);
int xpon_vlan_set_pcp_mode(struct xpon_device *xpon, u8 mode);
u8 xpon_vlan_get_pcp_mode(struct xpon_device *xpon);
void xpon_vlan_pcp_decode(u8 mode, u8 pcp, u8 *prio, u8 *dei);
u8 xpon_vlan_pcp_encode(u8 mode, u8 prio, u8 dei);
int xpon_vlan_set_igmp_cfg(struct xpon_device *xpon,
			   const struct xpon_igmp_cfg *igmp);
int xpon_vlan_get_igmp_cfg(struct xpon_device *xpon,
			   struct xpon_igmp_cfg *igmp);

int xpon_vlan_filter_set(struct xpon_device *xpon,
			 const struct xpon_vlan_filter *filter);
int xpon_vlan_filter_get(struct xpon_device *xpon, u16 port_id, u8 port_type,
			 struct xpon_vlan_filter *out);
int xpon_vlan_filter_del(struct xpon_device *xpon, u16 port_id, u8 port_type);
void xpon_vlan_filter_clear(struct xpon_device *xpon);
bool xpon_vlan_filter_eval(struct xpon_device *xpon, struct sk_buff *skb,
			   const struct xpon_pkt_ctx *ctx,
			   const struct xpon_pkt_key *key,
			   enum xpon_vlan_filter_dir dir);

/* mapping.c - GEM/ANI/flow/PQ/DS/meter/EPON-cls/LLID mappings */
int xpon_ani_map_add(struct xpon_device *xpon, u16 gem_port_id, u16 ani_id);
int xpon_ani_map_del(struct xpon_device *xpon, u16 gem_port_id, u16 ani_id);
int xpon_ani_map_get(struct xpon_device *xpon, u16 gem_port_id,
		     struct xpon_ani_map_entry *out);
void xpon_ani_map_clear(struct xpon_device *xpon);

int xpon_gem_map_add(struct xpon_device *xpon,
		     const struct xpon_gem_map_rule *rule);
int xpon_gem_map_del(struct xpon_device *xpon,
		     const struct xpon_gem_map_rule *rule);
int xpon_gem_map_lookup(struct xpon_device *xpon,
			const struct xpon_pkt_key *key,
			const struct xpon_pkt_ctx *ctx, u16 *gem_port_id);
void xpon_gem_map_clear(struct xpon_device *xpon);

int xpon_queue_map_set(struct xpon_device *xpon,
		       const struct xpon_queue_map_rule *rule);
int xpon_queue_map_get(struct xpon_device *xpon, u16 gem_port_id,
		       struct xpon_queue_map_rule *out);
int xpon_queue_map_del(struct xpon_device *xpon, u16 gem_port_id);
void xpon_queue_map_clear(struct xpon_device *xpon);

int xpon_ds_map_set(struct xpon_device *xpon,
		    const struct xpon_ds_map_rule *rule);
int xpon_ds_map_get(struct xpon_device *xpon, u16 gem_port_id,
		    struct xpon_ds_map_rule *out);
int xpon_ds_map_del(struct xpon_device *xpon, u16 gem_port_id);
int xpon_ds_map_lookup(struct xpon_device *xpon, u16 gem_port_id,
		       struct xpon_ds_map_rule *out);
void xpon_ds_map_clear(struct xpon_device *xpon);

int xpon_meter_set(struct xpon_device *xpon,
		   const struct xpon_meter_cfg *meter);
int xpon_meter_get(struct xpon_device *xpon, u16 meter_id,
		   struct xpon_meter_cfg *out);
int xpon_meter_del(struct xpon_device *xpon, u16 meter_id);

int xpon_us_policer_set(struct xpon_device *xpon,
			const struct xpon_us_vlan_policer *policer);
int xpon_us_policer_del(struct xpon_device *xpon, u16 uni_id, u16 entry_id);
int xpon_us_policer_lookup(struct xpon_device *xpon, u16 uni_id, u16 vid,
			   struct xpon_us_vlan_policer *out);
void xpon_us_policer_clear(struct xpon_device *xpon);

int xpon_epon_cls_add(struct xpon_device *xpon,
		      const struct xpon_epon_cls_rule *rule, u32 *out_id);
int xpon_epon_cls_del(struct xpon_device *xpon, u32 id);
int xpon_epon_cls_clear_uni(struct xpon_device *xpon, u16 uni_id);
int xpon_epon_cls_lookup(struct xpon_device *xpon,
			 const struct xpon_pkt_key *key,
			 const struct xpon_pkt_ctx *ctx,
			 struct xpon_epon_cls_rule *out);

int xpon_port_llid_map_set(struct xpon_device *xpon,
			   const struct xpon_port_llid_map *map);
int xpon_port_llid_map_get(struct xpon_device *xpon, u16 uni_id,
			   struct xpon_port_llid_map *out);
int xpon_port_llid_map_del(struct xpon_device *xpon, u16 uni_id);

int xpon_llid_queue_set(struct xpon_device *xpon,
			const struct xpon_llid_queue_cfg *cfg);
int xpon_llid_queue_get(struct xpon_device *xpon, u16 link_id,
			struct xpon_llid_queue_cfg *out);
int xpon_llid_queue_clear(struct xpon_device *xpon, u16 link_id);

void xpon_mapping_reset(struct xpon_device *xpon);

#endif /* IS_REACHABLE(CONFIG_XPON) */

#endif /* _NET_XPON_DATAPATH_H */
