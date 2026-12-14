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

static void airoha_debugfs_ppe_print_tuples(struct seq_file *m,
					    const struct airoha_foe_entry *hwe,
					    u32 type, bool v1)
{
	const void *src_addr = NULL, *dest_addr = NULL;
	u16 sport, dport;
	const u16 *src_port = NULL, *dest_port = NULL;
	bool ipv6 = false;

	switch (type) {
	case PPE_PKT_TYPE_IPV4_HNAPT:
	case PPE_PKT_TYPE_IPV4_DSLITE:
		sport = FIELD_GET(AIROHA_FOE_PORTS_SPORT,
				  hwe->ipv4.orig_tuple.ports);
		dport = FIELD_GET(AIROHA_FOE_PORTS_DPORT,
				  hwe->ipv4.orig_tuple.ports);
		src_port = &sport;
		dest_port = &dport;
		fallthrough;
	case PPE_PKT_TYPE_IPV4_ROUTE:
		if (v1) {
			sport = FIELD_GET(AIROHA_FOE_PORTS_SPORT,
					  hwe->ipv4.orig_tuple.ports);
			dport = FIELD_GET(AIROHA_FOE_PORTS_DPORT,
					  hwe->ipv4.orig_tuple.ports);
			src_port = &sport;
			dest_port = &dport;
		}
		src_addr = &hwe->ipv4.orig_tuple.src_ip;
		dest_addr = &hwe->ipv4.orig_tuple.dest_ip;
		break;
	case PPE_PKT_TYPE_IPV6_ROUTE_5T:
		sport = FIELD_GET(AIROHA_FOE_PORTS_SPORT, hwe->ipv6.ports);
		dport = FIELD_GET(AIROHA_FOE_PORTS_DPORT, hwe->ipv6.ports);
		src_port = &sport;
		dest_port = &dport;
		fallthrough;
	case PPE_PKT_TYPE_IPV6_ROUTE_3T:
	case PPE_PKT_TYPE_IPV6_6RD:
		src_addr = hwe->ipv6.src_ip;
		dest_addr = hwe->ipv6.dest_ip;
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
	case PPE_PKT_TYPE_IPV4_ROUTE:
		if (type == PPE_PKT_TYPE_IPV4_ROUTE && !v1)
			break;
		sport = FIELD_GET(AIROHA_FOE_PORTS_SPORT,
				  hwe->ipv4.new_tuple.ports);
		dport = FIELD_GET(AIROHA_FOE_PORTS_DPORT,
				  hwe->ipv4.new_tuple.ports);
		seq_puts(m, " new=");
		airoha_debugfs_ppe_print_tuple(m, &hwe->ipv4.new_tuple.src_ip,
					       &hwe->ipv4.new_tuple.dest_ip,
					       &sport, &dport, false);
		break;
	default:
		break;
	}
}

static void airoha_ppe_v1_debugfs_print_entry(struct seq_file *m,
					      const struct airoha_foe_entry *entry)
{
	u32 type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1);
	const u32 *l2;
	u8 src[ETH_ALEN], dest[ETH_ALEN];
	u32 ib2, data;

	if (type != PPE_PKT_TYPE_IPV4_HNAPT &&
	    type != PPE_PKT_TYPE_IPV4_ROUTE &&
	    type != PPE_PKT_TYPE_IPV6_ROUTE_5T) {
		seq_printf(m, " ib1=%08x", entry->ib1);
		return;
	}

	airoha_debugfs_ppe_print_tuples(m, entry, type, true);

	l2 = &entry->words[airoha_foe_v1_l2_word(entry)];
	ib2 = entry->words[airoha_foe_v1_ib2_word(entry)];
	data = entry->words[airoha_foe_v1_data_word(entry)];

	*(__be32 *)&dest[0] = cpu_to_be32(l2[1]);
	*(__be16 *)&dest[4] = cpu_to_be16(FIELD_GET(AIROHA_FOE_L2_DMAC_LO,
						    l2[2]));
	*(__be32 *)&src[0] = cpu_to_be32(l2[3]);
	*(__be16 *)&src[4] = cpu_to_be16(FIELD_GET(AIROHA_FOE_L2_SMAC_LO,
						   l2[4]));

	seq_printf(m, " eth=%pM->%pM etype=%04lx vlan=%lu,%lu pppoe=%lu",
		   src, dest,
		   FIELD_GET(AIROHA_FOE_L2_ETYPE, l2[0]),
		   FIELD_GET(AIROHA_FOE_L2_VLAN1, l2[0]),
		   FIELD_GET(AIROHA_FOE_L2_VLAN2, l2[2]),
		   FIELD_GET(AIROHA_FOE_L2_PPPOE_ID, l2[4]));
	seq_printf(m, " act_dp=%lu tsid=%lu ch=%lu fp=%lu fqos=%d qid=%lu",
		   FIELD_GET(AIROHA_FOE_V1_ACTDP, data),
		   FIELD_GET(AIROHA_FOE_V1_SHAPER_ID, data),
		   FIELD_GET(AIROHA_FOE_V1_CHANNEL, data),
		   FIELD_GET(AIROHA_FOE_V1_IB2_PSE_PORT, ib2),
		   !!(ib2 & AIROHA_FOE_V1_IB2_PSE_QOS),
		   FIELD_GET(AIROHA_FOE_V1_IB2_QID, ib2));
	seq_printf(m, " ib1=%08x ib2=%08x", entry->ib1, ib2);
}

