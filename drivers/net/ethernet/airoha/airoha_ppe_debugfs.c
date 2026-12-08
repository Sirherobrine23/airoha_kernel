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

static const char *const airoha_ppe_debugfs_state_short[] = {
	[AIROHA_FOE_STATE_INVALID] = "INV",
	[AIROHA_FOE_STATE_UNBIND] = "UNB",
	[AIROHA_FOE_STATE_BIND] = "BND",
	[AIROHA_FOE_STATE_FIN] = "FIN",
};

static const char *const airoha_ppe_debugfs_state_long[] = {
	[AIROHA_FOE_STATE_INVALID] = "Invalid",
	[AIROHA_FOE_STATE_UNBIND] = "Unbind",
	[AIROHA_FOE_STATE_BIND] = "Bind",
	[AIROHA_FOE_STATE_FIN] = "FIN",
};

static const char *airoha_ppe_debugfs_type_name(u32 type)
{
	if (type < ARRAY_SIZE(airoha_ppe_debugfs_type_str) &&
	    airoha_ppe_debugfs_type_str[type])
		return airoha_ppe_debugfs_type_str[type];

	return "UNKNOWN";
}

static const char *airoha_ppe_debugfs_state_name(u32 state, bool short_name)
{
	const char *const *names = short_name ? airoha_ppe_debugfs_state_short :
					       airoha_ppe_debugfs_state_long;

	if (state < ARRAY_SIZE(airoha_ppe_debugfs_state_short) && names[state])
		return names[state];

	return "???";
}

static void airoha_debugfs_ppe_print_tuple(struct seq_file *m,
					   const void *src_addr,
					   const void *dest_addr,
					   const u16 *src_port,
					   const u16 *dest_port,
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

static void airoha_debugfs_ppe_print_tuple_json(struct seq_file *m,
					   const char *prefix,
					   const void *src_addr,
					   const void *dest_addr,
					   const u16 *src_port,
					   const u16 *dest_port,
					   bool ipv6)
{
	__be32 n_addr[IPV6_ADDR_WORDS];

	if (ipv6) {
		ipv6_addr_cpu_to_be32(n_addr, src_addr);
		seq_printf(m, "\"%s_src\":\"%pI6\",", prefix, n_addr);
		ipv6_addr_cpu_to_be32(n_addr, dest_addr);
		seq_printf(m, "\"%s_dest\":\"%pI6\"", prefix, n_addr);
	} else {
		seq_printf(m, "\"%s_src\":\"%pI4h\",", prefix, src_addr);
		seq_printf(m, "\"%s_dest\":\"%pI4h\"", prefix, dest_addr);
	}

	if (src_port)
		seq_printf(m, ",\"%s_src_port\":%d", prefix, *src_port);
	if (dest_port)
		seq_printf(m, ",\"%s_dest_port\":%d", prefix, *dest_port);
}

static int airoha_ppe_debugfs_foe_json_show(struct seq_file *m, void *private)
{
	struct airoha_ppe *ppe = m->private;
	u32 ppe_num_entries = airoha_ppe_get_total_num_entries(ppe);
	bool first_entry = true;
	int i;

	seq_puts(m, "[\n");

	for (i = 0; i < ppe_num_entries; i++) {
		const char *state_str, *type_str = "UNKNOWN";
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

		state_str = airoha_ppe_debugfs_state_name(state, false);
		type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
		type_str = airoha_ppe_debugfs_type_name(type);

		if (!first_entry)
			seq_puts(m, ",\n");
		first_entry = false;

		seq_printf(m, "  {\"index\":%d,\"state\":\"%s\",\"type\":\"%s\"",
			   i, state_str, type_str);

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
			seq_puts(m, ",");
			airoha_debugfs_ppe_print_tuple_json(m, "orig", src_addr, dest_addr,
							    src_port, dest_port, ipv6);
		}

		switch (type) {
		case PPE_PKT_TYPE_IPV4_HNAPT:
		case PPE_PKT_TYPE_IPV4_DSLITE:
			src_port = &hwe->ipv4.new_tuple.src_port;
			dest_port = &hwe->ipv4.new_tuple.dest_port;
			fallthrough;
		case PPE_PKT_TYPE_IPV4_ROUTE:
			src_addr = &hwe->ipv4.new_tuple.src_ip;
			dest_addr = &hwe->ipv4.new_tuple.dest_ip;
			seq_puts(m, ",");
			airoha_debugfs_ppe_print_tuple_json(m, "new", src_addr, dest_addr,
							    src_port, dest_port, ipv6);
			break;
		default:
			break;
		}

		if (type == PPE_PKT_TYPE_BRIDGE) {
			data = hwe->bridge.data;
			ib2 = hwe->bridge.ib2;
			l2 = &hwe->bridge.l2.common;
			*((__be16 *)&h_source[4]) = cpu_to_be16(hwe->bridge.l2.src_mac_lo);
		} else if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
			data = hwe->ipv6.data;
			ib2 = hwe->ipv6.ib2;
			l2 = &hwe->ipv6.l2;
			*((__be16 *)&h_source[4]) = 0;
		} else {
			data = hwe->ipv4.data;
			ib2 = hwe->ipv4.ib2;
			l2 = &hwe->ipv4.l2.common;
			*((__be16 *)&h_source[4]) = cpu_to_be16(hwe->ipv4.l2.src_mac_lo);
		}

		airoha_ppe_foe_entry_get_stats(ppe, i, &stats);

		*((__be32 *)h_dest) = cpu_to_be32(l2->dest_mac_hi);
		*((__be16 *)&h_dest[4]) = cpu_to_be16(l2->dest_mac_lo);
		*((__be32 *)h_source) = cpu_to_be32(l2->src_mac_hi);

		seq_printf(m, ",\"eth_src\":\"%pM\",\"eth_dest\":\"%pM\",\"etype\":\"0x%04x\",\"data\":\"0x%08x\","
			      "\"vlan1\":%d,\"vlan2\":%d,\"ib1\":\"0x%08x\",\"ib2\":\"0x%08x\","
			      "\"packets\":%llu,\"bytes\":%llu}",
			   h_source, h_dest, l2->etype, data,
			   l2->vlan1, l2->vlan2, hwe->ib1, ib2,
			   stats.packets, stats.bytes);
	}

	seq_puts(m, "\n]\n");
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_debugfs_foe_json);

