// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 */

#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/ip.h>
#include <linux/if_vlan.h>
#include <linux/ipv6.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/rhashtable.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <net/addrconf.h>
#include <net/cfg80211.h>
#include <net/dsfield.h>
#include <net/flow_offload.h>
#include <net/inet_hashtables.h>
#include <net/inet6_hashtables.h>
#include <net/ipv6.h>
#include <net/netlink.h>
#include <net/pkt_cls.h>
#include <net/route.h>
#include <net/sch_generic.h>
#include <uapi/linux/ppp_defs.h>

#include "airoha_regs.h"
#include "airoha_eth.h"

static void airoha_whnat_set_ppe(struct airoha_ppe *ppe);
static void airoha_whnat_clear_ppe(struct airoha_ppe *ppe);
static int airoha_whnat_vif_index(struct airoha_ppe *ppe,
				  struct net_device *dev);

/* Serialize airoha_gdm_dev flags, QDMA pointer and PPE CPU port
 * configuration.
 */
DEFINE_MUTEX(flow_offload_mutex);
static DEFINE_SPINLOCK(ppe_lock);
static struct airoha_ppe __rcu *whnat_ppe;

static const struct rhashtable_params airoha_flow_table_params = {
	.head_offset = offsetof(struct airoha_flow_table_entry, node),
	.key_offset = offsetof(struct airoha_flow_table_entry, cookie),
	.key_len = sizeof(unsigned long),
	.automatic_shrinking = true,
};

static const struct rhashtable_params airoha_l2_flow_table_params = {
	.head_offset = offsetof(struct airoha_flow_table_entry, l2_node),
	.key_offset = offsetof(struct airoha_flow_table_entry, data.bridge),
	.key_len = 2 * ETH_ALEN,
	.automatic_shrinking = true,
};

static int airoha_ppe_v1_flow_offload_replace(struct airoha_ppe *ppe,
					      struct flow_cls_offload *f,
					      const void *owner, struct net_device *idev);
static int airoha_ppe_v1_flow_offload_destroy(struct airoha_ppe *ppe,
					      struct flow_cls_offload *f);
static int airoha_ppe_v1_flow_offload_stats(struct airoha_ppe *ppe,
					    struct flow_cls_offload *f);
static u32 *airoha_foe_v1_ib2(struct airoha_foe_entry *entry);
static u32 *airoha_foe_v1_data(struct airoha_foe_entry *entry);
static u32 *airoha_foe_v1_l2(struct airoha_foe_entry *entry);
static void airoha_foe_v1_l2_set(struct airoha_foe_entry *entry,
				 unsigned int word, u32 mask, u32 val);
static void airoha_ppe_v1_hw_init(struct airoha_ppe *ppe);

static int airoha_ppe_get_num_stats_entries(struct airoha_ppe *ppe)
{
	if (!IS_ENABLED(CONFIG_NET_AIROHA_FLOW_STATS))
		return -EOPNOTSUPP;

	if (airoha_is(ppe->eth, 7583))
		return -EOPNOTSUPP;

	return ppe->eth->soc->ppe_stats_entries;
}

static int airoha_ppe_get_total_num_stats_entries(struct airoha_ppe *ppe)
{
	int num_stats = airoha_ppe_get_num_stats_entries(ppe);

	if (num_stats > 0) {
		struct airoha_eth *eth = ppe->eth;

		num_stats = num_stats * eth->soc->num_ppe;
	}

	return num_stats;
}

static u32 airoha_ppe_get_total_sram_num_entries(struct airoha_ppe *ppe)
{
	struct airoha_eth *eth = ppe->eth;

	return ppe->eth->soc->ppe_sram_entries * eth->soc->num_ppe;
}

static u32 airoha_ppe_get_num_entries_shift(u32 entries)
{
	switch (entries) {
	case 256:
		return 6;
	case 512:
		return 7;
	default:
		return __ffs(entries >> 10);
	}
}

static int airoha_ppe_hw_to_sw_idx(struct airoha_ppe *ppe, u32 hw_idx,
				   u32 *sw_idx)
{
	u32 sram_num_entries = airoha_ppe_get_total_sram_num_entries(ppe);
	u32 dram_num_entries = ppe->eth->soc->ppe_dram_entries;
	u32 ppe_num_entries = airoha_ppe_get_total_num_entries(ppe);

	if (!airoha_is(ppe->eth, 7523)) {
		if (hw_idx >= ppe_num_entries)
			return -ERANGE;

		*sw_idx = hw_idx;
		return 0;
	}

	if (hw_idx < sram_num_entries) {
		*sw_idx = hw_idx;
		return 0;
	}

	if (hw_idx >= ppe->eth->soc->ppe_dram_entries &&
	    hw_idx < ppe->eth->soc->ppe_dram_entries + dram_num_entries) {
		*sw_idx = sram_num_entries + hw_idx - dram_num_entries;
		return 0;
	}

	return -ERANGE;
}

static u32 airoha_ppe_sw_to_hw_idx(struct airoha_ppe *ppe, u32 sw_idx)
{
	u32 sram_num_entries = airoha_ppe_get_total_sram_num_entries(ppe);

	if (airoha_is(ppe->eth, 7523) && sw_idx >= sram_num_entries)
		return ppe->eth->soc->ppe_dram_entries + sw_idx - sram_num_entries;

	return sw_idx;
}

u32 airoha_ppe_get_total_num_entries(struct airoha_ppe *ppe)
{
	u32 sram_num_entries = airoha_ppe_get_total_sram_num_entries(ppe);

	/*
	 * The AN7552 PPE reports DRAM FoE hashes in the
	 * AN7552_FOE_DRAM_HASH_BASE.. range and indexes directly from
	 * foe_dma + hw_idx * AIROHA_FOE_ENTRY_SIZE, so the allocation must
	 * cover AN7552_FOE_DRAM_HASH_BASE + ppe_dram_entries.
	 */
	if (airoha_is(ppe->eth, 7552))
		return AN7552_FOE_DRAM_HASH_BASE +
		       ppe->eth->soc->ppe_dram_entries;

	return sram_num_entries + ppe->eth->soc->ppe_dram_entries;
}

static void airoha_ppe_foe_decode_entry(struct airoha_eth *eth,
					struct airoha_foe_entry *entry)
{
	struct an7552_foe_bridge br;

	if (!airoha_is(eth, 7552) ||
	    FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1) !=
	    PPE_PKT_TYPE_BRIDGE)
		return;

	br = entry->an7552_bridge;
	memset(&entry->bridge, 0, sizeof(entry->bridge));
	entry->bridge.dest_mac_hi = br.dest_mac_hi;
	entry->bridge.dest_mac_lo = FIELD_GET(AIROHA_FOE_L2_DMAC_LO,
					      br.vlan_dest_mac_lo);
	entry->bridge.src_mac_hi = br.src_mac_hi >> 16;
	entry->bridge.src_mac_lo = (br.src_mac_hi << 16) |
		FIELD_GET(AIROHA_FOE_L2_SMAC_LO, br.src_mac_lo);
	entry->bridge.data = br.data;
	entry->bridge.ib2 = br.ib2;
	entry->bridge.l2.common.vlan1 = FIELD_GET(AIROHA_FOE_L2_VLAN1,
						  br.vlan1_etype);
	entry->bridge.l2.common.etype = FIELD_GET(AIROHA_FOE_L2_ETYPE,
						  br.vlan1_etype);
	entry->bridge.l2.common.vlan2 = FIELD_GET(AIROHA_FOE_L2_VLAN2, br.vlan2);
	entry->bridge.l2.common.dest_mac_hi = br.dest_mac_hi;
	entry->bridge.l2.common.dest_mac_lo = entry->bridge.dest_mac_lo;
	entry->bridge.l2.common.src_mac_hi = br.src_mac_hi;
	entry->bridge.l2.src_mac_lo = FIELD_GET(AIROHA_FOE_L2_SMAC_LO, br.src_mac_lo);
}

static void airoha_ppe_foe_encode_entry(struct airoha_eth *eth,
					struct airoha_foe_entry *dst,
					const struct airoha_foe_entry *entry,
					const struct airoha_foe_entry *old)
{
	const struct airoha_foe_bridge *br = &entry->bridge;
	struct an7552_foe_bridge *hw = &dst->an7552_bridge;

	*dst = *entry;
	if (!airoha_is(eth, 7552) ||
	    FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1) !=
	    PPE_PKT_TYPE_BRIDGE)
		return;

	memset(hw, 0, sizeof(*hw));
	/* Preserve the hardware-learned VLAN/HSK ingress key and hop fields. */
	if (FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, old->ib1) ==
	    PPE_PKT_TYPE_BRIDGE)
		memcpy(hw, &old->an7552_bridge,
		       offsetof(struct an7552_foe_bridge, data));
	hw->dest_mac_hi = br->dest_mac_hi;
	hw->vlan_dest_mac_lo &= ~AIROHA_FOE_L2_DMAC_LO;
	hw->vlan_dest_mac_lo |= FIELD_PREP(AIROHA_FOE_L2_DMAC_LO, br->dest_mac_lo);
	hw->src_mac_hi = (u32)br->src_mac_hi << 16 | br->src_mac_lo >> 16;
	hw->src_mac_lo = FIELD_PREP(AIROHA_FOE_L2_SMAC_LO, br->src_mac_lo);
	hw->data = br->data;
	hw->ib2 = br->ib2;
	hw->vlan1_etype = FIELD_PREP(AIROHA_FOE_L2_VLAN1, br->l2.common.vlan1) |
			  FIELD_PREP(AIROHA_FOE_L2_ETYPE, br->l2.common.etype);
	hw->vlan2 = FIELD_PREP(AIROHA_FOE_L2_VLAN2, br->l2.common.vlan2);
}

bool airoha_ppe_is_enabled(struct airoha_eth *eth, int index)
{
	if (eth->soc->foe_format == AIROHA_FOE_FORMAT_V1)
		return !index && eth->ppe_dev && eth->ppe_dev->enabled;

	if (index >= eth->soc->num_ppe)
		return false;

	return airoha_fe_rr(eth, REG_PPE_GLO_CFG(index)) & PPE_GLO_CFG_EN_MASK;
}

static u32 airoha_ppe_get_timestamp(struct airoha_ppe *ppe)
{
	return airoha_fe_get(ppe->eth, REG_FE_FOE_TS,
			     AIROHA_FOE_IB1_BIND_TIMESTAMP);
}

void airoha_ppe_set_cpu_port(struct airoha_gdm_dev *dev, u8 ppe_id, u8 fport)
{
	struct airoha_qdma *qdma = airoha_qdma_deref(dev);
	struct airoha_eth *eth = dev->eth;
	u8 qdma_id = qdma - &eth->qdma[0];
	u32 fe_cpu_port;

	fe_cpu_port = qdma_id ? FE_PSE_PORT_CDM2 : FE_PSE_PORT_CDM1;

	dev_info(eth->dev, "Setting CPU port for PPE %d, fport %d to CDM%d\n", ppe_id, fport, qdma_id ? 2 : 1);
	airoha_fe_rmw(eth, REG_PPE_DFT_CPORT(ppe_id, fport),
		      DFT_CPORT_MASK(fport),
		      __field_prep(DFT_CPORT_MASK(fport), fe_cpu_port));
}

void airoha_ppe_set_xmit_frame_size(struct airoha_gdm_dev *dev)
{
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	struct airoha_qdma *qdma;
	int i, ppe_id, index;
	u32 len = 0;

	qdma = airoha_qdma_deref(dev);
	for (i = 0; i < ARRAY_SIZE(port->devs); i++) {
		struct airoha_gdm_dev *d = port->devs[i];
		struct net_device *netdev;
		struct airoha_qdma *q;

		if (!d)
			continue;

		q = airoha_qdma_deref(d);
		if (q != qdma)
			continue;

		netdev = netdev_from_priv(d);
		if (netif_running(netdev))
			len = max_t(u32, len, netdev->mtu);
	}
	/* REG_PPE_MTU limits the egress *L2 frame* length, while netdev->mtu is
	 * only the L3 payload. Without accounting for the Ethernet header (and
	 * any VLAN/PPPoE tags + FCS the egress may carry) a full-size forwarded
	 * frame is one header larger than the programmed MTU, so the PPE bounces
	 * every such packet to the CPU with HIT_BIND_EXCEED_MTU and hw offload
	 * never actually forwards. The vendor SDK programs ~2000 here regardless.
	 */
	if (len)
		len += ETH_HLEN + 2 * VLAN_HLEN + 8 /* PPPoE */ + ETH_FCS_LEN;

	/* On EN7523 the hw-forwarded path may egress on a different FP than
	 * this port index, and hw_init already programs a generous MTU for all
	 * FPs; don't undercut it with the (smaller) per-port L2 size here.
	 */
	if (airoha_is(eth, 7523))
		len = max_t(u32, len, 2000);

	ppe_id = !airoha_is_lan_gdm_dev(dev) && airoha_ppe_is_enabled(eth, 1);
	index = port->id == AIROHA_GDM4_IDX ? 7 : port->id;

	dev_info(eth->dev, "Setting PPE %d MTU for index %d to %u\n", ppe_id, index, len);
	airoha_fe_rmw(eth, REG_PPE_MTU(ppe_id, index),
		      FP_EGRESS_MTU_MASK(index),
		      __field_prep(FP_EGRESS_MTU_MASK(index), len));
}

static void airoha_ppe_hw_init(struct airoha_ppe *ppe)
{
	u32 sram_ppe_num_data_entries = ppe->eth->soc->ppe_sram_entries, sram_num_entries;
	u32 sram_tb_size, dram_num_entries;
	struct airoha_eth *eth = ppe->eth;
	int i, sram_num_stats_entries;

	if (airoha_is(eth, 7552) &&
	    WARN_ON_ONCE(sram_ppe_num_data_entries != AN7552_PPE_DRAM_IDX_BASE))
		return;

	switch (eth->soc->foe_format) {
	case AIROHA_FOE_FORMAT_V1:
		airoha_ppe_v1_hw_init(ppe);
		return;
	case AIROHA_FOE_FORMAT_V2:
	case AIROHA_FOE_FORMAT_V2_TUNNEL:
		break;
	}

	dev_info(eth->dev, "Initializing PPE Hardware\n");
	sram_num_entries = airoha_ppe_get_total_sram_num_entries(ppe);
	sram_tb_size = sram_num_entries * AIROHA_FOE_ENTRY_SIZE;
	dram_num_entries = airoha_ppe_get_num_entries_shift(eth->soc->ppe_dram_entries);

	sram_num_stats_entries = airoha_ppe_get_num_stats_entries(ppe);
	if (sram_num_stats_entries > 0)
		sram_ppe_num_data_entries -= sram_num_stats_entries;
	sram_ppe_num_data_entries =
		airoha_ppe_get_num_entries_shift(sram_ppe_num_data_entries);

	for (i = 0; i < eth->soc->num_ppe; i++) {
		dev_info(eth->dev, "Configuring PPE %d: SRAM entries %u, DRAM entries %u, stats entries %d\n",
			 i, sram_ppe_num_data_entries, dram_num_entries, sram_num_stats_entries);

		airoha_fe_wr(eth, REG_PPE_TB_BASE(i),
			     ppe->foe_dma + sram_tb_size);

		airoha_fe_rmw(eth, REG_PPE_BND_AGE0(i),
			      PPE_BIND_AGE0_DELTA_NON_L4 |
			      PPE_BIND_AGE0_DELTA_UDP,
			      FIELD_PREP(PPE_BIND_AGE0_DELTA_NON_L4, 60) |
			      FIELD_PREP(PPE_BIND_AGE0_DELTA_UDP, 60));
		airoha_fe_rmw(eth, REG_PPE_BND_AGE1(i),
			      PPE_BIND_AGE1_DELTA_TCP_FIN |
			      PPE_BIND_AGE1_DELTA_TCP,
			      FIELD_PREP(PPE_BIND_AGE1_DELTA_TCP_FIN, 1) |
			      FIELD_PREP(PPE_BIND_AGE1_DELTA_TCP, 60));

		if (eth->soc->foe_format == AIROHA_FOE_FORMAT_V2) {
			/**
			 * the 7523 support for 64 and 80 bytes, current use 80 bytes for ppe
			 * 0 = 64 Bytes
			 * 1 = 80 Bytes
			 */

			airoha_fe_rmw(eth, REG_PPE_TB_CFG(i),
				      EN7523_PPE_SRAM_TABLE_EN_MASK |
				      EN7523_PPE_SRAM_HASH1_EN_MASK |
				      EN7523_PPE_DRAM_TABLE_EN_MASK |
				      EN7523_PPE_SRAM_HASH0_MODE_MASK |
				      EN7523_PPE_SRAM_HASH1_MODE_MASK |
				      EN7523_PPE_DRAM_HASH0_MODE_MASK,
				      FIELD_PREP(EN7523_PPE_SRAM_TABLE_EN_MASK, 1) |
				      FIELD_PREP(EN7523_PPE_SRAM_HASH1_EN_MASK, 1) |
				      FIELD_PREP(EN7523_PPE_DRAM_TABLE_EN_MASK, 1) |
				      FIELD_PREP(EN7523_PPE_SRAM_HASH0_MODE_MASK, 3) |
				      FIELD_PREP(EN7523_PPE_SRAM_HASH1_MODE_MASK, 1) |
				      FIELD_PREP(EN7523_PPE_DRAM_HASH0_MODE_MASK, 3));

			airoha_fe_rmw(eth, REG_PPE_TB_CFG(i),
				      PPE_SRAM_TB_NUM_ENTRY_MASK |
				      PPE_DRAM_TB_NUM_ENTRY_MASK |
				      PPE_TB_CFG_SEARCH_MISS_MASK |
				      PPE_TB_CFG_KEEPALIVE_MASK |
				      PPE_TB_CFG_AGE_TCP_FIN_MASK |
				      PPE_TB_CFG_AGE_UDP_MASK |
				      PPE_TB_CFG_AGE_TCP_MASK |
				      PPE_TB_CFG_AGE_UNBIND_MASK |
				      PPE_TB_CFG_AGE_NON_L4_MASK |
				      PPE_TB_CFG_AGE_PREBIND_MASK |
				      PPE_TB_ENTRY_SIZE_MASK,
				      FIELD_PREP(PPE_TB_CFG_SEARCH_MISS_MASK, 3) |
				      FIELD_PREP(PPE_TB_CFG_KEEPALIVE_MASK, 3) |
				      FIELD_PREP(PPE_TB_ENTRY_SIZE_MASK, 1) |
				      PPE_TB_CFG_AGE_TCP_FIN_MASK |
				      PPE_TB_CFG_AGE_UDP_MASK |
				      PPE_TB_CFG_AGE_TCP_MASK |
				      PPE_TB_CFG_AGE_UNBIND_MASK |
				      PPE_TB_CFG_AGE_NON_L4_MASK |
				      PPE_TB_CFG_AGE_PREBIND_MASK |
				      FIELD_PREP(PPE_SRAM_TB_NUM_ENTRY_MASK, sram_ppe_num_data_entries) |
				      FIELD_PREP(PPE_DRAM_TB_NUM_ENTRY_MASK, dram_num_entries));

			if (FIELD_GET(PPE_SRAM_TB_NUM_ENTRY_MASK,
				      airoha_fe_rr(eth, REG_PPE_TB_CFG(i))) != sram_ppe_num_data_entries) {
				u32 tb_cfg = airoha_fe_rr(eth, REG_PPE_TB_CFG(i));

				dev_warn(eth->dev,
					 "EN7523 PPE%d SRAM size mismatch: wrote %u, read %lu, TB_CFG=%08x\n",
					 i, sram_ppe_num_data_entries,
					 FIELD_GET(PPE_SRAM_TB_NUM_ENTRY_MASK, tb_cfg),
					 tb_cfg);
			}

			/* Match the working vendor (IOWRT stock) PPE register
			 * setup, dumped via devmem from the EN7523 vendor
			 * firmware (where TB_USED>0, hw-NAT forwards). The generic
			 * mainline EN7581 values leave IPv4_NAPT and IP_PROT
			 * unconfigured so EN7523 never resolves hw-NAT flows.
			 *
			 * The SDK uses 80-byte FoE entries on EN7523. The stock
			 * register dump below has TB_ENTRY_SIZE cleared, so restore
			 * that bit after loading the remaining known-good fields.
			 */
			airoha_fe_wr(eth, REG_PPE_GLO_CFG(i), 0x00038743);
			airoha_fe_wr(eth, REG_PPE_PPE_FLOW_CFG(i), 0x06bbf7c0);
			airoha_fe_wr(eth, REG_PPE_IP_PROTO_CHK(i), 0x000f000f);
			airoha_fe_wr(eth, REG_PPE_IP_PROTO_CHK(i) + 0x4, 0x04291106);
			airoha_fe_wr(eth, REG_PPE_IP_PROTO_CHK(i) + 0x8, 0x00003a01);
			airoha_fe_wr(eth, REG_PPE_TB_CFG(i), 0xef403fb4);
			airoha_fe_set(eth, REG_PPE_TB_CFG(i), PPE_TB_ENTRY_SIZE_MASK);
			airoha_fe_wr(eth, REG_PPE_TB_HASH_CFG(i), 0x31003001);
			/* Remaining vendor PPE config registers (dumped from stock
			 * fw): KA, MIRROR, L2 bridge cfg / ethertype enable.
			 * Offsets relative to GLO_CFG (PPE base + 0x200):
			 *   KA=0xE34(+0x34) MIRROR=0xE54(+0x54)
			 *   L2B_CFG=0xE88(+0x88) L2B_ETYPE_EN=0xE8C(+0x8c)
			 */
			airoha_fe_wr(eth, REG_PPE_KEEPALIVE(i),
				     FIELD_PREP(PPE_KEEPALIVE_UDP_MASK, 1) |
				     FIELD_PREP(PPE_KEEPALIVE_TCP_MASK, 1) |
				     FIELD_PREP(PPE_KEEPALIVE_NTU_MASK, 1));
			airoha_fe_wr(eth, REG_PPE_GLO_CFG(i) + 0x54, 0x00000021);
			airoha_fe_wr(eth, REG_PPE_GLO_CFG(i) + 0x88, 0x001d077f);
			airoha_fe_wr(eth, REG_PPE_GLO_CFG(i) + 0x8c, 0x0000001b);
			/* Give every egress forwarding port a generous MTU so a
			 * full-size offloaded frame is never bounced to the CPU
			 * with HIT_BIND_EXCEED_MTU. The hardware-forwarded path may
			 * egress on an FP other than the wan/lan port index that
			 * airoha_ppe_set_mtu programs, so set all of FP0..FP9 here.
			 * REG_PPE_MTU = PPE base + 0x304; +0x00..+0x10 cover FP0..FP9.
			 */
			airoha_fe_wr(eth, REG_PPE_MTU_BASE(i) + 0x00, 0x07d407d0);
			airoha_fe_wr(eth, REG_PPE_MTU_BASE(i) + 0x04, 0x07dc07d8);
			airoha_fe_wr(eth, REG_PPE_MTU_BASE(i) + 0x08, 0x07e407e0);
			airoha_fe_wr(eth, REG_PPE_MTU_BASE(i) + 0x0c, 0x07f007e8);

		} else {
			airoha_fe_rmw(eth, REG_PPE_TB_HASH_CFG(i),
				      EN7581_PPE_SRAM_TABLE_EN_MASK |
				      EN7581_PPE_SRAM_HASH1_EN_MASK |
				      EN7581_PPE_DRAM_TABLE_EN_MASK |
				      EN7581_PPE_SRAM_HASH0_MODE_MASK |
				      EN7581_PPE_SRAM_HASH1_MODE_MASK |
				      EN7581_PPE_DRAM_HASH0_MODE_MASK |
				      EN7581_PPE_DRAM_HASH1_MODE_MASK,
				      FIELD_PREP(EN7581_PPE_SRAM_TABLE_EN_MASK, 1) |
				      FIELD_PREP(EN7581_PPE_SRAM_HASH1_EN_MASK, 1) |
				      FIELD_PREP(EN7581_PPE_DRAM_TABLE_EN_MASK, 1) |
				      FIELD_PREP(EN7581_PPE_SRAM_HASH0_MODE_MASK, 1) |
				      FIELD_PREP(EN7581_PPE_SRAM_HASH1_MODE_MASK, 1) |
				      FIELD_PREP(EN7581_PPE_DRAM_HASH0_MODE_MASK, 1) |
				      FIELD_PREP(EN7581_PPE_DRAM_HASH1_MODE_MASK, 3));

			airoha_fe_rmw(eth, REG_PPE_TB_CFG(i),
				      PPE_TB_CFG_SEARCH_MISS_MASK |
				      PPE_SRAM_TB_NUM_ENTRY_MASK |
				      PPE_DRAM_TB_NUM_ENTRY_MASK |
				      PPE_TB_CFG_KEEPALIVE_MASK |
				      PPE_TB_ENTRY_SIZE_MASK,
				      FIELD_PREP(PPE_TB_CFG_SEARCH_MISS_MASK, 3) |
				      FIELD_PREP(PPE_TB_CFG_KEEPALIVE_MASK, 3) |
				      FIELD_PREP(PPE_TB_ENTRY_SIZE_MASK, 0) |
				      FIELD_PREP(PPE_SRAM_TB_NUM_ENTRY_MASK,
						 sram_ppe_num_data_entries) |
				      FIELD_PREP(PPE_DRAM_TB_NUM_ENTRY_MASK,
						 dram_num_entries));

			airoha_fe_set(eth, REG_PPE_PPE_FLOW_CFG(i),
				      PPE_FLOW_CFG_IP4_NAPT_MASK |
				      PPE_FLOW_CFG_IP4_NAT_MASK |
				      PPE_FLOW_CFG_IP6_3T_ROUTE_MASK |
				      PPE_FLOW_CFG_IP6_5T_ROUTE_MASK |
				      PPE_FLOW_CFG_L2_BRIDGE_MASK);
		}

		/* The AN7552 SDK explicitly disables FIN_FAST_RP. Clear it
		 * even when firmware left the PPE configured before probing.
		 */
		if (airoha_is(eth, 7552))
			airoha_fe_clear(eth, REG_PPE_TB_CFG(i),
					PPE_TB_CFG_FIN_FAST_RP_MASK);
		if (airoha_is(eth, 7552))
			airoha_fe_set(eth, REG_PPE_TB_CFG(i),
				      PPE_TB_CFG_AGE_TCP_FIN_MASK |
				      PPE_TB_CFG_AGE_UDP_MASK |
				      PPE_TB_CFG_AGE_TCP_MASK |
				      PPE_TB_CFG_AGE_UNBIND_MASK |
				      PPE_TB_CFG_AGE_NON_L4_MASK);

		/* The bind limits reset to zero, which keeps the AN7552 PPE
		 * from learning any entry. Use the AN7552 SDK values.
		 */
		if (airoha_is(eth, 7552)) {
			airoha_fe_wr(eth, REG_PPE_BIND_LIMIT0(i),
				     FIELD_PREP(PPE_BIND_LIMIT0_HALF_MASK, 4000) |
				     FIELD_PREP(PPE_BIND_LIMIT0_QUARTER_MASK, 4000));
			airoha_fe_wr(eth, REG_PPE_BIND_LIMIT1(i),
				     FIELD_PREP(PPE_BIND_LIMIT1_NON_L4_MASK, 1) |
				     FIELD_PREP(PPE_BIND_LIMIT1_FULL_MASK, 8000));
		}

		airoha_fe_rmw(eth, REG_PPE_BIND_RATE(i),
			      PPE_BIND_RATE_L2B_BIND_MASK |
			      PPE_BIND_RATE_BIND_MASK,
			      FIELD_PREP(PPE_BIND_RATE_L2B_BIND_MASK, 0x1e) |
			      FIELD_PREP(PPE_BIND_RATE_BIND_MASK, 0x1e));

		airoha_fe_rmw(eth, REG_PPE_UNBIND_AGE(i),
			      PPE_UNBIND_AGE_MIN_PACKETS_MASK |
			      PPE_UNBIND_AGE_DELTA_MASK,
			      FIELD_PREP(PPE_UNBIND_AGE_MIN_PACKETS_MASK, 1) |
			      FIELD_PREP(PPE_UNBIND_AGE_DELTA_MASK, 30));

		airoha_fe_wr(eth, REG_PPE_HASH_SEED(i), PPE_HASH_SEED);
		airoha_fe_clear(eth, REG_PPE_PPE_FLOW_CFG(i),
				PPE_FLOW_CFG_IP6_6RD_MASK);

		/* Enable PPE */
		airoha_fe_set(eth, REG_PPE_GLO_CFG(i), PPE_GLO_CFG_EN_MASK);
	}

	for (i = 0; i < eth->soc->max_gdm_ports; i++) {
		struct airoha_gdm_port *port = eth->ports[i];
		int j;

		if (!port)
			continue;

		for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
			struct airoha_gdm_dev *dev = port->devs[j];
			int ppe_id;
			u8 fport;

			if (!dev)
				continue;

			ppe_id = !airoha_is_lan_gdm_dev(dev) &&
				 airoha_ppe_is_enabled(eth, 1);
			fport = eth->ppe_host_ops->get_fe_port(dev);
			airoha_ppe_set_cpu_port(dev, ppe_id, fport);
			airoha_ppe_set_xmit_frame_size(dev);
		}
	}
}

static void airoha_ppe_flow_mangle_eth(const struct flow_action_entry *act, void *eth)
{
	void *dest = eth + act->mangle.offset;
	u16 val16;

	if (act->mangle.offset > 8)
		return;

	/*
	 * nf_flow_table builds Ethernet rewrites as one full 32-bit mangle and
	 * two possible 16-bit partial mangles.  Do not select the partial value
	 * by taking a byte pointer into mangle.val: that relies on the CPU being
	 * little-endian and corrupts both MAC addresses on EN751221 MIPS.
	 *
	 * For mask 0x0000ffff, bits 31:16 contain the replacement and apply to
	 * the upper half of the 32-bit Ethernet word (dest + 2).  For mask
	 * 0xffff0000, bits 15:0 contain the replacement and apply to the lower
	 * half at dest.  Copying a native u16 obtained by shifting the scalar
	 * preserves the original packet-byte order on both endian variants.
	 */
	switch (act->mangle.mask) {
	case 0:
		memcpy(dest, &act->mangle.val, sizeof(act->mangle.val));
		break;
	case 0x0000ffff:
		val16 = act->mangle.val >> 16;
		memcpy(dest + 2, &val16, sizeof(val16));
		break;
	case 0xffff0000:
		val16 = act->mangle.val;
		memcpy(dest, &val16, sizeof(val16));
		break;
	default:
		break;
	}
}

static int airoha_ppe_flow_mangle_ports(const struct flow_action_entry *act,
					struct airoha_flow_data *data)
{
	u32 val = be32_to_cpu((__force __be32)act->mangle.val);

	switch (act->mangle.offset) {
	case 0:
		if ((__force __be32)act->mangle.mask == ~cpu_to_be32(0xffff))
			data->dst_port = cpu_to_be16(val);
		else
			data->src_port = cpu_to_be16(val >> 16);
		break;
	case 2:
		data->dst_port = cpu_to_be16(val);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int airoha_ppe_flow_mangle_ipv4(const struct flow_action_entry *act,
				       struct airoha_flow_data *data)
{
	__be32 *dest;

	switch (act->mangle.offset) {
	case offsetof(struct iphdr, saddr):
		dest = &data->v4.src_addr;
		break;
	case offsetof(struct iphdr, daddr):
		dest = &data->v4.dst_addr;
		break;
	default:
		return -EINVAL;
	}

	memcpy(dest, &act->mangle.val, sizeof(u32));

	return 0;
}

static int airoha_ppe_get_wdma_info(struct net_device *dev, const u8 *addr,
				    struct airoha_wdma_info *info)
{
	struct net_device_path_stack stack;
	struct net_device_path_ctx ctx = {
		.dev = dev,
	};
	struct net_device_path *path;
	int err;

	if (!dev)
		return -ENODEV;

	ether_addr_copy(ctx.daddr, addr);

	rcu_read_lock();
	err = dev_fill_forward_path(&ctx, &stack);
	rcu_read_unlock();
	if (err)
		return err;

	if (!stack.num_paths)
		return -ENODEV;

	path = &stack.path[stack.num_paths - 1];
	if (path->type != DEV_PATH_MTK_WDMA)
		return -EINVAL;

	info->idx = path->mtk_wdma.wdma_idx;
	info->queue = path->mtk_wdma.queue;
	info->bss = path->mtk_wdma.bss;
	info->wcid = path->mtk_wdma.wcid;

	return 0;
}

static int airoha_get_dsa_port(struct net_device **dev)
{
#if IS_ENABLED(CONFIG_NET_DSA)
	struct dsa_port *dp = dsa_port_from_netdev(*dev);

	if (IS_ERR(dp))
		return -ENODEV;

	*dev = dsa_port_to_conduit(dp);
	return dp->index;
#else
	return -ENODEV;
#endif
}

static void airoha_ppe_foe_set_bridge_addrs(struct airoha_foe_bridge *br,
					    struct ethhdr *eh)
{
	br->dest_mac_hi = get_unaligned_be32(eh->h_dest);
	br->dest_mac_lo = get_unaligned_be16(eh->h_dest + 4);
	br->src_mac_hi = get_unaligned_be16(eh->h_source);
	br->src_mac_lo = get_unaligned_be32(eh->h_source + 2);
}

static struct airoha_gdm_dev *airoha_ppe_xpon_port(struct airoha_eth *eth)
{
	struct airoha_gdm_port *port;
	struct airoha_gdm_dev *dev;

	if (!eth->ports || eth->soc->max_gdm_ports < AIROHA_GDM2_IDX)
		return NULL;

	port = eth->ports[AIROHA_GDM2_IDX - 1];
	dev = port ? port->devs[0] : NULL;
	if (!dev || !test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags) ||
	    READ_ONCE(dev->xpon_mode) != XPON_MODE_GPON)
		return NULL;

	return dev;
}

static bool airoha_ppe_vlan_affected(const struct airoha_ppe_vlan_path *path)
{
	return path->ingress_xpon || path->egress_xpon;
}

/* Resolve the same cookie as the software TX path, before changing the VID. */
static int airoha_ppe_vlan_tx(struct airoha_gdm_dev *dev, bool tagged,
			      __be16 proto, u16 *tci, u16 wire_id,
			      struct airoha_xpon_tx_info *info,
			      struct xpon_vlan_rule *treatment)
{
	struct xpon_vlan_config config;
	struct airoha_xpon_vlan_packet packet = {
		.tpid[0] = proto, .tci[0] = *tci, .tags = tagged,
	};
	int ret, index;

