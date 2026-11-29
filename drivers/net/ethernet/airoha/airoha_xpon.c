// SPDX-License-Identifier: GPL-2.0-only
/*
 * Airoha/EcoNet xPON MAC driver
 *
 * Unified GPON/EPON driver with staged EN7580 XGS-PON MAC support.
 * The mode-specific protocol engines remain separate inside this file,
 * while probe/remove, DT matching and FE/GDM2 ownership are shared.
 *
 * The EN7523 register layout and bring-up order follow the vendor xpon_1g
 * implementation:
 *   - shared xPON region at 0x1fb60000
 *   - GPON registers at +0x4000
 *   - EPON registers at +0x6000
 *   - GDM2 is the WAN datapath for both modes
 */

#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/export.h>
#include <linux/interrupt.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/of_net.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/optical_frontend.h>
#include <linux/phy/phy.h>
#include <linux/phy/phy-airoha-xpon.h>
#include <linux/random.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/timer.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <net/xpon/omci.h>
#include <linux/rtnetlink.h>
#include <net/xpon.h>
#include <net/xpon/oam.h>
#include "airoha_eth.h"
#include "airoha_xpon.h"
#include "airoha_xpon_tod.h"
#include "airoha_omci.h"
#include "airoha_ploam.h"
#include "airoha_regs.h"

static const u8 airoha_default_vendor_id[4] = { 'M', 'T', 'K', 'G' };

static inline u32 gpon_read(struct xpon_priv *priv, u32 reg)
{
	return readl(priv->gpon_reg + reg);
}

static inline void gpon_write(struct xpon_priv *priv, u32 reg, u32 val)
{
	writel(val, priv->gpon_reg + reg);
}

static u32 airoha_xgspon_read(struct xpon_priv *pon, u32 reg)
{
	return readl(pon->xgspon_reg + reg);
}

static void airoha_xgspon_write(struct xpon_priv *pon, u32 reg, u32 value)
{
	writel(value, pon->xgspon_reg + reg);
}

static inline u32 epon_read(struct xpon_priv *priv, u32 reg)
{
	return readl(priv->epon_reg + reg);
}

static inline void epon_write(struct xpon_priv *priv, u32 reg, u32 val)
{
	writel(val, priv->epon_reg + reg);
}

static inline void gpon_set_bits(struct xpon_priv *priv, u32 reg, u32 bits)
{
	gpon_write(priv, reg, gpon_read(priv, reg) | bits);
}

static inline void gpon_clear_bits(struct xpon_priv *priv, u32 reg, u32 bits)
{
	gpon_write(priv, reg, gpon_read(priv, reg) & ~bits);
}

static inline void gpon_rmw(struct xpon_priv *priv, u32 reg, u32 mask, u32 val)
{
	gpon_write(priv, reg, (gpon_read(priv, reg) & ~mask) | val);
}

static bool airoha_ieee_is_xepon(const struct xpon_priv *priv)
{
	return READ_ONCE(priv->mode) == XPON_MODE_XEPON;
}

static unsigned int airoha_ieee_llid_count(const struct xpon_priv *priv)
{
	return airoha_ieee_is_xepon(priv) ? XEPON_MAX_LLID : EPON_MAX_LLID;
}

static bool airoha_ieee_mode_supported(const struct xpon_priv *priv)
{
	return READ_ONCE(priv->mode) == XPON_MODE_EPON ||
	       (airoha_ieee_is_xepon(priv) &&
		priv->match_data->version == econet_en7580);
}

static u32 airoha_ieee_llid_offset(const struct xpon_priv *priv, int idx)
{
	if (idx < EPON_MAX_LLID)
		return EPON_LLID0_DSCVRY_STS + idx * 4;
	return XEPON_EN7580_LLID8_STS + (idx - EPON_MAX_LLID) * 4;
}

static u32 epon_llid_sts(struct xpon_priv *priv, int idx)
{
	return epon_read(priv, airoha_ieee_llid_offset(priv, idx));
}

static void epon_llid_sts_write(struct xpon_priv *priv, int idx, u32 val)
{
	epon_write(priv, airoha_ieee_llid_offset(priv, idx), val);
}

/* Optical device selection and async lifecycle belong to net/xpon. */
static struct optical_frontend *airoha_xpon_get_frontend(struct xpon_priv *priv)
{
	/* While ->set_mode()/->hw_fallback() runs, net/xpon has not yet
	 * committed its mode or frontend .active flag. Select the candidate
	 * optical path using the driver's in-progress mode instead.
	 */
	return xpon_device_get_optical_frontend(priv->xpon,
						READ_ONCE(priv->mode));
}

static int airoha_xpon_tx_timing_calibrate(struct xpon_priv *priv)
{
	struct optical_frontend *frontend;
	int restore_ret, ret;

	frontend = airoha_xpon_get_frontend(priv);
	if (!frontend)
		return 0;

	ret = airoha_xpon_phy_set_tx_calibration_mode(priv->phy, true);
	if (ret) {
		optical_frontend_put(frontend);
		return ret;
	}

	ret = optical_frontend_tx_timing_calibrate(frontend);
	if (ret == -EOPNOTSUPP)
		ret = 0;

	optical_frontend_put(frontend);

	restore_ret = airoha_xpon_phy_set_tx_calibration_mode(priv->phy, false);
	if (!ret && restore_ret)
		ret = restore_ret;

	if (ret)
		dev_err(priv->dev, "xPON TX timing calibration failed: %d\n",
			ret);

	return ret;
}

static int airoha_xpon_tx_rearm_frontend(struct device *dev,
					 struct optical_frontend *frontend)
{
	int ret;

	if (!frontend)
		return 0;

	ret = optical_frontend_tx_rearm(frontend);
	if (ret == -EOPNOTSUPP)
		return 0;
	if (ret)
		dev_err(dev, "failed to rearm optical transmitter: %d\n", ret);
	else
		dev_info(dev, "optical transmitter safety circuit rearmed\n");

	return ret;
}

static int airoha_xpon_tx_rearm(struct xpon_priv *priv)
{
	struct optical_frontend *frontend = airoha_xpon_get_frontend(priv);
	int ret;

	ret = airoha_xpon_tx_rearm_frontend(priv->dev, frontend);
	optical_frontend_put(frontend);
	return ret;
}

static int airoha_xpon_tx_enable(struct xpon_priv *priv, bool enable)
{
	struct optical_frontend *frontend;
	int ret;

	frontend = airoha_xpon_get_frontend(priv);

	/* Never release digital TX_DISABLE while a declared LDDLA is absent. */
	if (enable && !frontend && !xpon_device_optical_ready(priv->xpon))
		return -EAGAIN;

	/*
	 * The vendor phy_trans_power_switch() controls the board TX_DISABLE
	 * signal independently of the LDD/LA safety circuit. TX_DISABLE belongs
	 * to the digital xPON PHY in DT, so always gate it here even when the
	 * optical frontend has no provider-specific ->tx_enable() callback.
	 *
	 * Disable the physical transmitter first. On enable, program any
	 * provider-local gate first and release TX_DISABLE last.
	 */
	if (!enable) {
		ret = airoha_xpon_phy_set_tx_enable(priv->phy, false);
		if (ret) {
			dev_err(priv->dev,
				"failed to assert xPON TX_DISABLE: %d\n", ret);
			optical_frontend_put(frontend);
			return ret;
		}
	}

	if (frontend) {
		ret = optical_frontend_tx_enable(frontend, enable);
		if (ret != -EOPNOTSUPP && ret && (enable || ret != -ENODEV)) {
			dev_err(priv->dev,
				"failed to %s optical frontend transmitter: %d\n",
				enable ? "enable" : "disable", ret);
			optical_frontend_put(frontend);
			return ret;
		}
	}

	if (enable) {
		ret = airoha_xpon_phy_set_tx_enable(priv->phy, true);
		if (ret) {
			if (frontend)
				optical_frontend_tx_enable(frontend, false);
			dev_err(priv->dev,
				"failed to deassert xPON TX_DISABLE: %d\n",
				ret);
			optical_frontend_put(frontend);
			return ret;
		}
	}

	optical_frontend_put(frontend);
	return 0;
}

static const char *airoha_xpon_mode_name(enum xpon_mode mode)
{
	switch (mode) {
	case XPON_MODE_GPON:
		return "GPON";
	case XPON_MODE_EPON:
		return "EPON";
	case XPON_MODE_XEPON:
		return "XEPON";
	case XPON_MODE_XGSPON:
		return "XGS-PON";
	default:
		return "unknown";
	}
}

static void airoha_xpon_update_netdev_link(struct xpon_priv *priv, bool link)
{
	struct airoha_xpon_link_state state = {
		.mode = priv->mode,
		.link = link,
		.duplex = DUPLEX_FULL,
		.autoneg = AUTONEG_DISABLE,
		.port = PORT_FIBRE,
	};

	switch (priv->mode) {
	case XPON_MODE_GPON:
		state.speed = SPEED_2500;
		state.rx_line_rate_bps = 2488320000ULL;
		state.tx_line_rate_bps = 1244160000ULL;
		break;
	case XPON_MODE_EPON:
		state.speed = SPEED_1000;
		state.rx_line_rate_bps = 1000000000ULL;
		state.tx_line_rate_bps = 1000000000ULL;
		break;
	case XPON_MODE_XEPON:
		state.speed = SPEED_10000;
		state.rx_line_rate_bps = 10312500000ULL;
		state.tx_line_rate_bps =
			xpon_device_xepon_profile(priv->xpon) == XPON_XEPON_10G_1G ?
			1250000000ULL : 10312500000ULL;
		break;
	case XPON_MODE_XGSPON:
	case XPON_MODE_XGPON:
		state.speed = SPEED_10000;
		state.rx_line_rate_bps = 9953280000ULL;
		state.tx_line_rate_bps = 9953280000ULL;
		break;
	default:
		return;
	}

	if (priv->xpon)
		xpon_device_report_carrier(priv->xpon, link);
	airoha_eth_xpon_update_link(priv->gdm_dev, &state);
}

static int airoha_xpon_set_fe_mode(struct device *dev,
				   struct net_device *netdev,
				   enum xpon_mode mode)
{
	int ret;

	dev_dbg(dev, "configuring %s FE mode on %s\n",
		airoha_xpon_mode_name(mode), netdev->name);
	ret = airoha_eth_set_xpon_mode(netdev, mode);
	if (ret)
		dev_err(dev, "failed to configure %s FE mode on %s: %d\n",
			airoha_xpon_mode_name(mode), netdev->name, ret);
	else
		dev_dbg(dev, "%s FE mode configured on %s\n",
			airoha_xpon_mode_name(mode), netdev->name);

	return ret;
}

static int airoha_xpon_set_fe_datapath(struct device *dev,
				       struct net_device *netdev,
				       enum xpon_mode mode, bool enable)
{
	int ret;

	dev_dbg(dev, "%s %s datapath on %s\n",
		enable ? "enabling" : "disabling", airoha_xpon_mode_name(mode),
		netdev->name);
	ret = airoha_eth_set_xpon_datapath(netdev, mode, enable);
	if (ret)
		dev_err(dev, "failed to %s %s datapath on %s: %d\n",
			enable ? "enable" : "disable",
			airoha_xpon_mode_name(mode), netdev->name, ret);
	else
		dev_dbg(dev, "%s datapath %s on %s\n",
			airoha_xpon_mode_name(mode),
			enable ? "enabled" : "disabled", netdev->name);

	return ret;
}

/* The two 10G EPON register layouts are NOT interchangeable with 1G EPON. */
static const struct airoha_xepon_irq_layout en7580_xepon_irq = {
	.bank = {
		{ .status = 0x004, .enable = 0x008, .status_w1c = false },
		{ .status = 0x204, .enable = 0x208, .status_w1c = true },
		{ .status = 0x404, .enable = 0x408, .status_w1c = true },
	},
};

static const struct airoha_xepon_irq_layout an7581_xepon_irq = {
	.bank = {
		{ .status = 0x010, .enable = 0x014, .status_w1c = true },
		{ .status = 0x018, .enable = 0x01c, .status_w1c = true },
		{ .status = 0x020, .enable = 0x024, .status_w1c = true },
	},
};

static const struct airoha_xepon_irq_layout *
airoha_xepon_irq_layout(const struct xpon_priv *priv)
{
	switch (priv->match_data->version) {
	case econet_en7580:
		return &en7580_xepon_irq;
	case airoha_en7581:
		return &an7581_xepon_irq;
	default:
		return NULL;
	}
}

/* Only the first and third banks are used for MPCP/REGISTER events.
 * EN7580's first status register is marked read-only in the SDK tables,
 * although the vendor ISR explicitly writes 0xffffffff to acknowledge it.
 * Follow that sequence; the IRQ enable register is always masked first
 * during teardown, before draining the Linux IRQ.
 */
static bool airoha_xepon_irq_snapshot(struct xpon_priv *priv,
				     u32 *primary, u32 *extended)
{
	const struct airoha_xepon_irq_layout *layout =
		airoha_xepon_irq_layout(priv);
	const struct airoha_xepon_irq_bank *first, *third;
	u32 status;

	if (!layout)
		return false;
	first = &layout->bank[0];
	third = &layout->bank[2];
	status = readl(priv->epon_reg + first->status);
	*primary = status & readl(priv->epon_reg + first->enable);
	*extended = readl(priv->epon_reg + third->status) &
		    readl(priv->epon_reg + third->enable);
	if (!*primary && !*extended)
		return false;
	/* The EN7580 vendor ISR also writes the primary status register. */
	if (*primary)
		writel(*primary, priv->epon_reg + first->status);
	if (*extended)
		writel(*extended, priv->epon_reg + third->status);
	return true;
}

static void airoha_xepon_irq_mask(struct xpon_priv *priv)
{
	const struct airoha_xepon_irq_layout *layout =
		airoha_xepon_irq_layout(priv);
	int i;

	if (!layout)
		return;
	for (i = 0; i < AIROHA_XEPON_IRQ_BANKS; i++)
		writel(0, priv->epon_reg + layout->bank[i].enable);
	/* Flush posted enable writes before IRQ synchronization. */
	readl(priv->epon_reg + layout->bank[0].enable);
}

/* The xPON core owns the profile; the MAC translates it to WAN_CONF. */
static int airoha_xepon_profile(struct xpon_priv *priv, u8 *wan,
				int *submode)
{
	if (!priv->xpon)
		return -EINVAL;

	switch (xpon_device_xepon_profile(priv->xpon)) {
	case XPON_XEPON_10G_10G:
		*wan = XPON_SCU_WAN_MODE_XEPON_10G_10G;
		*submode = AIROHA_XPON_PHY_SUBMODE_XEPON_10G_10G;
		return 0;
	case XPON_XEPON_10G_1G:
		*wan = XPON_SCU_WAN_MODE_XEPON_10G_1G;
		*submode = AIROHA_XPON_PHY_SUBMODE_XEPON_10G_1G;
		return 0;
	case XPON_XEPON_1G_1G:
		/* PHY/MAC for 1G/1G in the 10G engine is not validated. */
		return -EOPNOTSUPP;
	default:
		return -EINVAL;
	}
}

static int airoha_xpon_select_wan(struct regmap *scu,
				  const struct airoha_xpon_match_data *data,
				  enum xpon_mode mode)
{
	u32 value;

	switch (mode) {
	case XPON_MODE_GPON:
		value = XPON_SCU_WAN_MODE_GPON;
		break;
	case XPON_MODE_EPON:
		value = XPON_SCU_WAN_MODE_EPON;
		break;
	case XPON_MODE_XEPON:
		value = XPON_SCU_WAN_MODE_XEPON_10G_10G;
		break;
	case XPON_MODE_XGPON:
		value = XPON_SCU_WAN_MODE_XGPON;
		break;
	case XPON_MODE_XGSPON:
		value = XPON_SCU_WAN_MODE_XGSPON;
		break;
	case XPON_MODE_NGPON2:
		value = XPON_SCU_WAN_MODE_NGPON2_10G_10G;
		break;
	default:
		return -EINVAL;
	}

	return regmap_update_bits(scu, XPON_SCU_WAN_CONF, data->wan_mode_mask,
				  value);
}

/* XEPON hardware bring-up (control TX and MPCP still disabled).
 * No 1G EPON register or interrupt layout is reused here.
 */
static int airoha_xepon_prepare(struct xpon_priv *priv)
{
	const struct airoha_xepon_irq_layout *layout;
	u8 wan;
	int submode, bank, ret;

	layout = airoha_xepon_irq_layout(priv);
	if (!layout || !priv->mac_reset || !priv->phy)
		return -EOPNOTSUPP;

	ret = airoha_xepon_profile(priv, &wan, &submode);
	if (ret)
		return ret;

	ret = airoha_xpon_tx_enable(priv, false);
	if (ret)
		return ret;

	ret = reset_control_assert(priv->mac_reset);
	if (ret)
		return ret;

	ret = regmap_update_bits(priv->scu, XPON_SCU_WAN_CONF,
				 priv->match_data->wan_mode_mask, wan);
	if (ret)
		goto err_reset;

	ret = phy_init(priv->phy);
	if (ret)
		goto err_reset;

	priv->phy_initialized = true;
	ret = phy_set_mode_ext(priv->phy, PHY_MODE_ETHERNET, submode);
	if (ret)
		goto err_phy;

	ret = phy_power_on(priv->phy);
	if (ret)
		goto err_phy;
	priv->phy_powered = true;

	ret = reset_control_deassert(priv->mac_reset);
	if (ret)
		goto err_phy;

	/* Never access the XEPON MAC window while the bus is held in reset.
	 * TX is still interlocked; mask all IRQ banks before any link work.
	 */
	dev_dbg(priv->dev, "XEPON WAN_SEL profile %#x (not enabled)\n",
		priv->xepon_wan_mode);
	for (bank = 0; bank < AIROHA_XEPON_IRQ_BANKS; bank++) {
		const struct airoha_xepon_irq_bank *irq = &layout->bank[bank];

		writel(0, priv->epon_reg + irq->enable);
		if (irq->status_w1c)
			writel(readl(priv->epon_reg + irq->status),
			       priv->epon_reg + irq->status);
	}

	priv->xepon_wan_mode = wan;
	dev_info(priv->dev, "XEPON PHY/MAC bring-up: WAN_CONF=%#x, TX disabled; MPCP pending\n",
		 wan);

	return 0;

err_phy:
	if (priv->phy_powered) {
		phy_power_off(priv->phy);
		priv->phy_powered = false;
	}
	if (priv->phy_initialized) {
		phy_exit(priv->phy);
		priv->phy_initialized = false;
	}
err_reset:
	reset_control_assert(priv->mac_reset);
	return ret;
}

static int airoha_xpon_phy_start(struct device *dev, struct phy *phy,
				 enum xpon_mode mode, bool *initialized,
				 bool *powered)
{
	int submode, ret;

	switch (mode) {
	case XPON_MODE_GPON:
		submode = AIROHA_XPON_PHY_SUBMODE_GPON;
		break;
	case XPON_MODE_EPON:
		submode = AIROHA_XPON_PHY_SUBMODE_EPON;
		break;
	case XPON_MODE_XGSPON:
		submode = AIROHA_XPON_PHY_SUBMODE_XGSPON;
		break;
	default:
		return -EOPNOTSUPP;
	}

	dev_info(dev, "initializing %s digital xPON PHY\n",
		 airoha_xpon_mode_name(mode));
	ret = phy_init(phy);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to initialize xPON PHY\n");
	*initialized = true;

	ret = phy_set_mode_ext(phy, PHY_MODE_ETHERNET, submode);
	if (ret) {
		dev_err(dev, "failed to select %s PHY mode: %d\n",
			airoha_xpon_mode_name(mode), ret);
		goto err_exit;
	}

	ret = phy_power_on(phy);
	if (ret) {
		dev_err(dev, "failed to start %s digital xPON PHY: %d\n",
			airoha_xpon_mode_name(mode), ret);
		goto err_exit;
	}
	*powered = true;

	/*
	 * Optical synchronization is asynchronous.  The generic PHY remains
	 * powered while LOS is asserted and reports/retries PHY_READY itself.
	 */
	dev_info(dev, "%s digital xPON PHY started\n",
		 airoha_xpon_mode_name(mode));
	return 0;

err_exit:
	phy_exit(phy);
	*initialized = false;
	return ret;
}

static void airoha_xpon_phy_stop(struct device *dev, struct phy *phy,
				 enum xpon_mode mode, bool *initialized,
				 bool *powered)
{
	int ret;

	if (*powered) {
		ret = phy_power_off(phy);
		if (ret)
			dev_warn(dev, "failed to power off %s PHY: %d\n",
				 airoha_xpon_mode_name(mode), ret);
		*powered = false;
	}

	if (*initialized) {
		ret = phy_exit(phy);
		if (ret)
			dev_warn(dev, "failed to exit %s PHY: %d\n",
				 airoha_xpon_mode_name(mode), ret);
		*initialized = false;
	}
}

/* -------------------------------------------------------------------------
 * GPON implementation
 * ------------------------------------------------------------------------- */
/* -----------------------------------------------------------------------
 * Register offsets from the GPON register window at physical 0x1fb64000.
 *
 * The vendor driver maps the encompassing region at 0x1fb60000 and the
 * generated register structure reserves the first 0x4000 bytes.  GPON and
 * EPON live at fixed offsets in that shared xPON MAC region.
 * -------------------------------------------------------------------- */

/* -----------------------------------------------------------------------
 * GPON private data
 * -------------------------------------------------------------------- */

static const char *gpon_state_name(enum gpon_state state)
{
	switch (state) {
	case GPON_O1_INITIAL:
		return "O1-initial";
	case GPON_O2_STANDBY:
		return "O2-standby";
	case GPON_O3_SERIAL_NUMBER:
		return "O3-serial-number";
	case GPON_O4_RANGING:
		return "O4-ranging";
	case GPON_O5_OPERATION:
		return "O5-operation";
	case GPON_O6_POPUP:
		return "O6-popup";
	case GPON_O7_EMERGENCY_STOP:
		return "O7-emergency-stop";
	default:
		return "unknown";
	}
}

static int airoha_xpon_frontend_apply_mode(struct xpon_priv *priv,
					   struct optical_frontend *frontend)
{
	struct optical_frontend_mode mode = {};

	if (!frontend)
		return 0;

	switch (READ_ONCE(priv->mode)) {
	case XPON_MODE_GPON:
		mode.protocol = OPTICAL_FRONTEND_PROTO_GPON;
		mode.tx_rate = 1244160000ULL;
		mode.rx_rate = 2488320000ULL;
		mode.flags = OPTICAL_FRONTEND_MODE_BURST_TX;
		break;
	case XPON_MODE_EPON:
		mode.protocol = OPTICAL_FRONTEND_PROTO_EPON;
		mode.tx_rate = 1250000000ULL;
		mode.rx_rate = 1250000000ULL;
		mode.flags = OPTICAL_FRONTEND_MODE_BURST_TX;
		break;
	case XPON_MODE_XEPON:
		mode.protocol = OPTICAL_FRONTEND_PROTO_XEPON;
		switch (xpon_device_xepon_profile(priv->xpon)) {
		case XPON_XEPON_10G_1G:
			mode.tx_rate = 1250000000ULL;
			mode.rx_rate = 10312500000ULL;
			break;
		case XPON_XEPON_10G_10G:
			mode.tx_rate = 10312500000ULL;
			mode.rx_rate = 10312500000ULL;
			break;
		default:
			return -EOPNOTSUPP;
		}
		mode.flags = OPTICAL_FRONTEND_MODE_BURST_TX;
		break;
	case XPON_MODE_XGSPON:
		mode.protocol = OPTICAL_FRONTEND_PROTO_XGSPON;
		mode.tx_rate = 9953280000ULL;
		mode.rx_rate = 9953280000ULL;
		mode.flags = OPTICAL_FRONTEND_MODE_BURST_TX;
		break;
	default:
		return -EOPNOTSUPP;
	}

	return optical_frontend_set_mode(frontend, &mode);
}

static int airoha_xpon_frontend_set_mode(struct xpon_priv *priv)
{
	struct optical_frontend *frontend;
	int ret;

	frontend = airoha_xpon_get_frontend(priv);
	if (!frontend)
		return 0;

	ret = airoha_xpon_frontend_apply_mode(priv, frontend);
	optical_frontend_put(frontend);
	return ret;
}

static inline void gpon_set_bits(struct xpon_priv *priv, u32 reg, u32 bits);
static int gpon_set_mpi_stop(struct xpon_priv *priv, bool stop);

static int airoha_xpon_reset_mac(struct xpon_priv *priv)
{
	int ret;

	if (!priv->mac_reset)
		return 0;

	/*
	 * EN7528 gponDevResetCtrl(XPON_ENABLE) stops both the legacy MBI and
	 * the newer MPI before asserting the MAC reset.  The reset itself can
	 * clear the stop request, so the vendor sequence applies it again after
	 * reset and only releases both interfaces from gpon_prepare_hardware().
	 */
	if (priv->match_data->gpon_has_mpi) {
		gpon_set_bits(priv, GPON_MBI_MPI_STOP,
			      MBI_RX_STOP | MBI_TX_STOP);
		ret = gpon_set_mpi_stop(priv, true);
		if (ret)
			dev_warn(priv->dev,
				 "GPON MPI stop timeout before reset: %#08x\n",
				 gpon_read(priv, GPON_MBI_MPI_STOP));
	}

	dev_info(priv->dev, "resetting %s MAC before session start\n",
		 airoha_xpon_mode_name(priv->mode));
	ret = reset_control_reset(priv->mac_reset);
	if (ret) {
		dev_err(priv->dev, "failed to reset xPON MAC: %d\n", ret);
		return ret;
	}

	/*
	 * The reset controller supplies the required reset pulse. Give the MAC
	 * register and indirect table engines time to leave reset before any
	 * GPON/EPON register is accessed.
	 */
	usleep_range(1000, 2000);

	if (priv->match_data->gpon_has_mpi) {
		gpon_set_bits(priv, GPON_MBI_MPI_STOP,
			      MBI_RX_STOP | MBI_TX_STOP);
		ret = gpon_set_mpi_stop(priv, true);
		if (ret)
			dev_warn(priv->dev,
				 "GPON MPI stop timeout after reset: %#08x\n",
				 gpon_read(priv, GPON_MBI_MPI_STOP));
	}

	return 0;
}

static void gpon_refresh_netdev_link(struct xpon_priv *priv, bool force)
{
	bool started, o5, omci, service, link, changed;

	mutex_lock(&priv->link_state_lock);
	started = READ_ONCE(priv->started);
	o5 = priv->gpon_o5;
	omci = priv->omci_operational;
	service = !bitmap_empty(priv->service_gems, GPON_MAX_GEM_ID);
	link = started && o5 && omci && service;
	changed = force || priv->netdev_link != link;
	priv->netdev_link = link;
	mutex_unlock(&priv->link_state_lock);

	if (!changed)
		return;

	dev_info(priv->dev,
		 "GPON netdev link %s: O5=%u OMCI=%u service=%u started=%u\n",
		 link ? "ready" : "not-ready", o5, omci, service, started);
	airoha_xpon_update_netdev_link(priv, link);
}

/* -----------------------------------------------------------------------
 * Low-level hardware helpers
 * -------------------------------------------------------------------- */

static int gpon_wait_bits(struct xpon_priv *priv, u32 reg, u32 mask,
			  unsigned int timeout_us)
{
	u32 val;

	return readl_poll_timeout_atomic(priv->gpon_reg + reg, val, val & mask,
					 1, timeout_us);
}

static int gpon_set_mpi_stop(struct xpon_priv *priv, bool stop)
{
	u32 val;

	if (!priv->match_data->gpon_has_mpi)
		return 0;

	if (!stop) {
		gpon_clear_bits(priv, GPON_MBI_MPI_STOP,
				MPI_RX_STOP | MPI_TX_STOP);
		return 0;
	}

	gpon_set_bits(priv, GPON_MBI_MPI_STOP, MPI_RX_STOP | MPI_TX_STOP);

	return readl_poll_timeout_atomic(
		priv->gpon_reg + GPON_MBI_MPI_STOP, val,
		(val & (MPI_RX_STOP_DONE | MPI_TX_STOP_DONE)) ==
			(MPI_RX_STOP_DONE | MPI_TX_STOP_DONE),
		1, 200);
}

static int gpon_set_fe_mode(struct xpon_priv *priv)
{
	return airoha_xpon_set_fe_mode(priv->dev, priv->gdm_dev,
				       XPON_MODE_GPON);
}

static int gpon_set_fe_datapath(struct xpon_priv *priv, bool enable)
{
	return airoha_xpon_set_fe_datapath(priv->dev, priv->gdm_dev,
					   XPON_MODE_GPON, enable);
}

static int gpon_prepare_hardware(struct xpon_priv *priv)
{
	u32 mbi, stop_mask = MBI_RX_STOP | MBI_TX_STOP;
	int ret;

	dev_dbg(priv->dev,
		"GPON prepare: mbi=%#08x activation=%#08x int_status=%#08x int_enable=%#08x\n",
		gpon_read(priv, GPON_MBI_MPI_STOP),
		gpon_read(priv, GPON_ACTIVATION_ST),
		gpon_read(priv, GPON_INT_STATUS),
		gpon_read(priv, GPON_INT_ENABLE));

	/* The EN7523 FE must release GDM2 in GPON mode before the MAC starts. */
	ret = gpon_set_fe_mode(priv);
	if (ret)
		return ret;

	/* Match gponDevMbiStop(XPON_DISABLE). The EN757x vendor sequence
	 * releases the GPON/PSE MBI first, waits 1 ms, releases the two GDM2
	 * downstream channels, then waits another 1 ms. Do not collapse these
	 * steps: the GEM indirect command engine is not ready immediately.
	 */
	dev_dbg(priv->dev, "releasing GPON RX/TX MBI%s\n",
		priv->match_data->gpon_has_mpi ? " and MPI" : "");
	gpon_clear_bits(priv, GPON_MBI_MPI_STOP, MBI_RX_STOP | MBI_TX_STOP);
	ret = gpon_set_mpi_stop(priv, false);
	if (ret)
		return ret;
	mdelay(1);
	dev_dbg(priv->dev, "GPON MBI/MPI after release: %#08x\n",
		gpon_read(priv, GPON_MBI_MPI_STOP));

	ret = gpon_set_fe_datapath(priv, true);
	if (ret)
		return ret;
	mdelay(1);

	gpon_write(priv, GPON_DBG_GRP_0, ~0U);
	gpon_write(priv, GPON_DBG_GRP_1, ~0U);

	/*
	 * EN7523 resets the complete 0x4208 delay register and applies two
	 * additional DBA/BWmap defaults.  EN7528 also starts from the vendor
	 * 0x4208 reset image, but does not use the EN7523 DBA/BWmap defaults.
	 */
	if (priv->match_data->gpon_reset_dbg_dly)
		gpon_write(priv, GPON_DBG_DLY, DBG_DLY_RESET_DEFAULT);
	gpon_rmw(priv, GPON_DBG_DLY, DBG_DLY_FINE_INT_MASK,
		 FIELD_PREP(DBG_DLY_FINE_INT_MASK,
			    priv->match_data->gpon_fine_delay));
	gpon_rmw(priv, GPON_DBG_IDLE_GEM_THLD, GENMASK(15, 0),
		 priv->match_data->gpon_idle_gem_threshold);

	if (priv->match_data->gpon_dbru_48b)
		gpon_rmw(priv, GPON_GBL_CFG, GBL_CFG_SR_BLK_SIZE_MASK,
			 GPON_DBRU_BLOCK_SIZE_48B);
	if (priv->match_data->gpon_disable_bwm_len_check)
		gpon_clear_bits(priv, GPON_DBG_BWM_FILTER_CTRL,
				BWM_FILTER_LEN_VALID_CHECK_EN);

	mbi = gpon_read(priv, GPON_MBI_MPI_STOP);
	if (priv->match_data->gpon_has_mpi)
		stop_mask |= MPI_RX_STOP | MPI_TX_STOP;
	if (mbi & stop_mask)
		return dev_err_probe(priv->dev, -EIO,
				     "failed to start GPON MBI/MPI: %#08x\n",
				     mbi);

	dev_dbg(priv->dev,
		"GPON hardware prepared: mbi=%#08x gbl=%#08x dbg_dly=%#08x idle_gem=%#08x bwm_filter=%#08x\n",
		mbi, gpon_read(priv, GPON_GBL_CFG),
		gpon_read(priv, GPON_DBG_DLY),
		gpon_read(priv, GPON_DBG_IDLE_GEM_THLD),
		gpon_read(priv, GPON_DBG_BWM_FILTER_CTRL));
	return 0;
}

static void gpon_adjust_mac_rx_delay(struct xpon_priv *priv)
{
	u32 fixed, probe, rsp_base, rsp_time;
	u32 rx_delay;

	if (!priv->match_data->gpon_adjust_rx_delay)
		return;

	/*
	 * Match modify_mac_internal_delay() from the vendor xpon_1g stack.
	 * EN7523 explicitly skips this path; EN751221/EN7521 and EN7528 use
	 * the GPON debug probe to measure RX delay and force half of it into
	 * DBG_DLY. The vendor also compensates response times above the
	 * generation-specific activation response time: four delay units for
	 * every extra response-time unit.
	 */
	gpon_write(priv, GPON_DBG_PROBE_CTRL, DBG_PROBE_RX_DELAY_SEL);
	probe = gpon_read(priv, GPON_DBG_PROBE_HIGH32);
	rx_delay = FIELD_GET(DBG_PROBE_RX_DELAY_MASK, probe);
	rsp_time = gpon_read(priv, GPON_RSP_TIME) & 0xffff;
	rsp_base = priv->match_data->gpon_rsp_time_activation;
	fixed = rx_delay / 2;
	if (rsp_time > rsp_base)
		fixed += 4 * (rsp_time - rsp_base);

	/* The hardware field is only 12 bits; keep diagnostics deterministic. */
	fixed &= FIELD_MAX(DBG_DLY_FIX_PHY_RX_DLY_MASK);
	gpon_rmw(priv, GPON_DBG_DLY,
		 DBG_DLY_PHY_RX_DLY_SEL | DBG_DLY_FIX_PHY_RX_DLY_MASK,
		 DBG_DLY_PHY_RX_DLY_SEL |
			 FIELD_PREP(DBG_DLY_FIX_PHY_RX_DLY_MASK, fixed));
}

