// SPDX-License-Identifier: GPL-2.0-only
/*
 * Vendor-agnostic xPON packet parser and generic L2/L3/L4 predicate matcher.
 *
 * Parses Ethernet, up to two VLAN tags (accelerated and/or inline), IPv4,
 * IPv6 (with extension header walk), IGMP/MLD flags, and TCP/UDP ports using
 * skb_header_pointer() so non-linear skbs are handled safely without
 * unnecessary linearization or pulling.
 */

#include <linux/etherdevice.h>
#include <linux/export.h>
#include <linux/icmpv6.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/in.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/xpon/datapath.h>

#define XPON_MAX_IPV6_EXT_HDRS		8

static inline int xpon_cmp_u32(u32 a, u32 b)
{
	if (a < b)
		return -1;
	if (a > b)
		return 1;
	return 0;
}

static void xpon_set_vlan_tag(struct xpon_vlan_tag *tag, __be16 tpid, u16 tci)
{
	tag->tpid = tpid;
	tag->tci = tci;
	tag->vid = tci & VLAN_VID_MASK;
	tag->pcp = (tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
	tag->dei = (tci & VLAN_CFI_MASK) ? 1 : 0;
}

static void xpon_parse_l4_ports(struct sk_buff *skb, unsigned int offset,
				u8 ip_proto, struct xpon_pkt_key *key)
{
	__be16 ports_buf[2];
	const __be16 *ports;

	if (ip_proto != IPPROTO_TCP && ip_proto != IPPROTO_UDP)
		return;

	ports = skb_header_pointer(skb, offset, sizeof(ports_buf), ports_buf);
	if (!ports)
		return;

	key->sport = ports[0];
	key->dport = ports[1];
	key->l4_valid = true;
	if (ip_proto == IPPROTO_TCP)
		key->flags |= XPON_PKT_F_TCP;
	else
		key->flags |= XPON_PKT_F_UDP;
}

static void xpon_parse_ipv4(struct sk_buff *skb, unsigned int offset,
			    struct xpon_pkt_key *key)
{
	struct iphdr ip4_buf;
	const struct iphdr *iph;
	unsigned int ihl;

	iph = skb_header_pointer(skb, offset, sizeof(ip4_buf), &ip4_buf);
	if (!iph || iph->version != 4 || iph->ihl < 5)
		return;

	ihl = iph->ihl * 4;
	key->ip_ver = 4;
	key->ip_proto = iph->protocol;
	key->dscp = (iph->tos >> 2) & 0x3f;
	key->sip4 = iph->saddr;
	key->dip4 = iph->daddr;
	key->l3_valid = true;
	key->flags |= XPON_PKT_F_IPV4;

	if (iph->protocol == IPPROTO_IGMP)
		key->flags |= XPON_PKT_F_IGMP;

	/* Skip L4 parsing on non-first fragments. */
	if (ntohs(iph->frag_off) & IP_OFFSET)
		return;

	xpon_parse_l4_ports(skb, offset + ihl, iph->protocol, key);
}

static bool xpon_is_mld_type(u8 type)
{
	switch (type) {
	case ICMPV6_MGM_QUERY:
	case ICMPV6_MGM_REPORT:
	case ICMPV6_MGM_REDUCTION:
	case ICMPV6_MLD2_REPORT:
		return true;
	default:
		return false;
	}
}

static void xpon_parse_ipv6(struct sk_buff *skb, unsigned int offset,
			    struct xpon_pkt_key *key)
{
	struct ipv6hdr ip6_buf;
	const struct ipv6hdr *ip6h;
	unsigned int cur_off;
	bool fragmented = false;
	u8 nexthdr;
	int i;

	ip6h = skb_header_pointer(skb, offset, sizeof(ip6_buf), &ip6_buf);
	if (!ip6h || ip6h->version != 6)
		return;

	key->ip_ver = 6;
	/* Traffic class = (priority << 4) | (flow_lbl[0] >> 4); DSCP = tc >> 2 */
	key->dscp = ((ip6h->priority << 2) | (ip6h->flow_lbl[0] >> 6)) & 0x3f;
	key->flowlabel = ((u32)(ip6h->flow_lbl[0] & 0x0f) << 16) |
			 ((u32)ip6h->flow_lbl[1] << 8) |
			 ip6h->flow_lbl[2];
	key->sip6 = ip6h->saddr;
	key->dip6 = ip6h->daddr;
	key->l3_valid = true;
	key->flags |= XPON_PKT_F_IPV6;

	nexthdr = ip6h->nexthdr;
	cur_off = offset + sizeof(struct ipv6hdr);

	for (i = 0; i < XPON_MAX_IPV6_EXT_HDRS; i++) {
		if (nexthdr == NEXTHDR_HOP ||
		    nexthdr == NEXTHDR_ROUTING ||
		    nexthdr == NEXTHDR_DEST) {
			u8 hdr_buf[2];
			const u8 *hdr;

			hdr = skb_header_pointer(skb, cur_off, sizeof(hdr_buf),
						 hdr_buf);
			if (!hdr)
				return;
			nexthdr = hdr[0];
			cur_off += (hdr[1] + 1) * 8;
		} else if (nexthdr == NEXTHDR_AUTH) {
			u8 hdr_buf[2];
			const u8 *hdr;

			hdr = skb_header_pointer(skb, cur_off, sizeof(hdr_buf),
						 hdr_buf);
			if (!hdr)
				return;
			nexthdr = hdr[0];
			cur_off += (hdr[1] + 2) * 4;
		} else if (nexthdr == NEXTHDR_FRAGMENT) {
			struct frag_hdr fh_buf;
			const struct frag_hdr *fh;

			fh = skb_header_pointer(skb, cur_off, sizeof(fh_buf),
						&fh_buf);
			if (!fh)
				return;
			nexthdr = fh->nexthdr;
			cur_off += sizeof(struct frag_hdr);
			if (ntohs(fh->frag_off) & IP6_OFFSET) {
				fragmented = true;
				break;
			}
		} else {
			break;
		}
	}

	key->ip_proto = nexthdr;
	if (fragmented)
		return;

	if (nexthdr == IPPROTO_ICMPV6) {
		u8 type_buf;
		const u8 *type;

		type = skb_header_pointer(skb, cur_off, sizeof(type_buf),
					  &type_buf);
		if (type && xpon_is_mld_type(*type))
			key->flags |= XPON_PKT_F_MLD;
		return;
	}

	xpon_parse_l4_ports(skb, cur_off, nexthdr, key);
}

/**
 * xpon_pkt_parse - parse L2/VLAN/L3/L4 header fields from an skb
 * @skb: packet buffer with skb->data pointing at the Ethernet header
 * @ctx: optional per-packet datapath context (may be NULL)
 * @key: output parsed key structure
 *
 * Returns 0 on success, -EINVAL if the Ethernet/VLAN headers are truncated
 * or malformed, or -EOPNOTSUPP if more than XPON_MAX_TAGS VLAN tags exist.
 */
int xpon_pkt_parse(struct sk_buff *skb, const struct xpon_pkt_ctx *ctx,
		   struct xpon_pkt_key *key)
{
	struct ethhdr eth_buf;
	struct vlan_hdr vh_buf;
	const struct ethhdr *eh;
	const struct vlan_hdr *vh;
	unsigned int offset = ETH_HLEN;
	__be16 proto;

	(void)ctx;

	if (!skb || !key)
		return -EINVAL;

	memset(key, 0, sizeof(*key));

	eh = skb_header_pointer(skb, 0, sizeof(eth_buf), &eth_buf);
	if (!eh)
		return -EINVAL;

	ether_addr_copy(key->dmac, eh->h_dest);
	ether_addr_copy(key->smac, eh->h_source);
	if (is_broadcast_ether_addr(key->dmac))
		key->flags |= XPON_PKT_F_BROADCAST;
	else if (is_multicast_ether_addr(key->dmac))
		key->flags |= XPON_PKT_F_MULTICAST;

	if (skb_vlan_tag_present(skb)) {
		if (!eth_type_vlan(skb->vlan_proto))
			return -EINVAL;

		xpon_set_vlan_tag(&key->tags[0], skb->vlan_proto,
				  skb_vlan_tag_get(skb));
		key->tag_count = 1;
		key->flags |= XPON_PKT_F_VLAN_HWACCEL;
	}

	proto = eh->h_proto;
	while (eth_type_vlan(proto)) {
		if (key->tag_count >= XPON_MAX_TAGS)
			return -EOPNOTSUPP;

		vh = skb_header_pointer(skb, offset, sizeof(vh_buf), &vh_buf);
		if (!vh)
			return -EINVAL;

		xpon_set_vlan_tag(&key->tags[key->tag_count++], proto,
				  ntohs(vh->h_vlan_TCI));
		proto = vh->h_vlan_encapsulated_proto;
		offset += VLAN_HLEN;
	}

	key->ethertype = proto;

	if (proto == htons(ETH_P_PPP_DISC) || proto == htons(ETH_P_PPP_SES))
		key->flags |= XPON_PKT_F_PPPOE;
	else if (proto == htons(ETH_P_IP))
		xpon_parse_ipv4(skb, offset, key);
	else if (proto == htons(ETH_P_IPV6))
		xpon_parse_ipv6(skb, offset, key);

	return 0;
}
EXPORT_SYMBOL_GPL(xpon_pkt_parse);

/**
 * xpon_match_op - evaluate a comparison result against a match operator
 * @cmp: memcmp-style comparison result (<0, 0, >0)
 * @op: enum xpon_match_op
 *
 * For EXISTS/NOT_EXIST, callers should test field presence directly; this
 * helper treats an already-present field as existing.
 */
bool xpon_match_op(int cmp, enum xpon_match_op op)
{
	switch (op) {
	case XPON_MATCH_OP_NEVER:
		return false;
	case XPON_MATCH_OP_EQ:
		return cmp == 0;
	case XPON_MATCH_OP_NEQ:
		return cmp != 0;
	case XPON_MATCH_OP_LT:
		return cmp < 0;
	case XPON_MATCH_OP_GT:
		return cmp > 0;
	case XPON_MATCH_OP_EXISTS:
		return true;
	case XPON_MATCH_OP_NOT_EXIST:
		return false;
	case XPON_MATCH_OP_ALWAYS:
		return true;
	default:
		return false;
	}
}
EXPORT_SYMBOL_GPL(xpon_match_op);

static bool xpon_match_field_exists(const struct xpon_match_entry *entry,
				    const struct xpon_pkt_key *key,
				    const struct xpon_pkt_ctx *ctx)
{
	switch (entry->field) {
	case XPON_MATCH_DMAC:
	case XPON_MATCH_SMAC:
	case XPON_MATCH_ETHERTYPE:
	case XPON_MATCH_TAG_COUNT:
		return true;
	case XPON_MATCH_PKT_FLAGS:
		return entry->v32 ? !!(key->flags & entry->v32) : !!key->flags;
	case XPON_MATCH_OUTER_TPID:
	case XPON_MATCH_OUTER_VID:
	case XPON_MATCH_OUTER_PCP:
	case XPON_MATCH_OUTER_DEI:
		return key->tag_count >= 1;
	case XPON_MATCH_INNER_TPID:
	case XPON_MATCH_INNER_VID:
	case XPON_MATCH_INNER_PCP:
	case XPON_MATCH_INNER_DEI:
		return key->tag_count >= 2;
	case XPON_MATCH_IP_VER:
	case XPON_MATCH_IP_PROTO:
		return key->l3_valid;
	case XPON_MATCH_SIP4:
	case XPON_MATCH_DIP4:
	case XPON_MATCH_DSCP4:
		return key->l3_valid && key->ip_ver == 4;
	case XPON_MATCH_SIP6:
	case XPON_MATCH_DIP6:
	case XPON_MATCH_SIP6_PREFIX:
	case XPON_MATCH_DIP6_PREFIX:
	case XPON_MATCH_DSCP6:
	case XPON_MATCH_FLOWLABEL:
		return key->l3_valid && key->ip_ver == 6;
	case XPON_MATCH_SPORT:
	case XPON_MATCH_DPORT:
		return key->l4_valid;
	case XPON_MATCH_UNI_ID:
		return ctx && ctx->uni_id != XPON_UNI_ANY;
	case XPON_MATCH_ANI_ID:
		return ctx && ctx->ani_id != XPON_ANI_ANY;
	default:
		return false;
	}
}

/**
 * xpon_match_entry_eval - evaluate a single generic match predicate
 * @entry: predicate to evaluate
 * @key: parsed packet key
 * @ctx: optional packet metadata context
 */
bool xpon_match_entry_eval(const struct xpon_match_entry *entry,
			   const struct xpon_pkt_key *key,
			   const struct xpon_pkt_ctx *ctx)
{
	enum xpon_match_op op;
	bool exists;
	int cmp = 0;

	if (!entry || !key)
		return false;

	op = entry->op;
	if (op == XPON_MATCH_OP_NEVER)
		return false;
	if (op == XPON_MATCH_OP_ALWAYS)
		return true;

	exists = xpon_match_field_exists(entry, key, ctx);
	if (op == XPON_MATCH_OP_EXISTS)
		return exists;
	if (op == XPON_MATCH_OP_NOT_EXIST)
		return !exists;
	if (!exists)
		return false;

	switch (entry->field) {
	case XPON_MATCH_DMAC:
		cmp = memcmp(key->dmac, entry->mac, ETH_ALEN);
		break;
	case XPON_MATCH_SMAC:
		cmp = memcmp(key->smac, entry->mac, ETH_ALEN);
		break;
	case XPON_MATCH_ETHERTYPE:
		cmp = xpon_cmp_u32(ntohs(key->ethertype), ntohs(entry->be16));
		break;
	case XPON_MATCH_OUTER_TPID:
		cmp = xpon_cmp_u32(ntohs(key->tags[0].tpid),
				   ntohs(entry->be16));
		break;
	case XPON_MATCH_OUTER_VID:
		cmp = xpon_cmp_u32(key->tags[0].vid, entry->v16);
		break;
	case XPON_MATCH_OUTER_PCP:
		cmp = xpon_cmp_u32(key->tags[0].pcp, entry->v8);
		break;
	case XPON_MATCH_OUTER_DEI:
		cmp = xpon_cmp_u32(key->tags[0].dei, entry->v8);
		break;
	case XPON_MATCH_INNER_TPID:
		cmp = xpon_cmp_u32(ntohs(key->tags[1].tpid),
				   ntohs(entry->be16));
		break;
	case XPON_MATCH_INNER_VID:
		cmp = xpon_cmp_u32(key->tags[1].vid, entry->v16);
		break;
	case XPON_MATCH_INNER_PCP:
		cmp = xpon_cmp_u32(key->tags[1].pcp, entry->v8);
		break;
	case XPON_MATCH_INNER_DEI:
		cmp = xpon_cmp_u32(key->tags[1].dei, entry->v8);
		break;
	case XPON_MATCH_TAG_COUNT:
		cmp = xpon_cmp_u32(key->tag_count, entry->v8);
		break;
	case XPON_MATCH_IP_VER:
		cmp = xpon_cmp_u32(key->ip_ver, entry->v8);
		break;
	case XPON_MATCH_SIP4:
		cmp = xpon_cmp_u32(ntohl(key->sip4), ntohl(entry->ip4));
		break;
	case XPON_MATCH_DIP4:
		cmp = xpon_cmp_u32(ntohl(key->dip4), ntohl(entry->ip4));
		break;
	case XPON_MATCH_SIP6:
		cmp = memcmp(&key->sip6, &entry->ip6, sizeof(entry->ip6));
		break;
	case XPON_MATCH_DIP6:
		cmp = memcmp(&key->dip6, &entry->ip6, sizeof(entry->ip6));
		break;
	case XPON_MATCH_SIP6_PREFIX:
		if (entry->prefix_len > 128)
			return false;
		if (op == XPON_MATCH_OP_EQ)
			return ipv6_prefix_equal(&key->sip6, &entry->ip6,
						 entry->prefix_len);
		if (op == XPON_MATCH_OP_NEQ)
			return !ipv6_prefix_equal(&key->sip6, &entry->ip6,
						  entry->prefix_len);
		return false;
	case XPON_MATCH_DIP6_PREFIX:
		if (entry->prefix_len > 128)
			return false;
		if (op == XPON_MATCH_OP_EQ)
			return ipv6_prefix_equal(&key->dip6, &entry->ip6,
						 entry->prefix_len);
		if (op == XPON_MATCH_OP_NEQ)
			return !ipv6_prefix_equal(&key->dip6, &entry->ip6,
						  entry->prefix_len);
		return false;
	case XPON_MATCH_IP_PROTO:
		cmp = xpon_cmp_u32(key->ip_proto, entry->v8);
		break;
	case XPON_MATCH_DSCP4:
	case XPON_MATCH_DSCP6:
		cmp = xpon_cmp_u32(key->dscp, entry->v8);
		break;
	case XPON_MATCH_FLOWLABEL:
		cmp = xpon_cmp_u32(key->flowlabel, entry->v32);
		break;
	case XPON_MATCH_SPORT:
		cmp = xpon_cmp_u32(ntohs(key->sport), ntohs(entry->be16));
		break;
	case XPON_MATCH_DPORT:
		cmp = xpon_cmp_u32(ntohs(key->dport), ntohs(entry->be16));
		break;
	case XPON_MATCH_PKT_FLAGS:
		cmp = ((key->flags & entry->v32) == entry->v32) ? 0 : 1;
		break;
	case XPON_MATCH_UNI_ID:
		cmp = xpon_cmp_u32(ctx->uni_id, entry->v16);
		break;
	case XPON_MATCH_ANI_ID:
		cmp = xpon_cmp_u32(ctx->ani_id, entry->v16);
		break;
	default:
		return false;
	}

	return xpon_match_op(cmp, op);
}
EXPORT_SYMBOL_GPL(xpon_match_entry_eval);

/**
 * xpon_match_eval - evaluate a list of match predicates (logical AND)
 * @entries: array of match entries
 * @count: number of entries
 * @key: parsed packet key
 * @ctx: optional packet metadata context
 */
bool xpon_match_eval(const struct xpon_match_entry *entries, size_t count,
		     const struct xpon_pkt_key *key,
		     const struct xpon_pkt_ctx *ctx)
{
	size_t i;

	if (!count)
		return true;
	if (!entries || !key)
		return false;

	for (i = 0; i < count; i++) {
		if (!xpon_match_entry_eval(&entries[i], key, ctx))
			return false;
	}
	return true;
}
EXPORT_SYMBOL_GPL(xpon_match_eval);

/**
 * xpon_match_specificity - compute a deterministic precedence score
 * @entries: array of match entries
 * @count: number of entries
 *
 * Higher scores represent more specific match lists (exact equality and
 * longer IPv6 prefixes score higher than range/existence predicates).
 */
u32 xpon_match_specificity(const struct xpon_match_entry *entries,
			   size_t count)
{
	u32 score = 0;
	size_t i;

	if (!entries || !count)
		return 0;

	for (i = 0; i < count; i++) {
		switch (entries[i].op) {
		case XPON_MATCH_OP_EQ:
			if (entries[i].field == XPON_MATCH_SIP6_PREFIX ||
			    entries[i].field == XPON_MATCH_DIP6_PREFIX)
				score += 1 + min_t(u32, entries[i].prefix_len, 128);
			else
				score += 2;
			break;
		case XPON_MATCH_OP_NEQ:
		case XPON_MATCH_OP_LT:
		case XPON_MATCH_OP_GT:
		case XPON_MATCH_OP_EXISTS:
		case XPON_MATCH_OP_NOT_EXIST:
			score += 1;
			break;
		case XPON_MATCH_OP_NEVER:
		case XPON_MATCH_OP_ALWAYS:
		default:
			break;
		}
	}

	return score;
}
EXPORT_SYMBOL_GPL(xpon_match_specificity);
