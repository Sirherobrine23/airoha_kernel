// SPDX-License-Identifier: GPL-2.0-only
/* Shared Airoha/EcoNet digital xPON PHY backend using the xPON PHY subsystem. */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include "xpon.h"

const struct xpon_link_mode airoha_xpon_phy_1g_modes[] = {
	{ .tech = XPON_TECH_GPON, .rx_rate_mbps = 2488, .tx_rate_mbps = 1244 },
	{ .tech = XPON_TECH_EPON, .rx_rate_mbps = 1250, .tx_rate_mbps = 1250 },
};
EXPORT_SYMBOL_GPL(airoha_xpon_phy_1g_modes);

const size_t airoha_xpon_phy_1g_num_modes = ARRAY_SIZE(airoha_xpon_phy_1g_modes);
EXPORT_SYMBOL_GPL(airoha_xpon_phy_1g_num_modes);

static void __iomem *airoha_xpon_phy_reg(struct airoha_xpon_phy *priv, u32 reg)
{
	if (priv->soc->pma_offset && reg >= priv->soc->pma_offset &&
	    (priv->soc->pma_offset > priv->soc->ana_offset ||
	     reg < priv->soc->ana_offset))
		return priv->pma_base + reg - priv->soc->pma_offset;
	if (priv->soc->ana_offset && reg >= priv->soc->ana_offset)
		return priv->ana_base + reg - priv->soc->ana_offset;
	return priv->base + reg;
}

u32 airoha_xpon_phy_read(struct airoha_xpon_phy *priv, u32 reg)
{
	return readl(airoha_xpon_phy_reg(priv, reg));
}
EXPORT_SYMBOL_GPL(airoha_xpon_phy_read);

void airoha_xpon_phy_write(struct airoha_xpon_phy *priv, u32 reg, u32 val)
{
	writel(val, airoha_xpon_phy_reg(priv, reg));
}
EXPORT_SYMBOL_GPL(airoha_xpon_phy_write);

void airoha_xpon_phy_rmw(struct airoha_xpon_phy *priv, u32 reg,
			 u32 mask, u32 val)
{
	u32 regval = airoha_xpon_phy_read(priv, reg);

	regval &= ~mask;
	regval |= val & mask;
	airoha_xpon_phy_write(priv, reg, regval);
}
EXPORT_SYMBOL_GPL(airoha_xpon_phy_rmw);

void airoha_xpon_phy_run(struct airoha_xpon_phy *priv,
			 const struct airoha_xpon_phy_step *seq, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (seq[i].reg == AIROHA_XPON_PHY_DELAY)
			fsleep(seq[i].value);
		else
			airoha_xpon_phy_rmw(priv, seq[i].reg, seq[i].mask,
					    seq[i].value);
	}
}
EXPORT_SYMBOL_GPL(airoha_xpon_phy_run);

void airoha_xpon_phy_set_tx_gpio(struct airoha_xpon_phy *priv, bool enable)
{
	priv->tx_enabled = enable;
	if (!priv->tx_disable_gpio)
		return;
	gpiod_set_value_cansleep(priv->tx_disable_gpio, !enable);
}
EXPORT_SYMBOL_GPL(airoha_xpon_phy_set_tx_gpio);

void airoha_xpon_phy_set_vcc_enabled(struct airoha_xpon_phy *priv, bool enable)
{
	if (!priv->vcc_disable_gpio)
		return;
	gpiod_set_value_cansleep(priv->vcc_disable_gpio, !enable);
}
EXPORT_SYMBOL_GPL(airoha_xpon_phy_set_vcc_enabled);

static u32 airoha_xpon_phy_state(struct airoha_xpon_phy *priv)
{
	return FIELD_GET(XPON_PHYSTA1_STATE_MASK,
			 airoha_xpon_phy_read(priv, XPON_PHYSTA1));
}

static bool airoha_xpon_phy_ready(struct airoha_xpon_phy *priv)
{
	return airoha_xpon_phy_state(priv) == XPON_PHYSTA1_READY;
}

static bool airoha_xpon_phy_los(struct airoha_xpon_phy *priv)
{
	return airoha_xpon_phy_read(priv, XPON_TRANS_STATUS) &
		XPON_TRANS_STATUS_LOS;
}

void econet_xpon_phy_counter_clear(struct airoha_xpon_phy *priv, u32 mask)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->counter_lock, flags);
	if (mask & ECONET_XPON_COUNTER_CLEAR_RX0)
		airoha_xpon_phy_write(priv, XPON_RX_COUNTER_CTRL, BIT(1));
	if (mask & ECONET_XPON_COUNTER_CLEAR_RX1) {
		airoha_xpon_phy_write(priv, XPON_RX_COUNTER_CTRL, BIT(3));
		priv->bip_unreported = 0;
	}
	if (mask & ECONET_XPON_COUNTER_CLEAR_RX2)
		airoha_xpon_phy_write(priv, XPON_RX_COUNTER_CTRL, BIT(5));
	if (mask & ECONET_XPON_COUNTER_CLEAR_GPON_TX)
		airoha_xpon_phy_rmw(priv, XPON_GPON_TX_COUNTER_CTRL, BIT(2),
				    BIT(2));
	if (mask & ECONET_XPON_COUNTER_CLEAR_RX3)
		airoha_xpon_phy_write(priv, XPON_RX_COUNTER_CTRL2, BIT(4));
	spin_unlock_irqrestore(&priv->counter_lock, flags);
}
EXPORT_SYMBOL_GPL(econet_xpon_phy_counter_clear);

void econet_xpon_phy_counter_init(struct airoha_xpon_phy *priv)
{
	u32 val;

	val = airoha_xpon_phy_read(priv, XPON_RX_COUNTER_ENABLE);
	val &= ~ECONET_XPON_COUNTER_ENABLE_MASK;
	val |= ECONET_XPON_COUNTER_ENABLE_MASK;
	udelay(1);
	airoha_xpon_phy_write(priv, XPON_RX_COUNTER_ENABLE, val);
	econet_xpon_phy_counter_clear(priv, ECONET_XPON_COUNTER_ENABLE_MASK);
}
EXPORT_SYMBOL_GPL(econet_xpon_phy_counter_init);