	memset(treatment, 0, sizeof(*treatment));
	spin_lock_bh(&dev->xpon_service_lock);
	ret = airoha_xpon_vlan_lookup_tags(&dev->xpon_vlans, &packet, wire_id,
					   false, &config);
	if (ret > 0 && config.upstream.drop)
		ret = -EACCES;
	if (ret > 0) {
		index = airoha_xpon_find_cookie(&dev->xpon_services, config.cookie);
		if (index < 0 || dev->xpon_services.rules[index].gem_port_id !=
				 config.wire_id) {
			ret = -ENOENT;
		} else {
			const struct airoha_xpon_service_cfg *service;

			service = &dev->xpon_services.rules[index];
			*info = (struct airoha_xpon_tx_info) {
				.gem_port_id = service->gem_port_id,
				.tcont = service->tcont,
				.queue = service->queue,
			};
			*treatment = config.upstream;
			*tci = (*tci & ~treatment->new_tci_mask) | treatment->new_tci;
		}
	}
	spin_unlock_bh(&dev->xpon_service_lock);
	return ret;
}

static int airoha_ppe_vlan_device(struct airoha_eth *eth, struct net_device *dev,
				  bool *xpon, u16 *gem)
{
	struct xpon_endpoint_config endpoint;
	struct airoha_gdm_dev *gdm;
	struct net_device *lower;

	*xpon = false;
	*gem = U16_MAX;
	if (!dev)
		return 0;

	while (is_vlan_dev(dev))
		dev = vlan_dev_real_dev(dev);

	if (!xpon_endpoint_get_path(dev, &lower, &endpoint)) {
		if (endpoint.type != XPON_ENDPOINT_GEM || !endpoint.enabled)
			return -EOPNOTSUPP;
		dev = lower;
		*gem = endpoint.wire_id;
	}
	gdm = airoha_gdm_from_netdev(dev);
	*xpon = gdm && gdm->eth == eth &&
		gdm->port->id == AIROHA_GDM2_IDX && airoha_ppe_xpon_port(eth);

	return 0;
}

/* A logical VLAN ingress has already consumed its tag in the network stack. */
static int airoha_ppe_v1_vlan_ingress(struct airoha_eth *eth,
				      struct flow_rule *rule,
				      struct net_device *dev,
				      struct airoha_ppe_vlan_path *path)
{
	if (eth->soc->foe_format != AIROHA_FOE_FORMAT_V1 ||
	    !path->ingress_xpon || !dev || !is_vlan_dev(dev))
		return 0;

#if IS_ENABLED(CONFIG_VLAN_8021Q)
	/* vlan_dev_real_dev() skips stacked VLANs. Check the immediate lower. */
	if (is_vlan_dev(vlan_dev_priv(dev)->real_dev) ||
	    vlan_dev_vlan_proto(dev) != htons(ETH_P_8021Q) ||
	    flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN))
		return -EOPNOTSUPP;

	path->ingress_vlan_ifindex = dev->ifindex;
	path->ingress_lower_ifindex = vlan_dev_priv(dev)->real_dev->ifindex;
#else
	return -EOPNOTSUPP;
#endif
	path->logical_vlan_pop = true;
	path->match_tpid = vlan_dev_vlan_proto(dev);
	path->match_tci = vlan_dev_vlan_id(dev);
	path->match_mask = VLAN_VID_MASK;

	return 0;
}

/* A redirect to a VLAN upper implies a tag even without a TC VLAN_PUSH. */
static int airoha_ppe_v1_vlan_egress(struct airoha_eth *eth,
				     struct net_device *dev,
				     struct airoha_ppe_vlan_path *path,
				     int depth)
{
	if (eth->soc->foe_format != AIROHA_FOE_FORMAT_V1 ||
	    !path->egress_xpon || !dev || !is_vlan_dev(dev))
		return 0;

	if (depth || path->output_tagged || is_vlan_dev(vlan_dev_real_dev(dev)) ||
	    vlan_dev_vlan_proto(dev) != htons(ETH_P_8021Q))
		return -EOPNOTSUPP;

#if IS_ENABLED(CONFIG_VLAN_8021Q)
	/* The L3 hardware key cannot represent skb priority mappings. */
	if (READ_ONCE(vlan_dev_priv(dev)->nr_egress_mappings))
		return -EOPNOTSUPP;
#endif

	path->output_tagged = true;
	path->output_tpid = vlan_dev_vlan_proto(dev);
	path->output_tci = vlan_dev_vlan_id(dev);

	return 0;
}

/* Normalize the TC output before composing it with the OMCI treatment. */
static int airoha_ppe_vlan_path(struct airoha_eth *eth, struct flow_rule *rule,
				struct net_device *odev, bool bridge,
				struct airoha_ppe_vlan_path *path,
				struct net_device *idev)
{
	struct flow_action_entry *act;
	bool vlan_action = false;
	int i, ret, depth;

	memset(path, 0, sizeof(*path));
	ret = airoha_ppe_vlan_device(eth, odev, &path->egress_xpon,
				     &path->egress_gem);
	if (ret)
		return ret;

	ret = airoha_ppe_vlan_device(eth, idev, &path->ingress_xpon,
				     &path->ingress_gem);
	if (ret)
		return ret;

	if (odev && flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META)) {
		struct flow_match_meta match;
		struct net_device *idev;

		flow_rule_match_meta(rule, &match);
		rcu_read_lock();
		idev = dev_get_by_index_rcu(dev_net(odev), match.key->ingress_ifindex);
		ret = airoha_ppe_vlan_device(eth, idev, &path->ingress_xpon,
					     &path->ingress_gem);
		if (!ret)
			ret = airoha_ppe_v1_vlan_ingress(eth, rule, idev, path);
		rcu_read_unlock();
	} else {
		ret = airoha_ppe_v1_vlan_ingress(eth, rule, idev, path);
	}
	if (ret)
		return ret;
	if (!airoha_ppe_vlan_affected(path))
		return 0;

	if (eth->soc->foe_format != AIROHA_FOE_FORMAT_V1 &&
	    !airoha_is(eth, 7523, 7552))
		return -EOPNOTSUPP;

	if (path->ingress_xpon && path->egress_xpon)
		return -EOPNOTSUPP;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CVLAN))
		return -EOPNOTSUPP;

	path->output_dsa = odev && dsa_user_dev_check(odev);
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN)) {
		struct flow_match_vlan match;

		flow_rule_match_vlan(rule, &match);
		if (match.mask->vlan_id != VLAN_VID_MASK)
			return -EOPNOTSUPP;

		path->match_tagged = true;
		path->match_tpid = match.key->vlan_tpid ?: htons(ETH_P_8021Q);
		path->match_tci = match.key->vlan_id |
			FIELD_PREP(VLAN_PRIO_MASK, match.key->vlan_priority);

		/* PCP is not part of the L3 hardware key. */
		if (match.mask->vlan_priority)
			return -EOPNOTSUPP;

		path->match_mask = VLAN_VID_MASK;
	}
	depth = path->match_tagged;
	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_VLAN_POP:
			if (!depth) {
				if (!path->ingress_xpon || vlan_action ||
				    path->logical_vlan_pop)
					return -EOPNOTSUPP;
				/*
				 * A logical xPON VLAN pop may lack a hardware
				 * VLAN match. Validate the physical tag and
				 * ingress GEM when the hardware learns the flow.
				 */
				path->logical_vlan_pop = true;
				vlan_action = true;
				path->output_tagged = false;
				break;
			}

			depth--;
			path->output_tagged = false;
			vlan_action = true;
			break;
		case FLOW_ACTION_VLAN_PUSH:
			if (depth)
				return -EOPNOTSUPP;

			depth++;
			path->output_tagged = true;
			path->output_tpid = act->vlan.proto;
			path->output_tci = act->vlan.vid |
				FIELD_PREP(VLAN_PRIO_MASK, act->vlan.prio);
			vlan_action = true;
			break;
		default:
			break;
		}
	}

	if (bridge && !vlan_action && path->match_tagged) {
		path->bridge_preserve = true;
		path->output_tagged = true;
		path->output_tpid = path->match_tpid;
		path->output_tci = path->match_tci;
	}

	ret = airoha_ppe_v1_vlan_egress(eth, odev, path, depth);
	if (ret)
		return ret;

	if (path->output_tagged && path->output_tpid != htons(ETH_P_8021Q))
		return -EOPNOTSUPP;

	return 0;
}

/* Both entry formats select the 802.1Q TPID register through VPM=1. */
static int airoha_ppe_vlan_encode(struct airoha_eth *eth,
				  struct airoha_foe_entry *entry,
				  const struct airoha_ppe_vlan_path *path,
				  u16 tci, bool keep_pcp,
				  const struct airoha_xpon_tx_info *info)
{
	bool v1 = eth->soc->foe_format == AIROHA_FOE_FORMAT_V1;
	struct airoha_foe_mac_info_common *l2;
	u32 *ib2, *data;
	int type;

	if (v1) {
		ib2 = airoha_foe_v1_ib2(entry);
		data = airoha_foe_v1_data(entry);

		if (path->output_tagged) {
			entry->ib1 &= ~(AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER |
					AIROHA_FOE_IB1_BIND_VPM);
			entry->ib1 |= FIELD_PREP(AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER, 1) |
				      FIELD_PREP(AIROHA_FOE_IB1_BIND_VPM, 1);
			airoha_foe_v1_l2_set(entry, 0, AIROHA_FOE_L2_VLAN1, tci);
			if (path->output_dsa)
				/* MT7530 special-tag VPM=1 restores the customer TPID. */
				airoha_foe_v1_l2(entry)[0] |=
					FIELD_PREP(AIROHA_FOE_L2_ETYPE, BIT(8));
		}

		*ib2 &= ~AIROHA_FOE_V1_IB2_PCP;
		if (keep_pcp)
			*ib2 |= AIROHA_FOE_V1_IB2_PCP;

		if (info) {
			*data &= ~(AIROHA_FOE_V1_CHANNEL | AIROHA_FOE_V1_SHAPER_ID);
			*data |= FIELD_PREP(AIROHA_FOE_V1_CHANNEL, info->tcont);
			*ib2 &= ~(AIROHA_FOE_V1_IB2_QID | AIROHA_FOE_V1_IB2_PSE_PORT |
				  AIROHA_FOE_V1_IB2_PSE_QOS);
			*ib2 |= FIELD_PREP(AIROHA_FOE_V1_IB2_QID, info->queue) |
				FIELD_PREP(AIROHA_FOE_V1_IB2_PSE_PORT,
					   AIROHA_FOE_V1_FP_QDMA_HW) |
				AIROHA_FOE_V1_IB2_PSE_QOS;
			airoha_foe_v1_l2_set(entry, 0, AIROHA_FOE_L2_ETYPE,
					     info->gem_port_id);
		}

		return 0;
	}

	type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1);
	if (type == PPE_PKT_TYPE_BRIDGE) {
		l2 = &entry->bridge.l2.common;
		ib2 = &entry->bridge.ib2;
		data = &entry->bridge.data;
	} else if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
		l2 = &entry->ipv6.l2;
		ib2 = &entry->ipv6.ib2;
		data = &entry->ipv6.data;
	} else {
		l2 = &entry->ipv4.l2.common;
		ib2 = &entry->ipv4.ib2;
		data = &entry->ipv4.data;
	}

	if (path->output_tagged) {
		entry->ib1 &= ~(AIROHA_FOE_IB1_BIND_VLAN_LAYER | AIROHA_FOE_IB1_BIND_VPM);
		entry->ib1 |= FIELD_PREP(AIROHA_FOE_IB1_BIND_VLAN_LAYER, 1) |
			      FIELD_PREP(AIROHA_FOE_IB1_BIND_VPM, 1);
		l2->vlan1 = tci;
	}

	*ib2 &= ~AIROHA_FOE_IB2_PCP;
	if (keep_pcp)
		*ib2 |= AIROHA_FOE_IB2_PCP;

	if (info) {
		l2->etype = info->gem_port_id;
		*data &= ~(AIROHA_FOE_CHANNEL | AIROHA_FOE_QID);
		*data |= FIELD_PREP(AIROHA_FOE_CHANNEL, info->tcont) |
			 FIELD_PREP(AIROHA_FOE_QID, info->queue);
		*ib2 &= ~AIROHA_FOE_IB2_NBQ;
		*ib2 |= FIELD_PREP(AIROHA_FOE_IB2_NBQ, info->tcont);
	}

	return 0;
}

/* Require a single hardware action for every PCP/DEI value of this flow. */
static int airoha_ppe_vlan_rewrite(struct airoha_gdm_dev *port,
				   struct airoha_ppe_vlan_path *path,
				   struct airoha_xpon_tx_info *info,
				   u16 *output, bool *keep_pcp)
{
	const u16 pbits = VLAN_PRIO_MASK | VLAN_CFI_MASK;
	struct xpon_vlan_rule treatment;
	struct airoha_xpon_tx_info first = {};
	u16 values[16];
	bool preserve = true, constant = true;
	int i, ret;

	for (i = 0; i < (path->bridge_preserve ? 16 : 1); i++) {
		struct airoha_xpon_tx_info candidate = {};
		u16 input = path->bridge_preserve ?
			    (path->output_tci & ~pbits) | (i << (VLAN_PRIO_SHIFT - 1)) :
			    path->output_tci;

		values[i] = input;
		ret = airoha_ppe_vlan_tx(port, path->output_tagged, path->output_tpid,
					 &values[i], path->egress_gem, &candidate, &treatment);
		if (ret < 0)
			return ret;

		if (!ret) {
			/* Endpoint fields were validated when the template was built. */
			if (path->egress_gem != U16_MAX) {
				candidate = *info;
			} else {
				struct net_device *netdev = netdev_from_priv(port);
				bool tagged = path->output_tagged;
				u16 vid = input & VLAN_VID_MASK;
				u8 pcp = FIELD_GET(VLAN_PRIO_MASK, input);

				ret = airoha_eth_xpon_get_tx_info(netdev, tagged,
								  vid, tagged, pcp, &candidate);
				if (ret)
					return ret;
			}
		}

		if (treatment.new_tpid && treatment.new_tpid != htons(ETH_P_8021Q))
			return -EOPNOTSUPP;

		if (!i)
			first = candidate;
		else if (candidate.gem_port_id != first.gem_port_id ||
			 candidate.tcont != first.tcont || candidate.queue != first.queue ||
			 ((values[i] ^ values[0]) & VLAN_VID_MASK))
			return -EOPNOTSUPP;

		preserve &= !((values[i] ^ input) & pbits);
		constant &= !((values[i] ^ values[0]) & pbits);
	}

	if (path->bridge_preserve && !preserve && !constant)
		return -EOPNOTSUPP;

	if (first.oam || first.tag || first.gem_port_id >= 4096 ||
	    first.tcont >= 32 || first.queue >= 8)
		return -EOPNOTSUPP;

	*keep_pcp = path->bridge_preserve && preserve;
	*output = values[0];
	*info = first;

	return 0;
}

static int airoha_ppe_vlan_read(struct sk_buff *skb, __be16 *proto, u16 *tci)
{
	struct vlan_ethhdr buffer;
	const struct vlan_ethhdr *vh;
	int offset = skb_mac_header_was_set(skb) ? skb_mac_offset(skb) : 0;

	vh = skb_header_pointer(skb, offset, ETH_HLEN, &buffer);
	if (!vh)
		return -EINVAL;

	if (skb_vlan_tag_present(skb)) {
		if (eth_type_vlan(vh->h_vlan_proto))
			return -EOPNOTSUPP;

		*proto = skb->vlan_proto;
		*tci = skb_vlan_tag_get(skb);

		return 1;
	}

	if (!eth_type_vlan(vh->h_vlan_proto))
		return 0;

	vh = skb_header_pointer(skb, offset, VLAN_ETH_HLEN, &buffer);
	if (!vh)
		return -EINVAL;

	if (eth_type_vlan(vh->h_vlan_encapsulated_proto))
		return -EOPNOTSUPP;

	*proto = vh->h_vlan_proto;
	*tci = ntohs(vh->h_vlan_TCI);

	return 1;
}

/* Validate the VLAN upper recorded by the flow, not just the physical GDM. */
static bool airoha_ppe_xpon_ingress_vlan_valid(const struct airoha_ppe_vlan_path *path,
					       struct net_device *dev, u16 gem,
					       __be16 proto, u16 vid)
{
	struct net_device *vlan_dev;
#if IS_ENABLED(CONFIG_VLAN_8021Q)
	struct xpon_endpoint_config endpoint;
	struct net_device *lower, *physical;
#endif

	if (!path->ingress_vlan_ifindex) {
		vlan_dev = __vlan_find_dev_deep_rcu(dev, proto, vid);
		return vlan_dev && netif_running(vlan_dev);
	}

#if IS_ENABLED(CONFIG_VLAN_8021Q)
	vlan_dev = dev_get_by_index_rcu(dev_net(dev), path->ingress_vlan_ifindex);
	if (!vlan_dev || !is_vlan_dev(vlan_dev) || !netif_running(vlan_dev) ||
	    vlan_dev_vlan_id(vlan_dev) != vid ||
	    vlan_dev_vlan_proto(vlan_dev) != proto)
		return false;

	lower = vlan_dev_priv(vlan_dev)->real_dev;
	if (lower->ifindex != path->ingress_lower_ifindex ||
	    is_vlan_dev(lower) || !netif_running(lower) ||
	    __vlan_find_dev_deep_rcu(lower, proto, vid) != vlan_dev)
		return false;

	if (lower == dev)
		return path->ingress_gem == U16_MAX;

	/* GEM endpoints receive data after PPE processing on the physical GDM. */
	if (xpon_endpoint_get_path(lower, &physical, &endpoint))
		return false;

	return physical == dev && endpoint.type == XPON_ENDPOINT_GEM &&
	       endpoint.enabled && endpoint.wire_id == gem &&
	       path->ingress_gem == gem;
#else
	return false;
#endif
}

/* A VLAN device removes the tag after PPE RX, not before FOE learning. */
static bool airoha_ppe_xpon_logical_pop_match(struct airoha_ppe *ppe,
					     const struct airoha_ppe_vlan_path *path,
					     struct sk_buff *skb, u16 gem,
					     __be16 proto, u16 tci)
{
	struct airoha_gdm_dev *port = airoha_ppe_xpon_port(ppe->eth);
	struct xpon_vlan_config config;
	bool diag = ppe->eth->soc->foe_format == AIROHA_FOE_FORMAT_V1 &&
		    READ_ONCE(ppe->v1.diag_enabled);
	bool valid = false;
	u16 vid = tci & VLAN_VID_MASK;
	int i, ret;

	if (!port || !skb->dev || skb->dev != netdev_from_priv(port) ||
	    proto != htons(ETH_P_8021Q)) {
		if (diag)
			atomic_inc(&ppe->v1.pop_bad_dev);
		return false;
	}

	/* Do not bind a VLAN with no corresponding Linux ingress device. */
	rcu_read_lock();
	valid = airoha_ppe_xpon_ingress_vlan_valid(path, skb->dev, gem,
						   proto, vid);
	rcu_read_unlock();
	if (!valid) {
		if (diag)
			atomic_inc(&ppe->v1.pop_no_vlan);
		return false;
	}

	/* GEM/VID identify downstream service; PCP is an upstream TX selector. */
	valid = false;
	spin_lock_bh(&port->xpon_service_lock);
	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		const struct airoha_xpon_service_cfg *svc =
			&port->xpon_services.rules[i];

		if (!svc->valid || svc->gem_port_id != gem ||
		    (svc->vlan_valid && svc->vlan_id != vid))
			continue;

		valid = true;
		break;
	}

	if (!valid && diag)
		atomic_inc(&ppe->v1.pop_no_service);

	if (valid) {
		const u16 pbits = VLAN_PRIO_MASK | VLAN_CFI_MASK;
		/* PPE L3 keys do not distinguish PCP/DEI on GPON ingress. */
		for (i = 0; i < 16; i++) {
			u16 wire_tci = (tci & ~pbits) |
				       (i << (VLAN_PRIO_SHIFT - 1));
			ret = airoha_xpon_vlan_lookup(&port->xpon_vlans, proto,
					             wire_tci, gem, true, &config);
			if (ret < 0 || (ret > 0 &&
			    (config.downstream.drop || config.downstream.new_tpid ||
			     config.downstream.new_tci_mask))) {
				if (diag)
					atomic_inc(&ppe->v1.pop_treatment);
				valid = false;
				break;
			}
		}
	}
	spin_unlock_bh(&port->xpon_service_lock);

	return valid;
}

/* Match the logical ingress key, but keep the hardware's original wire key. */
static bool airoha_ppe_vlan_match(struct airoha_ppe *ppe,
				  const struct airoha_ppe_vlan_path *path,
				  struct sk_buff *skb, u16 gem,
				  u16 *output, bool *keep_pcp)
{
	const u16 pbits = VLAN_PRIO_MASK | VLAN_CFI_MASK;
	struct airoha_gdm_dev *port = airoha_ppe_xpon_port(ppe->eth);
	bool preserve = true, constant = true;
	bool from_xpon = gem != AIROHA_PPE_RX_GEM_NONE;
	__be16 proto;
	u16 tci, first = 0;
	int tagged, i;

	if (!airoha_ppe_vlan_affected(path))
		return !from_xpon;

	if (path->ingress_xpon != from_xpon ||
	    (path->ingress_xpon && path->ingress_gem != U16_MAX &&
	     path->ingress_gem != gem))
		return false;

	tagged = airoha_ppe_vlan_read(skb, &proto, &tci);
	if (tagged < 0)
		return false;

	/* Netfilter has already popped the VLAN at its logical ingress. */
	if (path->ingress_xpon && path->logical_vlan_pop &&
	    !path->match_tagged) {
		if (tagged != 1)
			return false;
		if (path->match_mask &&
		    (proto != path->match_tpid ||
		     ((tci ^ path->match_tci) & path->match_mask)))
			return false;

		return airoha_ppe_xpon_logical_pop_match(ppe, path, skb, gem,
							proto, tci);
	}

	if (tagged != path->match_tagged)
		return false;

	if (!tagged)
		return true;

	if (!path->ingress_xpon)
		return proto == path->match_tpid && !((tci ^ path->match_tci) &
						     path->match_mask);

	if (!port)
		return false;

	spin_lock_bh(&port->xpon_service_lock);
	/* PCP/DEI are not part of the L3 hardware key. All values must agree. */
	for (i = 0; i < 16; i++) {
		struct xpon_vlan_config config;
		__be16 logical_proto = proto;
		u16 input = (tci & ~pbits) | (i << (VLAN_PRIO_SHIFT - 1));
		u16 logical = input;

		if (airoha_xpon_vlan_lookup(&port->xpon_vlans, proto, input,
					    gem, true, &config)) {
			const struct xpon_vlan_rule *rule = &config.downstream;

			logical = (input & ~rule->new_tci_mask) | rule->new_tci;
			logical_proto = rule->new_tpid ?: proto;
		}

		if (logical_proto != path->match_tpid ||
		    ((logical ^ path->match_tci) & path->match_mask))
			goto mismatch;

		if (!i)
			first = logical;

		preserve &= !((logical ^ input) & pbits);
		constant &= !((logical ^ first) & pbits);
	}
	spin_unlock_bh(&port->xpon_service_lock);

	if (path->bridge_preserve) {
		if (!preserve && !constant)
			return false;

		*output = first;
		*keep_pcp = preserve;
	}

	return true;
mismatch:
	spin_unlock_bh(&port->xpon_service_lock);

	return false;
}

static int airoha_ppe_vlan_prepare(struct airoha_ppe *ppe,
				   struct airoha_flow_table_entry *flow,
				   struct sk_buff *skb, u16 gem,
				   struct airoha_foe_entry *entry)
{
	struct airoha_ppe_vlan_path *path = &flow->vlan_path;
	struct airoha_eth *eth = ppe->eth;
	struct airoha_xpon_tx_info info = {};
	bool keep_pcp = path->bridge_preserve;
	u16 tci = path->output_tci;
	int ret;

	if (!airoha_ppe_vlan_affected(path))
		return gem == AIROHA_PPE_RX_GEM_NONE ? 0 : -EOPNOTSUPP;

	if (READ_ONCE(eth->xpon_vlan_updating) ||
	    !airoha_ppe_vlan_match(ppe, path, skb, gem, &tci, &keep_pcp))
		return -EAGAIN;

	if (path->egress_xpon) {
		struct airoha_gdm_dev *port = airoha_ppe_xpon_port(eth);
		u32 ib2, data;

		if (!port || READ_ONCE(port->xpon_tx_stopped))
			return -ENETDOWN;

		if (eth->soc->foe_format == AIROHA_FOE_FORMAT_V1) {
			ib2 = *airoha_foe_v1_ib2(entry);
			data = *airoha_foe_v1_data(entry);
			info.gem_port_id = FIELD_GET(AIROHA_FOE_L2_ETYPE,
						     airoha_foe_v1_l2(entry)[0]);
			info.tcont = FIELD_GET(AIROHA_FOE_V1_CHANNEL, data);
			info.queue = FIELD_GET(AIROHA_FOE_V1_IB2_QID, ib2);
		} else {
			int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1);

			if (type == PPE_PKT_TYPE_BRIDGE) {
				data = entry->bridge.data;
				info.gem_port_id = entry->bridge.l2.common.etype;
			} else if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
				data = entry->ipv6.data;
				info.gem_port_id = entry->ipv6.l2.etype;
			} else {
				data = entry->ipv4.data;
				info.gem_port_id = entry->ipv4.l2.common.etype;
			}

			info.tcont = FIELD_GET(AIROHA_FOE_CHANNEL, data);
			info.queue = FIELD_GET(AIROHA_FOE_QID, data);
		}

		ret = airoha_ppe_vlan_rewrite(port, path, &info, &tci, &keep_pcp);
		if (ret)
			return ret;

		return airoha_ppe_vlan_encode(eth, entry, path, tci, keep_pcp, &info);
	}

	return airoha_ppe_vlan_encode(eth, entry, path, tci, keep_pcp, NULL);
}

static int
airoha_ppe_xpon_get_tx_info(struct airoha_eth *eth,
			    struct net_device *netdev,
			    const struct airoha_flow_data *data,
			    struct airoha_xpon_tx_info *info)
{
	int i;

	if (data->vlan.num == 1) {
		struct airoha_gdm_dev *port = airoha_ppe_xpon_port(eth);
		struct xpon_vlan_rule treatment;
		u16 tci = data->vlan.hdr[0].id |
			FIELD_PREP(VLAN_PRIO_MASK, data->vlan.hdr[0].prio);
		int ret;

		if (port && netdev == netdev_from_priv(port)) {
			ret = airoha_ppe_vlan_tx(port, true, data->vlan.hdr[0].proto,
						 &tci, U16_MAX, info, &treatment);
			if (ret)
				return ret < 0 ? ret : 0;
		}
	}

	for (i = data->vlan.num - 1; i >= 0; i--) {
		const typeof(data->vlan.hdr[0]) *vlan = &data->vlan.hdr[i];

		if (!eth->ppe_host_ops->xpon_get_tx_info(netdev, true, vlan->id,
							 true, vlan->prio, info))
			return 0;
	}

	return eth->ppe_host_ops->xpon_get_tx_info(netdev, false, 0, false, 0, info);
}

/* EN7580 has a three-bit force port, followed immediately by FQOS. */
#define EN7580_FOE_IB2_PSE_PORT	GENMASK(7, 5)
#define EN7580_FOE_IB2_PSE_QOS	BIT(8)
#define EN7580_FOE_IB2_MULTICAST	BIT(10)

static int airoha_foe_entry_set_wdma(struct airoha_eth *eth,
				     const struct airoha_wdma_info *info,
				     u32 *ib2, u32 *qdata)
{
	u8 ring = info->idx * 2 + info->queue;

	if (info->idx > 1 || info->queue > 1 ||
	    info->wcid > 0xff || info->bss > 0x3f)
		return -EOPNOTSUPP;

	if (airoha_is(eth, 7523)) {
		*ib2 |= FIELD_PREP(AIROHA_FOE_IB2_NBQ, ring) |
			FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT, FE_PSE_PORT_GDM3) |
			AIROHA_FOE_IB2_PSE_QOS;
		*qdata |= FIELD_PREP(AIROHA_FOE_CHANNEL, 6 + ring);
	} else if (airoha_is(eth, 7580)) {
		/* The SDK routes the four WDMA RX rings through GDM3/NBQ. */
		*ib2 = FIELD_PREP(AIROHA_FOE_IB2_NBQ, ring) |
			FIELD_PREP(EN7580_FOE_IB2_PSE_PORT, FE_PSE_PORT_GDM3) |
			EN7580_FOE_IB2_PSE_QOS;
	} else {
		return -EOPNOTSUPP;
	}

	return (info->wcid << 6) | info->bss;
}

static int airoha_ppe_foe_entry_prepare(struct airoha_eth *eth,
					struct airoha_foe_entry *hwe,
					struct net_device *netdev, int type,
					struct airoha_flow_data *data,
					int l4proto, u8 dsfield)
{
	struct airoha_xpon_tx_info xpon = {};
	struct xpon_endpoint_config endpoint;
	struct net_device *lower;
	u32 qdata = FIELD_PREP(AIROHA_FOE_SHAPER_ID, 0x7f), ports_pad, val;
	int wlan_etype = -EINVAL, dsa_port = airoha_get_dsa_port(&netdev);
	int wifi_idx = -1;
	struct airoha_foe_mac_info_common *l2;
	bool xpon_flow = false;
	u8 smac_id = 0xf;

	if (netdev && !xpon_endpoint_get_path(netdev, &lower, &endpoint)) {
		if (endpoint.type != XPON_ENDPOINT_GEM || !endpoint.enabled)
			return -EOPNOTSUPP;
		netdev = lower;
		xpon.gem_port_id = endpoint.wire_id;
		xpon.tcont = endpoint.channel;
		xpon.queue = endpoint.queue;
		xpon_flow = true;
	}

	memset(hwe, 0, sizeof(*hwe));

	val = FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE, AIROHA_FOE_STATE_BIND) |
	      FIELD_PREP(AIROHA_FOE_IB1_BIND_PACKET_TYPE, type) |
	      FIELD_PREP(AIROHA_FOE_IB1_BIND_UDP, l4proto == IPPROTO_UDP) |
	      FIELD_PREP(AIROHA_FOE_IB1_BIND_VLAN_LAYER, data->vlan.num) |
	      FIELD_PREP(AIROHA_FOE_IB1_BIND_VPM, data->vlan.num) |
	      FIELD_PREP(AIROHA_FOE_IB1_BIND_PPPOE, data->pppoe.num) |
	      AIROHA_FOE_IB1_BIND_TTL;
	hwe->ib1 = val;

	/* EN7523 vendor entries use PORT_AG=0 (account group); mainline's 0x1f
	 * yields ib2=0x3e240 vs the vendor's 0x240 for the same flow.
	 */
	val = FIELD_PREP(AIROHA_FOE_IB2_PORT_AG,
			 airoha_is(eth, 7523) ? 0x0 : 0x1f);
	if (netdev) {
		struct airoha_wdma_info info = {};

		if (!airoha_ppe_get_wdma_info(netdev, data->eth.h_dest,
					      &info)) {
			if (airoha_is(eth, 7523, 7580)) {
				wlan_etype = airoha_foe_entry_set_wdma(eth, &info,
								       &val, &qdata);
				if (wlan_etype < 0)
					return wlan_etype;
				goto wlan_done;
			}
			val |= FIELD_PREP(AIROHA_FOE_IB2_NBQ, info.idx) |
			       FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT,
					  airoha_is(eth, 7523) ?
					  FE_PSE_PORT_GDM3 :
					  FE_PSE_PORT_CDM4);
			if (airoha_is(eth, 7523))
				val |= AIROHA_FOE_IB2_PSE_QOS;
			qdata |= FIELD_PREP(AIROHA_FOE_ACTDP, info.bss);
			wlan_etype = FIELD_PREP(AIROHA_FOE_MAC_WDMA_BAND,
						info.idx) |
				     FIELD_PREP(AIROHA_FOE_MAC_WDMA_WCID,
						info.wcid);
		} else {
			struct airoha_gdm_dev *dev = netdev_priv(netdev);
			struct airoha_gdm_port *port;
			u8 pse_port, channel, priority;

			if (airoha_whnat_active())
				wifi_idx = airoha_whnat_vif_index(eth->ppe,
								  netdev);
			if (wifi_idx >= 0) {
				/* CPU-assisted WiFi egress retains the vif in a VLAN tag. */
				if (airoha_is(eth, 7523) ||
				    data->vlan.num || data->pppoe.num ||
				    type != PPE_PKT_TYPE_IPV4_HNAPT)
					return -EOPNOTSUPP;
				/* EN7580: disable both six-bit meter/account groups. */
				val = GENMASK(23, 12);
				wlan_etype = AIROHA_WHNAT_ETYPE;
				hwe->ib1 |= FIELD_PREP(AIROHA_FOE_IB1_BIND_VPM, 1) |
					    FIELD_PREP(AIROHA_FOE_IB1_BIND_VLAN_LAYER, 1);
				goto wlan_done;
			}

			if (!eth->ppe_host_ops->is_valid_gdm_dev(eth, dev))
				return -EINVAL;

			port = dev->port;
			if (!port) {
				dev_err(eth->dev, "GDM device without parent port during FOE prepare\n");
				return -EINVAL;
			}

			if (airoha_is(eth, 7523, 7552) &&
			    test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags) &&
			    dev->xpon_mode == XPON_MODE_GPON) {
				int ret;

				ret = xpon_flow ? 0 :
					airoha_ppe_xpon_get_tx_info(eth, netdev, data, &xpon);
				if (ret)
					return ret;
				xpon_flow = true;
			}

			if (dsa_port >= 0 || airoha_is_lan_gdm_dev(dev))
				pse_port = port->id == 4 ? FE_PSE_PORT_GDM4
							 : port->id;
			else
				pse_port = 2; /* uplink relies on GDM2
					       * loopback
					       */

			/* GPON hardware forwarding must carry the same T-CONT,
			 * queue and NBOQ metadata as CPU-originated descriptors.
			 */
			if (xpon_flow) {
				channel = xpon.tcont;
				priority = xpon.queue;
			} else {
				channel = dsa_port >= 0 ? dsa_port : port->id;
				channel %= AIROHA_NUM_QOS_CHANNELS;
				priority = rt_tos2priority(dsfield);
				priority %= AIROHA_NUM_QOS_QUEUES;
			}
			qdata |= FIELD_PREP(AIROHA_FOE_CHANNEL, channel) |
				 FIELD_PREP(AIROHA_FOE_QID, priority);

			val |= FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT, pse_port) |
			       FIELD_PREP(AIROHA_FOE_IB2_DSCP, dsfield) |
			       AIROHA_FOE_IB2_PSE_QOS;
			/* For downlink traffic consume SRAM memory for hw
			 * forwarding descriptors queue.
			 */
			/* The vendor SDK defines SUPPORT_FAST_PATH only for
			 * EN7580/EN7581/AN7583. EN7523 and AN7552 use the normal
			 * PPE-to-QDMA path; setting FAST_PATH makes a bound FOE
			 * entry consume an unsupported descriptor path and drops
			 * the flow as soon as it transitions to BIND.
			 */
			if (!airoha_is(eth, 7523, 7552) &&
			    airoha_is_lan_gdm_dev(dev))
				val |= AIROHA_FOE_IB2_FAST_PATH;
			if (xpon_flow)
				val |= FIELD_PREP(AIROHA_FOE_IB2_NBQ, xpon.tcont);
			else if (dsa_port >= 0)
				val |= FIELD_PREP(AIROHA_FOE_IB2_NBQ,
						  dsa_port);
			else if (airoha_is(eth, 7523) &&
				 port->id == AIROHA_GDM3_IDX &&
				 dev->nbq != 0)
				val |= FIELD_PREP(AIROHA_FOE_IB2_NBQ, dev->nbq);

			smac_id = port->id;
			dev_dbg(eth->dev,
				 "foe_prepare: port_id=%d dev_nbq=%d dsa_port=%d ib2=%08x nbq=%lu xpon=%u gem=%u channel=%u queue=%u\n",
				 port->id, dev->nbq, dsa_port, val,
				 FIELD_GET(AIROHA_FOE_IB2_NBQ, val), xpon_flow,
				 xpon.gem_port_id, channel, priority);
		}
	}