static int airoha_ppe_debugfs_foe_show(struct seq_file *m, void *private,
				       bool bind)
{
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

		state_str = airoha_ppe_debugfs_state_name(state, true);
		type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
		type_str = airoha_ppe_debugfs_type_name(type);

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

		if (type == PPE_PKT_TYPE_BRIDGE) {
			data = hwe->bridge.data;
			ib2 = hwe->bridge.ib2;
			l2 = &hwe->bridge.l2.common;
			*((__be16 *)&h_source[4]) = cpu_to_be16(hwe->bridge.l2.src_mac_lo);
		} else if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
			data = hwe->ipv6.data;
			ib2 = hwe->ipv6.ib2;
			l2 = &hwe->ipv6.l2;
			*((__be16 *)&h_source[4]) = 0;
		} else {
			data = hwe->ipv4.data;
			ib2 = hwe->ipv4.ib2;
			l2 = &hwe->ipv4.l2.common;
			*((__be16 *)&h_source[4]) = cpu_to_be16(hwe->ipv4.l2.src_mac_lo);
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
					  const struct airoha_foe_entry *entry)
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
	seq_printf(m,
		   " eth=%pM->%pM etype=%04x vlan=%u,%u pppoe=%u",
		   src, dest,
		   airoha_ppe_v1_debugfs_l2_get(entry, 0, AIROHA_FOE_L2_ETYPE),
		   airoha_ppe_v1_debugfs_l2_get(entry, 0, AIROHA_FOE_L2_VLAN1),
		   airoha_ppe_v1_debugfs_l2_get(entry, 2, AIROHA_FOE_L2_VLAN2),
		   airoha_ppe_v1_debugfs_l2_get(entry, 4, AIROHA_FOE_L2_PPPOE_ID));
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
					  const struct airoha_foe_entry *entry)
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
	seq_printf(m,
		   " eth=%pM->%pM etype=%04x vlan=%u,%u pppoe=%u",
		   src, dest,
		   airoha_ppe_v1_debugfs_l2_get(entry, 0, AIROHA_FOE_L2_ETYPE),
		   airoha_ppe_v1_debugfs_l2_get(entry, 0, AIROHA_FOE_L2_VLAN1),
		   airoha_ppe_v1_debugfs_l2_get(entry, 2, AIROHA_FOE_L2_VLAN2),
		   airoha_ppe_v1_debugfs_l2_get(entry, 4, AIROHA_FOE_L2_PPPOE_ID));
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
	struct airoha_ppe *ppe = m->private;
	u32 entries = ppe->eth->soc->ppe_dram_entries;
	u32 i;

	for (i = 0; i < entries; i++) {
		struct airoha_foe_entry entry;
		u32 state, type;

		spin_lock_bh(&ppe->v1.lock);
		airoha_ppe_v1_read_entry(ppe, i, &entry);
		spin_unlock_bh(&ppe->v1.lock);
		state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, entry.ib1);
		if (state == AIROHA_FOE_STATE_INVALID)
			continue;
		if (bind_only && state != AIROHA_FOE_STATE_BIND)
			continue;

		type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry.ib1);
		seq_printf(m, "%05x %s %7s", i,
			   airoha_ppe_debugfs_state_name(state, true),
			   airoha_ppe_debugfs_type_name(type));

		if (type == PPE_PKT_TYPE_IPV4_HNAPT ||
		    type == PPE_PKT_TYPE_IPV4_ROUTE)
			airoha_ppe_v1_debugfs_print_ipv4(m, &entry);
		else if (type == PPE_PKT_TYPE_IPV6_ROUTE_5T)
			airoha_ppe_v1_debugfs_print_ipv6(m, &entry);
		else
			seq_printf(m, " ib1=%08x", entry.ib1);

		seq_printf(m, " hw_ib1=%08x\n", entry.ib1);
	}

	return 0;
}