static int airoha_xpon_phy_mode_to_submode(const struct xpon_link_mode *mode,
					   enum airoha_xpon_phy_submode *out)
{
	switch (mode->tech) {
	case XPON_TECH_GPON:
		*out = AIROHA_XPON_PHY_SUBMODE_GPON;
		return 0;
	case XPON_TECH_EPON:
		*out = AIROHA_XPON_PHY_SUBMODE_EPON;
		return 0;
	case XPON_TECH_XGSPON:
		*out = AIROHA_XPON_PHY_SUBMODE_XGSPON;
		return 0;
	case XPON_TECH_XEPON:
		if (mode->tx_rate_mbps && mode->tx_rate_mbps <= 1250)
			*out = AIROHA_XPON_PHY_SUBMODE_XEPON_10G_1G;
		else
			*out = AIROHA_XPON_PHY_SUBMODE_XEPON_10G_10G;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static bool airoha_xpon_phy_gpon_active(struct airoha_xpon_phy *priv)
{
	return priv->submode == AIROHA_XPON_PHY_SUBMODE_GPON &&
	       priv->initialized && READ_ONCE(priv->powered);
}

static void airoha_xpon_phy_complete_ready(struct airoha_xpon_phy *priv)
{
	if (priv->soc->complete_ready)
		priv->soc->complete_ready(priv);
	priv->ready_reported = true;
	if (priv->xphy)
		xpon_phy_notify_event(priv->xphy, XPON_PHY_EVENT_LINK);
}

static void airoha_xpon_phy_ready_work(struct work_struct *work)
{
	struct airoha_xpon_phy *priv =
		container_of(to_delayed_work(work),
			     struct airoha_xpon_phy, ready_work);
	u32 state, val;

	if (!READ_ONCE(priv->powered))
		return;

	state = airoha_xpon_phy_state(priv);
	if (state == XPON_PHYSTA1_READY) {
		if (!priv->ready_reported)
			airoha_xpon_phy_complete_ready(priv);
	} else {
		if (priv->ready_reported) {
			priv->ready_reported = false;
			if (priv->xphy)
				xpon_phy_notify_event(priv->xphy,
						      XPON_PHY_EVENT_LINK |
						      XPON_PHY_EVENT_LOS);
		}
		if (state == XPON_PHYSTA1_SYNCING && !airoha_xpon_phy_los(priv)) {
			if (priv->soc->reset_rx) {
				priv->soc->reset_rx(priv);
			} else {
				val = airoha_xpon_phy_read(priv, XPON_PHYSET3);
				airoha_xpon_phy_write(priv, XPON_PHYSET3,
						      val | XPON_PHYSET3_PLL_RST |
						      XPON_PHYSET3_COUNTER_RST);
				mdelay(1);
				airoha_xpon_phy_write(priv, XPON_PHYSET3, val);
			}
		}
	}

	if (READ_ONCE(priv->powered))
		mod_delayed_work(system_wq, &priv->ready_work,
				 msecs_to_jiffies(XPON_READY_RECOVERY_MS));
}

static int airoha_xpon_phy_op_init(struct xpon_phy *xphy)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	int ret;

	if (priv->soc->init)
		return priv->soc->init(priv);

	if (priv->soc->pre_init) {
		ret = priv->soc->pre_init(priv);
		if (ret)
			return ret;
	}
	ret = reset_control_assert(priv->reset);
	if (ret)
		return ret;
	udelay(1);
	ret = reset_control_deassert(priv->reset);
	if (ret)
		return ret;
	mdelay(1);
	priv->initialized = true;
	return 0;
}

static void airoha_xpon_phy_op_shutdown(struct xpon_phy *xphy)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);

	if (priv->soc->exit) {
		priv->soc->exit(priv);
		return;
	}

	WRITE_ONCE(priv->powered, false);
	cancel_delayed_work_sync(&priv->ready_work);
	priv->ready_reported = false;
	priv->initialized = false;
	reset_control_assert(priv->reset);
}

static int airoha_xpon_phy_op_set_mode(struct xpon_phy *xphy,
				       const struct xpon_link_mode *mode)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	enum airoha_xpon_phy_submode submode;
	int ret;

	ret = airoha_xpon_phy_mode_to_submode(mode, &submode);
	if (ret)
		return ret;

	if (priv->soc->set_submode)
		return priv->soc->set_submode(priv, submode);

	if (submode != AIROHA_XPON_PHY_SUBMODE_GPON &&
	    submode != AIROHA_XPON_PHY_SUBMODE_EPON)
		return -EOPNOTSUPP;

	priv->submode = submode;
	return 0;
}

static int airoha_xpon_phy_op_power_on(struct xpon_phy *xphy)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	int ret;

	if (priv->soc->power_on)
		return priv->soc->power_on(priv);

	if (!priv->initialized)
		return -EINVAL;

	airoha_xpon_phy_set_vcc_enabled(priv, true);
	airoha_xpon_phy_set_tx_gpio(priv, false);

	ret = priv->soc->configure(priv);
	if (ret) {
		airoha_xpon_phy_set_tx_gpio(priv, false);
		airoha_xpon_phy_set_vcc_enabled(priv, false);
		return ret;
	}

	airoha_xpon_phy_set_tx_gpio(priv, true);
	WRITE_ONCE(priv->powered, true);
	priv->ready_reported = false;

	if (airoha_xpon_phy_state(priv) == XPON_PHYSTA1_READY)
		airoha_xpon_phy_complete_ready(priv);

	mod_delayed_work(system_wq, &priv->ready_work,
			 msecs_to_jiffies(XPON_READY_RECOVERY_MS));
	return 0;
}

static int airoha_xpon_phy_op_power_off(struct xpon_phy *xphy)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);

	if (priv->soc->power_off)
		return priv->soc->power_off(priv);

	if (!READ_ONCE(priv->powered))
		return 0;

	WRITE_ONCE(priv->powered, false);
	cancel_delayed_work_sync(&priv->ready_work);
	priv->ready_reported = false;

	airoha_xpon_phy_set_tx_gpio(priv, false);
	if (priv->soc->manages_fw_ready)
		airoha_xpon_phy_rmw(priv, XPON_PHYFWREADY,
				    XPON_PHYFWREADY_READY, 0);
	airoha_xpon_phy_write(priv, XPON_INT_ENABLE, 0);
	if (priv->soc->has_integrated_pma)
		airoha_xpon_phy_write(priv, XPON_PMA_INT_ENABLE, 0);
	airoha_xpon_phy_set_vcc_enabled(priv, false);
	return 0;
}

static int airoha_xpon_phy_op_reset_rx(struct xpon_phy *xphy)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);

	if (!READ_ONCE(priv->powered))
		return -EHOSTDOWN;
	if (priv->soc->reset_rx) {
		priv->soc->reset_rx(priv);
		return 0;
	}
	return -EOPNOTSUPP;
}

static int airoha_xpon_phy_op_set_tx_enable(struct xpon_phy *xphy, bool enable)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);

	if (priv->soc->set_tx_enable)
		return priv->soc->set_tx_enable(priv, enable);

	airoha_xpon_phy_set_tx_gpio(priv, enable);
	return 0;
}

