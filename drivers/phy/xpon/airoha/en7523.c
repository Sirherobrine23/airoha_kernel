// SPDX-License-Identifier: GPL-2.0-only
/* EN7523 xPON PHY backend. */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/sizes.h>

#include "xpon.h"

#define EN7523_SCU_IOMUX_CTRL_3		0x218
#define EN7523_SCU_IOMUX_PON_EN		BIT(0)

#define EN7523_CHIP_SCU_XTAL_STRAP	0x254
#define EN7523_CHIP_SCU_XTAL_25M	BIT(19)

/* Integrated PON PMA / LCPLL registers (offsets from xPON PHY base 0x1faf0000). */
#define EN7523_PMA_RX_CTRL_3010		0x3010
#define EN7523_PMA_RX_CTRL_3010_KBAND	BIT(10)
#define EN7523_PMA_TDC_FLT0		0x4128
#define EN7523_PMA_TDC_FLT1		0x412c
#define EN7523_PMA_TDC_FLT1_GPON_SEL	BIT(0)
#define EN7523_PMA_TDC_FLT1_A_TDC_MASK	GENMASK(11, 8)
#define EN7523_PMA_TDC_FLT2		0x4130
#define EN7523_PMA_TDC_FLT3		0x4134
#define EN7523_PMA_TDC_FLT3_SDM_UPD	BIT(28)
#define EN7523_PMA_TDC_PCW1_GPON	0x4148
#define EN7523_PMA_TDC_PCW2_EPON	0x414c
#define EN7523_PMA_TDC_RO1		0x4150
#define EN7523_PMA_TDC_RO1_PW_ST_MASK	GENMASK(3, 0)
#define EN7523_PMA_TDC_RO4_NCPO		0x415c
#define EN7523_PMA_SERDES_CTRL2		0x4208
#define EN7523_PMA_SERDES_TX_DIV_MODE	BIT(8)
#define EN7523_PMA_SYS_CTRL1		0x4304
#define EN7523_PMA_SYS_CTRL1_TX_RST_N	BIT(8)
#define EN7523_PMA_SYS_CTRL1_ALL_TX_RST	BIT(26)
#define EN7523_PMA_SYS_CTRL1_ALL_RX_RST	BIT(27)
#define EN7523_PMA_KBAND_4614		0x4614
#define EN7523_PMA_KBAND_4614_CDR_DIS	BIT(26)
#define EN7523_PMA_FREQ_4618		0x4618
#define EN7523_PMA_KBAND_461C		0x461c
#define EN7523_PMA_KBAND_4620		0x4620
#define EN7523_PMA_KBAND_4620_CDR_EN	BIT(20)
#define EN7523_SERDES_BEN_FORCE_MASK	GENMASK(31, 28)
#define EN7523_SERDES_BEN_FORCE_OFF	BIT(28)
#define EN7523_SERDES_BEN_FORCE_ON	(BIT(29) | BIT(28))

#define EN7523_NCPO_GPON_25M		0x63886595
#define EN7523_NCPO_GPON_40M		0x3e353f7c
#define EN7523_NCPO_EPON_25M		0x64000000
#define EN7523_NCPO_EPON_40M		0x3e800000
#define EN7523_NCPO_KBAND_TOL		0x10000
#define EN7523_LCPLL_A_TDC		2
#define EN7523_TDC_PW_ST_READY		10

struct en7523_xpon_phy_priv {
	struct regmap *chip_scu;
	bool xtal_40m;
	u32 ncpo_online;
	u32 trans_invert;
};

static bool en7523_xpon_phy_is_xtal_40m(struct airoha_xpon_phy *priv)
{
	struct en7523_xpon_phy_priv *ep = priv->soc_priv;
	u32 val = 0;

	if (!ep || !ep->chip_scu)
		return false;

	if (regmap_read(ep->chip_scu, EN7523_CHIP_SCU_XTAL_STRAP, &val))
		return false;

	return !(val & EN7523_CHIP_SCU_XTAL_25M);
}

/*
 * Run the vendor en7523_k_band() RX/TX VCO K-band calibration on 40 MHz XTAL
 * boards (RGS_XTAL_FREQ == 0), then release the TX/RX datapath resets.
 */
