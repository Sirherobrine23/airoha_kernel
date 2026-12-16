// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 */

#include <linux/slab.h>

#include "airoha_eth.h"
#include "airoha_regs.h"

static const char *const airoha_ppe_debugfs_type_str[] = {
	[PPE_PKT_TYPE_IPV4_HNAPT] = "IPv4 5T",
	[PPE_PKT_TYPE_IPV4_ROUTE] = "IPv4 3T",
	[PPE_PKT_TYPE_BRIDGE] = "L2B",
	[PPE_PKT_TYPE_IPV4_DSLITE] = "DS-LITE",
	[PPE_PKT_TYPE_IPV6_ROUTE_3T] = "IPv6 3T",
	[PPE_PKT_TYPE_IPV6_ROUTE_5T] = "IPv6 5T",
	[PPE_PKT_TYPE_IPV6_6RD] = "6RD",
};

static const char *const airoha_ppe_debugfs_state_str[] = {
	[AIROHA_FOE_STATE_INVALID] = "INV",
	[AIROHA_FOE_STATE_UNBIND] = "UNB",
	[AIROHA_FOE_STATE_BIND] = "BND",
	[AIROHA_FOE_STATE_FIN] = "FIN",
};

static const char *airoha_ppe_debugfs_type_name(u32 type)
{
	if (type < ARRAY_SIZE(airoha_ppe_debugfs_type_str) &&
	    airoha_ppe_debugfs_type_str[type])
		return airoha_ppe_debugfs_type_str[type];

	return "UNKNOWN";
}

static const char *airoha_ppe_debugfs_state_name(u32 state)
{
	if (state < ARRAY_SIZE(airoha_ppe_debugfs_state_str) &&
	    airoha_ppe_debugfs_state_str[state])
		return airoha_ppe_debugfs_state_str[state];

	return "???";
}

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
	struct airoha_ppe *ppe = m->private;
	u32 ppe_num_entries = airoha_ppe_get_total_num_entries(ppe);
	u32 i;

	for (i = 0; i < ppe_num_entries; i++) {
		void *src_addr = NULL, *dest_addr = NULL;
		u16 *src_port = NULL, *dest_port = NULL;
		struct airoha_foe_mac_info_common *l2;
		unsigned char h_source[ETH_ALEN] = {};
		struct airoha_foe_stats64 stats = {};
		unsigned char h_dest[ETH_ALEN];
		struct airoha_foe_entry entry, *hwe = &entry;
		u32 type, state, ib2, data;
		bool ipv6 = false;

		if (airoha_ppe_debugfs_read_entry(ppe, i, hwe))
			continue;

		state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hwe->ib1);
		if (!state)
			continue;

		if (bind && state != AIROHA_FOE_STATE_BIND)
			continue;

		type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
		seq_printf(m, "%05x %s %7s", i,
			   airoha_ppe_debugfs_state_name(state),
			   airoha_ppe_debugfs_type_name(type));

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
			data = airoha_foe_ipv6_data(ppe->eth, hwe);
			ib2 = airoha_foe_ipv6_ib2(ppe->eth, hwe);
			l2 = airoha_foe_ipv6_l2(ppe->eth, hwe);
			if (airoha_is_7523(ppe->eth))
				*((__be16 *)&h_source[4]) =
					cpu_to_be16(hwe->ipv6.v2.src_mac_lo);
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

static int airoha_ppe_debugfs_foe_raw_show(struct seq_file *m, void *private)
{
	struct airoha_ppe *ppe = m->private;
	u32 entries = airoha_ppe_get_total_num_entries(ppe);
	u32 i;

	for (i = 0; i < entries; i++) {
		struct airoha_foe_entry raw;
		u32 *words = raw.words;
		bool nonzero = false;
		size_t j;
		int err;

		err = airoha_ppe_debugfs_read_entry(ppe, i, &raw);
		if (err) {
			seq_printf(m, "%05x: read_error=%d\n", i, err);
			continue;
		}

		for (j = 0; j < AIROHA_FOE_ENTRY_WORDS; j++) {
			if (words[j]) {
				nonzero = true;
				break;
			}
		}
		if (!nonzero)
			continue;

		seq_printf(m, "%05x:", i);
		for (j = 0; j < AIROHA_FOE_ENTRY_WORDS; j++)
			seq_printf(m, " %08x", words[j]);
		seq_putc(m, '\n');
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_debugfs_foe_raw);

static int airoha_ppe_debugfs_flows_show(struct seq_file *m, void *private)
{
	struct airoha_ppe_flow_snapshot *snapshot;
	struct airoha_ppe *ppe = m->private;
	u32 count, i;
	int err;

	err = airoha_ppe_debugfs_get_flows(ppe, &snapshot, &count);
	if (err)
		return err;

	for (i = 0; i < count; i++) {
		const struct airoha_foe_entry *entry = &snapshot[i].data;
		u32 type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1);
		u32 state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, entry->ib1);
		u32 ib2, data;

		seq_printf(m, "cookie=%lx hash=%04x %s %s flow_type=%u",
			   snapshot[i].cookie, snapshot[i].hash,
			   airoha_ppe_debugfs_state_name(state),
			   airoha_ppe_debugfs_type_name(type), snapshot[i].type);

		if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
			ib2 = airoha_foe_ipv6_ib2(ppe->eth, entry);
			data = airoha_foe_ipv6_data(ppe->eth, entry);
		} else if (type == PPE_PKT_TYPE_BRIDGE) {
			ib2 = entry->bridge.ib2;
			data = entry->bridge.data;
		} else {
			ib2 = entry->ipv4.ib2;
			data = entry->ipv4.data;
		}
		seq_printf(m, " ib1=%08x ib2=%08x data=%08x",
			   entry->ib1, ib2, data);
		seq_printf(m, " fp=%lu fqos=%u fast=%u nbq=%lu ch=%lu qid=%lu\n",
			   FIELD_GET(AIROHA_FOE_IB2_PSE_PORT, ib2),
			   !!(ib2 & AIROHA_FOE_IB2_PSE_QOS),
			   !!(ib2 & AIROHA_FOE_IB2_FAST_PATH),
			   FIELD_GET(AIROHA_FOE_IB2_NBQ, ib2),
			   FIELD_GET(AIROHA_FOE_CHANNEL, data),
			   FIELD_GET(AIROHA_FOE_QID, data));
	}

	kvfree(snapshot);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_debugfs_flows);