static int airoha_xpon_phy_op_set_tx_mode(struct xpon_phy *xphy,
					  enum xpon_phy_tx_mode mode)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	bool enable;

	if (mode == XPON_PHY_TX_OFF)
		return airoha_xpon_phy_op_set_tx_enable(xphy, false);
	if (mode != XPON_PHY_TX_BURST && mode != XPON_PHY_TX_CALIB_PRBS)
		return -EOPNOTSUPP;

	if (!airoha_xpon_phy_gpon_active(priv))
		return -EHOSTDOWN;

	enable = (mode == XPON_PHY_TX_CALIB_PRBS);
	if (priv->soc->set_tx_calibration_mode)
		return priv->soc->set_tx_calibration_mode(priv, enable);

	if (enable) {
		airoha_xpon_phy_rmw(priv, XPON_PHYSET1,
				    XPON_PHYSET1_TX_LOCK_REF,
				    XPON_PHYSET1_TX_LOCK_REF);
		airoha_xpon_phy_write(priv, XPON_BISTCTL_LOOPBACK_SEL,
				      XPON_BIST_PRBS23);
		airoha_xpon_phy_write(priv, XPON_BISTCTL_PRBS_TX_EN, 1);
	} else {
		airoha_xpon_phy_write(priv, XPON_BISTCTL_PRBS_TX_EN, 0);
		airoha_xpon_phy_write(priv, XPON_BISTCTL_LOOPBACK_SEL, 0);
		airoha_xpon_phy_rmw(priv, XPON_PHYSET1,
				    XPON_PHYSET1_TX_LOCK_REF, 0);
	}
	return 0;
}

static int
airoha_xpon_phy_op_set_gpon_overhead(struct xpon_phy *xphy,
				     const struct xpon_phy_gpon_overhead *ovh)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	u32 preamble, delimiter_guard;

	if (!airoha_xpon_phy_gpon_active(priv))
		return -EHOSTDOWN;

	preamble = FIELD_PREP(XPON_GPON_PREAMBLE_GUARD_MASK, ovh->guard_bits) |
		   FIELD_PREP(XPON_GPON_PREAMBLE_T1_MASK, ovh->t2_pbits) |
		   FIELD_PREP(XPON_GPON_PREAMBLE_T2_MASK, ovh->t1_pbits) |
		   FIELD_PREP(XPON_GPON_PREAMBLE_T3_MASK, ovh->t3_pattern);
	delimiter_guard = ((u32)XPON_GPON_TX_ENABLE_PATTERN << 24) |
			  ((u32)ovh->delimiter[0] << 16) |
			  ((u32)ovh->delimiter[1] << 8) |
			  ovh->delimiter[2];

	airoha_xpon_phy_write(priv, XPON_GPON_PREAMBLE, preamble);
	airoha_xpon_phy_write(priv, XPON_GPON_DELIMITER_GUARD, delimiter_guard);
	dev_dbg(priv->dev,
		"GPON PHY overhead: guard=%u t1=%u t2=%u t3=%u preamble=%#010x delimiter=%#010x\n",
		ovh->guard_bits, ovh->t1_pbits, ovh->t2_pbits,
		ovh->t3_pattern, preamble, delimiter_guard);
	return 0;
}

static int
airoha_xpon_phy_op_set_gpon_ext_preamble(struct xpon_phy *xphy,
					 const struct xpon_phy_gpon_ext_preamble *ext)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	u32 mask, val;

	if (!airoha_xpon_phy_gpon_active(priv))
		return -EHOSTDOWN;

	mask = XPON_GPON_EXT_O3_O4_MASK | XPON_GPON_EXT_O5_MASK |
	       XPON_GPON_EXT_MODE | XPON_GPON_EXT_OPER_MASK;
	val = FIELD_PREP(XPON_GPON_EXT_O3_O4_MASK, ext->o3_o4_preamble) |
	      FIELD_PREP(XPON_GPON_EXT_O5_MASK, ext->o5_preamble) |
	      XPON_GPON_EXT_MODE |
	      FIELD_PREP(XPON_GPON_EXT_OPER_MASK, 2);

	airoha_xpon_phy_rmw(priv, XPON_GPON_EXT_PREAMBLE, mask, val);
	return 0;
}

static int airoha_xpon_phy_op_set_gpon_state(struct xpon_phy *xphy,
					     enum xpon_phy_gpon_state state)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	u32 mask, val;

	if (!airoha_xpon_phy_gpon_active(priv))
		return -EHOSTDOWN;

	switch (state) {
	case XPON_PHY_GPON_DISABLED:
		mask = XPON_GPON_EXT_O3_O4_MASK | XPON_GPON_EXT_O5_MASK |
		       XPON_GPON_EXT_MODE | XPON_GPON_EXT_OPER_MASK;
		val = 0;
		break;
	case XPON_PHY_GPON_RANGING:
		mask = XPON_GPON_EXT_OPER_MASK;
		val = FIELD_PREP(XPON_GPON_EXT_OPER_MASK, 2);
		break;
	case XPON_PHY_GPON_OPERATION:
		mask = XPON_GPON_EXT_OPER_MASK;
		val = FIELD_PREP(XPON_GPON_EXT_OPER_MASK, 3);
		break;
	default:
		return -EINVAL;
	}

	airoha_xpon_phy_rmw(priv, XPON_GPON_EXT_PREAMBLE, mask, val);
	return 0;
}

static int airoha_xpon_phy_op_set_gpon_bit_delay(struct xpon_phy *xphy,
						 u8 delay_bits)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);

	if (delay_bits > 7)
		return -EINVAL;
	if (!priv->soc->gpon_bit_delay_reg)
		return -EOPNOTSUPP;
	if (!airoha_xpon_phy_gpon_active(priv))
		return -EHOSTDOWN;

	airoha_xpon_phy_rmw(priv, priv->soc->gpon_bit_delay_reg,
			    priv->soc->gpon_bit_delay_mask |
			    priv->soc->gpon_bit_delay_enable,
			    field_prep(priv->soc->gpon_bit_delay_mask, delay_bits) |
			    (delay_bits ? priv->soc->gpon_bit_delay_enable : 0));
	dev_dbg(priv->dev, "GPON PHY bit_delay=%u reg=%#x val=%#x\n",
		delay_bits, priv->soc->gpon_bit_delay_reg,
		airoha_xpon_phy_read(priv, priv->soc->gpon_bit_delay_reg));
	return 0;
}

