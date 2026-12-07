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
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/skbuff.h>
#include <linux/types.h>
#include <linux/workqueue.h>
#include <linux/soc/airoha/airoha_offload.h>
#include <net/dsa.h>
#include <net/xpon.h>

/* Common Ethernet/GDM/QDMA definitions. */
struct device;
struct device_node;
struct ethtool_drvinfo;
struct sk_buff;
struct airoha_ppe_dev;
struct airoha_eth;

#define AIROHA_MTK_INVALID_CHANNEL		7
#define AIROHA_MTK_HDR_LEN			4
#define AIROHA_MTK_STAG_PORT_MASK		GENMASK(5, 0)
#define AIROHA_MTK_HDR_XMIT_TAGGED_TPID_8100	1
#define AIROHA_MTK_HDR_XMIT_TAGGED_TPID_88A8	2

#define AIROHA_XPON_DATA_DUMP_LEN		128

#define EN751221_GPON_RX_CHN_MASK		GENMASK(1, 0)
#define EN751221_EPON_RX_CHN_MASK		GENMASK(7, 0)
#define EN751221_EPON_TX_CHN_MASK		(GENMASK(7, 0) | GENMASK(23, 16))
#define EN751221_EPON_HWF_CHN_MASK		GENMASK(7, 0)

/* GDM2 TX channels the vendor channel drop enables while retiring. */
#define GDM2_RETIRE_TX_CHN_MASK			GENMASK(15, 0)

/* GDMA_CHN_RLS_TIMEOUT: milliseconds to wait for one channel release */
#define GDM2_RETIRE_TIMEOUT_MS			10

/* EN751221/EN7528 QDMA GLB_CFG: loop UMAC TX back instead of sending it. */
#define ECONET_GLOBAL_CFG_UMAC_LOOPBACK		BIT(17)

#define EN751221_DSA_SPORT_BASE			8
#define EN751221_DSA_NUM_PORTS			5

#define EN7523_GPON_MAX_FRAME_LEN		2000
#define EN7523_GPON_PSE_BUF_INIT_CHAN_THR	4
#define EN7523_GPON_PSE_BUF_INIT_TOTAL_THR	0xe0
#define EN7523_GPON_PSE_BUF_FEW_CHAN_THR	0x20
#define EN7523_GPON_PSE_BUF_MANY_CHAN_THR	0x08
#define EN7523_GPON_PSE_BUF_CHAN_OVERHEAD	0x10
#define EN7523_GPON_PSE_BUF_FEW_CHAN_MAX	8
#define EN7523_GPON_DBA_RATE_KBPS		0xa00000
#define EN7523_GPON_DBA_CBS_BYTES		0x8000
#define EN7523_GPON_DBA_PBS_BYTES		0xffff

#define AIROHA_XPON_TX_OFFLOAD_FEATURES		(NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM | \
						 NETIF_F_SG | NETIF_F_TSO | NETIF_F_TSO6)

enum airoha_mtk_tag_mode {
	AIROHA_MTK_TAG_IN_SKB,
	AIROHA_MTK_TAG_TO_DESC,
};

/**
 * struct airoha_qdma_skb_meta - common QDMA metadata derived from an skb
 * @mtk_tag: first 16 bits of the MediaTek DSA special tag
 * @port_mask: destination-port bitmap carried by @mtk_tag
 * @channel: first destination port, or AIROHA_MTK_INVALID_CHANNEL
 * @has_mtk_tag: skb belongs to a MediaTek DSA conduit and carries a tag
 *
 * EcoNet and newer Airoha frame engines carry the same logical packet
 * metadata even though their descriptor bit layouts differ. Keep skb
 * classification common and leave raw descriptor encoding to each backend.
 */
struct airoha_qdma_skb_meta {
	u16 mtk_tag;
	u8 port_mask;
	u8 channel;
	bool has_mtk_tag;
};

void airoha_qdma_skb_get_mtk_meta(struct sk_buff *skb,
				  struct net_device *netdev,
				  enum airoha_mtk_tag_mode mode,
				  struct airoha_qdma_skb_meta *meta);

u32 airoha_rr(void __iomem *base, u32 offset);
void airoha_wr(void __iomem *base, u32 offset, u32 val);
u32 airoha_rmw(void __iomem *base, u32 offset, u32 mask, u32 val);

int airoha_eth_set_dma_mask(struct device *dev);
int airoha_eth_get_port_id(struct device *dev, struct device_node *np, u32 min,
			   u32 max, u32 *id);
struct net_device *airoha_eth_alloc_napi_dev(const char *name);
int airoha_eth_init_mac_address(struct device *dev, struct device_node *np,
				struct net_device *netdev);
void airoha_eth_get_drvinfo(struct net_device *netdev,
			    struct ethtool_drvinfo *info);

#define AIROHA_MAX_NUM_GDM_DEVS			3
#define AIROHA_MAX_NUM_QDMA			2
#define AIROHA_MAX_DSA_PORTS			7
#define AIROHA_MAX_NUM_RSTS			3
#define AIROHA_MAX_MTU				9220
#define AIROHA_MAX_RX_SIZE			16128
#define AIROHA_MAX_PACKET_SIZE			2048
#define AIROHA_NUM_QOS_CHANNELS			4
#define AIROHA_NUM_QOS_QUEUES			8
#define AIROHA_NUM_NETDEV_TX_RINGS(_soc)	(_soc->tx_ring + AIROHA_NUM_QOS_CHANNELS)
#define AIROHA_FE_MC_MAX_VLAN_TABLE		64
#define AIROHA_FE_MC_MAX_VLAN_PORT		16
#define AIROHA_NUM_TX_IRQ			2
/* Scatter RX requires a word-aligned DMA payload without a two-byte offset. */
#define AIROHA_RX_HEADROOM			NET_SKB_PAD
#define AIROHA_RX_LEN(_n)			((_n) - AIROHA_RX_HEADROOM)
/*
 * Software classification rules rather than a hardware table: one entry per
 * UNI and priority combination, all of which can share a single GEM port and
 * T-CONT. An OLT mapping eight priorities across several UNIs, plus a virtual
 * Ethernet interface point, needs far more than the thirty-two this started with.
 */
#define AIROHA_XPON_MAX_SERVICES		256
#define AIROHA_XPON_SVC_MAX_COOKIES		8
#define HW_DSCP_NUM				2048
#define IRQ_QUEUE_LEN(_n)			((_n) ? 1024 : 2048)
#define TX_DSCP_NUM(_n)     \
	((_n) == 0 ? 1536 : \
	 (_n) == 1 ? 128 :  \
	 (_n) == 2 ? 128 :  \
	 (_n) == 3 ? 128 :  \
	 (_n) == 4 ? 128 :  \
	 (_n) == 5 ? 128 :  \
	 (_n) == 6 ? 1024 : \
	 (_n) == 7 ? 4096 : \
		     1024)
#define RX_DSCP_NUM(_n)      \
	((_n) == 0  ? 512 :  \
	 (_n) == 1  ? 1024 : \
	 (_n) == 2  ? 128 :  \
	 (_n) == 3  ? 16 :   \
	 (_n) == 4  ? 16 :   \
	 (_n) == 5  ? 8 :    \
	 (_n) == 6  ? 8 :    \
	 (_n) == 7  ? 16 :   \
	 (_n) == 8  ? 16 :   \
	 (_n) == 9  ? 16 :   \
	 (_n) == 10 ? 16 :   \
	 (_n) == 11 ? 128 :  \
	 (_n) == 12 ? 16 :   \
	 (_n) == 13 ? 16 :   \
	 (_n) == 14 ? 16 :   \
	 (_n) == 15 ? 128 :  \
		      16)

#define AIROHA_LRO_PAGE_ORDER			get_order(SZ_16K)
#define EN7523_AIROHA_LRO_PAGE_ORDER		4
#define AIROHA_MAX_NUM_LRO_QUEUES		8
#define EN7523_AIROHA_MAX_NUM_LRO_QUEUES	4
#define AIROHA_RXQ_LRO_EN_MASK			GENMASK(31, 24)
#define EN7523_AIROHA_RXQ_LRO_EN_MASK		GENMASK(14, 11)
#define AIROHA_RXQ_LRO_MAX_AGG_COUNT		64
#define EN7523_AIROHA_RXQ_LRO_MAX_AGG_COUNT	30
#define EN7523_AIROHA_RXQ_LRO_MAX_AGG_SIZE	44000
#define AIROHA_RXQ_LRO_MAX_AGG_TIME		100
#define AIROHA_RXQ_LRO_MAX_AGE_TIME		2000 /* 1ms */

#define AIROHA_ETH_HW_FEATURES			(NETIF_F_IP_CSUM | NETIF_F_RXCSUM | NETIF_F_IPV6_CSUM)
#define AIROHA_QDMA_TSO_HW_FEATURES		(NETIF_F_SG | NETIF_F_TSO | NETIF_F_TSO6)
#define AIROHA_HW_FEATURES			(AIROHA_ETH_HW_FEATURES | AIROHA_QDMA_TSO_HW_FEATURES | NETIF_F_HW_TC)

#define PSE_RSV_PAGES				128
#define PSE_QUEUE_RSV_PAGES			64