static int airoha_ppe_v1_debugfs_foe_all_show(struct seq_file *m, void *private)
{
	return airoha_ppe_v1_debugfs_foe_show(m, false);
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_v1_debugfs_foe_all);

static int airoha_ppe_v1_debugfs_foe_bind_show(struct seq_file *m, void *private)
{
	return airoha_ppe_v1_debugfs_foe_show(m, true);
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_v1_debugfs_foe_bind);

static int airoha_ppe_debugfs_foe_raw_show(struct seq_file *m, void *private)
{
	struct airoha_ppe *ppe = m->private;
	struct airoha_eth *eth = ppe->eth;
	u32 entries = eth->soc->foe_format == AIROHA_FOE_FORMAT_V1 ?
		      eth->soc->ppe_dram_entries :
		      airoha_ppe_get_total_num_entries(ppe);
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
			   airoha_ppe_debugfs_state_name(state, true),
			   airoha_ppe_debugfs_type_name(type), snapshot[i].type);

		if (type == PPE_PKT_TYPE_IPV4_HNAPT ||
		    type == PPE_PKT_TYPE_IPV4_ROUTE) {
			const struct airoha_foe_ipv4 *v4 = &entry->ipv4;
			bool ports = type == PPE_PKT_TYPE_IPV4_HNAPT;

			seq_puts(m, " orig=");
			airoha_debugfs_ppe_print_tuple(m, &v4->orig_tuple.src_ip,
						       &v4->orig_tuple.dest_ip,
						       ports ? &v4->orig_tuple.src_port : NULL,
						       ports ? &v4->orig_tuple.dest_port : NULL,
						       false);
			seq_puts(m, " new=");
			airoha_debugfs_ppe_print_tuple(m, &v4->new_tuple.src_ip,
						       &v4->new_tuple.dest_ip,
						       ports ? &v4->new_tuple.src_port : NULL,
						       ports ? &v4->new_tuple.dest_port : NULL,
						       false);
		} else if (type == PPE_PKT_TYPE_IPV6_ROUTE_3T ||
			   type == PPE_PKT_TYPE_IPV6_ROUTE_5T) {
			const struct airoha_foe_ipv6 *v6 = &entry->ipv6;
			bool ports = type == PPE_PKT_TYPE_IPV6_ROUTE_5T;

			seq_puts(m, " orig=");
			airoha_debugfs_ppe_print_tuple(m, v6->src_ip, v6->dest_ip,
						       ports ? &v6->src_port : NULL,
						       ports ? &v6->dest_port : NULL, true);
		}

		if (type == PPE_PKT_TYPE_BRIDGE) {
			ib2 = entry->bridge.ib2;
			data = entry->bridge.data;
		} else if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
			ib2 = entry->ipv6.ib2;
			data = entry->ipv6.data;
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
	seq_printf(m, "offload_setup_done=%u\n", READ_ONCE(ppe->offload_setup_done));
	seq_printf(m, "foe_cpu=%p\n", ppe->foe);
	seq_printf(m, "foe_dma=%pad\n", &ppe->foe_dma);
	seq_printf(m, "foe_entries=%u\n", airoha_ppe_get_total_num_entries(ppe));
	seq_printf(m, "ppe_count=%u\n", eth->soc->num_ppe);
	seq_printf(m, "sram_entries_per_ppe=%u\n", eth->soc->ppe_sram_entries);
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