static int
airoha_xpon_phy_op_set_burst_profile(struct xpon_phy *xphy,
				     const struct xpon_phy_burst_profile *profile)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	u32 offset, mask, info;

	if (profile->index > 3 || !profile->preamble_len ||
	    profile->preamble_len > 8 || profile->delimiter_len > 8)
		return -EINVAL;
	if (!priv->soc->has_xgspon_profiles ||
	    priv->submode != AIROHA_XPON_PHY_SUBMODE_XGSPON)
		return -EOPNOTSUPP;
	if (!READ_ONCE(priv->powered))
		return -ENOLINK;

	offset = profile->index * 8;
	airoha_xpon_phy_write(priv, XPON_XGS_PREAMBLE_UPPER + offset,
			      get_unaligned_be32(profile->preamble));
	airoha_xpon_phy_write(priv, XPON_XGS_PREAMBLE_LOWER + offset,
			      get_unaligned_be32(profile->preamble + 4));
	airoha_xpon_phy_write(priv, XPON_XGS_DELIMITER_UPPER + offset,
			      get_unaligned_be32(profile->delimiter));
	airoha_xpon_phy_write(priv, XPON_XGS_DELIMITER_LOWER + offset,
			      get_unaligned_be32(profile->delimiter + 4));
	mask = BIT(profile->index * 8);
	airoha_xpon_phy_rmw(priv, XPON_XGS_TX_FEC_ENABLE, mask,
			    profile->fec ? mask : 0);
	info = FIELD_PREP(GENMASK(23, 16), profile->preamble_repeat) |
	       FIELD_PREP(GENMASK(11, 8), profile->preamble_len) |
	       FIELD_PREP(GENMASK(3, 0), profile->delimiter_len);
	airoha_xpon_phy_write(priv, XPON_XGS_PSBU_INFO + profile->index * 4, info);
	return 0;
}

static int airoha_xpon_phy_op_get_status(struct xpon_phy *xphy,
					 struct xpon_phy_status *st)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	bool ready = false, los = true;
	int ret;

	if (priv->soc->get_link_state) {
		ret = priv->soc->get_link_state(priv, &ready, &los);
		if (ret)
			return ret;
	} else if (READ_ONCE(priv->powered)) {
		los = airoha_xpon_phy_los(priv);
		ready = airoha_xpon_phy_ready(priv);
	}

	st->ready = ready;
	st->rx_lock = ready;
	st->los = los;
	st->signal_detect = !los;
	st->tx_enabled = priv->tx_enabled;
	st->valid = XPON_PHY_STATUS_F_READY | XPON_PHY_STATUS_F_RX_LOCK |
		    XPON_PHY_STATUS_F_LOS | XPON_PHY_STATUS_F_SD |
		    XPON_PHY_STATUS_F_TX_ENABLED;

	if (airoha_xpon_phy_gpon_active(priv)) {
		st->fec_ds = !!(airoha_xpon_phy_read(priv, XPON_RX_FEC_STATUS) &
				XPON_FEC_STATUS_ACTIVE);
		st->fec_us = !!(airoha_xpon_phy_read(priv, XPON_TX_FEC_STATUS) &
				XPON_FEC_STATUS_ACTIVE);
		st->valid |= XPON_PHY_STATUS_F_FEC_DS | XPON_PHY_STATUS_F_FEC_US;
	}

	return 0;
}

/*
 * The BIP counter clears on read. Fold it into bip_unreported, which only
 * the PLOAM REI path drains, and bip_total, which stats readers see, so a
 * sysfs or netlink read no longer takes errors away from the OLT's REI.
 * Called with counter_lock held.
 */
static void airoha_xpon_phy_latch_bip(struct airoha_xpon_phy *priv)
{
	u32 n;

	airoha_xpon_phy_write(priv, XPON_RX_COUNTER_CTRL, XPON_RX_BIP_LATCH);
	airoha_xpon_phy_read(priv, XPON_RX_BIP_COUNTER);
	n = airoha_xpon_phy_read(priv, XPON_RX_BIP_COUNTER);
	airoha_xpon_phy_write(priv, XPON_RX_COUNTER_CTRL, XPON_RX_BIP_CLEAR);
	airoha_xpon_phy_read(priv, XPON_RX_COUNTER_CTRL);
	priv->bip_unreported += n;
	priv->bip_total += n;
}

static int airoha_xpon_phy_bip(struct airoha_xpon_phy *priv, u32 *count,
			       bool take)
{
	unsigned long flags;

	if (!priv->soc->has_gpon_bip)
		return -EOPNOTSUPP;
	if (!airoha_xpon_phy_gpon_active(priv))
		return -EHOSTDOWN;

	spin_lock_irqsave(&priv->counter_lock, flags);
	airoha_xpon_phy_latch_bip(priv);
	if (take) {
		*count = priv->bip_unreported;
		priv->bip_unreported = 0;
	} else {
		*count = priv->bip_total;
	}
	spin_unlock_irqrestore(&priv->counter_lock, flags);
	return 0;
}

static int airoha_xpon_phy_op_take_bip(struct xpon_phy *xphy, u32 *count)
{
	return airoha_xpon_phy_bip(xpon_phy_get_drvdata(xphy), count, true);
}

static int airoha_xpon_phy_op_get_stats(struct xpon_phy *xphy,
					struct xpon_phy_stats *stats, u32 mask)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	unsigned long flags;

	if (!airoha_xpon_phy_gpon_active(priv))
		return -EHOSTDOWN;

	if (mask & XPON_PHY_STAT_F_BIP) {
		if (!airoha_xpon_phy_bip(priv, &stats->bip_errors, false))
			stats->valid |= XPON_PHY_STAT_F_BIP;
	}

	if (mask & (XPON_PHY_STAT_F_FEC_RX | XPON_PHY_STAT_F_RX_FRAMES)) {
		u32 high;

		spin_lock_irqsave(&priv->counter_lock, flags);
		if (mask & XPON_PHY_STAT_F_FEC_RX) {
			airoha_xpon_phy_write(priv, XPON_RX_COUNTER_CTRL,
					      XPON_RX_FEC_LATCH);
			stats->fec_corrected_bytes =
				airoha_xpon_phy_read(priv, XPON_RX_FEC_CORRECTED_BYTES);
			stats->fec_corrected_cw =
				airoha_xpon_phy_read(priv, XPON_RX_FEC_CORRECTED_CW);
			stats->fec_uncorrectable_cw =
				airoha_xpon_phy_read(priv, XPON_RX_FEC_UNCORRECTABLE_CW);
			stats->fec_total_cw =
				airoha_xpon_phy_read(priv, XPON_RX_FEC_TOTAL_CW);
			stats->fec_seconds =
				airoha_xpon_phy_read(priv, XPON_RX_FEC_SECONDS);
			stats->valid |= XPON_PHY_STAT_F_FEC_RX;
		}
		if (mask & XPON_PHY_STAT_F_RX_FRAMES) {
			airoha_xpon_phy_write(priv, XPON_RX_COUNTER_CTRL,
					      XPON_RX_FRAME_LATCH);
			high = airoha_xpon_phy_read(priv, XPON_RX_FRAME_COUNT_HIGH);
			stats->rx_frames = ((u64)high << 32) |
				airoha_xpon_phy_read(priv, XPON_RX_FRAME_COUNT_LOW);
			stats->rx_lof = airoha_xpon_phy_read(priv, XPON_RX_LOF_COUNTER);
			stats->valid |= XPON_PHY_STAT_F_RX_FRAMES;
		}
		spin_unlock_irqrestore(&priv->counter_lock, flags);
	}

	if (mask & XPON_PHY_STAT_F_TX_FRAMES) {
		u32 ctrl = airoha_xpon_phy_read(priv, XPON_GPON_TX_COUNTER_CTRL);

		airoha_xpon_phy_write(priv, XPON_GPON_TX_COUNTER_CTRL,
				      ctrl | XPON_GPON_TX_COUNTER_ENABLE);
		stats->tx_frames = airoha_xpon_phy_read(priv, XPON_GPON_TX_FRAME_COUNTER);
		stats->tx_bursts = airoha_xpon_phy_read(priv, XPON_GPON_TX_BURST_COUNTER);
		stats->valid |= XPON_PHY_STAT_F_TX_FRAMES;
	}

	return 0;
}

