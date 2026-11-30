// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2024 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 */
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/tcp.h>
#include <linux/u64_stats_sync.h>
#include <linux/unaligned.h>
#include <net/dst_metadata.h>
#include <net/ip6_checksum.h>
#include <net/page_pool/helpers.h>
#include <net/pkt_cls.h>
#include <net/tcp.h>
#include <uapi/linux/ppp_defs.h>

#include "airoha_regs.h"
#include "airoha_eth.h"
#include "airoha_tso.h"
#include "airoha_wed.h"
#include "airoha_whnat.h"

u32 airoha_rr(void __iomem *base, u32 offset)
{
	return readl(base + offset);
}

void airoha_wr(void __iomem *base, u32 offset, u32 val)
{
	writel(val, base + offset);
}

u32 airoha_rmw(void __iomem *base, u32 offset, u32 mask, u32 val)
{
	val |= (airoha_rr(base, offset) & ~mask);
	airoha_wr(base, offset, val);

	return val;
}

static int airoha_qdma_irq_reg_count(struct airoha_qdma *qdma)
{
	/* EN7580 and AN7552 have two shared IRQ status/enable words per bank. */
	return (airoha_is_7552(qdma->eth) || airoha_is_7580(qdma->eth)) ?
	       2 : QDMA_INT_REG_MAX;
}

static u32 airoha_qdma_rx_irq_mask(struct airoha_qdma *qdma, int bank)
{
	/* The 16-ring EN7580/AN7552 QDMA routes RX10..14 through bank 1. */
	if ((airoha_is_7552(qdma->eth) || airoha_is_7580(qdma->eth)) &&
	    bank == 1)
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

		spin_lock(&dev->reg_lock);
		airoha_fe_wr(eth, REG_GDM_MAC_ADDR_L(id), lsb);
		airoha_fe_wr(eth, REG_GDM_MAC_ADDR_H(id), msb);
		spin_unlock(&dev->reg_lock);

		return 0;
	}

	eth_zero_addr(ref_addr);
	lmin = (addr[3] << 16) | (addr[4] << 8) | addr[5];
	lmax = lmin;

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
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
	u32 vlan_mask = CDM_VLAN_MASK;
	u32 vlan_val = FIELD_PREP(CDM_VLAN_MASK, 0x8100);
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

	if (airoha_is_7523(eth) || airoha_is_7552(eth)) {
		vlan_mask |= STAG_EN;
		vlan_val |= STAG_EN;
	}
	airoha_fe_rmw(eth, REG_CDM_VLAN_CTRL(1), vlan_mask, vlan_val);

	airoha_fe_set(eth, REG_FE_CPORT_CFG, FE_CPORT_PAD);
}

