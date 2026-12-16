// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2024 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 */
#include <linux/bitops.h>
#include <linux/cleanup.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/tcp.h>
#include <linux/u64_stats_sync.h>
#include <linux/udp.h>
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

static unsigned int airoha_qdma_num_channels(struct airoha_eth *eth)
{
	return airoha_shared_irq(eth) ? ECONET_NUM_CHANNELS :
					AIROHA_NUM_QOS_CHANNELS;
}

static int airoha_qdma_rx_ndesc(struct airoha_qdma *qdma, int ring)
{
	if (!airoha_shared_irq(qdma->eth))
		return airoha_rx_dscp_num(ring);

	switch (ring) {
	case 0:
		return 512;
	case 1:
		return 256;
	case 2:
	case 5:
	case 6:
		return 64;
	case 15:
		return 128;
	default:
		return 16;
	}
}

static int airoha_qdma_tx_ndesc(struct airoha_qdma *qdma, int ring)
{
	if (!airoha_shared_irq(qdma->eth))
		return airoha_tx_dscp_num(ring);

	return ring ? 128 : 512;
}

static int airoha_qdma_irq_queue_len(struct airoha_qdma *qdma, int ring)
{
	if (airoha_shared_irq(qdma->eth))
		return 1024;

	return IRQ_QUEUE_LEN(ring);
}

static int airoha_qdma_irq_threshold(struct airoha_qdma *qdma)
{
	return airoha_shared_irq(qdma->eth) ? 16 : 1;
}

static int airoha_qdma_fwd_ndesc(struct airoha_qdma *qdma)
{
	return airoha_shared_irq(qdma->eth) ? 256 : HW_DSCP_NUM;
}

static int airoha_qdma_fwd_threshold(struct airoha_qdma *qdma)
{
	return airoha_shared_irq(qdma->eth) ? 32 : 128;
}

static unsigned int airoha_qdma_fwd_buf_size(struct airoha_qdma *qdma)
{
	if (!airoha_shared_irq(qdma->eth) && qdma->id)
		return AIROHA_MAX_PACKET_SIZE / 2;

	return AIROHA_MAX_PACKET_SIZE;
}

static inline u32 airoha_desc_read(struct airoha_eth *eth,
				   const __le32 *field)
{
	__le32 raw = READ_ONCE(*field);

	return airoha_shared_irq(eth) ? (__force u32)raw :
					le32_to_cpu(raw);
}

static inline void airoha_desc_write(struct airoha_eth *eth,
				     __le32 *field, u32 val)
{
	WRITE_ONCE(*field, airoha_shared_irq(eth) ? (__force __le32)val :
						   cpu_to_le32(val));
}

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
	/* EN7580 and AN7552 use two status/enable words per IRQ bank. */
	return (airoha_is_7580(qdma->eth) || airoha_is_7552(qdma->eth)) ?
	       2 : QDMA_INT_REG_MAX;
}

