// SPDX-License-Identifier: GPL-2.0-only
/*
 * Airoha / EcoNet Frame Engine & QDMA xPON glue
 *
 * Manages GDM2/CDM2/QDMA xPON mode setup (1G and 10G), T-CONT channel control,
 * link/OAM registration, OMCI VLAN/service exports, and the net/xpon netdev
 * bridge.
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/ethtool.h>
#include <linux/if_vlan.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/rtnetlink.h>
#include <net/xpon.h>

#include "airoha_regs.h"
#include "airoha_eth.h"
#include "airoha_tso.h"

/*
 * The FE datapath generation is selected by the SoC, not solely by the
 * optical line rate.  The xpon_10g SDK uses the 10G MAC/FE path even for
 * GPON, EPON, GPON_SYM and the 1G/1G XEPON line profile.
 *
 * This only prepares FE/QDMA resources; availability of a protocol MAC,
 * PHY or optical frontend is validated by the xPON provider separately.
 */
enum airoha_xpon_fe_mode {
	AIROHA_XPON_FE_ITU_1G,
	AIROHA_XPON_FE_IEEE_1G,
	AIROHA_XPON_FE_ITU_10G,
	AIROHA_XPON_FE_IEEE_10G,
};

struct airoha_eth_xpon_ops {
	int (*validate_service)(struct net_device *netdev,
				struct airoha_gdm_dev **gdm);
	u16 max_service_gem;
	int (*set_mode)(struct net_device *netdev, enum xpon_tech mode);
	int (*set_datapath)(struct net_device *netdev,
			    enum xpon_tech mode, bool enable);
	int (*set_tcont_channel)(struct net_device *netdev,
				 unsigned int channel, bool enable);
	int (*register_link)(struct net_device *netdev,
			     enum xpon_tech mode,
			     const struct airoha_xpon_link_ops *ops,
			     void *priv);
	void (*unregister_link)(struct net_device *netdev,
				const struct airoha_xpon_link_ops *ops,
				void *priv);
	void (*update_link)(struct net_device *netdev,
			    const struct airoha_xpon_link_state *state);
	int (*control_start)(struct net_device *netdev);
	void (*control_stop)(struct net_device *netdev);
	void (*dump_oam_rx_state)(struct net_device *netdev);
	int (*register_oam)(struct net_device *netdev,
			    struct airoha_xpon_oam_handler *handler);
	void (*unregister_oam)(struct net_device *netdev,
			       struct airoha_xpon_oam_handler *handler);
	int (*xmit_oam)(struct net_device *netdev, struct sk_buff *skb,
			u8 channel, u16 gem_port_id);
	int (*add_service)(struct net_device *netdev,
			   const struct airoha_xpon_service_cfg *cfg);
	int (*get_tx_info)(struct net_device *netdev, bool vlan_valid,
			   u16 vlan_id, bool pcp_valid, u8 pcp,
			   struct airoha_xpon_tx_info *info);
	bool (*del_service)(struct net_device *netdev, u32 cookie,
			    u16 *gem_port_id);
	bool (*has_gem_service)(struct net_device *netdev, u16 gem_port_id);
	void (*flush_services)(struct net_device *netdev);
	void (*retire_all)(struct net_device *netdev);
	int (*retire_channel)(struct net_device *netdev, unsigned int channel);
};

/* WAN QDMA TX buffer thresholds saved while GDM2 channels are retired */
struct airoha_retire_txbuf {
	u32 cfg;
	u32 cfg1;
};

static const struct airoha_eth_xpon_ops *
airoha_eth_get_xpon_ops(struct net_device *netdev);
static void airoha_xpon_unregister_link(struct net_device *netdev,
				      const struct airoha_xpon_link_ops *ops,
				      void *priv);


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
		if (!airoha_is(dev->eth, 751627, 7528, 7580))
			return -EOPNOTSUPP;
	} else if (!dev->eth->soc->gpon_metadata) {
		return -EOPNOTSUPP;
	}

	if (!dev->port || dev->port->id != AIROHA_GDM2_IDX ||
	    dev->mode == AIROHA_GDM_MODE_ETHERNET ||
	    dev->mode == AIROHA_GDM_MODE_XDSL)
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
	bool double_buf = airoha_is(dev->eth, 7581, 7583);
	u32 chan_thr, total_thr, val;

	if (!qdma->regs || !airoha_is(dev->eth, 7523, 7552, 7581, 7583))
		return;

	/* gpon_init_qdma_tx_buff() starts with conservative thresholds while
	 * only the implicit ONU-ID T-CONT exists on 1G SoCs.
	 * xpon_reset_qdma_tx_buf() expands them after service T-CONTs/LLIDs
	 * are provisioned, with 2x budget on AN7581/AN7583.
	 */
	if (active_channels <= 1 && !double_buf) {
		chan_thr = EN7523_GPON_PSE_BUF_INIT_CHAN_THR;
		total_thr = EN7523_GPON_PSE_BUF_INIT_TOTAL_THR;
	} else {
		unsigned int ch = max(active_channels, 1U);

		if (ch <= EN7523_GPON_PSE_BUF_FEW_CHAN_MAX) {
			chan_thr = double_buf ? 0x40 :
						EN7523_GPON_PSE_BUF_FEW_CHAN_THR;
			total_thr = (EN7523_GPON_PSE_BUF_FEW_CHAN_THR +
				     EN7523_GPON_PSE_BUF_CHAN_OVERHEAD - 1) *
				    ch;
		} else {
			chan_thr = double_buf ? 0x10 :
						EN7523_GPON_PSE_BUF_MANY_CHAN_THR;
			total_thr = (EN7523_GPON_PSE_BUF_MANY_CHAN_THR +
				     EN7523_GPON_PSE_BUF_CHAN_OVERHEAD - 1) *
				    (ch - 1) + 1;
		}
		if (double_buf)
			total_thr *= 2;
	}

	chan_thr = min_t(u32, chan_thr, FIELD_MAX(PSE_BUF_CHAN_THR_MASK));
	total_thr = min_t(u32, total_thr, FIELD_MAX(PSE_BUF_TOTAL_THR_MASK));
	val = FIELD_PREP(PSE_BUF_CHAN_THR_MASK, chan_thr) |
	      FIELD_PREP(PSE_BUF_TOTAL_THR_MASK, total_thr);
	airoha_qdma_rmw(qdma, REG_PSE_BUF_USAGE_CFG1,
			PSE_BUF_CHAN_THR_MASK | PSE_BUF_TOTAL_THR_MASK, val);
}

bool airoha_xpon_has_10g_mac(struct airoha_eth *eth)
{
	return airoha_is(eth, 7580, 7581, 7583);
}

static int airoha_xpon_fe_mode(struct airoha_eth *eth, enum xpon_tech mode,
			       enum airoha_xpon_fe_mode *fe_mode)
{
	bool mac_10g = airoha_xpon_has_10g_mac(eth);