#define QDMA_METER_IDX(_n)			((_n) & 0xff)
#define QDMA_METER_GROUP(_n)			(((_n) >> 8) & 0x3)

#define AIROHA_FOE_ENTRY_SIZE			80
#define AIROHA_FOE_ENTRY_WORDS			(AIROHA_FOE_ENTRY_SIZE / sizeof(u32))
#define PPE_RAM_NUM_ENTRIES_SHIFT(_n)		((_n) == 512 ? 7 : __ffs((_n) >> 10))

/* for en7580, en7523, an7581, an7583 and an7552 */
#define OFFLOAD_FAST_TXRING_IDX			7
/* for en751627 and en7528 */
#define EN751627_OFFLOAD_FAST_TXRING_IDX		0

enum {
	QDMA_INT_REG_IDX0,
	QDMA_INT_REG_IDX1,
	QDMA_INT_REG_IDX2,
	QDMA_INT_REG_IDX3,
	QDMA_INT_REG_IDX4,
	QDMA_INT_REG_IDX5,
	QDMA_INT_REG_IDX6,
	QDMA_INT_REG_MAX
};

enum {
	HSGMII_LAN_7581_PCIE0_SRCPORT = 0x16,
	HSGMII_LAN_7581_PCIE1_SRCPORT,
	HSGMII_LAN_7581_ETH_SRCPORT,
	HSGMII_LAN_7581_USB_SRCPORT,
};

enum {
	HSGMII_LAN_7583_ETH_SRCPORT = 0x16,
	HSGMII_LAN_7583_PCIE_SRCPORT = 0x18,
	HSGMII_LAN_7583_USB_SRCPORT,
};

enum {
	HSGMII_LAN_7523_PCIE0_SRCPORT = 0x16,
	HSGMII_LAN_7523_PCIE1_SRCPORT,
	HSGMII_LAN_7523_USB_SRCPORT,
	HSGMII_LAN_7523_ETH_SRCPORT = 0xffff,
};

enum {
	XSI_PCIE0_VIP_PORT_MASK = BIT(22),
	XSI_PCIE1_VIP_PORT_MASK = BIT(23),
	XSI_USB_VIP_PORT_MASK = BIT(25),
	XSI_ETH_VIP_PORT_MASK = BIT(24),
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

#define MIN_TOKEN_SIZE 4096
#define MAX_TOKEN_SIZE_OFFSET 17
#define TRTCM_TOKEN_RATE_MASK GENMASK(23, 6)
#define TRTCM_TOKEN_RATE_FRACTION_MASK GENMASK(5, 0)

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

	/* Protect concurrent queue accesses. RX is owned by NAPI. */
	spinlock_t lock;
	struct airoha_queue_entry *entry;
	union {
		struct airoha_qdma_desc *desc;
		struct desc *legacy_desc;
	};
	int ndesc;
	int buf_size;
	int queued;
	struct list_head tx_list;

	struct napi_struct napi;
	struct page_pool *page_pool;

	union {
		struct {
			u16 head;
			u16 tail;
			int free_thr;
			bool txq_stopped;
			bool flushing;
			struct sk_buff *skb;
			__le32 rx_ctrl;
			__le32 rx_msg[4];
		};
		struct {
			u8 ring;
			bool txq_stopped;
			/* Last RX descriptor returned to DMA, and next to consume. */
			u16 cpu_i;
			u16 next_i;
			struct net_device *stopped_dev;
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

enum {
	AIROHA_FOE_STATE_INVALID,
	AIROHA_FOE_STATE_UNBIND,
	AIROHA_FOE_STATE_BIND,
	AIROHA_FOE_STATE_FIN
};

enum airoha_foe_format {
	AIROHA_FOE_FORMAT_V1,
	AIROHA_FOE_FORMAT_V2,
	AIROHA_FOE_FORMAT_V2_TUNNEL,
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

/* FoE hardware words use the same bit numbering on big and little endian
 * CPUs.  Keep mixed-width fields encoded as u32 words instead of relying on
 * C bitfield or u16 member layout.
 */
#define AIROHA_FOE_WORD_IB1			0
#define AIROHA_FOE_PORTS_SPORT			GENMASK(31, 16)
#define AIROHA_FOE_PORTS_DPORT			GENMASK(15, 0)
#define AIROHA_FOE_L2_ETYPE			GENMASK(31, 16)
#define AIROHA_FOE_L2_VLAN1			GENMASK(15, 0)
#define AIROHA_FOE_L2_DMAC_LO			GENMASK(31, 16)
#define AIROHA_FOE_L2_VLAN2			GENMASK(15, 0)
#define AIROHA_FOE_L2_SMAC_LO			GENMASK(31, 16)
#define AIROHA_FOE_L2_PPPOE_ID			GENMASK(15, 0)

/* FoE v1: EN751221 and EN7528. */
#define AIROHA_FOE_V1_INVALID_HASH		0xffff
#define AIROHA_FOE_V1_FP_QDMA_LAN		3
#define AIROHA_FOE_V1_FP_QDMA_HW		6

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
#define AIROHA_FOE_V1_IB1_BIND_VPM		GENMASK(21, 20)
#define AIROHA_FOE_V1_IB2_PCP			BIT(9)
#define AIROHA_FOE_V1_IB2_MULTICAST		BIT(8)
#define AIROHA_FOE_V1_IB2_PORT_MG		GENMASK(17, 12)
#define AIROHA_FOE_V1_IB2_PORT_AG		GENMASK(23, 18)

#define AIROHA_FOE_V1_ACTDP			GENMASK(31, 24)
#define AIROHA_FOE_V1_SHAPER_ID			GENMASK(23, 16)
#define AIROHA_FOE_V1_CHANNEL			GENMASK(15, 8)

#define AIROHA_FOE_MAC_SMAC_ID			GENMASK(20, 16)
#define AIROHA_FOE_MAC_PPPOE_ID			GENMASK(15, 0)

#define AIROHA_FOE_MAC_WDMA_QOS			GENMASK(15, 12)
#define AIROHA_FOE_MAC_WDMA_BAND		BIT(11)
#define AIROHA_FOE_MAC_WDMA_WCID		GENMASK(10, 0)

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

	u32 data;

	u32 ib2;

	struct airoha_foe_mac_info_common l2;
};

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

struct airoha_foe_stats {
	u32 bytes;
	u32 packets;
};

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
			u8 prio;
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

/* Logical VLAN path before the OMCI treatment, retained across relearning. */
struct airoha_ppe_vlan_path {
	bool ingress_xpon;
	bool egress_xpon;
	bool match_tagged;
	bool logical_vlan_pop;
	bool output_tagged;
	bool bridge_preserve;
	bool output_dsa;
	u16 match_tci;
	u16 match_mask;
	__be16 match_tpid;
	u16 output_tci;
	__be16 output_tpid;
	u16 ingress_gem;
	u16 egress_gem;
	int ingress_vlan_ifindex;
	int ingress_lower_ifindex;
};

struct airoha_ppe_v1_flow_diag {
	u32 tuple_hits;
	u32 vlan_rejects;
	u32 slot_busy;
	u32 prepare_failed;
	u32 binds;
	u16 gem;
	u16 hash;
	u16 tci;
	__be16 tpid;
	int tags;
	u8 reason;
};

struct airoha_flow_table_entry {
	union {
		struct hlist_node list; /* PPE L3 flow entry */
		struct {
			struct rhash_head l2_node; /* L2 flow entry */
			struct hlist_head l2_flows; /* PPE L2 subflows list */
		};
	};

	struct hlist_node l2_subflow_node; /* PPE L2 subflow entry */
	u32 hash;

	struct airoha_foe_stats64 stats;
	struct airoha_ppe_vlan_path vlan_path;
	enum airoha_flow_entry_type type;

	struct rhash_head node;
	unsigned long cookie;

	/* FoE v1 binds a software flow to a hardware-created hash bucket on
	 * RX. The same flow object is kept in the global cookie table; this
	 * list and tuple are only used by the v1 bind-on-RX backend.
	 */
	struct list_head v1_list;
	struct airoha_ppe_v1_flow_diag v1_diag;
	/* v1: last real activity (RX bind or hardware BIND timestamp). */
	unsigned long v1_lastused;
	/* v1: the flow block this flow was offloaded through. */
	const void *v1_owner;
	/* v1: never bind again after the output path became invalid. */
	bool v1_dead;
	/* v1: GPON ingress GEM recorded at bind, or AIROHA_PPE_RX_GEM_NONE. */
	u16 v1_ingress_gem;
	/* v1: hold an endpoint and its immutable offload binding snapshot. */
	struct net_device *v1_xpon_dev;
	struct xpon_endpoint_config v1_xpon_config;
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
	/*
	 * v1 L2 bridge flow (FLOW_TYPE_L2): MAC/VLAN key, with the output in
	 * @data. Bridged IP traffic is bound as L3 subflows that point back
	 * to it through @v1_parent.
	 */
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
#define RX_IRQ_BANK_PIN_MASK(_n)               \
	(((_n) == 3) ? RX_IRQ3_BANK_PIN_MASK : \
	 ((_n) == 2) ? RX_IRQ2_BANK_PIN_MASK : \
	 ((_n) == 1) ? RX_IRQ1_BANK_PIN_MASK : \
		       RX_IRQ0_BANK_PIN_MASK)

struct airoha_irq_bank {
	struct airoha_qdma *qdma;