struct airoha_phy_reg_desc {
	const char *name;
	u32 reg;
};

static const struct airoha_phy_reg_desc airoha_phy_gepon_regs[] = {
	{ "physet1", XPON_PHYSET1 },
	{ "phyfwready", XPON_PHYFWREADY },
	{ "physet3", XPON_PHYSET3 },
	{ "physet5", XPON_PHYSET5 },
	{ "physet10", XPON_PHYSET10 },
	{ "physta1", XPON_PHYSTA1 },
	{ "xpon_setting", XPON_SETTING },
	{ "tdcset2", XPON_TDCSET2 },
	{ "rx_fec_status", XPON_RX_FEC_STATUS },
	{ "epon_frame_err", XPON_EPON_FRAME_ERR },
	{ "rx_counter_en", XPON_RX_COUNTER_ENABLE },
	{ "epon_sync_status", XPON_EPON_SYNC_STATUS },
	{ "psync_det_cnt", XPON_PSYNC_DET_CNT },
	{ "rx_fifo_empty_cnt", XPON_RX_FIFO_EMPTY_CNT },
	{ "gpon_preamble", XPON_GPON_PREAMBLE },
	{ "gpon_delimiter_guard", XPON_GPON_DELIMITER_GUARD },
	{ "gpon_ext_preamble", XPON_GPON_EXT_PREAMBLE },
	{ "tx_fec_status", XPON_TX_FEC_STATUS },
	{ "gpon_tx_counter_ctrl", XPON_GPON_TX_COUNTER_CTRL },
	{ "gpon_tx_frame_cnt", XPON_GPON_TX_FRAME_COUNTER },
	{ "gpon_tx_burst_cnt", XPON_GPON_TX_BURST_COUNTER },
	{ "tx_fec_frame_cnt", XPON_TX_FEC_FRAME_COUNTER },
	{ "bistctl_loopback_sel", XPON_BISTCTL_LOOPBACK_SEL },
	{ "bistctl_prbs_tx_en", XPON_BISTCTL_PRBS_TX_EN },
	{ "trans_status", XPON_TRANS_STATUS },
	{ "int_enable", XPON_INT_ENABLE },
	{ "int_status", XPON_INT_STATUS },
};

static const char *const airoha_phy_gepon_latched_names[] = {
	"fec_corrected_bytes",
	"fec_corrected_cw",
	"fec_uncorrectable_cw",
	"fec_total_cw",
	"fec_seconds",
	"rx_frames",
	"rx_lof",
};

static const struct airoha_phy_reg_desc airoha_phy_xgs_regs[] = {
	{ "xgs_rx_sync_ctrl", XPON_XGS_RX_SYNC_CTRL },
	{ "xgs_tx_ctrl", XPON_XGS_TX_CTRL },
	{ "xgs_phy_rst_n", XPON_XGS_PHY_RST_N },
	{ "xgs_int_sta", XPON_XGS_INT_STA },
	{ "xgs_int_en", XPON_XGS_INT_EN },
	{ "xgs_dbg_ctrl", XPON_XGS_DBG_CTRL },
	{ "xgs_rx_cw_start_cnt", XPON_XGS_RX_CW_START_CNT },
	{ "xgs_rx_cw_end_cnt", XPON_XGS_RX_CW_END_CNT },
	{ "xgs_rx_frame2phyd_cnt", XPON_XGS_RX_FRAME2PHYD_CNT },
	{ "xgs_rx_sof2mac_cnt", XPON_XGS_RX_SOF2MAC_CNT },
	{ "xgs_rx_eof2mac_cnt", XPON_XGS_RX_EOF2MAC_CNT },
	{ "xgs_tx_sof2phyd_cnt", XPON_XGS_TX_SOF2PHYD_CNT },
	{ "xgs_tx_eof2phyd_cnt", XPON_XGS_TX_EOF2PHYD_CNT },
	{ "xgs_tx_start2phya_cnt", XPON_XGS_TX_START2PHYA_CNT },
	{ "xgs_tx_end2phya_cnt", XPON_XGS_TX_END2PHYA_CNT },
	{ "xgs_psync_mismatch_cnt", XPON_XGS_PSYNC_MISMATCH_CNT },
	{ "xgs_sfc_hec_err_cnt", XPON_XGS_SFC_HEC_ERR_CNT },
	{ "xgs_lof_cnt", XPON_XGS_LOF_CNT },
	{ "xgs_rx_sync_st", XPON_XGS_RX_SYNC_ST },
	{ "xgs_pon_id_hec_err_cnt", XPON_XGS_PON_ID_HEC_ERR_CNT },
	{ "xgs_fec_uncorr_cw_cnt", XPON_XGS_FEC_UNCORR_CW_CNT },
	{ "xgs_fec_corr_cw_cnt", XPON_XGS_FEC_CORR_CW_CNT },
	{ "xgs_tx_err_flag", XPON_XGS_TX_ERR_FLAG },
	{ "xgs_phya_sta", XPON_XGS_PHYA_STA },
	{ "xgs_phya_int_sta", XPON_XGS_PHYA_INT_STA },
	{ "xgs_phya_int_en", XPON_XGS_PHYA_INT_EN },
	{ "xgs_sfp_vld_level", XPON_XGS_SFP_VLD_LEVEL },
	{ "xgs_sfp_sta", XPON_XGS_SFP_STA },
	{ "xgs_phy_sta", XPON_XGS_PHY_STA },
	{ "xgs_sfc_hec_1bit_cnt", XPON_XGS_SFC_HEC_1BIT_CNT },
	{ "xgs_sfc_hec_2bit_cnt", XPON_XGS_SFC_HEC_2BIT_CNT },
	{ "xgs_ponid_hec_1bit_cnt", XPON_XGS_PONID_HEC_1BIT_CNT },
	{ "xgs_ponid_hec_2bit_cnt", XPON_XGS_PONID_HEC_2BIT_CNT },
	{ "xgs_phyd_dly_sta", XPON_XGS_PHYD_DLY_STA },
	{ "xgs_fec_total_cw_cnt", XPON_XGS_FEC_TOTAL_CW_CNT },
	{ "xgs_fec_corr_byte_cnt", XPON_XGS_FEC_CORR_BYTE_CNT },
	{ "xgs_psbd_hec_err_cnt", XPON_XGS_PSBD_HEC_ERR_CNT },
	{ "xgs_fec_err_seconds", XPON_XGS_FEC_ERR_SECONDS },
	{ "xgs_supposed_laser_on", XPON_XGS_SUPPOSED_LASER_ON },
	{ "xgs_actual_laser_on", XPON_XGS_ACTUAL_LASER_ON },
	{ "xgs_tx_fec_sta", XPON_XGS_TX_FEC_STA },
};