static int airoha_ppe_v1_debugfs_flows_show(struct seq_file *m, void *private)
{
	struct airoha_ppe *ppe = m->private;
	struct airoha_flow_table_entry *flow;
	struct {
		struct airoha_foe_entry data;
		struct airoha_ppe_vlan_path path;
		struct airoha_ppe_v1_flow_diag diag;
		bool dead;
		unsigned long cookie;
		u32 hash;
	} *snapshot;
	u32 count = 0, n = 0, i;

	spin_lock_bh(&ppe->v1.lock);
	list_for_each_entry(flow, &ppe->v1.flows, v1_list)
		count++;
	spin_unlock_bh(&ppe->v1.lock);

	if (!count)
		return 0;

	snapshot = kcalloc(count, sizeof(*snapshot), GFP_KERNEL);
	if (!snapshot)
		return -ENOMEM;

	spin_lock_bh(&ppe->v1.lock);
	list_for_each_entry(flow, &ppe->v1.flows, v1_list) {
		if (n == count)
			break;
		snapshot[n].data = flow->data;
		snapshot[n].path = flow->vlan_path;
		snapshot[n].diag = flow->v1_diag;
		snapshot[n].dead = flow->v1_dead;
		snapshot[n].cookie = flow->cookie;
		snapshot[n].hash = flow->hash;
		n++;
	}
	spin_unlock_bh(&ppe->v1.lock);

	for (i = 0; i < n; i++) {
		const struct airoha_ppe_vlan_path *path = &snapshot[i].path;
		const struct airoha_ppe_v1_flow_diag *d = &snapshot[i].diag;
		u32 type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE,
				     snapshot[i].data.ib1);

		seq_printf(m, "cookie=%lx hash=%04x", snapshot[i].cookie,
			   snapshot[i].hash);
		if (type == PPE_PKT_TYPE_IPV6_ROUTE_5T)
			airoha_ppe_v1_debugfs_print_ipv6(m, &snapshot[i].data);
		else
			airoha_ppe_v1_debugfs_print_ipv4(m, &snapshot[i].data);
		seq_printf(m, " in_xpon=%u out_xpon=%u pop=%u tagged=%u match=%04x/%04x gem=%u dead=%u",
			   path->ingress_xpon, path->egress_xpon, path->logical_vlan_pop,
			   path->match_tagged, path->match_tci, path->match_mask,
			   path->ingress_gem, snapshot[i].dead);
		seq_printf(m, " hits=%u vlan_reject=%u slot_busy=%u prep_fail=%u binds=%u",
			   d->tuple_hits, d->vlan_rejects, d->slot_busy,
			   d->prepare_failed, d->binds);
		seq_printf(m, " rx_hash=%04x rx_reason=%02x rx_gem=%u rx_tags=%d rx_tpid=%04x rx_tci=%04x",
			   d->hash, d->reason, d->gem, d->tags,
			   ntohs(d->tpid), d->tci);
		seq_putc(m, '\n');
	}

	kfree(snapshot);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_v1_debugfs_flows);