	/* protect concurrent irqmask accesses */
	spinlock_t irq_lock;
	u32 irqmask[QDMA_INT_REG_MAX];
	u32 __iomem *mask_reg[QDMA_INT_REG_MAX];
	u32 __iomem *status_reg[QDMA_INT_REG_MAX];
	int irq;
};

#define EN751221_SLM_BASE			0x1fa60000
#define EN751221_SLM_REG_SIZE			SZ_256
#define EN751221_SLM_HWF_VIRT_BASE		0x1b800000
#define EN751221_SLM_PHYS_SIZE			SZ_4M
#define EN751221_SLM_MAX_DRAM_SIZE		SZ_256M
#define EN751221_SLM_SECTOR_SIZE		SZ_256
#define EN751221_SLM_GLO_CFG_BYPASS		BIT(0)
#define EN751221_SLM_EN_ENABLE			BIT(0)
#define EN751221_SLM_EN_ACTIVE			BIT(1)

#define EN751627_QDMA_INT_STATUS1_OFFSET		0x700
#define EN751627_QDMA_INT_STATUS2_OFFSET		0x704
#define EN751627_QDMA_INT_ENABLE_BASE		0x704
#define EN751627_QDMA_INT_ENABLE_STRIDE		0x0c

struct en751221_slm_regs {
	u32 glo_cfg;
	u32 enable;
	u32 reserved_08[2];
	u32 virt_base;
	u32 virt_size;
	u32 phys_base;
	u32 phys_size;
	u32 free_min_cnt;
	u32 free_cur_cnt;
	u32 free_threshold;
	u32 reserved_2c;
	u32 api_cmd;
	u32 api_base;
	u32 api_rd_addr;
	u32 reserved_3c;
	u32 int_status;
	u32 int_mask;
	u32 bus_rd_null_addr;
	u32 reserved_4c;
	u32 drop_cmd;
	u32 drop_addr;
	u32 drop_cnt;
};

/**
 * struct airoha_qdma_slm - EN751221-family SLM state
 * @regs: SLM control-register window
 * @dma_addr: DMA address of the reserved backing memory
 * @buf_size: size of the backing memory
 * @enabled: SLM translation is active
 *
 * SLM only exists on the MIPS EcoNet QDMA generations.  Keep it attached to
 * the common QDMA object rather than exposing a second QDMA implementation.
 */
struct airoha_qdma_slm {
	struct en751221_slm_regs __iomem *regs;
	dma_addr_t dma_addr;
	size_t buf_size;
	bool enabled;
};

struct airoha_qdma {
	struct airoha_eth *eth;
	void __iomem *regs;
	u8 id;
	u8 num_channels;

	int users;

	struct airoha_irq_bank *irq_banks;

	struct airoha_tx_irq_queue q_tx_irq[AIROHA_NUM_TX_IRQ];

	struct airoha_queue *q_tx;
	struct airoha_queue *q_rx;

	DECLARE_BITMAP(qos_channel_map, AIROHA_NUM_QOS_CHANNELS);

	/* Legacy DMA start/stop serialization. */
	struct mutex legacy_lock;
	struct reserved_mem *fwd_mem;
	int num_fwd_descs;
	u32 fwd_buf_size;
	struct airoha_qdma_slm slm;
};

enum airoha_dev_flags {
	AIROHA_DEV_F_WAN,
	AIROHA_DEV_F_TX_QOS,
	AIROHA_DEV_F_XPON_MANAGED,
	AIROHA_DEV_F_XDSL_MANAGED,
};

#define airoha_is_wan_managed(_dev) \
	(test_bit(AIROHA_DEV_F_XPON_MANAGED, &(_dev)->flags) || \
	 test_bit(AIROHA_DEV_F_XDSL_MANAGED, &(_dev)->flags))

#define AIROHA_XPON_OAM_RX_F_MIC_PRESENT	BIT(0)
#define AIROHA_XPON_OAM_RX_F_MIC_VALID		BIT(1)
#define AIROHA_XPON_OAM_RX_F_CRC_ERROR		BIT(2)

/* Internal Ethernet/PPE mode & VLAN offload descriptors driven by net/xpon */
enum xpon_mode {
	XPON_MODE_NONE = XPON_TECH_UNSPEC,
	XPON_MODE_GPON = XPON_TECH_GPON,
	XPON_MODE_EPON = XPON_TECH_EPON,
	XPON_MODE_XGPON = XPON_TECH_XGPON,
	XPON_MODE_XGSPON = XPON_TECH_XGSPON,
	XPON_MODE_XEPON = XPON_TECH_XEPON,
	XPON_MODE_NGPON2 = XPON_TECH_NGPON2,
};

enum {
	XPON_VLAN_SINGLE_TAG = 0,
	XPON_VLAN_DOUBLE_TAG = 1,
	XPON_VLAN_UNTAGGED = 2,
};

struct xpon_vlan_rule {
	__be16 tpid;
	__be16 new_tpid;
	u16 tci;
	u16 tci_mask;
	u16 new_tci;
	u16 new_tci_mask;
	__be16 inner_tpid;
	u16 inner_tci;
	u16 inner_tci_mask;
	u8 tag_mode;
	bool drop;
};

struct xpon_vlan_config {
	u32 cookie;
	u16 port_id;
	u16 wire_id;
	u16 priority;
	struct xpon_vlan_rule upstream;
	struct xpon_vlan_rule downstream;
	bool downstream_valid;
};

struct airoha_xpon_oam_handler {
	bool (*rx)(void *priv, struct sk_buff *skb, u8 channel, u16 gem_port_id,
		   u32 flags);
	void *priv;
};

/**
 * struct airoha_xpon_link_ops - xPON netdev lifecycle notifications
 * @start: notify the provider that the data netdev has been opened
 * @stop: notify the provider that the data netdev is being closed
 *
 * These callbacks control netdev-facing state only. Protocol control planes
 * such as OMCI acquire the shared GDM2/QDMA transport separately.
 */
struct airoha_xpon_link_ops {
	int (*start)(void *priv);
	void (*stop)(void *priv);
	/* EcoNet routes the GPON/EPON MAC interrupt through
	 * QDMA1 instead of exposing a dedicated platform IRQ.  Providers that
	 * need that path publish the hard-IRQ callback here.
	 */
	void (*mac_irq)(void *priv);
	/* Consumes a complete Ethernet frame only on a matching PON endpoint. */
	bool (*data_rx)(void *priv, struct sk_buff *skb, u8 channel,
			u16 wire_id);
};

/**
 * struct airoha_xpon_link_state - xPON link state exposed by GDM2
 * @mode: active xPON protocol
 * @valid: true after the provider has published its first state
 * @link: true when the protocol is operational
 * @speed: ethtool-compatible nominal downstream speed
 * @duplex: ethtool duplex mode
 * @autoneg: ethtool autonegotiation mode
 * @port: ethtool port type
 * @rx_line_rate_bps: exact downstream line rate in bits per second
 * @tx_line_rate_bps: exact upstream line rate in bits per second
 *
 * GPON has asymmetric line rates, while ethtool exposes a single speed.
 * Keep the exact rates in the provider snapshot and use @speed for the
 * conventional netdev representation.
 */
struct airoha_xpon_link_state {
	enum xpon_mode mode;
	bool valid;
	bool link;
	u32 speed;
	u8 duplex;
	u8 autoneg;
	u8 port;
	u64 rx_line_rate_bps;
	u64 tx_line_rate_bps;
};

/**
 * struct airoha_xdsl_link_ops - xDSL netdev lifecycle notifications
 * @start: start the PTM frontend when the data netdev is opened
 * @stop: stop the PTM frontend when the data netdev is closed
 */
struct airoha_xdsl_link_ops {
	int (*start)(void *priv);
	void (*stop)(void *priv);
};

/**
 * struct airoha_xdsl_link_state - xDSL link state exposed by GDM2
 * @valid: true after the frontend has published its first state
 * @link: true while the line is in showtime and PTM is enabled
 * @speed: ethtool-compatible nominal downstream speed
 * @duplex: ethtool duplex mode
 * @autoneg: ethtool autonegotiation mode
 * @port: ethtool port type
 * @rx_line_rate_bps: exact downstream line rate in bits per second
 * @tx_line_rate_bps: exact upstream line rate in bits per second
 */
struct airoha_xdsl_link_state {
	bool valid;
	bool link;
	u32 speed;
	u8 duplex;
	u8 autoneg;
	u8 port;
	u64 rx_line_rate_bps;
	u64 tx_line_rate_bps;
};

struct airoha_xpon_service_cfg {
	u32 cookie;
	u16 gem_port_id;
	u16 vlan_id;
	u8 tcont;
	u8 queue;
	u8 pcp;
	bool vlan_valid;
	bool pcp_valid;
	bool default_service;
	bool valid;
	/* ME 78 rule: no GEM path, only the tag for untagged frames */
	u16 tag_tci;
	bool tag_untagged;
	bool strip_downstream;
};

struct airoha_xpon_service_table {
	struct airoha_xpon_service_cfg rules[AIROHA_XPON_MAX_SERVICES];
	u32 cookies[AIROHA_XPON_MAX_SERVICES][AIROHA_XPON_SVC_MAX_COOKIES];
	u8 ncookies[AIROHA_XPON_MAX_SERVICES];
};

struct airoha_xpon_vlan_table {
	struct xpon_vlan_config rules[AIROHA_XPON_MAX_SERVICES];
	u16 count;
};

/* Saved tag and checksum state for a NETDEV_TX_BUSY retry. */
struct airoha_xpon_vlan_undo {
	struct xpon_vlan_rule rule;
	__be16 protocol;
	__wsum csum;
	u8 ip_summed;
	bool accelerated;
};

struct airoha_xpon_vlan_packet {
	__be16 tpid[2];
	u16 tci[2];
	u8 tags;
};

int airoha_xpon_vlan_lookup_tags(const struct airoha_xpon_vlan_table *table,
				 const struct airoha_xpon_vlan_packet *packet,
				 u16 wire_id, bool downstream,
				 struct xpon_vlan_config *config);
int airoha_xpon_vlan_validate(const struct xpon_vlan_config *configs, size_t count);
int airoha_xpon_vlan_select(const struct airoha_xpon_vlan_table *table,
			    struct sk_buff *skb, u16 wire_id, bool downstream,
			    struct xpon_vlan_config *config);
int airoha_xpon_vlan_lookup(const struct airoha_xpon_vlan_table *table,
			    __be16 tpid, u16 tci, u16 wire_id, bool downstream,
			    struct xpon_vlan_config *config);
int airoha_xpon_vlan_apply(struct sk_buff *skb, const struct xpon_vlan_rule *rule,
			   struct airoha_xpon_vlan_undo *undo);
int airoha_xpon_vlan_restore(struct sk_buff *skb,
			     const struct airoha_xpon_vlan_undo *undo);

/* Caller serializes access to the classifier table. */
const struct airoha_xpon_service_cfg *
airoha_xpon_match_service(const struct airoha_xpon_service_table *table,
			  bool vlan_valid, u16 vlan_id, bool pcp_valid, u8 pcp);
int airoha_xpon_find_cookie(const struct airoha_xpon_service_table *table,
			    u32 cookie);
void airoha_xpon_forget_cookie(struct airoha_xpon_service_table *table,
			       u32 cookie);
int airoha_xpon_store_service(struct airoha_xpon_service_table *table,
			      const struct airoha_xpon_service_cfg *cfg);

netdev_tx_t airoha_eth_xmit_xpon_data(struct net_device *dev,
				      struct sk_buff *skb, u8 channel,
				      u16 gem_port_id, u8 queue);

struct airoha_xpon_tx_info {
	u16 gem_port_id;
	u8 tcont;
	u8 queue;
	u8 mic_idx;
	bool oam;
	/* insert @tag_tci before transmitting (ME 78) */
	u16 tag_tci;
	bool tag;
};

static inline bool airoha_xpon_mode_is_itu(enum xpon_mode mode)
{
	return mode == XPON_MODE_GPON || mode == XPON_MODE_XGPON ||
	       mode == XPON_MODE_XGSPON || mode == XPON_MODE_NGPON2;
}

static inline bool airoha_xpon_mode_is_ieee(enum xpon_mode mode)
{
	return mode == XPON_MODE_EPON || mode == XPON_MODE_XEPON;
}

enum airoha_gdm_frontend {
	AIROHA_GDM_FRONTEND_ETHERNET = 1,
	AIROHA_GDM_FRONTEND_PON,
	AIROHA_GDM_FRONTEND_XDSL,
};

struct airoha_gdm_dev {
	struct airoha_qdma __rcu *qdma;
	struct airoha_gdm_port *port;
	struct airoha_eth *eth;

