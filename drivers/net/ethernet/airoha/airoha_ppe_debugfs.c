// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 */

#include "airoha_eth.h"
#include "airoha_regs.h"

static void airoha_debugfs_ppe_print_tuple(struct seq_file *m,
					   void *src_addr, void *dest_addr,
					   u16 *src_port, u16 *dest_port,
					   bool ipv6)
{
	__be32 n_addr[IPV6_ADDR_WORDS];

	if (ipv6) {
		ipv6_addr_cpu_to_be32(n_addr, src_addr);
		seq_printf(m, "%pI6", n_addr);
	} else {
		seq_printf(m, "%pI4h", src_addr);
	}
	if (src_port)
		seq_printf(m, ":%d", *src_port);

	seq_puts(m, "->");

	if (ipv6) {
		ipv6_addr_cpu_to_be32(n_addr, dest_addr);
		seq_printf(m, "%pI6", n_addr);
	} else {
		seq_printf(m, "%pI4h", dest_addr);
	}
	if (dest_port)
		seq_printf(m, ":%d", *dest_port);
}

static int airoha_ppe_debugfs_foe_show(struct seq_file *m, void *private,
				       bool bind)
{
	static const char *const ppe_type_str[] = {
		[PPE_PKT_TYPE_IPV4_HNAPT] = "IPv4 5T",
		[PPE_PKT_TYPE_IPV4_ROUTE] = "IPv4 3T",
		[PPE_PKT_TYPE_BRIDGE] = "L2B",
		[PPE_PKT_TYPE_IPV4_DSLITE] = "DS-LITE",
		[PPE_PKT_TYPE_IPV6_ROUTE_3T] = "IPv6 3T",
		[PPE_PKT_TYPE_IPV6_ROUTE_5T] = "IPv6 5T",
		[PPE_PKT_TYPE_IPV6_6RD] = "6RD",
	};
	static const char *const ppe_state_str[] = {
		[AIROHA_FOE_STATE_INVALID] = "INV",
		[AIROHA_FOE_STATE_UNBIND] = "UNB",
		[AIROHA_FOE_STATE_BIND] = "BND",
		[AIROHA_FOE_STATE_FIN] = "FIN",
	};
	struct airoha_ppe *ppe = m->private;
	u32 ppe_num_entries = airoha_ppe_get_total_num_entries(ppe);
	int i;

	for (i = 0; i < ppe_num_entries; i++) {
		const char *state_str, *type_str = "UNKNOWN";
		void *src_addr = NULL, *dest_addr = NULL;
		u16 *src_port = NULL, *dest_port = NULL;
		struct airoha_foe_mac_info_common *l2;
		unsigned char h_source[ETH_ALEN] = {};
		struct airoha_foe_stats64 stats = {};
		unsigned char h_dest[ETH_ALEN];
		struct airoha_foe_entry entry;
		struct airoha_foe_entry *hwe = &entry;
		u32 type, state, ib2, data;
		bool ipv6 = false;

		if (airoha_ppe_debugfs_read_entry(ppe, i, hwe))
			continue;

		state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hwe->ib1);
		if (!state)
			continue;

		if (bind && state != AIROHA_FOE_STATE_BIND)
			continue;

		state_str = ppe_state_str[state % ARRAY_SIZE(ppe_state_str)];
		type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
		if (type < ARRAY_SIZE(ppe_type_str) && ppe_type_str[type])
			type_str = ppe_type_str[type];

		seq_printf(m, "%05x %s %7s", i, state_str, type_str);

		switch (type) {
		case PPE_PKT_TYPE_IPV4_HNAPT:
		case PPE_PKT_TYPE_IPV4_DSLITE:
			src_port = &hwe->ipv4.orig_tuple.src_port;
			dest_port = &hwe->ipv4.orig_tuple.dest_port;
			fallthrough;
		case PPE_PKT_TYPE_IPV4_ROUTE:
			src_addr = &hwe->ipv4.orig_tuple.src_ip;
			dest_addr = &hwe->ipv4.orig_tuple.dest_ip;
			break;
		case PPE_PKT_TYPE_IPV6_ROUTE_5T:
			src_port = &hwe->ipv6.src_port;
			dest_port = &hwe->ipv6.dest_port;
			fallthrough;
		case PPE_PKT_TYPE_IPV6_ROUTE_3T:
		case PPE_PKT_TYPE_IPV6_6RD:
			src_addr = &hwe->ipv6.src_ip;
			dest_addr = &hwe->ipv6.dest_ip;
			ipv6 = true;
			break;
		default:
			break;
		}

		if (src_addr && dest_addr) {
			seq_puts(m, " orig=");
			airoha_debugfs_ppe_print_tuple(m, src_addr, dest_addr,
						       src_port, dest_port, ipv6);
		}

		switch (type) {
		case PPE_PKT_TYPE_IPV4_HNAPT:
		case PPE_PKT_TYPE_IPV4_DSLITE:
			src_port = &hwe->ipv4.new_tuple.src_port;
			dest_port = &hwe->ipv4.new_tuple.dest_port;
			src_addr = &hwe->ipv4.new_tuple.src_ip;
			dest_addr = &hwe->ipv4.new_tuple.dest_ip;
			seq_puts(m, " new=");
			airoha_debugfs_ppe_print_tuple(m, src_addr, dest_addr,
						       src_port, dest_port,
						       ipv6);
			break;
		default:
			break;
		}

		if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
			data = hwe->ipv6.data;
			ib2 = hwe->ipv6.ib2;
			l2 = &hwe->ipv6.l2;
		} else {
			data = hwe->ipv4.data;
			ib2 = hwe->ipv4.ib2;
			l2 = &hwe->ipv4.l2.common;
			*((__be16 *)&h_source[4]) =
				cpu_to_be16(hwe->ipv4.l2.src_mac_lo);
		}

		airoha_ppe_foe_entry_get_stats(ppe, i, &stats);

		*((__be32 *)h_dest) = cpu_to_be32(l2->dest_mac_hi);
		*((__be16 *)&h_dest[4]) = cpu_to_be16(l2->dest_mac_lo);
		*((__be32 *)h_source) = cpu_to_be32(l2->src_mac_hi);

		seq_printf(m, " eth=%pM->%pM etype=%04x data=%08x"
			      " vlan=%d,%d ib1=%08x ib2=%08x"
			      " packets=%llu bytes=%llu\n",
			   h_source, h_dest, l2->etype, data,
			   l2->vlan1, l2->vlan2, hwe->ib1, ib2,
			   stats.packets, stats.bytes);
	}

	return 0;
}