static u32 airoha_qdma_rx_irq_mask(struct airoha_qdma *qdma, int bank)
{
	/* 16-ring QDMA routes RX10..14 through the second IRQ bank. */
	if ((airoha_is_7523(qdma->eth) || airoha_is_7580(qdma->eth) ||
	     airoha_is_7552(qdma->eth)) && bank == 1)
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

static int econet_rx_ring_irq_bank(struct airoha_qdma *qdma, int ring)
{
	if (qdma->eth->soc->irq_banks <= 1)
		return 0;

	if (ring == 5)
		return 2;
	if (ring == 6)
		return 3;
	if (ring >= 10 && ring <= 14)
		return 1;

	return 0;
}

static u32 __iomem *econet_irq_status_reg(struct airoha_qdma *qdma,
					  int bank, int reg)
{
	u8 __iomem *base = qdma->regs;

	if (bank >= qdma->eth->soc->irq_banks || reg >= ECONET_QDMA_IRQ_REGS)
		return NULL;

	if (reg == 0)
		return (u32 __iomem *)(base + REG_ECONET_INT_STATUS);

	return (u32 __iomem *)(base +
	       (reg == 1 ? EN751627_QDMA_INT_STATUS1_OFFSET :
			   EN751627_QDMA_INT_STATUS2_OFFSET));
}

static u32 __iomem *econet_irq_enable_reg(struct airoha_qdma *qdma,
					  int bank, int reg)
{
	u8 __iomem *base = qdma->regs;

	if (bank >= qdma->eth->soc->irq_banks || reg >= ECONET_QDMA_IRQ_REGS)
		return NULL;

	/* EN7516/EN7527 INT1 keeps ENABLE0 at 0x54. The remaining
	 * INT1 registers and all INT2..INT4 enables live in 0x708..0x730.
	 */
	if (bank == 0 && reg == 0)
		return (u32 __iomem *)(base + REG_ECONET_INT_ENABLE);

	return (u32 __iomem *)(base + EN751627_QDMA_INT_ENABLE_BASE +
	       bank * EN751627_QDMA_INT_ENABLE_STRIDE + reg * sizeof(u32));
}

static void econet_qdma_set_irqmask(struct airoha_qdma *qdma, int bank, int reg,
				    u32 mask, bool enable)
{
	struct airoha_irq_bank *irq;

	if (WARN_ON_ONCE(bank < 0 || bank >= qdma->eth->soc->irq_banks))
		return;

	irq = &qdma->irq_banks[bank];

	if (WARN_ON_ONCE(reg < 0 || reg >= ECONET_QDMA_IRQ_REGS))
		return;

	guard(spinlock_irqsave)(&irq->irq_lock);

	if (enable)
		irq->irqmask[reg] |= mask;
	else
		irq->irqmask[reg] &= ~mask;

	if (WARN_ON_ONCE(!irq->mask_reg[reg]))
		return;

	writel(irq->irqmask[reg], irq->mask_reg[reg]);
	/* Read irq_enable register in order to guarantee the update above
	 * completes in the spinlock critical section.
	 */
	readl(irq->mask_reg[reg]);
}

static int airoha_set_macaddr(struct airoha_gdm_dev *dev, const u8 *addr)
{
	u8 ref_addr[ETH_ALEN] __aligned(2);
	struct airoha_eth *eth = dev->eth;
	u32 reg, val, lmin, lmax;
	int i;

	if (airoha_shared_irq(eth)) {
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

void airoha_set_gdm_port_fwd_cfg(struct airoha_eth *eth, u32 addr, u32 val)
{
	airoha_fe_rmw(eth, addr,
		      GDM_OCFQ_MASK | GDM_MCFQ_MASK | GDM_BCFQ_MASK |
		      GDM_UCFQ_MASK,
		      FIELD_PREP(GDM_OCFQ_MASK, val) |
		      FIELD_PREP(GDM_MCFQ_MASK, val) |
		      FIELD_PREP(GDM_BCFQ_MASK, val) |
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

	airoha_fe_rmw(eth, REG_CDM_VLAN_CTRL(1), CDM_VLAN_MASK,
		      FIELD_PREP(CDM_VLAN_MASK, 0x8100));

	airoha_fe_set(eth, REG_FE_CPORT_CFG, FE_CPORT_PAD);
}

static void airoha_fe_vip_setup(struct airoha_eth *eth)
{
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

	/* BOOTP (0x43, 0x44) are omitted from the EN751627/EN7528 VIP table. */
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

	/* ARP remains an FE VIP entry on EcoNet. */
	if (airoha_is_econet(eth)) {
		airoha_fe_wr(eth, REG_FE_VIP_PATN(1), ETH_P_ARP);
		airoha_fe_wr(eth, REG_FE_VIP_EN(1),
			     PATN_FCPU_EN_MASK | PATN_EN_MASK);
	}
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
		airoha_fe_wr(eth, REG_PSE_SHARE_USED_THD, 0x1e001f4);
		return 0;
	}

	/* modify hthd */
	fq_limit = airoha_fe_get(eth, PSE_FQ_CFG, PSE_FQ_LIMIT_MASK);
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

static bool airoha_fe_crsn_qsel_is_4bit(struct airoha_eth *eth)
{
	return airoha_is_7523(eth) || airoha_is_751627(eth) ||
	       airoha_is_7528(eth) || airoha_is_7580(eth);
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

		if (q1 >= eth->soc->rx_ring)
			q1 = CDM_CRSN_QSEL_Q1;
		if (q2 >= eth->soc->rx_ring)
			q2 = CDM_CRSN_QSEL_Q1;
		airoha_fe_set_crsn_qsel(eth, 1, qsel[i].crsn, q1);
		airoha_fe_set_crsn_qsel(eth, 2, qsel[i].crsn, q2);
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
		/* EN7523 packs LRO enable bits (24-27) and RXQ map in LRO_EN. */
		u32 rxq_mask = EN7523_LRO_RXQ_MASK(lro_queue_index);

		airoha_fe_rmw(eth, REG_CDM_LRO_EN(id),
			      EN7523_LRO_EN_MASK(lro_queue_index) | rxq_mask,
			      EN7523_LRO_EN_MASK(lro_queue_index) |
			      __field_prep(rxq_mask, qid));
	} else {
		airoha_fe_rmw(eth, REG_CDM_LRO_RXQ(id, lro_queue_index),
			      LRO_RXQ_MASK(lro_queue_index),
			      __field_prep(LRO_RXQ_MASK(lro_queue_index), qid));
		airoha_fe_set(eth, REG_CDM_LRO_EN(id), BIT(lro_queue_index));
	}
}

static void airoha_fe_lro_disable(struct airoha_eth *eth, int qdma_id)
{
	int i, id = qdma_id + 1;

	if (airoha_is_7523(eth)) {
		airoha_fe_clear(eth, REG_CDM_LRO_EN(id),
				EN7523_LRO_RXQ_EN_MASK |
				EN7523_LRO_ALL_RXQ_MASK);
		airoha_ppe_lro_flush(eth, qdma_id);
	} else if (airoha_is_7552(eth)) {
		/* Four-queue LRO uses only the first RXQ mapping register. */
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
	if (airoha_is_7523(eth))
		return airoha_fe_get(eth, REG_CDM_LRO_EN(qdma_id + 1),
				     EN7523_LRO_RXQ_EN_MASK);
	if (airoha_is_7552(eth))
		return airoha_fe_get(eth, REG_CDM_LRO_EN(qdma_id + 1),
				     AN7552_LRO_RXQ_EN_MASK);

	return airoha_fe_get(eth, REG_CDM_LRO_EN(qdma_id + 1),
			     LRO_RXQ_EN_MASK);
}

static void airoha_dev_lro_enable(struct airoha_gdm_dev *dev)
{
	struct airoha_qdma *qdma = airoha_qdma_deref(dev);
	struct airoha_eth *eth = qdma->eth;
	int qdma_id = qdma - &eth->qdma[0];
	int i, lro_queue_index = 0;

	if (airoha_fe_lro_is_enabled(eth, qdma_id))
		return;

	for (i = 0; i < eth->soc->rx_ring; i++) {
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

	if (status & FE_INT_PSE_EXCEPTION) {
		airoha_fe_clear(eth, REG_FE_INT_ENABLE, FE_INT_PSE_EXCEPTION);
		airoha_fe_rr(eth, REG_FE_INT_ENABLE);
		dev_err_ratelimited(eth->dev,
				    "PSE exception; FE exception interrupt masked\n");
	}

	/* MBI auto-aging events also occur during normal channel retirement. */
	if (status & ~(GDM2_RX_INTR1_MASK | GDM2_TX_INTR2_MASK |
		       FE_INT_PSE_EXCEPTION))
		dev_warn_ratelimited(eth->dev,
				     "FE interrupt status %#08x\n", status);

	return IRQ_HANDLED;
}

static int airoha_fe_irq_init(struct platform_device *pdev,
			      struct airoha_eth *eth)
{
	u32 mask = eth->soc->fe_irq_mask;
	int irq, err;

	if (eth->tso)
		mask |= FE_INT_TSO_MASK;

	/* Keep generations with unverified event maps disabled. */
	if (!mask)
		return 0;

	irq = platform_get_irq_byname_optional(pdev, "fe-error");
	if (irq == -ENXIO) {
		dev_warn(eth->dev,
			 "FE error IRQ missing; event monitoring disabled\n");
		return 0;
	}
	if (irq < 0)
		return dev_err_probe(eth->dev, irq,
				     "failed to get FE error IRQ\n");

	eth->fe_irq_mask = mask;

	err = request_irq(irq, airoha_fe_irq_handler, 0,
			  "airoha-fe-error", eth);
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

static void airoha_fe_pse_init(struct airoha_eth *eth)
{
	u32 reset = FE_RST_CORE_MASK;

	/* EN7523 and AN7552 extend the PSE pool with GDMP SRAM. */
	if (airoha_is_7523(eth)) {
		airoha_wr(eth->gdmp_regs, 0x74, 3);
		airoha_fe_wr(eth, EN7523_PSE_FQ_CFG, 0x500);
	} else if (airoha_is_7552(eth)) {
		airoha_wr(eth->gdmp_regs, 0x74, 3);
		airoha_fe_wr(eth, AN7552_PSE_FQ_CFG, 0x500);
	}

	if (!airoha_is_7552(eth))
		reset |= FE_RST_GDM3_MBI_ARB_MASK | FE_RST_GDM4_MBI_ARB_MASK;
	airoha_fe_wr(eth, REG_FE_RST_GLO_CFG, reset);
	usleep_range(1000, 2000);

	/* AN7552 uses a fixed threshold and keeps silicon OQ reservations. */
	if (airoha_is_7552(eth))
		airoha_fe_wr(eth, AN7552_PSE_SHARE_USED_THD, 0x01e001f4);
}

static void airoha_fe_pse_iq_init(struct airoha_eth *eth)
{
	u32 p5 = airoha_is_7528(eth) ? 0x80 : 0x40;

	airoha_fe_rmw(eth, REG_PSE_IQ_REV1, PSE_IQ_RES1_P2_MASK,
		      FIELD_PREP(PSE_IQ_RES1_P2_MASK, 0x10));
	airoha_fe_rmw(eth, REG_PSE_IQ_REV2,
		      PSE_IQ_RES2_P5_MASK | PSE_IQ_RES2_P4_MASK,
		      FIELD_PREP(PSE_IQ_RES2_P5_MASK, p5) |
		      FIELD_PREP(PSE_IQ_RES2_P4_MASK, 0x34));
}

static int airoha_fe_init(struct airoha_eth *eth)
{
	/* No FE event may be unmasked before airoha_fe_irq_init(). */
	if (eth->soc->fe_irq_mask) {
		airoha_fe_wr(eth, REG_FE_INT_ENABLE, 0);
		airoha_fe_rr(eth, REG_FE_INT_ENABLE);
	}

	/* Increase PSE free-queue pool to claim shared GDMP SRAM on EN7528,
	 * then pulse the FE soft-reset bits so the updated limit takes effect.
	 */
	if (airoha_is_7528(eth)) {
		airoha_fe_rmw(eth, REG_EN7528_PSE_FQFC_CFG,
			      EN7528_PSE_FQ_MAX_MASK,
			      FIELD_PREP(EN7528_PSE_FQ_MAX_MASK,
					 EN7528_PSE_FQ_MAX));
		airoha_fe_set(eth, REG_FE_RST_GLO_CFG, EN7528_FE_RST_CORE_MASK);
		airoha_fe_set(eth, REG_FE_RST_GLO_CFG, FE_RST_CORE_MASK);
		usleep_range(1000, 2000);

		airoha_fe_wr(eth, REG_EN7528_FE_MISC_CFG, 0x2);
		airoha_fe_rmw(eth, REG_CDM_FWD_CFG(2),
			      EN7528_CDM_OAM_QSEL_MASK,
			      FIELD_PREP(EN7528_CDM_OAM_QSEL_MASK, 15));
		airoha_fe_wr(eth, REG_EN7528_GDM2_TX_CHN_BUF,
			     EN7528_GDM2_TX_CHN_BUF_ENQ |
			     EN7528_GDM2_TX_CHN_BUF_DEQ);
	}

	if (airoha_is_econet(eth)) {
		airoha_fe_pse_iq_init(eth);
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

	if (airoha_is_7552(eth)) {
		/* Program 32-byte L2 space in 128-byte PSE pages before reset. */
		airoha_fe_rmw(eth, REG_FE_DMA_GLO_CFG,
			      FE_DMA_GLO_L2_SPACE_MASK | FE_DMA_GLO_PG_SZ_MASK,
			      FIELD_PREP(FE_DMA_GLO_L2_SPACE_MASK, 2) |
			      FE_DMA_GLO_PG_SZ_MASK);
		airoha_fe_pse_init(eth);
	} else {
		airoha_fe_pse_iq_init(eth);
	}

	/* enable FE copy engine for KA/DPI */
	airoha_fe_wr(eth, REG_FE_PCE_CFG,
		     airoha_is_7552(eth) ? 0 :
					   PCE_DPI_EN_MASK | PCE_KA_EN_MASK);
	/* set vip queue selection to ring 1 */
	airoha_fe_rmw(eth, REG_CDM_FWD_CFG(1),
		      airoha_is_7523(eth) ? EN7523_CDM_VIP_QSEL_MASK :
					    CDM_VIP_QSEL_MASK,
		      airoha_is_7523(eth) ?
		      FIELD_PREP(EN7523_CDM_VIP_QSEL_MASK, 0x4) :
		      FIELD_PREP(CDM_VIP_QSEL_MASK, 0x4));
	airoha_fe_rmw(eth, REG_CDM_FWD_CFG(2),
		      airoha_is_7523(eth) ? EN7523_CDM_VIP_QSEL_MASK :
					    CDM_VIP_QSEL_MASK,
		      airoha_is_7523(eth) ?
		      FIELD_PREP(EN7523_CDM_VIP_QSEL_MASK, 0x4) :
		      FIELD_PREP(CDM_VIP_QSEL_MASK, 0x4));
	if (!airoha_is_7552(eth)) {
		/* set GDM4 source interface offset to 8 */
		if (!airoha_is_7523(eth))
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
	if (!airoha_is_7552(eth))
		airoha_fe_pse_ports_init(eth);

	if (airoha_is_7581(eth) || airoha_is_7583(eth))
		airoha_fe_set(eth, REG_GDM_MISC_CFG,
			      GDM2_RDM_ACK_WAIT_PREF_MASK |
			      GDM2_CHN_VLD_MODE_MASK);
	airoha_fe_rmw(eth, REG_CDM_FWD_CFG(2),
		      airoha_is_7523(eth) ? EN7523_CDM_OAM_QSEL_MASK :
					    CDM_OAM_QSEL_MASK,
		      airoha_is_7523(eth) ?
		      FIELD_PREP(EN7523_CDM_OAM_QSEL_MASK, 15) :
		      FIELD_PREP(CDM_OAM_QSEL_MASK, 15));

	if (airoha_is_7523(eth))
		airoha_fe_rmw(eth, REG_QDMA_FC_WIFI_SP,
			      WIFI_OFFLOAD_FC_EN_MASK,
			      FIELD_PREP(WIFI_OFFLOAD_FC_EN_MASK, 1));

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
		if (airoha_is_7523(eth)) {
			airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM3_IDX),
				      GDM_PAD_EN_MASK | GDM_STRIP_CRC_MASK);
		} else {
			airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM3_IDX),
				      GDM_PAD_EN_MASK);
			airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM4_IDX),
				      GDM_PAD_EN_MASK);
		}

		/* Enable split for MIB counters for GDM3 and GDM4 */
		airoha_fe_set(eth, REG_FE_GDM_MIB_CFG(AIROHA_GDM3_IDX),
			      FE_GDM_TX_MIB_SPLIT_EN_MASK |
			      FE_GDM_RX_MIB_SPLIT_EN_MASK);
		airoha_fe_set(eth, REG_FE_GDM_MIB_CFG(AIROHA_GDM4_IDX),
			      FE_GDM_TX_MIB_SPLIT_EN_MASK |
			      FE_GDM_RX_MIB_SPLIT_EN_MASK);
	}

	airoha_fe_crsn_qsel_init(eth);

	/* AN7552 QDMA2 flow control uses PSE port 2, OQs 10 and 11. */
	if (airoha_is_7552(eth))
		airoha_fe_wr(eth, AN7552_QDMA2_FC_MAPPING5, 0x004b004a);

	if (airoha_is_7523(eth)) {
		int i;

		airoha_fe_wr(eth, REG_CDM_FAQ_CFG(1), 0x07c7);
		airoha_fe_wr(eth, REG_CDM_FAQ_THR_CFG(1), 0xc40007f0);
		airoha_fe_wr(eth, REG_CDM_FAQ_CFG(2), 0x07e7);
		airoha_fe_wr(eth, REG_CDM_FAQ_THR_CFG(2), 0xc40003f0);

		/* Flow-control all QDMA channels onto OQ 0 of GDM1 and GDM2. */
		for (i = 0; i < 4; i++) {
			airoha_fe_wr(eth, EN7523_QDMA_FC_MAPPING(i),
				     0x00200020);
			airoha_fe_wr(eth, EN7523_QDMA_FC_MAPPING(i) + 0x2000,
				     0x00400040);
		}
		/* Pace FE->GSW traffic to 1G (2500 B / 20 us). */
		airoha_fe_wr(eth, REG_FE_CPORT_SHPR_CFG,
			     BIT(31) | (2500 << 8) | (1 << 1));
	}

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
		airoha_fe_set(eth, REG_GDM_INGRESS_CFG(AIROHA_GDM1_IDX),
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

	if (nframes) {
		/* Publish descriptor contents before handing ownership to DMA. */
		dma_wmb();
		airoha_qdma_rmw(qdma, REG_RX_CPU_IDX(qid),
				RX_RING_CPU_IDX_MASK,
				FIELD_PREP(RX_RING_CPU_IDX_MASK, q->head));
	}

	return nframes;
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
		u32 max_agg = airoha_is_7523(q->qdma->eth) ?
			      EN7523_AIROHA_RXQ_LRO_MAX_AGG_COUNT :
			      AIROHA_RXQ_LRO_MAX_AGG_COUNT;

		agg_count = FIELD_GET(QDMA_ETH_RXMSG_AGG_COUNT_MASK, msg2);
		if (agg_count > max_agg)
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

static bool airoha_qdma_rx_checksum_ok(struct airoha_eth *eth,
				       struct airoha_qdma_desc *desc)
{
	u32 msg1 = le32_to_cpu(READ_ONCE(desc->msg1));
	u32 ip4, ip6, ip4_fault, l4_valid, l4_fault;

	if (airoha_is_7523(eth) || airoha_is_7580(eth)) {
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

static bool airoha_qdma_foe_entry_is_valid(struct airoha_eth *eth, u32 hash)
{
	return (airoha_is_7523(eth) || airoha_is_7580(eth)) ?
	       hash != EN7523_AIROHA_RXD4_FOE_ENTRY_INVALID :
	       hash != AN7581_AIROHA_RXD4_FOE_ENTRY_INVALID;
}

static struct airoha_qdma_desc *
airoha_qdma_rx_frame_desc(struct airoha_queue *q,
			  struct airoha_qdma_desc *desc,
			  struct airoha_qdma_desc *frame_desc)
{
	if (!airoha_is_7580(q->qdma->eth) && !airoha_is_7581(q->qdma->eth) &&
	    !airoha_is_7583(q->qdma->eth))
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

static bool airoha_qdma_should_check_ppe_skb(struct airoha_eth *eth,
					     u32 reason)
{
	if (reason == PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED)
		return true;

	if (!airoha_is_7523(eth) && !airoha_is_7552(eth))
		return false;

	return reason == PPE_CPU_REASON_HIT_UNBIND ||
	       reason == PPE_CPU_REASON_FOE_UNHIT;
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

		page = virt_to_head_page(e->buf);
		len = FIELD_GET(QDMA_DESC_LEN_MASK, desc_ctrl);
		data_len = q->skb ? AIROHA_RX_LEN(q->buf_size) : e->dma_len;
		if (!len || data_len < len)
			goto free_frag;

		/* Only the received bytes need invalidating. */
		dma_sync_single_for_cpu(eth->dev, e->dma_addr, len, dir);

		desc = airoha_qdma_rx_frame_desc(q, desc, &frame_desc);
		dev = airoha_qdma_get_gdm_dev(eth,
					      airoha_qdma_get_rx_sport(eth, desc));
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
			if ((netdev->features & NETIF_F_RXCSUM) &&
			    airoha_qdma_rx_checksum_ok(eth, desc))
				q->skb->ip_summed = CHECKSUM_UNNECESSARY;
			else
				q->skb->ip_summed = CHECKSUM_NONE;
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
			u32 msg0, sptag, sport;

			/* PPE module requires untagged packets to work
			 * properly and it provides DSA port index via the
			 * DMA descriptor. Report DSA tag to the DSA stack
			 * via skb dst info.
			 */
			msg0 = le32_to_cpu(READ_ONCE(desc->msg0));
			if (airoha_is_7580(eth)) {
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
			if (eth->ppe &&
			    ((airoha_is_7523(eth) &&
			      airoha_qdma_should_check_ppe_skb(eth, reason)) ||
			     (airoha_is_7552(eth) &&
			      reason == PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED)))
				airoha_ppe_check_lro(q->qdma, q->skb, hash);

			skb_set_hash(q->skb, jhash_1word(hash, 0),
				     PKT_HASH_TYPE_L4);

			if (eth->ppe &&
			    airoha_qdma_should_check_ppe_skb(eth, reason))
				airoha_ppe_check_skb(&eth->ppe->dev, q->skb,
						     hash, false);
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

static bool econet_rx_2b_offset(const struct airoha_qdma *qdma)
{
	return airoha_shared_irq(qdma->eth);
}

static int econet_rx_headroom(struct airoha_qdma *qdma)
{
	return econet_rx_2b_offset(qdma) ? NET_SKB_PAD : 0;
}

static void econet_fill_rx_queue(struct airoha_queue *q, u32 end_i)
{
	int rx_offset = econet_rx_2b_offset(q->qdma) ? NET_IP_ALIGN : 0;
	int headroom = econet_rx_headroom(q->qdma);
	u16 pkt_len = SKB_WITH_OVERHEAD(q->buf_size) - headroom - rx_offset;
	u32 cpu_i = q->legacy.cpu_i + 1;
	u32 ndesc = q->ndesc;
	u32 filled = 0;

	if (cpu_i == ndesc)
		cpu_i = 0;

	while (cpu_i != end_i) {
		struct airoha_queue_entry *e = &q->entry[cpu_i];
		struct airoha_qdma_desc *pdesc = &q->desc[cpu_i];
		struct page *page;
		int offset;

		page = page_pool_dev_alloc_frag(q->page_pool, &offset,
						q->buf_size);
		if (!page)
			break;

		WARN_ON_ONCE(e->dma_addr);
		e->buf = page_address(page) + offset;
		e->dma_addr = page_pool_get_dma_addr(page) + offset + headroom;
		e->dma_len = pkt_len;

		airoha_desc_write(q->qdma->eth, &pdesc->ctrl,
				  FIELD_PREP(QDMA_DESC_LEN_MASK, pkt_len));
		airoha_desc_write(q->qdma->eth, &pdesc->addr,
				  lower_32_bits(e->dma_addr));
		airoha_desc_write(q->qdma->eth, &pdesc->msg0, 0);

		filled++;
		if (++cpu_i == ndesc)
			cpu_i = 0;
	}

	if (!filled)
		return;

	cpu_i = cpu_i ? cpu_i - 1 : ndesc - 1;
	q->legacy.cpu_i = cpu_i;
	/* Publish refilled descriptors before handing ownership to DMA. */
	dma_wmb();
	airoha_qdma_wr(q->qdma, REG_ECONET_RX_CPU_IDX(q - q->qdma->q_rx),
		       cpu_i);
}

static void econet_qdma_rx_process_one(struct airoha_queue *q, u32 cpu_i,
				       enum dma_data_direction dir,
				       int headroom, int rx_offset)
{
	struct airoha_queue_entry *e = &q->entry[cpu_i];
	struct airoha_qdma_desc *rdesc = &q->desc[cpu_i];
	struct airoha_qdma *qdma = q->qdma;
	struct airoha_eth *eth = qdma->eth;
	struct airoha_gdm_dev *port;
	struct net_device *netdev;
	struct sk_buff *skb;
	struct page *page;
	dma_addr_t dma_addr;
	u32 ctrl, msg1, hash;
	u8 sport, reason;
	int len;

	ctrl = airoha_desc_read(eth, &rdesc->ctrl);
	msg1 = airoha_desc_read(eth, &rdesc->msg1);

	dma_addr = e->dma_addr;
	e->dma_addr = 0;

	len = FIELD_GET(QDMA_DESC_LEN_MASK, ctrl);
	if (unlikely(!len ||
		     len > SKB_WITH_OVERHEAD(q->buf_size) - headroom - rx_offset))
		goto return_page;

	if (WARN_ON_ONCE(ctrl & QDMA_DESC_MORE_MASK))
		goto return_page;

	dma_sync_single_for_cpu(eth->dev, dma_addr + rx_offset, len, dir);

	skb = napi_build_skb(e->buf, q->buf_size);
	if (unlikely(!skb))
		goto return_page;

	skb_reserve(skb, headroom + rx_offset);
	__skb_put(skb, len);
	skb_mark_for_recycle(skb);
	skb->ip_summed = CHECKSUM_NONE;
	skb_record_rx_queue(skb, q - &qdma->q_rx[0]);

	hash = FIELD_GET(ECONET_QDMA_ETH_RXMSG_PPE_ENTRY_MASK, msg1);
	reason = FIELD_GET(ECONET_QDMA_ETH_RXMSG_CRSN_MASK, msg1);
	sport = FIELD_GET(EN751627_QDMA_ETH_RXMSG_SPORT_MASK, msg1);
	port = airoha_qdma_get_gdm_dev(eth, sport);

	/* The PPE already forwarded the original frame; drop its keepalive copy. */
	if (unlikely(eth->soc->foe_version == AIROHA_FOE_VERSION_V1 &&
		     reason == AIROHA_PPE_CPU_REASON_KEEPALIVE_DUP_OLD_HDR)) {
		airoha_ppe_v1_check_skb(eth->ppe, skb, hash, reason);
		dev_kfree_skb(skb);
		return;
	}

	if (hash != ECONET_QDMA_ETH_RXMSG_PPE_ENTRY_MASK)
		skb_set_hash(skb, jhash_1word(hash, 0), PKT_HASH_TYPE_L4);

	if (eth->soc->foe_version == AIROHA_FOE_VERSION_V1)
		airoha_ppe_v1_check_skb(eth->ppe, skb, hash, reason);

	if (IS_ERR(port)) {
		dev_kfree_skb(skb);
		return;
	}

	netdev = netdev_from_priv(port);
	skb->dev = netdev;
	skb->protocol = eth_type_trans(skb, netdev);

	if ((netdev->features & NETIF_F_RXCSUM) &&
	    sport != ETX_FPORT_QDMA0_CPU &&
	    sport != ETX_FPORT_QDMA1_CPU &&
	    (msg1 & (ECONET_QDMA_ETH_RXMSG_IP4_MASK |
		     ECONET_QDMA_ETH_RXMSG_IP6_MASK)) &&
	    !(msg1 & (ECONET_QDMA_ETH_RXMSG_IP4F_MASK |
		      ECONET_QDMA_ETH_RXMSG_L4F_MASK)))
		skb->ip_summed = CHECKSUM_UNNECESSARY;

	napi_gro_receive(&q->napi, skb);
	return;

return_page:
	page = virt_to_head_page(e->buf);
	page_pool_put_full_page(q->page_pool, page, false);
}

static int econet_qdma_rx_process(struct airoha_queue *q, int budget)
{
	enum dma_data_direction dir = page_pool_get_dma_dir(q->page_pool);
	int rx_offset = econet_rx_2b_offset(q->qdma) ? NET_IP_ALIGN : 0;
	int headroom = econet_rx_headroom(q->qdma);
	u32 hardware_i = airoha_qdma_rr(q->qdma,
					REG_ECONET_RX_DMA_IDX(q - q->qdma->q_rx));
	u32 ndesc = q->ndesc;
	u32 cpu_i;
	int done;

	dma_rmb();
	cpu_i = q->legacy.next_i;

	for (done = 0; done < budget && cpu_i != hardware_i; done++) {
		u32 next_i = cpu_i + 1;

		if (next_i == ndesc)
			next_i = 0;
		if (done + 1 < budget && next_i != hardware_i)
			prefetch(q->entry[next_i].buf + headroom + rx_offset);

		econet_qdma_rx_process_one(q, cpu_i, dir, headroom, rx_offset);
		cpu_i = next_i;
	}

	WRITE_ONCE(q->legacy.next_i, cpu_i);

	return done;
}

static int airoha_qdma_rx_napi_poll(struct napi_struct *napi, int budget)
{
	struct airoha_queue *q = container_of(napi, struct airoha_queue, napi);
	struct airoha_qdma *qdma = q->qdma;
	bool shared_irq = airoha_shared_irq(qdma->eth);
	int cur, done = 0;

	do {
		cur = shared_irq ? econet_qdma_rx_process(q, budget - done) :
				   airoha_qdma_rx_process(q, budget - done);
		done += cur;
	} while (cur && done < budget);

	if (shared_irq) {
		u32 next_cpu;

		econet_fill_rx_queue(q, q->legacy.next_i);
		next_cpu = q->legacy.cpu_i + 1 == q->ndesc ?
			   0 : q->legacy.cpu_i + 1;
		/* Retry immediately if refill failed while hardware caught up. */
		if (q->legacy.next_i != next_cpu)
			return budget;
	}

	if (done < budget && napi_complete_done(napi, done)) {
		int qid = q - &qdma->q_rx[0];

		if (shared_irq) {
			int bank = econet_rx_ring_irq_bank(qdma, qid);

			if (qid < 2)
				econet_qdma_set_irqmask(qdma, bank, 0,
							ECONET_INT_RX_DONE(qid),
							true);
			else
				econet_qdma_set_irqmask(qdma, bank, 1,
							ECONET_INT1_RX_DONE(qid),
							true);
		} else {
			int i, intr_reg = qid < RX_DONE_HIGH_OFFSET ?
					  QDMA_INT_REG_IDX1 : QDMA_INT_REG_IDX2;

			for (i = 0; i < qdma->eth->soc->irq_banks; i++) {
				if (!(BIT(qid) & airoha_qdma_rx_irq_mask(qdma, i)))
					continue;

				airoha_qdma_irq_enable(&qdma->irq_banks[i],
						       intr_reg,
						       BIT(qid % RX_DONE_HIGH_OFFSET));
			}
		}
	}

	return done;
}

static int airoha_qdma_init_rx_queue(struct airoha_queue *q,
				     struct airoha_qdma *qdma, int ndesc)
{
	struct airoha_eth *eth = qdma->eth;
	bool shared_irq = airoha_shared_irq(eth);
	struct page_pool_params pp_params = {
		.pool_size = shared_irq ? ndesc : 256,
		.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		.dma_dir = DMA_FROM_DEVICE,
		.nid = NUMA_NO_NODE,
		.dev = eth->dev,
		.napi = &q->napi,
	};
	int qid = q - &qdma->q_rx[0], thr;
	bool lro_q = false;
	dma_addr_t dma_addr;

	q->qdma = qdma;
	if (!shared_irq)
		lro_q = airoha_qdma_is_lro_queue(q);

	q->entry = devm_kzalloc(eth->dev, ndesc * sizeof(*q->entry),
				GFP_KERNEL);
	if (!q->entry)
		return -ENOMEM;

	q->desc = dmam_alloc_coherent(eth->dev, ndesc * sizeof(*q->desc),
				      &dma_addr, GFP_KERNEL);
	if (!q->desc)
		return -ENOMEM;

	if (lro_q)
		pp_params.order = (airoha_is_7523(eth) || airoha_is_7552(eth)) ?
				  EN7523_AIROHA_LRO_PAGE_ORDER :
				  AIROHA_LRO_PAGE_ORDER;
	else
		pp_params.order = 0;
	pp_params.max_len = PAGE_SIZE << pp_params.order;

	q->page_pool = page_pool_create(&pp_params);
	if (IS_ERR(q->page_pool)) {
		int err = PTR_ERR(q->page_pool);

		q->page_pool = NULL;
		return err;
	}

	if (shared_irq)
		q->buf_size = AIROHA_MAX_PACKET_SIZE;
	else if (lro_q && airoha_is_7523(eth))
		q->buf_size = SKB_HEAD_ALIGN(EN7523_AIROHA_RXQ_LRO_MAX_AGG_SIZE);
	else if (lro_q && airoha_is_7552(eth))
		q->buf_size = SKB_HEAD_ALIGN(EN7523_AIROHA_RXQ_LRO_MAX_AGG_SIZE +
					     sizeof(struct skb_shared_info));
	else
		q->buf_size = lro_q ? pp_params.max_len : pp_params.max_len / 2;
	q->ndesc = ndesc;
	netif_napi_add(eth->napi_dev, &q->napi, airoha_qdma_rx_napi_poll);

	if (shared_irq) {
		int i;

		thr = clamp(ndesc >> 3, 1, 32);
		airoha_qdma_wr(qdma, REG_ECONET_RX_RING_BASE(qid),
			       lower_32_bits(dma_addr));

		/* Fill 1..ndesc-1 first, then slot 0. */
		econet_fill_rx_queue(q, 0);
		econet_fill_rx_queue(q, 1);
		for (i = 0; i < q->ndesc; i++)
			if (!q->entry[i].dma_addr)
				return -ENOMEM;
		q->legacy.next_i = 1;

		/* Hardware treats hwi == cpui as full; start hwi at 1. */
		airoha_qdma_wr(qdma, REG_ECONET_RX_DMA_IDX(qid), 1U);

		if (qid < 2) {
			u32 mask = qid ? ECONET_RX_RING1_MASK :
					 ECONET_RX_RING0_MASK;

			airoha_qdma_rmw(qdma, REG_ECONET_RX_RING_SIZE, mask,
					__field_prep(mask, ndesc));
			airoha_qdma_rmw(qdma, REG_ECONET_RX_RING_THR, mask,
					__field_prep(mask, thr));
		} else {
			airoha_qdma_rmw(qdma,
					REG_ECONET_RX_RING_SIZE_2_15(qid),
					EN751627_RX_RING_SIZE_MASK |
					EN751627_RX_RING_THR_MASK,
					FIELD_PREP(EN751627_RX_RING_SIZE_MASK, ndesc) |
					FIELD_PREP(EN751627_RX_RING_THR_MASK, thr));
		}

		return 0;
	}

	airoha_qdma_wr(qdma, REG_RX_RING_BASE(qid), dma_addr);
	airoha_qdma_rmw(qdma, REG_RX_RING_SIZE(qid),
			RX_RING_SIZE_MASK,
			FIELD_PREP(RX_RING_SIZE_MASK, ndesc));

	thr = clamp(ndesc >> 3, 1, 32);
	airoha_qdma_rmw(qdma, REG_RX_RING_SIZE(qid), RX_RING_THR_MASK,
			FIELD_PREP(RX_RING_THR_MASK, thr));
	airoha_qdma_rmw(qdma, REG_RX_DMA_IDX(qid), RX_RING_DMA_IDX_MASK,
			FIELD_PREP(RX_RING_DMA_IDX_MASK, q->head));
	if (lro_q || (airoha_is_7523(eth) && qid == 15))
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

	if (!q->page_pool)
		return;

	if (airoha_shared_irq(eth)) {
		int i;

		for (i = 0; i < q->ndesc; i++) {
			struct airoha_queue_entry *e = &q->entry[i];
			struct page *page;

			if (!e->dma_addr)
				continue;

			page = virt_to_head_page(e->buf);
			dma_sync_single_for_cpu(eth->dev, e->dma_addr,
						e->dma_len,
						page_pool_get_dma_dir(q->page_pool));
			page_pool_put_full_page(q->page_pool, page, false);
			e->dma_addr = 0;
			e->buf = NULL;
		}
		return;
	}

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
	bool shared_irq = airoha_shared_irq(qdma->eth);
	int i;

	for (i = 0; i < qdma->eth->soc->rx_ring; i++) {
		int err;

		if (!shared_irq && !(RX_DONE_INT_MASK & BIT(i))) {
			/* rx-queue not binded to irq */
			continue;
		}

		err = airoha_qdma_init_rx_queue(&qdma->q_rx[i], qdma,
						airoha_qdma_rx_ndesc(qdma, i));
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
	e->dma_addr = 0;
	e->dma_len = 0;
	e->dma_type = AIROHA_DMA_UNMAPPED;
}

static void airoha_tx_bql_flush(struct net_device *dev, u16 qid,
				unsigned int pkts, unsigned int bytes)
{
	struct airoha_gdm_dev *gdm;

	if (!dev || !pkts)
		return;

	gdm = netdev_priv(dev);
	spin_lock_bh(&gdm->tx_complete_lock);
	netdev_tx_completed_queue(netdev_get_tx_queue(dev, qid), pkts, bytes);
	spin_unlock_bh(&gdm->tx_complete_lock);
}

static int airoha_qdma_tx_napi_poll(struct napi_struct *napi, int budget)
{
	struct airoha_tx_irq_queue *irq_q;
	struct airoha_queue *locked_q = NULL;
	struct net_device *wake_dev = NULL, *bql_dev = NULL;
	struct sk_buff_head free_list;
	unsigned int bql_pkts = 0, bql_bytes = 0;
	int id, done = 0, irq_queued;
	struct airoha_qdma *qdma;
	struct airoha_eth *eth;
	struct sk_buff *skb;
	u16 bql_qid = 0;
	u32 status, head;
	bool shared_irq;

	irq_q = container_of(napi, struct airoha_tx_irq_queue, napi);
	qdma = irq_q->qdma;
	id = irq_q - &qdma->q_tx_irq[0];
	eth = qdma->eth;
	shared_irq = airoha_shared_irq(eth);
	__skb_queue_head_init(&free_list);

	status = airoha_qdma_rr(qdma, shared_irq ? REG_ECONET_IRQ_STATUS :
						   REG_IRQ_STATUS(id));
	head = FIELD_GET(IRQ_HEAD_IDX_MASK, status);
	head = head % irq_q->size;
	irq_queued = FIELD_GET(IRQ_ENTRY_LEN_MASK, status);
	/* The done queue entries/descriptors precede the producer update. */
	dma_rmb();

	while (irq_queued > 0 && done < budget) {
		struct airoha_qdma_desc *desc;
		struct airoha_queue_entry *e;
		struct airoha_queue *q;
		u32 qid, val, index, desc_ctrl;
		int retry;

		/* The IRQ status can become visible before the completion entry
		 * reaches coherent memory.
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

		/* Order the descriptor read after the completion queue entry. */
		dma_rmb();

		qid = shared_irq ? FIELD_GET(ECONET_QDMA_IRQ_RING_IDX_MASK, val) :
				   FIELD_GET(IRQ_RING_IDX_MASK, val);
		if (qid >= eth->soc->tx_ring)
			goto consume;

		q = &qdma->q_tx[qid];
		if (!q->ndesc)
			goto consume;

		index = shared_irq ? FIELD_GET(ECONET_QDMA_IRQ_DESC_IDX_MASK, val) :
				     FIELD_GET(IRQ_DESC_IDX_MASK, val);
		if (index >= q->ndesc)
			goto consume;

		if (locked_q != q) {
			if (locked_q)
				spin_unlock_bh(&locked_q->lock);
			spin_lock_bh(&q->lock);
			locked_q = q;
		}

		if (!q->queued)
			goto consume;

		e = &q->entry[index];
		if (!e->dma_len)
			goto consume;

		desc = &q->desc[index];
		desc_ctrl = airoha_desc_read(eth, &desc->ctrl);
		if (!(desc_ctrl & (QDMA_DESC_DONE_MASK | QDMA_DESC_DROP_MASK)))
			break;

		dma_rmb();
		skb = e->skb;
		airoha_unmap_xmit_buf(eth, e);
		e->skb = NULL;
		list_add_tail(&e->list, &q->tx_list);

		if (!shared_irq) {
			WRITE_ONCE(desc->msg0, 0);
			WRITE_ONCE(desc->msg1, 0);
		}
		q->queued--;

		if (skb)
			__skb_queue_tail(&free_list, skb);

		if (unlikely(q->txq_stopped) &&
		    q->ndesc - q->queued >= q->free_thr) {
			if (shared_irq) {
				if (!wake_dev)
					wake_dev = q->stopped_dev;
				q->stopped_dev = NULL;
				q->txq_stopped = false;
			} else {
				/* Since multiple net_device TX queues can share
				 * the same hw QDMA TX queue, wake all feeding
				 * net_device TX queues to avoid stalls.
				 */
				airoha_qdma_wake_netdev_txqs(q);
			}
		}
consume:
		WRITE_ONCE(irq_q->q[head], U32_MAX);
		head = (head + 1) % irq_q->size;
		irq_queued--;
		done++;
	}

	if (locked_q)
		spin_unlock_bh(&locked_q->lock);

	while ((skb = __skb_dequeue(&free_list)) != NULL) {
		u16 skb_qid = skb_get_queue_mapping(skb);

		if (bql_dev != skb->dev || bql_qid != skb_qid) {
			airoha_tx_bql_flush(bql_dev, bql_qid,
					    bql_pkts, bql_bytes);
			bql_dev = skb->dev;
			bql_qid = skb_qid;
			bql_pkts = 0;
			bql_bytes = 0;
		}
		bql_pkts++;
		bql_bytes += skb->len;
		napi_consume_skb(skb, budget);
	}
	airoha_tx_bql_flush(bql_dev, bql_qid, bql_pkts, bql_bytes);

	if (unlikely(wake_dev))
		netif_tx_wake_all_queues(wake_dev);

	if (done) {
		int i, len = done >> 7;

		/* Publish empty markers before returning entries to HW. */
		dma_wmb();

		if (shared_irq) {
			for (i = 0; i < len; i++) {
				airoha_qdma_rr(qdma, REG_ECONET_IRQ_CLEAR_LEN);
				airoha_qdma_wr(qdma, REG_ECONET_IRQ_CLEAR_LEN,
					       0x80U);
			}
			airoha_qdma_rr(qdma, REG_ECONET_IRQ_CLEAR_LEN);
			airoha_qdma_wr(qdma, REG_ECONET_IRQ_CLEAR_LEN,
				       done & 0x7f);
		} else {
			for (i = 0; i < len; i++)
				airoha_qdma_rmw(qdma, REG_IRQ_CLEAR_LEN(id),
						IRQ_CLEAR_LEN_MASK, 0x80);
			airoha_qdma_rmw(qdma, REG_IRQ_CLEAR_LEN(id),
					IRQ_CLEAR_LEN_MASK, (done & 0x7f));
		}
	}

	if (done < budget && napi_complete_done(napi, done)) {
		if (shared_irq)
			econet_qdma_set_irqmask(qdma, 0, 0,
						ECONET_INT_TX_DONE_MASK, true);
		else
			airoha_qdma_irq_enable(&qdma->irq_banks[0],
					       QDMA_INT_REG_IDX0,
					       TX_DONE_INT_MASK(id));
	}

	return done;
}

static int airoha_qdma_init_tx_queue(struct airoha_queue *q,
				     struct airoha_qdma *qdma, int size)
{
	struct airoha_eth *eth = qdma->eth;
	bool shared_irq = airoha_shared_irq(eth);
	int i, qid = q - &qdma->q_tx[0];
	dma_addr_t dma_addr;

	spin_lock_init(&q->lock);
	q->qdma = qdma;
	q->txq_stopped = false;
	q->stopped_dev = NULL;
	if (shared_irq)
		q->free_thr = airoha_tso_is_v1(eth) ? MAX_SKB_FRAGS + 2 : 2;
	else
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
		list_add_tail(&q->entry[i].list, &q->tx_list);
		if (!shared_irq)
			WRITE_ONCE(q->desc[i].ctrl,
				   cpu_to_le32(QDMA_DESC_DONE_MASK));
	}
	q->ndesc = size;

	if (shared_irq) {
		airoha_qdma_wr(qdma, REG_ECONET_TX_RING_BASE(qid),
			       lower_32_bits(dma_addr));
		airoha_qdma_wr(qdma, REG_ECONET_TX_CPU_IDX(qid), 0U);
		airoha_qdma_wr(qdma, REG_ECONET_TX_DMA_IDX(qid), 0U);
		return 0;
	}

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
	bool shared_irq = airoha_shared_irq(eth);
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

	if (shared_irq) {
		airoha_qdma_wr(qdma, REG_ECONET_TX_IRQ_BASE,
			       lower_32_bits(dma_addr));
		airoha_qdma_rmw(qdma, REG_ECONET_TX_IRQ_CFG,
				TX_IRQ_DEPTH_MASK | TX_IRQ_THR_MASK,
				FIELD_PREP(TX_IRQ_DEPTH_MASK, size) |
				FIELD_PREP(TX_IRQ_THR_MASK,
					   airoha_qdma_irq_threshold(qdma)));
		airoha_qdma_wr(qdma, REG_ECONET_IRQ_PTIME,
			       FIELD_PREP(ECONET_IRQ_PTIME_MASK, 5));
	} else {
		airoha_qdma_wr(qdma, REG_TX_IRQ_BASE(id), dma_addr);
		airoha_qdma_rmw(qdma, REG_TX_IRQ_CFG(id), TX_IRQ_DEPTH_MASK,
				FIELD_PREP(TX_IRQ_DEPTH_MASK, size));
		airoha_qdma_rmw(qdma, REG_TX_IRQ_CFG(id), TX_IRQ_THR_MASK,
				FIELD_PREP(TX_IRQ_THR_MASK,
					   airoha_qdma_irq_threshold(qdma)));
	}

	return 0;
}

static int airoha_qdma_init_tx(struct airoha_qdma *qdma)
{
	int i, err;

	for (i = 0; i < qdma->eth->soc->tx_irq; i++) {
		err = airoha_qdma_tx_irq_init(&qdma->q_tx_irq[i], qdma,
					      airoha_qdma_irq_queue_len(qdma, i));
		if (err)
			return err;
	}

	for (i = 0; i < qdma->eth->soc->tx_ring; i++) {
		err = airoha_qdma_init_tx_queue(&qdma->q_tx[i], qdma,
						airoha_qdma_tx_ndesc(qdma, i));
		if (err)
			return err;
	}

	return 0;
}

static void airoha_qdma_tx_cleanup(struct airoha_qdma *qdma)
{
	struct airoha_eth *eth = qdma->eth;
	bool shared_irq = airoha_shared_irq(eth);
	u32 status;
	int i;

	if (!shared_irq) {
		airoha_qdma_clear(qdma, REG_QDMA_GLOBAL_CFG,
				  GLOBAL_CFG_TX_DMA_EN_MASK);
		if (read_poll_timeout(airoha_qdma_rr, status,
				      !(status & GLOBAL_CFG_TX_DMA_BUSY_MASK),
				      USEC_PER_MSEC, 50 * USEC_PER_MSEC, true,
				      qdma, REG_QDMA_GLOBAL_CFG))
			dev_warn(eth->dev, "QDMA TX DMA busy timeout\n");
	}

	for (i = 0; qdma->q_tx && i < eth->soc->tx_ring; i++) {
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

			if (!shared_irq) {
				WRITE_ONCE(desc->ctrl, 0);
				WRITE_ONCE(desc->addr, 0);
				WRITE_ONCE(desc->data, 0);
				WRITE_ONCE(desc->msg0, 0);
				WRITE_ONCE(desc->msg1, 0);
				WRITE_ONCE(desc->msg2, 0);
			}

			if (skb) {
				if (!shared_irq && skb->dev) {
					struct airoha_gdm_dev *dev = netdev_priv(skb->dev);
					struct netdev_queue *txq;

					txq = skb_get_tx_queue(skb->dev, skb);
					spin_lock_bh(&dev->tx_complete_lock);
					netdev_tx_completed_queue(txq, 1, skb->len);
					spin_unlock_bh(&dev->tx_complete_lock);
				}
				dev_kfree_skb_any(skb);
				e->skb = NULL;
			}

			q->queued--;
		}
		q->txq_stopped = false;
		q->stopped_dev = NULL;

		if (!shared_irq) {
			if (!list_empty(&q->tx_list)) {
				struct airoha_queue_entry *e;

				e = list_first_entry(&q->tx_list,
						     struct airoha_queue_entry,
						     list);
				index = e - q->entry;
			}
			airoha_qdma_rmw(qdma, REG_TX_CPU_IDX(i),
					TX_RING_CPU_IDX_MASK,
					FIELD_PREP(TX_RING_CPU_IDX_MASK, index));
			airoha_qdma_rmw(qdma, REG_TX_DMA_IDX(i),
					TX_RING_DMA_IDX_MASK,
					FIELD_PREP(TX_RING_DMA_IDX_MASK, index));
		}

		spin_unlock_bh(&q->lock);
	}
}

/* QDMA consumes the raw bus address of the reserved payload region. */
static int airoha_qdma_get_fwd_mem(struct airoha_eth *eth, int id)
{
	struct device_node *node = eth->dev->of_node, *np;
	bool shared_irq = airoha_shared_irq(eth);
	struct reserved_mem *rmem;
	const char *name = id ? "qdma1-buf" : "qdma0-buf";
	int index;

	index = of_property_match_string(node, "memory-region-names", name);
	if (index < 0) {
		if (!shared_irq)
			return 0;

		return dev_err_probe(eth->dev, -EINVAL,
				     "missing %s memory-region\n", name);
	}

	np = of_parse_phandle(node, "memory-region", index);
	if (!np)
		return dev_err_probe(eth->dev, -EINVAL,
				     "invalid %s phandle\n", name);

	rmem = of_reserved_mem_lookup(np);
	if (shared_irq && !of_property_read_bool(np, "no-map"))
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

static int airoha_qdma_init_hfwd_queues(struct airoha_qdma *qdma)
{
	struct airoha_eth *eth = qdma->eth;
	bool shared_irq = airoha_shared_irq(eth);
	struct reserved_mem *rmem = qdma->fwd_mem;
	int profile_ndesc = airoha_qdma_fwd_ndesc(qdma);
	u32 status, buf_size, max_desc, lmgr_reg;
	int id = qdma - &eth->qdma[0];
	int size, num_desc;
	dma_addr_t dma_addr;

	buf_size = airoha_qdma_fwd_buf_size(qdma);
	max_desc = shared_irq ? FIELD_MAX(ECONET_LMGR_DESC_NUM_MASK) :
				FIELD_MAX(HW_FWD_DESC_NUM_MASK);
	if (rmem) {
		u64 count;

		if (!IS_ALIGNED(rmem->base, buf_size) ||
		    !IS_ALIGNED(rmem->size, buf_size))
			return dev_err_probe(eth->dev, -EINVAL,
					     "unaligned QDMA%d memory-region\n",
					     id);

		count = div_u64(rmem->size, buf_size);
		if (!count || count > max_desc)
			return dev_err_probe(eth->dev, -ERANGE,
					     "invalid QDMA%d HWFWD descriptor count\n",
					     id);

		dma_addr = rmem->base;
		num_desc = count;
		if (num_desc < profile_ndesc)
			dev_warn(eth->dev,
				 "QDMA%d HWFWD: %d descriptors instead of %d\n",
				 id, num_desc, profile_ndesc);
	} else {
		if (shared_irq)
			return -EINVAL;

		num_desc = profile_ndesc;
		size = buf_size * num_desc;
		if (!dmam_alloc_coherent(eth->dev, size, &dma_addr,
					 GFP_KERNEL))
			return -ENOMEM;
	}

	qdma->fwd_buf_size = buf_size;
	qdma->num_fwd_descs = num_desc;

	airoha_qdma_wr(qdma, shared_irq ? REG_ECONET_FWD_BUF_BASE :
					  REG_FWD_BUF_BASE,
		       lower_32_bits(dma_addr));

	size = num_desc * (shared_irq ? sizeof(struct econet_qdma_fwd_desc) :
					sizeof(struct airoha_qdma_fwd_desc));
	if (!dmam_alloc_coherent(eth->dev, size, &dma_addr, GFP_KERNEL))
		return -ENOMEM;

	airoha_qdma_wr(qdma, shared_irq ? REG_ECONET_FWD_DSCP_BASE :
					  REG_FWD_DSCP_BASE,
		       lower_32_bits(dma_addr));

	if (shared_irq) {
		airoha_qdma_rmw(qdma, REG_ECONET_HW_FWD_DSCP_CFG,
				HW_FWD_DSCP_PAYLOAD_SIZE_MASK |
				ECONET_HW_FWD_LOW_THR_MASK,
				FIELD_PREP(ECONET_HW_FWD_LOW_THR_MASK,
					   min_t(int,
						 airoha_qdma_fwd_threshold(qdma),
						 max_t(int, 1, num_desc >> 3))));

		lmgr_reg = REG_ECONET_LMGR_INIT_CFG;
		airoha_qdma_rmw(qdma, lmgr_reg,
				ECONET_LMGR_DESC_NUM_MASK |
				ECONET_LMGR_OVERHEAD_EN |
				ECONET_LMGR_OVERHEAD_MASK | LMGR_INIT_START,
				FIELD_PREP(ECONET_LMGR_DESC_NUM_MASK, num_desc) |
				ECONET_LMGR_OVERHEAD_EN |
				FIELD_PREP(ECONET_LMGR_OVERHEAD_MASK,
					   qdma->id == 0 ? 0x14 : 0x18) |
				LMGR_INIT_START);
	} else {
		/* QDMA0: 2KB. QDMA1: 1KB */
		airoha_qdma_rmw(qdma, REG_HW_FWD_DSCP_CFG,
				HW_FWD_DSCP_PAYLOAD_SIZE_MASK,
				FIELD_PREP(HW_FWD_DSCP_PAYLOAD_SIZE_MASK,
					   !!id));
		airoha_qdma_rmw(qdma, REG_FWD_DSCP_LOW_THR,
				FWD_DSCP_LOW_THR_MASK,
				FIELD_PREP(FWD_DSCP_LOW_THR_MASK,
					   airoha_qdma_fwd_threshold(qdma)));

		/* AN7552 clears LMGR_SRAM_MODE_MASK to use DRAM mode. */
		lmgr_reg = REG_LMGR_INIT_CFG;
		airoha_qdma_rmw(qdma, lmgr_reg,
				LMGR_INIT_START | LMGR_SRAM_MODE_MASK |
				HW_FWD_DESC_NUM_MASK,
				FIELD_PREP(HW_FWD_DESC_NUM_MASK, num_desc) |
				LMGR_INIT_START |
				(airoha_is_7552(eth) ? 0 : LMGR_SRAM_MODE_MASK));
	}

	return read_poll_timeout(airoha_qdma_rr, status,
				 !(status & LMGR_INIT_START), USEC_PER_MSEC,
				 30 * USEC_PER_MSEC, true, qdma, lmgr_reg);
}

static void airoha_qdma_init_qos(struct airoha_qdma *qdma)
{
	struct airoha_eth *eth = qdma->eth;
	u32 meter_cfg, meter_window, meter_timeslice;

	airoha_qdma_clear(qdma, REG_TXWRR_MODE_CFG, TWRR_WEIGHT_SCALE_MASK);
	airoha_qdma_set(qdma, REG_TXWRR_MODE_CFG, TWRR_WEIGHT_BASE_MASK);

	airoha_qdma_clear(qdma, REG_PSE_BUF_USAGE_CFG,
			  PSE_BUF_ESTIMATE_EN_MASK);

	meter_cfg = EGRESS_RATE_METER_EN_MASK |
		    EGRESS_RATE_METER_EQ_RATE_EN_MASK;
	meter_window = 0x1f;
	meter_timeslice = 0x7ff;

	/* EN7523 uses a shorter 4ms sampling window without EQ rate on WAN. */
	if (airoha_is_7523(eth) && qdma == &eth->qdma[1]) {
		meter_cfg &= ~EGRESS_RATE_METER_EQ_RATE_EN_MASK;
		meter_window = 20;
		meter_timeslice = 200;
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

static void airoha_qdma_set_rx_coalesce(struct airoha_qdma *qdma)
{
	u32 val;
	int i;

	if (airoha_shared_irq(qdma->eth)) {
		val = 0;
		if (qdma->rx_coal_frames || qdma->rx_coal_ticks) {
			if (qdma->q_rx[0].ndesc)
				val |= ECONET_RX0_DLY_INT_EN |
				       FIELD_PREP(ECONET_RX0_MAX_PINT_MASK,
						  qdma->rx_coal_frames) |
				       FIELD_PREP(ECONET_RX0_MAX_PTIME_MASK,
						  qdma->rx_coal_ticks);
			if (qdma->eth->soc->rx_ring > 1 && qdma->q_rx[1].ndesc)
				val |= ECONET_RX1_DLY_INT_EN |
				       FIELD_PREP(ECONET_RX1_MAX_PINT_MASK,
						  qdma->rx_coal_frames) |
				       FIELD_PREP(ECONET_RX1_MAX_PTIME_MASK,
						  qdma->rx_coal_ticks);
		}
		airoha_qdma_wr(qdma, REG_ECONET_RX_DELAY_INT_CFG, val);

		/* Keep RX2..RX15 delay interrupts disabled for low latency. */
		for (i = 2; i < qdma->eth->soc->rx_ring; i++)
			airoha_qdma_wr(qdma,
				       REG_ECONET_RX_DELAY_INT_CFG_2_15(i),
				       0U);
		return;
	}

	val = FIELD_PREP(RX_DELAY_INT_PINT_MASK, qdma->rx_coal_frames) |
	      FIELD_PREP(RX_DELAY_INT_PTIME_MASK, qdma->rx_coal_ticks);
	for (i = 0; i < qdma->eth->soc->rx_ring; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		airoha_qdma_rmw(qdma, REG_RX_DELAY_INT_IDX(i),
				RX_DELAY_INT_MASK, val);
	}
}

static int econet_qdma_hw_init(struct airoha_qdma *qdma)
{
	struct airoha_eth *eth = qdma->eth;
	u32 total_max, total_min, channel_max, channel_min;
	u32 queue_max, queue_min, physical_size, val, qcfg;
	int i;

	for (i = 0; i < eth->soc->irq_banks; i++) {
		int j;

		for (j = 0; j < ECONET_QDMA_IRQ_REGS; j++) {
			if (qdma->irq_banks[i].status_reg[j])
				writel(0xffffffffU,
				       qdma->irq_banks[i].status_reg[j]);
		}

		for (j = 0; j < ECONET_QDMA_IRQ_REGS; j++) {
			u32 mask = 0;
			int ring;

			if (!qdma->irq_banks[i].mask_reg[j])
				continue;

			if (j == 0 && i == 0) {
				mask = ECONET_INT_TX_DONE_MASK |
				       ECONET_INT_IRQ_FULL |
				       ECONET_INT_OVERFLOW |
				       ECONET_INT_TX_COHERENT_MASK;
				for (ring = 0; ring < 2 &&
				     ring < eth->soc->rx_ring; ring++)
					mask |= ECONET_INT_RX_DONE(ring) |
						ECONET_INT_RX_NO_DSCP(ring) |
						ECONET_INT_RX_COHERENT(ring);
			} else if (j > 0) {
				for (ring = 2; ring < eth->soc->rx_ring &&
				     ring < 16; ring++) {
					if (econet_rx_ring_irq_bank(qdma, ring) != i)
						continue;

					if (j == 1)
						mask |= ECONET_INT1_RX_DONE(ring) |
							ECONET_INT1_RX_NO_DSCP(ring);
					else
						mask |= ECONET_INT2_RX_COHERENT(ring);
				}
			}

			qdma->irq_banks[i].irqmask[j] = mask;
			writel(mask, qdma->irq_banks[i].mask_reg[j]);
		}
	}

	qcfg = ECONET_GLOBAL_CFG_MSG_WORD_SWAP |
	       GLOBAL_CFG_PAYLOAD_BYTE_SWAP_MASK | GLOBAL_CFG_IRQ0_EN_MASK |
	       GLOBAL_CFG_TX_WB_DONE_MASK |
	       FIELD_PREP(GLOBAL_CFG_MAX_ISSUE_NUM_MASK, 3) |
	       GLOBAL_CFG_RX_2B_OFFSET_MASK;
	if (airoha_is_751627(qdma->eth))
		qcfg |= GLOBAL_CFG_DSCP_BYTE_SWAP_MASK;
	if (qdma->id == 0)
		qcfg |= ECONET_GLOBAL_CFG_TX_IMMEDIATE_DONE;
	airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG, qcfg);

	airoha_qdma_set_rx_coalesce(qdma);

	val = airoha_qdma_rr(qdma, REG_ECONET_PSE_BUF_USAGE_CFG);
	if (qdma->id == 0) {
		val &= ~ECONET_PSE_BUF_ESTIMATE_EN;
	} else {
		u32 tot = airoha_is_7528(qdma->eth) ? EN7528_PSE_FQ_MAX : 0x80;

		val &= ~(ECONET_PSE_BUF_PREFETCH_EN |
			 ECONET_PSE_BUF_CHAN_THR_MASK |
			 ECONET_PSE_BUF_TOTAL_THR_MASK);
		val |= ECONET_PSE_BUF_CTRL_EN | ECONET_PSE_BUF_ESTIMATE_EN |
		       FIELD_PREP(ECONET_PSE_BUF_CHAN_THR_MASK, 0x20) |
		       FIELD_PREP(ECONET_PSE_BUF_TOTAL_THR_MASK, tot);
	}
	airoha_qdma_wr(qdma, REG_ECONET_PSE_BUF_USAGE_CFG, val);

	airoha_qdma_wr(qdma, REG_ECONET_TXWRR_MODE_CFG, TWRR_WEIGHT_BASE_MASK);

	val = ECONET_TX_RATE_METER_EN |
	      FIELD_PREP(ECONET_TX_RATE_METER_DIV_MASK, 2) |
	      FIELD_PREP(ECONET_TX_RATE_METER_SLICE_MASK, 4000);
	airoha_qdma_wr(qdma, REG_ECONET_TX_RATE_METER_CFG, val);

	/* Scale dynamic TXQ congestion control to the HWFWD pool (in 256B
	 * units) so PPE traffic does not latch queues in static drop mode.
	 */
	physical_size = qdma->num_fwd_descs * qdma->fwd_buf_size;
	total_max = min_t(u32, (physical_size - (physical_size >> 4)) >> 8,
			  U16_MAX);
	total_min = max_t(u32, total_max >> 1, 1);
	channel_max = total_max;
	channel_min = max_t(u32, total_max >> 2, 1);
	queue_max = max_t(u32, (total_max * 3) >> 2, 1);
	queue_min = max_t(u32, total_max >> 3, 1);

	airoha_qdma_wr(qdma, REG_ECONET_TXQ_DYN_TOTAL_THR,
		       FIELD_PREP(ECONET_TXQ_MAX_THR_MASK, total_max) |
		       FIELD_PREP(ECONET_TXQ_MIN_THR_MASK, total_min));
	airoha_qdma_wr(qdma, REG_ECONET_TXQ_DYN_CHAN_THR,
		       FIELD_PREP(ECONET_TXQ_MAX_THR_MASK, channel_max) |
		       FIELD_PREP(ECONET_TXQ_MIN_THR_MASK, channel_min));
	airoha_qdma_wr(qdma, REG_ECONET_TXQ_DYN_QUEUE_THR,
		       FIELD_PREP(ECONET_TXQ_MAX_THR_MASK, queue_max) |
		       FIELD_PREP(ECONET_TXQ_MIN_THR_MASK, queue_min));

	airoha_qdma_rmw(qdma, REG_ECONET_TXQ_CNGST_CFG,
			TXQ_CNGST_DROP_EN | TXQ_CNGST_DEI_DROP_EN |
			ECONET_TXQ_CNGST_DYN_EN |
			ECONET_TXQ_CNGST_RING_BLOCK_MASK |
			ECONET_TXQ_CNGST_DEI_SCALE_MASK |
			ECONET_TXQ_CNGST_UPD_WRR | ECONET_TXQ_CNGST_UPD_TXRX |
			ECONET_TXQ_CNGST_UPD_TICK | ECONET_TXQ_CNGST_TICK_MASK,
			TXQ_CNGST_DROP_EN | TXQ_CNGST_DEI_DROP_EN |
			ECONET_TXQ_CNGST_DYN_EN | ECONET_TXQ_CNGST_UPD_WRR |
			ECONET_TXQ_CNGST_UPD_TXRX | ECONET_TXQ_CNGST_UPD_TICK |
			FIELD_PREP(ECONET_TXQ_CNGST_TICK_MASK, 250));

	airoha_qdma_clear(qdma, REG_ECONET_CHAN_RATE_LIMIT_EN, GENMASK(4, 0));

	return 0;
}

static int airoha_qdma_hw_init(struct airoha_qdma *qdma)
{
	bool compact_irq;
	int i;

	if (airoha_shared_irq(qdma->eth))
		return econet_qdma_hw_init(qdma);

	compact_irq = airoha_qdma_irq_reg_count(qdma) == 2;

	if (compact_irq) {
		for (i = 0; i < airoha_qdma_irq_reg_count(qdma); i++)
			airoha_qdma_wr(qdma, REG_INT_STATUS(i), 0xffffffff);
	}

	for (i = 0; i < qdma->eth->soc->irq_banks; i++) {
		u32 mask = airoha_qdma_rx_irq_mask(qdma, i);

		if (!compact_irq)
			airoha_qdma_wr(qdma, REG_INT_STATUS(i), 0xffffffff);
		/* setup rx irqs */
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX0,
				       INT_RX0_MASK(mask));
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX1,
				       INT_RX1_MASK(mask));
		if (compact_irq)
			continue;

		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX2,
				       INT_RX2_MASK(RX_IRQ_BANK_PIN_MASK(i)));
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX3,
				       INT_RX3_MASK(RX_IRQ_BANK_PIN_MASK(i)));
	}
	/* setup tx irqs */
	airoha_qdma_irq_enable(&qdma->irq_banks[0], QDMA_INT_REG_IDX0,
			       TX_COHERENT_LOW_INT_MASK | INT_TX_MASK);
	if (!compact_irq)
		airoha_qdma_irq_enable(&qdma->irq_banks[0], QDMA_INT_REG_IDX4,
				       TX_COHERENT_HIGH_INT_MASK);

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

		if (airoha_is_7523(qdma->eth)) {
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

	/* RX interrupt coalescing through the QDMA delay interrupt */
	airoha_qdma_set_rx_coalesce(qdma);

	/* EN7523: block on congestion; dropping costs TCP retransmits. */
	if (airoha_is_7523(qdma->eth))
		airoha_qdma_clear(qdma, REG_TXQ_CNGST_CFG,
				  TXQ_CNGST_DROP_EN | TXQ_CNGST_DEI_DROP_EN);
	else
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

	for (i = 0; rx_intr_mask && i < qdma->eth->soc->rx_ring; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		if (rx_intr_mask & BIT(i))
			napi_schedule(&qdma->q_rx[i].napi);
	}

	if (intr[0] & INT_TX_MASK) {
		for (i = 0; i < qdma->eth->soc->tx_irq; i++) {
			if (!(intr[0] & TX_DONE_INT_MASK(i)))
				continue;

			airoha_qdma_irq_disable(irq_bank, QDMA_INT_REG_IDX0,
						TX_DONE_INT_MASK(i));
			napi_schedule(&qdma->q_tx_irq[i].napi);
		}
	}

	return IRQ_HANDLED;
}

static irqreturn_t econet_irq_handler(int irq_num, void *dev_instance)
{
	struct airoha_irq_bank *irq = dev_instance;
	struct airoha_qdma *qdma = irq->qdma;
	bool napi_ready;
	bool handled = false;
	int i;

	napi_ready = test_bit(DEV_STATE_INITIALIZED, &qdma->eth->state) &&
		     test_bit(DEV_STATE_NAPI_STARTED, &qdma->eth->state);

	guard(spinlock)(&irq->irq_lock);

	for (i = 0; i < ECONET_QDMA_IRQ_REGS; i++) {
		unsigned long regval;
		u32 disable_int = 0;
		u8 bit;

		if (!irq->status_reg[i] || !irq->mask_reg[i])
			continue;

		regval = readl(irq->status_reg[i]);
		regval &= irq->irqmask[i];
		if (!regval)
			continue;

		handled = true;
		writel((u32)regval, irq->status_reg[i]);

		if (!napi_ready)
			continue;

		if (i == 0) {
			int ring;

			for (ring = 0; ring < 2; ring++) {
				u32 mask = ECONET_INT_RX_DONE(ring);

				if (!(regval & mask))
					continue;
				if (ring < qdma->eth->soc->rx_ring &&
				    qdma->q_rx[ring].ndesc) {
					napi_schedule_irqoff(&qdma->q_rx[ring].napi);
					disable_int |= mask;
				}
			}

			if (regval & ECONET_INT_TX_DONE_MASK) {
				napi_schedule_irqoff(&qdma->q_tx_irq[0].napi);
				disable_int |= regval & ECONET_INT_TX_DONE_MASK;
			}
		} else if (i == 1) {
			unsigned long rx_done = regval & ECONET_INT1_RX_DONE_MASK;

			for_each_set_bit(bit, &rx_done, 14) {
				int ring = bit + 2;

				if (ring < qdma->eth->soc->rx_ring &&
				    qdma->q_rx[ring].ndesc) {
					napi_schedule_irqoff(&qdma->q_rx[ring].napi);
					disable_int |= BIT(bit);
				}
			}
		}

		if (disable_int) {
			irq->irqmask[i] &= ~disable_int;
			writel(irq->irqmask[i], irq->mask_reg[i]);
		}
	}

	return handled ? IRQ_HANDLED : IRQ_NONE;
}

static int airoha_qdma_init_irq_banks(struct platform_device *pdev,
				      struct airoha_qdma *qdma)
{
	struct airoha_eth *eth = qdma->eth;
	bool shared_irq = airoha_shared_irq(eth);
	int i, id = qdma - &eth->qdma[0];

	if (shared_irq && eth->soc->irq_banks > ECONET_MAX_QDMA_IRQS)
		return -EINVAL;

	qdma->irq_banks = devm_kcalloc(eth->dev, eth->soc->irq_banks,
				       sizeof(*qdma->irq_banks), GFP_KERNEL);
	if (!qdma->irq_banks)
		return -ENOMEM;

	for (i = 0; i < eth->soc->irq_banks; i++) {
		struct airoha_irq_bank *irq_bank = &qdma->irq_banks[i];
		int err, j, irq_index = shared_irq ? id * eth->soc->irq_banks + i :
						     4 * id + i;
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
			return dev_err_probe(eth->dev, irq_bank->irq,
					     "failed to get QDMA%d IRQ bank %d (%s)\n",
					     id, i, irq_name);

		if (shared_irq) {
			for (j = 0; j < ECONET_QDMA_IRQ_REGS; j++) {
				irq_bank->status_reg[j] =
					econet_irq_status_reg(qdma, i, j);
				irq_bank->mask_reg[j] =
					econet_irq_enable_reg(qdma, i, j);
			}
		} else if (airoha_is_7552(eth)) {
			for (j = 0; j < airoha_qdma_irq_reg_count(qdma); j++)
				airoha_qdma_wr(qdma, REG_INT_ENABLE(i, j), 0);
		}

		name = devm_kasprintf(eth->dev, GFP_KERNEL,
				      KBUILD_MODNAME ".%d", irq_index);
		if (!name)
			return -ENOMEM;

		err = devm_request_irq(eth->dev, irq_bank->irq,
				       shared_irq ? econet_irq_handler :
						    airoha_irq_handler,
				       IRQF_SHARED, name, irq_bank);
		if (err)
			return err;
	}

	return 0;
}

static int airoha_qdma_init(struct platform_device *pdev,
			    struct airoha_eth *eth,
			    struct airoha_qdma *qdma)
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

	mutex_init(&qdma->legacy_lock);
	qdma->eth = eth;
	qdma->id = id;
	qdma->num_channels = airoha_qdma_num_channels(eth);

	if (airoha_shared_irq(eth)) {
		/* Coalesce up to 16 RX frames or 80 us (4 * 20 us) on RX0/RX1. */
		qdma->rx_coal_frames = 16;
		qdma->rx_coal_ticks = 4;
		airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG, 0);
	} else if (airoha_is_7552(eth)) {
		airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG, 0);
	}

	qdma->q_tx = devm_kcalloc(eth->dev, eth->soc->tx_ring,
				  sizeof(*qdma->q_tx), GFP_KERNEL);
	if (!qdma->q_tx)
		return -ENOMEM;

	qdma->q_rx = devm_kcalloc(eth->dev, eth->soc->rx_ring,
				  sizeof(*qdma->q_rx), GFP_KERNEL);
	if (!qdma->q_rx)
		return -ENOMEM;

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
	bool shared_irq = airoha_shared_irq(eth);
	int i;

	if (!qdma->eth)
		return;

	if (shared_irq) {
		u32 qcfg;

		mutex_lock(&qdma->legacy_lock);
		WARN_ON_ONCE(qdma->users);
		qcfg = airoha_qdma_rr(qdma, REG_QDMA_GLOBAL_CFG);
		qcfg &= ~(GLOBAL_CFG_IRQ0_EN_MASK | GLOBAL_CFG_RX_DMA_EN_MASK |
			  GLOBAL_CFG_TX_DMA_EN_MASK);
		airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG, qcfg);

		for (i = 0; qdma->irq_banks && i < eth->soc->irq_banks; i++) {
			struct airoha_irq_bank *irq = &qdma->irq_banks[i];
			int j;

			for (j = 0; j < ECONET_QDMA_IRQ_REGS; j++) {
				irq->irqmask[j] = 0;
				if (irq->mask_reg[j])
					writel(0U, irq->mask_reg[j]);
			}
			if (irq->irq > 0)
				synchronize_irq(irq->irq);
		}
	} else if (airoha_is_7523(eth) || airoha_is_7580(eth) ||
		   airoha_is_7552(eth)) {
		if (!IS_ERR_OR_NULL(qdma->regs))
			airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG, 0);
		if (qdma->irq_banks) {
			for (i = 0; i < eth->soc->irq_banks; i++) {
				struct airoha_irq_bank *bank = &qdma->irq_banks[i];
				int j;

				if (!bank->qdma)
					continue;

				for (j = 0; j < airoha_qdma_irq_reg_count(qdma); j++)
					airoha_qdma_irq_disable(bank, j,
								U32_MAX);
				if (bank->irq > 0)
					synchronize_irq(bank->irq);
			}
		}
	} else if (test_bit(DEV_STATE_INITIALIZED, &eth->state)) {
		u32 status;

		airoha_qdma_clear(qdma, REG_QDMA_GLOBAL_CFG,
				  GLOBAL_CFG_RX_DMA_EN_MASK);
		if (read_poll_timeout(airoha_qdma_rr, status,
				      !(status & GLOBAL_CFG_RX_DMA_BUSY_MASK),
				      USEC_PER_MSEC, 50 * USEC_PER_MSEC, true,
				      qdma, REG_QDMA_GLOBAL_CFG))
			dev_warn(eth->dev, "QDMA RX DMA busy timeout\n");
	}

	for (i = 0; qdma->q_rx && i < eth->soc->rx_ring; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		netif_napi_del(&qdma->q_rx[i].napi);
		airoha_qdma_cleanup_rx_queue(&qdma->q_rx[i]);
		if (qdma->q_rx[i].page_pool) {
			page_pool_destroy(qdma->q_rx[i].page_pool);
			qdma->q_rx[i].page_pool = NULL;
		}
	}

	for (i = 0; i < eth->soc->tx_irq; i++) {
		if (!qdma->q_tx_irq[i].size)
			continue;

		netif_napi_del(&qdma->q_tx_irq[i].napi);
	}

	if (shared_irq) {
		airoha_qdma_tx_cleanup(qdma);
		mutex_unlock(&qdma->legacy_lock);
	}
}

static void airoha_qdma_start(struct airoha_qdma *qdma)
{
	u32 qcfg;

	if (!airoha_shared_irq(qdma->eth))
		return;

	guard(mutex)(&qdma->legacy_lock);
	if (qdma->users++ > 0)
		return;

	qcfg = airoha_qdma_rr(qdma, REG_QDMA_GLOBAL_CFG);
	qcfg |= GLOBAL_CFG_RX_DMA_EN_MASK | GLOBAL_CFG_TX_DMA_EN_MASK;
	airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG, qcfg);
}

