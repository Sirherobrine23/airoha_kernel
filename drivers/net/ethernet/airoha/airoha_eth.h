/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2024 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 */

#ifndef AIROHA_ETH_H
#define AIROHA_ETH_H

#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/workqueue.h>
#include <linux/soc/airoha/airoha_offload.h>
#include <net/dsa.h>

struct reserved_mem;

#define AIROHA_MAX_NUM_GDM_DEVS		3
#define AIROHA_MAX_NUM_QDMA		2
#define AIROHA_MAX_DSA_PORTS		7
#define AIROHA_MAX_NUM_RSTS		3
#define AIROHA_MAX_MTU			9220
#define AIROHA_MAX_RX_SIZE		16128
#define AIROHA_MAX_PACKET_SIZE		2048
#define AIROHA_NUM_QOS_CHANNELS		4
#define AIROHA_NUM_QOS_QUEUES		8
#define AIROHA_NUM_NETDEV_TX_RINGS(_soc)	((_soc)->tx_ring + \
						 AIROHA_NUM_QOS_CHANNELS)
#define AIROHA_FE_MC_MAX_VLAN_TABLE	64
#define AIROHA_FE_MC_MAX_VLAN_PORT	16
/* Scatter RX requires a word-aligned DMA payload without a two-byte offset. */
#define AIROHA_RX_HEADROOM		NET_SKB_PAD
#define AIROHA_RX_LEN(_n)		((_n) - AIROHA_RX_HEADROOM)
#define HW_DSCP_NUM			2048
#define IRQ_QUEUE_LEN(_n)		((_n) ? 1024 : 2048)

static inline u32 airoha_tx_dscp_num(int q)
{
	switch (q) {
	case 0:
		return 1536;
	case 6:
		return 1024;
	case 7:
		return 4096;
	default:
		return 128;
	}
}

static inline u32 airoha_rx_dscp_num(int q)
{
	switch (q) {
	case 0:
		return 512;
	case 1:
		return 1024;
	case 2:
	case 11:
	case 15:
		return 128;
	case 5:
	case 6:
		return 8;
	default:
		return 16;
	}
}

#define AIROHA_LRO_PAGE_ORDER			get_order(SZ_16K)
#define AIROHA_MAX_NUM_LRO_QUEUES		8
#define AIROHA_RXQ_LRO_EN_MASK			GENMASK(31, 24)
#define AIROHA_RXQ_LRO_MAX_AGG_COUNT		64
#define AIROHA_RXQ_LRO_MAX_AGG_TIME		100
#define AIROHA_RXQ_LRO_MAX_AGE_TIME		2000

#define EN7523_AIROHA_LRO_PAGE_ORDER		4
#define EN7523_AIROHA_MAX_NUM_LRO_QUEUES	4
#define EN7523_AIROHA_RXQ_LRO_EN_MASK		GENMASK(14, 11)
#define EN7523_AIROHA_RXQ_LRO_MAX_AGG_COUNT	30
#define EN7523_AIROHA_RXQ_LRO_MAX_AGG_SIZE	44000

#define AIROHA_ETH_HW_FEATURES			\
	(NETIF_F_IP_CSUM | NETIF_F_RXCSUM | NETIF_F_IPV6_CSUM)
#define AIROHA_QDMA_TSO_HW_FEATURES		\
	(NETIF_F_SG | NETIF_F_TSO | NETIF_F_TSO6)
#define AIROHA_HW_FEATURES			\
	(AIROHA_ETH_HW_FEATURES | AIROHA_QDMA_TSO_HW_FEATURES | NETIF_F_HW_TC)

#define PSE_RSV_PAGES			128
#define PSE_QUEUE_RSV_PAGES		64

#define QDMA_METER_IDX(_n)		((_n) & 0xff)
#define QDMA_METER_GROUP(_n)		(((_n) >> 8) & 0x3)

#define AIROHA_FOE_ENTRY_SIZE		80
#define AIROHA_FOE_ENTRY_WORDS		(AIROHA_FOE_ENTRY_SIZE / sizeof(u32))

#define OFFLOAD_FAST_TXRING_IDX		7

enum etx_fport {
	ETX_FPORT_QDMA0_CPU = 0,
	ETX_FPORT_GDM1 = 1,
	ETX_FPORT_GDM2 = 2,
	ETX_FPORT_QDMA0_HWF = 3,
	ETX_FPORT_PPE = 4,
	ETX_FPORT_QDMA1_CPU = 5,
	ETX_FPORT_QDMA1_HWF = 6,
	ETX_FPORT_DROP = 7,
};

#define MTK_HDR_LEN			4
#define AIROHA_MTK_INVALID_CHANNEL	7
#define AIROHA_MTK_STAG_PORT_MASK	GENMASK(5, 0)
#define MTK_HDR_XMIT_TAGGED_TPID_8100	1
#define MTK_HDR_XMIT_TAGGED_TPID_88A8	2

enum airoha_mtk_tag_mode {
	AIROHA_MTK_TAG_IN_SKB,
	AIROHA_MTK_TAG_TO_DESC,
};

struct airoha_qdma_skb_meta {
	u16 mtk_tag;
	u8 port_mask;
	u8 channel;
	bool has_mtk_tag;
};

enum {
	QDMA_INT_REG_IDX0,
	QDMA_INT_REG_IDX1,
	QDMA_INT_REG_IDX2,
	QDMA_INT_REG_IDX3,
	QDMA_INT_REG_IDX4,
	QDMA_INT_REG_MAX
};