	switch (mode) {
	case XPON_TECH_GPON:
		*fe_mode = AIROHA_XPON_FE_ITU_1G;
		break;
	case XPON_TECH_EPON:
		*fe_mode = mac_10g ? AIROHA_XPON_FE_IEEE_10G :
				     AIROHA_XPON_FE_IEEE_1G;
		break;
	case XPON_TECH_XGPON:
	case XPON_TECH_XGSPON:
	case XPON_TECH_NGPON2:
		if (!mac_10g)
			return -EOPNOTSUPP;
		*fe_mode = AIROHA_XPON_FE_ITU_10G;
		break;
	case XPON_TECH_XEPON:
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

static void airoha_en7523_xpon_init_qdma(struct airoha_eth *eth,
					 struct airoha_qdma *qdma)
{
	u32 total_max, total_min, chnl_max, chnl_min, queue_max, queue_min;
	u32 n;
	int i;

	/*
	 * airoha_fe_init() maps all QDMA1 flow-control channels to GDM2 OQ 0
	 * for Ethernet WAN (which only uses nbq 0).  In xPON mode, T-CONT/LLID
	 * n transmits via QDMA1 channel n -> GDM2 OQ n, so restore the silicon
	 * 1:1 mapping (OQs 0..7 on PSE port 2) so per-T-CONT backpressure works.
	 */
	if (airoha_is(eth, 7523)) {
		for (i = 0; i < 4; i++) {
			u32 even = 0x40 + (i << 1);
			u32 odd = even + 1;

			airoha_fe_wr(eth, EN7523_QDMA_FC_MAPPING(i) + 0x2000,
				     (odd << 16) | even);
		}
	}

	if (!qdma->regs || qdma->num_fwd_descs <= 0)
		return;

	/*
	 * Mirror vendor EN7523 qdma_wan (qdma_dev_init +
	 * qdma_set_txq_cngst_auto_config): enable dynamic TXQ congestion drops
	 * on QDMA1 so sustained bursts on a grant-limited T-CONT shed excess
	 * frames at QDMA ingress instead of starving the shared PSE/HWFWD pool.
	 */
	for (i = 0; i < eth->soc->tx_ring; i++)
		airoha_qdma_clear(qdma, REG_TX_RING_BLOCKING(i),
				  TX_RING_IRQ_BLOCKING_MAX_TH_TXRING_EN_MASK |
				  TX_RING_IRQ_BLOCKING_MIN_TH_TXRING_EN_MASK);

	n = qdma->num_fwd_descs;
	total_max = min_t(u32, (n * 9) / 10, U16_MAX);
	chnl_max = min_t(u32, n >> 1, U16_MAX);
	queue_max = chnl_max;
	if (n <= 256) {
		total_min = min_t(u32, 48, total_max);
		chnl_min = min_t(u32, 2, chnl_max);
		queue_min = min_t(u32, 2, queue_max);
	} else {
		total_min = min_t(u32, n >> 1, total_max);
		chnl_min = min_t(u32, 256, chnl_max);
		queue_min = min_t(u32, 32, queue_max);
	}

	airoha_qdma_wr(qdma, REG_TXQ_DYN_TOTAL_THR,
		       FIELD_PREP(TXQ_THR_MAX_MASK, total_max) |
		       FIELD_PREP(TXQ_THR_MIN_MASK, total_min));
	airoha_qdma_wr(qdma, REG_TXQ_DYN_CHAN_THR,
		       FIELD_PREP(TXQ_THR_MAX_MASK, chnl_max) |
		       FIELD_PREP(TXQ_THR_MIN_MASK, chnl_min));
	airoha_qdma_wr(qdma, REG_TXQ_DYN_QUEUE_THR,
		       FIELD_PREP(TXQ_THR_MAX_MASK, queue_max) |
		       FIELD_PREP(TXQ_THR_MIN_MASK, queue_min));
	airoha_qdma_clear(qdma, REG_TXQ_MIN_DSCP_THR, TXQ_MIN_DSCP_THR_MASK);

	airoha_qdma_wr(qdma, REG_TXQ_DEI_TOTAL_THR,
		       FIELD_PREP(TXQ_THR_MAX_MASK, total_max >> 1) |
		       FIELD_PREP(TXQ_THR_MIN_MASK, total_min >> 1));
	airoha_qdma_wr(qdma, REG_TXQ_DEI_CHAN_THR,
		       FIELD_PREP(TXQ_THR_MAX_MASK, chnl_max >> 1) |
		       FIELD_PREP(TXQ_THR_MIN_MASK, chnl_min >> 1));
	airoha_qdma_wr(qdma, REG_TXQ_DEI_QUEUE_THR,
		       FIELD_PREP(TXQ_THR_MAX_MASK, queue_max >> 1) |
		       FIELD_PREP(TXQ_THR_MIN_MASK, queue_min >> 1));

	airoha_qdma_rmw(qdma, REG_TXQ_CNGST_CFG,
			TXQ_CNGST_DROP_EN | TXQ_CNGST_DYN_EN |
			TXQ_CNGST_UPD_WRR | TXQ_CNGST_UPD_TXRX |
			TXQ_CNGST_UPD_TICK | TXQ_CNGST_TICK_MASK,
			TXQ_CNGST_DROP_EN | TXQ_CNGST_DYN_EN |
			TXQ_CNGST_UPD_WRR | TXQ_CNGST_UPD_TXRX |
			TXQ_CNGST_UPD_TICK |
			FIELD_PREP(TXQ_CNGST_TICK_MASK, 250));

	/* Setting bit 7 disables non-blocking mode for queue 7. */
	airoha_qdma_set(qdma, REG_TXQ_CNGST_QUEUE_NONBLOCKING, BIT(7));
}

static int airoha_xpon_set_mode(struct net_device *netdev,
				enum xpon_tech mode)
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

	if (airoha_is(eth, 7523, 7552, 7581, 7583))
		airoha_en7523_xpon_init_qdma(eth, qdma);

	/*
	 * FE_API_SET_GDMA_MISC_CONFIG() in the SDK modifies GDM2_RLS_MODE
	 * for the EN7523 1G GPON MAC only.  Other values of the SDK's
	 * FE_MISC_CONFIG enum are not literal GDM2 register bitfields.
	 */
	if (airoha_is(eth, 7523, 7552, 7581, 7583))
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
	 * Enable the QDMA/PSE buffer estimator across EN7523/AN7552/AN7581/AN7583
	 * for both 1G and 10G xPON modes (xpon_reset_qdma_tx_buf()).
	 */
	if (airoha_is(eth, 7523, 7552, 7581, 7583) && qdma->regs) {
		airoha_eth_update_gpon_pse_buf(dev, 1);
		airoha_qdma_set(qdma, REG_PSE_BUF_USAGE_CFG,
				PSE_BUF_ESTIMATE_EN_MASK);
	} else if (qdma->regs) {
		airoha_qdma_clear(qdma, REG_PSE_BUF_USAGE_CFG,
				  PSE_BUF_ESTIMATE_EN_MASK);
	}

	if (fe_mode == AIROHA_XPON_FE_IEEE_1G && qdma->regs) {
		if (airoha_is(eth, 7523, 7552)) {
			airoha_qdma_wr(qdma, 0x1130, 0);
			airoha_qdma_wr(qdma, 0x1134, 0x010c);
		} else if (airoha_is(eth, 7528)) {
			airoha_qdma_wr(qdma, 0x630, 0);
			airoha_qdma_wr(qdma, 0x634, 0xcf506);
		}
	} else if (fe_mode == AIROHA_XPON_FE_IEEE_10G && qdma->regs &&
		   !airoha_is(eth, 7580)) {
		airoha_qdma_wr(qdma, 0x1130, 0);
	}

	/* No packet from a previous PON session may enter the new mode. */
	airoha_fe_wr(eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX), 0);
	airoha_fe_wr(eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX), 0);
	airoha_fe_wr(eth, REG_CDM_HWF_CHN_EN(2), 0);

	if (airoha_xpon_has_10g_mac(eth))
		airoha_xpon_qdma_reset_channel_close(dev);

	return 0;
}

