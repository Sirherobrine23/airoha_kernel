// SPDX-License-Identifier: GPL-2.0-only
/* EcoNet QDMA TSO v1 helper routines. */
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/tcp.h>
#include <net/ip.h>
#include <net/ipv6.h>

#include "airoha_tso.h"

enum airoha_tso_version airoha_tso_version(struct airoha_eth *eth)
{
	switch (eth->soc->version) {
	case 0x751627:
	case 0x7528:
	case 0x7580:
		return AIROHA_TSO_V1;
	default:
		return AIROHA_TSO_NONE;
	}
}

/* Restrict the hardware parser to plain TCP/IP. The core segments other
 * GSO types, tunnels, IP options and extension headers in software.
 */
static bool airoha_tso_valid(const struct sk_buff *skb)
{
	unsigned int type = skb_shinfo(skb)->gso_type;
	unsigned int off = skb_network_offset(skb);
	unsigned int transport = skb_transport_offset(skb);
	struct ipv6hdr ip6h, *ip6;
	struct tcphdr th, *tcp;
	struct iphdr iph, *ip;

	if (skb->encapsulation || skb_has_frag_list(skb) ||
	    skb->len > U16_MAX || !skb_shinfo(skb)->gso_size ||
	    (type & ~(SKB_GSO_TCPV4 | SKB_GSO_TCPV6 | SKB_GSO_DODGY)) ||
	    (type & (SKB_GSO_TCPV4 | SKB_GSO_TCPV6)) ==
	    (SKB_GSO_TCPV4 | SKB_GSO_TCPV6))
		return false;

	tcp = skb_header_pointer(skb, transport, sizeof(th), &th);
	if (!tcp || tcp->doff < 5 || transport + tcp->doff * 4 > skb->len)
		return false;

	if (type & SKB_GSO_TCPV4) {
		ip = skb_header_pointer(skb, off, sizeof(iph), &iph);
		return ip && ip->version == 4 && ip->ihl == 5 &&
		       ip->protocol == IPPROTO_TCP && !ip_is_fragment(ip) &&
		       skb_transport_offset(skb) == off + sizeof(iph);
	}

	if (type & SKB_GSO_TCPV6) {
		ip6 = skb_header_pointer(skb, off, sizeof(ip6h), &ip6h);
		return ip6 && ip6->version == 6 && ip6->nexthdr == IPPROTO_TCP &&
		       skb_transport_offset(skb) == off + sizeof(ip6h);
	}

	return false;
}

netdev_features_t airoha_tso_features_check(struct sk_buff *skb,
					    struct net_device *dev,
					    netdev_features_t features)
{
	struct airoha_gdm_dev *gdm = netdev_priv(dev);

	if (airoha_tso_version(gdm->eth) != AIROHA_TSO_NONE &&
	    skb_is_gso(skb) && !airoha_tso_valid(skb))
		features &= ~NETIF_F_GSO_MASK;

	return features;
}

int airoha_tso_prepare(struct sk_buff *skb)
{
	unsigned int len;

	if (!skb_is_gso(skb))
		return 0;

	if (!airoha_tso_valid(skb))
		return -EOPNOTSUPP;

	len = skb_transport_offset(skb) + sizeof(struct tcphdr);
	if (skb_ensure_writable(skb, len))
		return -ENOMEM;

	len = skb_transport_offset(skb) + tcp_hdrlen(skb);
	if (!pskb_may_pull(skb, len))
		return -ENOMEM;

	/* QDMA/PDMA TSO hardware reads MSS from the TCP checksum field. */
	tcp_hdr(skb)->check = (__force __sum16)htons(skb_shinfo(skb)->gso_size);
	return 0;
}