static void gpon_reset_activation_context(struct xpon_priv *priv)
{
	u32 sn_cfg;

	gpon_clear_bits(priv, GPON_GBL_CFG, GBL_CFG_US_FEC_EN);
	gpon_write(priv, GPON_ONU_ID, GPON_PLOAM_ONU_UNASSIGNED);
	gpon_write(priv, GPON_ACTIVATION_ST, GPON_O1_INITIAL);
	gpon_write(priv, GPON_PRE_ASSIGNED_DLY, 0);
	gpon_write(priv, GPON_EQD, 0);
	gpon_write(priv, GPON_RSP_TIME, GPON_RSP_TIME_RESET);

	/*
	 * Restore the serial-request threshold and clear the per-request random
	 * delay.  EN751221/EN7528 additionally follow the vendor xpon_econet and
	 * xpon_bsp stacks, which force G_SN_MSG_CFG.tx_power_mode to 2 before O2.
	 * Keep EN7523 unchanged because its known-working path does not require
	 * the legacy setting.
	 */
	sn_cfg = gpon_read(priv, GPON_SN_MSG_CFG);
	sn_cfg &= ~(SN_MSG_CFG_SN_REQ_THR_MASK | SN_MSG_CFG_RANDOM_DELAY_MASK);
	sn_cfg |= FIELD_PREP(SN_MSG_CFG_SN_REQ_THR_MASK, GPON_SN_REQ_THRESHOLD);
	if (priv->match_data->gpon_sn_tx_power_mode) {
		sn_cfg &= ~SN_MSG_CFG_TX_POWER_MODE_MASK;
		sn_cfg |= FIELD_PREP(SN_MSG_CFG_TX_POWER_MODE_MASK,
				     priv->match_data->gpon_sn_tx_power_mode);
	}
	gpon_write(priv, GPON_SN_MSG_CFG, sn_cfg);
	priv->byte_delay = 0;
	priv->bit_delay = 0;
}

static int gpon_dev_init(struct xpon_priv *priv)
{
	/*
	 * Reset all activation state that can survive an optical or interface
	 * restart. Do not sweep the indirect GEM/T-CONT tables here; the EN7523
	 * command engine may not acknowledge those accesses during startup.
	 */
	gpon_reset_activation_context(priv);
	mutex_lock(&priv->tcont_lock);
	memset(priv->tcont_alloc_id, 0xff, sizeof(priv->tcont_alloc_id));
	memset(priv->tcont_entity_id, 0xff, sizeof(priv->tcont_entity_id));
	mutex_unlock(&priv->tcont_lock);
	dev_dbg(priv->dev,
		"GPON activation reset: onu=%#x state=%#x rsp=%#x pre=%#x eqd=%#x\n",
		gpon_read(priv, GPON_ONU_ID),
		gpon_read(priv, GPON_ACTIVATION_ST),
		gpon_read(priv, GPON_RSP_TIME),
		gpon_read(priv, GPON_PRE_ASSIGNED_DLY),
		gpon_read(priv, GPON_EQD));

	return 0;
}

static int gpon_load_credentials(struct xpon_priv *priv)
{
	struct omci_identity *identity = &priv->identity;
	const u8 *mac;
	int ret;

	ret = omci_identity_load(priv->dev, identity);
	if (ret)
		return ret;

	if (!(identity->valid & OMCI_IDENTITY_F_SERIAL_NUMBER) &&
	    device_property_read_bool(priv->dev,
				      "airoha,gpon-serial-from-mac")) {
		if (!(identity->valid & OMCI_IDENTITY_F_VENDOR_ID))
			return dev_err_probe(
				priv->dev, -EINVAL,
				"missing OMCI vendor ID for MAC-derived GPON serial\n");

		mac = priv->gdm_dev->dev_addr;
		if (!is_valid_ether_addr(mac))
			return dev_err_probe(
				priv->dev, -EINVAL,
				"invalid GDM2 MAC for GPON serial derivation\n");

		memcpy(identity->serial_number, identity->vendor_id,
		       sizeof(identity->vendor_id));
		memcpy(identity->serial_number + sizeof(identity->vendor_id),
		       mac + 2, 4);
		identity->valid |= OMCI_IDENTITY_F_SERIAL_NUMBER;
		identity->serial_source = OMCI_CONFIG_SOURCE_DRIVER;
		dev_info(priv->dev,
			 "derived GPON serial %8phN from GDM2 MAC %pM\n",
			 identity->serial_number, mac);
	}

	if (!(identity->valid & OMCI_IDENTITY_F_SERIAL_NUMBER)) {
		gpon_random_serial_number(airoha_default_vendor_id, identity);
		dev_warn(
			priv->dev,
			"GPON serial number missing; generated random development serial %8phN\n",
			identity->serial_number);
	}
	if (!(identity->valid & OMCI_IDENTITY_F_PASSWORD)) {
		memset(identity->password, 0, sizeof(identity->password));
		identity->valid |= OMCI_IDENTITY_F_PASSWORD;
		identity->password_source = OMCI_CONFIG_SOURCE_DEFAULT;
	}

	memcpy(priv->hw_sn, identity->serial_number, sizeof(priv->hw_sn));
	memcpy(priv->hw_passwd, identity->password, sizeof(priv->hw_passwd));
	dev_info(
		priv->dev,
		"loaded normalized GPON identity (serial source %u, password source %u)\n",
		identity->serial_source, identity->password_source);
	return 0;
}

static void gpon_set_serial_number_regs(struct xpon_priv *priv)
{
	u32 random_delay, sn_cfg, sn_req_threshold, tx_power_mode;
	u32 vendor = get_unaligned_be32(priv->hw_sn);
	u32 vs_sn = get_unaligned_be32(priv->hw_sn + 4);

	/*
	 * Match vendor gponDevSetSerialNumber(): sn[0] occupies bits 31:24
	 * and sn[7] occupies bits 7:0.  These registers feed the automatic
	 * Serial_Number_ONU generator directly.
	 */
	gpon_write(priv, GPON_VENDOR_ID, vendor);
	gpon_write(priv, GPON_VS_SN, vs_sn);

	sn_cfg = gpon_read(priv, GPON_SN_MSG_CFG);
	sn_req_threshold = FIELD_GET(SN_MSG_CFG_SN_REQ_THR_MASK, sn_cfg);
	tx_power_mode = FIELD_GET(SN_MSG_CFG_TX_POWER_MODE_MASK, sn_cfg);
	random_delay = FIELD_GET(SN_MSG_CFG_RANDOM_DELAY_MASK, sn_cfg);

	dev_dbg(priv->dev,
		"GPON hardware SN response: serial=%8phN vendor=%#08x vs_sn=%#08x readback=%#08x/%#08x cfg=%#08x threshold=%u tx_power=%u random_delay=%u\n",
		priv->hw_sn, vendor, vs_sn, gpon_read(priv, GPON_VENDOR_ID),
		gpon_read(priv, GPON_VS_SN), sn_cfg, sn_req_threshold,
		tx_power_mode, random_delay);
}

static void gpon_load_aes_shadow(struct xpon_priv *priv, const u8 key[16],
				 u32 switch_superframe)
{
	int i;

	/*
	 * The shadow key registers are laid out with the least significant
	 * word first, so the key bytes go in reversed word order: word 0 takes
	 * key[12..15]. Loading them straight through decrypts every downstream
	 * frame with a byte-swapped key and the whole GEM port fails CRC.
	 */
	for (i = 0; i < 4; i++)
		gpon_write(priv, GPON_AES_SHADOW_KEY0 + i * 4,
			   get_unaligned_be32(key + (3 - i) * 4));

	gpon_write(priv, GPON_AES_CFG,
		   switch_superframe & AES_KEY_SWITCH_CNT_MASK);
}

static int __gpon_set_tcont_hw(struct xpon_priv *priv, unsigned int index,
			       u16 alloc_id, bool valid)
{
	if (index < 16) {
		unsigned int reg_idx = index / 2;
		u32 val = gpon_read(priv, GPON_TCONT_ID_0_1 + reg_idx * 4);

		if (index & 1) {
			val &= ~((TCONT_ID_MASK << TCONT1_ID_SHIFT) |
				 TCONT1_VALID);
			if (valid)
				val |= ((alloc_id & TCONT_ID_MASK)
					<< TCONT1_ID_SHIFT) |
				       TCONT1_VALID;
		} else {
			val &= ~(TCONT_ID_MASK | TCONT0_VALID);
			if (valid)
				val |= (alloc_id & TCONT_ID_MASK) |
				       TCONT0_VALID;
		}
		gpon_write(priv, GPON_TCONT_ID_0_1 + reg_idx * 4, val);
		return 0;
	}

	if (index < GPON_MAX_TCONT) {
		u32 cfg = TCONT16_CMD_EXEC |
			  ((index - 16) << TCONT16_IDX_SHIFT);

		if (valid)
			cfg |= TCONT16_VALID | (alloc_id & TCONT16_ALLOC_MASK);
		gpon_write(priv, GPON_TCONT_ID_16_31_CFG, cfg);
		if (gpon_wait_bits(priv, GPON_TCONT_ID_16_31_STS,
				   TCONT16_CMD_DONE, GPON_CMD_TIMEOUT_US))
			return -ETIMEDOUT;
		return 0;
	}

	return -EINVAL;
}

static int gpon_config_tcont_hw(struct xpon_priv *priv, unsigned int index,
				u16 alloc_id, bool valid)
{
	int ret;

	if (!priv->gdm_dev)
		return -ENODEV;

	if (!valid) {
		ret = airoha_eth_set_xpon_tcont_channel(priv->gdm_dev, index,
							false);
		if (ret)
			return ret;
		return __gpon_set_tcont_hw(priv, index, alloc_id, false);
	}

	ret = __gpon_set_tcont_hw(priv, index, alloc_id, true);
	if (ret)
		return ret;

	ret = airoha_eth_set_xpon_tcont_channel(priv->gdm_dev, index, true);
	if (ret)
		__gpon_set_tcont_hw(priv, index, alloc_id, false);

	return ret;
}

static int gpon_set_tcont_hw(struct xpon_priv *priv, unsigned int index,
			     u16 alloc_id, bool valid)
{
	int ret;

	if (index >= GPON_MAX_TCONT)
		return -EINVAL;

	mutex_lock(&priv->tcont_lock);
	ret = gpon_config_tcont_hw(priv, index, alloc_id, valid);
	if (!ret) {
		priv->tcont_alloc_id[index] = valid ? alloc_id :
						      GPON_TCONT_UNASSIGNED;
		if (!valid)
			priv->tcont_entity_id[index] =
				GPON_TCONT_ENTITY_UNASSIGNED;
	}
	mutex_unlock(&priv->tcont_lock);

	return ret;
}

static int gpon_find_tcont_alloc_locked(struct xpon_priv *priv, u16 alloc_id)
{
	int index;

	for (index = 1; index < GPON_MAX_TCONT; index++)
		if (priv->tcont_alloc_id[index] == alloc_id)
			return index;

	return -ENOENT;
}

static int gpon_find_tcont_entity_locked(struct xpon_priv *priv, u16 entity_id)
{
	int index;

	for (index = 1; index < GPON_MAX_TCONT; index++)
		if (priv->tcont_entity_id[index] == entity_id)
			return index;

	return -ENOENT;
}

static int gpon_find_free_tcont_locked(struct xpon_priv *priv)
{
	int index;

	for (index = 1; index < GPON_MAX_TCONT; index++)
		if (priv->tcont_alloc_id[index] == GPON_TCONT_UNASSIGNED)
			return index;

	return -ENOSPC;
}

static int gpon_tcont_entity_to_index(struct xpon_priv *priv, u16 entity_id,
				      unsigned int *index)
{
	int found;

	mutex_lock(&priv->tcont_lock);
	found = gpon_find_tcont_entity_locked(priv, entity_id);
	if (found < 0 && entity_id >= 0x8000 &&
	    entity_id < 0x8000 + GPON_MAX_TCONT - 1) {
		unsigned int fallback = (entity_id - 0x8000) + 1;

		/*
		 * The fallback only holds while channels follow the entity
		 * order, as on a first provisioning.  After a restart the
		 * T-CONTs are rebuilt in whatever order the services come
		 * back, so never hand out a channel another entity owns.
		 */
		if (fallback < GPON_MAX_TCONT &&
		    priv->tcont_alloc_id[fallback] != GPON_TCONT_UNASSIGNED &&
		    priv->tcont_entity_id[fallback] ==
			    GPON_TCONT_ENTITY_UNASSIGNED)
			found = fallback;
	}
	if (found >= 0)
		*index = found;
	mutex_unlock(&priv->tcont_lock);

	return found < 0 ? found : 0;
}

static int gpon_read_gem_port_hw(struct xpon_priv *priv, u16 gem_port_id,
				 bool *valid, bool *encrypted)
{
	u32 status;

	gpon_write(priv, GPON_GEM_PORT_CFG, gem_port_id);
	/* Let the command engine clear the completion bit from the previous
	 * transaction before polling it again.
	 */
	udelay(1);
	if (gpon_wait_bits(priv, GPON_GEM_PORT_STS, GEM_CMD_DONE,
			   GPON_CMD_TIMEOUT_US))
		return -ETIMEDOUT;

	status = gpon_read(priv, GPON_GEM_PORT_STS);
	*valid = !!(status & GEM_STS_VALID);
	*encrypted = !!(status & GEM_STS_ENCRYPT);

	return 0;
}

static int gpon_set_gem_port_hw(struct xpon_priv *priv, u16 gem_port_id,
				bool valid, bool encrypted)
{
	bool read_encrypted, read_valid;
	u32 cfg;
	int ret, retry;

	if (gem_port_id >= GPON_MAX_GEM_ID)
		return -EINVAL;

	if (gem_port_id == 0)
		encrypted = false;

	cfg = GEM_CMD_WRITE | gem_port_id;
	if (valid)
		cfg |= GEM_VALID;
	if (valid && encrypted)
		cfg |= GEM_ENCRYPT;

	for (retry = 0; retry < 3; retry++) {
		gpon_write(priv, GPON_GEM_PORT_CFG, cfg);
		/* G_GEM_PORT_STS may still contain the completion state of the
		 * preceding command on the first bus read.
		 */
		udelay(1);
		ret = gpon_wait_bits(priv, GPON_GEM_PORT_STS, GEM_CMD_DONE,
				     GPON_CMD_TIMEOUT_US);
		if (ret)
			continue;

		ret = gpon_read_gem_port_hw(priv, gem_port_id, &read_valid,
					    &read_encrypted);
		if (!ret && read_valid == valid &&
		    read_encrypted == (valid && encrypted))
			return 0;

		usleep_range(10, 20);
	}

	dev_err(priv->dev,
		"GPON GEM port %u configuration failed: valid=%u encrypted=%u ret=%d\n",
		gem_port_id, valid, valid && encrypted, ret);

	return ret ?: -EIO;
}

static int gpon_set_alloc_id_hw(struct xpon_priv *priv, u16 alloc_id,
				bool allocate)
{
	int index, ret = 0;

	if (alloc_id > TCONT_ID_MASK)
		return -EINVAL;

	mutex_lock(&priv->tcont_lock);
	index = gpon_find_tcont_alloc_locked(priv, alloc_id);
	if (index >= 0) {
		if (!allocate) {
			ret = gpon_config_tcont_hw(priv, index, alloc_id,
						   false);
			if (!ret) {
				priv->tcont_alloc_id[index] =
					GPON_TCONT_UNASSIGNED;
				priv->tcont_entity_id[index] =
					GPON_TCONT_ENTITY_UNASSIGNED;
			}
		}
		goto out;
	}

	if (!allocate)
		goto out;

	index = gpon_find_free_tcont_locked(priv);
	if (index < 0) {
		ret = index;
		goto out;
	}

	ret = gpon_config_tcont_hw(priv, index, alloc_id, true);
	if (!ret) {
		priv->tcont_alloc_id[index] = alloc_id;
		if (priv->tcont_entity_id[index] ==
		    GPON_TCONT_ENTITY_UNASSIGNED)
			priv->tcont_entity_id[index] = 0x8000 + index - 1;
	}
out:
	mutex_unlock(&priv->tcont_lock);
	return ret;
}

static int gpon_set_omci_tcont_hw(struct xpon_priv *priv, u16 entity_id,
				  u16 alloc_id, bool valid,
				  unsigned int *channel)
{
	int old_index, index, ret = 0;

	if (valid && alloc_id > TCONT_ID_MASK)
		return -EINVAL;

	mutex_lock(&priv->tcont_lock);
	old_index = gpon_find_tcont_entity_locked(priv, entity_id);
	if (!valid) {
		if (old_index < 0)
			goto out;

		alloc_id = priv->tcont_alloc_id[old_index];
		ret = gpon_config_tcont_hw(priv, old_index, alloc_id, false);
		if (!ret) {
			priv->tcont_alloc_id[old_index] = GPON_TCONT_UNASSIGNED;
			priv->tcont_entity_id[old_index] =
				GPON_TCONT_ENTITY_UNASSIGNED;
			*channel = old_index;
		}
		goto out;
	}

	index = gpon_find_tcont_alloc_locked(priv, alloc_id);
	if (index < 0) {
		index = gpon_find_free_tcont_locked(priv);
		if (index < 0) {
			ret = index;
			goto out;
		}

		ret = gpon_config_tcont_hw(priv, index, alloc_id, true);
		if (ret)
			goto out;
		priv->tcont_alloc_id[index] = alloc_id;
	}

	if (old_index >= 0 && old_index != index)
		priv->tcont_entity_id[old_index] = GPON_TCONT_ENTITY_UNASSIGNED;
	priv->tcont_entity_id[index] = entity_id;
	*channel = index;
out:
	mutex_unlock(&priv->tcont_lock);
	return ret;
}

/* -----------------------------------------------------------------------
 * Hardware-side PLOAM FIFO access
 * -------------------------------------------------------------------- */

static inline u32 gpon_ploam_read_word(struct xpon_priv *priv)
{
	/*
	 * The GPON FIFO exposes each PLOAM word directly in protocol order:
	 * bits 31:24 contain ONU-ID and bits 23:16 contain the message type.
	 * This is a register value, not a byte array in CPU memory, so applying
	 * be32_to_cpu() swaps valid messages on little-endian EN7523 systems.
	 */
	return gpon_read(priv, GPON_PLOAMd_RDATA);
}

static inline void gpon_ploam_write_word(struct xpon_priv *priv, u32 val)
{
	/* Keep the same register/protocol ordering for upstream messages. */
	gpon_write(priv, GPON_PLOAMu_WDATA, val);
}

static int gpon_wait_ploam_tx_space(struct xpon_priv *priv, u32 *available)
{
	u32 status;
	int ret;

	ret = readl_poll_timeout_atomic(priv->gpon_reg + GPON_PLOAMu_FIFO_STS,
					status,
					(status & PLOAMu_FIFO_AVAIL_MASK) >=
					AIROHA_GPON_PLOAM_WORDS, 1,
					GPON_PLOAM_TX_TIMEOUT_US);
	*available = status & PLOAMu_FIFO_AVAIL_MASK;

	return ret;
}

static void gpon_hw_send_ploam(struct xpon_priv *priv,
			       const struct airoha_ploam_msg *msg, int times)
{
	u8 onu_id = msg->value[0] >> 24;
	u8 type = msg->value[0] >> 16;
	bool ready, los;
	int ret, t;

	if (type != GPON_PLOAM_UP_DYING_GASP) {
		ret = airoha_xpon_phy_get_link_state(priv->phy, &ready, &los);
		if (!ret && (!ready || los)) {
			dev_dbg_ratelimited(
				priv->dev,
				"dropping PLOAM type %#04x while PHY ready=%u LOS=%u\n",
				type, ready, los);
			return;
		}
	}

	if (type != GPON_PLOAM_UP_REI)
		dev_dbg(priv->dev,
			"PLOAM TX: onu=%u type=%#04x copies=%d words=%08x/%08x/%08x\n",
			onu_id, type, times, msg->value[0], msg->value[1],
			msg->value[2]);

	for (t = 0; t < times; t++) {
		u32 avail;
		int ret;

		ret = gpon_wait_ploam_tx_space(priv, &avail);
		if (ret) {
			dev_warn_ratelimited(priv->dev,
					     "PLOAM TX FIFO timeout: avail=%u requested_words=%u copy=%d/%d\n",
					     avail, AIROHA_GPON_PLOAM_WORDS, t + 1, times);
			break;
		}

		gpon_ploam_write_word(priv, msg->value[0]);
		gpon_ploam_write_word(priv, msg->value[1]);
		gpon_ploam_write_word(priv, msg->value[2]);
	}
}

static void gpon_ploam_rx_queue_reset(struct xpon_priv *priv)
{
	WRITE_ONCE(priv->ploam_rx_head, 0);
	WRITE_ONCE(priv->ploam_rx_tail, 0);
}

static bool gpon_ploam_rx_queue_push(struct xpon_priv *priv,
				     const struct airoha_ploam_msg *msg)
{
	u16 head = READ_ONCE(priv->ploam_rx_head);
	u16 next = (head + 1) & GPON_PLOAM_RX_QUEUE_MASK;

	/* Pairs with the consumer release when it advances the tail. */
	if (next == smp_load_acquire(&priv->ploam_rx_tail)) {
		priv->ploam_rx_drops++;
		return false;
	}

	priv->ploam_rx_queue[head] = *msg;
	/* Publish the message before making the new head visible. */
	smp_store_release(&priv->ploam_rx_head, next);
	priv->ploam_rx_messages++;

	return true;
}

static bool gpon_ploam_rx_queue_pop(struct xpon_priv *priv,
				    struct airoha_ploam_msg *msg)
{
	u16 tail = READ_ONCE(priv->ploam_rx_tail);

	/* Pairs with the producer release after storing a message. */
	if (tail == smp_load_acquire(&priv->ploam_rx_head))
		return false;

	*msg = priv->ploam_rx_queue[tail];
	/* Finish reading the slot before allowing the producer to reuse it. */
	smp_store_release(&priv->ploam_rx_tail,
			  (tail + 1) & GPON_PLOAM_RX_QUEUE_MASK);

	return true;
}

static void gpon_fastpath_assign_onu_id(struct xpon_priv *priv,
					const struct airoha_ploam_msg *msg)
{
	struct gpon_ploam_msg decoded;
	u8 onu_id;

	if ((msg->value[0] >> 24) != GPON_PLOAM_ONU_BCAST ||
	    ((msg->value[0] >> 16) & 0xff) != GPON_PLOAM_DOWN_ASSIGN_ONU_ID)
		return;

	if ((gpon_read(priv, GPON_ACTIVATION_ST) & 0x7) !=
	    GPON_O3_SERIAL_NUMBER)
		return;

	airoha_ploam_decode(msg, &decoded);
	if (memcmp(decoded.content + 1, priv->hw_sn, sizeof(priv->hw_sn)))
		return;

	onu_id = decoded.content[0] & ONU_ID_MASK;

	/*
	 * Match the vendor ISR ordering. The OLT may issue the first ranging
	 * allocation immediately after Assign_ONU-ID, so both registers must
	 * be visible before the deferred protocol state machine runs.
	 */
	gpon_write(priv, GPON_ACTIVATION_ST, GPON_O4_RANGING);
	/* Make O4 visible before validating the assigned ONU-ID. */
	wmb();
	gpon_write(priv, GPON_ONU_ID, ONU_ID_VLD | onu_id);
	priv->assign_onu_fastpath++;
}

static void gpon_drain_ploam_fifo_irq(struct xpon_priv *priv)
{
	int budget = GPON_PLOAM_RX_QUEUE_LEN - 1;

	while (budget--) {
		struct airoha_ploam_msg msg;
		u32 depth;

		depth = gpon_read(priv, GPON_PLOAMd_FIFO_STS) &
			PLOAMd_FIFO_USED_MASK;
		if (depth < AIROHA_GPON_PLOAM_WORDS)
			break;

		msg.value[0] = gpon_ploam_read_word(priv);
		msg.value[1] = gpon_ploam_read_word(priv);
		msg.value[2] = gpon_ploam_read_word(priv);

		gpon_fastpath_assign_onu_id(priv, &msg);
		gpon_ploam_rx_queue_push(priv, &msg);
	}
}

static void gpon_process_ploam_queue(struct xpon_priv *priv)
{
	struct airoha_ploam_msg msg;

	while (gpon_ploam_rx_queue_pop(priv, &msg)) {
		dev_dbg(priv->dev,
			"PLOAM RX: onu=%u type=%#04x words=%08x/%08x/%08x\n",
			msg.value[0] >> 24, (msg.value[0] >> 16) & 0xff,
			msg.value[0], msg.value[1], msg.value[2]);
		ploam_handle_downstream(priv->ploam, &msg);
	}
}

/* -----------------------------------------------------------------------
 * ploam_ops callbacks
 * -------------------------------------------------------------------- */

static void gpon_cb_send_upstream(void *hw_priv,
				  const struct airoha_ploam_msg *msg, int times)
{
	gpon_hw_send_ploam(hw_priv, msg, times);
}

static void gpon_cb_set_onu_id(void *hw_priv, u8 onu_id)
{
	struct xpon_priv *priv = hw_priv;

	dev_info(priv->dev, "GPON assigned ONU-ID %u\n", onu_id);
	gpon_write(priv, GPON_ONU_ID, ONU_ID_VLD | (onu_id & ONU_ID_MASK));
	airoha_gpon_omci_set_onu_id(&priv->omci, onu_id);
}

/*
 * EqD is split across the two blocks: the byte-aligned part goes to the MAC
 * in G_EQD and the remaining 0-7 bits are a transmitter delay in the PHY.
 * Program both, or every upstream burst sits up to 7 bit times away from the
 * position the OLT ranged.
 */
static void gpon_set_bit_delay(struct xpon_priv *priv, u32 bit_delay)
{
	int ret;

	ret = airoha_xpon_phy_set_gpon_bit_delay(priv->phy, bit_delay & 7);
	if (ret)
		dev_warn(priv->dev,
			 "failed to program GPON PHY bit delay %u: %d\n",
			 bit_delay & 7, ret);
}

static void gpon_cb_set_eqd_o4(void *hw_priv, u32 byte_delay, u32 bit_delay)
{
	struct xpon_priv *priv = hw_priv;

	dev_info(priv->dev, "GPON O4 EqD: byte_delay=%u bit_delay=%u\n",
		 byte_delay, bit_delay);
	priv->byte_delay = byte_delay;
	priv->bit_delay = bit_delay;
	gpon_write(priv, GPON_EQD, byte_delay);
	gpon_set_bit_delay(priv, bit_delay);
}

static void gpon_cb_adjust_eqd_o5(void *hw_priv, u32 new_eqd)
{
	struct xpon_priv *priv = hw_priv;
	u32 curr_eqd = ploam_get_eqd(priv->ploam);
	int delta = (int)new_eqd - (int)curr_eqd;
	u32 sync_raw;
	int int_byte_delay;
	int K, A, B, a;

	if (delta == 0) {
		dev_info(priv->dev, "GPON O5 EqD unchanged: %u\n", new_eqd);
		return;
	}

	dev_info(priv->dev,
		 "GPON O5 EqD adjustment: current=%u new=%u delta=%d\n",
		 curr_eqd, new_eqd, delta);

	/* Read internal byte delay from hardware (EN7521 specific register) */
	sync_raw = gpon_read(priv, GPON_DBG_TX_SYNC_OFFSET);
	int_byte_delay = sync_raw & DBG_TX_SYNC_OFFSET_MASK;

	if (delta > 0) {
		K = delta + (int)priv->bit_delay;
		A = K >> 3;
		B = K & 7;
		a = (((int_byte_delay + (A & 3)) <= 3) ? 0 : 8) +
		    (A - (A & 3)) - (A & 3);
		priv->byte_delay += (u32)(a << 3);
		priv->bit_delay = (u32)B;
	} else {
		K = -delta - (int)priv->bit_delay;
		A = (K > 0) ? ((K >> 3) + ((K & 7) ? 1 : 0)) : 0;
		B = (A << 3) - K;
		a = ((int_byte_delay >= (A & 3)) ? 0 : 8) + (A - (A & 3)) -
		    (A & 3);
		priv->byte_delay -= (u32)(a << 3);
		priv->bit_delay = (u32)B;
	}

	gpon_write(priv, GPON_EQD, priv->byte_delay);
	gpon_set_bit_delay(priv, priv->bit_delay);
	dev_info(
		priv->dev,
		"GPON O5 EqD programmed: byte_delay=%u bit_delay=%u sync=%#08x\n",
		priv->byte_delay, priv->bit_delay, sync_raw);
}

static void gpon_cb_enable_us_fec(void *hw_priv)
{
	struct xpon_priv *priv = hw_priv;

	dev_info(priv->dev, "enabling GPON upstream FEC\n");
	gpon_set_bits(priv, GPON_GBL_CFG, GBL_CFG_US_FEC_EN);
}

static int gpon_cb_set_overhead(void *hw_priv, u8 guard_bits, u8 t1_pbits,
				u8 t2_pbits, u8 t3_pbits, const u8 delim[3],
				bool delay_mode, u16 delay_time)
{
	struct xpon_priv *priv = hw_priv;
	u32 prmbl, pre_dly;
	u8 effective_guard_bits = guard_bits;
	int ret;

	if (!xpon_device_activation_allowed(priv->xpon) ||
	    READ_ONCE(priv->config_restart_pending) ||
	    atomic_read(&priv->activation_restart_pending))
		return -EAGAIN;

	/*
	 * The EN751221/EN7521 vendor GPON stack does not program the gbits
	 * value from Upstream_Overhead into the legacy digital PHY.  It uses
	 * PHY_TX_EN_BIT_LEN_CONST (24) for both the PHY preamble guard and
	 * G_PLOu_GUARD_BIT.  This compensates the burst-enable timing of that
	 * PHY generation; using the OLT value directly can leave the MAC/PHY
	 * counting a Serial_Number_ONU burst which never lands in the OLT's
	 * receive window.
	 *
	 * Newer EN7523 hardware is already known to work with the announced
	 * guard, so keep that behavior unless match data asks for the legacy
	 * override.
	 */
	if (priv->match_data->gpon_guard_bits_override)
		effective_guard_bits =
			priv->match_data->gpon_guard_bits_override;
	else if (!effective_guard_bits)
		effective_guard_bits = GPON_PHY_GUARD_BIT_NUM;

	dev_info(
		priv->dev,
		"GPON overhead: OLT guard=%u effective guard=%u fallback guard=%u t1=%u t2=%u t3=%u delay_mode=%u delay=%u delim=%02x:%02x:%02x\n",
		guard_bits, effective_guard_bits, GPON_PHY_GUARD_BIT_NUM,
		t1_pbits, t2_pbits, t3_pbits, delay_mode, delay_time, delim[0],
		delim[1], delim[2]);

	ret = airoha_xpon_phy_set_gpon_overhead(priv->phy, effective_guard_bits,
						t1_pbits, t2_pbits, t3_pbits,
						delim);
	if (ret) {
		dev_warn(priv->dev, "failed to program GPON PHY overhead: %d\n",
			 ret);
		return ret;
	}

	gpon_write(priv, GPON_PLOu_GUARD_BIT, effective_guard_bits);

	/* G_PLOu_PRMBL_TYPE1_2: t1 in upper 16 bits, t2 in lower 16 bits */
	prmbl = ((u32)t1_pbits << 16) | t2_pbits;
	gpon_write(priv, GPON_PLOu_PRMBL_TYPE1_2, prmbl);

	/* G_PRE_ASSIGNED_DLY */
	pre_dly = (delay_mode ? PRE_DLY_EN : 0) | (delay_time & PRE_DLY_MASK);
	gpon_write(priv, GPON_PRE_ASSIGNED_DLY, pre_dly);

	/*
	 * The EN751221/EN7528 vendor GPON stack keeps the optical TX path
	 * disabled in O2 and enables/rearms it only after Upstream_Overhead,
	 * immediately before entering O3.  Rearming it during initial PHY
	 * power-on leaves enough time for the EN757x safe/rogue latch to assert
	 * again before the first Serial_Number_ONU burst.
	 */
	ret = airoha_xpon_tx_enable(priv, true);
	if (ret)
		return ret;
	ret = airoha_xpon_tx_rearm(priv);
	if (ret) {
		airoha_xpon_tx_enable(priv, false);
		return ret;
	}

	gpon_adjust_mac_rx_delay(priv);

	/*
	 * G_PLOu_OVERHEAD and G_PLOu_DELM_BIT are currently undocumented in
	 * this driver.  Dump the complete burst-generator window before
	 * assigning layouts to those registers.
	 */
	dev_dbg(priv->dev,
		"GPON MAC burst regs: overhead=%#010x guard=%#010x type12=%#010x type3=%#010x delimiter=%#010x pre_delay=%#010x\n",
		gpon_read(priv, GPON_PLOu_OVERHEAD),
		gpon_read(priv, GPON_PLOu_GUARD_BIT),
		gpon_read(priv, GPON_PLOu_PRMBL_TYPE1_2),
		gpon_read(priv, GPON_PLOu_PRMBL_TYPE3),
		gpon_read(priv, GPON_PLOu_DELM_BIT),
		gpon_read(priv, GPON_PRE_ASSIGNED_DLY));
	if (!xpon_device_activation_allowed(priv->xpon) ||
	    READ_ONCE(priv->config_restart_pending) ||
	    atomic_read(&priv->activation_restart_pending)) {
		airoha_xpon_tx_enable(priv, false);
		return -EAGAIN;
	}

	return 0;
}