enum {
	HSGMII_LAN_7523_PCIE0_SRCPORT	= 0x16,
	HSGMII_LAN_7523_PCIE1_SRCPORT,
	HSGMII_LAN_7523_USB_SRCPORT,
	HSGMII_LAN_7523_ETH_SRCPORT	= 0xffff,
};

enum {
	HSGMII_LAN_7581_PCIE0_SRCPORT	= 0x16,
	HSGMII_LAN_7581_PCIE1_SRCPORT,
	HSGMII_LAN_7581_ETH_SRCPORT,
	HSGMII_LAN_7581_USB_SRCPORT,
};

enum {
	HSGMII_LAN_7583_ETH_SRCPORT	= 0x16,
	HSGMII_LAN_7583_PCIE_SRCPORT	= 0x18,
	HSGMII_LAN_7583_USB_SRCPORT,
};

enum {
	XSI_PCIE0_VIP_PORT_MASK	= BIT(22),
	XSI_PCIE1_VIP_PORT_MASK	= BIT(23),
	XSI_USB_VIP_PORT_MASK	= BIT(25),
	XSI_ETH_VIP_PORT_MASK	= BIT(24),
};

enum {
	DEV_STATE_INITIALIZED,
	DEV_STATE_REGISTERED,
	DEV_STATE_NAPI_STARTED,
};

enum {
	CDM_CRSN_QSEL_Q1 = 1,
	CDM_CRSN_QSEL_Q5 = 5,
	CDM_CRSN_QSEL_Q6 = 6,
	CDM_CRSN_QSEL_Q15 = 15,
};

enum {
	CRSN_08 = 0x8,
	CRSN_21 = 0x15, /* KA */
	CRSN_22 = 0x16, /* hit bind and force route to CPU */
	CRSN_24 = 0x18,
	CRSN_25 = 0x19,
};

enum airoha_gdm_index {
	AIROHA_GDM1_IDX = 1,
	AIROHA_GDM2_IDX = 2,
	AIROHA_GDM3_IDX = 3,
	AIROHA_GDM4_IDX = 4,
};

enum {
	FE_PSE_PORT_CDM1,
	FE_PSE_PORT_GDM1,
	FE_PSE_PORT_GDM2,
	FE_PSE_PORT_GDM3,
	FE_PSE_PORT_PPE1,
	FE_PSE_PORT_CDM2,
	FE_PSE_PORT_CDM3,
	FE_PSE_PORT_CDM4,
	FE_PSE_PORT_PPE2,
	FE_PSE_PORT_GDM4,
	FE_PSE_PORT_CDM5,
	FE_PSE_PORT_DROP = 0xf,
};

enum tx_sched_mode {
	TC_SCH_WRR8,
	TC_SCH_SP,
	TC_SCH_WRR7,
	TC_SCH_WRR6,
	TC_SCH_WRR5,
	TC_SCH_WRR4,
	TC_SCH_WRR3,
	TC_SCH_WRR2,
};

enum trtcm_unit_type {
	TRTCM_BYTE_UNIT,
	TRTCM_PACKET_UNIT,
};

enum trtcm_param_type {
	TRTCM_MISC_MODE, /* meter_en, pps_mode, tick_sel */
	TRTCM_TOKEN_RATE_MODE,
	TRTCM_BUCKETSIZE_SHIFT_MODE,
	TRTCM_BUCKET_COUNTER_MODE,
};

enum trtcm_mode_type {
	TRTCM_COMMIT_MODE,
	TRTCM_PEAK_MODE,
};

enum trtcm_param {
	TRTCM_TICK_SEL = BIT(0),
	TRTCM_PKT_MODE = BIT(1),
	TRTCM_METER_MODE = BIT(2),
};

#define MIN_TOKEN_SIZE				4096
#define MAX_TOKEN_SIZE_OFFSET			17
#define TRTCM_TOKEN_RATE_MASK			GENMASK(23, 6)
#define TRTCM_TOKEN_RATE_FRACTION_MASK		GENMASK(5, 0)

#define TRTCM_CONFIG_RETRY_MAX			2

enum airoha_dma_map_type {
	AIROHA_DMA_UNMAPPED,
	AIROHA_DMA_MAP_SINGLE,
	AIROHA_DMA_MAP_PAGE,
};

struct airoha_queue_entry {
	union {
		void *buf;
		struct {
			struct list_head list;
			struct sk_buff *skb;
			enum airoha_dma_map_type dma_type;
		};
	};
	dma_addr_t dma_addr;
	u16 dma_len;
};

struct airoha_queue {
	struct airoha_qdma *qdma;

	/* protect concurrent queue accesses */
	spinlock_t lock;
	struct airoha_queue_entry *entry;
	struct airoha_qdma_desc *desc;

	int queued;
	int ndesc;
	int free_thr;
	int buf_size;
	bool txq_stopped;
	bool flushing;
	struct net_device *stopped_dev;

	struct napi_struct napi;
	struct page_pool *page_pool;
	struct list_head tx_list;

	union {
		struct {
			u16 head;
			u16 tail;
			struct sk_buff *skb;
			__le32 rx_ctrl;
			__le32 rx_msg[4];
		};
		struct {
			/* Last RX descriptor returned to DMA, and next to consume. */
			u16 cpu_i;
			u16 next_i;
		} legacy;
	};
};

struct airoha_tx_irq_queue {
	struct airoha_qdma *qdma;

	struct napi_struct napi;

	int size;
	u32 *q;
};

struct airoha_hw_stats {
	struct u64_stats_sync syncp;