static int airoha_xpon_set_datapath(struct net_device *netdev,
				  enum xpon_tech mode, bool enable)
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
		/* MPCP uses the MAC directly. Its registration callback opens
		 * TX, RX and HWF only for the assigned LLID channels.
		 */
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

static int airoha_xpon_set_tcont_channel(struct net_device *netdev,
				      unsigned int channel, bool enable)
{
	struct airoha_gdm_dev *dev;
	enum airoha_xpon_fe_mode fe_mode;
	bool gpon_1g, gpon_10g, ieee_1g, ieee_10g, setup_dba;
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
	ieee_1g = fe_mode == AIROHA_XPON_FE_IEEE_1G;
	ieee_10g = fe_mode == AIROHA_XPON_FE_IEEE_10G;
	if (ieee_1g && channel >= 8)
		return -EINVAL;

	setup_dba = gpon_1g && !airoha_shared_irq(dev->eth) &&
		    !airoha_is(dev->eth, 7552);

	if (setup_dba && enable) {
		ret = airoha_qdma_set_gpon_dba_report(netdev, channel, true);
		if (ret)
			return ret;
	}

	/*
	 * Configure default Strict Priority (SP) scheduling across the 8 QDMA
	 * queues of each enabled T-CONT channel (ITU-T G.988 Priority Queue).
	 */
	if ((gpon_1g || gpon_10g) && enable && !airoha_is_econet(dev->eth)) {
		ret = airoha_qdma_set_tx_prio_sched(netdev, channel);
		if (ret)
			return ret;
	}

	/* Keep OMCC channel (0) non-blocking in QDMA congestion control (0 = ON). */
	if ((gpon_1g || gpon_10g) && enable && channel == 0 &&
	    !airoha_is_econet(dev->eth) && dev->eth->qdma[1].regs)
		airoha_qdma_clear(&dev->eth->qdma[1],
				  REG_TXQ_CNGST_CHAN_NONBLOCKING, BIT(0));

	/* xpon_10g/gpon_wan.c opens/closes all eight WAN QDMA TX queues
	 * for the T-CONT; its CDM2 HWF call is commented out in the SDK.
	 */
	if ((gpon_10g || ieee_10g) && enable) {
		ret = airoha_xpon_qdma_channel_close(dev, channel, false);
		if (ret)
			return ret;
	}

	if (airoha_is(dev->eth, 7583) && channel > 5)
		airoha_fe_set_pse_oq_rsv(dev->eth, FE_PSE_PORT_GDM2,
					 channel, 0);

	mask = BIT(channel);
	if ((ieee_10g && channel < 16) || (ieee_1g && channel < 8))
		airoha_fe_rmw(dev->eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX),
			      mask, enable ? mask : 0);
	airoha_fe_rmw(dev->eth, REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX),
		      mask, enable ? mask : 0);
	if (gpon_1g || ((ieee_1g || ieee_10g) && channel < 8))
		airoha_fe_rmw(dev->eth, REG_CDM_HWF_CHN_EN(2),
			      mask, enable ? mask : 0);

	if ((gpon_10g || ieee_10g) && !enable) {
		ret = airoha_xpon_qdma_channel_close(dev, channel, true);
		if (ret)
			return ret;
		/* Channel retirement is performed via retire_channel(). */
	}

	if (!enable)
		airoha_ppe_xpon_purge_channel(dev->eth, channel);

	if (airoha_is(dev->eth, 7523, 7552, 7581, 7583)) {
		u32 tx_channels;

		tx_channels = airoha_fe_rr(dev->eth,
					   REG_GDM_TXCHN_EN(AIROHA_GDM2_IDX));
		airoha_eth_update_gpon_pse_buf(dev, hweight32(tx_channels));
	}

	if (gpon_1g && setup_dba && !enable) {
		ret = airoha_qdma_set_gpon_dba_report(netdev, channel, false);
		if (ret)
			return ret;
	}

	netdev_dbg(netdev, "%s channel %u %s\n",
		   (ieee_1g || ieee_10g) ? "LLID" : "T-CONT", channel,
		   enable ? "enabled" : "disabled");
	return 0;
}