	struct phylink *phylink;
	struct phylink_config phylink_config;
	bool phylink_started;

	spinlock_t reg_lock;
	/* QDMA and TSO v2 can complete the same netdev queue concurrently. */
	spinlock_t tx_complete_lock;
	bool g2_stats;
	u8 fport;

	DECLARE_BITMAP(qos_sq_bmap, AIROHA_NUM_QOS_CHANNELS);
	struct {
		u32 cpu_tx_packets;
		u32 fwd_tx_packets;
	} qos_stats[AIROHA_NUM_QOS_CHANNELS];

	unsigned long flags;
	int nbq;
	enum airoha_gdm_frontend frontend;

	struct airoha_hw_stats stats;

	struct airoha_xpon_oam_handler __rcu *xpon_oam;
	atomic64_t xpon_oam_rx_packets;
	atomic64_t xpon_oam_rx_bytes;
	atomic64_t xpon_oam_rx_delivered;
	atomic64_t xpon_oam_rx_dropped;
	atomic64_t xpon_oam_rx_no_handler;

	/* Serializes xPON registration, netdev notifications and control-plane IO. */
	struct mutex xpon_lock;
	struct xpon_netdev_link *xpon_netlink;
	void (*xpon_mac_irq)(void *priv);
	void *xpon_mac_irq_priv;
	enum xpon_mode xpon_mac_irq_mode;
	const struct airoha_xpon_link_ops *xpon_ops;
	void *xpon_priv;
	enum xpon_mode xpon_mode;
	/* EN7580/AN758x QDMA TXQ close registers are write-only.  One u32
	 * holds the queue-close bits for four channels (8 queues each).
	 */
	spinlock_t xpon_txq_lock;
	u32 xpon_txq_disabled[8];
	/* WAN transmits refused while the GDM2 channels are retired */
	bool xpon_tx_stopped;
	bool xpon_started;
	bool xpon_control_started;
	/* Protects the xPON state consumed by netdev and ethtool callbacks. */
	spinlock_t xpon_state_lock;
	struct airoha_xpon_link_state xpon_link;

	/* Serializes xDSL registration and netdev lifecycle notifications. */
	struct mutex xdsl_lock;
	const struct airoha_xdsl_link_ops *xdsl_ops;
	void *xdsl_priv;
	bool xdsl_started;
	/* Protects the xDSL state consumed by netdev and ethtool callbacks. */
	spinlock_t xdsl_state_lock;
	struct airoha_xdsl_link_state xdsl_link;

	/* Protects GPON GEM/T-CONT service classification. */
	spinlock_t xpon_service_lock;
	struct airoha_xpon_service_table xpon_services;
	struct airoha_xpon_vlan_table xpon_vlans;
	/* ME 78: tag for untagged upstream frames, VID to strip downstream */
	u16 xpon_tag_tci;
	u16 xpon_strip_vid;
};

struct airoha_gdm_dev *airoha_gdm_from_netdev(struct net_device *netdev);

struct airoha_gdm_port {
	struct airoha_gdm_dev *devs[AIROHA_MAX_NUM_GDM_DEVS];
	int id;
	int users;

	/* Poll shared GDM counters while at least one netdev is open. */
	struct delayed_work stats_work;
	unsigned int stats_users;

	/* protect concurrent hw_stats and frag register accesses */
	spinlock_t lock;

	struct metadata_dst *dsa_meta[AIROHA_MAX_DSA_PORTS];
};

#define AIROHA_RXD4_PPE_CPU_REASON			GENMASK(20, 16)
#define AIROHA_RXD4_FOE_ENTRY				GENMASK(15, 0)
#define AN7581_AIROHA_RXD4_FOE_ENTRY_INVALID		0xffff
#define EN7523_AIROHA_RXD4_FOE_ENTRY_INVALID		0x7fff

#define AIROHA_PPE_CPU_REASON_FOE_UNHIT			0x0d
#define AIROHA_PPE_CPU_REASON_HIT_UNBIND		0x0e
#define AIROHA_PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED	0x0f
#define AIROHA_PPE_CPU_REASON_KEEPALIVE_DUP_OLD_HDR	0x15

struct airoha_ppe_host_ops {
	int (*get_fe_port)(struct airoha_gdm_dev *dev);
	bool (*is_valid_gdm_dev)(struct airoha_eth *eth,
				 struct airoha_gdm_dev *dev);
	int (*xpon_get_tx_info)(struct net_device *netdev, bool vlan_valid,
				u16 vlan_id, bool pcp_valid, u8 pcp,
				struct airoha_xpon_tx_info *info);
	struct airoha_npu *(*npu_get)(struct airoha_eth *eth);
	void (*npu_put)(struct airoha_npu *npu);
	int (*npu_ppe_init)(struct airoha_npu *npu);
	int (*npu_ppe_deinit)(struct airoha_npu *npu);
	int (*npu_foe_commit)(struct airoha_npu *npu, dma_addr_t addr,
			      u32 size, u32 hash, bool ppe2);
	int (*npu_ppe_init_stats)(struct airoha_npu *npu, dma_addr_t addr,
				  u32 num_stats_entries);
	void (*npu_stats_read)(struct airoha_npu *npu, u32 index,
			       struct airoha_foe_stats *stats);
	void (*npu_stats_clear)(struct airoha_npu *npu, u32 index);
};

struct airoha_ppe_common {
	struct airoha_ppe_dev dev;
	struct airoha_eth *eth;

