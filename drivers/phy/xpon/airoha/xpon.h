/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __AIROHA_XPON_PHY_V2_H
#define __AIROHA_XPON_PHY_V2_H

#include <linux/bits.h>
#include <linux/io.h>
#include <linux/mod_devicetable.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <net/xpon/phy.h>

struct gpio_desc;
struct regmap;
struct reset_control;

#define ECONET_XPON_PHY_MIN_SIZE		0x0600
#define ECONET_SCU_PHY_CTRL0			0x860
#define ECONET_SCU_PHY_CTRL0_DIS		BIT(10)
#define ECONET_SCU_PHY_CTRL1			0x92c
#define ECONET_SCU_PHY_CTRL1_DIS		BIT(2)

#define EN7523_SCU_WAN_CONF			0x070
#define EN7523_SCU_WAN_MODE_MASK		GENMASK(7, 0)
#define EN7528_SCU_WAN_MODE_MASK		GENMASK(2, 0)
#define EN7523_SCU_WAN_MODE_GPON		0x00
#define EN7523_SCU_WAN_MODE_EPON		0x01
#define ECONET_XPON_TDCSET2			0x2d
#define ECONET_XPON_SETTING_EN757X		0x10f

#define XPON_PHYSET1				0x0100
#define XPON_PHYFWREADY				0x0104
#define XPON_PHYSET3				0x0108
#define XPON_PHYSET5				0x0110
#define XPON_PHYSET10				0x0124
#define XPON_PHYSTA1				0x0130
#define XPON_SETTING				0x0138
#define XPON_TDCSET2				0x01f8
#define XPON_RX_FEC_STATUS			0x021c
#define XPON_EPON_FRAME_ERR			0x0228
#define XPON_RX_COUNTER_ENABLE			0x0230
#define XPON_RX_COUNTER_CTRL			0x0234
#define XPON_RX_BIP_COUNTER			0x024c
#define XPON_RX_BIP_LATCH			BIT(2)
#define XPON_RX_BIP_CLEAR			BIT(3)
#define XPON_RX_FEC_LATCH			BIT(0)
#define XPON_RX_FRAME_LATCH			BIT(4)
#define XPON_RX_FEC_CORRECTED_BYTES		0x0238
#define XPON_RX_FEC_CORRECTED_CW		0x023c
#define XPON_RX_FEC_UNCORRECTABLE_CW		0x0240
#define XPON_RX_FEC_TOTAL_CW			0x0244
#define XPON_RX_FEC_SECONDS			0x0248
#define XPON_RX_FRAME_COUNT_LOW			0x0250
#define XPON_RX_FRAME_COUNT_HIGH		0x0254
#define XPON_RX_LOF_COUNTER			0x0258
#define XPON_RX_COUNTER_CTRL2			0x0298
#define XPON_EPON_SYNC_STATUS			0x029c
#define XPON_PSYNC_DET_CNT			0x0318
#define XPON_RX_FIFO_EMPTY_CNT			0x03a4
#define XPON_GPON_PREAMBLE			0x0400
#define XPON_GPON_DELIMITER_GUARD		0x0404
#define XPON_GPON_EXT_PREAMBLE			0x0408
#define XPON_TX_FEC_STATUS			0x040c
#define XPON_GPON_TX_COUNTER_CTRL		0x0424
#define XPON_GPON_TX_FRAME_COUNTER		0x0434
#define XPON_GPON_TX_BURST_COUNTER		0x0438
#define XPON_TX_FEC_FRAME_COUNTER		0x043c
#define XPON_BISTCTL_LOOPBACK_SEL		0x04a0
#define XPON_BISTCTL_PRBS_TX_EN			0x04a4
#define XPON_TRANS_STATUS			0x05e0
#define XPON_INT_ENABLE				0x05f0
#define XPON_INT_STATUS_CLR			0x05f4
#define XPON_INT_STATUS				0x05f8
#define EN7528_XPON_REG_580			0x0580