static void gpon_cb_set_t3_preamble(void *hw_priv, u8 o3_t3, u8 o5_t3)
{
	struct xpon_priv *priv = hw_priv;
	u32 val;
	int ret;

	/*
	 * G_PLOu_PRMBL_TYPE3:
	 *   bit 24    ebl_en
	 *   bits 15:8 O5 extended T3 preamble
	 *   bits 7:0  O3/O4 extended T3 preamble
	 *
	 * The stock RTF8225VW SDK reads back 0x01003860 for O3/O4=96
	 * and O5=56.  BIT(16) writes a reserved field and leaves EBL off.
	 */
	val = BIT(24) | ((u32)o5_t3 << 8) | o3_t3;
	dev_dbg(priv->dev, "GPON T3 preamble: O3=%u O5=%u reg=%#08x\n", o3_t3,
		o5_t3, val);
	gpon_write(priv, GPON_PLOu_PRMBL_TYPE3, val);

	ret = airoha_xpon_phy_set_gpon_extended_preamble(priv->phy, o3_t3,
							 o5_t3);
	if (ret)
		dev_warn(priv->dev,
			 "failed to program GPON PHY extended preamble: %d\n",
			 ret);
}

static void gpon_cb_set_key_switch_time(void *hw_priv, u32 superframe)
{
	struct xpon_priv *priv = hw_priv;

	dev_info(priv->dev, "GPON AES key switch superframe=%u\n",
		 superframe & AES_KEY_SWITCH_CNT_MASK);
	gpon_write(priv, GPON_AES_CFG, superframe & AES_KEY_SWITCH_CNT_MASK);
}

static void gpon_cb_request_new_key(void *hw_priv)
{
	struct xpon_priv *priv = hw_priv;

	dev_info(priv->dev, "GPON generating a new AES key\n");
	get_random_bytes(priv->aes_key, 16);
	/* Load into shadow registers; switch time set later by Key_Switching_Time */
	gpon_load_aes_shadow(priv, priv->aes_key, 0);
	/* Inform PLOAM layer of the key so it can transmit Encryption_Key */
	ploam_set_aes_key(priv->ploam, priv->aes_key);
}

/*
 * BIP accounting.  The PHY counter is read-and-clear, so only these helpers
 * consume it: the link poll samples it about once a second in O5 and the BER
 * timer samples it again before reporting REI.  Call with bip_lock held.
 */
static int gpon_bip_sample_locked(struct xpon_priv *priv)
{
	u32 count;
	int ret;

	if (!priv->bip_active)
		return -EHOSTDOWN;

	ret = airoha_xpon_phy_take_gpon_bip(priv->phy, &count);
	priv->bip_next = jiffies + HZ;
	if (ret)
		return ret;

	/* The first read only clears what was counted while acquiring. */
	if (!priv->bip_valid) {
		priv->bip_valid = true;
		return 0;
	}

	priv->bip_last = count;
	priv->bip_total += count;
	priv->bip_session_total += count;
	priv->bip_pending += count;
	return 0;
}

static void gpon_bip_set_active(struct xpon_priv *priv, bool o5)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->bip_lock, flags);
	if (o5 && !priv->bip_active) {
		priv->bip_active = true;
		priv->bip_valid = false;
		priv->bip_session++;
		priv->bip_session_total = 0;
		priv->bip_pending = 0;
		priv->bip_last = 0;
		gpon_bip_sample_locked(priv);
	} else if (!o5) {
		priv->bip_active = false;
		priv->bip_valid = false;
	}
	spin_unlock_irqrestore(&priv->bip_lock, flags);
}

static void gpon_bip_poll(struct xpon_priv *priv)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->bip_lock, flags);
	if (priv->bip_active && time_after_eq(jiffies, priv->bip_next))
		gpon_bip_sample_locked(priv);
	spin_unlock_irqrestore(&priv->bip_lock, flags);
}

static ssize_t gpon_bip_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct xpon_priv *priv = dev_get_drvdata(dev);
	unsigned long flags;
	u64 total, session_total, pending;
	u32 session, last;
	bool active;

	if (!priv)
		return -ENODEV;

	spin_lock_irqsave(&priv->bip_lock, flags);
	active = priv->bip_active && priv->bip_valid;
	session = priv->bip_session;
	last = priv->bip_last;
	total = priv->bip_total;
	session_total = priv->bip_session_total;
	pending = priv->bip_pending;
	spin_unlock_irqrestore(&priv->bip_lock, flags);

	return sysfs_emit(
		buf,
		"active=%u session=%u total=%llu session_total=%llu last=%u pending_rei=%llu\n",
		active, session, total, session_total, last, pending);
}
static DEVICE_ATTR_RO(gpon_bip);

/*
 * Line-quality counters for diagnostics, one "name=value" per line.  The
 * MAC values are the raw GPON_DBG registers; the PHY ones are the latched
 * cumulative FEC/frame/LOF counters and are left out while the PHY is not
 * in GPON mode.
 */
static ssize_t gpon_counters_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct xpon_priv *priv = dev_get_drvdata(dev);
	struct airoha_xpon_phy_gpon_rx_counters c;
	unsigned long flags;
	ssize_t len;
	u64 bip;

	if (!priv)
		return -ENODEV;

	spin_lock_irqsave(&priv->bip_lock, flags);
	bip = priv->bip_total;
	spin_unlock_irqrestore(&priv->bip_lock, flags);

	len = sysfs_emit(buf,
			 "hec_corrected_1bit=%u\nhec_corrected_2bit=%u\nhec_uncorrectable=%u\n"
			 "rx_crc_errors=%u\nrx_gem=%u\nrx_gtc=%u\ntx_gem=%u\ntx_bursts=%u\n"
			 "bip_errors=%llu\n",
			 gpon_read(priv, GPON_DBG_GEM_HEC_ONE_ERR_CNT),
			 gpon_read(priv, GPON_DBG_GEM_HEC_TWO_ERR_CNT),
			 gpon_read(priv, GPON_DBG_GEM_HEC_UC_ERR_CNT),
			 gpon_read(priv, GPON_DBG_RX_CRC_ERR_CNT),
			 gpon_read(priv, GPON_DBG_RX_GEM_CNT),
			 gpon_read(priv, GPON_DBG_RX_GTC_CNT),
			 gpon_read(priv, GPON_DBG_TX_GEM_CNT),
			 gpon_read(priv, GPON_DBG_TX_BST_CNT),
			 bip);

	if (airoha_xpon_phy_get_gpon_rx_counters(priv->phy, &c))
		return len;

	return len + sysfs_emit_at(buf, len,
			"fec_corrected_bytes=%u\nfec_corrected_codewords=%u\n"
			"fec_uncorrectable_codewords=%u\nfec_codewords=%u\n"
			"fec_seconds=%u\nrx_frames=%llu\nlof=%u\n",
			c.fec_corrected_bytes, c.fec_corrected_codewords,
			c.fec_uncorrectable_codewords, c.fec_codewords,
			c.fec_seconds, c.frames, c.lof);
}
static DEVICE_ATTR_RO(gpon_counters);

static struct attribute *gpon_bip_attrs[] = {
	&dev_attr_gpon_bip.attr,
	&dev_attr_gpon_counters.attr,
	NULL
};

static const struct attribute_group gpon_bip_group = {
	.attrs = gpon_bip_attrs,
};

static void gpon_cb_set_ber_interval(void *hw_priv, u32 interval_ms)
{
	struct xpon_priv *priv = hw_priv;
	unsigned long flags;

	/* A new BER interval starts a new reporting window. */
	spin_lock_irqsave(&priv->bip_lock, flags);
	priv->bip_pending = 0;
	spin_unlock_irqrestore(&priv->bip_lock, flags);

	dev_info(priv->dev, "GPON BER reporting interval=%u ms\n", interval_ms);
	priv->ber_interval_ms = interval_ms;
	if (interval_ms && READ_ONCE(priv->mac_enabled) &&
	    ploam_get_state(priv->ploam) == GPON_O5_OPERATION)
		mod_timer(&priv->ber_timer,
			  jiffies + msecs_to_jiffies(interval_ms));
	else
		timer_delete(&priv->ber_timer);
}

static int gpon_cb_set_omci_gem(void *hw_priv, u16 gem_port_id, bool valid)
{
	struct xpon_priv *priv = hw_priv;
	u8 onu_id = ploam_get_onu_id(priv->ploam);
	u32 reg_val;
	int ret, tcont_ret;

	if (!valid) {
		gpon_write(priv, GPON_OMCI_ID, 0);
		airoha_gpon_omci_set_channel(&priv->omci, gem_port_id, false);

		ret = gpon_set_gem_port_hw(priv, gem_port_id, false, false);
		if (ret)
			dev_err(priv->dev,
				"failed to remove GPON OMCC GEM port %u: %d\n",
				gem_port_id, ret);
		tcont_ret = gpon_set_tcont_hw(priv, 0, 0, false);
		if (!ret)
			ret = tcont_ret;
		dev_info(priv->dev, "GPON OMCI GEM disabled: port=%u\n",
			 gem_port_id);
		return ret;
	}

	if (onu_id == GPON_PLOAM_ONU_UNASSIGNED) {
		dev_err(priv->dev,
			"cannot enable GPON OMCC GEM %u without an ONU-ID\n",
			gem_port_id);
		return -EINVAL;
	}

	ret = gpon_set_tcont_hw(priv, 0, onu_id, true);
	if (ret) {
		dev_err(priv->dev, "failed to configure GPON OMCC T-CONT: %d\n",
			ret);
		return ret;
	}

	ret = gpon_set_gem_port_hw(priv, gem_port_id, true, false);
	if (ret) {
		dev_err(priv->dev,
			"failed to configure GPON OMCC GEM port %u: %d\n",
			gem_port_id, ret);
		gpon_set_tcont_hw(priv, 0, 0, false);
		return ret;
	}

	reg_val = OMCI_PORT_VLD | (gem_port_id & OMCI_GPID_MASK);
	gpon_write(priv, GPON_OMCI_ID, reg_val);
	if ((gpon_read(priv, GPON_OMCI_ID) &
	     (OMCI_PORT_VLD | OMCI_GPID_MASK)) != reg_val) {
		dev_err(priv->dev,
			"failed to enable GPON OMCC register for GEM port %u\n",
			gem_port_id);
		gpon_set_gem_port_hw(priv, gem_port_id, false, false);
		gpon_set_tcont_hw(priv, 0, 0, false);
		return -EIO;
	}

	airoha_gpon_omci_set_channel(&priv->omci, gem_port_id, true);
	dev_dbg(priv->dev,
		"GPON OMCC datapath enabled: onu-id=%u tcont=0 gem=%u reg=%#08x\n",
		onu_id, gem_port_id, reg_val);
	dev_dbg(priv->dev,
		"GPON OMCC readback: omci=%#010x gem-status=%#010x tcont0-1=%#010x\n",
		gpon_read(priv, GPON_OMCI_ID),
		gpon_read(priv, GPON_GEM_PORT_STS),
		gpon_read(priv, GPON_TCONT_ID_0_1));
	airoha_eth_xpon_dump_oam_rx_state(priv->gdm_dev);

	return 0;
}

static void gpon_cb_set_gem_encryption(void *hw_priv, u16 port_id,
				       u8 encrypt_mode)
{
	struct xpon_priv *priv = hw_priv;
	int ret;

	/*
	 * The OMCC is never encrypted in GPON (G.984.3 12.2), but this
	 * Nokia/ALCL OLT announces encrypt=3 for GEM 0 as well as for the
	 * service ports. Honouring that on GEM 0 decrypts a plaintext OMCC and
	 * every OMCI frame fails, so the ONU never answers and the OLT
	 * deactivates it. Exempt GEM 0 and take the OLT at its word everywhere
	 * else: with the port left in the clear the service ports deliver
	 * high-entropy frames with random MACs and nonsense ethertypes, which
	 * is ciphertext handed up undecrypted.
	 */
	if (port_id && encrypt_mode == 3)
		__set_bit(port_id, priv->encrypted_gems);
	else
		__clear_bit(port_id, priv->encrypted_gems);
	ret = gpon_set_gem_port_hw(priv, port_id, true,
				   test_bit(port_id, priv->encrypted_gems));
	if (ret)
		dev_err(priv->dev,
			"failed to update GEM port %u encryption: %d\n",
			port_id, ret);
	else
		dev_info(priv->dev,
			 "GPON GEM encryption update: port=%u mode=%u\n",
			 port_id, encrypt_mode);
}

static void gpon_cb_set_alloc_id(void *hw_priv, u16 alloc_id, bool allocate)
{
	struct xpon_priv *priv = hw_priv;
	int ret;

	dev_info(priv->dev, "GPON Alloc-ID %s: %u\n",
		 allocate ? "assign" : "remove", alloc_id);
	ret = gpon_set_alloc_id_hw(priv, alloc_id, allocate);
	if (ret)
		dev_err(priv->dev, "failed to %s Alloc-ID %u: %d\n",
			allocate ? "assign" : "remove", alloc_id, ret);
	else
		airoha_gpon_omci_reconcile_services(&priv->omci);
}

int airoha_gpon_omci_hw_set_olt_profile(
	void *hw_priv, const struct omci_olt_profile_state *state)
{
	struct xpon_priv *priv = hw_priv;

	if (!state || state->effective == OMCI_OLT_PROFILE_UNSPEC ||
	    state->effective == OMCI_OLT_PROFILE_AUTO)
		return -EINVAL;

	mutex_lock(&priv->omci_profile_lock);
	priv->omci_profile = *state;
	mutex_unlock(&priv->omci_profile_lock);

	dev_info(
		priv->dev,
		"OMCI OLT profile applied: configured=%s effective=%s forced=%s quirks=%#x\n",
		omci_olt_profile_name(state->configured),
		omci_olt_profile_name(state->effective),
		omci_olt_profile_name(state->forced), state->quirks);
	dev_info(priv->dev, "OMCI OLT identity: vendor=%s equipment=%s\n",
		 state->olt.vendor_id_valid ? state->olt.vendor_id : "unknown",
		 state->olt.equipment_id_valid ? state->olt.equipment_id :
						 "unknown");

	return 0;
}

void airoha_gpon_omci_hw_set_operational(void *hw_priv, bool operational)
{
	struct xpon_priv *priv = hw_priv;

	mutex_lock(&priv->link_state_lock);
	priv->omci_operational = operational;
	mutex_unlock(&priv->link_state_lock);

	gpon_refresh_netdev_link(priv, false);
}

static bool airoha_gpon_config_requires_restart(u16 key)
{
	switch (key) {
	/*
	 * Not a live policy toggle: disabling the agent takes the service
	 * down, and once enabled again it only becomes operational when the
	 * OLT next sends a request. An OLT that has already provisioned the
	 * ONU sends none, so the link would stay down until a reboot.
	 */
	case OMCI_CONFIG_AGENT_ENABLED:
	case OMCI_CONFIG_SERIAL_NUMBER:
	case OMCI_CONFIG_VENDOR_ID:
	case OMCI_CONFIG_VERSION:
	case OMCI_CONFIG_EQUIPMENT_ID:
	case OMCI_CONFIG_PASSWORD:
	case OMCI_CONFIG_TRAFFIC_MGMT_OPTION:
	case OMCI_CONFIG_ONU_TYPE:
	case OMCI_CONFIG_UNI_COUNT:
	case OMCI_CONFIG_AGENT_FAKE_OMCI:
	case OMCI_CONFIG_OLT_PROFILE:
	case OMCI_CONFIG_OLT_PROFILE_FORCE:
	case OMCI_CONFIG_OMCC_VERSION:
	case OMCI_CONFIG_HARDWARE_VERSION:
	case OMCI_CONFIG_SOFTWARE_VERSION_0:
	case OMCI_CONFIG_SOFTWARE_VERSION_1:
		return true;
	default:
		return false;
	}
}

void airoha_gpon_omci_hw_config_changed(void *hw_priv, u16 key,
					const struct omci_identity *identity)
{
	struct xpon_priv *priv = hw_priv;

	if (!identity)
		return;

	/*
	 * A complete provider/profile apply changes both PLOAM activation data
	 * and the OMCI view exposed after O5. Restart for those session-defining
	 * values, but keep live agent policy toggles such as permissive mode and
	 * dying-gasp handling from tearing down an operational service.
	 *
	 * net/omci writes a profile one key at a time. Delay the work briefly so
	 * serial number, password, profile and managed-entity identity are all
	 * committed before the MAC and digital PHY are reset once.
	 */
	if (!airoha_gpon_config_requires_restart(key)) {
		dev_dbg(priv->dev,
			"OMCI configuration changed (key %u), GPON restart not required\n",
			key);
		return;
	}

	mutex_lock(&priv->omci_config_lock);
	priv->pending_identity = *identity;
	priv->config_restart_key = key;
	priv->config_restart_pending = true;
	mutex_unlock(&priv->omci_config_lock);

	dev_info(
		priv->dev,
		"GPON session configuration changed (OMCI key %u), scheduling full restart\n",
		key);
	mod_delayed_work(priv->fsm_wq, &priv->restart_work,
			 msecs_to_jiffies(GPON_CONFIG_RESTART_DEBOUNCE_MS));
}

int airoha_gpon_omci_hw_get_ani_topology(void *hw_priv,
					 struct omci_ani_topology *topology)
{
	struct xpon_priv *priv = hw_priv;

	if (!topology)
		return -EINVAL;

	*topology = (struct omci_ani_topology){
		.tcont_base = 0x8000,
		.scheduler_base = 0x8000,
		.queue_base = 0x8000,
		.maximum_queue_size = 0xffff,
		.allocated_queue_size = 4,
		.tcont_count = GPON_MAX_TCONT - 1,
		.queues_per_tcont = AIROHA_NUM_QOS_QUEUES,
		.queue_config_option = 1,
		.scheduler_policy = 1,
	};

	dev_dbg(priv->dev,
		"OMCI ANI topology: %u T-CONTs, %u queues per T-CONT\n",
		topology->tcont_count, topology->queues_per_tcont);

	return 0;
}

int airoha_gpon_omci_hw_set_tcont(void *hw_priv, u16 entity_id, u16 alloc_id,
				  bool valid)
{
	struct xpon_priv *priv = hw_priv;
	unsigned int channel = 0;
	int ret;

	ret = gpon_set_omci_tcont_hw(priv, entity_id, alloc_id, valid,
				     &channel);
	if (ret) {
		dev_err(priv->dev,
			"failed to configure OMCI T-CONT %#x alloc-id %u: %d\n",
			entity_id, alloc_id, ret);
	} else if (valid) {
		dev_info(priv->dev,
			 "OMCI T-CONT %#x enabled alloc-id %u channel %u\n",
			 entity_id, alloc_id, channel);
	} else {
		dev_info(priv->dev, "OMCI T-CONT %#x disabled channel %u\n",
			 entity_id, channel);
	}
	return ret;
}

int airoha_gpon_omci_hw_set_gem_port(void *hw_priv, u16 entity_id,
				     u16 gem_port_id, u16 tcont_entity_id,
				     u8 direction, bool valid, bool encrypted)
{
	struct xpon_priv *priv = hw_priv;
	int ret;

	/*
	 * The OLT may announce encryption with Encrypted_Port-ID before OMCI
	 * creates the GEM port, as Nokia/ALCL OLTs do. Keep it when OMCI then
	 * writes the port, as the vendor stack does, or the port is left
	 * passing ciphertext.
	 */
	if (gem_port_id < GPON_MAX_GEM_ID &&
	    test_bit(gem_port_id, priv->encrypted_gems))
		encrypted = true;
	ret = gpon_set_gem_port_hw(priv, gem_port_id, valid, encrypted);
	if (ret)
		return ret;

	gpon_refresh_netdev_link(priv, false);
	dev_info(priv->dev,
		 "OMCI GEM port %u %s (ME %#x T-CONT %#x direction %u)\n",
		 gem_port_id, valid ? "enabled" : "disabled", entity_id,
		 tcont_entity_id, direction);
	return 0;
}

int airoha_gpon_omci_hw_validate_services(void *hw_priv,
					  const struct omci_service_config *services,
					  size_t count)
{
	struct xpon_priv *priv = hw_priv;
	struct airoha_xpon_service_cfg *configs;
	u16 schedulers[GPON_MAX_TCONT - 1];
	bool by_alloc[GPON_MAX_TCONT - 1];
	unsigned int nschedulers = 0, channel;
	size_t i;
	int ret = 0;

	configs = kvmalloc_array(count, sizeof(*configs), GFP_KERNEL);
	if (!configs && count)
		return -ENOMEM;
	for (i = 0; i < count; i++) {
		const struct omci_service_config *service = &services[i];
		bool alloc;
		u16 scheduler;

		/* ME 78 tag rule: classification only, no GEM or T-CONT. */
		if (service->tag_untagged) {
			configs[i] = (struct airoha_xpon_service_cfg) {
				.cookie = service->cookie,
				.tag_tci = service->tag_tci,
				.tag_untagged = true,
				.strip_downstream = service->strip_downstream,
			};
			continue;
		}

		alloc = service->alloc_id && service->alloc_id != 0xffff;
		scheduler = alloc ? service->alloc_id : service->tcont_entity_id;

		if (service->multicast || service->vlan_treatment_valid ||
		    service->direction == OMCI_GEM_PORT_DIRECTION_ANI_TO_UNI) {
			ret = -EOPNOTSUPP;
			goto out;
		}
		/* Only scheduler equality matters for counting distinct rules. */
		for (channel = 0; channel < nschedulers; channel++)
			if (schedulers[channel] == scheduler &&
			    by_alloc[channel] == alloc)
				break;
		if (channel == nschedulers) {
			if (nschedulers == ARRAY_SIZE(schedulers)) {
				dev_warn(priv->dev,
					 "GPON service preflight exceeds %zu data T-CONTs\n",
					 ARRAY_SIZE(schedulers));
				ret = -ENOSPC;
				goto out;
			}
			schedulers[nschedulers] = scheduler;
			by_alloc[nschedulers++] = alloc;
		}
		configs[i] = (struct airoha_xpon_service_cfg){
			.cookie = service->cookie,
			.gem_port_id = service->gem_port_id,
			.vlan_id = service->vlan_id,
			.tcont = channel + 1,
			.queue = service->queue,
			.pcp = service->pcp,
			.vlan_valid = service->vlan_valid,
			.pcp_valid = service->pcp_valid,
			.default_service = service->default_service,
		};
	}
	ret = airoha_eth_xpon_check_services(priv->gdm_dev, configs, count);
out:
	kvfree(configs);
	return ret;
}

int airoha_gpon_omci_hw_replace_service(
	void *hw_priv, const struct omci_service_config *service)
{
	struct xpon_priv *priv = hw_priv;
	struct airoha_xpon_service_cfg cfg;
	unsigned int tcont_index;
	struct xpon_endpoint_config endpoint = {};
	bool sfu = xpon_device_onu_type(priv->xpon) == XPON_ONU_SFU;
	int ret;

	/* ME 78 tag rule: classification only, no GEM or T-CONT of its own. */
	if (service && service->tag_untagged) {
		cfg = (struct airoha_xpon_service_cfg) {
			.cookie = service->cookie,
			.tag_tci = service->tag_tci,
			.tag_untagged = true,
			.strip_downstream = service->strip_downstream,
		};
		dev_dbg(priv->dev,
			"OMCI ME 78 rule %#x: UNI %#x tag untagged upstream with TCI %#x%s\n",
			service->cookie, service->uni_entity_id,
			service->tag_tci,
			service->strip_downstream ? ", strip downstream" : "");
		return airoha_eth_xpon_add_service(priv->gdm_dev, &cfg);
	}

	if (!service || service->multicast || service->vlan_treatment_valid ||
	    service->direction == OMCI_GEM_PORT_DIRECTION_ANI_TO_UNI)
		return -EOPNOTSUPP;

	cfg = (struct airoha_xpon_service_cfg){
		.cookie = service->cookie,
		.gem_port_id = service->gem_port_id,
		.vlan_id = service->vlan_id,
		.queue = service->queue,
		.pcp = service->pcp,
		.vlan_valid = service->vlan_valid,
		.pcp_valid = service->pcp_valid,
		.default_service = service->default_service,
	};
	/*
	 * Resolve the T-CONT strictly by the OLT-granted Alloc-ID -- it is the
	 * ground truth the OLT schedules the upstream on.  Do NOT fall back to the
	 * T-CONT entity when a valid Alloc-ID is present: the nokia-alcl profile
	 * seeds T-CONT 0x8000/0x8001 with placeholder Alloc-ID 256/257 that claim HW
	 * channels 1/2, so entity 0x8000 can resolve -- via the cleared-map
	 * positional fallback (entity-0x8000)+1, or a stale early binding -- to the
	 * SEED channel (Alloc-ID 256) instead of the real Alloc-ID 307.  GEM 247
	 * would then queue upstream on a channel the OLT never grants and no PADO
	 * comes back.  Binding by Alloc-ID (finding it, or programming it if a GPON
	 * restart cleared the map) makes the channel deterministic regardless of the
	 * order the seed and real services are applied in.
	 */
	if (service->alloc_id && service->alloc_id != 0xffff) {
		unsigned int channel;
		int idx;

		mutex_lock(&priv->tcont_lock);
		idx = gpon_find_tcont_alloc_locked(priv, service->alloc_id);
		mutex_unlock(&priv->tcont_lock);
		if (idx >= 0) {
			tcont_index = idx;
			ret = 0;
		} else {
			ret = gpon_set_omci_tcont_hw(priv,
						     service->tcont_entity_id,
						     service->alloc_id, true,
						     &channel);
			if (!ret)
				tcont_index = channel;
		}
	} else {
		ret = gpon_tcont_entity_to_index(priv, service->tcont_entity_id,
						 &tcont_index);
	}
	if (ret) {
		if (ret == -ENOSPC)
			dev_warn(priv->dev,
				 "GPON T-CONT channels exhausted: entity %#x Alloc-ID %u GEM %u\n",
				 service->tcont_entity_id, service->alloc_id,
				 service->gem_port_id);
		return ret;
	}
	cfg.tcont = tcont_index;

	ret = airoha_eth_xpon_add_service(priv->gdm_dev, &cfg);
	if (ret)
		return ret;
	if (sfu) {
		endpoint = (struct xpon_endpoint_config){
			.id = BIT(31) | (service->gem_port_id + 1),
			.type = XPON_ENDPOINT_GEM,
			.wire_id = service->gem_port_id,
			.scheduler_id = service->alloc_id,
			.channel = cfg.tcont,
			.queue = cfg.queue,
			.enabled = true,
		};
		/* OMCI callbacks can run below RTNL during interface teardown.
		 * Queue a copied desired binding; never acquire RTNL here.
		 */
		ret = xpon_endpoint_queue(priv->xpon, &endpoint, false);
		if (ret)
			return ret;
	}

	mutex_lock(&priv->link_state_lock);
	__set_bit(service->gem_port_id, priv->service_gems);
	mutex_unlock(&priv->link_state_lock);
	gpon_refresh_netdev_link(priv, false);
	dev_dbg(priv->dev,
		"OMCI service %#x: UNI %#x GEM %u T-CONT %#x channel %u queue %u VLAN %s%u PCP %s%u ANI %s%#x\n",
		service->cookie, service->uni_entity_id, service->gem_port_id,
		service->tcont_entity_id, cfg.tcont, service->queue,
		service->vlan_valid ? "" : "any/", service->vlan_id,
		service->pcp_valid ? "" : "any/", service->pcp,
		service->multicast_ani_valid ? "" : "none/",
		service->multicast_ani_entity_id);

	return 0;
}

int airoha_gpon_omci_hw_delete_service(void *hw_priv, u32 cookie)
{
	struct xpon_priv *priv = hw_priv;
	u16 gem_port_id;

	if (!airoha_eth_xpon_del_service(priv->gdm_dev, cookie, &gem_port_id))
		return -ENOENT;

	if (gem_port_id < GPON_MAX_GEM_ID &&
	    !airoha_eth_xpon_has_gem_service(priv->gdm_dev, gem_port_id)) {
		mutex_lock(&priv->link_state_lock);
		__clear_bit(gem_port_id, priv->service_gems);
		mutex_unlock(&priv->link_state_lock);
		if (xpon_device_onu_type(priv->xpon) == XPON_ONU_SFU) {
			struct xpon_endpoint_config endpoint = {
				.id = BIT(31) | (gem_port_id + 1),
			};

			xpon_endpoint_queue(priv->xpon, &endpoint, true);
		}
	}
	gpon_refresh_netdev_link(priv, false);

	return 0;
}

int airoha_gpon_omci_hw_set_uni(void *hw_priv, u16 entity_id, bool enable)
{
	struct xpon_priv *priv = hw_priv;

	dev_dbg(priv->dev, "OMCI UNI port %#x requested %s\n", entity_id,
		enable ? "enabled" : "disabled");

	if (xpon_device_onu_type(priv->xpon) != XPON_ONU_SFU)
		return 0;
	if ((entity_id >> 8) != 1)
		return -EOPNOTSUPP;
	return xpon_uni_set_admin(priv->xpon, entity_id & 0xff, enable);
}

static int
airoha_xpon_get_optical_telemetry(struct xpon_priv *priv,
				  struct omci_telemetry *telemetry)
{
	struct optical_frontend_telemetry optical = {};
	struct optical_frontend *frontend;
	int ret;

	frontend = airoha_xpon_get_frontend(priv);
	if (!frontend)
		return telemetry->valid ? 0 : -ENODATA;

	ret = optical_frontend_get_telemetry(frontend, &optical);
	optical_frontend_put(frontend);
	if (ret)
		return telemetry->valid ? 0 : ret;

	if (optical.valid & OPTICAL_FRONTEND_TELEMETRY_F_TEMPERATURE) {
		telemetry->bosa_temperature_mc = optical.temperature_mc;
		telemetry->valid |= OMCI_TELEMETRY_F_BOSA_TEMPERATURE;
	}
	if (optical.valid & OPTICAL_FRONTEND_TELEMETRY_F_VOLTAGE) {
		telemetry->bosa_voltage_uv = optical.voltage_uv;
		telemetry->valid |= OMCI_TELEMETRY_F_BOSA_VOLTAGE;
	}
	if (optical.valid & OPTICAL_FRONTEND_TELEMETRY_F_BIAS) {
		telemetry->bosa_bias_ua = optical.bias_ua;
		telemetry->valid |= OMCI_TELEMETRY_F_BOSA_BIAS;
	}
	if (optical.valid & OPTICAL_FRONTEND_TELEMETRY_F_TX_POWER) {
		telemetry->bosa_tx_power_nw = optical.tx_power_nw;
		telemetry->valid |= OMCI_TELEMETRY_F_BOSA_TX_POWER;
	}
	if (optical.valid & OPTICAL_FRONTEND_TELEMETRY_F_RX_POWER) {
		telemetry->bosa_rx_power_nw = optical.rx_power_nw;
		telemetry->valid |= OMCI_TELEMETRY_F_BOSA_RX_POWER;
	}
	if (optical.valid & OPTICAL_FRONTEND_TELEMETRY_F_ALARMS) {
		telemetry->bosa_alarms = optical.alarms;
		telemetry->valid |= OMCI_TELEMETRY_F_BOSA_ALARMS;
	}

	return 0;
}

int airoha_gpon_omci_hw_get_telemetry(void *hw_priv,
				      struct omci_telemetry *telemetry)
{
	struct xpon_priv *priv = hw_priv;
	bool downstream_fec, upstream_fec;
	int ret;

	if (!telemetry)
		return -EINVAL;

	memset(telemetry, 0, sizeof(*telemetry));
	ret = airoha_xpon_phy_get_gpon_fec_status(priv->phy,
						  &downstream_fec,
						  &upstream_fec);
	if (!ret) {
		telemetry->downstream_fec = downstream_fec ?
			OMCI_FEC_STATUS_UP : OMCI_FEC_STATUS_DOWN;
		telemetry->upstream_fec = upstream_fec ?
			OMCI_FEC_STATUS_UP : OMCI_FEC_STATUS_DOWN;
		telemetry->valid |= OMCI_TELEMETRY_F_FEC_DOWNSTREAM |
				    OMCI_TELEMETRY_F_FEC_UPSTREAM;
	}

	return airoha_xpon_get_optical_telemetry(priv, telemetry);
}

/* Forward declaration needed by gpon_disable */
static void gpon_disable(struct xpon_priv *priv);