static void airoha_qdma_stop(struct airoha_qdma *qdma)
{
	u32 qcfg;

	if (!airoha_shared_irq(qdma->eth))
		return;

	guard(mutex)(&qdma->legacy_lock);
	if (WARN_ON_ONCE(qdma->users <= 0))
		return;
	if (--qdma->users > 0)
		return;

	qcfg = airoha_qdma_rr(qdma, REG_QDMA_GLOBAL_CFG);
	qcfg &= ~(GLOBAL_CFG_RX_DMA_EN_MASK | GLOBAL_CFG_TX_DMA_EN_MASK);
	airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG, qcfg);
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

	/* Release internal HSI MAC resets owned by the EN7523 Ethernet node. */
	if (airoha_is_7523(eth) && eth->soc->num_xsi_rsts) {
		err = reset_control_bulk_deassert(eth->soc->num_xsi_rsts,
						  eth->xsi_rsts);
		if (err)
			return err;
	}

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
	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++)
		airoha_qdma_cleanup(eth, &eth->qdma[i]);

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

	for (i = 0; i < qdma->eth->soc->tx_irq; i++)
		napi_enable(&qdma->q_tx_irq[i].napi);

	for (i = 0; i < qdma->eth->soc->rx_ring; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		napi_enable(&qdma->q_rx[i].napi);
	}
}