static int airoha_ppe_debugfs_foe_all_show(struct seq_file *m, void *private)
{
	return airoha_ppe_debugfs_foe_show(m, private, false);
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_debugfs_foe_all);

static int airoha_ppe_debugfs_foe_bind_show(struct seq_file *m, void *private)
{
	return airoha_ppe_debugfs_foe_show(m, private, true);
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_debugfs_foe_bind);

static __always_inline u32
airoha_ppe_v1_debugfs_l2_get(const struct airoha_foe_entry *entry,
			     unsigned int word, u32 mask)
{
	const u32 *l2 = &entry->words[airoha_foe_v1_l2_word(entry)];

	return FIELD_GET(mask, l2[word]);
}

static void airoha_ppe_v1_debugfs_mac(const struct airoha_foe_entry *entry,
				      u8 *src, u8 *dest)
{
	const u32 *l2 = &entry->words[airoha_foe_v1_l2_word(entry)];

	*(__be32 *)&dest[0] = cpu_to_be32(l2[1]);
	*(__be16 *)&dest[4] = cpu_to_be16(FIELD_GET(AIROHA_FOE_L2_DMAC_LO,
						    l2[2]));
	*(__be32 *)&src[0] = cpu_to_be32(l2[3]);
	*(__be16 *)&src[4] = cpu_to_be16(FIELD_GET(AIROHA_FOE_L2_SMAC_LO,
						   l2[4]));
}