static int airoha_ppe_v1_debugfs_regs_show(struct seq_file *m, void *private)
{
	struct airoha_ppe *ppe = m->private;
	struct airoha_eth *eth = ppe->eth;
	struct airoha_flow_table_entry *flow;
	u32 flows = 0;
	int dir, i;

	spin_lock_bh(&ppe->v1.lock);
	list_for_each_entry(flow, &ppe->v1.flows, v1_list)
		flows++;
	spin_unlock_bh(&ppe->v1.lock);

	seq_printf(m, "armed=%u\n", READ_ONCE(ppe->v1.armed));
	seq_printf(m, "rx_multicast_skip=%u\n",
		   READ_ONCE(ppe->v1.rx_multicast_skip));
	seq_printf(m, "rx_keepalive=%u\n", READ_ONCE(ppe->v1.rx_keepalive));
	seq_printf(m, "rx_gem_changed=%u\n", READ_ONCE(ppe->v1.rx_gem_changed));
	seq_printf(m, "l2_subflows=%u\n", READ_ONCE(ppe->v1.l2_subflows));
	seq_printf(m, "l2_subflow_full=%u\n",
		   READ_ONCE(ppe->v1.l2_subflow_full));
	seq_printf(m, "l2_lookups=%u\n", READ_ONCE(ppe->v1.l2_lookups));
	seq_printf(m, "l2_misses=%u\n", READ_ONCE(ppe->v1.l2_misses));
	seq_printf(m, "diag_enabled=%u\n", READ_ONCE(ppe->v1.diag_enabled));
	for (dir = 0; dir < ARRAY_SIZE(ppe->v1.rx_reason); dir++) {
		const char *name = dir ? "gem" : "no_gem";

		seq_printf(m, "rx_%s_bad_hash=%u\n", name,
			   (u32)atomic_read(&ppe->v1.rx_bad_hash[dir]));
		for (i = 0; i < ARRAY_SIZE(ppe->v1.rx_reason[dir]); i++) {
			u32 value = atomic_read(&ppe->v1.rx_reason[dir][i]);

			if (value)
				seq_printf(m, "rx_%s_reason_%02x=%u\n", name, i, value);
		}
	}
	seq_printf(m, "pop_bad_dev=%u\n", (u32)atomic_read(&ppe->v1.pop_bad_dev));
	seq_printf(m, "pop_no_vlan=%u\n", (u32)atomic_read(&ppe->v1.pop_no_vlan));
	seq_printf(m, "pop_no_service=%u\n", (u32)atomic_read(&ppe->v1.pop_no_service));
	seq_printf(m, "pop_treatment=%u\n", (u32)atomic_read(&ppe->v1.pop_treatment));
	seq_printf(m, "flows=%u\n", flows);
	seq_printf(m, "foe_cpu=%px\n", ppe->foe);
	seq_printf(m, "foe_dma=%pad\n", &ppe->foe_dma);
	seq_printf(m, "foe_entries=%u\n", eth->soc->ppe_dram_entries);
	seq_printf(m, "GLO_CFG=%08x\n", airoha_fe_rr(eth, REG_PPE_GLO_CFG(0)));
	seq_printf(m, "FLOW_CFG=%08x\n", airoha_fe_rr(eth, REG_PPE_PPE_FLOW_CFG(0)));
	seq_printf(m, "IP_PROTO_CHK=%08x\n", airoha_fe_rr(eth, REG_PPE_IP_PROTO_CHK(0)));
	seq_printf(m, "TB_CFG=%08x\n", airoha_fe_rr(eth, REG_PPE_TB_CFG(0)));
	seq_printf(m, "TB_BASE=%08x\n", airoha_fe_rr(eth, REG_PPE_TB_BASE(0)));
	seq_printf(m, "TB_USED=%08x\n", airoha_fe_rr(eth, REG_PPE_TB_USED(0)));
	seq_printf(m, "BIND_RATE=%08x\n", airoha_fe_rr(eth, REG_PPE_BIND_RATE(0)));
	seq_printf(m, "BIND_LIMIT0=%08x\n", airoha_fe_rr(eth, REG_PPE_BIND_LIMIT0(0)));
	seq_printf(m, "BIND_LIMIT1=%08x\n", airoha_fe_rr(eth, REG_PPE_BIND_LIMIT1(0)));
	seq_printf(m, "KEEPALIVE=%08x\n", airoha_fe_rr(eth, REG_PPE_KEEPALIVE(0)));
	seq_printf(m, "UNBIND_AGE=%08x\n", airoha_fe_rr(eth, REG_PPE_UNBIND_AGE(0)));
	seq_printf(m, "BND_AGE0=%08x\n", airoha_fe_rr(eth, REG_PPE_BND_AGE0(0)));
	seq_printf(m, "BND_AGE1=%08x\n", airoha_fe_rr(eth, REG_PPE_BND_AGE1(0)));
	seq_printf(m, "HASH_SEED=%08x\n", airoha_fe_rr(eth, REG_PPE_HASH_SEED(0)));
	seq_printf(m, "DFT_CPORT=%08x\n", airoha_fe_rr(eth, REG_PPE_DFT_CPORT_BASE(0)));
	seq_printf(m, "GDM1_FWD_CFG=%08x\n", airoha_fe_rr(eth, REG_GDM_FWD_CFG(1)));
	seq_printf(m, "GDM2_FWD_CFG=%08x\n", airoha_fe_rr(eth, REG_GDM_FWD_CFG(2)));
	seq_printf(m, "VPM_TPID=%08x\n", airoha_fe_rr(eth, REG_PPE_VPM_TPID(0)));
	seq_printf(m, "CACHE_CTL=%08x\n", airoha_fe_rr(eth, REG_EN751221_PPE_CACHE_CTL));
	seq_printf(m, "CACHE_GATE=%08x\n", airoha_fe_rr(eth, REG_EN751221_PPE_CAH_GATE));

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_v1_debugfs_regs);