#define XPON_XGS_RX_SYNC_CTRL			0x0a04
#define XPON_XGS_TX_CTRL			0x0a08
#define XPON_XGS_PHY_RST_N			0x0a0c
#define XPON_XGS_INT_STA			0x0a10
#define XPON_XGS_INT_EN				0x0a14
#define XPON_XGS_PREAMBLE_UPPER			0x0a18
#define XPON_XGS_PREAMBLE_LOWER			0x0a1c
#define XPON_XGS_DELIMITER_UPPER		0x0a38
#define XPON_XGS_DELIMITER_LOWER		0x0a3c
#define XPON_XGS_TX_FEC_ENABLE			0x0a58
#define XPON_XGS_PSBU_INFO			0x0a5c
#define XPON_XGS_DBG_CTRL			0x0a84
#define XPON_XGS_RX_CW_START_CNT		0x0a88
#define XPON_XGS_RX_CW_END_CNT			0x0a8c
#define XPON_XGS_RX_FRAME2PHYD_CNT		0x0a90
#define XPON_XGS_RX_SOF2MAC_CNT			0x0a94
#define XPON_XGS_RX_EOF2MAC_CNT			0x0a98
#define XPON_XGS_TX_SOF2PHYD_CNT		0x0a9c
#define XPON_XGS_TX_EOF2PHYD_CNT		0x0b00
#define XPON_XGS_TX_START2PHYA_CNT		0x0b04
#define XPON_XGS_TX_END2PHYA_CNT		0x0b08
#define XPON_XGS_PSYNC_MISMATCH_CNT		0x0b10
#define XPON_XGS_SFC_HEC_ERR_CNT		0x0b14
#define XPON_XGS_LOF_CNT			0x0b18
#define XPON_XGS_RX_SYNC_ST			0x0b1c
#define XPON_XGS_PON_ID_HEC_ERR_CNT		0x0b20
#define XPON_XGS_FEC_UNCORR_CW_CNT		0x0b24
#define XPON_XGS_FEC_CORR_CW_CNT		0x0b28
#define XPON_XGS_TX_ERR_FLAG			0x0b2c
#define XPON_XGS_PHYA_STA			0x0b3c
#define XPON_XGS_PHYA_INT_STA			0x0b40
#define XPON_XGS_PHYA_INT_EN			0x0b44
#define XPON_XGS_SFP_VLD_LEVEL			0x0b48
#define XPON_XGS_SFP_STA			0x0b4c
#define XPON_XGS_PHY_STA			0x0b54
#define XPON_XGS_SFC_HEC_1BIT_CNT		0x0b8c
#define XPON_XGS_SFC_HEC_2BIT_CNT		0x0b90
#define XPON_XGS_PONID_HEC_1BIT_CNT		0x0b94
#define XPON_XGS_PONID_HEC_2BIT_CNT		0x0b98
#define XPON_XGS_PHYD_DLY_STA			0x0b9c
#define XPON_XGS_FEC_TOTAL_CW_CNT		0x0ba4
#define XPON_XGS_FEC_CORR_BYTE_CNT		0x0ba8
#define XPON_XGS_PSBD_HEC_ERR_CNT		0x0bac
#define XPON_XGS_FEC_ERR_SECONDS		0x0bbc
#define XPON_XGS_SUPPOSED_LASER_ON		0x0bc4
#define XPON_XGS_ACTUAL_LASER_ON		0x0bc8
#define XPON_XGS_TX_FEC_STA			0x0bcc

#define XPON_XEPON_TX_CTRL_CFG			0x1018
#define XPON_XEPON_RX_CTRL_CFG			0x101c
#define XPON_XEPON_INT_STATUS			0x1020
#define XPON_XEPON_INT_EN			0x1024
#define XPON_XEPON_BER_CNT			0x1044
#define XPON_XEPON_6466DEC_ERR_CNT		0x1048
#define XPON_XEPON_FEC_DEC_ERR_CNT		0x104c
#define XPON_XEPON_RX_SOF_NUM			0x1054
#define XPON_XEPON_RX_EOF_NUM			0x1058
#define XPON_XEPON_TX_MAC_SOF_NUM		0x105c
#define XPON_XEPON_TX_MAC_EOF_NUM		0x1060
#define XPON_XEPON_TX_GB_SOF_NUM		0x1064
#define XPON_XEPON_TX_GB_EOF_NUM		0x1068
#define XPON_XEPON_RX_SYNC_STATUS		0x106c
#define XPON_XEPON_SFP_STATUS			0x1224
#define XPON_XEPON_ALL_CDWD			0x1294
#define XPON_XEPON_NO_ERR_CDWD			0x1298
#define XPON_XEPON_CORR_CDWD			0x129c
#define XPON_XEPON_UNCORR_CDWD			0x12a0
#define XPON_XEPON_ERR_BYTE			0x12a4
#define XPON_XEPON_ERR_BIT			0x12a8
#define XPON_XEPON_FEC_ERR_SECOND		0x12ac
#define XPON_XEPON_RX_INFO_CSR			0x12b0
#define XPON_XEPON_RX_SYNC_OK_CNT		0x12b8
#define XPON_XEPON_RX_SYNC_LOSS_CNT		0x12bc
#define XPON_XEPON_MAC_GB_SOB_CNT		0x12c4