static int airoha_xpon_register_link(struct net_device *netdev,
			     enum xpon_tech mode,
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
	if (airoha_is(dev->eth, 751627, 7528)) {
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

	airoha_eth_init_xpon_bql(netdev, !netif_running(netdev));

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

	if (airoha_is(dev->eth, 751627, 7528))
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
	if (!qdma || airoha_shared_irq(dev->eth) ||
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


static int airoha_xpon_ndev_ctrl_xmit(struct net_device *netdev,
				      struct sk_buff *skb, u16 port_id,
				      u8 channel, u32 flags)
{
	int ret = airoha_eth_xmit_xpon_oam(netdev, skb, channel, port_id);

	/* Failed submissions leave ownership with the caller. */
	if (ret)
		dev_kfree_skb_any(skb);
	return ret;
}

static netdev_tx_t
airoha_xpon_ndev_data_xmit(struct net_device *netdev, struct sk_buff *skb,
			   const struct xpon_endpoint_config *ep)
{
	return airoha_eth_xmit_xpon_data(netdev, skb, ep->channel,
					 ep->type == XPON_ENDPOINT_LLID ? 0 : ep->wire_id,
					 ep->queue);
}

static int airoha_xpon_ndev_set_mode(struct net_device *netdev,
				     const struct xpon_link_mode *mode)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	enum xpon_tech m = (enum xpon_tech)mode->tech;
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
	if (m == XPON_TECH_GPON)
		return 0;

	return airoha_eth_set_xpon_datapath(netdev, m, true);
}

static void airoha_xpon_fill_vlan_rule(struct xpon_vlan_rule *dst,
				       const struct xpon_vlan_match *match,
				       const struct xpon_vlan_action *action)
{
	dst->tag_mode = (match->tag_count == 0) ? XPON_VLAN_UNTAGGED :
			((match->tag_count == 2) ? XPON_VLAN_DOUBLE_TAG :
						   XPON_VLAN_SINGLE_TAG);
	dst->tpid = match->outer_tpid;
	if (match->outer_vid < 4096) {
		dst->tci |= match->outer_vid & VLAN_VID_MASK;
		dst->tci_mask |= VLAN_VID_MASK;
	}
	if (match->outer_pcp < 8) {
		dst->tci |= FIELD_PREP(VLAN_PRIO_MASK, match->outer_pcp);
		dst->tci_mask |= VLAN_PRIO_MASK;
	}
	dst->inner_tpid = match->inner_tpid;
	if (match->inner_vid < 4096) {
		dst->inner_tci |= match->inner_vid & VLAN_VID_MASK;
		dst->inner_tci_mask |= VLAN_VID_MASK;
	}
	if (match->inner_pcp < 8) {
		dst->inner_tci |= FIELD_PREP(VLAN_PRIO_MASK, match->inner_pcp);
		dst->inner_tci_mask |= VLAN_PRIO_MASK;
	}

	dst->drop = action->drop;
	dst->pop_tags = action->pop_tags;
	dst->push_outer = action->push_outer;
	if (action->push_outer ||
	    (action->rewrite_outer && !action->pop_tags && !action->push_inner)) {
		dst->new_tpid = action->new_outer_tpid;
		if (action->new_outer_vid_mode == XPON_VID_ACT_VALUE &&
		    action->new_outer_vid < 4096) {
			dst->new_tci |= action->new_outer_vid & VLAN_VID_MASK;
			dst->new_tci_mask |= VLAN_VID_MASK;
		}
		if (action->new_outer_pcp_mode == XPON_PCP_ACT_VALUE &&
		    action->new_outer_pcp < 8) {
			dst->new_tci |= FIELD_PREP(VLAN_PRIO_MASK,
						   action->new_outer_pcp);
			dst->new_tci_mask |= VLAN_PRIO_MASK;
		}
	}
	dst->push_inner = action->push_inner;
	if (action->push_inner) {
		dst->new_inner_tpid = action->new_inner_tpid;
		if (action->new_inner_vid_mode == XPON_VID_ACT_VALUE &&
		    action->new_inner_vid < 4096) {
			dst->new_inner_tci |= action->new_inner_vid & VLAN_VID_MASK;
			dst->new_inner_tci_mask |= VLAN_VID_MASK;
		}
		if (action->new_inner_pcp_mode == XPON_PCP_ACT_VALUE &&
		    action->new_inner_pcp < 8) {
			dst->new_inner_tci |= FIELD_PREP(VLAN_PRIO_MASK,
							 action->new_inner_pcp);
			dst->new_inner_tci_mask |= VLAN_PRIO_MASK;
		}
	}
}

static void airoha_xpon_invert_vlan_rule(const struct xpon_rule *up_rule,
					 struct xpon_vlan_rule *down)
{
	struct xpon_vlan_port_cfg pcfg = {
		.ds_mode = XPON_DS_MODE_INVERSE,
		.ds_mode_mask = XPON_DS_MASK_ALL,
	};
	struct xpon_rule ds_rule = {};

	if (!xpon_vlan_invert_rule(up_rule, &pcfg, &ds_rule)) {
		memset(down, 0, sizeof(*down));
		airoha_xpon_fill_vlan_rule(down, &ds_rule.match, &ds_rule.action);
		return;
	}

	memset(down, 0, sizeof(*down));
	airoha_xpon_fill_vlan_rule(down, &up_rule->match, &up_rule->action);
	down->drop = false;
	down->pop_tags = 0;
	down->push_outer = false;
	down->push_inner = false;
}

static u32 airoha_xpon_rule_hw_flags(struct airoha_gdm_dev *dev,
				     const struct xpon_rule *rule,
				     bool *ppe_unsafe)
{
	const struct xpon_vlan_match *m = &rule->match;
	const struct xpon_vlan_action *a = &rule->action;
	bool has_vlan_action = a->drop || a->pop_tags || a->push_outer ||
			       a->push_inner || a->rewrite_outer ||
			       a->rewrite_inner;
	bool sw_match, sw_action;
	enum xpon_tech mode;
	u32 flags = 0;

	sw_match = rule->ext_match_count > 0 ||
		   rule->wire_id == XPON_WIRE_ID_ANY ||
		   m->ethertype != 0 ||
		   m->outer_dei_valid || m->inner_dei_valid ||
		   m->outer_tpid_mode == XPON_TPID_MATCH_CUSTOM ||
		   m->inner_tpid_mode == XPON_TPID_MATCH_CUSTOM ||
		   m->tag_count == XPON_TAG_COUNT_ANY ||
		   m->tag_count >= 2 ||
		   (m->outer_tpid && m->outer_tpid != htons(ETH_P_8021Q)) ||
		   m->inner_tpid != 0 ||
		   (rule->ani_id && rule->ani_id != XPON_ANI_ANY);

	sw_action = a->pop_tags > 1 ||
		    a->push_inner || a->rewrite_inner ||
		    (a->new_outer_tpid && a->new_outer_tpid != htons(ETH_P_8021Q)) ||
		    (a->new_outer_tpid_mode != XPON_TPID_ACT_DEFAULT &&
		     a->new_outer_tpid_mode != XPON_TPID_ACT_8100) ||
		    (a->new_outer_vid_mode != XPON_VID_ACT_VALUE &&
		     a->new_outer_vid_mode != XPON_VID_ACT_PRESERVE) ||
		    (a->new_outer_pcp_mode != XPON_PCP_ACT_VALUE &&
		     a->new_outer_pcp_mode != XPON_PCP_ACT_PRESERVE) ||
		    a->new_outer_dei != XPON_DEI_ACT_PRESERVE ||
		    a->new_inner_tpid_mode != XPON_TPID_ACT_DEFAULT ||
		    (a->new_inner_vid_mode != XPON_VID_ACT_VALUE &&
		     a->new_inner_vid_mode != XPON_VID_ACT_PRESERVE) ||
		    (a->new_inner_pcp_mode != XPON_PCP_ACT_VALUE &&
		     a->new_inner_pcp_mode != XPON_PCP_ACT_PRESERVE) ||
		    a->new_inner_dei != XPON_DEI_ACT_PRESERVE;

	*ppe_unsafe = sw_match || sw_action;
	mode = READ_ONCE(dev->xpon_mode);

	if (!sw_match && !a->drop && rule->dir != XPON_UAPI_RULE_DOWNSTREAM &&
	    airoha_xpon_mode_is_itu(mode) &&
	    (rule->wire_id || rule->tcont_alloc_id))
		flags |= XPON_RULE_HW_CLASSIFY;

	if (!sw_match && !sw_action && has_vlan_action) {
		if (rule->dir != XPON_UAPI_RULE_DOWNSTREAM)
			flags |= XPON_RULE_HW_VLAN_TX;
		if (rule->dir != XPON_UAPI_RULE_UPSTREAM)
			flags |= XPON_RULE_HW_VLAN_RX;
	}

	return flags;
}

static int airoha_xpon_ndev_get_datapath_caps(struct net_device *netdev,
					      struct xpon_datapath_caps *caps)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	caps->rule_match_caps =
		XPON_RULE_MATCH_CAP_TAG_COUNT |
		XPON_RULE_MATCH_CAP_OUTER_TPID |
		XPON_RULE_MATCH_CAP_OUTER_VID |
		XPON_RULE_MATCH_CAP_OUTER_PCP |
		XPON_RULE_MATCH_CAP_UNI_ID |
		XPON_RULE_MATCH_CAP_WIRE_ID |
		XPON_RULE_MATCH_CAP_WILDCARD;

	caps->rule_action_caps =
		XPON_RULE_ACT_CAP_DROP |
		XPON_RULE_ACT_CAP_POP_1 |
		XPON_RULE_ACT_CAP_PUSH_OUTER |
		XPON_RULE_ACT_CAP_REWRITE_OUTER |
		XPON_RULE_ACT_CAP_CLASSIFY_Q |
		XPON_RULE_ACT_CAP_CLASSIFY_WIRE |
		XPON_RULE_ACT_CAP_CLASSIFY_TC |
		XPON_RULE_ACT_CAP_DS_INVERSE;

	if (!airoha_is_econet(dev->eth))
		caps->rule_action_caps |= XPON_RULE_ACT_CAP_METER;

	caps->filter_caps = 0;
	return 0;
}

static int airoha_xpon_ndev_check_rule(struct net_device *netdev,
				       const struct xpon_rule *rule,
				       u32 *supported_hw_flags)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	bool ppe_unsafe = false;

	*supported_hw_flags = airoha_xpon_rule_hw_flags(dev, rule, &ppe_unsafe);
	return 0;
}