wlan_done:
	if (is_multicast_ether_addr(data->eth.h_dest))
		val |= airoha_is(eth, 7580) ?
			EN7580_FOE_IB2_MULTICAST : AIROHA_FOE_IB2_MULTICAST;

	ports_pad = 0xa5a5a500 | (l4proto & 0xff);
	if (type == PPE_PKT_TYPE_IPV4_ROUTE)
		hwe->ipv4.orig_tuple.ports = ports_pad;
	if (type == PPE_PKT_TYPE_IPV6_ROUTE_3T)
		hwe->ipv6.ports = ports_pad;

	if (type == PPE_PKT_TYPE_BRIDGE) {
		airoha_ppe_foe_set_bridge_addrs(&hwe->bridge, &data->eth);
		hwe->bridge.data = qdata;
		hwe->bridge.ib2 = val;
		l2 = &hwe->bridge.l2.common;
	} else if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
		hwe->ipv6.data = qdata;
		hwe->ipv6.ib2 = val;
		l2 = &hwe->ipv6.l2;
		l2->etype = ETH_P_IPV6;
	} else {
		hwe->ipv4.data = qdata;
		hwe->ipv4.ib2 = val;
		l2 = &hwe->ipv4.l2.common;
		l2->etype = ETH_P_IP;
	}

	l2->dest_mac_hi = get_unaligned_be32(data->eth.h_dest);
	l2->dest_mac_lo = get_unaligned_be16(data->eth.h_dest + 4);
	if (type <= PPE_PKT_TYPE_IPV4_DSLITE) {
		struct airoha_foe_mac_info *mac_info;

		l2->src_mac_hi = get_unaligned_be32(data->eth.h_source);
		hwe->ipv4.l2.src_mac_lo =
			get_unaligned_be16(data->eth.h_source + 4);

		mac_info = (struct airoha_foe_mac_info *)l2;
		mac_info->pppoe_id = data->pppoe.sid;
	} else {
		l2->src_mac_hi = FIELD_PREP(AIROHA_FOE_MAC_SMAC_ID, smac_id) |
				 FIELD_PREP(AIROHA_FOE_MAC_PPPOE_ID,
					    data->pppoe.sid);
	}

	if (wifi_idx >= 0) {
		l2->vlan1 = wifi_idx;
	} else if (data->vlan.num) {
		l2->vlan1 = data->vlan.hdr[0].id |
			FIELD_PREP(VLAN_PRIO_MASK, data->vlan.hdr[0].prio);
		if (data->vlan.num == 2)
			l2->vlan2 = data->vlan.hdr[1].id;
	}

	if (wlan_etype >= 0) {
		l2->etype = wlan_etype;
	} else if (dsa_port >= 0) {
		l2->etype = BIT(dsa_port);
		l2->etype |= !data->vlan.num ? BIT(15) : 0;
	} else if (xpon_flow) {
		/* EN7523 reuses the FOE EtherType field as the GPON GEM tag. */
		l2->etype = xpon.gem_port_id;
	} else if (data->pppoe.num) {
		l2->etype = ETH_P_PPP_SES;
	}

	return 0;
}

static int airoha_ppe_foe_entry_set_ipv4_tuple(struct airoha_foe_entry *hwe,
					       struct airoha_flow_data *data,
					       bool egress)
{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
	struct airoha_foe_ipv4_tuple *t;

	switch (type) {
	case PPE_PKT_TYPE_IPV4_HNAPT:
		if (egress) {
			t = &hwe->ipv4.new_tuple;
			break;
		}
		fallthrough;
	case PPE_PKT_TYPE_IPV4_DSLITE:
	case PPE_PKT_TYPE_IPV4_ROUTE:
		t = &hwe->ipv4.orig_tuple;
		break;
	default:
		WARN_ON_ONCE(1);
		return -EINVAL;
	}

	t->src_ip = be32_to_cpu(data->v4.src_addr);
	t->dest_ip = be32_to_cpu(data->v4.dst_addr);

	if (type != PPE_PKT_TYPE_IPV4_ROUTE) {
		t->src_port = be16_to_cpu(data->src_port);
		t->dest_port = be16_to_cpu(data->dst_port);
	}

	return 0;
}

static int airoha_ppe_foe_entry_set_ipv6_tuple(struct airoha_foe_entry *hwe,
					       struct airoha_flow_data *data)

{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
	u32 *src, *dest;

	switch (type) {
	case PPE_PKT_TYPE_IPV6_ROUTE_5T:
	case PPE_PKT_TYPE_IPV6_6RD:
		hwe->ipv6.src_port = be16_to_cpu(data->src_port);
		hwe->ipv6.dest_port = be16_to_cpu(data->dst_port);
		fallthrough;
	case PPE_PKT_TYPE_IPV6_ROUTE_3T:
		src = hwe->ipv6.src_ip;
		dest = hwe->ipv6.dest_ip;
		break;
	default:
		WARN_ON_ONCE(1);
		return -EINVAL;
	}

	ipv6_addr_be32_to_cpu(src, data->v6.src_addr.s6_addr32);
	ipv6_addr_be32_to_cpu(dest, data->v6.dst_addr.s6_addr32);

	return 0;
}

static u32 airoha_ppe_foe_get_entry_hash(struct airoha_ppe *ppe,
					 struct airoha_foe_entry *hwe)
{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
	u32 ppe_num_entries = airoha_ppe_get_total_num_entries(ppe);
	u32 hash, hv1, hv2, hv3;

	switch (type) {
	case PPE_PKT_TYPE_IPV4_ROUTE:
	case PPE_PKT_TYPE_IPV4_HNAPT:
		hv1 = hwe->ipv4.orig_tuple.ports;
		hv2 = hwe->ipv4.orig_tuple.dest_ip;
		hv3 = hwe->ipv4.orig_tuple.src_ip;
		break;
	case PPE_PKT_TYPE_IPV6_ROUTE_3T:
	case PPE_PKT_TYPE_IPV6_ROUTE_5T:
		hv1 = hwe->ipv6.src_ip[3] ^ hwe->ipv6.dest_ip[3];
		hv1 ^= hwe->ipv6.ports;

		hv2 = hwe->ipv6.src_ip[2] ^ hwe->ipv6.dest_ip[2];
		hv2 ^= hwe->ipv6.dest_ip[0];

		hv3 = hwe->ipv6.src_ip[1] ^ hwe->ipv6.dest_ip[1];
		hv3 ^= hwe->ipv6.src_ip[0];
		break;
	case PPE_PKT_TYPE_BRIDGE: {
		struct airoha_foe_mac_info *l2 = &hwe->bridge.l2;

		hv1 = l2->common.src_mac_hi & 0xffff;
		hv1 = hv1 << 16 | l2->src_mac_lo;

		hv2 = l2->common.dest_mac_lo;
		hv2 = hv2 << 16;
		hv2 = hv2 | ((l2->common.src_mac_hi & 0xffff0000) >> 16);

		hv3 = l2->common.dest_mac_hi;
		break;
	}
	case PPE_PKT_TYPE_IPV4_DSLITE:
	case PPE_PKT_TYPE_IPV6_6RD:
	default:
		WARN_ON_ONCE(1);
		return ppe_num_entries - 1;
	}

	hash = (hv1 & hv2) | ((~hv1) & hv3);
	hash = (hash >> 24) | ((hash & 0xffffff) << 8);
	hash ^= hv1 ^ hv2 ^ hv3;
	hash ^= hash >> 16;

	if (airoha_is(ppe->eth, 7523, 7552)) {
		u32 dram_entries = ppe->eth->soc->ppe_dram_entries;
		u32 sram_entries = airoha_ppe_get_total_sram_num_entries(ppe);

		/* These SoCs have 512 SRAM entries plus a power-of-two DRAM
		 * table. Masking by the combined size would collapse the
		 * software hash into a small subset of foe_flow[]. Use the
		 * DRAM-sized range after the SRAM shadow for these buckets.
		 * The hardware-learned slot still determines where a flow is
		 * committed; this does not change HW/SW index translation.
		 */
		hash &= (dram_entries - 1);
		hash += sram_entries;
	} else {
		/* For EN7581/AN7583, ppe_num_entries is a power of 2,
		 * so the bitwise AND works perfectly across the entire table.
		 */
		hash &= (ppe_num_entries - 1);
	}

	return hash;
}

static int airoha_ppe_foe_get_flow_stats_index(struct airoha_ppe *ppe,
					       u32 sw_idx, u32 *index)
{
	int ppe_num_stats_entries;

	ppe_num_stats_entries = airoha_ppe_get_total_num_stats_entries(ppe);
	if (ppe_num_stats_entries < 0)
		return ppe_num_stats_entries;

	*index = sw_idx >= ppe_num_stats_entries ? sw_idx - ppe->eth->soc->ppe_stats_entries
					       : sw_idx;

	return 0;
}

void airoha_ppe_foe_entry_get_stats(struct airoha_ppe *ppe, u32 sw_idx,
				    struct airoha_foe_stats64 *stats)
{
	struct airoha_eth *eth = ppe->eth;
	int ppe_num_stats_entries;
	struct airoha_npu *npu;
	u32 index;

	ppe_num_stats_entries = airoha_ppe_get_total_num_stats_entries(ppe);
	if (ppe_num_stats_entries <= 0)
		return;

	if (airoha_ppe_foe_get_flow_stats_index(ppe, sw_idx, &index))
		return;

	if (index >= ppe_num_stats_entries)
		return;

	rcu_read_lock();

	npu = rcu_dereference(eth->npu);
	if (npu && ppe->foe_stats) {
		u64 packets = ppe->foe_stats[index].packets;
		u64 bytes = ppe->foe_stats[index].bytes;
		struct airoha_foe_stats npu_stats;

		if (!eth->ppe_host_ops || !eth->ppe_host_ops->npu_stats_read)
			goto unlock;
		eth->ppe_host_ops->npu_stats_read(npu, index, &npu_stats);
		stats->packets = packets << 32 | npu_stats.packets;
		stats->bytes = bytes << 32 | npu_stats.bytes;
	}

unlock:
	rcu_read_unlock();
}

static void airoha_ppe_foe_flow_stat_entry_reset(struct airoha_ppe *ppe,
						 struct airoha_npu *npu,
						 int index)
{
	if (ppe->eth->ppe_host_ops && ppe->eth->ppe_host_ops->npu_stats_clear)
		ppe->eth->ppe_host_ops->npu_stats_clear(npu, index);
	memset(&ppe->foe_stats[index], 0, sizeof(*ppe->foe_stats));
}

static void airoha_ppe_foe_flow_stats_reset(struct airoha_ppe *ppe,
					    struct airoha_npu *npu)
{
	int i, ppe_num_stats_entries;

	ppe_num_stats_entries = airoha_ppe_get_total_num_stats_entries(ppe);
	if (ppe_num_stats_entries < 0)
		return;

	for (i = 0; i < ppe_num_stats_entries; i++)
		airoha_ppe_foe_flow_stat_entry_reset(ppe, npu, i);
}

static void airoha_ppe_foe_flow_stats_update(struct airoha_ppe *ppe,
					     struct airoha_npu *npu,
					     struct airoha_foe_entry *hwe,
					     u32 hash)
{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
	u32 index, pse_port, val, *data, *ib2, *meter;
	int ppe_num_stats_entries;
	u8 nbq;

	ppe_num_stats_entries = airoha_ppe_get_total_num_stats_entries(ppe);
	if (ppe_num_stats_entries < 0)
		return;

	if (airoha_ppe_foe_get_flow_stats_index(ppe, hash, &index))
		return;

	if (index >= ppe_num_stats_entries)
		return;

	if (type == PPE_PKT_TYPE_BRIDGE) {
		data = &hwe->bridge.data;
		ib2 = &hwe->bridge.ib2;
	} else if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
		data = &hwe->ipv6.data;
		ib2 = &hwe->ipv6.ib2;
	} else {
		data = &hwe->ipv4.data;
		ib2 = &hwe->ipv4.ib2;
	}

	/* EN7581/AN7583 keep the meter/accounting word at offset 0x40.
	 * EN7523 has no flow-stats table and returns before reaching here.
	 */
	meter = &hwe->words[0x40 / sizeof(u32)];

	pse_port = FIELD_GET(AIROHA_FOE_IB2_PSE_PORT, *ib2);
	if (pse_port == FE_PSE_PORT_CDM4 ||
	    (airoha_is(ppe->eth, 7523) &&
	     pse_port == FE_PSE_PORT_GDM3))
		return;

	airoha_ppe_foe_flow_stat_entry_reset(ppe, npu, index);

	val = FIELD_GET(AIROHA_FOE_CHANNEL | AIROHA_FOE_QID, *data);
	*data = (*data & ~AIROHA_FOE_ACTDP) |
		FIELD_PREP(AIROHA_FOE_ACTDP, val);

	val = *ib2 & (AIROHA_FOE_IB2_NBQ | AIROHA_FOE_IB2_PSE_PORT |
		      AIROHA_FOE_IB2_PSE_QOS | AIROHA_FOE_IB2_FAST_PATH);
	*meter |= FIELD_PREP(AIROHA_FOE_TUNNEL_MTU, val);

	nbq = pse_port == 1 ? 6 : 5;
	*ib2 &= ~(AIROHA_FOE_IB2_NBQ | AIROHA_FOE_IB2_PSE_PORT |
		  AIROHA_FOE_IB2_PSE_QOS);
	*ib2 |= FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT, 6) |
		FIELD_PREP(AIROHA_FOE_IB2_NBQ, nbq);
}

static struct airoha_foe_entry *
airoha_ppe_foe_get_entry_locked(struct airoha_ppe *ppe, u32 sw_idx)
{
	u32 sram_num_entries = airoha_ppe_get_total_sram_num_entries(ppe);

	lockdep_assert_held(&ppe_lock);

	if (sw_idx >= airoha_ppe_get_total_num_entries(ppe))
		return NULL;

	if (sw_idx < sram_num_entries) {
		u32 hw_idx = airoha_ppe_sw_to_hw_idx(ppe, sw_idx);
		u32 *hwe = ppe->foe + sw_idx * AIROHA_FOE_ENTRY_SIZE;
		bool ppe2 = sw_idx >= ppe->eth->soc->ppe_sram_entries;
		struct airoha_eth *eth = ppe->eth;
		u32 val;
		int i;

		airoha_fe_wr(ppe->eth, REG_PPE_RAM_CTRL(ppe2),
			     FIELD_PREP(PPE_SRAM_CTRL_ENTRY_MASK, hw_idx) |
			     PPE_SRAM_CTRL_REQ_MASK);
		if (read_poll_timeout_atomic(airoha_fe_rr, val,
					     val & PPE_SRAM_CTRL_ACK_MASK,
					     10, 100, false, eth,
					     REG_PPE_RAM_CTRL(ppe2))) {
			dev_err(eth->dev, "Timeout reading PPE SRAM entry for hash %u\n", hw_idx);
			return NULL;
		}

		for (i = 0; i < AIROHA_FOE_ENTRY_WORDS; i++)
			hwe[i] = airoha_fe_rr(eth,
					      REG_PPE_RAM_ENTRY(ppe2, i));
	}

	return ppe->foe + sw_idx * AIROHA_FOE_ENTRY_SIZE;
}

static int airoha_ppe_foe_read_entry_locked(struct airoha_ppe *ppe,
					    u32 index,
					    struct airoha_foe_entry *entry)
{
	struct airoha_foe_entry *hwe;

	hwe = airoha_ppe_foe_get_entry_locked(ppe, index);
	if (!hwe)
		return -ETIMEDOUT;

	dma_rmb();
	memcpy(entry, hwe, sizeof(*entry));
	airoha_ppe_foe_decode_entry(ppe->eth, entry);
	return 0;
}

#if IS_ENABLED(CONFIG_NET_AIROHA_PPE_DEBUGFS)
int airoha_ppe_debugfs_read_entry(struct airoha_ppe *ppe, u32 index,
				  struct airoha_foe_entry *entry)
{
	int err = 0;

	if (ppe->eth->soc->foe_format == AIROHA_FOE_FORMAT_V1) {
		if (index >= ppe->eth->soc->ppe_dram_entries)
			return -EINVAL;

		spin_lock_bh(&ppe->v1.lock);
		airoha_ppe_v1_read_entry(ppe, index, entry);
		spin_unlock_bh(&ppe->v1.lock);
		return 0;
	}

	if (index >= airoha_ppe_get_total_num_entries(ppe))
		return -EINVAL;

	/* Keep the SRAM access and its shadow copy under the same lock. */
	spin_lock_bh(&ppe_lock);
	err = airoha_ppe_foe_read_entry_locked(ppe, index, entry);
	spin_unlock_bh(&ppe_lock);

	return err;
}

int airoha_ppe_debugfs_get_flows(struct airoha_ppe *ppe,
				 struct airoha_ppe_flow_snapshot **snapshot,
				 u32 *count)
{
	struct airoha_eth *eth = ppe->eth;
	struct airoha_ppe_flow_snapshot *entries;
	struct airoha_flow_table_entry *flow;
	struct rhashtable_iter iter;
	u32 capacity, n = 0;
	int err = 0;

	*snapshot = NULL;
	*count = 0;
	/* TC uses RTNL, while the flowtable callback uses this mutex. Both
	 * must be held because flow objects are freed immediately on removal.
	 * Do not wait for RTNL while debugfs removal may be waiting for us.
	 */
	if (!rtnl_trylock())
		return -EBUSY;
	mutex_lock(&flow_offload_mutex);

	capacity = atomic_read(&eth->flow_table.nelems);
	if (!capacity)
		goto out_unlock;

	entries = kvcalloc(capacity, sizeof(*entries), GFP_KERNEL);
	if (!entries) {
		err = -ENOMEM;
		goto out_unlock;
	}

	rhashtable_walk_enter(&eth->flow_table, &iter);
	rhashtable_walk_start(&iter);
	while ((flow = rhashtable_walk_next(&iter))) {
		if (IS_ERR(flow)) {
			if (PTR_ERR(flow) == -EAGAIN)
				continue;
			err = PTR_ERR(flow);
			break;
		}
		if (n == capacity)
			break;

		spin_lock_bh(&ppe_lock);
		entries[n].cookie = flow->cookie;
		entries[n].hash = flow->hash;
		entries[n].type = flow->type;
		memcpy(&entries[n].data, &flow->data, sizeof(flow->data));
		spin_unlock_bh(&ppe_lock);
		n++;
	}
	rhashtable_walk_stop(&iter);
	rhashtable_walk_exit(&iter);
	if (err) {
		kvfree(entries);
		goto out_unlock;
	}

	*snapshot = entries;
	*count = n;
out_unlock:
	mutex_unlock(&flow_offload_mutex);
	rtnl_unlock();

	return err;
}
#endif

static bool airoha_ppe_foe_compare_entry(struct airoha_flow_table_entry *e,
					 struct airoha_foe_entry *hwe)
{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, e->data.ib1);
	int len;

	if ((hwe->ib1 ^ e->data.ib1) & (AIROHA_FOE_IB1_BIND_UDP |
					AIROHA_FOE_IB1_BIND_PACKET_TYPE))
		return false;

	if (type > PPE_PKT_TYPE_IPV4_DSLITE)
		len = offsetof(struct airoha_foe_entry, ipv6.data);
	else
		len = offsetof(struct airoha_foe_entry, ipv4.ib2);

	return !memcmp(&e->data.d, &hwe->d, len - sizeof(hwe->ib1));
}

static int airoha_ppe_foe_commit_sram_entry(struct airoha_ppe *ppe, u32 sw_idx)
{
	struct airoha_foe_entry *hwe = ppe->foe + sw_idx * AIROHA_FOE_ENTRY_SIZE;
	bool ppe2 = sw_idx >= ppe->eth->soc->ppe_sram_entries;
	u32 hw_idx = airoha_ppe_sw_to_hw_idx(ppe, sw_idx);
	u32 *ptr = (u32 *)hwe, val;
	int i, err;

	for (i = 0; i < AIROHA_FOE_ENTRY_WORDS; i++)
		airoha_fe_wr(ppe->eth, REG_PPE_RAM_ENTRY(ppe2, i), ptr[i]);

	wmb();
	airoha_fe_wr(ppe->eth, REG_PPE_RAM_CTRL(ppe2),
		     FIELD_PREP(PPE_SRAM_CTRL_ENTRY_MASK, hw_idx) |
		     PPE_SRAM_CTRL_WR_MASK | PPE_SRAM_CTRL_REQ_MASK);

	err = read_poll_timeout_atomic(airoha_fe_rr, val,
					val & PPE_SRAM_CTRL_ACK_MASK,
					10, 100, false, ppe->eth,
					REG_PPE_RAM_CTRL(ppe2));
	if (err)
		dev_err(ppe->eth->dev, "Timeout committing SRAM entry hash %u\n", hw_idx);

	return err;
}

static int airoha_ppe_foe_commit_entry(struct airoha_ppe *ppe,
				       struct airoha_foe_entry *e,
				       u32 sw_idx, bool rx_wlan)
{
	u32 sram_num_entries = airoha_ppe_get_total_sram_num_entries(ppe);
	struct airoha_foe_entry *hwe = ppe->foe + sw_idx * AIROHA_FOE_ENTRY_SIZE;
	u32 ts = airoha_ppe_get_timestamp(ppe);
	struct airoha_eth *eth = ppe->eth;
	struct airoha_foe_entry encoded;
	struct airoha_npu *npu;
	int err = 0;

	airoha_ppe_foe_encode_entry(eth, &encoded, e, hwe);
	memcpy(&hwe->words[1], &encoded.words[1],
	       AIROHA_FOE_ENTRY_SIZE - sizeof(hwe->words[0]));
	wmb();

	e->ib1 &= ~AIROHA_FOE_IB1_BIND_TIMESTAMP;
	e->ib1 |= FIELD_PREP(AIROHA_FOE_IB1_BIND_TIMESTAMP, ts);
	hwe->ib1 = e->ib1;

	rcu_read_lock();

	npu = rcu_dereference(eth->npu);
	if (!rx_wlan && npu)
		airoha_ppe_foe_flow_stats_update(ppe, npu, hwe, sw_idx);
	else if (!npu)
		dev_dbg(eth->dev, "NPU not attached, skipping FOE stats setup for entry %u\n",
			sw_idx);

	if (sw_idx < sram_num_entries) {
		if (npu && eth->ppe_host_ops && eth->ppe_host_ops->npu_foe_commit) {
			dma_addr_t addr = ppe->foe_dma +
					  sw_idx * AIROHA_FOE_ENTRY_SIZE;
			bool ppe2 = sw_idx >= eth->soc->ppe_sram_entries;

			err = eth->ppe_host_ops->npu_foe_commit(npu, addr,
							   AIROHA_FOE_ENTRY_SIZE,
							   airoha_ppe_sw_to_hw_idx(ppe, sw_idx),
							   ppe2);
		} else {
			err = -EOPNOTSUPP;
		}
		/* A timed-out NPU may still use the window; do not race it. */
		if (err == -EOPNOTSUPP || err == -ENODEV)
			err = airoha_ppe_foe_commit_sram_entry(ppe, sw_idx);
	}

	rcu_read_unlock();

	return err;
}

static void airoha_ppe_foe_remove_flow(struct airoha_ppe *ppe,
				       struct airoha_flow_table_entry *e)
{
	lockdep_assert_held(&ppe_lock);

	hlist_del_init(&e->list);
	if (e->hash != 0xffff) {
		e->data.ib1 &= ~AIROHA_FOE_IB1_BIND_STATE;
		e->data.ib1 |= FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE,
					  AIROHA_FOE_STATE_INVALID);
		airoha_ppe_foe_commit_entry(ppe, &e->data, e->hash, false);
		e->hash = 0xffff;
	}
	if (e->type == FLOW_TYPE_L2_SUBFLOW) {
		hlist_del_init(&e->l2_subflow_node);
		kfree(e);
	}
}

static void airoha_ppe_foe_remove_l2_flow(struct airoha_ppe *ppe,
					  struct airoha_flow_table_entry *e)
{
	struct hlist_head *head = &e->l2_flows;
	struct hlist_node *n;

	lockdep_assert_held(&ppe_lock);

	rhashtable_remove_fast(&ppe->l2_flows, &e->l2_node,
			       airoha_l2_flow_table_params);
	hlist_for_each_entry_safe(e, n, head, l2_subflow_node)
		airoha_ppe_foe_remove_flow(ppe, e);
}

static void airoha_ppe_foe_flow_remove_entry(struct airoha_ppe *ppe,
					     struct airoha_flow_table_entry *e)
{
	spin_lock_bh(&ppe_lock);

	if (e->type == FLOW_TYPE_L2)
		airoha_ppe_foe_remove_l2_flow(ppe, e);
	else
		airoha_ppe_foe_remove_flow(ppe, e);

	spin_unlock_bh(&ppe_lock);
}

static int
airoha_ppe_foe_commit_subflow_entry(struct airoha_ppe *ppe,
				    struct airoha_flow_table_entry *e,
				    u32 sw_idx, bool rx_wlan)
{
	u32 mask = AIROHA_FOE_IB1_BIND_PACKET_TYPE | AIROHA_FOE_IB1_BIND_UDP;
	struct airoha_foe_entry hwe;
	struct airoha_flow_table_entry *f;
	int type;

	if (airoha_ppe_foe_read_entry_locked(ppe, sw_idx, &hwe)) {
		dev_err(ppe->eth->dev,
			"Failed to get locked entry for subflow commit (hash: %u)\n",
			sw_idx);
		return -EINVAL;
	}

	f = kzalloc(sizeof(*f), GFP_ATOMIC);
	if (!f) {
		dev_err(ppe->eth->dev, "OOM in subflow commit\n");
		return -ENOMEM;
	}

	hlist_add_head(&f->l2_subflow_node, &e->l2_flows);
	f->type = FLOW_TYPE_L2_SUBFLOW;
	f->hash = sw_idx;

	hwe.ib1 = (hwe.ib1 & mask) | (e->data.ib1 & ~mask);

	type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe.ib1);
	if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
		memcpy(&hwe.ipv6.l2, &e->data.bridge.l2, sizeof(hwe.ipv6.l2));
		hwe.ipv6.ib2 = e->data.bridge.ib2;
		hwe.ipv6.l2.src_mac_hi = FIELD_PREP(AIROHA_FOE_MAC_SMAC_ID,
						    0xf);
	} else if (type == PPE_PKT_TYPE_BRIDGE) {
		hwe.bridge.l2 = e->data.bridge.l2;
		hwe.bridge.ib2 = e->data.bridge.ib2;
	} else {
		hwe.ipv4.l2 = e->data.bridge.l2;
		hwe.ipv4.ib2 = e->data.bridge.ib2;
		if (type == PPE_PKT_TYPE_IPV4_HNAPT)
			memcpy(&hwe.ipv4.new_tuple, &hwe.ipv4.orig_tuple,
			       sizeof(hwe.ipv4.new_tuple));
	}

	if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T)
		hwe.ipv6.data = e->data.bridge.data;
	else if (type == PPE_PKT_TYPE_BRIDGE)
		hwe.bridge.data = e->data.bridge.data;
	else
		hwe.ipv4.data = e->data.bridge.data;
	airoha_ppe_foe_commit_entry(ppe, &hwe, sw_idx, rx_wlan);

	return 0;
}

enum airoha_ppe_tuple_family {
	AIROHA_PPE_TUPLE_IPV4,
	AIROHA_PPE_TUPLE_IPV6,
};

struct airoha_ppe_skb_tuple {
	enum airoha_ppe_tuple_family family;
	u8 l4proto;
	bool has_ports;

	union {
		struct {
			__be32 src;
			__be32 dst;
		} v4;
		struct {
			struct in6_addr src;
			struct in6_addr dst;
		} v6;
	};

	u16 src_port;
	u16 dst_port;
};

static bool
airoha_ppe_skb_read_ports(struct sk_buff *skb, unsigned int off, u8 l4proto,
			  struct airoha_ppe_skb_tuple *tuple)
{
	struct udphdr _uh, *uh;
	struct tcphdr _th, *th;

	tuple->has_ports = false;

	switch (l4proto) {
	case IPPROTO_TCP:
		th = skb_header_pointer(skb, off, sizeof(_th), &_th);
		if (!th)
			return false;

		tuple->src_port = be16_to_cpu(th->source);
		tuple->dst_port = be16_to_cpu(th->dest);
		break;
	case IPPROTO_UDP:
		uh = skb_header_pointer(skb, off, sizeof(_uh), &_uh);
		if (!uh)
			return false;

		tuple->src_port = be16_to_cpu(uh->source);
		tuple->dst_port = be16_to_cpu(uh->dest);
		break;
	default:
		return false;
	}

	tuple->has_ports = true;
	return true;
}

static bool
airoha_ppe_skb_read_ipv4_tuple_at(struct sk_buff *skb, unsigned int off,
				  struct airoha_ppe_skb_tuple *tuple)
{
	struct iphdr _iph, *iph;
	unsigned int l4_off;
	u16 tot_len;

	if (off + sizeof(_iph) > skb->len)
		return false;

	iph = skb_header_pointer(skb, off, sizeof(_iph), &_iph);
	if (!iph || iph->version != 4 || iph->ihl < 5)
		return false;

	if (iph->protocol != IPPROTO_TCP && iph->protocol != IPPROTO_UDP)
		return false;

	tot_len = ntohs(iph->tot_len);
	if (tot_len < iph->ihl * 4 || off + tot_len > skb->len)
		return false;

	tuple->family = AIROHA_PPE_TUPLE_IPV4;
	tuple->l4proto = iph->protocol;
	tuple->v4.src = iph->saddr;
	tuple->v4.dst = iph->daddr;

	l4_off = off + iph->ihl * 4;
	return airoha_ppe_skb_read_ports(skb, l4_off, iph->protocol, tuple);
}

static bool
airoha_ppe_skb_read_ipv6_tuple_at(struct sk_buff *skb, unsigned int off,
				  struct airoha_ppe_skb_tuple *tuple)
{
	struct ipv6_opt_hdr _opth, *opth;
	struct ip_auth_hdr _authh, *authh;
	struct frag_hdr _fragh, *fragh;
	struct ipv6hdr _ip6h, *ip6h;
	unsigned int l4_off, hdr_len;
	u8 nexthdr;
	int i;

	if (off + sizeof(_ip6h) > skb->len)
		return false;

	ip6h = skb_header_pointer(skb, off, sizeof(_ip6h), &_ip6h);
	if (!ip6h || ip6h->version != 6)
		return false;

	/* payload_len can be zero for jumbograms. */
	if (ip6h->payload_len &&
	    off + sizeof(*ip6h) + ntohs(ip6h->payload_len) > skb->len)
		return false;

	nexthdr = ip6h->nexthdr;
	l4_off = off + sizeof(*ip6h);

	/* Traverse a bounded number of IPv6 extension headers. */
	for (i = 0; i < 8; i++) {
		switch (nexthdr) {
		case NEXTHDR_HOP:
		case NEXTHDR_ROUTING:
		case NEXTHDR_DEST:
			opth = skb_header_pointer(skb, l4_off,
						 sizeof(_opth), &_opth);
			if (!opth)
				return false;

			hdr_len = ipv6_optlen(opth);
			if (!hdr_len || l4_off + hdr_len > skb->len)
				return false;

			nexthdr = opth->nexthdr;
			l4_off += hdr_len;
			continue;
		case NEXTHDR_FRAGMENT:
			fragh = skb_header_pointer(skb, l4_off,
						  sizeof(_fragh), &_fragh);
			if (!fragh)
				return false;

			/* Only the first fragment contains the L4 header. */
			if (ntohs(fragh->frag_off) & 0xfff8)
				return false;

			nexthdr = fragh->nexthdr;
			l4_off += sizeof(*fragh);
			continue;
		case NEXTHDR_AUTH:
			authh = skb_header_pointer(skb, l4_off,
						  sizeof(_authh), &_authh);
			if (!authh)
				return false;

			hdr_len = (authh->hdrlen + 2) << 2;
			if (!hdr_len || l4_off + hdr_len > skb->len)
				return false;

			nexthdr = authh->nexthdr;
			l4_off += hdr_len;
			continue;
		case NEXTHDR_NONE:
		case NEXTHDR_ESP:
			return false;
		default:
			goto l4;
		}
	}

	return false;

l4:
	if (nexthdr != IPPROTO_TCP && nexthdr != IPPROTO_UDP)
		return false;

	tuple->family = AIROHA_PPE_TUPLE_IPV6;
	tuple->l4proto = nexthdr;
	tuple->v6.src = ip6h->saddr;
	tuple->v6.dst = ip6h->daddr;

	return airoha_ppe_skb_read_ports(skb, l4_off, nexthdr, tuple);
}