static int airoha_ppe_debugfs_foe_show(struct seq_file *m, void *private,
				       bool bind)
{
	struct airoha_ppe *ppe = m->private;
	bool v1 = ppe->eth->soc->foe_version == AIROHA_FOE_VERSION_V1;
	u32 ppe_num_entries = airoha_ppe_get_total_num_entries(ppe);
	u32 i;

	for (i = 0; i < ppe_num_entries; i++) {
		struct airoha_foe_mac_info_common *l2;
		unsigned char h_source[ETH_ALEN] = {};
		struct airoha_foe_stats64 stats = {};
		unsigned char h_dest[ETH_ALEN];
		struct airoha_foe_entry entry, *hwe = &entry;
		u32 type, state, ib2, data;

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

		if (v1) {
			airoha_ppe_v1_debugfs_print_entry(m, hwe);
			seq_printf(m, " hw_ib1=%08x\n", hwe->ib1);
			continue;
		}

		airoha_debugfs_ppe_print_tuples(m, hwe, type, false);

		if (type == PPE_PKT_TYPE_BRIDGE) {
			data = hwe->bridge.data;
			ib2 = hwe->bridge.ib2;
			l2 = &hwe->bridge.l2.common;
			*((__be16 *)&h_source[4]) = cpu_to_be16(hwe->bridge.l2.src_mac_lo);
		} else if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
			data = airoha_foe_ipv6_data(ppe->eth, hwe);
			ib2 = airoha_foe_ipv6_ib2(ppe->eth, hwe);
			l2 = airoha_foe_ipv6_l2(ppe->eth, hwe);
			*((__be16 *)&h_source[4]) = airoha_is(ppe->eth, 7523) ?
				cpu_to_be16(hwe->ipv6.en7523.l2.src_mac_lo) : 0;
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

	if (ppe->eth->soc->foe_version == AIROHA_FOE_VERSION_V1) {
		struct airoha_flow_table_entry *flow;
		struct {
			struct airoha_foe_entry data;
			struct airoha_ppe_vlan_path path;
			struct airoha_ppe_v1_flow_diag diag;
			bool dead;
			unsigned long cookie;
			u32 hash;
		} *v1_snap;
		u32 n = 0;

		count = 0;
		spin_lock_bh(&ppe_lock);
		hlist_for_each_entry(flow, &ppe->pending_flows, v1_list)
			count++;
		spin_unlock_bh(&ppe_lock);

		if (!count)
			return 0;

		v1_snap = kcalloc(count, sizeof(*v1_snap), GFP_KERNEL);
		if (!v1_snap)
			return -ENOMEM;

		spin_lock_bh(&ppe_lock);
		hlist_for_each_entry(flow, &ppe->pending_flows, v1_list) {
			if (n == count)
				break;
			v1_snap[n].data = flow->data;
			v1_snap[n].path = flow->vlan_path;
			v1_snap[n].diag = flow->v1_diag;
			v1_snap[n].dead = flow->v1_dead;
			v1_snap[n].cookie = flow->cookie;
			v1_snap[n].hash = flow->hash;
			n++;
		}
		spin_unlock_bh(&ppe_lock);

		for (i = 0; i < n; i++) {
			const struct airoha_ppe_vlan_path *path = &v1_snap[i].path;
			const struct airoha_ppe_v1_flow_diag *d = &v1_snap[i].diag;

			seq_printf(m, "cookie=%lx hash=%04x", v1_snap[i].cookie,
				   v1_snap[i].hash);
			airoha_ppe_v1_debugfs_print_entry(m, &v1_snap[i].data);
			seq_printf(m, " in_xpon=%u out_xpon=%u pop=%u tagged=%u match=%04x/%04x gem=%u dead=%u",
				   path->ingress_xpon, path->egress_xpon,
				   path->logical_vlan_pop, path->match_tagged,
				   path->match_tci, path->match_mask,
				   path->ingress_gem, v1_snap[i].dead);
			seq_printf(m, " hits=%u vlan_reject=%u slot_busy=%u prep_fail=%u binds=%u",
				   d->tuple_hits, d->vlan_rejects, d->slot_busy,
				   d->prepare_failed, d->binds);
			seq_printf(m, " rx_hash=%04x rx_reason=%02x rx_gem=%u rx_tags=%d rx_tpid=%04x rx_tci=%04x\n",
				   d->hash, d->reason, d->gem, d->tags,
				   ntohs(d->tpid), d->tci);
		}

		kfree(v1_snap);
		return 0;
	}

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

		airoha_debugfs_ppe_print_tuples(m, entry, type, false);

		if (type == PPE_PKT_TYPE_BRIDGE) {
			ib2 = entry->bridge.ib2;
			data = entry->bridge.data;
		} else if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
			ib2 = airoha_foe_ipv6_ib2(ppe->eth, entry);
			data = airoha_foe_ipv6_data(ppe->eth, entry);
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
		bool v2_only;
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
		{ "TB_HASH_CFG", REG_PPE_TB_HASH_CFG(0), true },
		{ "VPM_TPID", REG_PPE_VPM_TPID(0) },
		{ "RAM_CTRL", REG_PPE_RAM_CTRL(0), true },
	};
	struct airoha_ppe *ppe = m->private;
	struct airoha_eth *eth = ppe->eth;
	bool v1 = eth->soc->foe_version == AIROHA_FOE_VERSION_V1;
	unsigned int i, j;

	if (v1) {
		struct airoha_flow_table_entry *flow;
		u32 flows = 0;
		int dir;

		spin_lock_bh(&ppe_lock);
		hlist_for_each_entry(flow, &ppe->pending_flows, v1_list)
			flows++;
		spin_unlock_bh(&ppe_lock);

		seq_printf(m, "armed=%u\n", READ_ONCE(ppe->offload_setup_done));
		seq_printf(m, "rx_multicast_skip=%u\n",
			   READ_ONCE(ppe->v1.rx_multicast_skip));
		seq_printf(m, "rx_keepalive=%u\n",
			   READ_ONCE(ppe->v1.rx_keepalive));
		seq_printf(m, "rx_gem_changed=%u\n",
			   READ_ONCE(ppe->v1.rx_gem_changed));
		seq_printf(m, "l2_subflows=%u\n",
			   READ_ONCE(ppe->v1.l2_subflows));
		seq_printf(m, "l2_subflow_full=%u\n",
			   READ_ONCE(ppe->v1.l2_subflow_full));
		seq_printf(m, "l2_lookups=%u\n", READ_ONCE(ppe->v1.l2_lookups));
		seq_printf(m, "l2_misses=%u\n", READ_ONCE(ppe->v1.l2_misses));
		seq_printf(m, "diag_enabled=%u\n",
			   READ_ONCE(ppe->v1.diag_enabled));
		for (dir = 0; dir < ARRAY_SIZE(ppe->v1.rx_reason); dir++) {
			const char *name = dir ? "gem" : "no_gem";

			seq_printf(m, "rx_%s_bad_hash=%u\n", name,
				   (u32)atomic_read(&ppe->v1.rx_bad_hash[dir]));
			for (i = 0; i < ARRAY_SIZE(ppe->v1.rx_reason[dir]); i++) {
				u32 value = atomic_read(&ppe->v1.rx_reason[dir][i]);

				if (value)
					seq_printf(m, "rx_%s_reason_%02x=%u\n",
						   name, i, value);
			}
		}
		seq_printf(m, "pop_bad_dev=%u\n",
			   (u32)atomic_read(&ppe->v1.pop_bad_dev));
		seq_printf(m, "pop_no_vlan=%u\n",
			   (u32)atomic_read(&ppe->v1.pop_no_vlan));
		seq_printf(m, "pop_no_service=%u\n",
			   (u32)atomic_read(&ppe->v1.pop_no_service));
		seq_printf(m, "pop_treatment=%u\n",
			   (u32)atomic_read(&ppe->v1.pop_treatment));
		seq_printf(m, "flows=%u\n", flows);
		seq_printf(m, "foe_cpu=%px\n", ppe->foe);
	} else {
		seq_printf(m, "flows=%d\n", atomic_read(&eth->flow_table.nelems));
		seq_printf(m, "offload_setup_done=%u\n",
			   READ_ONCE(ppe->offload_setup_done));
		seq_printf(m, "foe_cpu=%p\n", ppe->foe);
	}

	seq_printf(m, "foe_dma=%pad\n", &ppe->foe_dma);
	seq_printf(m, "foe_entries=%u\n", airoha_ppe_get_total_num_entries(ppe));
	if (!v1) {
		seq_printf(m, "ppe_count=%u\n", eth->soc->num_ppe);
		seq_printf(m, "sram_entries_per_ppe=%u\n",
			   eth->soc->ppe_sram_entries);
		seq_printf(m, "dram_entries=%u\n", eth->soc->ppe_dram_entries);
	}

	for (i = 0; i < eth->soc->num_ppe; i++) {
		u32 offset = REG_PPE_GLO_CFG(i) - REG_PPE_GLO_CFG(0);

		if (!v1)
			seq_printf(m, "[ppe%u]\n", i);
		for (j = 0; j < ARRAY_SIZE(regs); j++) {
			if (v1 && regs[j].v2_only)
				continue;
			seq_printf(m, "%s=%08x\n", regs[j].name,
				   airoha_fe_rr(eth, regs[j].reg + offset));
		}
	}
	if (v1)
		seq_printf(m, "CACHE_GATE=%08x\n",
			   airoha_fe_rr(eth, REG_PPE_CACHE_GATE));
	for (i = 1; i <= eth->soc->max_gdm_ports; i++)
		seq_printf(m, "GDM%u_FWD_CFG=%08x\n", i,
			   airoha_fe_rr(eth, REG_GDM_FWD_CFG(i)));

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_debugfs_regs);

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

int airoha_ppe_debugfs_init(struct airoha_ppe *ppe)
{
	struct dentry *dir;
	void *priv = ppe->dev.priv;

	dir = debugfs_create_dir("ppe", NULL);
	if (IS_ERR(dir))
		return PTR_ERR(dir);

	ppe->debugfs_dir = dir;
	debugfs_create_file("entries", 0444, dir, priv,
			    &airoha_ppe_debugfs_foe_all_fops);
	debugfs_create_file("bind", 0444, dir, priv,
			    &airoha_ppe_debugfs_foe_bind_fops);
	if (ppe->eth->soc->foe_version == AIROHA_FOE_VERSION_V1)
		debugfs_create_bool("diag", 0600, dir, &ppe->v1.diag_enabled);
	debugfs_create_file("raw", 0444, dir, priv,
			    &airoha_ppe_debugfs_foe_raw_fops);
	debugfs_create_file("flows", 0444, dir, priv,
			    &airoha_ppe_debugfs_flows_fops);
	debugfs_create_file("regs", 0444, dir, priv,
			    &airoha_ppe_debugfs_regs_fops);
	debugfs_create_file("whnat", 0444, dir, priv,
			    &airoha_ppe_debugfs_whnat_fops);

	return 0;
}