static void airoha_ppe_v1_debugfs_print_ipv4(struct seq_file *m,
					     struct airoha_foe_entry *entry)
{
	u16 src_port = FIELD_GET(AIROHA_FOE_PORTS_SPORT, entry->words[3]);
	u16 dest_port = FIELD_GET(AIROHA_FOE_PORTS_DPORT, entry->words[3]);
	u16 new_src_port = FIELD_GET(AIROHA_FOE_PORTS_SPORT, entry->words[7]);
	u16 new_dest_port = FIELD_GET(AIROHA_FOE_PORTS_DPORT, entry->words[7]);
	u32 ib2 = entry->words[AIROHA_FOE_V1_IPV4_IB2_WORD];
	u32 data = entry->words[AIROHA_FOE_V1_IPV4_DATA_WORD];
	u8 src[ETH_ALEN], dest[ETH_ALEN];

	airoha_ppe_v1_debugfs_mac(entry, src, dest);
	seq_puts(m, " orig=");
	airoha_debugfs_ppe_print_tuple(m, &entry->words[1], &entry->words[2],
				       &src_port, &dest_port, false);
	seq_puts(m, " new=");
	airoha_debugfs_ppe_print_tuple(m, &entry->words[5], &entry->words[6],
				       &new_src_port, &new_dest_port, false);
	seq_printf(m, " eth=%pM->%pM etype=%04x vlan=%u,%u pppoe=%u",
		   src, dest,
		   airoha_ppe_v1_debugfs_l2_get(entry, 0, AIROHA_FOE_L2_ETYPE),
		   airoha_ppe_v1_debugfs_l2_get(entry, 0, AIROHA_FOE_L2_VLAN1),
		   airoha_ppe_v1_debugfs_l2_get(entry, 2, AIROHA_FOE_L2_VLAN2),
		   airoha_ppe_v1_debugfs_l2_get(entry, 4,
						AIROHA_FOE_L2_PPPOE_ID));
	seq_printf(m, " act_dp=%lu tsid=%lu ch=%lu fp=%lu fqos=%d qid=%lu",
		   FIELD_GET(AIROHA_FOE_V1_ACTDP, data),
		   FIELD_GET(AIROHA_FOE_V1_SHAPER_ID, data),
		   FIELD_GET(AIROHA_FOE_V1_CHANNEL, data),
		   FIELD_GET(AIROHA_FOE_V1_IB2_PSE_PORT, ib2),
		   !!(ib2 & AIROHA_FOE_V1_IB2_PSE_QOS),
		   FIELD_GET(AIROHA_FOE_V1_IB2_QID, ib2));
	seq_printf(m, " ib1=%08x ib2=%08x", entry->ib1, ib2);
}

static void airoha_ppe_v1_debugfs_print_ipv6(struct seq_file *m,
					     struct airoha_foe_entry *entry)
{
	u16 src_port = FIELD_GET(AIROHA_FOE_PORTS_SPORT, entry->words[9]);
	u16 dest_port = FIELD_GET(AIROHA_FOE_PORTS_DPORT, entry->words[9]);
	u32 ib2 = entry->words[AIROHA_FOE_V1_IPV6_IB2_WORD];
	u32 data = entry->words[AIROHA_FOE_V1_IPV6_DATA_WORD];
	u8 src[ETH_ALEN], dest[ETH_ALEN];

	airoha_ppe_v1_debugfs_mac(entry, src, dest);
	seq_puts(m, " orig=");
	airoha_debugfs_ppe_print_tuple(m, &entry->words[1], &entry->words[5],
				       &src_port, &dest_port, true);
	seq_printf(m, " eth=%pM->%pM etype=%04x vlan=%u,%u pppoe=%u",
		   src, dest,
		   airoha_ppe_v1_debugfs_l2_get(entry, 0, AIROHA_FOE_L2_ETYPE),
		   airoha_ppe_v1_debugfs_l2_get(entry, 0, AIROHA_FOE_L2_VLAN1),
		   airoha_ppe_v1_debugfs_l2_get(entry, 2, AIROHA_FOE_L2_VLAN2),
		   airoha_ppe_v1_debugfs_l2_get(entry, 4,
						AIROHA_FOE_L2_PPPOE_ID));
	seq_printf(m, " act_dp=%lu tsid=%lu ch=%lu fp=%lu fqos=%d qid=%lu",
		   FIELD_GET(AIROHA_FOE_V1_ACTDP, data),
		   FIELD_GET(AIROHA_FOE_V1_SHAPER_ID, data),
		   FIELD_GET(AIROHA_FOE_V1_CHANNEL, data),
		   FIELD_GET(AIROHA_FOE_V1_IB2_PSE_PORT, ib2),
		   !!(ib2 & AIROHA_FOE_V1_IB2_PSE_QOS),
		   FIELD_GET(AIROHA_FOE_V1_IB2_QID, ib2));
	seq_printf(m, " ib1=%08x ib2=%08x", entry->ib1, ib2);
}