static int airoha_ppe_debugfs_regs_show(struct seq_file *m, void *private)
{
	static const struct {
		const char *name;
		u32 reg;
	} regs[] = {
		{ "GLO_CFG", REG_PPE_GLO_CFG(0) },
		{ "FLOW_CFG", REG_PPE_PPE_FLOW_CFG(0) },
		{ "IP_PROTO_CHK", REG_PPE_IP_PROTO_CHK(0) },
		{ "TB_CFG", REG_PPE_TB_CFG(0) },
		{ "TB_BASE", REG_PPE_TB_BASE(0) },
		{ "TB_USED", REG_PPE_TB_USED(0) },
		{ "BIND_RATE", REG_PPE_BIND_RATE(0) },
		{ "BIND_LIMIT0", REG_PPE_BIND_LIMIT0(0) },
		{ "BIND_LIMIT1", REG_PPE_BIND_LIMIT1(0) },
		{ "KEEPALIVE", REG_PPE_KEEPALIVE(0) },
		{ "UNBIND_AGE", REG_PPE_UNBIND_AGE(0) },
		{ "BND_AGE0", REG_PPE_BND_AGE0(0) },
		{ "BND_AGE1", REG_PPE_BND_AGE1(0) },
		{ "HASH_SEED", REG_PPE_HASH_SEED(0) },
		{ "DFT_CPORT", REG_PPE_DFT_CPORT_BASE(0) },
		{ "TB_HASH_CFG", REG_PPE_TB_HASH_CFG(0) },
		{ "VPM_TPID", REG_PPE_VPM_TPID(0) },
		{ "RAM_CTRL", REG_PPE_RAM_CTRL(0) },
	};
	struct airoha_ppe *ppe = m->private;
	struct airoha_eth *eth = ppe->eth;
	unsigned int i, j;

	seq_printf(m, "flows=%d\n", atomic_read(&eth->flow_table.nelems));
	seq_printf(m, "offload_setup_done=%u\n",
		   READ_ONCE(ppe->offload_setup_done));
	seq_printf(m, "foe_cpu=%p\n", ppe->foe);
	seq_printf(m, "foe_dma=%pad\n", &ppe->foe_dma);
	seq_printf(m, "foe_entries=%u\n", airoha_ppe_get_total_num_entries(ppe));
	seq_printf(m, "ppe_count=%u\n", eth->soc->num_ppe);
	seq_printf(m, "sram_entries_per_ppe=%u\n",
		   eth->soc->ppe_sram_entries);
	seq_printf(m, "dram_entries=%u\n", eth->soc->ppe_dram_entries);

	for (i = 0; i < eth->soc->num_ppe; i++) {
		u32 offset = REG_PPE_GLO_CFG(i) - REG_PPE_GLO_CFG(0);

		seq_printf(m, "[ppe%u]\n", i);
		for (j = 0; j < ARRAY_SIZE(regs); j++)
			seq_printf(m, "%s=%08x\n", regs[j].name,
				   airoha_fe_rr(eth, regs[j].reg + offset));
	}
	for (i = 1; i <= eth->soc->max_gdm_ports; i++)
		seq_printf(m, "GDM%u_FWD_CFG=%08x\n", i,
			   airoha_fe_rr(eth, REG_GDM_FWD_CFG(i)));

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_debugfs_regs);

int airoha_ppe_debugfs_init(struct airoha_ppe *ppe)
{
	struct dentry *dir;

	dir = debugfs_create_dir("ppe", NULL);
	if (IS_ERR(dir))
		return PTR_ERR(dir);

	ppe->debugfs_dir = dir;
	debugfs_create_file("entries", 0444, dir, ppe,
			    &airoha_ppe_debugfs_foe_all_fops);
	debugfs_create_file("bind", 0444, dir, ppe,
			    &airoha_ppe_debugfs_foe_bind_fops);
	debugfs_create_file("raw", 0444, dir, ppe,
			    &airoha_ppe_debugfs_foe_raw_fops);
	debugfs_create_file("flows", 0444, dir, ppe,
			    &airoha_ppe_debugfs_flows_fops);
	debugfs_create_file("regs", 0444, dir, ppe,
			    &airoha_ppe_debugfs_regs_fops);

	return 0;
}