static void en7523_xpon_phy_k_band(struct airoha_xpon_phy *priv)
{
	struct en7523_xpon_phy_priv *ep = priv->soc_priv;
	u32 ncpo;
	int i;

	if (!ep || !ep->xtal_40m)
		return;

	for (i = 0; i < 9; i++) {
		mdelay(1);
		ncpo = airoha_xpon_phy_read(priv, EN7523_PMA_TDC_RO4_NCPO);
		if (ncpo > ep->ncpo_online - EN7523_NCPO_KBAND_TOL &&
		    ncpo < ep->ncpo_online + EN7523_NCPO_KBAND_TOL)
			break;
	}

	/* RX K-band */
	airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_4614, BIT(27), BIT(27));
	udelay(2);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_4620, BIT(21), 0);
	udelay(2);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_4620, BIT(21), BIT(21));
	mdelay(9);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_4620, BIT(21), 0);
	udelay(2);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_4614, BIT(27), 0);
	mdelay(5);

	/* TX K-band */
	airoha_xpon_phy_rmw(priv, EN7523_PMA_RX_CTRL_3010,
			    EN7523_PMA_RX_CTRL_3010_KBAND,
			    EN7523_PMA_RX_CTRL_3010_KBAND);
	udelay(2);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_4614, BIT(5), BIT(5));
	udelay(2);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_4614, BIT(6), BIT(6));
	udelay(2);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_461C, BIT(26), BIT(26));
	udelay(2);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_461C, BIT(27), BIT(27));
	mdelay(5);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_461C, BIT(27), 0);
	mdelay(1);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_461C, BIT(26), 0);

	/* Pulse global TX/RX datapath reset after K-band completes. */
	airoha_xpon_phy_rmw(priv, EN7523_PMA_SYS_CTRL1,
			    EN7523_PMA_SYS_CTRL1_ALL_TX_RST |
			    EN7523_PMA_SYS_CTRL1_ALL_RX_RST, 0);
	udelay(2);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_SYS_CTRL1,
			    EN7523_PMA_SYS_CTRL1_ALL_TX_RST |
			    EN7523_PMA_SYS_CTRL1_ALL_RX_RST,
			    EN7523_PMA_SYS_CTRL1_ALL_TX_RST |
			    EN7523_PMA_SYS_CTRL1_ALL_RX_RST);
}