static int airoha_xpon_ndev_program_rule(struct net_device *netdev,
					 const struct xpon_rule *rule,
					 bool add, u32 *hw_flags)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct airoha_xpon_service_cfg scfg = {};
	struct xpon_vlan_config vcfg = {};
	bool has_vlan_action, ppe_unsafe = false;
	u32 achieved = 0, capable;
	int ret;

	if (hw_flags)
		*hw_flags = 0;

	if (!add) {
		airoha_eth_xpon_delete_vlan(netdev, rule->id);
		airoha_eth_xpon_del_service(netdev, rule->id, NULL);
		return 0;
	}

	capable = airoha_xpon_rule_hw_flags(dev, rule, &ppe_unsafe);
	has_vlan_action = rule->action.drop || rule->action.pop_tags ||
			  rule->action.push_outer || rule->action.push_inner ||
			  rule->action.rewrite_outer || rule->action.rewrite_inner;

	/*
	 * Install a PPE safety guard when a rule uses features PPE cannot
	 * match/rewrite accurately (DEI, EtherType, multi-tag, DSCP->PBIT,
	 * copy tags, ext_match). net/xpon executes the full rule in SW.
	 */
	if (ppe_unsafe) {
		vcfg.cookie = rule->id;
		vcfg.port_id = rule->uni_id;
		vcfg.wire_id = rule->wire_id;
		vcfg.priority = rule->priority;
		vcfg.origin = rule->origin;
		vcfg.ppe_unsafe = true;
		vcfg.sw_only = true;
		vcfg.downstream_only = (rule->dir == XPON_UAPI_RULE_DOWNSTREAM);
		vcfg.downstream_valid = (rule->dir != XPON_UAPI_RULE_UPSTREAM);
		ret = airoha_eth_xpon_replace_vlan(netdev, &vcfg);
		if (ret)
			netdev_warn(netdev,
				    "xpon: failed to install PPE guard for SW-only rule %u (wire %u): %d\n",
				    rule->id, rule->wire_id, ret);

		if (capable & XPON_RULE_HW_CLASSIFY) {
			scfg.cookie = rule->id;
			scfg.origin = rule->origin;
			scfg.gem_port_id = rule->wire_id;
			scfg.tcont = rule->tcont_hw_slot & 0x1f;
			scfg.queue = rule->queue;
			scfg.vlan_valid = (rule->match.outer_vid < 4096);
			scfg.vlan_id = scfg.vlan_valid ? rule->match.outer_vid : 0;
			scfg.pcp_valid = (rule->match.outer_pcp < 8);
			scfg.pcp = scfg.pcp_valid ? rule->match.outer_pcp : 0;
			scfg.default_service = !scfg.vlan_valid && !scfg.pcp_valid;
			scfg.valid = true;
			if (!airoha_eth_xpon_add_service(netdev, &scfg))
				achieved |= XPON_RULE_HW_CLASSIFY;
		}

		if (hw_flags)
			*hw_flags = achieved;
		return 0;
	}

	/*
	 * Downstream-only rules (e.g. Multicast GEM IWTP for IPTV or
	 * asymmetric ME 171 DS rules) do not carry upstream TX traffic and
	 * have no T-CONT; skip the upstream TX classifier, but install the
	 * downstream VLAN translation/drop rule.
	 */
	if (rule->dir == XPON_UAPI_RULE_DOWNSTREAM) {
		if (!has_vlan_action)
			return 0;

		vcfg.cookie = rule->id;
		vcfg.port_id = rule->uni_id;
		vcfg.wire_id = rule->wire_id;
		vcfg.priority = rule->priority;
		vcfg.origin = rule->origin;
		vcfg.downstream_only = true;
		vcfg.downstream_valid = true;
		airoha_xpon_fill_vlan_rule(&vcfg.downstream, &rule->match,
					   &rule->action);
		ret = airoha_eth_xpon_replace_vlan(netdev, &vcfg);
		if (ret == -EOPNOTSUPP || ret == -ENOSPC)
			return 0;
		if (!ret && hw_flags)
			*hw_flags = XPON_RULE_HW_VLAN_RX;
		return ret;
	}

	/*
	 * Drop rules (e.g. ME 171 rm==3) must not install an upstream
	 * GEM/T-CONT classifier entry or become default_service.
	 */
	if (rule->action.drop) {
		vcfg.cookie = rule->id;
		vcfg.port_id = rule->uni_id;
		vcfg.wire_id = rule->wire_id;
		vcfg.priority = rule->priority;
		vcfg.origin = rule->origin;
		airoha_xpon_fill_vlan_rule(&vcfg.upstream, &rule->match,
					   &rule->action);
		ret = airoha_eth_xpon_replace_vlan(netdev, &vcfg);
		if (ret == -EOPNOTSUPP || ret == -ENOSPC)
			return 0;
		if (!ret && hw_flags)
			*hw_flags = XPON_RULE_HW_VLAN_TX;
		return ret;
	}

	if (capable & XPON_RULE_HW_CLASSIFY) {
		scfg.cookie = rule->id;
		scfg.origin = rule->origin;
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
		achieved |= XPON_RULE_HW_CLASSIFY;
	}

	/*
	 * Install pass-through rules in the VLAN table too so specific rules
	 * compete by priority against lower-priority wildcard drops (e.g.
	 * ME 171 priority 240) instead of being dropped before service lookup.
	 */
	if (has_vlan_action || rule->match.tag_count <= 2) {
		vcfg.cookie = rule->id;
		vcfg.port_id = rule->uni_id;
		vcfg.wire_id = rule->wire_id;
		vcfg.priority = rule->priority;
		vcfg.origin = rule->origin;
		airoha_xpon_fill_vlan_rule(&vcfg.upstream, &rule->match,
					   &rule->action);
		if (rule->dir != XPON_UAPI_RULE_UPSTREAM) {
			vcfg.downstream_valid = true;
			airoha_xpon_invert_vlan_rule(rule, &vcfg.downstream);
		}
		ret = airoha_eth_xpon_replace_vlan(netdev, &vcfg);
		if (!ret) {
			achieved |= capable & (XPON_RULE_HW_VLAN_TX |
					       XPON_RULE_HW_VLAN_RX);
		} else if (has_vlan_action &&
			   ret != -EOPNOTSUPP && ret != -ENOSPC) {
			if (achieved & XPON_RULE_HW_CLASSIFY)
				airoha_eth_xpon_del_service(netdev, rule->id, NULL);
			return ret;
		} else if (ret) {
			netdev_warn(netdev,
				    "xpon: VLAN table skipped rule %u (prio %u, wire %u): %d (SW fallback)\n",
				    rule->id, rule->priority, rule->wire_id, ret);
		}
	}

	if (hw_flags)
		*hw_flags = achieved;
	return 0;
}