static bool
airoha_ppe_skb_find_tuple(struct sk_buff *skb,
			  struct airoha_ppe_skb_tuple *tuple)
{
	static const unsigned int fixed_offsets[] = {
		0,
		ETH_HLEN,
		ETH_HLEN + VLAN_HLEN,
		ETH_HLEN + 2 * VLAN_HLEN,
	};
	unsigned int i, off, max_scan;

	/* skb->protocol is not reliable at this point on EN7523. */
	for (i = 0; i < ARRAY_SIZE(fixed_offsets); i++) {
		off = fixed_offsets[i];
		if (airoha_ppe_skb_read_ipv4_tuple_at(skb, off, tuple) ||
		    airoha_ppe_skb_read_ipv6_tuple_at(skb, off, tuple))
			return true;
	}

	off = skb_network_offset(skb);
	if (off < skb->len &&
	    (airoha_ppe_skb_read_ipv4_tuple_at(skb, off, tuple) ||
	     airoha_ppe_skb_read_ipv6_tuple_at(skb, off, tuple)))
		return true;

	/* The packet can still carry a switch/special tag before L3. */
	max_scan = min_t(unsigned int, skb->len, 96);
	for (off = 0; off < max_scan; off++) {
		if (airoha_ppe_skb_read_ipv4_tuple_at(skb, off, tuple) ||
		    airoha_ppe_skb_read_ipv6_tuple_at(skb, off, tuple))
			return true;
	}

	return false;
}

static bool
airoha_ppe_skb_tuple_is_candidate(const struct airoha_ppe_skb_tuple *tuple)
{
	switch (tuple->family) {
	case AIROHA_PPE_TUPLE_IPV4:
		return !ipv4_is_multicast(tuple->v4.dst) &&
		       !ipv4_is_lbcast(tuple->v4.dst) &&
		       !ipv4_is_zeronet(tuple->v4.dst);
	case AIROHA_PPE_TUPLE_IPV6:
		return !ipv6_addr_any(&tuple->v6.dst) &&
		       !ipv6_addr_is_multicast(&tuple->v6.dst) &&
		       !(ipv6_addr_type(&tuple->v6.dst) & IPV6_ADDR_LINKLOCAL);
	default:
		return false;
	}
}

static bool
airoha_ppe_ipv4_tuple_match(const struct airoha_foe_ipv4_tuple *foe,
			    const struct airoha_ppe_skb_tuple *skb,
			    bool with_ports)
{
	if (skb->family != AIROHA_PPE_TUPLE_IPV4)
		return false;

	if (foe->src_ip != be32_to_cpu(skb->v4.src) ||
	    foe->dest_ip != be32_to_cpu(skb->v4.dst))
		return false;

	if (!with_ports)
		return true;

	return skb->has_ports && foe->src_port == skb->src_port &&
	       foe->dest_port == skb->dst_port;
}

static bool
airoha_ppe_ipv6_tuple_match(const struct airoha_foe_ipv6 *foe,
			    const struct airoha_ppe_skb_tuple *skb,
			    bool with_ports)
{
	u32 src[IPV6_ADDR_WORDS], dst[IPV6_ADDR_WORDS];

	if (skb->family != AIROHA_PPE_TUPLE_IPV6)
		return false;

	ipv6_addr_be32_to_cpu(src, skb->v6.src.s6_addr32);
	ipv6_addr_be32_to_cpu(dst, skb->v6.dst.s6_addr32);

	if (memcmp(foe->src_ip, src, sizeof(src)) ||
	    memcmp(foe->dest_ip, dst, sizeof(dst)))
		return false;

	if (!with_ports)
		return true;

	return skb->has_ports && foe->src_port == skb->src_port &&
	       foe->dest_port == skb->dst_port;
}

static bool airoha_ppe_lro_local_socket(struct net_device *dev,
					const struct airoha_ppe_skb_tuple *tuple)
{
#if IS_ENABLED(CONFIG_INET)
	struct net *net = dev_net(dev);
	struct sock *sk = NULL;
	bool established;

	if (tuple->family == AIROHA_PPE_TUPLE_IPV4) {
		if (inet_addr_type(net, tuple->v4.dst) != RTN_LOCAL)
			return false;
		sk = inet_lookup_established(net, tuple->v4.src,
					     htons(tuple->src_port), tuple->v4.dst,
					     htons(tuple->dst_port), dev->ifindex);
	}
#if IS_REACHABLE(CONFIG_IPV6)
	if (tuple->family == AIROHA_PPE_TUPLE_IPV6) {
		if (!ipv6_chk_addr(net, &tuple->v6.dst, NULL, 0))
			return false;
		sk = __inet6_lookup_established(net, &tuple->v6.src,
						htons(tuple->src_port), &tuple->v6.dst,
						tuple->dst_port, dev->ifindex, 0);
	}
#endif
	if (!sk)
		return false;
	established = READ_ONCE(sk->sk_state) == TCP_ESTABLISHED;
	sock_gen_put(sk);
	return established;
#else
	return false;
#endif
}

static bool airoha_ppe_lro_parse(struct sk_buff *skb,
				 struct airoha_flow_data *data,
				 struct airoha_ppe_skb_tuple *tuple,
				 u8 *dsfield)
{
	__be16 proto = eth_hdr(skb)->h_proto;
	unsigned int off = 0, end, limit = skb->len;
	struct tcphdr th;
	unsigned int th_off;

	data->eth = *eth_hdr(skb);
	while (proto == htons(ETH_P_8021Q)) {
		struct vlan_hdr vh;
		unsigned int n = data->vlan.num;

		if (n == ARRAY_SIZE(data->vlan.hdr) ||
		    skb_copy_bits(skb, off, &vh, sizeof(vh)))
			return false;
		data->vlan.hdr[n].id = ntohs(vh.h_vlan_TCI);
		data->vlan.num++;
		proto = vh.h_vlan_encapsulated_proto;
		off += sizeof(vh);
	}
	if (proto == htons(ETH_P_PPP_SES)) {
		struct {
			u8 ver_type, code;
			__be16 sid, len, proto;
		} ph;

		if (skb_copy_bits(skb, off, &ph, sizeof(ph)) ||
		    ph.ver_type != 0x11 || ph.code || ntohs(ph.len) < 2 ||
		    off + sizeof(ph) - 2 + ntohs(ph.len) > skb->len)
			return false;
		limit = off + sizeof(ph) - 2 + ntohs(ph.len);
		data->pppoe.num = 1;
		data->pppoe.sid = ntohs(ph.sid);
		if (ph.proto == htons(PPP_IP))
			proto = htons(ETH_P_IP);
		else if (ph.proto == htons(PPP_IPV6))
			proto = htons(ETH_P_IPV6);
		else
			return false;
		off += sizeof(ph);
	}

	if (proto == htons(ETH_P_IP)) {
		struct iphdr iph;

		if (skb_copy_bits(skb, off, &iph, sizeof(iph)) ||
		    ip_is_fragment(&iph) ||
		    !airoha_ppe_skb_read_ipv4_tuple_at(skb, off, tuple))
			return false;
		th_off = off + iph.ihl * 4;
		end = off + ntohs(iph.tot_len);
		*dsfield = ipv4_get_dsfield(&iph);
	} else if (proto == htons(ETH_P_IPV6)) {
		struct ipv6hdr iph;

		if (skb_copy_bits(skb, off, &iph, sizeof(iph)) ||
		    iph.nexthdr != IPPROTO_TCP || !iph.payload_len ||
		    !airoha_ppe_skb_read_ipv6_tuple_at(skb, off, tuple))
			return false;
		th_off = off + sizeof(iph);
		end = th_off + ntohs(iph.payload_len);
		*dsfield = ipv6_get_dsfield(&iph);
	} else {
		return false;
	}

	if (tuple->l4proto != IPPROTO_TCP || !tuple->has_ports ||
	    skb_copy_bits(skb, th_off, &th, sizeof(th)))
		return false;
	return th.ack && !th.syn && !th.fin && !th.rst && th.doff >= 5 &&
	       th_off + th.doff * 4 <= end && end <= limit;
}

static bool airoha_ppe_lro_entry_matches(const struct airoha_foe_entry *entry,
					 const struct airoha_foe_entry *owner)
{
	u32 type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, owner->ib1);
	u32 mask = AIROHA_FOE_IB1_BIND_PACKET_TYPE | AIROHA_FOE_IB1_BIND_UDP;

	if (FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, entry->ib1) !=
	    AIROHA_FOE_STATE_BIND || ((entry->ib1 ^ owner->ib1) & mask))
		return false;
	if (type == PPE_PKT_TYPE_IPV4_HNAPT)
		return entry->ipv4.ib2 == owner->ipv4.ib2 &&
		       !memcmp(&entry->ipv4.orig_tuple, &owner->ipv4.orig_tuple,
			       sizeof(entry->ipv4.orig_tuple));
	return entry->ipv6.ib2 == owner->ipv6.ib2 &&
	       !memcmp(&entry->ipv6, &owner->ipv6,
		       offsetof(struct airoha_foe_ipv6, data));
}

void airoha_ppe_lro_flush(struct airoha_eth *eth, unsigned int qdma_id)
{
	struct airoha_ppe *ppe = eth->ppe;
	unsigned int i;

	if (!ppe || !airoha_is(eth, 7552) ||
	    qdma_id >= AIROHA_MAX_NUM_QDMA)
		return;

	spin_lock_bh(&ppe_lock);
	for (i = 0; i < ARRAY_SIZE(ppe->lro[qdma_id]); i++) {
		struct airoha_ppe_lro_entry *slot = &ppe->lro[qdma_id][i];
		struct airoha_foe_entry entry;

		if (!slot->valid)
			continue;
		if (airoha_ppe_foe_read_entry_locked(ppe, slot->hash, &entry))
			continue;
		if (airoha_ppe_lro_entry_matches(&entry, &slot->entry)) {
			entry.ib1 &= ~AIROHA_FOE_IB1_BIND_STATE;
			if (airoha_ppe_foe_commit_entry(ppe, &entry, slot->hash, false))
				continue;
		}
		slot->valid = false;
	}
	spin_unlock_bh(&ppe_lock);
}

void airoha_ppe_check_lro(struct airoha_qdma *qdma, struct sk_buff *skb,
			  u16 hash)
{
	struct airoha_eth *eth = qdma->eth;
	struct airoha_ppe *ppe = eth->ppe;
	struct airoha_ppe_skb_tuple tuple;
	struct airoha_flow_data data = {};
	struct airoha_foe_entry entry, hwe;
	u32 qdma_id = qdma - eth->qdma;
	u32 sw_idx, type, ib2;
	u8 dsfield;
	int i, free_slot = -1;

	if (!ppe || !airoha_is(eth, 7552) || skb->len <= 256 ||
	    !(skb->dev->features & NETIF_F_LRO) ||
	    !airoha_fe_get(eth, REG_CDM_LRO_EN(qdma_id + 1),
			   AN7552_LRO_RXQ_EN_MASK) ||
	    airoha_ppe_hw_to_sw_idx(ppe, hash, &sw_idx))
		return;
	if (!airoha_ppe_lro_parse(skb, &data, &tuple, &dsfield) ||
	    !airoha_ppe_lro_local_socket(skb->dev, &tuple))
		return;

	type = tuple.family == AIROHA_PPE_TUPLE_IPV4 ?
		PPE_PKT_TYPE_IPV4_HNAPT : PPE_PKT_TYPE_IPV6_ROUTE_5T;
	if (airoha_ppe_foe_entry_prepare(eth, &entry, NULL, type, &data,
					 IPPROTO_TCP, dsfield))
		return;
	/* CPU delivery must preserve TTL and the ingress source MAC. */
	entry.ib1 &= ~AIROHA_FOE_IB1_BIND_TTL;
	if (type == PPE_PKT_TYPE_IPV6_ROUTE_5T)
		entry.ipv6.l2.src_mac_hi =
			FIELD_PREP(AIROHA_FOE_MAC_SMAC_ID, 0x10) | data.pppoe.sid;

	spin_lock_bh(&ppe_lock);
	/* Recheck under the same lock used to flush reservations on disable. */
	if (READ_ONCE(eth->xpon_vlan_updating) ||
	    (airoha_ppe_xpon_port(eth) &&
	     skb->dev == netdev_from_priv(airoha_ppe_xpon_port(eth)) &&
	     READ_ONCE(airoha_ppe_xpon_port(eth)->xpon_vlans.count)) ||
	    READ_ONCE(qdma->users) != 1 ||
	    !airoha_fe_get(eth, REG_CDM_LRO_EN(qdma_id + 1),
			   AN7552_LRO_RXQ_EN_MASK) ||
	    airoha_ppe_foe_read_entry_locked(ppe, sw_idx, &hwe))
		goto unlock;
	if (FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hwe.ib1) !=
	    AIROHA_FOE_STATE_UNBIND ||
	    FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe.ib1) != type ||
	    (hwe.ib1 & AIROHA_FOE_IB1_BIND_UDP))
		goto unlock;
	if (type == PPE_PKT_TYPE_IPV4_HNAPT) {
		if (!airoha_ppe_ipv4_tuple_match(&hwe.ipv4.orig_tuple, &tuple, true))
			goto unlock;
		entry.ipv4.orig_tuple = hwe.ipv4.orig_tuple;
		entry.ipv4.new_tuple = hwe.ipv4.orig_tuple;
	} else {
		if (!airoha_ppe_ipv6_tuple_match(&hwe.ipv6, &tuple, true))
			goto unlock;
		memcpy(&entry.ipv6, &hwe.ipv6,
		       offsetof(struct airoha_foe_ipv6, data));
	}

	for (i = 0; i < ARRAY_SIZE(ppe->lro[qdma_id]); i++) {
		struct airoha_ppe_lro_entry *slot = &ppe->lro[qdma_id][i];
		struct airoha_foe_entry old;

		if (slot->valid) {
			if (airoha_ppe_foe_read_entry_locked(ppe, slot->hash, &old))
				continue;
			if (airoha_ppe_lro_entry_matches(&old, &slot->entry))
				continue;
			slot->valid = false;
		}
		free_slot = i;
		break;
	}
	if (free_slot < 0)
		goto unlock;

	/* FQOS=0 selects CPU RX, using the LAN or WAN CDM directly. */
	ib2 = FIELD_PREP(AIROHA_FOE_IB2_PORT_AG, 0x1f) |
	      FIELD_PREP(AIROHA_FOE_IB2_DSCP, dsfield) |
	      FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT,
			 qdma_id ? FE_PSE_PORT_CDM2 : FE_PSE_PORT_CDM1) |
	      FIELD_PREP(AIROHA_FOE_IB2_NBQ, 11 + free_slot);
	if (type == PPE_PKT_TYPE_IPV4_HNAPT)
		entry.ipv4.ib2 = ib2;
	else
		entry.ipv6.ib2 = ib2;
	if (!airoha_ppe_foe_commit_entry(ppe, &entry, sw_idx, false)) {
		ppe->lro[qdma_id][free_slot].entry = entry;
		ppe->lro[qdma_id][free_slot].hash = sw_idx;
		ppe->lro[qdma_id][free_slot].valid = true;
	}
unlock:
	spin_unlock_bh(&ppe_lock);
}

static bool
airoha_ppe_foe_entry_match_skb_tuple(struct airoha_flow_table_entry *e,
				     const struct airoha_ppe_skb_tuple *skb)
{
	u32 type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, e->data.ib1);
	u8 l4proto = e->data.ib1 & AIROHA_FOE_IB1_BIND_UDP ?
		     IPPROTO_UDP : IPPROTO_TCP;

	if (skb->l4proto != l4proto)
		return false;

	switch (type) {
	case PPE_PKT_TYPE_IPV4_ROUTE:
		return airoha_ppe_ipv4_tuple_match(&e->data.ipv4.orig_tuple,
						    skb, false);
	case PPE_PKT_TYPE_IPV4_HNAPT:
		return airoha_ppe_ipv4_tuple_match(&e->data.ipv4.orig_tuple,
						    skb, true) ||
		       airoha_ppe_ipv4_tuple_match(&e->data.ipv4.new_tuple,
						    skb, true);
	case PPE_PKT_TYPE_IPV6_ROUTE_3T:
		return airoha_ppe_ipv6_tuple_match(&e->data.ipv6, skb, false);
	case PPE_PKT_TYPE_IPV6_ROUTE_5T:
		return airoha_ppe_ipv6_tuple_match(&e->data.ipv6, skb, true);
	default:
		return false;
	}
}

static struct airoha_flow_table_entry *
airoha_ppe_find_pending_flow_by_skb(struct airoha_ppe *ppe, struct sk_buff *skb,
				    u16 gem)
{
	struct airoha_ppe_skb_tuple tuple;
	struct airoha_flow_table_entry *e;

	if (!airoha_ppe_skb_find_tuple(skb, &tuple) ||
	    !airoha_ppe_skb_tuple_is_candidate(&tuple))
		return NULL;

	hlist_for_each_entry(e, &ppe->pending_flows, list) {
		if (e->type != FLOW_TYPE_L4 || e->hash != 0xffff)
			continue;

		if (airoha_ppe_foe_entry_match_skb_tuple(e, &tuple)) {
			u16 tci;
			bool keep;

			if (airoha_ppe_vlan_match(ppe, &e->vlan_path, skb, gem,
						  &tci, &keep))
				return e;
		}
	}

	return NULL;
}

static void airoha_ppe_foe_insert_entry(struct airoha_ppe *ppe,
					struct sk_buff *skb,
					u32 sw_idx, bool rx_wlan, u16 gem)
{
	struct airoha_flow_table_entry *e;
	struct airoha_foe_bridge br = {};
	struct airoha_foe_entry entry, *hwe = &entry;
	bool commit_done = false;
	struct hlist_node *n;
	u32 index, state;

	spin_lock_bh(&ppe_lock);

	if (READ_ONCE(ppe->eth->xpon_vlan_updating))
		goto unlock;
	if (airoha_ppe_foe_read_entry_locked(ppe, sw_idx, hwe))
		goto unlock;

	state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hwe->ib1);
	if (state == AIROHA_FOE_STATE_BIND)
		goto unlock;

	if (airoha_is(ppe->eth, 7523, 7552)) {
		/* Match EN7523/AN7552 flows by tuple, using the hardware-learned
		 * slot instead of assuming the software and hardware hash modes
		 * agree. The HW may present
		 * the slot either as INVALID (FOE_UNHIT) or as an auto-created
		 * UNBIND entry (HIT_UNBIND, when SRAM auto-learn is active);
		 * both must drive the same UNBIND/INVALID -> BIND commit.
		 */
		e = airoha_ppe_find_pending_flow_by_skb(ppe, skb, gem);
		if (e) {
			int err;

			err = airoha_ppe_vlan_prepare(ppe, e, skb, gem, &e->data);
			if (!err)
				err = airoha_ppe_foe_commit_entry(ppe, &e->data,
								  sw_idx, rx_wlan);
			if (!err) {
				hlist_del_init(&e->list);
				hlist_add_head(&e->list,
					       &ppe->foe_flow[sw_idx]);
				e->hash = sw_idx;
			}
		}

		if (e || !airoha_is(ppe->eth, 7552))
			goto unlock;
	}

	if (state == AIROHA_FOE_STATE_INVALID)
		goto unlock;

	index = airoha_ppe_foe_get_entry_hash(ppe, hwe);
	hlist_for_each_entry_safe(e, n, &ppe->foe_flow[index], list) {
		if (e->type == FLOW_TYPE_L2_SUBFLOW) {
			state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hwe->ib1);
			if (state != AIROHA_FOE_STATE_BIND) {
				e->hash = 0xffff;
				airoha_ppe_foe_remove_flow(ppe, e);
			}
			continue;
		}

		if (!airoha_ppe_foe_compare_entry(e, hwe))
			continue;

		if (airoha_ppe_vlan_prepare(ppe, e, skb, gem, &e->data))
			continue;
		if (airoha_ppe_foe_commit_entry(ppe, &e->data, sw_idx, rx_wlan))
			continue;
		commit_done = true;
		e->hash = sw_idx;
	}

	if (commit_done)
		goto unlock;

	airoha_ppe_foe_set_bridge_addrs(&br, eth_hdr(skb));
	e = rhashtable_lookup_fast(&ppe->l2_flows, &br,
				   airoha_l2_flow_table_params);
	if (e && !airoha_ppe_vlan_prepare(ppe, e, skb, gem, &e->data))
		airoha_ppe_foe_commit_subflow_entry(ppe, e, sw_idx, rx_wlan);
unlock:
	spin_unlock_bh(&ppe_lock);
}

static int
airoha_ppe_foe_l2_flow_commit_entry(struct airoha_ppe *ppe,
				    struct airoha_flow_table_entry *e)
{
	struct airoha_flow_table_entry *prev;

	e->type = FLOW_TYPE_L2;
	prev = rhashtable_lookup_get_insert_fast(&ppe->l2_flows, &e->l2_node,
						 airoha_l2_flow_table_params);
	if (!prev)
		return 0;

	if (IS_ERR(prev)) {
		dev_err(ppe->eth->dev,
			"Error inserting L2 flow to rhashtable: %ld\n",
			PTR_ERR(prev));
		return PTR_ERR(prev);
	}

	return rhashtable_replace_fast(&ppe->l2_flows, &prev->l2_node,
				       &e->l2_node,
				       airoha_l2_flow_table_params);
}

static int airoha_ppe_foe_flow_commit_entry(struct airoha_ppe *ppe,
					    struct airoha_flow_table_entry *e)
{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, e->data.ib1);
	u32 hash;

	if (type == PPE_PKT_TYPE_BRIDGE)
		return airoha_ppe_foe_l2_flow_commit_entry(ppe, e);

	hash = airoha_ppe_foe_get_entry_hash(ppe, &e->data);
	e->type = FLOW_TYPE_L4;
	e->hash = 0xffff;

	spin_lock_bh(&ppe_lock);
	if (airoha_is(ppe->eth, 7523, 7552))
		hlist_add_head(&e->list, &ppe->pending_flows);
	else
		hlist_add_head(&e->list, &ppe->foe_flow[hash]);
	spin_unlock_bh(&ppe_lock);

	return 0;
}

static int airoha_ppe_get_entry_idle_time(struct airoha_ppe *ppe, u32 ib1)
{
	u32 state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, ib1);
	u32 ts, ts_mask, now = airoha_ppe_get_timestamp(ppe);
	int idle;

	if (state == AIROHA_FOE_STATE_BIND) {
		ts = FIELD_GET(AIROHA_FOE_IB1_BIND_TIMESTAMP, ib1);
		ts_mask = AIROHA_FOE_IB1_BIND_TIMESTAMP;
	} else {
		ts = FIELD_GET(AIROHA_FOE_IB1_UNBIND_TIMESTAMP, ib1);
		now = FIELD_GET(AIROHA_FOE_IB1_UNBIND_TIMESTAMP, now);
		ts_mask = AIROHA_FOE_IB1_UNBIND_TIMESTAMP;
	}
	idle = now - ts;

	return idle < 0 ? idle + ts_mask + 1 : idle;
}

static void
airoha_ppe_foe_flow_l2_entry_update(struct airoha_ppe *ppe,
				    struct airoha_flow_table_entry *e)
{
	int min_idle = airoha_ppe_get_entry_idle_time(ppe, e->data.ib1);
	struct airoha_flow_table_entry *iter;
	struct hlist_node *n;

	lockdep_assert_held(&ppe_lock);

	hlist_for_each_entry_safe(iter, n, &e->l2_flows, l2_subflow_node) {
		struct airoha_foe_entry entry, *hwe = &entry;
		u32 ib1, state;
		int idle;

		if (airoha_ppe_foe_read_entry_locked(ppe, iter->hash, hwe))
			continue;

		ib1 = READ_ONCE(hwe->ib1);
		state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, ib1);
		if (state != AIROHA_FOE_STATE_BIND) {
			iter->hash = 0xffff;
			airoha_ppe_foe_remove_flow(ppe, iter);
			continue;
		}

		idle = airoha_ppe_get_entry_idle_time(ppe, ib1);
		if (idle >= min_idle)
			continue;

		min_idle = idle;
		e->data.ib1 &= ~AIROHA_FOE_IB1_BIND_TIMESTAMP;
		e->data.ib1 |= ib1 & AIROHA_FOE_IB1_BIND_TIMESTAMP;
	}
}

static void airoha_ppe_foe_flow_entry_update(struct airoha_ppe *ppe,
					     struct airoha_flow_table_entry *e)
{
	struct airoha_foe_entry hwe = {};

	spin_lock_bh(&ppe_lock);

	if (e->type == FLOW_TYPE_L2) {
		airoha_ppe_foe_flow_l2_entry_update(ppe, e);
		goto unlock;
	}

	if (e->hash == 0xffff)
		goto unlock;

	if (airoha_ppe_foe_read_entry_locked(ppe, e->hash, &hwe))
		goto unlock;

	if (airoha_is(ppe->eth, 7552) &&
	    (!airoha_ppe_foe_compare_entry(e, &hwe) ||
	     FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hwe.ib1) == AIROHA_FOE_STATE_INVALID ||
	     FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hwe.ib1) == AIROHA_FOE_STATE_UNBIND)) {
		/* Relearn expired or reused slots without keeping a stale index. */
		e->hash = 0xffff;
		e->data.ib1 &= ~AIROHA_FOE_IB1_BIND_STATE;
		e->data.ib1 |= FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE,
					AIROHA_FOE_STATE_BIND);
		hlist_del_init(&e->list);
		hlist_add_head(&e->list, &ppe->pending_flows);
		goto unlock;
	}

	if (!airoha_ppe_foe_compare_entry(e, &hwe)) {
		e->hash = 0xffff;
		goto unlock;
	}

	e->data.ib1 = hwe.ib1;
unlock:
	spin_unlock_bh(&ppe_lock);
}

static int airoha_ppe_entry_idle_time(struct airoha_ppe *ppe,
				      struct airoha_flow_table_entry *e)
{
	airoha_ppe_foe_flow_entry_update(ppe, e);

	return airoha_ppe_get_entry_idle_time(ppe, e->data.ib1);
}

static int airoha_ppe_flow_offload_replace(struct airoha_eth *eth,
					   struct flow_cls_offload *f)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(f);
	struct airoha_flow_table_entry *e;
	struct airoha_flow_data data = {};
	struct airoha_ppe_vlan_path vlan_path;
	struct net_device *odev = NULL;
	struct flow_action_entry *act;
	u8 dsfield = 0, l4proto = 0;
	struct airoha_foe_entry hwe;
	int err, i, offload_type;
	u16 addr_type = 0;

	if (rhashtable_lookup(&eth->flow_table, &f->cookie,
			      airoha_flow_table_params))
		return -EEXIST;

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META))
		return -EOPNOTSUPP;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL)) {
		struct flow_match_control match;

		flow_rule_match_control(rule, &match);
		addr_type = match.key->addr_type;
		if (flow_rule_has_control_flags(match.mask->flags,
						f->common.extack))
			return -EOPNOTSUPP;
	} else {
		return -EOPNOTSUPP;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC)) {
		struct flow_match_basic match;

		flow_rule_match_basic(rule, &match);
		l4proto = match.key->ip_proto;
	} else {
		return -EOPNOTSUPP;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IP)) {
		struct flow_match_ip match;

		flow_rule_match_ip(rule, &match);
		dsfield = match.key->tos;
	}

	switch (addr_type) {
	case 0:
		offload_type = PPE_PKT_TYPE_BRIDGE;
		if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS)) {
			struct flow_match_eth_addrs match;

			flow_rule_match_eth_addrs(rule, &match);
			memcpy(data.eth.h_dest, match.key->dst, ETH_ALEN);
			memcpy(data.eth.h_source, match.key->src, ETH_ALEN);
		} else {
			return -EOPNOTSUPP;
		}
		break;
	case FLOW_DISSECTOR_KEY_IPV4_ADDRS:
		offload_type = PPE_PKT_TYPE_IPV4_HNAPT;
		break;
	case FLOW_DISSECTOR_KEY_IPV6_ADDRS:
		offload_type = PPE_PKT_TYPE_IPV6_ROUTE_5T;
		break;
	default:
		return -EOPNOTSUPP;
	}

	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_MANGLE:
			if (offload_type == PPE_PKT_TYPE_BRIDGE)
				return -EOPNOTSUPP;

			if (act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_ETH)
				airoha_ppe_flow_mangle_eth(act, &data.eth);
			break;
		case FLOW_ACTION_REDIRECT:
			odev = act->dev;
			break;
		case FLOW_ACTION_PRIORITY:
		case FLOW_ACTION_CSUM:
			break;
		case FLOW_ACTION_VLAN_PUSH:
			if (data.vlan.num == 2 ||
			    act->vlan.proto != htons(ETH_P_8021Q))
				return -EOPNOTSUPP;

			data.vlan.hdr[data.vlan.num].id = act->vlan.vid;
			data.vlan.hdr[data.vlan.num].proto = act->vlan.proto;
			data.vlan.hdr[data.vlan.num].prio = act->vlan.prio;
			data.vlan.num++;
			break;
		case FLOW_ACTION_VLAN_POP:
			break;
		case FLOW_ACTION_PPPOE_PUSH:
			if (data.pppoe.num == 1 || data.vlan.num == 2)
				return -EOPNOTSUPP;

			data.pppoe.sid = act->pppoe.sid;
			data.pppoe.num++;
			break;
		default:
			return -EOPNOTSUPP;
		}
	}

	if (!is_valid_ether_addr(data.eth.h_source) ||
	    !is_valid_ether_addr(data.eth.h_dest)) {
		dev_err(eth->dev, "Invalid ether addr on flow replace\n");
		return -EINVAL;
	}

	err = airoha_ppe_vlan_path(eth, rule, odev,
				   offload_type == PPE_PKT_TYPE_BRIDGE, &vlan_path, NULL);
	if (err)
		return err;
	if (airoha_ppe_vlan_affected(&vlan_path)) {
		data.vlan.num = vlan_path.output_tagged;
		data.vlan.hdr[0].id = vlan_path.output_tci & VLAN_VID_MASK;
		data.vlan.hdr[0].prio = FIELD_GET(VLAN_PRIO_MASK, vlan_path.output_tci);
		data.vlan.hdr[0].proto = vlan_path.output_tpid;
	}

	err = airoha_ppe_foe_entry_prepare(eth, &hwe, odev, offload_type,
					   &data, l4proto, dsfield);
	if (err)
		return err;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS)) {
		struct flow_match_ports ports;

		if (offload_type == PPE_PKT_TYPE_BRIDGE)
			return -EOPNOTSUPP;

		flow_rule_match_ports(rule, &ports);
		data.src_port = ports.key->src;
		data.dst_port = ports.key->dst;
	} else if (offload_type != PPE_PKT_TYPE_BRIDGE) {
		return -EOPNOTSUPP;
	}

	if (addr_type == FLOW_DISSECTOR_KEY_IPV4_ADDRS) {
		struct flow_match_ipv4_addrs addrs;

		flow_rule_match_ipv4_addrs(rule, &addrs);
		data.v4.src_addr = addrs.key->src;
		data.v4.dst_addr = addrs.key->dst;
		airoha_ppe_foe_entry_set_ipv4_tuple(&hwe, &data, false);
	}

	if (addr_type == FLOW_DISSECTOR_KEY_IPV6_ADDRS) {
		struct flow_match_ipv6_addrs addrs;

		flow_rule_match_ipv6_addrs(rule, &addrs);

		data.v6.src_addr = addrs.key->src;
		data.v6.dst_addr = addrs.key->dst;
		airoha_ppe_foe_entry_set_ipv6_tuple(&hwe, &data);
	}

	flow_action_for_each(i, act, &rule->action) {
		if (act->id != FLOW_ACTION_MANGLE)
			continue;

		if (offload_type == PPE_PKT_TYPE_BRIDGE)
			return -EOPNOTSUPP;

		switch (act->mangle.htype) {
		case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
		case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
			err = airoha_ppe_flow_mangle_ports(act, &data);
			break;
		case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
			err = airoha_ppe_flow_mangle_ipv4(act, &data);
			break;
		case FLOW_ACT_MANGLE_HDR_TYPE_ETH:
			/* handled earlier */
			break;
		default:
			return -EOPNOTSUPP;
		}

		if (err) {
			dev_err(eth->dev, "Failed to mangle flow (err: %d)\n", err);
			return err;
		}
	}

	if (addr_type == FLOW_DISSECTOR_KEY_IPV4_ADDRS) {
		err = airoha_ppe_foe_entry_set_ipv4_tuple(&hwe, &data, true);
		if (err)
			return err;
	}

	e = kzalloc(sizeof(*e), GFP_KERNEL);
	if (!e) {
		dev_err(eth->dev, "OOM allocating flow table entry\n");
		return -ENOMEM;
	}

	e->cookie = f->cookie;
	e->vlan_path = vlan_path;
	memcpy(&e->data, &hwe, sizeof(e->data));

	err = airoha_ppe_foe_flow_commit_entry(eth->ppe, e);
	if (err) {
		dev_err(eth->dev, "Failed to commit PPE flow entry (err: %d)\n", err);
		goto free_entry;
	}

	err = rhashtable_insert_fast(&eth->flow_table, &e->node,
				     airoha_flow_table_params);
	if (err < 0) {
		dev_err(eth->dev, "Failed to insert into rhashtable (err: %d)\n", err);
		goto remove_foe_entry;
	}

	return 0;

remove_foe_entry:
	airoha_ppe_foe_flow_remove_entry(eth->ppe, e);
free_entry:
	kfree(e);

	return err;
}

static int airoha_ppe_flow_offload_destroy(struct airoha_eth *eth,
					   struct flow_cls_offload *f)
{
	struct airoha_flow_table_entry *e;

	e = rhashtable_lookup(&eth->flow_table, &f->cookie,
			      airoha_flow_table_params);
	if (!e)
		return -ENOENT;

	airoha_ppe_foe_flow_remove_entry(eth->ppe, e);
	rhashtable_remove_fast(&eth->flow_table, &e->node,
			       airoha_flow_table_params);
	kfree(e);

	return 0;
}

static int airoha_ppe_flow_offload_stats(struct airoha_eth *eth,
					 struct flow_cls_offload *f)
{
	struct airoha_flow_table_entry *e;
	u32 idle;

	e = rhashtable_lookup(&eth->flow_table, &f->cookie,
			      airoha_flow_table_params);
	if (!e)
		return -ENOENT;

	idle = airoha_ppe_entry_idle_time(eth->ppe, e);
	f->stats.lastused = jiffies - idle * HZ;

	if (e->hash != 0xffff) {
		struct airoha_foe_stats64 stats = {};

		airoha_ppe_foe_entry_get_stats(eth->ppe, e->hash, &stats);
		f->stats.pkts += (stats.packets - e->stats.packets);
		f->stats.bytes += (stats.bytes - e->stats.bytes);
		e->stats = stats;
	}