static void airoha_qdma_stop_napi(struct airoha_qdma *qdma)
{
	int i;

	for (i = 0; i < qdma->eth->soc->tx_irq; i++)
		napi_disable(&qdma->q_tx_irq[i].napi);

	for (i = 0; i < qdma->eth->soc->rx_ring; i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		napi_disable(&qdma->q_rx[i].napi);
	}
}

static void econet_update_mib_hist(struct airoha_gdm_dev *dev, bool tx)
{
	struct airoha_eth *eth = dev->eth;
	unsigned int id = dev->port->id;
	u64 *hist = tx ? dev->stats.tx_len : dev->stats.rx_len;
	u32 runt = tx ? REG_FE_GDM_TX_ETH_RUNT_CNT(id) :
			REG_FE_GDM_RX_ETH_RUNT_CNT(id);
	u32 base = tx ? REG_FE_GDM_TX_ETH_E64_CNT_L(id) :
			REG_FE_GDM_RX_ETH_E64_CNT_L(id);
	u32 long_reg = tx ? REG_FE_GDM_TX_ETH_LONG_CNT(id) :
			    REG_FE_GDM_RX_ETH_LONG_CNT(id);
	int i;

	hist[0] += airoha_fe_rr(eth, runt);
	for (i = 0; i < ARRAY_SIZE(dev->stats.tx_len) - 1; i++)
		hist[i] += airoha_fe_rr(eth, base + i * sizeof(u32));
	hist[i] += airoha_fe_rr(eth, long_reg);
}