static int airoha_ppe_v1_debugfs_foe_json_show(struct seq_file *m, void *private)
{
	struct airoha_ppe *ppe = m->private;
	u32 entries = ppe->eth->soc->ppe_dram_entries;
	bool first = true;
	u32 i;

	seq_puts(m, "[\n");
	for (i = 0; i < entries; i++) {
		struct airoha_foe_entry entry;
		u32 state, type, ib2;

		spin_lock_bh(&ppe->v1.lock);
		airoha_ppe_v1_read_entry(ppe, i, &entry);
		spin_unlock_bh(&ppe->v1.lock);
		state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, entry.ib1);
		if (state == AIROHA_FOE_STATE_INVALID)
			continue;

		type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry.ib1);
		if (!first)
			seq_puts(m, ",\n");
		first = false;

		seq_printf(m,
			   "  {\"index\":%u,\"state\":\"%s\",\"type\":\"%s\",\"ib1\":\"0x%08x\"",
			   i, airoha_ppe_debugfs_state_name(state, true),
			   airoha_ppe_debugfs_type_name(type), entry.ib1);

		if (type == PPE_PKT_TYPE_IPV4_HNAPT ||
		    type == PPE_PKT_TYPE_IPV4_ROUTE) {
			u16 src_port = FIELD_GET(AIROHA_FOE_PORTS_SPORT,
						 entry.words[3]);
			u16 dest_port = FIELD_GET(AIROHA_FOE_PORTS_DPORT,
						  entry.words[3]);
			u16 new_src_port = FIELD_GET(AIROHA_FOE_PORTS_SPORT,
						     entry.words[7]);
			u16 new_dest_port = FIELD_GET(AIROHA_FOE_PORTS_DPORT,
						      entry.words[7]);

			seq_putc(m, ',');
			airoha_debugfs_ppe_print_tuple_json(
				m, "orig", &entry.words[1], &entry.words[2],
				&src_port, &dest_port, false);
			seq_putc(m, ',');
			airoha_debugfs_ppe_print_tuple_json(
				m, "new", &entry.words[5], &entry.words[6],
				&new_src_port, &new_dest_port, false);
			ib2 = entry.words[AIROHA_FOE_V1_IPV4_IB2_WORD];
			seq_printf(m, ",\"ib2\":\"0x%08x\"", ib2);
		} else if (type == PPE_PKT_TYPE_IPV6_ROUTE_5T) {
			u16 src_port = FIELD_GET(AIROHA_FOE_PORTS_SPORT,
						 entry.words[9]);
			u16 dest_port = FIELD_GET(AIROHA_FOE_PORTS_DPORT,
						  entry.words[9]);

			seq_putc(m, ',');
			airoha_debugfs_ppe_print_tuple_json(
				m, "orig", &entry.words[1], &entry.words[5],
				&src_port, &dest_port, true);
			ib2 = entry.words[AIROHA_FOE_V1_IPV6_IB2_WORD];
			seq_printf(m, ",\"ib2\":\"0x%08x\"", ib2);
		}

		seq_putc(m, '}');
	}
	seq_puts(m, "\n]\n");

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_v1_debugfs_foe_json);