static int airoha_xpon_ndev_offload_rule(struct net_device *netdev,
					 const struct xpon_rule *rule,
					 bool add)
{
	u32 hw_flags = 0;

	return airoha_xpon_ndev_program_rule(netdev, rule, add, &hw_flags);
}

static int airoha_xpon_ndev_program_filter(struct net_device *netdev,
					   const struct xpon_vlan_filter *filter,
					   bool add)
{
	/* ME 84 g/h/j VLAN filters run in net/xpon SW fallback. */
	return -EOPNOTSUPP;
}

static int airoha_xpon_ndev_program_meter(struct net_device *netdev,
					  const struct xpon_meter_cfg *meter,
					  bool add)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	struct xpon_tcont_trtcm trtcm = {};

	if (airoha_is_econet(dev->eth) || !meter)
		return -EOPNOTSUPP;
	if (meter->dir == XPON_UAPI_RULE_DOWNSTREAM || meter->hw_chan >= 32)
		return -EOPNOTSUPP;

	trtcm.hw_slot = meter->hw_chan;
	if (add) {
		trtcm.cir_kbps = meter->cir_kbps;
		trtcm.pir_kbps = meter->pir_kbps;
		trtcm.cbs_bytes = meter->cbs_bytes;
		trtcm.pbs_bytes = meter->pbs_bytes;
		trtcm.colour_mode = meter->colour_mode;
	}

	return airoha_qdma_set_xpon_tcont_trtcm(netdev, &trtcm);
}

static void airoha_xpon_ndev_batch_begin(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	mutex_lock(&flow_offload_mutex);
	if (dev->xpon_vlan_batch_depth++ == 0)
		airoha_ppe_xpon_vlan_update(dev->eth, true);
	mutex_unlock(&flow_offload_mutex);
}

static void airoha_xpon_ndev_batch_commit(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);

	mutex_lock(&flow_offload_mutex);
	if (dev->xpon_vlan_batch_depth && --dev->xpon_vlan_batch_depth == 0)
		airoha_ppe_xpon_vlan_update(dev->eth, false);
	mutex_unlock(&flow_offload_mutex);
}

static int airoha_xpon_ndev_get_rule_stats(struct net_device *netdev,
					   u32 rule_id,
					   struct xpon_rule_stats *stats)
{
	return -EOPNOTSUPP;
}

static int airoha_xpon_ndev_flush_rules(struct net_device *netdev, u8 origin)
{
	struct airoha_gdm_dev *dev = netdev_priv(netdev);
	int i, j;

	if (origin == XPON_RULE_ORIGIN_ALL) {
		airoha_eth_xpon_flush_services(netdev);
		return 0;
	}

	mutex_lock(&flow_offload_mutex);
	if (!dev->xpon_vlan_batch_depth)
		airoha_ppe_xpon_vlan_update(dev->eth, true);

	spin_lock_bh(&dev->xpon_service_lock);
	for (i = 0; i < dev->xpon_vlans.count; ) {
		if (dev->xpon_vlans.rules[i].origin == origin) {
			dev->xpon_vlans.count--;
			memmove(&dev->xpon_vlans.rules[i],
				&dev->xpon_vlans.rules[i + 1],
				(dev->xpon_vlans.count - i) *
				sizeof(dev->xpon_vlans.rules[0]));
			memset(&dev->xpon_vlans.rules[dev->xpon_vlans.count], 0,
			       sizeof(dev->xpon_vlans.rules[0]));
		} else {
			i++;
		}
	}
	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		bool tagged;

		if (!dev->xpon_services.rules[i].valid ||
		    dev->xpon_services.rules[i].origin != origin)
			continue;
		tagged = dev->xpon_services.rules[i].tag_untagged;
		for (j = dev->xpon_services.ncookies[i] - 1; j >= 0; j--) {
			u32 cookie = dev->xpon_services.cookies[i][j];

			airoha_xpon_forget_cookie(&dev->xpon_services, cookie);
		}
		if (tagged && !dev->xpon_services.rules[i].valid) {
			dev->xpon_tag_tci = 0;
			WRITE_ONCE(dev->xpon_strip_vid, 0);
		}
	}
	spin_unlock_bh(&dev->xpon_service_lock);

	if (!dev->xpon_vlan_batch_depth)
		airoha_ppe_xpon_vlan_update(dev->eth, false);
	mutex_unlock(&flow_offload_mutex);
	return 0;
}