static const struct airoha_phy_reg_desc airoha_phy_xepon_regs[] = {
	{ "xepon_tx_ctrl_cfg", XPON_XEPON_TX_CTRL_CFG },
	{ "xepon_rx_ctrl_cfg", XPON_XEPON_RX_CTRL_CFG },
	{ "xepon_int_status", XPON_XEPON_INT_STATUS },
	{ "xepon_int_en", XPON_XEPON_INT_EN },
	{ "xepon_ber_cnt", XPON_XEPON_BER_CNT },
	{ "xepon_6466dec_err_cnt", XPON_XEPON_6466DEC_ERR_CNT },
	{ "xepon_fec_dec_err_cnt", XPON_XEPON_FEC_DEC_ERR_CNT },
	{ "xepon_rx_sof_num", XPON_XEPON_RX_SOF_NUM },
	{ "xepon_rx_eof_num", XPON_XEPON_RX_EOF_NUM },
	{ "xepon_tx_mac_sof_num", XPON_XEPON_TX_MAC_SOF_NUM },
	{ "xepon_tx_mac_eof_num", XPON_XEPON_TX_MAC_EOF_NUM },
	{ "xepon_tx_gb_sof_num", XPON_XEPON_TX_GB_SOF_NUM },
	{ "xepon_tx_gb_eof_num", XPON_XEPON_TX_GB_EOF_NUM },
	{ "xepon_rx_sync_status", XPON_XEPON_RX_SYNC_STATUS },
	{ "xepon_sfp_status", XPON_XEPON_SFP_STATUS },
	{ "xepon_all_cdwd", XPON_XEPON_ALL_CDWD },
	{ "xepon_no_err_cdwd", XPON_XEPON_NO_ERR_CDWD },
	{ "xepon_corr_cdwd", XPON_XEPON_CORR_CDWD },
	{ "xepon_uncorr_cdwd", XPON_XEPON_UNCORR_CDWD },
	{ "xepon_err_byte", XPON_XEPON_ERR_BYTE },
	{ "xepon_err_bit", XPON_XEPON_ERR_BIT },
	{ "xepon_fec_err_second", XPON_XEPON_FEC_ERR_SECOND },
	{ "xepon_rx_info_csr", XPON_XEPON_RX_INFO_CSR },
	{ "xepon_rx_sync_ok_cnt", XPON_XEPON_RX_SYNC_OK_CNT },
	{ "xepon_rx_sync_loss_cnt", XPON_XEPON_RX_SYNC_LOSS_CNT },
	{ "xepon_mac_gb_sob_cnt", XPON_XEPON_MAC_GB_SOB_CNT },
};

static const struct airoha_phy_reg_desc airoha_phy_int_pma_regs[] = {
	{ "pma_rx_ctrl0", XPON_RX_CTRL0 },
	{ "pma_ctrl0", XPON_PMA_CTRL0 },
	{ "pma_ctrl8", XPON_PMA_CTRL8 },
	{ "pma_ctrl12", XPON_PMA_CTRL12 },
	{ "pma_ctrl13", XPON_PMA_CTRL13 },
	{ "serdes_ctrl0", XPON_SERDES_CTRL0 },
	{ "serdes_reset", XPON_SERDES_RESET },
	{ "serdes_ctrl5", XPON_SERDES_CTRL5 },
	{ "serdes_ben_ctrl", XPON_SERDES_BEN_CTRL },
	{ "serdes_ctrl18", XPON_SERDES_CTRL18 },
	{ "serdes_ctrl19", XPON_SERDES_CTRL19 },
	{ "gpon_tx_bit_delay", XPON_GPON_TX_BIT_DELAY },
	{ "pma_rx_mode_ctrl", XPON_RX_MODE_CTRL },
	{ "pma_cdr_ctrl", XPON_CDR_CTRL },
	{ "pma_freq_ctrl", XPON_FREQ_CTRL },
	{ "pma_int_status", XPON_PMA_INT_STATUS },
	{ "pma_int_enable", XPON_PMA_INT_ENABLE },
};

static bool airoha_xpon_phy_has_soc_debug(const struct airoha_xpon_phy *priv)
{
	return priv->soc->get_sset_count && priv->soc->get_strings &&
	       priv->soc->get_debug_stats;
}

static int airoha_xpon_phy_op_get_sset_count(struct xpon_phy *xphy)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	int n = 7; /* common SW stats */

	if (priv->submode == AIROHA_XPON_PHY_SUBMODE_GPON ||
	    priv->submode == AIROHA_XPON_PHY_SUBMODE_EPON)
		n += ARRAY_SIZE(airoha_phy_gepon_regs) +
		     ARRAY_SIZE(airoha_phy_gepon_latched_names);
	else if (priv->submode == AIROHA_XPON_PHY_SUBMODE_XGSPON)
		n += ARRAY_SIZE(airoha_phy_xgs_regs);
	else
		n += ARRAY_SIZE(airoha_phy_xepon_regs);

	if (priv->soc->has_integrated_pma)
		n += ARRAY_SIZE(airoha_phy_int_pma_regs);

	if (airoha_xpon_phy_has_soc_debug(priv)) {
		int extra = priv->soc->get_sset_count(priv);

		if (extra < 0)
			return extra;
		n += extra;
	}

	return n;
}