	void *foe;
	dma_addr_t foe_dma;

	struct dentry *debugfs_dir;
};

struct airoha_ppe_v1 {
	/* Protects flow ownership in the hardware-created V1 hash buckets. */
	spinlock_t lock;
	struct list_head flows;
	/* L2 bridge flows; their subflows live in @flows. */
	struct list_head l2_flows;
	u32 l2_subflows;
	u32 l2_subflow_full;
	u32 l2_lookups;
	u32 l2_misses;
	struct notifier_block netdev_nb;
	struct airoha_flow_table_entry **foe_owner;
	bool armed;
	u32 rx_multicast_skip;
	u32 rx_keepalive;
	u32 rx_gem_changed;
	bool diag_enabled;
	/* Indexed by presence of ingress GEM metadata, then CPU reason. */
	atomic_t rx_reason[2][32];
	atomic_t rx_bad_hash[2];
	atomic_t pop_bad_dev;
	atomic_t pop_no_vlan;
	atomic_t pop_no_service;
	atomic_t pop_treatment;
};

struct airoha_ppe_lro_entry {
	struct airoha_foe_entry entry;
	u16 hash;
	bool valid;
};

struct airoha_ppe {
	struct airoha_ppe_common common;

	/* TC block ownership is common; only the v1 backend needs to arm the
	 * engine on first bind and disarm it after the last user.
	 */
	struct list_head block_cb_list;

	struct rhashtable l2_flows;
	struct hlist_head pending_flows;

	struct hlist_head *foe_flow;
	u16 *foe_check_time;

	struct airoha_foe_stats *foe_stats;
	dma_addr_t foe_stats_dma;

	/* Set once CPU-direct PPE offload has been initialized on systems
	 * with no attached NPU, to avoid re-running setup (and re-requesting
	 * the airoha-npu module) on every flow.
	 */
	bool offload_setup_done;

	/* Protected by ppe_lock; one TCP connection per LRO queue. */
	struct airoha_ppe_lro_entry
		lro[AIROHA_MAX_NUM_QDMA][EN7523_AIROHA_MAX_NUM_LRO_QUEUES];

	struct airoha_ppe_v1 v1;
};

enum airoha_ids {
	econet_en751221 = 0x751221,
	econet_en751627 = 0x751627,
	econet_en7528 = 0x7528,
	econet_en7580 = 0x7580,
	airoha_en7523 = 0x7523,
	airoha_en7581 = 0x7581,
	airoha_an7583 = 0x7583,
	airoha_an7552 = 0x7552,
};

struct platform_device;

struct airoha_eth;

enum airoha_mac_addr_mode {
	AIROHA_MAC_ADDR_FE_RANGE,
	AIROHA_MAC_ADDR_GDM_MASK,
};

struct airoha_eth_soc_data {
	enum airoha_ids version;
	enum airoha_mac_addr_mode mac_addr_mode;
	const char *const *xsi_rsts_names;
	int num_xsi_rsts;
	int num_ppe;
	int tx_ring, rx_ring;
	u8 tx_irq_num;
	int irq_banks;
	int max_gdm_ports;
	bool legacy_qdma;
	/* GPON word 0 metadata; word 1 retains the SoC-specific RX layout. */
	bool gpon_metadata;
	bool ppe_datapath;
	u32 fe_irq_mask;
	u32 pse_fq_cfg;
	u32 ppe_stats_entries;
	u32 ppe_sram_entries;
	u32 ppe_dram_entries;
	enum airoha_foe_format foe_format;
	u8 ppe_fport;
	u8 ppe_cpu_fport[AIROHA_MAX_NUM_QDMA];
	struct {
		int (*get_sport)(struct airoha_gdm_port *port, int nbq);
		u32 (*get_vip_port)(struct airoha_gdm_port *port, int nbq);
		int (*get_dev_from_sport)(struct airoha_eth *eth, u32 sport,
					  u16 *port, u16 *dev);
	} ops;
};

struct airoha_tso;

enum airoha_tso_version {
	AIROHA_TSO_NONE,
	AIROHA_TSO_V1,
	AIROHA_TSO_V2,
};

struct airoha_xpon;
struct airoha_xdsl;

struct airoha_eth {
	struct device *dev;

	const struct airoha_eth_soc_data *soc;

	unsigned long state;
	void __iomem *fe_regs;
	void __iomem *gdmp_regs; /* use gdmp to expand pse buffer */

	struct airoha_npu __rcu *npu;

	struct airoha_ppe *ppe;
	struct airoha_ppe_dev *ppe_dev;
	const struct airoha_ppe_host_ops *ppe_host_ops;
	struct rhashtable flow_table;
	/* Pause new xPON binds only while OMCI replaces the VLAN rules. */
	bool xpon_vlan_updating;

	struct reset_control_bulk_data rsts[AIROHA_MAX_NUM_RSTS];
	struct reset_control_bulk_data *xsi_rsts;

	struct net_device *napi_dev;
	struct airoha_tso *tso;
	int fe_irq;
	u32 fe_irq_mask;
	/* Shared FE event counts, indexed by FE_INT_STATUS bit. */
	atomic64_t fe_irq_stats[32];

	struct airoha_qdma qdma[AIROHA_MAX_NUM_QDMA];
	struct airoha_gdm_port **ports;
	struct airoha_xpon *xpon;
	struct airoha_xdsl *xdsl;