#define XPON_RX_CTRL0				0x3028
#define XPON_PMA_CTRL0				0x4100
#define XPON_PMA_CTRL8				0x4110
#define XPON_PMA_CTRL12				0x4120
#define XPON_PMA_CTRL13				0x4124
#define XPON_SERDES_CTRL0			0x4200
#define XPON_SERDES_RESET			0x4204
#define XPON_SERDES_CTRL5			0x4214
#define XPON_SERDES_BEN_CTRL			0x4244
#define XPON_SERDES_CTRL18			0x4248
#define XPON_SERDES_CTRL19			0x424c
#define XPON_GPON_TX_BIT_DELAY			0x433c
#define XPON_RX_MODE_CTRL			0x4344
#define XPON_CDR_CTRL				0x4530
#define XPON_FREQ_CTRL				0x4608
#define XPON_PMA_INT_STATUS			0x4800
#define XPON_PMA_INT_ENABLE			0x4804
#define XPON_PMA_INT_STATUS_CLR			0x4808

#define XPON_PHYSET1_TX_LOCK_REF		BIT(24)
#define XPON_PHYFWREADY_READY			BIT(0)
#define XPON_PHYSET3_PLL_RST			BIT(31)
#define XPON_PHYSET3_COUNTER_RST		BIT(27)
#define XPON_PHYSET10_GPON			BIT(31)
#define XPON_PHYSTA1_STATE_MASK			GENMASK(20, 18)
#define XPON_PHYSTA1_SYNCING			2
#define XPON_PHYSTA1_READY			6
#define XPON_RX_SYNC_MASK			GENMASK(3, 0)
#define XPON_RX_SYNC_READY			0x0a
#define XPON_TRANS_STATUS_LOS			BIT(0)
#define XPON_SERDES_RESET_RX			BIT(9)
#define XPON_SERDES_RESET_CDR			BIT(8)

#define XPON_GPON_PREAMBLE_GUARD_MASK		GENMASK(7, 0)
#define XPON_GPON_PREAMBLE_T1_MASK		GENMASK(15, 8)
#define XPON_GPON_PREAMBLE_T2_MASK		GENMASK(23, 16)
#define XPON_GPON_PREAMBLE_T3_MASK		GENMASK(31, 24)

#define XPON_GPON_EXT_O3_O4_MASK		GENMASK(7, 0)
#define XPON_GPON_EXT_O5_MASK			GENMASK(15, 8)
#define XPON_GPON_EXT_MODE			BIT(16)
#define XPON_GPON_EXT_OPER_MASK			GENMASK(18, 17)
#define XPON_GPON_TX_BIT_DELAY_MASK		GENMASK(7, 0)
#define XPON_PHYSET5_BIT_DELAY_MASK		GENMASK(21, 19)
#define XPON_PHYSET5_BIT_DELAY_EN		BIT(23)

#define XPON_GPON_TX_ENABLE_PATTERN		0xaa
#define XPON_GPON_TX_COUNTER_ENABLE		BIT(3)
#define XPON_BIST_PRBS23			0x06

#define ECONET_XPON_COUNTER_ENABLE_MASK		GENMASK(2, 0)
#define ECONET_XPON_COUNTER_CLEAR_RX0		BIT(0)
#define ECONET_XPON_COUNTER_CLEAR_RX1		BIT(1)
#define ECONET_XPON_COUNTER_CLEAR_RX2		BIT(2)
#define ECONET_XPON_COUNTER_CLEAR_GPON_TX	BIT(3)
#define ECONET_XPON_COUNTER_CLEAR_RX3		BIT(4)
#define ECONET_XPON_COUNTER_CLEAR_ALL		GENMASK(4, 0)
#define XPON_FEC_STATUS_ACTIVE			BIT(15)

#define XPON_SETTING_EN7571			0x0000014f
#define XPON_SETTING_TX_SD_INV			BIT(4)
#define XPON_SETTING_TX_FAULT_INV		BIT(5)
#define XPON_SETTING_RX_SD_INV			BIT(6)
#define XPON_SETTING_BURST_EN_INV		BIT(7)
#define XPON_SETTING_INV_MASK			(XPON_SETTING_TX_SD_INV | \
						 XPON_SETTING_TX_FAULT_INV | \
						 XPON_SETTING_RX_SD_INV | \
						 XPON_SETTING_BURST_EN_INV)
#define XPON_TDCSET2_EN7571			0x0000002d
#define XPON_GPON_DELIMITER_DEFAULT		0xaaab5983
#define XPON_READY_RECOVERY_MS			5000

#define AIROHA_XPON_PHY_DELAY			0xffff