static int airoha_ppe_v1_debugfs_foe_show(struct seq_file *m, bool bind_only)
{
	static const char *const ppe_type_str[] = {
		[PPE_PKT_TYPE_IPV4_HNAPT] = "IPv4 5T",
		[PPE_PKT_TYPE_IPV4_ROUTE] = "IPv4 3T",
		[PPE_PKT_TYPE_BRIDGE] = "L2B",
		[PPE_PKT_TYPE_IPV4_DSLITE] = "DS-LITE",
		[PPE_PKT_TYPE_IPV6_ROUTE_3T] = "IPv6 3T",
		[PPE_PKT_TYPE_IPV6_ROUTE_5T] = "IPv6 5T",
		[PPE_PKT_TYPE_IPV6_6RD] = "6RD",
	};
	static const char *const ppe_state_str[] = {
		[AIROHA_FOE_STATE_INVALID] = "INV",
		[AIROHA_FOE_STATE_UNBIND] = "UNB",
		[AIROHA_FOE_STATE_BIND] = "BND",
		[AIROHA_FOE_STATE_FIN] = "FIN",
	};
	struct airoha_ppe *ppe = m->private;
	u32 entries = ppe->eth->soc->ppe_dram_entries;
	u32 i;

	for (i = 0; i < entries; i++) {
		const char *type_str = "UNKNOWN";
		struct airoha_foe_entry entry;
		u32 state, type;

		if (airoha_ppe_debugfs_read_entry(ppe, i, &entry))
			continue;

		state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, entry.ib1);
		if (state == AIROHA_FOE_STATE_INVALID)
			continue;
		if (bind_only && state != AIROHA_FOE_STATE_BIND)
			continue;

		type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry.ib1);
		if (type < ARRAY_SIZE(ppe_type_str) && ppe_type_str[type])
			type_str = ppe_type_str[type];

		seq_printf(m, "%05x %s %7s", i,
			   ppe_state_str[state % ARRAY_SIZE(ppe_state_str)],
			   type_str);

		if (type == PPE_PKT_TYPE_IPV4_HNAPT ||
		    type == PPE_PKT_TYPE_IPV4_ROUTE)
			airoha_ppe_v1_debugfs_print_ipv4(m, &entry);
		else if (type == PPE_PKT_TYPE_IPV6_ROUTE_5T)
			airoha_ppe_v1_debugfs_print_ipv6(m, &entry);
		else
			seq_printf(m, " ib1=%08x", entry.ib1);

		seq_putc(m, '\n');
	}

	return 0;
}

static int airoha_ppe_v1_debugfs_foe_all_show(struct seq_file *m, void *private)
{
	return airoha_ppe_v1_debugfs_foe_show(m, false);
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_v1_debugfs_foe_all);

static int airoha_ppe_v1_debugfs_foe_bind_show(struct seq_file *m,
					       void *private)
{
	return airoha_ppe_v1_debugfs_foe_show(m, true);
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_v1_debugfs_foe_bind);