static void gpon_cb_state_changed(void *hw_priv, enum gpon_state state)
{
	struct xpon_priv *priv = hw_priv;
	enum airoha_xpon_phy_gpon_oper_state phy_state;
	bool update_phy_state = true;
	int ret;

	/*
	 * Mirror the vendor PHY state sequencing before updating the MAC
	 * activation state: disabled in O2, ranging formatter in O3/O4 and
	 * operational formatter in O5.
	 */
	switch (state) {
	case GPON_O2_STANDBY:
		phy_state = AIROHA_XPON_PHY_GPON_OPER_DISABLED;
		break;
	case GPON_O3_SERIAL_NUMBER:
	case GPON_O4_RANGING:
		phy_state = AIROHA_XPON_PHY_GPON_OPER_RANGING;
		break;
	case GPON_O5_OPERATION:
		phy_state = AIROHA_XPON_PHY_GPON_OPER_OPERATION;
		break;
	default:
		update_phy_state = false;
		break;
	}

	if (update_phy_state) {
		ret = airoha_xpon_phy_set_gpon_oper_state(priv->phy, phy_state);
		if (ret)
			dev_warn(
				priv->dev,
				"failed to update GPON PHY operational state: %d\n",
				ret);
	}

	/* Keep the hardware activation state in sync with the PLOAM FSM. */
	gpon_write(priv, GPON_ACTIVATION_ST, state & 0x7);
	gpon_bip_set_active(priv, state == GPON_O5_OPERATION);
	dev_info(priv->dev, "GPON state -> %s (%u), activation_reg=%#08x\n",
		 gpon_state_name(state), state,
		 gpon_read(priv, GPON_ACTIVATION_ST));
	airoha_gpon_omci_set_state(&priv->omci, state);
	if (priv->xpon) {
		enum xpon_registration_state registration;

		switch (state) {
		case GPON_O1_INITIAL:
		case GPON_O7_EMERGENCY_STOP:
			registration = XPON_REGISTRATION_DOWN;
			break;
		case GPON_O2_STANDBY:
			registration = XPON_REGISTRATION_DISCOVERY;
			break;
		case GPON_O3_SERIAL_NUMBER:
		case GPON_O4_RANGING:
		case GPON_O6_POPUP:
			registration = XPON_REGISTRATION_REGISTERING;
			break;
		case GPON_O5_OPERATION:
			registration = XPON_REGISTRATION_OPERATIONAL;
			break;
		default:
			registration = XPON_REGISTRATION_DOWN;
			break;
		}
		xpon_device_report_registration(priv->xpon, registration);
	}

	mutex_lock(&priv->link_state_lock);
	WRITE_ONCE(priv->gpon_o5, state == GPON_O5_OPERATION);
	mutex_unlock(&priv->link_state_lock);
	if (state == GPON_O1_INITIAL || state == GPON_O2_STANDBY ||
	    state == GPON_O7_EMERGENCY_STOP)
		airoha_xpon_tod_stop(priv);
	gpon_refresh_netdev_link(priv, false);

	if (state != GPON_O5_OPERATION)
		timer_delete(&priv->ber_timer);

	switch (state) {
	case GPON_O2_STANDBY:
		ret = airoha_xpon_tx_enable(priv, false);
		if (ret)
			dev_warn(priv->dev, "failed to gate GPON TX in O2: %d\n", ret);
		/*
		 * Match the stock SDK for this generation: 0x058b is the
		 * reset/O1 value, and activation starts from O2 with the
		 * generation's own response time.
		 */
		gpon_write(priv, GPON_RSP_TIME,
			   priv->match_data->gpon_rsp_time_activation);
		dev_dbg(priv->dev, "GPON O2 activation response time=%#06x\n",
			gpon_read(priv, GPON_RSP_TIME));
		/*
		 * A stale bit delay from the previous session would offset the
		 * serial-number burst of the next ranging cycle.
		 */
		priv->byte_delay = 0;
		priv->bit_delay = 0;
		gpon_set_bit_delay(priv, 0);
		cancel_delayed_work(&priv->to1_work);
		cancel_delayed_work(&priv->to2_work);
		break;
	case GPON_O3_SERIAL_NUMBER:
	case GPON_O4_RANGING:
		/* Start / restart TO1 timer */
		mod_delayed_work(priv->fsm_wq, &priv->to1_work,
				 msecs_to_jiffies(GPON_TO1_MS));
		break;
	case GPON_O5_OPERATION:
		if (priv->match_data->gpon_has_del_rx_stop)
			gpon_clear_bits(priv, GPON_MBI_MPI_STOP, DEL_RX_STOP);
		/* Cancel TO1 and start periodic BER reporting only in O5. */
		cancel_delayed_work(&priv->to1_work);
		if (priv->ber_interval_ms)
			mod_timer(&priv->ber_timer,
				  jiffies + msecs_to_jiffies(
						    priv->ber_interval_ms));
		priv->to1_failures = 0;
		dev_info(priv->dev, "GPON O5: operational, ONU-ID=%u\n",
			 ploam_get_onu_id(priv->ploam));
		break;
	case GPON_O6_POPUP:
		/* Cancel TO1, start TO2 */
		cancel_delayed_work(&priv->to1_work);
		mod_delayed_work(priv->fsm_wq, &priv->to2_work,
				 msecs_to_jiffies(GPON_TO2_MS));
		break;
	case GPON_O7_EMERGENCY_STOP:
		cancel_delayed_work(&priv->to1_work);
		cancel_delayed_work(&priv->to2_work);
		/*
		 * G.984.3: an ONU in emergency stop must not transmit. The
		 * transmitter was released at Upstream_Overhead,
		 * so gate it here until Disable_Serial_Number
		 * enables the ONU again.
		 */
		ret = airoha_xpon_tx_enable(priv, false);
		if (ret)
			dev_warn(
				priv->dev,
				"failed to disable optical transmitter in GPON O7: %d\n",
				ret);
		/*
		 * Drop the ONU-ID, as the TO1 return to O2 does: the next
		 * activation gets a new one from the OLT.
		 */
		gpon_write(priv, GPON_ONU_ID, GPON_PLOAM_ONU_UNASSIGNED);
		break;
	case GPON_O1_INITIAL:
		cancel_delayed_work(&priv->to1_work);
		cancel_delayed_work(&priv->to2_work);
		break;
	default:
		break;
	}
}

static void gpon_cb_deactivate(void *hw_priv)
{
	struct xpon_priv *priv = hw_priv;

	/*
	 * The callback runs while the ordered IRQ worker is processing the
	 * downstream FIFO. Defer the stop/restart sequence until that worker
	 * has returned; gpon_disable() may cancel work and power down the PHY.
	 */
	if (READ_ONCE(priv->started) && READ_ONCE(priv->optical_active))
		mod_delayed_work(priv->fsm_wq, &priv->restart_work, 0);
}

static const struct ploam_ops gpon_ploam_ops = {
	.send_upstream = gpon_cb_send_upstream,
	.set_onu_id = gpon_cb_set_onu_id,
	.set_eqd_o4 = gpon_cb_set_eqd_o4,
	.adjust_eqd_o5 = gpon_cb_adjust_eqd_o5,
	.enable_us_fec = gpon_cb_enable_us_fec,
	.set_overhead = gpon_cb_set_overhead,
	.set_t3_preamble = gpon_cb_set_t3_preamble,
	.set_key_switch_time = gpon_cb_set_key_switch_time,
	.request_new_key = gpon_cb_request_new_key,
	.set_ber_interval = gpon_cb_set_ber_interval,
	.set_omci_gem = gpon_cb_set_omci_gem,
	.set_gem_encryption = gpon_cb_set_gem_encryption,
	.set_alloc_id = gpon_cb_set_alloc_id,
	.state_changed = gpon_cb_state_changed,
	.deactivate = gpon_cb_deactivate,
};

/* -----------------------------------------------------------------------
 * Enable / disable
 * -------------------------------------------------------------------- */

static int gpon_enable(struct xpon_priv *priv)
{
	u32 fifo_depth, irq_mask, known, pending, unknown, wan_conf;
	int ret;

	if (READ_ONCE(priv->mac_enabled))
		return 0;

	if (!READ_ONCE(priv->started) || !READ_ONCE(priv->optical_active))
		return -ENETDOWN;

	ret = airoha_xpon_tx_enable(priv, false);
	if (ret)
		return ret;

	dev_info(priv->dev, "starting GPON MAC from state %s\n",
		 gpon_state_name(ploam_get_state(priv->ploam)));

	/*
	 * EN7523 starts each GPON session from a MAC reset.  The EN7521 SDK
	 * initial-enable path instead calls gponDevResetCtrl(XPON_DISABLE),
	 * which releases MBI without asserting RST_CTRL1[31].  A real gen1
	 * recovery reset also stops MBI before asserting that bit, so do not
	 * issue a bare reset here on EN751221.
	 */
	if (priv->match_data->gpon_reset_on_start) {
		ret = airoha_xpon_reset_mac(priv);
		if (ret)
			goto err_disable_frontend;
	}

	/*
	 * Vendor EN7528 prepare_gpon() selects the shared WAN MAC mux before
	 * configuring/starting the xPON PHY.  Keep this ordering explicit: the
	 * mux may feed signals that are sampled while the PHY enters GPON mode,
	 * including the dedicated XPON_MAC_INTR path.
	 */
	ret = airoha_xpon_select_wan(priv->scu, priv->match_data,
				     XPON_MODE_GPON);
	if (ret) {
		dev_err(priv->dev,
			"failed to select GPON WAN mode before PHY start: %d\n",
			ret);
		goto err_disable_frontend;
	}

	ret = regmap_read(priv->scu, XPON_SCU_WAN_CONF, &wan_conf);
	if (ret)
		dev_warn(priv->dev,
			 "failed to read WAN_CONF before PHY start: %d\n", ret);
	else
		dev_info(
			priv->dev,
			"WAN_CONF after GPON select, before PHY start: %#010x\n",
			wan_conf);

	ret = airoha_xpon_phy_start(priv->dev, priv->phy, XPON_MODE_GPON,
				    &priv->phy_initialized, &priv->phy_powered);
	if (ret)
		goto err_disable_frontend;

	/* RX synchronization must not implicitly authorize an upstream burst. */
	ret = airoha_xpon_tx_enable(priv, false);
	if (ret)
		goto err_stop_phy;

	if (priv->match_data->gpon_rearm_tx_on_overhead &&
	    priv->match_data->gpon_runtime_tgen) {
		/* Keep TX_DISABLE asserted during the late TGEN calibration. */
		ret = airoha_xpon_tx_timing_calibrate(priv);
		if (ret)
			goto err_stop_phy;
	}

	ret = gpon_prepare_hardware(priv);
	if (ret) {
		dev_err(priv->dev, "failed to prepare GPON hardware: %d\n",
			ret);
		goto err_stop_phy;
	}

	ret = gpon_dev_init(priv);
	if (ret) {
		gpon_set_fe_datapath(priv, false);
		dev_err(priv->dev, "GPON hardware init failed: %d\n", ret);
		goto err_stop_phy;
	}

	gpon_set_serial_number_regs(priv);
	gpon_load_aes_shadow(priv, priv->aes_key, 0);

	/*
	 * Inspect events accumulated while the digital PHY was locking. Known
	 * activation bits help distinguish CDR lock from valid GPON framing.
	 * Error-only interrupts remain masked because the EN7523 can assert
	 * them continuously while GEM delineation is being acquired; counters
	 * remain available through the diagnostic paths.
	 */
	irq_mask = priv->match_data->gpon_irq_mask ?: GPON_INT_DEFAULT_MASK;
	known = irq_mask;
	if (priv->dying_gasp_irq >= 0)
		irq_mask &= ~INT_DYING_GASP;

	pending = gpon_read(priv, GPON_INT_STATUS);
	unknown = pending & ~known;
	known &= pending;
	fifo_depth = gpon_read(priv, GPON_PLOAMd_FIFO_STS) &
		     PLOAMd_FIFO_USED_MASK;
	if (pending || fifo_depth)
		dev_dbg(priv->dev,
			"GPON events before IRQ enable: raw=%#08x known=%#08x unknown=%#08x fifo=%u activation=%#08x\n",
			pending, known, unknown, fifo_depth,
			gpon_read(priv, GPON_ACTIVATION_ST));

	/*
	 * Enter O2 before unmasking the MAC interrupt source. Any PLOAM queued
	 * in hardware is then processed against a fully initialized FSM.
	 */
	atomic_set(&priv->pending_irqs, 0);
	gpon_ploam_rx_queue_reset(priv);
	WRITE_ONCE(priv->mac_enabled, true);

	/* The external TX interlock remains asserted until O3 is authorized. */
	ploam_start(priv->ploam);
	WRITE_ONCE(priv->phy_link_known, false);
	mod_delayed_work(priv->fsm_wq, &priv->phy_link_work, 0);

	/* Vendor gpon_INT_init() clears W1C status before unmasking the MAC. */
	gpon_write(priv, GPON_INT_STATUS, ~0U);
	gpon_write(priv, GPON_INT_ENABLE, irq_mask);

	dev_dbg(priv->dev,
		"enabling GPON interrupts on IRQ %d with mask=%#08x status=%#08x\n",
		priv->mac_irq, gpon_read(priv, GPON_INT_ENABLE),
		gpon_read(priv, GPON_INT_STATUS));

	dev_dbg(priv->dev,
		"GPON MAC started: state=%s mbi=%#08x int_enable=%#08x\n",
		gpon_state_name(ploam_get_state(priv->ploam)),
		gpon_read(priv, GPON_MBI_MPI_STOP),
		gpon_read(priv, GPON_INT_ENABLE));

	return 0;

err_stop_phy:
	airoha_xpon_tx_enable(priv, false);
	airoha_xpon_phy_stop(priv->dev, priv->phy, XPON_MODE_GPON,
			     &priv->phy_initialized, &priv->phy_powered);
	return ret;
err_disable_frontend:
	airoha_xpon_tx_enable(priv, false);
	return ret;
}

static void gpon_disable(struct xpon_priv *priv)
{
	bool mac_enabled = READ_ONCE(priv->mac_enabled);
	bool phy_active = priv->phy_initialized || priv->phy_powered;
	bool omci_reset = false;
	int ret;

	airoha_xpon_tx_enable(priv, false);

	if (!mac_enabled && !phy_active)
		goto reset_session;

	dev_dbg(priv->dev,
		"stopping GPON MAC: state=%s mbi=%#08x int_status=%#08x\n",
		gpon_state_name(ploam_get_state(priv->ploam)),
		gpon_read(priv, GPON_MBI_MPI_STOP),
		gpon_read(priv, GPON_INT_STATUS));

	/*
	 * Mask the MAC before cancelling queued FSM work. The Linux IRQ line
	 * remains enabled so no activation edge is lost across a restart.
	 */
	WRITE_ONCE(priv->mac_enabled, false);
	airoha_xpon_tod_stop(priv);
	gpon_bip_set_active(priv, false);
	if (mac_enabled) {
		gpon_write(priv, GPON_INT_ENABLE, 0);
		gpon_write(priv, GPON_INT_STATUS, ~0U);
		if (priv->mac_irq >= 0)
			synchronize_irq(priv->mac_irq);
	}

	atomic_set(&priv->pending_irqs, 0);
	if (current_work() != &priv->irq_work)
		cancel_work_sync(&priv->irq_work);
	gpon_ploam_rx_queue_reset(priv);

	if (current_work() == &priv->to1_work.work)
		cancel_delayed_work(&priv->to1_work);
	else
		cancel_delayed_work_sync(&priv->to1_work);

	if (current_work() == &priv->to2_work.work)
		cancel_delayed_work(&priv->to2_work);
	else
		cancel_delayed_work_sync(&priv->to2_work);

	timer_delete_sync(&priv->ber_timer);
	if (current_work() == &priv->phy_link_work.work)
		cancel_delayed_work(&priv->phy_link_work);
	else
		cancel_delayed_work_sync(&priv->phy_link_work);
	WRITE_ONCE(priv->phy_link_known, false);
	WRITE_ONCE(priv->phy_link_up, false);

	if (mac_enabled) {
		/*
		 * Drain OMCI before disconnecting GDM2. Deactivate_ONU-ID can
		 * share a downstream frame with the last OMCI request, and the
		 * response must reach QDMA before the datapath is disabled.
		 */
		airoha_gpon_omci_reset_session(&priv->omci);
		omci_reset = true;

		/*
		 * Match the vendor shutdown path: invalidate the runtime
		 * identities, disconnect GDM2, then stop the GPON/PSE MBI.
		 */
		gpon_reset_activation_context(priv);
		gpon_write(priv, GPON_OMCI_ID, 0);

		ret = gpon_set_fe_datapath(priv, false);
		if (ret)
			dev_warn(priv->dev,
				 "failed to disable GPON FE datapath: %d\n",
				 ret);
		airoha_eth_xpon_flush_services(priv->gdm_dev);
		ret = airoha_eth_set_xpon_mode(priv->gdm_dev,
					       XPON_MODE_GPON);
		if (ret)
			dev_warn(priv->dev,
				 "failed to quiesce GPON FE channels: %d\n",
				 ret);

		gpon_set_bits(priv, GPON_MBI_MPI_STOP,
			      MBI_RX_STOP | MBI_TX_STOP);
		ret = gpon_set_mpi_stop(priv, true);
		if (ret)
			dev_warn(priv->dev, "failed to stop GPON MPI: %d\n",
				 ret);
		dev_dbg(priv->dev, "GPON MBI/MPI stopped: %#08x\n",
			gpon_read(priv, GPON_MBI_MPI_STOP));

		airoha_eth_xpon_retire_all(priv->gdm_dev);
	}

	if (phy_active)
		airoha_xpon_phy_stop(priv->dev, priv->phy,
				     XPON_MODE_GPON,
				     &priv->phy_initialized,
				     &priv->phy_powered);

reset_session:
	ploam_reset(priv->ploam);
	if (!omci_reset)
		airoha_gpon_omci_reset_session(&priv->omci);
	airoha_gpon_omci_set_state(&priv->omci, GPON_O1_INITIAL);
	xpon_device_report_registration(priv->xpon, XPON_REGISTRATION_DOWN);
	mutex_lock(&priv->link_state_lock);
	priv->gpon_o5 = false;
	priv->omci_operational = false;
	bitmap_zero(priv->service_gems, GPON_MAX_GEM_ID);
	bitmap_zero(priv->encrypted_gems, GPON_MAX_GEM_ID);
	mutex_unlock(&priv->link_state_lock);
	gpon_refresh_netdev_link(priv, true);
	dev_info(priv->dev, "GPON MAC stopped, state reset to %s\n",
		 gpon_state_name(ploam_get_state(priv->ploam)));
}

/* -----------------------------------------------------------------------
 * Timers
 * -------------------------------------------------------------------- */

static void gpon_ber_timer_fn(struct timer_list *t)
{
	struct xpon_priv *priv = timer_container_of(priv, t, ber_timer);
	unsigned long flags;
	bool ready, los;
	u32 count = 0;
	int ret;

	if (!READ_ONCE(priv->mac_enabled) || !priv->ber_interval_ms ||
	    ploam_get_state(priv->ploam) != GPON_O5_OPERATION)
		return;

	ret = airoha_xpon_phy_get_link_state(priv->phy, &ready, &los);
	if (!ret && (!ready || los)) {
		mod_delayed_work(priv->fsm_wq, &priv->phy_link_work, 0);
		return;
	}

	spin_lock_irqsave(&priv->bip_lock, flags);
	ret = gpon_bip_sample_locked(priv);
	if (!ret) {
		count = min_t(u64, priv->bip_pending, U32_MAX);
		priv->bip_pending -= count;
	}
	spin_unlock_irqrestore(&priv->bip_lock, flags);
	/*
	 * Without a BIP counter keep reporting zero; a failed read is missing
	 * data, not zero errors, so that report is skipped.
	 */
	if (!ret || ret == -EOPNOTSUPP)
		ploam_notify_ber(priv->ploam, count);
	if (READ_ONCE(priv->mac_enabled) && priv->ber_interval_ms &&
	    ploam_get_state(priv->ploam) == GPON_O5_OPERATION)
		mod_timer(&priv->ber_timer,
			  jiffies + msecs_to_jiffies(priv->ber_interval_ms));
}

static void gpon_handle_irq_status(struct xpon_priv *priv, u32 raw, u32 enabled)
{
	u32 active = raw & enabled;

	if (!raw)
		return;

	/* G_INT_STATUS is W1C; acknowledge the complete hardware snapshot. */
	gpon_write(priv, GPON_INT_STATUS, raw);

	if (!active)
		return;

	if (active & INT_PLOAMD_RECV)
		gpon_drain_ploam_fifo_irq(priv);

	atomic_or(active, &priv->pending_irqs);
	queue_work(priv->fsm_wq, &priv->irq_work);
}

static void airoha_xpon_phy_link_work_fn(struct work_struct *work)
{
	struct xpon_priv *priv = container_of(to_delayed_work(work),
					      struct xpon_priv, phy_link_work);
	u32 mac_active, mac_enable, mac_status;
	bool ready, los, link, changed;
	int ret;

	if (!READ_ONCE(priv->phy_powered))
		return;

	ret = airoha_xpon_phy_get_link_state(priv->phy, &ready, &los);
	if (ret)
		goto rearm;

	link = ready && !los;
	changed = !READ_ONCE(priv->phy_link_known) ||
		  READ_ONCE(priv->phy_link_up) != link;
	WRITE_ONCE(priv->phy_link_known, true);
	WRITE_ONCE(priv->phy_link_up, link);
	if (priv->xpon)
		xpon_device_report_optical(priv->xpon, ready, los);

	if (changed)
		dev_info(priv->dev, "%s digital PHY link %s: ready=%u LOS=%u\n",
			 airoha_xpon_mode_name(priv->mode),
			 link ? "up" : "down", ready, los);

	/*
	 * EN7528 has a standalone XPON_MAC interrupt.  Do not clear anything
	 * here: a pending enabled bit that survives until this poll proves that
	 * the MAC generated an interrupt condition but the hard IRQ path did
	 * not service it.
	 */
	if (priv->mode == XPON_MODE_GPON && priv->mac_irq >= 0 &&
	    READ_ONCE(priv->mac_enabled) &&
	    priv->match_data->version == econet_en7528) {
		mac_status = gpon_read(priv, GPON_INT_STATUS);
		mac_enable = gpon_read(priv, GPON_INT_ENABLE);
		mac_active = mac_status & mac_enable;
		if (mac_active)
			gpon_handle_irq_status(priv, mac_status, mac_enable);
	}

	if (link && priv->mode == XPON_MODE_GPON &&
	    ploam_get_state(priv->ploam) == GPON_O5_OPERATION)
		gpon_bip_poll(priv);

	if (!link && priv->mode == XPON_MODE_GPON &&
	    ploam_get_state(priv->ploam) == GPON_O5_OPERATION) {
		dev_warn(
			priv->dev,
			"GPON synchronization lost in O5, stopping upstream PLOAM\n");
		timer_delete(&priv->ber_timer);
		ploam_notify_los(priv->ploam);
	}

rearm:
	if (READ_ONCE(priv->phy_powered))
		mod_delayed_work(priv->fsm_wq, &priv->phy_link_work,
				 msecs_to_jiffies(XPON_LINK_POLL_MS));
}

/* TO1: O3/O4 timeout — no Ranging_Time received within 10 s → return to O2 */
static void gpon_to1_work_fn(struct work_struct *work)
{
	struct xpon_priv *priv =
		container_of(to_delayed_work(work), struct xpon_priv, to1_work);
	enum gpon_state st = ploam_get_state(priv->ploam);

	/*
	 * This work runs on the same ordered queue as downstream PLOAM
	 * processing, so Upstream_Overhead cannot re-enter O3 in the middle
	 * of the O3/O4 -> O2 transition.
	 */
	if (st != GPON_O3_SERIAL_NUMBER && st != GPON_O4_RANGING)
		return;
	priv->to1_failures++;

	/*
	 * A ranging cycle that does not complete is normal on a busy or
	 * misconfigured OLT, and the recovery for it is cheap: drop back to O2
	 * and answer the next Upstream_Overhead.  Restarting the MAC and the
	 * PHY here instead would cost an optical relock on every miss.  Only a
	 * long run of failures means the hardware itself is stuck, and that is
	 * what the vendor driver escalates on.
	 */
	if (priv->to1_failures < GPON_TO1_MAX_RETRIES) {
		dev_warn(priv->dev,
			 "GPON TO1 expired in O%d (%u/%u), returning to O2\n",
			 (int)st, priv->to1_failures, GPON_TO1_MAX_RETRIES);
		gpon_write(priv, GPON_ONU_ID, GPON_PLOAM_ONU_UNASSIGNED);
		ploam_reset(priv->ploam);
		ploam_start(priv->ploam);
		return;
	}

	dev_err(priv->dev,
		"GPON TO1 expired %u times without reaching O5, resetting MAC and PHY\n",
		priv->to1_failures);
	priv->to1_failures = 0;
	gpon_disable(priv);
	if (READ_ONCE(priv->started) && READ_ONCE(priv->optical_active))
		mod_delayed_work(priv->fsm_wq, &priv->restart_work,
				 msecs_to_jiffies(GPON_DEACTIVATE_RESTART_MS));
}

/* TO2: O6 timeout — no Popup received within 100 ms → full disable */
static void gpon_to2_work_fn(struct work_struct *work)
{
	struct xpon_priv *priv =
		container_of(to_delayed_work(work), struct xpon_priv, to2_work);

	bool ready, los;
	int ret;

	if (ploam_get_state(priv->ploam) != GPON_O6_POPUP)
		return;

	/*
	 * O6 is entered on LOS, so ask the PHY whether the fibre came back
	 * before scheduling anything.  While the light is still gone a restart
	 * cannot succeed: it relocks nothing, fails, and re-arms itself, which
	 * on a dirty connector turns one glitch into a restart storm. Restart
	 * once to restore PHY monitoring, then wait in O2 for the fibre to return.
	 */
	ret = airoha_xpon_phy_get_link_state(priv->phy, &ready, &los);
	if (!ret && (los || !ready)) {
		dev_warn(
			priv->dev,
			"GPON TO2 expired in O6 with the optical link still down, waiting for the fibre\n");
		gpon_disable(priv);
		/*
		 * gpon_disable() powered the PHY off, so the optical frontend
		 * alone cannot detect the digital link returning. Restart once:
		 * the MAC then waits in O2 with the PHY powered and resumes
		 * when the fibre comes back.
		 */
		if (READ_ONCE(priv->started) &&
		    READ_ONCE(priv->optical_active))
			mod_delayed_work(
				priv->fsm_wq, &priv->restart_work,
				msecs_to_jiffies(GPON_DEACTIVATE_RESTART_MS));
		return;
	}

	dev_warn(priv->dev, "GPON TO2 expired in O6, resetting\n");
	gpon_disable(priv);
	if (READ_ONCE(priv->started) && READ_ONCE(priv->optical_active))
		mod_delayed_work(priv->fsm_wq, &priv->restart_work,
				 msecs_to_jiffies(GPON_DEACTIVATE_RESTART_MS));
}

static bool gpon_take_pending_identity(struct xpon_priv *priv,
				       struct omci_identity *identity, u16 *key)
{
	bool pending;

	mutex_lock(&priv->omci_config_lock);
	pending = priv->config_restart_pending;
	if (pending) {
		*identity = priv->pending_identity;
		*key = priv->config_restart_key;
		priv->config_restart_pending = false;
	}
	mutex_unlock(&priv->omci_config_lock);

	return pending;
}

static void gpon_apply_runtime_identity(struct xpon_priv *priv,
					const struct omci_identity *identity)
{
	priv->identity = *identity;
	memcpy(priv->hw_sn, identity->serial_number, sizeof(priv->hw_sn));
	memcpy(priv->hw_passwd, identity->password, sizeof(priv->hw_passwd));
	ploam_set_identity(priv->ploam, priv->hw_sn, priv->hw_passwd);

	dev_info(
		priv->dev,
		"applied runtime GPON identity (serial source %u, password source %u)\n",
		identity->serial_source, identity->password_source);
}

static void gpon_restart_work_fn(struct work_struct *work)
{
	struct xpon_priv *priv = container_of(to_delayed_work(work),
					      struct xpon_priv, restart_work);
	struct omci_identity identity;
	bool activation_restart;
	bool config_restart;
	bool stopped = false;
	u16 key = OMCI_CONFIG_UNSPEC;
	int ret;

	activation_restart = atomic_xchg(&priv->activation_restart_pending, 0);
	config_restart = gpon_take_pending_identity(priv, &identity, &key);

	if (!READ_ONCE(priv->started) || !READ_ONCE(priv->optical_active)) {
		if (config_restart)
			gpon_apply_runtime_identity(priv, &identity);
		return;
	}

	if (config_restart) {
		dev_warn(
			priv->dev,
			"restarting GPON after runtime OMCI configuration key %u changed\n",
			key);
		if (READ_ONCE(priv->mac_enabled)) {
			gpon_disable(priv);
			stopped = true;
		}
		gpon_apply_runtime_identity(priv, &identity);
	} else if (ploam_get_state(priv->ploam) != GPON_O1_INITIAL) {
		dev_warn(
			priv->dev,
			"restarting GPON after %s\n",
			activation_restart ? "activation revocation" : "OLT deactivation");
		gpon_disable(priv);
		stopped = true;
	}

	if (stopped) {
		msleep(GPON_DEACTIVATE_RESTART_MS);
		if (!READ_ONCE(priv->started) ||
		    !READ_ONCE(priv->optical_active))
			return;
	}

	ret = gpon_enable(priv);
	if (ret) {
		dev_err(priv->dev, "failed to restart GPON: %d\n", ret);
		if (READ_ONCE(priv->started) && READ_ONCE(priv->optical_active))
			mod_delayed_work(priv->fsm_wq, &priv->restart_work,
					 msecs_to_jiffies(GPON_REARM_RETRY_MS));
	}
}

static int gpon_mac_start(struct xpon_priv *priv)
{
	int ret;

	if (READ_ONCE(priv->started))
		return 0;

	WRITE_ONCE(priv->started, true);
	gpon_refresh_netdev_link(priv, true);
	WRITE_ONCE(priv->optical_active, true);
	ret = gpon_enable(priv);
	if (ret)
		WRITE_ONCE(priv->optical_active, false);

	if (ret) {
		WRITE_ONCE(priv->started, false);
		gpon_refresh_netdev_link(priv, true);
	}

	return ret;
}

static void gpon_mac_stop(struct xpon_priv *priv)
{
	if (!READ_ONCE(priv->started))
		return;

	WRITE_ONCE(priv->started, false);
	cancel_delayed_work_sync(&priv->restart_work);
	WRITE_ONCE(priv->optical_active, false);
	gpon_disable(priv);
	gpon_refresh_netdev_link(priv, true);
}

/* -----------------------------------------------------------------------
 * Interrupt handler
 * -------------------------------------------------------------------- */

static void gpon_dump_error_counters(struct xpon_priv *priv, u32 errors)
{
	dev_warn_ratelimited(
		priv->dev, "GPON error: irq=%#x sfifo=%#x bfifo=%#x ctrl=%#x\n",
		errors, gpon_read(priv, GPON_DBG_BWM_SFIFO_STS),
		gpon_read(priv, GPON_DBG_BWM_BFIFO_STS),
		gpon_read(priv, GPON_DBG_ERR_CTRL));
	dev_warn_ratelimited(
		priv->dev, "GPON counters: rx=%u/%u/%u tx=%u/%u hec=%u/%u/%u\n",
		gpon_read(priv, GPON_DBG_RX_GEM_CNT),
		gpon_read(priv, GPON_DBG_RX_CRC_ERR_CNT),
		gpon_read(priv, GPON_DBG_RX_GTC_CNT),
		gpon_read(priv, GPON_DBG_TX_GEM_CNT),
		gpon_read(priv, GPON_DBG_TX_BST_CNT),
		gpon_read(priv, GPON_DBG_GEM_HEC_ONE_ERR_CNT),
		gpon_read(priv, GPON_DBG_GEM_HEC_TWO_ERR_CNT),
		gpon_read(priv, GPON_DBG_GEM_HEC_UC_ERR_CNT));
}

static void gpon_irq_work_fn(struct work_struct *work)
{
	struct xpon_priv *priv = container_of(work, struct xpon_priv, irq_work);
	u32 active;

	/*
	 * TO1, TO2 and downstream PLOAM callbacks all execute on fsm_wq.
	 * Loop because the top half may accumulate more bits while the worker
	 * is draining the hardware FIFO.
	 */
	while ((active = (u32)atomic_xchg(&priv->pending_irqs, 0))) {
		u32 phy_tx_frames = 0, phy_tx_bursts = 0;
		u32 sn_cfg;
		int phy_ret;

		if (!READ_ONCE(priv->mac_enabled))
			break;

		gpon_process_ploam_queue(priv);

		/*
		 * Keep the serial-number diagnostics compact: one line only when
		 * the MAC receives a serial grant, sends Serial_Number_ONU, or
		 * crosses the serial-request threshold.
		 */
		if (active &
		    (INT_SN_REQ_RECV | INT_SN_ONU_SEND_O3 | INT_SN_REQ_CRS)) {
			sn_cfg = gpon_read(priv, GPON_SN_MSG_CFG);
			phy_ret = airoha_xpon_phy_get_gpon_tx_counters(
				priv->phy, &phy_tx_frames, &phy_tx_bursts);
			dev_dbg(priv->dev,
				"GPON SN event: irq=%#08x cfg=%#010x threshold=%lu tx_power=%lu random_delay=%lu rsp=%#06x act=%u serial=%#010x/%#010x guard=%#010x type12=%#010x type3=%#010x pre_delay=%#010x dbg_dly=%#010x tx_sync=%#010x phy_tx=%#010x/%#010x phy_ret=%d\n",
				active, sn_cfg,
				FIELD_GET(SN_MSG_CFG_SN_REQ_THR_MASK, sn_cfg),
				FIELD_GET(SN_MSG_CFG_TX_POWER_MODE_MASK,
					  sn_cfg),
				FIELD_GET(SN_MSG_CFG_RANDOM_DELAY_MASK, sn_cfg),
				gpon_read(priv, GPON_RSP_TIME),
				gpon_read(priv, GPON_ACTIVATION_ST) & 0x7,
				gpon_read(priv, GPON_VENDOR_ID),
				gpon_read(priv, GPON_VS_SN),
				gpon_read(priv, GPON_PLOu_GUARD_BIT),
				gpon_read(priv, GPON_PLOu_PRMBL_TYPE1_2),
				gpon_read(priv, GPON_PLOu_PRMBL_TYPE3),
				gpon_read(priv, GPON_PRE_ASSIGNED_DLY),
				gpon_read(priv, GPON_DBG_DLY),
				gpon_read(priv, GPON_DBG_TX_SYNC_OFFSET),
				phy_tx_frames, phy_tx_bursts, phy_ret);
		}

		if (active & INT_DYING_GASP) {
			int ret;

			dev_warn(priv->dev, "GPON dying-gasp interrupt\n");
			ploam_notify_dying_gasp(priv->ploam);
			ret = airoha_gpon_omci_send_dying_gasp(&priv->omci);
			if (ret && ret != -EOPNOTSUPP && ret != -ENOLINK)
				dev_warn(priv->dev,
					 "failed to send OMCI dying gasp: %d\n",
					 ret);
		}

		if (active & INT_LOSS_GEM_DEL)
			dev_warn_ratelimited(
				priv->dev,
				"GPON loss of GEM delineation interrupt\n");

		if (active & GPON_INT_ERROR_MASK)
			gpon_dump_error_counters(
				priv, active & (u32)GPON_INT_ERROR_MASK);

		if (active & (INT_RX_ERR | INT_FIFO_ERR))
			airoha_eth_xpon_dump_oam_rx_state(priv->gdm_dev);

		if (active & INT_TX_LATE_START)
			dev_warn(
				priv->dev,
				"GPON upstream burst started late: rsp_time=%#06x state=%s\n",
				gpon_read(priv, GPON_RSP_TIME),
				gpon_state_name(ploam_get_state(priv->ploam)));
	}

	if (READ_ONCE(priv->mac_enabled))
		gpon_process_ploam_queue(priv);
}