	return 0;
}

static int airoha_ppe_flow_offload_cmd(struct airoha_eth *eth,
				       struct net_device *dev,
				       struct flow_cls_offload *f,
				       const void *owner)
{
	bool v1 = eth->soc->foe_format == AIROHA_FOE_FORMAT_V1;

	if (v1 && !dev)
		return -EOPNOTSUPP;

	switch (f->command) {
	case FLOW_CLS_REPLACE:
		if (v1) {
			int err;

			err = airoha_ppe_v1_flow_offload_replace(eth->ppe, f, owner, dev);
			if (err && err != -EEXIST)
				dev_dbg_ratelimited(eth->dev,
						    "FoE v1 replace failed: cookie=%lx dev=%s err=%d\n",
						    f->cookie, dev->name, err);
			return err;
		}
		return airoha_ppe_flow_offload_replace(eth, f);
	case FLOW_CLS_DESTROY:
		return v1 ? airoha_ppe_v1_flow_offload_destroy(eth->ppe, f) :
			    airoha_ppe_flow_offload_destroy(eth, f);
	case FLOW_CLS_STATS:
		return v1 ? airoha_ppe_v1_flow_offload_stats(eth->ppe, f) :
			    airoha_ppe_flow_offload_stats(eth, f);
	default:
		return -EOPNOTSUPP;
	}
}

static int airoha_ppe_flush_sram_entries(struct airoha_ppe *ppe)
{
	u32 sram_num_entries = airoha_ppe_get_total_sram_num_entries(ppe);
	struct airoha_foe_entry *hwe = ppe->foe;
	int i;

	dev_info(ppe->eth->dev, "Flushing %u SRAM entries\n", sram_num_entries);
	for (i = 0; i < sram_num_entries; i++) {
		int err;

		memset(&hwe[i], 0, sizeof(*hwe));
		err = airoha_ppe_foe_commit_sram_entry(ppe, i);
		if (err) {
			dev_err(ppe->eth->dev,
				"failed to flush SRAM entry %d, err %d\n",
				i, err);
			return err;
		}
	}

	return 0;
}

static struct airoha_npu *airoha_ppe_npu_get(struct airoha_eth *eth)
{
	struct airoha_npu *npu;

	if (!eth->ppe_host_ops || !eth->ppe_host_ops->npu_get)
		return ERR_PTR(-EOPNOTSUPP);

	npu = eth->ppe_host_ops->npu_get(eth);
	if (!npu)
		npu = ERR_PTR(-EOPNOTSUPP);

	if (IS_ERR(npu) && PTR_ERR(npu) != -EOPNOTSUPP) {
		dev_info(eth->dev, "Requesting airoha-npu module\n");
		request_module("airoha-npu");
		npu = eth->ppe_host_ops->npu_get(eth);
		if (!npu)
			npu = ERR_PTR(-EOPNOTSUPP);
	}

	if (IS_ERR(npu))
		dev_err(eth->dev, "Failed to get NPU module\n");

	return npu;
}

static int airoha_ppe_wait_for_npu_init(struct airoha_eth *eth)
{
	int err;
	u32 val;

	/* PPE_FLOW_CFG default register value is 0. Since we reset FE
	 * during the device probe we can just check the configured value
	 * is not 0 here.
	 */
	dev_info(eth->dev, "Waiting for NPU init on PPE 0\n");
	err = read_poll_timeout(airoha_fe_rr, val, val, USEC_PER_MSEC,
				100 * USEC_PER_MSEC, false, eth,
				REG_PPE_PPE_FLOW_CFG(0));
	if (err) {
		dev_err(eth->dev, "Timeout waiting for NPU initialization on PPE 0\n");
		return err;
	}

	if (airoha_ppe_is_enabled(eth, 1)) {
		dev_info(eth->dev, "Waiting for NPU init on PPE 1\n");
		err = read_poll_timeout(airoha_fe_rr, val, val, USEC_PER_MSEC,
					100 * USEC_PER_MSEC, false, eth,
					REG_PPE_PPE_FLOW_CFG(1));
		if (err)
			dev_err(eth->dev, "Timeout waiting for NPU initialization on PPE 1\n");
	}

	return err;
}

static int airoha_ppe_offload_setup(struct airoha_eth *eth)
{
	struct airoha_npu *npu = airoha_ppe_npu_get(eth);
	struct airoha_ppe *ppe = eth->ppe;
	int err, ppe_num_stats_entries;

	dev_info(eth->dev, "Setting up PPE offload\n");
	if (IS_ERR(npu)) {
		/* NPU disabled / unavailable (e.g. EN7523 with no NPU firmware).
		 * Run CPU-direct PPE offload: the FOE commit path already
		 * supports the no-NPU case. Do the HW init once and leave
		 * eth->npu NULL so the commit/stats paths skip the NPU.
		 */
		if (!ppe->offload_setup_done) {
			airoha_ppe_hw_init(ppe);
			ppe->offload_setup_done = true;
			dev_info(eth->dev,
				 "PPE offload setup completed (no NPU, CPU-direct)\n");
		}
		return 0;
	}

	err = eth->ppe_host_ops->npu_ppe_init(npu);
	if (err && err != -EOPNOTSUPP) {
		dev_err(eth->dev, "NPU PPE init failed (err: %d)\n", err);
		goto error_npu_put;
	}

	if (err != -EOPNOTSUPP) {
		err = airoha_ppe_wait_for_npu_init(eth);
		if (err)
			goto error_npu_put;

		ppe_num_stats_entries = airoha_ppe_get_total_num_stats_entries(ppe);
		if (ppe_num_stats_entries > 0) {
			err = eth->ppe_host_ops->npu_ppe_init_stats(npu,
						      ppe->foe_stats_dma,
						      ppe_num_stats_entries);
			if (err) {
				dev_err(eth->dev, "NPU PPE stats init failed (err: %d)\n", err);
				goto error_npu_put;
			}
		}
	}

	airoha_ppe_hw_init(ppe);
	airoha_ppe_foe_flow_stats_reset(ppe, npu);

	rcu_assign_pointer(eth->npu, npu);
	synchronize_rcu();
	WRITE_ONCE(ppe->offload_setup_done, true);

	dev_info(eth->dev, "PPE offload setup completed successfully\n");
	return 0;

error_npu_put:
	eth->ppe_host_ops->npu_put(npu);

	return err;
}

int airoha_ppe_setup_tc_block_cb(struct airoha_ppe_dev *dev, void *type_data)
{
	struct airoha_ppe *ppe = dev->priv;
	struct airoha_eth *eth = ppe->eth;
	int err = 0;

	/* Netfilter flowtable can try to offload flower rules while not all
	 * the net_devices are registered or initialized. Delay offloading
	 * until all net_devices are registered in the system.
	 */
	if (!test_bit(DEV_STATE_REGISTERED, &eth->state))
		return -EBUSY;

	mutex_lock(&flow_offload_mutex);

	if (!eth->npu && !eth->ppe->offload_setup_done) {
		dev_info(eth->dev, "NPU not attached, setting up offload\n");
		err = airoha_ppe_offload_setup(eth);
	}
	if (!err)
		err = airoha_ppe_flow_offload_cmd(eth, NULL, type_data, NULL);

	mutex_unlock(&flow_offload_mutex);

	return err;
}

static void airoha_ppe_check_skb_gem(struct airoha_ppe_dev *dev, struct sk_buff *skb,
				     u16 hash, bool rx_wlan, u16 gem)
{
	struct airoha_ppe *ppe = dev->priv;
	u32 sw_idx;
	u16 now, diff;

	if (airoha_ppe_hw_to_sw_idx(ppe, hash, &sw_idx))
		return;

	now = (u16)jiffies;
	diff = now - ppe->foe_check_time[sw_idx];
	if (diff < HZ / 10)
		return;

	ppe->foe_check_time[sw_idx] = now;
	airoha_ppe_foe_insert_entry(ppe, skb, sw_idx, rx_wlan, gem);
}

void airoha_ppe_check_skb(struct airoha_ppe_dev *dev, struct sk_buff *skb,
			  u16 hash, bool rx_wlan)
{
	airoha_ppe_check_skb_gem(dev, skb, hash, rx_wlan, AIROHA_PPE_RX_GEM_NONE);
}

void airoha_ppe_check_xpon_skb(struct airoha_ppe_dev *dev, struct sk_buff *skb,
			       u16 hash, u16 ingress_gem)
{
	airoha_ppe_check_skb_gem(dev, skb, hash, false, ingress_gem);
}

void airoha_ppe_init_upd_mem(struct airoha_gdm_dev *dev, const u8 *addr)
{
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	u32 val;

	if (!eth->soc->num_ppe)
		return;

	dev_info(eth->dev, "Initializing UPD mem for port id %d\n", port->id);

	val = (addr[2] << 24) | (addr[3] << 16) | (addr[4] << 8) | addr[5];
	airoha_fe_wr(eth, REG_UPDMEM_DATA(0), val);
	airoha_fe_wr(eth, REG_UPDMEM_CTRL(0),
		     FIELD_PREP(PPE_UPDMEM_ADDR_MASK, port->id) |
		     PPE_UPDMEM_WR_MASK | PPE_UPDMEM_REQ_MASK);

	val = (addr[0] << 8) | addr[1];
	airoha_fe_wr(eth, REG_UPDMEM_DATA(0), val);
	airoha_fe_wr(eth, REG_UPDMEM_CTRL(0),
		     FIELD_PREP(PPE_UPDMEM_ADDR_MASK, port->id) |
		     FIELD_PREP(PPE_UPDMEM_OFFSET_MASK, 1) |
		     PPE_UPDMEM_WR_MASK | PPE_UPDMEM_REQ_MASK);
}

struct airoha_ppe_dev *airoha_ppe_get_dev(struct device *dev)
{
	struct platform_device *pdev;
	struct device_node *np;
	struct airoha_eth *eth;

	np = of_parse_phandle(dev->of_node, "airoha,eth", 0);
	if (!np)
		return ERR_PTR(-ENODEV);

	pdev = of_find_device_by_node(np);
	if (!pdev) {
		dev_err(dev, "cannot find device node %s\n", np->name);
		of_node_put(np);
		return ERR_PTR(-ENODEV);
	}
	of_node_put(np);

	if (!try_module_get(THIS_MODULE)) {
		dev_err(dev, "failed to get the device driver module\n");
		goto error_pdev_put;
	}

	eth = platform_get_drvdata(pdev);
	if (!eth) {
		dev_err(dev, "failed to get platform drvdata for airoha_eth\n");
		goto error_module_put;
	}

	if (!device_link_add(dev, &pdev->dev, DL_FLAG_AUTOREMOVE_SUPPLIER)) {
		dev_err(&pdev->dev,
			"failed to create device link to consumer %s\n",
			dev_name(dev));
		goto error_module_put;
	}

	if (!eth->ppe_dev) {
		dev_err(dev, "Ethernet PPE is not available\n");
		goto error_module_put;
	}

	dev_info(dev, "Successfully retrieved PPE device\n");
	return eth->ppe_dev;

error_module_put:
	module_put(THIS_MODULE);
error_pdev_put:
	platform_device_put(pdev);

	return ERR_PTR(-ENODEV);
}
EXPORT_SYMBOL_GPL(airoha_ppe_get_dev);

void airoha_ppe_put_dev(struct airoha_ppe_dev *dev)
{
	module_put(THIS_MODULE);
	if (dev->parent)
		put_device(dev->parent);
}
EXPORT_SYMBOL_GPL(airoha_ppe_put_dev);

static void airoha_ppe_common_init(struct airoha_ppe *common,
				   struct airoha_eth *eth, void *priv)
{
	common->eth = eth;
	common->dev.priv = priv;
	common->dev.parent = eth->dev;
}

static int airoha_ppe_common_alloc_foe(struct airoha_ppe *common,
				       size_t size)
{
	struct device *dev = common->eth->dev;

	common->foe = dmam_alloc_coherent(dev, size, &common->foe_dma, GFP_KERNEL);
	if (!common->foe)
		return dev_err_probe(dev, -ENOMEM,
				     "failed to allocate %zu bytes for PPE FoE table\n",
				     size);

	return 0;
}

static void airoha_ppe_common_enable(struct airoha_ppe *common)
{
	common->dev.enabled = true;
	common->eth->ppe_dev = &common->dev;
}

static void airoha_ppe_common_disable(struct airoha_ppe *common)
{
	debugfs_remove_recursive(common->debugfs_dir);
	common->debugfs_dir = NULL;
	common->dev.enabled = false;
	if (common->eth->ppe_dev == &common->dev)
		common->eth->ppe_dev = NULL;
}

static int airoha_ppe_datapath_init(struct airoha_eth *eth)
{
	int foe_size, err, ppe_num_stats_entries;
	u32 ppe_num_entries;
	struct airoha_ppe *ppe;

	dev_info(eth->dev, "Starting PPE Initialization\n");
	ppe = devm_kzalloc(eth->dev, sizeof(*ppe), GFP_KERNEL);
	if (!ppe) {
		dev_err(eth->dev, "OOM allocating struct airoha_ppe\n");
		return -ENOMEM;
	}

	airoha_ppe_common_init(ppe, eth, ppe);
	ppe->dev.ops.setup_tc_block_cb = airoha_ppe_setup_tc_block_cb;
	ppe->dev.ops.check_skb = airoha_ppe_check_skb;
	INIT_LIST_HEAD(&ppe->block_cb_list);
	INIT_HLIST_HEAD(&ppe->pending_flows);

	ppe_num_entries = airoha_ppe_get_total_num_entries(ppe);
	foe_size = ppe_num_entries * AIROHA_FOE_ENTRY_SIZE;
	err = airoha_ppe_common_alloc_foe(ppe, foe_size);
	if (err)
		return err;

	ppe->foe_flow = devm_kzalloc(eth->dev,
				     ppe_num_entries * sizeof(*ppe->foe_flow),
				     GFP_KERNEL);
	if (!ppe->foe_flow) {
		dev_err(eth->dev, "OOM allocating FOE flows array\n");
		return -ENOMEM;
	}

	ppe_num_stats_entries = airoha_ppe_get_total_num_stats_entries(ppe);
	if (ppe_num_stats_entries > 0) {
		foe_size = ppe_num_stats_entries * sizeof(*ppe->foe_stats);
		ppe->foe_stats = dmam_alloc_coherent(eth->dev, foe_size,
						     &ppe->foe_stats_dma,
						     GFP_KERNEL);
		if (!ppe->foe_stats) {
			dev_err(eth->dev, "Failed to allocate DMA coherent memory for FOE stats\n");
			return -ENOMEM;
		}
	}

	ppe->foe_check_time = devm_kcalloc(eth->dev, ppe_num_entries,
					   sizeof(*ppe->foe_check_time), GFP_KERNEL);
	if (!ppe->foe_check_time) {
		dev_err(eth->dev, "OOM allocating FOE check time array\n");
		return -ENOMEM;
	}

	err = airoha_ppe_flush_sram_entries(ppe);
	if (err) {
		dev_err(eth->dev, "Failed to flush SRAM entries during init (err: %d)\n", err);
		return err;
	}

	err = rhashtable_init(&eth->flow_table, &airoha_flow_table_params);
	if (err) {
		dev_err(eth->dev, "Failed to initialize global flow rhashtable (err: %d)\n", err);
		return err;
	}

	err = rhashtable_init(&ppe->l2_flows, &airoha_l2_flow_table_params);
	if (err) {
		dev_err(eth->dev, "Failed to initialize L2 flow rhashtable (err: %d)\n", err);
		goto error_flow_table_destroy;
	}

	err = airoha_ppe_debugfs_init(ppe);
	if (err) {
		dev_err(eth->dev, "Failed to init PPE debugfs (err: %d)\n", err);
		goto error_l2_flow_table_destroy;
	}

	eth->ppe = ppe;
	/* AN7552 also learns CPU-local LRO flows without a TC flowtable. */
	if (airoha_is(eth, 7552)) {
		airoha_ppe_hw_init(ppe);
		ppe->offload_setup_done = true;
	}
	airoha_ppe_common_enable(ppe);
	airoha_whnat_set_ppe(ppe);
	dev_info(eth->dev, "PPE Initialization completed successfully\n");
	return 0;

error_l2_flow_table_destroy:
	rhashtable_destroy(&ppe->l2_flows);
error_flow_table_destroy:
	rhashtable_destroy(&eth->flow_table);

	return err;
}

static void airoha_ppe_datapath_deinit(struct airoha_eth *eth)
{
	struct airoha_npu *npu;
	int i;

	for (i = 0; i < eth->soc->num_ppe; i++)
		airoha_fe_clear(eth, REG_PPE_GLO_CFG(i), PPE_GLO_CFG_EN_MASK);

	airoha_whnat_clear_ppe(eth->ppe);
	mutex_lock(&flow_offload_mutex);

	npu = rcu_replace_pointer(eth->npu, NULL,
				  lockdep_is_held(&flow_offload_mutex));
	if (npu) {
		synchronize_rcu();
		if (eth->ppe_host_ops && eth->ppe_host_ops->npu_ppe_deinit)
			eth->ppe_host_ops->npu_ppe_deinit(npu);
		if (eth->ppe_host_ops && eth->ppe_host_ops->npu_put)
			eth->ppe_host_ops->npu_put(npu);
	}

	mutex_unlock(&flow_offload_mutex);

	airoha_ppe_common_disable(eth->ppe);
	rhashtable_destroy(&eth->ppe->l2_flows);
	rhashtable_destroy(&eth->flow_table);
	eth->ppe = NULL;
}

/* FoE v1 backend shared by EN751221 and EN7528. */

static size_t airoha_ppe_v1_foe_size(struct airoha_eth *eth)
{
	return (size_t)eth->soc->ppe_dram_entries * AIROHA_FOE_ENTRY_SIZE;
}

static u32 *airoha_ppe_v1_slot(struct airoha_ppe *ppe, u16 hash)
{
	return (u32 *)((u8 *)ppe->foe +
			 (size_t)hash * AIROHA_FOE_ENTRY_SIZE);
}

void airoha_ppe_v1_read_entry(struct airoha_ppe *ppe, u16 hash,
			   struct airoha_foe_entry *entry)
{
	u32 *slot = airoha_ppe_v1_slot(ppe, hash);
	int i;

	dma_rmb();
	for (i = 0; i < AIROHA_FOE_ENTRY_WORDS; i++)
		entry->words[i] = READ_ONCE(slot[i]);
}

static bool airoha_ppe_v1_cache_cmd(struct airoha_ppe *ppe, u32 cmd)
{
	void __iomem *reg = ppe->eth->fe_regs + REG_EN751221_PPE_CACHE_CTL;
	u32 val;

	writel(FIELD_PREP(EN751221_PPE_CACHE_CTL_CMD, cmd) |
	       EN751221_PPE_CACHE_CTL_REQ, reg);
	return !readl_poll_timeout_atomic(reg, val,
					 !(val & EN751221_PPE_CACHE_CTL_REQ),
					 1, 100000);
}

static void airoha_ppe_v1_cache_clean(struct airoha_ppe *ppe)
{
	u32 gate = airoha_fe_rr(ppe->eth, REG_EN751221_PPE_CAH_GATE);

	if (!(gate & EN751221_PPE_CAH_GATE_EN)) {
		airoha_fe_wr(ppe->eth, REG_EN751221_PPE_CAH_GATE,
			     EN751221_PPE_CAH_GATE_DEFAULT);
		gate = airoha_fe_rr(ppe->eth, REG_EN751221_PPE_CAH_GATE);
	}

	airoha_fe_wr(ppe->eth, REG_EN751221_PPE_CAH_GATE,
		     gate & ~EN751221_PPE_CAH_GATE_EN);
	if (!airoha_ppe_v1_cache_cmd(ppe, 4))
		dev_warn(ppe->eth->dev,
			 "PPE cache clear-all timed out\n");
	airoha_fe_wr(ppe->eth, REG_EN751221_PPE_CAH_GATE,
		     gate | EN751221_PPE_CAH_GATE_EN);
}

static u32 *airoha_foe_v1_ib2(struct airoha_foe_entry *entry)
{
	return &entry->words[airoha_foe_v1_ib2_word(entry)];
}

static u32 *airoha_foe_v1_data(struct airoha_foe_entry *entry)
{
	return &entry->words[airoha_foe_v1_data_word(entry)];
}

static u32 *airoha_foe_v1_l2(struct airoha_foe_entry *entry)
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

static void airoha_foe_v1_entry_prepare(struct airoha_foe_entry *entry,
					u8 l4proto, u8 pkt_type,
					u8 pse_port, const u8 *src_mac,
					const u8 *dest_mac)
{
	u32 *ib2, *l2;

	memset(entry, 0, sizeof(*entry));
	entry->ib1 = FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE,
				AIROHA_FOE_STATE_BIND) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_PACKET_TYPE, pkt_type) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_UDP,
				l4proto == IPPROTO_UDP) |
		     AIROHA_FOE_V1_IB1_BIND_CACHE | AIROHA_FOE_IB1_BIND_TTL;

	ib2 = airoha_foe_v1_ib2(entry);
	*ib2 = FIELD_PREP(AIROHA_FOE_V1_IB2_PSE_PORT, pse_port) |
	       FIELD_PREP(AIROHA_FOE_V1_IB2_PORT_MG, 0x3f) |
	       FIELD_PREP(AIROHA_FOE_V1_IB2_PORT_AG, 0x3f);
	if (is_multicast_ether_addr(dest_mac))
		*ib2 |= AIROHA_FOE_V1_IB2_MULTICAST;

	l2 = airoha_foe_v1_l2(entry);
	l2[0] = FIELD_PREP(AIROHA_FOE_L2_ETYPE,
			   pkt_type == PPE_PKT_TYPE_IPV6_ROUTE_5T ?
			   ETH_P_IPV6 : ETH_P_IP);
	l2[1] = get_unaligned_be32(dest_mac);
	l2[2] = FIELD_PREP(AIROHA_FOE_L2_DMAC_LO,
			   get_unaligned_be16(dest_mac + 4));
	l2[3] = get_unaligned_be32(src_mac);
	l2[4] = FIELD_PREP(AIROHA_FOE_L2_SMAC_LO,
			   get_unaligned_be16(src_mac + 4));
}

static void airoha_foe_v1_entry_set_ipv4_tuple(struct airoha_foe_entry *entry,
						bool egress, __be32 src_addr,
						__be16 src_port,
						__be32 dest_addr,
						__be16 dest_port)
{
	unsigned int base = egress ? 5 : 1;

	entry->words[base] = be32_to_cpu(src_addr);
	entry->words[base + 1] = be32_to_cpu(dest_addr);
	entry->words[base + 2] =
		FIELD_PREP(AIROHA_FOE_PORTS_SPORT, be16_to_cpu(src_port)) |
		FIELD_PREP(AIROHA_FOE_PORTS_DPORT, be16_to_cpu(dest_port));
}

static void airoha_foe_v1_entry_set_ipv6_tuple(struct airoha_foe_entry *entry,
						const struct in6_addr *src_addr,
						__be16 src_port,
						const struct in6_addr *dest_addr,
						__be16 dest_port)
{
	int i;

	for (i = 0; i < 4; i++) {
		entry->words[1 + i] = be32_to_cpu(src_addr->s6_addr32[i]);
		entry->words[5 + i] = be32_to_cpu(dest_addr->s6_addr32[i]);
	}
	entry->words[9] =
		FIELD_PREP(AIROHA_FOE_PORTS_SPORT, be16_to_cpu(src_port)) |
		FIELD_PREP(AIROHA_FOE_PORTS_DPORT, be16_to_cpu(dest_port));
}

static void airoha_foe_v1_entry_set_pse_port(struct airoha_foe_entry *entry,
					      u8 port)
{
	u32 *ib2 = airoha_foe_v1_ib2(entry);

	*ib2 &= ~(AIROHA_FOE_V1_IB2_PSE_PORT | AIROHA_FOE_V1_IB2_PSE_QOS);
	*ib2 |= FIELD_PREP(AIROHA_FOE_V1_IB2_PSE_PORT, port);
	if (port == AIROHA_FOE_V1_FP_QDMA_HW || port == AIROHA_FOE_V1_FP_QDMA_LAN)
		*ib2 |= AIROHA_FOE_V1_IB2_PSE_QOS;
}

static void airoha_foe_v1_entry_set_queue(struct airoha_foe_entry *entry,
					   u8 queue)
{
	u32 *ib2 = airoha_foe_v1_ib2(entry);

	*ib2 &= ~AIROHA_FOE_V1_IB2_QID;
	*ib2 |= FIELD_PREP(AIROHA_FOE_V1_IB2_QID, queue);
}

static int airoha_foe_v1_entry_set_xpon(struct airoha_foe_entry *entry,
					 struct net_device *odev,
					 bool vlan_valid, u16 vlan_id,
					 bool pcp_valid, u8 pcp,
					 struct xpon_endpoint_config *endpoint)
{
	struct airoha_xpon_tx_info info = {};
	struct net_device *lower;
	u32 *data;
	int err;

	err = xpon_endpoint_get_path(odev, &lower, endpoint);
	if (!err) {
		struct airoha_gdm_dev *gdm;

		gdm = airoha_gdm_from_netdev(lower);
		if (!gdm || !airoha_is_econet(gdm->eth) ||
		    gdm->port->id != AIROHA_GDM2_IDX ||
		    endpoint->type != XPON_ENDPOINT_GEM)
			return -EOPNOTSUPP;
		info.gem_port_id = endpoint->wire_id;
		info.tcont = endpoint->channel;
		info.queue = endpoint->queue;
	} else if (err == -EOPNOTSUPP) {
		struct airoha_gdm_dev *gdm = airoha_gdm_from_netdev(odev);
		struct xpon_vlan_rule treatment;
		u16 tci = vlan_id | FIELD_PREP(VLAN_PRIO_MASK, pcp);

		if (gdm && gdm->port->id == AIROHA_GDM2_IDX) {
			struct airoha_gdm_dev *port = airoha_ppe_xpon_port(gdm->eth);

			if (port) {
				err = airoha_ppe_vlan_tx(port, vlan_valid, htons(ETH_P_8021Q),
							 &tci, U16_MAX, &info, &treatment);
				if (err < 0)
					return err;
				if (err > 0)
					goto resolved;
			}
		}
		err = airoha_eth_xpon_get_tx_info(odev, vlan_valid, vlan_id,
						  pcp_valid, pcp, &info);
	}
	if (err)
		return err;
resolved:
	if (info.oam || info.gem_port_id > 0xfff || info.tcont >= 32 ||
	    info.queue >= 8)
		return -EOPNOTSUPP;

	airoha_foe_v1_entry_set_pse_port(entry, AIROHA_FOE_V1_FP_QDMA_HW);
	airoha_foe_v1_entry_set_queue(entry, info.queue);
	data = airoha_foe_v1_data(entry);
	*data &= ~(AIROHA_FOE_V1_SHAPER_ID | AIROHA_FOE_V1_CHANNEL);
	*data |= FIELD_PREP(AIROHA_FOE_V1_CHANNEL, info.tcont);
	airoha_foe_v1_l2_set(entry, 0, AIROHA_FOE_L2_ETYPE,
			     info.gem_port_id);

	return 0;
}

static int airoha_foe_v1_entry_set_vlan(struct airoha_foe_entry *entry,
					u16 vid, u8 prio, __be16 proto)
{
	if (proto != htons(ETH_P_8021Q) || vid > VLAN_VID_MASK || prio > 7)
		return -EOPNOTSUPP;

	entry->ib1 &= ~(AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER |
			AIROHA_FOE_IB1_BIND_VPM);
	entry->ib1 |= FIELD_PREP(AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER, 1) |
		      FIELD_PREP(AIROHA_FOE_IB1_BIND_VPM, 1);
	airoha_foe_v1_l2_set(entry, 0, AIROHA_FOE_L2_VLAN1,
			     FIELD_PREP(VLAN_PRIO_MASK, prio) | vid);

	return 0;
}

static void airoha_foe_v1_entry_set_dsa(struct airoha_foe_entry *entry,
					 int port, bool passthrough)
{
	u32 etype = BIT(port) & GENMASK(5, 0);

	if (passthrough)
		etype |= BIT(7);
	if (!(entry->ib1 & AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER))
		entry->ib1 |= FIELD_PREP(AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER, 1);
	else
		etype |= BIT(8);

	airoha_foe_v1_l2_set(entry, 0, AIROHA_FOE_L2_ETYPE, etype);
	if (!(etype & BIT(8)))
		airoha_foe_v1_l2_set(entry, 0, AIROHA_FOE_L2_VLAN1, 0);
	entry->ib1 &= ~AIROHA_FOE_V1_IB1_BIND_VLAN_TAG;
}

static void airoha_foe_v1_entry_set_pppoe(struct airoha_foe_entry *entry,
					   u16 sid)
{
	if (!(entry->ib1 & AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER) ||
	    (entry->ib1 & AIROHA_FOE_V1_IB1_BIND_VLAN_TAG))
		airoha_foe_v1_l2_set(entry, 0, AIROHA_FOE_L2_ETYPE,
				     ETH_P_PPP_SES);
	entry->ib1 |= AIROHA_FOE_V1_IB1_BIND_PPPOE;
	airoha_foe_v1_l2_set(entry, 4, AIROHA_FOE_L2_PPPOE_ID, sid);
}

static void airoha_foe_v1_entry_set_bind_metadata(struct airoha_foe_entry *entry)
{
	u32 *data = airoha_foe_v1_data(entry);
	u32 *ib2 = airoha_foe_v1_ib2(entry);
	u8 port = FIELD_GET(AIROHA_FOE_V1_IB2_PSE_PORT, *ib2);
	/*
	 * EN7528 WDMA/WED receives (wcid << 6) | bss out-of-band in WDMA RX
	 * info3 even when VLAN_LAYER=0. Forcing VLAN_LAYER=1 with VPM=0 makes
	 * PPE inject 4 bytes (etype + vlan1) in-band at offset 12 before
	 * 0x0800, which MT7915E transmits verbatim and WiFi clients drop.
	 */
	bool wdma = port == AIROHA_FOE_V1_FP_QDMA_LAN &&
		    FIELD_GET(AIROHA_FOE_V1_SHAPER_ID, *data) == 0x7f;

	entry->ib1 &= ~AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER;
	if (!wdma)
		entry->ib1 |= FIELD_PREP(AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER, 1);

	*data &= ~AIROHA_FOE_V1_ACTDP;
	/* The LAN QDMA still delivers to GDM1. */
	if (port == AIROHA_FOE_V1_FP_QDMA_LAN)
		port = FE_PSE_PORT_GDM1;
	if (port != AIROHA_FOE_V1_FP_QDMA_HW)
		*data |= FIELD_PREP(AIROHA_FOE_V1_ACTDP, port + 6);
}

static u32 airoha_foe_v1_packet_type(const struct airoha_foe_entry *entry)
{
	return FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1);
}

static void airoha_ppe_v1_commit_entry(struct airoha_ppe *ppe,
				    struct airoha_foe_entry *entry, u16 hash,
				    const struct airoha_foe_entry *lookup_raw)
{
	u32 *slot = airoha_ppe_v1_slot(ppe, hash);
	u16 timestamp = airoha_fe_rr(ppe->eth, REG_FE_FOE_TS) &
			AIROHA_FOE_IB1_BIND_TIMESTAMP;
	int i;

	entry->ib1 &= ~AIROHA_FOE_IB1_BIND_TIMESTAMP;
	entry->ib1 |= FIELD_PREP(AIROHA_FOE_IB1_BIND_TIMESTAMP, timestamp) |
		AIROHA_FOE_V1_IB1_BIND_CACHE | AIROHA_FOE_IB1_BIND_TTL |
		AIROHA_FOE_IB1_BIND_KEEPALIVE;
	airoha_foe_v1_entry_set_bind_metadata(entry);

	if (lookup_raw) {
		switch (airoha_foe_v1_packet_type(lookup_raw)) {
		case PPE_PKT_TYPE_IPV4_HNAPT:
			entry->words[3] = lookup_raw->words[3];
			fallthrough;
		case PPE_PKT_TYPE_IPV4_ROUTE:
			entry->words[1] = lookup_raw->words[1];
			entry->words[2] = lookup_raw->words[2];
			break;
		case PPE_PKT_TYPE_IPV6_ROUTE_5T:
			for (i = 1; i <= 9; i++)
				entry->words[i] = lookup_raw->words[i];
			break;
		default:
			break;
		}
	}

	for (i = 1; i < AIROHA_FOE_ENTRY_WORDS; i++)
		WRITE_ONCE(slot[i], entry->words[i]);
	dma_wmb();
	WRITE_ONCE(slot[0], entry->words[0]);
	dma_wmb();
	airoha_ppe_v1_cache_clean(ppe);
}

static void airoha_ppe_v1_invalidate_entry(struct airoha_ppe *ppe, u16 hash)
{
	if (hash == AIROHA_FOE_V1_INVALID_HASH ||
	    hash >= ppe->eth->soc->ppe_dram_entries)
		return;
	WRITE_ONCE(airoha_ppe_v1_slot(ppe, hash)[0], 0);
	/* Publish the invalid state before the caller clears the cache. */
	dma_wmb();
}

static u32 airoha_ppe_v1_raw_state(const struct airoha_foe_entry *raw)
{
	return FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, raw->ib1);
}

static void airoha_ppe_v1_clear_owner(struct airoha_ppe *ppe, u16 hash)
{
	struct airoha_flow_table_entry *owner;

	if (hash == AIROHA_FOE_V1_INVALID_HASH ||
	    hash >= ppe->eth->soc->ppe_dram_entries)
		return;

	owner = ppe->v1.foe_owner[hash];
	if (owner && owner->hash == hash) {
		owner->hash = AIROHA_FOE_V1_INVALID_HASH;
		owner->v1_ingress_gem = AIROHA_PPE_RX_GEM_NONE;
	}
	ppe->v1.foe_owner[hash] = NULL;
}

static void airoha_ppe_v1_release_flow_slot(struct airoha_ppe *ppe,
					 struct airoha_flow_table_entry *flow,
					 bool invalidate)
{
	u16 hash = flow->hash;

	if (hash == AIROHA_FOE_V1_INVALID_HASH ||
	    hash >= ppe->eth->soc->ppe_dram_entries ||
	    ppe->v1.foe_owner[hash] != flow) {
		flow->hash = AIROHA_FOE_V1_INVALID_HASH;
		flow->v1_ingress_gem = AIROHA_PPE_RX_GEM_NONE;
		return;
	}

	if (invalidate)
		airoha_ppe_v1_invalidate_entry(ppe, hash);
	ppe->v1.foe_owner[hash] = NULL;
	flow->hash = AIROHA_FOE_V1_INVALID_HASH;
	flow->v1_ingress_gem = AIROHA_PPE_RX_GEM_NONE;
}