static int
airoha_xpon_phy_configure_integrated_pma(struct airoha_xpon_phy *priv)
{
	struct en7523_xpon_phy_priv *ep = priv->soc_priv;
	bool gpon = priv->submode == AIROHA_XPON_PHY_SUBMODE_GPON;
	bool xtal_40m = en7523_xpon_phy_is_xtal_40m(priv);
	u32 invert = ep ? ep->trans_invert : XPON_SETTING_RX_SD_INV;
	u32 ncpo, val;

	if (ep)
		ep->xtal_40m = xtal_40m;

	/*
	 * Transceiver polarity bits: PMA RX-SD and SerDes burst-enable
	 * polarity mirror XPON_SETTING_RX_SD_INV / XPON_SETTING_BURST_EN_INV.
	 */
	airoha_xpon_phy_rmw(priv, XPON_PMA_CTRL0, BIT(29),
			    (invert & XPON_SETTING_RX_SD_INV) ? BIT(29) : 0);
	airoha_xpon_phy_rmw(priv, XPON_SERDES_CTRL0, BIT(24),
			    (invert & XPON_SETTING_BURST_EN_INV) ? BIT(24) : 0);

	airoha_xpon_phy_rmw(priv, EN7523_PMA_TDC_FLT1,
			    EN7523_PMA_TDC_FLT1_GPON_SEL,
			    gpon ? EN7523_PMA_TDC_FLT1_GPON_SEL : 0);
	airoha_xpon_phy_rmw(priv, XPON_PHYSET10, XPON_PHYSET10_GPON,
			    gpon ? XPON_PHYSET10_GPON : 0);
	udelay(2);

	airoha_xpon_phy_write(priv, XPON_FREQ_CTRL, 0x54101801);
	airoha_xpon_phy_write(priv, XPON_CDR_CTRL, 0x00380013);

	if (xtal_40m) {
		airoha_xpon_phy_write(priv, EN7523_PMA_RX_CTRL_3010, 0x001000f0);
		airoha_xpon_phy_write(priv, EN7523_PMA_FREQ_4618, 0x00000020);
		ncpo = gpon ? EN7523_NCPO_GPON_40M : EN7523_NCPO_EPON_40M;
	} else {
		ncpo = gpon ? EN7523_NCPO_GPON_25M : EN7523_NCPO_EPON_25M;
	}
	if (ep)
		ep->ncpo_online = ncpo;

	airoha_xpon_phy_write(priv, EN7523_PMA_TDC_FLT2, ncpo);
	airoha_xpon_phy_write(priv,
			      gpon ? EN7523_PMA_TDC_PCW1_GPON :
				     EN7523_PMA_TDC_PCW2_EPON,
			      ncpo);

	airoha_xpon_phy_rmw(priv, XPON_SERDES_CTRL19, GENMASK(15, 0),
			    gpon ? 0x0b02 : 0x0502);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_TDC_FLT1,
			    EN7523_PMA_TDC_FLT1_A_TDC_MASK,
			    FIELD_PREP(EN7523_PMA_TDC_FLT1_A_TDC_MASK,
				       EN7523_LCPLL_A_TDC));
	airoha_xpon_phy_rmw(priv, EN7523_PMA_SERDES_CTRL2,
			    EN7523_PMA_SERDES_TX_DIV_MODE,
			    gpon ? 0 : EN7523_PMA_SERDES_TX_DIV_MODE);

	airoha_xpon_phy_write(priv, XPON_RX_CTRL0, 0x18001722);
	airoha_xpon_phy_rmw(priv, XPON_SERDES_CTRL5, GENMASK(25, 16),
			    0x03f00000);
	airoha_xpon_phy_rmw(priv, XPON_PMA_CTRL13, BIT(0), BIT(0));
	airoha_xpon_phy_rmw(priv, XPON_PMA_CTRL12, BIT(16), BIT(16));
	airoha_xpon_phy_rmw(priv, XPON_PMA_CTRL0, BIT(28), 0);
	airoha_xpon_phy_write(priv, XPON_SERDES_CTRL18, 0x00000002);
	if (xtal_40m)
		airoha_xpon_phy_write(priv, EN7523_PMA_TDC_FLT0, 0x00000304);
	airoha_xpon_phy_rmw(priv, XPON_SERDES_CTRL0, BIT(0), BIT(0));

	/* Latch NCPO into LCPLL SDM, then re-enable rg_tdc_ck_en_and_los. */
	airoha_xpon_phy_rmw(priv, EN7523_PMA_TDC_FLT3,
			    EN7523_PMA_TDC_FLT3_SDM_UPD,
			    EN7523_PMA_TDC_FLT3_SDM_UPD);
	udelay(2);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_TDC_FLT3,
			    EN7523_PMA_TDC_FLT3_SDM_UPD, 0);
	mdelay(2);

	airoha_xpon_phy_rmw(priv, XPON_PMA_CTRL0, BIT(28), BIT(28));
	mdelay(1);
	airoha_xpon_phy_rmw(priv, XPON_PMA_CTRL0, BIT(30), BIT(30));
	airoha_xpon_phy_rmw(priv, XPON_RX_MODE_CTRL, GENMASK(2, 0), 0x1);

	val = airoha_xpon_phy_read(priv, XPON_SERDES_RESET);
	airoha_xpon_phy_write(priv, XPON_SERDES_RESET,
			      val | XPON_SERDES_RESET_RX |
			       XPON_SERDES_RESET_CDR);
	udelay(2);
	airoha_xpon_phy_write(priv, XPON_SERDES_RESET,
			      (val | XPON_SERDES_RESET_CDR) &
			       ~XPON_SERDES_RESET_RX);
	mdelay(1);

	/*
	 * Program the integrated-PMA transceiver values before resetting the
	 * xPON PLL and counters. The vendor EN7523/EN7528 sequence relies on
	 * these values being present when the reset is released. Resetting
	 * first can make the initial power-on miss PHY_READY.
	 */
	airoha_xpon_phy_write(priv, XPON_TDCSET2, XPON_TDCSET2_EN7571);
	airoha_xpon_phy_write(priv, XPON_GPON_DELIMITER_GUARD,
			      XPON_GPON_DELIMITER_DEFAULT);
	val = (ECONET_XPON_SETTING_EN757X & ~XPON_SETTING_INV_MASK) | invert;
	airoha_xpon_phy_write(priv, XPON_SETTING, val);

	/* Reset the PLL and counters only after all mode-dependent values have
	 * been programmed, matching the vendor bring-up order.
	 */
	val = airoha_xpon_phy_read(priv, XPON_PHYSET3);
	airoha_xpon_phy_write(priv, XPON_PHYSET3,
			      val | XPON_PHYSET3_PLL_RST |
			       XPON_PHYSET3_COUNTER_RST);
	mdelay(1);
	airoha_xpon_phy_write(priv, XPON_PHYSET3, val & ~BIT(2));
	mdelay(1);

	if (xtal_40m)
		en7523_xpon_phy_k_band(priv);

	val = airoha_xpon_phy_read(priv, XPON_INT_STATUS);
	airoha_xpon_phy_write(priv, XPON_INT_STATUS_CLR, val);
	val = airoha_xpon_phy_read(priv, XPON_PMA_INT_STATUS);
	airoha_xpon_phy_write(priv, XPON_PMA_INT_STATUS_CLR, val);
	airoha_xpon_phy_write(priv, XPON_INT_ENABLE, 0);
	airoha_xpon_phy_write(priv, XPON_PMA_INT_ENABLE, 0);

	dev_dbg(priv->dev, "EN7523 PMA configured: %s, %u MHz XTAL, ncpo=%#x\n",
		gpon ? "GPON" : "EPON", xtal_40m ? 40 : 25, ncpo);

	return 0;
}