static irqreturn_t airoha_dying_gasp_irq(int irq, void *data)
{
	struct xpon_priv *priv = data;

	/*
	 * Acknowledge the event in the SCU, as the vendor driver does, also
	 * when it is ignored: a supply dip the board rides out would leave it
	 * latched otherwise.
	 */
	if (priv->match_data->scu_dying_gasp_status)
		regmap_set_bits(priv->scu, XPON_SCU_DYING_GASP,
				XPON_SCU_DYING_GASP_STATUS);

	/* The IRQ can outlive GPON across a runtime mode switch. Never
	 * queue GPON work after its protocol workqueue has been released.
	 */
	if (READ_ONCE(priv->mode) != XPON_MODE_GPON ||
	    !READ_ONCE(priv->fsm_wq) || !READ_ONCE(priv->mac_enabled))
		return IRQ_HANDLED;

	atomic_or(INT_DYING_GASP, &priv->pending_irqs);
	queue_work(priv->fsm_wq, &priv->irq_work);

	return IRQ_HANDLED;
}

/* -----------------------------------------------------------------------
 * GDM2 xPON lifecycle
 * -------------------------------------------------------------------- */

static int gpon_link_start(void *data)
{
	struct xpon_priv *priv = data;

	/* net/xpon owns activation; NETDEV_UP starts the OMCI agent. */
	gpon_refresh_netdev_link(priv, true);
	return 0;
}

static void gpon_link_stop(void *data)
{
	struct xpon_priv *priv = data;

	/* NETDEV_DOWN suspends OMCI and schedules session deactivation. */
	gpon_refresh_netdev_link(priv, true);
}

static bool airoha_xpon_data_rx(void *data, struct sk_buff *skb, u8 channel,
				u16 wire_id)
{
	struct xpon_priv *priv = data;
	u8 type = XPON_ENDPOINT_GEM;

	if (!priv->xpon)
		return false;
	if (priv->mode == XPON_MODE_EPON || priv->mode == XPON_MODE_XEPON) {
		if (channel >= airoha_ieee_llid_count(priv) ||
		    !READ_ONCE(priv->llid[channel].valid)) {
			dev_kfree_skb_any(skb);
			return true;
		}
		wire_id = READ_ONCE(priv->llid[channel].value);
		type = XPON_ENDPOINT_LLID;
	}
	if (priv->mode == XPON_MODE_GPON &&
	    xpon_device_onu_type(priv->xpon) == XPON_ONU_SFU &&
	    !test_bit(wire_id, priv->service_gems)) {
		dev_kfree_skb_any(skb);
		return true;
	}
	if (xpon_endpoint_receive(priv->xpon, type, wire_id, skb))
		return true;
	if (xpon_device_onu_type(priv->xpon) == XPON_ONU_SFU) {
		dev_kfree_skb_any(skb);
		return true;
	}
	return false;
}

/* The MIPS QDMA_WAN aggregator calls this callback after acknowledging
 * its own interrupt status. Never request the MAC IRQ a second time.
 */
static irqreturn_t airoha_xpon_mac_irq(int irq, void *data);

static void airoha_xpon_qdma_mac_irq(void *data)
{
	airoha_xpon_mac_irq(0, data);
}

static const struct airoha_xpon_link_ops gpon_link_ops = {
	.start = gpon_link_start,
	.stop = gpon_link_stop,
	.mac_irq = airoha_xpon_qdma_mac_irq,
	.data_rx = airoha_xpon_data_rx,
};

/* -------------------------------------------------------------------------
 * EPON implementation
 * ------------------------------------------------------------------------- */
static const char *epon_llid_state_name(enum airoha_epon_llid_state state)
{
	switch (state) {
	case AIROHA_EPON_LLID_WAIT:
		return "wait";
	case AIROHA_EPON_LLID_REGISTERING:
		return "registering";
	case AIROHA_EPON_LLID_REGISTERED:
		return "registered";
	default:
		return "unknown";
	}
}

/*
 * Set LLID HW discovery state to REGISTERING.
 * Pattern from ref eponMpcpDscvFsmWaitHandler / eponMpcpDiscvGateIntHandler:
 * clear bits[31:30] (set unregistered) 10 times, then set bits[31:30]=01
 * while setting all lower bits (0x7FFFFFFF gives bit30=1, rest all-ones).
 */
static void epon_llid_set_registering(struct xpon_priv *priv, int idx)
{
	u32 tmp;
	int i;

	dev_info(priv->dev, "EPON LLID%d -> registering\n", idx);

	for (i = 0; i < 10; i++) {
		tmp = epon_llid_sts(priv, idx) & 0x3FFFFFFF;
		epon_llid_sts_write(priv, idx, tmp);
	}
	tmp = epon_llid_sts(priv, idx) & 0x3FFFFFFF;
	tmp |= 0x7FFFFFFF; /* bit30=1 → llidDscvrySts=01 (registering) */
	epon_llid_sts_write(priv, idx, tmp);
}

/* --- MAC address programming (indirect via e_mac_addr_cfg) --- */

static int epon_wait_mac_cfg(struct xpon_priv *priv)
{
	int i;

	/* MAC_ADDR_DONE=1 means busy; wait for it to clear */
	for (i = 0; i < 100; i++) {
		if (!(epon_read(priv, EPON_MAC_ADDR_CFG) & MAC_ADDR_DONE))
			return 0;
	}
	return -ETIMEDOUT;
}

/*
 * Program per-LLID source MAC address into hardware table.
 * Two indirect writes: dw_idx=0 for bytes[2-5] (low 32), dw_idx=1 for
 * bytes[0-1] (high 16).  Matches ref eponMacSetMacAddr().
 */
static int epon_program_mac_address(struct xpon_priv *priv, int llid_idx,
				    const u8 mac[ETH_ALEN])
{
	u32 mac_low = ((u32)mac[2] << 24) | ((u32)mac[3] << 16) |
		      ((u32)mac[4] << 8) | mac[5];
	u32 mac_high = ((u32)mac[0] << 8) | mac[1];
	u32 cfg_base = MAC_ADDR_RWCMD | ((llid_idx & (airoha_ieee_is_xepon(priv) ? 31 : 7)) <<
			      MAC_ADDR_LLID_SHIFT);

	if (epon_wait_mac_cfg(priv) < 0) {
		dev_err(priv->dev, "LLID%d MAC cfg busy\n", llid_idx);
		return -ETIMEDOUT;
	}
	epon_write(priv, EPON_MAC_ADDR_VALUE, mac_low);
	epon_write(priv, EPON_MAC_ADDR_CFG, cfg_base); /* dw_idx=0 */

	if (epon_wait_mac_cfg(priv) < 0) {
		dev_err(priv->dev, "LLID%d MAC cfg timeout (low)\n", llid_idx);
		return -ETIMEDOUT;
	}
	dev_info(priv->dev, "programming EPON LLID%d MAC %pM\n", llid_idx, mac);
	epon_write(priv, EPON_MAC_ADDR_VALUE, mac_high);
	epon_write(priv, EPON_MAC_ADDR_CFG,
		   cfg_base | MAC_ADDR_DW_IDX); /* dw_idx=1 */

	if (epon_wait_mac_cfg(priv) < 0) {
		dev_err(priv->dev, "LLID%d MAC cfg timeout (high)\n", llid_idx);
		return -ETIMEDOUT;
	}
	return 0;
}

/* --- MPCP discovery control --- */

/*
 * Submit one MPCP command. In interrupt mode mpcp_cmd_done is hardware
 * status; REG_REQ_DONE/REG_ACK_DONE drive the software state transition.
 */
static void epon_discv_cmd(struct xpon_priv *priv, u32 cmd, int llid_idx)
{
	u32 ctrl = cmd | (llid_idx & (airoha_ieee_is_xepon(priv) ?
							   0x1f :
							   DSCVRY_TX_MPCP_LLID_MASK));

	dev_info(priv->dev,
		 "EPON discovery command: llid=%d cmd=%#08x ctrl=%#08x\n",
		 llid_idx, cmd, ctrl);
	epon_write(priv, EPON_LLID_DSCVRY_CTRL, ctrl);
}

static void epon_report_registration(struct xpon_priv *priv)
{
	if (!priv->xpon)
		return;

	xpon_device_report_registration(priv->xpon,
					priv->registered_llids ?
						XPON_REGISTRATION_OPERATIONAL :
						XPON_REGISTRATION_REGISTERING);
}

/*
 * FE_API_SET_CHANNEL_RETIRE_ONE(GDMA2, llid) from the vendor LLID
 * deregistration: retire the GDM2 channel of every LLID that lost its
 * registration. The GDM2 channel number is the LLID index.
 */
static void epon_retire_work_fn(struct work_struct *work)
{
	struct xpon_priv *priv =
		container_of(work, struct xpon_priv, epon_retire_work);
	unsigned long flags;
	int idx;

	for (idx = 0; idx < airoha_ieee_llid_count(priv); idx++) {
		u32 epoch;
		int ret;

		spin_lock_irqsave(&priv->epon_lock, flags);
		if (!test_bit(idx, &priv->epon_retire_llids)) {
			spin_unlock_irqrestore(&priv->epon_lock, flags);
			continue;
		}
		epoch = priv->epon_epoch[idx];
		spin_unlock_irqrestore(&priv->epon_lock, flags);
		ret = airoha_eth_xpon_retire_channel(priv->gdm_dev, idx);
		spin_lock_irqsave(&priv->epon_lock, flags);
		if (!ret && epoch == priv->epon_epoch[idx]) {
			clear_bit(idx, &priv->epon_retire_llids);
			if (priv->llid[idx].valid)
				xpon_link_report(priv->xpon, idx + 1,
						 priv->llid[idx].value,
						 XPON_LINK_REGISTERED, true);
		} else if (!ret) {
			schedule_work(&priv->epon_retire_work);
		}
		spin_unlock_irqrestore(&priv->epon_lock, flags);
		if (ret)
			dev_warn(priv->dev,
				 "LLID %d channel retirement failed: %d\n", idx,
				 ret);
	}
}

static void epon_llid_drop(struct xpon_priv *priv, int idx)
{
	if (priv->llid[idx].valid) {
		priv->llid[idx].valid = false;
		if (priv->registered_llids > 0)
			priv->registered_llids--;
		/* epon_isr() cannot sleep for the channel release */
		priv->epon_epoch[idx]++;
		if (airoha_ieee_is_xepon(priv)) {
			schedule_work(&priv->xepon_channel_work);
		} else {
			set_bit(idx, &priv->epon_retire_llids);
			schedule_work(&priv->epon_retire_work);
		}
	}
	xpon_link_report(priv->xpon, idx + 1, 0,
			 test_bit(idx, &priv->epon_enabled_links) ?
				 XPON_LINK_REGISTERING :
				 XPON_LINK_DISABLED,
			 test_bit(idx, &priv->epon_enabled_links));
}

/* XEPON REGISTER_ACK is produced by the MAC IRQ. Reconcile channels
 * outside hardirq context, after the register/deregister state transition.
 * Epoch checks detect a new MPCP event while a channel is being changed.
 */
static void airoha_xepon_channel_work(struct work_struct *work)
{
	struct xpon_priv *priv =
		container_of(work, struct xpon_priv, xepon_channel_work);
	unsigned long flags;
	unsigned int idx;

	if (!airoha_ieee_is_xepon(priv))
		return;
	for (idx = 0; idx < XEPON_MAX_LLID; idx++) {
		bool desired_llid, current_llid;
		u32 epoch;
		int ret;

		spin_lock_irqsave(&priv->epon_lock, flags);
		epoch = priv->epon_epoch[idx];
		desired_llid = priv->llid[idx].valid &&
			test_bit(idx, &priv->epon_enabled_links);
		current_llid = test_bit(idx, &priv->xepon_hw_channels);
		spin_unlock_irqrestore(&priv->epon_lock, flags);
		if (desired_llid == current_llid)
			continue;

		ret = airoha_eth_set_xpon_tcont_channel(priv->gdm_dev,
							  idx, desired_llid);
		if (ret) {
			dev_warn_ratelimited(priv->dev,
					"XEPON LLID%u GDM2 channel %s failed: %d\n",
					idx, desired_llid ? "enable" : "disable", ret);
			continue;
		}
		if (!desired_llid)
			airoha_eth_xpon_retire_channel(priv->gdm_dev, idx);

		spin_lock_irqsave(&priv->epon_lock, flags);
		if (desired_llid)
			set_bit(idx, &priv->xepon_hw_channels);
		else
			clear_bit(idx, &priv->xepon_hw_channels);
		if (epoch != priv->epon_epoch[idx])
			schedule_work(&priv->xepon_channel_work);
		spin_unlock_irqrestore(&priv->epon_lock, flags);
	}
}

/* --- Security key --- */

static void epon_set_security_key(struct xpon_priv *priv, int llid_idx,
				  int key_idx, u8 key[16])
{
	int dw;

	for (dw = 0; dw < 4; dw++) {
		u32 cfg = SEC_KEY_WRITE_CMD |
			  ((llid_idx & 7) << SEC_KEY_LLID_SHIFT) |
			  ((key_idx & 1) << SEC_KEY_IDX_SHIFT) |
			  ((dw & 3) << SEC_KEY_DW_SHIFT);
		u32 data = ((u32)key[dw * 4 + 0] << 24) |
			   ((u32)key[dw * 4 + 1] << 16) |
			   ((u32)key[dw * 4 + 2] << 8) | key[dw * 4 + 3];

		epon_write(priv, EPON_SECURITY_KEY_CFG, cfg);
		epon_write(priv, EPON_SECURITY_KEY_DATA, data);
	}
}

/* --- SW reset sequence (ref: eponMacSwReset) --- */

static void epon_sw_reset(struct xpon_priv *priv)
{
	u32 raw;

	dev_info(priv->dev, "resetting EPON MAC internally\n");

	/* The SCU reset was already pulsed through priv->mac_reset.
	 * Apply the EPON internal SW reset (GLB_CFG bit 4) separately.
	 */
	raw = epon_read(priv, EPON_GLB_CFG);
	epon_write(priv, EPON_GLB_CFG, raw | GLB_CFG_EPON_MAC_SW_RST);
	udelay(EPON_RESET_DELAY_US);
	raw &= ~GLB_CFG_EPON_MAC_SW_RST;
	epon_write(priv, EPON_GLB_CFG, raw);
	udelay(EPON_RESET_DELAY_US);

	/* Enable RPT_TXPRI_CTRL and write post-reset timing parameters. */
	raw |= GLB_CFG_RPT_TXPRI_CTRL;
	epon_write(priv, EPON_GLB_CFG, raw);

	epon_write(priv, EPON_GRD_THRSHLD, EPON_TIMEDRIFT_THRSHLD);
	if (airoha_ieee_is_xepon(priv)) {
		u32 value;

		epon_write(priv, EPON_TRX_ADJUST_TIME1, 0xfff6);
		epon_write(priv, EPON_TXFETCH_CFG, 0x002a03e8);
		/* en7580_epon_rtt_adjust(): D10G_RX_TSADJ = 0xff90. */
		value = epon_read(priv, XEPON_EN7580_TRX_ADJTIME4);
		epon_write(priv, XEPON_EN7580_TRX_ADJTIME4,
			   (value & 0xffff) | (0xff90U << 16));
		if (priv->xepon_wan_mode == XPON_SCU_WAN_MODE_XEPON_10G_10G) {
			value = epon_read(priv, XEPON_EN7580_TRX_ADJTIME3);
			epon_write(priv, XEPON_EN7580_TRX_ADJTIME3,
				   (value & 0xffff0000) | 0x08);
		}
	} else {
		epon_write(priv, EPON_TRX_ADJUST_TIME1,
			   EPON_TRX_ADJUST_TIME1_DEF);
		epon_write(priv, EPON_TRX_ADJUST_TIME2,
			   EPON_TRX_ADJUST_TIME2_DEF);
		epon_write(priv, EPON_TXFETCH_CFG, EPON_TXFETCH_DEFAULT);
	}
	dev_info(
		priv->dev,
		"EPON reset complete: glb_cfg=%#08x txfetch=%#08x guard=%#08x\n",
		epon_read(priv, EPON_GLB_CFG),
		epon_read(priv, EPON_TXFETCH_CFG),
		epon_read(priv, EPON_GRD_THRSHLD));
}

/* --- Hardware init --- */

/* Vendor xpon_1g order for EPON on EN7523:
 * select EPON WAN mode, clear GDM2 GPON release mode, stop the EPON MBI,
 * initialise MAC/LLID state, enable GDM2/CDM2 channels, then release MBI.
 */
static int epon_prepare_hardware(struct xpon_priv *priv)
{
	int ret;

	dev_info(priv->dev, "preparing EPON FE and WAN mux\n");
	ret = airoha_xpon_set_fe_mode(priv->dev, priv->gdm_dev,
				      priv->mode);
	if (ret)
		return ret;

	dev_info(priv->dev, "selecting EPON on SCU WAN mux\n");
	ret = airoha_ieee_is_xepon(priv) ? 0 :
		airoha_xpon_select_wan(priv->scu, priv->match_data,
				       XPON_MODE_EPON);
	if (ret)
		return dev_err_probe(priv->dev, ret,
				     "failed to select EPON WAN mode\n");

	dev_info(priv->dev, "EPON FE and WAN mux prepared\n");
	return 0;
}

static void epon_hw_init(struct xpon_priv *priv)
{
	u32 cfg;
	int i;
	u8 zero_key[16] = {};

	epon_sw_reset(priv);

	cfg = epon_read(priv, EPON_GLB_CFG);
	cfg |= GLB_CFG_TXMBI_STOP | GLB_CFG_RXMBI_STOP;
	cfg |= GLB_CFG_MPCP_FWD | GLB_CFG_FCS_ERR_FWD | GLB_CFG_DISCV_BURST_EN;
	epon_write(priv, EPON_GLB_CFG, cfg);

	epon_write(priv, EPON_PENDING_GNT_NUM, EPON_PENDING_GNT_DEFAULT);
	epon_write(priv, EPON_MPCP_TIMEOUT_INTVL,
		   airoha_ieee_is_xepon(priv) ?
		   ((EPON_MPCP_TIMEOUT_DEFAULT & ~GENMASK(9, 0)) | 0x1f4) :
		   EPON_MPCP_TIMEOUT_DEFAULT);
	epon_write(priv, EPON_RPT_TIMEOUT_INTVL, EPON_RPT_TIMEOUT_DEFAULT);
	epon_write(priv, EPON_MAX_FUTURE_GNT, EPON_MAX_FUTURE_GNT_DEFAULT);
	epon_write(priv, EPON_MIN_PROC_TIME, EPON_MIN_PROC_TIME_DEFAULT);
	epon_write(priv, EPON_LASER_ONOFF_TIME, EPON_LASER_ONOFF_DEFAULT);
	epon_write(priv, EPON_TX_CAL_CNST, EPON_TX_CAL_CNST_DEFAULT);

	/* Enable hardware dying gasp detection per ref (write magic value) */
	epon_write(priv, EPON_DYINGGSP_CFG, DYINGGSP_CFG_HW_ENABLE);

	/* The 10G key layout differs; do not alias LLIDs 8..31 onto 0..7.
	 * The MAC defaults to unencrypted MPCP until key provisioning exists.
	 */
	if (!airoha_ieee_is_xepon(priv))
		for (i = 0; i < EPON_MAX_LLID; i++)
			epon_set_security_key(priv, i, 0, zero_key);

	dev_info(
		priv->dev,
		"EPON hardware initialized: glb_cfg=%#08x pending_gnt=%#08x mpcp_timeout=%#08x\n",
		epon_read(priv, EPON_GLB_CFG),
		epon_read(priv, EPON_PENDING_GNT_NUM),
		epon_read(priv, EPON_MPCP_TIMEOUT_INTVL));
}

/* --- ISR --- */

/* --- Enable / Disable --- */

static int epon_enable(struct xpon_priv *priv)
{
	int idx, ret;
	u32 int_en;

	if (READ_ONCE(priv->mac_enabled))
		return 0;

	dev_info(priv->dev, "starting EPON MAC\n");
	if (airoha_ieee_is_xepon(priv)) {
		if (!priv->phy_initialized || !priv->phy_powered) {
			ret = airoha_xepon_prepare(priv);
			if (ret)
				return ret;
		}
	} else {
		ret = airoha_xpon_reset_mac(priv);
		if (ret)
			goto err_disable_frontend;
		ret = airoha_xpon_phy_start(priv->dev, priv->phy, XPON_MODE_EPON,
					    &priv->phy_initialized, &priv->phy_powered);
		if (ret)
			goto err_disable_frontend;
	}

	ret = epon_prepare_hardware(priv);
	if (ret)
		goto err_stop_phy;

	epon_hw_init(priv);
	if (airoha_ieee_is_xepon(priv)) {
		/* Only MPCP and REGISTER IRQs are enabled. Other 10G banks
		 * remain masked until their handlers are implemented.
		 */
		airoha_xepon_irq_mask(priv);
		priv->xepon_hw_channels = 0;
	}

	/* Only administratively enabled links participate in discovery. */
	for (idx = 0; idx < airoha_ieee_llid_count(priv); idx++) {
		if (!test_bit(idx, &priv->epon_enabled_links))
			continue;
		xpon_link_report(priv->xpon, idx + 1, 0, XPON_LINK_REGISTERING,
				 true);
		priv->llid[idx].state = AIROHA_EPON_LLID_REGISTERING;
		priv->llid[idx].valid = false;
		epon_llid_set_registering(priv, idx);
	}

	/* Base interrupts */
	int_en = EPON_INT_DISCV_GATE | EPON_INT_GNT_OVRRUN | EPON_INT_TIMEDRFT |
		 EPON_INT_MPCP_TIMEOUT | EPON_INT_RPT_OVRFLW |
		 EPON_INT_REG_REQ_DONE | EPON_INT_REG_ACK_DONE;

	/* Per-LLID register-frame interrupts */
	for (idx = 0; idx < EPON_MAX_LLID; idx++)
		int_en |= (EPON_INT_LLID0_RGST << idx);

	epon_write(priv, EPON_INT_EN, 0);
	epon_write(priv, EPON_INT_STATUS, ~0U);

	ret = airoha_xpon_set_fe_datapath(priv->dev, priv->gdm_dev,
					  priv->mode, true);
	if (ret) {
		epon_write(priv, EPON_INT_EN, 0);
		goto err_stop_phy;
	}

	ret = airoha_xpon_tx_enable(priv, true);
	if (ret)
		goto err_disable_datapath;

	/* Release EPON TX/RX MBI only after GDM2/CDM2 channels are ready. */
	epon_write(priv, EPON_GLB_CFG,
		   epon_read(priv, EPON_GLB_CFG) &
			   ~(GLB_CFG_TXMBI_STOP | GLB_CFG_RXMBI_STOP));
	usleep_range(50, 100);

	WRITE_ONCE(priv->mac_enabled, true);
	WRITE_ONCE(priv->phy_link_known, false);
	mod_delayed_work(priv->fsm_wq, &priv->phy_link_work, 0);
	epon_write(priv, EPON_INT_STATUS, ~0U);
	epon_write(priv, EPON_INT_EN, int_en);
	if (airoha_ieee_is_xepon(priv)) {
		const struct airoha_xepon_irq_layout *layout =
			airoha_xepon_irq_layout(priv);
		const struct airoha_xepon_irq_bank *bank = &layout->bank[2];

		writel(GENMASK(23, 0), priv->epon_reg + bank->status);
		writel(GENMASK(23, 0), priv->epon_reg + bank->enable);
		schedule_work(&priv->xepon_channel_work);
	}
	dev_info(priv->dev, "EPON interrupt mask=%#08x irq=%d\n", int_en,
		 priv->mac_irq);
	dev_info(priv->dev,
		 "EPON MAC started: glb_cfg=%#08x int_enable=%#08x\n",
		 epon_read(priv, EPON_GLB_CFG), epon_read(priv, EPON_INT_EN));

	return 0;

err_disable_datapath:
	airoha_xpon_tx_enable(priv, false);
	airoha_xpon_set_fe_datapath(priv->dev, priv->gdm_dev,
				    priv->mode, false);
	goto err_stop_phy_only;
err_stop_phy:
	airoha_xpon_tx_enable(priv, false);
err_stop_phy_only:
	airoha_xpon_phy_stop(priv->dev, priv->phy, priv->mode,
			     &priv->phy_initialized, &priv->phy_powered);
	return ret;
err_disable_frontend:
	airoha_xpon_tx_enable(priv, false);
	return ret;
}

static void epon_disable(struct xpon_priv *priv)
{
	int idx, ret;

	airoha_xpon_tx_enable(priv, false);

	if (!READ_ONCE(priv->mac_enabled)) {
		if (airoha_ieee_is_xepon(priv)) {
			airoha_xepon_irq_mask(priv);
			cancel_work_sync(&priv->xepon_channel_work);
			if (priv->phy_initialized || priv->phy_powered)
				airoha_xpon_phy_stop(priv->dev, priv->phy,
						     priv->mode,
						     &priv->phy_initialized,
						     &priv->phy_powered);
		}
		return;
	}

	dev_info(priv->dev,
		 "stopping EPON MAC: registered_llids=%d glb_cfg=%#08x\n",
		 priv->registered_llids, epon_read(priv, EPON_GLB_CFG));
	WRITE_ONCE(priv->mac_enabled, false);
	cancel_delayed_work_sync(&priv->phy_link_work);
	WRITE_ONCE(priv->phy_link_known, false);
	WRITE_ONCE(priv->phy_link_up, false);
	epon_write(priv, EPON_INT_EN, 0);
	if (airoha_ieee_is_xepon(priv))
		airoha_xepon_irq_mask(priv);
	epon_write(priv, EPON_INT_STATUS, ~0U);
	if (priv->mac_irq >= 0)
		synchronize_irq(priv->mac_irq);
	epon_write(priv, EPON_GLB_CFG,
		   epon_read(priv, EPON_GLB_CFG) | GLB_CFG_TXMBI_STOP |
			   GLB_CFG_RXMBI_STOP);
	ret = airoha_xpon_set_fe_datapath(priv->dev, priv->gdm_dev,
					  priv->mode, false);
	if (ret)
		dev_warn(priv->dev, "failed to disable EPON datapath: %d\n",
			 ret);

	/*
	 * The vendor EPON stop retires every GDM2 channel once the receive
	 * channels and hardware forwards are off. That covers any LLID still
	 * waiting for its own retire.
	 */
	cancel_work_sync(&priv->epon_retire_work);
	cancel_work_sync(&priv->xepon_channel_work);
	priv->xepon_hw_channels = 0;
	priv->epon_retire_llids = 0;
	airoha_eth_xpon_retire_all(priv->gdm_dev);

	airoha_xpon_phy_stop(priv->dev, priv->phy, priv->mode,
			     &priv->phy_initialized, &priv->phy_powered);

	for (idx = 0; idx < airoha_ieee_llid_count(priv); idx++) {
		priv->llid[idx].state = AIROHA_EPON_LLID_WAIT;
		priv->llid[idx].valid = false;
		xpon_link_report(priv->xpon, idx + 1, 0, XPON_LINK_DISABLED,
				 test_bit(idx, &priv->epon_enabled_links));
	}
	priv->registered_llids = 0;
	airoha_xpon_update_netdev_link(priv, false);
	dev_info(priv->dev, "EPON MAC stopped: glb_cfg=%#08x\n",
		 epon_read(priv, EPON_GLB_CFG));
}

/* ---------- GDM2 xPON lifecycle ---------- */

static int epon_link_start(void *data)
{
	struct xpon_priv *priv = data;
	int ret;

	if (READ_ONCE(priv->started))
		return 0;
	WRITE_ONCE(priv->started, true);
	airoha_xpon_update_netdev_link(priv, false);
	ret = airoha_xpon_tx_rearm(priv);
	if (!ret)
		ret = epon_enable(priv);
	if (!ret)
		WRITE_ONCE(priv->optical_active, true);

	if (ret)
		WRITE_ONCE(priv->started, false);

	return ret;
}

static void epon_link_stop(void *data)
{
	struct xpon_priv *priv = data;

	if (!READ_ONCE(priv->started))
		return;
	WRITE_ONCE(priv->started, false);
	airoha_xpon_update_netdev_link(priv, false);
	/* Keep optical activation alive while userspace cycles pon0. */
}

static const struct airoha_xpon_link_ops epon_link_ops = {
	.start = epon_link_start,
	.stop = epon_link_stop,
	.mac_irq = airoha_xpon_qdma_mac_irq,
	.data_rx = airoha_xpon_data_rx,
};

static bool airoha_xpon_is_gpon(struct xpon_priv *priv)
{
	return priv->mode == XPON_MODE_GPON;
}

static const struct airoha_xpon_link_ops *
airoha_xpon_get_link_ops(struct xpon_priv *priv)
{
	if (airoha_xpon_is_gpon(priv))
		return &gpon_link_ops;

	return &epon_link_ops;
}

static int airoha_gpon_prepare(struct platform_device *pdev,
				 struct xpon_priv *priv)
{
	struct device *dev = &pdev->dev;
	int ret;

	if (!priv->gpon_reg)
		return dev_err_probe(dev, -EINVAL,
				     "missing GPON register window\n");

	/* The FSM synchronously drains OMCI work queued on system_wq during
	 * session teardown. It is not part of the memory-reclaim path, so do
	 * not mark it WQ_MEM_RECLAIM: a reclaim worker must not flush a
	 * non-reclaim workqueue.
	 */
	priv->fsm_wq = alloc_ordered_workqueue("%s-gpon-fsm", 0, dev_name(dev));
	if (!priv->fsm_wq)
		return -ENOMEM;

	mutex_init(&priv->tcont_lock);
	mutex_init(&priv->omci_profile_lock);
	mutex_init(&priv->omci_config_lock);
	mutex_init(&priv->link_state_lock);
	bitmap_zero(priv->service_gems, GPON_MAX_GEM_ID);
	bitmap_zero(priv->encrypted_gems, GPON_MAX_GEM_ID);
	memset(priv->tcont_alloc_id, 0xff, sizeof(priv->tcont_alloc_id));
	memset(priv->tcont_entity_id, 0xff, sizeof(priv->tcont_entity_id));

	INIT_WORK(&priv->irq_work, gpon_irq_work_fn);
	INIT_DELAYED_WORK(&priv->to1_work, gpon_to1_work_fn);
	INIT_DELAYED_WORK(&priv->to2_work, gpon_to2_work_fn);
	atomic_set(&priv->activation_restart_pending, 0);
	INIT_DELAYED_WORK(&priv->restart_work, gpon_restart_work_fn);
	atomic_set(&priv->pending_irqs, 0);

	/* Keep the Linux IRQ line enabled and quiesce the MAC at its source. */
	gpon_write(priv, GPON_INT_ENABLE, 0);
	gpon_write(priv, GPON_INT_STATUS, ~0U);

	ret = gpon_load_credentials(priv);
	if (ret)
		goto err_destroy_fsm_wq;

	priv->ber_interval_ms = 1000;
	spin_lock_init(&priv->bip_lock);
	timer_setup(&priv->ber_timer, gpon_ber_timer_fn, 0);

	priv->ploam = ploam_alloc(&gpon_ploam_ops, priv, priv->hw_sn,
				  priv->hw_passwd);
	if (!priv->ploam) {
		ret = -ENOMEM;
		goto err_destroy_fsm_wq;
	}

	return 0;

err_destroy_fsm_wq:
	destroy_workqueue(priv->fsm_wq);
	priv->fsm_wq = NULL;
	return ret;
}

static void airoha_xpon_cleanup_gpon(struct xpon_priv *priv)
{
	ploam_free(priv->ploam);
	priv->ploam = NULL;

	if (priv->fsm_wq) {
		destroy_workqueue(priv->fsm_wq);
		priv->fsm_wq = NULL;
	}
}

static int airoha_epon_prepare(struct platform_device *pdev,
				 struct xpon_priv *priv)
{
	if (!priv->epon_reg)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "missing EPON register window\n");

	mutex_init(&priv->epon_dba_lock);
	priv->fsm_wq = alloc_ordered_workqueue("airoha-epon", WQ_MEM_RECLAIM);
	if (!priv->fsm_wq)
		return -ENOMEM;

	/* Keep the Linux IRQ line enabled and quiesce the MAC at its source. */
	epon_write(priv, EPON_INT_EN, 0);
	epon_write(priv, EPON_INT_STATUS, ~0U);
	INIT_WORK(&priv->epon_retire_work, epon_retire_work_fn);
	INIT_WORK(&priv->xepon_channel_work, airoha_xepon_channel_work);

	return 0;
}

static void airoha_xpon_cleanup_epon(struct xpon_priv *priv)
{
	if (!priv->fsm_wq)
		return;
	cancel_work_sync(&priv->epon_retire_work);
	cancel_work_sync(&priv->xepon_channel_work);
	destroy_workqueue(priv->fsm_wq);
	priv->fsm_wq = NULL;
}