	/* get_stats64 */
	u64 rx_ok_pkts;
	u64 tx_ok_pkts;
	u64 rx_ok_bytes;
	u64 tx_ok_bytes;
	u64 rx_multicast;
	u64 rx_errors;
	u64 rx_drops;
	u64 tx_drops;
	u64 rx_crc_error;
	u64 rx_over_errors;
	/* ethtool stats */
	u64 tx_broadcast;
	u64 tx_multicast;
	u64 tx_len[7];
	u64 rx_broadcast;
	u64 rx_fragment;
	u64 rx_jabber;
	u64 rx_len[7];

	struct {
		/* Previous HW register values for 32-bit counter delta
		 * tracking. Storing the last seen value and accumulating
		 * (u32)(curr - prev) into the 64-bit software counter
		 * handles wrap-around transparently via unsigned arithmetic.
		 * tx_runt64/rx_runt64 hold the running sum of runt deltas.
		 * These fields are never reported to userspace.
		 */
		u32 tx_drops;
		u32 tx_broadcast;
		u32 tx_multicast;
		u32 tx_runt;
		u32 tx_long;
		u64 tx_runt64;
		u32 rx_drops;
		u32 rx_broadcast;
		u32 rx_multicast;
		u32 rx_errors;
		u32 rx_crc_error;
		u32 rx_over_errors;
		u32 rx_fragment;
		u32 rx_jabber;
		u32 rx_runt;
		u32 rx_long;
		u64 rx_runt64;
	} mib_prev;
};

enum airoha_foe_version {
	AIROHA_FOE_VERSION_V1,
	AIROHA_FOE_VERSION_V2,
	AIROHA_FOE_VERSION_V2_TUNNEL,
};

enum airoha_tso_version {
	AIROHA_TSO_NONE,
	AIROHA_TSO_V1,
	AIROHA_TSO_V2,
};

enum {
	AIROHA_FOE_STATE_INVALID,
	AIROHA_FOE_STATE_UNBIND,
	AIROHA_FOE_STATE_BIND,
	AIROHA_FOE_STATE_FIN
};

enum {
	PPE_PKT_TYPE_IPV4_HNAPT = 0,
	PPE_PKT_TYPE_IPV4_ROUTE = 1,
	PPE_PKT_TYPE_BRIDGE = 2,
	PPE_PKT_TYPE_IPV4_DSLITE = 3,
	PPE_PKT_TYPE_IPV6_ROUTE_3T = 4,
	PPE_PKT_TYPE_IPV6_ROUTE_5T = 5,
	PPE_PKT_TYPE_IPV6_6RD = 7,
};

#define AIROHA_FOE_MAC_SMAC_ID		GENMASK(20, 16)
#define AIROHA_FOE_MAC_PPPOE_ID		GENMASK(15, 0)

#define AIROHA_FOE_MAC_WDMA_QOS		GENMASK(15, 12)
#define AIROHA_FOE_MAC_WDMA_BAND	BIT(11)
#define AIROHA_FOE_MAC_WDMA_WCID	GENMASK(10, 0)

struct airoha_foe_mac_info_common {
	u16 vlan1;
	u16 etype;

	u32 dest_mac_hi;

	u16 vlan2;
	u16 dest_mac_lo;

	u32 src_mac_hi;
};

struct airoha_foe_mac_info {
	struct airoha_foe_mac_info_common common;

	u16 pppoe_id;
	u16 src_mac_lo;

	u32 meter;
};

#define AIROHA_FOE_IB1_UNBIND_PREBIND		BIT(24)
#define AIROHA_FOE_IB1_UNBIND_PACKETS		GENMASK(23, 8)
#define AIROHA_FOE_IB1_UNBIND_TIMESTAMP		GENMASK(7, 0)

#define AIROHA_FOE_IB1_BIND_STATIC		BIT(31)
#define AIROHA_FOE_IB1_BIND_UDP			BIT(30)
#define AIROHA_FOE_IB1_BIND_STATE		GENMASK(29, 28)
#define AIROHA_FOE_IB1_BIND_PACKET_TYPE		GENMASK(27, 25)
#define AIROHA_FOE_IB1_BIND_TTL			BIT(24)
#define AIROHA_FOE_IB1_BIND_TUNNEL_DECAP	BIT(23)
#define AIROHA_FOE_IB1_BIND_PPPOE		BIT(22)
#define AIROHA_FOE_IB1_BIND_VPM			GENMASK(21, 20)
#define AIROHA_FOE_IB1_BIND_VLAN_LAYER		GENMASK(19, 16)
#define AIROHA_FOE_IB1_BIND_KEEPALIVE		BIT(15)
#define AIROHA_FOE_IB1_BIND_TIMESTAMP		GENMASK(14, 0)

#define AIROHA_FOE_IB2_DSCP			GENMASK(31, 24)
#define AIROHA_FOE_IB2_PORT_AG			GENMASK(23, 13)
#define AIROHA_FOE_IB2_PCP			BIT(12)
#define AIROHA_FOE_IB2_MULTICAST		BIT(11)
#define EN7580_AIROHA_FOE_IB2_MULTICAST		BIT(10)
#define AIROHA_FOE_IB2_FAST_PATH		BIT(10)
#define AIROHA_FOE_IB2_PSE_QOS			BIT(9)
#define AIROHA_FOE_IB2_PSE_PORT			GENMASK(8, 5)
#define AIROHA_FOE_IB2_NBQ			GENMASK(4, 0)

