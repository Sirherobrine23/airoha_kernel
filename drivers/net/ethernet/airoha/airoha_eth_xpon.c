// SPDX-License-Identifier: GPL-2.0-only
/*
 * Airoha / EcoNet Frame Engine & QDMA xPON glue
 *
 * Manages GDM2/CDM2/QDMA xPON mode setup (1G and 10G), T-CONT channel control,
 * link/OAM registration, OMCI VLAN/service exports, and the net/xpon netdev
 * bridge.
 */
#include <linux/bitfield.h>
#include <linux/ethtool.h>
#include <linux/if_vlan.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/rtnetlink.h>
#include <net/xpon.h>

#include "airoha_regs.h"
#include "airoha_eth.h"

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

int airoha_validate_xpon_gdm2(struct net_device *netdev,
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

bool airoha_xpon_has_10g_mac(struct airoha_eth *eth)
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
int airoha_xpon_qdma_channel_close(struct airoha_gdm_dev *dev,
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

int airoha_xpon_set_mode(struct net_device *netdev,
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

int airoha_xpon_set_datapath(struct net_device *netdev,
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

int airoha_xpon_set_tcont_channel(struct net_device *netdev,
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


int airoha_xpon_register_link(struct net_device *netdev,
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

void airoha_xpon_unregister_link(struct net_device *netdev,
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

void airoha_xpon_update_link(struct net_device *netdev,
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

void airoha_xpon_dump_oam_rx_state(struct net_device *netdev)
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

int airoha_xpon_register_oam(struct net_device *netdev,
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

void airoha_xpon_unregister_oam(struct net_device *netdev,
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

	/*
	 * Downstream-only rules (e.g. Multicast GEM IWTP) do not carry
	 * upstream TX traffic and have no T-CONT; never program them into
	 * the upstream TX classifier where they could hijack default_service.
	 */
	if (rule->dir == XPON_UAPI_RULE_DOWNSTREAM)
		return 0;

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

int airoha_eth_attach_xpon(struct airoha_eth *eth,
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
	    !airoha_xpon_mode_is_itu(READ_ONCE((*dev)->xpon_mode)))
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