static int airoha_en7523_xpon_phy_probe(struct airoha_xpon_phy *priv,
					struct platform_device *pdev)
{
	struct en7523_xpon_phy_priv *ep;
	struct regmap *chip_scu;
	bool rx_sd_normal;

	ep = devm_kzalloc(priv->dev, sizeof(*ep), GFP_KERNEL);
	if (!ep)
		return -ENOMEM;

	chip_scu = syscon_regmap_lookup_by_compatible("airoha,chip-scu");
	if (!IS_ERR(chip_scu))
		ep->chip_scu = chip_scu;

	/*
	 * Preserve EN7571's active-low RX-SD default (XPON_SETTING = 0x14f)
	 * when no explicit polarity override is present in DT, while allowing
	 * EN7570 and active-high transceivers to opt into 0x10f via
	 * rx-sd-normal / airoha,rx-sd-normal and honoring all invert flags.
	 */
	ep->trans_invert = priv->trans_invert;
	rx_sd_normal = device_property_read_bool(priv->dev, "rx-sd-normal") ||
		       device_property_read_bool(priv->dev,
						 "airoha,rx-sd-normal");
	if (!rx_sd_normal)
		ep->trans_invert |= XPON_SETTING_RX_SD_INV;

	priv->soc_priv = ep;
	return 0;
}

static int airoha_en7523_xpon_phy_configure(struct airoha_xpon_phy *priv)
{
	u32 mode;
	int ret;

	mode = priv->submode == AIROHA_XPON_PHY_SUBMODE_GPON ?
		EN7523_SCU_WAN_MODE_GPON : EN7523_SCU_WAN_MODE_EPON;

	ret = regmap_update_bits(priv->scu, EN7523_SCU_WAN_CONF,
				 EN7523_SCU_WAN_MODE_MASK, mode);
	if (ret)
		return dev_err_probe(priv->dev, ret,
				     "failed to select xPON WAN mode\n");
	udelay(2);

	ret = regmap_update_bits(priv->scu, EN7523_SCU_IOMUX_CTRL_3,
				 EN7523_SCU_IOMUX_PON_EN,
				 EN7523_SCU_IOMUX_PON_EN);
	if (ret)
		return dev_err_probe(priv->dev, ret,
				     "failed to enable xPON I/O mux\n");

	ret = airoha_xpon_phy_configure_integrated_pma(priv);
	if (ret)
		return ret;

	/* The stock EN7523 phy.ko enables the BIP/FEC/LOF counters too. */
	econet_xpon_phy_counter_init(priv);
	return 0;
}

static void en7523_xpon_phy_complete_ready(struct airoha_xpon_phy *priv)
{
	u32 ro1 = 0;
	int i;

	/*
	 * Match vendor EN7523 phy_ready_handler(): retrigger LCPLL TDC dig_pwdb
	 * until ro_lcpll_tdc_tdcpw_st settles (> 10), then pulse rg_tx_reset_n
	 * so the TX serializer aligns to the recovered clock.
	 */
	for (i = 0; i < 7; i++) {
		airoha_xpon_phy_rmw(priv, XPON_PMA_CTRL8, BIT(0), 0);
		udelay(2);
		airoha_xpon_phy_rmw(priv, XPON_PMA_CTRL8, BIT(0), BIT(0));
		mdelay(1);

		ro1 = airoha_xpon_phy_read(priv, EN7523_PMA_TDC_RO1);
		if (FIELD_GET(EN7523_PMA_TDC_RO1_PW_ST_MASK, ro1) >
		    EN7523_TDC_PW_ST_READY)
			break;
	}
	if (i == 7)
		dev_warn(priv->dev,
			 "EN7523 LCPLL TDC reset did not settle (ro1=%#010x)\n",
			 ro1);

	mdelay(3);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_SYS_CTRL1,
			    EN7523_PMA_SYS_CTRL1_TX_RST_N, 0);
	udelay(2);
	airoha_xpon_phy_rmw(priv, EN7523_PMA_SYS_CTRL1,
			    EN7523_PMA_SYS_CTRL1_TX_RST_N,
			    EN7523_PMA_SYS_CTRL1_TX_RST_N);
	mdelay(1);
}