#define AIROHA_FOE_ACTDP			GENMASK(31, 24)
#define AIROHA_FOE_SHAPER_ID			GENMASK(23, 16)
#define AIROHA_FOE_CHANNEL			GENMASK(15, 11)
#define AIROHA_FOE_QID				GENMASK(10, 8)
#define AIROHA_FOE_DPI				BIT(7)
#define AIROHA_FOE_TUNNEL			BIT(6)
#define AIROHA_FOE_TUNNEL_ID			GENMASK(5, 0)

#define AIROHA_FOE_TUNNEL_MTU			GENMASK(31, 16)
#define AIROHA_FOE_ACNT_GRP3			GENMASK(15, 9)
#define AIROHA_FOE_METER_GRP3			GENMASK(8, 5)
#define AIROHA_FOE_METER_GRP2			GENMASK(4, 0)

#define AIROHA_FOE_PORTS_SPORT			GENMASK(31, 16)
#define AIROHA_FOE_PORTS_DPORT			GENMASK(15, 0)
#define AIROHA_FOE_L2_ETYPE			GENMASK(31, 16)
#define AIROHA_FOE_L2_VLAN1			GENMASK(15, 0)
#define AIROHA_FOE_L2_DMAC_LO			GENMASK(31, 16)
#define AIROHA_FOE_L2_VLAN2			GENMASK(15, 0)
#define AIROHA_FOE_L2_SMAC_LO			GENMASK(31, 16)
#define AIROHA_FOE_L2_PPPOE_ID			GENMASK(15, 0)

/* FoE v1 (EcoNet EN751627 and EN7528). */
#define AIROHA_FOE_V1_INVALID_HASH		0xffff
#define AIROHA_FOE_V1_FP_QDMA_LAN		3

#define AIROHA_FOE_V1_IPV4_IB2_WORD		4
#define AIROHA_FOE_V1_IPV4_DATA_WORD		10
#define AIROHA_FOE_V1_IPV4_L2_WORD		11
#define AIROHA_FOE_V1_IPV6_DATA_WORD		13
#define AIROHA_FOE_V1_IPV6_IB2_WORD		14
#define AIROHA_FOE_V1_IPV6_L2_WORD		15

#define AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER	GENMASK(18, 16)
#define AIROHA_FOE_V1_IB1_BIND_PPPOE		BIT(19)
#define AIROHA_FOE_V1_IB1_BIND_VLAN_TAG		BIT(20)
#define AIROHA_FOE_V1_IB1_BIND_CACHE		BIT(22)

#define AIROHA_FOE_V1_IB2_QID			GENMASK(3, 0)
#define AIROHA_FOE_V1_IB2_PSE_QOS		BIT(4)
#define AIROHA_FOE_V1_IB2_PSE_PORT		GENMASK(7, 5)
#define AIROHA_FOE_V1_IB2_MULTICAST		BIT(8)
#define AIROHA_FOE_V1_IB2_PCP			BIT(9)
#define AIROHA_FOE_V1_IB2_PORT_MG		GENMASK(17, 12)
#define AIROHA_FOE_V1_IB2_PORT_AG		GENMASK(23, 18)

#define AIROHA_FOE_V1_ACTDP			GENMASK(31, 24)
#define AIROHA_FOE_V1_SHAPER_ID			GENMASK(23, 16)
#define AIROHA_FOE_V1_CHANNEL			GENMASK(15, 8)

#define AIROHA_PPE_V1_L2_MAX_SUBFLOWS		256
#define AIROHA_PPE_V1_L2_SUBFLOW_IDLE		(30 * HZ)

struct airoha_foe_bridge {
	u32 dest_mac_hi;

	u16 src_mac_hi;
	u16 dest_mac_lo;

	u32 src_mac_lo;

	u32 ib2;

	u32 rsv[5];

	u32 data;

	struct airoha_foe_mac_info l2;
};

/* AN7552 L2 entries retain a 24-byte ingress key before the action. */
struct an7552_foe_bridge {
	u32 dest_mac_hi;
	u32 vlan_dest_mac_lo;
	u32 hsk;
	u32 src_mac_hi;
	u32 src_mac_lo;
	u32 rsv1[4];
	u32 data;
	u32 ib2;
	u32 vlan1_etype;
	u32 rsv2;
	u32 vlan2;
	u32 rsv3;
	u32 meter;
	u32 rsv4[3];
};

struct airoha_foe_ipv4_tuple {
	u32 src_ip;
	u32 dest_ip;
	union {
		struct {
			u16 dest_port;
			u16 src_port;
		};
		struct {
			u8 protocol;
			u8 _pad[3]; /* fill with 0xa5a5a5 */
		};
		u32 ports;
	};
};

struct airoha_foe_ipv4 {
	struct airoha_foe_ipv4_tuple orig_tuple;

	u32 ib2;

	struct airoha_foe_ipv4_tuple new_tuple;

	u32 rsv[2];

	u32 data;

	struct airoha_foe_mac_info l2;
};

struct airoha_foe_ipv4_dslite {
	struct airoha_foe_ipv4_tuple ip4;

	u32 ib2;

	u8 flow_label[3];
	u8 priority;

	u32 rsv[4];

	u32 data;

	struct airoha_foe_mac_info l2;
};

struct airoha_foe_ipv6 {
	u32 src_ip[4];
	u32 dest_ip[4];

	union {
		struct {
			u16 dest_port;
			u16 src_port;
		};
		struct {
			u8 protocol;
			u8 pad[3];
		};
		u32 ports;
	};

	union {
		struct {
			u32 data;

			u32 ib2;

			struct airoha_foe_mac_info_common l2;