static const struct xpon_netdev_ops airoha_xpon_netdev_ops = {
	.ctrl_xmit		= airoha_xpon_ndev_ctrl_xmit,
	.data_xmit		= airoha_xpon_ndev_data_xmit,
	.set_mode		= airoha_xpon_ndev_set_mode,
	.offload_rule		= airoha_xpon_ndev_offload_rule,
	.set_tcont_qos		= airoha_qdma_set_xpon_tcont_qos,
	.set_tcont_trtcm	= airoha_qdma_set_xpon_tcont_trtcm,
	.set_queue_drop		= airoha_qdma_set_xpon_queue_drop,
	.get_datapath_caps	= airoha_xpon_ndev_get_datapath_caps,
	.check_rule		= airoha_xpon_ndev_check_rule,
	.program_rule		= airoha_xpon_ndev_program_rule,
	.program_filter		= airoha_xpon_ndev_program_filter,
	.program_meter		= airoha_xpon_ndev_program_meter,
	.batch_begin		= airoha_xpon_ndev_batch_begin,
	.batch_commit		= airoha_xpon_ndev_batch_commit,
	.get_rule_stats		= airoha_xpon_ndev_get_rule_stats,
	.flush_rules		= airoha_xpon_ndev_flush_rules,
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

int econet_validate_xpon_gdm2(struct net_device *netdev,
			      struct airoha_gdm_dev **gdm)
{
	struct airoha_gdm_dev *port;

	if (!netdev)
		return -EINVAL;

	port = netdev_priv(netdev);
	if (!port->eth ||
	    !airoha_is(port->eth, 751221, 751627, 7528) ||
	    port->fport != ETX_FPORT_GDM2)
		return -EOPNOTSUPP;

	*gdm = port;
	return 0;
}

int econet_xpon_lookup_service(struct airoha_gdm_dev *port,
				      bool vlan_valid, u16 vlan_id,
				      bool pcp_valid, u8 pcp,
				      struct airoha_xpon_tx_info *info)
{
	const struct airoha_xpon_service_cfg *best;

	spin_lock_bh(&port->xpon_service_lock);
	best = airoha_xpon_match_service(&port->xpon_services, vlan_valid, vlan_id, pcp_valid, pcp);

	if (best) {
		info->gem_port_id = best->gem_port_id;
		info->tcont = best->tcont;
		info->queue = best->queue;
		info->oam = false;
	}
	spin_unlock_bh(&port->xpon_service_lock);

	return best ? 0 : -ENOENT;
}

static int econet_set_xpon_mode(struct net_device *netdev,
				enum xpon_tech mode)
{
	struct airoha_gdm_dev *port;
	int ret;

	ret = econet_validate_xpon_gdm2(netdev, &port);
	if (ret)
		return ret;
	if (mode != XPON_TECH_GPON && mode != XPON_TECH_EPON)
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
				    enum xpon_tech mode, bool enable)
{
	struct airoha_gdm_dev *port;
	int ret;

	ret = econet_validate_xpon_gdm2(netdev, &port);
	if (ret)
		return ret;

	switch (mode) {
	case XPON_TECH_GPON:
		/* EN7521 feDevGdm2Cdm2Stop(XPON_DISABLE): only downstream
		 * receive channels 0 and 1 are released here. T-CONT TX/HWF
		 * channels are enabled when their Alloc-ID is provisioned.
		 */
		airoha_fe_rmw(port->eth, REG_GDM_RXCHN_EN(AIROHA_GDM2_IDX),
			      EN751221_GPON_RX_CHN_MASK,
			      enable ? EN751221_GPON_RX_CHN_MASK : 0);
		break;
	case XPON_TECH_EPON:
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
				enum xpon_tech mode,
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
	if (port->mode == AIROHA_GDM_MODE_ETHERNET ||
	    port->mode == AIROHA_GDM_MODE_XDSL)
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
	    READ_ONCE(port->xpon_mode) != XPON_TECH_GPON)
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

	if (airoha_shared_irq(eth)) {
		u32 val;

		saved->cfg = airoha_qdma_rr(qdma, REG_EN751221_PSE_BUF_USAGE_CFG);
		val = saved->cfg & ~(EN751221_PSE_BUF_CHAN_THR_MASK |
				     EN751221_PSE_BUF_TOTAL_THR_MASK);
		val |= EN751221_PSE_BUF_CTRL_EN |
		       FIELD_PREP(EN751221_PSE_BUF_CHAN_THR_MASK, 1) |
		       FIELD_PREP(EN751221_PSE_BUF_TOTAL_THR_MASK, 0x40);
		airoha_qdma_wr(qdma, REG_EN751221_PSE_BUF_USAGE_CFG, val);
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

	if (airoha_shared_irq(eth)) {
		airoha_qdma_wr(qdma, REG_EN751221_PSE_BUF_USAGE_CFG, saved->cfg);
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
	if (airoha_is(eth, 751221) && airoha_pse_iq_abnormal(eth)) {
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

	airoha_ppe_xpon_purge_channel(eth, channel);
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

	en7512 = airoha_is(eth, 751221, 751627, 7528);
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

	if (airoha_is(eth, 751221) && airoha_pse_iq_abnormal(eth)) {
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
					  (airoha_xpon_mode_is_ieee(dev->xpon_mode) &&
					   !airoha_xpon_has_10g_mac(eth)) ?
					  8 : 32);
	else
		airoha_retire_drop(eth, netdev);

	if (airoha_is(eth, 7523, 7552, 7581, 7583))
		airoha_eth_update_gpon_pse_buf(dev, 1);

	WRITE_ONCE(dev->xpon_tx_stopped, false);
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

int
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
		service = airoha_xpon_match_service(&dev->xpon_services, true, tci & VLAN_VID_MASK,
						    true,
						    (tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT);
	info->tag = !!service;
	info->tag_tci = tci;
	if (!service)
		service = airoha_xpon_match_service(&dev->xpon_services, vlan_valid, vlan_id,
						    pcp_valid, pcp);
	if (service) {
		info->gem_port_id = service->gem_port_id;
		info->tcont = service->tcont;
		info->queue = service->queue;
		info->oam = false;
	}
	spin_unlock_bh(&dev->xpon_service_lock);

	return service ? 0 : -ENOENT;
}

int airoha_xpon_get_tx_info(struct net_device *netdev, bool vlan_valid,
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
	    !airoha_xpon_mode_is_itu(dev->xpon_mode))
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

static int airoha_xpon_add_service(struct net_device *netdev,
				const struct airoha_xpon_service_cfg *cfg)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);
	struct airoha_gdm_dev *dev;
	int ret;

	if (!ops || !ops->validate_service)
		return -EOPNOTSUPP;
	if (!cfg || cfg->gem_port_id > ops->max_service_gem || cfg->tcont >= 32 ||
	    cfg->queue >= AIROHA_NUM_QOS_QUEUES)
		return -EINVAL;
	ret = ops->validate_service(netdev, &dev);
	if (ret)
		return ret;
	return airoha_xpon_add_service_locked(netdev, dev, cfg);
}

static bool airoha_xpon_del_service(struct net_device *netdev, u32 cookie,
				  u16 *gem_port_id)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);
	struct airoha_gdm_dev *dev;

	if (!ops || !ops->validate_service || ops->validate_service(netdev, &dev))
		return false;
	return airoha_xpon_remove_service(dev, cookie, gem_port_id);
}

static bool airoha_xpon_has_gem_service(struct net_device *netdev,
				     u16 gem_port_id)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);
	struct airoha_gdm_dev *dev;
	bool found = false;
	int i;

	if (!ops || !ops->validate_service || ops->validate_service(netdev, &dev))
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
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);
	struct airoha_gdm_dev *dev;

	if (!ops || !ops->validate_service || ops->validate_service(netdev, &dev))
		return;

	spin_lock_bh(&dev->xpon_service_lock);
	memset(&dev->xpon_services, 0, sizeof(dev->xpon_services));
	dev->xpon_tag_tci = 0;
	WRITE_ONCE(dev->xpon_strip_vid, 0);
	spin_unlock_bh(&dev->xpon_service_lock);
}

static const struct airoha_eth_xpon_ops econet_xpon_ops = {
	.validate_service = econet_validate_xpon_gdm2,
	.max_service_gem = GENMASK(11, 0),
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
	.xmit_oam = airoha_qdma_xmit_xpon_oam,
	.add_service = airoha_xpon_add_service,
	.get_tx_info = econet_xpon_get_tx_info,
	.del_service = airoha_xpon_del_service,
	.has_gem_service = airoha_xpon_has_gem_service,
	.flush_services = airoha_xpon_flush_services,
	.retire_all = airoha_retire_all,
	.retire_channel = airoha_retire_channel,
};