static void en7523_xpon_phy_reset_rx(struct airoha_xpon_phy *priv)
{
	u32 val;

	en7523_xpon_phy_k_band(priv);
	val = airoha_xpon_phy_read(priv, XPON_PHYSET3);
	airoha_xpon_phy_write(priv, XPON_PHYSET3,
			      val | XPON_PHYSET3_PLL_RST |
			       XPON_PHYSET3_COUNTER_RST);
	mdelay(1);
	airoha_xpon_phy_write(priv, XPON_PHYSET3, val);
}

static int en7523_xpon_phy_set_tx_calibration_mode(struct airoha_xpon_phy *priv,
						   bool enable)
{
	u32 val;

	if (enable) {
		/*
		 * Mirror vendor en7571_TGEN()/mt7570_TGEN(): disable CDR
		 * lock-to-data, assert internal SerDes BEN, and drive PRBS23
		 * while the BoB sweeps T0C/T1C (optical TX stays gated off).
		 */
		airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_4620,
				    EN7523_PMA_KBAND_4620_CDR_EN,
				    EN7523_PMA_KBAND_4620_CDR_EN);
		airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_4614,
				    EN7523_PMA_KBAND_4614_CDR_DIS,
				    EN7523_PMA_KBAND_4614_CDR_DIS);
		airoha_xpon_phy_rmw(priv, XPON_SERDES_BEN_CTRL,
				    EN7523_SERDES_BEN_FORCE_ON,
				    EN7523_SERDES_BEN_FORCE_ON);
		airoha_xpon_phy_write(priv, XPON_BISTCTL_LOOPBACK_SEL,
				      XPON_BIST_PRBS23);
		airoha_xpon_phy_write(priv, XPON_BISTCTL_PRBS_TX_EN, 1);
	} else {
		airoha_xpon_phy_write(priv, XPON_BISTCTL_PRBS_TX_EN, 0);
		airoha_xpon_phy_write(priv, XPON_BISTCTL_LOOPBACK_SEL, 0);
		val = airoha_xpon_phy_read(priv, XPON_SERDES_BEN_CTRL) &
		      ~EN7523_SERDES_BEN_FORCE_MASK;
		airoha_xpon_phy_write(priv, XPON_SERDES_BEN_CTRL,
				      val | EN7523_SERDES_BEN_FORCE_OFF);
		airoha_xpon_phy_write(priv, XPON_SERDES_BEN_CTRL, val);
		airoha_xpon_phy_rmw(priv, EN7523_PMA_KBAND_4614,
				    EN7523_PMA_KBAND_4614_CDR_DIS, 0);
	}

	return 0;
}

static const struct airoha_xpon_phy_soc_data airoha_en7523_xpon_phy_data = {
	.name = "EN7523",
	/* Same latch/read/clear sequence in the stock phy_bip_counter(). */
	.has_gpon_bip = true,
	.needs_tx_calib = true,
	.min_size = 0x480c,
	.gpon_bit_delay_reg = XPON_GPON_TX_BIT_DELAY,
	.gpon_bit_delay_mask = XPON_GPON_TX_BIT_DELAY_MASK,
	.has_integrated_pma = true,
	.probe = airoha_en7523_xpon_phy_probe,
	.set_tx_calibration_mode = en7523_xpon_phy_set_tx_calibration_mode,
	.complete_ready = en7523_xpon_phy_complete_ready,
	.reset_rx = en7523_xpon_phy_reset_rx,
	.configure = airoha_en7523_xpon_phy_configure,
};

static const struct of_device_id en7523_xpon_phy_of_match[] = {
	{ .compatible = "airoha,en7523-xpon-phy", .data = &airoha_en7523_xpon_phy_data },
	{ }
};
MODULE_DEVICE_TABLE(of, en7523_xpon_phy_of_match);

static struct platform_driver en7523_xpon_phy_driver = {
	.probe = airoha_xpon_phy_probe,
	.shutdown = airoha_xpon_phy_shutdown,
	.driver = {
		.name = "airoha-en7523-xpon-phy",
		.of_match_table = en7523_xpon_phy_of_match,
	},
};
module_platform_driver(en7523_xpon_phy_driver);

MODULE_DESCRIPTION("Airoha EN7523 xPON PHY driver");
MODULE_AUTHOR("Matheus Sampaio Queiroga <srherobrine20@gmail.com>");
MODULE_LICENSE("GPL");