			u32 meter;
		};
		struct {
			u32 rsv[3];
			u32 data;
			u32 ib2;
			u32 l2[5];
		} v1;
		/* EN7523 keeps three 6RD words before data and stores
		 * the full source MAC address instead of an SMAC index.
		 */
		struct {
			u32 rsv[3];
			u32 data;
			u32 ib2;
			struct airoha_foe_mac_info_common l2;
			u16 pppoe_id;
			u16 src_mac_lo;
		} v2;
	};
};

/* Field access for IPv6 entries of the V2 format, see airoha_foe_ipv6.
 * data and ib2 are lvalues, l2 is a struct airoha_foe_mac_info_common pointer.
 */
#define airoha_foe_ipv6_data(_eth, _e)					\
	(*({								\
		typeof(_e) __foe = (_e);				\
		airoha_is_7523(_eth) ? &__foe->ipv6.v2.data :		\
				       &__foe->ipv6.data;		\
	}))
#define airoha_foe_ipv6_ib2(_eth, _e)					\
	(*({								\
		typeof(_e) __foe = (_e);				\
		airoha_is_7523(_eth) ? &__foe->ipv6.v2.ib2 :		\
				       &__foe->ipv6.ib2;		\
	}))
#define airoha_foe_ipv6_l2(_eth, _e)					\
	({								\
		typeof(_e) __foe = (_e);				\
		airoha_is_7523(_eth) ? &__foe->ipv6.v2.l2 :		\
				       &__foe->ipv6.l2;			\
	})

struct airoha_foe_entry {
	union {
		struct {
			u32 ib1;
			union {
				struct airoha_foe_bridge bridge;
				struct an7552_foe_bridge an7552_bridge;
				struct airoha_foe_ipv4 ipv4;
				struct airoha_foe_ipv4_dslite dslite;
				struct airoha_foe_ipv6 ipv6;
				DECLARE_FLEX_ARRAY(u32, d);
			};
		};
		u32 words[AIROHA_FOE_ENTRY_WORDS];
		u8 data[AIROHA_FOE_ENTRY_SIZE];
	};
};

static inline bool
airoha_foe_v1_is_ipv6_5t(const struct airoha_foe_entry *entry)
{
	return FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1) ==
	       PPE_PKT_TYPE_IPV6_ROUTE_5T;
}

static inline unsigned int
airoha_foe_v1_ib2_word(const struct airoha_foe_entry *entry)
{
	return airoha_foe_v1_is_ipv6_5t(entry) ? AIROHA_FOE_V1_IPV6_IB2_WORD :
						 AIROHA_FOE_V1_IPV4_IB2_WORD;
}

static inline unsigned int
airoha_foe_v1_data_word(const struct airoha_foe_entry *entry)
{
	return airoha_foe_v1_is_ipv6_5t(entry) ? AIROHA_FOE_V1_IPV6_DATA_WORD :
						 AIROHA_FOE_V1_IPV4_DATA_WORD;
}

static inline unsigned int
airoha_foe_v1_l2_word(const struct airoha_foe_entry *entry)
{
	return airoha_foe_v1_is_ipv6_5t(entry) ? AIROHA_FOE_V1_IPV6_L2_WORD :
						 AIROHA_FOE_V1_IPV4_L2_WORD;
}

static inline u32 *airoha_foe_v1_ib2(struct airoha_foe_entry *entry)
{
	return &entry->words[airoha_foe_v1_ib2_word(entry)];
}

static inline u32 *airoha_foe_v1_data(struct airoha_foe_entry *entry)
{
	return &entry->words[airoha_foe_v1_data_word(entry)];
}

static inline u32 *airoha_foe_v1_l2(struct airoha_foe_entry *entry)
{
	return &entry->words[airoha_foe_v1_l2_word(entry)];
}

static __always_inline void
airoha_foe_v1_l2_set(struct airoha_foe_entry *entry,
		     unsigned int word, u32 mask, u32 val)
{
	u32 *l2 = airoha_foe_v1_l2(entry);

	l2[word] &= ~mask;
	l2[word] |= FIELD_PREP(mask, val);
}

struct airoha_foe_stats64 {
	u64 bytes;
	u64 packets;
};

struct airoha_flow_data {
	struct ethhdr eth;

	union {
		struct {
			__be32 src_addr;
			__be32 dst_addr;
		} v4;

		struct {
			struct in6_addr src_addr;
			struct in6_addr dst_addr;
		} v6;
	};

	__be16 src_port;
	__be16 dst_port;

	struct {
		struct {
			u16 id;
			__be16 proto;
		} hdr[2];
		u8 num;
	} vlan;
	struct {
		u16 sid;
		u8 num;
	} pppoe;
};

enum airoha_flow_entry_type {
	FLOW_TYPE_L4,
	FLOW_TYPE_L2,
	FLOW_TYPE_L2_SUBFLOW,
};

struct airoha_flow_table_entry {
	union {
		struct hlist_node list; /* PPE L3 flow entry */
		struct {
			struct rhash_head l2_node;  /* L2 flow entry */
			struct hlist_head l2_flows; /* PPE L2 subflows list */
		};
	};

	struct hlist_node l2_subflow_node; /* PPE L2 subflow entry */
	u32 hash;

	struct airoha_foe_stats64 stats;
	enum airoha_flow_entry_type type;

	struct rhash_head node;
	unsigned long cookie;