static bool
airoha_ppe_v1_endpoint_valid(struct airoha_flow_table_entry *flow)
{
	struct xpon_endpoint_config config;
	struct net_device *lower;

	if (!flow->v1_xpon_dev)
		return true;
	if (xpon_endpoint_get_path(flow->v1_xpon_dev, &lower, &config))
		return false;

	return xpon_endpoint_same_binding(&config, &flow->v1_xpon_config);
}

static void airoha_ppe_v1_free_flow(struct airoha_flow_table_entry *flow)
{
	if (flow->v1_xpon_dev)
		dev_put(flow->v1_xpon_dev);
	kfree(flow);
}

static void airoha_ppe_v1_l2_kill(struct airoha_ppe *ppe,
				  struct airoha_flow_table_entry *parent);
static void airoha_ppe_v1_l2_reap(struct airoha_ppe *ppe,
				  struct airoha_flow_table_entry *parent,
				  bool all);

static bool airoha_ppe_v1_ingress_dev_event(struct airoha_ppe *ppe,
					    struct airoha_flow_table_entry *flow,
					    struct net_device *dev)
{
	const struct airoha_ppe_vlan_path *path = &flow->vlan_path;
	struct airoha_gdm_dev *port;

	if (!path->ingress_vlan_ifindex ||
	    (path->ingress_vlan_ifindex != dev->ifindex &&
	     path->ingress_lower_ifindex != dev->ifindex))
		return false;

	port = airoha_ppe_xpon_port(ppe->eth);
	return port && dev_net(netdev_from_priv(port)) == dev_net(dev);
}

static int airoha_ppe_v1_netdev_event(struct notifier_block *nb,
				      unsigned long event, void *ptr)
{
	struct airoha_ppe *ppe = container_of(nb, struct airoha_ppe,
					     v1.netdev_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	struct airoha_flow_table_entry *flow;
	bool changed = false;

	if (event != NETDEV_CHANGE && event != NETDEV_DOWN &&
	    event != NETDEV_UNREGISTER)
		return NOTIFY_DONE;

	spin_lock_bh(&ppe->v1.lock);
	list_for_each_entry(flow, &ppe->v1.flows, v1_list) {
		bool ingress = airoha_ppe_v1_ingress_dev_event(ppe, flow, dev);
		bool egress = flow->v1_xpon_dev == dev;

		if (flow->v1_dead || (!ingress && !egress))
			continue;
		if (event == NETDEV_CHANGE &&
		    (!egress || airoha_ppe_v1_endpoint_valid(flow))) {
			if (ingress) {
				airoha_ppe_v1_release_flow_slot(ppe, flow, true);
				changed = true;
			}
			continue;
		}
		airoha_ppe_v1_release_flow_slot(ppe, flow, true);
		flow->v1_dead = true;
		dev_put(flow->v1_xpon_dev);
		flow->v1_xpon_dev = NULL;
		changed = true;
	}
	list_for_each_entry(flow, &ppe->v1.l2_flows, v1_list) {
		bool ingress = airoha_ppe_v1_ingress_dev_event(ppe, flow, dev);
		bool egress = flow->v1_xpon_dev == dev;

		if (flow->v1_dead || (!ingress && !egress))
			continue;
		if (event == NETDEV_CHANGE &&
		    (!egress || airoha_ppe_v1_endpoint_valid(flow))) {
			if (ingress) {
				airoha_ppe_v1_l2_reap(ppe, flow, true);
				changed = true;
			}
			continue;
		}
		airoha_ppe_v1_l2_kill(ppe, flow);
		changed = true;
	}
	if (changed && READ_ONCE(ppe->v1.armed))
		airoha_ppe_v1_cache_clean(ppe);
	spin_unlock_bh(&ppe->v1.lock);

	return NOTIFY_DONE;
}

/*
 * A WiFi vif went away: stop its bound flows and keep them from being bound
 * again. They stay listed, so that the flow table's DESTROY, the flush of
 * their flow block or a full flush still frees them.
 */
static void airoha_whnat_invalidate_vif(struct airoha_ppe *ppe, int idx)
{
	struct airoha_flow_table_entry *flow, *tmp;

	if (ppe->eth->soc->foe_format != AIROHA_FOE_FORMAT_V1) {
		u32 i;

		spin_lock_bh(&ppe_lock);
		for (i = 0; i < airoha_ppe_get_total_num_entries(ppe); i++) {
			struct hlist_node *n;

			hlist_for_each_entry_safe(flow, n, &ppe->foe_flow[i], list) {
				struct airoha_foe_mac_info_common *l2;

				if (flow->type != FLOW_TYPE_L4 ||
				    FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE,
					      flow->data.ib1) != PPE_PKT_TYPE_IPV4_HNAPT)
					continue;
				l2 = &flow->data.ipv4.l2.common;
				if (l2->etype == AIROHA_WHNAT_ETYPE && l2->vlan1 == idx)
					airoha_ppe_foe_remove_flow(ppe, flow);
			}
		}
		spin_unlock_bh(&ppe_lock);
		return;
	}

	spin_lock_bh(&ppe->v1.lock);
	list_for_each_entry_safe(flow, tmp, &ppe->v1.flows, v1_list) {
		u32 l2 = airoha_foe_v1_l2(&flow->data)[0];

		if (FIELD_GET(AIROHA_FOE_L2_ETYPE, l2) != AIROHA_WHNAT_ETYPE ||
		    FIELD_GET(AIROHA_FOE_L2_VLAN1, l2) != idx)
			continue;

		airoha_ppe_v1_release_flow_slot(ppe, flow, true);
		flow->v1_dead = true;
	}
	airoha_ppe_v1_cache_clean(ppe);
	spin_unlock_bh(&ppe->v1.lock);
}

bool airoha_whnat_active(void)
{
	struct airoha_ppe *ppe;
	bool active;

	rcu_read_lock();
	ppe = rcu_dereference(whnat_ppe);
	active = ppe && !atomic_read(&ppe->whnat.wed_users);
	rcu_read_unlock();

	return active;
}

void airoha_whnat_wed_attach(struct airoha_eth *eth)
{
	if (eth && eth->ppe)
		atomic_inc(&eth->ppe->whnat.wed_users);
}

void airoha_whnat_wed_detach(struct airoha_eth *eth)
{
	if (eth && eth->ppe)
		atomic_dec_if_positive(&eth->ppe->whnat.wed_users);
}

void airoha_whnat_complete(void)
{
	struct airoha_ppe *ppe;

	rcu_read_lock_bh();
	ppe = rcu_dereference_bh(whnat_ppe);
	if (ppe)
		atomic_inc(&ppe->whnat.completed);
	rcu_read_unlock_bh();
}

void airoha_whnat_set_qdma(struct airoha_qdma *qdma)
{
	struct airoha_ppe *ppe;

	if (!qdma || !qdma->eth)
		return;

	ppe = qdma->eth->ppe;
	if (!ppe)
		return;

	rcu_assign_pointer(ppe->whnat.qdma, qdma);
}

void airoha_whnat_clear_qdma(struct airoha_qdma *qdma)
{
	struct airoha_ppe *ppe;

	if (!qdma || !qdma->eth)
		return;

	ppe = qdma->eth->ppe;
	if (!ppe || rcu_access_pointer(ppe->whnat.qdma) != qdma)
		return;

	RCU_INIT_POINTER(ppe->whnat.qdma, NULL);
	synchronize_net();
}

/* Free a slot. The caller holds ppe->whnat.vif_lock. */
static void airoha_whnat_release_slot(struct airoha_ppe *ppe, int idx,
				      bool invalidate)
{
	struct net_device *dev;

	dev = rcu_dereference_protected(ppe->whnat.vifs[idx],
					lockdep_is_held(&ppe->whnat.vif_lock));
	if (!dev)
		return;

	RCU_INIT_POINTER(ppe->whnat.tx_fn[idx], NULL);
	RCU_INIT_POINTER(ppe->whnat.vifs[idx], NULL);
	synchronize_net();
	ppe->whnat.tx_priv[idx] = NULL;

	if (invalidate)
		airoha_whnat_invalidate_vif(ppe, idx);

	dev_put(dev);
}

static int airoha_whnat_register_vif_locked(struct airoha_ppe *ppe,
					    struct net_device *dev)
{
	int i, idx = -ENOSPC;

	for (i = 0; i < AIROHA_WHNAT_VIFS; i++) {
		struct net_device *cur;

		cur = rcu_dereference_protected(ppe->whnat.vifs[i],
						lockdep_is_held(&ppe->whnat.vif_lock));
		if (cur == dev)
			return i;
		if (!cur && idx < 0)
			idx = i;
	}

	if (idx >= 0) {
		dev_hold(dev);
		rcu_assign_pointer(ppe->whnat.vifs[idx], dev);
	}

	return idx;
}

/* Give a WiFi netdev a slot; the slot index tags its frames in the PPE. */
static int airoha_whnat_register_vif(struct airoha_ppe *ppe,
				     struct net_device *dev)
{
	int idx;

	if (!dev || !ppe)
		return -ENODEV;

	mutex_lock(&ppe->whnat.vif_lock);
	idx = airoha_whnat_register_vif_locked(ppe, dev);
	mutex_unlock(&ppe->whnat.vif_lock);

	return idx;
}

int airoha_whnat_register_tx(struct net_device *dev,
			     airoha_whnat_tx_fn tx_fn, void *priv)
{
	struct airoha_ppe *ppe;
	int idx;

	if (!dev || !tx_fn)
		return -EINVAL;

	ppe = rcu_access_pointer(whnat_ppe);
	if (!ppe)
		return -ENODEV;

	mutex_lock(&ppe->whnat.vif_lock);
	idx = airoha_whnat_register_vif_locked(ppe, dev);
	if (idx >= 0) {
		ppe->whnat.tx_priv[idx] = priv;
		rcu_assign_pointer(ppe->whnat.tx_fn[idx], tx_fn);
	}
	mutex_unlock(&ppe->whnat.vif_lock);

	return idx < 0 ? idx : 0;
}
EXPORT_SYMBOL_GPL(airoha_whnat_register_tx);

void airoha_whnat_unregister_tx(struct net_device *dev)
{
	struct airoha_ppe *ppe;
	bool cleared = false;
	int i;

	if (!dev)
		return;

	ppe = rcu_access_pointer(whnat_ppe);
	if (!ppe)
		return;

	mutex_lock(&ppe->whnat.vif_lock);
	for (i = 0; i < AIROHA_WHNAT_VIFS; i++) {
		if (rcu_access_pointer(ppe->whnat.vifs[i]) != dev)
			continue;
		if (rcu_access_pointer(ppe->whnat.tx_fn[i])) {
			RCU_INIT_POINTER(ppe->whnat.tx_fn[i], NULL);
			cleared = true;
		}
	}
	if (cleared) {
		synchronize_net();
		for (i = 0; i < AIROHA_WHNAT_VIFS; i++) {
			if (rcu_access_pointer(ppe->whnat.vifs[i]) == dev)
				ppe->whnat.tx_priv[i] = NULL;
		}
	}
	mutex_unlock(&ppe->whnat.vif_lock);
}
EXPORT_SYMBOL_GPL(airoha_whnat_unregister_tx);

static void airoha_whnat_unregister_vif(struct airoha_ppe *ppe,
					struct net_device *dev)
{
	int i;

	if (!dev || !ppe)
		return;

	mutex_lock(&ppe->whnat.vif_lock);
	for (i = 0; i < AIROHA_WHNAT_VIFS; i++) {
		if (rcu_access_pointer(ppe->whnat.vifs[i]) == dev)
			airoha_whnat_release_slot(ppe, i, true);
	}
	mutex_unlock(&ppe->whnat.vif_lock);
}

static bool airoha_whnat_eligible(struct net_device *dev)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;

	/* Native airoha netdevs have no wireless_dev. */
	if (!wdev || dev->type != ARPHRD_ETHER ||
	    netdev_uses_dsa(dev) || dsa_user_dev_check(dev))
		return false;

	return wdev->iftype == NL80211_IFTYPE_AP ||
	       wdev->iftype == NL80211_IFTYPE_AP_VLAN ||
	       wdev->iftype == NL80211_IFTYPE_STATION;
}

static int airoha_whnat_netdev_event(struct notifier_block *nb,
				     unsigned long event, void *ptr)
{
	struct airoha_ppe *ppe = container_of(nb, struct airoha_ppe,
					      whnat.netdev_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	int idx;

	switch (event) {
	case NETDEV_UP:
		if (!airoha_whnat_eligible(dev))
			break;
		idx = airoha_whnat_register_vif(ppe, dev);
		if (idx < 0)
			netdev_warn(dev, "WHNAT slot unavailable: %d\n", idx);
		break;
	case NETDEV_GOING_DOWN:
	case NETDEV_UNREGISTER:
		airoha_whnat_unregister_vif(ppe, dev);
		break;
	default:
		break;
	}

	return NOTIFY_DONE;
}

static void airoha_whnat_set_ppe(struct airoha_ppe *ppe)
{
	int err;

	if (!airoha_whnat_supported(ppe->eth))
		return;

	mutex_init(&ppe->whnat.vif_lock);
	ppe->whnat.netdev_nb.notifier_call = airoha_whnat_netdev_event;
	rcu_assign_pointer(whnat_ppe, ppe);

	err = register_netdevice_notifier(&ppe->whnat.netdev_nb);
	if (err)
		pr_warn("airoha: WHNAT netdevice notifier failed: %d\n", err);
	else
		ppe->whnat.notifier_registered = true;
}

static void airoha_whnat_clear_ppe(struct airoha_ppe *ppe)
{
	int i;

	if (rcu_access_pointer(whnat_ppe) != ppe)
		return;

	RCU_INIT_POINTER(whnat_ppe, NULL);
	RCU_INIT_POINTER(ppe->whnat.qdma, NULL);
	synchronize_net();
	if (ppe->whnat.notifier_registered) {
		unregister_netdevice_notifier(&ppe->whnat.netdev_nb);
		ppe->whnat.notifier_registered = false;
	}

	/* The PPE flushes its flows itself; only drop the netdev references. */
	mutex_lock(&ppe->whnat.vif_lock);
	for (i = 0; i < AIROHA_WHNAT_VIFS; i++)
		airoha_whnat_release_slot(ppe, i, false);
	mutex_unlock(&ppe->whnat.vif_lock);
}

static int airoha_whnat_vif_index(struct airoha_ppe *ppe,
				  struct net_device *dev)
{
	int i, idx = -1;

	if (!ppe || !dev)
		return -1;

	rcu_read_lock();
	for (i = 0; i < AIROHA_WHNAT_VIFS; i++) {
		if (rcu_dereference(ppe->whnat.vifs[i]) == dev) {
			idx = i;
			break;
		}
	}
	rcu_read_unlock();

	return idx;
}

bool airoha_whnat_upstream_early(struct sk_buff *skb)
{
	struct net_device *vif_dev;
	struct airoha_qdma *qdma;
	struct airoha_ppe *ppe;
	bool taken = false;
	int idx;

	if (!skb || !skb->dev ||
	    skb->protocol != htons(ETH_P_IP) || skb_is_gso(skb) ||
	    skb_vlan_tag_present(skb))
		return false;

	if (!skb_mac_header_was_set(skb) ||
	    skb->data - skb_mac_header(skb) != ETH_HLEN)
		return false;

	/* Broadcast and multicast control traffic stays on the host. */
	if (is_multicast_ether_addr(eth_hdr(skb)->h_dest))
		return false;

	rcu_read_lock_bh();
	ppe = rcu_dereference_bh(whnat_ppe);
	if (!ppe || atomic_read(&ppe->whnat.wed_users)) {
		rcu_read_unlock_bh();
		return false;
	}
	qdma = rcu_dereference_bh(ppe->whnat.qdma);
	if (!qdma) {
		rcu_read_unlock_bh();
		return false;
	}

	idx = airoha_whnat_vif_index(ppe, skb->dev);
	if (idx < 0) {
		rcu_read_unlock_bh();
		return false;
	}

	if (ppe->eth->soc->foe_format == AIROHA_FOE_FORMAT_V1 ?
	    !READ_ONCE(ppe->v1.armed) : !READ_ONCE(ppe->offload_setup_done))
		goto out;

	if ((skb_is_nonlinear(skb) && skb_linearize(skb)) ||
	    skb_cow_head(skb, ETH_HLEN + VLAN_HLEN))
		goto out;

	/* Put the Ethernet header back and tag the frame with its vif. */
	vif_dev = skb->dev;
	skb_push(skb, ETH_HLEN + VLAN_HLEN);
	memmove(skb->data, skb->data + VLAN_HLEN, 2 * ETH_ALEN);
	put_unaligned_be16(ETH_P_8021Q, skb->data + 12);
	put_unaligned_be16(idx, skb->data + 14);

	/* The frame no longer belongs to a netdev queue (no BQL accounting). */
	skb->dev = NULL;
	if (airoha_whnat_qdma_xmit(qdma, skb) >= 0) {
		atomic_inc(&ppe->whnat.handed);
		taken = true;
	} else {
		memmove(skb->data + VLAN_HLEN, skb->data, 2 * ETH_ALEN);
		skb_pull(skb, VLAN_HLEN + ETH_HLEN);
		skb->dev = vif_dev;
	}
out:
	if (!taken)
		atomic_inc(&ppe->whnat.fallback);
	rcu_read_unlock_bh();

	return taken;
}
EXPORT_SYMBOL_GPL(airoha_whnat_upstream_early);

void airoha_npu_rx_skb(struct sk_buff *skb, struct napi_struct *napi,
		       u8 vif, u8 reason, u16 hash)
{
	struct airoha_ppe *ppe;
	struct net_device *dev;

	if (vif >= AIROHA_WHNAT_VIFS || skb_headlen(skb) < ETH_HLEN)
		goto drop;
	rcu_read_lock_bh();
	ppe = rcu_dereference_bh(whnat_ppe);
	if (!ppe || !airoha_is(ppe->eth, 7523)) {
		rcu_read_unlock_bh();
		goto drop;
	}
	dev = rcu_dereference_bh(ppe->whnat.vifs[vif]);
	if (!dev || !netif_running(dev)) {
		rcu_read_unlock_bh();
		goto drop;
	}
	skb->dev = dev;
	skb->ip_summed = CHECKSUM_NONE;
	skb->protocol = eth_type_trans(skb, dev);
	if (hash != EN7523_AIROHA_RXD4_FOE_ENTRY_INVALID &&
	    (reason == AIROHA_PPE_CPU_REASON_FOE_UNHIT ||
	     reason == AIROHA_PPE_CPU_REASON_HIT_UNBIND ||
	     reason == AIROHA_PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED))
		airoha_ppe_check_skb(&ppe->dev, skb, hash, true);
	/* This packet has already visited the PPE; bypass the mt76 ingress hook. */
	napi_gro_receive(napi, skb);
	rcu_read_unlock_bh();
	return;
drop:
	dev_kfree_skb_any(skb);
}
EXPORT_SYMBOL_GPL(airoha_npu_rx_skb);

void airoha_whnat_batch_init(struct airoha_whnat_batch *batch)
{
	int i;

	for (i = 0; i < AIROHA_WHNAT_VIFS; i++) {
		__skb_queue_head_init(&batch->queue[i]);
		batch->dev[i] = NULL;
	}
}

/*
 * dev_queue_xmit() hands a list of frames to the driver as is only when the
 * TX queue has no qdisc that queues; a qdisc enqueues the first frame alone
 * and the rest of the list is lost. IFF_NO_QUEUE only selects the default
 * qdisc: a vif keeps it when one is attached (SQM, fq_codel), so look at the
 * qdiscs themselves.
 */
static bool airoha_whnat_dev_queueless(struct net_device *dev)
{
	unsigned int i;

	for (i = 0; i < dev->real_num_tx_queues; i++) {
		struct netdev_queue *txq = netdev_get_tx_queue(dev, i);

		if (rcu_dereference_bh(txq->qdisc)->enqueue)
			return false;
	}

	return true;
}

void airoha_whnat_batch_flush(struct airoha_whnat_batch *batch)
{
	struct airoha_ppe *ppe;
	int i;

	rcu_read_lock_bh();
	ppe = rcu_dereference_bh(whnat_ppe);

	for (i = 0; i < AIROHA_WHNAT_VIFS; i++) {
		struct sk_buff *skb, *head = NULL, *tail = NULL;
		struct net_device *dev = batch->dev[i];
		struct sk_buff_head *q = &batch->queue[i];
		airoha_whnat_tx_fn tx_fn = NULL;
		void *tx_priv = NULL;

		if (!dev)
			continue;

		if (ppe && !dev_nit_active(dev) &&
		    airoha_whnat_dev_queueless(dev)) {
			tx_fn = rcu_dereference_bh(ppe->whnat.tx_fn[i]);
			tx_priv = ppe->whnat.tx_priv[i];
		}

		if (tx_fn) {
			unsigned int sent = tx_fn(dev, q, tx_priv);

			if (sent)
				atomic_add(sent, &ppe->whnat.tx_direct);
		}

		if (!skb_queue_empty(q)) {
			/* A queueless vif with no taps takes the whole batch as one
			 * list; anything else goes through the qdisc frame by frame.
			 */
			if (q->qlen > 1 && airoha_whnat_dev_queueless(dev) &&
			    !dev_nit_active(dev)) {
				while ((skb = __skb_dequeue(q))) {
					if (!head)
						head = skb;
					else
						tail->next = skb;
					tail = skb;
				}
				tail->next = NULL;
				dev_queue_xmit(head);
			} else {
				while ((skb = __skb_dequeue(q)))
					dev_queue_xmit(skb);
			}
		}

		dev_put(dev);
		batch->dev[i] = NULL;
	}

	rcu_read_unlock_bh();
}

bool airoha_whnat_rx(struct sk_buff *skb, struct napi_struct *napi,
		     u8 qdma_id, u8 sport, u8 reason, u16 hash,
		     struct airoha_whnat_batch *batch)
{
	bool bound = reason == CRSN_22;
	struct airoha_ppe *ppe;
	struct net_device *dev;
	u16 proto, idx;

	if (!rcu_access_pointer(whnat_ppe) ||
	    skb_headlen(skb) < ETH_HLEN + VLAN_HLEN)
		return false;

	proto = get_unaligned_be16(skb->data + 12);
	if (bound) {
		if (proto != ETH_P_8021Q && proto != AIROHA_WHNAT_ETYPE)
			return false;
	} else if (qdma_id != 0 || sport != 0 || proto != ETH_P_8021Q) {
		return false;
	}

	idx = get_unaligned_be16(skb->data + 14) & VLAN_VID_MASK;
	if (idx >= AIROHA_WHNAT_VIFS)
		return false;

	rcu_read_lock_bh();
	ppe = rcu_dereference_bh(whnat_ppe);
	if (!ppe || (airoha_is(ppe->eth, 7523) && qdma_id)) {
		rcu_read_unlock_bh();
		return false;
	}
	dev = batch && batch->dev[idx] ? batch->dev[idx] :
					 rcu_dereference_bh(ppe->whnat.vifs[idx]);
	if (!dev || !netif_running(dev)) {
		rcu_read_unlock_bh();
		return false;
	}
	if (bound && !rcu_access_pointer(ppe->whnat.tx_fn[idx]) &&
	    skb_cow_head(skb, AIROHA_WHNAT_RX_HEADROOM)) {
		rcu_read_unlock_bh();
		dev_kfree_skb_any(skb);
		return true;
	}

	/* Drop the tag. */
	memmove(skb->data + VLAN_HLEN, skb->data, 2 * ETH_ALEN);
	skb_pull(skb, VLAN_HLEN);
	skb->dev = dev;
	skb_dst_drop(skb);

	if (bound) {
		skb_reset_mac_header(skb);
		skb_set_network_header(skb, ETH_HLEN);
		skb->protocol = eth_hdr(skb)->h_proto;
		atomic_inc(&ppe->whnat.downstream);
		if (batch) {
			if (!batch->dev[idx]) {
				dev_hold(dev);
				batch->dev[idx] = dev;
			}
			__skb_queue_tail(&batch->queue[idx], skb);
		} else {
			dev_queue_xmit(skb);
		}
	} else {
		/* Learn against the original vif, after removing its private tag. */
		if (ppe->eth->soc->foe_format == AIROHA_FOE_FORMAT_V1) {
			airoha_ppe_dev_check_skb_reason(ppe->eth->ppe_dev,
							skb, hash, reason,
							AIROHA_PPE_RX_GEM_NONE);
			skb->protocol = eth_type_trans(skb, dev);
		} else {
			skb->protocol = eth_type_trans(skb, dev);
			if (airoha_is(ppe->eth, 7523) &&
			    hash != EN7523_AIROHA_RXD4_FOE_ENTRY_INVALID &&
			    (reason == AIROHA_PPE_CPU_REASON_FOE_UNHIT ||
			     reason == AIROHA_PPE_CPU_REASON_HIT_UNBIND ||
			     reason == AIROHA_PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED))
				airoha_ppe_check_skb(&ppe->dev, skb, hash, true);
		}
		atomic_inc(&ppe->whnat.returned);
		/* Below the mt76 hook: this frame is never offered again. */
		napi_gro_receive(napi, skb);
	}
	rcu_read_unlock_bh();

	return true;
}

static u16 airoha_ppe_v1_find_bind_way(struct airoha_ppe *ppe,
				    struct airoha_flow_table_entry *flow, u16 hash,
				    struct airoha_foe_entry *lookup_raw,
				    bool *lookup_valid)
{
	struct airoha_foe_entry raw[2];
	u16 way[2] = { hash, hash ^ 1 };
	u32 state[2];
	int i;

	*lookup_valid = false;

	/*
	 * FoeHashFun() in the EN7512 SDK returns an even bucket base and then
	 * checks base/base + 1.  RX metadata may contain either way, so retain
	 * the reported way as the first preference and inspect its sibling too.
	 */
	for (i = 0; i < ARRAY_SIZE(way); i++) {
		struct airoha_flow_table_entry *owner;

		if (way[i] >= ppe->eth->soc->ppe_dram_entries)
			continue;
		airoha_ppe_v1_read_entry(ppe, way[i], &raw[i]);
		state[i] = airoha_ppe_v1_raw_state(&raw[i]);

		owner = ppe->v1.foe_owner[way[i]];
		if (owner && state[i] != AIROHA_FOE_STATE_BIND) {
			/* Hardware aging/replacement ended the previous ownership. */
			airoha_ppe_v1_clear_owner(ppe, way[i]);
			owner = NULL;
		}
		if (owner == flow && state[i] == AIROHA_FOE_STATE_BIND)
			return way[i];
	}

	/*
	 * Match the EN7512 FoeHashFun() allocation policy: INVALID and UNBIND
	 * ways are reusable, while BIND and FIN are occupied.  An UNBIND way
	 * contains the lookup key generated by the PPE and must be preserved;
	 * an INVALID way has no key, so airoha_ppe_v1_commit_entry() encodes the
	 * logical tuple from flow->data instead.
	 */
	for (i = 0; i < ARRAY_SIZE(way); i++) {
		if (way[i] >= ppe->eth->soc->ppe_dram_entries ||
		    ppe->v1.foe_owner[way[i]])
			continue;

		switch (state[i]) {
		case AIROHA_FOE_STATE_UNBIND:
			*lookup_raw = raw[i];
			*lookup_valid = true;
			return way[i];
		case AIROHA_FOE_STATE_INVALID:
			return way[i];
		default:
			break;
		}
	}

	return AIROHA_FOE_V1_INVALID_HASH;
}

struct airoha_foe_v1_tuple {
	u16 addr_type;
	u8 l4proto;
	union {
		struct {
			u32 src;
			u32 dest;
		} v4;
		struct {
			struct in6_addr src;
			struct in6_addr dest;
		} v6;
	};
	u16 src_port;
	u16 dest_port;
	/* L2 header, matched against the L2 bridge flows. */
	u8 smac[ETH_ALEN];
	u8 dmac[ETH_ALEN];
	u16 vlan;
	u16 pppoe_sid;
	bool pppoe;
};

static bool airoha_foe_v1_parse_tuple(struct sk_buff *skb,
				   struct airoha_foe_v1_tuple *tuple)
{
	const u8 *data = skb->data;
	unsigned int len = skb->len;
	unsigned int proto_off = 12, off;
	u16 proto;

	if (len < ETH_HLEN)
		return false;

	memset(tuple, 0, sizeof(*tuple));
	ether_addr_copy(tuple->dmac, data);
	ether_addr_copy(tuple->smac, data + ETH_ALEN);
	if (skb_vlan_tag_present(skb))
		tuple->vlan = skb_vlan_tag_get_id(skb);

	proto = get_unaligned_be16(data + proto_off);
	if (proto == ETH_P_8021Q || proto == ETH_P_8021AD) {
		if (len < ETH_HLEN + VLAN_HLEN)
			return false;
		tuple->vlan = get_unaligned_be16(data + proto_off + 2) &
			      VLAN_VID_MASK;
		proto_off += VLAN_HLEN;
		proto = get_unaligned_be16(data + proto_off);
	} else if (proto != ETH_P_IP && proto != ETH_P_IPV6 &&
		   proto != ETH_P_PPP_SES) {
		/* MTK special tag occupies the ethertype/TCI position. */
		if (len < ETH_HLEN + 4)
			return false;
		proto_off += 4;
		proto = get_unaligned_be16(data + proto_off);
	}
	off = proto_off + sizeof(__be16);

	if (proto == ETH_P_PPP_SES) {
		u16 ppp_proto;

		if (len < proto_off + 10)
			return false;
		ppp_proto = get_unaligned_be16(data + proto_off + 8);
		tuple->pppoe = true;
		tuple->pppoe_sid = get_unaligned_be16(data + proto_off + 4);
		if (ppp_proto == PPP_IP)
			proto = ETH_P_IP;
		else if (ppp_proto == PPP_IPV6)
			proto = ETH_P_IPV6;
		else
			return false;
		off = proto_off + 10;
	}

	if (proto == ETH_P_IP) {
		const u8 *iph, *l4;
		u8 ihl;

		if (len < off + sizeof(struct iphdr))
			return false;
		iph = data + off;
		if ((iph[0] >> 4) != 4 ||
		    (iph[9] != IPPROTO_TCP && iph[9] != IPPROTO_UDP))
			return false;
		ihl = (iph[0] & 0x0f) * 4;
		if (ihl < sizeof(struct iphdr) || len < off + ihl + 4)
			return false;

		l4 = iph + ihl;
		tuple->addr_type = FLOW_DISSECTOR_KEY_IPV4_ADDRS;
		tuple->l4proto = iph[9];
		tuple->v4.src = get_unaligned_be32(iph + offsetof(struct iphdr, saddr));
		tuple->v4.dest = get_unaligned_be32(iph + offsetof(struct iphdr, daddr));
		tuple->src_port = get_unaligned_be16(l4);
		tuple->dest_port = get_unaligned_be16(l4 + 2);
		return true;
	}

	if (proto == ETH_P_IPV6) {
		unsigned short fragoff = 0;
		unsigned int l4off = off;
		int flags = 0, nexthdr;

		if (len < off + sizeof(struct ipv6hdr) ||
		    (data[off] >> 4) != 6)
			return false;

		nexthdr = ipv6_find_hdr(skb, &l4off, -1, &fragoff, &flags);
		if ((nexthdr != IPPROTO_TCP && nexthdr != IPPROTO_UDP) ||
		    (flags & IP6_FH_F_FRAG) || len < l4off + 4)
			return false;

		tuple->addr_type = FLOW_DISSECTOR_KEY_IPV6_ADDRS;
		tuple->l4proto = nexthdr;
		memcpy(&tuple->v6.src,
		       data + off + offsetof(struct ipv6hdr, saddr),
		       sizeof(tuple->v6.src));
		memcpy(&tuple->v6.dest,
		       data + off + offsetof(struct ipv6hdr, daddr),
		       sizeof(tuple->v6.dest));
		tuple->src_port = get_unaligned_be16(data + l4off);
		tuple->dest_port = get_unaligned_be16(data + l4off + 2);
		return true;
	}

	return false;
}

static bool
airoha_foe_v1_flow_matches_tuple(const struct airoha_flow_table_entry *flow,
			      const struct airoha_foe_v1_tuple *tuple)
{
	if (flow->addr_type != tuple->addr_type ||
	    !!(flow->data.ib1 & AIROHA_FOE_IB1_BIND_UDP) !=
	    (tuple->l4proto == IPPROTO_UDP) ||
	    flow->src_port != tuple->src_port ||
	    flow->dest_port != tuple->dest_port)
		return false;

	if (tuple->addr_type == FLOW_DISSECTOR_KEY_IPV4_ADDRS)
		return flow->src_ip == tuple->v4.src &&
		       flow->dest_ip == tuple->v4.dest;

	if (tuple->addr_type == FLOW_DISSECTOR_KEY_IPV6_ADDRS)
		return ipv6_addr_equal(&flow->src_ip6, &tuple->v6.src) &&
		       ipv6_addr_equal(&flow->dest_ip6, &tuple->v6.dest);

	return false;
}

static void
airoha_ppe_v1_rx_keepalive(struct airoha_ppe *ppe, struct sk_buff *skb,
			   u16 hash, u16 ingress_gem)
{
	struct airoha_flow_table_entry *flow;
	struct airoha_foe_v1_tuple tuple;
	struct airoha_foe_entry raw;

	if (!airoha_foe_v1_parse_tuple(skb, &tuple))
		return;

	spin_lock_bh(&ppe->v1.lock);
	ppe->v1.rx_keepalive++;
	flow = ppe->v1.foe_owner[hash];
	if (!flow || flow->hash != hash || flow->v1_dead ||
	    !airoha_foe_v1_flow_matches_tuple(flow, &tuple))
		goto out;
	airoha_ppe_v1_read_entry(ppe, hash, &raw);
	if (airoha_ppe_v1_raw_state(&raw) != AIROHA_FOE_STATE_BIND)
		goto out;

	/* PpeGemportCheck() invalidates a bound downstream flow when its
	 * ingress GEM changes. The slot may already have been reused, so
	 * check its software owner and the original-header tuple first.
	 */
	if (ingress_gem != AIROHA_PPE_RX_GEM_NONE &&
	    flow->v1_ingress_gem != AIROHA_PPE_RX_GEM_NONE &&
	    flow->v1_ingress_gem != ingress_gem) {
		airoha_ppe_v1_release_flow_slot(ppe, flow, true);
		airoha_ppe_v1_cache_clean(ppe);
		ppe->v1.rx_gem_changed++;
	}
out:
	spin_unlock_bh(&ppe->v1.lock);
}

/* Bind @flow into the bucket the hardware reported for this packet. */
static void airoha_ppe_v1_bind_flow(struct airoha_ppe *ppe,
				    struct airoha_flow_table_entry *flow,
				    u16 hash, u16 ingress_gem,
				    struct sk_buff *skb)
{
	struct airoha_foe_entry entry, lookup_raw = {};
	bool diag = READ_ONCE(ppe->v1.diag_enabled);
	bool lookup_valid;
	u16 bind_hash;

	flow->v1_lastused = jiffies;
	bind_hash = airoha_ppe_v1_find_bind_way(ppe, flow, hash, &lookup_raw,
						&lookup_valid);
	if (bind_hash == AIROHA_FOE_V1_INVALID_HASH) {
		if (diag)
			flow->v1_diag.slot_busy++;
		return;
	}
	if (ppe->v1.foe_owner[bind_hash] == flow && flow->hash == bind_hash)
		return;

	entry = flow->data;
	if (airoha_ppe_vlan_prepare(ppe, flow, skb, ingress_gem, &entry)) {
		if (diag)
			flow->v1_diag.prepare_failed++;
		return;
	}
	if (flow->hash != bind_hash)
		airoha_ppe_v1_release_flow_slot(ppe, flow, true);

	airoha_ppe_v1_commit_entry(ppe, &entry, bind_hash,
				   lookup_valid ? &lookup_raw : NULL);
	ppe->v1.foe_owner[bind_hash] = flow;
	flow->hash = bind_hash;
	flow->v1_ingress_gem = ingress_gem;
	if (diag)
		flow->v1_diag.binds++;
}

/*
 * The PPE hashes bridged IP traffic by its L3/L4 tuple like routed traffic,
 * so an L2 bridge flow is bound as one L3 subflow per tuple: the original
 * tuple and MAC addresses unchanged, the output of the L2 flow.
 */
static unsigned long airoha_ppe_v1_flow_lastused(struct airoha_ppe *ppe,
						 struct airoha_flow_table_entry *flow);

#define AIROHA_PPE_V1_L2_MAX_SUBFLOWS	256
#define AIROHA_PPE_V1_L2_SUBFLOW_IDLE	(30 * HZ)

static struct airoha_flow_table_entry *
airoha_ppe_v1_l2_lookup(struct airoha_ppe *ppe,
			const struct airoha_foe_v1_tuple *tuple,
			struct sk_buff *skb, u16 gem)
{
	struct airoha_flow_table_entry *flow;

	list_for_each_entry(flow, &ppe->v1.l2_flows, v1_list) {
		u16 tci;
		bool keep;
		bool vlan_match = airoha_ppe_vlan_affected(&flow->vlan_path) ?
			airoha_ppe_vlan_match(ppe, &flow->vlan_path, skb, gem, &tci, &keep) :
			flow->v1_l2_vlan == tuple->vlan;

		if (!flow->v1_dead && vlan_match &&
		    ether_addr_equal(flow->v1_l2_smac, tuple->smac) &&
		    ether_addr_equal(flow->v1_l2_dmac, tuple->dmac))
			return flow;
	}

	return NULL;
}

/* Copy the output (port, queue, GEM/DSA tag, VLAN) of an L2 flow template. */
static void airoha_foe_v1_entry_apply_output(struct airoha_foe_entry *entry,
					     struct airoha_foe_entry *tmpl)
{
	const u32 ib1_mask = AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER |
			     AIROHA_FOE_V1_IB1_BIND_VLAN_TAG |
			     AIROHA_FOE_IB1_BIND_VPM;
	const u32 ib2_mask = AIROHA_FOE_V1_IB2_PSE_PORT |
			     AIROHA_FOE_V1_IB2_PSE_QOS | AIROHA_FOE_V1_IB2_QID;
	const u32 data_mask = AIROHA_FOE_V1_SHAPER_ID | AIROHA_FOE_V1_CHANNEL;
	u32 *ib2 = airoha_foe_v1_ib2(entry), *data = airoha_foe_v1_data(entry);

	entry->ib1 = (entry->ib1 & ~ib1_mask) | (tmpl->ib1 & ib1_mask);
	*ib2 = (*ib2 & ~ib2_mask) | (*airoha_foe_v1_ib2(tmpl) & ib2_mask);
	*data = (*data & ~data_mask) | (*airoha_foe_v1_data(tmpl) & data_mask);
	airoha_foe_v1_l2(entry)[0] = airoha_foe_v1_l2(tmpl)[0];
}

/* Free the subflows of @parent that have been idle, or all of them. */
static void airoha_ppe_v1_l2_reap(struct airoha_ppe *ppe,
				  struct airoha_flow_table_entry *parent,
				  bool all)
{
	struct airoha_flow_table_entry *flow, *tmp;

	lockdep_assert_held(&ppe->v1.lock);
	list_for_each_entry_safe(flow, tmp, &ppe->v1.flows, v1_list) {
		if (flow->v1_parent != parent)
			continue;
		if (!all &&
		    time_before(jiffies, airoha_ppe_v1_flow_lastused(ppe, flow) +
					 AIROHA_PPE_V1_L2_SUBFLOW_IDLE))
			continue;

		airoha_ppe_v1_release_flow_slot(ppe, flow, true);
		list_del(&flow->v1_list);
		parent->v1_children--;
		airoha_ppe_v1_free_flow(flow);
	}
}

/*
 * The xPON endpoint of @parent went away: free its subflows, which carry its
 * output, and bind no new ones. The flow table's DESTROY still frees it.
 */
static void airoha_ppe_v1_l2_kill(struct airoha_ppe *ppe,
				  struct airoha_flow_table_entry *parent)
{
	airoha_ppe_v1_l2_reap(ppe, parent, true);
	parent->v1_dead = true;
	dev_put(parent->v1_xpon_dev);
	parent->v1_xpon_dev = NULL;
}

static struct airoha_flow_table_entry *
airoha_ppe_v1_l2_subflow(struct airoha_ppe *ppe,
			 struct airoha_flow_table_entry *parent,
			 const struct airoha_foe_v1_tuple *tuple)
{
	struct airoha_flow_table_entry *flow;
	struct airoha_foe_entry *entry;
	__be16 sport = cpu_to_be16(tuple->src_port);
	__be16 dport = cpu_to_be16(tuple->dest_port);

	if (parent->v1_children >= AIROHA_PPE_V1_L2_MAX_SUBFLOWS) {
		airoha_ppe_v1_l2_reap(ppe, parent, false);
		airoha_ppe_v1_cache_clean(ppe);
		if (parent->v1_children >= AIROHA_PPE_V1_L2_MAX_SUBFLOWS) {
			ppe->v1.l2_subflow_full++;
			return NULL;
		}
	}

	flow = kzalloc(sizeof(*flow), GFP_ATOMIC);
	if (!flow)
		return NULL;

	entry = &flow->data;
	if (tuple->addr_type == FLOW_DISSECTOR_KEY_IPV4_ADDRS) {
		__be32 src = cpu_to_be32(tuple->v4.src);
		__be32 dest = cpu_to_be32(tuple->v4.dest);

		airoha_foe_v1_entry_prepare(entry, tuple->l4proto,
					    PPE_PKT_TYPE_IPV4_HNAPT,
					    FE_PSE_PORT_GDM1, tuple->smac,
					    tuple->dmac);
		airoha_foe_v1_entry_set_ipv4_tuple(entry, false, src, sport,
						   dest, dport);
		airoha_foe_v1_entry_set_ipv4_tuple(entry, true, src, sport,
						   dest, dport);
		flow->src_ip = tuple->v4.src;
		flow->dest_ip = tuple->v4.dest;
	} else {
		airoha_foe_v1_entry_prepare(entry, tuple->l4proto,
					    PPE_PKT_TYPE_IPV6_ROUTE_5T,
					    FE_PSE_PORT_GDM1, tuple->smac,
					    tuple->dmac);
		airoha_foe_v1_entry_set_ipv6_tuple(entry, &tuple->v6.src, sport,
						   &tuple->v6.dest, dport);
		flow->src_ip6 = tuple->v6.src;
		flow->dest_ip6 = tuple->v6.dest;
	}
	/* The PPE strips the ingress PPPoE header of an L3 entry. */
	if (tuple->pppoe)
		airoha_foe_v1_entry_set_pppoe(entry, tuple->pppoe_sid);
	airoha_foe_v1_entry_apply_output(entry, &parent->data);

	flow->type = FLOW_TYPE_L2_SUBFLOW;
	flow->vlan_path = parent->vlan_path;
	flow->v1_parent = parent;
	flow->addr_type = tuple->addr_type;
	flow->src_port = tuple->src_port;
	flow->dest_port = tuple->dest_port;
	flow->hash = AIROHA_FOE_V1_INVALID_HASH;
	flow->v1_lastused = jiffies;
	flow->v1_ingress_gem = AIROHA_PPE_RX_GEM_NONE;
	flow->v1_owner = parent->v1_owner;
	list_add_tail(&flow->v1_list, &ppe->v1.flows);
	parent->v1_children++;
	ppe->v1.l2_subflows++;
	dev_dbg(ppe->eth->dev,
		"L2 subflow %pM -> %pM vlan %u pppoe %u/%04x children %u\n",
		tuple->smac, tuple->dmac, tuple->vlan, tuple->pppoe,
		tuple->pppoe_sid, parent->v1_children);

	return flow;
}

static void airoha_ppe_v1_rx_check(struct airoha_ppe *ppe, struct sk_buff *skb,
				u16 hash, u8 reason, u16 ingress_gem)
{
	struct airoha_foe_v1_tuple tuple;
	struct airoha_flow_table_entry *flow, *parent;
	bool diag;
	int dir = ingress_gem != AIROHA_PPE_RX_GEM_NONE;

	if (!ppe || !READ_ONCE(ppe->v1.armed))
		return;

	diag = READ_ONCE(ppe->v1.diag_enabled);
	if (diag && reason < ARRAY_SIZE(ppe->v1.rx_reason[dir]))
		atomic_inc(&ppe->v1.rx_reason[dir][reason]);
	if (hash >= ppe->eth->soc->ppe_dram_entries) {
		if (diag)
			atomic_inc(&ppe->v1.rx_bad_hash[dir]);
		return;
	}
	if (reason == AIROHA_PPE_CPU_REASON_KEEPALIVE_DUP_OLD_HDR) {
		airoha_ppe_v1_rx_keepalive(ppe, skb, hash, ingress_gem);
		return;
	}
	if (reason != EN751221_PPE_CPU_REASON_NO_FLOW &&
	    reason != AIROHA_PPE_CPU_REASON_HIT_UNBIND &&
	    reason != AIROHA_PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED)
		return;
	/*
	 * The v1 backend only installs unicast rewrites, so a received
	 * multicast frame (IPTV on a GPON line) never matches a flow.  Do not
	 * walk the whole flow list under the lock for each of them; the skb
	 * is still delivered through the normal receive path.
	 */
	if (skb_headlen(skb) >= ETH_HLEN &&
	    is_multicast_ether_addr(skb->data)) {
		WRITE_ONCE(ppe->v1.rx_multicast_skip,
			   READ_ONCE(ppe->v1.rx_multicast_skip) + 1);
		return;
	}
	if (!airoha_foe_v1_parse_tuple(skb, &tuple))
		return;

	spin_lock_bh(&ppe->v1.lock);
	if (READ_ONCE(ppe->eth->xpon_vlan_updating))
		goto out;
	list_for_each_entry(flow, &ppe->v1.flows, v1_list) {
		if (flow->v1_dead ||
		    !airoha_foe_v1_flow_matches_tuple(flow, &tuple))
			continue;

		{
			u16 tci;
			bool keep;

			if (diag) {
				struct airoha_ppe_v1_flow_diag *d = &flow->v1_diag;

				d->tuple_hits++;
				d->gem = ingress_gem;
				d->hash = hash;
				d->reason = reason;
				d->tci = 0;
				d->tpid = 0;
				d->tags = airoha_ppe_vlan_read(skb, &d->tpid, &d->tci);
			}
			if (!airoha_ppe_vlan_match(ppe, &flow->vlan_path, skb, ingress_gem,
						   &tci, &keep)) {
				if (diag)
					flow->v1_diag.vlan_rejects++;
				continue;
			}
		}

		/* A rule can race an endpoint reconfiguration before joining this
		 * list. Revalidate the captured path before publishing a FoE slot.
		 */
		if (!airoha_ppe_v1_endpoint_valid(flow)) {
			airoha_ppe_v1_release_flow_slot(ppe, flow, true);
			airoha_ppe_v1_cache_clean(ppe);
			flow->v1_dead = true;
			dev_put(flow->v1_xpon_dev);
			flow->v1_xpon_dev = NULL;
			break;
		}

		airoha_ppe_v1_bind_flow(ppe, flow, hash, ingress_gem, skb);
		goto out;
	}

	if (list_empty(&ppe->v1.l2_flows))
		goto out;
	ppe->v1.l2_lookups++;
	parent = airoha_ppe_v1_l2_lookup(ppe, &tuple, skb, ingress_gem);
	if (!parent)
		ppe->v1.l2_misses++;
	if (parent && !airoha_ppe_v1_endpoint_valid(parent)) {
		airoha_ppe_v1_l2_kill(ppe, parent);
		airoha_ppe_v1_cache_clean(ppe);
		parent = NULL;
	}
	if (parent) {
		flow = airoha_ppe_v1_l2_subflow(ppe, parent, &tuple);
		if (flow)
			airoha_ppe_v1_bind_flow(ppe, flow, hash, ingress_gem, skb);
	}
out:
	spin_unlock_bh(&ppe->v1.lock);
}

static void airoha_ppe_check_skb_reason(struct airoha_ppe_dev *ppe_dev,
				       struct sk_buff *skb, u16 hash, u8 reason,
				       u16 ingress_gem)
{
	struct airoha_ppe *ppe = ppe_dev->priv;

	if (ppe->eth->soc->foe_format == AIROHA_FOE_FORMAT_V1)
		airoha_ppe_v1_rx_check(ppe, skb, hash, reason, ingress_gem);
}

static void airoha_ppe_v1_flush(struct airoha_ppe *ppe)
{
	struct airoha_flow_table_entry *flow, *tmp;
	LIST_HEAD(free_list);

	spin_lock_bh(&ppe->v1.lock);
	list_for_each_entry(flow, &ppe->v1.flows, v1_list)
		airoha_ppe_v1_release_flow_slot(ppe, flow, true);
	list_splice_init(&ppe->v1.flows, &free_list);
	list_splice_init(&ppe->v1.l2_flows, &free_list);
	spin_unlock_bh(&ppe->v1.lock);

	list_for_each_entry_safe(flow, tmp, &free_list, v1_list) {
		/* Subflows are never in the cookie table. */
		if (!flow->v1_parent)
			rhashtable_remove_fast(&ppe->eth->flow_table,
					       &flow->node,
					       airoha_flow_table_params);
		list_del(&flow->v1_list);
		airoha_ppe_v1_free_flow(flow);
	}

	memset(ppe->foe, 0, airoha_ppe_v1_foe_size(ppe->eth));
	/* Publish the cleared table before invalidating the lookup cache. */
	dma_wmb();
	airoha_ppe_v1_cache_clean(ppe);
}

/*
 * Free the flows offloaded through one flow block. A flowtable that is
 * replaced (every fw4 reload: the new one is bound before the old one is
 * unbound) sends the DESTROY of its flows only after the UNBIND removed this
 * driver from its callback list, so they would otherwise stay bound in
 * hardware with their old rewrite, and win the RX bind over the flows of the
 * new flowtable for the same tuple. The caller holds the flowtable's
 * flow_block_lock, so no REPLACE, DESTROY or STATS of these flows runs
 * concurrently.
 */
static void airoha_ppe_v1_flush_owner(struct airoha_ppe *ppe,
				      const void *owner)
{
	struct airoha_flow_table_entry *flow, *tmp;
	LIST_HEAD(free_list);

	spin_lock_bh(&ppe->v1.lock);
	list_for_each_entry_safe(flow, tmp, &ppe->v1.flows, v1_list) {
		if (flow->v1_owner != owner)
			continue;
		airoha_ppe_v1_release_flow_slot(ppe, flow, true);
		list_move_tail(&flow->v1_list, &free_list);
	}
	list_for_each_entry_safe(flow, tmp, &ppe->v1.l2_flows, v1_list) {
		if (flow->v1_owner == owner)
			list_move_tail(&flow->v1_list, &free_list);
	}
	airoha_ppe_v1_cache_clean(ppe);
	spin_unlock_bh(&ppe->v1.lock);

	list_for_each_entry_safe(flow, tmp, &free_list, v1_list) {
		if (!flow->v1_parent)
			rhashtable_remove_fast(&ppe->eth->flow_table,
					       &flow->node,
					       airoha_flow_table_params);
		list_del(&flow->v1_list);
		airoha_ppe_v1_free_flow(flow);
	}
}

/*
 * EN751221 vendor hw_nat (PPE type 3) programs the otherwise unnamed
 * generation-1 GLO_CFG bits 1 and 8 together with hash-offset
 * and flow-drop-update. Bit 10 is not touched by hw_nat itself, but it is set
 * in the production FE state (GLO_CFG = 0x763); the consolidated Linux driver
 * owns the FE reset, so restore that steady-state bit explicitly on enable.
 */
#define EN751221_PPE_GLO_CFG_VENDOR_SET	(BIT(1) | BIT(8) | \
					 PPE_GLO_CFG_PSE_HASH_OFS_MASK | \
					 PPE_GLO_CFG_FLOW_DROP_UPDATE_MASK)