static void airoha_xpon_phy_op_get_strings(struct xpon_phy *xphy, u8 *data)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	size_t i;

	xpon_phy_debug_put_str(&data, "initialized");
	xpon_phy_debug_put_str(&data, "powered");
	xpon_phy_debug_put_str(&data, "ready_reported");
	xpon_phy_debug_put_str(&data, "tx_enabled");
	xpon_phy_debug_put_str(&data, "submode");
	xpon_phy_debug_put_str(&data, "bip_total");
	xpon_phy_debug_put_str(&data, "bip_unreported");

	if (priv->submode == AIROHA_XPON_PHY_SUBMODE_GPON ||
	    priv->submode == AIROHA_XPON_PHY_SUBMODE_EPON) {
		for (i = 0; i < ARRAY_SIZE(airoha_phy_gepon_regs); i++)
			xpon_phy_debug_put_str(&data,
					       airoha_phy_gepon_regs[i].name);
		for (i = 0; i < ARRAY_SIZE(airoha_phy_gepon_latched_names); i++)
			xpon_phy_debug_put_str(&data,
					       airoha_phy_gepon_latched_names[i]);
	} else if (priv->submode == AIROHA_XPON_PHY_SUBMODE_XGSPON) {
		for (i = 0; i < ARRAY_SIZE(airoha_phy_xgs_regs); i++)
			xpon_phy_debug_put_str(&data,
					       airoha_phy_xgs_regs[i].name);
	} else {
		for (i = 0; i < ARRAY_SIZE(airoha_phy_xepon_regs); i++)
			xpon_phy_debug_put_str(&data,
					       airoha_phy_xepon_regs[i].name);
	}

	if (priv->soc->has_integrated_pma) {
		for (i = 0; i < ARRAY_SIZE(airoha_phy_int_pma_regs); i++)
			xpon_phy_debug_put_str(&data,
					       airoha_phy_int_pma_regs[i].name);
	}

	if (airoha_xpon_phy_has_soc_debug(priv))
		priv->soc->get_strings(priv, data);
}

static int airoha_xpon_phy_op_get_debug_stats(struct xpon_phy *xphy, u64 *data)
{
	struct airoha_xpon_phy *priv = xpon_phy_get_drvdata(xphy);
	bool powered = READ_ONCE(priv->powered);
	u32 bip_total, bip_unreported;
	unsigned long flags;
	size_t i;

	if (priv->soc->has_gpon_bip && airoha_xpon_phy_gpon_active(priv)) {
		u32 dummy;

		airoha_xpon_phy_bip(priv, &dummy, false);
	}
	spin_lock_irqsave(&priv->counter_lock, flags);
	bip_total = priv->bip_total;
	bip_unreported = priv->bip_unreported;
	spin_unlock_irqrestore(&priv->counter_lock, flags);

	*data++ = priv->initialized;
	*data++ = powered;
	*data++ = priv->ready_reported;
	*data++ = priv->tx_enabled;
	*data++ = priv->submode;
	*data++ = bip_total;
	*data++ = bip_unreported;

	if (priv->submode == AIROHA_XPON_PHY_SUBMODE_GPON ||
	    priv->submode == AIROHA_XPON_PHY_SUBMODE_EPON) {
		for (i = 0; i < ARRAY_SIZE(airoha_phy_gepon_regs); i++)
			*data++ = powered ?
				airoha_xpon_phy_read(priv,
						     airoha_phy_gepon_regs[i].reg) : 0;
		if (powered) {
			u32 high;

			spin_lock_irqsave(&priv->counter_lock, flags);
			airoha_xpon_phy_write(priv, XPON_RX_COUNTER_CTRL,
					      XPON_RX_FEC_LATCH);
			*data++ = airoha_xpon_phy_read(priv,
						       XPON_RX_FEC_CORRECTED_BYTES);
			*data++ = airoha_xpon_phy_read(priv,
						       XPON_RX_FEC_CORRECTED_CW);
			*data++ = airoha_xpon_phy_read(priv,
						       XPON_RX_FEC_UNCORRECTABLE_CW);
			*data++ = airoha_xpon_phy_read(priv,
						       XPON_RX_FEC_TOTAL_CW);
			*data++ = airoha_xpon_phy_read(priv,
						       XPON_RX_FEC_SECONDS);
			airoha_xpon_phy_write(priv, XPON_RX_COUNTER_CTRL,
					      XPON_RX_FRAME_LATCH);
			high = airoha_xpon_phy_read(priv,
						    XPON_RX_FRAME_COUNT_HIGH);
			*data++ = ((u64)high << 32) |
				airoha_xpon_phy_read(priv,
						     XPON_RX_FRAME_COUNT_LOW);
			*data++ = airoha_xpon_phy_read(priv,
						       XPON_RX_LOF_COUNTER);
			spin_unlock_irqrestore(&priv->counter_lock, flags);
		} else {
			for (i = 0; i < ARRAY_SIZE(airoha_phy_gepon_latched_names); i++)
				*data++ = 0;
		}
	} else if (priv->submode == AIROHA_XPON_PHY_SUBMODE_XGSPON) {
		for (i = 0; i < ARRAY_SIZE(airoha_phy_xgs_regs); i++)
			*data++ = powered ?
				airoha_xpon_phy_read(priv,
						     airoha_phy_xgs_regs[i].reg) : 0;
	} else {
		for (i = 0; i < ARRAY_SIZE(airoha_phy_xepon_regs); i++)
			*data++ = powered ?
				airoha_xpon_phy_read(priv,
						     airoha_phy_xepon_regs[i].reg) : 0;
	}

	if (priv->soc->has_integrated_pma) {
		for (i = 0; i < ARRAY_SIZE(airoha_phy_int_pma_regs); i++)
			*data++ = powered ?
				airoha_xpon_phy_read(priv,
						     airoha_phy_int_pma_regs[i].reg) : 0;
	}

	if (airoha_xpon_phy_has_soc_debug(priv))
		return priv->soc->get_debug_stats(priv, data);

	return 0;
}

static const struct xpon_phy_ops airoha_xpon_phy_v2_ops = {
	.init = airoha_xpon_phy_op_init,
	.shutdown = airoha_xpon_phy_op_shutdown,
	.set_mode = airoha_xpon_phy_op_set_mode,
	.power_on = airoha_xpon_phy_op_power_on,
	.power_off = airoha_xpon_phy_op_power_off,
	.reset_rx = airoha_xpon_phy_op_reset_rx,
	.set_tx_enable = airoha_xpon_phy_op_set_tx_enable,
	.set_tx_mode = airoha_xpon_phy_op_set_tx_mode,
	.set_gpon_overhead = airoha_xpon_phy_op_set_gpon_overhead,
	.set_gpon_ext_preamble = airoha_xpon_phy_op_set_gpon_ext_preamble,
	.set_gpon_state = airoha_xpon_phy_op_set_gpon_state,
	.set_gpon_bit_delay = airoha_xpon_phy_op_set_gpon_bit_delay,
	.set_burst_profile = airoha_xpon_phy_op_set_burst_profile,
	.get_status = airoha_xpon_phy_op_get_status,
	.get_stats = airoha_xpon_phy_op_get_stats,
	.take_bip = airoha_xpon_phy_op_take_bip,
	.get_sset_count = airoha_xpon_phy_op_get_sset_count,
	.get_strings = airoha_xpon_phy_op_get_strings,
	.get_debug_stats = airoha_xpon_phy_op_get_debug_stats,
};