	/* FoE v1 bind-on-RX state */
	struct hlist_node v1_list;
	unsigned long v1_lastused;
	const void *v1_owner;
	u16 addr_type;
	u16 src_port;
	u16 dest_port;
	union {
		struct {
			u32 src_ip;
			u32 dest_ip;
		};
		struct {
			struct in6_addr src_ip6;
			struct in6_addr dest_ip6;
		};
	};
	struct airoha_flow_table_entry *v1_parent;
	u8 v1_l2_smac[ETH_ALEN];
	u8 v1_l2_dmac[ETH_ALEN];
	u16 v1_l2_vlan;
	u16 v1_children;

	/* Must be last --ends in a flexible-array member. */
	struct airoha_foe_entry data;
};

struct airoha_wdma_info {
	u8 idx;
	u8 queue;
	u16 wcid;
	u8 bss;
};

/* RX queue to IRQ mapping: BIT(q) in IRQ(n) */
#define RX_IRQ0_BANK_PIN_MASK			0x839f
#define RX_IRQ1_BANK_PIN_MASK			0xffe00000
#define RX_IRQ2_BANK_PIN_MASK			0x20
#define RX_IRQ3_BANK_PIN_MASK			0x40
#define RX_IRQ_BANK_PIN_MASK(_n)		\
	(((_n) == 3) ? RX_IRQ3_BANK_PIN_MASK :	\
	 ((_n) == 2) ? RX_IRQ2_BANK_PIN_MASK :	\
	 ((_n) == 1) ? RX_IRQ1_BANK_PIN_MASK :	\
	 RX_IRQ0_BANK_PIN_MASK)

#define ECONET_NUM_QUEUES		8
#define ECONET_NUM_CHANNELS		32
#define ECONET_MAX_QDMA_IRQS		4
#define ECONET_QDMA_IRQ_REGS		3

#define EN751627_QDMA_INT_STATUS1_OFFSET	0x700
#define EN751627_QDMA_INT_STATUS2_OFFSET	0x704
#define EN751627_QDMA_INT_ENABLE_BASE		0x704
#define EN751627_QDMA_INT_ENABLE_STRIDE		0x0c

struct airoha_irq_bank {
	struct airoha_qdma *qdma;

	/* protect concurrent irqmask accesses */
	spinlock_t irq_lock;
	u32 irqmask[QDMA_INT_REG_MAX];
	u32 __iomem *mask_reg[QDMA_INT_REG_MAX];
	u32 __iomem *status_reg[QDMA_INT_REG_MAX];
	int irq;
};

struct airoha_qdma {
	struct airoha_eth *eth;
	void __iomem *regs;
	u8 id;
	u8 num_channels;

	int users;

	struct airoha_irq_bank *irq_banks;

	struct airoha_tx_irq_queue q_tx_irq[2];

	struct airoha_queue *q_tx;
	struct airoha_queue *q_rx;

	DECLARE_BITMAP(qos_channel_map, AIROHA_NUM_QOS_CHANNELS);

	/* Legacy DMA start/stop serialization. */
	struct mutex legacy_lock;
	struct reserved_mem *fwd_mem;
	int num_fwd_descs;
	u32 fwd_buf_size;
	u8 rx_coal_frames;
	u8 rx_coal_ticks;
};

enum airoha_dev_flags {
	AIROHA_DEV_F_WAN,
	AIROHA_DEV_F_TX_QOS,
};

struct airoha_gdm_dev {
	struct airoha_qdma __rcu *qdma;
	struct airoha_gdm_port *port;
	struct airoha_eth *eth;

	/* QDMA and TX completion paths can complete the same queue. */
	spinlock_t tx_complete_lock;
	/* protect concurrent EcoNet GDM and CDM register updates */
	spinlock_t reg_lock;

	DECLARE_BITMAP(qos_sq_bmap, AIROHA_NUM_QOS_CHANNELS);
	struct {
		u32 cpu_tx_packets;
		u32 fwd_tx_packets;
	} qos_stats[AIROHA_NUM_QOS_CHANNELS];

	unsigned long flags;
	int nbq;
	u8 fport;
	bool g2_stats;

	struct airoha_hw_stats stats;
};

struct airoha_gdm_port {
	struct airoha_gdm_dev *devs[AIROHA_MAX_NUM_GDM_DEVS];
	int id;
	int users;

	/* Poll shared GDM counters while at least one netdev is open. */
	struct delayed_work stats_work;
	unsigned int stats_users;

	/* protect concurrent hw_stats accesses */
	spinlock_t stats_lock;

	struct metadata_dst *dsa_meta[AIROHA_MAX_DSA_PORTS];
};

#define AIROHA_RXD4_PPE_CPU_REASON		GENMASK(20, 16)
#define AIROHA_RXD4_FOE_ENTRY			GENMASK(15, 0)
#define EN7523_AIROHA_RXD4_FOE_ENTRY_INVALID	0x7fff
#define AN7581_AIROHA_RXD4_FOE_ENTRY_INVALID	0xffff

struct airoha_ppe_lro_entry {
	struct airoha_foe_entry entry;
	u16 hash;
	bool valid;
};

#define AIROHA_PPE_CPU_REASON_NO_FLOW			0x07
#define AIROHA_PPE_CPU_REASON_HIT_UNBIND		0x0e
#define AIROHA_PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED	0x0f
#define AIROHA_PPE_CPU_REASON_KEEPALIVE_DUP_OLD_HDR	0x15

struct airoha_ppe_v1 {
	/* Bridged IP traffic binds dynamically as L3 subflows under @l2_flows. */
	struct hlist_head l2_flows;
	u32 l2_subflows;
	u32 l2_subflow_full;
	u32 l2_lookups;
	u32 l2_misses;
	u32 rx_multicast_skip;
	u32 rx_keepalive;
};