static int airoha_ppe_v1_debugfs_regs_show(struct seq_file *m, void *private)
{
	struct airoha_ppe *ppe = m->private;
	struct airoha_eth *eth = ppe->eth;
	struct airoha_flow_table_entry *flow;
	u32 flows = 0;

	spin_lock_bh(&ppe->v1.lock);
	list_for_each_entry(flow, &ppe->v1.flows, v1_list)
		flows++;
	spin_unlock_bh(&ppe->v1.lock);

	seq_printf(m, "armed=%u\n", READ_ONCE(ppe->v1.armed));
	seq_printf(m, "rx_multicast_skip=%u\n",
		   READ_ONCE(ppe->v1.rx_multicast_skip));
	seq_printf(m, "rx_keepalive=%u\n", READ_ONCE(ppe->v1.rx_keepalive));
	seq_printf(m, "l2_subflows=%u\n", READ_ONCE(ppe->v1.l2_subflows));
	seq_printf(m, "l2_subflow_full=%u\n",
		   READ_ONCE(ppe->v1.l2_subflow_full));
	seq_printf(m, "l2_lookups=%u\n", READ_ONCE(ppe->v1.l2_lookups));
	seq_printf(m, "l2_misses=%u\n", READ_ONCE(ppe->v1.l2_misses));
	seq_printf(m, "flows=%u\n", flows);
	seq_printf(m, "foe_dma=%pad\n", &ppe->foe_dma);
	seq_printf(m, "foe_entries=%u\n", eth->soc->ppe_dram_entries);
	seq_printf(m, "GLO_CFG=%08x\n", airoha_fe_rr(eth, REG_PPE_GLO_CFG(0)));
	seq_printf(m, "FLOW_CFG=%08x\n",
		   airoha_fe_rr(eth, REG_PPE_PPE_FLOW_CFG(0)));
	seq_printf(m, "IP_PROTO_CHK=%08x\n",
		   airoha_fe_rr(eth, REG_PPE_IP_PROTO_CHK(0)));
	seq_printf(m, "TB_CFG=%08x\n", airoha_fe_rr(eth, REG_PPE_TB_CFG(0)));
	seq_printf(m, "TB_BASE=%08x\n", airoha_fe_rr(eth, REG_PPE_TB_BASE(0)));
	seq_printf(m, "TB_USED=%08x\n", airoha_fe_rr(eth, REG_PPE_TB_USED(0)));
	seq_printf(m, "BIND_RATE=%08x\n",
		   airoha_fe_rr(eth, REG_PPE_BIND_RATE(0)));
	seq_printf(m, "KEEPALIVE=%08x\n",
		   airoha_fe_rr(eth, REG_PPE_KEEPALIVE(0)));
	seq_printf(m, "DFT_CPORT=%08x\n",
		   airoha_fe_rr(eth, REG_PPE_DFT_CPORT_BASE(0)));
	seq_printf(m, "GDM1_FWD_CFG=%08x\n",
		   airoha_fe_rr(eth, REG_GDM_FWD_CFG(1)));
	seq_printf(m, "GDM2_FWD_CFG=%08x\n",
		   airoha_fe_rr(eth, REG_GDM_FWD_CFG(2)));
	seq_printf(m, "VPM_TPID=%08x\n",
		   airoha_fe_rr(eth, REG_PPE_VPM_TPID(0)));
	seq_printf(m, "CACHE_CTL=%08x\n",
		   airoha_fe_rr(eth, REG_EN751221_PPE_CACHE_CTL));
	seq_printf(m, "CACHE_GATE=%08x\n",
		   airoha_fe_rr(eth, REG_EN751221_PPE_CAH_GATE));

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_v1_debugfs_regs);

int airoha_ppe_debugfs_init(struct airoha_ppe *ppe)
{
	bool v1 = ppe->eth->soc->foe_format == AIROHA_FOE_FORMAT_V1;

	ppe->debugfs_dir = debugfs_create_dir("ppe", NULL);
	debugfs_create_file("entries", 0444, ppe->debugfs_dir, ppe,
			    v1 ? &airoha_ppe_v1_debugfs_foe_all_fops
			       : &airoha_ppe_debugfs_foe_all_fops);
	debugfs_create_file("bind", 0444, ppe->debugfs_dir, ppe,
			    v1 ? &airoha_ppe_v1_debugfs_foe_bind_fops
			       : &airoha_ppe_debugfs_foe_bind_fops);
	if (v1)
		debugfs_create_file("regs", 0444, ppe->debugfs_dir, ppe,
				    &airoha_ppe_v1_debugfs_regs_fops);

	return 0;
}