#define EN751221_PPE_GLO_CFG_STOCK_BIT10	BIT(10)
#define EN751221_PPE_GLO_CFG_VENDOR_CLEAR	(PPE_GLO_CFG_TTL_DROP_MASK | \
					 PPE_GLO_CFG_IP4_CS_DROP_MASK | \
					 PPE_GLO_CFG_IP4_L4_CS_DROP_MASK)

/*
 * The type-3 stock flow profile is 0x07e0f740. Bits 21..24 are not named
 * by the common Airoha register definitions yet, but are part of the
 * EN751221 L2B/IPv4/IPv6/DS-LITE/6RD profile. IP protocol blacklist mode
 * (bit 16) is configured separately by the vendor driver.
 */
#define EN751221_PPE_FLOW_CFG_TYPE3	(GENMASK(26, 21) | \
					 PPE_FLOW_CFG_L2_BRIDGE_MASK | \
					 PPE_FLOW_CFG_IP4_DSLITE_MASK | \
					 PPE_FLOW_CFG_IP4_NAPT_MASK | \
					 PPE_FLOW_CFG_IP4_NAT_MASK | \
					 PPE_FLOW_CFG_IP6_6RD_MASK | \
					 PPE_FLOW_CFG_IP6_5T_ROUTE_MASK | \
					 PPE_FLOW_CFG_IP6_3T_ROUTE_MASK | \
					 PPE_FLOW_CFG_IP4_TCP_FRAG_MASK)

static void airoha_ppe_v1_set_flow_profile(struct airoha_ppe *ppe)
{
	airoha_fe_wr(ppe->eth, REG_PPE_PPE_FLOW_CFG(0),
		     EN751221_PPE_FLOW_CFG_TYPE3 |
		     PPE_FLOW_CFG_IP_PROTO_BLACKLIST_MASK);
}

static void airoha_ppe_v1_hw_init(struct airoha_ppe *ppe)
{
	struct airoha_eth *eth = ppe->eth;
	u32 dram_num_entries;
	u32 tb_cfg;

	dram_num_entries = airoha_ppe_get_num_entries_shift(
		eth->soc->ppe_dram_entries);

	dev_info(eth->dev, "Initializing generation-1 PPE hardware\n");

	/*
	 * FoE v1 uses CAH_GATE to enable the lookup cache. CAH_CTRL is the
	 * cache command register, not an enable bit. Match the vendor hw_nat
	 * programming and invalidate stale cache contents before publishing
	 * the DMA-backed 80-byte FoE table.
	 */
	airoha_fe_wr(eth, REG_EN751221_PPE_CAH_GATE,
		     EN751221_PPE_CAH_GATE_DEFAULT);
	airoha_ppe_v1_cache_clean(ppe);

	memset(ppe->foe, 0, airoha_ppe_v1_foe_size(eth));
	dma_wmb();

	airoha_fe_wr(eth, REG_PPE_TB_BASE(0),
		     lower_32_bits(ppe->foe_dma));
	tb_cfg = PPE_TB_CFG_AGE_TCP_FIN_MASK | PPE_TB_CFG_AGE_UDP_MASK |
		 PPE_TB_CFG_AGE_TCP_MASK | PPE_TB_CFG_AGE_UNBIND_MASK |
		 PPE_TB_CFG_AGE_NON_L4_MASK |
		 FIELD_PREP(PPE_TB_CFG_SEARCH_MISS_MASK, 3) |
		 FIELD_PREP(PPE_TB_CFG_HASH_MODE_MASK, 3) |
		 FIELD_PREP(PPE_TB_CFG_KEEPALIVE_MASK, 3) |
		 FIELD_PREP(PPE_DRAM_TB_NUM_ENTRY_MASK, dram_num_entries) |
		 PPE_TB_ENTRY_SIZE_MASK;
	airoha_fe_wr(eth, REG_PPE_TB_CFG(0), tb_cfg);
	airoha_fe_wr(eth, REG_PPE_IP_PROTO_CHK(0),
		     PPE_IP_PROTO_CHK_IPV4_MASK | PPE_IP_PROTO_CHK_IPV6_MASK);

	/* Keep the same protocol classifier programmed by the vendor stack. */
	airoha_fe_wr(eth, REG_PPE_IP_PROT(0, 0),
		     FIELD_PREP(GENMASK(7, 0), IPPROTO_TCP) |
		     FIELD_PREP(GENMASK(15, 8), IPPROTO_UDP) |
		     FIELD_PREP(GENMASK(23, 16), IPPROTO_IPV6) |
		     FIELD_PREP(GENMASK(31, 24), IPPROTO_IPIP));
	airoha_fe_wr(eth, REG_PPE_IP_PROT(0, 1), 0);
	airoha_fe_wr(eth, REG_PPE_IP_PROT(0, 2), 0);
	airoha_fe_wr(eth, REG_PPE_IP_PROT(0, 3), 0);
	airoha_ppe_v1_set_flow_profile(ppe);

	airoha_fe_wr(eth, REG_PPE_UNBIND_AGE(0),
		     FIELD_PREP(PPE_UNBIND_AGE_MIN_PACKETS_MASK, 1000) |
		     FIELD_PREP(PPE_UNBIND_AGE_DELTA_MASK, 3));
	airoha_fe_wr(eth, REG_PPE_BND_AGE0(0),
		     FIELD_PREP(PPE_BIND_AGE0_DELTA_NON_L4, 15) |
		     FIELD_PREP(PPE_BIND_AGE0_DELTA_UDP, 15));
	airoha_fe_wr(eth, REG_PPE_BND_AGE1(0),
		     FIELD_PREP(PPE_BIND_AGE1_DELTA_TCP_FIN, 5) |
		     FIELD_PREP(PPE_BIND_AGE1_DELTA_TCP, 15));
	airoha_fe_wr(eth, REG_PPE_BIND_LIMIT0(0),
		     FIELD_PREP(PPE_BIND_LIMIT0_HALF_MASK, 800) |
		     FIELD_PREP(PPE_BIND_LIMIT0_QUARTER_MASK, 1600));
	airoha_fe_wr(eth, REG_PPE_BIND_LIMIT1(0),
		     FIELD_PREP(PPE_BIND_LIMIT1_NON_L4_MASK, 1) |
		     FIELD_PREP(PPE_BIND_LIMIT1_FULL_MASK, 400));
	airoha_fe_wr(eth, REG_PPE_BIND_RATE(0),
		     FIELD_PREP(PPE_BIND_RATE_BIND_MASK, 30));
	airoha_fe_wr(eth, REG_PPE_HASH_SEED(0), PPE_HASH_SEED);
	airoha_fe_wr(eth, REG_PPE_DFT_CPORT_BASE(0), 0);
	airoha_fe_clear(eth, REG_PPE_GLO_CFG(0), PPE_GLO_CFG_EN_MASK);
}

static int airoha_ppe_v1_engine_set(struct airoha_ppe *ppe, bool enable)
{
	void __iomem *reg = ppe->eth->fe_regs + REG_PPE_GLO_CFG(0);
	u32 val;

	if (enable) {
		if (readl_poll_timeout_atomic(reg, val,
					      !(val & PPE_GLO_CFG_BUSY_MASK),
					      10, 10000))
			return -EBUSY;

		/* Match FUN_00013f50(1) from the stock hw_nat module. */
		val = readl(reg);
		val &= ~(EN751221_PPE_GLO_CFG_VENDOR_CLEAR |
			 PPE_GLO_CFG_PPE_BSWAP_MASK);
		val |= EN751221_PPE_GLO_CFG_VENDOR_SET |
		       EN751221_PPE_GLO_CFG_STOCK_BIT10 | PPE_GLO_CFG_EN_MASK;
		/* FoE words are native endian on both EN751221 and EN7528. */
		if (IS_ENABLED(CONFIG_CPU_BIG_ENDIAN))
			val |= PPE_GLO_CFG_PPE_BSWAP_MASK;
		writel(val, reg);
	} else {
		/* Match FUN_00013f50(0), preserving unrelated FE-owned bits. */
		val = readl(reg);
		val &= ~(EN751221_PPE_GLO_CFG_VENDOR_SET |
			 PPE_GLO_CFG_PPE_BSWAP_MASK |
			 PPE_GLO_CFG_TTL_DROP_MASK | PPE_GLO_CFG_EN_MASK);
		val |= PPE_GLO_CFG_IP4_CS_DROP_MASK |
		       PPE_GLO_CFG_IP4_L4_CS_DROP_MASK;
		writel(val, reg);
	}
	return 0;
}

static void airoha_ppe_v1_set_gdm_ingress(struct airoha_ppe *ppe, int gdm,
				       u8 fport)
{
	u32 mask = GDM_UCFQ_MASK | GDM_BCFQ_MASK |
		   GDM_MCFQ_MASK | GDM_OCFQ_MASK;
	u32 val = FIELD_PREP(GDM_UCFQ_MASK, fport) |
		  FIELD_PREP(GDM_BCFQ_MASK, fport) |
		  FIELD_PREP(GDM_MCFQ_MASK, fport) |
		  FIELD_PREP(GDM_OCFQ_MASK, fport);

	/*
	 * Stock SetGdmaFwd() sends all four ingress classes to fport 4 while
	 * HWNAT is enabled (the observed low word is 0x4444). Keep this an
	 * RMW so EN751221 special-tag/UNTAG state in the upper bits survives.
	 */
	airoha_fe_rmw(ppe->eth, REG_GDM_FWD_CFG(gdm), mask, val);
}

static int airoha_ppe_v1_engine_arm(struct airoha_ppe *ppe)
{
	int err;

	if (!ppe)
		return -ENODEV;
	if (READ_ONCE(ppe->v1.armed)) {
		/*
		 * Netdev initialization may rewrite GDM forwarding after the
		 * persistent EN7528 datapath has armed the PPE. Reassert both
		 * ingress paths whenever a flow block binds.
		 */
		airoha_ppe_v1_set_gdm_ingress(ppe, 1,
					      ppe->eth->soc->ppe_fport);
		airoha_ppe_v1_set_gdm_ingress(ppe, 2,
					      ppe->eth->soc->ppe_fport);
		return 0;
	}

	airoha_fe_wr(ppe->eth, REG_PPE_TB_CFG(0),
		     FIELD_PREP(PPE_TB_CFG_HASH_MODE_MASK, 3) |
		     FIELD_PREP(PPE_TB_CFG_KEEPALIVE_MASK, 3) |
		     PPE_TB_CFG_AGE_TCP_FIN_MASK | PPE_TB_CFG_AGE_UDP_MASK |
		     PPE_TB_CFG_AGE_TCP_MASK | PPE_TB_CFG_AGE_UNBIND_MASK |
		     PPE_TB_CFG_AGE_NON_L4_MASK |
		     FIELD_PREP(PPE_TB_CFG_SEARCH_MISS_MASK, 3) |
		     PPE_TB_ENTRY_SIZE_MASK |
		     FIELD_PREP(PPE_DRAM_TB_NUM_ENTRY_MASK, 4));
	airoha_fe_wr(ppe->eth, REG_PPE_KEEPALIVE(0),
		     FIELD_PREP(PPE_KEEPALIVE_UDP_MASK, 1) |
		     FIELD_PREP(PPE_KEEPALIVE_TCP_MASK, 1) |
		     FIELD_PREP(PPE_KEEPALIVE_NTU_MASK, 1));

	/*
	 * Program the complete type-3 datapath before enabling GLO_CFG. The
	 * stock module only calls SetGdmaFwd(1) after cache, FoE/table state,
	 * protocol parsing and the PPE engine itself are ready.
	 */
	airoha_fe_wr(ppe->eth, REG_EN751221_PPE_CAH_GATE,
		     EN751221_PPE_CAH_GATE_DEFAULT);
	airoha_ppe_v1_set_flow_profile(ppe);
	airoha_fe_wr(ppe->eth, REG_PPE_VPM_TPID(0), ETH_P_8021Q);
	airoha_fe_wr(ppe->eth, REG_CDM_VLAN_CTRL(1),
		     FIELD_PREP(CDM_VLAN_MASK, ETH_P_8021Q) | STAG_EN);

	/* SetGdmaFwd() in the stock module writes PPE_DFT_CPORT = 0x500. */
	airoha_fe_wr(ppe->eth, REG_PPE_DFT_CPORT_BASE(0),
		     FIELD_PREP(DFT_CPORT_MASK(2),
				ppe->eth->soc->ppe_cpu_fport[1]));

	err = airoha_ppe_v1_engine_set(ppe, true);
	if (err)
		return err;

	/* GDM redirection is deliberately the last arm step. */
	airoha_ppe_v1_set_gdm_ingress(ppe, 1, ppe->eth->soc->ppe_fport);
	airoha_ppe_v1_set_gdm_ingress(ppe, 2, ppe->eth->soc->ppe_fport);
	WRITE_ONCE(ppe->v1.armed, true);
	return 0;
}

static void airoha_ppe_v1_engine_disarm(struct airoha_ppe *ppe)
{
	if (!ppe || !READ_ONCE(ppe->v1.armed))
		return;

	/* Restore the CPU ingress paths while preserving STAG/UNTAG state. */
	airoha_ppe_v1_set_gdm_ingress(ppe, 1, ppe->eth->soc->ppe_cpu_fport[0]);
	airoha_ppe_v1_set_gdm_ingress(ppe, 2, ppe->eth->soc->ppe_cpu_fport[1]);
	WRITE_ONCE(ppe->v1.armed, false);
	airoha_ppe_v1_flush(ppe);
	airoha_ppe_v1_engine_set(ppe, false);
}

static struct airoha_ppe *airoha_ppe_from_netdev(struct net_device *netdev)
{
	struct airoha_gdm_dev *gdm = airoha_gdm_from_netdev(netdev);
	struct airoha_ppe_dev *ppe;

	if (!gdm)
		return NULL;

	ppe = READ_ONCE(gdm->eth->ppe_dev);
	return ppe ? ppe->priv : NULL;
}

static int airoha_ppe_v1_flow_set_output(struct airoha_ppe *ppe,
					 struct airoha_foe_entry *entry,
					 struct net_device *odev, bool vlan_valid,
					 u16 vlan_id, u8 vlan_prio, bool *xpon,
					 bool egress_xpon,
					 struct xpon_endpoint_config *endpoint)
{
	struct airoha_wdma_info info = {};
	struct airoha_gdm_dev *gdm;
	u8 dmac[ETH_ALEN];
	u32 *l2 = airoha_foe_v1_l2(entry);
	struct dsa_port *dp;
	int dsa_port = -1;
	int wifi_idx;
	int err;

	*xpon = false;
	if (!odev)
		return -EOPNOTSUPP;

	put_unaligned_be32(l2[1], dmac);
	put_unaligned_be16(FIELD_GET(AIROHA_FOE_L2_DMAC_LO, l2[2]), dmac + 4);
	if (airoha_is(ppe->eth, 7528) &&
	    !airoha_ppe_get_wdma_info(odev, dmac, &info)) {
		u8 ring = info.idx * 2 + info.queue;
		u32 *data = airoha_foe_v1_data(entry);

		if (vlan_valid || info.idx > 1 || info.queue > 1 ||
		    info.wcid > 0xff || info.bss > 0x3f)
			return -EOPNOTSUPP;

		/* The vendor LAN arbiter maps the fourth WDMA queue to channel 0. */
		airoha_foe_v1_entry_set_pse_port(entry, AIROHA_FOE_V1_FP_QDMA_LAN);
		airoha_foe_v1_entry_set_queue(entry, 0);
		*data &= ~(AIROHA_FOE_V1_CHANNEL | AIROHA_FOE_V1_SHAPER_ID);
		*data |= FIELD_PREP(AIROHA_FOE_V1_CHANNEL, ring == 3 ? 0 : 5 + ring) |
			 FIELD_PREP(AIROHA_FOE_V1_SHAPER_ID, 0x7f);
		airoha_foe_v1_l2_set(entry, 0, AIROHA_FOE_L2_ETYPE,
				     (info.wcid << 6) | info.bss);
		return 0;
	}

	wifi_idx = airoha_whnat_active() ? airoha_whnat_vif_index(ppe, odev) : -1;
	if (wifi_idx >= 0) {
		/*
		 * Vendor WHNAT recipe: the CPU as PSE port, without QoS, and
		 * the vif index in an 802.1Q tag. Only IPv4 has been tested.
		 */
		if (vlan_valid ||
		    airoha_foe_v1_packet_type(entry) == PPE_PKT_TYPE_IPV6_ROUTE_5T)
			return -EOPNOTSUPP;

		airoha_foe_v1_entry_set_pse_port(entry, FE_PSE_PORT_CDM1);
		airoha_foe_v1_l2(entry)[0] =
			FIELD_PREP(AIROHA_FOE_L2_ETYPE, AIROHA_WHNAT_ETYPE) |
			FIELD_PREP(AIROHA_FOE_L2_VLAN1, wifi_idx);
		entry->ib1 &= ~AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER;
		entry->ib1 |= AIROHA_FOE_V1_IB1_BIND_VLAN_TAG |
			      FIELD_PREP(AIROHA_FOE_V1_IB1_BIND_VLAN_LAYER, 1);
		return 0;
	}