struct airoha_ppe {
	struct airoha_ppe_dev dev;
	struct airoha_eth *eth;

	void *foe;
	dma_addr_t foe_dma;

	struct list_head block_cb_list;

	struct rhashtable l2_flows;
	struct hlist_head pending_flows;

	struct hlist_head *foe_flow;
	u16 *foe_check_time;

	struct airoha_foe_stats *foe_stats;
	dma_addr_t foe_stats_dma;
	bool offload_setup_done;

	/* Protected by ppe_lock; one TCP connection per LRO queue. */
	struct airoha_ppe_lro_entry
		lro[AIROHA_MAX_NUM_QDMA][EN7523_AIROHA_MAX_NUM_LRO_QUEUES];

	struct airoha_ppe_v1 v1;

	struct dentry *debugfs_dir;
};

struct airoha_eth_soc_data {
	u32 version;
	const char * const *xsi_rsts_names;
	int num_xsi_rsts;
	int num_ppe;
	u16 tx_ring;
	u16 rx_ring;
	u8 tx_irq;
	u8 irq_banks;
	u8 max_gdm_ports;
	u32 fe_irq_mask;
	u32 ppe_stats_entries;
	u32 ppe_sram_entries;
	u32 ppe_dram_entries;
	enum airoha_foe_version foe_version;
	struct {
		int (*get_sport)(struct airoha_gdm_port *port, int nbq);
		u32 (*get_vip_port)(struct airoha_gdm_port *port, int nbq);
		int (*get_dev_from_sport)(struct airoha_eth *eth, u32 sport,
					  u16 *port, u16 *dev);
	} ops;
};

struct airoha_tso;

struct airoha_eth {
	struct device *dev;

	const struct airoha_eth_soc_data *soc;

	unsigned long state;
	void __iomem *fe_regs;
	void __iomem *gdmp_regs;

	struct airoha_npu __rcu *npu;

	struct airoha_ppe *ppe;
	struct rhashtable flow_table;

	struct reset_control_bulk_data rsts[AIROHA_MAX_NUM_RSTS];
	struct reset_control_bulk_data *xsi_rsts;

	struct net_device *napi_dev;
	struct airoha_tso *tso;
	int fe_irq;
	u32 fe_irq_mask;
	atomic64_t fe_irq_stats[32];

	struct airoha_qdma qdma[AIROHA_MAX_NUM_QDMA];
	struct airoha_gdm_port **ports;
};

u32 airoha_rr(void __iomem *base, u32 offset);
void airoha_wr(void __iomem *base, u32 offset, u32 val);
u32 airoha_rmw(void __iomem *base, u32 offset, u32 mask, u32 val);

#define airoha_fe_rr(eth, offset)				\
	airoha_rr((eth)->fe_regs, (offset))
#define airoha_fe_wr(eth, offset, val)				\
	airoha_wr((eth)->fe_regs, (offset), (val))
#define airoha_fe_rmw(eth, offset, mask, val)			\
	airoha_rmw((eth)->fe_regs, (offset), (mask), (val))
#define airoha_fe_set(eth, offset, val)				\
	airoha_rmw((eth)->fe_regs, (offset), 0, (val))
#define airoha_fe_clear(eth, offset, val)			\
	airoha_rmw((eth)->fe_regs, (offset), (val), 0)
#define airoha_fe_get(eth, offset, mask)			\
	FIELD_GET((mask), airoha_fe_rr((eth), (offset)))

#define airoha_qdma_rr(qdma, offset)				\
	airoha_rr((qdma)->regs, (offset))
#define airoha_qdma_wr(qdma, offset, val)			\
	airoha_wr((qdma)->regs, (offset), (val))
#define airoha_qdma_rmw(qdma, offset, mask, val)		\
	airoha_rmw((qdma)->regs, (offset), (mask), (val))
#define airoha_qdma_set(qdma, offset, val)			\
	airoha_rmw((qdma)->regs, (offset), 0, (val))
#define airoha_qdma_clear(qdma, offset, val)			\
	airoha_rmw((qdma)->regs, (offset), (val), 0)
#define airoha_qdma_get(qdma, offset, mask)			\
	FIELD_GET((mask), airoha_qdma_rr((qdma), (offset)))

static inline u16 airoha_qdma_get_txq(struct airoha_qdma *qdma, u16 qid)
{
	return qid % qdma->eth->soc->tx_ring;
}

static inline bool airoha_is_lan_gdm_dev(struct airoha_gdm_dev *dev)
{
	return !test_bit(AIROHA_DEV_F_WAN, &dev->flags);
}

static inline bool airoha_is_7523(const struct airoha_eth *eth)
{
	return eth->soc->version == 0x7523;
}

static inline bool airoha_is_7552(const struct airoha_eth *eth)
{
	return eth->soc->version == 0x7552;
}

static inline bool airoha_is_751627(const struct airoha_eth *eth)
{
	return eth->soc->version == 0x751627;
}

static inline bool airoha_is_7528(const struct airoha_eth *eth)
{
	return eth->soc->version == 0x7528;
}

static inline bool airoha_is_7580(const struct airoha_eth *eth)
{
	return eth->soc->version == 0x7580;
}

static inline bool airoha_is_econet(const struct airoha_eth *eth)
{
	return airoha_is_751627(eth) || airoha_is_7528(eth) ||
	       airoha_is_7580(eth);
}