static int airoha_ppe_debugfs_whnat_show(struct seq_file *m, void *private)
{
	struct airoha_ppe *ppe = m->private;
	int i;

	seq_printf(m, "supported=%u\n", airoha_whnat_supported(ppe->eth));
	seq_printf(m, "active=%u\n", airoha_whnat_active());
	seq_printf(m, "wed_users=%d\n", atomic_read(&ppe->whnat.wed_users));
	seq_printf(m, "handed=%u\n", (u32)atomic_read(&ppe->whnat.handed));
	seq_printf(m, "completed=%u\n", (u32)atomic_read(&ppe->whnat.completed));
	seq_printf(m, "returned=%u\n", (u32)atomic_read(&ppe->whnat.returned));
	seq_printf(m, "downstream=%u\n",
		   (u32)atomic_read(&ppe->whnat.downstream));
	seq_printf(m, "tx_direct=%u\n",
		   (u32)atomic_read(&ppe->whnat.tx_direct));
	seq_printf(m, "fallback=%u\n", (u32)atomic_read(&ppe->whnat.fallback));

	rcu_read_lock();
	for (i = 0; i < AIROHA_WHNAT_VIFS; i++) {
		struct net_device *dev = rcu_dereference(ppe->whnat.vifs[i]);

		if (dev)
			seq_printf(m, "vif[%d]=%s%s\n", i, netdev_name(dev),
				   rcu_access_pointer(ppe->whnat.tx_fn[i]) ?
				   " (direct-tx)" : "");
	}
	rcu_read_unlock();

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_debugfs_whnat);

static int
airoha_ppe_debugfs_create_common(struct airoha_ppe *ppe,
				 const struct file_operations *entries_fops,
				 const struct file_operations *json_fops,
				 const struct file_operations *bind_fops)
{
	struct dentry *dir;
	void *priv = ppe->dev.priv;

	dir = debugfs_create_dir("ppe", NULL);
	if (IS_ERR(dir))
		return PTR_ERR(dir);

	ppe->debugfs_dir = dir;
	debugfs_create_file("entries", 0444, dir, priv, entries_fops);
	debugfs_create_file("entries.json", 0444, dir, priv, json_fops);
	debugfs_create_file("bind", 0444, dir, priv, bind_fops);

	return 0;
}

int airoha_ppe_debugfs_init(struct airoha_ppe *ppe)
{
	bool v1 = ppe->eth->soc->foe_format == AIROHA_FOE_FORMAT_V1;
	int err;

	err = airoha_ppe_debugfs_create_common(ppe,
		v1 ? &airoha_ppe_v1_debugfs_foe_all_fops : &airoha_ppe_debugfs_foe_all_fops,
		v1 ? &airoha_ppe_v1_debugfs_foe_json_fops : &airoha_ppe_debugfs_foe_json_fops,
		v1 ? &airoha_ppe_v1_debugfs_foe_bind_fops : &airoha_ppe_debugfs_foe_bind_fops);
	if (err)
		return err;

	if (v1)
		debugfs_create_bool("diag", 0600, ppe->debugfs_dir,
				    &ppe->v1.diag_enabled);

	debugfs_create_file("raw", 0444, ppe->debugfs_dir,
			    ppe->dev.priv, &airoha_ppe_debugfs_foe_raw_fops);
	debugfs_create_file("flows", 0444, ppe->debugfs_dir,
			    ppe->dev.priv, v1 ? &airoha_ppe_v1_debugfs_flows_fops :
			    &airoha_ppe_debugfs_flows_fops);
	debugfs_create_file("regs", 0444, ppe->debugfs_dir,
			    ppe->dev.priv, v1 ? &airoha_ppe_v1_debugfs_regs_fops :
			    &airoha_ppe_debugfs_regs_fops);
	debugfs_create_file("whnat", 0444, ppe->debugfs_dir,
			    ppe->dev.priv, &airoha_ppe_debugfs_whnat_fops);

	return 0;
}