/* Internal Airoha PHY submode selector (never exported outside Airoha). */
enum airoha_xpon_phy_submode {
	AIROHA_XPON_PHY_SUBMODE_GPON = 0,
	AIROHA_XPON_PHY_SUBMODE_EPON = 1,
	AIROHA_XPON_PHY_SUBMODE_XGSPON = 2,
	AIROHA_XPON_PHY_SUBMODE_XEPON_10G_10G = 3,
	AIROHA_XPON_PHY_SUBMODE_XEPON_10G_1G = 4,
};

struct airoha_xpon_phy;
struct airoha_an758x_xgspon;

struct airoha_xpon_phy_soc_data {
	const char *name;
	u32 min_size;
	u32 pma_offset;
	u32 ana_offset;
	u32 gpon_bit_delay_reg;
	u32 gpon_bit_delay_mask;
	u32 gpon_bit_delay_enable;
	bool has_integrated_pma;
	bool manages_fw_ready;
	bool has_gpon_bip;
	bool has_xgspon_profiles;
	bool needs_tx_calib;
	enum airoha_xpon_phy_submode default_submode;
	const struct xpon_link_mode *modes;
	size_t num_modes;

	int (*pre_init)(struct airoha_xpon_phy *priv);
	int (*probe)(struct airoha_xpon_phy *priv, struct platform_device *pdev);
	void (*shutdown)(struct airoha_xpon_phy *priv);

	/* Optional custom lifecycle overrides (used by 10G SoCs). */
	int (*init)(struct airoha_xpon_phy *priv);
	void (*exit)(struct airoha_xpon_phy *priv);
	int (*set_submode)(struct airoha_xpon_phy *priv,
			   enum airoha_xpon_phy_submode submode);
	int (*power_on)(struct airoha_xpon_phy *priv);
	int (*power_off)(struct airoha_xpon_phy *priv);

	int (*get_link_state)(struct airoha_xpon_phy *priv, bool *ready, bool *los);
	int (*set_tx_enable)(struct airoha_xpon_phy *priv, bool enable);
	int (*set_tx_calibration_mode)(struct airoha_xpon_phy *priv, bool enable);
	int (*configure)(struct airoha_xpon_phy *priv);
	void (*complete_ready)(struct airoha_xpon_phy *priv);
	void (*reset_rx)(struct airoha_xpon_phy *priv);
	int (*get_sset_count)(struct airoha_xpon_phy *priv);
	void (*get_strings)(struct airoha_xpon_phy *priv, u8 *data);
	int (*get_debug_stats)(struct airoha_xpon_phy *priv, u64 *data);
};

struct airoha_xpon_phy {
	struct device *dev;
	const struct airoha_xpon_phy_soc_data *soc;
	struct xpon_phy *xphy;
	struct xpon_phy_desc xphy_desc;
	void __iomem *base;
	void __iomem *pma_base;
	void __iomem *ana_base;
	void *soc_priv;
	struct airoha_an758x_xgspon *xgspon;
	struct regmap *scu;
	struct gpio_desc *tx_disable_gpio;
	struct gpio_desc *vcc_disable_gpio;
	struct reset_control *reset;
	u32 trans_invert;
	enum airoha_xpon_phy_submode submode;
	struct delayed_work ready_work;
	bool initialized;
	bool powered;
	bool ready_reported;
	bool tx_enabled;
	spinlock_t counter_lock;
	/* BIP errors not yet sent to the OLT in REI, and since probe */
	u32 bip_unreported;
	u32 bip_total;
};

struct airoha_xpon_phy_step {
	u16 reg;
	u32 mask;
	u32 value;
};

extern const struct xpon_link_mode airoha_xpon_phy_1g_modes[];
extern const size_t airoha_xpon_phy_1g_num_modes;

u32 airoha_xpon_phy_read(struct airoha_xpon_phy *priv, u32 reg);
void airoha_xpon_phy_write(struct airoha_xpon_phy *priv, u32 reg, u32 val);
void airoha_xpon_phy_rmw(struct airoha_xpon_phy *priv, u32 reg, u32 mask, u32 val);
void airoha_xpon_phy_run(struct airoha_xpon_phy *priv,
			 const struct airoha_xpon_phy_step *seq, size_t count);
void airoha_xpon_phy_set_tx_gpio(struct airoha_xpon_phy *priv, bool enable);
void airoha_xpon_phy_set_vcc_enabled(struct airoha_xpon_phy *priv, bool enable);

int airoha_xpon_phy_probe(struct platform_device *pdev);
void airoha_xpon_phy_shutdown(struct platform_device *pdev);
void econet_xpon_phy_counter_init(struct airoha_xpon_phy *priv);
void econet_xpon_phy_counter_clear(struct airoha_xpon_phy *priv, u32 mask);

#endif /* __AIROHA_XPON_PHY_V2_H */