static const struct airoha_eth_xpon_ops airoha_xpon_ops = {
	.validate_service = airoha_validate_xpon_gdm2,
	.max_service_gem = U16_MAX,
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
	.xmit_oam = airoha_qdma_xmit_xpon_oam,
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
 * Airoha backend and use the EcoNet OAM/service format for descriptor
 * handling.
 */
static const struct airoha_eth_xpon_ops en7528_xpon_ops = {
	.validate_service = econet_validate_xpon_gdm2,
	.max_service_gem = GENMASK(11, 0),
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
	.xmit_oam = airoha_qdma_xmit_xpon_oam,
	.add_service = airoha_xpon_add_service,
	.get_tx_info = econet_xpon_get_tx_info,
	.del_service = airoha_xpon_del_service,
	.has_gem_service = airoha_xpon_has_gem_service,
	.flush_services = airoha_xpon_flush_services,
	.retire_all = airoha_retire_all,
	.retire_channel = airoha_retire_channel,
};

static const struct airoha_eth_xpon_ops *airoha_eth_get_xpon_ops(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = airoha_gdm_from_netdev(netdev);

	if (!dev || !dev->port || !dev->eth || !dev->eth->soc ||
	    dev->port->id != AIROHA_GDM2_IDX ||
	    dev->mode == AIROHA_GDM_MODE_ETHERNET ||
	    dev->mode == AIROHA_GDM_MODE_XDSL)
		return NULL;

	switch (dev->eth->soc->version) {
	case 0x751221:
		return &econet_xpon_ops;
	case 0x751627:
	case 0x7528:
		return &en7528_xpon_ops;
	case 0x7580:
	case 0x7523:
	case 0x7581:
	case 0x7583:
	case 0x7552:
		return &airoha_xpon_ops;
	default:
		return NULL;
	}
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
			     enum xpon_tech mode)
{
	const struct airoha_eth_xpon_ops *ops = airoha_eth_get_xpon_ops(netdev);

	return ops && ops->set_mode ? ops->set_mode(netdev, mode) : -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(airoha_eth_set_xpon_mode);

int airoha_eth_set_xpon_datapath(struct net_device *netdev,
				 enum xpon_tech mode, bool enable)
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
			     enum xpon_tech mode,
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
	if (!ops || !ops->add_service || !ops->validate_service)
		return -EOPNOTSUPP;

	ret = ops->validate_service(netdev, &dev);
	max_gem = ops->max_service_gem;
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
	if (!test_bit(AIROHA_DEV_F_XPON_MANAGED, &(*dev)->flags))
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
	if (!config->sw_only && !config->downstream_only &&
	    !config->upstream.drop &&
	    airoha_xpon_mode_is_itu(READ_ONCE(dev->xpon_mode)) &&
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
	if (!dev->xpon_vlan_batch_depth)
		airoha_ppe_xpon_vlan_update(dev->eth, true);
	spin_lock_bh(&dev->xpon_service_lock);
	dev->xpon_vlans = *next;
	spin_unlock_bh(&dev->xpon_service_lock);
	if (!dev->xpon_vlan_batch_depth)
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

	if (!dev->xpon_vlan_batch_depth)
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

	if (!dev->xpon_vlan_batch_depth)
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
	if (!dev->xpon_vlan_batch_depth)
		airoha_ppe_xpon_vlan_update(dev->eth, true);

	spin_lock_bh(&dev->xpon_service_lock);
	memset(&dev->xpon_vlans, 0, sizeof(dev->xpon_vlans));
	spin_unlock_bh(&dev->xpon_service_lock);

	ops->flush_services(netdev);
	if (!dev->xpon_vlan_batch_depth)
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

/*
 * Synchronize QDMA1/FE EPON FEC overhead accounting registers:
 *   EN7528: QDMA1 0x630 (FE 0x5630) + overhead 0x634 (FE 0x5634 = 0xcf506)
 *   EN7523/AN7552 (1G): QDMA1 0x1130 (FE 0x7130) + overhead 0x1134 = 0x010c
 *   AN7581/AN7583: QDMA1 0x1130 only (0x1134 is QDMA_CSR_VCHNL_WEIGHT_CFG!);
 *                  10G/10G XEPON forces 0x1130 = 0 (AN7581.c:523-531).
 *   EN7580: neither register is touched by en7580_epon_set_llid_tx_fec().
 */
int airoha_eth_xpon_set_epon_fec_mode(struct net_device *netdev, u16 llid_idx,
				      bool enable, bool is_10g_10g)
{
	struct airoha_gdm_dev *dev;
	struct airoha_qdma *qdma;
	struct airoha_eth *eth;
	u32 reg, ovh_reg = 0, ovh_val = 0, val;
	unsigned int max_llid;
	unsigned long flags;
	enum xpon_tech mode;

	if (!netdev)
		return -EINVAL;

	dev = airoha_gdm_from_netdev(netdev);
	if (!dev || !dev->eth)
		return -ENODEV;

	eth = dev->eth;
	qdma = &eth->qdma[1];
	if (!qdma->regs)
		return -ENODEV;

	if (airoha_is(eth, 7580))
		return 0;

	mode = READ_ONCE(dev->xpon_mode);
	if (airoha_is(eth, 7528)) {
		reg = 0x630;
		ovh_reg = 0x634;
		ovh_val = 0xcf506;
		max_llid = 8;
	} else if (airoha_is(eth, 7523, 7552)) {
		reg = 0x1130;
		if (mode == XPON_TECH_EPON) {
			ovh_reg = 0x1134;
			ovh_val = 0x010c;
		}
		max_llid = 8;
	} else if (airoha_is(eth, 7581, 7583)) {
		reg = 0x1130;
		max_llid = 32;
	} else {
		return -EOPNOTSUPP;
	}

	if (llid_idx >= max_llid)
		return -EINVAL;

	spin_lock_irqsave(&dev->xpon_state_lock, flags);
	if (airoha_is(eth, 7581, 7583) && mode == XPON_TECH_XEPON &&
	    is_10g_10g) {
		airoha_qdma_wr(qdma, reg, 0);
	} else {
		if (ovh_reg)
			airoha_qdma_wr(qdma, ovh_reg, ovh_val);
		val = airoha_qdma_rr(qdma, reg);
		if (enable)
			val |= BIT(llid_idx);
		else
			val &= ~BIT(llid_idx);
		airoha_qdma_wr(qdma, reg, val);
	}
	spin_unlock_irqrestore(&dev->xpon_state_lock, flags);

	return 0;
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_set_epon_fec_mode);

int airoha_eth_xpon_set_epon_fec(struct net_device *netdev, u16 llid_idx,
				 bool enable)
{
	return airoha_eth_xpon_set_epon_fec_mode(netdev, llid_idx, enable,
						 false);
}
EXPORT_SYMBOL_GPL(airoha_eth_xpon_set_epon_fec);