static void airoha_fe_vip_setup(struct airoha_eth *eth)
{
	if (airoha_is_751221(eth)) {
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

	if (airoha_is_econet(eth)) {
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

	/* EN751627 and EN7528 omit BOOTP/DHCPv4 from the FE VIP table. */
	if (!airoha_is_751627(eth) && !airoha_is_7528(eth)) {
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

	if (airoha_is_7523(eth)) {
		airoha_fe_wr(eth, REG_FE_PSE_BUF_SET, 0x2b4);
		airoha_fe_wr(eth, REG_PSE_SHARE_USED_THD, 0x01e001f4);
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

/* EN7523, EN751627, EN7528 and EN7580 use a 4-bit queue selector with eight
 * CPU reasons per register. EN7581 and AN7583 use a 5-bit selector with four
 * reasons.
 */
static void airoha_fe_set_crsn_qsel(struct airoha_eth *eth, int cdm,
				    u8 crsn, u8 qsel)
{
	bool four_bit = airoha_is_7523(eth) || airoha_is_751627(eth) ||
			airoha_is_7528(eth) || airoha_is_7580(eth);
	u32 reasons_per_reg = four_bit ? 8 : 4;
	u32 width = four_bit ? 4 : 5;
	u32 shift = (crsn % reasons_per_reg) * (four_bit ? 4 : 8);
	u32 mask = GENMASK(shift + width - 1, shift);
	u32 reg = crsn / reasons_per_reg;

	airoha_fe_rmw(eth, REG_CDM_CRSN_QSEL(cdm, reg), mask,
		      (u32)qsel << shift);
}

static void airoha_fe_crsn_qsel_init(struct airoha_eth *eth)
{
	static const struct {
		u8 crsn;
		u8 qsel;
	} qsel[] = {
		{ CRSN_22, CDM_CRSN_QSEL_Q1 },
		{ CRSN_08, CDM_CRSN_QSEL_Q1 },
		{ CRSN_21, CDM_CRSN_QSEL_Q1 },
		{ CRSN_24, CDM_CRSN_QSEL_Q6 },
		{ CRSN_25, CDM_CRSN_QSEL_Q1 },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(qsel); i++) {
		u8 q = qsel[i].qsel;

		/* Legacy EcoNet QDMA only instantiates RX rings 0 and 1. */
		if (airoha_has_legacy_qdma(eth) && q >= ECONET_QDMA_NUM_CHAINS)
			q = CDM_CRSN_QSEL_Q1;

		airoha_fe_set_crsn_qsel(eth, 1, qsel[i].crsn, q);
		airoha_fe_set_crsn_qsel(eth, 2, qsel[i].crsn, q);
	}
}

static void airoha_fe_lro_rxq_enable(struct airoha_eth *eth, int qdma_id,
				     int lro_queue_index, int qid,
				     int buf_size)
{
	u32 agg_count = (airoha_is_7523(eth) || airoha_is_7552(eth)) ?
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
	if (airoha_is_7523(eth)) {
		/* EN7523 packs enable bits (24-27) and queue IDs (0-15) into
		 * REG_CDM_LRO_EN directly.
		 */
		airoha_fe_rmw(eth, REG_CDM_LRO_EN(id),
			      EN7523_LRO_EN_MASK(lro_queue_index) |
			      EN7523_LRO_RXQ_MASK(lro_queue_index),
			      EN7523_LRO_EN_MASK(lro_queue_index) |
			      __field_prep(EN7523_LRO_RXQ_MASK(lro_queue_index),
					   qid));
		return;
	}

	airoha_fe_rmw(eth, REG_CDM_LRO_RXQ(id, lro_queue_index),
		      LRO_RXQ_MASK(lro_queue_index),
		      __field_prep(LRO_RXQ_MASK(lro_queue_index), qid));
	airoha_fe_set(eth, REG_CDM_LRO_EN(id), BIT(lro_queue_index));
}

static void airoha_fe_lro_disable(struct airoha_eth *eth, int qdma_id)
{
	int i, id = qdma_id + 1;

	if (airoha_is_7523(eth)) {
		airoha_fe_clear(eth, REG_CDM_LRO_EN(id),
				EN7523_LRO_RXQ_EN_MASK |
				EN7523_LRO_ALL_RXQ_MASK);
	} else if (airoha_is_7552(eth)) {
		airoha_fe_clear(eth, REG_CDM_LRO_EN(id),
				AN7552_LRO_RXQ_EN_MASK);
		airoha_ppe_lro_flush(eth, qdma_id);
		for (i = 0; i < EN7523_AIROHA_MAX_NUM_LRO_QUEUES; i++)
			airoha_fe_clear(eth, REG_CDM_LRO_RXQ(id, i),
					LRO_RXQ_MASK(i));
	} else {
		airoha_fe_clear(eth, REG_CDM_LRO_EN(id), LRO_RXQ_EN_MASK);
		for (i = 0; i < AIROHA_MAX_NUM_LRO_QUEUES; i++)
			airoha_fe_clear(eth, REG_CDM_LRO_RXQ(id, i),
					LRO_RXQ_MASK(i));
	}

	airoha_fe_clear(eth, REG_CDM_LRO_LIMIT(id),
			CDM_LRO_AGG_NUM_MASK | CDM_LRO_AGG_SIZE_MASK);
	airoha_fe_clear(eth, REG_CDM_LRO_AGE_TIME(id),
			CDM_LRO_AGE_TIME_MASK | CDM_LRO_AGG_TIME_MASK);
}

static bool airoha_fe_lro_is_enabled(struct airoha_eth *eth, int qdma_id)
{
	u32 mask;

	if (airoha_is_7523(eth))
		mask = EN7523_LRO_RXQ_EN_MASK;
	else if (airoha_is_7552(eth))
		mask = AN7552_LRO_RXQ_EN_MASK;
	else
		mask = LRO_RXQ_EN_MASK;

	return !!(airoha_fe_rr(eth, REG_CDM_LRO_EN(qdma_id + 1)) & mask);
}

static void airoha_dev_lro_enable(struct airoha_gdm_dev *dev)
{
	struct airoha_qdma *qdma = airoha_qdma_deref(dev);
	struct airoha_eth *eth = qdma->eth;
	int qdma_id = qdma - &eth->qdma[0];
	int i, lro_queue_index = 0;

	if (airoha_fe_lro_is_enabled(eth, qdma_id))
		return;

	for (i = 0; i < eth->soc->num_rx_rings; i++) {
		struct airoha_queue *q = &qdma->q_rx[i];
		u32 size;

		if (!q->ndesc)
			continue;

		if (!airoha_qdma_is_lro_queue(q))
			continue;

		size = SKB_WITH_OVERHEAD(AIROHA_RX_LEN(q->buf_size));
		if (airoha_is_7523(eth) || airoha_is_7552(eth))
			size = min_t(u32, size,
				     EN7523_AIROHA_RXQ_LRO_MAX_AGG_SIZE);
		else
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

static void airoha_fe_pse_init(struct airoha_eth *eth)
{
	u32 reset = FE_RST_CORE_MASK;

	/* Only EN7523 and AN7552 extend the PSE pool with GDMP SRAM. */
	if (airoha_is_7523(eth) || airoha_is_7552(eth)) {
		airoha_wr(eth->gdmp_regs, 0x74, 3);
		airoha_fe_wr(eth, eth->soc->pse_fq_cfg, 0x500);
	}

	if (!airoha_is_7552(eth))
		reset |= FE_RST_GDM3_MBI_ARB_MASK | FE_RST_GDM4_MBI_ARB_MASK;
	airoha_fe_wr(eth, REG_FE_RST_GLO_CFG, reset);
	usleep_range(1000, 2000);

	/* AN7552 uses a fixed threshold and keeps silicon OQ reservations. */
	if (airoha_is_7552(eth))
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

	/* Mask PSE exception until reprobe rather than resetting a live
	 * core without coordinated DMA/PPE recovery.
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
		dev_warn_ratelimited(eth->dev, "FE interrupt status %#08x\n",
				     status);

	return IRQ_HANDLED;
}

static int airoha_fe_irq_init(struct platform_device *pdev,
			      struct airoha_eth *eth)
{
	u32 mask = eth->soc->fe_irq_mask;
	int irq, err;

	if (!mask)
		return 0;

	irq = platform_get_irq_byname_optional(pdev, "fe-error");
	if (irq == -ENXIO)
		return 0;
	if (irq < 0)
		return dev_err_probe(eth->dev, irq,
				     "failed to get FE error IRQ\n");

	if (airoha_tso_is_v2(eth))
		mask |= FE_INT_TSO_MASK;
	eth->fe_irq_mask = mask;

	err = request_irq(irq, airoha_fe_irq_handler, 0, "airoha-fe-error",
			  eth);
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

static void airoha_fe_pse_iq_init(struct airoha_eth *eth)
{
	u32 p2 = 0x10, p5 = 0x40;

	if (airoha_is_751221(eth))
		p2 = 0x20;
	else if (airoha_is_751627(eth) || airoha_is_7528(eth))
		p5 = 0x80;

	airoha_fe_rmw(eth, REG_PSE_IQ_REV1, PSE_IQ_RES1_P2_MASK,
		      FIELD_PREP(PSE_IQ_RES1_P2_MASK, p2));

	if (airoha_is_751221(eth)) {
		airoha_fe_rmw(eth, REG_PSE_IQ_REV2, PSE_IQ_RES2_P5_MASK,
			      FIELD_PREP(PSE_IQ_RES2_P5_MASK, p5));
		return;
	}

	airoha_fe_rmw(eth, REG_PSE_IQ_REV2,
		      PSE_IQ_RES2_P5_MASK | PSE_IQ_RES2_P4_MASK,
		      FIELD_PREP(PSE_IQ_RES2_P5_MASK, p5) |
		      FIELD_PREP(PSE_IQ_RES2_P4_MASK, 0x34));
}

static int airoha_fe_init(struct airoha_eth *eth)
{
	u32 vip_mask, vip_val, oam_mask, oam_val;
	int err;

	/* Keep FE error events masked until airoha_fe_irq_init(). */
	if (eth->soc->fe_irq_mask) {
		airoha_fe_wr(eth, REG_FE_INT_ENABLE, 0);
		airoha_fe_rr(eth, REG_FE_INT_ENABLE);
	}

	if (airoha_is_751627(eth) || airoha_is_7528(eth)) {
		airoha_fe_rmw(eth, REG_EN7528_PSE_FQFC_CFG,
			      EN7528_PSE_FQ_MAX_MASK,
			      FIELD_PREP(EN7528_PSE_FQ_MAX_MASK,
					 EN7528_PSE_FQ_MAX));

		err = reset_control_assert(eth->rsts[0].rstc);
		if (err)
			return err;

		usleep_range(1000, 2000);
		err = reset_control_deassert(eth->rsts[0].rstc);
		if (err)
			return err;
		usleep_range(1000, 2000);

		airoha_fe_wr(eth, REG_EN7528_FE_MISC_CFG, 0x2);
		airoha_fe_wr(eth, REG_EN7528_GDM2_TX_CHN_BUF,
			     EN7528_GDM2_TX_CHN_BUF_ENQ |
			     EN7528_GDM2_TX_CHN_BUF_DEQ);
	}

	airoha_fe_pse_iq_init(eth);

	if (airoha_is_econet(eth)) {
		airoha_fe_vip_setup(eth);
		if (airoha_is_751627(eth) || airoha_is_7528(eth) ||
		    airoha_is_7580(eth))
			airoha_fe_crsn_qsel_init(eth);
		if (airoha_is_7580(eth))
			airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM3_IDX),
				      GDM_PAD_EN_MASK | GDM_STRIP_CRC_MASK);
		return 0;
	}

	airoha_fe_maccr_init(eth);

	/* AN7552 programs its PSE before the classifier and keeps PCE disabled. */
	if (airoha_is_7552(eth))
		airoha_fe_pse_init(eth);

	/* enable FE copy engine for KA/DPI where supported */
	airoha_fe_wr(eth, REG_FE_PCE_CFG,
		     airoha_is_7552(eth) ? 0
					 : PCE_DPI_EN_MASK | PCE_KA_EN_MASK);
	/* set vip queue selection to ring 4 */
	if (airoha_is_7523(eth)) {
		vip_mask = EN7523_CDM_VIP_QSEL_MASK;
		vip_val = FIELD_PREP(EN7523_CDM_VIP_QSEL_MASK, 0x4);
	} else {
		vip_mask = CDM_VIP_QSEL_MASK;
		vip_val = FIELD_PREP(CDM_VIP_QSEL_MASK, 0x4);
	}
	airoha_fe_rmw(eth, REG_CDM_FWD_CFG(1), vip_mask, vip_val);
	airoha_fe_rmw(eth, REG_CDM_FWD_CFG(2), vip_mask, vip_val);

	/* Leave AN7552's DMA page mode and CDM OQ maps unchanged. */
	if (!airoha_is_7552(eth)) {
		/* set GDM4 source interface offset to 8 */
		if (eth->soc->max_gdm_ports >= AIROHA_GDM4_IDX)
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
			      FIELD_PREP(FE_DMA_GLO_L2_SPACE_MASK,
					 airoha_is_7523(eth) ? 3 : 2) |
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
	if (airoha_is_7581(eth))
		airoha_fe_clear(eth, REG_PSE_FC_CFG,
				EN7581_PSE_TDMA_SHARE_DIS_MASK);
	/* AN7552 retains silicon OQ reservations and the fixed share threshold. */
	if (!airoha_is_7552(eth))
		airoha_fe_pse_ports_init(eth);

	if (airoha_is_7581(eth) || airoha_is_7583(eth))
		airoha_fe_set(eth, REG_GDM_MISC_CFG,
			      GDM2_RDM_ACK_WAIT_PREF_MASK |
			      GDM2_CHN_VLD_MODE_MASK);
	if (airoha_is_7523(eth)) {
		oam_mask = EN7523_CDM_OAM_QSEL_MASK;
		oam_val = FIELD_PREP(EN7523_CDM_OAM_QSEL_MASK, 15);
	} else {
		oam_mask = CDM_OAM_QSEL_MASK;
		oam_val = FIELD_PREP(CDM_OAM_QSEL_MASK, 15);
	}
	airoha_fe_rmw(eth, REG_CDM_FWD_CFG(2), oam_mask, oam_val);

	if (airoha_is_7523(eth))
		airoha_fe_set(eth, REG_QDMA_FC_WIFI_SP,
			      WIFI_OFFLOAD_FC_EN_MASK);

	/* init fragment and assemble Force Port */
	if (airoha_is_7581(eth) || airoha_is_7583(eth)) {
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

	if (!airoha_is_7552(eth)) {
		airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM3_IDX),
			      GDM_PAD_EN_MASK);
		/* Enable split for MIB counters for GDM3 */
		airoha_fe_set(eth, REG_FE_GDM_MIB_CFG(AIROHA_GDM3_IDX),
			      FE_GDM_TX_MIB_SPLIT_EN_MASK |
			      FE_GDM_RX_MIB_SPLIT_EN_MASK);
		if (eth->soc->max_gdm_ports >= AIROHA_GDM4_IDX) {
			airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM4_IDX),
				      GDM_PAD_EN_MASK);
			airoha_fe_set(eth, REG_FE_GDM_MIB_CFG(AIROHA_GDM4_IDX),
				      FE_GDM_TX_MIB_SPLIT_EN_MASK |
				      FE_GDM_RX_MIB_SPLIT_EN_MASK);
		}
	}

	airoha_fe_crsn_qsel_init(eth);

	/* Match the EN7523 QDMA buffer layout: QDMA0 uses 2 KiB payloads and
	 * QDMA1 uses 1 KiB payloads.
	 */
	if (airoha_is_7523(eth)) {
		airoha_fe_wr(eth, REG_CDM_FAQ_CFG(1), 0x07c7);
		airoha_fe_wr(eth, REG_CDM_FAQ_THR_CFG(1), 0xc40007f0);
		airoha_fe_wr(eth, REG_CDM_FAQ_CFG(2), 0x07e7);
		airoha_fe_wr(eth, REG_CDM_FAQ_THR_CFG(2), 0xc40003f0);
	}

	/* AN7552 QDMA2 flow control uses PSE port 2, OQs 10 and 11. */
	if (airoha_is_7552(eth))
		airoha_fe_wr(eth, AN7552_QDMA2_FC_MAPPING5, 0x004b004a);

	airoha_fe_clear(eth, REG_FE_CPORT_CFG, FE_CPORT_QUEUE_XFC_MASK);
	if (airoha_is_7523(eth)) {
		airoha_fe_set(eth, REG_FE_CPORT_CFG,
			      FE_CPORT_PORT_XFC_MASK |
			      FE_CPORT_DIS_FE2GSW_CRC);
		airoha_fe_rmw(eth, REG_FE_CPORT_CFG, FE_CPORT_FE2SW_IPG,
			      FIELD_PREP(FE_CPORT_FE2SW_IPG, 2));
	} else {
		airoha_fe_set(eth, REG_FE_CPORT_CFG, FE_CPORT_PORT_XFC_MASK);
	}

	/* default aging mode for mbi unlock issue */
	if (!airoha_is_7552(eth))
		airoha_fe_rmw(eth, REG_GDM_CHN_RLS(2),
			      MBI_RX_AGE_SEL_MASK | MBI_TX_AGE_SEL_MASK,
			      FIELD_PREP(MBI_RX_AGE_SEL_MASK, 3) |
			      FIELD_PREP(MBI_TX_AGE_SEL_MASK, 3));

	/* disable IFC by default */
	airoha_fe_clear(eth, REG_FE_CSR_IFC_CFG, FE_IFC_EN_MASK);

	/* enable sp_tag generation */
	if (airoha_is_7523(eth))
		airoha_fe_set(eth, GDM1_BASE_STAG_EN,
			      CPORT_TX_STAG_EN | CPORT_RX_STAG_EN |
			      GDM1_RX_LAN_SPORT);

	if (airoha_is_7552(eth)) {
		airoha_set_gdm_port_fwd_cfg(eth,
					    REG_GDM_FWD_CFG(AIROHA_GDM1_IDX),
					    FE_PSE_PORT_CDM1);
		airoha_set_gdm_port_fwd_cfg(eth,
					    REG_GDM_FWD_CFG(AIROHA_GDM2_IDX),
					    FE_PSE_PORT_DROP);
		return 0;
	}

	/* enable 1:N vlan action, init vlan table */
	airoha_fe_set(eth, REG_MC_VLAN_EN, MC_VLAN_EN_MASK);

	return airoha_fe_mc_vlan_clear(eth);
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

		offset += AIROHA_RX_HEADROOM;
		e->buf = page_address(page) + offset;
		e->dma_addr = page_pool_get_dma_addr(page) + offset;
		e->dma_len = SKB_WITH_OVERHEAD(AIROHA_RX_LEN(q->buf_size));

		WRITE_ONCE(desc->tcp_ts_reply, 0);
		val = FIELD_PREP(QDMA_DESC_LEN_MASK, e->dma_len);
		WRITE_ONCE(desc->ctrl, cpu_to_le32(val));
		WRITE_ONCE(desc->addr, cpu_to_le32(e->dma_addr));
		val = FIELD_PREP(QDMA_DESC_NEXT_ID_MASK, q->head);
		WRITE_ONCE(desc->data, cpu_to_le32(val));
		WRITE_ONCE(desc->msg0, 0);
		WRITE_ONCE(desc->msg1, 0);
		WRITE_ONCE(desc->msg2, 0);
		WRITE_ONCE(desc->msg3, 0);
	}

	if (nframes)
		airoha_qdma_rmw(qdma, REG_RX_CPU_IDX(qid),
				RX_RING_CPU_IDX_MASK,
				FIELD_PREP(RX_RING_CPU_IDX_MASK, q->head));

	return nframes;
}

static struct airoha_gdm_dev *
airoha_qdma_get_gdm_dev(struct airoha_eth *eth, struct airoha_qdma_desc *desc)
{
	struct airoha_gdm_port *port;
	u16 p, d;

	if (eth->soc->ops.get_dev_from_sport(desc, &p, &d))
		return ERR_PTR(-ENODEV);

	if (p >= ARRAY_SIZE(eth->ports))
		return ERR_PTR(-ENODEV);

	port = eth->ports[p];
	if (!port)
		return ERR_PTR(-ENODEV);

	if (d >= ARRAY_SIZE(port->devs))
		return ERR_PTR(-ENODEV);

	return port->devs[d] ? port->devs[d] : ERR_PTR(-ENODEV);
}

static u32 airoha_qdma_get_rx_sport(struct airoha_eth *eth,
				    struct airoha_qdma_desc *desc)
{
	u32 msg1 = le32_to_cpu(READ_ONCE(desc->msg1));

	if (airoha_is_7523(eth) || airoha_is_7580(eth))
		return FIELD_GET(EN7523_QDMA_ETH_RXMSG_SPORT_MASK, msg1);

	return FIELD_GET(QDMA_ETH_RXMSG_SPORT_MASK, msg1);
}

static struct airoha_gdm_dev *
airoha_qdma_get_rx_gdm_dev(struct airoha_qdma *qdma,
			   struct airoha_qdma_desc *desc)
{
	struct airoha_eth *eth = qdma->eth;
	struct airoha_gdm_port *port;

	if (!airoha_is_7523(eth) || qdma->id ||
	    airoha_qdma_get_rx_sport(eth, desc) != FE_PSE_PORT_CDM1 ||
	    !airoha_whnat_active())
		return airoha_qdma_get_gdm_dev(eth, desc);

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

	if (airoha_is_7523(q->qdma->eth)) {
		ipv4 = FIELD_GET(EN7523_QDMA_ETH_RXMSG_IP4_MASK, msg1);
		ipv6 = FIELD_GET(EN7523_QDMA_ETH_RXMSG_IP6_MASK, msg1);
	} else {
		ipv4 = FIELD_GET(QDMA_ETH_RXMSG_IP4_MASK, msg1);
		ipv6 = FIELD_GET(QDMA_ETH_RXMSG_IP6_MASK, msg1);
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

static bool airoha_qdma_foe_entry_is_valid(struct airoha_eth *eth, u32 hash)
{
	return (airoha_is_7523(eth) || airoha_is_7580(eth)) ?
	       hash != EN7523_AIROHA_RXD4_FOE_ENTRY_INVALID :
	       hash != AIROHA_RXD4_FOE_ENTRY;
}

static struct airoha_qdma_desc *
airoha_qdma_rx_frame_desc(struct airoha_queue *q,
			  struct airoha_qdma_desc *desc,
			  struct airoha_qdma_desc *frame_desc)
{
	if (!airoha_is_7580(q->qdma->eth))
		return desc;

	/* Continuation descriptors can carry a different SPORT and tag.
	 * Save the first descriptor's metadata across polls and refills.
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

static bool airoha_qdma_should_check_ppe_skb(struct airoha_eth *eth,
					     u32 reason)
{
	if (reason == PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED)
		return true;

	if (!airoha_is_7523(eth) && !airoha_is_7552(eth))
		return false;

	return reason == AIROHA_PPE_CPU_REASON_HIT_UNBIND ||
	       reason == AIROHA_PPE_CPU_REASON_FOE_UNHIT;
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
		u32 hash, reason, msg1, desc_ctrl;
		struct airoha_gdm_dev *dev;
		struct net_device *netdev;
		int data_len, len;
		struct page *page;

		desc_ctrl = le32_to_cpu(READ_ONCE(desc->ctrl));
		if (!(desc_ctrl & QDMA_DESC_DONE_MASK))
			break;

		dma_rmb();

		q->tail = (q->tail + 1) % q->ndesc;
		q->queued--;

		dma_sync_single_for_cpu(eth->dev, e->dma_addr, e->dma_len,
					dir);

		page = virt_to_head_page(e->buf);
		len = FIELD_GET(QDMA_DESC_LEN_MASK, desc_ctrl);
		data_len = q->skb ? AIROHA_RX_LEN(q->buf_size) : e->dma_len;
		if (!len || data_len < len)
			goto free_frag;

		desc = airoha_qdma_rx_frame_desc(q, desc, &frame_desc);
		dev = airoha_qdma_get_rx_gdm_dev(q->qdma, desc);
		if (IS_ERR(dev))
			goto free_frag;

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
			q->skb->ip_summed = CHECKSUM_UNNECESSARY;
			skb_record_rx_queue(q->skb, qid);

			if (airoha_qdma_lro_rx_skb(q, desc, msg1, len)) {
				dev_core_stats_rx_dropped_inc(netdev);
				dev_kfree_skb(q->skb);
				q->skb = NULL;
				continue;
			}

			q->skb->protocol = eth_type_trans(q->skb, netdev);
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

		if (netdev_uses_dsa(netdev)) {
			struct airoha_gdm_port *port = dev->port;
			u32 msg0 = le32_to_cpu(READ_ONCE(desc->msg0));
			u32 sptag;

			/* PPE module requires untagged packets to work
			 * properly and it provides DSA port index via the
			 * DMA descriptor. Report DSA tag to the DSA stack
			 * via skb dst info.
			 */
			if (airoha_is_7580(eth)) {
				u32 sport = FIELD_GET(EN7523_QDMA_ETH_RXMSG_SPORT_MASK,
						      msg1);

				sptag = FIELD_GET(EN7580_QDMA_ETH_RXMSG_SPTAG,
						  msg0);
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

		if (airoha_is_7523(eth) || airoha_is_7580(eth)) {
			hash = FIELD_GET(EN7523_QDMA_ETH_RXMSG_PPE_ENTRY_MASK,
					 msg1);
			reason = FIELD_GET(EN7523_QDMA_ETH_RXMSG_CRSN_MASK,
					   msg1);
		} else {
			hash = FIELD_GET(AIROHA_RXD4_FOE_ENTRY, msg1);
			reason = FIELD_GET(AIROHA_RXD4_PPE_CPU_REASON, msg1);
		}

		if (airoha_qdma_foe_entry_is_valid(eth, hash)) {
			if (airoha_is_7552(eth) &&
			    reason == PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED)
				airoha_ppe_check_lro(q->qdma, q->skb, hash);

			skb_set_hash(q->skb, jhash_1word(hash, 0),
				     PKT_HASH_TYPE_L4);
		}

		if (airoha_whnat_active()) {
			bool consumed;

			skb_push(q->skb, ETH_HLEN);
			consumed = airoha_whnat_rx(q->skb, &q->napi,
						   q->qdma->id,
						   airoha_qdma_get_rx_sport(eth,
									    desc),
						   reason, hash, NULL);
			if (consumed) {
				q->skb = NULL;
				done++;
				continue;
			}
			skb_pull(q->skb, ETH_HLEN);
		}

		if (airoha_qdma_foe_entry_is_valid(eth, hash) &&
		    airoha_qdma_should_check_ppe_skb(eth, reason))
			airoha_ppe_check_skb(&eth->ppe->dev, q->skb,
					     hash, false);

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

		for (i = 0; i < qdma->eth->soc->num_irq_banks; i++) {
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
		((airoha_is_7523(eth) || airoha_is_7552(eth)) ?
		 EN7523_AIROHA_LRO_PAGE_ORDER :
		 AIROHA_LRO_PAGE_ORDER) : 0;
	pp_params.max_len = PAGE_SIZE << pp_params.order;

	q->page_pool = page_pool_create(&pp_params);
	if (IS_ERR(q->page_pool)) {
		int err = PTR_ERR(q->page_pool);

		q->page_pool = NULL;
		return err;
	}

	if (lro_q && airoha_is_7523(eth))
		q->buf_size = SKB_HEAD_ALIGN(EN7523_AIROHA_RXQ_LRO_MAX_AGG_SIZE +
					     AIROHA_RX_HEADROOM);
	else if (lro_q && airoha_is_7552(eth))
		q->buf_size = SKB_HEAD_ALIGN(EN7523_AIROHA_RXQ_LRO_MAX_AGG_SIZE +
					     AIROHA_RX_HEADROOM +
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
	if (lro_q || (!airoha_is_7552(eth) && qid == 15))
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

static int airoha_qdma_init_rx(struct airoha_qdma *qdma)
{
	int i;

	for (i = 0; i < qdma->eth->soc->num_rx_rings; i++) {
		int err;

		if (!(RX_DONE_INT_MASK & BIT(i))) {
			/* rx-queue not binded to irq */
			continue;
		}

		err = airoha_qdma_init_rx_queue(&qdma->q_rx[i], qdma,
						RX_DSCP_NUM(i));
		if (err)
			return err;
	}

	return 0;
}

static void airoha_qdma_wake_netdev_txqs(struct airoha_queue *q)
{
	struct airoha_qdma *qdma = q->qdma;
	struct airoha_eth *eth = qdma->eth;
	int i, qid = q - &qdma->q_tx[0];

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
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

static void airoha_unmap_xmit_buf(struct airoha_eth *eth,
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
		u32 qid, val = irq_q->q[head];
		struct airoha_qdma_desc *desc;
		struct airoha_queue_entry *e;
		struct airoha_queue *q;
		u32 index, desc_ctrl;
		struct sk_buff *skb;

		if (val == 0xff)
			break;

		irq_q->q[head] = 0xff; /* mark as done */
		head = (head + 1) % irq_q->size;
		irq_queued--;
		done++;

		qid = FIELD_GET(IRQ_RING_IDX_MASK, val);
		if (qid >= eth->soc->num_tx_rings)
			continue;

		q = &qdma->q_tx[qid];
		if (!q->ndesc)
			continue;

		index = FIELD_GET(IRQ_DESC_IDX_MASK, val);
		if (index >= q->ndesc)
			continue;

		spin_lock_bh(&q->lock);

		if (!q->queued)
			goto unlock;

		desc = &q->desc[index];
		desc_ctrl = le32_to_cpu(desc->ctrl);

		if (!(desc_ctrl & QDMA_DESC_DONE_MASK) &&
		    !(desc_ctrl & QDMA_DESC_DROP_MASK))
			goto unlock;

		e = &q->entry[index];
		skb = e->skb;
		e->skb = NULL;

		airoha_unmap_xmit_buf(eth, e);
		list_add_tail(&e->list, &q->tx_list);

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

unlock:
		spin_unlock_bh(&q->lock);
	}

	if (done) {
		int i, len = done >> 7;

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
	if (!airoha_is_7523(eth))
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
	struct airoha_eth *eth = qdma->eth;
	dma_addr_t dma_addr;

	irq_q->q = dmam_alloc_coherent(eth->dev, size * sizeof(u32),
				       &dma_addr, GFP_KERNEL);
	if (!irq_q->q)
		return -ENOMEM;

	memset(irq_q->q, 0xff, size * sizeof(u32));
	irq_q->size = size;
	irq_q->qdma = qdma;

	netif_napi_add_tx(eth->napi_dev, &irq_q->napi,
			  airoha_qdma_tx_napi_poll);

	airoha_qdma_wr(qdma, REG_TX_IRQ_BASE(id), dma_addr);
	airoha_qdma_rmw(qdma, REG_TX_IRQ_CFG(id), TX_IRQ_DEPTH_MASK,
			FIELD_PREP(TX_IRQ_DEPTH_MASK, size));
	airoha_qdma_rmw(qdma, REG_TX_IRQ_CFG(id), TX_IRQ_THR_MASK,
			FIELD_PREP(TX_IRQ_THR_MASK, 1));

	return 0;
}

static int airoha_qdma_init_tx(struct airoha_qdma *qdma)
{
	int i, err;

	for (i = 0; i < ARRAY_SIZE(qdma->q_tx_irq); i++) {
		err = airoha_qdma_tx_irq_init(&qdma->q_tx_irq[i], qdma,
					      IRQ_QUEUE_LEN(i));
		if (err)
			return err;
	}

	for (i = 0; i < qdma->eth->soc->num_tx_rings; i++) {
		err = airoha_qdma_init_tx_queue(&qdma->q_tx[i], qdma,
						TX_DSCP_NUM);
		if (err)
			return err;
	}

	return 0;
}

static void airoha_qdma_tx_cleanup(struct airoha_qdma *qdma)
{
	u32 status;
	int i;

	airoha_qdma_clear(qdma, REG_QDMA_GLOBAL_CFG,
			  GLOBAL_CFG_TX_DMA_EN_MASK);
	if (read_poll_timeout(airoha_qdma_rr, status,
			      !(status & GLOBAL_CFG_TX_DMA_BUSY_MASK),
			      USEC_PER_MSEC, 50 * USEC_PER_MSEC, true,
			      qdma, REG_QDMA_GLOBAL_CFG))
		dev_warn(qdma->eth->dev, "QDMA TX DMA busy timeout\n");

	for (i = 0; i < qdma->eth->soc->num_tx_rings; i++) {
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

			airoha_unmap_xmit_buf(qdma->eth, e);
			list_add_tail(&e->list, &q->tx_list);

			WRITE_ONCE(desc->ctrl, 0);
			WRITE_ONCE(desc->addr, 0);
			WRITE_ONCE(desc->data, 0);
			WRITE_ONCE(desc->msg0, 0);
			WRITE_ONCE(desc->msg1, 0);
			WRITE_ONCE(desc->msg2, 0);

			if (skb) {
				if (skb->dev) {
					struct netdev_queue *txq;

					txq = skb_get_tx_queue(skb->dev, skb);
					netdev_tx_completed_queue(txq, 1,
								  skb->len);
				} else {
					airoha_whnat_complete();
				}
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

static int airoha_qdma_init_hfwd_queues(struct airoha_qdma *qdma)
{
	int size, index, num_desc = HW_DSCP_NUM;
	struct airoha_eth *eth = qdma->eth;
	int id = qdma - &eth->qdma[0];
	u32 status, buf_size;
	dma_addr_t dma_addr;
	const char *name;

	name = devm_kasprintf(eth->dev, GFP_KERNEL, "qdma%d-buf", id);
	if (!name)
		return -ENOMEM;

	buf_size = id ? AIROHA_MAX_PACKET_SIZE / 2 : AIROHA_MAX_PACKET_SIZE;
	index = of_property_match_string(eth->dev->of_node,
					 "memory-region-names", name);
	if (index >= 0) {
		struct reserved_mem *rmem;
		struct device_node *np;

		/* Consume reserved memory for hw forwarding buffers queue if
		 * available in the DTS
		 */
		np = of_parse_phandle(eth->dev->of_node, "memory-region",
				      index);
		if (!np)
			return -ENODEV;

		rmem = of_reserved_mem_lookup(np);
		of_node_put(np);
		if (!rmem)
			return -ENODEV;

		dma_addr = rmem->base;
		/* Compute the number of hw descriptors according to the
		 * reserved memory size and the payload buffer size
		 */
		num_desc = div_u64(rmem->size, buf_size);
	} else {
		size = buf_size * num_desc;
		if (!dmam_alloc_coherent(eth->dev, size, &dma_addr,
					 GFP_KERNEL))
			return -ENOMEM;
	}

	airoha_qdma_wr(qdma, REG_FWD_BUF_BASE, dma_addr);

	size = num_desc * sizeof(struct airoha_qdma_fwd_desc);
	if (!dmam_alloc_coherent(eth->dev, size, &dma_addr, GFP_KERNEL))
		return -ENOMEM;

	airoha_qdma_wr(qdma, REG_FWD_DSCP_BASE, dma_addr);
	/* QDMA0: 2KB. QDMA1: 1KB */
	airoha_qdma_rmw(qdma, REG_HW_FWD_DSCP_CFG,
			HW_FWD_DSCP_PAYLOAD_SIZE_MASK,
			FIELD_PREP(HW_FWD_DSCP_PAYLOAD_SIZE_MASK, !!id));
	airoha_qdma_rmw(qdma, REG_FWD_DSCP_LOW_THR, FWD_DSCP_LOW_THR_MASK,
			FIELD_PREP(FWD_DSCP_LOW_THR_MASK, 128));
	/* AN7552 runs the QDMA link manager in DRAM mode. */
	airoha_qdma_rmw(qdma, REG_LMGR_INIT_CFG,
			LMGR_INIT_START | LMGR_SRAM_MODE_MASK |
			HW_FWD_DESC_NUM_MASK,
			FIELD_PREP(HW_FWD_DESC_NUM_MASK, num_desc) |
			LMGR_INIT_START |
			(airoha_is_7552(eth) ? 0 : LMGR_SRAM_MODE_MASK));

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

	airoha_qdma_clear(qdma, REG_PSE_BUF_USAGE_CFG,
			  PSE_BUF_ESTIMATE_EN_MASK);

	meter_cfg = EGRESS_RATE_METER_EN_MASK |
		    EGRESS_RATE_METER_EQ_RATE_EN_MASK;
	/* 2047us x 31 = 63.457ms */
	meter_window = 0x1f;
	meter_timeslice = 0x7ff;

	/* EN7523 uses a shorter sampling interval on QDMA WAN and leaves
	 * equal-rate mode disabled there.
	 */
	if (airoha_is_7523(eth) && id == 1) {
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

static int airoha_qdma_hw_init(struct airoha_qdma *qdma)
{
	bool compact_irq = airoha_qdma_irq_reg_count(qdma) == 2;
	struct airoha_eth *eth = qdma->eth;
	int i;

	if (compact_irq) {
		for (i = 0; i < airoha_qdma_irq_reg_count(qdma); i++)
			airoha_qdma_wr(qdma, REG_INT_STATUS(i), 0xffffffff);
	}

	for (i = 0; i < eth->soc->num_irq_banks; i++) {
		u32 rx_mask = airoha_qdma_rx_irq_mask(qdma, i);

		/* clear pending irqs */
		if (!compact_irq)
			airoha_qdma_wr(qdma, REG_INT_STATUS(i), 0xffffffff);
		/* setup rx irqs */
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX0,
				       INT_RX0_MASK(rx_mask));
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX1,
				       INT_RX1_MASK(rx_mask));
		if (compact_irq)
			continue;

		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX2,
				       INT_RX2_MASK(rx_mask));
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX3,
				       INT_RX3_MASK(rx_mask));
	}
	/* setup tx irqs; TX IRQ queue 1 stays with the NPU on EN7523 QDMA0 */
	if (airoha_is_7523(eth) && qdma == &eth->qdma[0])
		airoha_qdma_irq_enable(&qdma->irq_banks[0], QDMA_INT_REG_IDX0,
				       TX_COHERENT_LOW_INT_MASK |
				       TX_DONE_INT_MASK(0));
	else
		airoha_qdma_irq_enable(&qdma->irq_banks[0], QDMA_INT_REG_IDX0,
				       TX_COHERENT_LOW_INT_MASK | INT_TX_MASK);
	if (!compact_irq)
		airoha_qdma_irq_enable(&qdma->irq_banks[0], QDMA_INT_REG_IDX4,
				       TX_COHERENT_HIGH_INT_MASK);

	if (airoha_is_7523(eth)) {
		airoha_qdma_wr(qdma, 0x30, 0x7c000000);
		airoha_qdma_wr(qdma, 0x34, 0x7c007c00);
		airoha_qdma_wr(qdma, 0x38, 0x00200000);
		airoha_qdma_wr(qdma, 0x3c, 0x00200020);
		airoha_qdma_wr(qdma, 0x40, 0x00000030);
		airoha_qdma_wr(qdma, 0x6c, 0x00000000);
	}

	/* setup irq binding */
	for (i = 0; i < eth->soc->num_tx_rings; i++) {
		if (!qdma->q_tx[i].ndesc)
			continue;

		if (TX_RING_IRQ_BLOCKING_MAP_MASK & BIT(i))
			airoha_qdma_set(qdma, REG_TX_RING_BLOCKING(i),
					TX_RING_IRQ_BLOCKING_CFG_MASK);
		else
			airoha_qdma_clear(qdma, REG_TX_RING_BLOCKING(i),
					  TX_RING_IRQ_BLOCKING_CFG_MASK);

		if (airoha_is_7523(eth)) {
			if (!i)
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
	for (i = 0; i < eth->soc->num_rx_rings; i++) {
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
	u32 intr[ARRAY_SIZE(irq_bank->irqmask)] = {};
	u32 rx_intr_mask = 0, rx_intr1, rx_intr2;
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

	for (i = 0; rx_intr_mask && i < qdma->eth->soc->num_rx_rings; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		if (rx_intr_mask & BIT(i))
			napi_schedule(&qdma->q_rx[i].napi);
	}

	if (intr[0] & INT_TX_MASK) {
		for (i = 0; i < ARRAY_SIZE(qdma->q_tx_irq); i++) {
			if (!(intr[0] & TX_DONE_INT_MASK(i)))
				continue;

			airoha_qdma_irq_disable(irq_bank, QDMA_INT_REG_IDX0,
						TX_DONE_INT_MASK(i));
			napi_schedule(&qdma->q_tx_irq[i].napi);
		}
	}

	return IRQ_HANDLED;
}

static int airoha_qdma_init_irq_banks(struct platform_device *pdev,
				      struct airoha_qdma *qdma)
{
	struct airoha_eth *eth = qdma->eth;
	int i, id = qdma - &eth->qdma[0];

	for (i = 0; i < eth->soc->num_irq_banks; i++) {
		struct airoha_irq_bank *irq_bank = &qdma->irq_banks[i];
		int err, irq_index = 4 * id + i;
		const char *name;

		spin_lock_init(&irq_bank->irq_lock);
		irq_bank->qdma = qdma;

		if (airoha_is_7552(eth) || airoha_is_7580(eth)) {
			char irq_name[16];
			int j;

			snprintf(irq_name, sizeof(irq_name), "%s%d",
				 id ? "wan" : "lan", i);
			irq_bank->irq = platform_get_irq_byname(pdev, irq_name);
			for (j = 0; j < airoha_qdma_irq_reg_count(qdma); j++)
				airoha_qdma_wr(qdma, REG_INT_ENABLE(i, j), 0);
		} else {
			irq_bank->irq = platform_get_irq(pdev, irq_index);
		}
		if (irq_bank->irq < 0)
			return irq_bank->irq;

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

static unsigned int airoha_qdma_num_channels(struct airoha_eth *eth, int id)
{
	if (!airoha_has_legacy_qdma(eth))
		return AIROHA_NUM_QOS_CHANNELS;

	if (airoha_is_751221(eth) && !id)
		return 8;

	return ECONET_NUM_CHANNELS;
}

static int econet_qdma_rx_ndesc(struct airoha_qdma *qdma, int ring)
{
	if (airoha_is_751221(qdma->eth)) {
		if (qdma->id)
			return ring ? 256 : 512;

		return ring ? 512 : 128;
	}

	return 128;
}

static int econet_qdma_tx_ndesc(struct airoha_qdma *qdma, int ring)
{
	if (airoha_is_751221(qdma->eth) && qdma->id && !ring)
		return 1024;

	return 128;
}

static int econet_qdma_irq_queue_len(struct airoha_qdma *qdma)
{
	return airoha_is_751221(qdma->eth) ? 2048 : 256;
}

static int econet_qdma_irq_threshold(struct airoha_qdma *qdma)
{
	return airoha_is_751221(qdma->eth) ? 16 : 1;
}

static int econet_qdma_fwd_ndesc(struct airoha_qdma *qdma)
{
	if (airoha_is_751221(qdma->eth))
		return qdma->id ? 4096 : 1024;

	return 256;
}

static int econet_qdma_fwd_threshold(struct airoha_qdma *qdma)
{
	if (airoha_is_751221(qdma->eth))
		return qdma->id ? 256 : 128;

	return 32;
}

static int airoha_qdma_get_fwd_mem(struct airoha_eth *eth, int id)
{
	struct device_node *node = eth->dev->of_node, *np;
	const char *name = id ? "qdma1-buf" : "qdma0-buf";
	struct reserved_mem *rmem;
	int index;

	index = of_property_match_string(node, "memory-region-names", name);
	if (index < 0) {
		if (!airoha_has_legacy_qdma(eth))
			return 0;

		return dev_err_probe(eth->dev, -EINVAL,
				     "missing %s memory-region\n", name);
	}

	np = of_parse_phandle(node, "memory-region", index);
	if (!np)
		return dev_err_probe(eth->dev, -EINVAL,
				     "invalid %s phandle\n", name);

	rmem = of_reserved_mem_lookup(np);
	if (airoha_has_legacy_qdma(eth) && !of_property_read_bool(np, "no-map"))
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

static int econet_qdma_alloc_fwd_buf(struct airoha_qdma *qdma,
				     dma_addr_t *dma_addr, int *num_desc)
{
	unsigned int buf_size = AIROHA_MAX_PACKET_SIZE;
	unsigned int max_desc = FIELD_MAX(ECONET_HWF_CFG1_FWD_DESC_N_MASK);
	int profile_ndesc = econet_qdma_fwd_ndesc(qdma);
	struct reserved_mem *rmem = qdma->fwd_mem;
	struct device *dev = qdma->eth->dev;
	u64 count;

	if (!rmem)
		return -EINVAL;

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

	qdma->fwd_buf_size = buf_size;
	qdma->num_fwd_descs = *num_desc;

	return 0;
}

static struct airoha_gdm_dev *
econet_qdma_get_gdm_dev(struct airoha_eth *eth, u32 sport)
{
	struct airoha_gdm_port *port;
	u16 p, d;

	if (!eth->soc->ops.get_dev_from_legacy_sport ||
	    eth->soc->ops.get_dev_from_legacy_sport(eth, sport, &p, &d))
		return ERR_PTR(-ENODEV);

	if (p >= eth->soc->max_gdm_ports)
		return ERR_PTR(-ENODEV);

	port = eth->ports[p];
	if (!port || d >= ARRAY_SIZE(port->devs) || !port->devs[d])
		return ERR_PTR(-ENODEV);

	return port->devs[d];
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
	struct airoha_qdma *qdma = q->qdma;
	int headroom = econet_rx_headroom(qdma);
	int chain = q - &qdma->q_rx[0];
	u32 ndesc = q->ndesc;
	u32 cpu_i = (q->legacy_cpu_i + 1) % ndesc;

	for (; cpu_i != end_i; cpu_i = (cpu_i + 1) % ndesc) {
		struct airoha_queue_entry *e = &q->entry[cpu_i];
		struct econet_qdma_desc *pdesc = &q->legacy_desc[cpu_i];
		struct page *page;
		u16 pkt_len;
		int offset, i;

		page = page_pool_dev_alloc_frag(q->page_pool, &offset,
						q->buf_size);
		if (!page)
			break;

		WARN_ON_ONCE(e->dma_addr);
		e->buf = page_address(page) + offset;
		e->dma_addr = page_pool_get_dma_addr(page) + offset + headroom;
		pkt_len = SKB_WITH_OVERHEAD(q->buf_size) - headroom;
		e->dma_len = pkt_len;

		WRITE_ONCE(pdesc->info,
			   FIELD_PREP(ECONET_DESC_INFO_PKT_LEN_MASK, pkt_len));
		WRITE_ONCE(pdesc->pkt_addr, lower_32_bits(e->dma_addr));
		for (i = 0; i < ARRAY_SIZE(pdesc->msg); i++)
			WRITE_ONCE(pdesc->msg[i], 0);
	}

	cpu_i = (cpu_i + ndesc - 1) % ndesc;
	q->legacy_cpu_i = cpu_i;
	/* Publish every refilled descriptor before returning ownership to DMA. */
	dma_wmb();
	airoha_qdma_wr(qdma, REG_ECONET_RX_CPUI(chain), cpu_i);
}

static void econet_qdma_rx_process_one(struct airoha_queue *q, u32 cpu_i,
				       enum dma_data_direction dir,
				       struct airoha_whnat_batch *batch)
{
	struct airoha_queue_entry *e = &q->entry[cpu_i];
	struct airoha_eth *eth = q->qdma->eth;
	int headroom = econet_rx_headroom(q->qdma);
	struct airoha_gdm_dev *dev;
	struct net_device *netdev;
	struct econet_qdma_desc desc;
	struct sk_buff *skb;
	struct page *page;
	u8 sport, reason;
	u32 hash, erx;
	int len;

	memcpy(&desc, &q->legacy_desc[cpu_i], sizeof(desc));
	dma_sync_single_for_cpu(eth->dev, e->dma_addr, e->dma_len, dir);
	e->dma_addr = 0;
	WRITE_ONCE(q->legacy_desc[cpu_i].pkt_addr, 0);

	len = FIELD_GET(ECONET_DESC_INFO_PKT_LEN_MASK, desc.info);
	if (!len || len > SKB_WITH_OVERHEAD(q->buf_size) - headroom)
		goto return_page;

	if (WARN_ON_ONCE(desc.info & ECONET_DESC_INFO_NLS))
		goto return_page;

	skb = napi_build_skb(e->buf, q->buf_size);
	if (!skb)
		goto return_page;

	skb_reserve(skb, headroom);
	__skb_put(skb, len);
	skb_mark_for_recycle(skb);
	skb->ip_summed = CHECKSUM_NONE;

	erx = desc.msg[1];
	hash = FIELD_GET(ECONET_ERX_PPE_ENTRY_MASK, erx);
	reason = FIELD_GET(ECONET_ERX_CRSN_MASK, erx);

	/* The PPE has already forwarded the original packet. Do not pass its
	 * duplicate keepalive copy up the stack.
	 */
	if (eth->soc->foe_format == AIROHA_FOE_FORMAT_V1 &&
	    reason == AIROHA_PPE_CPU_REASON_KEEPALIVE_DUP_OLD_HDR) {
		airoha_ppe_check_skb_reason(eth->ppe, skb, hash, reason);
		dev_kfree_skb(skb);
		return;
	}

	skb_set_hash(skb, jhash_1word(hash, 0), PKT_HASH_TYPE_L4);
	airoha_ppe_check_skb_reason(eth->ppe, skb, hash, reason);

	if (airoha_is_751627(eth) || airoha_is_7528(eth))
		sport = FIELD_GET(EN7528_ERX_SPORT_MASK, erx);
	else
		sport = FIELD_GET(ECONET_ERX_SPORT_MASK, erx);

	if (airoha_whnat_rx(skb, &q->napi, q->qdma->id, sport, reason, hash,
			    batch))
		return;

	dev = econet_qdma_get_gdm_dev(eth, sport);
	if (IS_ERR(dev)) {
		dev_kfree_skb(skb);
		return;
	}

	netdev = netdev_from_priv(dev);
	skb->dev = netdev;
	skb->protocol = eth_type_trans(skb, netdev);

	if ((netdev->features & NETIF_F_RXCSUM) &&
	    sport != ECONET_FPORT_QDMA0_CPU &&
	    sport != ECONET_FPORT_QDMA1_CPU &&
	    (erx & (ECONET_ERX_IP4 | ECONET_ERX_IP6)) &&
	    !(erx & (ECONET_ERX_IP4F | ECONET_ERX_L4F)))
		skb->ip_summed = CHECKSUM_UNNECESSARY;

	napi_gro_receive(&q->napi, skb);
	return;

return_page:
	page = virt_to_head_page(e->buf);
	page_pool_put_full_page(q->page_pool, page, false);
}

static int econet_qdma_rx_process(struct airoha_queue *q, int budget,
				  struct airoha_whnat_batch *batch)
{
	enum dma_data_direction dir = page_pool_get_dma_dir(q->page_pool);
	struct airoha_qdma *qdma = q->qdma;
	int chain = q - &qdma->q_rx[0];
	u32 hardware_i = airoha_qdma_rr(qdma, REG_ECONET_RX_HWI(chain));
	int ndesc = q->ndesc;
	u32 cpu_i;
	int done;

	/* Pair with hardware descriptor writes preceding RX_HWI advance. */
	dma_rmb();

	cpu_i = q->legacy_next_i;
	for (done = 0; done < budget && cpu_i != hardware_i; done++) {
		econet_qdma_rx_process_one(q, cpu_i, dir, batch);
		cpu_i = (cpu_i + 1) % ndesc;
	}

	WRITE_ONCE(q->legacy_next_i, cpu_i);
	econet_fill_rx_queue(q, cpu_i);

	return done;
}

static void __iomem *econet_irq_status_reg(struct airoha_qdma *qdma,
					   int bank, int reg)
{
	if (bank >= qdma->eth->soc->num_irq_banks ||
	    reg >= ECONET_QDMA_IRQ_REGS)
		return NULL;

	if (reg == 0)
		return qdma->regs + REG_ECONET_INT_STATUS;

	if (!airoha_is_751627(qdma->eth) && !airoha_is_7528(qdma->eth))
		return NULL;

	return qdma->regs + (reg == 1 ? EN7516_QDMA_INT_STATUS1_OFFSET :
					EN7516_QDMA_INT_STATUS2_OFFSET);
}

static void __iomem *econet_irq_enable_reg(struct airoha_qdma *qdma,
					   int bank, int reg)
{
	if (bank >= qdma->eth->soc->num_irq_banks ||
	    reg >= ECONET_QDMA_IRQ_REGS)
		return NULL;

	if (!airoha_is_751627(qdma->eth) && !airoha_is_7528(qdma->eth))
		return bank == 0 && reg == 0 ?
		       qdma->regs + REG_ECONET_INT_ENABLE : NULL;

	if (bank == 0 && reg == 0)
		return qdma->regs + REG_ECONET_INT_ENABLE;

	return qdma->regs + EN7516_QDMA_INT_ENABLE_BASE +
	       bank * EN7516_QDMA_INT_ENABLE_STRIDE + reg * sizeof(u32);
}

static void econet_qdma_set_irqmask(struct airoha_qdma *qdma, int bank,
				    int reg, u32 clear, u32 set)
{
	struct airoha_irq_bank *irq;
	unsigned long flags;

	if (WARN_ON_ONCE(bank >= qdma->eth->soc->num_irq_banks ||
			 reg >= ECONET_QDMA_IRQ_REGS))
		return;

	irq = &qdma->irq_banks[bank];
	spin_lock_irqsave(&irq->irq_lock, flags);

	irq->irqmask[reg] &= ~clear;
	irq->irqmask[reg] |= set;
	if (!WARN_ON_ONCE(!irq->mask_reg[reg])) {
		writel(irq->irqmask[reg], irq->mask_reg[reg]);
		readl(irq->mask_reg[reg]);
	}

	spin_unlock_irqrestore(&irq->irq_lock, flags);
}

static int econet_qdma_rx_napi_poll(struct napi_struct *napi, int budget)
{
	struct airoha_queue *q = container_of(napi, struct airoha_queue, napi);
	struct airoha_whnat_batch batch, *pending = NULL;
	struct airoha_qdma *qdma = q->qdma;
	int chain = q - &qdma->q_rx[0];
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

	/* Keep polling if refill fell short of a full ring. */
	if (q->legacy_next_i != (q->legacy_cpu_i + 1) % q->ndesc)
		return budget;

	if (done < budget && napi_complete(napi))
		econet_qdma_set_irqmask(qdma, 0, 0, 0,
					ECONET_INT_RX_DONE(chain));

	return done;
}

static irqreturn_t econet_irq_handler(int irq_num, void *dev_instance)
{
	struct airoha_irq_bank *irq = dev_instance;
	struct airoha_qdma *qdma = irq->qdma;
	int i;

	spin_lock(&irq->irq_lock);

	for (i = 0; i < ECONET_QDMA_IRQ_REGS; i++) {
		u32 status, disable_int = 0;

		if (!irq->status_reg[i] || !irq->mask_reg[i])
			continue;

		status = readl(irq->status_reg[i]) & irq->irqmask[i];
		if (!status)
			continue;

		writel(status, irq->status_reg[i]);

		if (i == 0) {
			if (status & ECONET_INT_RX0_DONE) {
				napi_schedule_irqoff(&qdma->q_rx[0].napi);
				disable_int |= ECONET_INT_RX0_DONE;
			}
			if (status & ECONET_INT_RX1_DONE) {
				napi_schedule_irqoff(&qdma->q_rx[1].napi);
				disable_int |= ECONET_INT_RX1_DONE;
			}
			if (status & ECONET_INT_TX_DONE_MASK) {
				napi_schedule_irqoff(&qdma->q_tx_irq[0].napi);
				disable_int |= status & ECONET_INT_TX_DONE_MASK;
			}
		}

		if (disable_int) {
			irq->irqmask[i] &= ~disable_int;
			writel(irq->irqmask[i], irq->mask_reg[i]);
		}
	}

	spin_unlock(&irq->irq_lock);

	return IRQ_HANDLED;
}

static int econet_poll_tx_complete(struct napi_struct *napi, int budget)
{
	struct airoha_tx_irq_queue *done_q;
	struct net_device *wake_dev = NULL;
	struct airoha_qdma *qdma;
	u32 state, done = 0, head;
	int irq_queued;

	done_q = container_of(napi, struct airoha_tx_irq_queue, napi);
	qdma = done_q->qdma;

	state = airoha_qdma_rr(qdma, REG_ECONET_DONEQ_STATE);
	head = FIELD_GET(ECONET_DONEQ_STATE_HEAD_MASK, state) % done_q->size;
	irq_queued = FIELD_GET(ECONET_DONEQ_STATE_LEN_MASK, state);
	dma_rmb();

	while (irq_queued > 0 && done < budget) {
		u32 index, qid, info, val = done_q->q[head];
		struct airoha_queue_entry *e;
		struct airoha_queue *q;
		struct sk_buff *skb;

		if (val == U32_MAX)
			break;

		qid = FIELD_GET(EN751221_QDMA_IRQ_RING_IDX_MASK, val);
		if (WARN_ON_ONCE(qid >= qdma->eth->soc->num_tx_rings))
			goto consume;

		q = &qdma->q_tx[qid];
		if (WARN_ON_ONCE(!q->ndesc))
			goto consume;

		index = FIELD_GET(EN751221_QDMA_IRQ_DESC_IDX_MASK, val);
		if (WARN_ON_ONCE(index >= q->ndesc))
			goto consume;

		spin_lock(&q->lock);

		e = &q->entry[index];
		if (WARN_ON_ONCE(e->dma_type == AIROHA_DMA_UNMAPPED))
			goto unlock_consume;

		info = READ_ONCE(q->legacy_desc[index].info);
		if (!(info & (ECONET_DESC_INFO_DONE |
			      ECONET_DESC_INFO_DROPPED))) {
			spin_unlock(&q->lock);
			break;
		}
		dma_rmb();
		skb = e->skb;

		airoha_unmap_xmit_buf(qdma->eth, e);
		memset(e, 0, sizeof(*e));
		list_add_tail(&e->list, &q->tx_list);
		q->queued--;

		if (skb) {
			/* Frames handed to the PPE by WHNAT have no netdev. */
			if (skb->dev) {
				airoha_tx_complete(skb);
				wake_dev = skb->dev;
			} else {
				airoha_whnat_complete();
			}
			dev_kfree_skb_any(skb);
		}

unlock_consume:
		spin_unlock(&q->lock);
consume:
		WRITE_ONCE(done_q->q[head], U32_MAX);
		head = (head + 1) % done_q->size;
		irq_queued--;
		done++;
	}

	if (wake_dev)
		netif_tx_wake_all_queues(wake_dev);

	if (done) {
		int i, len = done >> 7;

		dma_wmb();
		for (i = 0; i < len; i++) {
			airoha_qdma_rr(qdma, REG_ECONET_DONEQ_POP);
			airoha_qdma_wr(qdma, REG_ECONET_DONEQ_POP, 0x80U);
		}
		airoha_qdma_rr(qdma, REG_ECONET_DONEQ_POP);
		airoha_qdma_wr(qdma, REG_ECONET_DONEQ_POP, done & 0x7f);
	}

	if (done < budget && napi_complete(napi))
		econet_qdma_set_irqmask(qdma, 0, 0, 0,
					ECONET_INT_TX_DONE_MASK);

	return done;
}

static int econet_qdma_map_tx_entry(struct airoha_eth *eth,
				    struct airoha_queue_entry *e,
				    struct sk_buff *skb, int i)
{
	unsigned int len;
	dma_addr_t addr;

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

static int econet_qdma_xmit_mips(struct airoha_qdma *qdma, struct sk_buff *skb,
				 const u32 msg[4], int qid)
{
	struct airoha_queue *q = &qdma->q_tx[qid];
	unsigned int n = 1 + skb_shinfo(skb)->nr_frags, i, j;
	unsigned int reserve = airoha_tso_is_v1(qdma->eth) ?
			       MAX_SKB_FRAGS + 1 : 1;
	struct airoha_queue_entry *e, *next;
	LIST_HEAD(tx_list);
	u16 index = 0;

	spin_lock_bh(&q->lock);

	if (!skb_headlen(skb) || skb_has_frag_list(skb)) {
		spin_unlock_bh(&q->lock);
		return -EINVAL;
	}
	if (n > 1 && !airoha_tso_is_v1(qdma->eth)) {
		spin_unlock_bh(&q->lock);
		return -EOPNOTSUPP;
	}
	/* Leave one sentinel, plus a reserve for netdevs when WHNAT sends. */
	if (!skb->dev &&
	    q->ndesc - q->queued <= AIROHA_WHNAT_TX_RESERVE + n - 1) {
		spin_unlock_bh(&q->lock);
		return -EBUSY;
	}
	if (q->ndesc - q->queued <= n) {
		spin_unlock_bh(&q->lock);
		return -EBUSY;
	}

	for (i = 0; i < n; i++) {
		struct econet_qdma_desc *desc;
		u32 info;

		e = list_first_entry(&q->tx_list, struct airoha_queue_entry,
				     list);
		desc = &q->legacy_desc[e - q->entry];
		if (econet_qdma_map_tx_entry(qdma->eth, e, skb, i))
			goto unmap;

		list_move_tail(&e->list, &tx_list);
		next = list_first_entry(&q->tx_list, struct airoha_queue_entry,
					list);
		index = next - q->entry;
		info = FIELD_PREP(ECONET_DESC_INFO_PKT_LEN_MASK, e->dma_len);
		if (i + 1 < n)
			info |= ECONET_DESC_INFO_NLS;

		WRITE_ONCE(desc->pkt_addr, lower_32_bits(e->dma_addr));
		WRITE_ONCE(desc->info, info);
		WRITE_ONCE(desc->next_idx, index);
		for (j = 0; j < ARRAY_SIZE(desc->msg); j++)
			WRITE_ONCE(desc->msg[j], msg[j]);
		e->skb = i + 1 == n ? skb : NULL;
	}

	while (!list_empty(&tx_list))
		list_del_init(tx_list.next);
	q->queued += n;

	if (skb->dev) {
		struct netdev_queue *txq;

		txq = netdev_get_tx_queue(skb->dev, skb_get_queue_mapping(skb));
		netdev_tx_sent_queue(txq, skb->len);
		skb_tx_timestamp(skb);
	}

	dma_wmb();
	airoha_qdma_wr(qdma, REG_ECONET_TX_CPUI(qid), index);

	i = q->ndesc - q->queued <= reserve ? EBUSY : 0;
	spin_unlock_bh(&q->lock);

	return i;

unmap:
	list_for_each_entry(e, &tx_list, list) {
		airoha_unmap_xmit_buf(qdma->eth, e);
		e->skb = NULL;
	}
	list_splice(&tx_list, &q->tx_list);
	spin_unlock_bh(&q->lock);

	return -ENOMEM;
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

	if ((!airoha_is_7580(qdma->eth) && !airoha_is_7523(qdma->eth)) ||
	    !q->ndesc || skb_is_nonlinear(skb) || !skb_headlen(skb))
		return -EOPNOTSUPP;

	spin_lock_bh(&q->lock);
	if (q->flushing ||
	    q->ndesc - q->queued <= AIROHA_WHNAT_TX_RESERVE + 1) {
		spin_unlock_bh(&q->lock);
		return -EAGAIN;
	}

	addr = dma_map_single(qdma->eth->dev, skb->data, skb->len,
			      DMA_TO_DEVICE);
	if (dma_mapping_error(qdma->eth->dev, addr)) {
		spin_unlock_bh(&q->lock);
		return -ENOMEM;
	}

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
	if (airoha_is_7523(qdma->eth))
		msg1 |= FIELD_PREP(QDMA_ETH_TXMSG_FPORT_MASK,
				   FE_PSE_PORT_PPE1) |
			QDMA_ETH_TXMSG_ACNT_G0_MASK |
			QDMA_ETH_TXMSG_ACNT_G1_MASK;
	else
		msg1 |= FIELD_PREP(EN7580_QDMA_ETH_TXMSG_FPORT_MASK,
				   FE_PSE_PORT_PPE1) |
			GENMASK(9, 0);
	WRITE_ONCE(desc->ctrl,
		   cpu_to_le32(FIELD_PREP(QDMA_DESC_LEN_MASK, skb->len)));
	WRITE_ONCE(desc->addr, cpu_to_le32(addr));
	WRITE_ONCE(desc->data,
		   cpu_to_le32(FIELD_PREP(QDMA_DESC_NEXT_ID_MASK, index)));
	WRITE_ONCE(desc->msg0, cpu_to_le32(msg0));
	WRITE_ONCE(desc->msg1, cpu_to_le32(msg1));
	q->queued++;
	dma_wmb();
	airoha_qdma_rmw(qdma, REG_TX_CPU_IDX(0), TX_RING_CPU_IDX_MASK,
			FIELD_PREP(TX_RING_CPU_IDX_MASK, index));
	spin_unlock_bh(&q->lock);

	return 0;
}

/*
 * Hand a WHNAT frame to the PPE the way the vendor driver does: LAN QDMA,
 * channel 7, queue 0. A return value >= 0 means the frame was queued.
 */
int airoha_whnat_qdma_xmit(struct airoha_qdma *qdma, struct sk_buff *skb)
{
	u32 msg[4] = {};
	int ret;

	if (qdma->id || !READ_ONCE(qdma->users))
		return -EOPNOTSUPP;
	if (!airoha_has_legacy_qdma(qdma->eth))
		return airoha_whnat_modern_xmit(qdma, skb);

	msg[0] = FIELD_PREP(ECONET_ETX_CHANNEL_MASK, 7) |
		 FIELD_PREP(ECONET_ETX_QUEUE_MASK, 0);
	msg[1] = FIELD_PREP(ECONET_ETX_FPORT_MASK, ECONET_FPORT_PPE);

	ret = econet_qdma_xmit_mips(qdma, skb, msg, 0);
	/* Only zero and EBUSY denote an skb consumed by the descriptor ring. */
	return ret == 0 || ret == EBUSY ? ret : ret < 0 ? ret : -EIO;
}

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
	int chain = q - &qdma->q_rx[0];
	int i, threshold;
	dma_addr_t dma_addr;

	q->buf_size = AIROHA_MAX_PACKET_SIZE;
	q->ndesc = ndesc;
	q->qdma = qdma;

	if (airoha_is_751221(qdma->eth))
		threshold = qdma->id == 0 ? 32 : ndesc >> 2;
	else
		threshold = clamp(ndesc >> 3, 1, 32);

	q->entry = devm_kzalloc_objs(qdma->eth->dev, *q->entry, q->ndesc);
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

	airoha_qdma_wr(qdma, REG_ECONET_RX_BASE(chain),
		       lower_32_bits(dma_addr));

	/* Fill descriptors 1..ndesc-1 then 0 so legacy_cpu_i ends at 0. */
	econet_fill_rx_queue(q, 0);
	econet_fill_rx_queue(q, 1);
	for (i = 0; i < q->ndesc; i++) {
		if (!q->entry[i].dma_addr)
			return -ENOMEM;
	}
	q->legacy_next_i = 1;

	/* Hardware treats hwi == cpui as full; start hwi at 1. */
	airoha_qdma_wr(qdma, REG_ECONET_RX_HWI(chain), 1U);

	if (chain == 0) {
		airoha_qdma_rmw(qdma, REG_ECONET_RXRING_SIZE,
				ECONET_RXRING_R0_MASK,
				FIELD_PREP(ECONET_RXRING_R0_MASK, ndesc));
		airoha_qdma_rmw(qdma, REG_ECONET_RXRING_LOW,
				ECONET_RXRING_R0_MASK,
				FIELD_PREP(ECONET_RXRING_R0_MASK, threshold));
	} else {
		airoha_qdma_rmw(qdma, REG_ECONET_RXRING_SIZE,
				ECONET_RXRING_R1_MASK,
				FIELD_PREP(ECONET_RXRING_R1_MASK, ndesc));
		airoha_qdma_rmw(qdma, REG_ECONET_RXRING_LOW,
				ECONET_RXRING_R1_MASK,
				FIELD_PREP(ECONET_RXRING_R1_MASK, threshold));
	}

	return 0;
}

static int econet_init_irqs(struct platform_device *pdev,
			    struct airoha_qdma *qdma)
{
	struct airoha_eth *eth = qdma->eth;
	int bank;

	for (bank = 0; bank < eth->soc->num_irq_banks; bank++) {
		struct airoha_irq_bank *irq = &qdma->irq_banks[bank];
		int irq_idx, j, err;
		const char *name;

		spin_lock_init(&irq->irq_lock);
		irq->qdma = qdma;

		if (!bank)
			irq_idx = qdma->id;
		else
			irq_idx = qdma->id ? bank + 4 : bank + 1;

		irq->irq = platform_get_irq(pdev, irq_idx);
		if (irq->irq < 0)
			return dev_err_probe(eth->dev, irq->irq,
					     "failed to get QDMA%u IRQ bank %d\n",
					     qdma->id, bank);

		for (j = 0; j < ECONET_QDMA_IRQ_REGS; j++) {
			irq->status_reg[j] = econet_irq_status_reg(qdma, bank, j);
			irq->mask_reg[j] = econet_irq_enable_reg(qdma, bank, j);
		}

		name = devm_kasprintf(eth->dev, GFP_KERNEL,
				      KBUILD_MODNAME "-%u.%d", qdma->id, bank);
		if (!name)
			return -ENOMEM;

		err = devm_request_irq(eth->dev, irq->irq, econet_irq_handler,
				       IRQF_SHARED, name, irq);
		if (err)
			return err;
	}

	return 0;
}

static int econet_init_tx_doneq(struct airoha_tx_irq_queue *done_q,
				struct airoha_qdma *qdma, int size,
				int irq_threshold)
{
	struct airoha_eth *eth = qdma->eth;
	dma_addr_t dma_addr;

	done_q->q = dmam_alloc_coherent(eth->dev, size * sizeof(*done_q->q),
					&dma_addr, GFP_KERNEL);
	if (!done_q->q)
		return -ENOMEM;

	memset(done_q->q, 0xff, size * sizeof(*done_q->q));
	done_q->size = size;
	done_q->qdma = qdma;
	netif_napi_add_tx(eth->napi_dev, &done_q->napi,
			  econet_poll_tx_complete);

	airoha_qdma_wr(qdma, REG_ECONET_DONEQ_ADDR, lower_32_bits(dma_addr));
	airoha_qdma_rmw(qdma, REG_ECONET_DONEQ_CFG,
			ECONET_DONEQ_CFG_INT_THR_MASK |
			ECONET_DONEQ_CFG_SIZE_MASK,
			FIELD_PREP(ECONET_DONEQ_CFG_INT_THR_MASK,
				   irq_threshold) |
			FIELD_PREP(ECONET_DONEQ_CFG_SIZE_MASK, size));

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

	q->entry = devm_kzalloc_objs(qdma->eth->dev, *q->entry, q->ndesc);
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

	airoha_qdma_wr(qdma, REG_ECONET_TX_BASE(qid), lower_32_bits(dma_addr));
	airoha_qdma_wr(qdma, REG_ECONET_TX_CPUI(qid), 0U);
	airoha_qdma_wr(qdma, REG_ECONET_TX_HWI(qid), 0U);

	return 0;
}

static bool econet_en751221_use_slm(struct airoha_qdma *qdma)
{
	if (!airoha_is_751221(qdma->eth) || qdma->id != 1)
		return false;

	return ((u64)totalram_pages() << PAGE_SHIFT) <=
	       EN751221_SLM_MAX_DRAM_SIZE;
}

static int econet_en751221_slm_wait_idle(struct airoha_qdma *qdma)
{
	u32 val;
	int ret;

	ret = read_poll_timeout(airoha_rr, val,
				(val & (EN751221_SLM_EN_ENABLE |
					EN751221_SLM_EN_ACTIVE)) !=
				(EN751221_SLM_EN_ENABLE |
				 EN751221_SLM_EN_ACTIVE),
				USEC_PER_MSEC, 20 * USEC_PER_MSEC, true,
				qdma->slm.regs, REG_EN751221_SLM_ENABLE);
	if (ret)
		dev_err(qdma->eth->dev, "SLM is still active after 20 ms\n");

	return ret;
}

static void econet_en751221_slm_disable(struct airoha_qdma *qdma)
{
	if (!qdma->slm.regs || !qdma->slm.enabled)
		return;

	econet_en751221_slm_wait_idle(qdma);
	airoha_wr(qdma->slm.regs, REG_EN751221_SLM_ENABLE, 0);
	airoha_wr(qdma->slm.regs, REG_EN751221_SLM_VIRT_SIZE, 0);
	airoha_wr(qdma->slm.regs, REG_EN751221_SLM_PHYS_SIZE, 0);
	airoha_wr(qdma->slm.regs, REG_EN751221_SLM_VIRT_BASE, 0);
	airoha_wr(qdma->slm.regs, REG_EN751221_SLM_PHYS_BASE, 0);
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

	glo_cfg = airoha_rr(qdma->slm.regs, REG_EN751221_SLM_GLO_CFG);
	if (glo_cfg & EN751221_SLM_GLO_CFG_BYPASS) {
		dev_info(qdma->eth->dev,
			 "EN751221 SLM bypassed by firmware (GLO_CFG=%08x), using DRAM HWF\n",
			 glo_cfg);
		return -EOPNOTSUPP;
	}

	ret = econet_en751221_slm_wait_idle(qdma);
	if (ret)
		return ret;

	airoha_wr(qdma->slm.regs, REG_EN751221_SLM_ENABLE, 0);
	qdma->slm.dma_addr = dma_addr;
	qdma->slm.buf_size = physical_size;

	airoha_wr(qdma->slm.regs, REG_EN751221_SLM_VIRT_SIZE,
		  virtual_size / EN751221_SLM_SECTOR_SIZE);
	airoha_wr(qdma->slm.regs, REG_EN751221_SLM_PHYS_SIZE,
		  physical_size / EN751221_SLM_SECTOR_SIZE);
	airoha_wr(qdma->slm.regs, REG_EN751221_SLM_VIRT_BASE,
		  EN751221_SLM_HWF_VIRT_BASE);
	airoha_wr(qdma->slm.regs, REG_EN751221_SLM_PHYS_BASE,
		  lower_32_bits(dma_addr));
	qdma->slm.enabled = true;
	airoha_wr(qdma->slm.regs, REG_EN751221_SLM_ENABLE,
		  EN751221_SLM_EN_ENABLE);

	if (!(airoha_rr(qdma->slm.regs, REG_EN751221_SLM_ENABLE) &
	      EN751221_SLM_EN_ENABLE)) {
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
	u32 hwf_data_addr, low_th, status;
	int ret, size, num_desc;
	dma_addr_t dma_addr;

	ret = econet_qdma_alloc_fwd_buf(qdma, &dma_addr, &num_desc);
	if (ret)
		return ret;

	hwf_data_addr = lower_32_bits(dma_addr);
	if (econet_en751221_use_slm(qdma)) {
		int slm_desc = min(num_desc, econet_qdma_fwd_ndesc(qdma));

		size = qdma->fwd_buf_size * slm_desc;
		ret = econet_en751221_slm_init(qdma, size, dma_addr,
					       &hwf_data_addr);
		if (!ret)
			num_desc = slm_desc;
		else if (ret != -EOPNOTSUPP)
			return ret;
	}

	airoha_qdma_wr(qdma, REG_ECONET_HWF_DATA_ADDR, hwf_data_addr);

	size = num_desc * sizeof(struct econet_qdma_fwd_desc);
	if (!dmam_alloc_coherent(qdma->eth->dev, size, &dma_addr, GFP_KERNEL))
		return -ENOMEM;

	airoha_qdma_wr(qdma, REG_ECONET_HWF_DESC_ADDR, lower_32_bits(dma_addr));
	qdma->num_fwd_descs = num_desc;

	low_th = min_t(int, econet_qdma_fwd_threshold(qdma),
		       max_t(int, 1, num_desc >> 3));
	airoha_qdma_rmw(qdma, REG_ECONET_HWF_CFG,
			ECONET_HWF_CFG_PKT_SZ_MASK | ECONET_HWF_CFG_LOW_TH_MASK,
			FIELD_PREP(ECONET_HWF_CFG_PKT_SZ_MASK,
				   ECONET_HWF_CFG_PKT_SZ_2048) |
			FIELD_PREP(ECONET_HWF_CFG_LOW_TH_MASK, low_th));

	airoha_qdma_rmw(qdma, REG_ECONET_HWF_CFG1,
			ECONET_HWF_CFG1_START | ECONET_HWF_CFG1_OVERHEAD_EN |
			ECONET_HWF_CFG1_OVERHEAD_MASK |
			ECONET_HWF_CFG1_FWD_DESC_N_MASK,
			ECONET_HWF_CFG1_START | ECONET_HWF_CFG1_OVERHEAD_EN |
			FIELD_PREP(ECONET_HWF_CFG1_OVERHEAD_MASK,
				   qdma->id == 0 ? 0x14 : 0x18) |
			FIELD_PREP(ECONET_HWF_CFG1_FWD_DESC_N_MASK, num_desc));

	ret = read_poll_timeout(airoha_qdma_rr, status,
				!(status & ECONET_HWF_CFG1_START),
				USEC_PER_MSEC, 30 * USEC_PER_MSEC, true,
				qdma, REG_ECONET_HWF_CFG1);
	if (ret)
		dev_err(qdma->eth->dev,
			"Error %pe waiting for HW forwarding engine to start\n",
			ERR_PTR(ret));

	return ret;
}

static void econet_init_en751221_qdma(struct airoha_qdma *qdma)
{
	u32 total_min, channel_min, queue_min;
	u32 total_max, channel_max, queue_max;
	u32 physical_size, val, wrr;

	val = EN751221_PSE_BUF_CTRL_EN | EN751221_PSE_BUF_ESTIMATE_EN |
	      FIELD_PREP(EN751221_PSE_BUF_CH_THR_MASK, qdma->id ? 32 : 16) |
	      FIELD_PREP(EN751221_PSE_BUF_TOTAL_THR_MASK, 128);
	airoha_qdma_rmw(qdma, REG_ECONET_BUF_USAGE_CFG,
			EN751221_PSE_BUF_CTRL_EN |
			EN751221_PSE_BUF_PREFETCH_EN |
			EN751221_PSE_BUF_ESTIMATE_EN |
			EN751221_PSE_BUF_CH_THR_MASK |
			EN751221_PSE_BUF_TOTAL_THR_MASK, val);

	wrr = ECONET_WRR_MODE_USE_16B | ECONET_WRR_MODE_BY_BYTE;
	airoha_qdma_wr(qdma, REG_ECONET_WRR_MODE, wrr);

	val = EN751221_TX_RATE_METER_EN |
	      FIELD_PREP(EN751221_TX_RATE_METER_DIV_MASK, 2) |
	      FIELD_PREP(EN751221_TX_RATE_METER_SLICE_MASK, 4000);
	airoha_qdma_wr(qdma, REG_ECONET_TX_METER_CFG, val);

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

	if (qdma->fwd_buf_size == 2048 && qdma->id == 0 &&
	    qdma->num_fwd_descs == 1024) {
		total_min = 5120;
		total_max = 7680;
		channel_max = 7680;
		queue_max = 204;
	} else if (qdma->fwd_buf_size == 2048 && qdma->id == 1 &&
		   qdma->num_fwd_descs == 4096) {
		total_min = 4096;
		total_max = 15360;
		channel_min = 2048;
		channel_max = 15360;
		queue_min = 2048;
		queue_max = 4095;
	}

	airoha_qdma_wr(qdma, REG_ECONET_TX_CONGEST_THR,
		       FIELD_PREP(EN751221_TXQ_MAX_THR_MASK, total_max) |
		       FIELD_PREP(EN751221_TXQ_MIN_THR_MASK, total_min));
	airoha_qdma_wr(qdma, REG_ECONET_TX_PER_CH_DTHR,
		       FIELD_PREP(EN751221_TXQ_MAX_THR_MASK, channel_max) |
		       FIELD_PREP(EN751221_TXQ_MIN_THR_MASK, channel_min));
	airoha_qdma_wr(qdma, REG_ECONET_TX_PER_Q_DTHR,
		       FIELD_PREP(EN751221_TXQ_MAX_THR_MASK, queue_max) |
		       FIELD_PREP(EN751221_TXQ_MIN_THR_MASK, queue_min));

	airoha_qdma_rmw(qdma, REG_ECONET_TX_CONGEST_CFG,
			ECONET_TX_CNGST_TAIL_DROP_EN |
			ECONET_TX_CNGST_DEI_DROP_EN |
			ECONET_TX_CNGST_DYNCONG_EN |
			ECONET_TX_CNGST_MAX_THR_BLK_TX1 |
			ECONET_TX_CNGST_MIN_THR_BLK_TX1 |
			ECONET_TX_CNGST_MAX_THR_BLK_TX0 |
			ECONET_TX_CNGST_MIN_THR_BLK_TX0 |
			ECONET_TX_CNGST_DEI_SCALE_MASK |
			ECONET_TX_CNGST_UPD_WRR |
			ECONET_TX_CNGST_UPD_TXRX |
			ECONET_TX_CNGST_UPD_TICK |
			ECONET_TX_CNGST_TICK_MASK,
			ECONET_TX_CNGST_TAIL_DROP_EN |
			ECONET_TX_CNGST_DEI_DROP_EN |
			ECONET_TX_CNGST_DYNCONG_EN |
			FIELD_PREP(ECONET_TX_CNGST_DEI_SCALE_MASK,
				   ECONET_TX_CNGST_DEI_SCALE_HALF) |
			ECONET_TX_CNGST_UPD_WRR |
			ECONET_TX_CNGST_UPD_TXRX |
			ECONET_TX_CNGST_UPD_TICK |
			FIELD_PREP(ECONET_TX_CNGST_TICK_MASK, 250));
}

static int econet_en751221_tx_rl_param(struct airoha_qdma *qdma,
				       u32 chan, u32 type, u32 val)
{
	u32 cmd = EN751221_TX_RL_PARAM_RWCMD |
		  FIELD_PREP(EN751221_TX_RL_PARAM_TYPE, type) |
		  FIELD_PREP(EN751221_TX_RL_PARAM_CHAN, chan) |
		  FIELD_PREP(EN751221_TX_RL_PARAM_VALUE, val);
	u32 v;

	airoha_qdma_wr(qdma, REG_ECONET_TX_LIMIT_PARAM, cmd);
	return read_poll_timeout(airoha_qdma_rr, v,
				 v & EN751221_TX_RL_PARAM_DONE, 1,
				 10 * USEC_PER_MSEC, false, qdma,
				 REG_ECONET_TX_LIMIT_PARAM);
}

/* Pace LAN QDMA channels 0..4 just below 1 Gbit/s so downstream FoE bursts
 * wait in DRAM HWF buffers instead of overflowing an external MT7530 switch.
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
	int c, err = 0;

	airoha_qdma_set(qdma, REG_ECONET_CH_LIM_EN, chans);
	airoha_qdma_wr(qdma, REG_ECONET_TX_LIMIT_CFG, prime);
	for (c = 0; c < 5; c++)
		err |= econet_en751221_tx_rl_param(qdma, c, EN751221_TX_RL_PIR,
						   0xffff);
	msleep(100);
	airoha_qdma_wr(qdma, REG_ECONET_TX_LIMIT_CFG, cfg);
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
	u32 qcfg;
	int i, j;

	for (i = 0; i < qdma->eth->soc->num_irq_banks; i++) {
		for (j = 0; j < ECONET_QDMA_IRQ_REGS; j++) {
			if (qdma->irq_banks[i].status_reg[j])
				writel(U32_MAX,
				       qdma->irq_banks[i].status_reg[j]);
		}

		for (j = 0; j < ECONET_QDMA_IRQ_REGS; j++) {
			u32 mask = 0;

			if (!qdma->irq_banks[i].mask_reg[j])
				continue;

			if (i == 0 && j == 0) {
				mask = ECONET_INT_TX0_DONE |
				       ECONET_INT_RX0_DONE |
				       ECONET_INT_RX0_NO_DSCP |
				       ECONET_INT_TX1_DONE |
				       ECONET_INT_RX1_DONE |
				       ECONET_INT_RX1_NO_DSCP |
				       ECONET_INT_DONEQ_FULL |
				       ECONET_INT_OVERFLOW |
				       ECONET_INT_TX0_COHERENT |
				       ECONET_INT_RX0_COHERENT |
				       ECONET_INT_TX1_COHERENT |
				       ECONET_INT_RX1_COHERENT;
				if (!airoha_is_751221(qdma->eth))
					mask |= ECONET_INT_FWD_NO_DSCP |
						ECONET_INT_FWD_LOW_DSCP;
			}

			qdma->irq_banks[i].irqmask[j] = mask;
			writel(mask, qdma->irq_banks[i].mask_reg[j]);
		}
	}

	qcfg = ECONET_QCFG_MSG_WORD_SWAP |
	       ECONET_QCFG_PAYLOAD_BYTE_SW |
	       FIELD_PREP(ECONET_QCFG_DMA_PREF_MASK,
			  ECONET_QCFG_DMA_PREF_RR) |
	       ECONET_QCFG_IRQ_EN |
	       ECONET_QCFG_TX_WB_DONE |
	       FIELD_PREP(ECONET_QCFG_BURST_SIZE_MASK,
			  ECONET_QCFG_BURST_128B);
	if (airoha_is_751221(qdma->eth) || airoha_is_751627(qdma->eth))
		qcfg |= ECONET_QCFG_DSCP_BYTE_SWAP;
	if ((airoha_is_751627(qdma->eth) || airoha_is_7528(qdma->eth)) &&
	    qdma->id == 0)
		qcfg |= ECONET_QCFG_TX_IMMEDIATE_DONE;
	if (airoha_is_751221(qdma->eth)) {
		if (qdma->id == 0)
			qcfg |= ECONET_QCFG_TX_IMMEDIATE_DONE;
		else
			qcfg |= ECONET_QCFG_SLM_RELEASE_EN;
	}
	airoha_qdma_wr(qdma, REG_ECONET_QDMA_CFG, qcfg);
	airoha_qdma_wr(qdma, REG_ECONET_RX_INT_DELAY, 0U);

	if (airoha_is_751221(qdma->eth)) {
		econet_init_en751221_qdma(qdma);
	} else {
		airoha_qdma_wr(qdma, REG_ECONET_TX_CONGEST_CFG,
			       ECONET_TX_CNGST_TAIL_DROP_EN |
			       ECONET_TX_CNGST_DEI_DROP_EN);
	}

	if (qdma->id == 0 && airoha_is_751221(qdma->eth))
		econet_en751221_lan_tx_ratelimit(qdma);
	else
		airoha_qdma_clear(qdma, REG_ECONET_CH_LIM_EN, GENMASK(4, 0));

	return 0;
}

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
		dma_sync_single_for_cpu(q->qdma->eth->dev, e->dma_addr,
					e->dma_len,
					page_pool_get_dma_dir(q->page_pool));
		page_pool_put_full_page(q->page_pool, page, false);
		e->dma_addr = 0;
		e->buf = NULL;
	}

	page_pool_destroy(q->page_pool);
	q->page_pool = NULL;
}

static void econet_qdma_cleanup_tx(struct airoha_qdma *qdma)
{
	int i, j;

	for (i = 0; i < qdma->eth->soc->num_tx_rings; i++) {
		struct airoha_queue *q = &qdma->q_tx[i];

		if (!q->entry)
			continue;

		spin_lock_bh(&q->lock);
		for (j = 0; j < q->ndesc; j++) {
			struct airoha_queue_entry *e = &q->entry[j];

			if (e->dma_type == AIROHA_DMA_UNMAPPED)
				continue;

			airoha_unmap_xmit_buf(qdma->eth, e);
			dev_kfree_skb_any(e->skb);
			memset(e, 0, sizeof(*e));
			list_add_tail(&e->list, &q->tx_list);
			q->queued--;
		}
		spin_unlock_bh(&q->lock);
	}
}

static void econet_qdma_destroy(struct airoha_qdma *qdma)
{
	int i, j;

	airoha_whnat_clear_qdma(qdma);
	mutex_lock(&qdma->legacy_lock);
	if (WARN_ON_ONCE(qdma->users))
		goto out;

	if (qdma->regs)
		airoha_qdma_clear(qdma, REG_ECONET_QDMA_CFG,
				  ECONET_QCFG_IRQ_EN | ECONET_QCFG_RX_DMA_EN |
				  ECONET_QCFG_TX_DMA_EN);

	econet_en751221_slm_disable(qdma);

	for (i = 0; i < qdma->eth->soc->num_irq_banks; i++) {
		struct airoha_irq_bank *irq = &qdma->irq_banks[i];

		for (j = 0; j < ECONET_QDMA_IRQ_REGS; j++) {
			irq->irqmask[j] = 0;
			if (irq->mask_reg[j])
				writel(0U, irq->mask_reg[j]);
		}
		if (irq->irq > 0)
			synchronize_irq(irq->irq);
	}

	for (i = 0; i < qdma->eth->soc->num_rx_rings; i++) {
		struct airoha_queue *q = &qdma->q_rx[i];

		econet_qdma_destroy_rxq_locked(q);
		if (q->napi.dev)
			netif_napi_del(&q->napi);
	}

	for (i = 0; i < airoha_qdma_num_tx_irqs(qdma->eth); i++) {
		struct airoha_tx_irq_queue *q = &qdma->q_tx_irq[i];

		if (q->napi.dev)
			netif_napi_del(&q->napi);
	}

	econet_qdma_cleanup_tx(qdma);
out:
	mutex_unlock(&qdma->legacy_lock);
}

static void econet_qdma_start(struct airoha_qdma *qdma)
{
	mutex_lock(&qdma->legacy_lock);
	if (qdma->users++ == 0) {
		airoha_qdma_set(qdma, REG_ECONET_QDMA_CFG,
				ECONET_QCFG_RX_DMA_EN | ECONET_QCFG_TX_DMA_EN);
		if (!qdma->id && airoha_whnat_supported(qdma->eth))
			airoha_whnat_set_qdma(qdma);
	}
	mutex_unlock(&qdma->legacy_lock);
}

static void econet_qdma_stop(struct airoha_qdma *qdma)
{
	mutex_lock(&qdma->legacy_lock);
	if (WARN_ON_ONCE(qdma->users <= 0))
		goto out;
	if (--qdma->users == 0) {
		airoha_whnat_clear_qdma(qdma);
		airoha_qdma_clear(qdma, REG_ECONET_QDMA_CFG,
				  ECONET_QCFG_RX_DMA_EN |
				  ECONET_QCFG_TX_DMA_EN);
	}
out:
	mutex_unlock(&qdma->legacy_lock);
}

static int econet_qdma_init(struct platform_device *pdev,
			    struct airoha_qdma *qdma)
{
	int i, err;

	/* Keep DMA stopped until the rings have been initialized. */
	airoha_qdma_wr(qdma, REG_ECONET_QDMA_CFG, 0);

	err = econet_init_irqs(pdev, qdma);
	if (err)
		return err;

	for (i = 0; i < qdma->eth->soc->num_rx_rings; i++) {
		err = econet_init_rx_queue(&qdma->q_rx[i], qdma,
					   econet_qdma_rx_ndesc(qdma, i));
		if (err)
			return err;
	}

	for (i = 0; i < airoha_qdma_num_tx_irqs(qdma->eth); i++) {
		err = econet_init_tx_doneq(&qdma->q_tx_irq[i], qdma,
					   econet_qdma_irq_queue_len(qdma),
					   econet_qdma_irq_threshold(qdma));
		if (err)
			return err;
	}

	for (i = 0; i < qdma->eth->soc->num_tx_rings; i++) {
		err = econet_init_tx_queue(&qdma->q_tx[i], qdma,
					   econet_qdma_tx_ndesc(qdma, i));
		if (err)
			return err;
	}

	err = econet_qdma_init_hfwd(qdma);
	if (err)
		return err;

	return econet_qdma_hw_init(qdma);
}

static int airoha_qdma_init(struct platform_device *pdev,
			    struct airoha_eth *eth,
			    struct airoha_qdma *qdma)
{
	int err, id = qdma - &eth->qdma[0];
	const char *res;

	mutex_init(&qdma->legacy_lock);
	qdma->eth = eth;
	qdma->id = id;
	res = devm_kasprintf(eth->dev, GFP_KERNEL, "qdma%d", id);
	if (!res)
		return -ENOMEM;

	qdma->regs = devm_platform_ioremap_resource_byname(pdev, res);
	if (IS_ERR(qdma->regs)) {
		err = dev_err_probe(eth->dev, PTR_ERR(qdma->regs),
				    "failed to iomap qdma%d regs\n", id);
		qdma->regs = NULL;
		return err;
	}

	if (airoha_has_legacy_qdma(eth))
		return econet_qdma_init(pdev, qdma);

	if (airoha_is_7552(eth) || airoha_is_7580(eth))
		airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG, 0);

	err = airoha_qdma_init_irq_banks(pdev, qdma);
	if (err)
		return err;

	err = airoha_qdma_init_rx(qdma);
	if (err)
		return err;

	err = airoha_qdma_init_tx(qdma);
	if (err)
		return err;

	err = airoha_qdma_init_hfwd_queues(qdma);
	if (err)
		return err;

	return airoha_qdma_hw_init(qdma);
}

static void airoha_qdma_cleanup(struct airoha_eth *eth,
				struct airoha_qdma *qdma)
{
	int i;

	if (airoha_has_legacy_qdma(eth)) {
		econet_qdma_destroy(qdma);
		return;
	}

	airoha_whnat_clear_qdma(qdma);

	if (test_bit(DEV_STATE_INITIALIZED, &eth->state)) {
		u32 status;

		airoha_qdma_clear(qdma, REG_QDMA_GLOBAL_CFG,
				  GLOBAL_CFG_RX_DMA_EN_MASK);
		if (read_poll_timeout(airoha_qdma_rr, status,
				      !(status & GLOBAL_CFG_RX_DMA_BUSY_MASK),
				      USEC_PER_MSEC, 50 * USEC_PER_MSEC, true,
				      qdma, REG_QDMA_GLOBAL_CFG))
			dev_warn(eth->dev, "QDMA RX DMA busy timeout\n");
	}

	for (i = 0; i < eth->soc->num_rx_rings; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		netif_napi_del(&qdma->q_rx[i].napi);
		airoha_qdma_cleanup_rx_queue(&qdma->q_rx[i]);
		if (qdma->q_rx[i].page_pool) {
			page_pool_destroy(qdma->q_rx[i].page_pool);
			qdma->q_rx[i].page_pool = NULL;
		}
	}

	for (i = 0; i < airoha_qdma_num_tx_irqs(eth); i++) {
		if (!qdma->q_tx_irq[i].size)
			continue;

		netif_napi_del(&qdma->q_tx_irq[i].napi);
	}
}

static int airoha_hw_init(struct platform_device *pdev,
			  struct airoha_eth *eth)
{
	int err, i;

	/* disable xsi */
	if (eth->soc->num_xsi_rsts) {
		err = reset_control_bulk_assert(eth->soc->num_xsi_rsts,
						eth->xsi_rsts);
		if (err)
			return err;
	}

	err = reset_control_bulk_assert(ARRAY_SIZE(eth->rsts), eth->rsts);
	if (err)
		return err;

	msleep(20);
	err = reset_control_bulk_deassert(ARRAY_SIZE(eth->rsts), eth->rsts);
	if (err)
		return err;

	msleep(20);
	err = airoha_fe_init(eth);
	if (err)
		return err;

	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++) {
		err = airoha_qdma_init(pdev, eth, &eth->qdma[i]);
		if (err)
			goto error;
	}

	err = airoha_ppe_init(eth);
	if (err)
		goto error;

	set_bit(DEV_STATE_INITIALIZED, &eth->state);

	return 0;
error:
	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++) {
		if (eth->qdma[i].eth)
			airoha_qdma_cleanup(eth, &eth->qdma[i]);
	}

	return err;
}

static void airoha_hw_cleanup(struct airoha_eth *eth)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++)
		airoha_qdma_cleanup(eth, &eth->qdma[i]);
	airoha_ppe_deinit(eth);
}

static void airoha_qdma_start_napi(struct airoha_qdma *qdma)
{
	int i;

	for (i = 0; i < airoha_qdma_num_tx_irqs(qdma->eth); i++)
		napi_enable(&qdma->q_tx_irq[i].napi);

	for (i = 0; i < qdma->eth->soc->num_rx_rings; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		napi_enable(&qdma->q_rx[i].napi);
	}

	if (!airoha_has_legacy_qdma(qdma->eth) && !qdma->id &&
	    airoha_whnat_supported(qdma->eth))
		airoha_whnat_set_qdma(qdma);
}

static void airoha_qdma_stop_napi(struct airoha_qdma *qdma)
{
	int i;

	airoha_whnat_clear_qdma(qdma);

	for (i = 0; i < airoha_qdma_num_tx_irqs(qdma->eth); i++)
		napi_disable(&qdma->q_tx_irq[i].napi);

	for (i = 0; i < qdma->eth->soc->num_rx_rings; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		napi_disable(&qdma->q_rx[i].napi);
	}
}

static void airoha_update_hw_stats(struct airoha_gdm_dev *dev)
{
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	u32 val, i = 0;
	u64 data;

	spin_lock(&port->stats_lock);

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

	spin_unlock(&port->stats_lock);
}

static void econet_update_hw_stats(struct airoha_gdm_dev *dev)
{
	struct airoha_eth *eth = dev->eth;
	unsigned int id = dev->port->id;
	u32 i = 0;

	spin_lock_bh(&dev->port->stats_lock);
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
	spin_unlock_bh(&dev->port->stats_lock);
}

static void airoha_gdm_update_hw_stats(struct airoha_gdm_dev *dev)
{
	if (airoha_is_econet(dev->eth))
		econet_update_hw_stats(dev);
	else
		airoha_update_hw_stats(dev);
}

static void airoha_gdm_stats_work(struct work_struct *work)
{
	struct airoha_gdm_port *port;
	int i;

	port = container_of(to_delayed_work(work), struct airoha_gdm_port,
			    stats_work);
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

static u16 econet_gdm_oversize_len(struct airoha_gdm_dev *dev, int mtu)
{
	u16 len = ETH_HLEN + mtu + ETH_FCS_LEN;

	if (airoha_is_econet(dev->eth) && dev->fport == ECONET_FPORT_GDM1)
		len = max_t(u16, len, EN751221_GDM1_LONG_LEN);

	return len;
}

static void econet_set_gdm_port_fwd_cfg(struct airoha_gdm_dev *dev,
					enum econet_etx_fport val)
{
	struct airoha_eth *eth = dev->eth;
	u32 mask, cfg;

	mask = GDM_UCFQ_MASK | GDM_MCFQ_MASK | GDM_BCFQ_MASK |
	       GDM_OCFQ_MASK;
	cfg = FIELD_PREP(GDM_UCFQ_MASK, val) |
	      FIELD_PREP(GDM_MCFQ_MASK, val) |
	      FIELD_PREP(GDM_BCFQ_MASK, val) |
	      FIELD_PREP(GDM_OCFQ_MASK, val);
	if (airoha_has_legacy_qdma(eth)) {
		mask |= EN751221_GDM_UNTAG_EN;
	} else {
		mask |= GDM_DROP_OVERSIZE_MASK;
		cfg |= GDM_DROP_OVERSIZE_MASK;
	}

	spin_lock(&dev->reg_lock);
	airoha_fe_rmw(eth, REG_GDM_FWD_CFG(dev->port->id), mask, cfg);
	spin_unlock(&dev->reg_lock);
}

static void airoha_update_netdev_features(struct airoha_gdm_dev *dev)
{
	struct airoha_eth *eth = dev->eth;
	int i;

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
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

static void airoha_dev_set_xmit_frame_size(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	airoha_ppe_set_xmit_frame_size(dev);
	if (!airoha_is_lan_gdm_dev(dev))
		airoha_fe_rmw(dev->eth, REG_WAN_MTU0, WAN_MTU0_MASK,
			      FIELD_PREP(WAN_MTU0_MASK,
					 VLAN_ETH_HLEN + netdev->mtu));
}

static int airoha_dev_open(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	u32 pse_port = FE_PSE_PORT_PPE1;
	struct airoha_qdma *qdma;
	int qdma_id, err;

	qdma = airoha_qdma_deref(dev);

	if (airoha_is_econet(eth)) {
		bool dsa = netdev_uses_dsa(netdev);
		u16 oversize_len;

		spin_lock(&dev->reg_lock);
		if (airoha_has_legacy_qdma(eth) &&
		    dev->fport == ECONET_FPORT_GDM1) {
			u32 reg = REG_GDM_FWD_CFG(port->id);

			if (dsa)
				airoha_fe_rmw(eth, reg,
					      EN751221_GDM_UNTAG_EN |
					      EN751221_GDM_STAG_EN,
					      EN751221_GDM_STAG_EN);
			else
				airoha_fe_clear(eth, reg,
						EN751221_GDM_STAG_EN);

			airoha_fe_rmw(eth, REG_CDM_VLAN_CTRL(port->id),
				      EN751221_CDM_STAG_EN,
				      dsa ? EN751221_CDM_STAG_EN : 0);
		}

		if (airoha_is_7580(eth))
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
		spin_unlock(&dev->reg_lock);

		if (airoha_has_legacy_qdma(eth))
			econet_qdma_start(qdma);
		netif_tx_start_all_queues(netdev);
		if (!port->stats_users++)
			schedule_delayed_work(&port->stats_work, HZ);

		return 0;
	}

	/* LRO is configured on the QDMA and it is shared between all
	 * the devices using it. Refuse to open a second device on the
	 * same QDMA if LRO is enabled on any device sharing it or if
	 * this device has LRO enabled in its feature set.
	 */
	qdma_id = qdma - &eth->qdma[0];

	if (qdma->users > 1 && (airoha_fe_lro_is_enabled(eth, qdma_id) ||
				(netdev->features & NETIF_F_LRO))) {
		netdev_warn(netdev, "required to disable LRO on QDMA%d\n",
			    qdma_id);
		return -EBUSY;
	}

	netif_tx_start_all_queues(netdev);
	err = airoha_set_vip_for_gdm_port(dev, true);
	if (err)
		return err;

	if (netdev_uses_dsa(netdev))
		airoha_fe_set(eth, REG_GDM_INGRESS_CFG(port->id),
			      GDM_STAG_EN_MASK);
	else
		airoha_fe_clear(eth, REG_GDM_INGRESS_CFG(port->id),
				GDM_STAG_EN_MASK);

	airoha_dev_set_xmit_frame_size(netdev);
	port->users++;

	if (!airoha_is_lan_gdm_dev(dev) && airoha_ppe_is_enabled(eth, 1))
		pse_port = FE_PSE_PORT_PPE2;
	airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(port->id), pse_port);

	if (netdev->features & NETIF_F_LRO)
		airoha_dev_lro_enable(dev);

	return 0;
}

static int airoha_dev_stop(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;

	if (airoha_is_econet(eth)) {
		struct airoha_qdma *qdma = airoha_qdma_deref(dev);

		if (!--port->stats_users)
			cancel_delayed_work_sync(&port->stats_work);

		netif_tx_disable(netdev);
		airoha_gdm_update_hw_stats(dev);

		spin_lock(&dev->reg_lock);
		if (airoha_is_7580(eth))
			airoha_fe_clear(eth, REG_GDM_INGRESS_CFG(port->id),
					GDM_STAG_EN_MASK);
		else
			airoha_fe_wr(eth, REG_GDM_INGRESS_CFG(port->id), 0);
		if (airoha_has_legacy_qdma(eth) &&
		    dev->fport == ECONET_FPORT_GDM1) {
			airoha_fe_clear(eth, REG_GDM_FWD_CFG(port->id),
					EN751221_GDM_STAG_EN);
			airoha_fe_clear(eth, REG_CDM_VLAN_CTRL(port->id),
					EN751221_CDM_STAG_EN);
		}
		spin_unlock(&dev->reg_lock);

		if (airoha_has_legacy_qdma(eth))
			econet_qdma_stop(qdma);

		return 0;
	}

	netif_tx_disable(netdev);
	airoha_set_vip_for_gdm_port(dev, false);

	if (--port->users)
		airoha_ppe_set_xmit_frame_size(dev);
	else
		airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(port->id),
					    FE_PSE_PORT_DROP);

	if (netdev->features & NETIF_F_LRO)
		airoha_dev_lro_disable(dev);

	airoha_tso_flush(eth, netdev);

	return 0;
}

static int airoha_dev_set_macaddr(struct net_device *netdev, void *p)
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

	chan = port->id == AIROHA_GDM3_IDX ?
		(airoha_is_7581(eth) || airoha_is_7523(eth) ? 4 : 3) : 0;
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

	if (port->id == AIROHA_GDM4_IDX && airoha_is_7581(eth)) {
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

	if (port->id == AIROHA_GDM4_IDX && airoha_is_7581(eth)) {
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

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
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

	if (airoha_is_7523(eth)) {
		airoha_fe_rmw(eth, REG_FE_WAN_PORT, WAN1_MASK | WAN1_EN_MASK,
			      FIELD_PREP(WAN1_MASK, 0x10) | WAN1_EN_MASK);
		airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(dev->port->id),
					    FE_PSE_PORT_PPE1);
	}

	ppe_id = !airoha_is_lan_gdm_dev(dev) && airoha_ppe_is_enabled(eth, 1);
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

	if (airoha_is_econet(dev->eth)) {
		enum econet_etx_fport cpu_fport;
		int err;

		err = airoha_set_macaddr(dev, netdev->dev_addr);
		if (err)
			return err;

		cpu_fport = dev->fport == ECONET_FPORT_GDM2 ?
			    ECONET_FPORT_QDMA1_CPU : ECONET_FPORT_QDMA0_CPU;
		econet_set_gdm_port_fwd_cfg(dev, cpu_fport);

		if (dev->fport == ECONET_FPORT_GDM1) {
			spin_lock(&dev->reg_lock);
			airoha_fe_rmw(dev->eth, REG_CDM_VLAN_CTRL(port->id),
				      CDM_VLAN_MASK,
				      FIELD_PREP(CDM_VLAN_MASK, ETH_P_8021Q));
			airoha_fe_set(dev->eth, REG_FE_CPORT_CFG,
				      FE_CPORT_PAD);
			spin_unlock(&dev->reg_lock);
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
		/* GDM2 is always used as wan */
		set_bit(AIROHA_DEV_F_WAN, &dev->flags);
		break;
	default:
		break;
	}

	airoha_dev_set_qdma(dev);
	airoha_set_macaddr(dev, netdev->dev_addr);

	if (!airoha_is_lan_gdm_dev(dev) &&
	    (port->id == AIROHA_GDM3_IDX || port->id == AIROHA_GDM4_IDX)) {
		int err;

		err = airoha_enable_gdm2_loopback(dev);
		if (err)
			return err;
	}

	return 0;
}

static void airoha_dev_get_stats64(struct net_device *netdev,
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

	storage->tx_dropped += READ_ONCE(netdev->stats.tx_dropped);
}

static int airoha_dev_change_mtu(struct net_device *netdev, int mtu)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;

	WRITE_ONCE(netdev->mtu, mtu);
	if (airoha_is_econet(dev->eth)) {
		u16 len = econet_gdm_oversize_len(dev, mtu);

		spin_lock(&dev->reg_lock);
		airoha_fe_rmw(dev->eth, REG_GDM_LEN_CFG(port->id),
			      GDM_LONG_LEN_MASK,
			      FIELD_PREP(GDM_LONG_LEN_MASK, len));
		spin_unlock(&dev->reg_lock);
	} else if (port->users) {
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

	if (airoha_is_econet(dev->eth))
		return netdev_pick_tx(netdev, skb, sb_dev);

	/* For dsa device select QoS channel according to the dsa user port
	 * index, rely on port id otherwise. Select QoS queue based on the
	 * skb priority.
	 */
	channel = netdev_uses_dsa(netdev) ? skb_get_queue_mapping(skb) : port->id;
	channel = channel % AIROHA_NUM_QOS_CHANNELS;
	queue = skb->priority % AIROHA_NUM_QOS_QUEUES;
	queue = channel * AIROHA_NUM_QOS_QUEUES + queue;

	return queue % dev->eth->soc->num_tx_rings;
}

static u32 airoha_get_dsa_tag(struct sk_buff *skb, struct net_device *dev)
{
#if IS_ENABLED(CONFIG_NET_DSA)
	struct ethhdr *ehdr;
	u8 xmit_tpid;
	u16 tag;

	if (!netdev_uses_dsa(dev))
		return 0;

	if (dev->dsa_ptr->tag_ops->proto != DSA_TAG_PROTO_MTK)
		return 0;

	if (skb_cow_head(skb, 0))
		return 0;

	ehdr = (struct ethhdr *)skb->data;
	tag = be16_to_cpu(ehdr->h_proto);
	xmit_tpid = tag >> 8;

	switch (xmit_tpid) {
	case MTK_HDR_XMIT_TAGGED_TPID_8100:
		ehdr->h_proto = cpu_to_be16(ETH_P_8021Q);
		tag &= ~(MTK_HDR_XMIT_TAGGED_TPID_8100 << 8);
		break;
	case MTK_HDR_XMIT_TAGGED_TPID_88A8:
		ehdr->h_proto = cpu_to_be16(ETH_P_8021AD);
		tag &= ~(MTK_HDR_XMIT_TAGGED_TPID_88A8 << 8);
		break;
	default:
		/* PPE module requires untagged DSA packets to work properly,
		 * so move DSA tag to DMA descriptor.
		 */
		memmove(skb->data + MTK_HDR_LEN, skb->data, 2 * ETH_ALEN);
		__skb_pull(skb, MTK_HDR_LEN);
		break;
	}

	return tag;
#else
	return 0;
#endif
}

int airoha_get_fe_port(struct airoha_gdm_dev *dev)
{
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;

	switch (eth->soc->version) {
	case 0x7523:
	case 0x7552:
		return port->id;
	case 0x7583:
		return port->id == AIROHA_GDM3_IDX ? FE_PSE_PORT_GDM3
						   : port->id;
	case 0x7581:
	default:
		return port->id == AIROHA_GDM4_IDX ? FE_PSE_PORT_GDM4
						   : port->id;
	}
}

static bool airoha_gdm2_needs_linear_tx(const struct airoha_gdm_dev *dev)
{
	return airoha_is_7523(dev->eth) && dev->port->id == AIROHA_GDM2_IDX &&
	       !airoha_tso_is_v2(dev->eth);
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
	return airoha_is_7583(eth) ? AN7583_QDMA_ETH_TXMSG_ICO_MASK
				   : QDMA_ETH_TXMSG_ICO_MASK;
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
		flags |= airoha_is_7583(eth) ? AN7583_QDMA_ETH_TXMSG_TUCO_MASK
					     : QDMA_ETH_TXMSG_UCO_MASK;
		break;
	default:
		break;
	}

	return flags;
}

static netdev_features_t airoha_dev_fix_features(struct net_device *netdev,
						 netdev_features_t features)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_qdma *qdma;

	if (airoha_is_econet(dev->eth))
		return features;

	qdma = airoha_qdma_deref(dev);
	if (qdma->users > 1)
		features &= ~NETIF_F_LRO;

	return features;
}

static int airoha_dev_set_features(struct net_device *netdev,
				   netdev_features_t features)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	if (airoha_is_econet(dev->eth))
		return 0;

	if (features & NETIF_F_LRO)
		airoha_dev_lro_enable(dev);
	else
		airoha_dev_lro_disable(dev);

	return 0;
}

static u8 airoha_qdma_get_inband_mtk_channel(struct sk_buff *skb,
					     struct net_device *netdev)
{
#if IS_ENABLED(CONFIG_NET_DSA)
	u8 port_mask;
	u16 tag;

	if (!netdev_uses_dsa(netdev) ||
	    netdev->dsa_ptr->tag_ops->proto != DSA_TAG_PROTO_MTK ||
	    skb_headlen(skb) < ETH_HLEN + MTK_HDR_LEN)
		return MTK_INVALID_CHANNEL;

	tag = get_unaligned_be16(skb->data + 2 * ETH_ALEN);
	port_mask = tag & MTK_STAG_PORT_MASK;
	if (port_mask)
		return __ffs(port_mask);
#endif
	return MTK_INVALID_CHANNEL;
}

static netdev_tx_t econet_qdma_xmit(struct sk_buff *skb,
				    struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_qdma *qdma;
	struct netdev_queue *txq;
	u32 msg[4] = {};
	u8 channel, queue;
	int qid, ret;

	qid = skb_get_queue_mapping(skb);
	txq = netdev_get_tx_queue(netdev, qid);

	if ((!airoha_tso_is_v1(dev->eth) || skb_has_frag_list(skb)) &&
	    skb_linearize(skb))
		goto drop;

	if (skb_is_gso(skb)) {
		if (!airoha_tso_is_v1(dev->eth) || airoha_tso_prepare(skb))
			goto drop;
		msg[1] |= EN7528_ETX_TSO | ECONET_ETX_TCO | ECONET_ETX_ICO;
	}

	if (airoha_is_751221(dev->eth)) {
		channel = 0;
		queue = 0;
	} else if (airoha_is_7528(dev->eth) &&
		   dev->fport == ECONET_FPORT_GDM1) {
		/*
		 * EN7528's LAN arbiter (NP_SCU+0x70 bits [5:4] = 2, enabled
		 * whenever WED is active) routes QDMA_LAN channels 0, 5, 6, 7
		 * (mod 8) to WDMA0/WDMA1 RX rings and channels 1..4 to
		 * GDM1/GSW. Keep wired GDM1 CPU TX strictly on channels 1..4
		 * so wired frames are never diverted into WDMA.
		 */
		channel = 1 + (qid / ECONET_NUM_QUEUES) % 4;
		queue = qid % ECONET_NUM_QUEUES;
	} else {
		channel = qid / ECONET_NUM_QUEUES;
		queue = qid % ECONET_NUM_QUEUES;
	}

	/* EN751221 and EN751627 keep the MTK DSA special tag in-band and
	 * derive the QDMA TX channel from the destination switch port mask.
	 */
	if (airoha_is_751221(dev->eth) || airoha_is_751627(dev->eth)) {
		u8 dsa_chan = airoha_qdma_get_inband_mtk_channel(skb, netdev);

		if (dsa_chan != MTK_INVALID_CHANNEL)
			channel = dsa_chan;
	}

	msg[0] = FIELD_PREP(ECONET_ETX_CHANNEL_MASK, channel) |
		 FIELD_PREP(ECONET_ETX_QUEUE_MASK, queue);
	msg[1] |= FIELD_PREP(ECONET_ETX_FPORT_MASK, dev->fport);
	if (skb->ip_summed == CHECKSUM_PARTIAL)
		msg[1] |= ECONET_ETX_ICO | ECONET_ETX_UCO | ECONET_ETX_TCO;

	rcu_read_lock();
	qdma = rcu_dereference(dev->qdma);
	ret = econet_qdma_xmit_mips(qdma, skb, msg, 0);
	rcu_read_unlock();

	if (ret == -EBUSY) {
		netif_tx_stop_queue(txq);
		return NETDEV_TX_BUSY;
	}
	if (ret < 0)
		goto drop;

	if (ret == EBUSY)
		netif_tx_stop_queue(txq);

	return NETDEV_TX_OK;

drop:
	dev_kfree_skb_any(skb);
	netdev->stats.tx_dropped++;
	return NETDEV_TX_OK;
}

static netdev_tx_t airoha_dev_xmit(struct sk_buff *skb,
				   struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	bool en7580_xsi = airoha_is_en7580_xsi(dev);
	u32 nr_frags, tag, msg0, msg1, len;
	struct airoha_queue_entry *e;
	struct airoha_qdma *qdma;
	struct netdev_queue *txq;
	struct airoha_queue *q;
	LIST_HEAD(tx_list);
	dma_addr_t addr;
	int i = 0, qid;
	u16 index;
	u8 fport;

	if (airoha_has_legacy_qdma(dev->eth))
		return econet_qdma_xmit(skb, netdev);

	rcu_read_lock();
	qdma = rcu_dereference(dev->qdma);
	if (airoha_gdm2_needs_linear_tx(dev)) {
		if (unlikely(skb_is_gso(skb)) || skb_linearize(skb))
			goto error;
	}

	qid = airoha_qdma_get_txq(qdma, skb_get_queue_mapping(skb));
	tag = airoha_get_dsa_tag(skb, netdev);

	if (airoha_is_7523(qdma->eth) || airoha_is_7552(qdma->eth) ||
	    airoha_is_7580(qdma->eth)) {
		u32 port_mask = tag & MTK_STAG_PORT_MASK;
		u32 chn = port_mask ? __ffs(port_mask) : MTK_INVALID_CHANNEL;

		/* A direct EN7580 PHY has no MTK tag or switch channel. */
		if (airoha_is_7580(qdma->eth) && !netdev_uses_dsa(netdev)) {
			tag = 0;
			chn = en7580_xsi ? 12 : 0;
		} else {
			tag |= 0x8000;
		}
		msg0 = FIELD_PREP(QDMA_ETH_TXMSG_CHAN_MASK, chn) |
		       FIELD_PREP(QDMA_ETH_TXMSG_SP_TAG_MASK, tag);
	} else {
		msg0 = FIELD_PREP(QDMA_ETH_TXMSG_CHAN_MASK,
				  qid / AIROHA_NUM_QOS_QUEUES) |
		       FIELD_PREP(QDMA_ETH_TXMSG_QUEUE_MASK,
				  qid % AIROHA_NUM_QOS_QUEUES) |
		       FIELD_PREP(QDMA_ETH_TXMSG_SP_TAG_MASK, tag);
	}
	msg0 |= airoha_qdma_tx_csum_flags(qdma->eth, skb);

	/* TSO: fill MSS info in tcp checksum field */
	if (skb_is_gso(skb)) {
		if (airoha_tso_version(qdma->eth) != AIROHA_TSO_NONE ?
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
	if (airoha_is_7580(qdma->eth)) {
		msg1 = FIELD_PREP(EN7580_QDMA_ETH_TXMSG_NBOQ_MASK,
				  en7580_xsi ? 4 : dev->nbq) |
		       FIELD_PREP(EN7580_QDMA_ETH_TXMSG_FPORT_MASK, fport) |
		       FIELD_PREP(QDMA_ETH_TXMSG_METER_MASK, 0x7f);
		/* EN7580 XSI fast hook disables accounting groups. */
		if (en7580_xsi)
			msg1 |= GENMASK(9, 0);
	} else {
		msg1 = FIELD_PREP(QDMA_ETH_TXMSG_NBOQ_MASK, dev->nbq) |
		       FIELD_PREP(QDMA_ETH_TXMSG_FPORT_MASK, fport) |
		       FIELD_PREP(QDMA_ETH_TXMSG_METER_MASK, 0x7f);
	}
	if (airoha_is_7552(qdma->eth))
		msg1 |= QDMA_ETH_TXMSG_ACNT_G1_MASK |
			QDMA_ETH_TXMSG_ACNT_G0_MASK;

	if (airoha_tso_is_v2(qdma->eth) &&
	    (skb_is_nonlinear(skb) || skb_is_gso(skb))) {
		netdev_tx_t ret;

		ret = airoha_tso_xmit(skb, netdev,
				      qdma - &qdma->eth->qdma[0],
				      msg0, msg1);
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
	len = skb_headlen(skb);
	addr = dma_map_single(netdev->dev.parent, skb->data, len,
			      DMA_TO_DEVICE);
	if (unlikely(dma_mapping_error(netdev->dev.parent, addr)))
		goto error_unlock;

	e->dma_type = AIROHA_DMA_MAP_SINGLE;
	index = e - q->entry;

	while (true) {
		struct airoha_qdma_desc *desc = &q->desc[index];
		skb_frag_t *frag = &skb_shinfo(skb)->frags[i];
		u32 val;

		list_move_tail(&e->list, &tx_list);
		e->skb = i == nr_frags - 1 ? skb : NULL;
		e->dma_addr = addr;
		e->dma_len = len;

		e = list_first_entry(&q->tx_list, struct airoha_queue_entry,
				     list);
		index = e - q->entry;

		val = FIELD_PREP(QDMA_DESC_LEN_MASK, len);
		if (i < nr_frags - 1)
			val |= FIELD_PREP(QDMA_DESC_MORE_MASK, 1);
		WRITE_ONCE(desc->ctrl, cpu_to_le32(val));
		WRITE_ONCE(desc->addr, cpu_to_le32(addr));
		val = FIELD_PREP(QDMA_DESC_NEXT_ID_MASK, index);
		WRITE_ONCE(desc->data, cpu_to_le32(val));
		WRITE_ONCE(desc->msg0, cpu_to_le32(msg0));
		WRITE_ONCE(desc->msg1, cpu_to_le32(msg1));
		if (!airoha_is_7523(qdma->eth) && !airoha_is_7580(qdma->eth))
			WRITE_ONCE(desc->msg2, cpu_to_le32(0xffff));

		if (++i == nr_frags)
			break;

		len = skb_frag_size(frag);
		addr = skb_frag_dma_map(netdev->dev.parent, frag, 0, len,
					DMA_TO_DEVICE);
		if (unlikely(dma_mapping_error(netdev->dev.parent, addr)))
			goto error_unmap;

		e->dma_type = AIROHA_DMA_MAP_PAGE;
	}
	q->queued += i;

	skb_tx_timestamp(skb);
	netdev_tx_sent_queue(txq, skb->len);
	if (q->ndesc - q->queued < q->free_thr) {
		netif_tx_stop_queue(txq);
		q->txq_stopped = true;
	}

	if (netif_xmit_stopped(txq) || !netdev_xmit_more())
		airoha_qdma_rmw(qdma, REG_TX_CPU_IDX(qid),
				TX_RING_CPU_IDX_MASK,
				FIELD_PREP(TX_RING_CPU_IDX_MASK, index));

	spin_unlock_bh(&q->lock);
	rcu_read_unlock();

	return NETDEV_TX_OK;

error_unmap:
	list_for_each_entry(e, &tx_list, list)
		airoha_unmap_xmit_buf(dev->eth, e);
	list_splice(&tx_list, &q->tx_list);
error_unlock:
	spin_unlock_bh(&q->lock);
error:
	dev_kfree_skb_any(skb);
	netdev->stats.tx_dropped++;
	rcu_read_unlock();

	return NETDEV_TX_OK;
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

static int airoha_ethtool_get_sset_count(struct net_device *netdev, int sset)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	if (sset != ETH_SS_STATS)
		return -EOPNOTSUPP;

	return hweight32(dev->eth->fe_irq_mask) +
	       airoha_tso_get_sset_count(dev->eth);
}

static void airoha_ethtool_get_strings(struct net_device *netdev, u32 sset,
				       u8 *data)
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

static void airoha_ethtool_get_stats(struct net_device *netdev,
				     struct ethtool_stats *stats, u64 *data)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	int i;

	for (i = 0; i < ARRAY_SIZE(airoha_fe_irq_names); i++)
		if (dev->eth->fe_irq_mask & BIT(i))
			*data++ = atomic64_read(&dev->eth->fe_irq_stats[i]);
	airoha_tso_get_stats(dev->eth, data);
}

static void airoha_ethtool_get_drvinfo(struct net_device *netdev,
				       struct ethtool_drvinfo *info)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_eth *eth = dev->eth;

	strscpy(info->driver, eth->dev->driver->name, sizeof(info->driver));
	strscpy(info->bus_info, dev_name(eth->dev), sizeof(info->bus_info));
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
		stats->MulticastFramesXmittedOK = dev->stats.tx_multicast;
		stats->BroadcastFramesXmittedOK = dev->stats.tx_broadcast;
		stats->FramesReceivedOK = dev->stats.rx_ok_pkts;
		stats->OctetsReceivedOK = dev->stats.rx_ok_bytes;
		stats->BroadcastFramesReceivedOK = dev->stats.rx_broadcast;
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

static int airoha_qdma_set_chan_tx_sched(struct net_device *netdev,
					 int channel, enum tx_sched_mode mode,
					 const u16 *weights, u8 n_weights)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_qdma *qdma;
	int i;

	qdma = airoha_qdma_deref(dev);
	for (i = 0; i < AIROHA_NUM_QOS_QUEUES; i++)
		airoha_qdma_clear(qdma, REG_QUEUE_CLOSE_CFG(channel),
				  TXQ_DISABLE_CHAN_QUEUE_MASK(channel, i));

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
	u32 channel = TC_H_MIN(opt->classid) % AIROHA_NUM_QOS_CHANNELS;
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	int num_tx_queues = dev->eth->soc->num_tx_rings + channel + 1;
	struct airoha_qdma *qdma;
	int err;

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
	opt->qid = dev->eth->soc->num_tx_rings + channel;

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

	for (i = 0; i < qdma->eth->soc->num_rx_rings; i++) {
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
		return airoha_ppe_setup_tc_block_cb(&eth->ppe->dev, type_data);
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
	int num_tx_queues = dev->eth->soc->num_tx_rings;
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

	airoha_set_macaddr(dev, netdev->dev_addr);
	airoha_ppe_set_xmit_frame_size(dev);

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

	opt->qid = dev->eth->soc->num_tx_rings + channel;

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

static int airoha_dev_tc_setup(struct net_device *dev,
			       enum tc_setup_type type, void *type_data)
{
	struct airoha_gdm_dev *gdm = netdev_priv(dev);

	if (gdm->eth->soc->foe_format == AIROHA_FOE_FORMAT_V1) {
		if (type == TC_SETUP_BLOCK || type == TC_SETUP_FT)
			return airoha_ppe_setup_tc_block(gdm->eth->ppe, dev,
							 type_data);
		return -EOPNOTSUPP;
	}

	switch (type) {
	case TC_SETUP_QDISC_ETS:
		return airoha_tc_setup_qdisc_ets(dev, type_data);
	case TC_SETUP_QDISC_HTB:
		return airoha_tc_setup_qdisc_htb(dev, type_data);
	case TC_SETUP_BLOCK:
	case TC_SETUP_FT:
		return airoha_dev_setup_tc_block(dev, type_data);
	default:
		return -EOPNOTSUPP;
	}
}

static const struct net_device_ops airoha_netdev_ops = {
	.ndo_init		= airoha_dev_init,
	.ndo_open		= airoha_dev_open,
	.ndo_stop		= airoha_dev_stop,
	.ndo_change_mtu		= airoha_dev_change_mtu,
	.ndo_select_queue	= airoha_dev_select_queue,
	.ndo_features_check	= airoha_tso_features_check,
	.ndo_fix_features	= airoha_dev_fix_features,
	.ndo_set_features	= airoha_dev_set_features,
	.ndo_start_xmit		= airoha_dev_xmit,
	.ndo_get_stats64        = airoha_dev_get_stats64,
	.ndo_set_mac_address	= airoha_dev_set_macaddr,
	.ndo_setup_tc		= airoha_dev_tc_setup,
};

static const struct ethtool_ops airoha_ethtool_ops = {
	.get_drvinfo		= airoha_ethtool_get_drvinfo,
	.get_sset_count		= airoha_ethtool_get_sset_count,
	.get_strings		= airoha_ethtool_get_strings,
	.get_ethtool_stats	= airoha_ethtool_get_stats,
	.get_eth_mac_stats      = airoha_ethtool_get_mac_stats,
	.get_rmon_stats		= airoha_ethtool_get_rmon_stats,
	.get_link_ksettings	= phy_ethtool_get_link_ksettings,
	.get_link		= ethtool_op_get_link,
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

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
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

static int airoha_alloc_gdm_device(struct airoha_eth *eth,
				   struct airoha_gdm_port *port,
				   int nbq, struct device_node *np)
{
	bool legacy_qdma = airoha_has_legacy_qdma(eth);
	bool econet = airoha_is_econet(eth);
	struct net_device *netdev;
	struct airoha_gdm_dev *dev;
	unsigned int txqs, rxqs;
	int err, i;
	u8 index;

	if (legacy_qdma) {
		int id = port->id == AIROHA_GDM2_IDX;

		if (port->id > AIROHA_MAX_NUM_QDMA)
			return -EINVAL;

		txqs = airoha_qdma_num_channels(eth, id) * ECONET_NUM_QUEUES;
		rxqs = txqs;
	} else {
		txqs = eth->soc->num_tx_rings + AIROHA_NUM_QOS_CHANNELS;
		rxqs = eth->soc->num_rx_rings;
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
		netdev->hw_features = ECONET_ETH_HW_FEATURES;
		if (eth->ppe)
			netdev->hw_features |= NETIF_F_HW_TC;
		if (airoha_tso_is_v1(eth))
			netdev->hw_features |= AIROHA_QDMA_TSO_HW_FEATURES;
		netdev->features |= netdev->hw_features;
		netdev->vlan_features = netdev->hw_features;
	} else {
		netdev->max_mtu = AIROHA_MAX_MTU;
		netdev->hw_features = AIROHA_HW_FEATURES | NETIF_F_LRO;
		netdev->features |= AIROHA_HW_FEATURES;
		netdev->vlan_features = AIROHA_HW_FEATURES;
	}
	netdev->watchdog_timeo = 5 * HZ;
	if (airoha_tso_version(eth) != AIROHA_TSO_NONE)
		netif_set_tso_max_size(netdev, U16_MAX);
	SET_NETDEV_DEV(netdev, eth->dev);

	if (!legacy_qdma) {
		/* reserve hw queues for HTB offloading */
		err = netif_set_real_num_tx_queues(netdev,
						   eth->soc->num_tx_rings);
		if (err)
			return err;
	}

	err = of_get_ethdev_address(np, netdev);
	if (err) {
		if (err == -EPROBE_DEFER)
			return err;

		eth_hw_addr_random(netdev);
		dev_info(eth->dev, "generated random MAC address %pM\n",
			 netdev->dev_addr);
	}

	/* Allowed nbq for EN7581/EN7523 on GDM3 port start at 4
	 * (PCIe0=4, PCIe1=5, and USB=6 on EN7523).
	 */
	index = nbq;
	if (index && (airoha_is_7581(eth) || airoha_is_7523(eth)) &&
	    port->id == AIROHA_GDM3_IDX)
		index -= 4;

	if (index >= ARRAY_SIZE(port->devs) || port->devs[index]) {
		dev_err(eth->dev, "invalid nbq id: %d\n", nbq);
		return -EINVAL;
	}

	netdev->dev.of_node = of_node_get(np);
	dev = netdev_priv(netdev);
	u64_stats_init(&dev->stats.syncp);
	dev->txq_lock = devm_kzalloc_objs(eth->dev, *dev->txq_lock, txqs);
	if (!dev->txq_lock)
		return -ENOMEM;
	for (i = 0; i < txqs; i++)
		spin_lock_init(&dev->txq_lock[i]);
	dev->port = port;
	dev->eth = eth;
	dev->nbq = nbq;
	if (econet) {
		spin_lock_init(&dev->reg_lock);
		dev->g2_stats = port->id == AIROHA_GDM2_IDX;
		dev->fport = port->id;
		rcu_assign_pointer(dev->qdma,
				   &eth->qdma[port->id == AIROHA_GDM2_IDX]);
		if (port->id == AIROHA_GDM2_IDX)
			set_bit(AIROHA_DEV_F_WAN, &dev->flags);
	}
	if (airoha_gdm2_needs_linear_tx(dev)) {
		netdev->hw_features &= ~AIROHA_QDMA_TSO_HW_FEATURES;
		netdev->features &= ~AIROHA_QDMA_TSO_HW_FEATURES;
		netdev->vlan_features &= ~AIROHA_QDMA_TSO_HW_FEATURES;
	}
	port->devs[index] = dev;

	return 0;
}

static int airoha_alloc_gdm_port(struct airoha_eth *eth,
				 struct device_node *np)
{
	const __be32 *id_ptr = of_get_property(np, "reg", NULL);
	struct airoha_gdm_port *port;
	struct device_node *node;
	int err, nbq, p, d = 0;
	u32 id;

	if (!id_ptr) {
		dev_err(eth->dev, "missing gdm port id\n");
		return -EINVAL;
	}

	id = be32_to_cpup(id_ptr);
	p = id - 1;

	if (!id || id > eth->soc->max_gdm_ports) {
		dev_err(eth->dev, "invalid gdm port id: %d\n", id);
		return -EINVAL;
	}

	if (eth->ports[p]) {
		dev_err(eth->dev, "duplicate gdm port id: %d\n", id);
		return -EINVAL;
	}

	port = devm_kzalloc_obj(eth->dev, *port);
	if (!port)
		return -ENOMEM;

	port->id = id;
	INIT_DELAYED_WORK(&port->stats_work, airoha_gdm_stats_work);
	spin_lock_init(&port->stats_lock);
	eth->ports[p] = port;

	if (!airoha_has_legacy_qdma(eth)) {
		err = airoha_metadata_dst_alloc(port);
		if (err)
			return err;
	}

	/* Default nbq value to ensure backward compatibility */
	nbq = !airoha_is_econet(eth) && id == AIROHA_GDM3_IDX &&
	      (airoha_is_7581(eth) || airoha_is_7523(eth)) ? 4 : 0;

	for_each_child_of_node(np, node) {
		/* Multiple external serdes connected to the FE GDM port via an
		 * external arbiter.
		 */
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

		/* Verify the provided nbq parameter is valid */
		nbq = be32_to_cpup(nbq_ptr);
		err = eth->soc->ops.get_sport(port, nbq);
		if (err < 0) {
			of_node_put(node);
			return err;
		}

		err = airoha_alloc_gdm_device(eth, port, nbq, node);
		if (err) {
			of_node_put(node);
			return err;
		}
	}

	return !d ? airoha_alloc_gdm_device(eth, port, nbq, np) : 0;
}

static int airoha_register_gdm_devices(struct airoha_eth *eth)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
		struct airoha_gdm_port *port = eth->ports[i];
		int j;

		if (!port)
			continue;

		for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
			struct airoha_gdm_dev *dev = port->devs[j];
			struct net_device *netdev;
			int err;

			if (!dev)
				continue;

			netdev = netdev_from_priv(dev);
			err = register_netdev(netdev);
			if (err)
				return err;

#ifdef CONFIG_BQL
			if (airoha_has_legacy_qdma(eth) &&
			    airoha_is_lan_gdm_dev(dev)) {
				unsigned int q;

				for (q = 0; q < netdev->real_num_tx_queues; q++)
					netdev_get_tx_queue(netdev, q)->dql.min_limit =
						SZ_256K;
			}
#endif
		}
	}

	set_bit(DEV_STATE_REGISTERED, &eth->state);

	return 0;
}

static int airoha_probe(struct platform_device *pdev)
{
	struct reset_control_bulk_data *xsi_rsts;
	struct device_node *np;
	struct airoha_eth *eth;
	int i, err;

	eth = devm_kzalloc_obj(&pdev->dev, *eth);
	if (!eth)
		return -ENOMEM;

	eth->soc = of_device_get_match_data(&pdev->dev);
	if (!eth->soc)
		return -EINVAL;

	eth->dev = &pdev->dev;
	for (i = 0; i < ARRAY_SIZE(eth->fe_irq_stats); i++)
		atomic64_set(&eth->fe_irq_stats[i], 0);

	err = dma_set_mask_and_coherent(eth->dev, DMA_BIT_MASK(32));
	if (err) {
		dev_err(eth->dev, "failed configuring DMA mask\n");
		return err;
	}

	err = airoha_qdma_get_fwd_regions(eth);
	if (err)
		return err;

	eth->fe_regs = devm_platform_ioremap_resource_byname(pdev, "fe");
	if (IS_ERR(eth->fe_regs))
		return dev_err_probe(eth->dev, PTR_ERR(eth->fe_regs),
				     "failed to iomap fe regs\n");

	if (airoha_is_7523(eth) || airoha_is_7552(eth)) {
		eth->gdmp_regs =
			devm_platform_ioremap_resource_byname(pdev, "gdmp");
		if (IS_ERR(eth->gdmp_regs))
			return dev_err_probe(eth->dev, PTR_ERR(eth->gdmp_regs),
					     "failed to iomap gdmp regs\n");
	}

	eth->rsts[0].id = "fe";
	eth->rsts[1].id = "pdma";
	eth->rsts[2].id = "qdma";
	err = devm_reset_control_bulk_get_exclusive(eth->dev,
						    ARRAY_SIZE(eth->rsts),
						    eth->rsts);
	if (err) {
		dev_err(eth->dev, "failed to get bulk reset lines\n");
		return err;
	}

	if (eth->soc->num_xsi_rsts) {
		xsi_rsts = devm_kzalloc_objs(eth->dev, *xsi_rsts,
					     eth->soc->num_xsi_rsts);
		if (!xsi_rsts)
			return -ENOMEM;

		eth->xsi_rsts = xsi_rsts;
		for (i = 0; i < eth->soc->num_xsi_rsts; i++)
			eth->xsi_rsts[i].id = eth->soc->xsi_rsts_names[i];

		err = devm_reset_control_bulk_get_exclusive(eth->dev,
							    eth->soc->num_xsi_rsts,
							    eth->xsi_rsts);
		if (err) {
			dev_err(eth->dev, "failed to get bulk xsi reset lines\n");
			return err;
		}
	}

	eth->napi_dev = alloc_netdev_dummy(0);
	if (!eth->napi_dev)
		return -ENOMEM;

	/* Enable threaded NAPI by default */
	eth->napi_dev->threaded = true;
	strscpy(eth->napi_dev->name, "qdma_eth", sizeof(eth->napi_dev->name));
	platform_set_drvdata(pdev, eth);

	err = airoha_hw_init(pdev, eth);
	if (err)
		goto error_netdev_free;

	err = airoha_tso_init(eth);
	if (err)
		goto error_hw_cleanup;

	err = airoha_fe_irq_init(pdev, eth);
	if (err)
		goto error_tso_cleanup;

	for (i = 0; airoha_has_wed(eth); i++) {
		struct device_node *wed_np;

		wed_np = of_parse_phandle(pdev->dev.of_node, "airoha,wed", i);
		if (!wed_np)
			break;

		err = airoha_wed_add_hw(eth, wed_np, i);
		if (err)
			goto error_wed_exit;
	}

	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++) {
		airoha_qdma_start_napi(&eth->qdma[i]);
		if (!airoha_has_legacy_qdma(eth))
			airoha_qdma_set(&eth->qdma[i], REG_QDMA_GLOBAL_CFG,
					GLOBAL_CFG_TX_DMA_EN_MASK |
					GLOBAL_CFG_RX_DMA_EN_MASK);
	}
	set_bit(DEV_STATE_NAPI_STARTED, &eth->state);

	for_each_child_of_node(pdev->dev.of_node, np) {
		if (!of_device_is_compatible(np, "airoha,eth-mac"))
			continue;

		if (!of_device_is_available(np))
			continue;

		err = airoha_alloc_gdm_port(eth, np);
		if (err) {
			of_node_put(np);
			goto error_napi_stop;
		}
	}

	err = airoha_register_gdm_devices(eth);
	if (err)
		goto error_napi_stop;

	return 0;

error_napi_stop:
	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++) {
		airoha_qdma_stop_napi(&eth->qdma[i]);
		if (!airoha_has_legacy_qdma(eth))
			airoha_qdma_tx_cleanup(&eth->qdma[i]);
	}

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
		struct airoha_gdm_port *port = eth->ports[i];
		int j;

		if (!port)
			continue;

		for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
			struct airoha_gdm_dev *dev = port->devs[j];
			struct net_device *netdev;

			if (!dev)
				continue;

			netdev = netdev_from_priv(dev);
			if (netdev->reg_state == NETREG_REGISTERED)
				unregister_netdev(netdev);
			of_node_put(netdev->dev.of_node);
		}
		airoha_metadata_dst_free(port);
	}
error_wed_exit:
	airoha_wed_exit();
	airoha_fe_irq_cleanup(eth);
error_tso_cleanup:
	airoha_tso_cleanup(eth);
error_hw_cleanup:
	airoha_hw_cleanup(eth);
error_netdev_free:
	free_netdev(eth->napi_dev);
	platform_set_drvdata(pdev, NULL);

	return err;
}

static void airoha_remove(struct platform_device *pdev)
{
	struct airoha_eth *eth = platform_get_drvdata(pdev);
	int i;

	airoha_fe_irq_cleanup(eth);
	airoha_wed_exit();
	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++) {
		airoha_qdma_stop_napi(&eth->qdma[i]);
		if (!airoha_has_legacy_qdma(eth))
			airoha_qdma_tx_cleanup(&eth->qdma[i]);
	}

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
		struct airoha_gdm_port *port = eth->ports[i];
		int j;

		if (!port)
			continue;

		for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
			struct airoha_gdm_dev *dev = port->devs[j];
			struct net_device *netdev;

			if (!dev)
				continue;

			netdev = netdev_from_priv(dev);
			unregister_netdev(netdev);
			of_node_put(netdev->dev.of_node);
		}
		airoha_metadata_dst_free(port);
	}
	airoha_tso_cleanup(eth);
	airoha_hw_cleanup(eth);

	free_netdev(eth->napi_dev);
	platform_set_drvdata(pdev, NULL);
}

static const char * const en7581_xsi_rsts_names[] = {
	"xsi-mac",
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

static int airoha_en7581_get_dev_from_sport(struct airoha_qdma_desc *desc,
					    u16 *port, u16 *dev)
{
	u32 sport = FIELD_GET(QDMA_ETH_RXMSG_SPORT_MASK,
			      le32_to_cpu(READ_ONCE(desc->msg1)));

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
	"xsi-mac",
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

static int airoha_an7583_get_dev_from_sport(struct airoha_qdma_desc *desc,
					    u16 *port, u16 *dev)
{
	u32 sport = FIELD_GET(QDMA_ETH_RXMSG_SPORT_MASK,
			      le32_to_cpu(READ_ONCE(desc->msg1)));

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

static const char * const en7523_xsi_rsts_names[] = {
	"hsi0-mac",
	"hsi1-mac",
	"hsi-mac",
};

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
		return BIT(AIROHA_GDM2_IDX);
	case AIROHA_GDM3_IDX:
		if (nbq == 4)
			return XSI_PCIE0_VIP_PORT_MASK;
		if (nbq == 5)
			return XSI_PCIE1_VIP_PORT_MASK;
		if (nbq == 6)
			return XSI_USB_VIP_PORT_MASK;
		if (!nbq)
			return XSI_ETH_VIP_PORT_MASK;
		break;
	default:
		break;
	}

	return 0;
}

static int airoha_en7523_get_dev_from_sport(struct airoha_qdma_desc *desc,
					    u16 *port, u16 *dev)
{
	u32 sport = FIELD_GET(EN7523_QDMA_ETH_RXMSG_SPORT_MASK,
			      le32_to_cpu(READ_ONCE(desc->msg1)));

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

static const struct airoha_eth_soc_data en7523_soc_data = {
	.version = 0x7523,
	.xsi_rsts_names = en7523_xsi_rsts_names,
	.num_xsi_rsts = ARRAY_SIZE(en7523_xsi_rsts_names),
	.num_ppe = 1,
	.num_tx_rings = 8,
	.num_rx_rings = 16,
	.num_irq_banks = 2,
	.max_gdm_ports = 3,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_sram_entries = 512,
	.ppe_dram_entries = PPE_DRAM_NUM_ENTRIES,
	.ppe_stats_entries = 0,
	.ops = {
		.get_sport = airoha_en7523_get_sport,
		.get_vip_port = airoha_en7523_get_vip_port,
		.get_dev_from_sport = airoha_en7523_get_dev_from_sport,
	},
};

static const struct airoha_eth_soc_data en7581_soc_data = {
	.version = 0x7581,
	.xsi_rsts_names = en7581_xsi_rsts_names,
	.num_xsi_rsts = ARRAY_SIZE(en7581_xsi_rsts_names),
	.num_ppe = 2,
	.num_tx_rings = AIROHA_NUM_TX_RING,
	.num_rx_rings = AIROHA_NUM_RX_RING,
	.num_irq_banks = AIROHA_MAX_NUM_IRQ_BANKS,
	.max_gdm_ports = AIROHA_MAX_NUM_GDM_PORTS,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_sram_entries = PPE_SRAM_NUM_ENTRIES,
	.ppe_dram_entries = PPE_DRAM_NUM_ENTRIES,
	.ppe_stats_entries = PPE_STATS_NUM_ENTRIES,
	.ops = {
		.get_sport = airoha_en7581_get_sport,
		.get_vip_port = airoha_en7581_get_vip_port,
		.get_dev_from_sport = airoha_en7581_get_dev_from_sport,
	},
};

static const struct airoha_eth_soc_data an7583_soc_data = {
	.version = 0x7583,
	.xsi_rsts_names = an7583_xsi_rsts_names,
	.num_xsi_rsts = ARRAY_SIZE(an7583_xsi_rsts_names),
	.num_ppe = 1,
	.num_tx_rings = AIROHA_NUM_TX_RING,
	.num_rx_rings = AIROHA_NUM_RX_RING,
	.num_irq_banks = AIROHA_MAX_NUM_IRQ_BANKS,
	.max_gdm_ports = AIROHA_MAX_NUM_GDM_PORTS,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_sram_entries = PPE_SRAM_NUM_ENTRIES,
	.ppe_dram_entries = PPE_DRAM_NUM_ENTRIES,
	.ppe_stats_entries = 0,
	.ops = {
		.get_sport = airoha_an7583_get_sport,
		.get_vip_port = airoha_an7583_get_vip_port,
		.get_dev_from_sport = airoha_an7583_get_dev_from_sport,
	},
};

static int airoha_an7552_get_dev_from_sport(struct airoha_qdma_desc *desc,
					    u16 *port, u16 *dev)
{
	u32 sport = FIELD_GET(QDMA_ETH_RXMSG_SPORT_MASK,
			      le32_to_cpu(READ_ONCE(desc->msg1)));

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

static const struct airoha_eth_soc_data an7552_soc_data = {
	.version = 0x7552,
	.num_ppe = 1,
	.num_tx_rings = 8,
	.num_rx_rings = 16,
	.num_irq_banks = AIROHA_MAX_NUM_IRQ_BANKS,
	.max_gdm_ports = AIROHA_MAX_NUM_GDM_PORTS,
	.fe_irq_mask = FE_INT_ERROR_MASK | FE_INT_PSE_EXCEPTION,
	.pse_fq_cfg = AN7552_PSE_FQ_CFG,
	.ppe_sram_entries = 512,
	.ppe_dram_entries = PPE_DRAM_NUM_ENTRIES,
	.ppe_stats_entries = 0,
	.ops = {
		.get_sport = airoha_en7523_get_sport,
		.get_vip_port = airoha_en7523_get_vip_port,
		.get_dev_from_sport = airoha_an7552_get_dev_from_sport,
	},
};

static int airoha_en751221_get_sport(struct airoha_gdm_port *port, int nbq)
{
	return -EINVAL;
}

static bool econet_en751221_dsa_sport(u32 sport)
{
	return sport >= EN751221_DSA_SPORT_BASE &&
	       sport < EN751221_DSA_SPORT_BASE + EN751221_DSA_NUM_PORTS;
}

static int airoha_en751221_get_dev_from_sport(struct airoha_eth *eth, u32 sport,
					      u16 *port, u16 *dev)
{
	*dev = 0;

	if (sport == ECONET_FPORT_GDM2 || sport == ECONET_FPORT_QDMA1_CPU) {
		*port = AIROHA_GDM2_IDX - 1;
		return 0;
	}

	if (sport == ECONET_FPORT_GDM1 || sport == ECONET_FPORT_QDMA0_CPU ||
	    econet_en751221_dsa_sport(sport)) {
		*port = AIROHA_GDM1_IDX - 1;
		return 0;
	}

	/* Once generation-1 PPE is armed, search-miss or CPU-return frames may
	 * carry a PPE/non-GDM SPORT; return them on GDM1 so control traffic is
	 * not dropped.
	 */
	dev_info_ratelimited(eth->dev,
			     "EN751221 RX unexpected sport %#x, using GDM1\n",
			     sport);
	*port = AIROHA_GDM1_IDX - 1;
	return 0;
}

static const struct airoha_eth_soc_data en751221_soc_data = {
	.version = 0x7512,
	.mac_addr_mode = AIROHA_MAC_ADDR_GDM_MASK,
	.num_ppe = 1,
	.legacy_qdma = true,
	.num_rx_rings = ECONET_QDMA_NUM_CHAINS,
	.num_tx_rings = ECONET_QDMA_NUM_CHAINS,
	.num_tx_irqs = ECONET_QDMA_NUM_TX_DONE,
	.num_irq_banks = 1,
	.max_gdm_ports = 2,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_dram_entries = PPE_DRAM_NUM_ENTRIES,
	.foe_format = AIROHA_FOE_FORMAT_V1,
	.ppe_fport = EN751221_GDM_FPORT_PPE,
	.ppe_cpu_fport = {
		EN751221_GDM_FPORT_QDMA0_CPU,
		EN751221_GDM_FPORT_QDMA1_CPU,
	},
	.ops = {
		.get_sport = airoha_en751221_get_sport,
		.get_dev_from_legacy_sport = airoha_en751221_get_dev_from_sport,
	},
};

static int airoha_en7528_get_dev_from_sport(struct airoha_eth *eth, u32 sport,
					    u16 *port, u16 *dev)
{
	*dev = 0;

	switch (sport) {
	case ECONET_FPORT_GDM2:
	case ECONET_FPORT_QDMA1_CPU:
		*port = AIROHA_GDM2_IDX - 1;
		return 0;
	case ECONET_FPORT_GDM1:
	case ECONET_FPORT_QDMA0_CPU:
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

static const struct airoha_eth_soc_data en751627_soc_data = {
	.version = 0x7516,
	.mac_addr_mode = AIROHA_MAC_ADDR_GDM_MASK,
	.num_ppe = 1,
	.legacy_qdma = true,
	.tso_v1 = true,
	.ppe_datapath = true,
	.num_rx_rings = ECONET_QDMA_NUM_CHAINS,
	.num_tx_rings = ECONET_QDMA_NUM_CHAINS,
	.num_tx_irqs = ECONET_QDMA_NUM_TX_DONE,
	.num_irq_banks = AIROHA_MAX_NUM_IRQ_BANKS,
	.max_gdm_ports = 2,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_dram_entries = PPE_DRAM_NUM_ENTRIES,
	.foe_format = AIROHA_FOE_FORMAT_V1,
	.ppe_fport = EN751221_GDM_FPORT_PPE,
	.ppe_cpu_fport = {
		EN751221_GDM_FPORT_QDMA0_CPU,
		EN751221_GDM_FPORT_QDMA1_CPU,
	},
	.ops = {
		.get_sport = airoha_en751221_get_sport,
		.get_dev_from_legacy_sport = airoha_en7528_get_dev_from_sport,
	},
};

static const struct airoha_eth_soc_data en7528_soc_data = {
	.version = 0x7528,
	.mac_addr_mode = AIROHA_MAC_ADDR_GDM_MASK,
	.num_ppe = 1,
	.legacy_qdma = true,
	.tso_v1 = true,
	.ppe_datapath = true,
	.num_rx_rings = ECONET_QDMA_NUM_CHAINS,
	.num_tx_rings = ECONET_QDMA_NUM_CHAINS,
	.num_tx_irqs = ECONET_QDMA_NUM_TX_DONE,
	.num_irq_banks = AIROHA_MAX_NUM_IRQ_BANKS,
	.max_gdm_ports = 2,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_dram_entries = PPE_DRAM_NUM_ENTRIES,
	.foe_format = AIROHA_FOE_FORMAT_V1,
	.ppe_fport = EN751221_GDM_FPORT_PPE,
	.ppe_cpu_fport = {
		EN751221_GDM_FPORT_QDMA0_CPU,
		EN751221_GDM_FPORT_QDMA1_CPU,
	},
	.ops = {
		.get_sport = airoha_en751221_get_sport,
		.get_dev_from_legacy_sport = airoha_en7528_get_dev_from_sport,
	},
};

static int airoha_en7580_get_sport(struct airoha_gdm_port *port, int nbq)
{
	return -EINVAL;
}

static int airoha_en7580_get_dev_from_sport(struct airoha_qdma_desc *desc,
					    u16 *port, u16 *dev)
{
	u32 sport = FIELD_GET(EN7523_QDMA_ETH_RXMSG_SPORT_MASK,
			      le32_to_cpu(READ_ONCE(desc->msg1)));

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
		return -EINVAL;
	}

	return 0;
}

static const struct airoha_eth_soc_data en7580_soc_data = {
	.version = 0x7580,
	.num_ppe = 1,
	.tso_v1 = true,
	.num_tx_rings = 8,
	.num_tx_irqs = AIROHA_NUM_TX_IRQ,
	.num_rx_rings = 16,
	.num_irq_banks = AIROHA_MAX_NUM_IRQ_BANKS,
	.max_gdm_ports = 3,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.pse_fq_cfg = PSE_FQ_CFG,
	.ppe_sram_entries = 16 * 1024,
	.ppe_dram_entries = 16 * 1024,
	.ppe_stats_entries = 0,
	.foe_format = AIROHA_FOE_FORMAT_V2,
	.ops = {
		.get_sport = airoha_en7580_get_sport,
		.get_dev_from_sport = airoha_en7580_get_dev_from_sport,
	},
};

static const struct of_device_id of_airoha_match[] = {
	{ .compatible = "econet,en751221-eth", .data = &en751221_soc_data },
	{ .compatible = "econet,en751627-eth", .data = &en751627_soc_data },
	{ .compatible = "econet,en7528-eth", .data = &en7528_soc_data },
	{ .compatible = "econet,en7580-eth", .data = &en7580_soc_data },
	{ .compatible = "airoha,en7523-eth", .data = &en7523_soc_data },
	{ .compatible = "airoha,an7552-eth", .data = &an7552_soc_data },
	{ .compatible = "airoha,en7581-eth", .data = &en7581_soc_data },
	{ .compatible = "airoha,an7583-eth", .data = &an7583_soc_data },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_airoha_match);

static struct platform_driver airoha_driver = {
	.probe = airoha_probe,
	.remove = airoha_remove,
	.driver = {
		.name = KBUILD_MODNAME,
		.of_match_table = of_airoha_match,
	},
};
module_platform_driver(airoha_driver);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Lorenzo Bianconi <lorenzo@kernel.org>");
MODULE_DESCRIPTION("Ethernet driver for Airoha SoC");
