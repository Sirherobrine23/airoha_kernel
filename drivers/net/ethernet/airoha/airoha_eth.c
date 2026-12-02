// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2024 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 * Author: Caleb James DeLisle <cjd@cjdns.fr>
 * Author: Matheus Sampaio Queiroga <srherobrine20@gmail.com>
 */

#include <linux/bitmap.h>
#include <linux/bits.h>
#include <linux/bitops.h>
#include <linux/debugfs.h>
#include <linux/dev_printk.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/export.h>
#include <linux/if_vlan.h>
#include <linux/in.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/ipv6.h>
#include <linux/mdio.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/of_reserved_mem.h>
#include <linux/pcs/pcs.h>
#include <linux/platform_device.h>
#include <linux/phylink.h>
#include <linux/printk.h>
#include <linux/ratelimit.h>
#include <linux/rcupdate.h>
#include <linux/reset.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/tcp.h>
#include <linux/types.h>
#include <linux/u64_stats_sync.h>
#include <linux/jiffies.h>
#include <linux/udp.h>
#include <linux/unaligned.h>
#include <net/dsa.h>
#include <net/dst_metadata.h>
#include <net/ip6_checksum.h>
#include <net/net_namespace.h>
#include <net/page_pool/helpers.h>
#include <net/pkt_cls.h>
#include <net/tcp.h>
#include <uapi/linux/ppp_defs.h>

#include "airoha_eth.h"
#include "airoha_regs.h"
#include "airoha_tso.h"
#include "airoha_wed.h"
#include "airoha_whnat.h"

static bool airoha_xpon_receive_data(struct airoha_gdm_dev *dev,
				     struct sk_buff *skb, u8 channel,
				     u16 wire_id);
static bool econet_xpon_receive_data(struct airoha_eth *eth, u8 qdma_id,
				     struct sk_buff *skb, union desc_msg *msg);
static u16 econet_rx_xpon_metadata(struct airoha_qdma *qdma,
				    struct sk_buff *skb,
				    const union desc_msg *msg);

u32 airoha_rr(void __iomem *base, u32 offset)
{
	return readl(base + offset);
}
EXPORT_SYMBOL_GPL(airoha_rr);

void airoha_wr(void __iomem *base, u32 offset, u32 val)
{
	writel(val, base + offset);
}
EXPORT_SYMBOL_GPL(airoha_wr);

u32 airoha_rmw(void __iomem *base, u32 offset, u32 mask, u32 val)
{
	val |= airoha_rr(base, offset) & ~mask;
	airoha_wr(base, offset, val);

	return val;
}
EXPORT_SYMBOL_GPL(airoha_rmw);

int airoha_eth_set_dma_mask(struct device *dev)
{
	int err;

	err = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (err)
		return dev_err_probe(dev, err,
				     "failed configuring 32-bit DMA mask\n");

	return 0;
}
EXPORT_SYMBOL_GPL(airoha_eth_set_dma_mask);

int airoha_eth_get_port_id(struct device *dev, struct device_node *np,
			   u32 min, u32 max, u32 *id)
{
	int err;

	err = of_property_read_u32(np, "reg", id);
	if (err)
		return dev_err_probe(dev, err, "missing port id\n");
	if (*id < min || *id > max)
		return dev_err_probe(dev, -EINVAL,
				     "invalid port id: %u\n", *id);

	return 0;
}
EXPORT_SYMBOL_GPL(airoha_eth_get_port_id);

struct net_device *airoha_eth_alloc_napi_dev(const char *name)
{
	struct net_device *netdev;

	netdev = alloc_netdev_dummy(0);
	if (!netdev)
		return NULL;

	netdev->threaded = true;
	strscpy(netdev->name, name, sizeof(netdev->name));

	return netdev;
}
EXPORT_SYMBOL_GPL(airoha_eth_alloc_napi_dev);

int airoha_eth_init_mac_address(struct device *dev, struct device_node *np,
				struct net_device *netdev)
{
	int err;

	err = of_get_ethdev_address(np, netdev);
	if (!err)
		return 0;
	if (err == -EPROBE_DEFER)
		return err;

	eth_hw_addr_random(netdev);
	dev_info(dev, "generated random MAC address %pM\n", netdev->dev_addr);

	return 0;
}
EXPORT_SYMBOL_GPL(airoha_eth_init_mac_address);

void airoha_eth_get_drvinfo(struct net_device *netdev,
			    struct ethtool_drvinfo *info)
{
	struct device *parent = netdev->dev.parent;

	if (!parent)
		return;

	if (parent->driver)
		strscpy(info->driver, parent->driver->name,
			sizeof(info->driver));
	strscpy(info->bus_info, dev_name(parent), sizeof(info->bus_info));
}
EXPORT_SYMBOL_GPL(airoha_eth_get_drvinfo);

/* Nothing to do in MAC, everything is handled in PCS. */
static void airoha_mac_config(struct phylink_config *config, unsigned int mode,
			      const struct phylink_link_state *state)
{
}

static void airoha_mac_link_up(struct phylink_config *config, struct phy_device *phy,
			       unsigned int mode, phy_interface_t interface,
			       int speed, int duplex, bool tx_pause, bool rx_pause)
{
	struct airoha_gdm_dev *dev = container_of(config, struct airoha_gdm_dev,
						  phylink_config);
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	u32 frag_size_tx, frag_size_rx;
	u32 mask, val;

	/* TX/RX frag is configured only for GDM4 */
	if (airoha_is_econet(eth) || port->id != AIROHA_GDM4_IDX)
		return;

	switch (speed) {
	case SPEED_10000:
	case SPEED_5000:
		frag_size_tx = 8;
		frag_size_rx = 8;
		break;
	case SPEED_2500:
		frag_size_tx = 2;
		frag_size_rx = 1;
		break;
	default:
		frag_size_tx = 1;
		frag_size_rx = 0;
	}

	spin_lock_bh(&port->lock);

	/* Configure TX/RX frag based on speed */
	if (dev->nbq == 1) {
		mask = GDM4_SGMII1_TX_FRAG_SIZE_MASK;
		val = FIELD_PREP(GDM4_SGMII1_TX_FRAG_SIZE_MASK,
				 frag_size_tx);
	} else {
		mask = GDM4_SGMII0_TX_FRAG_SIZE_MASK;
		val = FIELD_PREP(GDM4_SGMII0_TX_FRAG_SIZE_MASK,
				 frag_size_tx);
	}
	airoha_fe_rmw(eth, REG_FE_GDM4_TMBI_FRAG, mask, val);

	if (dev->nbq == 1) {
		mask = GDM4_SGMII1_RX_FRAG_SIZE_MASK;
		val = FIELD_PREP(GDM4_SGMII1_RX_FRAG_SIZE_MASK,
				 frag_size_rx);
	} else {
		mask = GDM4_SGMII0_RX_FRAG_SIZE_MASK;
		val = FIELD_PREP(GDM4_SGMII0_RX_FRAG_SIZE_MASK,
				 frag_size_rx);
	}
	airoha_fe_rmw(eth, REG_FE_GDM4_RMBI_FRAG, mask, val);

	spin_unlock_bh(&port->lock);
}

/* Nothing to do in MAC, everything is handled in PCS. */
static void airoha_mac_link_down(struct phylink_config *config, unsigned int mode,
				 phy_interface_t interface)
{
}

static const struct phylink_mac_ops airoha_gdm_phylink_ops = {
	.mac_config = airoha_mac_config,
	.mac_link_up = airoha_mac_link_up,
	.mac_link_down = airoha_mac_link_down,
};

static int airoha_gdm_phylink_create(struct airoha_gdm_dev *gdm,
				     struct device_node *np,
				     phy_interface_t phy_mode)
{
	struct phylink *phylink;

	phylink = phylink_create(&gdm->phylink_config,
				 of_fwnode_handle(np), phy_mode,
				 &airoha_gdm_phylink_ops);
	if (IS_ERR(phylink))
		return PTR_ERR(phylink);

	gdm->phylink = phylink;
	return 0;
}

static int airoha_gdm_phylink_connect(struct airoha_gdm_dev *gdm,
				      bool allow_no_phy)
{
	int err;

	if (!gdm->phylink)
		return -ENODEV;

	err = phylink_of_phy_connect(gdm->phylink,
				     netdev_from_priv(gdm)->dev.of_node, 0);
	if (err) {
		if (allow_no_phy && err == -ENODEV)
			return 0;
		return err;
	}

	phylink_start(gdm->phylink);
	gdm->phylink_started = true;
	return 0;
}

static void airoha_gdm_phylink_disconnect(struct airoha_gdm_dev *gdm)
{
	if (!gdm->phylink_started)
		return;

	phylink_stop(gdm->phylink);
	phylink_disconnect_phy(gdm->phylink);
	gdm->phylink_started = false;
}

static void airoha_gdm_phylink_destroy(struct airoha_gdm_dev *gdm)
{
	airoha_gdm_phylink_disconnect(gdm);
	if (!gdm->phylink)
		return;

	phylink_destroy(gdm->phylink);
	gdm->phylink = NULL;
}

/* QDMA resource profiles are independent of the hardware initialization. */
static unsigned int airoha_qdma_num_channels(struct airoha_eth *eth, int id)
{
	if (!airoha_has_legacy_qdma(eth))
		return AIROHA_NUM_QOS_CHANNELS;

	if (airoha_is(eth, econet_en751221) && !id)
		return 8;

	return ECONET_NUM_CHANNELS;
}

static int airoha_qdma_rx_ndesc(struct airoha_qdma *qdma, int ring)
{
	if (!airoha_has_legacy_qdma(qdma->eth))
		return RX_DSCP_NUM(ring);

	/* Keep the vendor QDMA_LAN and QDMA_WAN descriptor profiles. */
	if (airoha_is(qdma->eth, econet_en751221)) {
		if (qdma->id)
			return ring ? 256 : 512;

		return ring ? 512 : 128;
	}

	return 128;
}

static int airoha_qdma_tx_ndesc(struct airoha_qdma *qdma, int ring)
{
	if (!airoha_has_legacy_qdma(qdma->eth))
		return TX_DSCP_NUM(ring);

	if (airoha_is(qdma->eth, econet_en751221) && qdma->id && !ring)
		return 1024;

	return 128;
}

static int airoha_qdma_irq_queue_len(struct airoha_qdma *qdma, int ring)
{
	if (!airoha_has_legacy_qdma(qdma->eth))
		return IRQ_QUEUE_LEN(ring);

	return airoha_is(qdma->eth, econet_en751221) ? 2048 : 256;
}

static int airoha_qdma_irq_threshold(struct airoha_qdma *qdma)
{
	if (airoha_has_legacy_qdma(qdma->eth) &&
	    airoha_is(qdma->eth, econet_en751221))
		return 16;

	return 1;
}

static int airoha_qdma_fwd_ndesc(struct airoha_qdma *qdma)
{
	if (!airoha_has_legacy_qdma(qdma->eth))
		return HW_DSCP_NUM;

	/* PPE traffic consumes the same LMGR resource pool on EN751221. */
	if (airoha_is(qdma->eth, econet_en751221))
		return qdma->id ? 4096 : 1024;

	return 256;
}

static int airoha_qdma_fwd_threshold(struct airoha_qdma *qdma)
{
	if (!airoha_has_legacy_qdma(qdma->eth))
		return 128;

	if (airoha_is(qdma->eth, econet_en751221))
		return qdma->id ? 256 : 128;

	return 32;
}

static unsigned int airoha_qdma_fwd_buf_size(struct airoha_qdma *qdma)
{
	if (!airoha_has_legacy_qdma(qdma->eth) && qdma->id)
		return AIROHA_MAX_PACKET_SIZE / 2;

	return AIROHA_MAX_PACKET_SIZE;
}

/* QDMA consumes the raw bus address of the reserved payload region. */
static int airoha_qdma_get_fwd_mem(struct airoha_eth *eth, int id)
{
	struct device_node *node = eth->dev->of_node, *np;
	struct reserved_mem *rmem;
	const char *name = id ? "qdma1-buf" : "qdma0-buf";
	int index;

	index = of_property_match_string(node, "memory-region-names", name);
	if (index < 0) {
		if (!airoha_is_econet(eth))
			return 0;

		return dev_err_probe(eth->dev, -EINVAL,
				     "missing %s memory-region\n", name);
	}

	np = of_parse_phandle(node, "memory-region", index);
	if (!np)
		return dev_err_probe(eth->dev, -EINVAL,
				     "invalid %s phandle\n", name);

	rmem = of_reserved_mem_lookup(np);
	if (airoha_is_econet(eth) && !of_property_read_bool(np, "no-map"))
		rmem = NULL;
	of_node_put(np);
	if (!rmem)
		return dev_err_probe(eth->dev, -EINVAL,
				     "invalid %s reserved memory\n", name);

	if (!rmem->size || upper_32_bits(rmem->base) ||
	    rmem->size - 1 > U32_MAX - rmem->base)
		return dev_err_probe(eth->dev, -ERANGE,
				     "%s must be below 4 GiB\n", name);

	eth->qdma[id].fwd_mem = rmem;

	return 0;
}

static int airoha_qdma_get_fwd_regions(struct airoha_eth *eth)
{
	struct reserved_mem *lan, *wan;
	int i, err;

	for (i = 0; i < AIROHA_MAX_NUM_QDMA; i++) {
		err = airoha_qdma_get_fwd_mem(eth, i);
		if (err)
			return err;
	}

	lan = eth->qdma[0].fwd_mem;
	wan = eth->qdma[1].fwd_mem;
	if (lan && wan && (u64)lan->base < (u64)wan->base + wan->size &&
	    (u64)wan->base < (u64)lan->base + lan->size)
		return dev_err_probe(eth->dev, -EINVAL,
				     "overlapping QDMA memory-regions\n");

	return 0;
}

static int airoha_qdma_alloc_fwd_buf(struct airoha_qdma *qdma,
				     dma_addr_t *dma_addr, int *num_desc)
{
	unsigned int buf_size = airoha_qdma_fwd_buf_size(qdma);
	struct reserved_mem *rmem = qdma->fwd_mem;
	struct device *dev = qdma->eth->dev;
	unsigned int max_desc;
	int profile_ndesc = airoha_qdma_fwd_ndesc(qdma);
	u64 count;

	max_desc = airoha_has_legacy_qdma(qdma->eth) ?
		   FIELD_MAX(QREGS_HWF_CFG1_FWD_DESC_N_MASK) :
		   FIELD_MAX(HW_FWD_DESC_NUM_MASK);

	if (rmem) {
		if (!IS_ALIGNED(rmem->base, buf_size) ||
		    !IS_ALIGNED(rmem->size, buf_size))
			return dev_err_probe(dev, -EINVAL,
					     "unaligned QDMA%u memory-region\n",
					     qdma->id);

		count = div_u64(rmem->size, buf_size);
		if (!count || count > max_desc)
			return dev_err_probe(dev, -ERANGE,
					     "invalid QDMA%u HWFWD descriptor count\n",
					     qdma->id);

		*num_desc = count;
		*dma_addr = rmem->base;
		if (*num_desc < profile_ndesc)
			dev_warn(dev, "QDMA%u HWFWD: %d descriptors instead of %d\n",
				 qdma->id, *num_desc, profile_ndesc);
	} else {
		if (airoha_is_econet(qdma->eth))
			return -EINVAL;

		*num_desc = profile_ndesc;
		if (!dmam_alloc_coherent(dev, buf_size * *num_desc, dma_addr,
					 GFP_KERNEL))
			return -ENOMEM;
	}

	qdma->fwd_buf_size = buf_size;
	qdma->num_fwd_descs = *num_desc;

	return 0;
}

static int airoha_qdma_map_tx_entry(struct airoha_eth *eth,
				    struct airoha_queue_entry *e,
				    struct sk_buff *skb, int i)
{
	dma_addr_t addr;
	unsigned int len;

	if (i) {
		skb_frag_t *frag = &skb_shinfo(skb)->frags[i - 1];

		len = skb_frag_size(frag);
		addr = skb_frag_dma_map(eth->dev, frag, 0, len, DMA_TO_DEVICE);
	} else {
		len = skb_headlen(skb);
		addr = dma_map_single(eth->dev, skb->data, len, DMA_TO_DEVICE);
	}
	if (dma_mapping_error(eth->dev, addr))
		return -ENOMEM;

	e->dma_addr = addr;
	e->dma_len = len;
	e->dma_type = i ? AIROHA_DMA_MAP_PAGE : AIROHA_DMA_MAP_SINGLE;

	return 0;
}

static int airoha_qdma_alloc_tx_irq(struct airoha_tx_irq_queue *irq_q,
				    struct airoha_qdma *qdma, int size,
				    int (*poll)(struct napi_struct *, int),
				    dma_addr_t *dma_addr)
{
	struct airoha_eth *eth = qdma->eth;

	irq_q->q = dmam_alloc_coherent(eth->dev, size * sizeof(*irq_q->q),
				       dma_addr, GFP_KERNEL);
	if (!irq_q->q)
		return -ENOMEM;

	memset(irq_q->q, 0xff, size * sizeof(*irq_q->q));
	irq_q->size = size;
	irq_q->qdma = qdma;
	netif_napi_add_tx(eth->napi_dev, &irq_q->napi, poll);

	return 0;
}

void airoha_qdma_setup(struct airoha_qdma *qdma, struct airoha_eth *eth,
		       void __iomem *regs, u8 id, u8 num_channels)
{
	qdma->eth = eth;
	qdma->regs = regs;
	qdma->id = id;
	qdma->num_channels = num_channels;
}

static void airoha_qdma_skb_meta_init(struct airoha_qdma_skb_meta *meta)
{
	memset(meta, 0, sizeof(*meta));
	meta->channel = AIROHA_MTK_INVALID_CHANNEL;
}

void airoha_qdma_skb_get_mtk_meta(struct sk_buff *skb,
				  struct net_device *netdev,
				  enum airoha_mtk_tag_mode mode,
				  struct airoha_qdma_skb_meta *meta)
{
#if IS_ENABLED(CONFIG_NET_DSA)
	struct ethhdr *ehdr;
	u8 xmit_tpid;
	u16 tag;

	airoha_qdma_skb_meta_init(meta);

	if (!netdev_uses_dsa(netdev) ||
	    netdev->dsa_ptr->tag_ops->proto != DSA_TAG_PROTO_MTK ||
	    skb_headlen(skb) < ETH_HLEN + AIROHA_MTK_HDR_LEN)
		return;

	tag = get_unaligned_be16(skb->data + 2 * ETH_ALEN);
	meta->has_mtk_tag = true;
	meta->mtk_tag = tag;
	meta->port_mask = tag & AIROHA_MTK_STAG_PORT_MASK;
	if (meta->port_mask)
		meta->channel = __ffs(meta->port_mask);

	if (mode == AIROHA_MTK_TAG_IN_SKB)
		return;

	if (skb_cow_head(skb, 0)) {
		airoha_qdma_skb_meta_init(meta);
		return;
	}

	ehdr = (struct ethhdr *)skb->data;
	xmit_tpid = tag >> 8;

	switch (xmit_tpid) {
	case AIROHA_MTK_HDR_XMIT_TAGGED_TPID_8100:
		ehdr->h_proto = cpu_to_be16(ETH_P_8021Q);
		tag &= ~(AIROHA_MTK_HDR_XMIT_TAGGED_TPID_8100 << 8);
		break;
	case AIROHA_MTK_HDR_XMIT_TAGGED_TPID_88A8:
		ehdr->h_proto = cpu_to_be16(ETH_P_8021AD);
		tag &= ~(AIROHA_MTK_HDR_XMIT_TAGGED_TPID_88A8 << 8);
		break;
	default:
		/* Newer Airoha QDMA carries an untagged MTK DSA header in
		 * descriptor metadata so the PPE sees the original Ethernet
		 * header. EcoNet selects AIROHA_MTK_TAG_IN_SKB instead.
		 */
		memmove(skb->data + AIROHA_MTK_HDR_LEN, skb->data,
			2 * ETH_ALEN);
		__skb_pull(skb, AIROHA_MTK_HDR_LEN);
		break;
	}

	meta->mtk_tag = tag;
#else
	airoha_qdma_skb_meta_init(meta);
#endif
}

static inline struct qregs __iomem *econet_qdma_regs(struct airoha_qdma *qdma)
{
	return qdma->regs;
}

/* WHNAT hands LAN frames to mt76, which pushes its TX descriptor in front. */
static int econet_rx_headroom(struct airoha_qdma *qdma)
{
	if (qdma->id || !airoha_whnat_supported(qdma->eth))
		return 0;

	return AIROHA_WHNAT_RX_HEADROOM;
}

static void econet_fill_rx_queue(struct airoha_queue *q, u32 end_i)
{
	u32 ndesc = q->ndesc;
	u32 cpu_i = (q->legacy.cpu_i + 1) % ndesc;
	int headroom = econet_rx_headroom(q->qdma);

	for (; cpu_i != end_i; cpu_i = (cpu_i + 1) % ndesc) {
		struct airoha_queue_entry *e = &q->entry[cpu_i];
		struct desc *pdesc = &q->legacy_desc[cpu_i];
		struct page *page;
		u16 pkt_len;
		int offset;
		int i;

		page = page_pool_dev_alloc_frag(q->page_pool, &offset,
						q->buf_size);

		if (!page)
			break;

		WARN_ON_ONCE(e->dma_addr);
		e->buf = page_address(page) + offset;
		e->dma_addr = page_pool_get_dma_addr(page) + offset + headroom;
		pkt_len = SKB_WITH_OVERHEAD(q->buf_size) - headroom;
		e->dma_len = pkt_len;

		WRITE_ONCE(pdesc->info, ((struct desc_info) {
			.word = FIELD_PREP(DESC_INFO_PKT_LEN_MASK, pkt_len)
		}));
		WRITE_ONCE(pdesc->pkt_addr, e->dma_addr);
		for (i = 0; i < ARRAY_SIZE(pdesc->msg.raw); i++)
			WRITE_ONCE(pdesc->msg.raw[i], 0);
	}

	cpu_i = (cpu_i - 1) % ndesc;

	q->legacy.cpu_i = cpu_i;
	/* Publish every refilled descriptor before returning ownership to DMA. */
	dma_wmb();
	econet_wreg(cpu_i, &q->legacy.regs->rx_cpui);
}

static void econet_qdma_rx_process_one(struct airoha_queue *q, u32 cpu_i,
				       enum dma_data_direction dir,
				       struct airoha_whnat_batch *batch)
{
	struct airoha_queue_entry *e = &q->entry[cpu_i];
	struct airoha_eth *eth = q->qdma->eth;
	int headroom = econet_rx_headroom(q->qdma);
	struct sk_buff *skb;
	struct page *page;
	struct desc desc;
	u16 ingress_gem;
	u32 hash;
	u8 sport, reason;
	int len;

	memcpy(&desc, &q->legacy_desc[cpu_i], sizeof(desc));

	dma_sync_single_for_cpu(q->qdma->eth->dev, e->dma_addr, e->dma_len, dir);

	/* Not needed but a couple of WARN_ON_ONCE() check this later */
	e->dma_addr = 0;

	/* Make debug more readable */
	WRITE_ONCE(q->legacy_desc[cpu_i].pkt_addr, 0);

	len = get_desc_info_pkt_len(&desc.info);
	if (!len || len > SKB_WITH_OVERHEAD(q->buf_size) - headroom)
		goto return_page;

	if (WARN_ON_ONCE(is_desc_info_nls(&desc.info)))
		goto return_page;

	skb = napi_build_skb(e->buf, q->buf_size);
	if (!skb)
		goto return_page;

	skb_reserve(skb, headroom);
	__skb_put(skb, len);
	skb_mark_for_recycle(skb);
	skb->ip_summed = CHECKSUM_NONE;

	/* EN751221 QDMA1 uses PWAN_FERxMsg_T for GPON/EPON OAM.  Word 0
	 * carries OAM/channel/GEM metadata while words 1..3 retain the regular
	 * FE RX layout.  Divert management frames before interpreting them as
	 * Ethernet/PPE traffic.
	 */
	if (econet_rx_xpon_oam(q->qdma->eth,
			       q->qdma->id, skb, &desc.msg))
		return;

	hash = get_erx_ppe_entry(&desc.msg.erx);
	reason = get_erx_crsn(&desc.msg.erx);
	ingress_gem = econet_rx_xpon_metadata(q->qdma, skb, &desc.msg);
	/* The PPE has already forwarded the original packet. Do not route its
	 * duplicate keepalive copy through the network stack a second time.
	 * Process it first so the PPE can invalidate a changed ingress GEM.
	 */
	if (eth->soc->foe_format == AIROHA_FOE_FORMAT_V1 && reason ==
	    AIROHA_PPE_CPU_REASON_KEEPALIVE_DUP_OLD_HDR) {
		airoha_ppe_dev_check_skb_reason(eth->ppe_dev, skb, hash,
						reason, ingress_gem);
		dev_kfree_skb(skb);
		return;
	}

	skb_set_hash(skb, jhash_1word(hash, 0),
		     PKT_HASH_TYPE_L4);
	airoha_ppe_dev_check_skb_reason(eth->ppe_dev, skb, hash, reason,
					ingress_gem);

	/* GEM endpoints consume the skb, so bind the original Ethernet tuple
	 * before endpoint delivery changes skb->data and enters the stack.
	 */
	if (econet_xpon_receive_data(q->qdma->eth,
				     q->qdma->id, skb, &desc.msg))
		return;

	if (airoha_is(q->qdma->eth, econet_en751627, econet_en7528))
		sport = FIELD_GET(EN7528_ERX_SPORT_MASK,
				  desc.msg.erx.bitfield_0);
	else
		sport = get_erx_sport(&desc.msg.erx);

	if (airoha_whnat_rx(skb, &q->napi, q->qdma->id, sport,
			    get_erx_crsn(&desc.msg.erx), hash, batch))
		return;

	if (econet_rx_before_recv(q->qdma->eth, skb, sport)) {
		dev_kfree_skb(skb);
	} else {
		if ((skb->dev->features & NETIF_F_RXCSUM) &&
		    sport != ETX_FPORT_QDMA0_CPU &&
		    sport != ETX_FPORT_QDMA1_CPU &&
		    (is_erx_ip4(&desc.msg.erx) ||
		     is_erx_ip6(&desc.msg.erx)) &&
		    !is_erx_ip4f(&desc.msg.erx) &&
		    !is_erx_l4f(&desc.msg.erx))
			skb->ip_summed = CHECKSUM_UNNECESSARY;

		napi_gro_receive(&q->napi, skb);
	}

	return;

return_page:
	page = virt_to_head_page(e->buf);
	page_pool_put_full_page(q->page_pool, page, false);
}

static int econet_qdma_rx_process(struct airoha_queue *q, int budget,
				  struct airoha_whnat_batch *batch)
{
	enum dma_data_direction dir = page_pool_get_dma_dir(q->page_pool);
	u32 hardware_i = econet_rreg(&q->legacy.regs->rx_hwi);
	int ndesc = q->ndesc;
	u32 cpu_i;
	int done;

	/*
	 * The device publishes descriptors before advancing RX_HWI. Pair the
	 * producer-side ordering with a DMA read barrier before consuming them.
	 */
	dma_rmb();

	/* next_i is the first entry not handled yet, whereas hardware_i is
	 * the next entry that has not yet been received. Entries between
	 * cpu_i and next_i were handled but could not be refilled: their
	 * buffers belong to the stack now, so never handle them again.
	 */
	cpu_i = q->legacy.next_i;

	for (done = 0; done < budget && cpu_i != hardware_i; done++) {
		econet_qdma_rx_process_one(q, cpu_i, dir, batch);
		cpu_i = (cpu_i + 1) % ndesc;
	}

	WRITE_ONCE(q->legacy.next_i, cpu_i);
	econet_fill_rx_queue(q, cpu_i);

	return done;
}

#define IRQ_PURPOSE(t, s, c) \
	((union econet_irq_purpose){ .type = IPS_ ## t, .source = IPSC_ ## s, .chain = (c) })

union irq_bit {
	struct {
		int irq_idx 	: 8;
		int reg_idx 	: 8;
		int bit_idx 	: 8;
		int _pad 	: 8;
	};
	u32 word;
};

/* RX0/RX1/TX0/TX1 use the same low interrupt-status layout on the
 * EcoNet QDMA variants supported here. Higher EN7516 rings are deliberately
 * left disabled until the Linux datapath grows those rings.
 */

static const union econet_irq_purpose ECONET_IRQ0_MAP[] = {
	[0]  = IRQ_PURPOSE(DONE,		TX,	0),
	[1]  = IRQ_PURPOSE(DONE,		RX,	0),
	[2]  = IRQ_PURPOSE(NO_DSCP,		TX,	0),
	[3]  = IRQ_PURPOSE(NO_DSCP,		RX,	0),
	[4]  = IRQ_PURPOSE(DONE,		TX,	1),
	[5]  = IRQ_PURPOSE(DONE,		RX,	1),
	[6]  = IRQ_PURPOSE(NO_DSCP,		TX,	1),
	[7]  = IRQ_PURPOSE(NO_DSCP,		RX,	1),
	[8]  = IRQ_PURPOSE(NO_DSCP,		FWD,	-1),
	[9]  = IRQ_PURPOSE(NO_DSCP,		DONE,	0),
	[10] = IRQ_PURPOSE(LOW_DSCP,		FWD,	0),
	[11] = IRQ_PURPOSE(OVERFLOW,		UNSPEC,	-1),
	[12] = IRQ_PURPOSE(ERR_COHERENT,	TX,	0),
	[13] = IRQ_PURPOSE(ERR_COHERENT,	RX,	0),
	[14] = IRQ_PURPOSE(ERR_COHERENT,	TX,	1),
	[15] = IRQ_PURPOSE(ERR_COHERENT,	RX,	1),
	[16] = IRQ_PURPOSE(GPON_INT,		UNSPEC,	-1),
	[17] = IRQ_PURPOSE(EPON_INT,		UNSPEC,	-1),
	[18] = IRQ_PURPOSE(XPON_INT,		UNSPEC,	-1),
};

static bool econet_valid_irq_bit(union irq_bit bit)
{
	return bit.irq_idx == 0 && bit.reg_idx == 0 &&
		bit.bit_idx < ARRAY_SIZE(ECONET_IRQ0_MAP);
}

static union econet_irq_purpose econet_irq_purpose(union irq_bit bit)
{
	if (WARN_ON_ONCE(!econet_valid_irq_bit(bit)))
		return (union econet_irq_purpose){0};

	return ECONET_IRQ0_MAP[bit.bit_idx];
}

static union irq_bit econet_irq_bit(union econet_irq_purpose purpose)
{
	union irq_bit bit = {0};
	for (int i = 0; i < ARRAY_SIZE(ECONET_IRQ0_MAP); i++) {
		if (ECONET_IRQ0_MAP[i].word == purpose.word) {
			bit.bit_idx = i;
			return bit;
		}
	}
	return bit;
}


static u32 __iomem *econet_irq_status_reg(struct airoha_qdma *qdma,
					  int bank, int reg)
{
	u8 __iomem *base = qdma->regs;

	if (bank >= qdma->eth->soc->irq_banks || reg >= ECONET_QDMA_IRQ_REGS)
		return NULL;

	if (reg == 0)
		return &econet_qdma_regs(qdma)->int_status;

	if (!airoha_is(qdma->eth, econet_en751627, econet_en7528))
		return NULL;

	return (u32 __iomem *)(base +
	       (reg == 1 ? EN7516_QDMA_INT_STATUS1_OFFSET :
			   EN7516_QDMA_INT_STATUS2_OFFSET));
}

static u32 __iomem *econet_irq_enable_reg(struct airoha_qdma *qdma,
					  int bank, int reg)
{
	u8 __iomem *base = qdma->regs;

	if (bank >= qdma->eth->soc->irq_banks || reg >= ECONET_QDMA_IRQ_REGS)
		return NULL;

	if (!airoha_is(qdma->eth, econet_en751627, econet_en7528))
		return bank == 0 && reg == 0 ? &econet_qdma_regs(qdma)->int_enable : NULL;

	/* EN7516/EN7527 INT1 keeps ENABLE0 at 0x54. The remaining
	 * INT1 registers and all INT2..INT4 enables live in 0x708..0x730.
	 */
	if (bank == 0 && reg == 0)
		return &econet_qdma_regs(qdma)->int_enable;

	return (u32 __iomem *)(base + EN7516_QDMA_INT_ENABLE_BASE +
	       bank * EN7516_QDMA_INT_ENABLE_STRIDE + reg * sizeof(u32));
}

/* End EcoNet QDMA IRQ layout helpers */

static void econet_qdma_set_irqmask(struct airoha_qdma *qdma, union irq_bit b, bool enable)
{
	struct airoha_irq_bank *irq;

	if (WARN_ON_ONCE(b.irq_idx >= qdma->eth->soc->irq_banks))
		return;

	irq = &qdma->irq_banks[b.irq_idx];

	if (WARN_ON_ONCE(b.reg_idx >= ECONET_QDMA_IRQ_REGS))
		return;

	if (WARN_ON_ONCE(b.bit_idx >= 32))
		return;

	guard(spinlock_irqsave)(&irq->irq_lock);

	if (enable)
		irq->irqmask[b.reg_idx] |= BIT(b.bit_idx);
	else
		irq->irqmask[b.reg_idx] &= ~BIT(b.bit_idx);

	if (WARN_ON_ONCE(!irq->mask_reg[b.reg_idx]))
		return;

	econet_wreg(irq->irqmask[b.reg_idx], irq->mask_reg[b.reg_idx]);

	/* Read irq_enable register in order to guarantee the update above
	 * completes in the spinlock critical section.
	 */
	econet_rreg(irq->mask_reg[b.reg_idx]);
}

static int econet_qdma_set_xpon_irq_mips(struct airoha_qdma *qdma,
					 enum xpon_mode mode, bool enable)
{
	union econet_irq_purpose purpose;
	union irq_bit bit;

	if (!qdma || qdma->id != 1 ||
	    !airoha_is(qdma->eth, econet_en751221, econet_en751627, econet_en7528))
		return -EINVAL;

	switch (mode) {
	case XPON_MODE_GPON:
		purpose = IRQ_PURPOSE(GPON_INT, UNSPEC, -1);
		break;
	case XPON_MODE_EPON:
		purpose = IRQ_PURPOSE(EPON_INT, UNSPEC, -1);
		break;
	default:
		return -EINVAL;
	}

	bit = econet_irq_bit(purpose);
	if (!econet_valid_irq_bit(bit))
		return -EINVAL;

	econet_qdma_set_irqmask(qdma, bit, enable);
	if (!enable)
		synchronize_irq(qdma->irq_banks[bit.irq_idx].irq);

	return 0;
}

static int econet_qdma_rx_napi_poll(struct napi_struct *napi, int budget)
{
	struct airoha_queue *q = container_of(napi, struct airoha_queue, napi);
	struct airoha_whnat_batch batch, *pending = NULL;
	struct airoha_qdma *qdma = q->qdma;
	int cur, done = 0;

	if (!qdma->id && airoha_whnat_active()) {
		pending = &batch;
		airoha_whnat_batch_init(pending);
	}

	do {
		cur = econet_qdma_rx_process(q, budget - done, pending);
		done += cur;
	} while (cur && done < budget);

	if (pending)
		airoha_whnat_batch_flush(pending);

	/*
	 * A failed refill leaves the hardware short of descriptors. Once it
	 * has none left it raises no interrupt that would retry the refill,
	 * so keep polling until the ring is whole again.
	 */
	if (q->legacy.next_i != (q->legacy.cpu_i + 1) % q->ndesc)
		return budget;

	if (done < budget && napi_complete(napi)) {
		union econet_irq_purpose purpose;
		union irq_bit b;

		purpose = IRQ_PURPOSE(DONE, RX, q - &qdma->q_rx[0]);
		b = econet_irq_bit(purpose);
		econet_qdma_set_irqmask(qdma, b, true);
	}

	return done;
}

static irqreturn_t econet_irq_handler(int irq_num, void *dev_instance)
{
	struct airoha_irq_bank *irq = dev_instance;
	struct airoha_qdma *qdma = irq->qdma;
	unsigned long xpon_pending = 0;
	int i;

	{
		guard(spinlock)(&irq->irq_lock);

		for (i = 0; i < ECONET_QDMA_IRQ_REGS; i++) {
			unsigned long regval;
			u32 disable_int = 0;
			u8 bit;

			if (!irq->status_reg[i] || !irq->mask_reg[i])
				continue;

			regval = econet_rreg(irq->status_reg[i]);
			regval &= irq->irqmask[i];

			/* You must write the bits back to the status register
			 * or you will keep receiving the same interrupt.
			 */
			econet_wreg((u32)regval, irq->status_reg[i]);

			for_each_set_bit(bit, &regval, 32) {
				union econet_irq_purpose p;

				p = econet_irq_purpose((union irq_bit){
					.irq_idx = irq - &qdma->irq_banks[0],
					.reg_idx = i,
					.bit_idx = bit,
				});

				if (p.type == IPS_DONE && p.source == IPSC_RX) {
					napi_schedule_irqoff(&qdma->q_rx[p.chain].napi);
					disable_int |= BIT(bit);
					continue;
				}
				if (p.type == IPS_DONE && p.source == IPSC_TX) {
					napi_schedule_irqoff(&qdma->q_tx_irq[0].napi);
					disable_int |= BIT(bit);
					continue;
				}

				if (p.type == IPS_GPON_INT) {
					xpon_pending |= XPON_MODE_GPON;
					continue;
				}
				if (p.type == IPS_EPON_INT) {
					xpon_pending |= XPON_MODE_EPON;
					continue;
				}
				dev_dbg_ratelimited(qdma->eth->dev,
						    "%s IRQ from %s[%d]\n",
						    econet_irq_purpose_type_str(p.type),
						    econet_irq_purpose_source_str(p.source),
						    p.chain);
			}

			irq->irqmask[i] &= ~disable_int;
			econet_wreg(irq->irqmask[i], irq->mask_reg[i]);
		}
	}

	/* EN751221 and EN7528 vendor stacks register GPON/EPON MAC
	 * handlers through QDMA_WAN. Invoke the MAC after acknowledging the
	 * QDMA aggregator and after dropping irq->irq_lock; the MAC ISR
	 * performs its own W1C and FIFO drain operations.
	 */
	if (xpon_pending & XPON_MODE_GPON)
		econet_xpon_irq(qdma->eth, qdma->id, XPON_MODE_GPON);
	if (xpon_pending & XPON_MODE_EPON)
		econet_xpon_irq(qdma->eth, qdma->id, XPON_MODE_EPON);

	return IRQ_HANDLED;
}

static int econet_poll_tx_complete(struct napi_struct *napi, int budget)
{
	struct qregs_doneq_state state;
	struct airoha_tx_irq_queue *done_q;
	struct net_device *wake_dev = NULL;
	struct airoha_qdma *qdma;
	int irq_queued;
	u32 done = 0, head;

	done_q = container_of(napi, struct airoha_tx_irq_queue, napi);
	qdma = done_q->qdma;

	state = econet_rreg(&econet_qdma_regs(qdma)->done_queue.state);
	head = get_qregs_doneq_state_head_index(&state);
	head = head % done_q->size;
	irq_queued = get_qregs_doneq_state_length(&state);
	/* The done queue entries/descriptors precede the producer state update. */
	dma_rmb();

	while (irq_queued > 0 && done < budget) {
		u32 index, qid, val = done_q->q[head];
		struct airoha_queue_entry *e;
		struct airoha_queue *q;
		struct sk_buff *skb;
		struct desc desc;

		if (val == 0xffffffffU)
			break;

		qid = FIELD_GET(EN751221_QDMA_IRQ_RING_IDX_MASK, val);
		if (WARN_ON_ONCE(qid >= qdma->eth->soc->tx_ring))
			goto consume;

		q = &qdma->q_tx[qid];
		if (WARN_ON_ONCE(!q->ndesc))
			goto consume;

		index = FIELD_GET(EN751221_QDMA_IRQ_DESC_IDX_MASK, val);
		if (WARN_ON_ONCE(index >= q->ndesc))
			goto consume;

		spin_lock(&q->lock);

		e = &q->entry[index];
		if (WARN_ON_ONCE(!e->dma_len))
			goto unlock_consume;
		desc.info = READ_ONCE(q->legacy_desc[index].info);
		if (!is_desc_info_done(&desc.info) &&
		    !is_desc_info_dropped(&desc.info)) {
			/* Keep this completion queued until writeback is visible. */
			spin_unlock(&q->lock);
			break;
		}
		dma_rmb();
		skb = e->skb;

		airoha_unmap_xmit_buf(qdma->eth, e);
		memset(e, 0, sizeof(*e));

		/* TX completions may arrive out of order. */
		list_add_tail(&e->list, &q->tx_list);
		q->queued--;

		/* Intermediate TSO/SG descriptors do not own the skb. */
		if (!skb)
			goto unlock_consume;

		/* Frames handed to the PPE by WHNAT have no netdev. */
		if (!skb->dev) {
			airoha_whnat_complete();
			dev_kfree_skb_any(skb);
			goto unlock_consume;
		}

		airoha_tx_complete(skb);
		/* Every net_device TX queue of this conduit (one per DSA user
		 * port through tag_mtk's queue_mapping, hashed for the rest)
		 * funnels into the same hardware ring, so the gating resource
		 * is shared.  A queue stopped on ring-full holds no descriptor
		 * of its own (econet_qdma_xmit_mips() returns -EBUSY before
		 * posting the skb), so it can never produce a completion that
		 * would wake it: waking only the queue of the skb just freed
		 * strands it forever.  Defer a device-wide wake to after the
		 * drain loop instead.
		 */
		wake_dev = skb->dev;

		dev_kfree_skb_any(skb);
unlock_consume:
		spin_unlock(&q->lock);
consume:
		WRITE_ONCE(done_q->q[head], U32_MAX);
		head = (head + 1) % done_q->size;
		irq_queued--;
		done++;
	}

	/* Freed at least one ring slot: wake every TX queue of the conduit so
	 * a descriptor-less stranded queue restarts.  netif_tx_wake_all_queues()
	 * only clears DRV_XOFF, not BQL's STACK_XOFF, so BQL throttling is
	 * preserved; if the ring fills up again the next xmit re-stops the queue
	 * and the next completion re-wakes it.
	 */
	if (wake_dev)
		netif_tx_wake_all_queues(wake_dev);

	if (done) {
		int i, len = done >> 7;

		dma_wmb();
		for (i = 0; i < len; i++) {
			econet_rreg(&econet_qdma_regs(qdma)->done_queue.pop_back);
			econet_wreg(0x80U, &econet_qdma_regs(qdma)->done_queue.pop_back);
		}
		econet_rreg(&econet_qdma_regs(qdma)->done_queue.pop_back);
		econet_wreg(done & 0x7f, &econet_qdma_regs(qdma)->done_queue.pop_back);
	}

	if (done < budget && napi_complete(napi)) {
		int chain;

		/*
		 * EN751221 has a single completion list shared by TX0 and TX1.
		 * Either DONE source can therefore schedule this NAPI instance.
		 * Re-arm both sources after draining it; re-arming only TX0 leaves
		 * TX1 permanently masked after its first interrupt.
		 */
		for (chain = 0; chain < QDMA_NUM_CHAINS; chain++) {
			union econet_irq_purpose purpose;
			union irq_bit b;

			purpose = IRQ_PURPOSE(DONE, TX, chain);
			b = econet_irq_bit(purpose);
			econet_qdma_set_irqmask(qdma, b, true);
		}
	}

	return done;
}

static int econet_qdma_xmit_mips(struct airoha_qdma *qdma, struct sk_buff *skb,
				 union desc_msg *msg, int qid)
{
	struct airoha_queue *q = &qdma->q_tx[qid];
	unsigned int n = 1 + skb_shinfo(skb)->nr_frags, i, j;
	unsigned int reserve = airoha_tso_version(qdma->eth) ==
			       AIROHA_TSO_V1 ? MAX_SKB_FRAGS + 1 : 1;
	struct airoha_queue_entry *e, *next;
	LIST_HEAD(tx_list);
	u16 index = 0;

	guard(spinlock_bh)(&q->lock);

	if (!skb_headlen(skb) || skb_has_frag_list(skb))
		return -EINVAL;
	if (n > 1 && airoha_tso_version(qdma->eth) != AIROHA_TSO_V1)
		return -EOPNOTSUPP;
	/* Leave one sentinel, plus a reserve for netdevs when WHNAT sends. */
	if (!skb->dev && q->ndesc - q->queued <= AIROHA_WHNAT_TX_RESERVE + n - 1)
		return -EAGAIN;
	if (q->ndesc - q->queued <= n)
		return -EBUSY;

	/* Leave the sentinel at the head of the free list. On mapping failure,
	 * splice the mapped entries back before it without publishing TX_CPUI.
	 */
	for (i = 0; i < n; i++) {
		struct desc *desc;
		u32 info;

		e = list_first_entry(&q->tx_list, struct airoha_queue_entry,
				     list);
		desc = &q->legacy_desc[e - q->entry];
		if (airoha_qdma_map_tx_entry(qdma->eth, e, skb, i))
			goto unmap;

		list_move_tail(&e->list, &tx_list);
		next = list_first_entry(&q->tx_list, struct airoha_queue_entry,
					list);
		index = next - q->entry;
		info = FIELD_PREP(DESC_INFO_PKT_LEN_MASK, e->dma_len);
		if (i + 1 < n)
			info |= DESC_INFO_NLS;
		WRITE_ONCE(desc->pkt_addr, lower_32_bits(e->dma_addr));
		WRITE_ONCE(desc->info, ((struct desc_info) { .word = info }));
		WRITE_ONCE(desc->next_idx, index);
		for (j = 0; j < ARRAY_SIZE(desc->msg.raw); j++)
			WRITE_ONCE(desc->msg.raw[j], msg->raw[j]);
		e->skb = i + 1 == n ? skb : NULL;
	}
	while (!list_empty(&tx_list))
		list_del_init(tx_list.next);
	q->queued += n;

	if (skb->dev) {
		/*
		 * Account the frame here, once it can no longer fail and under
		 * the ring lock the completion path holds too: both the stack
		 * and the xPON OAM path queue to the same netdev queue, and a
		 * caller undoing its accounting would race the completions.
		 */
		netdev_tx_sent_queue(netdev_get_tx_queue(skb->dev,
							 skb_get_queue_mapping(skb)),
				     skb->len);
		skb_tx_timestamp(skb);
	}

	/*
	 * Match the vendor QDMA handoff: the descriptor must be globally visible
	 * before TX_CPUI gives it to hardware. This is required on non-coherent
	 * MIPS even though the descriptor ring itself is dma_alloc_coherent().
	 */
	dma_wmb();
	econet_wreg((u32)index, &q->legacy.regs->tx_cpui);

	return q->ndesc - q->queued <= reserve ? EBUSY : 0;
unmap:
	list_for_each_entry(e, &tx_list, list) {
		airoha_unmap_xmit_buf(qdma->eth, e);
		e->skb = NULL;
	}
	list_splice(&tx_list, &q->tx_list);

	return -ENOMEM;
}

/* Init functions, no locks, assumed non-concurrent */

static int econet_init_rx_queue(struct airoha_queue *q,
				struct airoha_qdma *qdma, int ndesc)
{
	const struct page_pool_params pp_params = {
		.order = 0,
		.pool_size = ndesc,
		.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		.dma_dir = DMA_FROM_DEVICE,
		.max_len = PAGE_SIZE,
		.nid = NUMA_NO_NODE,
		.dev = qdma->eth->dev,
		.napi = &q->napi,
	};
	int threshold;
	struct qregs_rxring_size rrs;
	struct qregs_rxring_low rrl;
	dma_addr_t dma_addr;

	q->buf_size = AIROHA_MAX_PACKET_SIZE;
	q->ndesc = ndesc;
	q->qdma = qdma;

	if (airoha_is(qdma->eth, econet_en751221))
		/* QDMA_LAN uses 32 for both rings; QDMA_WAN uses ring_size / 4. */
		threshold = qdma->id == 0 ? 32 : ndesc >> 2;
	else
		threshold = clamp(ndesc >> 3, 1, 32);
	q->legacy.regs = (q == &qdma->q_rx[0]) ?
			 &econet_qdma_regs(qdma)->qchain0 :
			 &econet_qdma_regs(qdma)->qchain1;

	q->entry = devm_kzalloc(qdma->eth->dev, q->ndesc * sizeof(*q->entry),
				GFP_KERNEL);
	if (!q->entry)
		return -ENOMEM;

	q->page_pool = page_pool_create(&pp_params);
	if (IS_ERR(q->page_pool)) {
		int err = PTR_ERR(q->page_pool);

		q->page_pool = NULL;
		return err;
	}

	q->legacy_desc = dmam_alloc_coherent(qdma->eth->dev,
					     q->ndesc * sizeof(*q->legacy_desc),
					     &dma_addr, GFP_KERNEL);
	if (!q->legacy_desc)
		return -ENOMEM;

	memset(q->legacy_desc, 0, q->ndesc * sizeof(*q->legacy_desc));

	netif_napi_add(qdma->eth->napi_dev, &q->napi, econet_qdma_rx_napi_poll);

	econet_wreg(lower_32_bits(dma_addr), &q->legacy.regs->rxbase);

	/* econet_fill_rx_queue fills everything from current cpu index + 1 up to
	 * but excluding end_i, so to fill every entry we run it with 0 to do
	 * 1,2,3,[...],n, then we run it with 1 to do 0. */
	econet_fill_rx_queue(q, 0);
	econet_fill_rx_queue(q, 1);
	for (int i = 0; i < q->ndesc; i++)
		if (!q->entry[i].dma_addr)
			return -ENOMEM;
	q->legacy.next_i = 1;

	/* The RX hardware side considers that hwi == cpui means the queue is
	 * full, not empty. Since cpui starts at 0, we initialize hwi to 1. */
	econet_wreg(1U, &q->legacy.regs->rx_hwi);

	rrs = econet_rreg(&econet_qdma_regs(qdma)->rxring_size);
	rrl = econet_rreg(&econet_qdma_regs(qdma)->rxring_low);

	if (q == &qdma->q_rx[0]) {
		set_qregs_rxring_size_ring0(&rrs, ndesc);
		set_qregs_rxring_low_ring0(&rrl, threshold);
	} else {
		set_qregs_rxring_size_ring1(&rrs, ndesc);
		set_qregs_rxring_low_ring1(&rrl, threshold);
	}

	econet_wreg(rrs, &econet_qdma_regs(qdma)->rxring_size);
	econet_wreg(rrl, &econet_qdma_regs(qdma)->rxring_low);

	return 0;
}

static int econet_init_irqs(struct device *dev, struct airoha_qdma *qdma,
			    int *irqs)
{
	int i;

	if (qdma->eth->soc->irq_banks > ECONET_MAX_QDMA_IRQS)
		return -EINVAL;


	for (i = 0; i < qdma->eth->soc->irq_banks; i++) {
		struct airoha_irq_bank *irq = &qdma->irq_banks[i];
		const char *name;
		int err;
		int j;

		spin_lock_init(&irq->irq_lock);
		irq->qdma = qdma;

		irq->irq = irqs[i];
		if (irq->irq < 0)
			return irq->irq;

		for (j = 0; j < ECONET_QDMA_IRQ_REGS; j++) {
			irq->status_reg[j] = econet_irq_status_reg(qdma, i, j);
			irq->mask_reg[j] = econet_irq_enable_reg(qdma, i, j);
		}

		name = devm_kasprintf(dev, GFP_KERNEL,
				      KBUILD_MODNAME "-%d.%d", qdma->id, i);
		if (!name)
			return -ENOMEM;

		err = devm_request_irq(dev, irq->irq,
				       econet_irq_handler, IRQF_SHARED, name,
				       irq);
		if (err)
			return err;
	}

	return 0;
}

static int econet_init_tx_doneq(struct airoha_tx_irq_queue *done_q,
				struct airoha_qdma *qdma, int size,
				int irq_threshold)
{
	struct qregs_doneq __iomem *regs = &econet_qdma_regs(qdma)->done_queue;
	struct qregs_doneq_cfg cfg;
	dma_addr_t dma_addr;
	int err;

	err = airoha_qdma_alloc_tx_irq(done_q, qdma, size,
				       econet_poll_tx_complete, &dma_addr);
	if (err)
		return err;

	econet_wreg(lower_32_bits(dma_addr), &regs->address);
	cfg = econet_rreg(&regs->config);
	set_qregs_doneq_cfg_size(&cfg, size);
	set_qregs_doneq_cfg_int_threshold(&cfg, irq_threshold);
	econet_wreg(cfg, &regs->config);

	return 0;
}

static int econet_init_tx_queue(struct airoha_queue *q,
				struct airoha_qdma *qdma, int size)
{
	int i, qid = q - &qdma->q_tx[0];
	dma_addr_t dma_addr;

	spin_lock_init(&q->lock);
	q->ndesc = size;
	q->qdma = qdma;
	q->legacy.regs = (qid == 0) ?
			 &econet_qdma_regs(qdma)->qchain0 :
			 &econet_qdma_regs(qdma)->qchain1;

	q->entry = devm_kzalloc(qdma->eth->dev, q->ndesc * sizeof(*q->entry),
				GFP_KERNEL);
	if (!q->entry)
		return -ENOMEM;

	q->legacy_desc = dmam_alloc_coherent(qdma->eth->dev,
					     q->ndesc * sizeof(*q->legacy_desc),
					     &dma_addr, GFP_KERNEL);
	if (!q->legacy_desc)
		return -ENOMEM;

	memset(q->legacy_desc, 0, q->ndesc * sizeof(*q->legacy_desc));

	INIT_LIST_HEAD(&q->tx_list);
	for (i = 0; i < q->ndesc; i++)
		list_add_tail(&q->entry[i].list, &q->tx_list);

	econet_wreg(lower_32_bits(dma_addr), &q->legacy.regs->txbase);

	/* On TX, hardware advances hwi until it is equal to cpui. */
	econet_wreg(0U, &q->legacy.regs->tx_cpui);
	econet_wreg(0U, &q->legacy.regs->tx_hwi);

	return 0;
}

static bool econet_en751221_use_slm(struct airoha_qdma *qdma)
{
	if (!airoha_is(qdma->eth, econet_en751221) ||
	    qdma->id != 1)
		return false;

	/*
	 * The EN7512 SDK enables QDMA_WAN SLM when GET_DRAM_SIZE <= 256.
	 * totalram_pages() is slightly smaller than the fitted DRAM because
	 * kernel reservations are already excluded, which keeps the 256 MiB
	 * boards on the same side of the threshold as the vendor code.
	 */
	return (totalram_pages() << PAGE_SHIFT) <= EN751221_SLM_MAX_DRAM_SIZE;
}

static int econet_en751221_slm_wait_idle(struct airoha_qdma *qdma)
{
	u32 val;
	int ret;

	ret = read_poll_timeout(readl, val,
				(val & (EN751221_SLM_EN_ENABLE |
					EN751221_SLM_EN_ACTIVE)) !=
				(EN751221_SLM_EN_ENABLE |
				 EN751221_SLM_EN_ACTIVE),
				USEC_PER_MSEC, 20 * USEC_PER_MSEC, true,
				&qdma->slm.regs->enable);
	if (ret)
		dev_err(qdma->eth->dev, "SLM is still active after 20 ms\n");

	return ret;
}

static void econet_en751221_slm_disable(struct airoha_qdma *qdma)
{
	if (!qdma->slm.regs || !qdma->slm.enabled)
		return;

	/*
	 * QDMA RX/TX is already stopped by the destroy path. If the SLM busy
	 * indication nevertheless sticks, report it but still disable the block
	 * before releasing its DMA backing; leaving the aperture live would be
	 * worse than reproducing the vendor's forced-disable behaviour here.
	 */
	econet_en751221_slm_wait_idle(qdma);
	writel(0, &qdma->slm.regs->enable);
	writel(0, &qdma->slm.regs->virt_size);
	writel(0, &qdma->slm.regs->phys_size);
	writel(0, &qdma->slm.regs->virt_base);
	writel(0, &qdma->slm.regs->phys_base);
	qdma->slm.enabled = false;


	qdma->slm.buf_size = 0;
	qdma->slm.dma_addr = 0;
}

static int econet_en751221_slm_init(struct airoha_qdma *qdma,
				    size_t virtual_size, dma_addr_t dma_addr,
				    u32 *hwf_data_addr)
{
	size_t physical_size = min_t(size_t, virtual_size,
				     EN751221_SLM_PHYS_SIZE);
	u32 glo_cfg;
	int ret;

	if (!IS_ALIGNED(virtual_size, EN751221_SLM_SECTOR_SIZE) ||
	    !IS_ALIGNED(physical_size, EN751221_SLM_SECTOR_SIZE))
		return -EINVAL;

	qdma->slm.regs = devm_ioremap(qdma->eth->dev, EN751221_SLM_BASE,
				      EN751221_SLM_REG_SIZE);
	if (!qdma->slm.regs)
		return dev_err_probe(qdma->eth->dev, -ENOMEM,
				     "failed to map EN751221 SLM registers\n");

	/*
	 * Boot2 sets GLO_CFG[0] when the image was built without SLM support.
	 * Do not clear it from Linux: the remaining GLO_CFG bits are undocumented
	 * and the board has already completed DRAM/arbiter initialisation.
	 */
	glo_cfg = readl(&qdma->slm.regs->glo_cfg);
	if (glo_cfg & EN751221_SLM_GLO_CFG_BYPASS) {
		dev_info(qdma->eth->dev,
			 "EN751221 SLM is bypassed by firmware (GLO_CFG=%08x), using DRAM HWF buffers\n",
			 glo_cfg);
		return -EOPNOTSUPP;
	}

	ret = econet_en751221_slm_wait_idle(qdma);
	if (ret)
		return ret;

	writel(0, &qdma->slm.regs->enable);

	qdma->slm.dma_addr = dma_addr;
	qdma->slm.buf_size = physical_size;

	writel(virtual_size / EN751221_SLM_SECTOR_SIZE,
	       &qdma->slm.regs->virt_size);
	writel(physical_size / EN751221_SLM_SECTOR_SIZE,
	       &qdma->slm.regs->phys_size);
	writel(EN751221_SLM_HWF_VIRT_BASE, &qdma->slm.regs->virt_base);
	writel(lower_32_bits(dma_addr), &qdma->slm.regs->phys_base);
	qdma->slm.enabled = true;
	writel(1, &qdma->slm.regs->enable);

	if (!(readl(&qdma->slm.regs->enable) & BIT(0))) {
		econet_en751221_slm_disable(qdma);
		return dev_err_probe(qdma->eth->dev, -EIO,
				     "failed to enable EN751221 SLM\n");
	}

	*hwf_data_addr = EN751221_SLM_HWF_VIRT_BASE;
	dev_info(qdma->eth->dev,
		 "QDMA1 SLM enabled: HWF 0x%08x+%zu KiB -> DMA %pad+%zu KiB\n",
		 EN751221_SLM_HWF_VIRT_BASE, virtual_size / SZ_1K,
		 &qdma->slm.dma_addr, physical_size / SZ_1K);

	return 0;
}

static int econet_qdma_init_hfwd(struct airoha_qdma *qdma)
{
	struct qregs_hwf_cfg1 cfg1;
	dma_addr_t dma_addr;
	u32 hwf_data_addr;
	struct hwf_cfg cfg;
	int ret, size, num_desc;

	ret = airoha_qdma_alloc_fwd_buf(qdma, &dma_addr, &num_desc);
	if (ret)
		return ret;

	hwf_data_addr = lower_32_bits(dma_addr);
	if (econet_en751221_use_slm(qdma)) {
		int slm_desc = min(num_desc, airoha_qdma_fwd_ndesc(qdma));

		size = qdma->fwd_buf_size * slm_desc;
		ret = econet_en751221_slm_init(qdma, size, dma_addr,
					       &hwf_data_addr);
		if (!ret)
			num_desc = slm_desc;
		else if (ret != -EOPNOTSUPP)
			return ret;
		/* Firmware bypasses SLM: use the full reserved DRAM region. */
	}

	econet_wreg(hwf_data_addr, &econet_qdma_regs(qdma)->hwf_data_addr);

	size = num_desc * sizeof(struct fwdesc);
	if (!dmam_alloc_coherent(qdma->eth->dev, size, &dma_addr, GFP_KERNEL))
		return -ENOMEM;

	econet_wreg(lower_32_bits(dma_addr), &econet_qdma_regs(qdma)->hwf_desc_addr);

	qdma->num_fwd_descs = num_desc;

	cfg = econet_rreg(&econet_qdma_regs(qdma)->hwf_cfg);
	set_qregs_hwf_cfg_pkt_sz(&cfg, QREGS_HWF_CFG_PKT_SZ_2048);
	set_qregs_hwf_cfg_low_th(&cfg,
				 min_t(int, airoha_qdma_fwd_threshold(qdma),
				       max_t(int, 1, num_desc >> 3)));
	econet_wreg(cfg, &econet_qdma_regs(qdma)->hwf_cfg);

	cfg1 = econet_rreg(&econet_qdma_regs(qdma)->hwf_cfg1);
	set_qregs_hwf_cfg1_fwd_desc_n(&cfg1, num_desc);
	set_qregs_hwf_cfg1_overhead_en(&cfg1, true);
	set_qregs_hwf_cfg1_overhead(&cfg1, qdma->id == 0 ? 0x14 : 0x18);
	set_qregs_hwf_cfg1_start(&cfg1, true);
	econet_wreg(cfg1, &econet_qdma_regs(qdma)->hwf_cfg1);

	ret = read_poll_timeout(econet_rreg, cfg1,
				!is_qregs_hwf_cfg1_start(&cfg1), USEC_PER_MSEC,
				30 * USEC_PER_MSEC, true,
				&econet_qdma_regs(qdma)->hwf_cfg1);
	if (ret)
		dev_err(qdma->eth->dev,
			"Error %pe waiting for HW forwarding engine to start",
			ERR_PTR(ret));
	return ret;
}

static void econet_init_en751221_qdma(struct airoha_qdma *qdma)
{
	struct qregs_tx_congest_cfg cngst_cfg;
	struct wrr_mode wrr = { 0 };
	u32 total_min, channel_min, queue_min;
	u32 total_max, channel_max, queue_max;
	u32 physical_size, val;

	/*
	 * Match the final PSE buffer policy observed on the production EN751221
	 * firmware.  Userspace retunes the initial SDK values before the system
	 * reaches its steady state: buffer control and estimation are enabled,
	 * DMA prefetch stays disabled, and LAN/WAN use distinct thresholds.
	 */
	val = econet_rreg(&econet_qdma_regs(qdma)->buf_usage_cfg);
	val &= ~(EN751221_PSE_BUF_CTRL_EN |
		 EN751221_PSE_BUF_PREFETCH_EN |
		 EN751221_PSE_BUF_ESTIMATE_EN |
		 EN751221_PSE_BUF_CH_THR_MASK |
		 EN751221_PSE_BUF_TOTAL_THR_MASK);
	val |= EN751221_PSE_BUF_CTRL_EN | EN751221_PSE_BUF_ESTIMATE_EN;
	if (qdma->id == 0) {
		val |= FIELD_PREP(EN751221_PSE_BUF_CH_THR_MASK, 16) |
		       FIELD_PREP(EN751221_PSE_BUF_TOTAL_THR_MASK, 128);
	} else {
		val |= FIELD_PREP(EN751221_PSE_BUF_CH_THR_MASK, 32) |
		       FIELD_PREP(EN751221_PSE_BUF_TOTAL_THR_MASK, 128);
	}
	econet_wreg(val, &econet_qdma_regs(qdma)->buf_usage_cfg);

	/* Match qdma_dev.c: 16-byte WRR scale, accounting weights by byte. */
	if (airoha_is(qdma->eth, econet_en751627, econet_en7528))
		set_qregs_wrr_mode_use_16b(&wrr, false);
	else
		set_qregs_wrr_mode_use_16b(&wrr, true);
	set_qregs_wrr_mode_by_byte(&wrr, true);
	econet_wreg(wrr, &econet_qdma_regs(qdma)->wrr_mode);

	/* The normal dynamic congestion profile uses the TX rate meter. */
	val = EN751221_TX_RATE_METER_EN |
	      FIELD_PREP(EN751221_TX_RATE_METER_DIV_MASK, 2) |
	      FIELD_PREP(EN751221_TX_RATE_METER_SLICE_MASK, 4000);
	econet_wreg(val, &econet_qdma_regs(qdma)->tx_meter_cfg);

	/*
	 * Start from qdma_set_txq_cngst_auto_config() so reduced fallback
	 * pools remain usable.  The production firmware retunes the total
	 * threshold after this initial auto profile, however, and the final
	 * values are materially larger than CONFIG_HWFWD_DSCP_NUM / 5.
	 */
	if (qdma->num_fwd_descs <= 256) {
		total_min = 48;
		channel_min = 2;
		queue_min = 2;
	} else {
		total_min = qdma->num_fwd_descs / 5;
		channel_min = qdma->num_fwd_descs / 14;
		queue_min = qdma->num_fwd_descs / 170;
	}

	physical_size = qdma->num_fwd_descs * qdma->fwd_buf_size;
	total_max = (physical_size - (physical_size >> 4)) >> 8;
	channel_max = total_max;
	queue_max = total_min;

	/* Final steady-state values captured from the shipping EN751221
	 * firmware.  Keep the auto profile for reduced/no-reserved-memory
	 * fallback pools, where these full-size thresholds would be invalid.
	 */
	if (qdma->fwd_buf_size == 2048 && qdma->id == 0 &&
	    qdma->num_fwd_descs == 1024) {
		total_min = 5120;
		total_max = 7680;
		channel_max = 7680;
		queue_max = 204;
	} else if (qdma->fwd_buf_size == 2048 && qdma->id == 1 &&
		   qdma->num_fwd_descs == 4096) {
		/*
		 * Upstream FoE flows enter this QDMA from a 1 Gbit/s LAN port
		 * and leave through GPON grants that drain at the line rate
		 * only in bursts. With the shipping thresholds (total min 819,
		 * channel min 160, queue 24..819) the dynamic congestion
		 * control drops ~0.9 % of a saturated upload at the HWF ingress
		 * (CDMA2_RXHWF_DROP_CNT), which halves TCP throughput for
		 * higher-RTT clients. Raise the minimum thresholds so line-rate
		 * bursts fit, while keeping the queue well inside the 4096
		 * descriptor pool and the drops enabled, so a stalled GPON
		 * link cannot back-pressure the frame engine.
		 */
		total_min = 4096;
		total_max = 15360;
		channel_min = 2048;
		channel_max = 15360;
		queue_min = 2048;
		queue_max = 4095;
	}

	airoha_wr((void __iomem *)&econet_qdma_regs(qdma)->tx_congest_thr, 0,
		  FIELD_PREP(EN751221_TXQ_MAX_THR_MASK, total_max) |
		  FIELD_PREP(EN751221_TXQ_MIN_THR_MASK, total_min));
	econet_wreg((u32)(FIELD_PREP(EN751221_TXQ_MAX_THR_MASK, channel_max) |
		     FIELD_PREP(EN751221_TXQ_MIN_THR_MASK, channel_min)),
		     &econet_qdma_regs(qdma)->tx_per_ch_dthr);
	econet_wreg((u32)(FIELD_PREP(EN751221_TXQ_MAX_THR_MASK, queue_max) |
		     FIELD_PREP(EN751221_TXQ_MIN_THR_MASK, queue_min)),
		     &econet_qdma_regs(qdma)->tx_per_q_dthr);

	/*
	 * Match the final production dynamic-congestion state: normal and DEI
	 * drops enabled, all three update triggers, 250 us tick and a 1/2 DEI
	 * threshold. The four TX-ring blocking bits stay clear.
	 */
	cngst_cfg = econet_rreg(&econet_qdma_regs(qdma)->tx_congest_cfg);
	set_qregs_tx_congest_cfg_tail_drop_en(&cngst_cfg, true);
	set_qregs_tx_congest_cfg_dei_drop_en(&cngst_cfg, true);
	set_qregs_tx_congest_cfg_dyncong_en(&cngst_cfg, true);
	set_qregs_tx_congest_cfg_max_thr_blk_tx1(&cngst_cfg, false);
	set_qregs_tx_congest_cfg_min_thr_blk_tx1(&cngst_cfg, false);
	set_qregs_tx_congest_cfg_max_thr_blk_tx0(&cngst_cfg, false);
	set_qregs_tx_congest_cfg_min_thr_blk_tx0(&cngst_cfg, false);
	set_qregs_tx_congest_cfg_dyncong_dei_scale(&cngst_cfg,
						   QREGS_TX_CONGEST_CFG_DYNCONG_DEI_SCALE_HALF);
	set_qregs_tx_congest_cfg_dyncong_upd_wrr(&cngst_cfg, true);
	set_qregs_tx_congest_cfg_dyncong_upd_txrx(&cngst_cfg, true);
	set_qregs_tx_congest_cfg_dyncong_upd_tick(&cngst_cfg, true);
	cngst_cfg.dyncong_tick = 250;
	econet_wreg(cngst_cfg, &econet_qdma_regs(qdma)->tx_congest_cfg);
}

static int econet_en751221_tx_rl_param(struct airoha_qdma *qdma,
				       u32 chan, u32 type, u32 val)
{
	void __iomem *reg = (void __iomem *)&econet_qdma_regs(qdma)->tx_limit_param;
	u32 cmd = EN751221_TX_RL_PARAM_RWCMD |
		  FIELD_PREP(EN751221_TX_RL_PARAM_TYPE, type) |
		  FIELD_PREP(EN751221_TX_RL_PARAM_CHAN, chan) |
		  FIELD_PREP(EN751221_TX_RL_PARAM_VALUE, val);
	u32 v;

	econet_wreg(cmd, &econet_qdma_regs(qdma)->tx_limit_param);
	return readl_poll_timeout(reg, v, v & EN751221_TX_RL_PARAM_DONE, 1,
				  10 * USEC_PER_MSEC);
}

/*
 * Pace LAN QDMA channels 0..4 just below the LAN port speed, as the
 * MitraStar stock firmware does: 970000 kbit/s with a 48500 byte burst
 * (25 kbit/s unit from a 320 us tick, 2-byte bucket scale).  Downstream
 * FoE flows to the switch go through this QDMA (fport 3 + QoS), so GPON
 * line-rate bursts wait in the DRAM HWF buffers instead of overflowing
 * the small packet buffer of the external MT7530.
 *
 * Enabling a channel first runs it with a 1 us tick and the largest PIR
 * for 100 ms, like qdma_set_tx_ratelimit() in the vendor SDK, so that its
 * token bucket starts full.
 */
static void econet_en751221_lan_tx_ratelimit(struct airoha_qdma *qdma)
{
	const u32 unit = 25, rate = 970000, chans = GENMASK(4, 0);
	const u32 pir = rate / unit, pbs = ((rate >> 1) + (rate >> 3)) / unit;
	u32 cfg = EN751221_TX_RL_EN |
		  FIELD_PREP(EN751221_TX_RL_BUCKET_SCALE, 1) |
		  FIELD_PREP(EN751221_TX_RL_TICKSEL, 8000 / unit);
	u32 prime = (cfg & ~EN751221_TX_RL_TICKSEL) |
		    FIELD_PREP(EN751221_TX_RL_TICKSEL, 1);
	u32 en = econet_rreg(&econet_qdma_regs(qdma)->ch_lim_en) | chans;
	int c, err = 0;

	econet_wreg(en, &econet_qdma_regs(qdma)->ch_lim_en);
	econet_wreg(prime, &econet_qdma_regs(qdma)->tx_limit_cfg);
	for (c = 0; c < 5; c++)
		err |= econet_en751221_tx_rl_param(qdma, c, EN751221_TX_RL_PIR,
						   0xffff);
	msleep(100);
	econet_wreg(cfg, &econet_qdma_regs(qdma)->tx_limit_cfg);
	for (c = 0; c < 5; c++) {
		err |= econet_en751221_tx_rl_param(qdma, c, EN751221_TX_RL_PIR,
						   pir);
		err |= econet_en751221_tx_rl_param(qdma, c, EN751221_TX_RL_PBS,
						   pbs);
	}
	if (err)
		dev_warn(qdma->eth->dev,
			 "LAN QDMA TX rate limit setup timed out\n");
}

static int econet_qdma_hw_init(struct airoha_qdma *qdma)
{
	struct qregs_qcfg qcfg;
	int i;

	for (i = 0; i < qdma->eth->soc->irq_banks; i++) {
		int j;

		/* Clear only status registers implemented by this QDMA. */
		for (j = 0; j < ECONET_QDMA_IRQ_REGS; j++) {
			if (qdma->irq_banks[i].status_reg[j])
				econet_wreg(0xffffffffU, qdma->irq_banks[i].status_reg[j]);
		}

		/* enable IRQs */
		for (j = 0; j < ECONET_QDMA_IRQ_REGS; j++) {
			u32 mask = 0;

			if (!qdma->irq_banks[i].mask_reg[j])
				continue;

			for (int k = 0; k < 32; k++) {
				union econet_irq_purpose p;
				union irq_bit bit = {
					.irq_idx = i,
					.reg_idx = j,
					.bit_idx = k,
				};
				u32 en = 0;

				if (!econet_valid_irq_bit(bit))
					continue;

				p = econet_irq_purpose(bit);

				if (airoha_is(qdma->eth, econet_en751221)) {
					/*
					 * Match qdma_dev.c's production mask. HWF
					 * EMPTY/LOW are status/debug conditions, not
					 * runtime interrupts; keeping them enabled while
					 * PPE consumes LMGR descriptors can cause a hard
					 * IRQ storm. Bit 9 is the vendor IRQ_FULL event,
					 * represented as NO_DSCP/DONE in our map.
					 */
					en |= p.type == IPS_DONE;
					en |= p.type == IPS_NO_DSCP &&
					      (p.source == IPSC_RX ||
					       p.source == IPSC_DONE);
					en |= p.type == IPS_ERR_COHERENT;
					en |= p.type == IPS_OVERFLOW;
				} else {
					/* RX and TX done */
					en |= (p.type == IPS_DONE);

					/* Running out of resources */
					en |= (p.type == IPS_NO_DSCP &&
					       p.source != IPSC_TX);
					en |= (p.type == IPS_LOW_DSCP &&
					       p.source != IPSC_TX);

					/* Error conditions */
					en |= (p.type == IPS_ERR_COHERENT);
					en |= (p.type == IPS_OVERFLOW);

					/* External hardware */
					/*
					 * Do not enable xPON aggregator sources here.
					 *
					 * SoCs whose xPON MAC interrupt is routed through
					 * QDMA enable the appropriate source explicitly via
					 * econet_qdma_set_xpon_irq_mips().
					 */
				}

				mask |= en << k;
			}

			qdma->irq_banks[i].irqmask[j] = mask;
			econet_wreg(mask, qdma->irq_banks[i].mask_reg[j]);
		}
	}

	qcfg = (struct qregs_qcfg) { 0 };
	set_qregs_qcfg_msg_word_swap(&qcfg, true);
	/* EN751627 uses the EN7528 family datapath for now, but the
	 * legacy QDMA descriptor endianness follows EN751221 instead.
	 * Keep the platform match local until EN751627 gets dedicated soc_data.
	 */
	set_qregs_qcfg_dscp_byte_swap(&qcfg,
		airoha_is(qdma->eth, econet_en751221, econet_en751627));
	set_qregs_qcfg_payload_byte_sw(&qcfg, true);
	if (airoha_is_econet(qdma->eth))
		set_qregs_qcfg_dma_pref(&qcfg, QREGS_QCFG_DMA_PREF_ROUND_ROBIN);
	else
		set_qregs_qcfg_dma_pref(&qcfg, QREGS_QCFG_DMA_PREF_TX1_FRX_TX0);
	/* Keep RX_2B_OFFSET disabled: the vendor's dedicated skb layout
	 * is incompatible with our recyclable page-pool fragments on
	 * non-coherent MIPS.
	 */
	set_qregs_qcfg_rx_2b_offset(&qcfg, false);
	set_qregs_qcfg_irq_en(&qcfg, true);
	set_qregs_qcfg_check_done(&qcfg, !airoha_is_econet(qdma->eth));
	set_qregs_qcfg_tx_wb_done(&qcfg, true);

	if (airoha_is(qdma->eth, econet_en751627, econet_en7528, econet_en751627) &&
	    qdma->id == 0)
		set_qregs_qcfg_tx_immediate_done(&qcfg, true);

	if (airoha_is(qdma->eth, econet_en751221)) {
		/*
		 * Stock QDMA_LAN uses TX_IMMEDIATE_DONE (0x9c180075), while
		 * QDMA_WAN uses SLM_RELEASE_EN (0x9c280075). RX_2B_OFFSET is
		 * intentionally kept controlled by cfg because the current
		 * page-pool RX layout cannot safely reproduce the vendor +2 DMA
		 * offset yet. Without that bit the expected values are
		 * 0x1c180075 and 0x1c280075 once DMA is enabled.
		 */
		if (qdma->id == 0)
			set_qregs_qcfg_tx_immediate_done(&qcfg, true);
		else
			set_qregs_qcfg_slm_release_en(&qcfg, true);
	}
	set_qregs_qcfg_burst_size(&qcfg, QREGS_QCFG_BURST_SIZE_128_BYTES);
	econet_wreg(qcfg, &econet_qdma_regs(qdma)->qdma_cfg);

	econet_wreg(0U, &econet_qdma_regs(qdma)->rx_int_delay);

	if (airoha_is(qdma->eth, econet_en751221)) {
		econet_init_en751221_qdma(qdma);
	} else {
		struct qregs_tx_congest_cfg cngst_cfg = { 0 };

		set_qregs_tx_congest_cfg_tail_drop_en(&cngst_cfg, true);
		set_qregs_tx_congest_cfg_dei_drop_en(&cngst_cfg, true);
		econet_wreg(cngst_cfg, &econet_qdma_regs(qdma)->tx_congest_cfg);
	}

	/*
	 * The vendor EN751221 LAN driver disables per-channel QDMA TX rate
	 * limiting for channels 0..4 of its CPU path when the external MT7530
	 * is used.  The LAN QDMA now also carries the hardware-forwarded
	 * downstream, which needs the limiter; any other QDMA gets the bits
	 * cleared instead of inheriting a stale bootloader configuration.
	 */
	if (qdma->id == 0 && airoha_is(qdma->eth, econet_en751221)) {
		econet_en751221_lan_tx_ratelimit(qdma);
	} else {
		u32 ch_lim_en = econet_rreg(&econet_qdma_regs(qdma)->ch_lim_en);

		ch_lim_en &= ~GENMASK(4, 0);
		econet_wreg(ch_lim_en, &econet_qdma_regs(qdma)->ch_lim_en);
	}

	return 0;
}

/* End init functions */

static void econet_qdma_destroy_rxq_locked(struct airoha_queue *q)
{
	int i;

	if (!q->page_pool)
		return;

	for (i = 0; i < q->ndesc; i++) {
		struct airoha_queue_entry *e = &q->entry[i];
		struct page *page;

		if (!e->dma_addr)
			continue;

		page = virt_to_head_page(e->buf);
		dma_sync_single_for_cpu(q->qdma->eth->dev, e->dma_addr, e->dma_len,
					page_pool_get_dma_dir(q->page_pool));
		page_pool_put_full_page(q->page_pool, page, false);
		e->dma_addr = 0;
		e->buf = NULL;
	}

	page_pool_destroy(q->page_pool);
	q->page_pool = NULL;
}

/*
 * Free the frames still on the TX rings. Only for teardown, with TX DMA, the
 * interrupts and NAPI off: the hardware keeps its ring position across a
 * stop and start, so the descriptors stay valid until then.
 */
static void econet_qdma_cleanup_tx(struct airoha_qdma *qdma)
{
	int i, j;

	for (i = 0; qdma->q_tx && i < qdma->eth->soc->tx_ring; i++) {
		struct airoha_queue *q = &qdma->q_tx[i];

		if (!q->entry)
			continue;

		guard(spinlock_bh)(&q->lock);
		for (j = 0; j < q->ndesc; j++) {
			struct airoha_queue_entry *e = &q->entry[j];

			if (!e->dma_len)
				continue;

			airoha_unmap_xmit_buf(qdma->eth, e);
			dev_kfree_skb_any(e->skb);
			memset(e, 0, sizeof(*e));

			list_add_tail(&e->list, &q->tx_list);
			q->queued--;
		}
	}
}

static int econet_qdma_destroy_locked(struct airoha_qdma *qdma)
{
	struct qregs_qcfg qcfg;
	int i;

	if (WARN_ON_ONCE(qdma->users))
		return -EBUSY;

	qcfg = econet_rreg(&econet_qdma_regs(qdma)->qdma_cfg);
	set_qregs_qcfg_irq_en(&qcfg, false);
	set_qregs_qcfg_rx_dma_en(&qcfg, false);
	set_qregs_qcfg_tx_dma_en(&qcfg, false);
	econet_wreg(qcfg, &econet_qdma_regs(qdma)->qdma_cfg);

	econet_en751221_slm_disable(qdma);

	for (i = 0; qdma->irq_banks && i < qdma->eth->soc->irq_banks; i++) {
		struct airoha_irq_bank *irq = &qdma->irq_banks[i];
		int j;

		for (j = 0; j < ECONET_QDMA_IRQ_REGS; j++) {
			irq->irqmask[j] = 0;
			if (irq->mask_reg[j])
				econet_wreg(0U, irq->mask_reg[j]);
		}

		if (irq->irq > 0)
			synchronize_irq(irq->irq);
	}

	for (i = 0; qdma->q_rx && i < qdma->eth->soc->rx_ring; i++) {
		struct airoha_queue *q = &qdma->q_rx[i];

		econet_qdma_destroy_rxq_locked(q);
		if (q->napi.dev)
			netif_napi_del(&q->napi);
	}

	for (i = 0; i < qdma->eth->soc->tx_irq_num; i++) {
		struct airoha_tx_irq_queue *q = &qdma->q_tx_irq[i];

		if (q->napi.dev)
			netif_napi_del(&q->napi);
	}

	econet_qdma_cleanup_tx(qdma);

	return 0;
}

static int econet_qdma_destroy(struct airoha_qdma *qdma)
{
	guard(mutex)(&qdma->legacy_lock);
	airoha_whnat_clear_qdma(qdma);

	return econet_qdma_destroy_locked(qdma);
}

static int airoha_qdma_mips_xmit(struct airoha_qdma *qdma,
				 struct sk_buff *skb, union desc_msg *msg, int qid)
{
	if (!airoha_has_legacy_qdma(qdma->eth))
		return -ENODEV;

	return econet_qdma_xmit_mips(qdma, skb, msg, qid);
}

static int airoha_whnat_modern_xmit(struct airoha_qdma *qdma,
				    struct sk_buff *skb)
{
	struct airoha_queue *q = &qdma->q_tx[0];
	struct airoha_queue_entry *e, *next;
	struct airoha_qdma_desc *desc;
	dma_addr_t addr;
	u32 msg0, msg1;
	u16 index;

	if (!airoha_is(qdma->eth, econet_en7580, airoha_en7523) || !q->ndesc ||
	    skb_is_nonlinear(skb) || !skb_headlen(skb))
		return -EOPNOTSUPP;

	guard(spinlock_bh)(&q->lock);
	if (q->ndesc - q->queued <= AIROHA_WHNAT_TX_RESERVE + 1)
		return -EAGAIN;

	addr = dma_map_single(qdma->eth->dev, skb->data, skb->len,
			      DMA_TO_DEVICE);
	if (dma_mapping_error(qdma->eth->dev, addr))
		return -ENOMEM;

	e = list_first_entry(&q->tx_list, struct airoha_queue_entry, list);
	desc = &q->desc[e - q->entry];
	list_del_init(&e->list);
	next = list_first_entry(&q->tx_list, struct airoha_queue_entry, list);
	index = next - q->entry;
	e->skb = skb;
	e->dma_addr = addr;
	e->dma_len = skb->len;
	e->dma_type = AIROHA_DMA_MAP_SINGLE;

	/* LAN QDMA channel 7 feeds the PPE; no netdev/BQL owns this skb. */
	msg0 = FIELD_PREP(QDMA_ETH_TXMSG_CHAN_MASK, 7);
	msg1 = FIELD_PREP(QDMA_ETH_TXMSG_METER_MASK, 0x7f);
	if (airoha_is(qdma->eth, airoha_en7523))
		msg1 |= FIELD_PREP(QDMA_ETH_TXMSG_FPORT_MASK, FE_PSE_PORT_PPE1) |
			QDMA_ETH_TXMSG_ACNT_G0_MASK | QDMA_ETH_TXMSG_ACNT_G1_MASK;
	else
		msg1 |= FIELD_PREP(EN7580_QDMA_ETH_TXMSG_FPORT_MASK, FE_PSE_PORT_PPE1) |
			GENMASK(9, 0);
	WRITE_ONCE(desc->ctrl,
		   cpu_to_le32(FIELD_PREP(EN7523_QDMA_DESC_LEN_MASK, skb->len)));
	WRITE_ONCE(desc->addr, cpu_to_le32(addr));
	WRITE_ONCE(desc->data,
		   cpu_to_le32(FIELD_PREP(QDMA_DESC_NEXT_ID_MASK, index)));
	WRITE_ONCE(desc->msg0, cpu_to_le32(msg0));
	WRITE_ONCE(desc->msg1, cpu_to_le32(msg1));
	q->queued++;
	dma_wmb();
	airoha_qdma_rmw(qdma, REG_TX_CPU_IDX(0), TX_RING_CPU_IDX_MASK,
			FIELD_PREP(TX_RING_CPU_IDX_MASK, index));

	return 0;
}

/*
 * Hand a WHNAT frame to the PPE the way the vendor driver does: LAN QDMA,
 * channel 7, queue 0. A return value >= 0 means the frame was queued.
 */
int airoha_whnat_qdma_xmit(struct airoha_qdma *qdma, struct sk_buff *skb)
{
	union desc_msg msg = {};
	int ret;

	if (qdma->id || !READ_ONCE(qdma->users))
		return -EOPNOTSUPP;
	if (!airoha_has_legacy_qdma(qdma->eth))
		return airoha_whnat_modern_xmit(qdma, skb);

	set_etx_channel(&msg.etx, 7);
	set_etx_queue(&msg.etx, 0);
	set_etx_fport(&msg.etx, ETX_FPORT_PPE);

	ret = econet_qdma_xmit_mips(qdma, skb, &msg, 0);
	/* Only zero and EBUSY denote an skb consumed by the descriptor ring. */
	return ret == 0 || ret == EBUSY ? ret : ret < 0 ? ret : -EIO;
}

static int airoha_qdma_mips_set_xpon_irq(struct airoha_qdma *qdma,
					 enum xpon_mode mode, bool enable)
{
	if (!airoha_has_legacy_qdma(qdma->eth))
		return -ENODEV;

	return econet_qdma_set_xpon_irq_mips(qdma, mode, enable);
}

static int airoha_qdma_get_mips_irqs(struct platform_device *pdev,
				      struct airoha_qdma *qdma, int *irqs)
{
	struct airoha_eth *eth = qdma->eth;
	int bank;

	for (bank = 0; bank < eth->soc->irq_banks; bank++) {
		char irq_name[16];
		int irq;

		snprintf(irq_name, sizeof(irq_name), "%s%d",
			 qdma->id ? "wan" : "lan", bank);
		irq = platform_get_irq_byname_optional(pdev, irq_name);
		if (irq == -ENXIO) {
			int irq_idx = qdma->id * eth->soc->irq_banks + bank;

			irq = platform_get_irq(pdev, irq_idx);
		}
		if (irq < 0)
			return dev_err_probe(eth->dev, irq,
					     "failed to get QDMA%u IRQ bank %d (%s)\n",
					     qdma->id, bank, irq_name);
		irqs[bank] = irq;
	}

	return 0;
}

static int econet_qdma_init_irqs(struct platform_device *pdev,
				 struct airoha_qdma *qdma)
{
	int irqs[ECONET_MAX_QDMA_IRQS] = {};
	int err;

	err = airoha_qdma_get_mips_irqs(pdev, qdma, irqs);
	if (err)
		return err;

	return econet_init_irqs(qdma->eth->dev, qdma, irqs);
}

/* Airoha QDMA backend. */
static int airoha_qdma_irq_reg_count(struct airoha_qdma *qdma)
{
	/* EN7580 and AN7552 have two status words per IRQ bank. */
	return airoha_is(qdma->eth, econet_en7580, airoha_an7552) ?
	       2 : QDMA_INT_REG_MAX;
}

static u32 airoha_qdma_rx_irq_mask(struct airoha_qdma *qdma, int bank)
{
	/* The 16-ring QDMA routes RX10..14 through the second IRQ bank. */
	if (airoha_is(qdma->eth, econet_en7580, airoha_an7552) && bank == 1)
		return GENMASK(14, 10);

	return RX_IRQ_BANK_PIN_MASK(bank);
}

static void airoha_qdma_set_irqmask(struct airoha_irq_bank *irq_bank,
				    int index, u32 clear, u32 set)
{
	struct airoha_qdma *qdma = irq_bank->qdma;
	int bank = irq_bank - &qdma->irq_banks[0];
	unsigned long flags;

	if (WARN_ON_ONCE(index >= airoha_qdma_irq_reg_count(qdma)))
		return;

	spin_lock_irqsave(&irq_bank->irq_lock, flags);

	irq_bank->irqmask[index] &= ~clear;
	irq_bank->irqmask[index] |= set;
	airoha_qdma_wr(qdma, REG_INT_ENABLE(bank, index),
		       irq_bank->irqmask[index]);
	/* Read irq_enable register in order to guarantee the update above
	 * completes in the spinlock critical section.
	 */
	airoha_qdma_rr(qdma, REG_INT_ENABLE(bank, index));

	spin_unlock_irqrestore(&irq_bank->irq_lock, flags);
}

static void airoha_qdma_irq_enable(struct airoha_irq_bank *irq_bank,
				   int index, u32 mask)
{
	airoha_qdma_set_irqmask(irq_bank, index, 0, mask);
}

static void airoha_qdma_irq_disable(struct airoha_irq_bank *irq_bank,
				    int index, u32 mask)
{
	airoha_qdma_set_irqmask(irq_bank, index, mask, 0);
}

static int airoha_qdma_fill_rx_queue(struct airoha_queue *q)
{
	struct airoha_qdma *qdma = q->qdma;
	int qid = q - &qdma->q_rx[0];
	int nframes = 0;

	while (q->queued < q->ndesc - 1) {
		struct airoha_queue_entry *e = &q->entry[q->head];
		struct airoha_qdma_desc *desc = &q->desc[q->head];
		struct page *page;
		int offset;
		u32 val;

		page = page_pool_dev_alloc_frag(q->page_pool, &offset,
						q->buf_size);
		if (!page)
			break;

		q->head = (q->head + 1) % q->ndesc;
		q->queued++;
		nframes++;

		/* Keep the skb head at the aligned fragment base and leave room
		 * for skb_shared_info beyond the DMA payload.
		 */
		e->buf = page_address(page) + offset + AIROHA_RX_HEADROOM;
		e->dma_addr = page_pool_get_dma_addr(page) + offset +
			      AIROHA_RX_HEADROOM;
		e->dma_len = SKB_WITH_OVERHEAD(AIROHA_RX_LEN(q->buf_size));

		WRITE_ONCE(desc->tcp_ts_reply, 0);
		val = airoha_is(qdma->eth, airoha_en7523, econet_en7580, airoha_an7552) ?
			FIELD_PREP(EN7523_QDMA_DESC_LEN_MASK, e->dma_len) :
			FIELD_PREP(QDMA_DESC_LEN_MASK, e->dma_len);
		WRITE_ONCE(desc->ctrl, cpu_to_le32(val));
		WRITE_ONCE(desc->addr, cpu_to_le32(e->dma_addr));
		val = FIELD_PREP(QDMA_DESC_NEXT_ID_MASK, q->head);
		WRITE_ONCE(desc->data, cpu_to_le32(val));
		WRITE_ONCE(desc->msg0, 0);
		WRITE_ONCE(desc->msg1, 0);
		WRITE_ONCE(desc->msg2, 0);
		WRITE_ONCE(desc->msg3, 0);
	}

	if (nframes) {
		/* Publish descriptor contents before handing ownership to DMA. */
		dma_wmb();
		airoha_qdma_rmw(qdma, REG_RX_CPU_IDX(qid),
				RX_RING_CPU_IDX_MASK,
				FIELD_PREP(RX_RING_CPU_IDX_MASK, q->head));
	}

	return nframes;
}

static struct airoha_gdm_dev *
airoha_qdma_get_xpon_dev(struct airoha_eth *eth)
{
	int i, j;

	for (i = 0; i < eth->soc->max_gdm_ports; i++) {
		struct airoha_gdm_port *port = eth->ports[i];

		if (!port || port->id != AIROHA_GDM2_IDX)
			continue;

		for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
			struct airoha_gdm_dev *dev = port->devs[j];

			if (dev &&
			    test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags))
				return dev;
		}
	}

	return ERR_PTR(-ENODEV);
}

static u32
airoha_qdma_get_rx_sport(struct airoha_eth *eth,
			 struct airoha_qdma_desc *desc)
{
	u32 msg1 = le32_to_cpu(READ_ONCE(desc->msg1));

	if (airoha_is(eth, econet_en7580, airoha_en7523))
		return FIELD_GET(EN7523_QDMA_ETH_RXMSG_SPORT_MASK, msg1);

	return FIELD_GET(QDMA_ETH_RXMSG_SPORT_MASK, msg1);
}

static struct airoha_gdm_dev *
airoha_qdma_get_gdm_dev(struct airoha_eth *eth, u32 sport)
{
	struct airoha_gdm_port *port;
	u16 p, d;

	if (!eth->soc->ops.get_dev_from_sport ||
	    eth->soc->ops.get_dev_from_sport(eth, sport, &p, &d))
		return ERR_PTR(-ENODEV);

	if (p >= eth->soc->max_gdm_ports)
		return ERR_PTR(-ENODEV);

	port = eth->ports[p];
	if (!port)
		return ERR_PTR(-ENODEV);

	if (d >= ARRAY_SIZE(port->devs))
		return ERR_PTR(-ENODEV);

	return port->devs[d] ? port->devs[d] : ERR_PTR(-ENODEV);
}

static struct airoha_gdm_dev *
airoha_qdma_get_rx_gdm_dev(struct airoha_qdma *qdma, u32 sport)
{
	struct airoha_eth *eth = qdma->eth;
	struct airoha_gdm_port *port;

	if (!airoha_is(eth, airoha_en7523) || qdma->id ||
	    sport != FE_PSE_PORT_CDM1 || !airoha_whnat_active())
		return airoha_qdma_get_gdm_dev(eth, sport);

	/* CPU-origin PPE misses borrow GDM1 until WHNAT restores the vif. */
	port = eth->ports[0];
	return port && port->devs[0] ? port->devs[0] : ERR_PTR(-ENODEV);
}

static int airoha_qdma_lro_rx_skb(struct airoha_queue *q,
				  struct airoha_qdma_desc *desc,
				  u32 msg1, u32 len)
{
	u32 th_off, tcp_ack_seq, data_off, agg_count = 1;
	u32 msg2 = le32_to_cpu(READ_ONCE(desc->msg2));
	struct skb_shared_info *shinfo;
	struct sk_buff *skb = q->skb;
	u16 tcp_win, l2_len;
	struct tcphdr *th;
	bool ipv4, ipv6;

	if (airoha_qdma_is_lro_queue(q)) {
		agg_count = FIELD_GET(QDMA_ETH_RXMSG_AGG_COUNT_MASK, msg2);
		if (agg_count > AIROHA_RXQ_LRO_MAX_AGG_COUNT)
			return -EINVAL;
	}

	if (likely(agg_count <= 1)) /* not LRO */
		return 0;

	switch (q->qdma->eth->soc->version) {
	case econet_en751221:
	case econet_en751627:
	case econet_en7528:
	case econet_en7580:
		return -EINVAL;
	case airoha_en7523:
		ipv4 = FIELD_GET(EN7523_QDMA_ETH_RXMSG_IP4_MASK, msg1);
		ipv6 = FIELD_GET(EN7523_QDMA_ETH_RXMSG_IP6_MASK, msg1);
		break;
	case airoha_en7581:
	case airoha_an7583:
	case airoha_an7552:
	default:
		ipv4 = FIELD_GET(QDMA_ETH_RXMSG_IP4_MASK, msg1);
		ipv6 = FIELD_GET(QDMA_ETH_RXMSG_IP6_MASK, msg1);
		break;
	}
	if (!ipv4 && !ipv6)
		return 0;

	l2_len = FIELD_GET(QDMA_ETH_RXMSG_L2_LEN_MASK, msg2);

	if (ipv4) {
		struct iphdr *iph, _iph;

		iph = skb_header_pointer(skb, l2_len, sizeof(*iph), &_iph);
		if (!iph)
			return -EINVAL;

		if (iph->protocol != IPPROTO_TCP)
			return -EINVAL;

		if (iph->ihl < 5)
			return -EINVAL;

		th_off = l2_len + (iph->ihl << 2);
		if (!pskb_may_pull(skb, th_off))
			return -EINVAL;

		iph = (struct iphdr *)(skb->data + l2_len);
		iph->tot_len = cpu_to_be16(len - l2_len);
		iph->check = 0;
		iph->check = ip_fast_csum((void *)iph, iph->ihl);
	} else {
		struct ipv6hdr *ip6h;

		th_off = l2_len + sizeof(*ip6h);
		if (!pskb_may_pull(skb, th_off))
			return -EINVAL;

		ip6h = (struct ipv6hdr *)(skb->data + l2_len);
		if (ip6h->nexthdr != NEXTHDR_TCP)
			return -EINVAL;

		ip6h->payload_len = cpu_to_be16(len - th_off);
	}

	data_off = th_off + sizeof(*th);
	if (len < data_off)
		return -EINVAL;

	if (!pskb_may_pull(skb, data_off))
		return -EINVAL;

	th = (struct tcphdr *)(skb->data + th_off);
	if (th->doff < 5)
		return -EINVAL;

	data_off = th_off + (th->doff << 2);
	if (len <= data_off)
		return -EINVAL;

	tcp_win = FIELD_GET(QDMA_ETH_RXMSG_TCP_WIN_MASK,
			    le32_to_cpu(READ_ONCE(desc->msg3)));
	tcp_ack_seq = le32_to_cpu(READ_ONCE(desc->data));
	th->ack_seq = cpu_to_be32(tcp_ack_seq);
	th->window = cpu_to_be16(tcp_win);

	/* Check tcp timestamp option */
	if (th->doff == (sizeof(*th) + TCPOLEN_TSTAMP_ALIGNED) / 4) {
		u32 topt;

		if (!pskb_may_pull(skb, data_off))
			return -EINVAL;

		th = (struct tcphdr *)(skb->data + th_off);
		topt = get_unaligned_be32(th + 1);
		if (topt == ((TCPOPT_NOP << 24) | (TCPOPT_NOP << 16) |
			     (TCPOPT_TIMESTAMP << 8) | TCPOLEN_TIMESTAMP)) {
			u8 *ptr = (u8 *)th + sizeof(*th) + 2 * sizeof(__be32);
			__le32 tcp_ts_reply = READ_ONCE(desc->tcp_ts_reply);

			/* The field is pre-zeroed in the posted descriptor,
			 * so a non-zero value is the hardware confirming the
			 * timestamp echo reply is valid. Leave TSecr
			 * untouched otherwise, since the hardware may not
			 * populate it for every aggregate.
			 */
			if (tcp_ts_reply)
				put_unaligned_be32(le32_to_cpu(tcp_ts_reply),
						   ptr);
		}
	}

	if (ipv4) {
		struct iphdr *iph = (struct iphdr *)(skb->data + l2_len);

		th->check = ~tcp_v4_check(len - th_off, iph->saddr,
					  iph->daddr, 0);
	} else {
		struct ipv6hdr *ip6h = (struct ipv6hdr *)(skb->data + l2_len);

		th->check = ~tcp_v6_check(len - th_off, &ip6h->saddr,
					  &ip6h->daddr, 0);
	}

	shinfo = skb_shinfo(skb);
	shinfo->gso_type = ipv4 ? SKB_GSO_TCPV4 : SKB_GSO_TCPV6;
	shinfo->gso_type |= SKB_GSO_DODGY;
	shinfo->gso_size = DIV_ROUND_UP(len - data_off, agg_count);
	shinfo->gso_segs = agg_count;

	skb->csum_start = skb_headroom(skb) + th_off;
	skb->csum_offset = offsetof(struct tcphdr, check);
	skb->ip_summed = CHECKSUM_PARTIAL;

	return 0;
}

static bool airoha_qdma_rx_checksum_ok(struct airoha_eth *eth,
				       struct airoha_qdma_desc *desc)
{
	u32 msg1 = le32_to_cpu(READ_ONCE(desc->msg1));
	u32 ip4, ip6, ip4_fault, l4_valid, l4_fault;

	if (airoha_is(eth, airoha_en7523, econet_en7580)) {
		ip4 = msg1 & EN7523_QDMA_ETH_RXMSG_IP4_MASK;
		ip6 = msg1 & EN7523_QDMA_ETH_RXMSG_IP6_MASK;
		ip4_fault = msg1 & EN7523_QDMA_ETH_RXMSG_IP4F_MASK;
		l4_valid = msg1 & EN7523_QDMA_ETH_RXMSG_L4_VALID_MASK;
		l4_fault = msg1 & EN7523_QDMA_ETH_RXMSG_L4F_MASK;
	} else {
		ip4 = msg1 & QDMA_ETH_RXMSG_IP4_MASK;
		ip6 = msg1 & QDMA_ETH_RXMSG_IP6_MASK;
		ip4_fault = msg1 & QDMA_ETH_RXMSG_IP4F_MASK;
		l4_valid = msg1 & QDMA_ETH_RXMSG_L4_VALID_MASK;
		l4_fault = msg1 & QDMA_ETH_RXMSG_L4F_MASK;
	}

	return (ip4 || ip6) && l4_valid && !ip4_fault && !l4_fault;
}

#define AIROHA_XPON_DATA_DUMP_LEN	128

static bool airoha_qdma_foe_entry_is_valid(struct airoha_eth *eth, u32 hash)
{
	return airoha_is(eth, airoha_en7523, econet_en7580) ?
	       hash != EN7523_AIROHA_RXD4_FOE_ENTRY_INVALID :
	       hash != AN7581_AIROHA_RXD4_FOE_ENTRY_INVALID;
}

static bool airoha_qdma_should_check_ppe_skb(struct airoha_eth *eth,
					     u32 reason)
{
	if (reason == AIROHA_PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED)
		return true;

	if (!airoha_is(eth, airoha_en7523, airoha_an7552))
		return false;

	return reason == AIROHA_PPE_CPU_REASON_HIT_UNBIND ||
	       reason == AIROHA_PPE_CPU_REASON_FOE_UNHIT;
}

static struct airoha_qdma_desc *
airoha_qdma_rx_frame_desc(struct airoha_queue *q,
			  struct airoha_qdma_desc *desc,
			  struct airoha_qdma_desc *frame_desc)
{
	if (!airoha_is(q->qdma->eth, econet_en7580, airoha_en7581,
		       airoha_an7583))
		return desc;

	/* Continuation descriptors can have a different SPORT and tag.
	 * Save the first descriptor's metadata across polls and ring refills.
	 */
	if (!q->skb) {
		q->rx_ctrl = READ_ONCE(desc->ctrl);
		q->rx_msg[0] = READ_ONCE(desc->msg0);
		q->rx_msg[1] = READ_ONCE(desc->msg1);
		q->rx_msg[2] = READ_ONCE(desc->msg2);
		q->rx_msg[3] = READ_ONCE(desc->msg3);
	}

	*frame_desc = (struct airoha_qdma_desc) {
		.ctrl = q->rx_ctrl,
		.msg0 = q->rx_msg[0],
		.msg1 = q->rx_msg[1],
		.msg2 = q->rx_msg[2],
		.msg3 = q->rx_msg[3],
	};

	return frame_desc;
}

/*
 * ME 78 downstream strip: drop the OLT's tag, so untagged pon0 users get
 * untagged frames, unless a VLAN device (pon0.<VID>, or one on a bridge
 * above pon0) still wants that VLAN.  Frees the skb only on failure.
 */
static struct sk_buff *airoha_xpon_rx_untag(struct airoha_gdm_dev *dev,
					    struct net_device *netdev,
					    struct sk_buff *skb)
{
	u16 vid = READ_ONCE(dev->xpon_strip_vid);
	const struct vlan_hdr *vhdr;
	bool wanted;

	if (!vid || skb->protocol != htons(ETH_P_8021Q) ||
	    !pskb_may_pull(skb, VLAN_HLEN))
		return skb;
	vhdr = (const struct vlan_hdr *)skb->data;
	if ((ntohs(vhdr->h_vlan_TCI) & VLAN_VID_MASK) != vid)
		return skb;

	rcu_read_lock();
	wanted = __vlan_find_dev_deep_rcu(netdev, htons(ETH_P_8021Q), vid);
	rcu_read_unlock();
	if (wanted)
		return skb;

	skb = skb_vlan_untag(skb);
	if (skb)
		__vlan_hwaccel_clear_tag(skb);
	return skb;
}

static int airoha_qdma_rx_process(struct airoha_queue *q, int budget)
{
	enum dma_data_direction dir = page_pool_get_dma_dir(q->page_pool);
	int qid = q - &q->qdma->q_rx[0], done = 0;
	struct airoha_eth *eth = q->qdma->eth;

	while (done < budget) {
		struct airoha_queue_entry *e = &q->entry[q->tail];
		struct airoha_qdma_desc *desc = &q->desc[q->tail];
		struct airoha_qdma_desc frame_desc;
		u32 hash, reason, msg0, msg1, desc_ctrl;
		struct airoha_gdm_dev *dev;
		struct net_device *netdev;
		bool xpon_oam;
		int len;
		struct page *page;

		desc_ctrl = le32_to_cpu(READ_ONCE(desc->ctrl));
		if (!(desc_ctrl & QDMA_DESC_DONE_MASK))
			break;

		dma_rmb();

		q->tail = (q->tail + 1) % q->ndesc;
		q->queued--;

		dma_sync_single_for_cpu(eth->dev, e->dma_addr, e->dma_len, dir);

		page = virt_to_head_page(e->buf);
		len = airoha_is(eth, airoha_en7523, econet_en7580, airoha_an7552) ?
			FIELD_GET(EN7523_QDMA_DESC_LEN_MASK, desc_ctrl) :
			FIELD_GET(QDMA_DESC_LEN_MASK, desc_ctrl);
		if (!len || len > e->dma_len)
			goto free_frag;

		desc = airoha_qdma_rx_frame_desc(q, desc, &frame_desc);
		msg0 = le32_to_cpu(READ_ONCE(desc->msg0));
		if (eth->soc->gpon_metadata &&
		    q - &q->qdma->q_rx[0] == 15) {
			u32 msg2 = le32_to_cpu(READ_ONCE(desc->msg2));
			u32 msg3 = le32_to_cpu(READ_ONCE(desc->msg3));
			unsigned int channel, gem_port_id;

			msg1 = le32_to_cpu(READ_ONCE(desc->msg1));
			channel = FIELD_GET(EN7523_QDMA_ETH_RXMSG_CHAN_MASK, msg0);
			gem_port_id = FIELD_GET(EN7523_QDMA_ETH_RXMSG_GEM_MASK, msg0);
			dev_dbg_ratelimited(eth->dev,
					    "QDMA RX15 descriptor: len=%d ctrl=%#010x msg=%#010x/%#010x/%#010x/%#010x oam=%u channel=%u gem=%u no-mic=%u\n",
					     len, desc_ctrl, msg0, msg1, msg2, msg3,
					     !!(msg0 & EN7523_QDMA_ETH_RXMSG_OAM_MASK),
					     channel, gem_port_id,
					     !!(msg0 & EN7523_QDMA_ETH_RXMSG_NO_MIC_MASK));
		}
		xpon_oam = eth->soc->gpon_metadata &&
			   (msg0 & EN7523_QDMA_ETH_RXMSG_OAM_MASK);

		/* GPON OAM descriptors are not required to carry an Ethernet
		 * source port. Resolve them through the registered xPON GDM2
		 * provider before applying the normal source-port decoder.
		 */
		if (xpon_oam)
			dev = airoha_qdma_get_xpon_dev(eth);
		else
			dev = airoha_qdma_get_rx_gdm_dev(
				q->qdma, airoha_qdma_get_rx_sport(eth, desc));
		if (IS_ERR(dev)) {
			if (xpon_oam)
				dev_warn_ratelimited(eth->dev,
						     "xPON OAM RX dropped: no managed GDM2 ring=%td len=%d msg0=%#010x msg1=%#010x\n",
					q - &q->qdma->q_rx[0], len, msg0,
					le32_to_cpu(READ_ONCE(desc->msg1)));
			goto free_frag;
		}

		msg1 = le32_to_cpu(READ_ONCE(desc->msg1));
		netdev = netdev_from_priv(dev);

		if (!q->skb) { /* first buffer */
			q->skb = napi_build_skb(e->buf - AIROHA_RX_HEADROOM,
						q->buf_size);
			if (!q->skb)
				goto free_frag;

			skb_reserve(q->skb, AIROHA_RX_HEADROOM);
			__skb_put(q->skb, len);
			skb_mark_for_recycle(q->skb);
			q->skb->dev = netdev;
			if ((netdev->features & NETIF_F_RXCSUM) &&
			    airoha_qdma_rx_checksum_ok(eth, desc))
				q->skb->ip_summed = CHECKSUM_UNNECESSARY;
			else
				q->skb->ip_summed = CHECKSUM_NONE;
			skb_record_rx_queue(q->skb, qid);

			if (!xpon_oam &&
			    airoha_qdma_lro_rx_skb(q, desc, msg1, len)) {
				dev_core_stats_rx_dropped_inc(netdev);
				dev_kfree_skb(q->skb);
				q->skb = NULL;
				continue;
			}

			if (xpon_oam) {
				skb_reset_mac_header(q->skb);
				q->skb->protocol = 0;
			} else {
				q->skb->protocol = eth_type_trans(q->skb, netdev);
			}
		} else { /* scattered frame */
			struct skb_shared_info *shinfo = skb_shinfo(q->skb);
			int nr_frags = shinfo->nr_frags;

			if (nr_frags >= ARRAY_SIZE(shinfo->frags))
				goto free_frag;

			skb_add_rx_frag(q->skb, nr_frags, page,
					e->buf - page_address(page), len,
					q->buf_size);
		}

		if (FIELD_GET(QDMA_DESC_MORE_MASK, desc_ctrl))
			continue;

		if (eth->soc->gpon_metadata) {
			struct airoha_xpon_oam_handler *handler;

			if (xpon_oam) {
				u32 msg2 = le32_to_cpu(READ_ONCE(desc->msg2));
				u32 msg3 = le32_to_cpu(READ_ONCE(desc->msg3));
				u16 gem_port_id, channel, sport;
				u32 flags = 0, skb_len;
				bool consumed = false;

				gem_port_id = FIELD_GET(EN7523_QDMA_ETH_RXMSG_GEM_MASK,
							msg0);
				channel = FIELD_GET(EN7523_QDMA_ETH_RXMSG_CHAN_MASK,
						    msg0);
				msg1 = le32_to_cpu(READ_ONCE(desc->msg1));
				sport = airoha_qdma_get_rx_sport(eth, desc);
				if (!(msg0 & EN7523_QDMA_ETH_RXMSG_NO_MIC_MASK))
					flags |= AIROHA_XPON_OAM_RX_F_MIC_PRESENT;
				if (!(msg0 & EN7523_QDMA_ETH_RXMSG_CRC_ERR_MASK))
					flags |= AIROHA_XPON_OAM_RX_F_MIC_VALID;
				else
					flags |= AIROHA_XPON_OAM_RX_F_CRC_ERROR;

				skb_len = q->skb->len;
				atomic64_inc(&dev->xpon_oam_rx_packets);
				atomic64_add(skb_len, &dev->xpon_oam_rx_bytes);

				rcu_read_lock();
				if (dev->xpon_netlink) {
					u32 ctrl_flags = xpon_tech_is_ieee(
						(enum xpon_tech)READ_ONCE(dev->xpon_mode)) ?
						XPON_CTRL_F_OAM : XPON_CTRL_F_OMCI;

					if (flags & AIROHA_XPON_OAM_RX_F_MIC_PRESENT)
						ctrl_flags |= XPON_CTRL_F_MIC_PRESENT;
					if (flags & AIROHA_XPON_OAM_RX_F_MIC_VALID)
						ctrl_flags |= XPON_CTRL_F_MIC_VALID;
					if (flags & AIROHA_XPON_OAM_RX_F_CRC_ERROR)
						ctrl_flags |= XPON_CTRL_F_CRC_ERROR;
					consumed = xpon_netdev_rx_ctrl(dev->xpon_netlink,
								       q->skb,
								       gem_port_id,
								       channel,
								       ctrl_flags);
				} else {
					handler = rcu_dereference(dev->xpon_oam);
					if (handler && handler->rx)
						consumed = handler->rx(handler->priv,
								       q->skb, channel,
								       gem_port_id, flags);
					else
						atomic64_inc(&dev->xpon_oam_rx_no_handler);
				}
				rcu_read_unlock();

				if (consumed) {
					atomic64_inc(&dev->xpon_oam_rx_delivered);
				} else {
					atomic64_inc(&dev->xpon_oam_rx_dropped);
					dev_kfree_skb_any(q->skb);
				}

				dev_dbg_ratelimited(&netdev->dev,
						    "xPON OAM RX: ring=%td len=%u msg=%#010x/%#010x/%#010x/%#010x sport=%u channel=%u gem=%u no-mic=%u crc=%u runt=%u long=%u consumed=%u totals=%lld/%lld/%lld\n",
					q - &q->qdma->q_rx[0], skb_len,
					msg0, msg1, msg2, msg3, sport, channel,
					gem_port_id,
					!!(msg0 & EN7523_QDMA_ETH_RXMSG_NO_MIC_MASK),
					!!(msg0 & EN7523_QDMA_ETH_RXMSG_CRC_ERR_MASK),
					!!(msg0 & EN7523_QDMA_ETH_RXMSG_RUNT_MASK),
					!!(msg0 & EN7523_QDMA_ETH_RXMSG_LONG_MASK),
					consumed,
					(long long)atomic64_read(&dev->xpon_oam_rx_packets),
					(long long)atomic64_read(&dev->xpon_oam_rx_delivered),
					(long long)atomic64_read(&dev->xpon_oam_rx_dropped));

				q->skb = NULL;
				done++;
				continue;
			}
		}

		if (airoha_is(eth, airoha_an7552)) {
			msg1 = le32_to_cpu(READ_ONCE(desc->msg1));
			hash = FIELD_GET(QDMA_ETH_RXMSG_PPE_ENTRY_MASK, msg1);
			reason = FIELD_GET(QDMA_ETH_RXMSG_CRSN_MASK, msg1);
			if (airoha_qdma_foe_entry_is_valid(eth, hash) &&
			    reason == AIROHA_PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED)
				airoha_ppe_check_lro(q->qdma, q->skb, hash);
		}

		if (netdev_uses_dsa(netdev)) {
			struct airoha_gdm_port *port = dev->port;
			u32 msg0, sptag, sport;

			/* PPE module requires untagged packets to work
			 * properly and it provides DSA port index via the
			 * DMA descriptor. Report DSA tag to the DSA stack
			 * via skb dst info.
			 */
			msg0 = le32_to_cpu(READ_ONCE(desc->msg0));
			if (airoha_is(eth, econet_en7580)) {
				sptag = FIELD_GET(EN7580_QDMA_ETH_RXMSG_SPTAG,
						  msg0);
				sport = airoha_qdma_get_rx_sport(eth, desc);

				/* MT7530 ingress SPORT 0x10..0x14 = ports 0..4. */
				if (sport >= 0x10 && sport <= 0x14)
					sptag = sport - 0x10;
			} else {
				sptag = FIELD_GET(QDMA_ETH_RXMSG_SPTAG, msg0);
			}

			if (sptag < ARRAY_SIZE(port->dsa_meta) &&
			    port->dsa_meta[sptag])
				skb_dst_set_noref(q->skb,
						  &port->dsa_meta[sptag]->dst);
		}

		hash = airoha_is(eth, airoha_en7523, econet_en7580) ?
		       FIELD_GET(EN7523_QDMA_ETH_RXMSG_PPE_ENTRY_MASK, msg1) :
		       FIELD_GET(AIROHA_RXD4_FOE_ENTRY, msg1);

		reason = airoha_is(eth, airoha_en7523, econet_en7580) ?
			 FIELD_GET(EN7523_QDMA_ETH_RXMSG_CRSN_MASK, msg1) :
			 FIELD_GET(AIROHA_RXD4_PPE_CPU_REASON, msg1);

		if (airoha_qdma_foe_entry_is_valid(eth, hash))
			skb_set_hash(q->skb, jhash_1word(hash, 0),
				     PKT_HASH_TYPE_L4);

		if (airoha_whnat_active()) {
			bool consumed;

			skb_push(q->skb, ETH_HLEN);
			consumed = airoha_whnat_rx(q->skb, &q->napi, q->qdma->id,
						   airoha_qdma_get_rx_sport(eth, desc),
						   reason, hash, NULL);
			if (consumed) {
				q->skb = NULL;
				done++;
				continue;
			}
			skb_pull(q->skb, ETH_HLEN);
		}

		if (airoha_qdma_foe_entry_is_valid(eth, hash) &&
		    airoha_qdma_should_check_ppe_skb(eth, reason)) {
			u16 ingress_gem = AIROHA_PPE_RX_GEM_NONE;

			if (eth->soc->gpon_metadata &&
			    test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags) &&
			    READ_ONCE(dev->xpon_mode) == XPON_MODE_GPON)
				ingress_gem = FIELD_GET(EN7523_QDMA_ETH_RXMSG_GEM_MASK, msg0);
			airoha_ppe_check_xpon_skb(&eth->ppe->common.dev, q->skb, hash,
						  ingress_gem);
		}

		if (eth->soc->gpon_metadata &&
		    test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags)) {
			bool consumed;
			u8 channel = FIELD_GET(EN7523_QDMA_ETH_RXMSG_CHAN_MASK, msg0);
			u16 gem = FIELD_GET(EN7523_QDMA_ETH_RXMSG_GEM_MASK, msg0);

			skb_push(q->skb, ETH_HLEN);
			consumed = airoha_xpon_receive_data(dev, q->skb, channel, gem);
			if (consumed) {
				q->skb = NULL;
				done++;
				continue;
			}
			skb_pull(q->skb, ETH_HLEN);
		}

		q->skb = airoha_xpon_rx_untag(dev, netdev, q->skb);
		if (!q->skb) {
			done++;
			continue;
		}

		done++;
		napi_gro_receive(&q->napi, q->skb);
		q->skb = NULL;
		continue;
free_frag:
		if (q->skb) {
			dev_kfree_skb(q->skb);
			q->skb = NULL;
		}
		page_pool_put_full_page(q->page_pool, page, true);
	}
	airoha_qdma_fill_rx_queue(q);

	return done;
}

static int airoha_qdma_rx_napi_poll(struct napi_struct *napi, int budget)
{
	struct airoha_queue *q = container_of(napi, struct airoha_queue, napi);
	int cur, done = 0;

	do {
		cur = airoha_qdma_rx_process(q, budget - done);
		done += cur;
	} while (cur && done < budget);

	if (done < budget && napi_complete(napi)) {
		struct airoha_qdma *qdma = q->qdma;
		int i, qid = q - &qdma->q_rx[0];
		int intr_reg = qid < RX_DONE_HIGH_OFFSET ? QDMA_INT_REG_IDX1
							 : QDMA_INT_REG_IDX2;

		for (i = 0; i < qdma->eth->soc->irq_banks; i++) {
			if (!(BIT(qid) & airoha_qdma_rx_irq_mask(qdma, i)))
				continue;

			airoha_qdma_irq_enable(&qdma->irq_banks[i], intr_reg,
					       BIT(qid % RX_DONE_HIGH_OFFSET));
		}
	}

	return done;
}

static int airoha_qdma_init_rx_queue(struct airoha_queue *q,
				     struct airoha_qdma *qdma, int ndesc)
{
	struct page_pool_params pp_params = {
		.pool_size = 256,
		.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		.dma_dir = DMA_FROM_DEVICE,
		.nid = NUMA_NO_NODE,
		.dev = qdma->eth->dev,
		.napi = &q->napi,
	};
	struct airoha_eth *eth = qdma->eth;
	int qid = q - &qdma->q_rx[0], thr;
	dma_addr_t dma_addr;
	bool lro_q;

	q->qdma = qdma;
	lro_q = airoha_qdma_is_lro_queue(q);

	q->entry = devm_kzalloc(eth->dev, ndesc * sizeof(*q->entry),
				GFP_KERNEL);
	if (!q->entry)
		return -ENOMEM;

	q->desc = dmam_alloc_coherent(eth->dev, ndesc * sizeof(*q->desc),
				      &dma_addr, GFP_KERNEL);
	if (!q->desc)
		return -ENOMEM;

	pp_params.order = lro_q ?
		(airoha_is(eth, airoha_en7523, airoha_an7552) ?
		 EN7523_AIROHA_LRO_PAGE_ORDER :
		 AIROHA_LRO_PAGE_ORDER) : 0;
	pp_params.max_len = PAGE_SIZE << pp_params.order;

	q->page_pool = page_pool_create(&pp_params);
	if (IS_ERR(q->page_pool)) {
		int err = PTR_ERR(q->page_pool);

		q->page_pool = NULL;
		return err;
	}

	if (lro_q && airoha_is(eth, airoha_en7523))
		q->buf_size = SKB_HEAD_ALIGN(EN7523_AIROHA_RXQ_LRO_MAX_AGG_SIZE);
	else if (lro_q && airoha_is(eth, airoha_an7552))
		q->buf_size = SKB_HEAD_ALIGN(EN7523_AIROHA_RXQ_LRO_MAX_AGG_SIZE +
					   sizeof(struct skb_shared_info));
	else
		q->buf_size = lro_q ? pp_params.max_len : pp_params.max_len / 2;
	q->ndesc = ndesc;
	netif_napi_add(eth->napi_dev, &q->napi, airoha_qdma_rx_napi_poll);

	airoha_qdma_wr(qdma, REG_RX_RING_BASE(qid), dma_addr);
	airoha_qdma_rmw(qdma, REG_RX_RING_SIZE(qid),
			RX_RING_SIZE_MASK,
			FIELD_PREP(RX_RING_SIZE_MASK, ndesc));

	thr = clamp(ndesc >> 3, 1, 32);
	airoha_qdma_rmw(qdma, REG_RX_RING_SIZE(qid), RX_RING_THR_MASK,
			FIELD_PREP(RX_RING_THR_MASK, thr));
	airoha_qdma_rmw(qdma, REG_RX_DMA_IDX(qid), RX_RING_DMA_IDX_MASK,
			FIELD_PREP(RX_RING_DMA_IDX_MASK, q->head));
	if (lro_q || (airoha_is(eth, airoha_en7523, airoha_en7581,
				airoha_an7583) && qid == 15))
		airoha_qdma_clear(qdma, REG_RX_SCATTER_CFG(qid),
				  RX_RING_SG_EN_MASK);
	else
		airoha_qdma_set(qdma, REG_RX_SCATTER_CFG(qid),
				RX_RING_SG_EN_MASK);

	airoha_qdma_fill_rx_queue(q);

	return 0;
}

static void airoha_qdma_cleanup_rx_queue(struct airoha_queue *q)
{
	struct airoha_qdma *qdma = q->qdma;
	struct airoha_eth *eth = qdma->eth;
	int qid = q - &qdma->q_rx[0];

	while (q->queued) {
		struct airoha_queue_entry *e = &q->entry[q->tail];
		struct airoha_qdma_desc *desc = &q->desc[q->tail];
		struct page *page = virt_to_head_page(e->buf);

		dma_sync_single_for_cpu(eth->dev, e->dma_addr, e->dma_len,
					page_pool_get_dma_dir(q->page_pool));
		page_pool_put_full_page(q->page_pool, page, false);
		/* Reset DMA descriptor */
		WRITE_ONCE(desc->tcp_ts_reply, 0);
		WRITE_ONCE(desc->ctrl, 0);
		WRITE_ONCE(desc->addr, 0);
		WRITE_ONCE(desc->data, 0);
		WRITE_ONCE(desc->msg0, 0);
		WRITE_ONCE(desc->msg1, 0);
		WRITE_ONCE(desc->msg2, 0);
		WRITE_ONCE(desc->msg3, 0);

		q->tail = (q->tail + 1) % q->ndesc;
		q->queued--;
	}

	q->head = q->tail;
	/* Set RX_DMA_IDX to RX_CPU_IDX to notify the hw the QDMA RX ring is
	 * empty.
	 */
	airoha_qdma_rmw(qdma, REG_RX_CPU_IDX(qid), RX_RING_CPU_IDX_MASK,
			FIELD_PREP(RX_RING_CPU_IDX_MASK, q->head));
	airoha_qdma_rmw(qdma, REG_RX_DMA_IDX(qid), RX_RING_DMA_IDX_MASK,
			FIELD_PREP(RX_RING_DMA_IDX_MASK, q->tail));
}

static void airoha_qdma_wake_netdev_txqs(struct airoha_queue *q)
{
	struct airoha_qdma *qdma = q->qdma;
	struct airoha_eth *eth = qdma->eth;
	int i, qid = q - &qdma->q_tx[0];

	for (i = 0; i < eth->soc->max_gdm_ports; i++) {
		struct airoha_gdm_port *port = eth->ports[i];
		int d;

		if (!port)
			continue;

		for (d = 0; d < ARRAY_SIZE(port->devs); d++) {
			struct airoha_gdm_dev *dev = port->devs[d];
			struct net_device *netdev;
			int j;

			if (!dev)
				continue;

			if (rcu_access_pointer(dev->qdma) != qdma)
				continue;

			netdev = netdev_from_priv(dev);
			for (j = 0; j < netdev->num_tx_queues; j++) {
				if (airoha_qdma_get_txq(qdma, j) != qid)
					continue;

				netif_wake_subqueue(netdev, j);
			}
		}
	}
	q->txq_stopped = false;
}

void airoha_unmap_xmit_buf(struct airoha_eth *eth,
				  struct airoha_queue_entry *e)
{
	switch (e->dma_type) {
	case AIROHA_DMA_MAP_PAGE:
		dma_unmap_page(eth->dev, e->dma_addr, e->dma_len,
			       DMA_TO_DEVICE);
		break;
	case AIROHA_DMA_MAP_SINGLE:
		dma_unmap_single(eth->dev, e->dma_addr, e->dma_len,
				 DMA_TO_DEVICE);
		break;
	case AIROHA_DMA_UNMAPPED:
	default:
		break;
	}
	e->dma_addr = 0;
	e->dma_len = 0;
	e->dma_type = AIROHA_DMA_UNMAPPED;
}

static int airoha_qdma_tx_napi_poll(struct napi_struct *napi, int budget)
{
	struct airoha_tx_irq_queue *irq_q;
	int id, done = 0, irq_queued;
	struct airoha_qdma *qdma;
	struct airoha_eth *eth;
	u32 status, head;

	irq_q = container_of(napi, struct airoha_tx_irq_queue, napi);
	qdma = irq_q->qdma;
	id = irq_q - &qdma->q_tx_irq[0];
	eth = qdma->eth;

	status = airoha_qdma_rr(qdma, REG_IRQ_STATUS(id));
	head = FIELD_GET(IRQ_HEAD_IDX_MASK, status);
	head = head % irq_q->size;
	irq_queued = FIELD_GET(IRQ_ENTRY_LEN_MASK, status);

	while (irq_queued > 0 && done < budget) {
		struct airoha_qdma_desc *desc;
		struct airoha_queue_entry *e;
		struct airoha_queue *q;
		u32 qid, val, index, desc_ctrl;
		struct sk_buff *skb;
		int retry;

		/*
		 * The IRQ status can become visible before the corresponding
		 * completion entry reaches coherent memory.  The vendor driver
		 * retries this read for the same reason.
		 */
		for (retry = 0; retry < 16; retry++) {
			val = READ_ONCE(irq_q->q[head]);
			if (val != U32_MAX)
				break;

			dma_rmb();
			cpu_relax();
		}
		if (val == U32_MAX)
			break;

		/*
		 * The completion entry is published after the descriptor writeback.
		 * Order the descriptor read after the queue entry read.
		 */
		dma_rmb();

		qid = FIELD_GET(IRQ_RING_IDX_MASK, val);
		if (qid >= eth->soc->tx_ring)
			goto consume;

		q = &qdma->q_tx[qid];
		if (!q->ndesc)
			goto consume;

		index = FIELD_GET(IRQ_DESC_IDX_MASK, val);
		if (index >= q->ndesc)
			goto consume;

		spin_lock_bh(&q->lock);

		if (!q->queued)
			goto unlock_consume;

		e = &q->entry[index];
		if (!e->dma_addr)
			goto unlock_consume;

		desc = &q->desc[index];
		desc_ctrl = le32_to_cpu(READ_ONCE(desc->ctrl));

		if (!(desc_ctrl & QDMA_DESC_DONE_MASK) &&
		    !(desc_ctrl & QDMA_DESC_DROP_MASK)) {
			spin_unlock_bh(&q->lock);
			break;
		}

		skb = e->skb;
		airoha_unmap_xmit_buf(eth, e);
		e->skb = NULL;
		list_add_tail(&e->list, &q->tx_list);

		/*
		 * Match EN7523 vendor recycling: software dma_addr/skb mark
		 * ownership, while the completed DMA descriptor is retained.
		 * Submission rewrites ctrl, addr and next before publishing it.
		 */
		if (!airoha_is(eth, airoha_en7523)) {
			WRITE_ONCE(desc->ctrl, 0);
			WRITE_ONCE(desc->addr, 0);
			WRITE_ONCE(desc->data, 0);
			WRITE_ONCE(desc->msg2, 0);
		}
		WRITE_ONCE(desc->msg0, 0);
		WRITE_ONCE(desc->msg1, 0);
		q->queued--;

		if (skb) {
			if (skb->dev)
				airoha_tx_complete(skb);
			else
				airoha_whnat_complete();
			dev_kfree_skb_any(skb);
		}

		if (q->txq_stopped && q->ndesc - q->queued >= q->free_thr) {
			/* Since multiple net_device TX queues can share the
			 * same hw QDMA TX queue, there is no guarantee we have
			 * inflight packets queued in hw belonging to a
			 * net_device TX queue stopped in the xmit path.
			 * In order to avoid any potential net_device TX queue
			 * stall, we need to wake all the net_device TX queues
			 * feeding the same hw QDMA TX queue.
			 */
			airoha_qdma_wake_netdev_txqs(q);
		}

unlock_consume:
		spin_unlock_bh(&q->lock);
consume:
		WRITE_ONCE(irq_q->q[head], U32_MAX);
		head = (head + 1) % irq_q->size;
		irq_queued--;
		done++;
	}

	if (done) {
		int i, len = done >> 7;

		/* Publish empty markers before returning entries to hardware. */
		dma_wmb();

		for (i = 0; i < len; i++)
			airoha_qdma_rmw(qdma, REG_IRQ_CLEAR_LEN(id),
					IRQ_CLEAR_LEN_MASK, 0x80);
		airoha_qdma_rmw(qdma, REG_IRQ_CLEAR_LEN(id),
				IRQ_CLEAR_LEN_MASK, (done & 0x7f));
	}

	if (done < budget && napi_complete(napi))
		airoha_qdma_irq_enable(&qdma->irq_banks[0], QDMA_INT_REG_IDX0,
				       TX_DONE_INT_MASK(id));

	return done;
}

static int airoha_qdma_init_tx_queue(struct airoha_queue *q,
				     struct airoha_qdma *qdma, int size)
{
	struct airoha_eth *eth = qdma->eth;
	int i, qid = q - &qdma->q_tx[0];
	dma_addr_t dma_addr;

	spin_lock_init(&q->lock);
	q->qdma = qdma;
	q->free_thr = 1 + MAX_SKB_FRAGS;
	INIT_LIST_HEAD(&q->tx_list);

	q->entry = devm_kzalloc(eth->dev, size * sizeof(*q->entry),
				GFP_KERNEL);
	if (!q->entry)
		return -ENOMEM;

	q->desc = dmam_alloc_coherent(eth->dev, size * sizeof(*q->desc),
				      &dma_addr, GFP_KERNEL);
	if (!q->desc)
		return -ENOMEM;

	for (i = 0; i < size; i++) {
		u32 val = FIELD_PREP(QDMA_DESC_DONE_MASK, 1);

		list_add_tail(&q->entry[i].list, &q->tx_list);
		WRITE_ONCE(q->desc[i].ctrl, cpu_to_le32(val));
	}
	q->ndesc = size;

	/* xmit ring drop default setting */
	if (!airoha_is(eth, airoha_en7523))
		airoha_qdma_set(qdma, REG_TX_RING_BLOCKING(qid),
			TX_RING_IRQ_BLOCKING_TX_DROP_EN_MASK);

	airoha_qdma_wr(qdma, REG_TX_RING_BASE(qid), dma_addr);
	airoha_qdma_rmw(qdma, REG_TX_CPU_IDX(qid), TX_RING_CPU_IDX_MASK,
			FIELD_PREP(TX_RING_CPU_IDX_MASK, 0));
	airoha_qdma_rmw(qdma, REG_TX_DMA_IDX(qid), TX_RING_DMA_IDX_MASK,
			FIELD_PREP(TX_RING_DMA_IDX_MASK, 0));

	return 0;
}

static int airoha_qdma_tx_irq_init(struct airoha_tx_irq_queue *irq_q,
				   struct airoha_qdma *qdma, int size)
{
	int id = irq_q - &qdma->q_tx_irq[0];
	dma_addr_t dma_addr;
	int err;

	err = airoha_qdma_alloc_tx_irq(irq_q, qdma, size,
				       airoha_qdma_tx_napi_poll, &dma_addr);
	if (err)
		return err;

	airoha_qdma_wr(qdma, REG_TX_IRQ_BASE(id), dma_addr);
	airoha_qdma_rmw(qdma, REG_TX_IRQ_CFG(id), TX_IRQ_DEPTH_MASK,
			FIELD_PREP(TX_IRQ_DEPTH_MASK, size));
	airoha_qdma_rmw(qdma, REG_TX_IRQ_CFG(id), TX_IRQ_THR_MASK,
			FIELD_PREP(TX_IRQ_THR_MASK,
				   airoha_qdma_irq_threshold(qdma)));

	return 0;
}

void airoha_qdma_tx_cleanup(struct airoha_qdma *qdma)
{
	struct airoha_eth *eth = qdma->eth;
	u32 status;
	int i;

	airoha_qdma_clear(qdma, REG_QDMA_GLOBAL_CFG,
			  GLOBAL_CFG_TX_DMA_EN_MASK);
	if (read_poll_timeout(airoha_qdma_rr, status,
			      !(status & GLOBAL_CFG_TX_DMA_BUSY_MASK),
			      USEC_PER_MSEC, 50 * USEC_PER_MSEC, true,
			      qdma, REG_QDMA_GLOBAL_CFG))
		dev_warn(eth->dev, "QDMA TX DMA busy timeout\n");

	for (i = 0; i < eth->soc->tx_ring; i++) {
		struct airoha_queue *q = &qdma->q_tx[i];
		u16 index = 0;
		int j;

		if (!q->ndesc)
			continue;

		spin_lock_bh(&q->lock);

		q->flushing = true;
		for (j = 0; j < q->ndesc; j++) {
			struct airoha_queue_entry *e = &q->entry[j];
			struct airoha_qdma_desc *desc = &q->desc[j];
			struct sk_buff *skb = e->skb;

			if (e->dma_type == AIROHA_DMA_UNMAPPED)
				continue;

			airoha_unmap_xmit_buf(eth, e);
			list_add_tail(&e->list, &q->tx_list);

			WRITE_ONCE(desc->ctrl, 0);
			WRITE_ONCE(desc->addr, 0);
			WRITE_ONCE(desc->data, 0);
			WRITE_ONCE(desc->msg0, 0);
			WRITE_ONCE(desc->msg1, 0);
			WRITE_ONCE(desc->msg2, 0);

			if (skb) {
				struct netdev_queue *txq;

				txq = skb_get_tx_queue(skb->dev, skb);
				netdev_tx_completed_queue(txq, 1, skb->len);
				dev_kfree_skb_any(skb);
				e->skb = NULL;
			}

			q->queued--;
		}

		if (!list_empty(&q->tx_list)) {
			struct airoha_queue_entry *e;

			e = list_first_entry(&q->tx_list,
					     struct airoha_queue_entry, list);
			index = e - q->entry;
		}
		airoha_qdma_rmw(qdma, REG_TX_CPU_IDX(i), TX_RING_CPU_IDX_MASK,
				FIELD_PREP(TX_RING_CPU_IDX_MASK, index));
		airoha_qdma_rmw(qdma, REG_TX_DMA_IDX(i), TX_RING_DMA_IDX_MASK,
				FIELD_PREP(TX_RING_DMA_IDX_MASK, index));

		spin_unlock_bh(&q->lock);
	}
}

static int airoha_qdma_modern_init_hfwd(struct airoha_qdma *qdma)
{
	struct airoha_eth *eth = qdma->eth;
	int ret, size, num_desc;
	dma_addr_t dma_addr;
	u32 status, buf_size;

	ret = airoha_qdma_alloc_fwd_buf(qdma, &dma_addr, &num_desc);
	if (ret)
		return ret;

	buf_size = qdma->fwd_buf_size;

	airoha_qdma_wr(qdma, REG_FWD_BUF_BASE, dma_addr);

	size = num_desc * sizeof(struct airoha_qdma_fwd_desc);
	if (!dmam_alloc_coherent(eth->dev, size, &dma_addr, GFP_KERNEL))
		return -ENOMEM;

	airoha_qdma_wr(qdma, REG_FWD_DSCP_BASE, dma_addr);
	dev_info(eth->dev,
		 "QDMA%d HWFWD: payload=%u bytes descriptors=%d\n",
		 qdma->id, buf_size, num_desc);
	airoha_qdma_rmw(qdma, REG_HW_FWD_DSCP_CFG,
			HW_FWD_DSCP_PAYLOAD_SIZE_MASK,
			FIELD_PREP(HW_FWD_DSCP_PAYLOAD_SIZE_MASK,
				   buf_size != AIROHA_MAX_PACKET_SIZE));
	airoha_qdma_rmw(qdma, REG_FWD_DSCP_LOW_THR, FWD_DSCP_LOW_THR_MASK,
			FIELD_PREP(FWD_DSCP_LOW_THR_MASK,
				   airoha_qdma_fwd_threshold(qdma)));
	/*
	 * for an7552 family LMGR_SRAM_MODE_MASK is clenead to use
	 * DRAM mode
	 */
	airoha_qdma_rmw(qdma, REG_LMGR_INIT_CFG,
			LMGR_INIT_START | LMGR_SRAM_MODE_MASK |
			HW_FWD_DESC_NUM_MASK,
			FIELD_PREP(HW_FWD_DESC_NUM_MASK, num_desc) |
			LMGR_INIT_START | (airoha_is(qdma->eth, airoha_an7552) ?
						     0 : LMGR_SRAM_MODE_MASK));

	return read_poll_timeout(airoha_qdma_rr, status,
				 !(status & LMGR_INIT_START), USEC_PER_MSEC,
				 30 * USEC_PER_MSEC, true, qdma,
				 REG_LMGR_INIT_CFG);
}

static void airoha_qdma_init_qos(struct airoha_qdma *qdma)
{
	struct airoha_eth *eth = qdma->eth;
	u32 meter_cfg, meter_window, meter_timeslice;
	int id = qdma - &eth->qdma[0];

	airoha_qdma_clear(qdma, REG_TXWRR_MODE_CFG, TWRR_WEIGHT_SCALE_MASK);
	airoha_qdma_set(qdma, REG_TXWRR_MODE_CFG, TWRR_WEIGHT_BASE_MASK);

	/* The PSE buffer estimator is only meaningful once the GPON buffer
	 * thresholds in REG_PSE_BUF_USAGE_CFG1 have been programmed, which
	 * airoha_xpon_set_mode() does for GPON alone. Enabling it here would
	 * leave it running against unprogrammed thresholds on every other
	 * uplink, so it is turned on from that path instead.
	 */
	airoha_qdma_clear(qdma, REG_PSE_BUF_USAGE_CFG,
			  PSE_BUF_ESTIMATE_EN_MASK);

	meter_cfg = EGRESS_RATE_METER_EN_MASK |
		    EGRESS_RATE_METER_EQ_RATE_EN_MASK;
	meter_window = 0x1f;
	meter_timeslice = 0x7ff;

	/* The EN7523 SDK uses a shorter sampling interval on QDMA WAN and
	 * leaves equal-rate mode disabled there. QDMA LAN uses the generic
	 * 2047us x 31 = 63.457ms interval.
	 */
	if (airoha_is(eth, airoha_en7523) && id == 1) {
		meter_cfg &= ~EGRESS_RATE_METER_EQ_RATE_EN_MASK;
		meter_window = 20;
		meter_timeslice = 200; /* 200us x 20 = 4ms */
	}

	meter_cfg |= FIELD_PREP(EGRESS_RATE_METER_WINDOW_SZ_MASK,
				meter_window) |
		     FIELD_PREP(EGRESS_RATE_METER_TIMESLICE_MASK,
				meter_timeslice);
	airoha_qdma_rmw(qdma, REG_EGRESS_RATE_METER_CFG,
			EGRESS_RATE_METER_EN_MASK |
			EGRESS_RATE_METER_EQ_RATE_EN_MASK |
			EGRESS_RATE_METER_WINDOW_SZ_MASK |
			EGRESS_RATE_METER_TIMESLICE_MASK,
			meter_cfg);

	/* ratelimit init */
	airoha_qdma_set(qdma, REG_GLB_TRTCM_CFG, GLB_TRTCM_EN_MASK);
	/* fast-tick 25us */
	airoha_qdma_rmw(qdma, REG_GLB_TRTCM_CFG, GLB_FAST_TICK_MASK,
			FIELD_PREP(GLB_FAST_TICK_MASK, 25));
	airoha_qdma_rmw(qdma, REG_GLB_TRTCM_CFG, GLB_SLOW_TICK_RATIO_MASK,
			FIELD_PREP(GLB_SLOW_TICK_RATIO_MASK, 40));

	airoha_qdma_set(qdma, REG_EGRESS_TRTCM_CFG, EGRESS_TRTCM_EN_MASK);
	airoha_qdma_rmw(qdma, REG_EGRESS_TRTCM_CFG, EGRESS_FAST_TICK_MASK,
			FIELD_PREP(EGRESS_FAST_TICK_MASK, 25));
	airoha_qdma_rmw(qdma, REG_EGRESS_TRTCM_CFG,
			EGRESS_SLOW_TICK_RATIO_MASK,
			FIELD_PREP(EGRESS_SLOW_TICK_RATIO_MASK, 40));

	airoha_qdma_set(qdma, REG_INGRESS_TRTCM_CFG, INGRESS_TRTCM_EN_MASK);
	airoha_qdma_clear(qdma, REG_INGRESS_TRTCM_CFG,
			  INGRESS_TRTCM_MODE_MASK);
	airoha_qdma_rmw(qdma, REG_INGRESS_TRTCM_CFG, INGRESS_FAST_TICK_MASK,
			FIELD_PREP(INGRESS_FAST_TICK_MASK, 125));
	airoha_qdma_rmw(qdma, REG_INGRESS_TRTCM_CFG,
			INGRESS_SLOW_TICK_RATIO_MASK,
			FIELD_PREP(INGRESS_SLOW_TICK_RATIO_MASK, 8));

	airoha_qdma_set(qdma, REG_SLA_TRTCM_CFG, SLA_TRTCM_EN_MASK);
	airoha_qdma_rmw(qdma, REG_SLA_TRTCM_CFG, SLA_FAST_TICK_MASK,
			FIELD_PREP(SLA_FAST_TICK_MASK, 25));
	airoha_qdma_rmw(qdma, REG_SLA_TRTCM_CFG, SLA_SLOW_TICK_RATIO_MASK,
			FIELD_PREP(SLA_SLOW_TICK_RATIO_MASK, 40));
}

static void airoha_qdma_init_qos_stats(struct airoha_qdma *qdma)
{
	int i;

	for (i = 0; i < AIROHA_NUM_QOS_CHANNELS; i++) {
		/* Tx-cpu transferred count */
		airoha_qdma_wr(qdma, REG_CNTR_VAL(i << 1), 0);
		airoha_qdma_wr(qdma, REG_CNTR_CFG(i << 1),
			       CNTR_EN_MASK | CNTR_ALL_QUEUE_EN_MASK |
			       CNTR_ALL_DSCP_RING_EN_MASK |
			       FIELD_PREP(CNTR_CHAN_MASK, i));
		/* Tx-fwd transferred count */
		airoha_qdma_wr(qdma, REG_CNTR_VAL((i << 1) + 1), 0);
		airoha_qdma_wr(qdma, REG_CNTR_CFG((i << 1) + 1),
			       CNTR_EN_MASK | CNTR_ALL_QUEUE_EN_MASK |
			       CNTR_ALL_DSCP_RING_EN_MASK |
			       FIELD_PREP(CNTR_SRC_MASK, 1) |
			       FIELD_PREP(CNTR_CHAN_MASK, i));
	}
}

static int airoha_qdma_modern_hw_init(struct airoha_qdma *qdma)
{
	bool compact_irq = airoha_qdma_irq_reg_count(qdma) == 2;
	int i;

	/* Status words are shared by the four IRQ output banks. */
	if (compact_irq)
		for (i = 0; i < airoha_qdma_irq_reg_count(qdma); i++)
			airoha_qdma_wr(qdma, REG_INT_STATUS(i), 0xffffffff);

	for (i = 0; i < qdma->eth->soc->irq_banks; i++) {
		/* clear pending irqs */
		if (!compact_irq)
			airoha_qdma_wr(qdma, REG_INT_STATUS(i), 0xffffffff);
		/* setup rx irqs */
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX0,
				       INT_RX0_MASK(airoha_qdma_rx_irq_mask(qdma, i)));
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX1,
				       INT_RX1_MASK(airoha_qdma_rx_irq_mask(qdma, i)));
		if (compact_irq)
			continue;

		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX2,
				       INT_RX2_MASK(RX_IRQ_BANK_PIN_MASK(i)));
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX3,
				       INT_RX3_MASK(RX_IRQ_BANK_PIN_MASK(i)));
	}
	/* setup tx irqs, TX IRQ queue 1 stays with the NPU on EN7523 */
	if (airoha_is(qdma->eth, airoha_en7523) && qdma == &qdma->eth->qdma[0])
		airoha_qdma_irq_enable(&qdma->irq_banks[0], QDMA_INT_REG_IDX0,
				       TX_COHERENT_LOW_INT_MASK | TX_DONE_INT_MASK(0));
	else
		airoha_qdma_irq_enable(&qdma->irq_banks[0], QDMA_INT_REG_IDX0,
				       TX_COHERENT_LOW_INT_MASK | INT_TX_MASK);
	if (!compact_irq)
		airoha_qdma_irq_enable(&qdma->irq_banks[0], QDMA_INT_REG_IDX4,
				       TX_COHERENT_HIGH_INT_MASK);

	if (airoha_is(qdma->eth, airoha_en7523)) {
		airoha_qdma_wr(qdma, 0x30, 0x7C000000);
		airoha_qdma_wr(qdma, 0x34, 0x7C007C00);
		airoha_qdma_wr(qdma, 0x38, 0x00200000);
		airoha_qdma_wr(qdma, 0x3C, 0x00200020);
		airoha_qdma_wr(qdma, 0x40, 0x00000030);
		airoha_qdma_wr(qdma, 0x6C, 0x00000000);
	}

	/* setup irq binding */
	for (i = 0; i < qdma->eth->soc->tx_ring; i++) {
		if (!qdma->q_tx[i].ndesc)
			continue;

		if (TX_RING_IRQ_BLOCKING_MAP_MASK & BIT(i))
			airoha_qdma_set(qdma, REG_TX_RING_BLOCKING(i),
					TX_RING_IRQ_BLOCKING_CFG_MASK);
		else
			airoha_qdma_clear(qdma, REG_TX_RING_BLOCKING(i),
					  TX_RING_IRQ_BLOCKING_CFG_MASK);

		if (airoha_is(qdma->eth, airoha_en7523)) {
			if (i == 0)
				airoha_qdma_set(qdma, REG_TX_RING_BLOCKING(i),
						TX_RING_IRQ_BLOCKING_TX_DROP_EN_MASK);
			else
				airoha_qdma_clear(qdma, REG_TX_RING_BLOCKING(i),
						TX_RING_IRQ_BLOCKING_TX_DROP_EN_MASK);
		}
	}

	airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG,
		       FIELD_PREP(GLOBAL_CFG_DMA_PREFERENCE_MASK, 3) |
		       GLOBAL_CFG_CPU_TXR_RR_MASK |
		       GLOBAL_CFG_PAYLOAD_BYTE_SWAP_MASK |
		       GLOBAL_CFG_MULTICAST_MODIFY_FP_MASK |
		       GLOBAL_CFG_MULTICAST_EN_MASK |
		       GLOBAL_CFG_IRQ0_EN_MASK | GLOBAL_CFG_IRQ1_EN_MASK |
		       GLOBAL_CFG_TX_WB_DONE_MASK |
		       FIELD_PREP(GLOBAL_CFG_MAX_ISSUE_NUM_MASK, 2));

	airoha_qdma_init_qos(qdma);

	/* disable qdma rx delay interrupt */
	for (i = 0; i < qdma->eth->soc->rx_ring; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		airoha_qdma_clear(qdma, REG_RX_DELAY_INT_IDX(i),
				  RX_DELAY_INT_MASK);
	}

	airoha_qdma_set(qdma, REG_TXQ_CNGST_CFG,
			TXQ_CNGST_DROP_EN | TXQ_CNGST_DEI_DROP_EN);
	airoha_qdma_init_qos_stats(qdma);

	return 0;
}

static irqreturn_t airoha_irq_handler(int irq, void *dev_instance)
{
	struct airoha_irq_bank *irq_bank = dev_instance;
	struct airoha_qdma *qdma = irq_bank->qdma;
	u32 rx_intr_mask = 0, rx_intr1, rx_intr2;
	u32 intr[ARRAY_SIZE(irq_bank->irqmask)] = {};
	u32 pending = 0;
	int i;

	for (i = 0; i < airoha_qdma_irq_reg_count(qdma); i++) {
		intr[i] = airoha_qdma_rr(qdma, REG_INT_STATUS(i));
		intr[i] &= irq_bank->irqmask[i];
		airoha_qdma_wr(qdma, REG_INT_STATUS(i), intr[i]);
		pending |= intr[i];
	}

	if (!pending)
		return IRQ_NONE;

	if (!test_bit(DEV_STATE_INITIALIZED, &qdma->eth->state) ||
	    !test_bit(DEV_STATE_NAPI_STARTED, &qdma->eth->state))
		return IRQ_HANDLED;

	rx_intr1 = intr[1] & RX_DONE_LOW_INT_MASK;
	if (rx_intr1) {
		airoha_qdma_irq_disable(irq_bank, QDMA_INT_REG_IDX1, rx_intr1);
		rx_intr_mask |= rx_intr1;
	}

	rx_intr2 = intr[2] & RX_DONE_HIGH_INT_MASK;
	if (rx_intr2) {
		airoha_qdma_irq_disable(irq_bank, QDMA_INT_REG_IDX2, rx_intr2);
		rx_intr_mask |= (rx_intr2 << 16);
	}

	for (i = 0; rx_intr_mask && i < qdma->eth->soc->rx_ring; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		if (rx_intr_mask & BIT(i))
			napi_schedule(&qdma->q_rx[i].napi);
	}

	if (intr[0] & INT_TX_MASK) {
		for (i = 0; i < qdma->eth->soc->tx_irq_num; i++) {
			if (!(intr[0] & TX_DONE_INT_MASK(i)))
				continue;

			airoha_qdma_irq_disable(irq_bank, QDMA_INT_REG_IDX0,
						TX_DONE_INT_MASK(i));
			napi_schedule(&qdma->q_tx_irq[i].napi);
		}
	}

	return IRQ_HANDLED;
}

static int airoha_qdma_modern_init_irqs(struct platform_device *pdev,
					struct airoha_qdma *qdma)
{
	struct airoha_eth *eth = qdma->eth;
	int i, id = qdma - &eth->qdma[0];

	for (i = 0; i < eth->soc->irq_banks; i++) {
		struct airoha_irq_bank *irq_bank = &qdma->irq_banks[i];
		int err, irq_index = 4 * id + i;
		char irq_name[16];
		const char *name;

		spin_lock_init(&irq_bank->irq_lock);
		irq_bank->qdma = qdma;

		snprintf(irq_name, sizeof(irq_name), "%s%d",
			 id ? "wan" : "lan", i);
		irq_bank->irq = platform_get_irq_byname_optional(pdev, irq_name);
		if (irq_bank->irq == -ENXIO)
			irq_bank->irq = platform_get_irq(pdev, irq_index);
		if (irq_bank->irq < 0)
			return irq_bank->irq;

		if (airoha_is(eth, econet_en7580, airoha_an7552)) {
			int j;

			for (j = 0; j < airoha_qdma_irq_reg_count(qdma); j++)
				airoha_qdma_wr(qdma, REG_INT_ENABLE(i, j), 0);
		}

		name = devm_kasprintf(eth->dev, GFP_KERNEL,
				      KBUILD_MODNAME ".%d", irq_index);
		if (!name)
			return -ENOMEM;

		err = devm_request_irq(eth->dev, irq_bank->irq,
				       airoha_irq_handler, IRQF_SHARED, name,
				       irq_bank);
		if (err)
			return err;
	}

	return 0;
}

static int airoha_qdma_prepare(struct airoha_eth *eth,
			       struct airoha_qdma *qdma, int id)
{
	qdma->q_tx = devm_kcalloc(eth->dev, eth->soc->tx_ring,
				  sizeof(*qdma->q_tx), GFP_KERNEL);
	if (!qdma->q_tx)
		return -ENOMEM;

	qdma->q_rx = devm_kcalloc(eth->dev, eth->soc->rx_ring,
				  sizeof(*qdma->q_rx), GFP_KERNEL);
	if (!qdma->q_rx)
		return -ENOMEM;

	airoha_qdma_setup(qdma, eth, qdma->regs, id,
			  airoha_qdma_num_channels(eth, id));
	if (airoha_has_legacy_qdma(eth)) {
		mutex_init(&qdma->legacy_lock);
		/* Keep DMA stopped until the rings have been initialized. */
		econet_wreg((struct qregs_qcfg) { 0 },
			    &econet_qdma_regs(qdma)->qdma_cfg);
	} else if (airoha_is(eth, econet_en7580, airoha_an7552)) {
		airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG, 0);
	}

	return 0;
}

static int airoha_qdma_init_irqs(struct platform_device *pdev,
				 struct airoha_qdma *qdma)
{
	qdma->irq_banks = devm_kcalloc(qdma->eth->dev, qdma->eth->soc->irq_banks,
				       sizeof(*qdma->irq_banks), GFP_KERNEL);
	if (!qdma->irq_banks)
		return -ENOMEM;

	if (airoha_has_legacy_qdma(qdma->eth))
		return econet_qdma_init_irqs(pdev, qdma);

	return airoha_qdma_modern_init_irqs(pdev, qdma);
}

static int airoha_qdma_init_rx(struct airoha_qdma *qdma)
{
	bool legacy = airoha_has_legacy_qdma(qdma->eth);
	int i, err;

	for (i = 0; i < qdma->eth->soc->rx_ring; i++) {
		struct airoha_queue *q = &qdma->q_rx[i];
		int ndesc = airoha_qdma_rx_ndesc(qdma, i);

		if (legacy)
			err = econet_init_rx_queue(q, qdma, ndesc);
		else if (RX_DONE_INT_MASK & BIT(i))
			err = airoha_qdma_init_rx_queue(q, qdma, ndesc);
		else
			continue;
		if (err)
			return err;
	}

	return 0;
}

static int airoha_qdma_init_tx(struct airoha_qdma *qdma)
{
	bool legacy = airoha_has_legacy_qdma(qdma->eth);
	int i, err;

	for (i = 0; i < qdma->eth->soc->tx_irq_num; i++) {
		struct airoha_tx_irq_queue *q = &qdma->q_tx_irq[i];
		int size = airoha_qdma_irq_queue_len(qdma, i);

		if (legacy)
			err = econet_init_tx_doneq(q, qdma, size,
						   airoha_qdma_irq_threshold(qdma));
		else
			err = airoha_qdma_tx_irq_init(q, qdma, size);
		if (err)
			return err;
	}

	for (i = 0; i < qdma->eth->soc->tx_ring; i++) {
		struct airoha_queue *q = &qdma->q_tx[i];
		int ndesc = airoha_qdma_tx_ndesc(qdma, i);

		if (legacy)
			err = econet_init_tx_queue(q, qdma, ndesc);
		else
			err = airoha_qdma_init_tx_queue(q, qdma, ndesc);
		if (err)
			return err;
	}

	return 0;
}

static int airoha_qdma_init_hfwd(struct airoha_qdma *qdma)
{
	if (airoha_has_legacy_qdma(qdma->eth))
		return econet_qdma_init_hfwd(qdma);

	return airoha_qdma_modern_init_hfwd(qdma);
}

static int airoha_qdma_hw_init(struct airoha_qdma *qdma)
{
	if (airoha_has_legacy_qdma(qdma->eth))
		return econet_qdma_hw_init(qdma);

	return airoha_qdma_modern_hw_init(qdma);
}

int airoha_qdma_init(struct platform_device *pdev,
		     struct airoha_eth *eth, struct airoha_qdma *qdma)
{
	int err, id = qdma - &eth->qdma[0];
	const char *res;

	res = devm_kasprintf(eth->dev, GFP_KERNEL, "qdma%d", id);
	if (!res)
		return -ENOMEM;

	qdma->regs = devm_platform_ioremap_resource_byname(pdev, res);
	if (IS_ERR(qdma->regs))
		return dev_err_probe(eth->dev, PTR_ERR(qdma->regs),
				     "failed to iomap qdma%d regs\n", id);

	err = airoha_qdma_prepare(eth, qdma, id);
	if (err)
		return err;

	err = airoha_qdma_init_irqs(pdev, qdma);
	if (err)
		return err;

	err = airoha_qdma_init_rx(qdma);
	if (err)
		return err;

	err = airoha_qdma_init_tx(qdma);
	if (err)
		return err;

	err = airoha_qdma_init_hfwd(qdma);
	if (err)
		return err;

	return airoha_qdma_hw_init(qdma);
}

void airoha_qdma_cleanup(struct airoha_qdma *qdma)
{
	int i;

	if (airoha_has_legacy_qdma(qdma->eth)) {
		econet_qdma_destroy(qdma);
		return;
	}

	if (airoha_is(qdma->eth, econet_en7580, airoha_an7552,
		      airoha_en7523)) {
		airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG, 0);
		if (qdma->irq_banks) {
			for (i = 0; i < qdma->eth->soc->irq_banks; i++) {
				struct airoha_irq_bank *bank = &qdma->irq_banks[i];
				int j;

				if (!bank->qdma)
					continue;

				for (j = 0; j < airoha_qdma_irq_reg_count(qdma); j++)
					airoha_qdma_irq_disable(bank, j, U32_MAX);
				if (bank->irq > 0)
					synchronize_irq(bank->irq);
			}
		}
	} else if (test_bit(DEV_STATE_INITIALIZED, &qdma->eth->state)) {
		u32 status;

		airoha_qdma_clear(qdma, REG_QDMA_GLOBAL_CFG,
				  GLOBAL_CFG_RX_DMA_EN_MASK);
		if (read_poll_timeout(airoha_qdma_rr, status,
				      !(status & GLOBAL_CFG_RX_DMA_BUSY_MASK),
				      USEC_PER_MSEC, 50 * USEC_PER_MSEC, true,
				      qdma, REG_QDMA_GLOBAL_CFG))
			dev_warn(qdma->eth->dev, "QDMA RX DMA busy timeout\n");
	}

	for (i = 0; i < qdma->eth->soc->rx_ring; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		netif_napi_del(&qdma->q_rx[i].napi);
		airoha_qdma_cleanup_rx_queue(&qdma->q_rx[i]);
		if (qdma->q_rx[i].page_pool) {
			page_pool_destroy(qdma->q_rx[i].page_pool);
			qdma->q_rx[i].page_pool = NULL;
		}
	}

	for (i = 0; i < qdma->eth->soc->tx_irq_num; i++) {
		if (!qdma->q_tx_irq[i].size)
			continue;

		netif_napi_del(&qdma->q_tx_irq[i].napi);
	}


}

/* QDMA runtime lifecycle shared by Airoha and EcoNet layouts. */
void airoha_qdma_start_napi(struct airoha_qdma *qdma)
{
	int i;

	for (i = 0; i < qdma->eth->soc->tx_irq_num; i++)
		napi_enable(&qdma->q_tx_irq[i].napi);

	for (i = 0; i < qdma->eth->soc->rx_ring; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		napi_enable(&qdma->q_rx[i].napi);
	}
}

void airoha_qdma_stop_napi(struct airoha_qdma *qdma)
{
	int i;

	for (i = 0; i < qdma->eth->soc->tx_irq_num; i++)
		napi_disable(&qdma->q_tx_irq[i].napi);

	for (i = 0; i < qdma->eth->soc->rx_ring; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		napi_disable(&qdma->q_rx[i].napi);
	}
}

static void airoha_qdma_start(struct airoha_qdma *qdma)
{
	if (airoha_has_legacy_qdma(qdma->eth)) {
		struct qregs_qcfg qcfg;

		guard(mutex)(&qdma->legacy_lock);
		if (qdma->users++ > 0)
			return;

		qcfg = econet_rreg(&econet_qdma_regs(qdma)->qdma_cfg);
		set_qregs_qcfg_rx_dma_en(&qcfg, true);
		set_qregs_qcfg_tx_dma_en(&qcfg, true);
		econet_wreg(qcfg, &econet_qdma_regs(qdma)->qdma_cfg);

		/* WHNAT was validated with the vendor's LAN QDMA TX done mode. */
		if (!qdma->id && airoha_whnat_supported(qdma->eth) &&
		    is_qregs_qcfg_tx_immediate_done(&qcfg))
			airoha_whnat_set_qdma(qdma);
	}
}

static void airoha_qdma_stop(struct airoha_qdma *qdma)
{
	if (airoha_has_legacy_qdma(qdma->eth)) {
		struct qregs_qcfg qcfg;

		guard(mutex)(&qdma->legacy_lock);
		if (WARN_ON_ONCE(qdma->users <= 0))
			return;
		if (--qdma->users > 0)
			return;

		airoha_whnat_clear_qdma(qdma);
		qcfg = econet_rreg(&econet_qdma_regs(qdma)->qdma_cfg);
		set_qregs_qcfg_rx_dma_en(&qcfg, false);
		set_qregs_qcfg_tx_dma_en(&qcfg, false);
		econet_wreg(qcfg, &econet_qdma_regs(qdma)->qdma_cfg);
		/*
		 * Leave the frames still on the TX rings alone: the hardware
		 * may still be reading them, and it resumes from where it
		 * stopped once TX DMA is enabled again, completing them as
		 * usual. They are freed at teardown otherwise.
		 */
	}
}

static u16 econet_gdm_oversize_len(struct airoha_gdm_dev *port, int mtu)
{
	u16 len = ETH_HLEN + mtu + ETH_FCS_LEN;

	/*
	 * The vendor SDK programs GDM1_LONG_LEN_VALUE to 1700, including
	 * EN7580, rather than the bare 1518-byte Ethernet size. GDM1 sees the
	 * MT7530 special tag and customer/service VLAN tags, so using the
	 * bare MTU wire length causes otherwise valid full-sized frames to be
	 * classified as long packets and dropped before they reach QDMA/PPE.
	 */
	if (airoha_is(port->eth, econet_en751221, econet_en751627,
	    econet_en7528, econet_en7580) && port->fport == ETX_FPORT_GDM1)
		len = max_t(u16, len, EN751221_GDM1_LONG_LEN);

	return len;
}

static void econet_set_gdm_port_fwd_cfg(struct airoha_gdm_dev *port,
				      enum etx_fport val)
{
	struct airoha_eth *eth = port->eth;
	u32 mask, cfg;

	mask = GDM_UCFQ_MASK | GDM_MCFQ_MASK | GDM_BCFQ_MASK |
	       GDM_OCFQ_MASK;
	cfg = FIELD_PREP(GDM_UCFQ_MASK, val) |
	      FIELD_PREP(GDM_MCFQ_MASK, val) |
	      FIELD_PREP(GDM_BCFQ_MASK, val) |
	      FIELD_PREP(GDM_OCFQ_MASK, val);
	/*
	 * Bit 25 is DROP_OVERSIZE on newer Airoha GDMs, but GDM_UNTAG_EN
	 * on EN751221. The vendor EN7512 datapath explicitly leaves UNTAG
	 * disabled when special-tag mode is enabled. Do not preserve the
	 * reset value here: some bootloaders leave bit 25 set.
	 */
	if (airoha_has_legacy_qdma(eth)) {
		mask |= EN751221_GDM_UNTAG_EN;
	} else {
		mask |= GDM_DROP_OVERSIZE_MASK;
		cfg |= GDM_DROP_OVERSIZE_MASK;
	}

	guard(spinlock)(&port->reg_lock);
	airoha_fe_rmw(eth, REG_GDM_FWD_CFG(port->port->id), mask, cfg);
}

static int econet_validate_xpon_gdm2(struct net_device *netdev,
				     struct airoha_gdm_dev **gdm)
{
	struct airoha_gdm_dev *port;

	if (!netdev)
		return -EINVAL;

	port = netdev_priv(netdev);
	if (!port->eth ||
	    !airoha_is(port->eth, econet_en751221, econet_en751627, econet_en7528) ||
	    port->fport != ETX_FPORT_GDM2)
		return -EOPNOTSUPP;

	*gdm = port;
	return 0;
}

static int econet_xpon_lookup_service(struct airoha_gdm_dev *port,
				      bool vlan_valid, u16 vlan_id,
				      bool pcp_valid, u8 pcp,
				      struct airoha_xpon_tx_info *info)
{
	const struct airoha_xpon_service_cfg *fallback = NULL;
	int i;

	spin_lock_bh(&port->xpon_service_lock);
	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		const struct airoha_xpon_service_cfg *service;

		service = &port->xpon_services.rules[i];
		if (!service->valid)
			continue;
		if (service->default_service)
			fallback = service;
		if (!service->vlan_valid && !service->pcp_valid)
			continue;
		if (service->vlan_valid &&
		    (!vlan_valid || service->vlan_id != vlan_id))
			continue;
		if (service->pcp_valid &&
		    (!pcp_valid || service->pcp != pcp))
			continue;
		fallback = service;
		break;
	}

	if (fallback) {
		info->gem_port_id = fallback->gem_port_id;
		info->tcont = fallback->tcont;
		info->queue = fallback->queue;
		info->oam = false;
	}
	spin_unlock_bh(&port->xpon_service_lock);

	return fallback ? 0 : -ENOENT;
}

static int airoha_xpon_tx_vlan(struct airoha_gdm_dev *dev, struct sk_buff *skb,
			       u16 wire_id, struct airoha_xpon_tx_info *info,
			       struct airoha_xpon_vlan_undo *undo)
{
	struct xpon_vlan_config config;
	int ret, index;

	if (!test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags) ||
	    READ_ONCE(dev->xpon_mode) != XPON_MODE_GPON)
		return 0;

	if (READ_ONCE(dev->xpon_tx_stopped))
		return -ENETDOWN;

	spin_lock_bh(&dev->xpon_service_lock);
	ret = airoha_xpon_vlan_select(&dev->xpon_vlans, skb, wire_id, false, &config);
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
		}
	}
	spin_unlock_bh(&dev->xpon_service_lock);
	if (ret <= 0)
		return ret;

	ret = airoha_xpon_vlan_apply(skb, &config.upstream, undo);
	if (!ret && skb_vlan_tag_present(skb)) {
		/* Materialize the existing tag: neither xPON TX format inserts it. */
		skb_reset_mac_header(skb);
		ret = __vlan_insert_tag(skb, skb->vlan_proto, skb_vlan_tag_get(skb));
		if (ret)
			return ret;
		skb->protocol = skb->vlan_proto;
		__vlan_hwaccel_clear_tag(skb);
		if (skb->ip_summed == CHECKSUM_COMPLETE)
			skb->ip_summed = CHECKSUM_NONE;
	}

	return ret ?: 1;
}

static int econet_xpon_classify(struct airoha_gdm_dev *port,
				struct sk_buff *skb,
				struct airoha_xpon_tx_info *info)
{
	struct vlan_ethhdr vlan_hdr_buf;
	const struct vlan_ethhdr *vlan_hdr;
	u16 vlan_id = 0;
	u8 pcp = 0;
	bool vlan_valid;

	vlan_valid = skb_vlan_tag_present(skb);
	if (vlan_valid) {
		u16 tci = skb_vlan_tag_get(skb);

		vlan_id = tci & VLAN_VID_MASK;
		pcp = (tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
	} else {
		vlan_hdr = skb_header_pointer(skb, 0, sizeof(vlan_hdr_buf),
					      &vlan_hdr_buf);
		if (vlan_hdr && eth_type_vlan(vlan_hdr->h_vlan_proto)) {
			u16 tci = ntohs(vlan_hdr->h_vlan_TCI);

			vlan_id = tci & VLAN_VID_MASK;
			pcp = (tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
			vlan_valid = true;
		}
	}

	/*
	 * An untagged frame still carries a priority: it is the default of
	 * zero, and the 802.1p mapper an OLT provisions has an entry for it.
	 * Treating such a frame as having no priority at all leaves it
	 * matching no service on an OLT that expresses its whole service graph
	 * through that mapper, and it is then dropped before ever reaching the
	 * hardware.
	 */
	return econet_xpon_lookup_service(port, vlan_valid, vlan_id,
					  true, pcp, info);
}

static netdev_tx_t __econet_qdma_xmit(struct sk_buff *skb, struct net_device *dev,
				      const struct airoha_xpon_tx_info *provided)
{
	struct airoha_gdm_dev *port = netdev_priv(dev);
	struct airoha_qdma_skb_meta skb_meta;
	int qid, ret = 0;
	struct netdev_queue *txq;
	struct airoha_xpon_tx_info xpon_info;
	union desc_msg msg = {0};
	bool xpon = false;
	u8 channel;

	if (provided) {
		xpon_info = *provided;
		xpon = true;
	} else if (test_bit(AIROHA_DEV_F_XPON_MANAGED, &port->flags)) {
		if (READ_ONCE(port->xpon_tx_stopped))
			goto drop;
		switch (READ_ONCE(port->xpon_mode)) {
		case XPON_MODE_GPON:
			if (econet_xpon_classify(port, skb, &xpon_info))
				goto drop;
			xpon = true;
			break;
		case XPON_MODE_EPON:
			/* Initial EPON support uses LLID/channel 0. Multi-LLID
			 * classification can be layered on the service API later; the
			 * important part here is to emit a PWAN descriptor instead of
			 * an Ethernet/MT7530 special-tag descriptor.
			 */
			memset(&xpon_info, 0, sizeof(xpon_info));
			xpon_info.queue = skb_get_queue_mapping(skb) %
					  ECONET_NUM_QUEUES;
			xpon = true;
			break;
		default:
			goto drop;
		}
	}

	qid = skb_get_queue_mapping(skb);
	if (xpon) {
		/* PWAN_FETxMsg_T on EN751221: queue[2:0], channel[10:3],
		 * OAM[11] and GEM[23:12].  The GEM field overlays the Ethernet
		 * MediaTek special-tag field and must therefore be programmed only
		 * for the managed PON datapath.
		 */
		channel = xpon_info.tcont;
		set_etx_queue(&msg.etx, xpon_info.queue);
		set_etx_xpon_gem(&msg.etx, xpon_info.gem_port_id);
	} else if (airoha_is(port->eth, econet_en751221)) {
		/*
		 * The EN751221 vendor LAN path does not map Linux flow/hash
		 * queues onto QDMA's eight hardware QoS queues.  Unless QoS
		 * explicitly marks txq_is_valid, qdma_transmit_packet() forces
		 * queue 0 and selects the channel from the destination switch
		 * port.  Keep that policy here; Linux qid is still used for BQL
		 * accounting and queue stop/wake.
		 */
		channel = 0;
		set_etx_queue(&msg.etx, 0);
	} else if (airoha_is(port->eth, econet_en7528) &&
		   port->fport == ETX_FPORT_GDM1) {
		/*
		 * EN7528's LAN arbiter (NP_SCU+0x70 bits [5:4] = 2, enabled
		 * whenever WED is active) routes QDMA_LAN channels 0, 5, 6, 7
		 * (mod 8) to WDMA0/WDMA1 RX rings and channels 1..4 to
		 * GDM1/GSW. Keep wired GDM1 CPU TX strictly on channels 1..4
		 * (matching vendor eth.ko's channel 1 default) so wired frames
		 * are never diverted into WDMA while WED is active.
		 */
		channel = 1 + (qid / ECONET_NUM_QUEUES) % 4;
		set_etx_queue(&msg.etx, qid % ECONET_NUM_QUEUES);
	} else {
		channel = qid / ECONET_NUM_QUEUES;
		set_etx_queue(&msg.etx, qid % ECONET_NUM_QUEUES);
	}
	set_etx_fport(&msg.etx, port->fport);

	txq = netdev_get_tx_queue(dev, qid);

	/* Only the v1 engines accept chained payload descriptors. */
	if ((airoha_tso_version(port->eth) != AIROHA_TSO_V1 ||
	     (xpon && xpon_info.oam) || skb_has_frag_list(skb)) &&
	    skb_linearize(skb))
		goto drop;
	if (skb_is_gso(skb)) {
		if (airoha_tso_version(port->eth) != AIROHA_TSO_V1 ||
		    (xpon && xpon_info.oam) || airoha_tso_prepare(skb))
			goto drop;
		/* EN7528: TSO is word 1 bit 28, not word 0 bit 10. */
		msg.etx.bitfield_1 |= EN7528_ETX_TSO | ETX_TCO | ETX_ICO;
	}

	/*
	 * Keep the EN751221 PWAN descriptor layout unchanged, but make sure
	 * short GPON Ethernet data frames meet the minimum Ethernet payload
	 * size before they enter QDMA/GDM2.  The control/OAM path has its own
	 * framing and must not be padded here.
	 *
	 * skb_put_padto() consumes the skb on allocation failure, so do not
	 * jump to the common drop label in that case.
	 */
	if (xpon && READ_ONCE(port->xpon_mode) == XPON_MODE_GPON &&
	    !xpon_info.oam && skb->len < ETH_ZLEN) {
		if (skb_put_padto(skb, ETH_ZLEN)) {
			dev->stats.tx_dropped++;
			return NETDEV_TX_OK;
		}
	}

	/*
	 * EN751221 and EN751627 keep the MediaTek DSA special tag in-band.
	 * Derive the TX channel from the DSA destination-port mask; deriving
	 * it only from qid sends ordinary DSA traffic to channel zero.
	 */
	if (!xpon && airoha_is(port->eth, econet_en751221, econet_en751627)) {
		airoha_qdma_skb_get_mtk_meta(skb, dev, AIROHA_MTK_TAG_IN_SKB,
					     &skb_meta);
		if (skb_meta.has_mtk_tag &&
		    skb_meta.channel != AIROHA_MTK_INVALID_CHANNEL)
			channel = skb_meta.channel;
	}

	set_etx_channel(&msg.etx, channel);

	/*
	 * EN751221 QDMA can generate IPv4/IPv6 TCP and UDP checksums.
	 * The vendor driver programs all parser checksum-offload bits for a
	 * CHECKSUM_PARTIAL skb and lets the hardware select the applicable
	 * protocol.
	 */
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		set_etx_ico(&msg.etx, true);
		set_etx_uco(&msg.etx, true);
		set_etx_tco(&msg.etx, true);
	}

	ret = airoha_qdma_mips_xmit(port->qdma, skb, &msg, 0);
	if (ret == -EBUSY) {
		netif_tx_stop_queue(txq);
		return NETDEV_TX_BUSY;
	}
	if (ret < 0)
		goto drop;

	/* Positive EBUSY means this packet was queued and filled the ring. */
	if (ret == EBUSY)
		netif_tx_stop_queue(txq);

	return NETDEV_TX_OK;

drop:
	dev_kfree_skb_any(skb);
	dev->stats.tx_dropped++;
	return NETDEV_TX_OK;
}

static void econet_update_hw_stats(struct airoha_gdm_dev *dev)
{
	struct airoha_eth *eth = dev->eth;
	unsigned int id = dev->port->id;
	u32 i = 0;

	guard(spinlock_bh)(&dev->port->lock);
	u64_stats_update_begin(&dev->stats.syncp);

	dev->stats.tx_ok_pkts +=
		airoha_fe_rr(eth, REG_FE_GDM_TX_OK_PKT_CNT_L(id));
	dev->stats.tx_ok_bytes +=
		airoha_fe_rr(eth, REG_FE_GDM_TX_OK_BYTE_CNT_L(id));
	dev->stats.tx_drops += airoha_fe_rr(eth, REG_FE_GDM_TX_DROP_CNT(id));
	if (dev->g2_stats) {
		dev->stats.tx_broadcast +=
			airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_BC_CNT(id));
		dev->stats.tx_multicast +=
			airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_MC_CNT(id));

		dev->stats.tx_len[i] +=
			airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_RUNT_CNT(id));
		dev->stats.tx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_E64_CNT_L(id));

		dev->stats.tx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L64_CNT_L(id));
		dev->stats.tx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L127_CNT_L(id));
		dev->stats.tx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L255_CNT_L(id));
		dev->stats.tx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L511_CNT_L(id));
		dev->stats.tx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L1023_CNT_L(id));
		dev->stats.tx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_LONG_CNT(id));
	}

	dev->stats.rx_ok_pkts +=
		airoha_fe_rr(eth, REG_FE_GDM_RX_OK_PKT_CNT_L(id));
	dev->stats.rx_ok_bytes +=
		airoha_fe_rr(eth, REG_FE_GDM_RX_OK_BYTE_CNT_L(id));
	dev->stats.rx_errors +=
		airoha_fe_rr(eth, REG_FE_GDM_RX_ERROR_DROP_CNT(id));
	dev->stats.rx_over_errors +=
		airoha_fe_rr(eth, REG_FE_GDM_RX_OVERFLOW_DROP_CNT(id));
	if (dev->g2_stats) {
		dev->stats.rx_drops +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_DROP_CNT(id));
		dev->stats.rx_broadcast +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_BC_CNT(id));
		dev->stats.rx_multicast +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_MC_CNT(id));
		dev->stats.rx_crc_error +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_CRC_ERR_CNT(id));
		dev->stats.rx_fragment +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_FRAG_CNT(id));
		dev->stats.rx_jabber +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_JABBER_CNT(id));

		i = 0;
		dev->stats.rx_len[i] +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_RUNT_CNT(id));
		dev->stats.rx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_E64_CNT_L(id));

		dev->stats.rx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L64_CNT_L(id));
		dev->stats.rx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L127_CNT_L(id));
		dev->stats.rx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L255_CNT_L(id));
		dev->stats.rx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L511_CNT_L(id));
		dev->stats.rx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L1023_CNT_L(id));
		dev->stats.rx_len[i++] +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_LONG_CNT(id));
	} else {
		dev->stats.rx_drops +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_ERROR_DROP_CNT(id));
		dev->stats.rx_drops +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_FC_DROP_CNT(id));
		dev->stats.rx_drops +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_RC_DROP_CNT(id));
		dev->stats.rx_drops +=
			airoha_fe_rr(eth, REG_FE_GDM_RX_OVERFLOW_DROP_CNT(id));
	}

	airoha_fe_wr(eth, REG_FE_GDM_MIB_CLEAR(id),
		     FE_GDM_MIB_RX_CLEAR_MASK | FE_GDM_MIB_TX_CLEAR_MASK);

	u64_stats_update_end(&dev->stats.syncp);
}

/* Frame-engine platform state is shared by all supported SoCs. */

static struct airoha_gdm_dev *
airoha_eth_get_gdm_dev(struct airoha_eth *eth, unsigned int id)
{
	struct airoha_gdm_port *port;

	if (!id || id > eth->soc->max_gdm_ports)
		return NULL;

	port = eth->ports[id - 1];
	return port ? port->devs[0] : NULL;
}


static bool econet_en751221_dsa_sport(u32 sport)
{
	return sport >= EN751221_DSA_SPORT_BASE &&
	       sport < EN751221_DSA_SPORT_BASE + EN751221_DSA_NUM_PORTS;
}

static netdev_tx_t econet_qdma_xmit(struct sk_buff *skb, struct net_device *dev)
{
	return __econet_qdma_xmit(skb, dev, NULL);
}

int econet_rx_before_recv(struct airoha_eth *eth, struct sk_buff *skb,
			  u8 sport)
{
	struct airoha_gdm_dev *dev;
	struct net_device *port;

	dev = airoha_qdma_get_gdm_dev(eth, sport);
	if (IS_ERR(dev))
		return PTR_ERR(dev);

	port = netdev_from_priv(dev);

	/*
	 * EN7512/EN7521 keeps the MT7530 special tag in-band. The vendor
	 * receive path removes that tag from skb data in software; rxMsgW3 is
	 * only used for descriptor-based tag recovery by the EN7526C special
	 * case. Leave the frame untouched here so the DSA MTK tagger consumes
	 * the wire tag directly.
	 */
	skb->dev = port;
	skb->protocol = eth_type_trans(skb, port);

	return 0;
}

static bool airoha_xpon_receive_data(struct airoha_gdm_dev *dev,
				     struct sk_buff *skb, u8 channel,
				     u16 wire_id)
{
	if (dev->xpon_netlink)
		return xpon_netdev_rx_data(dev->xpon_netlink, skb, wire_id,
					   channel);
	return false;
}

static int airoha_gdm_xpon_start(struct airoha_gdm_dev *dev)
{
	int ret = 0;

	mutex_lock(&dev->xpon_lock);
	if (!dev->xpon_started) {
		if (dev->xpon_netlink)
			ret = xpon_netdev_open(dev->xpon_netlink);
		else if (dev->xpon_ops)
			ret = dev->xpon_ops->start(dev->xpon_priv);
		if (!ret)
			dev->xpon_started = true;
	}
	mutex_unlock(&dev->xpon_lock);

	return ret;
}

static void airoha_gdm_xpon_stop(struct airoha_gdm_dev *dev)
{
	mutex_lock(&dev->xpon_lock);
	if (dev->xpon_started) {
		dev->xpon_started = false;
		if (dev->xpon_netlink)
			xpon_netdev_stop(dev->xpon_netlink);
		else if (dev->xpon_ops)
			dev->xpon_ops->stop(dev->xpon_priv);
	}
	mutex_unlock(&dev->xpon_lock);
}

static int airoha_gdm_xdsl_start(struct airoha_gdm_dev *dev)
{
	int ret = 0;

	mutex_lock(&dev->xdsl_lock);
	if (dev->xdsl_ops && !dev->xdsl_started) {
		ret = dev->xdsl_ops->start(dev->xdsl_priv);
		if (!ret)
			dev->xdsl_started = true;
	}
	mutex_unlock(&dev->xdsl_lock);

	return ret;
}

static void airoha_gdm_xdsl_stop(struct airoha_gdm_dev *dev)
{
	mutex_lock(&dev->xdsl_lock);
	if (dev->xdsl_ops && dev->xdsl_started) {
		dev->xdsl_started = false;
		dev->xdsl_ops->stop(dev->xdsl_priv);
	}
	mutex_unlock(&dev->xdsl_lock);
}

static int econet_set_xpon_mode(struct net_device *netdev,
				enum xpon_mode mode)
{
	struct airoha_gdm_dev *port;
	int ret;

	ret = econet_validate_xpon_gdm2(netdev, &port);
	if (ret)
		return ret;
	if (mode != XPON_MODE_GPON && mode != XPON_MODE_EPON)
		return -EINVAL;

	/* feDevGdm2Cdm2Stop(XPON_ENABLE) starts both protocols from a fully
	 * quiescent GDM2/CDM2 channel map.  The EN751221 FE register layout is
	 * the same 0x1500/0x1400 layout described by the shared register file.
	 */
	airoha_fe_wr(port->eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX), 0);
	airoha_fe_wr(port->eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX), 0);
	airoha_fe_wr(port->eth, REG_CDM_HWF_CHN_EN(2), 0);
	WRITE_ONCE(port->xpon_mode, mode);

	return 0;
}

static int econet_set_xpon_datapath(struct net_device *netdev,
				    enum xpon_mode mode, bool enable)
{
	struct airoha_gdm_dev *port;
	int ret;

	ret = econet_validate_xpon_gdm2(netdev, &port);
	if (ret)
		return ret;

	switch (mode) {
	case XPON_MODE_GPON:
		/* EN7521 feDevGdm2Cdm2Stop(XPON_DISABLE): only downstream
		 * receive channels 0 and 1 are released here. T-CONT TX/HWF
		 * channels are enabled when their Alloc-ID is provisioned.
		 */
		airoha_fe_rmw(port->eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX),
			      EN751221_GPON_RX_CHN_MASK,
			      enable ? EN751221_GPON_RX_CHN_MASK : 0);
		break;
	case XPON_MODE_EPON:
		/* eponFeChannelEnable(): LLID 0..7 plus TX 16..23 used by
		 * the vendor OAM-favour path.
		 */
		airoha_fe_rmw(port->eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX),
			      EN751221_EPON_TX_CHN_MASK,
			      enable ? EN751221_EPON_TX_CHN_MASK : 0);
		airoha_fe_rmw(port->eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX),
			      EN751221_EPON_RX_CHN_MASK,
			      enable ? EN751221_EPON_RX_CHN_MASK : 0);
		airoha_fe_rmw(port->eth, REG_CDM_HWF_CHN_EN(2),
			      EN751221_EPON_HWF_CHN_MASK,
			      enable ? EN751221_EPON_HWF_CHN_MASK : 0);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int econet_set_xpon_tcont_channel(struct net_device *netdev,
					 unsigned int channel, bool enable)
{
	struct airoha_gdm_dev *port;
	u32 mask;
	int ret;

	ret = econet_validate_xpon_gdm2(netdev, &port);
	if (ret)
		return ret;
	if (channel >= 32)
		return -EINVAL;

	mask = BIT(channel);
	airoha_fe_rmw(port->eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX), mask,
		      enable ? mask : 0);
	airoha_fe_rmw(port->eth, REG_CDM_HWF_CHN_EN(2), mask,
		      enable ? mask : 0);

	return 0;
}

static int econet_register_xpon(struct net_device *netdev,
				enum xpon_mode mode,
				const struct airoha_xpon_link_ops *ops,
				void *priv)
{
	struct airoha_gdm_dev *port;
	unsigned long flags;
	int ret;

	if (!ops || !ops->start || !ops->stop || !ops->mac_irq)
		return -EINVAL;

	ret = econet_validate_xpon_gdm2(netdev, &port);
	if (ret)
		return ret;
	if (port->frontend == AIROHA_GDM_FRONTEND_ETHERNET ||
	    port->frontend == AIROHA_GDM_FRONTEND_XDSL)
		return -EOPNOTSUPP;

	mutex_lock(&port->xpon_lock);
	if (port->xpon_ops || port->xdsl_ops) {
		ret = -EBUSY;
		goto out_unlock;
	}

	port->xpon_ops = ops;
	port->xpon_priv = priv;
	port->xpon_mode = mode;
	set_bit(AIROHA_DEV_F_XPON_MANAGED, &port->flags);
	spin_lock_irqsave(&port->xpon_state_lock, flags);
	memset(&port->xpon_link, 0, sizeof(port->xpon_link));
	port->xpon_link.mode = mode;
	spin_unlock_irqrestore(&port->xpon_state_lock, flags);
	netif_carrier_off(netdev);

	/*
	 * EN751221 delivers the GPON/EPON MAC interrupt through QDMA_WAN
	 * external interrupt bits 16/17. Enable the source only after the
	 * provider callback is fully published.
	 */
	ret = airoha_qdma_mips_set_xpon_irq(port->qdma, mode, true);
	if (ret) {
		clear_bit(AIROHA_DEV_F_XPON_MANAGED, &port->flags);
		WRITE_ONCE(port->xpon_ops, NULL);
		synchronize_net();
		port->xpon_priv = NULL;
		goto out_unlock;
	}

out_unlock:
	mutex_unlock(&port->xpon_lock);
	if (ret)
		return ret;

	if (netif_running(netdev))
		return airoha_gdm_xpon_start(port);

	return 0;
}

static void econet_unregister_xpon(struct net_device *netdev,
				   const struct airoha_xpon_link_ops *ops,
				   void *priv)
{
	struct airoha_gdm_dev *port;
	unsigned long flags;

	if (econet_validate_xpon_gdm2(netdev, &port))
		return;
	if (READ_ONCE(port->xpon_ops) != ops || READ_ONCE(port->xpon_priv) != priv)
		return;

	/* Mask the QDMA aggregator first and wait out an in-flight hard IRQ
	 * before the provider private pointer can disappear.
	 */
	airoha_qdma_mips_set_xpon_irq(port->qdma, port->xpon_mode, false);
	airoha_gdm_xpon_stop(port);

	mutex_lock(&port->xpon_lock);
	if (port->xpon_ops == ops && port->xpon_priv == priv) {
		WRITE_ONCE(port->xpon_ops, NULL);
		synchronize_net();
		port->xpon_priv = NULL;
		clear_bit(AIROHA_DEV_F_XPON_MANAGED, &port->flags);
	}
	mutex_unlock(&port->xpon_lock);

	spin_lock_irqsave(&port->xpon_state_lock, flags);
	memset(&port->xpon_link, 0, sizeof(port->xpon_link));
	spin_unlock_irqrestore(&port->xpon_state_lock, flags);
	netif_carrier_off(netdev);
}

static void econet_xpon_update_link(struct net_device *netdev,
				    const struct airoha_xpon_link_state *state)
{
	struct airoha_xpon_link_state new_state;
	struct airoha_gdm_dev *port;
	unsigned long flags;

	if (!state || econet_validate_xpon_gdm2(netdev, &port))
		return;
	if (!test_bit(AIROHA_DEV_F_XPON_MANAGED, &port->flags) ||
	    state->mode != READ_ONCE(port->xpon_mode))
		return;

	new_state = *state;
	new_state.valid = true;
	spin_lock_irqsave(&port->xpon_state_lock, flags);
	port->xpon_link = new_state;
	spin_unlock_irqrestore(&port->xpon_state_lock, flags);

	if (new_state.link && netif_running(netdev))
		netif_carrier_on(netdev);
	else
		netif_carrier_off(netdev);
}

static void econet_unregister_xdsl(struct net_device *netdev,
				   const struct airoha_xdsl_link_ops *ops,
				   void *priv);

static int econet_register_xdsl(struct net_device *netdev,
				const struct airoha_xdsl_link_ops *ops,
				void *priv)
{
	struct airoha_gdm_dev *port;
	unsigned long flags;
	int ret;

	if (!ops || !ops->start || !ops->stop)
		return -EINVAL;

	ret = econet_validate_xpon_gdm2(netdev, &port);
	if (ret)
		return ret;
	if (port->frontend != AIROHA_GDM_FRONTEND_XDSL)
		return -EOPNOTSUPP;

	/* A GDM2 can be owned by one optical or copper WAN frontend. */
	mutex_lock(&port->xpon_lock);
	mutex_lock(&port->xdsl_lock);
	if (port->xdsl_ops || port->xpon_ops) {
		ret = -EBUSY;
		goto out_unlock;
	}

	port->xdsl_ops = ops;
	port->xdsl_priv = priv;
	set_bit(AIROHA_DEV_F_XDSL_MANAGED, &port->flags);
	spin_lock_irqsave(&port->xdsl_state_lock, flags);
	memset(&port->xdsl_link, 0, sizeof(port->xdsl_link));
	spin_unlock_irqrestore(&port->xdsl_state_lock, flags);
	netif_carrier_off(netdev);

out_unlock:
	mutex_unlock(&port->xdsl_lock);
	mutex_unlock(&port->xpon_lock);
	if (ret)
		return ret;

	if (netif_running(netdev)) {
		ret = airoha_gdm_xdsl_start(port);
		if (ret)
			econet_unregister_xdsl(netdev, ops, priv);

		return ret;
	}

	return 0;
}

static void econet_unregister_xdsl(struct net_device *netdev,
				   const struct airoha_xdsl_link_ops *ops,
				   void *priv)
{
	struct airoha_gdm_dev *port;
	unsigned long flags;

	if (econet_validate_xpon_gdm2(netdev, &port))
		return;
	if (READ_ONCE(port->xdsl_ops) != ops ||
	    READ_ONCE(port->xdsl_priv) != priv)
		return;

	airoha_gdm_xdsl_stop(port);

	mutex_lock(&port->xdsl_lock);
	if (port->xdsl_ops == ops && port->xdsl_priv == priv) {
		port->xdsl_ops = NULL;
		port->xdsl_priv = NULL;
		clear_bit(AIROHA_DEV_F_XDSL_MANAGED, &port->flags);
	}
	mutex_unlock(&port->xdsl_lock);

	spin_lock_irqsave(&port->xdsl_state_lock, flags);
	memset(&port->xdsl_link, 0, sizeof(port->xdsl_link));
	spin_unlock_irqrestore(&port->xdsl_state_lock, flags);
	netif_carrier_off(netdev);
}

static void econet_xdsl_update_link(struct net_device *netdev,
				    const struct airoha_xdsl_link_state *state)
{
	struct airoha_xdsl_link_state new_state;
	struct airoha_gdm_dev *port;
	unsigned long flags;

	if (!state || econet_validate_xpon_gdm2(netdev, &port))
		return;
	if (!test_bit(AIROHA_DEV_F_XDSL_MANAGED, &port->flags))
		return;

	new_state = *state;
	new_state.valid = true;
	spin_lock_irqsave(&port->xdsl_state_lock, flags);
	port->xdsl_link = new_state;
	spin_unlock_irqrestore(&port->xdsl_state_lock, flags);

	if (new_state.link && netif_running(netdev))
		netif_carrier_on(netdev);
	else
		netif_carrier_off(netdev);
}

static int econet_xpon_control_start(struct net_device *netdev)
{
	struct airoha_gdm_dev *port;
	int ret;

	ret = econet_validate_xpon_gdm2(netdev, &port);
	if (ret)
		return ret;

	mutex_lock(&port->xpon_lock);
	if (port->xpon_control_started) {
		ret = 0;
		goto out;
	}

	/* Keep QDMA1 available for the PON control plane independently of
	 * ndo_open(). The xPON core gates protocol activation and OMCI.
	 */
	airoha_qdma_start(port->qdma);
	port->xpon_control_started = true;
	ret = 0;
out:
	mutex_unlock(&port->xpon_lock);
	return ret;
}

static void econet_xpon_control_stop(struct net_device *netdev)
{
	struct airoha_gdm_dev *port;

	if (econet_validate_xpon_gdm2(netdev, &port))
		return;

	mutex_lock(&port->xpon_lock);
	if (port->xpon_control_started) {
		port->xpon_control_started = false;
		airoha_qdma_stop(port->qdma);
	}
	mutex_unlock(&port->xpon_lock);
}

static void econet_xpon_dump_oam_rx_state(struct net_device *netdev)
{
	struct airoha_gdm_dev *port;

	if (econet_validate_xpon_gdm2(netdev, &port))
		return;

	netdev_info(netdev,
		    "xPON OAM RX: packets=%lld bytes=%lld delivered=%lld dropped=%lld no-handler=%lld txchn=%#010x rxchn=%#010x hwf=%#010x\n",
		    (long long)atomic64_read(&port->xpon_oam_rx_packets),
		    (long long)atomic64_read(&port->xpon_oam_rx_bytes),
		    (long long)atomic64_read(&port->xpon_oam_rx_delivered),
		    (long long)atomic64_read(&port->xpon_oam_rx_dropped),
		    (long long)atomic64_read(&port->xpon_oam_rx_no_handler),
		    airoha_fe_rr(port->eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX)),
		    airoha_fe_rr(port->eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX)),
		    airoha_fe_rr(port->eth, REG_CDM_HWF_CHN_EN(2)));
}

static int econet_register_xpon_oam(struct net_device *netdev,
				    struct airoha_xpon_oam_handler *handler)
{
	struct airoha_gdm_dev *port;
	int ret;

	if (!handler || !handler->rx)
		return -EINVAL;
	ret = econet_validate_xpon_gdm2(netdev, &port);
	if (ret)
		return ret;
	if (rcu_access_pointer(port->xpon_oam))
		return -EBUSY;

	rcu_assign_pointer(port->xpon_oam, handler);
	return 0;
}

static void econet_unregister_xpon_oam(struct net_device *netdev,
				       struct airoha_xpon_oam_handler *handler)
{
	struct airoha_gdm_dev *port;

	if (econet_validate_xpon_gdm2(netdev, &port))
		return;
	if (rcu_access_pointer(port->xpon_oam) != handler)
		return;

	RCU_INIT_POINTER(port->xpon_oam, NULL);
	synchronize_rcu();
}

static int econet_xmit_xpon_oam(struct net_device *netdev, struct sk_buff *skb,
				u8 channel, u16 gem_port_id)
{
	struct airoha_gdm_dev *port;
	union desc_msg msg = {};
	int ret;

	ret = econet_validate_xpon_gdm2(netdev, &port);
	if (ret)
		return ret;
	if (!skb || gem_port_id > FIELD_MAX(ETX_XPON_GEM_MASK) ||
	    !READ_ONCE(port->xpon_control_started))
		return -EINVAL;
	if (READ_ONCE(port->xpon_tx_stopped))
		return -ENETDOWN;
	if (skb_linearize(skb))
		return -ENOMEM;

	set_etx_queue(&msg.etx, 0);
	set_etx_channel(&msg.etx, channel);
	set_etx_oam(&msg.etx, true);
	set_etx_xpon_gem(&msg.etx, gem_port_id);
	set_etx_fport(&msg.etx, ETX_FPORT_GDM2);

	skb->dev = netdev;
	skb_set_queue_mapping(skb, 0);

	ret = airoha_qdma_mips_xmit(port->qdma, skb, &msg, 0);

	return ret < 0 ? ret : 0;
}

static int econet_xpon_get_tx_info(struct net_device *netdev, bool vlan_valid,
				   u16 vlan_id, bool pcp_valid, u8 pcp,
				   struct airoha_xpon_tx_info *info)
{
	struct airoha_gdm_dev *port;
	int ret;

	if (!info)
		return -EINVAL;
	ret = econet_validate_xpon_gdm2(netdev, &port);
	if (ret)
		return ret;
	if (!test_bit(AIROHA_DEV_F_XPON_MANAGED, &port->flags) ||
	    READ_ONCE(port->xpon_mode) != XPON_MODE_GPON)
		return -EOPNOTSUPP;

	return econet_xpon_lookup_service(port, vlan_valid, vlan_id,
					  pcp_valid, pcp, info);
}

static void airoha_xpon_service_full(struct net_device *netdev,
				     const struct airoha_xpon_service_table *table,
				     const struct airoha_xpon_service_cfg *cfg)
{
	unsigned int rules = 0, cookies = 0;
	int i;

	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		rules += table->rules[i].valid;
		cookies += table->ncookies[i];
	}
	if (net_ratelimit())
		netdev_warn(netdev,
			    "xPON classifier full: %u/%u rules, %u cookies; cookie %#x GEM %u channel %u queue %u VLAN %s%u PCP %s%u\n",
			    rules, AIROHA_XPON_MAX_SERVICES, cookies, cfg->cookie,
			    cfg->gem_port_id, cfg->tcont, cfg->queue,
			    cfg->vlan_valid ? "" : "any/", cfg->vlan_id,
			    cfg->pcp_valid ? "" : "any/", cfg->pcp);
}

static int airoha_xpon_add_service_locked(struct net_device *netdev,
					  struct airoha_gdm_dev *port,
					  const struct airoha_xpon_service_cfg *cfg)
{
	bool tag_changed = false;
	int ret;

	spin_lock_bh(&port->xpon_service_lock);
	ret = airoha_xpon_store_service(&port->xpon_services, cfg);
	if (ret == -ENOSPC) {
		airoha_xpon_service_full(netdev, &port->xpon_services, cfg);
	} else if (!ret && cfg->tag_untagged) {
		tag_changed = port->xpon_tag_tci != cfg->tag_tci;
		port->xpon_tag_tci = cfg->tag_tci;
		WRITE_ONCE(port->xpon_strip_vid, cfg->strip_downstream ?
			   cfg->tag_tci & VLAN_VID_MASK : 0);
	}
	spin_unlock_bh(&port->xpon_service_lock);
	if (tag_changed)
		netdev_info(netdev, "ME 78: untagged upstream frames get VLAN %u%s\n",
			    cfg->tag_tci & VLAN_VID_MASK,
			    cfg->strip_downstream ? ", stripped downstream" : "");
	return ret;
}

static bool airoha_xpon_remove_service(struct airoha_gdm_dev *port,
				       u32 cookie, u16 *gem_port_id)
{
	int i;

	spin_lock_bh(&port->xpon_service_lock);
	i = airoha_xpon_find_cookie(&port->xpon_services, cookie);
	if (i >= 0) {
		const struct airoha_xpon_service_cfg *rule;
		bool tagged;

		rule = &port->xpon_services.rules[i];
		tagged = rule->tag_untagged;
		if (gem_port_id)
			*gem_port_id = tagged ? U16_MAX : rule->gem_port_id;
		airoha_xpon_forget_cookie(&port->xpon_services, cookie);
		/* The rule goes with its last cookie. */
		if (tagged && !rule->valid) {
			port->xpon_tag_tci = 0;
			WRITE_ONCE(port->xpon_strip_vid, 0);
		}
	}
	spin_unlock_bh(&port->xpon_service_lock);
	return i >= 0;
}

static int econet_xpon_add_service(struct net_device *netdev,
				   const struct airoha_xpon_service_cfg *cfg)
{
	struct airoha_gdm_dev *port;
	int ret;

	if (!cfg || cfg->gem_port_id > FIELD_MAX(ETX_XPON_GEM_MASK) ||
	    cfg->tcont >= 32 || cfg->queue >= ECONET_NUM_QUEUES)
		return -EINVAL;
	ret = econet_validate_xpon_gdm2(netdev, &port);
	if (ret)
		return ret;
	return airoha_xpon_add_service_locked(netdev, port, cfg);
}

static bool econet_xpon_del_service(struct net_device *netdev, u32 cookie,
				    u16 *gem_port_id)
{
	struct airoha_gdm_dev *port;

	if (econet_validate_xpon_gdm2(netdev, &port))
		return false;
	return airoha_xpon_remove_service(port, cookie, gem_port_id);
}

static bool econet_xpon_has_gem_service(struct net_device *netdev,
					u16 gem_port_id)
{
	struct airoha_gdm_dev *port;
	bool found = false;
	int i;

	if (econet_validate_xpon_gdm2(netdev, &port))
		return false;

	spin_lock_bh(&port->xpon_service_lock);
	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++)
		if (port->xpon_services.rules[i].valid &&
		    !port->xpon_services.rules[i].tag_untagged &&
		    port->xpon_services.rules[i].gem_port_id == gem_port_id) {
			found = true;
			break;
		}
	spin_unlock_bh(&port->xpon_service_lock);

	return found;
}

static void econet_xpon_flush_services(struct net_device *netdev)
{
	struct airoha_gdm_dev *port;

	if (econet_validate_xpon_gdm2(netdev, &port))
		return;

	spin_lock_bh(&port->xpon_service_lock);
	memset(&port->xpon_services, 0, sizeof(port->xpon_services));
	port->xpon_tag_tci = 0;
	WRITE_ONCE(port->xpon_strip_vid, 0);
	spin_unlock_bh(&port->xpon_service_lock);
}

/*
 * fe_api_pse_iq_abnormal() in the vendor FE driver: on EN751221 a channel
 * retire must not run while the PSE input queues hold more than 0xa0 pages,
 * or it trips an FE hardware bug.
 */
static bool airoha_pse_iq_abnormal(struct airoha_eth *eth)
{
	u32 sta1 = airoha_fe_rr(eth, REG_PSE_FQFC_STA1);
	u32 sta2 = airoha_fe_rr(eth, REG_PSE_FQFC_STA2);
	u32 pages;

	pages = FIELD_GET(GENMASK(7, 0), sta1) + FIELD_GET(GENMASK(15, 8), sta1) +
		FIELD_GET(GENMASK(23, 16), sta1) + FIELD_GET(GENMASK(15, 8), sta2);

	return pages > 0xa0;
}

/*
 * QDMA_API_SET_TXBUF_THRESHOLD(ECNT_QDMA_WAN) as the vendor retire uses
 * it: a one-page channel and 0x40-page total threshold on the WAN QDMA, so
 * it stops feeding the channels being released.
 */
static void airoha_retire_txbuf_limit(struct airoha_eth *eth,
				      struct airoha_retire_txbuf *saved)
{
	struct airoha_qdma *qdma = &eth->qdma[1];

	if (airoha_has_legacy_qdma(eth)) {
		struct qregs __iomem *regs = econet_qdma_regs(qdma);
		u32 val;

		saved->cfg = econet_rreg(&regs->buf_usage_cfg);
		val = saved->cfg & ~(EN751221_PSE_BUF_CH_THR_MASK |
				     EN751221_PSE_BUF_TOTAL_THR_MASK);
		val |= EN751221_PSE_BUF_CTRL_EN |
		       FIELD_PREP(EN751221_PSE_BUF_CH_THR_MASK, 1) |
		       FIELD_PREP(EN751221_PSE_BUF_TOTAL_THR_MASK, 0x40);
		econet_wreg(val, &regs->buf_usage_cfg);
		return;
	}

	saved->cfg = airoha_qdma_rr(qdma, REG_PSE_BUF_USAGE_CFG);
	saved->cfg1 = airoha_qdma_rr(qdma, REG_PSE_BUF_USAGE_CFG1);
	airoha_qdma_set(qdma, REG_PSE_BUF_USAGE_CFG, PSE_BUF_ESTIMATE_EN_MASK);
	airoha_qdma_rmw(qdma, REG_PSE_BUF_USAGE_CFG1,
			PSE_BUF_CHAN_THR_MASK | PSE_BUF_TOTAL_THR_MASK,
			FIELD_PREP(PSE_BUF_CHAN_THR_MASK, 1) |
			FIELD_PREP(PSE_BUF_TOTAL_THR_MASK, 0x40));
}

static void airoha_retire_txbuf_restore(struct airoha_eth *eth,
					const struct airoha_retire_txbuf *saved)
{
	struct airoha_qdma *qdma = &eth->qdma[1];

	if (airoha_has_legacy_qdma(eth)) {
		econet_wreg(saved->cfg, &econet_qdma_regs(qdma)->buf_usage_cfg);
		return;
	}

	airoha_qdma_wr(qdma, REG_PSE_BUF_USAGE_CFG1, saved->cfg1);
	airoha_qdma_wr(qdma, REG_PSE_BUF_USAGE_CFG, saved->cfg);
}

static bool airoha_retire_channel_done(struct airoha_eth *eth,
				       unsigned int channel)
{
	u32 rls = airoha_fe_rr(eth, REG_GDM_CHN_RLS(AIROHA_GDM2_IDX));
	u32 vld = airoha_fe_rr(eth, REG_GDM_TX_CHN_VLD(AIROHA_GDM2_IDX));

	return (rls & GDM_CHANNEL_RETIRE_DONE) && !(vld & BIT(channel));
}

/*
 * fe_channel_retire_one(): ask GDM2 to release one channel and wait until it
 * reports the release done with nothing left valid on that channel. The
 * register also holds the MBI aging selection, which is kept.
 */
static int airoha_retire_channel_hw(struct airoha_eth *eth,
				    unsigned int channel)
{
	const u32 mask = GDM_CHANNEL_RETIRE_CHANNEL_MASK |
			 GDM_CHANNEL_RETIRE_DONE | GDM_CHANNEL_RETIRE_RELEASE;
	bool done;
	int ret;

	airoha_fe_rmw(eth, REG_GDM_CHN_RLS(AIROHA_GDM2_IDX), mask,
		      FIELD_PREP(GDM_CHANNEL_RETIRE_CHANNEL_MASK, channel) |
		      GDM_CHANNEL_RETIRE_RELEASE);
	ret = read_poll_timeout(airoha_retire_channel_done, done, done,
				USEC_PER_MSEC,
				GDM2_RETIRE_TIMEOUT_MS * USEC_PER_MSEC, true,
				eth, channel);
	airoha_fe_rmw(eth, REG_GDM_CHN_RLS(AIROHA_GDM2_IDX), mask, 0);

	return ret;
}

/*
 * fe_channel_retire(), the vendor channel_retire mode: with every GDM2
 * channel and hardware forward disabled and the WAN QDMA held back, release
 * each channel twice. The first pass retires what is queued in the PSE, the
 * second what was still in the QDMA TX queues.
 */
static void airoha_retire_release_all(struct airoha_eth *eth,
				      struct net_device *netdev,
				      unsigned int channels)
{
	struct airoha_retire_txbuf txbuf;
	u32 txchn, rxchn, hwf;
	unsigned int ch, pass;

	txchn = airoha_fe_rr(eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX));
	rxchn = airoha_fe_rr(eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX));
	hwf = airoha_fe_rr(eth, REG_CDM_HWF_CHN_EN(2));

	airoha_fe_wr(eth, REG_CDM_HWF_CHN_EN(2), 0);
	airoha_retire_txbuf_limit(eth, &txbuf);
	airoha_fe_wr(eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX), 0);
	airoha_fe_wr(eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX), 0);
	usleep_range(1000, 2000);

	for (pass = 0; pass < 2; pass++)
		for (ch = 0; ch < channels; ch++)
			if (airoha_retire_channel_hw(eth, ch) && pass)
				netdev_warn(netdev,
					    "GDM2 channel %u not retired: rls %#x vld %#x\n",
					    ch,
					    airoha_fe_rr(eth, REG_GDM_CHN_RLS(AIROHA_GDM2_IDX)),
					    airoha_fe_rr(eth, REG_GDM_TX_CHN_VLD(AIROHA_GDM2_IDX)));

	airoha_fe_wr(eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX), txchn);
	airoha_fe_wr(eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX), rxchn);
	airoha_retire_txbuf_restore(eth, &txbuf);
	airoha_fe_wr(eth, REG_CDM_HWF_CHN_EN(2), hwf);
}

/*
 * fe_api_set_channel_retire_one(): release a single GDM2 channel, with its
 * hardware forward disabled and the WAN QDMA held back while it runs.
 */
static int airoha_retire_channel(struct net_device *netdev,
				 unsigned int channel)
{
	struct airoha_gdm_dev *dev = airoha_gdm_from_netdev(netdev);
	struct airoha_retire_txbuf txbuf;
	struct airoha_eth *eth;
	bool stopped;
	u32 hwf;
	int ret;

	if (!dev || dev->port->id != AIROHA_GDM2_IDX)
		return -EOPNOTSUPP;
	if (channel >= 32)
		return -EINVAL;

	eth = dev->eth;
	if (airoha_is(eth, econet_en751221) && airoha_pse_iq_abnormal(eth)) {
		netdev_info(netdev,
			    "PSE input queues abnormal, GDM2 channel %u not retired\n",
			    channel);
		return 0;
	}

	stopped = READ_ONCE(dev->xpon_tx_stopped);
	if (airoha_tso_is_v2(eth)) {
		WRITE_ONCE(dev->xpon_tx_stopped, true);
		synchronize_net();
		airoha_tso_flush(eth, NULL);
	}
	hwf = airoha_fe_rr(eth, REG_CDM_HWF_CHN_EN(2));
	airoha_fe_wr(eth, REG_CDM_HWF_CHN_EN(2), hwf & ~BIT(channel));
	airoha_retire_txbuf_limit(eth, &txbuf);
	usleep_range(1000, 2000);

	ret = airoha_retire_channel_hw(eth, channel);

	airoha_retire_txbuf_restore(eth, &txbuf);
	airoha_fe_wr(eth, REG_CDM_HWF_CHN_EN(2), hwf);

	if (airoha_tso_is_v2(eth))
		WRITE_ONCE(dev->xpon_tx_stopped, stopped);
	return ret;
}

/*
 * fe_channel_drop(), the vendor default: loop GDM2 back into a drop forward
 * with every T-CONT channel enabled and let the WAN QDMA push the queued
 * frames through until GDMA2_TX_CHN_VLD reads empty.
 */
static void airoha_retire_drop(struct airoha_eth *eth,
			       struct net_device *netdev)
{
	struct airoha_qdma *qdma = &eth->qdma[1];
	u32 txchn, rxchn, hwf, lpbk, fwd, glb = 0, vld;
	bool en7512;
	u8 drop;
	int ret;

	en7512 = airoha_is(eth, econet_en751221, econet_en751627, econet_en7528);
	drop = en7512 ? ETX_FPORT_DROP : FE_PSE_PORT_DROP;

	txchn = airoha_fe_rr(eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX));
	rxchn = airoha_fe_rr(eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX));
	hwf = airoha_fe_rr(eth, REG_CDM_HWF_CHN_EN(2));
	lpbk = airoha_fe_rr(eth, REG_GDM_LPBK_CFG(AIROHA_GDM2_IDX));
	fwd = airoha_fe_rr(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX));

	airoha_fe_wr(eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX),
		     GDM2_RETIRE_TX_CHN_MASK);
	airoha_fe_wr(eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX), 0);
	airoha_fe_wr(eth, REG_CDM_HWF_CHN_EN(2), 0);

	airoha_fe_wr(eth, REG_GDM_LPBK_CFG(AIROHA_GDM2_IDX),
		     FIELD_PREP(LPBK_GAP_MASK, 0x40) |
		     FIELD_PREP(LPBK_LEN_MASK, 500) |
		     LBK_CHAN_MODE_MASK | LPBK_EN_MASK);
	airoha_fe_wr(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX),
		     GDM_DROP_OVERSIZE_MASK | GDM_DROP_RUNT_MASK |
		     GDM_DROP_CRC_ERR_MASK | GDM_IP4_CKSUM_MASK |
		     GDM_TCP_CKSUM_MASK | GDM_UDP_CKSUM_MASK |
		     GDM_STRIP_CRC_MASK |
		     FIELD_PREP(GDM_UCFQ_MASK, drop) |
		     FIELD_PREP(GDM_BCFQ_MASK, drop) |
		     FIELD_PREP(GDM_MCFQ_MASK, drop) |
		     FIELD_PREP(GDM_OCFQ_MASK, drop));
	if (en7512) {
		glb = airoha_qdma_rr(qdma, REG_QDMA_GLOBAL_CFG);
		airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG,
			       glb | ECONET_GLOBAL_CFG_UMAC_LOOPBACK);
	}

	ret = read_poll_timeout(airoha_fe_rr, vld, !vld, USEC_PER_MSEC,
				300 * USEC_PER_MSEC, false, eth,
				REG_GDM_TX_CHN_VLD(AIROHA_GDM2_IDX));
	if (ret)
		netdev_warn(netdev,
			    "GDM2 upstream still holds frames on channels %#x\n",
			    vld);

	airoha_fe_wr(eth, REG_GDM_LPBK_CFG(AIROHA_GDM2_IDX), lpbk);
	airoha_fe_wr(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX), fwd);
	if (en7512)
		airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG, glb);

	airoha_fe_wr(eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX), txchn);
	airoha_fe_wr(eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX), rxchn);
	airoha_fe_wr(eth, REG_CDM_HWF_CHN_EN(2), hwf);
}

/*
 * fe_api_set_channel_retire_all(), run when a PON session stops: frames still
 * queued for the GDM2 T-CONT channels would otherwise stay held against the
 * channels of the lost session and wedge them once the next session reuses
 * them. Drop them (the vendor default) or, where eth->channel_retire is set, release
 * each channel.
 */
static void airoha_retire_all(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = airoha_gdm_from_netdev(netdev);
	struct airoha_eth *eth;

	if (!dev || dev->port->id != AIROHA_GDM2_IDX)
		return;

	eth = dev->eth;

	if (airoha_is(eth, econet_en751221) && airoha_pse_iq_abnormal(eth)) {
		netdev_info(netdev,
			    "PSE input queues abnormal, GDM2 channels not retired\n");
		return;
	}

	/*
	 * qdma_stop_flag: the vendor WAN QDMA refuses new frames while the
	 * channels are retired, so nothing refills them behind the retire.
	 */
	WRITE_ONCE(dev->xpon_tx_stopped, true);
	synchronize_net();
	airoha_tso_flush(eth, NULL);

	if (eth->channel_retire)
		airoha_retire_release_all(eth, netdev,
					  dev->xpon_mode == XPON_MODE_EPON ?
					  8 : 32);
	else
		airoha_retire_drop(eth, netdev);

	WRITE_ONCE(dev->xpon_tx_stopped, false);
}

static u16 econet_rx_xpon_metadata(struct airoha_qdma *qdma,
				    struct sk_buff *skb,
				    const union desc_msg *msg)
{
	struct airoha_eth *eth = qdma->eth;
	struct airoha_gdm_dev *port;
	u8 sport;

	/* Word 0 carries GPON metadata on the managed WAN path. */
	if (!airoha_is(eth, econet_en751221, econet_en751627, econet_en7528) || qdma->id != 1)
		return AIROHA_PPE_RX_GEM_NONE;
	sport = airoha_is(eth, econet_en751627, econet_en7528) ?
		FIELD_GET(EN7528_ERX_SPORT_MASK, msg->erx.bitfield_0) :
		FIELD_GET(ERX_SPORT_MASK, msg->erx.bitfield_0);
	port = airoha_qdma_get_gdm_dev(eth, sport);
	if (IS_ERR(port) || port->port->id != AIROHA_GDM2_IDX ||
	    !test_bit(AIROHA_DEV_F_XPON_MANAGED, &port->flags) ||
	    READ_ONCE(port->xpon_mode) != XPON_MODE_GPON)
		return AIROHA_PPE_RX_GEM_NONE;

	/* PPE VLAN validation needs the physical ingress device, before the
	 * xPON receive path can rewrite the frame or deliver it to a GEM netdev.
	 */
	skb->dev = netdev_from_priv(port);

	return FIELD_GET(ERX_XPON_GEM_MASK, msg->raw[0]);
}

static bool econet_xpon_receive_data(struct airoha_eth *eth, u8 qdma_id,
				     struct sk_buff *skb, union desc_msg *msg)
{
	struct airoha_gdm_dev *port;
	u32 raw = READ_ONCE(msg->raw[0]);

	if (qdma_id != 1 ||
	    !airoha_is(eth, econet_en751221, econet_en751627, econet_en7528))
		return false;
	port = airoha_qdma_get_gdm_dev(eth,
				       airoha_is(eth, econet_en751627, econet_en7528) ?
				       FIELD_GET(EN7528_ERX_SPORT_MASK, msg->erx.bitfield_0) :
		get_erx_sport(&msg->erx));
	if (IS_ERR(port) || !test_bit(AIROHA_DEV_F_XPON_MANAGED, &port->flags))
		return false;
	return airoha_xpon_receive_data(port, skb,
			FIELD_GET(ERX_XPON_CHANNEL_MASK, raw),
			FIELD_GET(ERX_XPON_GEM_MASK, raw));
}

bool econet_rx_xpon_oam(struct airoha_eth *eth, u8 qdma_id,
				 struct sk_buff *skb, union desc_msg *msg)
{
	struct airoha_xpon_oam_handler *handler;
	struct airoha_gdm_dev *port;
	u32 raw0, flags = 0;
	u16 gem_port_id;
	u8 channel;
	u32 skb_len;
	bool consumed = false;

	if (!airoha_is(eth, econet_en751221, econet_en751627, econet_en7528) ||
	    qdma_id != 1)
		return false;

	port = airoha_eth_get_gdm_dev(eth, AIROHA_GDM2_IDX);
	if (!port)
		return false;

	raw0 = READ_ONCE(msg->raw[0]);
	if (!(raw0 & ERX_XPON_OAM))
		return false;

	if (!test_bit(AIROHA_DEV_F_XPON_MANAGED, &port->flags))
		return false;

	gem_port_id = FIELD_GET(ERX_XPON_GEM_MASK, raw0);
	channel = FIELD_GET(ERX_XPON_CHANNEL_MASK, raw0);
	if (raw0 & ERX_XPON_CRC_ERROR)
		flags |= AIROHA_XPON_OAM_RX_F_CRC_ERROR;

	skb->dev = netdev_from_priv(port);
	skb_len = skb->len;
	atomic64_inc(&port->xpon_oam_rx_packets);
	atomic64_add(skb_len, &port->xpon_oam_rx_bytes);

	rcu_read_lock();
	if (port->xpon_netlink) {
		u32 ctrl_flags = xpon_tech_is_ieee(
			(enum xpon_tech)READ_ONCE(port->xpon_mode)) ?
			XPON_CTRL_F_OAM : XPON_CTRL_F_OMCI;

		if (flags & AIROHA_XPON_OAM_RX_F_CRC_ERROR)
			ctrl_flags |= XPON_CTRL_F_CRC_ERROR;

		consumed = xpon_netdev_rx_ctrl(port->xpon_netlink, skb,
					       gem_port_id, channel,
					       ctrl_flags);
	} else {
		handler = rcu_dereference(port->xpon_oam);
		if (handler && handler->rx)
			consumed = handler->rx(handler->priv, skb, channel, gem_port_id, flags);
		else
			atomic64_inc(&port->xpon_oam_rx_no_handler);
	}
	rcu_read_unlock();

	if (consumed) {
		atomic64_inc(&port->xpon_oam_rx_delivered);
	} else {
		atomic64_inc(&port->xpon_oam_rx_dropped);
		dev_kfree_skb_any(skb);
	}

	dev_dbg_ratelimited(eth->dev,
			    "EcoNet xPON OAM RX: len=%u msg0=%#010x channel=%u gem=%u crc=%u runt=%u long=%u consumed=%u\n",
			    skb_len, raw0,
			    channel, gem_port_id, !!(raw0 & ERX_XPON_CRC_ERROR),
			    !!(raw0 & ERX_XPON_RUNT), !!(raw0 & ERX_XPON_LONG),
			    consumed);

	return true;
}

void econet_xpon_irq(struct airoha_eth *eth, u8 qdma_id,
			      enum xpon_mode mode)
{
	void (*mac_irq)(void *priv);
	struct airoha_gdm_dev *port;
	void *priv;

	if (!airoha_is(eth, econet_en751221, econet_en751627, econet_en7528) || qdma_id != 1)
		return;

	port = airoha_eth_get_gdm_dev(eth, AIROHA_GDM2_IDX);
	if (!port)
		return;
	if (!test_bit(AIROHA_DEV_F_XPON_MANAGED, &port->flags) || READ_ONCE(port->xpon_mode) != mode)
		return;

	mac_irq = READ_ONCE(port->xpon_mac_irq);
	priv = READ_ONCE(port->xpon_mac_irq_priv);
	if (mac_irq)
		mac_irq(priv);
}

int airoha_eth_register_xpon_mac_irq(struct net_device *netdev,
				     void (*fn)(void *priv), void *priv)
{
	struct airoha_gdm_dev *dev = airoha_gdm_from_netdev(netdev);

	if (!dev)
		return -EINVAL;
	WRITE_ONCE(dev->xpon_mac_irq_priv, priv);
	WRITE_ONCE(dev->xpon_mac_irq, fn);
	return 0;
}
EXPORT_SYMBOL_GPL(airoha_eth_register_xpon_mac_irq);

static int airoha_fe_init(struct airoha_eth *eth);

static int airoha_set_macaddr(struct airoha_gdm_dev *dev, const u8 *addr)
{
	u8 ref_addr[ETH_ALEN] __aligned(2);
	struct airoha_eth *eth = dev->eth;
	u32 reg, val, lmin, lmax;
	int i;

	if (eth->soc->mac_addr_mode == AIROHA_MAC_ADDR_GDM_MASK) {
		unsigned int id = dev->port->id;
		u32 msb, lsb;

		msb = FIELD_PREP(GDM_MAC_ADDR_LSB_MASK, 0xf8) |
		      get_unaligned_be16(addr);
		lsb = get_unaligned_be32(addr + 2);

		scoped_guard(spinlock, &dev->reg_lock) {
			airoha_fe_wr(eth, REG_GDM_MAC_ADDR_L(id), lsb);
			airoha_fe_wr(eth, REG_GDM_MAC_ADDR_H(id), msb);
		}

		return 0;
	}

	eth_zero_addr(ref_addr);
	lmin = (addr[3] << 16) | (addr[4] << 8) | addr[5];
	lmax = lmin;

	for (i = 0; i < eth->soc->max_gdm_ports; i++) {
		struct airoha_gdm_port *port = eth->ports[i];
		int j;

		if (!port)
			continue;

		for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
			struct airoha_gdm_dev *iter_dev;
			struct net_device *netdev;

			iter_dev = port->devs[j];
			if (!iter_dev || iter_dev == dev)
				continue;

			if (airoha_is_lan_gdm_dev(iter_dev) !=
			    airoha_is_lan_gdm_dev(dev))
				continue;

			netdev = netdev_from_priv(iter_dev);
			if (netdev->reg_state != NETREG_REGISTERED)
				continue;

			ether_addr_copy(ref_addr, netdev->dev_addr);
			val = (netdev->dev_addr[3] << 16) |
			      (netdev->dev_addr[4] << 8) | netdev->dev_addr[5];
			if (val < lmin)
				lmin = val;
			if (val > lmax)
				lmax = val;
		}
	}

	if (!is_zero_ether_addr(ref_addr) && memcmp(ref_addr, addr, 3)) {
		/* According to the HW design, hw mac address MSBs must be
		 * the same for each net_device with the same LAN/WAN
		 * configuration.
		 */
		struct net_device *netdev = netdev_from_priv(dev);

		dev_warn(eth->dev,
			 "%s: wrong mac addr, MSBs must be %02x:%02x:%02x\n",
			 netdev->name, ref_addr[0], ref_addr[1],
			 ref_addr[2]);
		dev_warn(eth->dev, "FE hw forwarding won't work properly\n");

		return -EINVAL;
	}

	reg = airoha_is_lan_gdm_dev(dev) ? REG_FE_LAN_MAC_H : REG_FE_WAN_MAC_H;
	val = (addr[0] << 16) | (addr[1] << 8) | addr[2];
	airoha_fe_wr(eth, reg, val);

	airoha_fe_wr(eth, REG_FE_MAC_LMIN(reg), lmin);
	airoha_fe_wr(eth, REG_FE_MAC_LMAX(reg), lmax);

	airoha_ppe_init_upd_mem(dev, addr);

	return 0;
}

static int airoha_validate_xpon_link_gdm2(struct net_device *netdev,
					  struct airoha_gdm_dev **gdm)
{
	struct airoha_gdm_dev *dev;

	if (!netdev)
		return -EINVAL;

	dev = airoha_gdm_from_netdev(netdev);
	if (!dev || !dev->eth)
		return -ENODEV;

	/*
	 * Link ownership is shared by the supported GPON and XGS-PON MACs. Their
	 * protocol-specific FE and descriptor operations remain separate.
	 */
	if (airoha_is_econet(dev->eth)) {
		if (!airoha_is(dev->eth, econet_en751627, econet_en7528, econet_en7580))
			return -EOPNOTSUPP;
	} else if (!dev->eth->soc->gpon_metadata) {
		return -EOPNOTSUPP;
	}

	if (!dev->port || dev->port->id != AIROHA_GDM2_IDX ||
	    dev->frontend == AIROHA_GDM_FRONTEND_ETHERNET ||
	    dev->frontend == AIROHA_GDM_FRONTEND_XDSL)
		return -EOPNOTSUPP;

	*gdm = dev;
	return 0;
}

static int airoha_validate_xpon_gdm2(struct net_device *netdev,
				     struct airoha_gdm_dev **gdm)
{
	int ret;

	ret = airoha_validate_xpon_link_gdm2(netdev, gdm);
	if (ret)
		return ret;

	return 0;
}


static void airoha_eth_update_gpon_pse_buf(struct airoha_gdm_dev *dev,
					   unsigned int active_channels)
{
	struct airoha_qdma *qdma = &dev->eth->qdma[1];
	u32 chan_thr, total_thr, val;

	/* gpon_init_qdma_tx_buff() starts with conservative thresholds while
	 * only the implicit ONU-ID T-CONT exists. xpon_reset_qdma_tx_buf()
	 * expands them after service T-CONTs have been provisioned.
	 */
	if (active_channels <= 1) {
		chan_thr = EN7523_GPON_PSE_BUF_INIT_CHAN_THR;
		total_thr = EN7523_GPON_PSE_BUF_INIT_TOTAL_THR;
	} else if (active_channels <= EN7523_GPON_PSE_BUF_FEW_CHAN_MAX) {
		chan_thr = EN7523_GPON_PSE_BUF_FEW_CHAN_THR;
		total_thr = (EN7523_GPON_PSE_BUF_FEW_CHAN_THR +
			     EN7523_GPON_PSE_BUF_CHAN_OVERHEAD - 1) *
			    active_channels;
	} else {
		chan_thr = EN7523_GPON_PSE_BUF_MANY_CHAN_THR;
		total_thr = (EN7523_GPON_PSE_BUF_MANY_CHAN_THR +
			     EN7523_GPON_PSE_BUF_CHAN_OVERHEAD - 1) *
			    (active_channels - 1) + 1;
	}

	val = FIELD_PREP(PSE_BUF_CHAN_THR_MASK, chan_thr) |
	      FIELD_PREP(PSE_BUF_TOTAL_THR_MASK, total_thr);
	airoha_qdma_rmw(qdma, REG_PSE_BUF_USAGE_CFG1,
			PSE_BUF_CHAN_THR_MASK | PSE_BUF_TOTAL_THR_MASK, val);
}

static bool airoha_xpon_has_10g_mac(struct airoha_eth *eth)
{
	return airoha_is(eth, econet_en7580, airoha_en7581,
			 airoha_an7583);
}

static int airoha_xpon_fe_mode(struct airoha_eth *eth, enum xpon_mode mode,
			       enum airoha_xpon_fe_mode *fe_mode)
{
	bool mac_10g = airoha_xpon_has_10g_mac(eth);

	switch (mode) {
	case XPON_MODE_GPON:
		*fe_mode = mac_10g ? AIROHA_XPON_FE_ITU_10G :
				     AIROHA_XPON_FE_ITU_1G;
		break;
	case XPON_MODE_EPON:
		*fe_mode = mac_10g ? AIROHA_XPON_FE_IEEE_10G :
				     AIROHA_XPON_FE_IEEE_1G;
		break;
	case XPON_MODE_XGPON:
	case XPON_MODE_XGSPON:
	case XPON_MODE_NGPON2:
		if (!mac_10g)
			return -EOPNOTSUPP;
		*fe_mode = AIROHA_XPON_FE_ITU_10G;
		break;
	case XPON_MODE_XEPON:
		if (!mac_10g)
			return -EOPNOTSUPP;
		*fe_mode = AIROHA_XPON_FE_IEEE_10G;
		break;
	default:
		/* No verified 25G/50G FE or QDMA backend in this SDK. */
		return -EOPNOTSUPP;
	}

	return 0;
}

/*
 * xpon_10g/gpon_wan.c uses QDMA_API_SET_CHANNEL_CLOSE_STATUS() on
 * T-CONT creation/removal.  On EN7580/EN7581/AN7583, QUEUE_CLOSE_CFG
 * (0xa0..0xbc) is write-only.  Preserve all four channels sharing each
 * 32-bit register in a software shadow instead of doing a MMIO RMW.
 *
 * Caller does not hold dev->xpon_txq_lock.  Channel/queue mappings are
 * separate from GEM or LLID identifiers.
 */
static int airoha_xpon_qdma_channel_close(struct airoha_gdm_dev *dev,
					  unsigned int channel, bool close)
{
	struct airoha_qdma *qdma = &dev->eth->qdma[1];
	unsigned long flags;
	u32 mask, value;
	unsigned int idx;

	if (channel >= 32)
		return -EINVAL;

	if (!qdma->regs)
		return -ENODEV;

	idx = channel >> 2;
	mask = 0xffU << ((channel & 3) * 8);
	spin_lock_irqsave(&dev->xpon_txq_lock, flags);

	value = dev->xpon_txq_disabled[idx];
	value = close ? (value | mask) : (value & ~mask);
	dev->xpon_txq_disabled[idx] = value;
	airoha_qdma_wr(qdma, REG_QUEUE_CLOSE_CFG(channel), value);

	spin_unlock_irqrestore(&dev->xpon_txq_lock, flags);

	return 0;
}

/* Reset the 32 x 8 QDMA queue-close bits when entering a new 10G session.
 * This must run only after the previous session's TX has been quiesced and
 * its channels retired by the provider.
 */
static void airoha_xpon_qdma_reset_channel_close(struct airoha_gdm_dev *dev)
{
	struct airoha_qdma *qdma = &dev->eth->qdma[1];
	unsigned long flags;
	int i;

	if (!qdma->regs)
		return;

	spin_lock_irqsave(&dev->xpon_txq_lock, flags);

	for (i = 0; i < ARRAY_SIZE(dev->xpon_txq_disabled); i++) {
		dev->xpon_txq_disabled[i] = 0;
		airoha_qdma_wr(qdma, REG_QUEUE_CLOSE_CFG(i << 2), 0);
	}

	spin_unlock_irqrestore(&dev->xpon_txq_lock, flags);
}

static int airoha_xpon_set_mode(struct net_device *netdev,
				enum xpon_mode mode)
{
	struct airoha_gdm_dev *dev;
	enum airoha_xpon_fe_mode fe_mode;
	struct airoha_eth *eth;
	struct airoha_qdma *qdma;
	u32 max_frame_len;
	bool itu, gpon_1g;
	int ret;

	ret = airoha_validate_xpon_gdm2(netdev, &dev);
	if (ret)
		return ret;

	eth = dev->eth;
	ret = airoha_xpon_fe_mode(eth, mode, &fe_mode);
	if (ret)
		return ret;

	qdma = &eth->qdma[1];
	itu = fe_mode == AIROHA_XPON_FE_ITU_1G ||
	      fe_mode == AIROHA_XPON_FE_ITU_10G;
	gpon_1g = fe_mode == AIROHA_XPON_FE_ITU_1G;

	/*
	 * FE_API_SET_GDMA_MISC_CONFIG() in the SDK modifies GDM2_RLS_MODE
	 * for the EN7523 1G GPON MAC only.  Other values of the SDK's
	 * FE_MISC_CONFIG enum are not literal GDM2 register bitfields.
	 */
	if (airoha_is(eth, airoha_en7523, airoha_an7552))
		airoha_fe_rmw(eth, REG_GDM_MISC_CFG, GDM2_RLS_MODE_MASK,
			      gpon_1g ? GDM2_RLS_MODE_MASK : 0);

	/* gwan_channel_init() (both xpon_1g and xpon_10g): GPON 60..2000. */
	max_frame_len = itu ? EN7523_GPON_MAX_FRAME_LEN : AIROHA_MAX_RX_SIZE;
	airoha_fe_rmw(eth, REG_GDM_LEN_CFG(AIROHA_GDM2_IDX),
		      GDM_SHORT_LEN_MASK | GDM_LONG_LEN_MASK,
		      FIELD_PREP(GDM_SHORT_LEN_MASK, itu ? 60 : ETH_HLEN) |
		      FIELD_PREP(GDM_LONG_LEN_MASK, max_frame_len));

	if (itu)
		airoha_fe_clear(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX),
				GDM_DROP_CRC_ERR_MASK);
	else
		airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX),
			      GDM_DROP_CRC_ERR_MASK);

	/*
	 * The EN7523 GPON QDMA/PSE estimator requires its threshold table.
	 * Do not reuse those thresholds for the xpon_10g QDMA backend: the
	 * vendor 10G stack uses channel-close status and T-CONT setup instead.
	 */
	if (gpon_1g && airoha_is(eth, airoha_en7523)) {
		airoha_eth_update_gpon_pse_buf(dev, 1);
		airoha_qdma_set(qdma, REG_PSE_BUF_USAGE_CFG,
				PSE_BUF_ESTIMATE_EN_MASK);
	} else
		airoha_qdma_clear(qdma, REG_PSE_BUF_USAGE_CFG,
				  PSE_BUF_ESTIMATE_EN_MASK);

	/* No packet from a previous PON session may enter the new mode. */
	airoha_fe_wr(eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX), 0);
	airoha_fe_wr(eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX), 0);
	airoha_fe_wr(eth, REG_CDM_HWF_CHN_EN(2), 0);

	if (airoha_xpon_has_10g_mac(eth))
		airoha_xpon_qdma_reset_channel_close(dev);

	return 0;
}

static int airoha_xpon_set_datapath(struct net_device *netdev,
				  enum xpon_mode mode, bool enable)
{
	struct airoha_gdm_dev *dev;
	enum airoha_xpon_fe_mode fe_mode;
	struct airoha_eth *eth;
	u32 tx = 0, rx = 0, hwf = 0;
	int ret;

	ret = airoha_validate_xpon_gdm2(netdev, &dev);
	if (ret)
		return ret;

	eth = dev->eth;
	ret = airoha_xpon_fe_mode(eth, mode, &fe_mode);
	if (ret)
		return ret;

	/*
	 * Only the baseline FE channels belong to this callback.  The
	 * GPON/NGPON2 10G O8 all-channel map is a separate MAC-state action;
	 * service T-CONTs and LLIDs are provisioned by their own callbacks.
	 */
	switch (fe_mode) {
	case AIROHA_XPON_FE_ITU_1G:
		/* feDevGdm2Cdm2Stop(): TX/HWF allocated by T-CONT. */
		rx = GENMASK(1, 0);
		break;
	case AIROHA_XPON_FE_ITU_10G:
		/* xpon_10g/gpon_dev.c: normal (non-O8) release. */
		tx = BIT(0);
		rx = GENMASK(1, 0);
		hwf = BIT(0);
		break;
	case AIROHA_XPON_FE_IEEE_1G:
		/* xpon_1g/eponFeChannelEnable(): optional OAM-favor TX.
		 * Preserve the existing FE default enabling TX channels 16..23.
		 */
		tx = EN7523_GDM2_EPON_TX_CHN_MASK;
		rx = EN7523_GDM2_EPON_RX_CHN_MASK;
		hwf = EN7523_CDM2_EPON_HWF_CHN_MASK;
		break;
	case AIROHA_XPON_FE_IEEE_10G:
		/* xpon_10g/epon_compile_option_wrapper.c: enable_gdma2(). */
		tx = GENMASK(7, 0);
		rx = GENMASK(7, 0);
		hwf = GENMASK(7, 0);
		break;
	}

	if (!enable) {
		/*
		 * The caller must stop TX/PHY and retire queued frames before
		 * calling this.  Disable the entire old channel map so dynamic
		 * T-CONT bits do not leak into the next PON session.
		 */
		airoha_fe_wr(eth, REG_CDM_HWF_CHN_EN(2), 0);
		airoha_fe_wr(eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX), 0);
		airoha_fe_wr(eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX), 0);
		return 0;
	}

	/* set_mode() has already cleared the old mode's channels. */
	airoha_fe_rmw(eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX), tx, tx);
	airoha_fe_rmw(eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX), rx, rx);
	airoha_fe_rmw(eth, REG_CDM_HWF_CHN_EN(2), hwf, hwf);

	return 0;
}

static int airoha_qdma_set_gpon_dba_report(struct net_device *netdev,
					   int channel, bool enable);

static int airoha_xpon_set_tcont_channel(struct net_device *netdev,
				      unsigned int channel, bool enable)
{
	struct airoha_gdm_dev *dev;
	enum airoha_xpon_fe_mode fe_mode;
	bool gpon_1g, gpon_10g, setup_dba;
	u32 mask;
	int ret;

	ret = airoha_validate_xpon_gdm2(netdev, &dev);
	if (ret)
		return ret;
	if (channel >= 32)
		return -EINVAL;

	ret = airoha_xpon_fe_mode(dev->eth, dev->xpon_mode, &fe_mode);
	if (ret)
		return ret;

	gpon_1g = fe_mode == AIROHA_XPON_FE_ITU_1G;
	gpon_10g = fe_mode == AIROHA_XPON_FE_ITU_10G;
	if (!gpon_1g && !gpon_10g)
		return -EOPNOTSUPP;

	setup_dba = gpon_1g && !dev->eth->soc->legacy_qdma &&
		    !airoha_is(dev->eth, airoha_an7552);

	if (setup_dba && enable) {
		ret = airoha_qdma_set_gpon_dba_report(netdev, channel, true);
		if (ret)
			return ret;
	}

	/* xpon_10g/gpon_wan.c opens/closes all eight WAN QDMA TX queues
	 * for the T-CONT; its CDM2 HWF call is commented out in the SDK.
	 */
	if (gpon_10g && enable) {
		ret = airoha_xpon_qdma_channel_close(dev, channel, false);
		if (ret)
			return ret;
	}

	mask = BIT(channel);
	airoha_fe_rmw(dev->eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX),
		      mask, enable ? mask : 0);
	if (gpon_1g)
		airoha_fe_rmw(dev->eth, REG_CDM_HWF_CHN_EN(2),
			      mask, enable ? mask : 0);

	if (gpon_10g && !enable) {
		ret = airoha_xpon_qdma_channel_close(dev, channel, true);
		if (ret)
			return ret;
		/* Channel retirement is performed via retire_channel(). */
	}

	if (gpon_1g) {
		u32 tx_channels;

		tx_channels = airoha_fe_rr(dev->eth,
					   REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX));
		airoha_eth_update_gpon_pse_buf(dev, hweight32(tx_channels));

		if (setup_dba && !enable) {
			ret = airoha_qdma_set_gpon_dba_report(netdev, channel, false);
			if (ret)
				return ret;
		}
	}

	netdev_dbg(netdev, "%s T-CONT channel %u %s\n",
		   gpon_10g ? "10G" : "1G", channel,
		   enable ? "enabled" : "disabled");
	return 0;
}


static void airoha_xpon_unregister_link(struct net_device *netdev,
					const struct airoha_xpon_link_ops *ops,
					void *priv);

static int airoha_xpon_register_link(struct net_device *netdev,
			     enum xpon_mode mode,
			     const struct airoha_xpon_link_ops *ops,
			     void *priv)
{
	struct airoha_gdm_dev *dev;
	unsigned long flags;
	int ret;

	if (!ops || !ops->start || !ops->stop)
		return -EINVAL;

	ret = airoha_validate_xpon_link_gdm2(netdev, &dev);
	if (ret)
		return ret;

	mutex_lock(&dev->xpon_lock);
	if (dev->xpon_ops || dev->xdsl_ops) {
		ret = -EBUSY;
		goto out;
	}

	dev->xpon_ops = ops;
	dev->xpon_priv = priv;
	dev->xpon_mode = mode;
	set_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags);
	spin_lock_irqsave(&dev->xpon_state_lock, flags);
	memset(&dev->xpon_link, 0, sizeof(dev->xpon_link));
	dev->xpon_link.mode = mode;
	spin_unlock_irqrestore(&dev->xpon_state_lock, flags);
	netif_carrier_off(netdev);

	/*
	 * EN7528 uses the Airoha link/MAC backend, but the vendor xPON_1g
	 * stack still delivers GPON/EPON MAC events through QDMA_WAN external
	 * interrupt bits 16/17.
	 */
	if (airoha_is(dev->eth, econet_en751627, econet_en7528)) {
		ret = airoha_qdma_mips_set_xpon_irq(dev->qdma, mode, true);
		if (ret) {
			clear_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags);
			WRITE_ONCE(dev->xpon_ops, NULL);
			synchronize_net();
			dev->xpon_priv = NULL;
			goto out;
		}
	}

out:
	mutex_unlock(&dev->xpon_lock);
	if (ret)
		return ret;

	if (netif_running(netdev)) {
		ret = airoha_gdm_xpon_start(dev);
		if (ret)
			airoha_xpon_unregister_link(netdev, ops, priv);
		return ret;
	}

	return 0;
}

static void airoha_xpon_unregister_link(struct net_device *netdev,
				const struct airoha_xpon_link_ops *ops,
				void *priv)
{
	struct airoha_gdm_dev *dev;
	unsigned long flags;

	if (airoha_validate_xpon_link_gdm2(netdev, &dev))
		return;
	if (READ_ONCE(dev->xpon_ops) != ops || READ_ONCE(dev->xpon_priv) != priv)
		return;

	if (airoha_is(dev->eth, econet_en751627, econet_en7528))
		airoha_qdma_mips_set_xpon_irq(dev->qdma, dev->xpon_mode, false);

	airoha_gdm_xpon_stop(dev);
	mutex_lock(&dev->xpon_lock);
	if (dev->xpon_ops == ops && dev->xpon_priv == priv) {
		WRITE_ONCE(dev->xpon_ops, NULL);
		synchronize_net();
		dev->xpon_priv = NULL;
		clear_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags);
	}
	mutex_unlock(&dev->xpon_lock);
	spin_lock_irqsave(&dev->xpon_state_lock, flags);
	memset(&dev->xpon_link, 0, sizeof(dev->xpon_link));
	spin_unlock_irqrestore(&dev->xpon_state_lock, flags);
	netif_carrier_off(netdev);
}

static void airoha_xpon_update_link(struct net_device *netdev,
				 const struct airoha_xpon_link_state *state)
{
	struct airoha_xpon_link_state new_state;
	struct airoha_gdm_dev *dev;
	unsigned long flags;

	if (!state)
		return;
	if (airoha_validate_xpon_link_gdm2(netdev, &dev))
		return;
	if (!test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags))
		return;
	if (state->mode != READ_ONCE(dev->xpon_mode))
		return;

	new_state = *state;
	new_state.valid = true;

	spin_lock_irqsave(&dev->xpon_state_lock, flags);
	dev->xpon_link = new_state;
	spin_unlock_irqrestore(&dev->xpon_state_lock, flags);

	if (new_state.link && netif_running(netdev))
		netif_carrier_on(netdev);
	else
		netif_carrier_off(netdev);
}

static void airoha_eth_xpon_dump_rx_desc(struct net_device *netdev,
					 struct airoha_queue *q,
					 unsigned int index, u32 ring_base)
{
	struct airoha_qdma_desc *desc;
	u32 ctrl, msg0, msg1, msg2, msg3;
	unsigned int channel, desc_len, gem_port_id;

	if (index >= q->ndesc)
		return;

	desc = &q->desc[index];
	ctrl = le32_to_cpu(READ_ONCE(desc->ctrl));
	msg0 = le32_to_cpu(READ_ONCE(desc->msg0));
	msg1 = le32_to_cpu(READ_ONCE(desc->msg1));
	msg2 = le32_to_cpu(READ_ONCE(desc->msg2));
	msg3 = le32_to_cpu(READ_ONCE(desc->msg3));
	desc_len = FIELD_GET(EN7523_QDMA_DESC_LEN_MASK, ctrl);
	channel = FIELD_GET(EN7523_QDMA_ETH_RXMSG_CHAN_MASK, msg0);
	gem_port_id = FIELD_GET(EN7523_QDMA_ETH_RXMSG_GEM_MASK, msg0);

	dev_info_ratelimited(&netdev->dev,
			     "GPON OAM RX descriptor: index=%u dma=%#010lx ctrl=%#010x done=%u len=%u msg=%#010x/%#010x/%#010x/%#010x oam=%u channel=%u gem=%u no-mic=%u\n",
			     index,
			     (unsigned long)ring_base +
				index * sizeof(struct airoha_qdma_desc),
			     ctrl, !!(ctrl & QDMA_DESC_DONE_MASK), desc_len,
			     msg0, msg1, msg2, msg3,
			     !!(msg0 & EN7523_QDMA_ETH_RXMSG_OAM_MASK),
			     channel, gem_port_id,
			     !!(msg0 & EN7523_QDMA_ETH_RXMSG_NO_MIC_MASK));
}

static void airoha_xpon_dump_oam_rx_state(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev;
	struct airoha_queue *q;
	struct airoha_qdma *qdma;
	u32 cpu_raw, dma_raw, global_cfg, int_enable, int_status;
	u32 ring_base, ring_size, scatter_cfg;
	u32 cpu_idx, dma_idx;
	unsigned int head, tail;
	int ret;

	ret = airoha_validate_xpon_gdm2(netdev, &dev);
	if (ret)
		return;

	rcu_read_lock();
	qdma = rcu_dereference(dev->qdma);
	if (!qdma || airoha_has_legacy_qdma(dev->eth) ||
	    !qdma->q_rx || dev->eth->soc->rx_ring <= 15) {
		rcu_read_unlock();
		dev_info_ratelimited(&netdev->dev,
				     "GPON OAM RX state: QDMA is not attached\n");
		return;
	}

	q = &qdma->q_rx[15];
	if (!q->desc || !q->ndesc) {
		rcu_read_unlock();
		dev_info_ratelimited(&netdev->dev,
				     "GPON OAM RX state: RX ring 15 is not initialized\n");
		return;
	}

	head = READ_ONCE(q->head);
	tail = READ_ONCE(q->tail);
	global_cfg = airoha_qdma_rr(qdma, REG_QDMA_GLOBAL_CFG);
	ring_base = airoha_qdma_rr(qdma, REG_RX_RING_BASE(15));
	ring_size = airoha_qdma_rr(qdma, REG_RX_RING_SIZE(15));
	scatter_cfg = airoha_qdma_rr(qdma, REG_RX_SCATTER_CFG(15));
	cpu_raw = airoha_qdma_rr(qdma, REG_RX_CPU_IDX(15));
	dma_raw = airoha_qdma_rr(qdma, REG_RX_DMA_IDX(15));
	cpu_idx = FIELD_GET(RX_RING_CPU_IDX_MASK, cpu_raw);
	dma_idx = FIELD_GET(RX_RING_DMA_IDX_MASK, dma_raw);
	int_status = airoha_qdma_rr(qdma, REG_INT_STATUS(1));
	int_enable = airoha_qdma_rr(qdma, REG_INT_ENABLE(0, 1));

	dev_info_ratelimited(&netdev->dev,
			     "GPON OAM RX state: qdma=%td global=%#010x cdm2-fwd=%#010x ring=15 base=%#010x size=%#010x scatter=%#010x ndesc=%d queued=%d\n",
			     qdma - &dev->eth->qdma[0], global_cfg,
			     airoha_fe_rr(dev->eth, REG_CDM_FWD_CFG(2)),
			     ring_base, ring_size, scatter_cfg, q->ndesc,
			     READ_ONCE(q->queued));
	dev_info_ratelimited(&netdev->dev,
			     "GPON OAM RX indices: sw=%u/%u hw=%u/%u raw=%#010x/%#010x int=%#010x enable=%#010x check-done=%u rx-dma=%u rx-busy=%u\n",
			     head, tail, cpu_idx, dma_idx, cpu_raw, dma_raw,
			     int_status, int_enable,
			     !!(global_cfg & GLOBAL_CFG_CHECK_DONE_MASK),
			     !!(global_cfg & GLOBAL_CFG_RX_DMA_EN_MASK),
			     !!(global_cfg & GLOBAL_CFG_RX_DMA_BUSY_MASK));

	/* Read descriptor contents after all producer index observations. */
	dma_rmb();
	airoha_eth_xpon_dump_rx_desc(netdev, q, q->ndesc - 1, ring_base);
	airoha_eth_xpon_dump_rx_desc(netdev, q, 0, ring_base);
	airoha_eth_xpon_dump_rx_desc(netdev, q, 1, ring_base);
	airoha_eth_xpon_dump_rx_desc(netdev, q, 2, ring_base);
	rcu_read_unlock();
}

static int airoha_xpon_register_oam(struct net_device *netdev,
				 struct airoha_xpon_oam_handler *handler)
{
	struct airoha_gdm_dev *dev;
	int ret;

	if (!handler || !handler->rx)
		return -EINVAL;

	ret = airoha_validate_xpon_gdm2(netdev, &dev);
	if (ret)
		return ret;
	if (rcu_access_pointer(dev->xpon_oam))
		return -EBUSY;

	rcu_assign_pointer(dev->xpon_oam, handler);
	return 0;
}

static void airoha_xpon_unregister_oam(struct net_device *netdev,
				    struct airoha_xpon_oam_handler *handler)
{
	struct airoha_gdm_dev *dev;

	if (airoha_validate_xpon_gdm2(netdev, &dev))
		return;
	if (rcu_access_pointer(dev->xpon_oam) != handler)
		return;

	RCU_INIT_POINTER(dev->xpon_oam, NULL);
	synchronize_rcu();
}

static void airoha_set_gdm_port_fwd_cfg(struct airoha_eth *eth, u32 addr,
					u32 val)
{
	airoha_fe_rmw(eth, addr, GDM_OCFQ_MASK,
		      FIELD_PREP(GDM_OCFQ_MASK, val));
	airoha_fe_rmw(eth, addr, GDM_MCFQ_MASK,
		      FIELD_PREP(GDM_MCFQ_MASK, val));
	airoha_fe_rmw(eth, addr, GDM_BCFQ_MASK,
		      FIELD_PREP(GDM_BCFQ_MASK, val));
	airoha_fe_rmw(eth, addr, GDM_UCFQ_MASK,
		      FIELD_PREP(GDM_UCFQ_MASK, val));
}

static int airoha_set_vip_for_gdm_port(struct airoha_gdm_dev *dev, bool enable)
{
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	u32 vip_port;

	if (!eth->soc->ops.get_vip_port)
		return 0;

	vip_port = eth->soc->ops.get_vip_port(port, dev->nbq);
	if (enable) {
		airoha_fe_set(eth, REG_FE_VIP_PORT_EN, vip_port);
		airoha_fe_set(eth, REG_FE_IFC_PORT_EN, vip_port);
	} else {
		airoha_fe_clear(eth, REG_FE_VIP_PORT_EN, vip_port);
		airoha_fe_clear(eth, REG_FE_IFC_PORT_EN, vip_port);
	}

	return 0;
}

static void airoha_fe_maccr_init(struct airoha_eth *eth)
{
	int p;

	for (p = 1; p <= eth->soc->max_gdm_ports; p++) {
		airoha_fe_set(eth, REG_GDM_FWD_CFG(p),
			      GDM_TCP_CKSUM_MASK | GDM_UDP_CKSUM_MASK |
			      GDM_IP4_CKSUM_MASK | GDM_DROP_CRC_ERR_MASK);
		airoha_fe_rmw(eth, REG_GDM_LEN_CFG(p),
			      GDM_SHORT_LEN_MASK | GDM_LONG_LEN_MASK,
			      FIELD_PREP(GDM_SHORT_LEN_MASK, 60) |
			      FIELD_PREP(GDM_LONG_LEN_MASK, AIROHA_MAX_RX_SIZE));
	}

	airoha_fe_rmw(eth, REG_CDM_VLAN_CTRL(1),
		      CDM_VLAN_MASK | STAG_EN,
		      FIELD_PREP(CDM_VLAN_MASK, 0x8100) |
		      STAG_EN);

	airoha_fe_set(eth, REG_FE_CPORT_CFG, FE_CPORT_PAD);
}

static void airoha_fe_vip_setup(struct airoha_eth *eth)
{
	bool full_l3_vip = airoha_is(eth, econet_en751221,
				     airoha_en7581, airoha_an7583);

	/* EN751221 and EN7581-class FEs keep the L3 protocol VIP entries.
	 * EN7516/EN7527/EN7528 omit them, while EN7523 handles these paths
	 * through its newer classifier setup.
	 */
	if (full_l3_vip) {
		/* IPv4 -> ICMP */
		airoha_fe_wr(eth, REG_FE_VIP_PATN(0), IPPROTO_ICMP);
		airoha_fe_wr(eth, REG_FE_VIP_EN(0),
			     PATN_FCPU_EN_MASK |
			     FIELD_PREP(PATN_TYPE_MASK, 2) | PATN_EN_MASK);

		/* IPv4 -> IGMP */
		airoha_fe_wr(eth, REG_FE_VIP_PATN(2), IPPROTO_IGMP);
		airoha_fe_wr(eth, REG_FE_VIP_EN(2),
			     PATN_FCPU_EN_MASK |
			     FIELD_PREP(PATN_TYPE_MASK, 2) | PATN_EN_MASK);

		/* IPv6 -> ICMPv6 */
		airoha_fe_wr(eth, REG_FE_VIP_PATN(5), IPPROTO_ICMPV6);
		airoha_fe_wr(eth, REG_FE_VIP_EN(5),
			     PATN_FCPU_EN_MASK |
			     FIELD_PREP(PATN_TYPE_MASK, 2) | PATN_EN_MASK);
	}

	/* ARP remains a FE VIP entry on EcoNet and EN7581-class parts.
	 * EN7523 routes ARP through IFC instead.
	 */
	if (!airoha_is(eth, airoha_en7523)) {
		airoha_fe_wr(eth, REG_FE_VIP_PATN(1), ETH_P_ARP);
		airoha_fe_wr(eth, REG_FE_VIP_EN(1),
			     PATN_FCPU_EN_MASK | PATN_EN_MASK);
	}

	airoha_fe_wr(eth, REG_FE_VIP_PATN(3), ETH_P_PPP_DISC);
	airoha_fe_wr(eth, REG_FE_VIP_EN(3), PATN_FCPU_EN_MASK | PATN_EN_MASK);

	airoha_fe_wr(eth, REG_FE_VIP_PATN(4), PPP_LCP);
	airoha_fe_wr(eth, REG_FE_VIP_EN(4),
		     PATN_FCPU_EN_MASK | FIELD_PREP(PATN_TYPE_MASK, 1) |
		     PATN_EN_MASK);

	airoha_fe_wr(eth, REG_FE_VIP_PATN(6), PPP_IPCP);
	airoha_fe_wr(eth, REG_FE_VIP_EN(6),
		     PATN_FCPU_EN_MASK | FIELD_PREP(PATN_TYPE_MASK, 1) |
		     PATN_EN_MASK);

	airoha_fe_wr(eth, REG_FE_VIP_PATN(7), PPP_CHAP);
	airoha_fe_wr(eth, REG_FE_VIP_EN(7),
		     PATN_FCPU_EN_MASK | FIELD_PREP(PATN_TYPE_MASK, 1) |
		     PATN_EN_MASK);

	/* The newer EN7528 SDK deliberately leaves BOOTP/DHCPv4 out of
	 * the VIP table. Keep the legacy EN751221 and Airoha behaviour.
	 */
	if (!airoha_is(eth, econet_en751627, econet_en7528)) {
		/* BOOTP (0x43) */
		airoha_fe_wr(eth, REG_FE_VIP_PATN(8), 0x43);
		airoha_fe_wr(eth, REG_FE_VIP_EN(8),
			     PATN_FCPU_EN_MASK | PATN_SP_EN_MASK |
			     FIELD_PREP(PATN_TYPE_MASK, 4) | PATN_EN_MASK);

		/* BOOTP (0x44) */
		airoha_fe_wr(eth, REG_FE_VIP_PATN(9), 0x44);
		airoha_fe_wr(eth, REG_FE_VIP_EN(9),
			     PATN_FCPU_EN_MASK | PATN_SP_EN_MASK |
			     FIELD_PREP(PATN_TYPE_MASK, 4) | PATN_EN_MASK);
	}

	/* ISAKMP */
	airoha_fe_wr(eth, REG_FE_VIP_PATN(10), 0x1f401f4);
	airoha_fe_wr(eth, REG_FE_VIP_EN(10),
		     PATN_FCPU_EN_MASK | PATN_DP_EN_MASK | PATN_SP_EN_MASK |
		     FIELD_PREP(PATN_TYPE_MASK, 4) | PATN_EN_MASK);

	airoha_fe_wr(eth, REG_FE_VIP_PATN(11), PPP_IPV6CP);
	airoha_fe_wr(eth, REG_FE_VIP_EN(11),
		     PATN_FCPU_EN_MASK | FIELD_PREP(PATN_TYPE_MASK, 1) |
		     PATN_EN_MASK);

	/* DHCPv6 */
	airoha_fe_wr(eth, REG_FE_VIP_PATN(12), 0x2220223);
	airoha_fe_wr(eth, REG_FE_VIP_EN(12),
		     PATN_FCPU_EN_MASK | PATN_DP_EN_MASK | PATN_SP_EN_MASK |
		     FIELD_PREP(PATN_TYPE_MASK, 4) | PATN_EN_MASK);

	airoha_fe_wr(eth, REG_FE_VIP_PATN(19), PPP_PAP);
	airoha_fe_wr(eth, REG_FE_VIP_EN(19),
		     PATN_FCPU_EN_MASK | FIELD_PREP(PATN_TYPE_MASK, 1) |
		     PATN_EN_MASK);

	/* ETH->ETH_P_1905 (0x893a) */
	airoha_fe_wr(eth, REG_FE_VIP_PATN(20), 0x893a);
	airoha_fe_wr(eth, REG_FE_VIP_EN(20),
		     PATN_FCPU_EN_MASK | PATN_EN_MASK);

	airoha_fe_wr(eth, REG_FE_VIP_PATN(21), ETH_P_LLDP);
	airoha_fe_wr(eth, REG_FE_VIP_EN(21),
		     PATN_FCPU_EN_MASK | PATN_EN_MASK);
}

static u32 airoha_fe_get_pse_queue_rsv_pages(struct airoha_eth *eth,
					     u32 port, u32 queue)
{
	// if (!airoha_is(eth, airoha_en7523))
		airoha_fe_rmw(eth, REG_FE_PSE_QUEUE_CFG_WR,
		      PSE_CFG_PORT_ID_MASK | PSE_CFG_QUEUE_ID_MASK,
		      FIELD_PREP(PSE_CFG_PORT_ID_MASK, port) |
		      FIELD_PREP(PSE_CFG_QUEUE_ID_MASK, queue));

	return airoha_fe_get(eth, REG_FE_PSE_QUEUE_CFG_VAL,
			     PSE_CFG_OQ_RSV_MASK);
}

static void airoha_fe_set_pse_queue_rsv_pages(struct airoha_eth *eth,
					      u32 port, u32 queue, u32 val)
{
	airoha_fe_rmw(eth, REG_FE_PSE_QUEUE_CFG_VAL, PSE_CFG_OQ_RSV_MASK,
		      FIELD_PREP(PSE_CFG_OQ_RSV_MASK, val));
	// if (!airoha_is(eth, airoha_en7523))
		airoha_fe_rmw(eth, REG_FE_PSE_QUEUE_CFG_WR,
		      PSE_CFG_PORT_ID_MASK | PSE_CFG_QUEUE_ID_MASK |
		      PSE_CFG_WR_EN_MASK | PSE_CFG_OQRSV_SEL_MASK,
		      FIELD_PREP(PSE_CFG_PORT_ID_MASK, port) |
		      FIELD_PREP(PSE_CFG_QUEUE_ID_MASK, queue) |
		      PSE_CFG_WR_EN_MASK | PSE_CFG_OQRSV_SEL_MASK);
}

static u32 airoha_fe_get_pse_all_rsv(struct airoha_eth *eth)
{
	return airoha_fe_get(eth, REG_FE_PSE_BUF_SET, PSE_ALLRSV_MASK);
}

static int airoha_fe_set_pse_oq_rsv(struct airoha_eth *eth,
				    u32 port, u32 queue, u32 val)
{
	u32 orig_val = airoha_fe_get_pse_queue_rsv_pages(eth, port, queue);
	u32 tmp, all_rsv, fq_limit;

	airoha_fe_set_pse_queue_rsv_pages(eth, port, queue, val);

	/* modify all rsv */
	all_rsv = airoha_fe_get_pse_all_rsv(eth);
	all_rsv += (val - orig_val);
	airoha_fe_rmw(eth, REG_FE_PSE_BUF_SET, PSE_ALLRSV_MASK,
		      FIELD_PREP(PSE_ALLRSV_MASK, all_rsv));

	if (airoha_is(eth, airoha_en7523)) {
		airoha_fe_wr(eth, REG_FE_PSE_BUF_SET, 0x2b4);
		airoha_fe_wr(eth, REG_PSE_SHARE_USED_THD, 0x1e001f4);
		return 0;
	}

	/* modify hthd */
	fq_limit = airoha_fe_get(eth, eth->soc->pse_fq_cfg, PSE_FQ_LIMIT_MASK);
	tmp = fq_limit - all_rsv - 0x20;
	airoha_fe_rmw(eth, REG_PSE_SHARE_USED_THD,
		      PSE_SHARE_USED_HTHD_MASK,
		      FIELD_PREP(PSE_SHARE_USED_HTHD_MASK, tmp));

	tmp = fq_limit - all_rsv - 0x100;
	airoha_fe_rmw(eth, REG_PSE_SHARE_USED_THD,
		      PSE_SHARE_USED_MTHD_MASK,
		      FIELD_PREP(PSE_SHARE_USED_MTHD_MASK, tmp));
	tmp = (3 * tmp) >> 2;
	airoha_fe_rmw(eth, REG_FE_PSE_BUF_SET,
		      PSE_SHARE_USED_LTHD_MASK,
		      FIELD_PREP(PSE_SHARE_USED_LTHD_MASK, tmp));

	return 0;
}

static void airoha_fe_pse_ports_init(struct airoha_eth *eth)
{
	const u32 pse_port_num_queues[] = {
		[FE_PSE_PORT_CDM1] = 6,
		[FE_PSE_PORT_GDM1] = 6,
		[FE_PSE_PORT_GDM2] = 32,
		[FE_PSE_PORT_GDM3] = 6,
		[FE_PSE_PORT_PPE1] = 4,
		[FE_PSE_PORT_CDM2] = 6,
		[FE_PSE_PORT_CDM3] = 8,
		[FE_PSE_PORT_CDM4] = 10,
		[FE_PSE_PORT_PPE2] = 4,
		[FE_PSE_PORT_GDM4] = 2,
		[FE_PSE_PORT_CDM5] = 2,
	};
	int q;

	if (airoha_ppe_is_enabled(eth, 1)) {
		u32 all_rsv;

		/* hw misses PPE2 oq rsv */
		all_rsv = airoha_fe_get_pse_all_rsv(eth);
		all_rsv += PSE_RSV_PAGES *
			   pse_port_num_queues[FE_PSE_PORT_PPE2];
		airoha_fe_rmw(eth, REG_FE_PSE_BUF_SET, PSE_ALLRSV_MASK,
			      FIELD_PREP(PSE_ALLRSV_MASK, all_rsv));
	}

	/* CDM1 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_CDM1]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_CDM1, q,
					 PSE_QUEUE_RSV_PAGES);
	/* GDM1 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_GDM1]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_GDM1, q,
					 PSE_QUEUE_RSV_PAGES);
	/* GDM2 */
	for (q = 6; q < pse_port_num_queues[FE_PSE_PORT_GDM2]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_GDM2, q, 0);
	/* GDM3 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_GDM3]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_GDM3, q,
					 PSE_QUEUE_RSV_PAGES);
	/* PPE1 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_PPE1]; q++) {
		if (q < pse_port_num_queues[FE_PSE_PORT_PPE1] / 2)
			airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_PPE1, q,
						 PSE_QUEUE_RSV_PAGES);
		else
			airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_PPE1, q, 0);
	}
	/* CDM2 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_CDM2]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_CDM2, q,
					 PSE_QUEUE_RSV_PAGES);
	/* CDM3 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_CDM3] - 1; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_CDM3, q, 0);
	/* CDM4 */
	for (q = 4; q < pse_port_num_queues[FE_PSE_PORT_CDM4]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_CDM4, q,
					 PSE_QUEUE_RSV_PAGES);
	if (airoha_ppe_is_enabled(eth, 1)) {
		/* PPE2 */
		for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_PPE2]; q++) {
			if (q < pse_port_num_queues[FE_PSE_PORT_PPE2] / 2)
				airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_PPE2,
							 q,
							 PSE_QUEUE_RSV_PAGES);
			else
				airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_PPE2,
							 q, 0);
		}
	}
	/* GDM4 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_GDM4]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_GDM4, q,
					 PSE_QUEUE_RSV_PAGES);
	/* CDM5 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_CDM5]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_CDM5, q,
					 PSE_QUEUE_RSV_PAGES);
}

static int airoha_fe_mc_vlan_clear(struct airoha_eth *eth)
{
	int i;

	for (i = 0; i < AIROHA_FE_MC_MAX_VLAN_TABLE; i++) {
		int err, j;
		u32 val;

		airoha_fe_wr(eth, REG_MC_VLAN_DATA, 0x0);

		val = FIELD_PREP(MC_VLAN_CFG_TABLE_ID_MASK, i) |
		      MC_VLAN_CFG_TABLE_SEL_MASK | MC_VLAN_CFG_RW_MASK;
		airoha_fe_wr(eth, REG_MC_VLAN_CFG, val);
		err = read_poll_timeout(airoha_fe_rr, val,
					val & MC_VLAN_CFG_CMD_DONE_MASK,
					USEC_PER_MSEC, 5 * USEC_PER_MSEC,
					false, eth, REG_MC_VLAN_CFG);
		if (err)
			return err;

		for (j = 0; j < AIROHA_FE_MC_MAX_VLAN_PORT; j++) {
			airoha_fe_wr(eth, REG_MC_VLAN_DATA, 0x0);

			val = FIELD_PREP(MC_VLAN_CFG_TABLE_ID_MASK, i) |
			      FIELD_PREP(MC_VLAN_CFG_PORT_ID_MASK, j) |
			      MC_VLAN_CFG_RW_MASK;
			airoha_fe_wr(eth, REG_MC_VLAN_CFG, val);
			err = read_poll_timeout(airoha_fe_rr, val,
						val & MC_VLAN_CFG_CMD_DONE_MASK,
						USEC_PER_MSEC,
						5 * USEC_PER_MSEC, false, eth,
						REG_MC_VLAN_CFG);
			if (err)
				return err;
		}
	}

	return 0;
}

/* EN7516/EN7527/EN7528/EN7580/EN7523 use a 4-bit queue selector
 * with eight CPU reasons per register. EN7581/AN7583 use a 5-bit
 * selector with four reasons per register.
 */
static bool airoha_fe_crsn_qsel_is_4bit(struct airoha_eth *eth)
{
	return airoha_is(eth, airoha_en7523, econet_en751627, econet_en7528,
			 econet_en7580);
}

static void airoha_fe_set_crsn_qsel(struct airoha_eth *eth, int cdm,
				    u8 crsn, u8 qsel)
{
	bool four_bit = airoha_fe_crsn_qsel_is_4bit(eth);
	u32 reasons_per_reg = four_bit ? 8 : 4;
	u32 width = four_bit ? 4 : 5;
	u32 shift = (crsn % reasons_per_reg) * (four_bit ? 4 : 8);
	u32 mask = GENMASK(shift + width - 1, shift);
	u32 reg = crsn / reasons_per_reg;

	airoha_fe_rmw(eth, REG_CDM_CRSN_QSEL(cdm, reg), mask,
		      (u32)qsel << shift);
}

/* set rx queue for lan->wifi traffic to Q1 */
static void airoha_fe_crsn_qsel_init(struct airoha_eth *eth)
{
	static const struct {
		u8 crsn;
		u8 cdm1_qsel;
		u8 cdm2_qsel;
	} qsel[] = {
		{ CRSN_22, CDM_CRSN_QSEL_Q1, CDM_CRSN_QSEL_Q1 },
		{ CRSN_08, CDM_CRSN_QSEL_Q1, CDM_CRSN_QSEL_Q1 },
		{ CRSN_21, CDM_CRSN_QSEL_Q1, CDM_CRSN_QSEL_Q1 },
		{ CRSN_24, CDM_CRSN_QSEL_Q6, CDM_CRSN_QSEL_Q6 },
		{ CRSN_25, CDM_CRSN_QSEL_Q1, CDM_CRSN_QSEL_Q1 },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(qsel); i++) {
		u8 q1 = qsel[i].cdm1_qsel;
		u8 q2 = qsel[i].cdm2_qsel;

		/* Legacy EcoNet QDMA only instantiates RX rings 0 and 1. */
		if (airoha_has_legacy_qdma(eth)) {
			if (q1 >= QDMA_NUM_CHAINS)
				q1 = CDM_CRSN_QSEL_Q1;
			if (q2 >= QDMA_NUM_CHAINS)
				q2 = CDM_CRSN_QSEL_Q1;
		}
		airoha_fe_set_crsn_qsel(eth, 1, qsel[i].crsn, q1);
		airoha_fe_set_crsn_qsel(eth, 2, qsel[i].crsn, q2);
	}
}

static void airoha_fe_lro_rxq_enable(struct airoha_eth *eth, int qdma_id,
				     int lro_queue_index, int qid,
				     int buf_size)
{
	u32 agg_count = airoha_is(eth, airoha_en7523, airoha_an7552) ?
			EN7523_AIROHA_RXQ_LRO_MAX_AGG_COUNT :
			AIROHA_RXQ_LRO_MAX_AGG_COUNT;
	int id = qdma_id + 1;

	airoha_fe_rmw(eth, REG_CDM_LRO_LIMIT(id),
		      CDM_LRO_AGG_NUM_MASK | CDM_LRO_AGG_SIZE_MASK,
		      FIELD_PREP(CDM_LRO_AGG_SIZE_MASK, buf_size) |
		      FIELD_PREP(CDM_LRO_AGG_NUM_MASK, agg_count));
	airoha_fe_rmw(eth, REG_CDM_LRO_AGE_TIME(id),
		      CDM_LRO_AGE_TIME_MASK | CDM_LRO_AGG_TIME_MASK,
		      FIELD_PREP(CDM_LRO_AGE_TIME_MASK,
				 AIROHA_RXQ_LRO_MAX_AGE_TIME) |
		      FIELD_PREP(CDM_LRO_AGG_TIME_MASK,
				 AIROHA_RXQ_LRO_MAX_AGG_TIME));

	switch (eth->soc->version) {
	case econet_en751221:
	case econet_en751627:
	case econet_en7528:
	case econet_en7580:
		break;
	case airoha_en7523: /* airoha_en7523 stores the map in LRO_EN itself: enable (24-27) and qid (0-15) */
		airoha_fe_rmw(eth, REG_CDM_LRO_EN(id),
			      EN7523_LRO_EN_MASK(lro_queue_index) |
			      EN7523_LRO_RXQ_MASK(lro_queue_index),
			      EN7523_LRO_EN_MASK(lro_queue_index) |
			      __field_prep(EN7523_LRO_RXQ_MASK(lro_queue_index),
					   qid));
		break;
	case airoha_an7552:
	case airoha_en7581:
	case airoha_an7583:
		airoha_fe_rmw(eth, REG_CDM_LRO_RXQ(id, lro_queue_index),
			      LRO_RXQ_MASK(lro_queue_index),
			      __field_prep(LRO_RXQ_MASK(lro_queue_index), qid));
		airoha_fe_set(eth, REG_CDM_LRO_EN(id), BIT(lro_queue_index));
		break;
	}
}

static void airoha_fe_lro_disable(struct airoha_eth *eth, int qdma_id)
{
	int i, id = qdma_id + 1;

	switch (eth->soc->version) {
	case econet_en751221:
	case econet_en751627:
	case econet_en7528:
	case econet_en7580:
		break;
	case airoha_en7523:
		airoha_fe_clear(eth, REG_CDM_LRO_EN(id),
			EN7523_LRO_RXQ_EN_MASK | EN7523_LRO_ALL_RXQ_MASK);
		break;
	case airoha_an7552:
		/* Only the first RXQ map exists on this four-ring variant. */
		airoha_fe_clear(eth, REG_CDM_LRO_EN(id), AN7552_LRO_RXQ_EN_MASK);
		airoha_ppe_lro_flush(eth, qdma_id);
		for (i = 0; i < EN7523_AIROHA_MAX_NUM_LRO_QUEUES; i++)
			airoha_fe_clear(eth, REG_CDM_LRO_RXQ(id, i),
					LRO_RXQ_MASK(i));
		break;
	case airoha_en7581:
	case airoha_an7583:
		airoha_fe_clear(eth, REG_CDM_LRO_EN(id), LRO_RXQ_EN_MASK);
		for (i = 0; i < AIROHA_MAX_NUM_LRO_QUEUES; i++)
			airoha_fe_clear(eth, REG_CDM_LRO_RXQ(id, i), LRO_RXQ_MASK(i));
		break;
	}

	airoha_fe_clear(eth, REG_CDM_LRO_LIMIT(id),
			CDM_LRO_AGG_NUM_MASK | CDM_LRO_AGG_SIZE_MASK);
	airoha_fe_clear(eth, REG_CDM_LRO_AGE_TIME(id),
			CDM_LRO_AGE_TIME_MASK | CDM_LRO_AGG_TIME_MASK);
}

static bool airoha_fe_lro_is_enabled(struct airoha_eth *eth, int qdma_id)
{

	switch (eth->soc->version) {
	case airoha_en7523:
		return airoha_fe_get(eth, REG_CDM_LRO_EN(qdma_id + 1),
				     EN7523_LRO_RXQ_EN_MASK);
	case airoha_an7552:
		return airoha_fe_get(eth, REG_CDM_LRO_EN(qdma_id + 1),
				     AN7552_LRO_RXQ_EN_MASK);
	case airoha_en7581:
	case airoha_an7583:
		return airoha_fe_get(eth, REG_CDM_LRO_EN(qdma_id + 1),
				     LRO_RXQ_EN_MASK);
	default:
		return false;
	}
}

static void airoha_dev_lro_enable(struct airoha_gdm_dev *dev)
{
	struct airoha_qdma *qdma = airoha_qdma_deref(dev);
	struct airoha_eth *eth = qdma->eth;
	int qdma_id = qdma - &eth->qdma[0];
	int i, lro_queue_index = 0;

	if (airoha_fe_lro_is_enabled(eth, qdma_id))
		return;

	for (i = 0; i < qdma->eth->soc->rx_ring; i++) {
		struct airoha_queue *q = &qdma->q_rx[i];
		u32 size;

		if (!q->ndesc)
			continue;

		if (!airoha_qdma_is_lro_queue(q))
			continue;

		size = SKB_WITH_OVERHEAD(AIROHA_RX_LEN(q->buf_size));
		if (airoha_is(eth, airoha_en7523, airoha_an7552))
			size = min_t(u32, size,
				     EN7523_AIROHA_RXQ_LRO_MAX_AGG_SIZE);
		size = min_t(u32, size, AIROHA_MAX_RX_SIZE);
		airoha_fe_lro_rxq_enable(eth, qdma_id, lro_queue_index, i,
					 size);
		lro_queue_index++;
	}
}

static void airoha_dev_lro_disable(struct airoha_gdm_dev *dev)
{
	struct airoha_qdma *qdma = airoha_qdma_deref(dev);
	struct airoha_eth *eth = qdma->eth;
	int qdma_id = qdma - &eth->qdma[0];

	if (!airoha_fe_lro_is_enabled(eth, qdma_id))
		return;

	airoha_fe_lro_disable(eth, qdma_id);
}

static void airoha_fe_pse_iq_init(struct airoha_eth *eth)
{
	u32 p2 = 0x10, p5 = 0x40;

	/*
	 * Both EcoNet and newer Airoha SDKs use the same PSE IQ reservation
	 * registers. EN751221 keeps the older P2 reservation, while EN7528
	 * allocates a larger P5 reservation for its GPON multi-TCONT path.
	 */
	if (airoha_is(eth, econet_en751221))
		p2 = 0x20;
	else if (airoha_is(eth, econet_en751627, econet_en7528))
		p5 = 0x80;

	airoha_fe_rmw(eth, REG_PSE_IQ_REV1, PSE_IQ_RES1_P2_MASK,
		      FIELD_PREP(PSE_IQ_RES1_P2_MASK, p2));

	if (airoha_is(eth, econet_en751221)) {
		airoha_fe_rmw(eth, REG_PSE_IQ_REV2, PSE_IQ_RES2_P5_MASK,
			      FIELD_PREP(PSE_IQ_RES2_P5_MASK, p5));
		return;
	}

	airoha_fe_rmw(eth, REG_PSE_IQ_REV2,
		      PSE_IQ_RES2_P5_MASK | PSE_IQ_RES2_P4_MASK,
		      FIELD_PREP(PSE_IQ_RES2_P5_MASK, p5) |
		      FIELD_PREP(PSE_IQ_RES2_P4_MASK, 0x34));
}

static void airoha_fe_pse_init(struct airoha_eth *eth)
{
	u32 reset = FE_RST_CORE_MASK;

	/* Only EN7523 and AN7552 extend the PSE pool with GDMP SRAM. */
	if (airoha_is(eth, airoha_en7523, airoha_an7552)) {
		airoha_wr(eth->gdmp_regs, 0x74, 3);
		airoha_fe_wr(eth, eth->soc->pse_fq_cfg, 0x500);
	}

	if (!airoha_is(eth, airoha_an7552))
		reset |= FE_RST_GDM3_MBI_ARB_MASK | FE_RST_GDM4_MBI_ARB_MASK;
	airoha_fe_wr(eth, REG_FE_RST_GLO_CFG, reset);
	usleep_range(1000, 2000);

	/* AN7552 uses a fixed threshold and keeps silicon OQ reservations. */
	if (airoha_is(eth, airoha_an7552))
		airoha_fe_wr(eth, AN7552_PSE_SHARE_USED_THD, 0x01e001f4);
}

static irqreturn_t airoha_fe_irq_handler(int irq, void *data)
{
	struct airoha_eth *eth = data;
	u32 status, events;
	int bit;

	status = airoha_fe_rr(eth, REG_FE_INT_STATUS);
	status &= airoha_fe_rr(eth, REG_FE_INT_ENABLE) & eth->fe_irq_mask;
	if (!status)
		return IRQ_NONE;

	/* W1C: acknowledge only the enabled events that were observed. */
	airoha_fe_wr(eth, REG_FE_INT_STATUS, status);
	airoha_fe_rr(eth, REG_FE_INT_STATUS);

	for (events = status; events; events &= events - 1) {
		bit = __ffs(events);
		atomic64_inc(&eth->fe_irq_stats[bit]);
	}

	/* The SDK resets the PSE core here. That requires coordinated DMA
	 * recovery; mask this source until reprobe instead of resetting live
	 * queues or repeatedly interrupting on an unrecovered exception.
	 */
	if (status & FE_INT_PSE_EXCEPTION) {
		airoha_fe_clear(eth, REG_FE_INT_ENABLE, FE_INT_PSE_EXCEPTION);
		airoha_fe_rr(eth, REG_FE_INT_ENABLE);
		dev_err_ratelimited(eth->dev,
				    "PSE exception; FE exception interrupt masked\n");
	}

	/* MBI auto-aging events also occur during normal channel retirement. */
	if (status & ~(GDM2_RX_INTR1_MASK | GDM2_TX_INTR2_MASK |
		       FE_INT_PSE_EXCEPTION))
		dev_warn_ratelimited(eth->dev, "FE interrupt status %#08x\n", status);

	return IRQ_HANDLED;
}

static int airoha_fe_irq_init(struct platform_device *pdev,
			      struct airoha_eth *eth)
{
	u32 mask = eth->soc->fe_irq_mask;
	int irq, err;

	/* Keep generations with unverified event maps disabled. */
	if (!mask)
		return 0;

	irq = platform_get_irq_byname_optional(pdev, "fe-error");
	if (irq == -ENXIO) {
		dev_warn(eth->dev, "FE error IRQ missing; event monitoring disabled\n");
		return 0;
	}
	if (irq < 0)
		return dev_err_probe(eth->dev, irq,
				     "failed to get FE error IRQ\n");

	/* FE TSO alerts are separate from PDMA TX completion interrupts. The
	 * SDK does not document the individual meanings of bits 12 through 15.
	 */
	if (airoha_tso_is_v2(eth))
		mask |= FE_INT_TSO_MASK;
	eth->fe_irq_mask = mask;

	err = request_irq(irq, airoha_fe_irq_handler, 0, "airoha-fe-error", eth);
	if (err)
		return dev_err_probe(eth->dev, err,
				     "failed to request FE error IRQ\n");
	eth->fe_irq = irq;

	/* Discard stale status before unmasking the registered handler. */
	airoha_fe_wr(eth, REG_FE_INT_STATUS, mask);
	airoha_fe_wr(eth, REG_FE_INT_ENABLE, mask);
	airoha_fe_rr(eth, REG_FE_INT_ENABLE);
	return 0;
}

static void airoha_fe_irq_cleanup(struct airoha_eth *eth)
{
	if (!eth->fe_irq)
		return;

	/* Stop and synchronize the handler before it can race the mask write. */
	disable_irq(eth->fe_irq);
	airoha_fe_wr(eth, REG_FE_INT_ENABLE, 0);
	airoha_fe_rr(eth, REG_FE_INT_ENABLE);
	free_irq(eth->fe_irq, eth);
	eth->fe_irq = 0;
}

static int airoha_fe_init(struct airoha_eth *eth)
{
	int err;

	/* No FE event may be unmasked before airoha_fe_irq_init(). */
	if (eth->soc->fe_irq_mask) {
		airoha_fe_wr(eth, REG_FE_INT_ENABLE, 0);
		airoha_fe_rr(eth, REG_FE_INT_ENABLE);
	}

	/*
	 * The EN7528 SCU assigns the shared GDMP SRAM to the FE before the
	 * Ethernet driver probes. Increase the PSE free-queue pool to use that
	 * memory. The PSE/core reset is required for the new FQ_MAX value to
	 * become effective. QDMA is not initialized yet at this point, so only
	 * the FE reset line needs to be pulsed here.
	 */
	if (airoha_is(eth, econet_en751627, econet_en7528)) {
		airoha_fe_rmw(eth, REG_EN7528_PSE_FQFC_CFG, EN7528_PSE_FQ_MAX_MASK,
			      FIELD_PREP(EN7528_PSE_FQ_MAX_MASK, EN7528_PSE_FQ_MAX));

		err = reset_control_assert(eth->rsts[0].rstc);
		if (err)
			return err;

		usleep_range(1000, 2000);
		err = reset_control_deassert(eth->rsts[0].rstc);
		if (err)
			return err;
		usleep_range(1000, 2000);

		/* Match fe_reg_setup() and fe_use_gdmp_sram() from the EN7528 SDK. */
		airoha_fe_wr(eth, REG_EN7528_FE_MISC_CFG, 0x2);
		airoha_fe_wr(eth, REG_EN7528_GDM2_TX_CHN_BUF,
			     EN7528_GDM2_TX_CHN_BUF_ENQ |
			     EN7528_GDM2_TX_CHN_BUF_DEQ);
	}

	airoha_fe_pse_iq_init(eth);

	/* VIP classification is shared by the EcoNet and Airoha FEs.
	 * EN7516/EN7527/EN7528 additionally use the same 4-bit CRSN layout
	 * as EN7523. EN751221 keeps its older CRSN programming.
	 */
	if (airoha_is_econet(eth)) {
		airoha_fe_vip_setup(eth);
		if (airoha_is(eth, econet_en751627, econet_en7528, econet_en7580))
			airoha_fe_crsn_qsel_init(eth);
		/* Match the SDK GDM3 padding and RX CRC stripping setup. */
		if (airoha_is(eth, econet_en7580))
			airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM3_IDX),
				      GDM_PAD_EN_MASK | GDM_STRIP_CRC_MASK);
		return 0;
	}

	airoha_fe_maccr_init(eth);

	/* AN7552 uses 32 bytes of PSE L2 space in 128-byte pages. Program
	 * the layout before the core reset, independently of skb headroom.
	 */
	if (airoha_is(eth, airoha_an7552)) {
		airoha_fe_rmw(eth, REG_FE_DMA_GLO_CFG,
			      FE_DMA_GLO_L2_SPACE_MASK | FE_DMA_GLO_PG_SZ_MASK,
			      FIELD_PREP(FE_DMA_GLO_L2_SPACE_MASK, 2) |
			      FE_DMA_GLO_PG_SZ_MASK);
		airoha_fe_pse_init(eth);
	}

	/* enable FE copy engine for KA/DPI where supported */
	airoha_fe_wr(eth, REG_FE_PCE_CFG,
		     airoha_is(eth, airoha_an7552) ? 0 : PCE_DPI_EN_MASK | PCE_KA_EN_MASK);
	/* set vip queue selection to ring 1 */
	airoha_fe_rmw(eth, REG_CDM_FWD_CFG(1),
		      airoha_is(eth, airoha_en7523) ?
		      EN7523_CDM_VIP_QSEL_MASK : CDM_VIP_QSEL_MASK,
		      airoha_is(eth, airoha_en7523) ?
		      FIELD_PREP(EN7523_CDM_VIP_QSEL_MASK, 0x4) :
		      FIELD_PREP(CDM_VIP_QSEL_MASK, 0x4));
	airoha_fe_rmw(eth, REG_CDM_FWD_CFG(2),
		      airoha_is(eth, airoha_en7523) ?
		      EN7523_CDM_VIP_QSEL_MASK : CDM_VIP_QSEL_MASK,
		      airoha_is(eth, airoha_en7523) ?
		      FIELD_PREP(EN7523_CDM_VIP_QSEL_MASK, 0x4) :
		      FIELD_PREP(CDM_VIP_QSEL_MASK, 0x4));
	/* Leave AN7552's CDM OQ maps unchanged. */
	if (!airoha_is(eth, airoha_an7552)) {
		/* set GDM4 source interface offset to 8 */
		if (!airoha_is(eth, airoha_en7523))
			airoha_fe_rmw(eth, REG_GDM_SRC_PORT_SET(4),
				      GDM_SPORT_OFF2_MASK |
				      GDM_SPORT_OFF1_MASK |
				      GDM_SPORT_OFF0_MASK,
				      FIELD_PREP(GDM_SPORT_OFF2_MASK, 8) |
				      FIELD_PREP(GDM_SPORT_OFF1_MASK, 8) |
				      FIELD_PREP(GDM_SPORT_OFF0_MASK, 8));

		/* set PSE Page as 128B */
		airoha_fe_rmw(eth, REG_FE_DMA_GLO_CFG,
			      FE_DMA_GLO_L2_SPACE_MASK | FE_DMA_GLO_PG_SZ_MASK,
			      FIELD_PREP(FE_DMA_GLO_L2_SPACE_MASK, airoha_is(eth, airoha_en7523) ? 3 : 2) |
			      FE_DMA_GLO_PG_SZ_MASK);

		airoha_fe_pse_init(eth);

		/* connect RxRing1 and RxRing15 to PSE Port0 OQ-1
		 * connect other rings to PSE Port0 OQ-0
		 */
		airoha_fe_wr(eth, REG_FE_CDM1_OQ_MAP0, BIT(4));
		airoha_fe_wr(eth, REG_FE_CDM1_OQ_MAP1, BIT(28));
		airoha_fe_wr(eth, REG_FE_CDM1_OQ_MAP2, BIT(4));
		airoha_fe_wr(eth, REG_FE_CDM1_OQ_MAP3, BIT(28));
	}

	airoha_fe_vip_setup(eth);
	/* EN7581 TDMA flow control uses the PSE shared buffer. */
	if (airoha_is(eth, airoha_en7581))
		airoha_fe_clear(eth, REG_PSE_FC_CFG,
				EN7581_PSE_TDMA_SHARE_DIS_MASK);

	/* AN7552 retains silicon OQ reservations and the fixed share threshold. */
	if (!airoha_is(eth, airoha_an7552))
		airoha_fe_pse_ports_init(eth);

	/* The vendor SDK enables these GDM2 handshake modes only on the
	 * EN7581-class FE. EN7523 and AN7552 keep their existing GPON release
	 * handshake; do not enable these bits just because they share other
	 * FE register layouts.
	 */
	if (airoha_is(eth, airoha_en7581, airoha_an7583))
		airoha_fe_set(eth, REG_GDM_MISC_CFG,
			      GDM2_RDM_ACK_WAIT_PREF_MASK |
			      GDM2_CHN_VLD_MODE_MASK);
	/* EN7523 uses the legacy 4-bit OAM selector at bits 31:28.
	 * EN7581-class FE revisions use the wider high selector.
	 */
	airoha_fe_rmw(eth, REG_CDM_FWD_CFG(2),
		      airoha_is(eth, airoha_en7523) ?
		      EN7523_CDM_OAM_QSEL_MASK : CDM_OAM_QSEL_MASK,
		      airoha_is(eth, airoha_en7523) ?
		      FIELD_PREP(EN7523_CDM_OAM_QSEL_MASK, 15) :
		      FIELD_PREP(CDM_OAM_QSEL_MASK, 15));

	if (airoha_is(eth, airoha_en7523))
		airoha_fe_rmw(eth, REG_QDMA_FC_WIFI_SP, WIFI_OFFLOAD_FC_EN_MASK,
			FIELD_PREP(WIFI_OFFLOAD_FC_EN_MASK, 1));

	/* init fragment and assemble Force Port */
	if (airoha_is(eth, airoha_en7581, airoha_an7583)) {
		/* NPU Core-3, NPU Bridge Channel-3 */
		airoha_fe_rmw(eth, REG_IP_FRAG_FP,
		      IP_FRAGMENT_PORT_MASK | IP_FRAGMENT_NBQ_MASK,
		      FIELD_PREP(IP_FRAGMENT_PORT_MASK, 6) |
		      FIELD_PREP(IP_FRAGMENT_NBQ_MASK, 3));
		/* QDMA LAN, RX Ring-22 */
		airoha_fe_rmw(eth, REG_IP_FRAG_FP,
		      IP_ASSEMBLE_PORT_MASK | IP_ASSEMBLE_NBQ_MASK,
		      FIELD_PREP(IP_ASSEMBLE_PORT_MASK, 0) |
		      FIELD_PREP(IP_ASSEMBLE_NBQ_MASK, 22));
	}

	if (!airoha_is(eth, airoha_an7552)) {
		airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM3_IDX),
			      GDM_PAD_EN_MASK | GDM_STRIP_CRC_MASK);
		airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM4_IDX),
			      GDM_PAD_EN_MASK | GDM_STRIP_CRC_MASK);
	}

	/*
	 * GDM2 is used as the EN7523/AN7552 xPON datapath. Short Ethernet
	 * packets such as ARP replies and PPPoE discovery frames must
	 * be padded to ETH_ZLEN before being handed to the GPON MAC.
	 * Without this, the upstream transmits runt frames which are
	 * discarded by the OLT or the peer.
	 */
	if (eth->soc->gpon_metadata)
		airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX),
			      GDM_PAD_EN_MASK);

	if (!airoha_is(eth, airoha_an7552)) {
		/* Enable split for MIB counters for GDM3 and GDM4 */
		airoha_fe_set(eth, REG_FE_GDM_MIB_CFG(AIROHA_GDM3_IDX),
			      FE_GDM_TX_MIB_SPLIT_EN_MASK |
			      FE_GDM_RX_MIB_SPLIT_EN_MASK);
		airoha_fe_set(eth, REG_FE_GDM_MIB_CFG(AIROHA_GDM4_IDX),
			      FE_GDM_TX_MIB_SPLIT_EN_MASK |
			      FE_GDM_RX_MIB_SPLIT_EN_MASK);
	}

	airoha_fe_crsn_qsel_init(eth);

	/* Match the EN7523 QDMA buffer layout used by the vendor firmware.
	 * QDMA0/LAN has 32 MiB for 16K 2 KiB payloads, while QDMA1/WAN has
	 * 16 MiB for 16K 1 KiB payloads.  FAQ thresholds must follow the
	 * payload size selected for the corresponding QDMA.
	 */
	if (airoha_is(eth, airoha_en7523)) {
		airoha_fe_wr(eth, REG_CDM_FAQ_CFG(1), 0x07c7);
		airoha_fe_wr(eth, REG_CDM_FAQ_THR_CFG(1), 0xc40007f0);
		airoha_fe_wr(eth, REG_CDM_FAQ_CFG(2), 0x07e7);
		airoha_fe_wr(eth, REG_CDM_FAQ_THR_CFG(2), 0xc40003f0);
	}

	/* AN7552 QDMA2 flow control uses PSE port 2, OQs 10 and 11. */
	if (airoha_is(eth, airoha_an7552))
		airoha_fe_wr(eth, AN7552_QDMA2_FC_MAPPING5, 0x004b004a);

	airoha_fe_clear(eth, REG_FE_CPORT_CFG, FE_CPORT_QUEUE_XFC_MASK);
	if (!airoha_is(eth, airoha_en7523))
		airoha_fe_set(eth, REG_FE_CPORT_CFG, FE_CPORT_PORT_XFC_MASK);
	else {
		airoha_fe_set(eth, REG_FE_CPORT_CFG, FE_CPORT_PORT_XFC_MASK | FE_CPORT_DIS_FE2GSW_CRC);
		airoha_fe_rmw(eth, REG_FE_CPORT_CFG, FE_CPORT_FE2SW_IPG,
			      FIELD_PREP(FE_CPORT_FE2SW_IPG, 2));
	}

	/* Configure MBI unlock aging without changing AN7552's release mode. */
	if (!airoha_is(eth, airoha_an7552))
		airoha_fe_rmw(eth, REG_GDM_CHN_RLS(2),
			      MBI_RX_AGE_SEL_MASK | MBI_TX_AGE_SEL_MASK,
			      FIELD_PREP(MBI_RX_AGE_SEL_MASK, 3) |
			      FIELD_PREP(MBI_TX_AGE_SEL_MASK, 3));

	/* disable IFC by default */
	airoha_fe_clear(eth, REG_FE_CSR_IFC_CFG, FE_IFC_EN_MASK);

	/* enable sp_tag generation */
	if (airoha_is(eth, airoha_en7523))
		airoha_fe_set(eth, GDM1_BASE_STAG_EN, CPORT_TX_STAG_EN | CPORT_RX_STAG_EN | GDM1_RX_LAN_SPORT);

	if (airoha_is(eth, airoha_an7552)) {
		airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(AIROHA_GDM1_IDX),
					    FE_PSE_PORT_CDM1);
		airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX),
					    FE_PSE_PORT_DROP);
	} else {
		/* enable 1:N vlan action, init vlan table */
		airoha_fe_set(eth, REG_MC_VLAN_EN, MC_VLAN_EN_MASK);
	}

	if (airoha_is(eth, airoha_an7552))
		return 0;
	return airoha_fe_mc_vlan_clear(eth);
}


static int airoha_hw_init(struct platform_device *pdev,
			  struct airoha_eth *eth)
{
	int err, i;

	if (eth->soc->num_xsi_rsts) {
		err = reset_control_bulk_assert(eth->soc->num_xsi_rsts,
						eth->xsi_rsts);
		if (err)
			return err;
	}

	err = reset_control_bulk_assert(AIROHA_MAX_NUM_RSTS, eth->rsts);
	if (err)
		return err;

	if (eth->soc->num_xsi_rsts) {
		err = reset_control_bulk_deassert(eth->soc->num_xsi_rsts,
						  eth->xsi_rsts);
		if (err)
			return err;
	}

	msleep(20);
	err = reset_control_bulk_deassert(AIROHA_MAX_NUM_RSTS, eth->rsts);
	if (err)
		return err;

	msleep(20);
	err = airoha_fe_init(eth);
	if (err)
		return err;

	for (i = 0; i < AIROHA_MAX_NUM_QDMA; i++) {
		err = airoha_qdma_init(pdev, eth, &eth->qdma[i]);
		if (err)
			goto error;
	}

	err = airoha_ppe_init(eth);
	if (err)
		goto error;

	/* GDM netdevs are allocated before PPE so an nvmem -EPROBE_DEFER
	 * cannot leave DMA running. Bind the shared PPE frontend and set
	 * EcoNet offload features before registering the netdevs.
	 */
	for (i = 0; i < eth->soc->max_gdm_ports; i++) {
		struct airoha_gdm_port *port = eth->ports ? eth->ports[i] : NULL;
		int j;

		if (!port)
			continue;
		for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
			struct airoha_gdm_dev *dev = port->devs[j];
			struct net_device *netdev;

			if (!dev)
				continue;

			if (!airoha_is_econet(eth) || !eth->ppe_dev ||
			    !eth->ppe_dev->enabled)
				continue;

			netdev = netdev_from_priv(dev);
			netdev->hw_features |= NETIF_F_HW_TC;
			netdev->features |= NETIF_F_HW_TC;
			netdev->vlan_features |= NETIF_F_HW_TC;
		}
	}

	set_bit(DEV_STATE_INITIALIZED, &eth->state);
	return 0;

error:
	for (i = 0; i < AIROHA_MAX_NUM_QDMA; i++) {
		if (eth->qdma[i].eth)
			airoha_qdma_cleanup(&eth->qdma[i]);
	}

	return err;
}

static void airoha_hw_cleanup(struct airoha_eth *eth)
{
	int i;

	airoha_ppe_deinit(eth);
	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++)
		airoha_qdma_cleanup(&eth->qdma[i]);
}



static void airoha_update_hw_stats(struct airoha_gdm_dev *dev)
{
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	u32 val, i = 0;
	u64 data;

	spin_lock_bh(&port->lock);

	/* Read relevant MIB for GDM with multiple port attached */
	if (port->id == AIROHA_GDM3_IDX || port->id == AIROHA_GDM4_IDX)
		airoha_fe_rmw(eth, REG_FE_GDM_MIB_CFG(port->id),
			      FE_TX_MIB_ID_MASK | FE_RX_MIB_ID_MASK,
			      FIELD_PREP(FE_TX_MIB_ID_MASK, dev->nbq) |
			      FIELD_PREP(FE_RX_MIB_ID_MASK, dev->nbq));

	u64_stats_update_begin(&dev->stats.syncp);

	/* TX - 64-bit H+L registers: hw accumulates the total, read directly.
	 * Use local variable to prevent readers from seeing intermediate values.
	 * Clamp to prevent regression from torn reads between H and L.
	 */
	val = airoha_fe_rr(eth, REG_FE_GDM_TX_OK_PKT_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_TX_OK_PKT_CNT_L(port->id));
	data += val;
	dev->stats.tx_ok_pkts = max(data, dev->stats.tx_ok_pkts);

	val = airoha_fe_rr(eth, REG_FE_GDM_TX_OK_BYTE_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_TX_OK_BYTE_CNT_L(port->id));
	data += val;
	dev->stats.tx_ok_bytes = max(data, dev->stats.tx_ok_bytes);

	/* TX - 32-bit registers: accumulate delta to handle wrap-around. */
	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_DROP_CNT(port->id));
	dev->stats.tx_drops += (u32)(val - dev->stats.mib_prev.tx_drops);
	dev->stats.mib_prev.tx_drops = val;

	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_BC_CNT(port->id));
	dev->stats.tx_broadcast += (u32)(val - dev->stats.mib_prev.tx_broadcast);
	dev->stats.mib_prev.tx_broadcast = val;

	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_MC_CNT(port->id));
	dev->stats.tx_multicast += (u32)(val - dev->stats.mib_prev.tx_multicast);
	dev->stats.mib_prev.tx_multicast = val;

	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_RUNT_CNT(port->id));
	dev->stats.mib_prev.tx_runt64 +=
		(u32)(val - dev->stats.mib_prev.tx_runt);
	dev->stats.mib_prev.tx_runt = val;

	/* tx_len[0]: RUNT (32-bit, delta) + E64 (64-bit, absolute). */
	data = dev->stats.mib_prev.tx_runt64;
	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_E64_CNT_H(port->id));
	data += (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_E64_CNT_L(port->id));
	data += val;
	dev->stats.tx_len[i] = max(data, dev->stats.tx_len[i]);
	i++;

	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L64_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L64_CNT_L(port->id));
	data += val;
	dev->stats.tx_len[i] = max(data, dev->stats.tx_len[i]);
	i++;

	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L127_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L127_CNT_L(port->id));
	data += val;
	dev->stats.tx_len[i] = max(data, dev->stats.tx_len[i]);
	i++;

	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L255_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L255_CNT_L(port->id));
	data += val;
	dev->stats.tx_len[i] = max(data, dev->stats.tx_len[i]);
	i++;

	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L511_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L511_CNT_L(port->id));
	data += val;
	dev->stats.tx_len[i] = max(data, dev->stats.tx_len[i]);
	i++;

	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L1023_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_L1023_CNT_L(port->id));
	data += val;
	dev->stats.tx_len[i] = max(data, dev->stats.tx_len[i]);
	i++;

	val = airoha_fe_rr(eth, REG_FE_GDM_TX_ETH_LONG_CNT(port->id));
	dev->stats.tx_len[i++] += (u32)(val - dev->stats.mib_prev.tx_long);
	dev->stats.mib_prev.tx_long = val;

	/* RX */
	val = airoha_fe_rr(eth, REG_FE_GDM_RX_OK_PKT_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_RX_OK_PKT_CNT_L(port->id));
	data += val;
	dev->stats.rx_ok_pkts = max(data, dev->stats.rx_ok_pkts);

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_OK_BYTE_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_RX_OK_BYTE_CNT_L(port->id));
	data += val;
	dev->stats.rx_ok_bytes = max(data, dev->stats.rx_ok_bytes);

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_DROP_CNT(port->id));
	dev->stats.rx_drops += (u32)(val - dev->stats.mib_prev.rx_drops);
	dev->stats.mib_prev.rx_drops = val;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_BC_CNT(port->id));
	dev->stats.rx_broadcast += (u32)(val - dev->stats.mib_prev.rx_broadcast);
	dev->stats.mib_prev.rx_broadcast = val;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_MC_CNT(port->id));
	dev->stats.rx_multicast += (u32)(val - dev->stats.mib_prev.rx_multicast);
	dev->stats.mib_prev.rx_multicast = val;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ERROR_DROP_CNT(port->id));
	dev->stats.rx_errors += (u32)(val - dev->stats.mib_prev.rx_errors);
	dev->stats.mib_prev.rx_errors = val;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_CRC_ERR_CNT(port->id));
	dev->stats.rx_crc_error += (u32)(val - dev->stats.mib_prev.rx_crc_error);
	dev->stats.mib_prev.rx_crc_error = val;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_OVERFLOW_DROP_CNT(port->id));
	dev->stats.rx_over_errors += (u32)(val - dev->stats.mib_prev.rx_over_errors);
	dev->stats.mib_prev.rx_over_errors = val;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_FRAG_CNT(port->id));
	dev->stats.rx_fragment += (u32)(val - dev->stats.mib_prev.rx_fragment);
	dev->stats.mib_prev.rx_fragment = val;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_JABBER_CNT(port->id));
	dev->stats.rx_jabber += (u32)(val - dev->stats.mib_prev.rx_jabber);
	dev->stats.mib_prev.rx_jabber = val;

	i = 0;
	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_RUNT_CNT(port->id));
	dev->stats.mib_prev.rx_runt64 +=
		(u32)(val - dev->stats.mib_prev.rx_runt);
	dev->stats.mib_prev.rx_runt = val;

	/* rx_len[0]: RUNT (32-bit, delta) + E64 (64-bit, absolute). */
	data = dev->stats.mib_prev.rx_runt64;
	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_E64_CNT_H(port->id));
	data += (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_E64_CNT_L(port->id));
	data += val;
	dev->stats.rx_len[i] = max(data, dev->stats.rx_len[i]);
	i++;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L64_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L64_CNT_L(port->id));
	data += val;
	dev->stats.rx_len[i] = max(data, dev->stats.rx_len[i]);
	i++;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L127_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L127_CNT_L(port->id));
	data += val;
	dev->stats.rx_len[i] = max(data, dev->stats.rx_len[i]);
	i++;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L255_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L255_CNT_L(port->id));
	data += val;
	dev->stats.rx_len[i] = max(data, dev->stats.rx_len[i]);
	i++;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L511_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L511_CNT_L(port->id));
	data += val;
	dev->stats.rx_len[i] = max(data, dev->stats.rx_len[i]);
	i++;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L1023_CNT_H(port->id));
	data = (u64)val << 32;
	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_L1023_CNT_L(port->id));
	data += val;
	dev->stats.rx_len[i] = max(data, dev->stats.rx_len[i]);
	i++;

	val = airoha_fe_rr(eth, REG_FE_GDM_RX_ETH_LONG_CNT(port->id));
	dev->stats.rx_len[i] += (u32)(val - dev->stats.mib_prev.rx_long);
	dev->stats.mib_prev.rx_long = val;

	u64_stats_update_end(&dev->stats.syncp);

	spin_unlock_bh(&port->lock);
}

static void airoha_gdm_update_hw_stats(struct airoha_gdm_dev *dev)
{
	if (airoha_is(dev->eth, econet_en751221, econet_en751627,
		      econet_en751627, econet_en7528, econet_en7580))
		econet_update_hw_stats(dev);
	else
		airoha_update_hw_stats(dev);
}

/* Sample 32-bit byte counters before they wrap, independent of readers. */
static void airoha_gdm_stats_work(struct work_struct *work)
{
	struct airoha_gdm_port *port;
	int i;

	port = container_of(to_delayed_work(work), struct airoha_gdm_port,
			    stats_work);

	/* The modern path reads all NBQs and clears the shared MIB once.
	 * EcoNet has one logical device per GDM.
	 */
	for (i = 0; i < ARRAY_SIZE(port->devs); i++) {
		if (!port->devs[i])
			continue;

		airoha_gdm_update_hw_stats(port->devs[i]);
		break;
	}

	schedule_delayed_work(&port->stats_work, HZ);
}

static bool airoha_gdm_has_extended_stats(struct airoha_gdm_dev *dev)
{
	return !airoha_is_econet(dev->eth) || dev->g2_stats;
}

static void airoha_update_netdev_features(struct airoha_gdm_dev *dev)
{
	struct airoha_eth *eth = dev->eth;
	int i;

	for (i = 0; i < eth->soc->max_gdm_ports; i++) {
		struct airoha_gdm_port *port = eth->ports[i];
		int j;

		if (!port)
			continue;

		for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
			struct airoha_gdm_dev *iter_dev = port->devs[j];
			struct net_device *netdev;

			if (!iter_dev)
				continue;

			netdev = netdev_from_priv(iter_dev);
			if (netdev->reg_state != NETREG_REGISTERED)
				continue;

			netdev_update_features(netdev);
		}
	}
}



static int airoha_xpon_control_start(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev;
	u32 pse_port = FE_PSE_PORT_PPE1;
	int ret;

	ret = airoha_validate_xpon_gdm2(netdev, &dev);
	if (ret)
		return ret;

	mutex_lock(&dev->xpon_lock);
	if (dev->xpon_control_started)
		goto out;

	ret = airoha_set_vip_for_gdm_port(dev, true);
	if (ret)
		goto out;

	/* GDM2 is a WAN datapath and does not carry a DSA source tag. */
	airoha_fe_clear(dev->eth, REG_GDM_INGRESS_CFG(dev->port->id),
			GDM_STAG_EN_MASK);

	if (airoha_ppe_is_enabled(dev->eth, 1))
		pse_port = FE_PSE_PORT_PPE2;
	airoha_set_gdm_port_fwd_cfg(dev->eth,
				    REG_GDM_FWD_CFG(dev->port->id), pse_port);
	WRITE_ONCE(dev->xpon_control_started, true);
out:
	mutex_unlock(&dev->xpon_lock);
	return ret;
}

static void airoha_xpon_control_stop(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev;

	if (airoha_validate_xpon_gdm2(netdev, &dev))
		return;

	mutex_lock(&dev->xpon_lock);
	if (!dev->xpon_control_started)
		goto out;

	WRITE_ONCE(dev->xpon_control_started, false);
	if (!netif_running(netdev)) {
		airoha_set_vip_for_gdm_port(dev, false);
		if (!dev->port->users)
			airoha_set_gdm_port_fwd_cfg(dev->eth,
						    REG_GDM_FWD_CFG(dev->port->id),
						    FE_PSE_PORT_DROP);
	}
out:
	mutex_unlock(&dev->xpon_lock);
}

static void airoha_dev_set_xmit_frame_size(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	airoha_ppe_set_xmit_frame_size(dev);
	if (!airoha_is_lan_gdm_dev(dev)) {
		/* WAN_MTU0 gates the egress *L2 frame* length for wan-port
		 * forwarding (HIT_BIND_EXCEED_MTU). netdev->mtu is the L3
		 * payload limit, so account for the Ethernet header and any
		 * VLAN/PPPoE tags + FCS, otherwise full-size hw-forwarded
		 * frames are bounced to the CPU and offload never engages.
		 */
		u32 wan_mtu = netdev->mtu + ETH_HLEN + 2 * VLAN_HLEN +
			      8 /* PPPoE */ + ETH_FCS_LEN;

		airoha_fe_rmw(dev->eth, REG_WAN_MTU0,
			      WAN_MTU0_MASK,
			      FIELD_PREP(WAN_MTU0_MASK, wan_mtu));
	}
}

static int airoha_dev_stop(struct net_device *netdev);

static int airoha_dev_open(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	bool econet = airoha_is_econet(eth);
	struct airoha_qdma *qdma;
	u32 pse_port = FE_PSE_PORT_PPE1;
	int err;

	if (!eth->soc->num_ppe)
		pse_port = airoha_is_lan_gdm_dev(dev) ?
			   FE_PSE_PORT_CDM1 : FE_PSE_PORT_CDM2;
	qdma = airoha_qdma_deref(dev);
	if (!econet) {
		int qdma_id = qdma - &eth->qdma[0];

		/* HW LRO is configured on the QDMA and it is shared between all
		 * the devices using it. Opening a second device on the same QDMA
		 * turns LRO off rather than refusing to open.
		 */
		if (qdma->users > 1 && airoha_fe_lro_is_enabled(eth, qdma_id)) {
			netdev_info(netdev,
				    "disabling LRO on shared QDMA%d\n", qdma_id);
			airoha_fe_lro_disable(eth, qdma_id);
		}
	}

	/* Keep fixed-link and real PHY configurations working, but allow an
	 * provider-managed GDM2 to run without either. In that case the xPON or
	 * xDSL provider owns carrier, speed and duplex.
	 */
	err = airoha_gdm_phylink_connect(dev, airoha_is_wan_managed(dev));
	if (err) {
		netdev_err(netdev, "could not attach PHY: %d\n", err);
		return err;
	}
	if (!dev->phylink_started &&
	    airoha_is_wan_managed(dev))
		netdev_dbg(netdev,
			   "no PHY or fixed-link, using WAN frontend link state\n");

	if (test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags)) {
		unsigned long flags;
		bool link;

		/* Adopt a link state already published by the xPON provider. */
		spin_lock_irqsave(&dev->xpon_state_lock, flags);
		link = dev->xpon_link.valid && dev->xpon_link.link;
		spin_unlock_irqrestore(&dev->xpon_state_lock, flags);

		if (link)
			netif_carrier_on(netdev);
		else
			netif_carrier_off(netdev);
	}
	if (test_bit(AIROHA_DEV_F_XDSL_MANAGED, &dev->flags)) {
		unsigned long flags;
		bool link;

		spin_lock_irqsave(&dev->xdsl_state_lock, flags);
		link = dev->xdsl_link.valid && dev->xdsl_link.link;
		spin_unlock_irqrestore(&dev->xdsl_state_lock, flags);

		if (link)
			netif_carrier_on(netdev);
		else
			netif_carrier_off(netdev);
	}

	if (econet) {
		bool dsa = netdev_uses_dsa(netdev);
		u16 oversize_len;

		/* Keep the MTK special tag on a DSA conduit and disable it on a
		 * direct PHY/WAN GDM. EN751221 additionally needs the legacy
		 * CDM/GDM special-tag bits used by the vendor datapath.
		 */
		scoped_guard(spinlock, &dev->reg_lock) {
			if (airoha_has_legacy_qdma(eth) &&
			    dev->fport == ETX_FPORT_GDM1) {
				u32 reg = REG_GDM_FWD_CFG(port->id);

				if (dsa)
					airoha_fe_rmw(eth, reg,
						      EN751221_GDM_UNTAG_EN |
						      EN751221_GDM_STAG_EN,
						      EN751221_GDM_STAG_EN);
				else
					airoha_fe_clear(eth, reg,
							EN751221_GDM_STAG_EN);

				airoha_fe_rmw(eth, REG_CDM_CSG_CFG(port->id),
					      EN751221_CDM_STAG_EN,
					      dsa ? EN751221_CDM_STAG_EN : 0);
			}

			if (airoha_is(eth, econet_en7580))
				airoha_fe_rmw(eth, REG_GDM_INGRESS_CFG(port->id),
					      GDM_STAG_EN_MASK,
					      dsa ? GDM_STAG_EN_MASK : 0);
			else
				airoha_fe_wr(eth, REG_GDM_INGRESS_CFG(port->id), dsa);

			oversize_len = econet_gdm_oversize_len(dev, netdev->mtu);
			airoha_fe_rmw(eth, REG_GDM_LEN_CFG(port->id),
				      GDM_SHORT_LEN_MASK | GDM_LONG_LEN_MASK,
				      FIELD_PREP(GDM_SHORT_LEN_MASK, 60) |
				      FIELD_PREP(GDM_LONG_LEN_MASK, oversize_len));
		}

		airoha_qdma_start(qdma);
		netif_tx_start_all_queues(netdev);
	} else {
		netif_tx_start_all_queues(netdev);
		err = airoha_set_vip_for_gdm_port(dev, true);
		if (err) {
			netif_tx_disable(netdev);
			airoha_gdm_phylink_disconnect(dev);
			return err;
		}

		/* GDM3 and GDM4 need SPORT enabled to correctly work. */
		if (netdev_uses_dsa(netdev) || port->id > 2)
			airoha_fe_set(eth, REG_GDM_INGRESS_CFG(port->id),
				      GDM_STAG_EN_MASK);
		else
			airoha_fe_clear(eth, REG_GDM_INGRESS_CFG(port->id),
					GDM_STAG_EN_MASK);

		airoha_dev_set_xmit_frame_size(netdev);
		port->users++;

		if (!airoha_is_lan_gdm_dev(dev) &&
		    airoha_ppe_is_enabled(eth, 1))
			pse_port = FE_PSE_PORT_PPE2;
		airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(port->id),
					    pse_port);

		if ((netdev->features & NETIF_F_LRO) && qdma->users <= 1)
			airoha_dev_lro_enable(dev);

		airoha_update_netdev_features(dev);
	}

	/* Open/stop are serialized by RTNL; the worker only takes port->lock. */
	if (!port->stats_users++)
		schedule_delayed_work(&port->stats_work, HZ);

	err = airoha_gdm_xpon_start(dev);
	if (err) {
		netdev_err(netdev, "failed to start xPON provider: %d\n", err);
		airoha_dev_stop(netdev);
		return err;
	}
	err = airoha_gdm_xdsl_start(dev);
	if (err) {
		netdev_err(netdev, "failed to start xDSL provider: %d\n", err);
		airoha_dev_stop(netdev);
		return err;
	}

	return 0;
}

static int airoha_dev_stop(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;
	bool econet = airoha_is_econet(dev->eth);
	struct airoha_qdma *qdma;

	if (!--port->stats_users)
		cancel_delayed_work_sync(&port->stats_work);

	airoha_gdm_xdsl_stop(dev);
	airoha_gdm_xpon_stop(dev);
	netif_tx_disable(netdev);
	airoha_tso_flush(dev->eth, netdev);
	qdma = airoha_qdma_deref(dev);
	airoha_gdm_update_hw_stats(dev);
	if (airoha_is(dev->eth, airoha_an7552))
		airoha_fe_lro_disable(dev->eth, qdma - dev->eth->qdma);

	if (econet) {
		scoped_guard(spinlock, &dev->reg_lock) {
			if (airoha_is(dev->eth, econet_en7580))
				airoha_fe_clear(dev->eth,
						REG_GDM_INGRESS_CFG(port->id),
						GDM_STAG_EN_MASK);
			else
				airoha_fe_wr(dev->eth, REG_GDM_INGRESS_CFG(port->id), 0);
			if (airoha_has_legacy_qdma(dev->eth) &&
			    dev->fport == ETX_FPORT_GDM1) {
				airoha_fe_clear(dev->eth, REG_GDM_FWD_CFG(port->id),
						EN751221_GDM_STAG_EN);
				airoha_fe_clear(dev->eth, REG_CDM_CSG_CFG(port->id),
						EN751221_CDM_STAG_EN);
			}
		}

		airoha_qdma_stop(qdma);
	} else {
		bool xpon_control;

		netif_carrier_off(netdev);
		xpon_control = READ_ONCE(dev->xpon_control_started);
		if (!xpon_control)
			airoha_set_vip_for_gdm_port(dev, false);

		if (--port->users)
			airoha_ppe_set_xmit_frame_size(dev);
		else if (!xpon_control)
			airoha_set_gdm_port_fwd_cfg(dev->eth,
						    REG_GDM_FWD_CFG(port->id),
						    FE_PSE_PORT_DROP);

		if (netdev->features & NETIF_F_LRO)
			airoha_dev_lro_disable(dev);
	}

	airoha_gdm_phylink_disconnect(dev);

	return 0;
}

static int airoha_gdm_dev_set_macaddr(struct net_device *netdev, void *p)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct sockaddr *addr = p;
	int err;

	err = eth_prepare_mac_addr_change(netdev, p);
	if (err)
		return err;

	err = airoha_set_macaddr(dev, addr->sa_data);
	if (err)
		return err;

	eth_commit_mac_addr_change(netdev, p);

	return 0;
}

static int airoha_enable_gdm2_loopback(struct airoha_gdm_dev *dev)
{
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	u32 val, pse_port, chan;
	int i, src_port;

	src_port = eth->soc->ops.get_sport(port, dev->nbq);
	if (src_port < 0)
		return src_port;

	airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX),
				    FE_PSE_PORT_DROP);
	airoha_fe_clear(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX),
			GDM_STRIP_CRC_MASK);

	/* Enable GDM2 loopback */
	airoha_fe_wr(eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX), 0xffffffff);
	airoha_fe_wr(eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX), 0xffff);

	chan = port->id == AIROHA_GDM3_IDX ? airoha_is(eth, airoha_en7581, airoha_en7523) ? 4 : 3 : 0;
	airoha_fe_rmw(eth, REG_GDM_LPBK_CFG(AIROHA_GDM2_IDX),
		      LPBK_CHAN_MASK | LPBK_MODE_MASK | LPBK_EN_MASK,
		      FIELD_PREP(LPBK_CHAN_MASK, chan) |
		      LBK_GAP_MODE_MASK | LBK_LEN_MODE_MASK |
		      LBK_CHAN_MODE_MASK | LPBK_EN_MASK);
	/* Forward the traffic to the proper GDM port */
	pse_port = port->id == AIROHA_GDM3_IDX ? FE_PSE_PORT_GDM3
					       : FE_PSE_PORT_GDM4;
	airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX),
				    pse_port);

	/* Disable VIP and IFC for GDM2 */
	airoha_fe_clear(eth, REG_FE_VIP_PORT_EN, BIT(AIROHA_GDM2_IDX));
	airoha_fe_clear(eth, REG_FE_IFC_PORT_EN, BIT(AIROHA_GDM2_IDX));

	airoha_fe_rmw(eth, REG_FE_WAN_PORT,
		      WAN1_EN_MASK | WAN1_MASK | WAN0_MASK,
		      FIELD_PREP(WAN0_MASK, src_port));
	val = src_port & SP_CPORT_DFT_MASK;
	airoha_fe_rmw(eth,
		      REG_SP_DFT_CPORT(src_port >> fls(SP_CPORT_DFT_MASK)),
		      SP_CPORT_MASK(val),
		      __field_prep(SP_CPORT_MASK(val), FE_PSE_PORT_CDM2));

	for (i = 0; i < eth->soc->num_ppe; i++)
		airoha_ppe_set_cpu_port(dev, i, AIROHA_GDM2_IDX);

	if (port->id == AIROHA_GDM4_IDX && airoha_is(eth, airoha_en7581)) {
		u32 mask = FC_ID_OF_SRC_PORT_MASK(dev->nbq);

		airoha_fe_rmw(eth, REG_SRC_PORT_FC_MAP6, mask,
			      __field_prep(mask, AIROHA_GDM2_IDX));
	}

	return 0;
}

static int airoha_disable_gdm2_loopback(struct airoha_gdm_dev *dev)
{
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	int i, src_port;
	u32 pse_port;

	src_port = eth->soc->ops.get_sport(dev->port, dev->nbq);
	if (src_port < 0)
		return src_port;

	airoha_fe_clear(eth,
			REG_SP_DFT_CPORT(src_port >> fls(SP_CPORT_DFT_MASK)),
			SP_CPORT_MASK(src_port & SP_CPORT_DFT_MASK));

	airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX),
		      GDM_STRIP_CRC_MASK);
	airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX),
				    FE_PSE_PORT_DROP);
	airoha_fe_clear(eth, REG_GDM_LPBK_CFG(AIROHA_GDM2_IDX),
			LPBK_CHAN_MASK | LPBK_MODE_MASK | LPBK_EN_MASK);
	pse_port = airoha_ppe_is_enabled(eth, 1) ? FE_PSE_PORT_PPE2
						 : FE_PSE_PORT_PPE1;
	airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(AIROHA_GDM2_IDX),
				    pse_port);

	airoha_fe_rmw(eth, REG_FE_WAN_PORT, WAN0_MASK,
		      FIELD_PREP(WAN0_MASK, AIROHA_GDM2_IDX));

	for (i = 0; i < eth->soc->num_ppe; i++)
		airoha_fe_clear(eth, REG_PPE_DFT_CPORT(i, AIROHA_GDM2_IDX),
				DFT_CPORT_MASK(AIROHA_GDM2_IDX));

	/* Enable VIP and IFC for GDM2 */
	airoha_fe_set(eth, REG_FE_VIP_PORT_EN, BIT(AIROHA_GDM2_IDX));
	airoha_fe_set(eth, REG_FE_IFC_PORT_EN, BIT(AIROHA_GDM2_IDX));

	if (port->id == AIROHA_GDM4_IDX && airoha_is(eth, airoha_en7581)) {
		u32 mask = FC_ID_OF_SRC_PORT_MASK(dev->nbq);

		airoha_fe_rmw(eth, REG_SRC_PORT_FC_MAP6, mask,
			      FC_MAP6_DEF_VALUE & mask);
	}

	return 0;
}

static struct airoha_gdm_dev *
airoha_get_wan_gdm_dev(struct airoha_eth *eth)
{
	int i;

	for (i = 0; i < eth->soc->max_gdm_ports; i++) {
		struct airoha_gdm_port *port = eth->ports[i];
		int j;

		if (!port)
			continue;

		for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
			struct airoha_gdm_dev *dev = port->devs[j];

			if (dev && !airoha_is_lan_gdm_dev(dev))
				return dev;
		}
	}

	return NULL;
}

static void airoha_dev_set_qdma(struct airoha_gdm_dev *dev)
{
	struct net_device *netdev = netdev_from_priv(dev);
	struct airoha_qdma *cur_qdma, *qdma;
	struct airoha_eth *eth = dev->eth;
	int i, ppe_id;

	/* QDMA0 is used for lan ports while QDMA1 is used for WAN ports */
	qdma = &eth->qdma[!airoha_is_lan_gdm_dev(dev)];
	cur_qdma = airoha_qdma_deref(dev);

	if (cur_qdma) {
		netif_tx_stop_all_queues(netdev);
		airoha_dev_lro_disable(dev);
	}

	rcu_assign_pointer(dev->qdma, qdma);
	netdev->irq = qdma->irq_banks[0].irq;
	qdma->users++;
	synchronize_rcu();

	/* Set GSW P0 as WAN1 */
	if (airoha_is(dev->qdma->eth, airoha_en7523)) {
		airoha_fe_rmw(eth, REG_FE_WAN_PORT, WAN1_MASK,
				FIELD_PREP(WAN1_MASK, 0x10));
		airoha_fe_rmw(eth, REG_FE_WAN_PORT, WAN1_EN_MASK,
				FIELD_PREP(WAN1_EN_MASK, 1));
		airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(dev->port->id),
			((dev->port->id == AIROHA_GDM3_IDX ||
			  dev->port->id == AIROHA_GDM4_IDX ||
			  dev->port->id == AIROHA_GDM2_IDX) &&
			  airoha_ppe_is_enabled(eth, 1)) ?
			FE_PSE_PORT_PPE2 : FE_PSE_PORT_PPE1);
	}

	ppe_id = !airoha_is_lan_gdm_dev(dev) && airoha_ppe_is_enabled(eth, 1);
	if (eth->soc->num_ppe)
		airoha_ppe_set_cpu_port(dev, ppe_id, airoha_get_fe_port(dev));

	/* Seed qos_stats baselines with the new QDMA block's current
	 * counter values to avoid a spurious spike on the first stats
	 * query after init or migration.
	 */
	for (i = 0; i < ARRAY_SIZE(dev->qos_stats); i++) {
		dev->qos_stats[i].cpu_tx_packets =
			airoha_qdma_rr(qdma, REG_CNTR_VAL(i << 1));
		dev->qos_stats[i].fwd_tx_packets =
			airoha_qdma_rr(qdma, REG_CNTR_VAL((i << 1) + 1));
	}

	if (cur_qdma) {
		cur_qdma->users--;
		netif_tx_wake_all_queues(netdev);
	}

	airoha_update_netdev_features(dev);
	if (netdev->features & NETIF_F_LRO)
		airoha_dev_lro_enable(dev);
}

static int airoha_dev_init(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;
	bool econet = airoha_is_econet(dev->eth);
	int err;

	if (econet) {
		enum etx_fport cpu_fport;

		err = airoha_set_macaddr(dev, netdev->dev_addr);
		if (err)
			return err;

		/* Route each GDM port to the CPU side of its matching QDMA. */
		cpu_fport = dev->fport == ETX_FPORT_GDM2 ?
			    ETX_FPORT_QDMA1_CPU : ETX_FPORT_QDMA0_CPU;
		econet_set_gdm_port_fwd_cfg(dev, cpu_fport);

		if (dev->fport == ETX_FPORT_GDM1) {
			/* Match macSetMACCR() in the EN7512 vendor driver. CDMA1
			 * needs the 0x8100 insertion TPID and GDM1 CPORT padding
			 * before LAN traffic is started.
			 */
			scoped_guard(spinlock, &dev->reg_lock) {
				airoha_fe_rmw(dev->eth, REG_CDM_CSG_CFG(port->id),
					      CDM_CSG_TPID_MASK,
					      FIELD_PREP(CDM_CSG_TPID_MASK,
							 ETH_P_8021Q));
				airoha_fe_set(dev->eth, REG_FE_CPORT_CFG,
					      FE_CPORT_PAD);
			}
		}

		return 0;
	}

	switch (port->id) {
	case AIROHA_GDM3_IDX:
	case AIROHA_GDM4_IDX:
		if (airoha_get_wan_gdm_dev(dev->eth))
			break;
		fallthrough;
	case AIROHA_GDM2_IDX:
		/* GDM2 is always used as wan. */
		set_bit(AIROHA_DEV_F_WAN, &dev->flags);
		break;
	default:
		break;
	}

	airoha_dev_set_qdma(dev);
	err = airoha_set_macaddr(dev, netdev->dev_addr);
	if (err)
		return err;

	if (!airoha_is_lan_gdm_dev(dev) &&
	    (port->id == AIROHA_GDM3_IDX || port->id == AIROHA_GDM4_IDX))
		return airoha_enable_gdm2_loopback(dev);

	return 0;
}

static void airoha_gdm_dev_get_stats64(struct net_device *netdev,
				       struct rtnl_link_stats64 *storage)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	unsigned int start;

	airoha_gdm_update_hw_stats(dev);
	do {
		start = u64_stats_fetch_begin(&dev->stats.syncp);
		storage->rx_packets = dev->stats.rx_ok_pkts;
		storage->tx_packets = dev->stats.tx_ok_pkts;
		storage->rx_bytes = dev->stats.rx_ok_bytes;
		storage->tx_bytes = dev->stats.tx_ok_bytes;
		storage->rx_errors = dev->stats.rx_errors;
		storage->rx_dropped = dev->stats.rx_drops;
		storage->tx_dropped = dev->stats.tx_drops;
		storage->rx_over_errors = dev->stats.rx_over_errors;
		if (airoha_gdm_has_extended_stats(dev)) {
			storage->multicast = dev->stats.rx_multicast;
			storage->rx_crc_errors = dev->stats.rx_crc_error;
		}
	} while (u64_stats_fetch_retry(&dev->stats.syncp, start));

	/* Include drops that happened before a descriptor reached the hardware. */
	storage->tx_dropped += READ_ONCE(netdev->stats.tx_dropped);
}

static int airoha_gdm_dev_change_mtu(struct net_device *netdev, int mtu)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	WRITE_ONCE(netdev->mtu, mtu);

	if (airoha_is_econet(dev->eth)) {
		u16 len = econet_gdm_oversize_len(dev, mtu);

		guard(spinlock)(&dev->reg_lock);
		airoha_fe_rmw(dev->eth, REG_GDM_LEN_CFG(dev->port->id),
			      GDM_LONG_LEN_MASK, FIELD_PREP(GDM_LONG_LEN_MASK, len));
	} else if (dev->port->users) {
		airoha_dev_set_xmit_frame_size(netdev);
	}

	return 0;
}

static u16 airoha_dev_select_queue(struct net_device *netdev,
				   struct sk_buff *skb,
				   struct net_device *sb_dev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;
	int queue, channel;

	/* OFFLOAD_FAST_TXRING_IDX in the EN7580 vendor QDMA LAN driver. */
	if (airoha_is_en7580_xsi(dev))
		return OFFLOAD_FAST_TXRING_IDX;

	/* EcoNet previously had no ndo_select_queue. Preserve the generic
	 * networking-core queue selection now that all GDM netdevs share one
	 * net_device_ops table.
	 */
	if (airoha_is_econet(dev->eth))
		return netdev_pick_tx(netdev, skb, sb_dev);

	/* For DSA devices select the QoS channel according to the DSA user port
	 * index, rely on port id otherwise. Select QoS queue based on skb
	 * priority.
	 */
	channel = netdev_uses_dsa(netdev) ? skb_get_queue_mapping(skb) : port->id;
	channel = channel % AIROHA_NUM_QOS_CHANNELS;
	queue = (skb->priority - 1) % AIROHA_NUM_QOS_QUEUES;
	queue = channel * AIROHA_NUM_QOS_QUEUES + queue;

	return queue % dev->eth->soc->tx_ring;
}

int airoha_get_fe_port(struct airoha_gdm_dev *dev)
{
	struct airoha_gdm_port *port = dev->port;

	return port->id == AIROHA_GDM4_IDX ? FE_PSE_PORT_GDM4
					   : port->id;
}

static bool airoha_gdm2_needs_linear_tx(const struct airoha_gdm_dev *dev)
{
	return airoha_is(dev->eth, airoha_en7523) &&
	        dev->port->id == AIROHA_GDM2_IDX &&
	        !airoha_tso_is_v2(dev->eth);
}

static netdev_features_t airoha_dev_fix_features(struct net_device *netdev,
					 netdev_features_t features)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_qdma *qdma;

	/* EcoNet had no ndo_fix_features callback. Keep its feature set
	 * unchanged; HW LRO/GRO programming below belongs to the modern FE.
	 */
	if (airoha_is_econet(dev->eth))
		return features;

	if (airoha_gdm2_needs_linear_tx(dev))
		features &= ~AIROHA_QDMA_TSO_HW_FEATURES;

	qdma = airoha_qdma_deref(dev);
	if (qdma->users > 1)
		features &= ~NETIF_F_LRO;

	return features;
}

static int airoha_dev_set_features(struct net_device *netdev,
				   netdev_features_t features)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	/* EcoNet had no ndo_set_features callback and does not use the modern
	 * FE LRO registers.
	 */
	if (airoha_is_econet(dev->eth))
		return 0;

	if (features & NETIF_F_LRO)
		airoha_dev_lro_enable(dev);
	else
		airoha_dev_lro_disable(dev);

	return 0;
}

static const struct airoha_xpon_service_cfg *
airoha_eth_xpon_match_service(struct airoha_gdm_dev *dev,
			      bool vlan_valid, u16 vlan_id,
			      bool pcp_valid, u8 pcp)
{
	const struct airoha_xpon_service_cfg *fallback = NULL;
	int i;

	lockdep_assert_held(&dev->xpon_service_lock);
	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		const struct airoha_xpon_service_cfg *service;

		service = &dev->xpon_services.rules[i];
		if (!service->valid)
			continue;
		if (service->default_service)
			fallback = service;
		if (!service->vlan_valid && !service->pcp_valid)
			continue;
		if (service->vlan_valid &&
		    (!vlan_valid || service->vlan_id != vlan_id))
			continue;
		if (service->pcp_valid &&
		    (!pcp_valid || service->pcp != pcp))
			continue;
		fallback = service;
		break;
	}

	return fallback;
}

static int
airoha_eth_xpon_lookup_service(struct airoha_gdm_dev *dev,
			       bool vlan_valid, u16 vlan_id,
			       bool pcp_valid, u8 pcp,
			       struct airoha_xpon_tx_info *info)
{
	const struct airoha_xpon_service_cfg *service = NULL;
	u16 tci;

	spin_lock_bh(&dev->xpon_service_lock);
	/*
	 * ME 78: an untagged frame goes out with the OLT's tag, so it takes the
	 * path a frame of that VLAN (pon0.<VID>) takes.  Without a service for
	 * that VLAN it falls back to the untagged lookup, as before ME 78.
	 */
	tci = dev->xpon_tag_tci;
	if (!vlan_valid && tci)
		service = airoha_eth_xpon_match_service(dev, true,
				tci & VLAN_VID_MASK, true,
				(tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT);
	info->tag = !!service;
	info->tag_tci = tci;
	if (!service)
		service = airoha_eth_xpon_match_service(dev, vlan_valid,
							vlan_id, pcp_valid,
							pcp);
	if (service) {
		info->gem_port_id = service->gem_port_id;
		info->tcont = service->tcont;
		info->queue = service->queue;
		info->oam = false;
	}
	spin_unlock_bh(&dev->xpon_service_lock);

	return service ? 0 : -ENOENT;
}

static int airoha_xpon_get_tx_info(struct net_device *netdev, bool vlan_valid,
				u16 vlan_id, bool pcp_valid, u8 pcp,
				struct airoha_xpon_tx_info *info)
{
	struct airoha_gdm_dev *dev;
	int ret;

	if (!info)
		return -EINVAL;

	ret = airoha_validate_xpon_gdm2(netdev, &dev);
	if (ret)
		return ret;
	if (!test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags) ||
	    dev->xpon_mode != XPON_MODE_GPON)
		return -EOPNOTSUPP;

	ret = airoha_eth_xpon_lookup_service(dev, vlan_valid, vlan_id,
					     pcp_valid, pcp, info);
	/*
	 * Note: a PPE entry does not push the ME 78 tag, so those flows
	 * stay in software; add the tag to the FOE entry if they need offload.
	 */
	if (!ret && info->tag)
		return -EOPNOTSUPP;

	return ret;
}

static int
airoha_eth_xpon_classify(struct airoha_gdm_dev *dev, struct sk_buff *skb,
			 struct airoha_xpon_tx_info *info)
{
	u16 vlan_id = 0;
	u8 pcp = 0;
	bool vlan_valid;

	vlan_valid = skb_vlan_tag_present(skb);
	if (vlan_valid) {
		u16 tci = skb_vlan_tag_get(skb);

		vlan_id = tci & VLAN_VID_MASK;
		pcp = (tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
	} else {
		struct vlan_ethhdr vlan_hdr_buf;
		const struct vlan_ethhdr *vlan_hdr;

		/*
		 * A software 802.1Q device inserts the tag in the Ethernet header
		 * when the lower xPON netdev does not advertise VLAN TX offload.
		 * Classify both that representation and an accelerated skb tag.
		 */
		vlan_hdr = skb_header_pointer(skb, 0, sizeof(vlan_hdr_buf),
					      &vlan_hdr_buf);
		if (vlan_hdr && eth_type_vlan(vlan_hdr->h_vlan_proto)) {
			u16 tci = ntohs(vlan_hdr->h_vlan_TCI);

			vlan_id = tci & VLAN_VID_MASK;
			pcp = (tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
			vlan_valid = true;
		}
	}

	return airoha_eth_xpon_lookup_service(dev, vlan_valid, vlan_id,
					     vlan_valid, pcp, info);
}

static u8 airoha_skb_ip_version(const struct sk_buff *skb)
{
	int offset = skb_network_offset(skb);
	u8 version, *data;

	if (offset < 0)
		return 0;

	data = skb_header_pointer(skb, offset, sizeof(version), &version);

	return data ? *data >> 4 : 0;
}

static u32 airoha_qdma_tx_ico_mask(struct airoha_eth *eth)
{
	return airoha_is(eth, airoha_an7583) ? AN7583_QDMA_ETH_TXMSG_ICO_MASK :
					    QDMA_ETH_TXMSG_ICO_MASK;
}

static u32 airoha_qdma_tx_csum_flags(struct airoha_eth *eth,
				     const struct sk_buff *skb)
{
	u32 flags = 0;

	if (skb->ip_summed != CHECKSUM_PARTIAL)
		return 0;

	if (airoha_skb_ip_version(skb) == 4)
		flags |= airoha_qdma_tx_ico_mask(eth);

	switch (skb->csum_offset) {
	case offsetof(struct tcphdr, check):
		flags |= QDMA_ETH_TXMSG_TCO_MASK;
		break;
	case offsetof(struct udphdr, check):
		/* AN7583 shares the TCP/UDP checksum request in bit 11. */
		flags |= airoha_is(eth, airoha_an7583) ?
			 AN7583_QDMA_ETH_TXMSG_TUCO_MASK : QDMA_ETH_TXMSG_UCO_MASK;
		break;
	}

	return flags;
}

static int airoha_xpon_add_service(struct net_device *netdev,
				const struct airoha_xpon_service_cfg *cfg)
{
	struct airoha_gdm_dev *dev;
	int ret;

	if (!cfg || cfg->gem_port_id > FIELD_MAX(QDMA_ETH_TXMSG_SP_TAG_MASK) ||
	    cfg->tcont >= 32 || cfg->queue >= AIROHA_NUM_QOS_QUEUES)
		return -EINVAL;
	ret = airoha_validate_xpon_gdm2(netdev, &dev);
	if (ret)
		return ret;
	return airoha_xpon_add_service_locked(netdev, dev, cfg);
}

static bool airoha_xpon_del_service(struct net_device *netdev, u32 cookie,
				  u16 *gem_port_id)
{
	struct airoha_gdm_dev *dev;

	if (airoha_validate_xpon_gdm2(netdev, &dev))
		return false;
	return airoha_xpon_remove_service(dev, cookie, gem_port_id);
}

static bool airoha_xpon_has_gem_service(struct net_device *netdev,
				     u16 gem_port_id)
{
	struct airoha_gdm_dev *dev;
	bool found = false;
	int i;

	if (airoha_validate_xpon_gdm2(netdev, &dev))
		return false;

	spin_lock_bh(&dev->xpon_service_lock);
	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++)
		if (dev->xpon_services.rules[i].valid &&
		    !dev->xpon_services.rules[i].tag_untagged &&
		    dev->xpon_services.rules[i].gem_port_id == gem_port_id) {
			found = true;
			break;
		}
	spin_unlock_bh(&dev->xpon_service_lock);

	return found;
}

static void airoha_xpon_flush_services(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev;

	if (airoha_validate_xpon_gdm2(netdev, &dev))
		return;

	spin_lock_bh(&dev->xpon_service_lock);
	memset(&dev->xpon_services, 0, sizeof(dev->xpon_services));
	dev->xpon_tag_tci = 0;
	WRITE_ONCE(dev->xpon_strip_vid, 0);
	spin_unlock_bh(&dev->xpon_service_lock);
}

static netdev_tx_t __airoha_dev_xmit(struct sk_buff *skb,
				     struct net_device *netdev,
				     const struct airoha_xpon_tx_info *xpon)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_xpon_tx_info classified;
	struct airoha_qdma_skb_meta skb_meta;
	bool xpon_oam = xpon && xpon->oam;
	u32 nr_frags, tag = 0, msg0, msg1, len;
	bool en7580_xsi = airoha_is_en7580_xsi(dev);
	struct airoha_queue_entry *e;
	struct airoha_qdma *qdma;
	struct netdev_queue *txq;
	struct airoha_queue *q;
	LIST_HEAD(tx_list);
	int i = 0, qid, chn;
	u16 index;
	u8 fport;

	if (unlikely(READ_ONCE(dev->xpon_tx_stopped))) {
		if (xpon_oam)
			return NETDEV_TX_BUSY;
		dev_kfree_skb_any(skb);
		netdev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}

	rcu_read_lock();
	qdma = rcu_dereference(dev->qdma);
	if (!xpon && test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags) &&
	    dev->xpon_mode == XPON_MODE_GPON) {
		if (airoha_eth_xpon_classify(dev, skb, &classified))
			goto error;
		/* Frees the skb on failure; the error path copes with NULL. */
		if (classified.tag) {
			skb = vlan_insert_tag(skb, htons(ETH_P_8021Q),
					      classified.tag_tci);
			if (!skb)
				goto error;
		}
		xpon = &classified;
	}
	/* Logical xPON endpoints can submit directly, bypassing the core's
	 * feature checks. Keep their packets within the same single-buffer
	 * contract as ordinary GDM2 TX; GSO must be segmented before entry.
	 */
	if (!xpon_oam && airoha_gdm2_needs_linear_tx(dev)) {
		if (unlikely(skb_is_gso(skb)) || skb_linearize(skb))
			goto error;
	}

	qid = airoha_qdma_get_txq(qdma, xpon ? xpon->queue :
				    skb_get_queue_mapping(skb));
	if (xpon) {
		if (!qdma->eth->soc->gpon_metadata)
			goto error;

		msg0 = FIELD_PREP(QDMA_ETH_TXMSG_QUEUE_MASK, xpon->queue) |
		       FIELD_PREP(QDMA_ETH_TXMSG_CHAN_MASK, xpon->tcont) |
		       FIELD_PREP(QDMA_ETH_TXMSG_SP_TAG_MASK,
				  xpon->gem_port_id);
		if (xpon->oam)
			msg0 |= QDMA_ETH_TXMSG_OAM_MASK;
	} else if (airoha_is(qdma->eth, airoha_en7523, econet_en7580,
			     airoha_an7552)) {
		airoha_qdma_skb_get_mtk_meta(skb, netdev,
					     AIROHA_MTK_TAG_TO_DESC,
					     &skb_meta);
		tag = skb_meta.mtk_tag;
		chn = skb_meta.channel;
		/* A direct EN7580 PHY has no MTK tag or switch channel. */
		if (airoha_is(qdma->eth, econet_en7580) &&
		    !skb_meta.has_mtk_tag) {
			tag = 0;
			chn = en7580_xsi ? 12 : 0;
		} else {
			tag |= 0x8000;
		}
		msg0 = FIELD_PREP(QDMA_ETH_TXMSG_CHAN_MASK, chn) |
		       FIELD_PREP(QDMA_ETH_TXMSG_SP_TAG_MASK, tag);
	} else {
		airoha_qdma_skb_get_mtk_meta(skb, netdev,
					     AIROHA_MTK_TAG_TO_DESC,
					     &skb_meta);
		tag = skb_meta.mtk_tag;
		chn = skb_meta.channel;
		msg0 = FIELD_PREP(QDMA_ETH_TXMSG_CHAN_MASK,
				  qid / AIROHA_NUM_QOS_QUEUES) |
		       FIELD_PREP(QDMA_ETH_TXMSG_QUEUE_MASK,
				  qid % AIROHA_NUM_QOS_QUEUES) |
		       FIELD_PREP(QDMA_ETH_TXMSG_SP_TAG_MASK, tag);
	}
	if (!xpon_oam)
		msg0 |= airoha_qdma_tx_csum_flags(qdma->eth, skb);

	/* TSO: fill MSS info in tcp checksum field */
	if (!xpon_oam && skb_is_gso(skb)) {
		if (airoha_tso_version(dev->eth) != AIROHA_TSO_NONE ?
		    airoha_tso_prepare(skb) : skb_cow_head(skb, 0))
			goto error;

		if (skb_shinfo(skb)->gso_type & (SKB_GSO_TCPV4 |
						 SKB_GSO_TCPV6)) {
			__be16 csum = cpu_to_be16(skb_shinfo(skb)->gso_size);

			tcp_hdr(skb)->check = (__force __sum16)csum;
			msg0 |= QDMA_ETH_TXMSG_TCO_MASK |
				QDMA_ETH_TXMSG_TSO_MASK;
			if (skb_shinfo(skb)->gso_type & SKB_GSO_TCPV4)
				msg0 |= airoha_qdma_tx_ico_mask(qdma->eth);
		}
	}

	fport = airoha_get_fe_port(dev);
	if (airoha_is(qdma->eth, econet_en7580)) {
		msg1 = FIELD_PREP(EN7580_QDMA_ETH_TXMSG_NBOQ_MASK,
				  en7580_xsi ? 4 : dev->nbq) |
		       FIELD_PREP(EN7580_QDMA_ETH_TXMSG_FPORT_MASK, fport) |
		       FIELD_PREP(QDMA_ETH_TXMSG_METER_MASK, 0x7f);
		/* Use the TX metadata from the SDK XSI fast hook. */
		if (en7580_xsi)
			msg1 |= GENMASK(9, 0); /* EN7580 accounting groups disabled */
	} else {
		msg1 = FIELD_PREP(QDMA_ETH_TXMSG_NBOQ_MASK,
				  xpon ? xpon->tcont : dev->nbq) |
		       FIELD_PREP(QDMA_ETH_TXMSG_FPORT_MASK, fport) |
		       FIELD_PREP(QDMA_ETH_TXMSG_METER_MASK, 0x7f);
	}

	if (airoha_is(qdma->eth, airoha_an7552) ||
	    (xpon && airoha_is(qdma->eth, airoha_en7581, airoha_an7583)))
		msg1 |= GENMASK(10, 0);

	if (xpon_oam)
		msg1 |= QDMA_ETH_TXMSG_NO_DROP;

	if (!xpon_oam && airoha_tso_is_v2(dev->eth) &&
	    (skb_is_nonlinear(skb) || skb_is_gso(skb))) {
		netdev_tx_t ret;

		ret = airoha_tso_xmit(skb, netdev, qdma->id, msg0, msg1);
		rcu_read_unlock();
		return ret;
	}

	q = &qdma->q_tx[qid];
	if (WARN_ON_ONCE(!q->ndesc))
		goto error;

	spin_lock_bh(&q->lock);

	if (q->flushing)
		goto error_unlock;

	txq = skb_get_tx_queue(netdev, skb);
	nr_frags = 1 + skb_shinfo(skb)->nr_frags;

	if (q->queued + nr_frags >= q->ndesc) {
		/* not enough space in the queue */
		netif_tx_stop_queue(txq);
		q->txq_stopped = true;
		spin_unlock_bh(&q->lock);
		rcu_read_unlock();

		return NETDEV_TX_BUSY;
	}

	e = list_first_entry(&q->tx_list, struct airoha_queue_entry,
			     list);
	index = e - q->entry;

	while (i < nr_frags) {
		struct airoha_qdma_desc *desc = &q->desc[index];
		dma_addr_t addr;
		u32 val;

		if (airoha_qdma_map_tx_entry(qdma->eth, e, skb, i))
			goto error_unmap;

		len = e->dma_len;
		addr = e->dma_addr;
		list_move_tail(&e->list, &tx_list);
		e->skb = i == nr_frags - 1 ? skb : NULL;

		e = list_first_entry(&q->tx_list, struct airoha_queue_entry,
				     list);
		index = e - q->entry;

		val = airoha_is(qdma->eth, airoha_en7523, econet_en7580, airoha_an7552) ?
			FIELD_PREP(EN7523_QDMA_DESC_LEN_MASK, len) :
			FIELD_PREP(QDMA_DESC_LEN_MASK, len);
		if (i < nr_frags - 1)
			val |= FIELD_PREP(QDMA_DESC_MORE_MASK, 1);
		WRITE_ONCE(desc->ctrl, cpu_to_le32(val));
		WRITE_ONCE(desc->addr, cpu_to_le32(addr));
		val = FIELD_PREP(QDMA_DESC_NEXT_ID_MASK, index);
		WRITE_ONCE(desc->data, cpu_to_le32(val));
		WRITE_ONCE(desc->msg0, cpu_to_le32(msg0));
		WRITE_ONCE(desc->msg1, cpu_to_le32(msg1));
		if (!airoha_is(qdma->eth, airoha_en7523, econet_en7580))
			WRITE_ONCE(desc->msg2, cpu_to_le32(0xffff));

		i++;
	}
	while (!list_empty(&tx_list))
		list_del_init(tx_list.next);
	q->queued += i;

	skb_tx_timestamp(skb);
	netdev_tx_sent_queue(txq, skb->len);
	if (q->ndesc - q->queued < q->free_thr) {
		netif_tx_stop_queue(txq);
		q->txq_stopped = true;
	}

	/* A TSO v2 queue can send the next skb through PDMA instead. Publish
	 * QDMA descriptors now so a later PDMA submission cannot leave them
	 * pending behind BQL's stop condition on the shared netdev queue.
	 */
	dma_wmb();
	if (netif_xmit_stopped(txq) || !netdev_xmit_more() ||
	    airoha_tso_is_v2(dev->eth))
		airoha_qdma_rmw(qdma, REG_TX_CPU_IDX(qid),
				TX_RING_CPU_IDX_MASK,
				FIELD_PREP(TX_RING_CPU_IDX_MASK, index));

	spin_unlock_bh(&q->lock);
	rcu_read_unlock();

	return NETDEV_TX_OK;

error_unmap:
	list_for_each_entry(e, &tx_list, list) {
		struct airoha_qdma_desc *desc = &q->desc[e - q->entry];

		airoha_unmap_xmit_buf(qdma->eth, e);
		e->skb = NULL;
		WRITE_ONCE(desc->ctrl, 0);
		WRITE_ONCE(desc->addr, 0);
		WRITE_ONCE(desc->data, 0);
		WRITE_ONCE(desc->msg0, 0);
		WRITE_ONCE(desc->msg1, 0);
		WRITE_ONCE(desc->msg2, 0);
	}
	list_splice(&tx_list, &q->tx_list);
error_unlock:
	spin_unlock_bh(&q->lock);
error:
	if (xpon_oam) {
		rcu_read_unlock();
		return NETDEV_TX_BUSY;
	}

	dev_kfree_skb_any(skb);
	netdev->stats.tx_dropped++;
	rcu_read_unlock();

	return NETDEV_TX_OK;
}

static netdev_tx_t airoha_dev_xmit(struct sk_buff *skb,
				   struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_xpon_vlan_undo undo;
	struct airoha_xpon_tx_info info;
	netdev_tx_t ret;
	int rewritten;

	rewritten = airoha_xpon_tx_vlan(dev, skb, U16_MAX, &info, &undo);
	if (rewritten < 0)
		goto drop;

	if (airoha_has_legacy_qdma(dev->eth))
		ret = rewritten ? __econet_qdma_xmit(skb, netdev, &info) :
				  econet_qdma_xmit(skb, netdev);
	else
		ret = __airoha_dev_xmit(skb, netdev, rewritten ? &info : NULL);
	if (ret == NETDEV_TX_BUSY && rewritten &&
	    airoha_xpon_vlan_restore(skb, &undo))
		goto drop;
	return ret;

drop:
	dev_kfree_skb_any(skb);
	netdev->stats.tx_dropped++;
	return NETDEV_TX_OK;
}

netdev_tx_t airoha_eth_xmit_xpon_data(struct net_device *netdev,
				      struct sk_buff *skb, u8 channel,
				      u16 gem_port_id, u8 queue)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_xpon_tx_info info = {
		.tcont = channel,
		.gem_port_id = gem_port_id,
		.queue = queue,
	};
	struct airoha_xpon_vlan_undo undo;
	struct net_device *upper = skb->dev;
	u16 old_queue = skb_get_queue_mapping(skb);
	struct netdev_queue *txq;
	netdev_tx_t ret;
	int rewritten;

	if (channel >= 32 || queue >= 8 || gem_port_id >= 4096 ||
	    !test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags) ||
	    READ_ONCE(dev->xpon_tx_stopped)) {
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	rewritten = airoha_xpon_tx_vlan(dev, skb, gem_port_id, &info, &undo);
	if (rewritten < 0) {
		dev_kfree_skb_any(skb);
		netdev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}
	skb->dev = netdev;
	skb_set_queue_mapping(skb, queue % netdev->real_num_tx_queues);
	txq = skb_get_tx_queue(netdev, skb);
	__netif_tx_lock_bh(txq);
	if (airoha_is(dev->eth, econet_en751221, econet_en751627, econet_en7528))
		ret = __econet_qdma_xmit(skb, netdev, &info);
	else
		ret = __airoha_dev_xmit(skb, netdev, &info);
	__netif_tx_unlock_bh(txq);
	if (ret == NETDEV_TX_BUSY) {
		if (rewritten && airoha_xpon_vlan_restore(skb, &undo)) {
			dev_kfree_skb_any(skb);
			netdev->stats.tx_dropped++;
			return NETDEV_TX_OK;
		}
		skb->dev = upper;
		skb_set_queue_mapping(skb, old_queue);
	}
	return ret;
}
EXPORT_SYMBOL_GPL(airoha_eth_xmit_xpon_data);

static int airoha_xpon_xmit_oam(struct net_device *netdev, struct sk_buff *skb,
			     u8 channel, u16 gem_port_id)
{
	struct airoha_xpon_tx_info info = {
		.tcont = channel,
		.queue = 7,
		.oam = true,
	};
	struct airoha_gdm_dev *dev;
	netdev_tx_t ret;
	int err;

	err = airoha_validate_xpon_gdm2(netdev, &dev);
	if (err)
		return err;
	if (!skb || gem_port_id > FIELD_MAX(QDMA_ETH_TXMSG_SP_TAG_MASK))
		return -EINVAL;

	info.gem_port_id = gem_port_id;

	/* OMCI frames are generated internally and are not passed through
	 * dev_queue_xmit(), so associate them with the xPON netdev before
	 * the QDMA completion path performs BQL accounting.
	 */
	skb->dev = netdev;
	skb_set_queue_mapping(skb, 7);
	__netif_tx_lock_bh(skb_get_tx_queue(netdev, skb));
	ret = __airoha_dev_xmit(skb, netdev, &info);
	__netif_tx_unlock_bh(netdev_get_tx_queue(netdev, 7));
	return ret == NETDEV_TX_BUSY ? -EBUSY : 0;
}

/* These counters belong to the FE, rather than to an individual GDM. */
static const char airoha_fe_irq_names[32][ETH_GSTRING_LEN] = {
	[8] = "fe_irq_pse_fq_empty",
	[12] = "fe_irq_tso_bit12",
	[13] = "fe_irq_tso_bit13",
	[14] = "fe_irq_tso_bit14",
	[15] = "fe_irq_tso_bit15",
	[16] = "fe_irq_gdm2_tx_mbi_mac",
	[17] = "fe_irq_gdm2_tx_mbi_csr",
	[18] = "fe_irq_gdm2_tx_mbi_aging",
	[20] = "fe_irq_gdm2_rx_mbi_csr",
	[21] = "fe_irq_gdm2_rx_mbi_aging",
	[22] = "fe_irq_gdm2_rx_fifo_overflow",
	[23] = "fe_irq_gdm2_rx_gemport_issue",
	[28] = "fe_irq_pse_exception",
};

static int airoha_get_sset_count(struct net_device *netdev, int sset)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	if (sset != ETH_SS_STATS)
		return -EOPNOTSUPP;

	return hweight32(dev->eth->fe_irq_mask) +
	       airoha_tso_get_sset_count(dev->eth);
}

static void airoha_get_strings(struct net_device *netdev, u32 sset, u8 *data)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	int i;

	if (sset != ETH_SS_STATS)
		return;

	for (i = 0; i < ARRAY_SIZE(airoha_fe_irq_names); i++)
		if (dev->eth->fe_irq_mask & BIT(i))
			ethtool_puts(&data, airoha_fe_irq_names[i]);
	airoha_tso_get_strings(dev->eth, data);
}

static void airoha_get_ethtool_stats(struct net_device *netdev,
				     struct ethtool_stats *stats, u64 *data)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	int i;

	for (i = 0; i < ARRAY_SIZE(airoha_fe_irq_names); i++)
		if (dev->eth->fe_irq_mask & BIT(i))
			*data++ = atomic64_read(&dev->eth->fe_irq_stats[i]);
	airoha_tso_get_stats(dev->eth, data);
}

static void airoha_ethtool_get_mac_stats(struct net_device *netdev,
					 struct ethtool_eth_mac_stats *stats)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	unsigned int start;

	airoha_gdm_update_hw_stats(dev);
	do {
		start = u64_stats_fetch_begin(&dev->stats.syncp);
		stats->FramesTransmittedOK = dev->stats.tx_ok_pkts;
		stats->OctetsTransmittedOK = dev->stats.tx_ok_bytes;
		stats->FramesReceivedOK = dev->stats.rx_ok_pkts;
		stats->OctetsReceivedOK = dev->stats.rx_ok_bytes;
		if (airoha_gdm_has_extended_stats(dev)) {
			stats->MulticastFramesXmittedOK = dev->stats.tx_multicast;
			stats->BroadcastFramesXmittedOK = dev->stats.tx_broadcast;
			stats->BroadcastFramesReceivedOK = dev->stats.rx_broadcast;
		}
	} while (u64_stats_fetch_retry(&dev->stats.syncp, start));
}

static const struct ethtool_rmon_hist_range airoha_ethtool_rmon_ranges[] = {
	{    0,    64 },
	{   65,   127 },
	{  128,   255 },
	{  256,   511 },
	{  512,  1023 },
	{ 1024,  1518 },
	{ 1519, 10239 },
	{},
};

static void
airoha_ethtool_get_rmon_stats(struct net_device *netdev,
			      struct ethtool_rmon_stats *stats,
			      const struct ethtool_rmon_hist_range **ranges)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_hw_stats *hw_stats = &dev->stats;
	unsigned int start;

	BUILD_BUG_ON(ARRAY_SIZE(airoha_ethtool_rmon_ranges) !=
		     ARRAY_SIZE(hw_stats->tx_len) + 1);
	BUILD_BUG_ON(ARRAY_SIZE(airoha_ethtool_rmon_ranges) !=
		     ARRAY_SIZE(hw_stats->rx_len) + 1);

	*ranges = airoha_ethtool_rmon_ranges;
	airoha_gdm_update_hw_stats(dev);
	if (!airoha_gdm_has_extended_stats(dev))
		return;

	do {
		int i;

		start = u64_stats_fetch_begin(&dev->stats.syncp);
		stats->fragments = hw_stats->rx_fragment;
		stats->jabbers = hw_stats->rx_jabber;
		for (i = 0; i < ARRAY_SIZE(airoha_ethtool_rmon_ranges) - 1;
		     i++) {
			stats->hist[i] = hw_stats->rx_len[i];
			stats->hist_tx[i] = hw_stats->tx_len[i];
		}
	} while (u64_stats_fetch_retry(&dev->stats.syncp, start));
}

static int
airoha_ethtool_get_link_ksettings(struct net_device *netdev,
				  struct ethtool_link_ksettings *cmd)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	bool xpon_managed = test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags);
	bool xdsl_managed = test_bit(AIROHA_DEV_F_XDSL_MANAGED, &dev->flags);
	u32 speed = SPEED_UNKNOWN;
	u8 duplex = DUPLEX_UNKNOWN;
	u8 port = PORT_OTHER;
	bool valid = false;
	unsigned long flags;

	if (!xpon_managed && !xdsl_managed)
		return phylink_ethtool_ksettings_get(dev->phylink, cmd);

	if (xpon_managed && dev->xpon_netlink)
		return xpon_ethtool_get_link_ksettings(dev->xpon_netlink, cmd);

	if (xdsl_managed) {
		struct airoha_xdsl_link_state state;

		spin_lock_irqsave(&dev->xdsl_state_lock, flags);
		state = dev->xdsl_link;
		spin_unlock_irqrestore(&dev->xdsl_state_lock, flags);
		valid = state.valid;
		speed = state.speed;
		duplex = state.duplex;
		port = state.port;
	} else {
		struct airoha_xpon_link_state state;

		spin_lock_irqsave(&dev->xpon_state_lock, flags);
		state = dev->xpon_link;
		spin_unlock_irqrestore(&dev->xpon_state_lock, flags);
		valid = state.valid;
		speed = state.speed;
		duplex = state.duplex;
		port = state.port;
	}

	/*
	 * A legacy fixed-link can still provide settings before the xPON
	 * provider publishes its first state. PHY-less ports are reported
	 * directly from the provider and do not depend on phylink.
	 */
	if (!valid && dev->phylink_started)
		return phylink_ethtool_ksettings_get(dev->phylink, cmd);

	ethtool_link_ksettings_zero_link_mode(cmd, supported);
	ethtool_link_ksettings_zero_link_mode(cmd, advertising);
	ethtool_link_ksettings_zero_link_mode(cmd, lp_advertising);
	if (xpon_managed) {
		linkmode_set_bit(ETHTOOL_LINK_MODE_FIBRE_BIT,
				 cmd->link_modes.supported);
		linkmode_set_bit(ETHTOOL_LINK_MODE_FIBRE_BIT,
				 cmd->link_modes.advertising);
	}

	cmd->base.speed = valid ? speed : SPEED_UNKNOWN;
	cmd->base.duplex = valid ? duplex : DUPLEX_UNKNOWN;
	cmd->base.autoneg = AUTONEG_DISABLE;
	cmd->base.port = valid ? port :
		(xpon_managed ? PORT_FIBRE : PORT_OTHER);
	cmd->base.phy_address = 0xff;

	return 0;
}

static int
airoha_ethtool_set_link_ksettings(struct net_device *netdev,
				  const struct ethtool_link_ksettings *cmd)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	if (airoha_is_wan_managed(dev))
		return -EOPNOTSUPP;

	return phylink_ethtool_ksettings_set(dev->phylink, cmd);
}

static int airoha_ethtool_nway_reset(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	if (airoha_is_wan_managed(dev))
		return -EOPNOTSUPP;

	return phylink_ethtool_nway_reset(dev->phylink);
}

static int airoha_qdma_set_chan_tx_sched(struct net_device *netdev,
					 int channel, enum tx_sched_mode mode,
					 const u16 *weights, u8 n_weights)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_qdma *qdma;
	int i;

	qdma = airoha_qdma_deref(dev);
	if (dev->port->id == AIROHA_GDM2_IDX &&
	    test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags) &&
	    airoha_xpon_has_10g_mac(dev->eth)) {
		int err = airoha_xpon_qdma_channel_close(dev, channel, false);

		if (err)
			return err;
	} else {
		for (i = 0; i < AIROHA_NUM_QOS_QUEUES; i++)
			airoha_qdma_clear(qdma, REG_QUEUE_CLOSE_CFG(channel),
					  TXQ_DISABLE_CHAN_QUEUE_MASK(channel, i));
	}

	for (i = 0; i < n_weights; i++) {
		u32 status;
		int err;

		airoha_qdma_wr(qdma, REG_TXWRR_WEIGHT_CFG,
			       TWRR_RW_CMD_MASK |
			       FIELD_PREP(TWRR_CHAN_IDX_MASK, channel) |
			       FIELD_PREP(TWRR_QUEUE_IDX_MASK, i) |
			       FIELD_PREP(TWRR_VALUE_MASK, weights[i]));
		err = read_poll_timeout(airoha_qdma_rr, status,
					status & TWRR_RW_CMD_DONE,
					USEC_PER_MSEC, 10 * USEC_PER_MSEC,
					true, qdma, REG_TXWRR_WEIGHT_CFG);
		if (err)
			return err;
	}

	airoha_qdma_rmw(qdma, REG_CHAN_QOS_MODE(channel >> 3),
			CHAN_QOS_MODE_MASK(channel),
			__field_prep(CHAN_QOS_MODE_MASK(channel), mode));

	return 0;
}

static int airoha_qdma_set_tx_prio_sched(struct net_device *dev, int channel)
{
	static const u16 w[AIROHA_NUM_QOS_QUEUES] = {};

	return airoha_qdma_set_chan_tx_sched(dev, channel, TC_SCH_SP, w,
					     ARRAY_SIZE(w));
}

static int airoha_qdma_set_tx_ets_sched(struct net_device *dev, int channel,
					struct tc_ets_qopt_offload *opt)
{
	struct tc_ets_qopt_offload_replace_params *p = &opt->replace_params;
	enum tx_sched_mode mode = TC_SCH_SP;
	u16 w[AIROHA_NUM_QOS_QUEUES] = {};
	int i, nstrict = 0;

	if (p->bands > AIROHA_NUM_QOS_QUEUES)
		return -EINVAL;

	for (i = 0; i < p->bands; i++) {
		if (!p->quanta[i])
			nstrict++;
	}

	/* this configuration is not supported by the hw */
	if (nstrict == AIROHA_NUM_QOS_QUEUES - 1)
		return -EINVAL;

	/* EN7581 SoC supports fixed QoS band priority where WRR queues have
	 * lowest priorities with respect to SP ones.
	 * e.g: WRR0, WRR1, .., WRRm, SP0, SP1, .., SPn
	 */
	for (i = 0; i < nstrict; i++) {
		if (p->priomap[p->bands - i - 1] != i)
			return -EINVAL;
	}

	for (i = 0; i < p->bands - nstrict; i++) {
		if (p->priomap[i] != nstrict + i)
			return -EINVAL;

		w[i] = p->weights[nstrict + i];
	}

	if (!nstrict)
		mode = TC_SCH_WRR8;
	else if (nstrict < AIROHA_NUM_QOS_QUEUES - 1)
		mode = nstrict + 1;

	return airoha_qdma_set_chan_tx_sched(dev, channel, mode, w,
					     ARRAY_SIZE(w));
}

static int airoha_qdma_get_tx_ets_stats(struct net_device *netdev, int channel,
					struct tc_ets_qopt_offload *opt)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	u32 cpu_tx_packets, fwd_tx_packets;
	struct airoha_qdma *qdma;
	u64 tx_packets;

	qdma = airoha_qdma_deref(dev);
	cpu_tx_packets = airoha_qdma_rr(qdma, REG_CNTR_VAL(channel << 1));
	fwd_tx_packets = airoha_qdma_rr(qdma,
					REG_CNTR_VAL((channel << 1) + 1));
	tx_packets = (u32)(cpu_tx_packets -
			   dev->qos_stats[channel].cpu_tx_packets);
	tx_packets += (u32)(fwd_tx_packets -
			    dev->qos_stats[channel].fwd_tx_packets);

	_bstats_update(opt->stats.bstats, 0, tx_packets);
	dev->qos_stats[channel].cpu_tx_packets = cpu_tx_packets;
	dev->qos_stats[channel].fwd_tx_packets = fwd_tx_packets;

	return 0;
}

static int airoha_tc_setup_qdisc_ets(struct net_device *dev,
				     struct tc_ets_qopt_offload *opt)
{
	int channel;

	if (opt->parent == TC_H_ROOT)
		return -EINVAL;

	channel = TC_H_MIN(opt->parent) % AIROHA_NUM_QOS_CHANNELS;

	switch (opt->command) {
	case TC_ETS_REPLACE:
		return airoha_qdma_set_tx_ets_sched(dev, channel, opt);
	case TC_ETS_DESTROY:
		/* PRIO is default qdisc scheduler */
		return airoha_qdma_set_tx_prio_sched(dev, channel);
	case TC_ETS_STATS:
		return airoha_qdma_get_tx_ets_stats(dev, channel, opt);
	default:
		return -EOPNOTSUPP;
	}
}

static int airoha_qdma_get_rl_param(struct airoha_qdma *qdma, int queue_id,
				    u32 addr, enum trtcm_param_type param,
				    u32 *val_low, u32 *val_high)
{
	u32 idx = QDMA_METER_IDX(queue_id), group = QDMA_METER_GROUP(queue_id);
	u32 val, config = FIELD_PREP(RATE_LIMIT_PARAM_TYPE_MASK, param) |
			  FIELD_PREP(RATE_LIMIT_METER_GROUP_MASK, group) |
			  FIELD_PREP(RATE_LIMIT_PARAM_INDEX_MASK, idx);

	airoha_qdma_wr(qdma, REG_TRTCM_CFG_PARAM(addr), config);
	if (read_poll_timeout(airoha_qdma_rr, val,
			      val & RATE_LIMIT_PARAM_RW_DONE_MASK,
			      USEC_PER_MSEC, 10 * USEC_PER_MSEC, true, qdma,
			      REG_TRTCM_CFG_PARAM(addr)))
		return -ETIMEDOUT;

	*val_low = airoha_qdma_rr(qdma, REG_TRTCM_DATA_LOW(addr));
	if (val_high)
		*val_high = airoha_qdma_rr(qdma, REG_TRTCM_DATA_HIGH(addr));

	return 0;
}

static int airoha_qdma_set_rl_param(struct airoha_qdma *qdma, int queue_id,
				    u32 addr, enum trtcm_param_type param,
				    u32 val)
{
	u32 idx = QDMA_METER_IDX(queue_id), group = QDMA_METER_GROUP(queue_id);
	u32 config = RATE_LIMIT_PARAM_RW_MASK |
		     FIELD_PREP(RATE_LIMIT_PARAM_TYPE_MASK, param) |
		     FIELD_PREP(RATE_LIMIT_METER_GROUP_MASK, group) |
		     FIELD_PREP(RATE_LIMIT_PARAM_INDEX_MASK, idx);

	airoha_qdma_wr(qdma, REG_TRTCM_DATA_LOW(addr), val);
	airoha_qdma_wr(qdma, REG_TRTCM_CFG_PARAM(addr), config);

	return read_poll_timeout(airoha_qdma_rr, val,
				 val & RATE_LIMIT_PARAM_RW_DONE_MASK,
				 USEC_PER_MSEC, 10 * USEC_PER_MSEC, true,
				 qdma, REG_TRTCM_CFG_PARAM(addr));
}

static int airoha_qdma_set_rl_config(struct airoha_qdma *qdma, int queue_id,
				     u32 addr, bool enable, u32 enable_mask)
{
	u32 val;
	int err;

	err = airoha_qdma_get_rl_param(qdma, queue_id, addr, TRTCM_MISC_MODE,
				       &val, NULL);
	if (err)
		return err;

	val = enable ? val | enable_mask : val & ~enable_mask;

	return airoha_qdma_set_rl_param(qdma, queue_id, addr, TRTCM_MISC_MODE,
					val);
}

static int airoha_qdma_set_rl_token_bucket(struct airoha_qdma *qdma,
					   int queue_id, u32 rate_val,
					   u32 bucket_size)
{
	u32 val, config, tick, unit, rate, rate_frac;
	int err;

	err = airoha_qdma_get_rl_param(qdma, queue_id, REG_INGRESS_TRTCM_CFG,
				       TRTCM_MISC_MODE, &config, NULL);
	if (err)
		return err;

	val = airoha_qdma_rr(qdma, REG_INGRESS_TRTCM_CFG);
	tick = FIELD_GET(INGRESS_FAST_TICK_MASK, val);
	if (config & TRTCM_TICK_SEL)
		tick *= FIELD_GET(INGRESS_SLOW_TICK_RATIO_MASK, val);
	if (!tick)
		return -EINVAL;

	unit = (config & TRTCM_PKT_MODE) ? 1000000 / tick : 8000 / tick;
	if (!unit)
		return -EINVAL;

	rate = rate_val / unit;
	rate_frac = rate_val % unit;
	rate_frac = FIELD_PREP(TRTCM_TOKEN_RATE_MASK, rate_frac) / unit;
	rate = FIELD_PREP(TRTCM_TOKEN_RATE_MASK, rate) |
	       FIELD_PREP(TRTCM_TOKEN_RATE_FRACTION_MASK, rate_frac);

	err = airoha_qdma_set_rl_param(qdma, queue_id, REG_INGRESS_TRTCM_CFG,
				       TRTCM_TOKEN_RATE_MODE, rate);
	if (err)
		return err;

	val = bucket_size;
	if (!(config & TRTCM_PKT_MODE))
		val = max_t(u32, val, MIN_TOKEN_SIZE);
	val = min_t(u32, __fls(val), MAX_TOKEN_SIZE_OFFSET);

	return airoha_qdma_set_rl_param(qdma, queue_id, REG_INGRESS_TRTCM_CFG,
					TRTCM_BUCKETSIZE_SHIFT_MODE, val);
}

static int airoha_qdma_init_rl_config(struct airoha_qdma *qdma, int queue_id,
				      bool enable, enum trtcm_unit_type unit)
{
	bool tick_sel = queue_id == 0 || queue_id == 2 || queue_id == 8;
	enum trtcm_param mode = TRTCM_METER_MODE;
	int err;

	mode |= unit == TRTCM_PACKET_UNIT ? TRTCM_PKT_MODE : 0;
	err = airoha_qdma_set_rl_config(qdma, queue_id, REG_INGRESS_TRTCM_CFG,
					enable, mode);
	if (err)
		return err;

	return airoha_qdma_set_rl_config(qdma, queue_id, REG_INGRESS_TRTCM_CFG,
					 tick_sel, TRTCM_TICK_SEL);
}

static int airoha_qdma_get_trtcm_param(struct airoha_qdma *qdma, int channel,
				       u32 addr, enum trtcm_param_type param,
				       enum trtcm_mode_type mode,
				       u32 *val_low, u32 *val_high)
{
	u32 idx = QDMA_METER_IDX(channel), group = QDMA_METER_GROUP(channel);
	u32 val, config = FIELD_PREP(TRTCM_PARAM_TYPE_MASK, param) |
			  FIELD_PREP(TRTCM_METER_GROUP_MASK, group) |
			  FIELD_PREP(TRTCM_PARAM_INDEX_MASK, idx) |
			  FIELD_PREP(TRTCM_PARAM_RATE_TYPE_MASK, mode);

	airoha_qdma_wr(qdma, REG_TRTCM_CFG_PARAM(addr), config);
	if (read_poll_timeout(airoha_qdma_rr, val,
			      val & TRTCM_PARAM_RW_DONE_MASK,
			      USEC_PER_MSEC, 10 * USEC_PER_MSEC, true,
			      qdma, REG_TRTCM_CFG_PARAM(addr)))
		return -ETIMEDOUT;

	*val_low = airoha_qdma_rr(qdma, REG_TRTCM_DATA_LOW(addr));
	if (val_high)
		*val_high = airoha_qdma_rr(qdma, REG_TRTCM_DATA_HIGH(addr));

	return 0;
}

static int airoha_qdma_set_trtcm_param(struct airoha_qdma *qdma, int channel,
				       u32 addr, enum trtcm_param_type param,
				       enum trtcm_mode_type mode, u32 val)
{
	u32 idx = QDMA_METER_IDX(channel), group = QDMA_METER_GROUP(channel);
	u32 config = TRTCM_PARAM_RW_MASK |
		     FIELD_PREP(TRTCM_PARAM_TYPE_MASK, param) |
		     FIELD_PREP(TRTCM_METER_GROUP_MASK, group) |
		     FIELD_PREP(TRTCM_PARAM_INDEX_MASK, idx) |
		     FIELD_PREP(TRTCM_PARAM_RATE_TYPE_MASK, mode);
	int i;

	/*
	 * HW might be in the middle of bucket handling and might
	 * require an additional try to actually apply the new TRTCM
	 * config.
	 */
	for (i = 0; i < TRTCM_CONFIG_RETRY_MAX; i++) {
		u32 data = 0;

		airoha_qdma_wr(qdma, REG_TRTCM_DATA_LOW(addr), val);
		airoha_qdma_wr(qdma, REG_TRTCM_CFG_PARAM(addr), config);

		if (read_poll_timeout(airoha_qdma_rr, data,
				      data & TRTCM_PARAM_RW_DONE_MASK,
				      USEC_PER_MSEC, 10 * USEC_PER_MSEC,
				      true, qdma, REG_TRTCM_CFG_PARAM(addr)))
			continue;

		if (airoha_qdma_get_trtcm_param(qdma, channel, addr, param,
						mode, &data, NULL))
			continue;

		if (data == val)
			return 0;
	}

	return -EBUSY;
}

static int airoha_qdma_set_trtcm_config(struct airoha_qdma *qdma, int channel,
					u32 addr, enum trtcm_mode_type mode,
					bool enable, u32 enable_mask)
{
	u32 val;

	if (airoha_qdma_get_trtcm_param(qdma, channel, addr, TRTCM_MISC_MODE,
					mode, &val, NULL))
		return -EINVAL;

	val = enable ? val | enable_mask : val & ~enable_mask;

	return airoha_qdma_set_trtcm_param(qdma, channel, addr, TRTCM_MISC_MODE,
					   mode, val);
}

static int airoha_qdma_set_trtcm_token_bucket(struct airoha_qdma *qdma,
					      int channel, u32 addr,
					      enum trtcm_mode_type mode,
					      u32 rate_val, u32 bucket_size)
{
	u32 val, config, tick, unit, rate, rate_frac;
	int err;

	if (airoha_qdma_get_trtcm_param(qdma, channel, addr, TRTCM_MISC_MODE,
					mode, &config, NULL))
		return -EINVAL;

	val = airoha_qdma_rr(qdma, addr);
	tick = FIELD_GET(INGRESS_FAST_TICK_MASK, val);
	if (config & TRTCM_TICK_SEL)
		tick *= FIELD_GET(INGRESS_SLOW_TICK_RATIO_MASK, val);
	if (!tick)
		return -EINVAL;

	unit = (config & TRTCM_PKT_MODE) ? 1000000 / tick : 8000 / tick;
	if (!unit)
		return -EINVAL;

	rate = rate_val / unit;
	rate_frac = rate_val % unit;
	rate_frac = FIELD_PREP(TRTCM_TOKEN_RATE_MASK, rate_frac) / unit;
	rate = FIELD_PREP(TRTCM_TOKEN_RATE_MASK, rate) |
	       FIELD_PREP(TRTCM_TOKEN_RATE_FRACTION_MASK, rate_frac);

	err = airoha_qdma_set_trtcm_param(qdma, channel, addr,
					  TRTCM_TOKEN_RATE_MODE, mode, rate);
	if (err)
		return err;

	val = max_t(u32, bucket_size, MIN_TOKEN_SIZE);
	val = min_t(u32, __fls(val), MAX_TOKEN_SIZE_OFFSET);

	return airoha_qdma_set_trtcm_param(qdma, channel, addr,
					   TRTCM_BUCKETSIZE_SHIFT_MODE,
					   mode, val);
}

static int airoha_qdma_set_gpon_dba_report(struct net_device *netdev,
					   int channel, bool enable)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_qdma *qdma = airoha_qdma_deref(dev);
	u32 rate = enable ? EN7523_GPON_DBA_RATE_KBPS : 0;
	int mode, err;

	for (mode = TRTCM_COMMIT_MODE; mode <= TRTCM_PEAK_MODE; mode++) {
		u32 bucket_size = mode == TRTCM_COMMIT_MODE ?
				  EN7523_GPON_DBA_CBS_BYTES :
				  EN7523_GPON_DBA_PBS_BYTES;

		/* Match QDMA_API_SET_TX_DBA_REPORT(): byte mode, fast tick. */
		err = airoha_qdma_set_trtcm_config(qdma, channel,
						   REG_EGRESS_TRTCM_CFG, mode,
						   false, TRTCM_PKT_MODE);
		if (err)
			return err;

		err = airoha_qdma_set_trtcm_config(qdma, channel,
						   REG_EGRESS_TRTCM_CFG, mode,
						   false, TRTCM_TICK_SEL);
		if (err)
			return err;

		err = airoha_qdma_set_trtcm_config(qdma, channel,
						   REG_EGRESS_TRTCM_CFG, mode,
						   enable, TRTCM_METER_MODE);
		if (err)
			return err;
		if (!enable)
			continue;

		err = airoha_qdma_set_trtcm_token_bucket(qdma, channel,
							 REG_EGRESS_TRTCM_CFG,
							 mode, rate, bucket_size);
		if (err)
			return err;
	}

	return 0;
}

static int airoha_qdma_set_tx_rate_limit(struct net_device *netdev,
					 int channel, u32 rate,
					 u32 bucket_size)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_qdma *qdma;
	int i, err;

	qdma = airoha_qdma_deref(dev);
	for (i = 0; i <= TRTCM_PEAK_MODE; i++) {
		err = airoha_qdma_set_trtcm_config(qdma, channel,
						   REG_EGRESS_TRTCM_CFG, i,
						   !!rate, TRTCM_METER_MODE);
		if (err)
			return err;

		err = airoha_qdma_set_trtcm_token_bucket(qdma, channel,
							 REG_EGRESS_TRTCM_CFG,
							 i, rate, bucket_size);
		if (err)
			return err;
	}

	return 0;
}

static int airoha_tc_htb_modify_queue(struct net_device *dev,
				      struct tc_htb_qopt_offload *opt)
{
	u32 channel = TC_H_MIN(opt->classid) % AIROHA_NUM_QOS_CHANNELS;
	u32 rate = div_u64(opt->rate, 1000) << 3; /* kbps */
	int err;

	if (opt->parent_classid != TC_HTB_CLASSID_ROOT) {
		NL_SET_ERR_MSG_MOD(opt->extack, "invalid parent classid");
		return -EINVAL;
	}

	err = airoha_qdma_set_tx_rate_limit(dev, channel, rate, opt->quantum);
	if (err)
		NL_SET_ERR_MSG_MOD(opt->extack,
				   "failed configuring htb offload");

	return err;
}

static int airoha_tc_htb_alloc_leaf_queue(struct net_device *netdev,
					  struct tc_htb_qopt_offload *opt)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_qdma *qdma;
	u32 channel = TC_H_MIN(opt->classid) % AIROHA_NUM_QOS_CHANNELS;
	int err, num_tx_queues = dev->eth->soc->tx_ring + channel + 1;

	/* Here we need to check the requested QDMA channel is not already
	 * in use by another net_device running on the same QDMA block.
	 */
	qdma = airoha_qdma_deref(dev);
	if (test_and_set_bit(channel, qdma->qos_channel_map)) {
		NL_SET_ERR_MSG_MOD(opt->extack,
				   "qdma qos channel already in use");
		return -EBUSY;
	}

	err = airoha_tc_htb_modify_queue(netdev, opt);
	if (err)
		goto error;

	if (num_tx_queues > netdev->real_num_tx_queues) {
		err = netif_set_real_num_tx_queues(netdev, num_tx_queues);
		if (err) {
			airoha_qdma_set_tx_rate_limit(netdev, channel, 0,
						      opt->quantum);
			NL_SET_ERR_MSG_MOD(opt->extack,
					   "failed setting real_num_tx_queues");
			goto error;
		}
	}

	set_bit(channel, dev->qos_sq_bmap);
	opt->qid = dev->eth->soc->tx_ring + channel;

	return 0;
error:
	clear_bit(channel, qdma->qos_channel_map);

	return err;
}

static int airoha_qdma_set_rx_meter(struct airoha_gdm_dev *dev,
				    u32 rate, u32 bucket_size,
				    enum trtcm_unit_type unit_type)
{
	struct airoha_qdma *qdma = airoha_qdma_deref(dev);
	int i;

	if (airoha_has_legacy_qdma(dev->eth))
		return -EOPNOTSUPP;

	for (i = 0; i < qdma->eth->soc->rx_ring; i++) {
		int err;

		if (!qdma->q_rx[i].ndesc)
			continue;

		err = airoha_qdma_init_rl_config(qdma, i, !!rate, unit_type);
		if (err)
			return err;

		err = airoha_qdma_set_rl_token_bucket(qdma, i, rate,
						      bucket_size);
		if (err)
			return err;
	}

	return 0;
}

static int airoha_tc_matchall_act_validate(struct tc_cls_matchall_offload *f)
{
	const struct flow_action *actions = &f->rule->action;
	const struct flow_action_entry *act;

	if (!flow_action_has_entries(actions)) {
		NL_SET_ERR_MSG_MOD(f->common.extack,
				   "filter run with no actions");
		return -EINVAL;
	}

	if (!flow_offload_has_one_action(actions)) {
		NL_SET_ERR_MSG_MOD(f->common.extack,
				   "only once action per filter is supported");
		return -EOPNOTSUPP;
	}

	act = &actions->entries[0];
	if (act->id != FLOW_ACTION_POLICE) {
		NL_SET_ERR_MSG_MOD(f->common.extack, "unsupported action");
		return -EOPNOTSUPP;
	}

	if (act->police.exceed.act_id != FLOW_ACTION_DROP) {
		NL_SET_ERR_MSG_MOD(f->common.extack,
				   "invalid exceed action id");
		return -EOPNOTSUPP;
	}

	if (act->police.notexceed.act_id != FLOW_ACTION_ACCEPT) {
		NL_SET_ERR_MSG_MOD(f->common.extack,
				   "invalid notexceed action id");
		return -EOPNOTSUPP;
	}

	if (act->police.notexceed.act_id == FLOW_ACTION_ACCEPT &&
	    !flow_action_is_last_entry(actions, act)) {
		NL_SET_ERR_MSG_MOD(f->common.extack,
				   "action accept must be last");
		return -EOPNOTSUPP;
	}

	if (act->police.peakrate_bytes_ps || act->police.avrate ||
	    act->police.overhead || act->police.mtu) {
		NL_SET_ERR_MSG_MOD(f->common.extack,
				   "peakrate/avrate/overhead/mtu unsupported");
		return -EOPNOTSUPP;
	}

	return 0;
}

static int airoha_dev_tc_matchall(struct net_device *netdev,
				  struct tc_cls_matchall_offload *f)
{
	enum trtcm_unit_type unit_type = TRTCM_BYTE_UNIT;
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	u32 rate = 0, bucket_size = 0;

	switch (f->command) {
	case TC_CLSMATCHALL_REPLACE: {
		const struct flow_action_entry *act;
		int err;

		err = airoha_tc_matchall_act_validate(f);
		if (err)
			return err;

		act = &f->rule->action.entries[0];
		if (act->police.rate_pkt_ps) {
			rate = act->police.rate_pkt_ps;
			bucket_size = act->police.burst_pkt;
			unit_type = TRTCM_PACKET_UNIT;
		} else {
			rate = div_u64(act->police.rate_bytes_ps, 1000);
			rate = rate << 3; /* Kbps */
			bucket_size = act->police.burst;
		}
		fallthrough;
	}
	case TC_CLSMATCHALL_DESTROY:
		return airoha_qdma_set_rx_meter(dev, rate, bucket_size,
						unit_type);
	default:
		return -EOPNOTSUPP;
	}
}

static int airoha_dev_setup_tc_block_cb(enum tc_setup_type type,
					void *type_data, void *cb_priv)
{
	struct net_device *netdev = cb_priv;
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_eth *eth = dev->eth;

	if (!tc_can_offload(netdev))
		return -EOPNOTSUPP;

	switch (type) {
	case TC_SETUP_CLSFLOWER:
		return airoha_ppe_setup_tc_block_cb(&eth->ppe->common.dev, type_data);
	case TC_SETUP_CLSMATCHALL:
		return airoha_dev_tc_matchall(netdev, type_data);
	default:
		return -EOPNOTSUPP;
	}
}

static int airoha_dev_setup_tc_block(struct net_device *dev,
				     struct flow_block_offload *f)
{
	flow_setup_cb_t *cb = airoha_dev_setup_tc_block_cb;
	static LIST_HEAD(block_cb_list);
	struct flow_block_cb *block_cb;

	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	f->driver_block_list = &block_cb_list;
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		block_cb = flow_block_cb_lookup(f->block, cb, dev);
		if (block_cb) {
			flow_block_cb_incref(block_cb);
			return 0;
		}
		block_cb = flow_block_cb_alloc(cb, dev, dev, NULL);
		if (IS_ERR(block_cb))
			return PTR_ERR(block_cb);

		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list, &block_cb_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(f->block, cb, dev);
		if (!block_cb)
			return -ENOENT;

		if (!flow_block_cb_decref(block_cb)) {
			flow_block_cb_remove(block_cb, f);
			list_del(&block_cb->driver_list);
		}
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static void airoha_tc_remove_htb_queue(struct net_device *netdev, int queue)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	int num_tx_queues = dev->eth->soc->tx_ring;
	struct airoha_qdma *qdma;

	airoha_qdma_set_tx_rate_limit(netdev, queue, 0, 0);

	qdma = airoha_qdma_deref(dev);
	clear_bit(queue, qdma->qos_channel_map);
	clear_bit(queue, dev->qos_sq_bmap);

	if (!bitmap_empty(dev->qos_sq_bmap, AIROHA_NUM_QOS_CHANNELS))
		num_tx_queues += find_last_bit(dev->qos_sq_bmap,
					       AIROHA_NUM_QOS_CHANNELS) + 1;
	netif_set_real_num_tx_queues(netdev, num_tx_queues);
}

static int airoha_tc_htb_delete_leaf_queue(struct net_device *netdev,
					   struct tc_htb_qopt_offload *opt)
{
	u32 channel = TC_H_MIN(opt->classid) % AIROHA_NUM_QOS_CHANNELS;
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	if (!test_bit(channel, dev->qos_sq_bmap)) {
		NL_SET_ERR_MSG_MOD(opt->extack, "invalid queue id");
		return -EINVAL;
	}

	airoha_tc_remove_htb_queue(netdev, channel);

	return 0;
}

static void airoha_disable_qos_for_gdm34(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;
	int err;

	if (port->id != AIROHA_GDM3_IDX &&
	    port->id != AIROHA_GDM4_IDX)
		return;

	err = airoha_disable_gdm2_loopback(dev);
	if (err)
		netdev_warn(netdev,
			    "failed disabling GDM2 loopback: %d\n", err);

	clear_bit(AIROHA_DEV_F_WAN, &dev->flags);
	airoha_dev_set_qdma(dev);
	airoha_dev_set_xmit_frame_size(netdev);

	airoha_set_macaddr(dev, netdev->dev_addr);

	if (netif_running(netdev))
		airoha_set_gdm_port_fwd_cfg(dev->eth,
					    REG_GDM_FWD_CFG(port->id),
					    FE_PSE_PORT_PPE1);
}

static int airoha_enable_qos_for_gdm34(struct net_device *netdev,
				       struct netlink_ext_ack *extack)
{
	struct airoha_gdm_dev *wan_dev, *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	int err;

	if (port->id != AIROHA_GDM3_IDX &&
	    port->id != AIROHA_GDM4_IDX) {
		/* HW QoS is always supported by GDM1 and GDM2 */
		return 0;
	}

	if (!airoha_is_lan_gdm_dev(dev)) /* Already enabled */
		return 0;

	mutex_lock(&flow_offload_mutex);

	wan_dev = airoha_get_wan_gdm_dev(eth);
	if (wan_dev) {
		if (test_bit(AIROHA_DEV_F_TX_QOS, &wan_dev->flags) ||
		    wan_dev->port->id == AIROHA_GDM2_IDX) {
			NL_SET_ERR_MSG_MOD(extack,
					   "QoS configured for WAN device");
			err = -EBUSY;
			goto error_unlock;
		}
		airoha_disable_qos_for_gdm34(netdev_from_priv(wan_dev));
	}

	set_bit(AIROHA_DEV_F_WAN, &dev->flags);
	airoha_dev_set_qdma(dev);
	err = airoha_enable_gdm2_loopback(dev);
	if (err)
		goto error_disable_wan;

	err = airoha_set_macaddr(dev, netdev->dev_addr);
	if (err)
		goto error_disable_loopback;

	airoha_dev_set_xmit_frame_size(netdev);
	if (netif_running(netdev)) {
		u32 pse_port;

		pse_port = airoha_ppe_is_enabled(eth, 1) ? FE_PSE_PORT_PPE2
							 : FE_PSE_PORT_PPE1;
		airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(port->id),
					    pse_port);
	}

	mutex_unlock(&flow_offload_mutex);

	return 0;

error_disable_loopback:
	airoha_disable_gdm2_loopback(dev);
error_disable_wan:
	clear_bit(AIROHA_DEV_F_WAN, &dev->flags);
	airoha_dev_set_qdma(dev);
error_unlock:
	mutex_unlock(&flow_offload_mutex);

	return err;
}

static int airoha_tc_htb_destroy(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	int q;

	for_each_set_bit(q, dev->qos_sq_bmap, AIROHA_NUM_QOS_CHANNELS)
		airoha_tc_remove_htb_queue(netdev, q);

	clear_bit(AIROHA_DEV_F_TX_QOS, &dev->flags);

	return 0;
}

static int airoha_tc_get_htb_get_leaf_queue(struct net_device *netdev,
					    struct tc_htb_qopt_offload *opt)
{
	u32 channel = TC_H_MIN(opt->classid) % AIROHA_NUM_QOS_CHANNELS;
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	if (!test_bit(channel, dev->qos_sq_bmap)) {
		NL_SET_ERR_MSG_MOD(opt->extack, "invalid queue id");
		return -EINVAL;
	}

	opt->qid = dev->eth->soc->tx_ring + channel;
	return 0;
}

static int airoha_tc_setup_qdisc_htb(struct net_device *netdev,
				     struct tc_htb_qopt_offload *opt)
{
	switch (opt->command) {
	case TC_HTB_CREATE: {
		struct airoha_gdm_dev *dev = netdev_priv(netdev);
		int err;

		err = airoha_enable_qos_for_gdm34(netdev, opt->extack);
		if (err)
			return err;

		set_bit(AIROHA_DEV_F_TX_QOS, &dev->flags);
		break;
	}
	case TC_HTB_DESTROY:
		return airoha_tc_htb_destroy(netdev);
	case TC_HTB_NODE_MODIFY:
		return airoha_tc_htb_modify_queue(netdev, opt);
	case TC_HTB_LEAF_ALLOC_QUEUE:
		return airoha_tc_htb_alloc_leaf_queue(netdev, opt);
	case TC_HTB_LEAF_DEL:
	case TC_HTB_LEAF_DEL_LAST:
	case TC_HTB_LEAF_DEL_LAST_FORCE:
		return airoha_tc_htb_delete_leaf_queue(netdev, opt);
	case TC_HTB_LEAF_QUERY_QUEUE:
		return airoha_tc_get_htb_get_leaf_queue(netdev, opt);
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

static int airoha_gdm_dev_tc_setup(struct net_device *netdev,
				   enum tc_setup_type type, void *type_data)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	if (airoha_is_econet(dev->eth))
		return airoha_ppe_dev_setup_tc(dev->eth->ppe_dev, netdev, type,
					       type_data);

	if (!dev->eth->soc->num_ppe)
		return -EOPNOTSUPP;

	switch (type) {
	case TC_SETUP_QDISC_ETS:
		return airoha_tc_setup_qdisc_ets(netdev, type_data);
	case TC_SETUP_QDISC_HTB:
		return airoha_tc_setup_qdisc_htb(netdev, type_data);
	case TC_SETUP_BLOCK:
	case TC_SETUP_FT:
		return airoha_dev_setup_tc_block(netdev, type_data);
	default:
		return -EOPNOTSUPP;
	}
}

static const struct net_device_ops airoha_netdev_ops = {
	.ndo_init		= airoha_dev_init,
	.ndo_open		= airoha_dev_open,
	.ndo_stop		= airoha_dev_stop,
	.ndo_change_mtu		= airoha_gdm_dev_change_mtu,
	.ndo_select_queue	= airoha_dev_select_queue,
	.ndo_fix_features	= airoha_dev_fix_features,
	.ndo_features_check	= airoha_tso_features_check,
	.ndo_set_features	= airoha_dev_set_features,
	.ndo_start_xmit		= airoha_dev_xmit,
	.ndo_get_stats64	= airoha_gdm_dev_get_stats64,
	.ndo_set_mac_address	= airoha_gdm_dev_set_macaddr,
	.ndo_setup_tc		= airoha_gdm_dev_tc_setup,
};

struct airoha_gdm_dev *airoha_gdm_from_netdev(struct net_device *netdev)
{
	if (!netdev || netdev->netdev_ops != &airoha_netdev_ops)
		return NULL;

	return netdev_priv(netdev);
}

static int
airoha_ethtool_get_link_ext_state(struct net_device *netdev,
				  struct ethtool_link_ext_state_info *info)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	if (test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags) &&
	    dev->xpon_netlink)
		return xpon_ethtool_get_link_ext_state(dev->xpon_netlink, info);
	return -ENODATA;
}

static int airoha_ethtool_get_module_info(struct net_device *netdev,
					  struct ethtool_modinfo *modinfo)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	if (test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags) &&
	    dev->xpon_netlink)
		return xpon_ethtool_get_module_info(dev->xpon_netlink, modinfo);
	return -EOPNOTSUPP;
}

static int
airoha_ethtool_get_module_eeprom_by_page(struct net_device *netdev,
					 const struct ethtool_module_eeprom *page,
					 struct netlink_ext_ack *extack)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	if (test_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags) &&
	    dev->xpon_netlink)
		return xpon_ethtool_get_module_eeprom_by_page(dev->xpon_netlink,
							      page, extack);
	return -EOPNOTSUPP;
}

static const struct ethtool_ops airoha_ethtool_ops = {
	.get_drvinfo		= airoha_eth_get_drvinfo,
	.get_sset_count		= airoha_get_sset_count,
	.get_strings		= airoha_get_strings,
	.get_ethtool_stats	= airoha_get_ethtool_stats,
	.get_eth_mac_stats	= airoha_ethtool_get_mac_stats,
	.get_rmon_stats		= airoha_ethtool_get_rmon_stats,
	.get_link_ksettings	= airoha_ethtool_get_link_ksettings,
	.set_link_ksettings	= airoha_ethtool_set_link_ksettings,
	.nway_reset		= airoha_ethtool_nway_reset,
	.get_link		= ethtool_op_get_link,
	.get_link_ext_state	= airoha_ethtool_get_link_ext_state,
	.get_module_info	= airoha_ethtool_get_module_info,
	.get_module_eeprom_by_page = airoha_ethtool_get_module_eeprom_by_page,
};

static int airoha_metadata_dst_alloc(struct airoha_gdm_port *port)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(port->dsa_meta); i++) {
		struct metadata_dst *md_dst;

		md_dst = metadata_dst_alloc(0, METADATA_HW_PORT_MUX,
					    GFP_KERNEL);
		if (!md_dst)
			return -ENOMEM;

		md_dst->u.port_info.port_id = i;
		port->dsa_meta[i] = md_dst;
	}

	return 0;
}

static void airoha_metadata_dst_free(struct airoha_gdm_port *port)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(port->dsa_meta); i++) {
		if (!port->dsa_meta[i])
			continue;

		dst_release(&port->dsa_meta[i]->dst);
	}
}

bool airoha_is_valid_gdm_dev(struct airoha_eth *eth,
			     struct airoha_gdm_dev *dev)
{
	int i;

	for (i = 0; i < eth->soc->max_gdm_ports; i++) {
		struct airoha_gdm_port *port = eth->ports[i];
		int j;

		if (!port)
			continue;

		for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
			if (port->devs[j] == dev)
				return true;
		}
	}

	return false;
}

static int airoha_fill_available_pcs(struct phylink_config *config,
				     struct phylink_pcs **available_pcs,
				     unsigned int num_possible_pcs)
{
	struct device *dev = config->dev;

	return fwnode_phylink_pcs_parse(dev_fwnode(dev), available_pcs,
					num_possible_pcs);
}

static int airoha_setup_phylink(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct device_node *np = netdev->dev.of_node;
	struct airoha_gdm_port *port = dev->port;
	struct phylink_config *config;
	bool econet = airoha_is_econet(dev->eth);
	phy_interface_t phy_mode;
	int err;

	err = of_get_phy_mode(np, &phy_mode);
	if (err) {
		dev_err(&netdev->dev, "incorrect phy-mode\n");
		return err;
	}

	config = &dev->phylink_config;
	config->dev = &netdev->dev;
	config->type = PHYLINK_NETDEV;

	/*
	 * An internal GDM link does not have a PHY or PCS to attach.  This is
	 * also how the xPON MAC is represented: the provider owns carrier and
	 * link state while phylink only describes the MAC-facing interface.
	 * EN7523-class GDM1 is internal-only, while EcoNet GDM1/GDM2 may also
	 * be wired to MII/GMII/RGMII interfaces.
	 */
	if (phy_mode == PHY_INTERFACE_MODE_INTERNAL ||
	    (!econet && port->id == AIROHA_GDM1_IDX)) {
		config->mac_capabilities = MAC_ASYM_PAUSE | MAC_SYM_PAUSE |
					   MAC_10000FD;
		if (port->id == AIROHA_GDM2_IDX || econet)
			config->mac_capabilities = MAC_ASYM_PAUSE | MAC_SYM_PAUSE |
						   MAC_10 | MAC_100 | MAC_1000 |
						   MAC_2500FD | MAC_5000FD |
						   MAC_10000FD;

		__set_bit(PHY_INTERFACE_MODE_INTERNAL,
			  config->supported_interfaces);
	} else if (econet &&
		   !(airoha_is(dev->eth, econet_en7580) &&
		     of_property_present(np, "pcs-handle"))) {
		config->mac_capabilities = MAC_ASYM_PAUSE | MAC_SYM_PAUSE |
					   MAC_10 | MAC_100 | MAC_1000 |
					   MAC_2500FD | MAC_5000FD | MAC_10000FD;
		__set_bit(PHY_INTERFACE_MODE_MII, config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_GMII, config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_RGMII, config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_RGMII_ID, config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_RGMII_RXID, config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_RGMII_TXID, config->supported_interfaces);
	} else {
		config->mac_capabilities = MAC_ASYM_PAUSE | MAC_SYM_PAUSE |
					   MAC_10 | MAC_100 | MAC_1000 |
					   MAC_2500FD | MAC_5000FD | MAC_10000FD;

		config->num_possible_pcs = fwnode_phylink_pcs_count(dev_fwnode(config->dev));
		config->fill_available_pcs = airoha_fill_available_pcs;

		if (airoha_is(dev->eth, econet_en7580)) {
			/* XSI uses XFI/HSGMII with negotiation in the external PHY. */
			config->mac_capabilities = MAC_ASYM_PAUSE | MAC_SYM_PAUSE |
						   MAC_1000FD | MAC_2500FD |
						   MAC_5000FD | MAC_10000FD;
			__set_bit(PHY_INTERFACE_MODE_SGMII,
				  config->supported_interfaces);
			__set_bit(PHY_INTERFACE_MODE_1000BASEX,
				  config->supported_interfaces);
			__set_bit(PHY_INTERFACE_MODE_2500BASEX,
				  config->supported_interfaces);
			__set_bit(PHY_INTERFACE_MODE_5GBASER,
				  config->supported_interfaces);
			__set_bit(PHY_INTERFACE_MODE_10GBASER,
				  config->supported_interfaces);
			phy_interface_copy(config->pcs_interfaces,
					   config->supported_interfaces);
			return airoha_gdm_phylink_create(dev, np, phy_mode);
		}

		__set_bit(PHY_INTERFACE_MODE_SGMII,
			  config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_1000BASEX,
			  config->supported_interfaces);
		/*
		 * Only advertise the higher-rate interfaces when the port is actually
		 * configured for them. An RTL8221B attached in SGMII mode (1G copper)
		 * otherwise sees 2500BASEX in host_interfaces and forces its serdes to
		 * 2500Base-X rate-match, which never links against an SGMII PCS.
		 */
		if (phy_mode != PHY_INTERFACE_MODE_SGMII &&
		    phy_mode != PHY_INTERFACE_MODE_1000BASEX) {
			__set_bit(PHY_INTERFACE_MODE_2500BASEX,
				  config->supported_interfaces);
			__set_bit(PHY_INTERFACE_MODE_10GBASER,
				  config->supported_interfaces);
			__set_bit(PHY_INTERFACE_MODE_USXGMII,
				  config->supported_interfaces);
		}

		phy_interface_copy(config->pcs_interfaces,
				   config->supported_interfaces);
	}

	return airoha_gdm_phylink_create(dev, np, phy_mode);
}

static int airoha_alloc_gdm_device(struct airoha_eth *eth,
				   struct airoha_gdm_port *port,
				   int nbq, struct device_node *np,
				   enum airoha_gdm_frontend frontend)
{
	struct net_device *netdev;
	struct airoha_gdm_dev *dev;
	bool econet = airoha_is_econet(eth);
	bool legacy_qdma = airoha_has_legacy_qdma(eth);
	unsigned int txqs, rxqs;
	int err;
	u8 index;

	if (legacy_qdma) {
		int id = port->id == AIROHA_GDM2_IDX;

		if (port->id > AIROHA_MAX_NUM_QDMA)
			return -EINVAL;

		txqs = airoha_qdma_num_channels(eth, id) * ECONET_NUM_QUEUES;
		rxqs = txqs;
	} else {
		txqs = AIROHA_NUM_NETDEV_TX_RINGS(eth->soc);
		rxqs = eth->soc->rx_ring;
	}

	netdev = devm_alloc_etherdev_mqs(eth->dev, sizeof(*dev), txqs, rxqs);
	if (!netdev) {
		dev_err(eth->dev, "alloc_etherdev failed\n");
		return -ENOMEM;
	}

	netdev->netdev_ops = &airoha_netdev_ops;
	netdev->ethtool_ops = &airoha_ethtool_ops;
	if (econet) {
		netdev->max_mtu = SKB_WITH_OVERHEAD(AIROHA_MAX_PACKET_SIZE) -
				  ETH_HLEN - ETH_FCS_LEN;
		netdev->hw_features = AIROHA_ETH_HW_FEATURES;
		netdev->features |= netdev->hw_features;
		netdev->vlan_features = netdev->hw_features;
	} else {
		netdev->max_mtu = AIROHA_MAX_MTU;
		netdev->hw_features = AIROHA_HW_FEATURES | NETIF_F_LRO;
		netdev->features |= AIROHA_HW_FEATURES;
		netdev->vlan_features = AIROHA_HW_FEATURES;
	}
	if (airoha_tso_version(eth) != AIROHA_TSO_NONE) {
		netdev->hw_features |= AIROHA_QDMA_TSO_HW_FEATURES;
		netdev->features |= AIROHA_QDMA_TSO_HW_FEATURES;
		netdev->vlan_features |= AIROHA_QDMA_TSO_HW_FEATURES;
		netif_set_tso_max_size(netdev, U16_MAX);
	}

	netdev->watchdog_timeo = 5 * HZ;
	SET_NETDEV_DEV(netdev, eth->dev);

	if (!legacy_qdma) {
		/* reserve hw queues for HTB offloading */
		err = netif_set_real_num_tx_queues(netdev, eth->soc->tx_ring);
		if (err)
			return err;
	}

	if (port->id == AIROHA_GDM2_IDX &&
	    of_node_name_eq(np, "ethernet-port") &&
	    !of_property_present(np, "mac-address") &&
	    !of_property_present(np, "local-mac-address") &&
	    !of_property_present(np, "nvmem-cells")) {
		struct device_node *parent = of_get_parent(np);

		err = airoha_eth_init_mac_address(eth->dev, parent, netdev);
		of_node_put(parent);
	} else {
		err = airoha_eth_init_mac_address(eth->dev, np, netdev);
	}
	if (err)
		return err;

	/* Allowed nbq for EN7581/EN7523 on GDM3 are 4 and 5. */
	index = nbq;
	if (index && airoha_is(eth, airoha_en7581, airoha_en7523) &&
	    port->id == AIROHA_GDM3_IDX)
		index -= 4;

	if (index >= ARRAY_SIZE(port->devs) || port->devs[index]) {
		dev_err(eth->dev, "invalid nbq id: %d\n", nbq);
		return -EINVAL;
	}

	netdev->dev.of_node = of_node_get(np);
	dev = netdev_priv(netdev);
	u64_stats_init(&dev->stats.syncp);
	dev->port = port;
	dev->eth = eth;
	dev->frontend = frontend;
	spin_lock_init(&dev->tx_complete_lock);
	dev->nbq = nbq;
	/* EN7523 GDM2 stalls with SG chains submitted to the WAN QDMA.
	 * The vendor TSO v2 path handles nonlinear packets through a separate
	 * PDMA engine. Keep software segmentation and linearization when the
	 * TSO v2 option is disabled, including for VLAN upper devices.
	 */
	if (airoha_gdm2_needs_linear_tx(dev)) {
		netdev->hw_features &= ~AIROHA_QDMA_TSO_HW_FEATURES;
		netdev->features &= ~AIROHA_QDMA_TSO_HW_FEATURES;
		netdev->vlan_features &= ~AIROHA_QDMA_TSO_HW_FEATURES;
	}

	mutex_init(&dev->xpon_lock);
	spin_lock_init(&dev->xpon_txq_lock);
	spin_lock_init(&dev->xpon_state_lock);
	spin_lock_init(&dev->xpon_service_lock);
	mutex_init(&dev->xdsl_lock);
	spin_lock_init(&dev->xdsl_state_lock);

	if (econet) {
		spin_lock_init(&dev->reg_lock);
		dev->g2_stats = port->id == AIROHA_GDM2_IDX;
		dev->fport = port->id;
		/* GDM1 and GDM3/XSI share LAN QDMA0; GDM2 uses WAN QDMA1. */
		rcu_assign_pointer(dev->qdma,
				   &eth->qdma[port->id == AIROHA_GDM2_IDX]);
		if (port->id == AIROHA_GDM2_IDX)
			set_bit(AIROHA_DEV_F_WAN, &dev->flags);
	}

	/* PON and xDSL GDM2 frontends must use software TX segmentation. */
	if (frontend == AIROHA_GDM_FRONTEND_PON ||
	    frontend == AIROHA_GDM_FRONTEND_XDSL) {
		netdev->hw_features &= ~AIROHA_XPON_TX_OFFLOAD_FEATURES;
		netdev->features &= ~AIROHA_XPON_TX_OFFLOAD_FEATURES;
		netdev->vlan_features &= ~AIROHA_XPON_TX_OFFLOAD_FEATURES;
	}
	port->devs[index] = dev;

	return airoha_setup_phylink(netdev);
}

static int airoha_alloc_gdm_port(struct airoha_eth *eth,
				 struct device_node *np)
{
	struct airoha_gdm_port *port;
	struct device_node *node;
	enum airoha_gdm_frontend kind = AIROHA_GDM_FRONTEND_ETHERNET;
	bool econet = airoha_is_econet(eth);
	int err, nbq, p, d = 0;
	u32 id, max_ports = eth->soc->max_gdm_ports;

	err = airoha_eth_get_port_id(eth->dev, np, 1, max_ports, &id);
	if (err)
		return err;

	p = id - 1;
	if (eth->ports[p]) {
		dev_err(eth->dev, "duplicate gdm port id: %d\n", id);
		return -EINVAL;
	}

	port = devm_kzalloc(eth->dev, sizeof(*port), GFP_KERNEL);
	if (!port)
		return -ENOMEM;

	port->id = id;
	INIT_DELAYED_WORK(&port->stats_work, airoha_gdm_stats_work);
	spin_lock_init(&port->lock);
	eth->ports[p] = port;

	/* Metadata mux destinations belong to the modern descriptor path.
	 * EN751221/EN7528 keep the MT7530 special tag in-band, while EN7580
	 * uses the EcoNet GDM with descriptor-carried switch metadata.
	 */
	if (!airoha_has_legacy_qdma(eth)) {
		err = airoha_metadata_dst_alloc(port);
		if (err)
			return err;
	}

	/* Default nbq value to ensure backward compatibility. EcoNet has one
	 * logical device per GDM and therefore always uses nbq 0.
	 */
	nbq = !econet && id == AIROHA_GDM3_IDX &&
	      airoha_is(eth, airoha_en7581, airoha_en7523) ? 4 : 0;

	if (id == AIROHA_GDM2_IDX) {
		int enableds = 0;

		for_each_child_of_node(np, node) {
			if (!of_device_is_available(node))
				continue;
			if (of_device_is_compatible(node, "airoha,eth-port") ||
			    of_device_is_compatible(node, "airoha,eth-pon") ||
			    airoha_xpon_node_match(node) ||
			    of_device_is_compatible(node, "airoha,eth-xdsl") ||
			    airoha_xdsl_node_match(node))
				enableds++;
		}

		if (enableds >= 2) {
			dev_err(eth->dev, "more than one node enabled in gdm2 (enableds %d)\n",
				enableds);
			return -EINVAL;
		} else if (enableds == 0 && of_device_is_available(np) &&
			   (of_device_is_compatible(np, "airoha,eth-pon") ||
			    airoha_xpon_node_match(np))) {
			return airoha_alloc_gdm_device(eth, port, nbq, np,
						       AIROHA_GDM_FRONTEND_PON);
		} else if (enableds == 0 && of_device_is_available(np) &&
			   (of_device_is_compatible(np, "airoha,eth-xdsl") ||
			    airoha_xdsl_node_match(np))) {
			return airoha_alloc_gdm_device(eth, port, nbq, np,
						       AIROHA_GDM_FRONTEND_XDSL);
		} else if (enableds == 0 && of_device_is_available(np) &&
			   of_device_is_compatible(np, "airoha,eth-port")) {
			return airoha_alloc_gdm_device(eth, port, nbq, np,
						       AIROHA_GDM_FRONTEND_ETHERNET);
		} else if (enableds == 0) {
			return 0; /* return okay, because not connected in gdm2 */
		}

		for_each_child_of_node(np, node) {
			if (!of_device_is_available(node))
				continue;

			if (of_device_is_compatible(node, "airoha,eth-pon") ||
			    airoha_xpon_node_match(node))
				return airoha_alloc_gdm_device(eth, port, nbq,
							       node, AIROHA_GDM_FRONTEND_PON);
			else if (of_device_is_compatible(node, "airoha,eth-xdsl") ||
				 airoha_xdsl_node_match(node))
				return airoha_alloc_gdm_device(eth, port, nbq,
							       node, AIROHA_GDM_FRONTEND_XDSL);
			else if (of_device_is_compatible(node, "airoha,eth-port"))
				return airoha_alloc_gdm_device(eth, port, nbq,
							       node, AIROHA_GDM_FRONTEND_ETHERNET);
		}

		return 0;
	}

	for_each_child_of_node(np, node) {
		const __be32 *nbq_ptr;

		if (!of_device_is_compatible(node, "airoha,eth-port"))
			continue;

		d++;
		if (!of_device_is_available(node))
			continue;

		nbq_ptr = of_get_property(node, "reg", NULL);
		if (!nbq_ptr) {
			dev_err(eth->dev, "missing nbq id\n");
			of_node_put(node);
			return -EINVAL;
		}

		nbq = be32_to_cpup(nbq_ptr);
		err = eth->soc->ops.get_sport(port, nbq);
		if (err < 0) {
			of_node_put(node);
			return err;
		}

		err = airoha_alloc_gdm_device(eth, port, nbq, node, kind);
		if (err) {
			of_node_put(node);
			return err;
		}
	}

	return !d ? airoha_alloc_gdm_device(eth, port, nbq, np, kind) : 0;
}

static int airoha_xpon_ndev_ctrl_xmit(struct net_device *netdev,
				      struct sk_buff *skb, u16 port_id,
				      u8 channel, u32 flags)
{
	return airoha_eth_xmit_xpon_oam(netdev, skb, channel, port_id);
}

static netdev_tx_t
airoha_xpon_ndev_data_xmit(struct net_device *netdev, struct sk_buff *skb,
			   const struct xpon_endpoint_config *ep)
{
	return airoha_eth_xmit_xpon_data(netdev, skb, ep->channel, ep->wire_id,
					 ep->queue);
}

static int airoha_xpon_ndev_set_mode(struct net_device *netdev,
				     const struct xpon_link_mode *mode)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	enum xpon_mode m = (enum xpon_mode)mode->tech;
	int err;

	WRITE_ONCE(dev->xpon_mode, m);
	err = airoha_eth_set_xpon_mode(netdev, m);
	if (err)
		return err;

	err = airoha_eth_xpon_control_start(netdev);
	if (err && err != -EOPNOTSUPP)
		return err;

	/*
	 * 1G GPON enables the GDM2 RX datapath immediately after releasing
	 * GPON MBI/MPI in gpon_hw_prepare(); other modes enable it here.
	 */
	if (m == XPON_MODE_GPON)
		return 0;

	return airoha_eth_set_xpon_datapath(netdev, m, true);
}

static int airoha_xpon_ndev_offload_rule(struct net_device *netdev,
					 const struct xpon_rule *rule,
					 bool add)
{
	struct xpon_vlan_config vcfg = {};
	struct airoha_xpon_service_cfg scfg = {};
	int ret;

	if (!add) {
		airoha_eth_xpon_delete_vlan(netdev, rule->id);
		airoha_eth_xpon_del_service(netdev, rule->id, NULL);
		return 0;
	}

	scfg.cookie = rule->id;
	scfg.gem_port_id = rule->wire_id;
	scfg.tcont = rule->tcont_hw_slot & 0x1f;
	scfg.queue = rule->queue;
	scfg.vlan_valid = (rule->match.outer_vid < 4096);
	scfg.vlan_id = scfg.vlan_valid ? rule->match.outer_vid : 0;
	scfg.pcp_valid = (rule->match.outer_pcp < 8);
	scfg.pcp = scfg.pcp_valid ? rule->match.outer_pcp : 0;
	scfg.default_service = !scfg.vlan_valid && !scfg.pcp_valid;
	scfg.valid = true;

	ret = airoha_eth_xpon_add_service(netdev, &scfg);
	if (ret)
		return ret;

	if (rule->action.drop ||
	    (rule->action.push_outer && rule->action.new_outer_vid < 4096)) {
		vcfg.cookie = rule->id;
		vcfg.port_id = rule->uni_id;
		vcfg.wire_id = rule->wire_id;
		vcfg.priority = rule->priority;
		vcfg.upstream.tag_mode = (rule->match.tag_count == 0) ?
					 XPON_VLAN_UNTAGGED :
					 ((rule->match.tag_count == 2) ?
					  XPON_VLAN_DOUBLE_TAG :
					  XPON_VLAN_SINGLE_TAG);
		vcfg.upstream.drop = rule->action.drop;
		if (scfg.vlan_valid) {
			vcfg.upstream.tci = scfg.vlan_id;
			vcfg.upstream.tci_mask = VLAN_VID_MASK;
		}
		if (rule->action.push_outer && rule->action.new_outer_vid < 4096) {
			vcfg.upstream.new_tpid = rule->action.new_outer_tpid;
			vcfg.upstream.new_tci = rule->action.new_outer_vid;
			vcfg.upstream.new_tci_mask = VLAN_VID_MASK;
			vcfg.downstream_valid = true;
			vcfg.downstream.tag_mode = vcfg.upstream.tag_mode;
			vcfg.downstream.tpid = vcfg.upstream.new_tpid;
			vcfg.downstream.tci = vcfg.upstream.new_tci;
			vcfg.downstream.tci_mask = vcfg.upstream.new_tci_mask;
			vcfg.downstream.new_tci = vcfg.upstream.tci;
			vcfg.downstream.new_tci_mask = vcfg.upstream.tci_mask;
		}
		airoha_eth_xpon_replace_vlan(netdev, &vcfg);
	}
	return 0;
}

static const struct xpon_netdev_ops airoha_xpon_netdev_ops = {
	.ctrl_xmit	= airoha_xpon_ndev_ctrl_xmit,
	.data_xmit	= airoha_xpon_ndev_data_xmit,
	.set_mode	= airoha_xpon_ndev_set_mode,
	.offload_rule	= airoha_xpon_ndev_offload_rule,
};

static int airoha_eth_attach_xpon(struct airoha_eth *eth,
				  struct airoha_gdm_dev *dev,
				  struct net_device *netdev)
{
	struct device_node *np = netdev->dev.of_node;
	int err;

	if (!np)
		return 0;

	set_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags);
	dev->xpon_netlink = xpon_netdev_attach_fwnode(of_fwnode_handle(np),
						      netdev,
						      &airoha_xpon_netdev_ops,
						      dev);
	if (IS_ERR(dev->xpon_netlink)) {
		dev_warn(eth->dev, "GDM2: xPON netdev attach failed: %ld\n",
			 PTR_ERR(dev->xpon_netlink));
		dev->xpon_netlink = NULL;
	}

	err = airoha_xpon_add_hw(eth, np, netdev);
	if (err) {
		dev_warn(eth->dev, "GDM2: xPON MAC init failed (%d); Ethernet stays up\n",
			 err);
		if (dev->xpon_netlink) {
			xpon_netdev_detach(dev->xpon_netlink);
			dev->xpon_netlink = NULL;
		}
		clear_bit(AIROHA_DEV_F_XPON_MANAGED, &dev->flags);
	}
	return 0;
}

static int airoha_register_gdm_devices(struct airoha_eth *eth)
{
	struct airoha_gdm_port *port;
	struct airoha_gdm_dev *dev;
	struct net_device *netdev;
	int i, j, err;

	for (i = 0; i < eth->soc->max_gdm_ports; i++) {
		port = eth->ports[i];
		if (!port)
			continue;

		for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
			dev = port->devs[j];
			if (!dev)
				continue;

			netdev = netdev_from_priv(dev);
			err = register_netdev(netdev);
			if (err)
				return err;

#ifdef CONFIG_BQL
			/*
			 * EN751221 QDMA completion timing makes DQL learn a
			 * byte limit below two Ethernet frames, and locally
			 * terminated LAN TX collapses to ~35 Mbit/s.  256 KiB
			 * is the tested knee; DQL still adapts above it.
			 */
			if (airoha_is(eth, econet_en751221, econet_en751627, econet_en7528) &&
			    airoha_is_lan_gdm_dev(dev)) {
				struct net_device *ndev = netdev_from_priv(dev);
				unsigned int q;

				for (q = 0; q < ndev->real_num_tx_queues; q++)
					netdev_get_tx_queue(ndev, q)->dql.min_limit =
						SZ_256K;
			}
#endif
		}
	}

	set_bit(DEV_STATE_REGISTERED, &eth->state);

	port = eth->ports[AIROHA_GDM2_IDX - 1];
	if (!port || !port->devs[0])
		return 0;

	dev = port->devs[0];
	netdev = netdev_from_priv(dev);

	switch (dev->frontend) {
	case AIROHA_GDM_FRONTEND_PON:
		return airoha_eth_attach_xpon(eth, dev, netdev);

	case AIROHA_GDM_FRONTEND_XDSL:
		err = airoha_xdsl_add_hw(eth, netdev->dev.of_node, netdev);
		if (err)
			dev_warn(eth->dev, "GDM2: xDSL init failed (%d); Ethernet stays up\n",
				 err);
		return 0;

	case AIROHA_GDM_FRONTEND_ETHERNET:
		return 0;

	default:
		return -EINVAL;
	}
}

static struct airoha_npu *airoha_eth_ppe_npu_get(struct airoha_eth *eth)
{
	struct airoha_npu *npu = airoha_npu_get(eth->dev);

	return npu ? npu : ERR_PTR(-EOPNOTSUPP);
}

static void airoha_eth_ppe_npu_put(struct airoha_npu *npu)
{
	airoha_npu_put(npu);
}

static int airoha_eth_ppe_npu_init(struct airoha_npu *npu)
{
#if IS_ENABLED(CONFIG_NET_AIROHA_NPU)
	return npu->ops.ppe_init(npu);
#else
	return -EOPNOTSUPP;
#endif
}

static int airoha_eth_ppe_npu_deinit(struct airoha_npu *npu)
{
#if IS_ENABLED(CONFIG_NET_AIROHA_NPU)
	return npu->ops.ppe_deinit(npu);
#else
	return -EOPNOTSUPP;
#endif
}

static int airoha_eth_ppe_npu_foe_commit(struct airoha_npu *npu,
					 dma_addr_t addr, u32 size, u32 hash,
					 bool ppe2)
{
#if IS_ENABLED(CONFIG_NET_AIROHA_NPU)
	return npu->ops.ppe_foe_commit_entry(npu, addr, size, hash, ppe2);
#else
	return -EOPNOTSUPP;
#endif
}

static int airoha_eth_ppe_npu_init_stats(struct airoha_npu *npu,
					 dma_addr_t addr, u32 entries)
{
#if IS_ENABLED(CONFIG_NET_AIROHA_NPU)
	return npu->ops.ppe_init_stats(npu, addr, entries);
#else
	return -EOPNOTSUPP;
#endif
}

static void airoha_eth_ppe_npu_stats_read(struct airoha_npu *npu,
					  u32 index,
					   struct airoha_foe_stats *stats)
{
#if IS_ENABLED(CONFIG_NET_AIROHA_NPU)
	memcpy_fromio(stats, &npu->stats[index], sizeof(*stats));
#endif
}

static void airoha_eth_ppe_npu_stats_clear(struct airoha_npu *npu, u32 index)
{
#if IS_ENABLED(CONFIG_NET_AIROHA_NPU)
	memset_io(&npu->stats[index], 0, sizeof(*npu->stats));
#endif
}

static const struct airoha_ppe_host_ops airoha_ppe_host_ops = {
	.get_fe_port = airoha_get_fe_port,
	.is_valid_gdm_dev = airoha_is_valid_gdm_dev,
	.xpon_get_tx_info = airoha_xpon_get_tx_info,
	.npu_get = airoha_eth_ppe_npu_get,
	.npu_put = airoha_eth_ppe_npu_put,
	.npu_ppe_init = airoha_eth_ppe_npu_init,
	.npu_ppe_deinit = airoha_eth_ppe_npu_deinit,
	.npu_foe_commit = airoha_eth_ppe_npu_foe_commit,
	.npu_ppe_init_stats = airoha_eth_ppe_npu_init_stats,
	.npu_stats_read = airoha_eth_ppe_npu_stats_read,
	.npu_stats_clear = airoha_eth_ppe_npu_stats_clear,
};

static void airoha_eth_cleanup(struct airoha_eth *eth)
{
	int i;

	airoha_xpon_del_hw(eth);
	airoha_xdsl_del_hw(eth);

	if (eth->ports && eth->ports[AIROHA_GDM2_IDX - 1] &&
	    eth->ports[AIROHA_GDM2_IDX - 1]->devs[0]) {
		struct airoha_gdm_dev *gdm2 = eth->ports[AIROHA_GDM2_IDX - 1]->devs[0];

		if (gdm2->xpon_netlink) {
			xpon_netdev_detach(gdm2->xpon_netlink);
			gdm2->xpon_netlink = NULL;
		}
	}
	airoha_fe_irq_cleanup(eth);
	airoha_wed_exit();
	if (test_and_clear_bit(DEV_STATE_NAPI_STARTED, &eth->state)) {
		for (i = 0; i < AIROHA_MAX_NUM_QDMA; i++) {
			if (eth->qdma[i].eth) {
				airoha_qdma_stop_napi(&eth->qdma[i]);
				if (!airoha_has_legacy_qdma(eth)) {
					airoha_whnat_clear_qdma(&eth->qdma[i]);
					airoha_qdma_tx_cleanup(&eth->qdma[i]);
				}
			}
		}
	}

	if (eth->ports) {
		for (i = 0; i < eth->soc->max_gdm_ports; i++) {
			struct airoha_gdm_port *port = eth->ports[i];
			int j;

			if (!port)
				continue;

			cancel_delayed_work_sync(&port->stats_work);

			for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
				struct airoha_gdm_dev *dev = port->devs[j];
				struct net_device *netdev;

				if (!dev)
					continue;

				netdev = netdev_from_priv(dev);
				if (netdev->reg_state == NETREG_REGISTERED)
					unregister_netdev(netdev);
				airoha_gdm_phylink_destroy(dev);
				of_node_put(netdev->dev.of_node);
				netdev->dev.of_node = NULL;
			}

			if (!airoha_has_legacy_qdma(eth))
				airoha_metadata_dst_free(port);
		}
	}

	airoha_tso_cleanup(eth);
	if (test_bit(DEV_STATE_INITIALIZED, &eth->state))
		airoha_hw_cleanup(eth);

	if (eth->napi_dev) {
		free_netdev(eth->napi_dev);
		eth->napi_dev = NULL;
	}
}

static const char * const en7523_xsi_rsts_names[] = {
	"hsi0-mac",
	"hsi1-mac",
	"hsi-mac",
};

static int airoha_en751221_get_sport(struct airoha_gdm_port *port, int nbq)
{
	(void)port;
	(void)nbq;

	return -EINVAL;
}

static int
airoha_en751221_get_dev_from_sport(struct airoha_eth *eth, u32 sport,
				    u16 *port, u16 *dev)
{
	*dev = 0;

	if (sport == ETX_FPORT_GDM2 || sport == ETX_FPORT_QDMA1_CPU) {
		*port = AIROHA_GDM2_IDX - 1;
		return 0;
	}

	if (sport == ETX_FPORT_GDM1 || sport == ETX_FPORT_QDMA0_CPU ||
	    econet_en751221_dsa_sport(sport)) {
		*port = AIROHA_GDM1_IDX - 1;
		return 0;
	}

	/*
	 * Keep the generation-1 fallback used before the QDMA lifecycle was
	 * folded into the common core.  Once HW flow offload is armed, GDM
	 * ingress is redirected through the PPE and search-miss/CPU-return
	 * descriptors may carry a PPE/otherwise non-GDM SPORT.  Dropping an
	 * unknown SPORT here therefore drops ordinary control traffic as well
	 * (ARP/ICMP) and makes enabling HW offload disconnect the interface.
	 *
	 * The legacy EcoNet receive path deliberately returned such frames on
	 * GDM1; preserve that behaviour for EN751221.
	 */
	dev_info_ratelimited(eth->dev,
			     "EN751221 RX unexpected sport %#x, using GDM1\n",
			     sport);
	*port = AIROHA_GDM1_IDX - 1;
	return 0;
}

static int airoha_en7528_get_sport(struct airoha_gdm_port *port, int nbq)
{
	(void)port;
	(void)nbq;

	return -EINVAL;
}

static int airoha_en7528_get_dev_from_sport(struct airoha_eth *eth, u32 sport,
					    u16 *port, u16 *dev)
{
	*dev = 0;

	switch (sport) {
	case ETX_FPORT_GDM2:
	case ETX_FPORT_QDMA1_CPU:
		*port = AIROHA_GDM2_IDX - 1;
		return 0;
	case ETX_FPORT_GDM1:
	case ETX_FPORT_QDMA0_CPU:
	case 8 ... 13:
	case 16 ... 21:
		*port = AIROHA_GDM1_IDX - 1;
		return 0;
	default:
		dev_info_ratelimited(eth->dev,
				     "EN7528 RX unexpected sport %#x, using GDM1\n",
				     sport);
		*port = AIROHA_GDM1_IDX - 1;
		return 0;
	}
}

static int airoha_en7580_get_sport(struct airoha_gdm_port *port, int nbq)
{
	(void)port;
	(void)nbq;

	return -EINVAL;
}

static int airoha_en7580_get_dev_from_sport(struct airoha_eth *eth, u32 sport,
					    u16 *port, u16 *dev)
{
	*dev = 0;

	switch (sport) {
	case 0x00: /* SPORT_QDMA_LAN */
	case 0x01: /* SPORT_GDMA1 */
	case 0x10 ... 0x15: /* EN7580 switch ingress ports */
		*port = AIROHA_GDM1_IDX - 1;
		break;
	case 0x02: /* SPORT_GDMA2 */
	case 0x05: /* SPORT_QDMA_WAN */
		*port = AIROHA_GDM2_IDX - 1;
		break;
	case 0x03: /* SPORT_GDMA3: XSI/XFI */
		*port = AIROHA_GDM3_IDX - 1;
		break;
	default:
		dev_info_ratelimited(eth->dev, "RX sport %#x invalid\n", sport);
		return -EINVAL;
	}

	dev_dbg_ratelimited(eth->dev, "RX sport %#x, Port %#x\n", sport, *port);
	return 0;
}

static int airoha_en7523_get_sport(struct airoha_gdm_port *port, int nbq)
{
	switch (port->id) {
	case AIROHA_GDM3_IDX:
		if (nbq == 4)
			return HSGMII_LAN_7523_PCIE0_SRCPORT;
		if (nbq == 5)
			return HSGMII_LAN_7523_PCIE1_SRCPORT;
		if (nbq == 6)
			return HSGMII_LAN_7523_USB_SRCPORT;
		if (!nbq)
			return HSGMII_LAN_7523_ETH_SRCPORT;
		break;
	default:
		break;
	}
	return -EINVAL;
}

static u32 airoha_en7523_get_vip_port(struct airoha_gdm_port *port, int nbq)
{
	switch (port->id) {
	case AIROHA_GDM2_IDX:
		/* GDM2 carries the PON datapath and needs its own VIP port. */
		return BIT(AIROHA_GDM2_IDX);
	case AIROHA_GDM3_IDX:
		if (nbq == 4)
			return XSI_PCIE0_VIP_PORT_MASK;
		if (nbq == 5)
			return XSI_PCIE1_VIP_PORT_MASK;
		if (!nbq)
			return XSI_ETH_VIP_PORT_MASK;
		if (nbq == 6)
			return XSI_USB_VIP_PORT_MASK;
		break;
	default:
		break;
	}

	return 0;
}

static int airoha_en7523_get_dev_from_sport(struct airoha_eth *eth, u32 sport,
					    u16 *port, u16 *dev)
{
	(void)eth;

	*dev = 0;
	switch (sport) {
	case 0x10 ... 0x14:
		*port = 0; /* GDM1 */
		break;
	case 0x2 ... 0x4:
		*port = sport - 1;
		break;
	case HSGMII_LAN_7523_PCIE1_SRCPORT:
		*dev = 1;
		fallthrough;
	case HSGMII_LAN_7523_PCIE0_SRCPORT:
		*port = 2; /* GDM3 */
		break;
	case HSGMII_LAN_7523_USB_SRCPORT:
		*dev = 2;
		fallthrough;
	case HSGMII_LAN_7523_ETH_SRCPORT:
		*port = 2; /* GDM3 */
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const char * const en7581_xsi_rsts_names[] = {
	"hsi0-mac",
	"hsi1-mac",
	"hsi-mac",
	"xfp-mac",
};

static int airoha_en7581_get_sport(struct airoha_gdm_port *port, int nbq)
{
	switch (port->id) {
	case AIROHA_GDM3_IDX:
		/* 7581 SoC supports PCIe serdes on GDM3 port */
		if (nbq == 4)
			return HSGMII_LAN_7581_PCIE0_SRCPORT;
		if (nbq == 5)
			return HSGMII_LAN_7581_PCIE1_SRCPORT;
		break;
	case AIROHA_GDM4_IDX:
		/* 7581 SoC supports eth and usb serdes on GDM4 port */
		if (!nbq)
			return HSGMII_LAN_7581_ETH_SRCPORT;
		if (nbq == 1)
			return HSGMII_LAN_7581_USB_SRCPORT;
		break;
	default:
		break;
	}

	return -EINVAL;
}

static u32 airoha_en7581_get_vip_port(struct airoha_gdm_port *port, int nbq)
{
	switch (port->id) {
	case AIROHA_GDM2_IDX:
		return BIT(AIROHA_GDM2_IDX);
	case AIROHA_GDM3_IDX:
		if (nbq == 4)
			return XSI_PCIE0_VIP_PORT_MASK;
		if (nbq == 5)
			return XSI_PCIE1_VIP_PORT_MASK;
		break;
	case AIROHA_GDM4_IDX:
		if (!nbq)
			return XSI_ETH_VIP_PORT_MASK;
		if (nbq == 1)
			return XSI_USB_VIP_PORT_MASK;
		break;
	default:
		break;
	}

	return 0;
}

static int airoha_en7581_get_dev_from_sport(struct airoha_eth *eth, u32 sport,
					    u16 *port, u16 *dev)
{
	(void)eth;

	*dev = 0;
	switch (sport) {
	case 0x10 ... 0x14:
		*port = 0; /* GDM1 */
		break;
	case 0x2 ... 0x4:
		*port = sport - 1;
		break;
	case HSGMII_LAN_7581_PCIE1_SRCPORT:
		*dev = 1;
		fallthrough;
	case HSGMII_LAN_7581_PCIE0_SRCPORT:
		*port = 2; /* GDM3 */
		break;
	case HSGMII_LAN_7581_USB_SRCPORT:
		*dev = 1;
		fallthrough;
	case HSGMII_LAN_7581_ETH_SRCPORT:
		*port = 3; /* GDM4 */
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const char * const an7583_xsi_rsts_names[] = {
	"hsi0-mac",
	"hsi1-mac",
	"xfp-mac",
};

static int airoha_an7583_get_sport(struct airoha_gdm_port *port, int nbq)
{
	switch (port->id) {
	case AIROHA_GDM3_IDX:
		/* 7583 SoC supports eth serdes on GDM3 port */
		if (!nbq)
			return HSGMII_LAN_7583_ETH_SRCPORT;
		break;
	case AIROHA_GDM4_IDX:
		/* 7583 SoC supports PCIe and USB serdes on GDM4 port */
		if (!nbq)
			return HSGMII_LAN_7583_PCIE_SRCPORT;
		if (nbq == 1)
			return HSGMII_LAN_7583_USB_SRCPORT;
		break;
	default:
		break;
	}

	return -EINVAL;
}

static u32 airoha_an7583_get_vip_port(struct airoha_gdm_port *port, int nbq)
{
	switch (port->id) {
	case AIROHA_GDM2_IDX:
		return BIT(AIROHA_GDM2_IDX);
	case AIROHA_GDM3_IDX:
		if (!nbq)
			return XSI_ETH_VIP_PORT_MASK;
		break;
	case AIROHA_GDM4_IDX:
		if (!nbq)
			return XSI_PCIE0_VIP_PORT_MASK;
		if (nbq == 1)
			return XSI_USB_VIP_PORT_MASK;
		break;
	default:
		break;
	}

	return 0;
}

static int airoha_an7583_get_dev_from_sport(struct airoha_eth *eth, u32 sport,
					    u16 *port, u16 *dev)
{
	(void)eth;

	*dev = 0;
	switch (sport) {
	case 0x10 ... 0x14:
		*port = 0; /* GDM1 */
		break;
	case 0x2 ... 0x4:
		*port = sport - 1;
		break;
	case HSGMII_LAN_7583_ETH_SRCPORT:
		*port = 2; /* GDM3 */
		break;
	case HSGMII_LAN_7583_USB_SRCPORT:
		*dev = 1;
		fallthrough;
	case HSGMII_LAN_7583_PCIE_SRCPORT:
		*port = 3; /* GDM4 */
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int an7552_get_dev_from_sport(struct airoha_eth *eth, u32 sport,
				     u16 *port, u16 *dev)
{
	*dev = 0;
	switch (sport) {
	case 0:
	case 1:
	case 0x10 ... 0x14:
		*port = AIROHA_GDM1_IDX - 1;
		return 0;
	case 2:
	case 5:
		*port = AIROHA_GDM2_IDX - 1;
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct airoha_eth_xpon_ops econet_xpon_ops = {
	.set_mode = econet_set_xpon_mode,
	.set_datapath = econet_set_xpon_datapath,
	.set_tcont_channel = econet_set_xpon_tcont_channel,
	.register_link = econet_register_xpon,
	.unregister_link = econet_unregister_xpon,
	.update_link = econet_xpon_update_link,
	.control_start = econet_xpon_control_start,
	.control_stop = econet_xpon_control_stop,
	.dump_oam_rx_state = econet_xpon_dump_oam_rx_state,
	.register_oam = econet_register_xpon_oam,
	.unregister_oam = econet_unregister_xpon_oam,
	.xmit_oam = econet_xmit_xpon_oam,
	.add_service = econet_xpon_add_service,
	.get_tx_info = econet_xpon_get_tx_info,
	.del_service = econet_xpon_del_service,
	.has_gem_service = econet_xpon_has_gem_service,
	.flush_services = econet_xpon_flush_services,
	.retire_all = airoha_retire_all,
	.retire_channel = airoha_retire_channel,
};

static const struct airoha_eth_xpon_ops airoha_xpon_ops = {
	.set_mode = airoha_xpon_set_mode,
	.set_datapath = airoha_xpon_set_datapath,
	.set_tcont_channel = airoha_xpon_set_tcont_channel,
	.register_link = airoha_xpon_register_link,
	.unregister_link = airoha_xpon_unregister_link,
	.update_link = airoha_xpon_update_link,
	.control_start = airoha_xpon_control_start,
	.control_stop = airoha_xpon_control_stop,
	.dump_oam_rx_state = airoha_xpon_dump_oam_rx_state,
	.register_oam = airoha_xpon_register_oam,
	.unregister_oam = airoha_xpon_unregister_oam,
	.xmit_oam = airoha_xpon_xmit_oam,
	.add_service = airoha_xpon_add_service,
	.get_tx_info = airoha_xpon_get_tx_info,
	.del_service = airoha_xpon_del_service,
	.has_gem_service = airoha_xpon_has_gem_service,
	.flush_services = airoha_xpon_flush_services,
	.retire_all = airoha_retire_all,
	.retire_channel = airoha_retire_channel,
};

/*
 * EN7528 is a mixed generation: the xPON MAC/FE programming follows
 * the newer Airoha path, while GDM2 still uses the EcoNet legacy-QDMA
 * descriptor format and the xPON MAC interrupt is delivered through
 * QDMA_WAN external interrupt bits 16/17. Keep link/MAC control on the
 * Airoha backend and use the EcoNet OAM/service helpers for descriptor
 * handling.
 */
static const struct airoha_eth_xpon_ops en7528_xpon_ops = {
	.set_mode = airoha_xpon_set_mode,
	.set_datapath = airoha_xpon_set_datapath,
	.set_tcont_channel = airoha_xpon_set_tcont_channel,
	.register_link = airoha_xpon_register_link,
	.unregister_link = airoha_xpon_unregister_link,
	.update_link = airoha_xpon_update_link,
	.control_start = airoha_xpon_control_start,
	.control_stop = airoha_xpon_control_stop,
	.dump_oam_rx_state = econet_xpon_dump_oam_rx_state,
	.register_oam = econet_register_xpon_oam,
	.unregister_oam = econet_unregister_xpon_oam,
	.xmit_oam = econet_xmit_xpon_oam,
	.add_service = econet_xpon_add_service,
	.get_tx_info = econet_xpon_get_tx_info,
	.del_service = econet_xpon_del_service,
	.has_gem_service = econet_xpon_has_gem_service,
	.flush_services = econet_xpon_flush_services,
	.retire_all = airoha_retire_all,
	.retire_channel = airoha_retire_channel,
};

/* XGS-PON activation, OAM and service programming are not implemented yet. */
static const struct airoha_eth_xpon_ops en7580_xpon_ops = {
	.register_link = airoha_xpon_register_link,
	.unregister_link = airoha_xpon_unregister_link,
	.update_link = airoha_xpon_update_link,
	.set_mode = airoha_xpon_set_mode,
	.set_datapath = airoha_xpon_set_datapath,
	.set_tcont_channel = airoha_xpon_set_tcont_channel,
	.control_start = airoha_xpon_control_start,
	.control_stop = airoha_xpon_control_stop,
	.dump_oam_rx_state = econet_xpon_dump_oam_rx_state,
	.register_oam = econet_register_xpon_oam,
	.unregister_oam = econet_unregister_xpon_oam,
	.xmit_oam = econet_xmit_xpon_oam,
	.add_service = econet_xpon_add_service,
	.get_tx_info = econet_xpon_get_tx_info,
	.del_service = econet_xpon_del_service,
	.has_gem_service = econet_xpon_has_gem_service,
	.flush_services = econet_xpon_flush_services,
	.retire_all = airoha_retire_all,
	.retire_channel = airoha_retire_channel,
};

const struct airoha_eth_soc_data econet_en751221_soc_data = {
	.version = econet_en751221,
	.mac_addr_mode = AIROHA_MAC_ADDR_GDM_MASK,
	.xpon_ops = &econet_xpon_ops,
	.num_ppe = 1,
	.legacy_qdma = true,
	.rx_ring = QDMA_NUM_CHAINS,
	.tx_ring = QDMA_NUM_CHAINS,
	.tx_irq_num = QDMA_NUM_TX_DONE,
	.irq_banks = 1,
	.max_gdm_ports = 2,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_dram_entries = 16 * 1024,
	.foe_format = AIROHA_FOE_FORMAT_V1,
	.ppe_fport = EN751221_GDM_FPORT_PPE,
	.ppe_cpu_fport = {
		EN751221_GDM_FPORT_QDMA0_CPU,
		EN751221_GDM_FPORT_QDMA1_CPU,
	},
	.ops = {
		.get_sport = airoha_en751221_get_sport,
		.get_dev_from_sport = airoha_en751221_get_dev_from_sport,
	},
};

const struct airoha_eth_soc_data econet_en751627_soc_data = {
	.version = econet_en751627,
	.mac_addr_mode = AIROHA_MAC_ADDR_GDM_MASK,
	.xpon_ops = &en7528_xpon_ops,
	.num_ppe = 1,
	.legacy_qdma = true,
	.rx_ring = QDMA_NUM_CHAINS,
	.tx_ring = QDMA_NUM_CHAINS,
	.tx_irq_num = QDMA_NUM_TX_DONE,
	.ppe_datapath = true,
	.irq_banks = 4,
	.max_gdm_ports = 2,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_dram_entries = 16 * 1024,
	.foe_format = AIROHA_FOE_FORMAT_V1,
	.ppe_fport = EN751221_GDM_FPORT_PPE,
	.ppe_cpu_fport = {
		EN751221_GDM_FPORT_QDMA0_CPU,
		EN751221_GDM_FPORT_QDMA1_CPU,
	},
	.ops = {
		.get_sport = airoha_en7528_get_sport,
		.get_dev_from_sport = airoha_en7528_get_dev_from_sport,
	},
};
const struct airoha_eth_soc_data econet_en7528_soc_data = {
	.version = econet_en7528,
	.mac_addr_mode = AIROHA_MAC_ADDR_GDM_MASK,
	.xpon_ops = &en7528_xpon_ops,
	.num_ppe = 1,
	.legacy_qdma = true,
	.rx_ring = QDMA_NUM_CHAINS,
	.tx_ring = QDMA_NUM_CHAINS,
	.tx_irq_num = QDMA_NUM_TX_DONE,
	.ppe_datapath = true,
	.irq_banks = 4,
	.max_gdm_ports = 2,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_dram_entries = 16 * 1024,
	.foe_format = AIROHA_FOE_FORMAT_V1,
	.ppe_fport = EN751221_GDM_FPORT_PPE,
	.ppe_cpu_fport = {
		EN751221_GDM_FPORT_QDMA0_CPU,
		EN751221_GDM_FPORT_QDMA1_CPU,
	},
	.ops = {
		.get_sport = airoha_en7528_get_sport,
		.get_dev_from_sport = airoha_en7528_get_dev_from_sport,
	},
};

const struct airoha_eth_soc_data econet_en7580_soc_data = {
	.version = econet_en7580,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.xpon_ops = &en7580_xpon_ops,
	.num_ppe = 1,
	.tx_ring = 8,
	.tx_irq_num = AIROHA_NUM_TX_IRQ,
	.rx_ring = 16,
	.irq_banks = 4,
	.max_gdm_ports = 3,
	.ppe_stats_entries = 0,
	.ppe_sram_entries = 16 * 1024,
	.ppe_dram_entries = 16 * 1024,
	.foe_format = AIROHA_FOE_FORMAT_V2,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ops = {
		.get_sport = airoha_en7580_get_sport,
		.get_dev_from_sport = airoha_en7580_get_dev_from_sport,
	},
};

const struct airoha_eth_soc_data airoha_en7581_soc_data = {
	.version = airoha_en7581,
	.xpon_ops = &airoha_xpon_ops,
	.gpon_metadata = true,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.xsi_rsts_names = en7581_xsi_rsts_names,
	.num_xsi_rsts = ARRAY_SIZE(en7581_xsi_rsts_names),
	.num_ppe = 2,
	.rx_ring = 32,
	.tx_ring = 32,
	.tx_irq_num = AIROHA_NUM_TX_IRQ,
	.irq_banks = 4,
	.max_gdm_ports = 4,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_stats_entries = 4 * 1024,
	.ppe_sram_entries = 8 * 1024,
	.ppe_dram_entries = 16 * 1024,
	.foe_format = AIROHA_FOE_FORMAT_V2_TUNNEL,
	.ops = {
		.get_sport = airoha_en7581_get_sport,
		.get_vip_port = airoha_en7581_get_vip_port,
		.get_dev_from_sport = airoha_en7581_get_dev_from_sport,
	},
};

const struct airoha_eth_soc_data airoha_an7583_soc_data = {
	.version = airoha_an7583,
	.xpon_ops = &airoha_xpon_ops,
	.gpon_metadata = true,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.xsi_rsts_names = an7583_xsi_rsts_names,
	.num_xsi_rsts = ARRAY_SIZE(an7583_xsi_rsts_names),
	.num_ppe = 1,
	.rx_ring = 32,
	.tx_ring = 32,
	.tx_irq_num = AIROHA_NUM_TX_IRQ,
	.irq_banks = 4,
	.max_gdm_ports = 4,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_stats_entries = 4 * 1024,
	.ppe_sram_entries = 8 * 1024,
	.ppe_dram_entries = 16 * 1024,
	.foe_format = AIROHA_FOE_FORMAT_V2_TUNNEL,
	.ops = {
		.get_sport = airoha_an7583_get_sport,
		.get_vip_port = airoha_an7583_get_vip_port,
		.get_dev_from_sport = airoha_an7583_get_dev_from_sport,
	},
};

const struct airoha_eth_soc_data airoha_en7523_soc_data = {
	.version = airoha_en7523,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.xpon_ops = &airoha_xpon_ops,
	.gpon_metadata = true,
	.xsi_rsts_names = en7523_xsi_rsts_names,
	.num_xsi_rsts = ARRAY_SIZE(en7523_xsi_rsts_names),
	.rx_ring = 16,
	.tx_ring = 8,
	.tx_irq_num = AIROHA_NUM_TX_IRQ,
	.num_ppe = 1,
	.irq_banks = 2,
	.max_gdm_ports = 3,
	.pse_fq_cfg = PSE_FQ_CFG_EN7523,
	.ppe_stats_entries = 0,
	.ppe_sram_entries = 512,
	.ppe_dram_entries = 16 * 1024,
	.foe_format = AIROHA_FOE_FORMAT_V2,
	.ops = {
		.get_sport = airoha_en7523_get_sport,
		.get_vip_port = airoha_en7523_get_vip_port,
		.get_dev_from_sport = airoha_en7523_get_dev_from_sport,
	},
};

static const struct airoha_eth_soc_data an7552_soc_data = {
	.version = airoha_an7552,
	.fe_irq_mask = FE_INT_ERROR_MASK | FE_INT_PSE_EXCEPTION,
	.xpon_ops = &airoha_xpon_ops,
	.gpon_metadata = true,
	// .xsi_rsts_names = en7523_xsi_rsts_names,
	// .num_xsi_rsts = ARRAY_SIZE(en7523_xsi_rsts_names),
	.rx_ring = 16,
	.tx_ring = 8,
	.tx_irq_num = AIROHA_NUM_TX_IRQ,
	.num_ppe = 1,
	.irq_banks = 4,
	.max_gdm_ports = 4,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_stats_entries = 0,
	.ppe_sram_entries = 512,
	.ppe_dram_entries = 16 * 1024,
	.foe_format = AIROHA_FOE_FORMAT_V2_TUNNEL,
	.ops = {
		.get_sport = airoha_en7523_get_sport,
		.get_vip_port = airoha_en7523_get_vip_port,
		.get_dev_from_sport = an7552_get_dev_from_sport,
	},
};

static int airoha_eth_probe(struct platform_device *pdev)
{
	const struct airoha_eth_soc_data *soc;
	struct reset_control_bulk_data *xsi_rsts;
	struct device_node *np;
	struct airoha_eth *eth;
	int i, err;

	soc = of_device_get_match_data(&pdev->dev);
	if (!soc)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "missing Ethernet SoC data\n");

	eth = devm_kzalloc(&pdev->dev, sizeof(*eth), GFP_KERNEL);
	if (!eth)
		return -ENOMEM;

	eth->dev = &pdev->dev;
	eth->soc = soc;
	for (i = 0; i < ARRAY_SIZE(eth->fe_irq_stats); i++)
		atomic64_set(&eth->fe_irq_stats[i], 0);

	/* fe.c: EN7580 retires the GDM2 channels, every other SoC drops them */
	eth->channel_retire = airoha_is(eth, econet_en7580);
	eth->ppe_host_ops = &airoha_ppe_host_ops;
	platform_set_drvdata(pdev, eth);

	err = airoha_eth_set_dma_mask(eth->dev);
	if (err)
		goto error;

	err = airoha_qdma_get_fwd_regions(eth);
	if (err)
		goto error;

	eth->fe_regs = devm_platform_ioremap_resource_byname(pdev, "fe");
	if (IS_ERR(eth->fe_regs)) {
		err = dev_err_probe(eth->dev, PTR_ERR(eth->fe_regs),
				    "failed to iomap fe regs\n");
		goto error;
	}

	if (airoha_is(eth, airoha_en7523, airoha_an7552)) {
		eth->gdmp_regs = devm_platform_ioremap_resource_byname(pdev, "gdmp");
		if (IS_ERR(eth->gdmp_regs)) {
			err = dev_err_probe(eth->dev, PTR_ERR(eth->gdmp_regs),
					    "failed to iomap gdmp regs\n");
			goto error;
		}
	}

	/* These are global FE reset domains on every supported generation.
	 * The DT binding keeps the functional names stable even when a vendor
	 * tree used QDMA-instance-specific labels for the same reset lines.
	 */
	eth->rsts[0].id = "fe";
	eth->rsts[1].id = "pdma";
	eth->rsts[2].id = "qdma";
	err = devm_reset_control_bulk_get_exclusive(eth->dev,
					    AIROHA_MAX_NUM_RSTS, eth->rsts);
	if (err) {
		err = dev_err_probe(eth->dev, err,
				    "failed to get FE reset lines\n");
		goto error;
	}

	/* XSI reset storage is not needed on the MIPS FE or on SoCs without
	 * an external-serdes block.
	 */
	if (eth->soc->num_xsi_rsts) {
		xsi_rsts = devm_kcalloc(eth->dev, eth->soc->num_xsi_rsts,
					 sizeof(*xsi_rsts), GFP_KERNEL);
		if (!xsi_rsts) {
			err = -ENOMEM;
			goto error;
		}

		eth->xsi_rsts = xsi_rsts;
		for (i = 0; i < eth->soc->num_xsi_rsts; i++)
			eth->xsi_rsts[i].id = eth->soc->xsi_rsts_names[i];

		err = devm_reset_control_bulk_get_exclusive(eth->dev,
						    eth->soc->num_xsi_rsts,
						    eth->xsi_rsts);
		if (err) {
			err = dev_err_probe(eth->dev, err,
					    "failed to get XSI reset lines\n");
			goto error;
		}
	}

	eth->ports = devm_kcalloc(eth->dev, eth->soc->max_gdm_ports,
				  sizeof(*eth->ports), GFP_KERNEL);
	if (!eth->ports) {
		err = -ENOMEM;
		goto error;
	}

	eth->napi_dev = airoha_eth_alloc_napi_dev("qdma_eth");
	if (!eth->napi_dev) {
		err = -ENOMEM;
		goto error;
	}

	for_each_available_child_of_node(pdev->dev.of_node, np) {
		if (!of_device_is_compatible(np, "airoha,eth-mac"))
			continue;

		err = airoha_alloc_gdm_port(eth, np);
		if (err) {
			of_node_put(np);
			goto error;
		}
	}

	err = airoha_hw_init(pdev, eth);
	if (err)
		goto error;

	err = airoha_tso_init(eth);
	if (err)
		goto error;

	err = airoha_fe_irq_init(pdev, eth);
	if (err)
		goto error;

	for (i = 0; airoha_has_wed(eth); i++) {
		struct device_node *wed_np;

		wed_np = of_parse_phandle(pdev->dev.of_node, "airoha,wed", i);
		if (!wed_np)
			break;
		err = airoha_wed_add_hw(eth, wed_np, i);
		if (err)
			goto error;
	}

	for (i = 0; i < AIROHA_MAX_NUM_QDMA; i++) {
		airoha_qdma_start_napi(&eth->qdma[i]);
		if (!airoha_has_legacy_qdma(eth)) {
			airoha_qdma_set(&eth->qdma[i], REG_QDMA_GLOBAL_CFG,
					GLOBAL_CFG_TX_DMA_EN_MASK |
					GLOBAL_CFG_RX_DMA_EN_MASK);
			if (!i && airoha_whnat_supported(eth))
				airoha_whnat_set_qdma(&eth->qdma[i]);
		}
	}
	set_bit(DEV_STATE_NAPI_STARTED, &eth->state);

	err = airoha_register_gdm_devices(eth);
	if (err)
		goto error;

	return 0;

error:
	airoha_eth_cleanup(eth);
	platform_set_drvdata(pdev, NULL);
	return err;
}

static void airoha_eth_shutdown(struct platform_device *pdev)
{
	struct airoha_eth *eth = platform_get_drvdata(pdev);

	if (eth)
		airoha_xpon_shutdown_hw(eth);
}

static void airoha_eth_remove(struct platform_device *pdev)
{
	struct airoha_eth *eth = platform_get_drvdata(pdev);

	if (!eth || !eth->soc)
		return;

	airoha_eth_cleanup(eth);
	platform_set_drvdata(pdev, NULL);
}

static const struct airoha_eth_xpon_ops *
airoha_eth_get_xpon_ops(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = airoha_gdm_from_netdev(netdev);

	if (!dev || !dev->port || !dev->eth || !dev->eth->soc ||
	    dev->port->id != AIROHA_GDM2_IDX ||
	    dev->frontend == AIROHA_GDM_FRONTEND_ETHERNET ||
	    dev->frontend == AIROHA_GDM_FRONTEND_XDSL)
		return NULL;

	return dev->eth->soc->xpon_ops;
}

struct net_device *airoha_eth_get_xpon_netdev(void)
{
	struct net_device *netdev, *found = NULL;

	rtnl_lock();
	for_each_netdev(&init_net, netdev) {
		if (!airoha_eth_get_xpon_ops(netdev))
			continue;

		dev_hold(netdev);
		found = netdev;
		break;
	}
	rtnl_unlock();

	return found;
}
EXPORT_SYMBOL_GPL(airoha_eth_get_xpon_netdev);

int airoha_eth_set_xpon_mode(struct net_device *netdev,
			     enum xpon_mode mode)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->set_mode ? ops->set_mode(netdev, mode) : -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(airoha_eth_set_xpon_mode);

int airoha_eth_set_xpon_datapath(struct net_device *netdev,
				 enum xpon_mode mode, bool enable)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->set_datapath ?
		ops->set_datapath(netdev, mode, enable) : -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(airoha_eth_set_xpon_datapath);

int airoha_eth_set_xpon_tcont_channel(struct net_device *netdev,
				      unsigned int channel, bool enable)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->set_tcont_channel ?
		ops->set_tcont_channel(netdev, channel, enable) : -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(airoha_eth_set_xpon_tcont_channel);

int airoha_eth_register_xpon(struct net_device *netdev,
			     enum xpon_mode mode,
			     const struct airoha_xpon_link_ops *link_ops,
			     void *priv)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->register_link ?
		ops->register_link(netdev, mode, link_ops, priv) : -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(airoha_eth_register_xpon);

void airoha_eth_unregister_xpon(struct net_device *netdev,
				const struct airoha_xpon_link_ops *link_ops,
				void *priv)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	if (ops && ops->unregister_link)
		ops->unregister_link(netdev, link_ops, priv);
}
EXPORT_SYMBOL_GPL(airoha_eth_unregister_xpon);

void airoha_eth_xpon_update_link(struct net_device *netdev,
				 const struct airoha_xpon_link_state *state)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	if (ops && ops->update_link)
		ops->update_link(netdev, state);
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_update_link);

int airoha_eth_xpon_control_start(struct net_device *netdev)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->control_start ? ops->control_start(netdev) : -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_control_start);

void airoha_eth_xpon_control_stop(struct net_device *netdev)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	if (ops && ops->control_stop)
		ops->control_stop(netdev);
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_control_stop);

void airoha_eth_xpon_dump_oam_rx_state(struct net_device *netdev)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	if (ops && ops->dump_oam_rx_state)
		ops->dump_oam_rx_state(netdev);
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_dump_oam_rx_state);

int airoha_eth_register_xpon_oam(struct net_device *netdev,
				 struct airoha_xpon_oam_handler *handler)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->register_oam ?
		ops->register_oam(netdev, handler) : -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(airoha_eth_register_xpon_oam);

void airoha_eth_unregister_xpon_oam(struct net_device *netdev,
				    struct airoha_xpon_oam_handler *handler)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	if (ops && ops->unregister_oam)
		ops->unregister_oam(netdev, handler);
}
EXPORT_SYMBOL_GPL(airoha_eth_unregister_xpon_oam);

int airoha_eth_xmit_xpon_oam(struct net_device *netdev, struct sk_buff *skb,
			     u8 channel, u16 gem_port_id)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->xmit_oam ?
		ops->xmit_oam(netdev, skb, channel, gem_port_id) : -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(airoha_eth_xmit_xpon_oam);

int airoha_eth_xpon_add_service(struct net_device *netdev,
				const struct airoha_xpon_service_cfg *cfg)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->add_service ?
		ops->add_service(netdev, cfg) : -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_add_service);

int airoha_eth_xpon_check_services(struct net_device *netdev,
				   const struct airoha_xpon_service_cfg *configs,
				   size_t count)
{
	const struct airoha_eth_xpon_ops *ops;
	struct airoha_xpon_service_table *table;
	struct airoha_gdm_dev *dev;
	u32 max_gem;
	size_t i;
	int ret;

	ops = airoha_eth_get_xpon_ops(netdev);
	if (!ops || !ops->add_service)
		return -EOPNOTSUPP;

	if (ops->add_service == econet_xpon_add_service) {
		ret = econet_validate_xpon_gdm2(netdev, &dev);
		max_gem = FIELD_MAX(ETX_XPON_GEM_MASK);
	} else {
		ret = airoha_validate_xpon_gdm2(netdev, &dev);
		max_gem = FIELD_MAX(QDMA_ETH_TXMSG_SP_TAG_MASK);
	}
	if (ret)
		return ret;

	if (count && !configs)
		return -EINVAL;

	table = kvzalloc(sizeof(*table), GFP_KERNEL);
	if (!table)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		const struct airoha_xpon_service_cfg *cfg = &configs[i];

		if (cfg->gem_port_id > max_gem || cfg->tcont >= 32 ||
		    cfg->queue >= AIROHA_NUM_QOS_QUEUES) {
			ret = -EINVAL;
			break;
		}
		ret = airoha_xpon_store_service(table, cfg);
		if (ret) {
			if (ret == -ENOSPC)
				airoha_xpon_service_full(netdev, table, cfg);
			break;
		}
	}
	kvfree(table);
	return ret;
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_check_services);

static int airoha_xpon_vlan_port(struct net_device *netdev,
				 struct airoha_gdm_dev **dev)
{
	if (!airoha_eth_get_xpon_ops(netdev))
		return -EOPNOTSUPP;

	*dev = netdev_priv(netdev);
	if (!test_bit(AIROHA_DEV_F_XPON_MANAGED, &(*dev)->flags) ||
	    READ_ONCE((*dev)->xpon_mode) != XPON_MODE_GPON)
		return -EOPNOTSUPP;

	return 0;
}

int airoha_eth_xpon_validate_vlans(struct net_device *netdev,
				   const struct xpon_vlan_config *configs,
				   size_t count)
{
	struct airoha_gdm_dev *dev;
	int ret;

	if (!count)
		return 0;
	ret = airoha_xpon_vlan_port(netdev, &dev);
	return ret ? ret : airoha_xpon_vlan_validate(configs, count);
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_validate_vlans);

int airoha_eth_xpon_replace_vlan(struct net_device *netdev,
				 const struct xpon_vlan_config *config)
{
	struct airoha_xpon_vlan_table *next;
	struct airoha_gdm_dev *dev;
	int ret, i;

	if (!config)
		return -EINVAL;

	ret = airoha_xpon_vlan_port(netdev, &dev);
	if (ret)
		return ret;

	next = kvzalloc(sizeof(*next), GFP_KERNEL);
	if (!next)
		return -ENOMEM;

	mutex_lock(&flow_offload_mutex);
	spin_lock_bh(&dev->xpon_service_lock);
	*next = dev->xpon_vlans;

	i = airoha_xpon_find_cookie(&dev->xpon_services, config->cookie);
	if (!config->upstream.drop &&
	    (i < 0 || dev->xpon_services.rules[i].gem_port_id != config->wire_id))
		ret = -ENOENT;

	spin_unlock_bh(&dev->xpon_service_lock);
	if (ret)
		goto out;

	for (i = 0; i < next->count; i++)
		if (next->rules[i].cookie == config->cookie)
			break;

	if (i == next->count) {
		if (next->count == AIROHA_XPON_MAX_SERVICES) {
			ret = -ENOSPC;
			goto out;
		}
		next->count++;
	}

	next->rules[i] = *config;

	ret = airoha_xpon_vlan_validate(next->rules, next->count);
	if (ret)
		goto out;

	/* Retire old xPON actions before publishing the new treatment. */
	airoha_ppe_xpon_vlan_update(dev->eth, true);
	spin_lock_bh(&dev->xpon_service_lock);
	dev->xpon_vlans = *next;
	spin_unlock_bh(&dev->xpon_service_lock);
	airoha_ppe_xpon_vlan_update(dev->eth, false);
out:
	mutex_unlock(&flow_offload_mutex);
	kvfree(next);
	return ret;
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_replace_vlan);

int airoha_eth_xpon_delete_vlan(struct net_device *netdev, u32 cookie)
{
	struct airoha_gdm_dev *dev;
	int ret, i;

	ret = airoha_xpon_vlan_port(netdev, &dev);
	if (ret)
		return ret;

	mutex_lock(&flow_offload_mutex);

	airoha_ppe_xpon_vlan_update(dev->eth, true);
	spin_lock_bh(&dev->xpon_service_lock);

	for (i = 0; i < dev->xpon_vlans.count; i++)
		if (dev->xpon_vlans.rules[i].cookie == cookie)
			break;

	if (i == dev->xpon_vlans.count) {
		ret = -ENOENT;
	} else {
		dev->xpon_vlans.count--;
		memmove(&dev->xpon_vlans.rules[i], &dev->xpon_vlans.rules[i + 1],
			(dev->xpon_vlans.count - i) * sizeof(dev->xpon_vlans.rules[0]));
		memset(&dev->xpon_vlans.rules[dev->xpon_vlans.count], 0,
		       sizeof(dev->xpon_vlans.rules[0]));
	}
	spin_unlock_bh(&dev->xpon_service_lock);

	airoha_ppe_xpon_vlan_update(dev->eth, false);
	mutex_unlock(&flow_offload_mutex);
	return ret;
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_delete_vlan);

int airoha_eth_xpon_get_tx_info(struct net_device *netdev, bool vlan_valid,
				u16 vlan_id, bool pcp_valid, u8 pcp,
				struct airoha_xpon_tx_info *info)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->get_tx_info ?
		ops->get_tx_info(netdev, vlan_valid, vlan_id, pcp_valid, pcp, info) :
		-EOPNOTSUPP;
}

bool airoha_eth_xpon_del_service(struct net_device *netdev, u32 cookie,
				 u16 *gem_port_id)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->del_service ?
		ops->del_service(netdev, cookie, gem_port_id) : false;
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_del_service);

bool airoha_eth_xpon_has_gem_service(struct net_device *netdev, u16 gem_port_id)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->has_gem_service ?
		ops->has_gem_service(netdev, gem_port_id) : false;
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_has_gem_service);

void airoha_eth_xpon_flush_services(struct net_device *netdev)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);
	struct airoha_gdm_dev *dev;

	if (!ops || !ops->flush_services)
		return;

	dev = netdev_priv(netdev);

	mutex_lock(&flow_offload_mutex);
	airoha_ppe_xpon_vlan_update(dev->eth, true);

	spin_lock_bh(&dev->xpon_service_lock);
	memset(&dev->xpon_vlans, 0, sizeof(dev->xpon_vlans));
	spin_unlock_bh(&dev->xpon_service_lock);

	ops->flush_services(netdev);
	airoha_ppe_xpon_vlan_update(dev->eth, false);

	mutex_unlock(&flow_offload_mutex);
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_flush_services);

void airoha_eth_xpon_retire_all(struct net_device *netdev)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	if (ops && ops->retire_all)
		ops->retire_all(netdev);
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_retire_all);

int airoha_eth_xpon_retire_channel(struct net_device *netdev,
				   unsigned int channel)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->retire_channel ?
		ops->retire_channel(netdev, channel) : -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_retire_channel);

int airoha_eth_register_xdsl(struct net_device *netdev,
			     const struct airoha_xdsl_link_ops *ops,
			     void *priv)
{
	return econet_register_xdsl(netdev, ops, priv);
}
EXPORT_SYMBOL_GPL(airoha_eth_register_xdsl);

void airoha_eth_unregister_xdsl(struct net_device *netdev,
				const struct airoha_xdsl_link_ops *ops,
				void *priv)
{
	econet_unregister_xdsl(netdev, ops, priv);
}
EXPORT_SYMBOL_GPL(airoha_eth_unregister_xdsl);

void airoha_eth_xdsl_update_link(struct net_device *netdev,
				 const struct airoha_xdsl_link_state *state)
{
	econet_xdsl_update_link(netdev, state);
}
EXPORT_SYMBOL_GPL(airoha_eth_xdsl_update_link);

static const struct of_device_id airoha_eth_of_match[] = {
	{ .compatible = "econet,en751221-eth", .data = &econet_en751221_soc_data },
	{ .compatible = "econet,en751627-eth", .data = &econet_en751627_soc_data },
	{ .compatible = "econet,en7528-eth", .data = &econet_en7528_soc_data },
	{ .compatible = "econet,en7580-eth", .data = &econet_en7580_soc_data },
	{ .compatible = "airoha,en7523-eth", .data = &airoha_en7523_soc_data },
	{ .compatible = "airoha,en7581-eth", .data = &airoha_en7581_soc_data },
	{ .compatible = "airoha,an7583-eth", .data = &airoha_an7583_soc_data },
	{ .compatible = "airoha,an7552-eth", .data = &an7552_soc_data },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, airoha_eth_of_match);

static struct platform_driver airoha_eth_driver = {
	.probe = airoha_eth_probe,
	.remove = airoha_eth_remove,
	.shutdown = airoha_eth_shutdown,
	.driver = {
		.name = "airoha-eth",
		.of_match_table = airoha_eth_of_match,
	},
};
module_platform_driver(airoha_eth_driver);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Lorenzo Bianconi <lorenzo@kernel.org>");
MODULE_AUTHOR("Caleb James DeLisle <cjd@cjdns.fr>");
MODULE_AUTHOR("Matheus Sampaio Queiroga <srherobrine20@gmail.com>");
MODULE_DESCRIPTION("Airoha and EcoNet frame-engine Ethernet driver");