static inline bool airoha_shared_irq(const struct airoha_eth *eth)
{
	return airoha_is_751627(eth) || airoha_is_7528(eth);
}

static inline bool airoha_is_en7580_xsi(struct airoha_gdm_dev *dev)
{
	return airoha_is_7580(dev->eth) &&
	       dev->port->id == AIROHA_GDM3_IDX &&
	       !netdev_uses_dsa(netdev_from_priv(dev));
}

static inline bool airoha_is_7581(const struct airoha_eth *eth)
{
	return eth->soc->version == 0x7581;
}

static inline bool airoha_is_7583(const struct airoha_eth *eth)
{
	return eth->soc->version == 0x7583;
}

static inline bool airoha_has_lro(const struct airoha_eth *eth)
{
	return airoha_is_7523(eth) || airoha_is_7552(eth) ||
	       airoha_is_7581(eth) || airoha_is_7583(eth);
}

static inline int airoha_lro_rxq_offset(const struct airoha_eth *eth)
{
	return (airoha_is_7523(eth) || airoha_is_7552(eth)) ? 11 : 24;
}

static inline int airoha_lro_num_rxqs(const struct airoha_eth *eth)
{
	return (airoha_is_7523(eth) || airoha_is_7552(eth)) ?
		EN7523_AIROHA_MAX_NUM_LRO_QUEUES : AIROHA_MAX_NUM_LRO_QUEUES;
}

static inline bool airoha_lro_is_rxq(const struct airoha_eth *eth, int qid)
{
	int off = airoha_lro_rxq_offset(eth);

	return airoha_has_lro(eth) &&
	       qid >= off && qid < off + airoha_lro_num_rxqs(eth);
}

static inline bool airoha_qdma_is_lro_queue(struct airoha_queue *q)
{
	struct airoha_qdma *qdma = q->qdma;
	int qid = q - &qdma->q_rx[0];

	/* EN7523 and AN7552 support four LRO RX queues (11-14). */
	BUILD_BUG_ON(hweight32(EN7523_AIROHA_RXQ_LRO_EN_MASK) >
		     EN7523_AIROHA_MAX_NUM_LRO_QUEUES);

	/* EN7581 SoC supports at most 8 LRO rx queues */
	BUILD_BUG_ON(hweight32(AIROHA_RXQ_LRO_EN_MASK) >
		     AIROHA_MAX_NUM_LRO_QUEUES);

	if (airoha_is_7523(qdma->eth) || airoha_is_7552(qdma->eth))
		return !!(EN7523_AIROHA_RXQ_LRO_EN_MASK & BIT(qid));

	return airoha_lro_is_rxq(qdma->eth, qid);
}

int airoha_get_fe_port(struct airoha_gdm_dev *dev);
void airoha_set_gdm_port_fwd_cfg(struct airoha_eth *eth, u32 addr, u32 val);
bool airoha_is_valid_gdm_dev(struct airoha_eth *eth,
			     struct airoha_gdm_dev *dev);

extern struct mutex flow_offload_mutex;

static inline struct airoha_qdma *
airoha_qdma_deref(struct airoha_gdm_dev *dev)
{
	return rcu_dereference_protected(dev->qdma,
					 lockdep_rtnl_is_held() ||
					 lockdep_is_held(&flow_offload_mutex));
}

void airoha_ppe_set_xmit_frame_size(struct airoha_gdm_dev *dev);
void airoha_ppe_set_cpu_port(struct airoha_gdm_dev *dev, u8 ppe_id, u8 fport);
bool airoha_ppe_is_enabled(struct airoha_eth *eth, int index);
void airoha_ppe_check_skb(struct airoha_ppe_dev *dev, struct sk_buff *skb,
			  u16 hash, bool rx_wlan);
void airoha_ppe_v1_check_skb(struct airoha_ppe *ppe, struct sk_buff *skb,
			     u16 hash, u8 reason);
int airoha_ppe_setup_tc(struct airoha_ppe *ppe, struct net_device *dev,
			enum tc_setup_type type, void *type_data);
int airoha_ppe_setup_tc_block_cb(struct airoha_ppe_dev *dev, void *type_data);
int airoha_ppe_init(struct airoha_eth *eth);
void airoha_ppe_deinit(struct airoha_eth *eth);
void airoha_ppe_init_upd_mem(struct airoha_gdm_dev *dev, const u8 *addr);
u32 airoha_ppe_get_total_num_entries(struct airoha_ppe *ppe);
void airoha_ppe_foe_entry_get_stats(struct airoha_ppe *ppe, u32 hash,
				    struct airoha_foe_stats64 *stats);
void airoha_ppe_lro_flush(struct airoha_eth *eth, unsigned int qdma_id);
void airoha_ppe_check_lro(struct airoha_qdma *qdma, struct sk_buff *skb,
			  u16 hash);

#ifdef CONFIG_DEBUG_FS
struct airoha_ppe_flow_snapshot {
	unsigned long cookie;
	u32 hash;
	enum airoha_flow_entry_type type;
	struct airoha_foe_entry data;
};

int airoha_ppe_debugfs_read_entry(struct airoha_ppe *ppe, u32 index,
				  struct airoha_foe_entry *entry);
int airoha_ppe_debugfs_get_flows(struct airoha_ppe *ppe,
				 struct airoha_ppe_flow_snapshot **snapshot,
				 u32 *count);
int airoha_ppe_debugfs_init(struct airoha_ppe *ppe);
#else
static inline int airoha_ppe_debugfs_init(struct airoha_ppe *ppe)
{
	return 0;
}
#endif

#endif /* AIROHA_ETH_H */