static void econet_update_hw_stats(struct airoha_gdm_dev *dev)
{
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	unsigned int id = port->id;

	guard(spinlock_bh)(&port->stats_lock);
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

		econet_update_mib_hist(dev, true);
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

		econet_update_mib_hist(dev, false);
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

static void airoha_update_hw_stats(struct airoha_gdm_dev *dev)
{
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	u32 val, i = 0;
	u64 data;

	if (airoha_is_econet(eth)) {
		econet_update_hw_stats(dev);
		return;
	}

	spin_lock_bh(&port->stats_lock);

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

	spin_unlock_bh(&port->stats_lock);
}

/* Sample 32-bit byte counters before they wrap, independent of readers. */
static void airoha_gdm_stats_work(struct work_struct *work)
{
	struct airoha_gdm_port *port;
	int i;

	port = container_of(to_delayed_work(work), struct airoha_gdm_port,
			    stats_work);

	for (i = 0; i < ARRAY_SIZE(port->devs); i++) {
		if (!port->devs[i])
			continue;

		airoha_update_hw_stats(port->devs[i]);
		break;
	}

	schedule_delayed_work(&port->stats_work, HZ);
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

static void airoha_dev_set_xmit_frame_size(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	airoha_ppe_set_xmit_frame_size(dev);
	if (!airoha_is_lan_gdm_dev(dev)) {
		/* WAN_MTU0 gates the egress L2 frame length for wan-port
		 * forwarding (HIT_BIND_EXCEED_MTU). Account for Ethernet
		 * header, VLAN/PPPoE tags and FCS.
		 */
		u32 wan_mtu = netdev->mtu + ETH_HLEN + 2 * VLAN_HLEN +
			      8 /* PPPoE */ + ETH_FCS_LEN;

		airoha_fe_rmw(dev->eth, REG_WAN_MTU0, WAN_MTU0_MASK,
			      FIELD_PREP(WAN_MTU0_MASK, wan_mtu));
	}
}

static u16 econet_gdm_oversize_len(struct airoha_gdm_dev *dev, int mtu)
{
	u16 len = ETH_HLEN + mtu + ETH_FCS_LEN;

	if (dev->fport == ETX_FPORT_GDM1)
		len = max_t(u16, len, ECONET_GDM1_LONG_LEN);

	return len;
}

static int airoha_dev_open(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	struct airoha_qdma *qdma;
	u32 pse_port;
	int qdma_id, err;

	if (airoha_is_econet(eth)) {
		bool dsa = netdev_uses_dsa(netdev);
		u16 oversize_len;

		qdma = airoha_qdma_deref(dev);
		scoped_guard(spinlock, &dev->reg_lock) {
			if (airoha_shared_irq(eth) &&
			    dev->fport == ETX_FPORT_GDM1) {
				u32 reg = REG_GDM_FWD_CFG(port->id);

				if (dsa)
					airoha_fe_rmw(eth, reg,
						      ECONET_GDM_UNTAG_EN |
						      ECONET_GDM_STAG_EN,
						      ECONET_GDM_STAG_EN);
				else
					airoha_fe_clear(eth, reg,
							ECONET_GDM_STAG_EN);

				airoha_fe_rmw(eth, REG_CDM_CSG_CFG(port->id),
					      ECONET_CDM_STAG_EN,
					      dsa ? ECONET_CDM_STAG_EN : 0);
			}

			if (airoha_is_7580(eth))
				airoha_fe_rmw(eth, REG_GDM_INGRESS_CFG(port->id),
					      GDM_STAG_EN_MASK,
					      dsa ? GDM_STAG_EN_MASK : 0);
			else
				airoha_fe_wr(eth, REG_GDM_INGRESS_CFG(port->id),
					     dsa);

			oversize_len = econet_gdm_oversize_len(dev,
							       netdev->mtu);
			airoha_fe_rmw(eth, REG_GDM_LEN_CFG(port->id),
				      GDM_SHORT_LEN_MASK | GDM_LONG_LEN_MASK,
				      FIELD_PREP(GDM_SHORT_LEN_MASK, 60) |
				      FIELD_PREP(GDM_LONG_LEN_MASK,
						 oversize_len));
		}

		airoha_qdma_start(qdma);
		netif_tx_start_all_queues(netdev);
		if (!port->stats_users++)
			schedule_delayed_work(&port->stats_work, HZ);

		return 0;
	}

	pse_port = eth->soc->num_ppe ? FE_PSE_PORT_PPE1 :
		   (airoha_is_lan_gdm_dev(dev) ? FE_PSE_PORT_CDM1 :
						 FE_PSE_PORT_CDM2);

	/* LRO is configured on the QDMA and it is shared between all
	 * the devices using it. Refuse to open a second device on the
	 * same QDMA if LRO is enabled on any device sharing it or if
	 * this device has LRO enabled in its feature set.
	 */
	qdma = airoha_qdma_deref(dev);
	qdma_id = qdma - &qdma->eth->qdma[0];

	if (qdma->users > 1 && !airoha_is_7523(eth) &&
	    (airoha_fe_lro_is_enabled(qdma->eth, qdma_id) ||
	     (netdev->features & NETIF_F_GRO_HW))) {
		netdev_warn(netdev, "required to disable LRO on QDMA%d\n",
			    qdma_id);
		return -EBUSY;
	}

	netif_tx_start_all_queues(netdev);
	err = airoha_set_vip_for_gdm_port(dev, true);
	if (err) {
		netif_tx_disable(netdev);
		return err;
	}

	if (netdev_uses_dsa(netdev) || port->id > 2)
		airoha_fe_set(qdma->eth, REG_GDM_INGRESS_CFG(port->id),
			      GDM_STAG_EN_MASK);
	else
		airoha_fe_clear(qdma->eth, REG_GDM_INGRESS_CFG(port->id),
				GDM_STAG_EN_MASK);

	airoha_dev_set_xmit_frame_size(netdev);
	port->users++;

	if (!airoha_is_lan_gdm_dev(dev) &&
	    airoha_ppe_is_enabled(qdma->eth, 1))
		pse_port = FE_PSE_PORT_PPE2;
	airoha_set_gdm_port_fwd_cfg(qdma->eth, REG_GDM_FWD_CFG(port->id),
				    pse_port);

	if ((netdev->features & NETIF_F_GRO_HW) &&
	    (qdma->users <= 1 || airoha_is_7523(eth)))
		airoha_dev_lro_enable(dev);

	/* Open/stop are serialized by RTNL; the worker takes stats_lock. */
	if (!port->stats_users++)
		schedule_delayed_work(&port->stats_work, HZ);

	return 0;
}

static int airoha_dev_stop(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;

	if (!--port->stats_users)
		cancel_delayed_work_sync(&port->stats_work);

	netif_tx_disable(netdev);
	airoha_tso_flush(dev->eth, netdev);
	if (airoha_is_econet(dev->eth)) {
		struct airoha_qdma *qdma = airoha_qdma_deref(dev);

		scoped_guard(spinlock, &dev->reg_lock) {
			if (airoha_is_7580(dev->eth))
				airoha_fe_clear(dev->eth,
						REG_GDM_INGRESS_CFG(port->id),
						GDM_STAG_EN_MASK);
			else
				airoha_fe_wr(dev->eth,
					     REG_GDM_INGRESS_CFG(port->id), 0);
			if (airoha_shared_irq(dev->eth) &&
			    dev->fport == ETX_FPORT_GDM1) {
				airoha_fe_clear(dev->eth,
						REG_GDM_FWD_CFG(port->id),
						ECONET_GDM_STAG_EN);
				airoha_fe_clear(dev->eth,
						REG_CDM_CSG_CFG(port->id),
						ECONET_CDM_STAG_EN);
			}
		}

		airoha_qdma_stop(qdma);
		return 0;
	}

	airoha_set_vip_for_gdm_port(dev, false);

	if (--port->users)
		airoha_ppe_set_xmit_frame_size(dev);
	else
		airoha_set_gdm_port_fwd_cfg(dev->eth,
					    REG_GDM_FWD_CFG(port->id),
					    FE_PSE_PORT_DROP);

	if (netdev->features & NETIF_F_GRO_HW)
		airoha_dev_lro_disable(dev);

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
	       ((airoha_is_7581(eth) || airoha_is_7523(eth)) ? 4 : 3) : 0;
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
	if (airoha_is_7523(eth)) {
		u32 pse_port;

		airoha_fe_rmw(eth, REG_FE_WAN_PORT, WAN1_MASK,
			      FIELD_PREP(WAN1_MASK, 0x10));
		airoha_fe_rmw(eth, REG_FE_WAN_PORT, WAN1_EN_MASK,
			      FIELD_PREP(WAN1_EN_MASK, 1));
		if (!eth->soc->num_ppe)
			pse_port = airoha_is_lan_gdm_dev(dev) ?
				   FE_PSE_PORT_CDM1 : FE_PSE_PORT_CDM2;
		else if (airoha_ppe_is_enabled(eth, 1))
			pse_port = FE_PSE_PORT_PPE2;
		else
			pse_port = FE_PSE_PORT_PPE1;
		airoha_set_gdm_port_fwd_cfg(eth,
					    REG_GDM_FWD_CFG(dev->port->id),
					    pse_port);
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
	if (netdev->features & NETIF_F_GRO_HW)
		airoha_dev_lro_enable(dev);
}

static int airoha_dev_init(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;

	if (airoha_is_econet(dev->eth)) {
		struct airoha_qdma *qdma = airoha_qdma_deref(dev);
		u8 cpu_fport;
		int err;

		netdev->irq = qdma->irq_banks[0].irq;
		err = airoha_set_macaddr(dev, netdev->dev_addr);
		if (err)
			return err;

		/* Route each GDM port to the CPU side of its matching QDMA. */
		cpu_fport = dev->fport == ETX_FPORT_GDM2 ?
			    ETX_FPORT_QDMA1_CPU : ETX_FPORT_QDMA0_CPU;
		scoped_guard(spinlock, &dev->reg_lock) {
			u32 addr = REG_GDM_FWD_CFG(port->id);
			bool shared_irq = airoha_shared_irq(dev->eth);

			airoha_set_gdm_port_fwd_cfg(dev->eth, addr, cpu_fport);
			/* Bit 25 is DROP_OVERSIZE on newer GDMs, but UNTAG_EN
			 * on EN751627; clear it so bootloaders do not strip
			 * special tags.
			 */
			airoha_fe_rmw(dev->eth, addr,
				      shared_irq ? ECONET_GDM_UNTAG_EN :
						   GDM_DROP_OVERSIZE_MASK,
				      shared_irq ? 0 : GDM_DROP_OVERSIZE_MASK);
		}

		if (dev->fport == ETX_FPORT_GDM1) {
			scoped_guard(spinlock, &dev->reg_lock) {
				airoha_fe_rmw(dev->eth,
					      REG_CDM_CSG_CFG(port->id),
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

	airoha_update_hw_stats(dev);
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
		if (!airoha_is_econet(dev->eth) || dev->g2_stats) {
			storage->multicast = dev->stats.rx_multicast;
			storage->rx_crc_errors = dev->stats.rx_crc_error;
		}
	} while (u64_stats_fetch_retry(&dev->stats.syncp, start));
}

static int airoha_dev_change_mtu(struct net_device *netdev, int mtu)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_gdm_port *port = dev->port;

	WRITE_ONCE(netdev->mtu, mtu);
	if (airoha_is_econet(dev->eth)) {
		u16 len = econet_gdm_oversize_len(dev, mtu);

		guard(spinlock)(&dev->reg_lock);
		airoha_fe_rmw(dev->eth, REG_GDM_LEN_CFG(port->id),
			      GDM_LONG_LEN_MASK,
			      FIELD_PREP(GDM_LONG_LEN_MASK, len));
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
	queue %= dev->eth->soc->tx_ring;

	return queue < netdev->num_tx_queues ? queue : 0;
}

static void airoha_qdma_skb_meta_init(struct airoha_qdma_skb_meta *meta)
{
	memset(meta, 0, sizeof(*meta));
	meta->channel = AIROHA_MTK_INVALID_CHANNEL;
}

static void airoha_qdma_skb_get_mtk_meta(struct sk_buff *skb,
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
	    skb_headlen(skb) < ETH_HLEN + MTK_HDR_LEN)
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

	meta->mtk_tag = tag;
#else
	airoha_qdma_skb_meta_init(meta);
#endif
}

int airoha_get_fe_port(struct airoha_gdm_dev *dev)
{
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;

	switch (eth->soc->version) {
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
	return airoha_is_7523(dev->eth) &&
	       dev->port->id == AIROHA_GDM2_IDX &&
	       !dev->eth->tso;
}

static netdev_features_t airoha_dev_fix_features(struct net_device *netdev,
						 netdev_features_t features)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_qdma *qdma;

	if (airoha_is_econet(dev->eth))
		return features;

	if (airoha_gdm2_needs_linear_tx(dev))
		features &= ~AIROHA_QDMA_TSO_HW_FEATURES;

	qdma = airoha_qdma_deref(dev);
	if (qdma->users > 1 && !airoha_is_7523(dev->eth))
		features &= ~NETIF_F_GRO_HW;

	return features;
}

static int airoha_dev_set_features(struct net_device *netdev,
				   netdev_features_t features)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	if (airoha_is_econet(dev->eth))
		return 0;

	if (features & NETIF_F_GRO_HW)
		airoha_dev_lro_enable(dev);
	else
		airoha_dev_lro_disable(dev);

	return 0;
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
	return airoha_is_7583(eth) ? AN7583_QDMA_ETH_TXMSG_ICO_MASK :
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
		/* AN7583 shares the TCP/UDP checksum request on bit 11. */
		flags |= airoha_is_7583(eth) ?
			 AN7583_QDMA_ETH_TXMSG_TUCO_MASK :
			 QDMA_ETH_TXMSG_UCO_MASK;
		break;
	}

	return flags;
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

static int airoha_qdma_tx_enqueue(struct airoha_qdma *qdma, struct sk_buff *skb,
				  u32 msg0, u32 msg1, int qid)
{
	struct airoha_eth *eth = qdma->eth;
	bool shared_irq = airoha_shared_irq(eth);
	struct airoha_queue *q = &qdma->q_tx[qid];
	unsigned int nr_frags = 1 + skb_shinfo(skb)->nr_frags, i;
	struct airoha_queue_entry *e, *next;
	struct netdev_queue *txq;
	LIST_HEAD(tx_list);
	u16 index = 0;

	if (WARN_ON_ONCE(!q->ndesc))
		return -ENODEV;
	if (!skb_headlen(skb) || skb_has_frag_list(skb))
		return -EINVAL;
	if (shared_irq && nr_frags > 1 && !airoha_tso_is_v1(eth))
		return -EOPNOTSUPP;

	guard(spinlock_bh)(&q->lock);

	if (q->flushing)
		return -ENETDOWN;

	txq = skb_get_tx_queue(skb->dev, skb);
	if (q->queued + nr_frags >= q->ndesc) {
		/* not enough space in the queue */
		netif_tx_stop_queue(txq);
		q->txq_stopped = true;
		if (shared_irq)
			q->stopped_dev = skb->dev;
		return -EBUSY;
	}

	/* Leave the sentinel at the head of the free list. On mapping failure,
	 * splice the mapped entries back before it without publishing TX_CPUI.
	 */
	for (i = 0; i < nr_frags; i++) {
		struct airoha_qdma_desc *desc;
		u32 ctrl;

		e = list_first_entry(&q->tx_list, struct airoha_queue_entry,
				     list);
		desc = &q->desc[e - q->entry];
		if (airoha_qdma_map_tx_entry(eth, e, skb, i))
			goto unmap;

		list_move_tail(&e->list, &tx_list);
		next = list_first_entry(&q->tx_list, struct airoha_queue_entry,
					list);
		index = next - q->entry;

		ctrl = FIELD_PREP(QDMA_DESC_LEN_MASK, e->dma_len);
		if (i + 1 < nr_frags)
			ctrl |= QDMA_DESC_MORE_MASK;
		airoha_desc_write(eth, &desc->ctrl, ctrl);
		airoha_desc_write(eth, &desc->addr, lower_32_bits(e->dma_addr));
		airoha_desc_write(eth, &desc->data,
				  FIELD_PREP(QDMA_DESC_NEXT_ID_MASK, index));
		airoha_desc_write(eth, &desc->msg0, msg0);
		airoha_desc_write(eth, &desc->msg1, msg1);
		if (!shared_irq && !airoha_is_7523(eth) && !airoha_is_7580(eth))
			airoha_desc_write(eth, &desc->msg2, 0xffff);
		e->skb = i + 1 == nr_frags ? skb : NULL;
	}
	while (!list_empty(&tx_list))
		list_del_init(tx_list.next);
	q->queued += nr_frags;

	skb_tx_timestamp(skb);
	netdev_tx_sent_queue(txq, skb->len);
	if (q->ndesc - q->queued < q->free_thr) {
		netif_tx_stop_queue(txq);
		q->txq_stopped = true;
		if (shared_irq)
			q->stopped_dev = skb->dev;
	}

	/* Publish every descriptor before handing ownership to hardware. */
	dma_wmb();
	if (shared_irq) {
		airoha_qdma_wr(qdma, REG_ECONET_TX_CPU_IDX(qid), index);
	} else if (netif_xmit_stopped(txq) || !netdev_xmit_more() || eth->tso) {
		airoha_qdma_rmw(qdma, REG_TX_CPU_IDX(qid),
				TX_RING_CPU_IDX_MASK,
				FIELD_PREP(TX_RING_CPU_IDX_MASK, index));
	}

	return 0;

unmap:
	list_for_each_entry(e, &tx_list, list) {
		airoha_unmap_xmit_buf(eth, e);
		e->skb = NULL;
		if (!shared_irq) {
			struct airoha_qdma_desc *desc = &q->desc[e - q->entry];

			WRITE_ONCE(desc->ctrl, 0);
			WRITE_ONCE(desc->addr, 0);
			WRITE_ONCE(desc->data, 0);
			WRITE_ONCE(desc->msg0, 0);
			WRITE_ONCE(desc->msg1, 0);
			WRITE_ONCE(desc->msg2, 0);
		}
	}
	list_splice(&tx_list, &q->tx_list);

	return -ENOMEM;
}

static int airoha_qdma_tx_prepare_legacy(struct airoha_gdm_dev *dev,
					 struct sk_buff *skb,
					 struct net_device *netdev,
					 u32 *msg0_out, u32 *msg1_out)
{
	int qid = skb_get_queue_mapping(skb);
	u32 msg0, msg1;
	u8 channel;

	if (airoha_is_7528(dev->eth) && dev->fport == ETX_FPORT_GDM1)
		channel = 1 + (qid / ECONET_NUM_QUEUES) % 4;
	else
		channel = qid / ECONET_NUM_QUEUES;
	msg0 = FIELD_PREP(QDMA_ETH_TXMSG_QUEUE_MASK, qid % ECONET_NUM_QUEUES);
	msg1 = FIELD_PREP(ECONET_QDMA_ETH_TXMSG_FPORT_MASK, dev->fport);

	if ((!airoha_tso_is_v1(dev->eth) || skb_has_frag_list(skb)) &&
	    skb_linearize(skb))
		return -ENOMEM;

	if (skb_is_gso(skb)) {
		if (!airoha_tso_is_v1(dev->eth) || airoha_tso_prepare(skb))
			return -EINVAL;

		/* EN751627/EN7528 QDMA TSO v1 uses TXMSG1 bit 28. */
		msg1 |= EN7528_QDMA_ETH_TXMSG_TSO_MASK |
			ECONET_QDMA_ETH_TXMSG_TCO_MASK |
			ECONET_QDMA_ETH_TXMSG_ICO_MASK;
	}

	/* Keep the MediaTek DSA special tag in-band and derive the EN751627 TX
	 * channel from the destination-port mask.
	 */
	if (airoha_is_751627(dev->eth)) {
		struct airoha_qdma_skb_meta skb_meta;

		airoha_qdma_skb_get_mtk_meta(skb, netdev, AIROHA_MTK_TAG_IN_SKB,
					     &skb_meta);
		if (skb_meta.has_mtk_tag &&
		    skb_meta.channel != AIROHA_MTK_INVALID_CHANNEL)
			channel = skb_meta.channel;
	}

	msg0 |= FIELD_PREP(ECONET_QDMA_ETH_TXMSG_CHAN_MASK, channel);

	if (!skb_is_gso(skb) && skb->ip_summed == CHECKSUM_PARTIAL)
		msg1 |= ECONET_QDMA_ETH_TXMSG_ICO_MASK |
			ECONET_QDMA_ETH_TXMSG_UCO_MASK |
			ECONET_QDMA_ETH_TXMSG_TCO_MASK;

	*msg0_out = msg0;
	*msg1_out = msg1;
	return 0;
}

static netdev_tx_t airoha_dev_xmit(struct sk_buff *skb,
				   struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	bool shared_irq = airoha_shared_irq(dev->eth);
	bool en7580_xsi = airoha_is_en7580_xsi(dev);
	struct airoha_qdma_skb_meta skb_meta;
	struct airoha_qdma *qdma;
	u32 msg0, msg1;
	int qid, ret;
	u8 fport;

	rcu_read_lock();
	qdma = rcu_dereference(dev->qdma);

	if (shared_irq) {
		if (airoha_qdma_tx_prepare_legacy(dev, skb, netdev,
						  &msg0, &msg1))
			goto error;
		qid = 0;
	} else {
		if (airoha_gdm2_needs_linear_tx(dev)) {
			if (unlikely(skb_is_gso(skb)) || skb_linearize(skb))
				goto error;
		}

		qid = airoha_qdma_get_txq(qdma, skb_get_queue_mapping(skb));
		airoha_qdma_skb_get_mtk_meta(skb, netdev,
					     AIROHA_MTK_TAG_TO_DESC,
					     &skb_meta);

		if (airoha_is_7523(qdma->eth) || airoha_is_7552(qdma->eth) ||
		    airoha_is_7580(qdma->eth)) {
			u16 tag = skb_meta.mtk_tag;
			u8 chn = skb_meta.channel;

			/* A direct EN7580 PHY has no MTK tag or switch channel. */
			if (airoha_is_7580(qdma->eth) && !skb_meta.has_mtk_tag) {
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
			       FIELD_PREP(QDMA_ETH_TXMSG_SP_TAG_MASK,
					  skb_meta.mtk_tag);
		}
		msg0 |= airoha_qdma_tx_csum_flags(qdma->eth, skb);

		/* TSO: fill MSS info in tcp checksum field */
		if (skb_is_gso(skb)) {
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
		if (airoha_is_7580(qdma->eth)) {
			msg1 = FIELD_PREP(EN7580_QDMA_ETH_TXMSG_NBOQ_MASK,
					  en7580_xsi ? 4 : dev->nbq) |
			       FIELD_PREP(EN7580_QDMA_ETH_TXMSG_FPORT_MASK,
					  fport) |
			       FIELD_PREP(QDMA_ETH_TXMSG_METER_MASK, 0x7f);
			/* Disable EN7580 accounting groups (acnt_g0/g1 = 0x1f). */
			if (en7580_xsi)
				msg1 |= EN7580_QDMA_ETH_TXMSG_ACNT_MASK;
		} else {
			msg1 = FIELD_PREP(QDMA_ETH_TXMSG_NBOQ_MASK, dev->nbq) |
			       FIELD_PREP(QDMA_ETH_TXMSG_FPORT_MASK, fport) |
			       FIELD_PREP(QDMA_ETH_TXMSG_METER_MASK, 0x7f);
			if (airoha_is_7552(qdma->eth))
				msg1 |= QDMA_ETH_TXMSG_ACNT_G1_MASK |
					QDMA_ETH_TXMSG_ACNT_G0_MASK;
		}

		if (dev->eth->tso &&
		    (skb_is_nonlinear(skb) || skb_is_gso(skb))) {
			netdev_tx_t tso_ret;

			tso_ret = airoha_tso_xmit(skb, netdev, qdma->id,
						  msg0, msg1);
			rcu_read_unlock();
			return tso_ret;
		}
	}

	ret = airoha_qdma_tx_enqueue(qdma, skb, msg0, msg1, qid);
	if (ret == -EBUSY) {
		rcu_read_unlock();
		return NETDEV_TX_BUSY;
	}
	if (ret < 0)
		goto error;

	rcu_read_unlock();
	return NETDEV_TX_OK;

error:
	dev_kfree_skb_any(skb);
	netdev->stats.tx_dropped++;
	rcu_read_unlock();

	return NETDEV_TX_OK;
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

	airoha_update_hw_stats(dev);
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
	airoha_update_hw_stats(dev);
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
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	u32 channel = TC_H_MIN(opt->classid) % AIROHA_NUM_QOS_CHANNELS;
	int err, num_tx_queues = dev->eth->soc->tx_ring + channel + 1;
	struct airoha_qdma *qdma;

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

	airoha_set_macaddr(dev, netdev->dev_addr);
	airoha_ppe_set_xmit_frame_size(dev);

	if (netif_running(netdev)) {
		u32 pse_port = dev->eth->soc->num_ppe ? FE_PSE_PORT_PPE1 :
			       FE_PSE_PORT_CDM1;

		airoha_set_gdm_port_fwd_cfg(dev->eth,
					    REG_GDM_FWD_CFG(port->id),
					    pse_port);
	}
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

static int airoha_dev_tc_setup(struct net_device *dev,
			       enum tc_setup_type type, void *type_data)
{
	struct airoha_gdm_dev *gdm = netdev_priv(dev);

	if (gdm->eth->soc->foe_version == AIROHA_FOE_VERSION_V1)
		return airoha_ppe_setup_tc(gdm->eth->ppe, dev, type, type_data);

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
	.ndo_fix_features	= airoha_dev_fix_features,
	.ndo_features_check	= airoha_tso_features_check,
	.ndo_set_features	= airoha_dev_set_features,
	.ndo_start_xmit		= airoha_dev_xmit,
	.ndo_get_stats64        = airoha_dev_get_stats64,
	.ndo_set_mac_address	= airoha_dev_set_macaddr,
	.ndo_setup_tc		= airoha_dev_tc_setup,
};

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

	airoha_tso_get_strings(dev->eth, &data);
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

static int airoha_ethtool_get_coalesce(struct net_device *netdev,
				       struct ethtool_coalesce *ec,
				       struct kernel_ethtool_coalesce *kec,
				       struct netlink_ext_ack *extack)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_qdma *qdma;

	rcu_read_lock();
	qdma = rcu_dereference(dev->qdma);
	if (qdma) {
		ec->rx_coalesce_usecs = qdma->rx_coal_ticks *
					RX_DELAY_INT_TICK_US;
		ec->rx_max_coalesced_frames = qdma->rx_coal_frames;
	}
	rcu_read_unlock();

	return 0;
}

static int airoha_ethtool_set_coalesce(struct net_device *netdev,
				       struct ethtool_coalesce *ec,
				       struct kernel_ethtool_coalesce *kec,
				       struct netlink_ext_ack *extack)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	u32 max_frames = airoha_shared_irq(dev->eth) ?
			 FIELD_MAX(ECONET_RX0_MAX_PINT_MASK) :
			 FIELD_MAX(RX_DELAY_INT_PINT_MASK);
	u32 max_usecs = FIELD_MAX(RX_DELAY_INT_PTIME_MASK) *
			RX_DELAY_INT_TICK_US;
	struct airoha_qdma *qdma;

	if (ec->rx_coalesce_usecs > max_usecs) {
		NL_SET_ERR_MSG_FMT_MOD(extack, "rx-usecs is at most %u",
				       max_usecs);
		return -EINVAL;
	}
	if (ec->rx_max_coalesced_frames > max_frames) {
		NL_SET_ERR_MSG_FMT_MOD(extack, "rx-frames is at most %u",
				       max_frames);
		return -EINVAL;
	}
	/* A frame limit alone could hold a quiet ring's frames forever. */
	if (ec->rx_max_coalesced_frames && !ec->rx_coalesce_usecs) {
		NL_SET_ERR_MSG_MOD(extack, "rx-frames needs rx-usecs as well");
		return -EINVAL;
	}

	rcu_read_lock();
	qdma = rcu_dereference(dev->qdma);
	if (qdma) {
		/* The setting is per QDMA, so it applies to every netdev on it. */
		qdma->rx_coal_frames = ec->rx_max_coalesced_frames;
		qdma->rx_coal_ticks = DIV_ROUND_UP(ec->rx_coalesce_usecs,
						   RX_DELAY_INT_TICK_US);
		airoha_qdma_set_rx_coalesce(qdma);
	}
	rcu_read_unlock();

	return qdma ? 0 : -ENODEV;
}

static const struct ethtool_ops airoha_ethtool_ops = {
	.supported_coalesce_params = ETHTOOL_COALESCE_RX_USECS |
				     ETHTOOL_COALESCE_RX_MAX_FRAMES,
	.get_coalesce		= airoha_ethtool_get_coalesce,
	.set_coalesce		= airoha_ethtool_set_coalesce,
	.get_drvinfo		= airoha_ethtool_get_drvinfo,
	.get_sset_count		= airoha_get_sset_count,
	.get_strings		= airoha_get_strings,
	.get_ethtool_stats	= airoha_get_ethtool_stats,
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

static int airoha_alloc_gdm_device(struct airoha_eth *eth,
				   struct airoha_gdm_port *port,
				   int nbq, struct device_node *np)
{
	bool legacy_qdma = airoha_shared_irq(eth);
	struct net_device *netdev;
	struct airoha_gdm_dev *dev;
	unsigned int txqs, rxqs;
	int err;
	u8 index;

	if (legacy_qdma) {
		if (port->id > AIROHA_MAX_NUM_QDMA)
			return -EINVAL;

		txqs = airoha_qdma_num_channels(eth) * ECONET_NUM_QUEUES;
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
	netdev->watchdog_timeo = 5 * HZ;
	if (airoha_is_econet(eth)) {
		netdev->max_mtu = SKB_WITH_OVERHEAD(AIROHA_MAX_PACKET_SIZE) -
				  ETH_HLEN - ETH_FCS_LEN;
		if (legacy_qdma)
			netdev->max_mtu -= NET_SKB_PAD + NET_IP_ALIGN;
		netdev->hw_features = AIROHA_ETH_HW_FEATURES;
		if (eth->soc->num_ppe)
			netdev->hw_features |= NETIF_F_HW_TC;
		netdev->features |= netdev->hw_features;
		netdev->vlan_features = netdev->hw_features;
	} else {
		netdev->max_mtu = AIROHA_MAX_MTU;
		netdev->hw_features = AIROHA_HW_FEATURES | NETIF_F_GRO_HW;
		netdev->features |= AIROHA_HW_FEATURES;
		netdev->vlan_features = AIROHA_HW_FEATURES;
		if (!eth->soc->num_ppe) {
			netdev->hw_features &= ~NETIF_F_HW_TC;
			netdev->features &= ~NETIF_F_HW_TC;
			netdev->vlan_features &= ~NETIF_F_HW_TC;
		}
	}
	if (airoha_tso_version(eth) != AIROHA_TSO_NONE) {
		unsigned int tso_max = U16_MAX;

		/* Keep legacy QDMA TSO v1 bursts within the PSE SRAM budget. */
		if (airoha_is_751627(eth))
			tso_max = SZ_16K;
		else if (airoha_is_7528(eth))
			tso_max = SZ_32K;

		netdev->hw_features |= AIROHA_QDMA_TSO_HW_FEATURES;
		netdev->features |= AIROHA_QDMA_TSO_HW_FEATURES;
		netdev->vlan_features |= AIROHA_QDMA_TSO_HW_FEATURES;
		netif_set_tso_max_size(netdev, tso_max);
	}
	SET_NETDEV_DEV(netdev, eth->dev);

	if (!legacy_qdma) {
		/* reserve hw queues for HTB offloading */
		err = netif_set_real_num_tx_queues(netdev, eth->soc->tx_ring);
		if (err)
			return err;
	}

	if (port->id == AIROHA_GDM2_IDX &&
	    of_device_is_compatible(np, "airoha,eth-port") &&
	    !of_property_present(np, "mac-address") &&
	    !of_property_present(np, "local-mac-address") &&
	    !of_property_present(np, "nvmem-cells")) {
		struct device_node *parent = of_get_parent(np);

		err = of_get_ethdev_address(parent, netdev);
		of_node_put(parent);
	} else {
		err = of_get_ethdev_address(np, netdev);
	}
	if (err) {
		if (err == -EPROBE_DEFER)
			return err;

		eth_hw_addr_random(netdev);
		dev_info(eth->dev, "generated random MAC address %pM\n",
			 netdev->dev_addr);
	}

	/* Allowed nbq for EN7581/EN7523 on GDM3 include 4 and 5 for PCIE0
	 * and PCIE1 (and 6 for USB on EN7523).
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
	spin_lock_init(&dev->tx_complete_lock);
	dev->port = port;
	dev->eth = eth;
	dev->nbq = nbq;
	if (airoha_is_econet(eth)) {
		spin_lock_init(&dev->reg_lock);
		dev->g2_stats = port->id == AIROHA_GDM2_IDX;
		dev->fport = port->id;
		/* GDM1 and GDM3/XSI share LAN QDMA0; GDM2 uses WAN QDMA1. */
		rcu_assign_pointer(dev->qdma,
				   &eth->qdma[port->id == AIROHA_GDM2_IDX]);
		if (port->id == AIROHA_GDM2_IDX)
			set_bit(AIROHA_DEV_F_WAN, &dev->flags);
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

	port = devm_kzalloc(eth->dev, sizeof(*port), GFP_KERNEL);
	if (!port)
		return -ENOMEM;

	port->id = id;
	spin_lock_init(&port->stats_lock);
	INIT_DELAYED_WORK(&port->stats_work, airoha_gdm_stats_work);
	eth->ports[p] = port;

	if (!airoha_shared_irq(eth)) {
		err = airoha_metadata_dst_alloc(port);
		if (err)
			return err;
	}

	/* Default nbq value to ensure backward compatibility */
	nbq = id == AIROHA_GDM3_IDX &&
	      (airoha_is_7581(eth) || airoha_is_7523(eth)) ? 4 : 0;

	if (id == AIROHA_GDM2_IDX) {
		struct device_node *gdm2_node = NULL;
		bool has_children = false;
		int enableds = 0;

		for_each_child_of_node(np, node) {
			if (!of_device_is_compatible(node, "airoha,eth-port"))
				continue;

			has_children = true;
			if (!of_device_is_available(node))
				continue;

			enableds++;
			if (!gdm2_node)
				gdm2_node = of_node_get(node);
		}

		if (enableds > 1) {
			dev_err(eth->dev,
				"more than one node enabled on GDM2 (%d)\n",
				enableds);
			of_node_put(gdm2_node);
			return -EINVAL;
		}

		if (gdm2_node) {
			err = airoha_alloc_gdm_device(eth, port, 0, gdm2_node);
			of_node_put(gdm2_node);
			return err;
		}

		if (has_children)
			return 0;

		return airoha_alloc_gdm_device(eth, port, 0, np);
	}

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
		if (eth->soc->ops.get_sport) {
			err = eth->soc->ops.get_sport(port, nbq);
			if (err < 0) {
				of_node_put(node);
				return err;
			}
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

	for (i = 0; i < eth->soc->max_gdm_ports; i++) {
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
			/* EN7523 GDM2 stalls with SG chains submitted to WAN QDMA. */
			if (airoha_gdm2_needs_linear_tx(dev)) {
				netdev->hw_features &= ~AIROHA_QDMA_TSO_HW_FEATURES;
				netdev->features &= ~AIROHA_QDMA_TSO_HW_FEATURES;
				netdev->vlan_features &= ~AIROHA_QDMA_TSO_HW_FEATURES;
			}

			err = register_netdev(netdev);
			if (err)
				return err;

#ifdef CONFIG_BQL
			/* Legacy QDMA completion timing drops BQL below two
			 * frames on LAN TX; keep the minimum at 256 KiB.
			 */
			if (airoha_shared_irq(eth) &&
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

	return 0;
}

static void airoha_eth_cleanup(struct airoha_eth *eth)
{
	int i;

	airoha_fe_irq_cleanup(eth);
	if (test_and_clear_bit(DEV_STATE_NAPI_STARTED, &eth->state)) {
		for (i = 0; i < ARRAY_SIZE(eth->qdma); i++) {
			if (eth->qdma[i].eth) {
				airoha_qdma_stop_napi(&eth->qdma[i]);
				if (!airoha_shared_irq(eth))
					airoha_qdma_tx_cleanup(&eth->qdma[i]);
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
				of_node_put(netdev->dev.of_node);
				netdev->dev.of_node = NULL;
			}
			if (!airoha_shared_irq(eth))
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

static int airoha_probe(struct platform_device *pdev)
{
	struct reset_control_bulk_data *xsi_rsts;
	struct device_node *np;
	struct airoha_eth *eth;
	int i, err;

	eth = devm_kzalloc(&pdev->dev, sizeof(*eth), GFP_KERNEL);
	if (!eth)
		return -ENOMEM;

	eth->soc = of_device_get_match_data(&pdev->dev);
	if (!eth->soc)
		return -EINVAL;

	eth->dev = &pdev->dev;
	for (i = 0; i < ARRAY_SIZE(eth->fe_irq_stats); i++)
		atomic64_set(&eth->fe_irq_stats[i], 0);
	platform_set_drvdata(pdev, eth);

	err = dma_set_mask_and_coherent(eth->dev, DMA_BIT_MASK(32));
	if (err) {
		dev_err(eth->dev, "failed configuring DMA mask\n");
		goto error;
	}

	err = airoha_qdma_get_fwd_regions(eth);
	if (err)
		goto error;

	eth->fe_regs = devm_platform_ioremap_resource_byname(pdev, "fe");
	if (IS_ERR(eth->fe_regs)) {
		err = dev_err_probe(eth->dev, PTR_ERR(eth->fe_regs),
				    "failed to iomap fe regs\n");
		goto error;
	}

	if (airoha_is_7523(eth) || airoha_is_7580(eth) ||
	    airoha_is_7552(eth)) {
		eth->gdmp_regs =
			devm_platform_ioremap_resource_byname(pdev, "gdmp");
		if (IS_ERR(eth->gdmp_regs)) {
			err = dev_err_probe(eth->dev, PTR_ERR(eth->gdmp_regs),
					    "failed to iomap gdmp regs\n");
			goto error;
		}
	}

	eth->rsts[0].id = "fe";
	eth->rsts[1].id = "pdma";
	eth->rsts[2].id = "qdma";
	err = devm_reset_control_bulk_get_exclusive(eth->dev,
						    ARRAY_SIZE(eth->rsts),
						    eth->rsts);
	if (err) {
		dev_err(eth->dev, "failed to get bulk reset lines\n");
		goto error;
	}

	if (eth->soc->num_xsi_rsts) {
		xsi_rsts = devm_kcalloc(eth->dev,
					eth->soc->num_xsi_rsts,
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
			dev_err(eth->dev, "failed to get bulk xsi reset lines\n");
			goto error;
		}
	}

	eth->ports = devm_kcalloc(eth->dev, eth->soc->max_gdm_ports,
				  sizeof(*eth->ports), GFP_KERNEL);
	if (!eth->ports) {
		err = -ENOMEM;
		goto error;
	}

	eth->napi_dev = alloc_netdev_dummy(0);
	if (!eth->napi_dev) {
		err = -ENOMEM;
		goto error;
	}

	/* Enable threaded NAPI by default */
	eth->napi_dev->threaded = true;
	strscpy(eth->napi_dev->name, "qdma_eth", sizeof(eth->napi_dev->name));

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

	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++) {
		airoha_qdma_start_napi(&eth->qdma[i]);
		if (!airoha_shared_irq(eth))
			airoha_qdma_set(&eth->qdma[i], REG_QDMA_GLOBAL_CFG,
					GLOBAL_CFG_TX_DMA_EN_MASK |
					GLOBAL_CFG_RX_DMA_EN_MASK);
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

static void airoha_remove(struct platform_device *pdev)
{
	struct airoha_eth *eth = platform_get_drvdata(pdev);

	if (!eth || !eth->soc)
		return;

	airoha_eth_cleanup(eth);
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

static int airoha_en7523_get_dev_from_sport(struct airoha_eth *eth, u32 sport,
					    u16 *port, u16 *dev)
{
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

static int airoha_an7552_get_dev_from_sport(struct airoha_eth *eth, u32 sport,
					    u16 *port, u16 *dev)
{
	*dev = 0;

	switch (sport) {
	case 0:
	case 1:
	case 0x10 ... 0x14:
		*port = AIROHA_GDM1_IDX - 1;
		break;
	case 2:
	case 5:
		*port = AIROHA_GDM2_IDX - 1;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int airoha_legacy_qdma_get_dev_from_sport(struct airoha_eth *eth,
						 u32 sport, u16 *port, u16 *dev)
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
				     "RX unexpected sport %#x, using GDM1\n",
				     sport);
		*port = AIROHA_GDM1_IDX - 1;
		return 0;
	}
}

static int airoha_en7580_get_dev_from_sport(struct airoha_eth *eth, u32 sport,
					    u16 *port, u16 *dev)
{
	*dev = 0;

	switch (sport) {
	case ETX_FPORT_QDMA0_CPU:
	case ETX_FPORT_GDM1:
	case 0x10 ... 0x15:
		*port = AIROHA_GDM1_IDX - 1;
		break;
	case ETX_FPORT_GDM2:
	case ETX_FPORT_QDMA1_CPU:
		*port = AIROHA_GDM2_IDX - 1;
		break;
	case ETX_FPORT_QDMA0_HWF:
		*port = AIROHA_GDM3_IDX - 1;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const struct airoha_eth_soc_data en751627_soc_data = {
	.version = 0x751627,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.num_ppe = 1,
	.rx_ring = 16,
	.tx_ring = 2,
	.tx_irq = 1,
	.irq_banks = 4,
	.max_gdm_ports = 2,
	.ppe_dram_entries = 16 * 1024,
	.foe_version = AIROHA_FOE_VERSION_V1,
	.ops = {
		.get_dev_from_sport = airoha_legacy_qdma_get_dev_from_sport,
	},
};

static const struct airoha_eth_soc_data en7528_soc_data = {
	.version = 0x7528,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.num_ppe = 1,
	.rx_ring = 16,
	.tx_ring = 2,
	.tx_irq = 1,
	.irq_banks = 4,
	.max_gdm_ports = 2,
	.ppe_dram_entries = 16 * 1024,
	.foe_version = AIROHA_FOE_VERSION_V1,
	.ops = {
		.get_dev_from_sport = airoha_legacy_qdma_get_dev_from_sport,
	},
};

static const struct airoha_eth_soc_data en7580_soc_data = {
	.version = 0x7580,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.num_ppe = 1,
	.tx_ring = 8,
	.rx_ring = 16,
	.tx_irq = 2,
	.irq_banks = 4,
	.max_gdm_ports = 3,
	.ppe_sram_entries = 16 * 1024,
	.ppe_dram_entries = 16 * 1024,
	.foe_version = AIROHA_FOE_VERSION_V2,
	.ops = {
		.get_dev_from_sport = airoha_en7580_get_dev_from_sport,
	},
};

static const struct airoha_eth_soc_data en7523_soc_data = {
	.version = 0x7523,
	.xsi_rsts_names = en7523_xsi_rsts_names,
	.num_xsi_rsts = ARRAY_SIZE(en7523_xsi_rsts_names),
	.num_ppe = 1,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.rx_ring = 16,
	.tx_ring = 8,
	.tx_irq = 2,
	.irq_banks = 2,
	.max_gdm_ports = 3,
	.ppe_sram_entries = 512,
	.ppe_dram_entries = 16 * 1024,
	.foe_version = AIROHA_FOE_VERSION_V2,
	.ops = {
		.get_sport = airoha_en7523_get_sport,
		.get_vip_port = airoha_en7523_get_vip_port,
		.get_dev_from_sport = airoha_en7523_get_dev_from_sport,
	},
};

static const struct airoha_eth_soc_data an7552_soc_data = {
	.version = 0x7552,
	.fe_irq_mask = FE_INT_ERROR_MASK | FE_INT_PSE_EXCEPTION,
	.xsi_rsts_names = NULL,
	.num_xsi_rsts = 0,
	.num_ppe = 1,
	.rx_ring = 16,
	.tx_ring = 8,
	.tx_irq = 2,
	.irq_banks = 4,
	.max_gdm_ports = 4,
	.ppe_sram_entries = 512,
	.ppe_dram_entries = 16 * 1024,
	.foe_version = AIROHA_FOE_VERSION_V2_TUNNEL,
	.ops = {
		.get_sport = airoha_en7523_get_sport,
		.get_vip_port = airoha_en7523_get_vip_port,
		.get_dev_from_sport = airoha_an7552_get_dev_from_sport,
	},
};

static const struct airoha_eth_soc_data en7581_soc_data = {
	.version = 0x7581,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.xsi_rsts_names = en7581_xsi_rsts_names,
	.num_xsi_rsts = ARRAY_SIZE(en7581_xsi_rsts_names),
	.num_ppe = 2,
	.rx_ring = 32,
	.tx_ring = 32,
	.tx_irq = 2,
	.irq_banks = 4,
	.max_gdm_ports = 4,
	.ppe_stats_entries = 4 * 1024,
	.ppe_sram_entries = 8 * 1024,
	.ppe_dram_entries = 16 * 1024,
	.foe_version = AIROHA_FOE_VERSION_V2_TUNNEL,
	.ops = {
		.get_sport = airoha_en7581_get_sport,
		.get_vip_port = airoha_en7581_get_vip_port,
		.get_dev_from_sport = airoha_en7581_get_dev_from_sport,
	},
};

static const struct airoha_eth_soc_data an7583_soc_data = {
	.version = 0x7583,
	.fe_irq_mask = FE_INT_ERROR_MASK,
	.xsi_rsts_names = an7583_xsi_rsts_names,
	.num_xsi_rsts = ARRAY_SIZE(an7583_xsi_rsts_names),
	.num_ppe = 1,
	.rx_ring = 32,
	.tx_ring = 32,
	.tx_irq = 2,
	.irq_banks = 4,
	.max_gdm_ports = 4,
	.ppe_stats_entries = 4 * 1024,
	.ppe_sram_entries = 8 * 1024,
	.ppe_dram_entries = 16 * 1024,
	.foe_version = AIROHA_FOE_VERSION_V2_TUNNEL,
	.ops = {
		.get_sport = airoha_an7583_get_sport,
		.get_vip_port = airoha_an7583_get_vip_port,
		.get_dev_from_sport = airoha_an7583_get_dev_from_sport,
	},
};

static const struct of_device_id of_airoha_match[] = {
	{ .compatible = "airoha,an7552-eth", .data = &an7552_soc_data },
	{ .compatible = "econet,en751627-eth", .data = &en751627_soc_data },
	{ .compatible = "econet,en7528-eth", .data = &en7528_soc_data },
	{ .compatible = "econet,en7580-eth", .data = &en7580_soc_data },
	{ .compatible = "airoha,en7523-eth", .data = &en7523_soc_data },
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