	/* retire_all releases each GDM2 channel instead of dropping */
	bool channel_retire;
};

#define airoha_fe_rr(eth, offset) airoha_rr((eth)->fe_regs, (offset))
#define airoha_fe_wr(eth, offset, val) \
	airoha_wr((eth)->fe_regs, (offset), (val))
#define airoha_fe_rmw(eth, offset, mask, val) \
	airoha_rmw((eth)->fe_regs, (offset), (mask), (val))
#define airoha_fe_set(eth, offset, val) \
	airoha_rmw((eth)->fe_regs, (offset), 0, (val))
#define airoha_fe_clear(eth, offset, val) \
	airoha_rmw((eth)->fe_regs, (offset), (val), 0)
#define airoha_fe_get(eth, offset, mask) \
	FIELD_GET((mask), airoha_fe_rr((eth), (offset)))

#define airoha_qdma_rr(qdma, offset) airoha_rr((qdma)->regs, (offset))
#define airoha_qdma_wr(qdma, offset, val) \
	airoha_wr((qdma)->regs, (offset), (val))
#define airoha_qdma_rmw(qdma, offset, mask, val) \
	airoha_rmw((qdma)->regs, (offset), (mask), (val))
#define airoha_qdma_set(qdma, offset, val) \
	airoha_rmw((qdma)->regs, (offset), 0, (val))
#define airoha_qdma_clear(qdma, offset, val) \
	airoha_rmw((qdma)->regs, (offset), (val), 0)
#define airoha_qdma_get(qdma, offset, mask) \
	FIELD_GET((mask), airoha_qdma_rr((qdma), (offset)))

void airoha_qdma_setup(struct airoha_qdma *qdma, struct airoha_eth *eth,
		       void __iomem *regs, u8 id, u8 num_channels);
int airoha_qdma_init(struct platform_device *pdev, struct airoha_eth *eth,
		     struct airoha_qdma *qdma);
void airoha_qdma_cleanup(struct airoha_qdma *qdma);
void airoha_qdma_tx_cleanup(struct airoha_qdma *qdma);
void airoha_unmap_xmit_buf(struct airoha_eth *eth,
			   struct airoha_queue_entry *e);
void airoha_qdma_start_napi(struct airoha_qdma *qdma);
void airoha_qdma_stop_napi(struct airoha_qdma *qdma);

static inline u16 airoha_qdma_get_txq(struct airoha_qdma *qdma, u16 qid)
{
	qid %= qdma->eth->soc->tx_ring;
	if (qid == 6 && qdma->eth->soc->version == airoha_en7523 &&
	    qdma == &qdma->eth->qdma[0])
		qid++;
	return qid;
}

static inline bool airoha_is_lan_gdm_dev(struct airoha_gdm_dev *dev)
{
	return !test_bit(AIROHA_DEV_F_WAN, &dev->flags);
}

#define get_airoha_target(_eth)		(_eth)->soc->version
#define airoha_is(_eth, ...)                                        \
	({                                                         \
		const enum airoha_ids _ids[] = { __VA_ARGS__, 0 }; \
		bool _found = false;                               \
		for (int _i = 0; _ids[_i] != 0; _i++) {            \
			if (_ids[_i] == get_airoha_target(_eth)) {     \
				_found = true;                     \
				break;                             \
			}                                          \
		}                                                  \
		_found;                                            \
	})

static inline bool airoha_is_econet(struct airoha_eth *eth)
{
	return airoha_is(eth, econet_en751221, econet_en751627,
			 econet_en7528, econet_en7580);
}

static inline bool airoha_has_legacy_qdma(struct airoha_eth *eth)
{
	return eth->soc->legacy_qdma;
}

static inline bool airoha_has_wed(struct airoha_eth *eth)
{
	return IS_ENABLED(CONFIG_NET_AIROHA_SOC_WED) &&
	       airoha_is(eth, econet_en7528, econet_en7580, airoha_en7523);
}

static inline bool airoha_qdma_is_lro_queue(struct airoha_queue *q)
{
	struct airoha_qdma *qdma = q->qdma;
	int qid = q - &qdma->q_rx[0];

	switch (qdma->eth->soc->version) {
	case airoha_en7523:
	case airoha_an7552:
		/* EN7523 and AN7552 support four LRO RX queues (11-14). */
		BUILD_BUG_ON(hweight32(EN7523_AIROHA_RXQ_LRO_EN_MASK) >
			     EN7523_AIROHA_MAX_NUM_LRO_QUEUES);

		return !!(EN7523_AIROHA_RXQ_LRO_EN_MASK & BIT(qid));
	case airoha_en7581:
	case airoha_an7583:
		/* EN7581 SoC supports at most 8 LRO rx queues (24-31) */
		BUILD_BUG_ON(hweight32(AIROHA_RXQ_LRO_EN_MASK) >
			     AIROHA_MAX_NUM_LRO_QUEUES);

		return !!(AIROHA_RXQ_LRO_EN_MASK & BIT(qid));
	default:
		return false;
	}
}

#define airoha_is_en7580_xsi(dev)              \
	(airoha_is(dev->eth, econet_en7580) && \
	 dev->port->id == AIROHA_GDM3_IDX &&   \
	 !netdev_uses_dsa(netdev_from_priv(dev)))

extern const struct airoha_eth_soc_data econet_en751221_soc_data;
extern const struct airoha_eth_soc_data econet_en7528_soc_data;
extern const struct airoha_eth_soc_data airoha_en7523_soc_data;
extern const struct airoha_eth_soc_data airoha_en7581_soc_data;
extern const struct airoha_eth_soc_data airoha_an7583_soc_data;

struct net_device *airoha_eth_get_xpon_netdev(void);
int airoha_eth_register_xpon(struct net_device *netdev,
			     enum xpon_mode mode,
			     const struct airoha_xpon_link_ops *ops,
			     void *priv);
void airoha_eth_unregister_xpon(struct net_device *netdev,
				const struct airoha_xpon_link_ops *ops,
				void *priv);
void airoha_eth_xpon_update_link(struct net_device *netdev,
				 const struct airoha_xpon_link_state *state);
int airoha_eth_xpon_control_start(struct net_device *netdev);
void airoha_eth_xpon_control_stop(struct net_device *netdev);
void airoha_eth_xpon_dump_oam_rx_state(struct net_device *netdev);
int airoha_eth_register_xpon_oam(struct net_device *netdev,
				 struct airoha_xpon_oam_handler *handler);
void airoha_eth_unregister_xpon_oam(struct net_device *netdev,
				    struct airoha_xpon_oam_handler *handler);
int airoha_eth_xmit_xpon_oam(struct net_device *netdev, struct sk_buff *skb,
			     u8 channel, u16 gem_port_id);
int airoha_eth_xpon_add_service(struct net_device *netdev,
				const struct airoha_xpon_service_cfg *cfg);
int airoha_eth_xpon_check_services(struct net_device *netdev,
				   const struct airoha_xpon_service_cfg *configs,
				   size_t count);
int airoha_eth_xpon_get_tx_info(struct net_device *netdev, bool vlan_valid,
				u16 vlan_id, bool pcp_valid, u8 pcp,
				struct airoha_xpon_tx_info *info);
bool airoha_eth_xpon_del_service(struct net_device *netdev, u32 cookie,
				 u16 *gem_port_id);
bool airoha_eth_xpon_has_gem_service(struct net_device *netdev,
				     u16 gem_port_id);
void airoha_eth_xpon_flush_services(struct net_device *netdev);
int airoha_eth_xpon_validate_vlans(struct net_device *netdev,
				   const struct xpon_vlan_config *configs,
				   size_t count);
int airoha_eth_xpon_replace_vlan(struct net_device *netdev,
				 const struct xpon_vlan_config *config);
int airoha_eth_xpon_delete_vlan(struct net_device *netdev, u32 cookie);
void airoha_eth_xpon_retire_all(struct net_device *netdev);
int airoha_eth_xpon_retire_channel(struct net_device *netdev,
				   unsigned int channel);
int airoha_eth_register_xdsl(struct net_device *netdev,
			     const struct airoha_xdsl_link_ops *ops,
			     void *priv);
void airoha_eth_unregister_xdsl(struct net_device *netdev,
				const struct airoha_xdsl_link_ops *ops,
				void *priv);
void airoha_eth_xdsl_update_link(struct net_device *netdev,
				 const struct airoha_xdsl_link_state *state);
int airoha_eth_set_xpon_mode(struct net_device *netdev,
			     enum xpon_mode mode);
int airoha_eth_set_xpon_datapath(struct net_device *netdev,
				 enum xpon_mode mode, bool enable);
int airoha_eth_set_xpon_tcont_channel(struct net_device *netdev,
				      unsigned int channel, bool enable);
int airoha_eth_register_xpon_mac_irq(struct net_device *netdev,
				     void (*fn)(void *priv), void *priv);
/* Internal helpers shared between airoha_eth.c and airoha_eth_xpon.c */
int airoha_xpon_get_tx_info(struct net_device *netdev, bool vlan_valid,
			  u16 vlan_id, bool pcp_valid, u8 pcp,
			  struct airoha_xpon_tx_info *info);
void airoha_qdma_start(struct airoha_qdma *qdma);
void airoha_qdma_stop(struct airoha_qdma *qdma);
void airoha_set_gdm_port_fwd_cfg(struct airoha_eth *eth, u32 addr, u32 val);
int airoha_set_vip_for_gdm_port(struct airoha_gdm_dev *dev, bool enable);
int econet_qdma_xmit_xpon_oam(struct net_device *netdev, struct sk_buff *skb,
			     u8 channel, u16 gem_port_id);
int airoha_qdma_xmit_xpon_oam(struct net_device *netdev, struct sk_buff *skb,
			     u8 channel, u16 gem_port_id);
int econet_xpon_lookup_service(struct airoha_gdm_dev *dev, bool vlan_valid,
			       u16 vlan_id, bool pcp_valid, u8 pcp,
			       struct airoha_xpon_tx_info *info);
int airoha_eth_xpon_lookup_service(struct airoha_gdm_dev *dev, bool vlan_valid,
				  u16 vlan_id, bool pcp_valid, u8 pcp,
				  struct airoha_xpon_tx_info *info);
int airoha_qdma_mips_set_xpon_irq(struct airoha_qdma *qdma,
				  enum xpon_mode mode, bool enable);
int airoha_gdm_xpon_start(struct airoha_gdm_dev *dev);
void airoha_gdm_xpon_stop(struct airoha_gdm_dev *dev);
int airoha_qdma_set_gpon_dba_report(struct net_device *netdev,
				    int channel, bool enable);
int econet_validate_xpon_gdm2(struct net_device *netdev,
			      struct airoha_gdm_dev **gdm);
int airoha_validate_xpon_gdm2(struct net_device *netdev,
			      struct airoha_gdm_dev **gdm);
bool airoha_xpon_has_10g_mac(struct airoha_eth *eth);
int airoha_xpon_qdma_channel_close(struct airoha_gdm_dev *dev,
				   unsigned int channel, bool close);
int airoha_eth_attach_xpon(struct airoha_eth *eth,
			   struct airoha_gdm_dev *dev,
			   struct net_device *netdev);
int airoha_get_fe_port(struct airoha_gdm_dev *dev);
bool airoha_is_valid_gdm_dev(struct airoha_eth *eth,
			     struct airoha_gdm_dev *dev);

extern struct mutex flow_offload_mutex;

static inline struct airoha_qdma *airoha_qdma_deref(struct airoha_gdm_dev *dev)
{
	return rcu_dereference_protected(
		dev->qdma,
		lockdep_rtnl_is_held() || lockdep_is_held(&flow_offload_mutex));
}

void airoha_ppe_set_xmit_frame_size(struct airoha_gdm_dev *dev);
void airoha_ppe_set_cpu_port(struct airoha_gdm_dev *dev, u8 ppe_id, u8 fport);
bool airoha_ppe_is_enabled(struct airoha_eth *eth, int index);
void airoha_ppe_check_skb(struct airoha_ppe_dev *dev, struct sk_buff *skb,
			  u16 hash, bool rx_wlan);
void airoha_ppe_check_xpon_skb(struct airoha_ppe_dev *dev, struct sk_buff *skb,
			       u16 hash, u16 ingress_gem);
void airoha_ppe_check_lro(struct airoha_qdma *qdma, struct sk_buff *skb,
			  u16 hash);
void airoha_ppe_lro_flush(struct airoha_eth *eth, unsigned int qdma_id);
/* Caller holds flow_offload_mutex. */
void airoha_ppe_xpon_vlan_update(struct airoha_eth *eth, bool begin);
int airoha_ppe_setup_tc_wed(struct airoha_eth *eth, struct net_device *dev,
			    enum tc_setup_type type, void *type_data);
int airoha_ppe_setup_tc_block_cb(struct airoha_ppe_dev *dev, void *type_data);
int airoha_ppe_init(struct airoha_eth *eth);
void airoha_ppe_deinit(struct airoha_eth *eth);
void airoha_ppe_init_upd_mem(struct airoha_gdm_dev *dev, const u8 *addr);
u32 airoha_ppe_get_total_num_entries(struct airoha_ppe *ppe);
void airoha_ppe_foe_entry_get_stats(struct airoha_ppe *ppe, u32 hash,
				    struct airoha_foe_stats64 *stats);
void airoha_ppe_v1_read_entry(struct airoha_ppe *ppe, u16 hash,
			      struct airoha_foe_entry *entry);

#if IS_ENABLED(CONFIG_NET_AIROHA_PPE_DEBUGFS)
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
int airoha_ppe_debugfs_init(struct airoha_ppe_common *ppe);
#else
static inline int airoha_ppe_debugfs_init(struct airoha_ppe_common *ppe)
{
	return 0;
}
#endif

/* EcoNet/EN751x descriptor and register definitions. */
struct airoha_eth;
struct airoha_eth_soc_data;

/* QDMA packet descriptors and descriptor messages. */
#define FIELD_SET(current, mask, val) \
	(((current) & ~(mask)) | FIELD_PREP((mask), (val)))

/** etx:  */
struct etx {
	/**
	 * See accessors:
	 * set_etx_oam()
	 * set_etx_channel()
	 * set_etx_queue()
	 */
	u32 bitfield_0;