/* hw_prepare() runs before the generic device is published.  The core may
 * still fail registration after this function succeeds, so keep workqueues
 * and PLOAM state on the parent device's devres stack as well.
 */
static void airoha_xpon_cleanup_legacy(void *data)
{
	struct xpon_priv *priv = data;

	if (priv->mode == XPON_MODE_GPON) {
		if (priv->fsm_wq || priv->ploam)
			airoha_xpon_cleanup_gpon(priv);
	} else if ((priv->mode == XPON_MODE_EPON ||
		    priv->mode == XPON_MODE_XEPON) && priv->fsm_wq) {
		airoha_xpon_cleanup_epon(priv);
	}
}

static int gpon_control_start(struct xpon_priv *priv)
{
	int ret;

	ret = airoha_eth_xpon_control_start(priv->gdm_dev);
	if (ret)
		return ret;
	ret = gpon_mac_start(priv);
	if (ret)
		airoha_eth_xpon_control_stop(priv->gdm_dev);
	return ret;
}

static void gpon_control_stop(struct xpon_priv *priv)
{
	gpon_mac_stop(priv);
	airoha_eth_xpon_control_stop(priv->gdm_dev);
}

static int airoha_gpon_omci_transport_xmit(void *data, struct sk_buff *skb,
					   u16 port_id)
{
	struct xpon_priv *priv = data;

	if (!netif_running(priv->gdm_dev))
		return -ENETDOWN;

	return airoha_eth_xmit_xpon_oam(priv->gdm_dev, skb, 0, port_id);
}

static const struct airoha_gpon_omci_hw_ops airoha_gpon_omci_hw_ops = {
	.xmit = airoha_gpon_omci_transport_xmit,
	.get_ani_topology = airoha_gpon_omci_hw_get_ani_topology,
	.set_tcont = airoha_gpon_omci_hw_set_tcont,
	.set_gem_port = airoha_gpon_omci_hw_set_gem_port,
	.set_uni = airoha_gpon_omci_hw_set_uni,
	.validate_services = airoha_gpon_omci_hw_validate_services,
	.replace_service = airoha_gpon_omci_hw_replace_service,
	.delete_service = airoha_gpon_omci_hw_delete_service,
	.get_telemetry = airoha_gpon_omci_hw_get_telemetry,
	.set_olt_profile = airoha_gpon_omci_hw_set_olt_profile,
	.set_operational = airoha_gpon_omci_hw_set_operational,
	.config_changed = airoha_gpon_omci_hw_config_changed,
	.set_time_of_day = airoha_gpon_omci_hw_set_time_of_day,
};

static int airoha_gpon_set_admin(struct xpon_device *xpon, bool up)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);
	int ret = 0;

	if (!up)
		ret = airoha_xpon_tx_enable(priv, false);
	omci_device_set_admin(priv->omci.odev, up);
	return ret;
}

static void airoha_gpon_deactivate(struct xpon_device *xpon)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);

	/* Do not wait for FSM work while the core holds its policy lock. */
	atomic_set(&priv->activation_restart_pending, 1);
	mod_delayed_work(priv->fsm_wq, &priv->restart_work, 0);
}

static const struct xpon_activation_ops airoha_gpon_activation_ops = {
	.set_admin = airoha_gpon_set_admin,
	.deactivate = airoha_gpon_deactivate,
};

static int airoha_xpon_register_gpon_omci(struct xpon_priv *priv)
{
	int ret;

	priv->omci_handler.rx = airoha_gpon_omci_receive;
	priv->omci_handler.priv = &priv->omci;

	ret = airoha_eth_register_xpon_oam(priv->gdm_dev, &priv->omci_handler);
	if (ret)
		return ret;

	ret = airoha_gpon_omci_register(&priv->omci, priv->xpon,
					&airoha_gpon_omci_hw_ops,
					priv, &priv->identity, !!priv->tod);
	if (ret)
		goto err_unregister_oam;

	/*
	 * The OMCI device is zero-initialized. Publish O1 before the first
	 * PLOAM state callback so userspace never observes an invalid O0.
	 */
	airoha_gpon_omci_set_state(&priv->omci, GPON_O1_INITIAL);
	ret = gpon_control_start(priv);
	if (ret)
		goto err_unregister_oam;

	ret = xpon_device_activation_attach(priv->xpon,
					    &airoha_gpon_activation_ops);
	if (ret)
		goto err_stop_control;

	return 0;

err_stop_control:
	gpon_control_stop(priv);
err_unregister_oam:
	airoha_eth_unregister_xpon_oam(priv->gdm_dev, &priv->omci_handler);
	airoha_gpon_omci_unregister(&priv->omci);
	cancel_delayed_work_sync(&priv->restart_work);
	return ret;
}

static void airoha_xpon_unregister_gpon_omci(struct xpon_priv *priv)
{
	/* Cancel activation policy before quiescing its hardware callbacks. */
	xpon_device_activation_detach(priv->xpon);
	gpon_control_stop(priv);
	airoha_eth_unregister_xpon_oam(priv->gdm_dev, &priv->omci_handler);
	airoha_gpon_omci_unregister(&priv->omci);
	cancel_delayed_work_sync(&priv->restart_work);
}

static int airoha_xpon_resolve_endpoint(struct xpon_device *xpon,
					struct xpon_endpoint_config *cfg)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);
	unsigned long flags;
	int idx;

	if (cfg->type == XPON_ENDPOINT_LLID) {
		if (!cfg->link_id || cfg->link_id > airoha_ieee_llid_count(priv))
			return -EINVAL;
		idx = cfg->link_id - 1;
		spin_lock_irqsave(&priv->epon_lock, flags);
		if (!priv->llid[idx].valid) {
			spin_unlock_irqrestore(&priv->epon_lock, flags);
			return -ENOLINK;
		}
		cfg->channel = idx;
		cfg->wire_id = priv->llid[idx].value;
		spin_unlock_irqrestore(&priv->epon_lock, flags);
		return 0;
	}
	if (cfg->wire_id >= GPON_MAX_GEM_ID || !cfg->scheduler_id ||
	    cfg->scheduler_id == 0xffff)
		return -EINVAL;
	if (!airoha_eth_xpon_has_gem_service(priv->gdm_dev, cfg->wire_id))
		return -ENOLINK;
	mutex_lock(&priv->tcont_lock);
	idx = gpon_find_tcont_alloc_locked(priv, cfg->scheduler_id);
	mutex_unlock(&priv->tcont_lock);
	if (idx < 0)
		return -ENOLINK;
	cfg->channel = idx;
	return 0;
}

static netdev_tx_t
airoha_xpon_endpoint_xmit(struct xpon_device *xpon, struct sk_buff *skb,
			  const struct xpon_endpoint_config *cfg)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);

	return airoha_eth_xmit_xpon_data(
		priv->gdm_dev, skb, cfg->channel,
		cfg->type == XPON_ENDPOINT_GEM ? cfg->wire_id : 0, cfg->queue);
}

static int airoha_xpon_oam_xmit(struct xpon_device *xpon, struct sk_buff *skb,
				u32 id)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);

	if (!airoha_ieee_mode_supported(priv))
		return -EOPNOTSUPP;
	if (!id || id > airoha_ieee_llid_count(priv))
		return -EINVAL;
	return airoha_eth_xmit_xpon_oam(priv->gdm_dev, skb, id - 1, 0);
}

static int airoha_epon_link_set(struct xpon_device *xpon, u32 id, bool enable)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);
	unsigned long flags;
	u32 status;
	int idx = id - 1;

	if (!airoha_ieee_mode_supported(priv))
		return -EOPNOTSUPP;
	if (!id || id > airoha_ieee_llid_count(priv))
		return -EINVAL;
	spin_lock_irqsave(&priv->epon_lock, flags);
	if (enable) {
		set_bit(idx, &priv->epon_enabled_links);
		if (!priv->llid[idx].valid) {
			priv->llid[idx].state = AIROHA_EPON_LLID_REGISTERING;
			epon_llid_set_registering(priv, idx);
			xpon_link_report(xpon, id, 0, XPON_LINK_REGISTERING,
					 true);
		}
	} else {
		clear_bit(idx, &priv->epon_enabled_links);
		if (priv->llid[idx].valid)
			epon_discv_cmd(priv,
				       DSCVRY_MPCP_REG_REQ |
					       DSCVRY_RGSTR_REQ_FLG,
				       idx);
		epon_llid_drop(priv, idx);
		priv->llid[idx].state = AIROHA_EPON_LLID_WAIT;
		status = epon_llid_sts(priv, idx);
		status &= ~(LLID_STS_VALID | GENMASK(31, 30));
		epon_llid_sts_write(priv, idx, status);
		xpon_link_report(xpon, id, 0, XPON_LINK_DISABLED, false);
	}
	spin_unlock_irqrestore(&priv->epon_lock, flags);
	if (!enable)
		flush_work(&priv->epon_retire_work);
	return 0;
}

static int airoha_epon_report(struct xpon_device *xpon, u32 id,
			      struct xpon_report_config *cfg, bool write)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);
	u32 cmd, value, rpt, reg = EPON_RPT_CFG;
	u32 slot = id - 1;
	unsigned int shift = slot * 2;
	int ret;

	if (!airoha_ieee_mode_supported(priv))
		return -EOPNOTSUPP;
	if (!READ_ONCE(priv->mac_enabled))
		return -ENOLINK;
	if (!id || id > airoha_ieee_llid_count(priv))
		return -EINVAL;
	if (cfg->threshold_tq > U16_MAX)
		return -ERANGE;

	if (airoha_ieee_is_xepon(priv)) {
		/* EN7580 xpon_10g: three separate report-set banks. */
		if (slot >= 16) {
			reg = XEPON_EN7580_RPT_CFG3;
			shift = (slot - 16) * 2;
		} else if (slot >= 8) {
			reg = XEPON_EN7580_RPT_CFG2;
			shift = (slot - 8) * 2;
		}
	}

	/* Each command is an indirect MAC transaction, not a per-LLID
	 * register. Keep the high LLID selection and the command atomic
	 * with respect to other control-plane callers.
	 */
	mutex_lock(&priv->epon_dba_lock);
	if (airoha_ieee_is_xepon(priv))
		epon_write(priv, XEPON_EN7580_RPT_QTHLD_CFG2, slot / 8);
	cmd = ((slot & 7) << 3) | (cfg->set << 6) | cfg->queue;
	if (write)
		cmd |= BIT(31) | (cfg->threshold_tq << 8);
	epon_write(priv, EPON_RPT_QTHLD_CFG, cmd);
	ret = readl_poll_timeout(priv->epon_reg + EPON_RPT_QTHLD_CFG,
				 value, value & BIT(30), 1, 100);
	if (ret)
		goto out;
	rpt = epon_read(priv, reg);
	if (write) {
		rpt &= ~(3U << shift);
		rpt |= cfg->sets << shift;
		epon_write(priv, reg, rpt);
	} else {
		cfg->threshold_tq = FIELD_GET(GENMASK(23, 8), value);
		cfg->sets = (rpt >> shift) & 3;
	}
out:
	mutex_unlock(&priv->epon_dba_lock);
	return ret;
}

static int airoha_epon_report_get(struct xpon_device *xpon, u32 id,
				  struct xpon_report_config *cfg)
{
	return airoha_epon_report(xpon, id, cfg, false);
}

static int airoha_epon_report_set(struct xpon_device *xpon, u32 id,
				  const struct xpon_report_config *cfg)
{
	struct xpon_report_config tmp = *cfg;

	return airoha_epon_report(xpon, id, &tmp, true);
}

static int airoha_xpon_get_current_mode(struct xpon_device *xpon,
					 enum xpon_mode *current_mode)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);
	u32 value;
	int ret;

	/* wan_mode_mask is a BIT MASK, not a register offset. */
	ret = regmap_read(priv->scu, XPON_SCU_WAN_CONF, &value);
	if (ret)
		return ret;
	value &= priv->match_data->wan_mode_mask;

	switch (value) {
	case XPON_SCU_WAN_MODE_GPON:
	case XPON_SCU_WAN_MODE_GPON_SYM:
		*current_mode = XPON_MODE_GPON;
		break;
	case XPON_SCU_WAN_MODE_EPON:
	case XPON_SCU_WAN_MODE_TURBO_EPON:
		*current_mode = XPON_MODE_EPON;
		break;
	case XPON_SCU_WAN_MODE_XEPON_10G_1G:
	case XPON_SCU_WAN_MODE_XEPON_10G_10G:
	case XPON_SCU_WAN_MODE_XEPON_1G_1G:
		*current_mode = XPON_MODE_XEPON;
		break;
	case XPON_SCU_WAN_MODE_XGPON:
		*current_mode = XPON_MODE_XGPON;
		break;
	case XPON_SCU_WAN_MODE_XGSPON:
		*current_mode = XPON_MODE_XGSPON;
		break;
	case XPON_SCU_WAN_MODE_NGPON2_10G_10G:
	case XPON_SCU_WAN_MODE_NGPON2_10G_2G:
	case XPON_SCU_WAN_MODE_NGPON2_2G_2G:
		*current_mode = XPON_MODE_NGPON2;
		break;
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

static int airoha_itu_prepare_xgspon(struct xpon_priv *priv);

static int airoha_itu_prepare(struct xpon_priv *priv, enum xpon_mode mode)
{
	switch (mode) {
	case XPON_MODE_GPON:
		return airoha_gpon_prepare(to_platform_device(priv->dev), priv);
	case XPON_MODE_XGSPON:
		return airoha_itu_prepare_xgspon(priv);
	default:
		return -EOPNOTSUPP;
	}
}

static int airoha_ieee_prepare(struct xpon_priv *priv, enum xpon_mode mode)
{
	if (mode == XPON_MODE_XEPON) {
		int ret;

		ret = airoha_xepon_prepare(priv);
		if (ret)
			return ret;
		ret = airoha_epon_prepare(to_platform_device(priv->dev), priv);
		if (ret) {
			airoha_xpon_phy_stop(priv->dev, priv->phy, priv->mode,
					     &priv->phy_initialized, &priv->phy_powered);
			reset_control_assert(priv->mac_reset);
		}
		return ret;
	}
	if (mode != XPON_MODE_EPON)
		return -EOPNOTSUPP;

	return airoha_epon_prepare(to_platform_device(priv->dev), priv);
}

static int airoha_xpon_prepare(struct xpon_device *xpon, enum xpon_mode mode)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);
	int ret;

	/* A running mode cannot be switched by simply writing WAN_CONF. */
	if (mode != priv->mode)
		return -EOPNOTSUPP;

	/* The 1G MAC selects its WAN mux before any GPON/EPON register
	 * accesses. XGS-PON must assert MAC reset before switching the mux;
	 * its helper therefore owns the WAN_CONF write.
	 */
	if (mode == XPON_MODE_GPON || mode == XPON_MODE_EPON) {
		ret = airoha_xpon_select_wan(priv->scu, priv->match_data, mode);
		if (ret)
			return dev_err_probe(priv->dev, ret,
					     "failed to select xPON WAN mode\n");
	}

	switch (mode) {
	case XPON_MODE_GPON:
	case XPON_MODE_XGSPON:
		ret = airoha_itu_prepare(priv, mode);
		break;
	case XPON_MODE_EPON:
	case XPON_MODE_XEPON:
		ret = airoha_ieee_prepare(priv, mode);
		break;
	default:
		return -EOPNOTSUPP;
	}
	if (ret)
		return ret;

	/* GPON/EPON cleanup is normally done by remove(), but must also run
	 * if any later step in xpon_device_register_allocated() fails.
	 */
	if (mode != XPON_MODE_XGSPON)
		return devm_add_action_or_reset(priv->dev,
				airoha_xpon_cleanup_legacy, priv);

	return 0;
}

static int airoha_epon_oam_xmit(struct xpon_oam *oam, struct sk_buff *skb,
				u8 index)
{
	struct xpon_priv *priv = xpon_oam_priv(oam);

	return airoha_eth_xmit_xpon_oam(priv->gdm_dev, skb, index, 0);
}

static const struct xpon_oam_ops airoha_epon_oam_ops = {
	.xmit = airoha_epon_oam_xmit,
};

static bool airoha_epon_oam_rx(void *data, struct sk_buff *skb, u8 channel,
			       u16 wire_id, u32 flags)
{
	struct xpon_priv *priv = data;

	if (flags & AIROHA_XPON_OAM_RX_F_CRC_ERROR)
		dev_kfree_skb_any(skb);
	else
		xpon_oam_receive(priv->oam, skb, channel);
	return true;
}

static int airoha_xpon_register_epon_oam(struct xpon_priv *priv)
{
	int ret;

	priv->oam = xpon_oam_register(priv->xpon, &airoha_epon_oam_ops, priv);
	if (IS_ERR(priv->oam)) {
		ret = PTR_ERR(priv->oam);
		priv->oam = NULL;
		return ret;
	}
	priv->omci_handler.rx = airoha_epon_oam_rx;
	priv->omci_handler.priv = priv;
	ret = airoha_eth_register_xpon_oam(priv->gdm_dev, &priv->omci_handler);
	if (ret)
		goto unregister;
	ret = airoha_eth_xpon_control_start(priv->gdm_dev);
	if (ret)
		goto detach;
	return 0;
detach:
	airoha_eth_unregister_xpon_oam(priv->gdm_dev, &priv->omci_handler);
unregister:
	xpon_oam_unregister(priv->oam);
	priv->oam = NULL;
	return ret;
}

static void airoha_xpon_unregister_epon_oam(struct xpon_priv *priv)
{
	if (!priv->oam)
		return;
	airoha_eth_unregister_xpon_oam(priv->gdm_dev, &priv->omci_handler);
	airoha_eth_xpon_control_stop(priv->gdm_dev);
	xpon_oam_unregister(priv->oam);
	priv->oam = NULL;
}

static bool airoha_xpon_is_xgspon(const struct xpon_priv *priv)
{
	return priv->mode == XPON_MODE_XGSPON;
}

static void airoha_xgspon_quiesce(struct xpon_priv *pon)
{
	airoha_xgspon_write(pon, XGSPON_MAC_INT_ENABLE, 0);
	/* Disable automatic serial-number and registration responses. */
	airoha_xgspon_write(pon, XGSPON_MAC_PLOAMU_CTRL,
			    XGSPON_MAC_PLOAMU_SW_CTRL);
	airoha_xgspon_write(pon, XGSPON_MAC_DYING_GASP_CTRL, 0);
	airoha_xgspon_write(pon, XGSPON_MAC_US_PROF_VLD, 0);
	airoha_xgspon_write(pon, XGSPON_MAC_ONU_ID,
			    XGSPON_PLOAM_ONU_ID_UNASSIGNED);
	airoha_xgspon_write(pon, XGSPON_MAC_ACTIVATION_ST,
			    XGSPON_MAC_STATE_O1);
	airoha_xgspon_write(pon, XGSPON_MAC_MBI_MPI_STOP,
			    XGSPON_MAC_STOP_MASK);
	/* Flush the posted writes before reset or resource teardown. */
	airoha_xgspon_read(pon, XGSPON_MAC_MBI_MPI_STOP);
}

static void airoha_xgspon_reset(void *data)
{
	struct xpon_priv *pon = data;
	int ret;

	if (pon->xgspon_accessible) {
		airoha_xgspon_quiesce(pon);
		airoha_xgspon_write(pon, XGSPON_MAC_SW_RST, 0);
		airoha_xgspon_read(pon, XGSPON_MAC_SW_RST);
	}
	pon->xgspon_accessible = false;
	ret = reset_control_assert(pon->mac_reset);
	if (ret)
		dev_warn(pon->dev, "failed to hold XGS-PON MAC reset: %d\n", ret);
}

static int airoha_xgspon_wait(struct xpon_priv *pon, u32 reg,
			      u32 mask, unsigned int timeout_us)
{
	u32 value;

	return read_poll_timeout_atomic(airoha_xgspon_read, value,
					(value & mask) == mask, 1, timeout_us,
					false, pon, reg);
}

static int airoha_xgspon_init_tables(struct xpon_priv *pon)
{
	unsigned long deadline;
	u32 command;
	int i, ret;

	/* All 32 T-CONTs use the indirect command interface on EN7580. */
	for (i = 0; i < XGSPON_MAC_TCONTS; i++) {
		command = XGSPON_MAC_TCONT_WRITE |
			  FIELD_PREP(XGSPON_MAC_TCONT_INDEX, i) |
			  XGSPON_PLOAM_ONU_ID_UNASSIGNED;
		airoha_xgspon_write(pon, XGSPON_MAC_TCONT_ID_CFG, command);
		ret = airoha_xgspon_wait(pon, XGSPON_MAC_TCONT_ID_STS,
					 XGSPON_MAC_CMD_DONE,
					XGSPON_MAC_CMD_TIMEOUT_US);
		if (ret)
			return dev_err_probe(pon->dev, ret,
					     "T-CONT %d clear timed out\n", i);
	}

	/* Follow gponDevResetGemInfo(), rather than the unused GEM_TBL_INIT. */
	deadline = jiffies + msecs_to_jiffies(XGSPON_MAC_GEM_TIMEOUT_MS);
	for (i = 0; i < XGSPON_MAC_GEM_IDS; i++) {
		command = XGSPON_MAC_GEM_WRITE |
			  XGSPON_MAC_GEM_UNICAST | i;
		airoha_xgspon_write(pon, XGSPON_MAC_GEM_PORT_CFG, command);
		ret = airoha_xgspon_wait(pon, XGSPON_MAC_GEM_PORT_STS,
					 XGSPON_MAC_CMD_DONE,
					XGSPON_MAC_CMD_TIMEOUT_US);
		if (ret || time_after(jiffies, deadline))
			return dev_err_probe(pon->dev, -ETIMEDOUT,
					     "XGEM %d clear timed out (cfg %#x, status %#x)\n", i,
					     airoha_xgspon_read(pon, XGSPON_MAC_GEM_PORT_CFG),
					     airoha_xgspon_read(pon, XGSPON_MAC_GEM_PORT_STS));
		if (!(i & 0xff))
			cond_resched();
	}

	/* Start both tables together, as in gponDevGemMibTablesInit(). */
	airoha_xgspon_write(pon, XGSPON_MAC_MIB_TBL_CONFIG,
			    XGSPON_MAC_TABLE_START);
	airoha_xgspon_write(pon, XGSPON_MAC_GPIDX_TBL_INIT,
			    XGSPON_MAC_TABLE_START);
	ret = airoha_xgspon_wait(pon, XGSPON_MAC_MIB_TBL_CONFIG,
				 XGSPON_MAC_TABLE_DONE,
				XGSPON_MAC_TABLE_TIMEOUT_US);
	if (ret)
		return dev_err_probe(pon->dev, ret, "MIB table init timed out\n");
	ret = airoha_xgspon_wait(pon, XGSPON_MAC_GPIDX_TBL_INIT,
				 XGSPON_MAC_TABLE_DONE,
				XGSPON_MAC_TABLE_TIMEOUT_US);
	if (ret)
		return dev_err_probe(pon->dev, ret, "GPIDX table init timed out\n");

	return 0;
}

static int airoha_xgspon_prepare(struct xpon_priv *pon)
{
	u32 value;
	int ret;

	airoha_xgspon_write(pon, XGSPON_MAC_SW_RST, 0);
	airoha_xgspon_read(pon, XGSPON_MAC_SW_RST);
	udelay(1);
	airoha_xgspon_write(pon, XGSPON_MAC_SW_RST, XGSPON_MAC_RST_N);
	ret = airoha_xgspon_wait(pon, XGSPON_MAC_SW_RST,
				 XGSPON_MAC_RST_N,
				XGSPON_MAC_CMD_TIMEOUT_US);
	if (ret)
		return dev_err_probe(pon->dev, ret, "MAC reset release timed out\n");

	airoha_xgspon_quiesce(pon);
	/* Reject an inaccessible or incorrectly mapped MAC before table commands. */
	if (airoha_xgspon_read(pon, XGSPON_MAC_INT_ENABLE) ||
	    airoha_xgspon_read(pon, XGSPON_MAC_ONU_ID) !=
	    XGSPON_PLOAM_ONU_ID_UNASSIGNED ||
	    (airoha_xgspon_read(pon, XGSPON_MAC_MBI_MPI_STOP) &
	     XGSPON_MAC_STOP_MASK) != XGSPON_MAC_STOP_MASK ||
	    !(airoha_xgspon_read(pon, XGSPON_MAC_PLOAMU_CTRL) &
	      XGSPON_MAC_PLOAMU_SW_CTRL))
		return dev_err_probe(pon->dev, -EIO, "MAC quiesce readback failed\n");
	airoha_xgspon_write(pon, XGSPON_MAC_INT_STATUS, U32_MAX);
	airoha_xgspon_write(pon, XGSPON_MAC_US_AES_KEY_CTRL, 0);
	airoha_xgspon_write(pon, XGSPON_MAC_DS_AES_KEY_VLD, 0);
	airoha_xgspon_write(pon, XGSPON_MAC_RSP_TIME,
			    XGSPON_MAC_RSP_TIME_DEFAULT);
	value = airoha_xgspon_read(pon, XGSPON_MAC_IDLE_GEM_CTRL);
	value &= ~XGSPON_MAC_IDLE_THRESHOLD;
	value |= FIELD_PREP(XGSPON_MAC_IDLE_THRESHOLD,
			    XGSPON_MAC_IDLE_DEFAULT);
	airoha_xgspon_write(pon, XGSPON_MAC_IDLE_GEM_CTRL, value);

	return airoha_xgspon_init_tables(pon);
}

/* The key engine and key banks use numeric, least-significant-word-first
 * registers. FIFO words instead carry the first wire octet in bits 31:24.
 */
static void airoha_xgspon_key_copy(struct xpon_priv *pon, u32 dst, u32 src)
{
	int i;

	for (i = 0; i < 4; i++)
		airoha_xgspon_write(pon, dst + i * 4,
				    airoha_xgspon_read(pon, src + i * 4));
}

static int airoha_xgspon_key_generate(struct xpon_priv *pon, u32 command,
				      u32 destination)
{
	int ret;

	airoha_xgspon_write(pon, XGSPON_MAC_INT_STATUS,
			    XGSPON_MAC_INT_KEY_DONE);
	airoha_xgspon_write(pon, XGSPON_MAC_KEY_GEN, command);
	ret = airoha_xgspon_wait(pon, XGSPON_MAC_INT_STATUS,
				 XGSPON_MAC_INT_KEY_DONE,
				 XGSPON_MAC_CMD_TIMEOUT_US);
	if (ret)
		return ret;
	airoha_xgspon_write(pon, XGSPON_MAC_INT_STATUS,
			    XGSPON_MAC_INT_KEY_DONE);
	if (destination)
		airoha_xgspon_key_copy(pon, destination,
				       command == BIT(0) ? XGSPON_MAC_REGMSK :
							   XGSPON_MAC_HW_GENK);
	return 0;
}

static int airoha_xgspon_integrity_init(struct xpon_priv *pon)
{
	/* SDK default MSK for the all-zero Registration_ID. */
	static const u8 default_msk[16] = {
		0x24, 0x37, 0xbe, 0x54, 0xe9, 0x5e, 0x6e, 0xe3,
		0x53, 0x8b, 0xb1, 0xb4, 0xb5, 0xd4, 0x32, 0xeb,
	};
	int i, ret;

	pon->xgspon_keys_ready = false;
	airoha_xgspon_write(pon, XGSPON_MAC_VENDOR_ID,
			    get_unaligned_be32(pon->identity.serial_number));
	airoha_xgspon_write(pon, XGSPON_MAC_VS_SN,
			    get_unaligned_be32(pon->identity.serial_number + 4));
	for (i = 0; i < 9; i++)
		airoha_xgspon_write(pon, XGSPON_MAC_REG_ID + i * 4,
				    get_unaligned_be32(pon->xgspon_reg_id + (8 - i) * 4));
	for (i = 0; i < 4; i++) {
		airoha_xgspon_write(pon, XGSPON_MAC_MSK + i * 4,
				    get_unaligned_be32(default_msk + (3 - i) * 4));
		airoha_xgspon_write(pon, XGSPON_MAC_PIK1 + i * 4, 0x55555555);
	}
	/* Default key group 1, then the actual Registration_ID key group 0. */
	ret = airoha_xgspon_key_generate(pon, BIT(1), 0);
	if (ret)
		return ret;
	ret = airoha_xgspon_key_generate(pon, BIT(2), XGSPON_MAC_OIK1);
	if (ret)
		return ret;
	ret = airoha_xgspon_key_generate(pon, BIT(4), XGSPON_MAC_KEK1);
	if (ret)
		return ret;
	ret = airoha_xgspon_key_generate(pon, BIT(0), XGSPON_MAC_MSK);
	if (ret)
		return ret;
	ret = airoha_xgspon_key_generate(pon, BIT(1), 0);
	if (ret)
		return ret;
	ret = airoha_xgspon_key_generate(pon, BIT(2), XGSPON_MAC_OIK0);
	if (ret)
		return ret;
	ret = airoha_xgspon_key_generate(pon, BIT(3), XGSPON_MAC_PIK0);
	if (ret)
		return ret;
	ret = airoha_xgspon_key_generate(pon, BIT(4), XGSPON_MAC_KEK0);
	if (ret)
		return ret;
	airoha_xgspon_write(pon, XGSPON_MAC_SW_SET_KIDX,
			    XGSPON_MAC_DEFAULT_KEYS);
	/* Enforce MIC rejection in hardware before trusting any FIFO body.
	 * The SDK does not document the polarity of the trailing status bit.
	 */
	airoha_xgspon_write(pon, XGSPON_MAC_EPDROP_EN, XGSPON_MAC_DROP_BAD_MIC);
	if (!(airoha_xgspon_read(pon, XGSPON_MAC_EPDROP_EN) &
	      XGSPON_MAC_DROP_BAD_MIC))
		return -EIO;
	pon->xgspon_keys_ready = true;
	airoha_xgspon_write(pon, XGSPON_MAC_FIFO_ERR_STS, XGSPON_MAC_PLOAM_FIFO_ERRORS);
	airoha_xgspon_write(pon, XGSPON_MAC_FIFO_ERR_ENABLE, XGSPON_MAC_PLOAM_FIFO_ERRORS);
	return 0;
}

static int airoha_xgspon_session_reset(void *data)
{
	struct xpon_priv *pon = data;
	int ret;

	mutex_lock(&pon->xgspon_lock);
	pon->xgspon_keys_ready = false;
	ret = airoha_xpon_tx_enable(pon, false);
	if (ret)
		goto quiesce;
	ret = airoha_xgspon_prepare(pon);
	if (!ret)
		ret = airoha_xgspon_integrity_init(pon);
	memset(pon->xgspon_alloc_id, 0xff, sizeof(pon->xgspon_alloc_id));
	pon->xgspon_onu_id = XGSPON_PLOAM_ONU_ID_UNASSIGNED;
	pon->xgspon_state = AIROHA_XGSPON_O1;
quiesce:
	if (ret)
		airoha_xgspon_quiesce(pon);
	mutex_unlock(&pon->xgspon_lock);
	return ret;
}

static int airoha_xgspon_mac_set_state(void *data,
				       enum airoha_xgspon_state state)
{
	struct xpon_priv *pon = data;
	bool transmitting = state == AIROHA_XGSPON_O2_3 ||
			    state == AIROHA_XGSPON_O4;
	int ret;

	/* Keep O5 unavailable until the GDM/QDMA OMCC transport is connected. */
	if (state == AIROHA_XGSPON_O5)
		return -EOPNOTSUPP;
	mutex_lock(&pon->xgspon_lock);
	if (transmitting && (!pon->xgspon_running || !pon->xgspon_keys_ready)) {
		ret = -ENETDOWN;
		goto out;
	}
	if (transmitting && pon->xgspon_state != AIROHA_XGSPON_O2_3 &&
	    pon->xgspon_state != AIROHA_XGSPON_O4) {
		ret = airoha_xpon_tx_rearm(pon);
		if (ret)
			goto out;
	}
	ret = airoha_xpon_tx_enable(pon, transmitting);
	if (ret)
		goto out;
	/* MBI remains stopped. Only release the PHY-facing MPI for PLOAM. */
	airoha_xgspon_write(pon, XGSPON_MAC_MBI_MPI_STOP,
			    transmitting ? XGSPON_MAC_MBI_RX_STOP |
						   XGSPON_MAC_MBI_TX_STOP :
					   XGSPON_MAC_STOP_MASK);
	airoha_xgspon_write(pon, XGSPON_MAC_ACTIVATION_ST, state);
	/* The MAC answers SN/ranging grants at their hardware deadlines. */
	airoha_xgspon_write(pon, XGSPON_MAC_PLOAMU_CTRL,
			    transmitting ? 0 : XGSPON_MAC_PLOAMU_SW_CTRL);
	pon->xgspon_state = state;
	airoha_xgspon_write(pon, XGSPON_MAC_INT_ENABLE,
			    pon->xgspon_running ? XGSPON_MAC_INT_MASK : 0);
out:
	mutex_unlock(&pon->xgspon_lock);
	return ret;
}