static u32 airoha_xpon_phy_trans_invert(struct device *dev)
{
	static const struct {
		const char *name;
		const char *alt_name;
		u32 bit;
	} signals[] = {
		{ "tx-sd-inverted", "airoha,tx-sd-inverted", XPON_SETTING_TX_SD_INV },
		{ "tx-fault-inverted", "airoha,tx-fault-inverted", XPON_SETTING_TX_FAULT_INV },
		{ "rx-sd-inverted", "airoha,rx-sd-inverted", XPON_SETTING_RX_SD_INV },
		{ "burst-en-inverted", "airoha,burst-enable-inverted", XPON_SETTING_BURST_EN_INV },
	};
	u32 invert = 0;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(signals); i++) {
		if (device_property_read_bool(dev, signals[i].name) ||
		    device_property_read_bool(dev, signals[i].alt_name))
			invert |= signals[i].bit;
	}

	return invert;
}

static void airoha_xpon_phy_cleanup(void *data)
{
	struct airoha_xpon_phy *priv = data;

	WRITE_ONCE(priv->powered, false);
	cancel_delayed_work_sync(&priv->ready_work);
	airoha_xpon_phy_set_tx_gpio(priv, false);
	airoha_xpon_phy_set_vcc_enabled(priv, false);
	reset_control_assert(priv->reset);
}

int airoha_xpon_phy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct airoha_xpon_phy_soc_data *soc;
	struct airoha_xpon_phy *priv;
	struct resource *res;
	int ret;

	soc = device_get_match_data(dev);
	if (!soc)
		return -ENODEV;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->soc = soc;
	priv->submode = soc->default_submode;
	priv->trans_invert = airoha_xpon_phy_trans_invert(dev);
	spin_lock_init(&priv->counter_lock);
	INIT_DELAYED_WORK(&priv->ready_work, airoha_xpon_phy_ready_work);

	/*
	 * Optical GPIOs may be attached to either this PHY node or the BoB
	 * driver depending on board wiring, so keep them optional here.
	 */
	priv->tx_disable_gpio =
		devm_gpiod_get_optional(dev, "tx-disable", GPIOD_OUT_HIGH);
	if (IS_ERR(priv->tx_disable_gpio))
		return dev_err_probe(dev, PTR_ERR(priv->tx_disable_gpio),
				     "failed to get TX disable GPIO\n");

	priv->vcc_disable_gpio =
		devm_gpiod_get_optional(dev, "vcc-disable", GPIOD_OUT_HIGH);
	if (IS_ERR(priv->vcc_disable_gpio))
		return dev_err_probe(dev, PTR_ERR(priv->vcc_disable_gpio),
				     "failed to get VCC disable GPIO\n");

	if (soc->pma_offset)
		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "pcs");
	else
		res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < soc->min_size)
		return dev_err_probe(dev, -EINVAL,
				     "missing or undersized xPON PHY register resource\n");

	priv->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	if (soc->pma_offset) {
		struct resource *pma_res =
			platform_get_resource_byname(pdev, IORESOURCE_MEM, "pma");

		if (!pma_res || resource_size(pma_res) < SZ_4K)
			return dev_err_probe(dev, -EINVAL,
					     "missing or undersized xPON PMA resource\n");
		priv->pma_base = devm_ioremap_resource(dev, pma_res);
		if (IS_ERR(priv->pma_base))
			return PTR_ERR(priv->pma_base);
	}

	if (soc->ana_offset) {
		struct resource *ana_res =
			platform_get_resource_byname(pdev, IORESOURCE_MEM, "ana");

		if (!ana_res || resource_size(ana_res) < SZ_4K)
			return dev_err_probe(dev, -EINVAL,
					     "missing or undersized xPON ANA resource\n");
		priv->ana_base = devm_ioremap_resource(dev, ana_res);
		if (IS_ERR(priv->ana_base))
			return PTR_ERR(priv->ana_base);
	}

	priv->scu = syscon_regmap_lookup_by_phandle(dev->of_node, "airoha,scu");
	if (IS_ERR(priv->scu))
		return dev_err_probe(dev, PTR_ERR(priv->scu),
				     "failed to get SCU regmap\n");

	priv->reset = devm_reset_control_get_exclusive(dev, "phy");
	if (IS_ERR(priv->reset))
		return dev_err_probe(dev, PTR_ERR(priv->reset),
				     "failed to get xPON PHY reset\n");

	if (soc->probe) {
		ret = soc->probe(priv, pdev);
		if (ret)
			return ret;
	}

	if (!soc->shutdown) {
		ret = devm_add_action_or_reset(dev, airoha_xpon_phy_cleanup, priv);
		if (ret)
			return ret;
	}

	priv->xphy_desc.name = soc->name;
	priv->xphy_desc.modes = soc->modes ?: airoha_xpon_phy_1g_modes;
	priv->xphy_desc.num_modes = soc->modes ? soc->num_modes :
						 airoha_xpon_phy_1g_num_modes;
	priv->xphy_desc.poll_interval_ms = 250;
	priv->xphy_desc.capabilities = XPON_PHY_CAP_GPON_OVERHEAD |
				       XPON_PHY_CAP_FEC_COUNTERS |
				       XPON_PHY_CAP_TX_COUNTERS;
	if (soc->needs_tx_calib)
		priv->xphy_desc.capabilities |= XPON_PHY_CAP_TX_CALIB_MODE;
	if (soc->gpon_bit_delay_reg)
		priv->xphy_desc.capabilities |= XPON_PHY_CAP_GPON_BIT_DELAY;
	if (soc->has_gpon_bip)
		priv->xphy_desc.capabilities |= XPON_PHY_CAP_BIP_COUNTER;
	if (soc->has_xgspon_profiles)
		priv->xphy_desc.capabilities |= XPON_PHY_CAP_XGSPON_PROFILES;

	platform_set_drvdata(pdev, priv);
	priv->xphy = devm_xpon_phy_register(dev, &priv->xphy_desc,
					    &airoha_xpon_phy_v2_ops, priv);
	if (IS_ERR(priv->xphy))
		return dev_err_probe(dev, PTR_ERR(priv->xphy),
				     "failed to register xPON PHY\n");

	dev_info(dev, "%s digital xPON PHY registered at %pR\n", soc->name, res);
	return 0;
}
EXPORT_SYMBOL_GPL(airoha_xpon_phy_probe);

void airoha_xpon_phy_shutdown(struct platform_device *pdev)
{
	struct airoha_xpon_phy *priv = platform_get_drvdata(pdev);

	if (!priv)
		return;
	if (priv->soc->shutdown)
		priv->soc->shutdown(priv);
	else
		airoha_xpon_phy_cleanup(priv);
}
EXPORT_SYMBOL_GPL(airoha_xpon_phy_shutdown);

MODULE_DESCRIPTION("Airoha/EcoNet digital xPON PHY shared backend");
MODULE_LICENSE("GPL");