	if (dsa_user_dev_check(odev)) {
		dp = dsa_port_from_netdev(odev);
		if (IS_ERR(dp))
			return PTR_ERR(dp);
		dsa_port = dp->index;
		odev = dsa_port_to_conduit(dp);
		airoha_foe_v1_entry_set_dsa(entry, dsa_port, dp->ds->index != 0);
	}

	if (!odev)
		return -EOPNOTSUPP;

	/*
	 * Probe the xPON service API before using direct GDM2 egress. A managed
	 * GPON port needs QDMA_HW plus GEM/T-CONT metadata; sending a FoE flow
	 * straight to GDM2 bypasses exactly the metadata which the CPU PWAN
	 * descriptor normally supplies.
	 */
	if (dsa_port < 0) {
		err = airoha_foe_v1_entry_set_xpon(entry, odev, vlan_valid, vlan_id,
						vlan_valid, vlan_prio, endpoint);
		if (!err) {
			*xpon = true;
			return 0;
		}
		if (egress_xpon || err != -EOPNOTSUPP)
			return err;
	}

	gdm = airoha_gdm_from_netdev(odev);
	if (!gdm || !airoha_is_econet(gdm->eth))
		return -EOPNOTSUPP;

	/*
	 * Downstream to the LAN switch goes through the LAN QDMA (fport 3 +
	 * QoS, channel and QID 0), like the vendor hw_nat: the QDMA buffers
	 * GPON line-rate bursts in DRAM and its per-channel limiter paces
	 * them below the LAN port speed.  Sent straight to GDM1 they overflow
	 * the external MT7530, and the losses cut TCP throughput to WiFi
	 * clients roughly in half.
	 *
	 * The DSA destination is still selected by the in-band special tag.
	 * Other GDM egress keeps the default queue without PSE_QOS.
	 */
	if (dsa_port >= 0 && gdm->port->id == FE_PSE_PORT_GDM1) {
		u32 *data = airoha_foe_v1_data(entry);

		airoha_foe_v1_entry_set_pse_port(entry, AIROHA_FOE_V1_FP_QDMA_LAN);
		airoha_foe_v1_entry_set_queue(entry, 0);
		*data &= ~(AIROHA_FOE_V1_SHAPER_ID | AIROHA_FOE_V1_CHANNEL);
		if (airoha_is(ppe->eth, 7528))
			*data |= FIELD_PREP(AIROHA_FOE_V1_CHANNEL, 1);
		return 0;
	}

	/*
	 * On EN7528 with WED active, the LAN arbiter (NP_SCU+0x70 = 0x23)
	 * intercepts channel 0 (WDMA1 RX1) even for direct GDM1 PPE entries.
	 * Use channel 1 (wired GDM1/GSW) for all non-WDMA GDM1 egress flows.
	 */
	if (airoha_is(ppe->eth, 7528) &&
	    gdm->port->id == FE_PSE_PORT_GDM1) {
		u32 *data = airoha_foe_v1_data(entry);

		*data &= ~(AIROHA_FOE_V1_SHAPER_ID | AIROHA_FOE_V1_CHANNEL);
		*data |= FIELD_PREP(AIROHA_FOE_V1_CHANNEL, 1);
	}

	airoha_foe_v1_entry_set_pse_port(entry, gdm->port->id);

	return 0;
}

/*
 * L2 bridge flow (bridger): exact MAC pair, optional ingress VLAN, a redirect
 * and an optional VLAN push/pop. Only the output template is built here; the
 * traffic is bound later as L3 subflows by airoha_ppe_v1_rx_check().
 */
static int airoha_ppe_v1_l2_flow_replace(struct airoha_ppe *ppe,
					 struct flow_cls_offload *cls,
					 const void *owner, struct net_device *idev)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	struct flow_match_eth_addrs addrs;
	struct airoha_flow_table_entry *flow;
	struct flow_action_entry *act;
	struct xpon_endpoint_config endpoint = {};
	struct airoha_ppe_vlan_path vlan_path;
	struct airoha_foe_entry entry;
	struct net_device *odev = NULL;
	bool vlan_push = false, xpon;
	u16 vlan = 0, vlan_id = 0;
	u8 vlan_prio = 0;
	__be16 vlan_proto = 0;
	int i, err;

	flow_rule_match_eth_addrs(rule, &addrs);
	if (!is_broadcast_ether_addr(addrs.mask->src) ||
	    !is_broadcast_ether_addr(addrs.mask->dst) ||
	    !is_valid_ether_addr(addrs.key->src) ||
	    !is_valid_ether_addr(addrs.key->dst)) {
		NL_SET_ERR_MSG_MOD(cls->common.extack,
				   "FoE v1 L2 flows require exact unicast MACs");
		return -EOPNOTSUPP;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN)) {
		struct flow_match_vlan match;

		flow_rule_match_vlan(rule, &match);
		if (match.mask->vlan_id != VLAN_VID_MASK)
			return -EOPNOTSUPP;
		vlan = match.key->vlan_id;
	}

	/* bridger asks for immediate stats on the redirect only. */
	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_REDIRECT:
			odev = act->dev;
			break;
		case FLOW_ACTION_VLAN_PUSH:
			if (vlan_push)
				return -EOPNOTSUPP;
			vlan_push = true;
			vlan_id = act->vlan.vid;
			vlan_prio = act->vlan.prio;
			vlan_proto = act->vlan.proto;
			break;
		case FLOW_ACTION_VLAN_POP:
			break;
		default:
			NL_SET_ERR_MSG_MOD(cls->common.extack,
					   "unsupported action for FoE v1 L2 flow");
			return -EOPNOTSUPP;
		}
	}

	err = airoha_ppe_vlan_path(ppe->eth, rule, odev, true, &vlan_path, idev);
	if (err)
		return err;
	if (airoha_ppe_vlan_affected(&vlan_path)) {
		vlan_push = vlan_path.output_tagged;
		vlan_id = vlan_path.output_tci & VLAN_VID_MASK;
		vlan_prio = FIELD_GET(VLAN_PRIO_MASK, vlan_path.output_tci);
		vlan_proto = vlan_path.output_tpid;
	}
	if (vlan_path.egress_xpon && is_vlan_dev(odev))
		odev = vlan_dev_real_dev(odev);

	airoha_foe_v1_entry_prepare(&entry, 0, PPE_PKT_TYPE_IPV4_HNAPT,
				    FE_PSE_PORT_GDM1, addrs.key->src,
				    addrs.key->dst);
	if (vlan_push) {
		err = airoha_foe_v1_entry_set_vlan(&entry, vlan_id, vlan_prio,
						   vlan_proto);
		if (err)
			return err;
	}
	err = airoha_ppe_v1_flow_set_output(ppe, &entry, odev, vlan_push, vlan_id,
					    vlan_prio, &xpon, vlan_path.egress_xpon,
					    &endpoint);
	if (err)
		return err;
	if (vlan_push && !xpon && !vlan_path.ingress_xpon)
		return -EOPNOTSUPP;

	flow = kzalloc(sizeof(*flow), GFP_KERNEL);
	if (!flow)
		return -ENOMEM;
	flow->data = entry;
	flow->vlan_path = vlan_path;
	flow->type = FLOW_TYPE_L2;
	flow->cookie = cls->cookie;
	ether_addr_copy(flow->v1_l2_smac, addrs.key->src);
	ether_addr_copy(flow->v1_l2_dmac, addrs.key->dst);
	flow->v1_l2_vlan = vlan;
	flow->hash = AIROHA_FOE_V1_INVALID_HASH;
	flow->v1_lastused = jiffies;
	flow->v1_ingress_gem = AIROHA_PPE_RX_GEM_NONE;
	flow->v1_owner = owner;
	INIT_LIST_HEAD(&flow->v1_list);
	if (xpon && endpoint.enabled) {
		flow->v1_xpon_dev = odev;
		flow->v1_xpon_config = endpoint;
		dev_hold(odev);
	}

	err = rhashtable_insert_fast(&ppe->eth->flow_table, &flow->node,
				     airoha_flow_table_params);
	if (err) {
		airoha_ppe_v1_free_flow(flow);
		return err;
	}

	dev_dbg(ppe->eth->dev,
		"L2 flow %pM -> %pM vlan %u out %s push %u/%u ib2 %08x l2 %08x\n",
		flow->v1_l2_smac, flow->v1_l2_dmac, vlan, netdev_name(odev),
		vlan_push, vlan_id, *airoha_foe_v1_ib2(&flow->data),
		airoha_foe_v1_l2(&flow->data)[0]);
	spin_lock_bh(&ppe->v1.lock);
	list_add_tail(&flow->v1_list, &ppe->v1.l2_flows);
	spin_unlock_bh(&ppe->v1.lock);
	return 0;
}

static int airoha_ppe_v1_flow_offload_replace(struct airoha_ppe *ppe,
					      struct flow_cls_offload *cls,
					      const void *owner, struct net_device *idev)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	struct flow_match_basic basic;
	struct flow_match_ports ports;
	struct flow_action_entry *act;
	struct airoha_flow_table_entry *flow;
	struct airoha_flow_data data = {};
	struct xpon_endpoint_config endpoint = {};
	struct airoha_ppe_vlan_path vlan_path;
	struct airoha_foe_entry entry;
	struct net_device *odev = NULL;
	struct in6_addr src_addr6 = {}, dest_addr6 = {};
	__be32 src_addr = 0, dest_addr = 0;
	__be16 src_port, dest_port;
	__be16 vlan_proto = 0;
	u16 pppoe_sid = 0, vlan_id = 0, addr_type;
	u8 l4proto, vlan_prio = 0, pkt_type;
	bool vlan_push = false, xpon = false;
	int i, err;

	if (!ppe)
		return -EOPNOTSUPP;
	if (rhashtable_lookup(&ppe->eth->flow_table, &cls->cookie,
			      airoha_flow_table_params))
		return -EEXIST;
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS) &&
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS))
		return airoha_ppe_v1_l2_flow_replace(ppe, cls, owner, idev);
	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS)) {
		NL_SET_ERR_MSG_MOD(cls->common.extack,
				   "FoE v1 requires TCP/UDP 5-tuple flows");
		return -EOPNOTSUPP;
	}

	flow_rule_match_basic(rule, &basic);
	l4proto = basic.key->ip_proto;
	if (l4proto != IPPROTO_TCP && l4proto != IPPROTO_UDP)
		return -EOPNOTSUPP;
	if (basic.mask->n_proto != htons(0xffff) ||
	    basic.mask->ip_proto != 0xff)
		return -EOPNOTSUPP;

	if (basic.key->n_proto == htons(ETH_P_IP)) {
		struct flow_match_ipv4_addrs addrs;

		if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS))
			return -EOPNOTSUPP;
		flow_rule_match_ipv4_addrs(rule, &addrs);
		if (addrs.mask->src != htonl(0xffffffff) ||
		    addrs.mask->dst != htonl(0xffffffff)) {
			NL_SET_ERR_MSG_MOD(cls->common.extack,
					   "FoE v1 requires exact IPv4 addresses");
			return -EOPNOTSUPP;
		}
		src_addr = addrs.key->src;
		dest_addr = addrs.key->dst;
		data.v4.src_addr = src_addr;
		data.v4.dst_addr = dest_addr;
		addr_type = FLOW_DISSECTOR_KEY_IPV4_ADDRS;
		pkt_type = PPE_PKT_TYPE_IPV4_HNAPT;
	} else if (basic.key->n_proto == htons(ETH_P_IPV6)) {
		struct flow_match_ipv6_addrs addrs;

		if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV6_ADDRS))
			return -EOPNOTSUPP;
		flow_rule_match_ipv6_addrs(rule, &addrs);
		if (memchr_inv(&addrs.mask->src, 0xff, sizeof(addrs.mask->src)) ||
		    memchr_inv(&addrs.mask->dst, 0xff, sizeof(addrs.mask->dst))) {
			NL_SET_ERR_MSG_MOD(cls->common.extack,
					   "FoE v1 requires exact IPv6 addresses");
			return -EOPNOTSUPP;
		}
		src_addr6 = addrs.key->src;
		dest_addr6 = addrs.key->dst;
		data.v6.src_addr = src_addr6;
		data.v6.dst_addr = dest_addr6;
		addr_type = FLOW_DISSECTOR_KEY_IPV6_ADDRS;
		pkt_type = PPE_PKT_TYPE_IPV6_ROUTE_5T;
	} else {
		return -EOPNOTSUPP;
	}

	flow_rule_match_ports(rule, &ports);
	if (ports.mask->src != htons(0xffff) ||
	    ports.mask->dst != htons(0xffff)) {
		NL_SET_ERR_MSG_MOD(cls->common.extack,
				   "FoE v1 requires exact TCP/UDP ports");
		return -EOPNOTSUPP;
	}
	if (!flow_action_basic_hw_stats_check(&rule->action,
					      cls->common.extack))
		return -EOPNOTSUPP;

	src_port = ports.key->src;
	dest_port = ports.key->dst;
	data.src_port = src_port;
	data.dst_port = dest_port;

	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_MANGLE:
			switch (act->mangle.htype) {
			case FLOW_ACT_MANGLE_HDR_TYPE_ETH:
				airoha_ppe_flow_mangle_eth(act, &data.eth);
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
				if (addr_type != FLOW_DISSECTOR_KEY_IPV4_ADDRS)
					return -EOPNOTSUPP;
				err = airoha_ppe_flow_mangle_ipv4(act, &data);
				if (err)
					return err;
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
			case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
				/* IPv6 5T is routing-only on FoE V1; NAT66/port
				 * translation has no rewrite tuple in this format.
				 */
				if (addr_type == FLOW_DISSECTOR_KEY_IPV6_ADDRS)
					return -EOPNOTSUPP;
				err = airoha_ppe_flow_mangle_ports(act, &data);
				if (err)
					return err;
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_IP6:
				return -EOPNOTSUPP;
			default:
				return -EOPNOTSUPP;
			}
			break;
		case FLOW_ACTION_VLAN_PUSH:
			if (vlan_push)
				return -EOPNOTSUPP;
			vlan_push = true;
			vlan_id = act->vlan.vid;
			vlan_prio = act->vlan.prio;
			vlan_proto = act->vlan.proto;
			break;
		case FLOW_ACTION_VLAN_POP:
			/* No output VLAN is encoded for this direction. */
			break;
		case FLOW_ACTION_PPPOE_PUSH:
			pppoe_sid = act->pppoe.sid;
			break;
		case FLOW_ACTION_REDIRECT:
			odev = act->dev;
			break;
		case FLOW_ACTION_CSUM:
			break;
		default:
			NL_SET_ERR_MSG_MOD(cls->common.extack,
					   "unsupported action for FoE v1");
			return -EOPNOTSUPP;
		}
	}

	if (!is_valid_ether_addr(data.eth.h_source) ||
	    !is_valid_ether_addr(data.eth.h_dest)) {
		NL_SET_ERR_MSG_MOD(cls->common.extack,
				   "missing Ethernet rewrite addresses");
		return -EOPNOTSUPP;
	}

	err = airoha_ppe_vlan_path(ppe->eth, rule, odev, false, &vlan_path, idev);
	if (err) {
		dev_dbg(ppe->eth->dev,
			"FoE v1 VLAN path rejected: cookie=%lx in=%s out=%s err=%d\n",
			cls->cookie, idev ? idev->name : "none",
			odev ? odev->name : "none", err);
		return err;
	}
	if (airoha_ppe_vlan_affected(&vlan_path)) {
		vlan_push = vlan_path.output_tagged;
		vlan_id = vlan_path.output_tci & VLAN_VID_MASK;
		vlan_prio = FIELD_GET(VLAN_PRIO_MASK, vlan_path.output_tci);
		vlan_proto = vlan_path.output_tpid;
	}
	if (vlan_path.egress_xpon && is_vlan_dev(odev))
		odev = vlan_dev_real_dev(odev);

	airoha_foe_v1_entry_prepare(&entry, l4proto, pkt_type, FE_PSE_PORT_GDM1,
				 data.eth.h_source, data.eth.h_dest);
	if (addr_type == FLOW_DISSECTOR_KEY_IPV4_ADDRS) {
		airoha_foe_v1_entry_set_ipv4_tuple(&entry, false, src_addr, src_port,
						dest_addr, dest_port);
		airoha_foe_v1_entry_set_ipv4_tuple(&entry, true, data.v4.src_addr,
						data.src_port, data.v4.dst_addr,
						data.dst_port);
	} else {
		airoha_foe_v1_entry_set_ipv6_tuple(&entry, &src_addr6, src_port,
						&dest_addr6, dest_port);
	}

	/* Match the vendor ordering: PpeFillInL2Info() installs VLAN/PPPoE
	 * first and PpeSetPortInfo(FOE_MAGIC_GPON) runs last, repurposing
	 * etype for the GEM port ID.
	 */
	if (vlan_push) {
		err = airoha_foe_v1_entry_set_vlan(&entry, vlan_id, vlan_prio,
						vlan_proto);
		if (err)
			return err;
	}
	if (pppoe_sid)
		airoha_foe_v1_entry_set_pppoe(&entry, pppoe_sid);

	err = airoha_ppe_v1_flow_set_output(ppe, &entry, odev, vlan_push, vlan_id,
					    vlan_prio, &xpon, vlan_path.egress_xpon,
					    &endpoint);
	if (err) {
		dev_dbg(ppe->eth->dev,
			"FoE v1 output rejected: cookie=%lx out=%s vid=%u err=%d\n",
			cls->cookie, odev ? odev->name : "none", vlan_id, err);
		return err;
	}
	if (vlan_push && !xpon && !vlan_path.ingress_xpon)
		return -EOPNOTSUPP;

	flow = kzalloc(sizeof(*flow), GFP_KERNEL);
	if (!flow)
		return -ENOMEM;
	flow->data = entry;
	flow->vlan_path = vlan_path;
	flow->cookie = cls->cookie;
	flow->addr_type = addr_type;
	if (addr_type == FLOW_DISSECTOR_KEY_IPV4_ADDRS) {
		flow->src_ip = ntohl(src_addr);
		flow->dest_ip = ntohl(dest_addr);
	} else {
		flow->src_ip6 = src_addr6;
		flow->dest_ip6 = dest_addr6;
	}
	flow->src_port = ntohs(src_port);
	flow->dest_port = ntohs(dest_port);
	flow->hash = AIROHA_FOE_V1_INVALID_HASH;
	flow->v1_lastused = jiffies;
	flow->v1_ingress_gem = AIROHA_PPE_RX_GEM_NONE;
	flow->v1_owner = owner;
	INIT_LIST_HEAD(&flow->v1_list);
	if (xpon && endpoint.enabled) {
		flow->v1_xpon_dev = odev;
		flow->v1_xpon_config = endpoint;
		dev_hold(odev);
	}

	err = rhashtable_insert_fast(&ppe->eth->flow_table, &flow->node,
				     airoha_flow_table_params);
	if (err) {
		airoha_ppe_v1_free_flow(flow);
		return err;
	}

	spin_lock_bh(&ppe->v1.lock);
	list_add_tail(&flow->v1_list, &ppe->v1.flows);
	spin_unlock_bh(&ppe->v1.lock);
	return 0;
}

static int airoha_ppe_v1_flow_offload_destroy(struct airoha_ppe *ppe,
					      struct flow_cls_offload *cls)
{
	struct airoha_flow_table_entry *flow;

	if (!ppe)
		return -EOPNOTSUPP;

	flow = rhashtable_lookup(&ppe->eth->flow_table, &cls->cookie,
				 airoha_flow_table_params);
	if (!flow)
		return -ENOENT;

	spin_lock_bh(&ppe->v1.lock);
	if (flow->type == FLOW_TYPE_L2)
		airoha_ppe_v1_l2_reap(ppe, flow, true);
	airoha_ppe_v1_release_flow_slot(ppe, flow, true);
	airoha_ppe_v1_cache_clean(ppe);
	list_del_init(&flow->v1_list);
	spin_unlock_bh(&ppe->v1.lock);

	rhashtable_remove_fast(&ppe->eth->flow_table, &flow->node,
			       airoha_flow_table_params);
	airoha_ppe_v1_free_flow(flow);

	return 0;
}

/*
 * Last real activity of a v1 flow: the later of its last software RX match
 * and, while it owns a BIND/FIN hardware entry, that entry's timestamp.
 * UNBIND entries carry an unrelated stamp and are never used.
 */
static unsigned long airoha_ppe_v1_flow_lastused(struct airoha_ppe *ppe,
						 struct airoha_flow_table_entry *flow)
{
	u32 ib1, state, now, idle;
	unsigned long lastused;
	u16 hash = flow->hash;

	lockdep_assert_held(&ppe->v1.lock);
	if (!flow->v1_dead && !airoha_ppe_v1_endpoint_valid(flow)) {
		if (flow->type == FLOW_TYPE_L2)
			airoha_ppe_v1_l2_reap(ppe, flow, true);
		airoha_ppe_v1_release_flow_slot(ppe, flow, true);
		airoha_ppe_v1_cache_clean(ppe);
		flow->v1_dead = true;
		dev_put(flow->v1_xpon_dev);
		flow->v1_xpon_dev = NULL;
	}
	if (!READ_ONCE(ppe->v1.armed) || hash == AIROHA_FOE_V1_INVALID_HASH ||
	    hash >= ppe->eth->soc->ppe_dram_entries ||
	    ppe->v1.foe_owner[hash] != flow)
		return flow->v1_lastused;

	/* Read the entry before the clock so it cannot look newer than now. */
	dma_rmb();
	ib1 = READ_ONCE(airoha_ppe_v1_slot(ppe, hash)[0]);
	state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, ib1);
	if (state != AIROHA_FOE_STATE_BIND && state != AIROHA_FOE_STATE_FIN)
		return flow->v1_lastused;

	/* The FE clock counts seconds and wraps at the timestamp width. */
	now = airoha_fe_rr(ppe->eth, REG_FE_FOE_TS);
	idle = (now - FIELD_GET(AIROHA_FOE_IB1_BIND_TIMESTAMP, ib1)) &
	       AIROHA_FOE_IB1_BIND_TIMESTAMP;
	lastused = jiffies - idle * HZ;
	if (time_after(lastused, flow->v1_lastused))
		flow->v1_lastused = lastused;

	return flow->v1_lastused;
}

static int airoha_ppe_v1_flow_offload_stats(struct airoha_ppe *ppe,
					    struct flow_cls_offload *cls)
{
	struct airoha_flow_table_entry *flow;
	unsigned long lastused;

	if (!ppe)
		return -EOPNOTSUPP;

	flow = rhashtable_lookup_fast(&ppe->eth->flow_table,
				      &cls->cookie, airoha_flow_table_params);
	if (!flow)
		return -ENOENT;

	spin_lock_bh(&ppe->v1.lock);
	lastused = airoha_ppe_v1_flow_lastused(ppe, flow);
	if (flow->type == FLOW_TYPE_L2) {
		struct airoha_flow_table_entry *sub;

		/* An L2 flow is as recent as its most recent subflow. */
		list_for_each_entry(sub, &ppe->v1.flows, v1_list) {
			unsigned long t;

			if (sub->v1_parent != flow)
				continue;
			t = airoha_ppe_v1_flow_lastused(ppe, sub);
			if (time_after(t, lastused))
				lastused = t;
		}
	}
	spin_unlock_bh(&ppe->v1.lock);

	/*
	 * A statistics query is not traffic: reporting jiffies here renewed
	 * every flow forever, so the flowtable never expired any of them.
	 */
	flow_stats_update(&cls->stats, 0, 0, 0, lastused,
			  FLOW_ACTION_HW_STATS_DELAYED);
	return 0;
}

/*
 * One per bound flow block, so that the v1 flows can be told apart by the
 * flowtable they were offloaded through: a netdev is bound to the old and
 * the new flowtable at the same time during a reload.
 */
struct airoha_ppe_block_priv {
	struct net_device *dev;
	struct airoha_ppe *ppe;
};

static void airoha_ppe_block_priv_release(void *cb_priv)
{
	kfree(cb_priv);
}

static int airoha_ppe_tc_block_cb(enum tc_setup_type type, void *type_data,
				void *cb_priv)
{
	struct airoha_ppe_block_priv *priv = cb_priv;
	struct net_device *dev = priv->dev;
	struct airoha_ppe *ppe = priv->ppe;
	int ret;

	if (!ppe || type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	if (ppe->eth->soc->foe_format != AIROHA_FOE_FORMAT_V1)
		return airoha_ppe_setup_tc_block_cb(&ppe->dev, type_data);

	mutex_lock(&flow_offload_mutex);
	ret = airoha_ppe_flow_offload_cmd(ppe->eth, dev, type_data, priv);
	mutex_unlock(&flow_offload_mutex);
	return ret;
}

static int airoha_ppe_setup_tc_block(struct airoha_ppe *ppe,
				     struct net_device *dev,
				     struct flow_block_offload *offload)
{
	flow_setup_cb_t *cb = airoha_ppe_tc_block_cb;
	struct airoha_ppe_block_priv *priv;
	struct flow_block_cb *block_cb;
	int err;

	if (!ppe || offload->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	offload->driver_block_list = &ppe->block_cb_list;
	switch (offload->command) {
	case FLOW_BLOCK_BIND:
		block_cb = flow_block_cb_lookup(offload->block, cb, dev);
		if (block_cb) {
			flow_block_cb_incref(block_cb);
			return 0;
		}
		err = 0;
		if (ppe->eth->soc->foe_format == AIROHA_FOE_FORMAT_V1)
			err = airoha_ppe_v1_engine_arm(ppe);
		if (err)
			return err;
		priv = kzalloc(sizeof(*priv), GFP_KERNEL);
		if (priv) {
			priv->dev = dev;
			priv->ppe = ppe;
			block_cb = flow_block_cb_alloc(cb, dev, priv,
						       airoha_ppe_block_priv_release);
		} else {
			block_cb = ERR_PTR(-ENOMEM);
		}
		if (IS_ERR(block_cb)) {
			kfree(priv);
			if (list_empty(&ppe->block_cb_list) &&
			    !ppe->eth->soc->ppe_datapath)
				airoha_ppe_v1_engine_disarm(ppe);
			return PTR_ERR(block_cb);
		}
		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, offload);
		list_add_tail(&block_cb->driver_list, &ppe->block_cb_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(offload->block, cb, dev);
		if (!block_cb)
			return -ENOENT;
		if (!flow_block_cb_decref(block_cb)) {
			priv = flow_block_cb_priv(block_cb);
			if (ppe->eth->soc->foe_format ==
			    AIROHA_FOE_FORMAT_V1)
				airoha_ppe_v1_flush_owner(ppe, priv);
			flow_block_cb_remove(block_cb, offload);
			list_del(&block_cb->driver_list);
		}
		if (list_empty(&ppe->block_cb_list) &&
		    !ppe->eth->soc->ppe_datapath)
			airoha_ppe_v1_engine_disarm(ppe);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int airoha_ppe_setup_tc(struct airoha_ppe_dev *ppe_dev,
			       struct net_device *dev,
			       enum tc_setup_type type, void *type_data)
{
	if (airoha_ppe_from_netdev(dev) != ppe_dev->priv)
		return -EOPNOTSUPP;

	switch (type) {
	case TC_SETUP_BLOCK:
	case TC_SETUP_FT:
		return airoha_ppe_setup_tc_block(ppe_dev->priv, dev, type_data);
	default:
		return -EOPNOTSUPP;
	}
}

int airoha_ppe_setup_tc_wed(struct airoha_eth *eth, struct net_device *dev,
			    enum tc_setup_type type, void *type_data)
{
	if (!eth->ppe || !test_bit(DEV_STATE_REGISTERED, &eth->state))
		return -ENODEV;
	if (type != TC_SETUP_BLOCK && type != TC_SETUP_FT)
		return -EOPNOTSUPP;

	return airoha_ppe_setup_tc_block(eth->ppe, dev, type_data);
}

/* Pause publication only during an OMCI update; existing flows can rebind. */
void airoha_ppe_xpon_vlan_update(struct airoha_eth *eth, bool begin)
{
	struct airoha_ppe *ppe = eth->ppe;
	struct airoha_flow_table_entry *flow;
	struct rhashtable_iter iter;
	int i;

	lockdep_assert_held(&flow_offload_mutex);
	if (!ppe) {
		WRITE_ONCE(eth->xpon_vlan_updating, begin);
		return;
	}
	if (eth->soc->foe_format == AIROHA_FOE_FORMAT_V1) {
		spin_lock_bh(&ppe->v1.lock);
		WRITE_ONCE(eth->xpon_vlan_updating, begin);
		if (begin) {
			list_for_each_entry(flow, &ppe->v1.l2_flows, v1_list)
				if (airoha_ppe_vlan_affected(&flow->vlan_path))
					airoha_ppe_v1_l2_reap(ppe, flow, true);
			list_for_each_entry(flow, &ppe->v1.flows, v1_list)
				if (airoha_ppe_vlan_affected(&flow->vlan_path))
					airoha_ppe_v1_release_flow_slot(ppe, flow, true);
			if (READ_ONCE(ppe->v1.armed))
				airoha_ppe_v1_cache_clean(ppe);
		}
		spin_unlock_bh(&ppe->v1.lock);
		return;
	}
	spin_lock_bh(&ppe_lock);
	WRITE_ONCE(eth->xpon_vlan_updating, begin);
	spin_unlock_bh(&ppe_lock);
	if (!begin)
		return;
	for (i = 0; i < AIROHA_MAX_NUM_QDMA; i++)
		airoha_ppe_lro_flush(eth, i);
	rhashtable_walk_enter(&eth->flow_table, &iter);
	rhashtable_walk_start(&iter);
	while ((flow = rhashtable_walk_next(&iter))) {
		if (IS_ERR(flow)) {
			if (PTR_ERR(flow) == -EAGAIN)
				continue;
			break;
		}
		if (!airoha_ppe_vlan_affected(&flow->vlan_path))
			continue;
		spin_lock_bh(&ppe_lock);
		if (flow->type == FLOW_TYPE_L2) {
			struct airoha_flow_table_entry *sub;
			struct hlist_node *n;

			hlist_for_each_entry_safe(sub, n, &flow->l2_flows, l2_subflow_node)
				airoha_ppe_foe_remove_flow(ppe, sub);
		} else {
			u32 hash = airoha_ppe_foe_get_entry_hash(ppe, &flow->data);

			airoha_ppe_foe_remove_flow(ppe, flow);
			memset(&flow->stats, 0, sizeof(flow->stats));
			flow->data.ib1 &= ~AIROHA_FOE_IB1_BIND_STATE;
			flow->data.ib1 |= FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE,
						     AIROHA_FOE_STATE_BIND);
			if (airoha_is(eth, 7523, 7552))
				hlist_add_head(&flow->list, &ppe->pending_flows);
			else
				hlist_add_head(&flow->list, &ppe->foe_flow[hash]);
		}
		spin_unlock_bh(&ppe_lock);
	}
	rhashtable_walk_stop(&iter);
	rhashtable_walk_exit(&iter);
}

static int airoha_ppe_v1_init(struct airoha_eth *eth)
{
	u32 dram_entries = eth->soc->ppe_dram_entries;
	size_t foe_size = airoha_ppe_v1_foe_size(eth);
	struct device *dev = eth->dev;
	struct airoha_ppe *ppe;
	int err;

	ppe = devm_kzalloc(dev, sizeof(*ppe), GFP_KERNEL);
	if (!ppe)
		return -ENOMEM;

	airoha_ppe_common_init(ppe, eth, ppe);
	err = airoha_ppe_common_alloc_foe(ppe, foe_size);
	if (err)
		return err;

	ppe->v1.foe_owner = devm_kcalloc(dev, dram_entries,
				      sizeof(*ppe->v1.foe_owner), GFP_KERNEL);
	if (!ppe->v1.foe_owner)
		return -ENOMEM;

	err = rhashtable_init(&eth->flow_table, &airoha_flow_table_params);
	if (err)
		return err;

	spin_lock_init(&ppe->v1.lock);
	INIT_LIST_HEAD(&ppe->v1.flows);
	INIT_LIST_HEAD(&ppe->v1.l2_flows);
	INIT_LIST_HEAD(&ppe->block_cb_list);

	airoha_ppe_hw_init(ppe);

	ppe->dev.ops.check_skb_reason = airoha_ppe_check_skb_reason;
	ppe->dev.ops.setup_tc = airoha_ppe_setup_tc;

	if (airoha_ppe_debugfs_init(ppe))
		dev_warn(dev, "failed to initialize generation-1 PPE debugfs\n");

	eth->ppe = ppe;
	airoha_ppe_common_enable(ppe);

	ppe->v1.netdev_nb.notifier_call = airoha_ppe_v1_netdev_event;
	err = register_netdevice_notifier(&ppe->v1.netdev_nb);
	if (err)
		goto error_disable;

	if (eth->soc->ppe_datapath) {
		err = airoha_ppe_v1_engine_arm(ppe);
		if (err)
			goto error_notifier;
	}

	dev_info(dev, "PPE FoE table at %pad, %u entries\n",
		 &ppe->foe_dma, dram_entries);
	airoha_whnat_set_ppe(ppe);
	return 0;

error_notifier:
	unregister_netdevice_notifier(&ppe->v1.netdev_nb);
error_disable:
	airoha_ppe_common_disable(ppe);
	eth->ppe = NULL;
	rhashtable_destroy(&eth->flow_table);

	return err;
}

static void airoha_ppe_v1_deinit(struct airoha_eth *eth)
{
	struct airoha_ppe *ppe = eth->ppe;

	if (!ppe)
		return;

	unregister_netdevice_notifier(&ppe->v1.netdev_nb);
	airoha_whnat_clear_ppe(ppe);
	if (READ_ONCE(ppe->v1.armed))
		airoha_ppe_v1_engine_disarm(ppe);
	else
		airoha_ppe_v1_flush(ppe);
	airoha_ppe_common_disable(ppe);
	rhashtable_destroy(&eth->flow_table);
	eth->ppe = NULL;
}

int airoha_ppe_init(struct airoha_eth *eth)
{
	if (!eth->soc->num_ppe)
		return 0;

	if (eth->soc->foe_format == AIROHA_FOE_FORMAT_V1)
		return airoha_ppe_v1_init(eth);

	return airoha_ppe_datapath_init(eth);
}

void airoha_ppe_deinit(struct airoha_eth *eth)
{
	if (!eth->soc->num_ppe)
		return;

	if (eth->soc->foe_format == AIROHA_FOE_FORMAT_V1)
		airoha_ppe_v1_deinit(eth);
	else
		airoha_ppe_datapath_deinit(eth);
}