static int
airoha_xgspon_mac_set_profile(void *data,
			      const struct xgspon_ploam_burst_profile *profile)
{
	struct xpon_priv *pon = data;
	struct airoha_xpon_phy_burst_profile phy_profile = {
		.index = profile->index,
		.preamble_len = profile->preamble_len,
		.delimiter_len = profile->delimiter_len,
		.preamble_repeat = profile->preamble_repeat,
		.fec = profile->fec,
	};
	u32 reg, value, shift;
	int ret;

	if (profile->index >= AIROHA_XGSPON_PROFILES ||
	    profile->line_rate != XGSPON_PLOAM_LINE_RATE_XGSPON)
		return -EINVAL;
	memcpy(phy_profile.preamble, profile->preamble,
	       sizeof(phy_profile.preamble));
	memcpy(phy_profile.delimiter, profile->delimiter,
	       sizeof(phy_profile.delimiter));
	mutex_lock(&pon->xgspon_lock);
	/* Invalidate before replacing a profile that the scheduler may select. */
	value = airoha_xgspon_read(pon, XGSPON_MAC_US_PROF_VLD);
	value &= ~BIT(profile->index * 8);
	airoha_xgspon_write(pon, XGSPON_MAC_US_PROF_VLD, value);
	ret = airoha_xpon_phy_set_xgspon_profile(pon->phy, &phy_profile);
	if (ret)
		goto out;
	reg = XGSPON_MAC_PROF_LEN + (profile->index / 2) * 4;
	shift = (profile->index % 2) * 16;
	value = airoha_xgspon_read(pon, reg) & ~(0xffffU << shift);
	value |= (profile->preamble_len * profile->preamble_repeat +
		  profile->delimiter_len)
		 << shift;
	airoha_xgspon_write(pon, reg, value);
	airoha_xgspon_write(pon, XGSPON_MAC_PON_TAG,
			    get_unaligned_be32(profile->pon_tag + 4));
	airoha_xgspon_write(pon, XGSPON_MAC_PON_TAG + 4,
			    get_unaligned_be32(profile->pon_tag));
	shift = profile->index * 8;
	value = airoha_xgspon_read(pon, XGSPON_MAC_US_PROF_VLD);
	value &= ~(0xffU << shift);
	value |= (1U | (u32)profile->version << 4) << shift;
	airoha_xgspon_write(pon, XGSPON_MAC_US_PROF_VLD, value);
out:
	mutex_unlock(&pon->xgspon_lock);
	return ret;
}

static int airoha_xgspon_mac_set_onu_id(void *data, u16 onu_id)
{
	struct xpon_priv *pon = data;

	if (!xgspon_ploam_is_assignable(onu_id))
		return -EINVAL;
	mutex_lock(&pon->xgspon_lock);
	airoha_xgspon_write(pon, XGSPON_MAC_ONU_ID,
			    XGSPON_MAC_ONU_VALID | onu_id);
	pon->xgspon_onu_id = onu_id;
	mutex_unlock(&pon->xgspon_lock);
	return 0;
}

static int airoha_xgspon_mac_set_eqd(void *data, u32 eqd)
{
	struct xpon_priv *pon = data;

	/* XGS-PON timing runs at four times the PLOAM EqD reference rate. */
	if (eqd > U32_MAX / 4)
		return -ERANGE;
	mutex_lock(&pon->xgspon_lock);
	airoha_xgspon_write(pon, XGSPON_MAC_EQD, eqd << 2);
	mutex_unlock(&pon->xgspon_lock);
	return 0;
}

static int airoha_xgspon_mac_set_alloc_id(void *data, u16 alloc_id, bool valid)
{
	struct xpon_priv *pon = data;
	u32 command;
	int i, slot = -1, ret = 0;

	mutex_lock(&pon->xgspon_lock);
	/* T-CONT 0 is the hardware shadow of the ONU-ID, not a service slot. */
	if (alloc_id == pon->xgspon_onu_id)
		goto out;
	if (alloc_id < 1024 || alloc_id > 16383) {
		ret = -EINVAL;
		goto out;
	}
	for (i = 1; i < XGSPON_MAC_TCONTS; i++) {
		if (pon->xgspon_alloc_id[i] == alloc_id) {
			slot = i;
			break;
		}
		if (slot < 0 && pon->xgspon_alloc_id[i] == U16_MAX)
			slot = i;
	}
	if (!valid && i == XGSPON_MAC_TCONTS)
		goto out;
	if (slot < 0) {
		ret = -ENOSPC;
		goto out;
	}
	command = XGSPON_MAC_TCONT_WRITE |
		  FIELD_PREP(XGSPON_MAC_TCONT_INDEX, slot) |
		  (valid ? XGSPON_MAC_TCONT_VALID | alloc_id :
			   XGSPON_PLOAM_ONU_ID_UNASSIGNED);
	airoha_xgspon_write(pon, XGSPON_MAC_TCONT_ID_CFG, command);
	ret = airoha_xgspon_wait(pon, XGSPON_MAC_TCONT_ID_STS,
				 XGSPON_MAC_CMD_DONE,
				 XGSPON_MAC_CMD_TIMEOUT_US);
	if (!ret)
		pon->xgspon_alloc_id[slot] = valid ? alloc_id : U16_MAX;
out:
	mutex_unlock(&pon->xgspon_lock);
	return ret;
}

static int airoha_xgspon_mac_set_omcc(void *data, u16 port_id, bool valid)
{
	/* The next phase adds the XGEM entry and GDM/QDMA management channel. */
	return valid ? -EOPNOTSUPP : 0;
}

static int airoha_xgspon_mac_send(void *data,
				  const u8 body[XGSPON_PLOAM_BODY_LEN],
				  bool registered)
{
	struct xpon_priv *pon = data;
	u32 words[XGSPON_MAC_TX_WORDS], key_index, available;
	int i, ret = 0;

	mutex_lock(&pon->xgspon_lock);
	if (!pon->xgspon_running || !pon->xgspon_keys_ready ||
	    (pon->xgspon_state != AIROHA_XGSPON_O4 &&
	     pon->xgspon_state != AIROHA_XGSPON_O2_3)) {
		ret = -ENOLINK;
		goto out;
	}
	/* Automatic SN responses must never also be enqueued in software. */
	if (body[2] == XGSPON_PLOAM_UP_SERIAL_NUMBER) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	available = airoha_xgspon_read(pon, XGSPON_MAC_PLOAMU_FIFO_STS);
	if (FIELD_GET(XGSPON_MAC_FIFO_COUNT, available) < XGSPON_MAC_TX_WORDS) {
		ret = -EAGAIN;
		goto out;
	}
	/* Registration selects group 0. Other replies use the current hardware
	 * group, which also accounts for an automatic Registration already sent
	 * before its interrupt thread has published that notification.
	 */
	key_index = body[2] == XGSPON_PLOAM_UP_REGISTRATION ?
			    0 :
			    airoha_xgspon_read(pon, XGSPON_MAC_CUR_KIDX) &
				    XGSPON_MAC_PIK_INDEX;
	airoha_xgspon_fifo_encode(words, body, key_index);
	for (i = 0; i < XGSPON_MAC_TX_WORDS; i++)
		airoha_xgspon_write(pon, XGSPON_MAC_PLOAMU_WDATA, words[i]);
out:
	mutex_unlock(&pon->xgspon_lock);
	return ret;
}

static int airoha_xgspon_mac_start(void *data)
{
	struct xpon_priv *pon = data;

	if (!pon->phy || !pon->xgspon_accessible)
		return -ENODEV;
	mutex_lock(&pon->xgspon_lock);
	pon->xgspon_running = true;
	mutex_unlock(&pon->xgspon_lock);
	/* The protocol's reset callback initializes keys before enabling IRQs. */
	return 0;
}

static void airoha_xgspon_mac_stop(void *data)
{
	struct xpon_priv *pon = data;

	mutex_lock(&pon->xgspon_lock);
	pon->xgspon_running = false;
	airoha_xgspon_quiesce(pon);
	airoha_xpon_tx_enable(pon, false);
	mutex_unlock(&pon->xgspon_lock);
	/* No protocol mutex is held while waiting for the RX producer. */
	synchronize_irq(pon->mac_irq);
}

static int airoha_xgspon_mac_omci_xmit(void *data, struct sk_buff *skb,
				       u16 port_id)
{
	return -EOPNOTSUPP;
}

static int airoha_xgspon_mac_read_ploam(void *data,
					struct airoha_xgspon_ploam_rx *rx)
{
	struct xpon_priv *pon = data;
	u32 packet[XGSPON_MAC_RX_WORDS], used;
	int i, ret = 0;

	mutex_lock(&pon->xgspon_lock);
	used = FIELD_GET(XGSPON_MAC_FIFO_COUNT,
			 airoha_xgspon_read(pon, XGSPON_MAC_PLOAMD_FIFO_STS));
	if (!pon->xgspon_running || used < XGSPON_MAC_RX_WORDS) {
		ret = -ENODATA;
		goto out;
	}
	for (i = 0; i < XGSPON_MAC_RX_WORDS; i++)
		packet[i] = airoha_xgspon_read(pon, XGSPON_MAC_PLOAMD_RDATA);
	airoha_xgspon_fifo_decode(rx->body, packet);
	rx->mic_valid = pon->xgspon_keys_ready &&
			(airoha_xgspon_read(pon, XGSPON_MAC_EPDROP_EN) &
			 XGSPON_MAC_DROP_BAD_MIC);
	/* The MAC switches both integrity selectors after its automatic O4
	 * Registration. Observe that change under the protocol's session lock.
	 */
	rx->registered = pon->xgspon_keys_ready &&
			 !(airoha_xgspon_read(pon, XGSPON_MAC_CUR_KIDX) &
			   (XGSPON_MAC_PIK_INDEX | XGSPON_MAC_OIK_INDEX));
out:
	mutex_unlock(&pon->xgspon_lock);
	return ret;
}

static irqreturn_t airoha_xgspon_mac_irq(int irq, void *data)
{
	struct xpon_priv *pon = data;
	u32 status, used;
	int budget = 64, ret;

	status = airoha_xgspon_read(pon, XGSPON_MAC_INT_STATUS) &
		 airoha_xgspon_read(pon, XGSPON_MAC_INT_ENABLE);
	if (!status)
		return IRQ_NONE;
	airoha_xgspon_write(pon, XGSPON_MAC_INT_STATUS, status);
	if (status & XGSPON_MAC_INT_SN_SENT)
		pon->xgspon_sn_sent++;
	if (status & XGSPON_MAC_INT_REG_SENT)
		pon->xgspon_reg_sent++;
	if (status & XGSPON_MAC_INT_FIFO_ERR) {
		pon->xgspon_fifo_errors++;
		used = airoha_xgspon_read(pon, XGSPON_MAC_FIFO_ERR_STS);
		airoha_xgspon_write(pon, XGSPON_MAC_FIFO_ERR_STS, used);
		/* A partial/overrun record has no trustworthy message boundary. */
		airoha_xgspon_recover(pon->xgspon);
		return IRQ_HANDLED;
	}
	/* The RX FIFO contains 40 body bytes, 8 MIC bytes and a status word.
	 * Consume all 13 words, including padding, even for a rejected message.
	 */
	while (budget--) {
		ret = airoha_xgspon_poll_ploam(pon->xgspon,
					       airoha_xgspon_mac_read_ploam, pon);
		if (ret == -ENODATA || ret == -ENETDOWN)
			break;
		pon->xgspon_rx_messages++;
		if (ret)
			pon->xgspon_rx_rejected++;
	}
	return IRQ_HANDLED;
}

static int airoha_xgspon_status_show(struct seq_file *s, void *unused)
{
	struct xpon_priv *pon = s->private;

	seq_puts(s, "stage: PLOAM activation through O4; OMCC and datapath pending\n");
	seq_printf(s, "control-running: %u\nkeys-ready: %u\n",
		   READ_ONCE(pon->xgspon_running), READ_ONCE(pon->xgspon_keys_ready));
	seq_printf(s, "ploamd-messages: %u\nploamd-rejected: %u\nfifo-error-events: %u\n",
		   READ_ONCE(pon->xgspon_rx_messages), READ_ONCE(pon->xgspon_rx_rejected),
		   READ_ONCE(pon->xgspon_fifo_errors));
	seq_printf(s, "automatic-sn-sent: %u\nautomatic-registration-sent: %u\n",
		   READ_ONCE(pon->xgspon_sn_sent), READ_ONCE(pon->xgspon_reg_sent));
	seq_printf(s, "phy-initialized: %u\nphy-powered: %u\n",
		   pon->phy_initialized, pon->phy_powered);
	seq_printf(s, "reset: %#x\nonu-id: %#x\nstate: %#x\n",
		   airoha_xgspon_read(pon, XGSPON_MAC_SW_RST),
		   airoha_xgspon_read(pon, XGSPON_MAC_ONU_ID),
		   airoha_xgspon_read(pon, XGSPON_MAC_ACTIVATION_ST));
	seq_printf(s, "interrupt-enable: %#x\ninterrupt-status: %#x\n",
		   airoha_xgspon_read(pon, XGSPON_MAC_INT_ENABLE),
		   airoha_xgspon_read(pon, XGSPON_MAC_INT_STATUS));
	seq_printf(s, "mbi-mpi-stop: %#x\nploamu-control: %#x\n",
		   airoha_xgspon_read(pon, XGSPON_MAC_MBI_MPI_STOP),
		   airoha_xgspon_read(pon, XGSPON_MAC_PLOAMU_CTRL));
	seq_printf(s, "response-time: %#x\nidle-gem-control: %#x\n",
		   airoha_xgspon_read(pon, XGSPON_MAC_RSP_TIME),
		   airoha_xgspon_read(pon, XGSPON_MAC_IDLE_GEM_CTRL));
	seq_printf(s, "mib-init: %#x\ngpidx-init: %#x\n",
		   airoha_xgspon_read(pon, XGSPON_MAC_MIB_TBL_CONFIG),
		   airoha_xgspon_read(pon, XGSPON_MAC_GPIDX_TBL_INIT));
	seq_printf(s, "fifo-errors: %#x\ntx-errors: %#x\nrx-errors: %#x\n",
		   airoha_xgspon_read(pon, XGSPON_MAC_FIFO_ERR_STS),
		   airoha_xgspon_read(pon, XGSPON_MAC_TX_ERR_STS),
		   airoha_xgspon_read(pon, XGSPON_MAC_RX_ERR_STS));
	/* Read FIFO occupancy only; do not consume PLOAM or expose keys. */
	seq_printf(s, "ploamu-fifo: %#x\nploamd-fifo: %#x\n",
		   airoha_xgspon_read(pon, XGSPON_MAC_PLOAMU_FIFO_STS),
		   airoha_xgspon_read(pon, XGSPON_MAC_PLOAMD_FIFO_STS));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(airoha_xgspon_status);

static int airoha_xgspon_link_start(void *data)
{
	struct xpon_priv *pon = data;

	if (!pon->xgspon_accessible)
		return -ENODEV;

	/* Opening GDM2 does not activate the ONU or release optical TX. */
	airoha_xpon_update_netdev_link(pon, false);
	return 0;
}

static void airoha_xgspon_link_stop(void *data)
{
	struct xpon_priv *pon = data;

	airoha_xpon_update_netdev_link(pon, false);
}

static const struct airoha_xpon_link_ops airoha_xgspon_link_ops = {
	.start = airoha_xgspon_link_start,
	.stop = airoha_xgspon_link_stop,
};

static void airoha_xgspon_link_unregister(void *data)
{
	struct xpon_priv *pon = data;

	airoha_eth_unregister_xpon(pon->gdm_dev, &airoha_xgspon_link_ops, pon);
}

static void airoha_xgspon_debugfs_remove(void *data)
{
	struct xpon_priv *pon = data;

	debugfs_remove_recursive(pon->xgspon_debugfs);
	pon->xgspon_debugfs = NULL;
}

static void airoha_xgspon_phy_stop(void *data)
{
	struct xpon_priv *pon = data;

	airoha_xpon_phy_stop(pon->dev, pon->phy, pon->mode,
			     &pon->phy_initialized, &pon->phy_powered);
}

static int airoha_xgspon_get_telemetry(void *data,
				       struct omci_telemetry *telemetry)
{
	struct xpon_priv *pon = data;

	memset(telemetry, 0, sizeof(*telemetry));
	return airoha_xpon_get_optical_telemetry(pon, telemetry);
}

/* PLOAM activation is connected; O5 waits for the OMCC transport. */
static const struct airoha_xgspon_ops airoha_xgspon_control_ops = {
	.ploam = {
		.reset = airoha_xgspon_session_reset,
		.set_state = airoha_xgspon_mac_set_state,
		.set_profile = airoha_xgspon_mac_set_profile,
		.set_onu_id = airoha_xgspon_mac_set_onu_id,
		.set_eqd = airoha_xgspon_mac_set_eqd,
		.set_alloc_id = airoha_xgspon_mac_set_alloc_id,
		.set_omcc = airoha_xgspon_mac_set_omcc,
		.send_upstream = airoha_xgspon_mac_send,
	},
	.start = airoha_xgspon_mac_start,
	.stop = airoha_xgspon_mac_stop,
	.omci_xmit = airoha_xgspon_mac_omci_xmit,
	.get_telemetry = airoha_xgspon_get_telemetry,
};

static const struct airoha_xgspon_ops airoha_xgspon_diagnostic_ops;

static void airoha_xgspon_omci_unregister(void *data)
{
	struct xpon_priv *pon = data;

	airoha_xgspon_unregister(pon->xgspon);
	pon->xgspon = NULL;
}

static int airoha_xgspon_omci_register(struct xpon_priv *pon)
{
	const struct airoha_xgspon_ops *ops = pon->phy ?
		&airoha_xgspon_control_ops : &airoha_xgspon_diagnostic_ops;
	int ret;

	ret = omci_identity_load(pon->dev, &pon->identity);
	if (ret)
		return ret;
	pon->xgspon = airoha_xgspon_register(pon->xpon, ops, pon, &pon->identity,
					     pon->xgspon_reg_id);
	if (IS_ERR(pon->xgspon)) {
		ret = PTR_ERR(pon->xgspon);
		pon->xgspon = NULL;
		return ret;
	}
	return 0;
}

static void airoha_xgspon_phy_link_work(struct work_struct *work)
{
	struct xpon_priv *pon = container_of(to_delayed_work(work),
					     struct xpon_priv, phy_link_work);
	bool ready, los;

	if (pon->xgspon &&
	    !airoha_xpon_phy_get_link_state(pon->phy, &ready, &los)) {
		xpon_device_report_optical(pon->xpon, ready, los);
		airoha_xgspon_notify_link(pon->xgspon, ready && !los);
	}

	schedule_delayed_work(&pon->phy_link_work,
			      msecs_to_jiffies(XPON_LINK_POLL_MS));
}

/* Hardware-only ITU 10G setup: no devres actions. The same routine is
 * reused for probe, runtime mode switches, and fallback recovery.
 */
static int airoha_itu_prepare_xgspon(struct xpon_priv *priv)
{
	struct device *dev = priv->dev;
	int ret;

	if (!priv->mac_reset)
		return -EOPNOTSUPP;

	ret = reset_control_assert(priv->mac_reset);
	if (ret)
		return ret;

	/* Hold the 10G MAC in reset while selecting WAN_CONF and PHY mode. */
	ret = airoha_xpon_select_wan(priv->scu, priv->match_data,
				     XPON_MODE_XGSPON);
	if (ret)
		goto err_reset;
	if (priv->phy) {
		ret = airoha_xpon_phy_start(dev, priv->phy, XPON_MODE_XGSPON,
					    &priv->phy_initialized,
					    &priv->phy_powered);
		if (ret)
			goto err_reset;
	}
	ret = reset_control_deassert(priv->mac_reset);
	if (ret)
		goto err_phy;
	priv->xgspon_accessible = true;
	ret = airoha_xgspon_prepare(priv);
	if (!ret)
		return 0;

err_phy:
	airoha_xgspon_reset(priv);
	airoha_xgspon_phy_stop(priv);
	return ret;
err_reset:
	airoha_xgspon_reset(priv);
	return ret;
}

/* All XGS-PON session resources must be reversible independently of probe. */
static void airoha_xgspon_stop_services(struct xpon_priv *priv)
{
	/* The polling worker may dereference the OMCI controller. */
	cancel_delayed_work_sync(&priv->phy_link_work);
	airoha_xgspon_debugfs_remove(priv);
	if (priv->xgspon) {
		/* Stop PLOAM IRQ production and drain its threaded handler before
		 * freeing the object whose callbacks it invokes.
		 */
		omci_device_stop(airoha_xgspon_omci_device(priv->xgspon));
		if (priv->xgspon_accessible) {
			airoha_xgspon_write(priv, XGSPON_MAC_INT_ENABLE, 0);
			airoha_xgspon_read(priv, XGSPON_MAC_INT_ENABLE);
		}
		if (priv->mac_irq >= 0)
			synchronize_irq(priv->mac_irq);
		airoha_xgspon_omci_unregister(priv);
	}
	if (priv->xgspon_link_registered) {
		airoha_xgspon_link_unregister(priv);
		priv->xgspon_link_registered = false;
	}
	WRITE_ONCE(priv->started, false);
	WRITE_ONCE(priv->mac_enabled, false);
	WRITE_ONCE(priv->optical_active, false);
}

static void airoha_xgspon_stop_hardware(struct xpon_priv *priv)
{
	airoha_xpon_tx_enable(priv, false);
	airoha_xgspon_reset(priv);
	if (priv->mac_irq >= 0)
		synchronize_irq(priv->mac_irq);
	if (priv->phy_initialized || priv->phy_powered)
		airoha_xgspon_phy_stop(priv);
}

/* Protocol services can be registered only after xpon is published. */
static int airoha_xpon_finish_xgspon(struct xpon_priv *priv)
{
	struct device *dev = priv->dev;
	char *name;
	int ret;

	ret = airoha_eth_register_xpon(priv->gdm_dev, XPON_MODE_XGSPON,
				       &airoha_xgspon_link_ops, priv);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to register XGS-PON link provider\n");
	priv->xgspon_link_registered = true;
	airoha_xpon_update_netdev_link(priv, false);

	ret = airoha_xgspon_omci_register(priv);
	if (ret)
		goto err_services;

	if (priv->phy) {
		ret = omci_device_start(airoha_xgspon_omci_device(priv->xgspon));
		if (ret)
			goto err_services;
		INIT_DELAYED_WORK(&priv->phy_link_work,
				  airoha_xgspon_phy_link_work);
		schedule_delayed_work(&priv->phy_link_work, 0);
	}

	name = kasprintf(GFP_KERNEL, "airoha-xgspon-%s", dev_name(dev));
	if (name) {
		priv->xgspon_debugfs = debugfs_create_dir(name, NULL);
		if (!IS_ERR_OR_NULL(priv->xgspon_debugfs))
			debugfs_create_file("status", 0444, priv->xgspon_debugfs,
					    priv, &airoha_xgspon_status_fops);
		else
			priv->xgspon_debugfs = NULL;
		kfree(name);
	}
	return 0;

err_services:
	airoha_xgspon_stop_services(priv);
	return dev_err_probe(dev, ret, "failed to start XGS-PON services\n");
}

/* Runtime switching is limited to MAC engines that can be completely
 * quiesced and reconstructed. XEPON still needs its own 10G MPCP backend.
 */
static bool airoha_xpon_switchable_mode(enum xpon_mode mode)
{
	return mode == XPON_MODE_GPON || mode == XPON_MODE_EPON ||
		       mode == XPON_MODE_XGSPON || mode == XPON_MODE_XEPON;
}

static int airoha_xpon_pre_shutdown(struct xpon_device *xpon,
				    enum xpon_mode previous,
				    enum xpon_mode next)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);
	struct platform_device *pdev = to_platform_device(priv->dev);
	int ret;

	if (priv->mode != previous || priv->mode_switch_detached)
		return -EINVAL;

	if (!airoha_xpon_switchable_mode(previous) ||
	    !airoha_xpon_switchable_mode(next))
		return -EOPNOTSUPP;
	if ((previous == XPON_MODE_XGSPON || next == XPON_MODE_XGSPON) &&
	    !priv->mac_reset)
		return -EOPNOTSUPP;

	/* ToD is currently managed by probe-time devres and cannot be
	 * re-created after release. Rework ToD ownership before allowing a
	 * runtime switch on a board which exposes the ToD resource.
	 */
	if (platform_get_resource_byname(pdev, IORESOURCE_MEM, "tod"))
		return -EOPNOTSUPP;

	/* Quiesce the MAC even if the optical interlock fails. The old
	 * session must not keep generating upstream bursts while a failed
	 * shutdown is recovered. Return the interlock error after teardown
	 * so the core invokes hw_fallback() rather than selecting next.
	 */
	ret = airoha_xpon_tx_enable(priv, false);
	if (ret)
		dev_warn(priv->dev, "optical TX gate failed during switch: %d\n",
			 ret);

	if (previous == XPON_MODE_GPON) {
		airoha_xpon_unregister_gpon_omci(priv);
		airoha_xpon_tod_remove(priv);
	} else if (previous == XPON_MODE_EPON ||
		   previous == XPON_MODE_XEPON) {
		epon_disable(priv);
		airoha_xpon_unregister_epon_oam(priv);
	} else {
		airoha_xgspon_stop_services(priv);
		airoha_xgspon_stop_hardware(priv);
	}

	/* The XGS service teardown already removes its GDM2 link and powers
	 * off the PHY. The legacy MACs must release them explicitly.
	 */
	if (previous != XPON_MODE_XGSPON) {
		airoha_eth_unregister_xpon(priv->gdm_dev,
					  airoha_xpon_get_link_ops(priv), priv);
		if (priv->mac_irq >= 0)
			synchronize_irq(priv->mac_irq);
		if (priv->phy_initialized || priv->phy_powered)
			airoha_xpon_phy_stop(priv->dev, priv->phy, previous,
					     &priv->phy_initialized,
					     &priv->phy_powered);
	}

	WRITE_ONCE(priv->started, false);
	WRITE_ONCE(priv->optical_active, false);
	WRITE_ONCE(priv->mac_enabled, false);
	airoha_xpon_cleanup_legacy(priv);
	priv->mode_switch_detached = true;

	return ret;
}

/* Re-create the same services established by the legacy probe path. Do not
 * call airoha_xpon_prepare() here: its devres cleanup action is installed
 * once at initial registration and remains valid across mode changes.
 */
static int airoha_xpon_switch_start(struct xpon_priv *priv,
				    enum xpon_mode target)
{
	const struct airoha_xpon_link_ops *link_ops;
	bool link_registered = false;
	bool services_registered = false;
	int ret;

	if (!priv->mode_switch_detached ||
	    !airoha_xpon_switchable_mode(target))
		return -EINVAL;

	/* 10G requires reset asserted across WAN selection and PHY setup.
	 * The 1G engine has its own reset/selection sequence.
	 */
	if (target != XPON_MODE_XGSPON && target != XPON_MODE_XEPON) {
		ret = airoha_xpon_select_wan(priv->scu, priv->match_data,
					     target);
		if (ret)
			return ret;
		if (priv->mac_reset) {
			ret = reset_control_reset(priv->mac_reset);
			if (ret)
				return ret;
			usleep_range(1000, 2000);
		}
	}

	WRITE_ONCE(priv->mode, target);
	if (target == XPON_MODE_GPON || target == XPON_MODE_XGSPON)
		ret = airoha_itu_prepare(priv, target);
	else
		ret = airoha_ieee_prepare(priv, target);
	if (ret)
		goto err_cleanup;

	/* The core updates optical .active only after this callback succeeds.
	 * Use the candidate frontend rather than the old committed provider.
	 */
	ret = airoha_xpon_frontend_set_mode(priv);
	if (ret)
		goto err_cleanup;

	if (target == XPON_MODE_XGSPON) {
		ret = airoha_xpon_finish_xgspon(priv);
		if (ret)
			goto err_cleanup;
		priv->mode_switch_detached = false;
		return 0;
	}

	link_ops = airoha_xpon_get_link_ops(priv);
	ret = airoha_eth_register_xpon(priv->gdm_dev, target, link_ops, priv);
	if (ret)
		goto err_cleanup;
	link_registered = true;
	airoha_xpon_update_netdev_link(priv, false);

	if (target == XPON_MODE_GPON) {
		/* ToD-bearing platforms are rejected before the old mode is
		 * detached, so no devres resources are re-acquired here.
		 */
		ret = airoha_xpon_register_gpon_omci(priv);
	} else {
		ret = airoha_xpon_register_epon_oam(priv);
	}
	if (ret)
		goto err_cleanup;
	services_registered = true;

	priv->mode_switch_detached = false;
	dev_info(priv->dev, "xPON 1G protocol switched to %s\n",
		 airoha_xpon_mode_name(target));
	return 0;

err_cleanup:
	/* No successful registration is left behind on error, so the core
	 * can call hw_fallback() to re-create the previous protocol safely.
	 */
	if (target == XPON_MODE_XGSPON) {
		airoha_xgspon_stop_services(priv);
		airoha_xgspon_stop_hardware(priv);
	} else {
		if (target == XPON_MODE_GPON) {
			if (READ_ONCE(priv->mac_enabled))
				gpon_disable(priv);
			if (services_registered)
				airoha_xpon_unregister_gpon_omci(priv);
		} else {
			if (READ_ONCE(priv->mac_enabled))
				epon_disable(priv);
			if (services_registered)
				airoha_xpon_unregister_epon_oam(priv);
		}
		if (link_registered)
			airoha_eth_unregister_xpon(priv->gdm_dev, link_ops, priv);
		airoha_xpon_tx_enable(priv, false);
		if (priv->phy_initialized || priv->phy_powered)
			airoha_xpon_phy_stop(priv->dev, priv->phy, target,
					     &priv->phy_initialized,
					     &priv->phy_powered);
		airoha_xpon_cleanup_legacy(priv);
	}
	return ret;
}

static int airoha_xpon_change_mode(struct xpon_device *xpon,
				    enum xpon_mode mode)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);

	if (!(priv->match_data->xpon_mode_comp & XPON_MODE_CAP(mode)))
		return -EOPNOTSUPP;

	return airoha_xpon_switch_start(priv, mode);
}

static int airoha_xpon_mode_fallback(struct xpon_device *xpon,
				      enum xpon_mode previous,
				      enum xpon_mode attempted,
				      enum xpon_mode *recovered)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);
	int ret;

	/* An unsupported switch is rejected before touching the old hardware.
	 * Keep its control plane in place, and report the unchanged mode.
	 */
	if (!priv->mode_switch_detached) {
		if (priv->mode != previous)
			return -EIO;
		*recovered = previous;
		return 0;
	}

	ret = airoha_xpon_switch_start(priv, previous);
	if (ret) {
		airoha_xpon_tx_enable(priv, false);
		dev_err(priv->dev,
			"failed to restore %s after %s transition: %d\n",
			airoha_xpon_mode_name(previous),
			airoha_xpon_mode_name(attempted), ret);
		return ret;
	}

	*recovered = previous;
	return 0;
}

/* Protocol-dependent limits, cached by net/xpon before hw_prepare.
 * The 10G MAC has no GEM endpoint implementation in this driver yet.
 */
static int airoha_xpon_get_limits(struct xpon_device *xpon,
				  enum xpon_mode mode,
				  struct xpon_device_limits *limits)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);

	if (!(priv->match_data->xpon_mode_comp & XPON_MODE_CAP(mode)))
		return -EOPNOTSUPP;

	switch (mode) {
	case XPON_MODE_GPON:
		limits->max_endpoints = AIROHA_XPON_MAX_SERVICES;
		limits->max_queues = 8;
		return 0;
	case XPON_MODE_EPON:
		limits->max_endpoints = EPON_MAX_LLID;
		limits->max_queues = 8;
		limits->max_links = EPON_MAX_LLID;
		limits->report_sets = 3;
		return 0;
	case XPON_MODE_XEPON:
		limits->max_endpoints = XEPON_MAX_LLID;
		limits->max_links = XEPON_MAX_LLID;
		limits->max_queues = 8;
		limits->report_sets = 3;
		return 0;
	case XPON_MODE_XGSPON:
		return 0; /* PLOAM only: no data endpoints yet. */
	default:
		return -EOPNOTSUPP;
	}
}

static int airoha_xpon_validate_vlans(struct xpon_device *xpon,
				      const struct xpon_vlan_config *configs,
				      size_t count)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);

	if (READ_ONCE(priv->mode) != XPON_MODE_GPON)
		return count ? -EOPNOTSUPP : 0;

	return airoha_eth_xpon_validate_vlans(priv->gdm_dev, configs, count);
}

static int airoha_xpon_replace_vlan(struct xpon_device *xpon,
				    const struct xpon_vlan_config *config)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);

	if (READ_ONCE(priv->mode) != XPON_MODE_GPON)
		return -EOPNOTSUPP;

	return airoha_eth_xpon_replace_vlan(priv->gdm_dev, config);
}

static int airoha_xpon_delete_vlan(struct xpon_device *xpon, u32 cookie)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);

	return airoha_eth_xpon_delete_vlan(priv->gdm_dev, cookie);
}

static int airoha_xpon_optical_attached(struct xpon_device *xpon,
					struct optical_frontend *frontend)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);
	enum xpon_mode mode = READ_ONCE(priv->mode);
	int ret;

	ret = airoha_xpon_frontend_apply_mode(priv, frontend);
	if (ret) {
		dev_err(priv->dev,
			"failed to configure attached optical frontend for %s: %d\n",
			airoha_xpon_mode_name(mode), ret);
		return ret;
	}

	/* Keep TX gated on the newly attached frontend until activation. */
	ret = optical_frontend_tx_enable(frontend, false);
	if (ret && ret != -EOPNOTSUPP)
		dev_warn(priv->dev,
			 "failed to hold attached optical TX disabled: %d\n",
			 ret);

	dev_info(priv->dev, "optical frontend attached for %s\n",
		 airoha_xpon_mode_name(mode));

	if (mode == XPON_MODE_EPON || mode == XPON_MODE_XEPON) {
		if (READ_ONCE(priv->started))
			airoha_xpon_tx_rearm_frontend(priv->dev, frontend);
	} else if (mode == XPON_MODE_GPON) {
		if (READ_ONCE(priv->started) && !READ_ONCE(priv->mac_enabled) &&
		    priv->fsm_wq)
			mod_delayed_work(priv->fsm_wq, &priv->restart_work, 0);
	}

	return 0;
}