	/**
	 * See accessors:
	 * set_etx_ico()
	 * set_etx_uco()
	 * set_etx_tco()
	 * set_etx_fport()
	 */
	u32 bitfield_1;
};

/**
 * Bitfield accessors for: etx bitfield_0
 */

#define ETX_UNKNOWN0_MASK	GENMASK(31, 28)
#define ETX_SP_TAG_MASK		GENMASK(27, 12)
/* EN751221 xPON TX message word 0 overlays the Ethernet special-tag field. */
#define ETX_XPON_GEM_MASK	GENMASK(23, 12)
#define ETX_XPON_DEI		BIT(24)
#define ETX_XPON_TSE		BIT(25)
#define ETX_XPON_TSID_MASK	GENMASK(30, 26)
#define ETX_OAM			BIT(11)
#define ETX_CHANNEL_MASK	GENMASK(10, 3)
#define ETX_QUEUE_MASK		GENMASK(2, 0)

/**
 * MediaTek "Special Tag" format which encapsulates both switch port number and
 * possible VLAN
 */


static inline void set_etx_xpon_gem(struct etx *x, u16 v)
{
	x->bitfield_0 = FIELD_SET(x->bitfield_0, ETX_XPON_GEM_MASK, v);
}

/** OAM (management) frame, never used with Ethernet transmissions */
static inline void set_etx_oam(struct etx *x, bool v)
{
	x->bitfield_0 = FIELD_SET(x->bitfield_0, ETX_OAM, v);
}

/** The channel number for QoS prioritization */
static inline void set_etx_channel(struct etx *x, u8 v)
{
	x->bitfield_0 = FIELD_SET(x->bitfield_0, ETX_CHANNEL_MASK, v);
}

/** The queue number for QoS prioritization */
static inline void set_etx_queue(struct etx *x, u8 v)
{
	x->bitfield_0 = FIELD_SET(x->bitfield_0, ETX_QUEUE_MASK, v);
}

/**
 * Bitfield accessors for: etx bitfield_1
 */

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
enum etx_vlan_type {
	ETX_VLAN_TYPE_8100 = 0,
	ETX_VLAN_TYPE_9100 = 2,
	ETX_VLAN_TYPE_88A8 = 1,
	ETX_VLAN_TYPE_UNKNOWN = 3,
};

#define ETX_ICO			BIT(31)
#define ETX_UCO			BIT(30)
#define ETX_TCO			BIT(29)
#define ETX_SCO			BIT(28)
/* EN7528 reuses bit 28 for TSO v1. */
#define EN7528_ETX_TSO		BIT(28)
#define ETX_UDF_PMAP_MASK	GENMASK(27, 22)
#define ETX_FPORT_MASK		GENMASK(21, 19)
#define ETX_VLAN_EN		BIT(18)
#define ETX_VLAN_TYPE_MASK	GENMASK(17, 16)
#define ETX_VLAN_TAG_MASK	GENMASK(15, 0)

/** Checksum offload, probably IP */
static inline void set_etx_ico(struct etx *x, bool v)
{
	x->bitfield_1 = FIELD_SET(x->bitfield_1, ETX_ICO, v);
}

/** Checksum offload, probably UDP */
static inline void set_etx_uco(struct etx *x, bool v)
{
	x->bitfield_1 = FIELD_SET(x->bitfield_1, ETX_UCO, v);
}

/** Checksum offload, probably TCP */
static inline void set_etx_tco(struct etx *x, bool v)
{
	x->bitfield_1 = FIELD_SET(x->bitfield_1, ETX_TCO, v);
}

/**
 * Where in the Frame Engine to send the packet to QDMA0_CPU / QDMA1_CPU sends
 * to CPU via the relevant QDMA engine. QDMA0_HWF and QDMA1_HWF goes to QDMA
 * hardware forwarding. GDM1 is the LAN, GDM2 is the WAN, and PPE is the Packet
 * Processing Engine.
 */
static inline void set_etx_fport(struct etx *x, enum etx_fport v)
{
	x->bitfield_1 = FIELD_SET(x->bitfield_1, ETX_FPORT_MASK, v);
}

/**
 * qdma_desc_erx
 *
 *     3                     2                   1                   0
 *     1 0 9 8 7 6 5 4 3 2 1 0 9 8 7 6 5 4 3 2 1 0 9 8 7 6 5 4 3 2 1 0
 *    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  0 |                            unknown0                           |
 *    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  4 |nknwn|I|P|F|T|L|A| sport |   crsn  |         ppe_entry         |
 *    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  8 |                           unknown2                          |N|
 *    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * 12 |             sp_tag            |              tci              |
 *    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * 16
 *
 * @unknown0 (32 bit): Unknown / unused field, first word in descriptor
 * @bitfield_0 (32 bit):
 *   @unknown1 "nknwn" (bits 31..29): Revision number? (unused)
 *   @ip6 "I" (bit 28): IPv6 packet indicator
 *   @ip4 "P" (bit 27): IPv4 packet indicator
 *   @ip4f "F" (bit 26): IPv4 header checksum failure
 *   @tack "T" (bit 25): TCP ACK flag
 *   @l2vld "L" (bit 24): Layer 2 valid flag
 *   @l4f "A" (bit 23): TCP/UDP checksum failure
 *   @sport (bits 22..19): Where the packet came from, mostly unknown / unused,
 *                         needs testing
 *   @crsn (bits 18..14): Most likely a MediaTek PPE CPU_REASON
 *   @ppe_entry (bits 13..0): PPE (Packet Processing Engine) entry index
 * @bitfield_1 (32 bit):
 *   @unknown2 (bits 31..1): Reserved
 *   @untag "N" (bit 0): VLAN untag flag
 * @bitfield_3 (32 bit):
 *   @sp_tag (bits 31..16): MediaTek "Special Tag" for switch port/VLAN encoding
 *   @tci (bits 15..0): The TCI of any vlan tag that was unpopped beneath the
 *                      MTK "Special Tag"
 */
struct qdma_desc_erx {
	u32 unknown0;
	u32 bitfield_0;
	u32 bitfield_1;
	u32 bitfield_3;
};

/* qdma_desc_erx bitfield_0 */

/* EN751221 xPON RX message word 0.  The remaining words overlap the
 * regular Ethernet RX metadata and are deliberately kept in qdma_desc_erx.
 */
#define ERX_XPON_CRC_ERROR	BIT(0)
#define ERX_XPON_RUNT		BIT(1)
#define ERX_XPON_LONG		BIT(2)
#define ERX_XPON_CHANNEL_MASK	GENMASK(10, 3)
#define ERX_XPON_OAM		BIT(11)
#define ERX_XPON_GEM_MASK	GENMASK(23, 12)

#define ERX_UNKNOWN1_MASK	GENMASK(31, 29)
#define ERX_IP6			BIT(28)
#define ERX_IP4			BIT(27)
#define ERX_IP4F		BIT(26)
#define ERX_TACK		BIT(25)
#define ERX_L2VLD		BIT(24)
#define ERX_L4F			BIT(23)
#define ERX_SPORT_MASK		GENMASK(22, 19)
#define EN7528_ERX_SPORT_MASK	GENMASK(23, 19)
#define ERX_CRSN_MASK		GENMASK(18, 14)
#define ERX_PPE_ENTRY_MASK	GENMASK(13, 0)

static inline bool is_erx_ip6(struct qdma_desc_erx *x)
{
	return FIELD_GET(ERX_IP6, x->bitfield_0);
}
static inline bool is_erx_ip4(struct qdma_desc_erx *x)
{
	return FIELD_GET(ERX_IP4, x->bitfield_0);
}
static inline bool is_erx_ip4f(struct qdma_desc_erx *x)
{
	return FIELD_GET(ERX_IP4F, x->bitfield_0);
}
static inline bool is_erx_l4f(struct qdma_desc_erx *x)
{
	return FIELD_GET(ERX_L4F, x->bitfield_0);
}
static inline u8 get_erx_sport(struct qdma_desc_erx *x)
{
	return FIELD_GET(ERX_SPORT_MASK, x->bitfield_0);
}
static inline u8 get_erx_crsn(struct qdma_desc_erx *x)
{
	return FIELD_GET(ERX_CRSN_MASK, x->bitfield_0);
}
static inline u16 get_erx_ppe_entry(struct qdma_desc_erx *x)
{
	return FIELD_GET(ERX_PPE_ENTRY_MASK, x->bitfield_0);
}

/* qdma_desc_erx bitfield_1 */

#define ERX_UNKNOWN2_MASK	GENMASK(31, 1)
#define ERX_UNTAG		BIT(0)


/* qdma_desc_erx bitfield_3 */

#define ERX_SP_TAG_MASK		GENMASK(31, 16)
#define ERX_TCI_MASK		GENMASK(15, 0)


/** desc: QDMA Packet Descriptor */
struct desc {
	/**
	 * desc_unknown0: Reserved / unused, we still export the symbol so we can show
	 * it in debugging
	 */
	u32 unknown0;

	/** desc_info:  */
	struct desc_info {
		/**
		 * See accessors:
		 * is_desc_info_done()
		 * is_desc_info_dropped()
		 * is_desc_info_nls()
		 * get_desc_info_pkt_len()
		 */
		u32 word;

	} info;

	/** desc_pkt_addr: Physical (DMA) address of the packet */
	u32 pkt_addr;

	/** desc_next_idx: Index of the next descriptor in the ring, max 4096. */
	u32 next_idx;

	/** desc_msg: This is either Ethernet RX, Ethernet TX, xPON RX, or xPON TX */
	union desc_msg {
		struct qdma_desc_erx erx;

		struct etx etx;

		u32 raw[4];

	} msg;
};

/**
 * Bitfield accessors for: desc_info word
 */

#define DESC_INFO_DONE			BIT(31)
#define DESC_INFO_DROPPED		BIT(30)
#define DESC_INFO_NLS			BIT(29)
#define DESC_INFO_UNKNOWN1_MASK		GENMASK(28, 16)
#define DESC_INFO_PKT_LEN_MASK		GENMASK(15, 0)

/**
 * Descriptor Done flag, this roughly means that the DSCP "belongs to the
 * driver", the hardware will set it when it is done receiving or sending and
 * will check to make sure it's not touching a DSCP that is not meant for it.
 * This is not strictly necessary, you can determine which packets are yours
 * only through ring indexes and the TX Done List, and setting and checking of
 * this flag can be deactivated.
 */
static inline bool is_desc_info_done(struct desc_info *x)
{
	return FIELD_GET(DESC_INFO_DONE, x->word);
}

/** Packet has been dropped */
static inline bool is_desc_info_dropped(struct desc_info *x)
{
	return FIELD_GET(DESC_INFO_DROPPED, x->word);
}

/** Unknown meaning but used on EN761627 and EN7580 */
static inline bool is_desc_info_nls(struct desc_info *x)
{
	return FIELD_GET(DESC_INFO_NLS, x->word);
}

/** Length of the packet in bytes */
static inline u16 get_desc_info_pkt_len(struct desc_info *x)
{
	return FIELD_GET(DESC_INFO_PKT_LEN_MASK, x->word);
}

/** fwdesc: QDMA Hardware Forward Packet Descriptor */
struct fwdesc {
	/** fwdesc_pkt_addr: Physical (DMA) address of the packet */
	u32 pkt_addr;

	/** fwdesc_info:  */
	struct fwdesc_info {
				u32 word;

	} info;

	/**
	 * fwdesc_msg: This is either Ethernet RX, Ethernet TX, xPON RX, or xPON TX
	 */
	union fwdesc_msg {
		struct etx etx;

		u32 raw[2];

	} msg;
};

/**
 * Bitfield accessors for: fwdesc_info word
 */

#define FWDESC_INFO_CTX			BIT(31)
#define FWDESC_INFO_CTX_RING		BIT(28)
#define FWDESC_INFO_CTX_IDX_MASK	GENMASK(27, 16)
#define FWDESC_INFO_PKT_LEN_MASK	GENMASK(15, 0)

/** Length of the packet in bytes */

/* EcoNet MIPS QDMA layout. The Ethernet block still exposes the same
 * two QDMA engines and uses AIROHA_MAX_PACKET_SIZE for page-pool sizing.
 */
/* Internally these are properties of the QDMA engine, but they are important
 * to the GDM port driver because they define how QoS can be done. */
#define ECONET_NUM_QUEUES	8
#define ECONET_NUM_CHANNELS	32

/* Number of queues reported to the kernel.
 * Currently every chan/queue is made available. */
#define ECONET_NUM_SOFT_QUEUES	(ECONET_NUM_CHANNELS * ECONET_NUM_QUEUES)

/* A chain is 1 TX ring + 1 RX ring, each QDMA has 2 chains. */
#define QDMA_NUM_CHAINS		2

/* EN751221 has one IRQ bank and one status/enable register. EN7516/EN7527
 * expose four IRQ banks, each selecting from three shared status registers.
 */
#define ECONET_MAX_QDMA_IRQS	4
#define ECONET_QDMA_IRQ_REGS	3

union econet_irq_purpose {
	struct {
		enum econet_irq_purpose_type {
			IPS_INVAL = 0,
			IPS_DONE,
			IPS_LOW_DSCP,
			IPS_NO_DSCP,

			IPS_OVERFLOW,
			IPS_ERR_COHERENT,
			IPS_GPON_INT,
			IPS_EPON_INT,
			IPS_XPON_INT,
		} type : 16;

		/* If source is RX, TX, or DONE then chain is the number of the queue */
		int chain : 8;

		enum econet_irq_purpose_source {
			IPSC_RX = 1,
			IPSC_TX,
			IPSC_DONE,
			IPSC_FWD,
			IPSC_UNSPEC,
		} source : 8;
	};
	u32 word;
};

static inline char *econet_irq_purpose_type_str(enum econet_irq_purpose_type t)
{
	switch (t) {
	case IPS_DONE:
		return "DONE";
	case IPS_LOW_DSCP:
		return "LOW_DSCP";
	case IPS_NO_DSCP:
		return "NO_DSCP";
	case IPS_OVERFLOW:
		return "OVERFLOW";
	case IPS_ERR_COHERENT:
		return "ERR_COHERENT";
	case IPS_GPON_INT:
		return "GPON_INT";
	case IPS_EPON_INT:
		return "EPON_INT";
	case IPS_XPON_INT:
		return "XPON_INT";
	case IPS_INVAL:
	default:
		return "INVAL";
	}
}

static inline char *
econet_irq_purpose_source_str(enum econet_irq_purpose_source s)
{
	switch (s) {
	case IPSC_RX:
		return "RX";
	case IPSC_TX:
		return "TX";
	case IPSC_DONE:
		return "DONE";
	case IPSC_FWD:
		return "FWD";
	case IPSC_UNSPEC:
		return "UNSPEC";
	default:
		return "INVAL";
	}
}

/* Called in softirq context */
int econet_rx_before_recv(struct airoha_eth *eth, struct sk_buff *skb,
			  u8 sport);

bool econet_rx_xpon_oam(struct airoha_eth *eth, u8 qdma_id, struct sk_buff *skb,
			union desc_msg *msg);
void econet_xpon_irq(struct airoha_eth *eth, u8 qdma_id,
		     enum xpon_mode mode);

#if IS_ENABLED(CONFIG_AIROHA_XPON)
bool airoha_xpon_node_match(struct device_node *np);
int airoha_xpon_add_hw(struct airoha_eth *eth, struct device_node *np,
		       struct net_device *netdev);
void airoha_xpon_del_hw(struct airoha_eth *eth);
void airoha_xpon_shutdown_hw(struct airoha_eth *eth);
#else
static inline bool airoha_xpon_node_match(struct device_node *np)
{
	return false;
}

static inline int airoha_xpon_add_hw(struct airoha_eth *eth,
				     struct device_node *np,
				     struct net_device *netdev)
{
	return 0;
}

static inline void airoha_xpon_del_hw(struct airoha_eth *eth)
{
}

static inline void airoha_xpon_shutdown_hw(struct airoha_eth *eth)
{
}
#endif

#if IS_ENABLED(CONFIG_AIROHA_XDSL)
bool airoha_xdsl_node_match(struct device_node *np);
int airoha_xdsl_add_hw(struct airoha_eth *eth, struct device_node *np,
		       struct net_device *netdev);
void airoha_xdsl_del_hw(struct airoha_eth *eth);
#else
static inline bool airoha_xdsl_node_match(struct device_node *np)
{
	return false;
}

static inline int airoha_xdsl_add_hw(struct airoha_eth *eth,
				     struct device_node *np,
				     struct net_device *netdev)
{
	return 0;
}

static inline void airoha_xdsl_del_hw(struct airoha_eth *eth)
{
}
#endif

#endif /* AIROHA_ETH_H */