static void airoha_xpon_optical_ready(struct xpon_device *xpon,
				      struct optical_frontend *frontend)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);
	enum xpon_mode mode = READ_ONCE(priv->mode);
	int ret;

	ret = airoha_xpon_frontend_apply_mode(priv, frontend);
	if (ret) {
		dev_err(priv->dev,
			"failed to apply %s mode after optical calibration: %d\n",
			airoha_xpon_mode_name(mode), ret);
		return;
	}

	dev_info(priv->dev, "optical frontend ready for %s\n",
		 airoha_xpon_mode_name(mode));

	if (mode == XPON_MODE_GPON && READ_ONCE(priv->started) &&
	    !READ_ONCE(priv->mac_enabled) && priv->fsm_wq)
		mod_delayed_work(priv->fsm_wq, &priv->restart_work, 0);
}

static void airoha_xpon_optical_detaching(struct xpon_device *xpon,
					  struct optical_frontend *frontend)
{
	struct xpon_priv *priv = xpon_device_priv(xpon);

	dev_warn(priv->dev,
		 "optical frontend detaching for %s; asserting TX_DISABLE\n",
		 airoha_xpon_mode_name(READ_ONCE(priv->mode)));
	if (priv->phy)
		airoha_xpon_phy_set_tx_enable(priv->phy, false);
}

static const struct xpon_device_ops airoha_core_ops = {
	.get_limits = airoha_xpon_get_limits,
	.hw_prepare = airoha_xpon_prepare,
	.hw_pre_shutdown = airoha_xpon_pre_shutdown,
	.hw_fallback = airoha_xpon_mode_fallback,
	.set_mode = airoha_xpon_change_mode,
	.get_mode = airoha_xpon_get_current_mode,
	.optical_attached = airoha_xpon_optical_attached,
	.optical_ready = airoha_xpon_optical_ready,
	.optical_detaching = airoha_xpon_optical_detaching,
	/* The host PON netdevice carries network VLANs, not physical UNI input. */
	.vlan_domain = XPON_VLAN_DOMAIN_ANI,
	.validate_vlans = airoha_xpon_validate_vlans,
	.replace_vlan = airoha_xpon_replace_vlan,
	.delete_vlan = airoha_xpon_delete_vlan,
	.xmit = airoha_xpon_endpoint_xmit,
	.resolve_endpoint = airoha_xpon_resolve_endpoint,
	.oam_xmit = airoha_xpon_oam_xmit,
	.set_link = airoha_epon_link_set,
	.get_report = airoha_epon_report_get,
	.set_report = airoha_epon_report_set,
};

static irqreturn_t airoha_xpon_mac_irq(int irq, void *data)
{
	struct xpon_priv *priv = data;
	u32 enabled, raw, status, extended = 0;
	int idx;
	unsigned long flags;

	/* This handler runs in hard IRQ context: do not read a potentially
	 * sleepable regmap, and never dereference xpon before registration.
	 * The software mode is committed only after hardware reconfiguration.
	 */
	if (!READ_ONCE(priv->xpon))
		return IRQ_NONE;

	switch (READ_ONCE(priv->mode)) {
	case XPON_MODE_GPON:
		raw = gpon_read(priv, GPON_INT_STATUS);
		if (!raw)
			return IRQ_NONE;

		enabled = gpon_read(priv, GPON_INT_ENABLE);
		gpon_handle_irq_status(priv, raw, enabled);
		break;
	case XPON_MODE_XGSPON:
		/* XGS-PON PLOAM processing takes a mutex and must run in
		 * the IRQ thread, never in the hard IRQ handler.
		 */
		return READ_ONCE(priv->xgspon_accessible) ?
			IRQ_WAKE_THREAD : IRQ_NONE;
	case XPON_MODE_XGPON:
		return IRQ_NONE; /* No implemented XG-PON MAC engine yet. */
	case XPON_MODE_XEPON:
	case XPON_MODE_EPON: {
		if (airoha_ieee_is_xepon(priv)) {
			if (!airoha_xepon_irq_snapshot(priv, &status, &extended))
				return IRQ_NONE;
			enabled = epon_read(priv, EPON_INT_EN);
		} else {
			raw = epon_read(priv, EPON_INT_STATUS);
			if (!raw)
				return IRQ_NONE;
			enabled = epon_read(priv, EPON_INT_EN);
			status = raw & enabled;
			epon_write(priv, EPON_INT_STATUS, raw);
		}
		if (!status && !extended)
			return IRQ_HANDLED;

		spin_lock_irqsave(&priv->epon_lock, flags);
		dev_info(priv->dev,
			 "EPON IRQ: status=%#08x enabled=%#08x registered_llids=%d\n",
			 status, enabled, priv->registered_llids);

		if (status & EPON_INT_TIMEDRFT) {
			u32 drift = epon_read(priv, EPON_TIME_DRFT_STAT) & 0xff;

			dev_info(priv->dev, "EPON: time drift %u\n", drift);
			epon_write(priv, EPON_TIME_DRFT_STAT, 0);
		}

		if (status & EPON_INT_MPCP_TIMEOUT) {
			u32 tmout = epon_read(priv, EPON_RPT_MPCP_TIMEOUT);
			u8 llidmask = (tmout >> 16) & 0xff;

			for (idx = 0; idx < airoha_ieee_llid_count(priv); idx++) {
				if (!(llidmask & BIT(idx)) ||
				    !test_bit(idx, &priv->epon_enabled_links))
					continue;

				dev_info(priv->dev, "EPON: MPCP timeout LLID%d\n", idx);
				epon_llid_drop(priv, idx);
				priv->llid[idx].state = AIROHA_EPON_LLID_REGISTERING;
				epon_llid_set_registering(priv, idx);
			}
			epon_write(priv, EPON_RPT_MPCP_TIMEOUT, tmout & 0x0000ff00);
			if (!priv->registered_llids)
				airoha_xpon_update_netdev_link(priv, false);
			epon_report_registration(priv);
		}

		/*
		 * A discovery GATE starts exactly one REGISTER_REQUEST. Completion is
		 * reported by REG_REQ_DONE; the command-done bit is not software-owned.
		 */
		if (status & EPON_INT_DISCV_GATE) {
			if (priv->xpon && !priv->registered_llids)
				xpon_device_report_registration(
					priv->xpon, XPON_REGISTRATION_DISCOVERY);
			dev_info(priv->dev, "EPON discovery GATE received\n");
			for (idx = 0; idx < airoha_ieee_llid_count(priv); idx++) {
				if (!test_bit(idx, &priv->epon_enabled_links) ||
				    priv->llid[idx].state !=
					    AIROHA_EPON_LLID_REGISTERING)
					continue;
				epon_llid_set_registering(priv, idx);
				epon_discv_cmd(priv, DSCVRY_MPCP_REG_REQ, idx);
				break;
			}
		}

		if (status & EPON_INT_REG_REQ_DONE) {
			idx = epon_read(priv, EPON_LLID_DSCVRY_CTRL) & (airoha_ieee_is_xepon(priv) ? 0x1f : DSCVRY_TX_MPCP_LLID_MASK);
			if (idx < airoha_ieee_llid_count(priv) &&
			    priv->llid[idx].state == AIROHA_EPON_LLID_REGISTERING) {
				priv->llid[idx].state =
					AIROHA_EPON_LLID_REGISTER_REQUEST;
				dev_info(priv->dev,
					 "EPON LLID%d REGISTER_REQUEST sent\n", idx);
				if (priv->xpon && !priv->registered_llids)
					xpon_device_report_registration(
						priv->xpon,
						XPON_REGISTRATION_REGISTERING);
			}
		}

		/* REGISTER frames are reported by bits 1..8, one bit per LLID slot. */
		for (idx = 0; idx < airoha_ieee_llid_count(priv); idx++) {
			u32 sts;
			int flag;
			u8 mac[ETH_ALEN];
			u32 mac_low;

			if (!(idx < EPON_MAX_LLID ?
			    (status & (EPON_INT_LLID0_RGST << idx)) :
			    (extended & BIT(idx - EPON_MAX_LLID))) ||
			    !test_bit(idx, &priv->epon_enabled_links))
				continue;

			sts = epon_llid_sts(priv, idx);
			flag = (sts >> LLID_STS_RGST_FLG_SHIFT) & 3;
			dev_info(
				priv->dev,
				"EPON LLID%d registration event: flag=%d status=%#08x state=%s valid=%u\n",
				idx, flag, sts,
				epon_llid_state_name(priv->llid[idx].state),
				priv->llid[idx].valid);

			switch (flag) {
			case MPCP_REG_ACK:
				if (priv->llid[idx].state !=
				    AIROHA_EPON_LLID_REGISTER_REQUEST)
					break;
				if (!(sts & LLID_STS_VALID)) {
					dev_err(priv->dev,
						"EPON: LLID%d ACK without a valid LLID\n",
						idx);
					priv->llid[idx].state =
						AIROHA_EPON_LLID_REGISTERING;
					break;
				}

				priv->llid[idx].value = sts & LLID_STS_VALUE_MASK;
				priv->llid[idx].state =
					AIROHA_EPON_LLID_REGISTER_PENDING;

				ether_addr_copy(mac, priv->gdm_dev->dev_addr);
				mac_low = ((u32)mac[2] << 24) | ((u32)mac[3] << 16) |
					  ((u32)mac[4] << 8) | mac[5];
				mac_low += idx;
				mac[3] = (mac_low >> 16) & 0xff;
				mac[4] = (mac_low >> 8) & 0xff;
				mac[5] = mac_low & 0xff;
				epon_program_mac_address(priv, idx, mac);

				epon_discv_cmd(priv,
					       DSCVRY_MPCP_ACK | DSCVRY_RGSTR_ACK_FLG,
					       idx);
				priv->llid[idx].state = AIROHA_EPON_LLID_REGISTER_ACK;
				break;

			case MPCP_REG_NACK:
				dev_info(priv->dev, "EPON: LLID%d NACK, retrying\n",
					 idx);
				epon_llid_drop(priv, idx);
				priv->llid[idx].state = AIROHA_EPON_LLID_REGISTERING;
				epon_llid_set_registering(priv, idx);
				if (!priv->registered_llids)
					airoha_xpon_update_netdev_link(priv, false);
				epon_report_registration(priv);
				break;

			case MPCP_REG_DE_REGISTER:
				dev_info(priv->dev, "EPON: LLID%d deregistered\n", idx);
				epon_llid_drop(priv, idx);
				priv->llid[idx].state = AIROHA_EPON_LLID_REGISTERING;
				epon_llid_set_registering(priv, idx);
				if (!priv->registered_llids)
					airoha_xpon_update_netdev_link(priv, false);
				epon_report_registration(priv);
				break;

			case MPCP_REG_RE_REGISTER:
				if (priv->llid[idx].state !=
				    AIROHA_EPON_LLID_REGISTERED)
					break;
				dev_info(priv->dev, "EPON: LLID%d re-register\n", idx);
				epon_llid_drop(priv, idx);
				priv->llid[idx].state =
					AIROHA_EPON_LLID_REGISTER_PENDING;
				epon_discv_cmd(priv,
					       DSCVRY_MPCP_ACK | DSCVRY_RGSTR_ACK_FLG,
					       idx);
				priv->llid[idx].state = AIROHA_EPON_LLID_REGISTER_ACK;
				if (!priv->registered_llids)
					airoha_xpon_update_netdev_link(priv, false);
				epon_report_registration(priv);
				break;
			}
		}

		/*
		 * REGISTER_ACK completion is the point at which the LLID becomes
		 * operational. This follows the vendor interrupt-mode MPCP FSM.
		 */
		if (status & EPON_INT_REG_ACK_DONE) {
			u32 sts;

			idx = epon_read(priv, EPON_LLID_DSCVRY_CTRL) & (airoha_ieee_is_xepon(priv) ? 0x1f : DSCVRY_TX_MPCP_LLID_MASK);
			if (idx < airoha_ieee_llid_count(priv) &&
			    priv->llid[idx].state == AIROHA_EPON_LLID_REGISTER_ACK) {
				sts = epon_llid_sts(priv, idx);
				sts &= 0x3fffffff;
				sts |= 2U << LLID_STS_DSCVRY_SHIFT;
				epon_llid_sts_write(priv, idx, sts);

				priv->llid[idx].state = AIROHA_EPON_LLID_REGISTERED;
				if (!priv->llid[idx].valid) {
					priv->llid[idx].valid = true;
					priv->registered_llids++;
				}
				if (airoha_ieee_is_xepon(priv)) {
					priv->epon_epoch[idx]++;
					schedule_work(&priv->xepon_channel_work);
				}
				if (!test_bit(idx, &priv->epon_retire_llids))
					xpon_link_report(priv->xpon, idx + 1,
							 priv->llid[idx].value,
							 XPON_LINK_REGISTERED, true);
				dev_info(priv->dev, "EPON LLID%d registered: 0x%04x\n",
					 idx, priv->llid[idx].value);
				airoha_xpon_update_netdev_link(priv, true);
				epon_report_registration(priv);
			}
		}

		if (status & EPON_INT_RPT_OVRFLW) {
			u32 tmout = epon_read(priv, EPON_RPT_MPCP_TIMEOUT);

			epon_write(priv, EPON_RPT_MPCP_TIMEOUT, tmout & 0x000000ff);
		}

		spin_unlock_irqrestore(&priv->epon_lock, flags);
	}
		break;
	default:
		break;
	}

	return IRQ_HANDLED;
}

static irqreturn_t airoha_xpon_mac_thread(int irq, void *data)
{
	struct xpon_priv *priv = data;

	if (READ_ONCE(priv->mode) != XPON_MODE_XGSPON ||
	    !READ_ONCE(priv->xgspon_accessible) || !READ_ONCE(priv->xgspon))
		return IRQ_NONE;

	return airoha_xgspon_mac_irq(irq, data);
}

static const struct airoha_xpon_match_data en751221_xpon_data = {
	.version = econet_en751221,
	.wan_mode_mask = SCU_WAN_MODE_MASK_EN751221,
	.gpon_fine_delay = 0x1c,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN751221,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_DEFAULT,
	.gpon_guard_bits_override = GPON_PHY_GUARD_BIT_NUM_EN751221,
	.gpon_sn_tx_power_mode = GPON_SN_TX_POWER_MODE_LEGACY,
	.gpon_adjust_rx_delay = true,
	.mac_irq_via_eth = true,
	.gpon_rearm_tx_on_overhead = true,
	.gpon_runtime_tgen = true,
	.scu_dying_gasp_status = true,
	.xpon_mode_comp = XPON_MODE_GPON |
			  XPON_MODE_EPON,
};

/*
 * EN7528 exposes xPON MAC source numbers in the GIC map, but the vendor
 * xPON_1g stack registers GPON/EPON MAC callbacks through QDMA_WAN.
 */
static const struct airoha_xpon_match_data en7528_xpon_data = {
	.version = econet_en7528,
	.wan_mode_mask = SCU_WAN_MODE_MASK_EN751221,
	.gpon_fine_delay = 0x1c,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN7528,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_DEFAULT,
	.gpon_sn_tx_power_mode = GPON_SN_TX_POWER_MODE_LEGACY,
	.gpon_reset_dbg_dly = true,
	.mac_irq_via_eth = true,
	.gpon_reset_on_start = true,
	.gpon_rearm_tx_on_overhead = true,
	.gpon_runtime_tgen = true,
	.gpon_has_mpi = true,
	.scu_dying_gasp_status = true,
	.xpon_mode_comp = XPON_MODE_GPON |
			  XPON_MODE_EPON,
};

static const struct airoha_xpon_match_data en7580_xpon_data = {
	.version = econet_en7580,
	.wan_mode_mask = SCU_WAN_MODE_MASK_EN7580,
	.gpon_fine_delay = DBG_DLY_FINE_INT_DEFAULT,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN7523,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_EN7523,
	.gpon_disable_bwm_len_check = true,
	.gpon_reset_on_start = true,
	.xpon_mode_comp = XPON_MODE_GPON |
			  XPON_MODE_EPON |
			  XPON_MODE_XEPON |
			  XPON_MODE_XGPON |
			  XPON_MODE_XGSPON,
};

static const struct airoha_xpon_match_data en7523_xpon_data = {
	.version = airoha_en7523,
	.wan_mode_mask = SCU_WAN_MODE_MASK_EN7580,
	.gpon_fine_delay = DBG_DLY_FINE_INT_DEFAULT,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN7523,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_EN7523,
	.gpon_dbru_48b = true,
	.gpon_reset_dbg_dly = true,
	.gpon_disable_bwm_len_check = true,
	.gpon_reset_on_start = true,
	.xpon_mode_comp = XPON_MODE_GPON |
			  XPON_MODE_EPON,
};

/* The AN7552 1G MAC retains the EN7523 activation and table interface.
 * GPON_IDLE_GEM_THLD is 0x5a in the AN7552 SDK, rather than 0x1a.
 * Symmetric GPON uses different PHY timing and is not advertised here.
 */
static const struct airoha_xpon_match_data an7552_xpon_data = {
	.version = airoha_an7552,
	.wan_mode_mask = SCU_WAN_MODE_MASK_EN7580,
	.gpon_fine_delay = DBG_DLY_FINE_INT_DEFAULT,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN7523,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_AN7552,
	.gpon_dbru_48b = true,
	.gpon_reset_dbg_dly = true,
	.gpon_disable_bwm_len_check = true,
	.gpon_reset_on_start = true,
	.xpon_mode_comp = XPON_MODE_GPON |
			  XPON_MODE_EPON,
};

/* AN7581 uses the 1G GPON MAC with its own PCS/PMA PHY backend. */
static const struct airoha_xpon_match_data an7581_xpon_data = {
	.version = airoha_en7581,
	.wan_mode_mask = SCU_WAN_MODE_MASK_EN7580,
	.gpon_fine_delay = DBG_DLY_FINE_INT_DEFAULT,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN7523,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_EN7523,
	/* Bit 15 reports a zero grant on AN7581, not grant calculation done. */
	.gpon_irq_mask = GPON_INT_DEFAULT_MASK & ~INT_CAL_GNT_SIZE_DONE,
	.gpon_dbru_48b = true,
	.gpon_has_del_rx_stop = true,
	.gpon_reset_on_start = true,
	.gpon_rearm_tx_on_overhead = true,
	.scu_dying_gasp_status = true,
	.xpon_mode_comp = XPON_MODE_GPON |
			  XPON_MODE_EPON |
			  XPON_MODE_XEPON |
			  XPON_MODE_XGPON |
			  XPON_MODE_XGSPON,
};

/* AN7583 asymmetric GPON retains the shared 1G MAC interface. */
static const struct airoha_xpon_match_data an7583_xpon_data = {
	.version = airoha_an7583,
	.wan_mode_mask = SCU_WAN_MODE_MASK_EN7580,
	.gpon_fine_delay = DBG_DLY_FINE_INT_DEFAULT,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN7523,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_EN7523,
	/* Leave the unhandled grant-calculation interrupt masked. */
	.gpon_irq_mask = GPON_INT_DEFAULT_MASK & ~INT_CAL_GNT_SIZE_DONE,
	.gpon_dbru_48b = true,
	.gpon_has_del_rx_stop = true,
	.gpon_reset_on_start = true,
	.gpon_rearm_tx_on_overhead = true,
	.scu_dying_gasp_status = true,
	.xpon_mode_comp = XPON_MODE_GPON |
			  XPON_MODE_EPON |
			  XPON_MODE_XEPON |
			  XPON_MODE_XGPON |
			  XPON_MODE_XGSPON,
};

static const struct of_device_id airoha_xpon_of_match[] = {
	{ .compatible = "econet,en751221-xpon", .data = &en751221_xpon_data },
	{ .compatible = "airoha,en751627-xpon", .data = &en7528_xpon_data },
	{ .compatible = "airoha,en7528-xpon", .data = &en7528_xpon_data },
	{ .compatible = "airoha,en7580-xpon", .data = &en7580_xpon_data },
	{ .compatible = "airoha,en7523-xpon", .data = &en7523_xpon_data },
	{ .compatible = "airoha,an7581-xpon", .data = &an7581_xpon_data },
	{ .compatible = "airoha,an7552-xpon", .data = &an7552_xpon_data },
	{ .compatible = "airoha,an7583-xpon", .data = &an7583_xpon_data },
	{}
};

int airoha_xpon_add_hw(struct airoha_eth *eth, struct device_node *np,
		       struct net_device *netdev)
{
	const struct of_device_id *match;
	struct platform_device *pdev;
	struct device *dev;
	void *group;
	const struct airoha_xpon_match_data *data;
	const struct airoha_xpon_link_ops *link_ops;
	struct device_node *eth_node;
	struct xpon_priv *priv;
	struct resource *res;
	int ret;

	if (eth->xpon)
		return -EBUSY;

	match = of_match_node(airoha_xpon_of_match, np);
	if (!match)
		return dev_err_probe(eth->dev, -EINVAL,
				     "unsupported xPON hardware %pOF\n", np);
	data = match->data;

	/* Retain the DT platform device for resource, IRQ, PHY and reset
	 * lookups, but do not bind a second platform driver to it.
	 */
	pdev = of_find_device_by_node(np);
	if (!pdev)
		return dev_err_probe(eth->dev, -EPROBE_DEFER,
				     "xPON resource device is not available\n");
	dev = &pdev->dev;

	group = devres_open_group(dev, NULL, GFP_KERNEL);
	if (!group) {
		put_device(dev);
		return -ENOMEM;
	}

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv) {
		ret = -ENOMEM;
		goto err_release;
	}

	priv->dev = dev;
	priv->pdev = pdev;
	priv->devres_group = group;
	priv->match_data = data;
	/* The EN7580 dedicated 10G MAC starts in XGS-PON mode. */
	priv->mode = data->version == econet_en7580 ?
		XPON_MODE_XGSPON : XPON_MODE_GPON;
	spin_lock_init(&priv->epon_lock);
	mutex_init(&priv->xgspon_lock);
	priv->epon_enabled_links = BIT(0);

	INIT_DELAYED_WORK(&priv->phy_link_work, airoha_xpon_phy_link_work_fn);
	priv->scu = syscon_regmap_lookup_by_phandle(dev->of_node, "airoha,scu");
	if (IS_ERR(priv->scu)) {
		ret = dev_err_probe(dev, PTR_ERR(priv->scu),
				    "failed to get SCU regmap\n");
		goto err_put_gdm;
	}

	priv->mac_reset = devm_reset_control_get_optional_exclusive(dev, "mac");
	if (IS_ERR(priv->mac_reset)) {
		ret = dev_err_probe(dev, PTR_ERR(priv->mac_reset),
				    "failed to get xPON MAC reset\n");
		goto err_put_gdm;
	}
	if (airoha_xpon_is_xgspon(priv) && !priv->mac_reset) {
		ret = -EINVAL;
		goto err_put_gdm;
	}

	priv->phy = devm_phy_get(dev, "xpon");
	if (IS_ERR(priv->phy)) {
		ret = dev_err_probe(dev, PTR_ERR(priv->phy),
				    "failed to get digital xPON PHY\n");
		goto err_put_gdm;
	}

	/* The Ethernet core owns and selects GDM2.  Never discover a different
	 * netdev through the global namespace during xPON initialization.
	 */
	eth_node = of_parse_phandle(dev->of_node, "ethernet", 0);
	if (eth_node) {
		if (!of_device_is_available(eth_node) ||
		    eth_node != netdev->dev.of_node) {
			ret = dev_err_probe(dev, -EINVAL,
					    "xPON ethernet phandle does not select GDM2 PON\n");
			of_node_put(eth_node);
			goto err_put_gdm;
		}
		dev_info(dev, "%s datapath phandle: %pOF\n",
			 airoha_xpon_mode_name(priv->mode), eth_node);
		of_node_put(eth_node);
	} else if (airoha_xpon_is_xgspon(priv)) {
		ret = dev_err_probe(dev, -EINVAL, "missing GDM2 phandle\n");
		goto err_put_gdm;
	}
	dev_hold(netdev);
	priv->gdm_dev = netdev;
	dev_info(dev, "resolved xPON datapath to %s\n", priv->gdm_dev->name);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "mac");
	if (!res)
		res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		ret = dev_err_probe(dev, -EINVAL, "missing mac resource\n");
		goto err_put_gdm;
	}

	priv->xpon_base = devm_ioremap_resource(dev, res);
	if (IS_ERR(priv->xpon_base)) {
		ret = dev_err_probe(dev, PTR_ERR(priv->xpon_base),
				    "needs xPON mac base\n");
		goto err_put_gdm;
	}

	priv->gpon_reg = priv->xpon_base + GPON_REG_OFFSET;
	priv->xgspon_reg = priv->xpon_base + XGSPON_REG_OFFSET;
	priv->epon_reg = priv->xpon_base + EPON_REG_OFFSET;

	priv->mac_irq = -1;
	if (!priv->match_data->mac_irq_via_eth) {
		priv->mac_irq = platform_get_irq_byname(pdev, "mac");
		if (priv->mac_irq < 0)
			priv->mac_irq = platform_get_irq(pdev, 0);
		if (priv->mac_irq < 0) {
			ret = dev_err_probe(dev, priv->mac_irq, "needs mac irq\n");
			goto err_put_gdm;
		}

		/* One IRQ descriptor for all PON engines.  GPON/EPON run in
		 * hardirq context; XGS-PON is handed to the threaded callback.
		 */
		ret = devm_request_threaded_irq(dev, priv->mac_irq,
						airoha_xpon_mac_irq,
						airoha_xpon_mac_thread,
						IRQF_ONESHOT,
						"xpon-mac", priv);
		if (ret) {
			ret = dev_err_probe(dev, ret, "cannot handle xPON mac irq");
			goto err_put_gdm;
		}
	}

	/* Dying-gasp is optional but must remain available if a runtime
	 * transition enters GPON. The handler ignores other protocols and
	 * never queues work after the GPON workqueue has been released.
	 */
	priv->dying_gasp_irq = platform_get_irq_byname_optional(pdev, "dying-gasp");
	if (priv->dying_gasp_irq == -ENXIO ||
	    priv->dying_gasp_irq == -ENOENT) {
		priv->dying_gasp_irq = -1;
	} else if (priv->dying_gasp_irq < 0) {
		ret = dev_err_probe(dev, priv->dying_gasp_irq,
				    "failed to get dying-gasp IRQ\n");
		goto err_put_gdm;
	} else {
		ret = devm_request_irq(dev, priv->dying_gasp_irq,
				       airoha_dying_gasp_irq, 0, "xpon-dying-gasp", priv);
		if (ret) {
			ret = dev_err_probe(dev, ret,
				"failed to request dying-gasp IRQ\n");
			goto err_put_gdm;
		}
	}

	/* ->hw_prepare() executes during registration. Store generic state in
	 * xpon_device, retaining SoC-specific configuration in xpon_priv.
	 * Do not advertise protocols whose MAC backend is not implemented yet.
	 */
	priv->xpon = xpon_device_alloc(priv->dev, 0);
	if (IS_ERR(priv->xpon)) {
		ret = PTR_ERR(priv->xpon);
		priv->xpon = NULL;
		goto err_cleanup_mode;
	}
	ret = xpon_device_setup(priv->xpon, priv->gdm_dev, &airoha_core_ops,
				priv, priv->mode,
				priv->match_data->xpon_mode_comp &
				(XPON_MODE_GPON | XPON_MODE_EPON | XPON_MODE_XGSPON |
				 XPON_MODE_XEPON));
	if (!ret)
		ret = xpon_device_register_allocated(priv->xpon);
	if (ret) {
		xpon_device_free(priv->xpon);
		priv->xpon = NULL;
		ret = dev_err_probe(priv->dev, ret,
				    "failed to configure/register xPON device\n");
		goto err_cleanup_mode;
	}

	if (airoha_xpon_is_xgspon(priv)) {
		ret = airoha_xpon_frontend_set_mode(priv);
		if (!ret)
			ret = airoha_xpon_finish_xgspon(priv);
		if (ret)
			goto err_xgspon;
		platform_set_drvdata(pdev, priv);
		eth->xpon = priv;
		devres_close_group(dev, group);
		return 0;
	}

	/* net/xpon has resolved the named or legacy frontend at registration. */
	ret = airoha_xpon_frontend_set_mode(priv);
	if (ret) {
		ret = dev_err_probe(dev, ret,
				    "failed to configure optical frontend mode\n");
		goto err_unregister_core;
	}

	if (!airoha_xpon_is_gpon(priv))
		xpon_link_report(priv->xpon, 1, 0, XPON_LINK_DISABLED, true);

	link_ops = airoha_xpon_get_link_ops(priv);
	ret = airoha_eth_register_xpon(priv->gdm_dev, priv->mode, link_ops,
				       priv);
	if (ret)
		goto err_unregister_core;

	airoha_xpon_update_netdev_link(priv, false);

	if (airoha_xpon_is_gpon(priv)) {
		ret = airoha_xpon_tod_init(pdev, priv);
		if (ret == -EPROBE_DEFER)
			goto err_unregister_xpon;
		if (ret)
			dev_warn(dev, "ToD unavailable (%d), continuing without it\n", ret);
		ret = airoha_xpon_register_gpon_omci(priv);
		if (ret) {
			ret = dev_err_probe(dev, ret, "error on register OMCI");
			goto err_unregister_xpon;
		}
	}

	if (!airoha_xpon_is_gpon(priv)) {
		ret = airoha_xpon_register_epon_oam(priv);
		if (ret)
			goto err_unregister_xpon;
	}

	platform_set_drvdata(pdev, priv);
	if (airoha_xpon_is_gpon(priv)) {
		ret = devm_device_add_group(dev, &gpon_bip_group);
		if (ret)
			dev_warn(dev, "failed to add the BIP sysfs group: %d\n",
				 ret);
	}
	eth->xpon = priv;
	devres_close_group(dev, group);
	return 0;

err_xgspon:
	airoha_xgspon_stop_services(priv);
	airoha_xgspon_stop_hardware(priv);
	xpon_device_unregister(priv->xpon);
	priv->xpon = NULL;
	goto err_put_gdm;
err_unregister_xpon:
	airoha_eth_unregister_xpon(priv->gdm_dev, link_ops, priv);
err_unregister_core:
	airoha_xpon_tod_remove(priv);
	airoha_xpon_unregister_epon_oam(priv);
	xpon_device_unregister(priv->xpon);
	priv->xpon = NULL;
err_cleanup_mode:
	if (airoha_xpon_is_xgspon(priv)) {
		airoha_xgspon_stop_hardware(priv);
	} else {
		/* Registration can fail before hw_prepare() installs the action. */
		devm_remove_action_nowarn(dev, airoha_xpon_cleanup_legacy, priv);
		airoha_xpon_cleanup_legacy(priv);
	}
err_put_gdm:
	if (priv->gdm_dev) {
		dev_put(priv->gdm_dev);
		priv->gdm_dev = NULL;
	}
err_release:
	ret = dev_err_probe(dev, ret, "error on register xPON MAC");
	devres_release_group(dev, group);
	put_device(dev);
	return ret;
}

void airoha_xpon_del_hw(struct airoha_eth *eth)
{
	const struct airoha_xpon_link_ops *link_ops;
	struct platform_device *pdev;
	struct xpon_priv *priv;
	struct device *dev;
	void *group;

	dev_info(eth->dev, "stoping xPON MAC\n");
	priv = eth->xpon;
	if (!priv)
		return;

	eth->xpon = NULL;
	pdev = priv->pdev;
	dev = priv->dev;
	group = priv->devres_group;
	if (airoha_xpon_is_xgspon(priv)) {
		airoha_xgspon_stop_services(priv);
		airoha_xgspon_stop_hardware(priv);
		xpon_device_unregister(priv->xpon);
		priv->xpon = NULL;
		dev_put(priv->gdm_dev);
		priv->gdm_dev = NULL;
		goto release;
	}

	dev_info(eth->dev, "removing xPON mode %s\n",
		 airoha_xpon_mode_name(priv->mode));

	/* Detach policy and quiesce the GPON MAC before releasing GDM2. */
	if (airoha_xpon_is_gpon(priv))
		airoha_xpon_unregister_gpon_omci(priv);

	link_ops = airoha_xpon_get_link_ops(priv);
	airoha_eth_unregister_xpon(priv->gdm_dev, link_ops, priv);

	if (!airoha_xpon_is_gpon(priv)) {
		epon_disable(priv);
	} else if (airoha_xpon_is_gpon(priv) &&
		   (READ_ONCE(priv->mac_enabled) || priv->phy_powered)) {
		/* Defensive fallback for a provider that failed to stop cleanly. */
		gpon_disable(priv);
	} else if (airoha_xpon_is_gpon(priv)) {
		airoha_xpon_tx_enable(priv, false);
		cancel_work_sync(&priv->irq_work);
		cancel_delayed_work_sync(&priv->to1_work);
		cancel_delayed_work_sync(&priv->to2_work);
	}

	airoha_xpon_tod_remove(priv);
	airoha_xpon_unregister_epon_oam(priv);
	xpon_device_unregister(priv->xpon);
	priv->xpon = NULL;

	devm_remove_action(priv->dev, airoha_xpon_cleanup_legacy, priv);
	airoha_xpon_cleanup_legacy(priv);
	dev_put(priv->gdm_dev);
	priv->gdm_dev = NULL;

release:
	platform_set_drvdata(pdev, NULL);
	devres_release_group(dev, group);
	put_device(dev);
}

void airoha_xpon_shutdown_hw(struct airoha_eth *eth)
{
	struct xpon_priv *priv = eth->xpon;

	if (!priv || !airoha_xpon_is_xgspon(priv))
		return;
	if (priv->phy)
		cancel_delayed_work_sync(&priv->phy_link_work);
	if (priv->xgspon)
		omci_device_stop(airoha_xgspon_omci_device(priv->xgspon));
	airoha_xgspon_stop_hardware(priv);
}

MODULE_DESCRIPTION("Airoha PON MAC driver");
MODULE_AUTHOR("Matheus Sampaio Queiroga <srherobrine20@gmail.com>");
MODULE_AUTHOR("Benjamin Larsson <benjamin.larsson@genexis.eu>");
MODULE_LICENSE("GPL");
