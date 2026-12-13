/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __AIROHA_XDSL_H
#define __AIROHA_XDSL_H

#include <linux/bits.h>
#include <linux/types.h>
#include <uapi/linux/airoha_xdsl.h>

/* SCU registers (relative to SCU regmap base 0x1fb00000). */
#define SCU_DMT_BANK			0x0034
#define SCU_DMT_BANK_VAL		0x80050000
#define SCU_WAN_CONF			0x0070
#define SCU_WAN_MODE_MASK		GENMASK(1, 0)
#define SCU_WAN_MODE_PTM		2
#define SCU_ADSL_RST			0x0084

/* DMT system block (relative to DMT base 0x1f900000). */
#define DMT_VERSION			0x0000
#define DMT_INT_STATUS0			0x0004 /* read-to-clear */
#define DMT_INT_SYMBOL_IRQ		BIT(0)
#define DMT_INT_DYING_GASP		BIT(1)
#define DMT_INT_MASK3			0x000c
#define DMT_INT_MASK2			0x000d
#define DMT_INT_MASK1			0x000e
#define DMT_INT_MASK0			0x000f
#define DMT_INT_MASK4			0x0013
#define DMT_INT_MASKED			1
#define DMT_SYS_TX_IDFT_POINT		0x0015
#define DMT_SYS_ANNEX_MODE		0x0016
#define DMT_SYS_CLR_ISR			0x0057 /* byte: clear ISR */
#define DMT_QAM_RMS4_PWR		0x0420
#define DMT_QAM_RMS4_PWR_VAL		0x16a09e
#define DMT_DIAG_MODE			0x0c39 /* byte: diag mode */
#define DMT_DIAG_MODE_GHS		0x3

/* AFE indirect / I2C-like controller (relative to DMT base 0x1f900000). */
#define AFE_CTRL_TRIG			0x0812 /* byte: write 0x1 to trigger */
#define AFE_CTRL_MULTI_RST0		0x081c
#define AFE_CTRL_MULTI_RST1		0x0820
#define AFE_CTRL_MULTI_RST2		0x0824
#define AFE_CTRL_MULTI_RST3		0x0828
#define AFE_CTRL_CMD			0x0860
#define AFE_CTRL_CMD_READ		BIT(24)
#define AFE_A10627_I2C_ID		0x5d

/* TPSTC inside DMT window. */
#define DMT_TPSTC_TX_CFG		0x0f00
#define DMT_TPSTC_RX_CFG		0x1080
#define DMT_TPSTC_MODE_MASK		GENMASK(3, 0)
#define DMT_TPSTC_PTM_MODE		2

/* PTM-TC MAC block (0x1fb62000). */
#define PTM_RST_REG			0x0000
#define PTM_RST_SW_RESET		BIT(0)
#define PTM_RST_RESET			BIT(1)
#define PTM_CTRL			0x0004
#define PTM_CTRL_TX_EN			BIT(0)
#define PTM_CTRL_RX_EN			BIT(8)
#define PTM_CTRL_UL_PEDGE_DRV		BIT(16)
#define PTM_CTRL_U_CELL_BASE_MODE	BIT(17)
#define PTM_CTRL_TX_FIFO_SIZE		BIT(24)

struct device;
struct regmap;
struct reset_control;

enum airoha_xdsl_mode {
	// AIROHA_XDSL_MODE_ADSL = 0,
	// AIROHA_XDSL_MODE_VDSL2 = 5,

	AIROHA_XDSL_MODE_GLITE = 0,
	AIROHA_XDSL_MODE_T1_413,
	AIROHA_XDSL_MODE_GDMT,
	AIROHA_XDSL_MODE_MULTIMODE,
	AIROHA_XDSL_MODE_ADSL2,
	AIROHA_XDSL_MODE_ADSL2PLUS,
	AIROHA_XDSL_MODE_VDSL2,
	AIROHA_XDSL_MODE_ADSL2PLUS_MULTI,
};

enum airoha_xdsl_annex {
	AIROHA_XDSL_ANNEX_A = 0,
	AIROHA_XDSL_ANNEX_B = 1,
};

struct airoha_xdsl_hw {
	struct device *dev;
	void __iomem *dmt_base;
	struct regmap *scu;
	struct reset_control *dmt_reset;
};

struct airoha_xdsl_afe_ops {
	int (*init)(struct airoha_xdsl_hw *hw);
	int (*set_dsl_mode)(struct airoha_xdsl_hw *hw,
			    enum airoha_xdsl_mode mode);
};

extern const struct airoha_xdsl_afe_ops airoha_xdsl_afe_a10627_ops;

int airoha_xdsl_dmt_bank_set(struct airoha_xdsl_hw *hw);
int airoha_xdsl_dmt_hw_init(struct airoha_xdsl_hw *hw,
			    enum airoha_xdsl_mode mode,
			    enum airoha_xdsl_annex annex);
void airoha_xdsl_dmt_unmask_all(struct airoha_xdsl_hw *hw);
u32 airoha_xdsl_dmt_irq_ack(struct airoha_xdsl_hw *hw);

struct airoha_xdsl_hw;

/* DMT Sys registers (0x1f900000 + offset) */
#define DMT_HAL_SYS_INT_STATUS		0x0004
#define DMT_HAL_SYS_INT_MASK3		0x000c
#define DMT_HAL_SYS_INT_MASK2		0x000d
#define DMT_HAL_SYS_INT_MASK1		0x000e
#define DMT_HAL_SYS_INT_MASK0		0x000f
#define DMT_HAL_SYS_INT_MASK4		0x0013
#define DMT_HAL_SYS_TX_IDFT_POINT	0x0015
#define DMT_HAL_SYS_ANNEX_MODE		0x0016
#define DMT_HAL_SYS_XDSL_MODE		0x0017
#define DMT_HAL_SYS_RX_FFT_POINT	0x0019
#define DMT_HAL_SYS_RX_IDFT_POINT	0x001a
#define DMT_HAL_SYS_TX_IFFT_POINT	0x001b
#define DMT_HAL_SYS_RX_TOTAL_TONE_NUM	0x001c
#define DMT_HAL_SYS_TX_TOTAL_TONE_NUM	0x001e
#define DMT_HAL_SYS_RX_TONE_UPDATE	0x0023
#define DMT_HAL_SYS_TX_CS		0x0028
#define DMT_HAL_SYS_TX_CP		0x002a
#define DMT_HAL_SYS_RX_CE		0x002c
#define DMT_HAL_SYS_RX_CP		0x002e
#define DMT_HAL_SYS_CLR_ISR		0x0057

/* DMT QAM */
#define DMT_HAL_QAM_RMS4_PWR		0x0420
#define DMT_HAL_QAM_RMS4_PWR_MASK	0x001fffff
#define DMT_HAL_QAM_RMS4_PWR_GHS	0x0016a09e

/* DMT Symbol Generator */
#define DMT_HAL_SYMGEN_SIGNAL		0x0500
#define DMT_HAL_SYMGEN_TX_FIFO_RDY	0x0507
#define DMT_HAL_SYMGEN_PRBS0		0x051c
#define DMT_HAL_SYMGEN_PRBS1		0x0520
#define DMT_HAL_SYMGEN_PRBS_MASK	0x01ffffff
#define DMT_HAL_SYMGEN_GHS_ARM_VAL	0x00c00040

/* DMT IFFT/FFT */
#define DMT_HAL_IFFT_BIT_STEAL_BASE	0x05c0

/* DMT RX Filter */
#define DMT_HAL_RXFLTR_AFE_DC_OFFSET	0x08d2

/* DMT TEQ */
#define DMT_HAL_TEQ_BYPASS0		0x0901
#define DMT_HAL_TEQ_BYPASS1		0x0902
#define DMT_HAL_TEQ_BYPASS2		0x0903
#define DMT_HAL_TEQ_COEFF1		0x094c
#define DMT_HAL_TEQ_COEFF0		0x094e
#define DMT_HAL_TEQ_COEFF2		0x0952

/* DMT PLL */
#define DMT_HAL_PLL_EN			0x0ac3

/* DMT Diag */
#define DMT_HAL_DIAG_INT_PERIOD		0x0c0b
#define DMT_HAL_DIAG_RX_SYM_CNT		0x0c34
#define DMT_HAL_DIAG_MODE		0x0c39
#define DMT_HAL_DIAG_MODE_GHS		3

/* DMT TPSTC */
#define DMT_HAL_TPSTC_TX_CFG		0x0f00
#define DMT_HAL_TPSTC_RX_CFG		0x1080
#define DMT_HAL_TPSTC_MODE_MASK		0x00000003
#define DMT_HAL_TPSTC_MODE_ATM		1
#define DMT_HAL_TPSTC_MODE_PTM		2

/* Sys HAL */
void airoha_xdsl_hal_set_tx_cp_cs(struct airoha_xdsl_hw *hw, u16 cp, u16 cs);
void airoha_xdsl_hal_set_tx_idft_point(struct airoha_xdsl_hw *hw, u8 val);
void airoha_xdsl_hal_set_tx_ifft_point(struct airoha_xdsl_hw *hw, u8 val);
void airoha_xdsl_hal_set_rx_idft_point(struct airoha_xdsl_hw *hw, u8 val);
void airoha_xdsl_hal_set_rx_fft_point(struct airoha_xdsl_hw *hw, u8 val);
void airoha_xdsl_hal_set_rx_cp_ce(struct airoha_xdsl_hw *hw, u16 cp, u16 ce);
void airoha_xdsl_hal_set_rx_total_tone_num(struct airoha_xdsl_hw *hw, u16 num);
void airoha_xdsl_hal_set_tx_total_tone_num(struct airoha_xdsl_hw *hw, u16 num);
void airoha_xdsl_hal_set_xdsl_mode(struct airoha_xdsl_hw *hw, u8 mode);
void airoha_xdsl_hal_set_annex_mode(struct airoha_xdsl_hw *hw, u8 annex);
void airoha_xdsl_hal_set_dmt_int_mask(struct airoha_xdsl_hw *hw, u8 idx, bool mask);
u32 airoha_xdsl_hal_get_int_status(struct airoha_xdsl_hw *hw);
void airoha_xdsl_hal_set_clr_isr(struct airoha_xdsl_hw *hw, u8 val);

/* PLL / Diag / SymGen / IFFT / QAM / Filter / TEQ / TPSTC */
void airoha_xdsl_hal_set_pll(struct airoha_xdsl_hw *hw, bool enable);
void airoha_xdsl_hal_diag_set_int_period(struct airoha_xdsl_hw *hw, u8 period);
void airoha_xdsl_hal_diag_get_rx_sym_cnt(struct airoha_xdsl_hw *hw,
					 u16 *sym_cnt, u16 *sf_cnt);
void airoha_xdsl_hal_diag_set_mode(struct airoha_xdsl_hw *hw, u8 mode);
int airoha_xdsl_hal_symgen_signal(struct airoha_xdsl_hw *hw, u32 val);
void airoha_xdsl_hal_symgen_generic_prbs(struct airoha_xdsl_hw *hw,
					 u32 prbs0, u32 prbs1);
void airoha_xdsl_hal_ifft_bit_steal(struct airoha_xdsl_hw *hw, u32 val);
void airoha_xdsl_hal_qam_set_rms4_pwr(struct airoha_xdsl_hw *hw, u32 pwr);
void airoha_xdsl_hal_rxfltr_set_afe_dc_offset(struct airoha_xdsl_hw *hw, s16 off);
void airoha_xdsl_hal_teq_bypass(struct airoha_xdsl_hw *hw);
void airoha_xdsl_hal_teq_write_coeff(struct airoha_xdsl_hw *hw,
				     u16 c0, u16 c1, u16 c2);
void airoha_xdsl_hal_tpstc_set_mode(struct airoha_xdsl_hw *hw, u32 mode);

/* DMT / G.hs bring-up */
int airoha_xdsl_dmt_ghs_hw_reset(struct airoha_xdsl_hw *hw, u8 int_period);
void airoha_xdsl_dmt_get_rx_symbol_cnt(struct airoha_xdsl_hw *hw,
				       u16 *sym_cnt, u16 *sf_cnt);

struct airoha_xdsl_hw;

#define AFE_I2C_ID_EN7556		0x5d
#define AFE_I2C_ID_A10627		0x10

#define AFE_EN7556_REG_COUNT		0x34
#define AFE_A10627_REG_COUNT		0x2c

void airoha_xdsl_afe_set_i2c_id(struct airoha_xdsl_hw *hw, u8 i2c_id);
u32 airoha_xdsl_afe_read(struct airoha_xdsl_hw *hw, u8 i2c_id, u32 reg);
void airoha_xdsl_afe_write_multi_reset(struct airoha_xdsl_hw *hw);
void airoha_xdsl_afe_write_slot(struct airoha_xdsl_hw *hw, u8 slot, u32 reg,
				u32 val);
int airoha_xdsl_afe_write_enable(struct airoha_xdsl_hw *hw, u8 i2c_id,
				 u8 count);
void airoha_xdsl_afe_write(struct airoha_xdsl_hw *hw, u32 reg, u32 val);

int airoha_xdsl_afe_a10627_init(struct airoha_xdsl_hw *hw);
int airoha_xdsl_afe_a10627_set_dsl_mode(struct airoha_xdsl_hw *hw,
					enum airoha_xdsl_mode mode);

void airoha_xdsl_afe_cfg(struct airoha_xdsl_hw *hw);
void airoha_xdsl_afe_rx_set_gain(struct airoha_xdsl_hw *hw, u8 p1, u8 p2,
				 u8 p3);
void airoha_xdsl_afe_tx_write_dac_gain(struct airoha_xdsl_hw *hw, u8 gain);
void airoha_xdsl_afe_set_tx_upshift(struct airoha_xdsl_hw *hw, u8 factor);
void airoha_xdsl_afe_tx_write_txf_fc(struct airoha_xdsl_hw *hw, u8 fc);
void airoha_xdsl_afe_sf_ctrl(struct airoha_xdsl_hw *hw, u8 val);
void airoha_xdsl_afe_set_dt_tune(struct airoha_xdsl_hw *hw);
void airoha_xdsl_afe_set_clkm70_type(struct airoha_xdsl_hw *hw);

extern const struct airoha_xdsl_afe_ops airoha_xdsl_afe_a10627_ops;

#define AIROHA_XDSL_PTM_MAX_BEARERS	8

/* PTM-TC MAC counter registers (relative to ptm_base 0x1fb62000). */
#define PTM_BACP_FIELD0			0x0010
#define PTM_BACP_FIELD1			0x0014
#define PTM_BACP_FIELD2			0x0018
#define PTM_BACP_FIELD3			0x001c
#define PTM_BACP_FIELD_EN		0x0020

#define PTM_TMAC_PKT_CNT_BASE		0x0100
#define PTM_TMAC_PKT_CNT_CLR		0x0120
#define PTM_RMAC_PKT_CNT_BASE		0x0130
#define PTM_RMAC_PKT_CNT_CLR		0x0150
#define PTM_RMAC_CRCE_CNT_BASE		0x0160
#define PTM_RMAC_CRCE_CNT_CLR		0x0180
#define PTM_UTXM_PKT_CNT_P0		0x0190
#define PTM_URXM_PKT_CNT_P0		0x01c0

struct airoha_xdsl_ptm_stats {
	u32 tx_pkts[AIROHA_XDSL_PTM_MAX_BEARERS];
	u32 rx_pkts[AIROHA_XDSL_PTM_MAX_BEARERS];
	u32 rx_crc_err[AIROHA_XDSL_PTM_MAX_BEARERS];
	u32 utxm_pkts;
	u32 urxm_pkts;
};

void airoha_xdsl_ptm_reset(void __iomem *ptm_base);
void airoha_xdsl_ptm_init(void __iomem *ptm_base);
void airoha_xdsl_ptm_set_enable(void __iomem *ptm_base, bool enable);
void airoha_xdsl_ptm_read_stats(void __iomem *ptm_base,
				struct airoha_xdsl_ptm_stats *stats);
void airoha_xdsl_ptm_clear_stats(void __iomem *ptm_base);

struct regmap;

#define AIROHA_XDSL_ATM_PHYS_BASE	0x1fb60000
#define AIROHA_XDSL_ATM_MIN_SIZE	0x0c00
#define AIROHA_XDSL_ATM_MAX_VCS		10

#define SCU_WAN_MODE_ATM		0
#define DMT_TPSTC_ATM_MODE		1

/* TSARM registers (relative to sar_base 0x1fb60000). */
#define TSARM_RAI			0x0000
#define TSARM_GFR			0x0004
#define TSARM_GFR_TX_EN			BIT(0)
#define TSARM_GFR_RX_EN			BIT(1)
#define TSARM_GFR_SW_RESET		BIT(31)
#define TSARM_TSTBR			0x0008
#define TSARM_RMPLR			0x000c
#define TSARM_TXDBCSR			0x0010
#define TSARM_TXMBCSR			0x0014
#define TSARM_RXDBCSR			0x0018
#define TSARM_RXMBCSR			0x001c
#define TSARM_LIRQ			0x0020
#define TSARM_IRQBA			0x0024
#define TSARM_IRQLEN			0x0028
#define TSARM_IRQH			0x002c
#define TSARM_IRQC			0x0030

#define TSARM_TX_VC_CFG_BASE		0x0100
#define TSARM_RX_VC_CFG_BASE		0x0400
#define TSARM_VC_CFG_EN			BIT(31)
#define TSARM_VC_VPI_SHIFT		20
#define TSARM_VC_VCI_SHIFT		4

#define TSARM_MIB_CC_TX			0x0640
#define TSARM_MIB_CC_RX			0x0740
#define TSARM_MIB_MIS_RX		0x0744

enum airoha_xdsl_tc_mode {
	AIROHA_XDSL_TC_ATM = 0,
	AIROHA_XDSL_TC_PTM = 1,
};

struct airoha_xdsl_atm_stats {
	u32 tx_cc_pkts;
	u32 rx_cc_pkts;
	u32 rx_mis_pkts;
};

int airoha_xdsl_tc_set_mode(struct regmap *scu, void __iomem *dmt_base,
			    enum airoha_xdsl_tc_mode mode);
void airoha_xdsl_atm_reset(void __iomem *sar_base);
void airoha_xdsl_atm_init(void __iomem *sar_base);
void airoha_xdsl_atm_set_enable(void __iomem *sar_base, bool enable);
int airoha_xdsl_atm_vc_open(void __iomem *sar_base, unsigned int vc,
			    u8 vpi, u16 vci);
void airoha_xdsl_atm_vc_close(void __iomem *sar_base, unsigned int vc);
void airoha_xdsl_atm_read_stats(void __iomem *sar_base,
				struct airoha_xdsl_atm_stats *stats);

struct airoha_xdsl_hw;

enum airoha_xdsl_rts_state {
	AIROHA_XDSL_RTS_IDLE = 0,
	AIROHA_XDSL_RTS_GHS_PROBE,
	AIROHA_XDSL_RTS_GHS_HANDSHAKE,
	AIROHA_XDSL_RTS_TRAINING,
	AIROHA_XDSL_RTS_CHANNEL_ANALYSIS,
	AIROHA_XDSL_RTS_EXCHANGE,
	AIROHA_XDSL_RTS_SHOWTIME,
	AIROHA_XDSL_RTS_TEARDOWN,
};

enum airoha_xdsl_rts_tc_mode {
	AIROHA_XDSL_RTS_TC_ATM = 0,
	AIROHA_XDSL_RTS_TC_PTM = 1,
};

typedef void (*airoha_xdsl_rts_link_cb)(void *priv, bool up,
					u32 ds_kbps, u32 us_kbps);

struct airoha_xdsl_rts {
	struct airoha_xdsl_hw *hw;
	enum airoha_xdsl_rts_state state;
	enum airoha_xdsl_mode mode;
	enum airoha_xdsl_annex annex;
	enum airoha_xdsl_rts_tc_mode tc_mode;
	u32 sym_cnt;
	u32 sf_cnt;
	u32 state_ticks;
	bool link_up;
	u32 ds_rate_kbps;
	u32 us_rate_kbps;
	airoha_xdsl_rts_link_cb link_notify;
	void *priv;
};

void airoha_xdsl_rts_init(struct airoha_xdsl_rts *rts,
			  struct airoha_xdsl_hw *hw,
			  airoha_xdsl_rts_link_cb link_notify, void *priv);
void airoha_xdsl_rts_reset(struct airoha_xdsl_rts *rts);
int airoha_xdsl_rts_start(struct airoha_xdsl_rts *rts,
			  enum airoha_xdsl_mode mode,
			  enum airoha_xdsl_annex annex,
			  enum airoha_xdsl_rts_tc_mode tc_mode);
void airoha_xdsl_rts_stop(struct airoha_xdsl_rts *rts);
void airoha_xdsl_rts_symbol_tick(struct airoha_xdsl_rts *rts, u32 rx_sym_cnt);

/* Fixed-point DSP & G.hs CRC helpers */
s16 airoha_xdsl_q15_mul(s16 a, s16 b);
s32 airoha_xdsl_q31_sat(s64 val);
u32 airoha_xdsl_log2_q8(u32 val);
s32 airoha_xdsl_snr_db_x10(u32 signal_pwr, u32 noise_pwr);
u16 airoha_xdsl_crc16_ccitt(const u8 *data, size_t len);
u8 airoha_xdsl_crc8(const u8 *data, size_t len);

struct airoha_xdsl_hw;

enum airoha_xdsl_ghs_state {
	AIROHA_XDSL_GHS_SILENT = 0,
	AIROHA_XDSL_GHS_R_TONES_REQ,
	AIROHA_XDSL_GHS_C_TONES,
	AIROHA_XDSL_GHS_R_TONE1,
	AIROHA_XDSL_GHS_C_GALF1,
	AIROHA_XDSL_GHS_R_FLAG1,
	AIROHA_XDSL_GHS_CL_RX,
	AIROHA_XDSL_GHS_CLR_TX,
	AIROHA_XDSL_GHS_MS_EXCHANGE,
	AIROHA_XDSL_GHS_ACK_DONE,
};

enum airoha_xdsl_ghs_msg_type {
	AIROHA_XDSL_GHS_MSG_CL = 0x01,
	AIROHA_XDSL_GHS_MSG_CLR = 0x02,
	AIROHA_XDSL_GHS_MSG_MS = 0x03,
	AIROHA_XDSL_GHS_MSG_ACK = 0x04,
	AIROHA_XDSL_GHS_MSG_NAK = 0x05,
	AIROHA_XDSL_GHS_MSG_REQ_CLR = 0x06,
};

enum airoha_xdsl_ghs_neg_mode {
	AIROHA_XDSL_GHS_NEG_NONE = 0,
	AIROHA_XDSL_GHS_NEG_ADSL1,
	AIROHA_XDSL_GHS_NEG_ADSL2,
	AIROHA_XDSL_GHS_NEG_VDSL2,
};

enum airoha_xdsl_ghs_tc_mode {
	AIROHA_XDSL_GHS_TC_ATM = 1,
	AIROHA_XDSL_GHS_TC_PTM = 2,
};

struct airoha_xdsl_ghs {
	struct airoha_xdsl_hw *hw;
	enum airoha_xdsl_ghs_state state;
	enum airoha_xdsl_ghs_neg_mode neg_mode;
	enum airoha_xdsl_ghs_tc_mode neg_tc;
	u8 annex;
	bool vdsl_path;
	u32 tick_count;
	u32 state_ticks;
	u16 tx_tones[4];
	u16 rx_tones[4];
	u8 rx_frame[64];
	u8 rx_len;
	u8 tx_frame[64];
	u8 tx_len;
	bool handshake_done;
};

void airoha_xdsl_ghs_init(struct airoha_xdsl_ghs *ghs,
			  struct airoha_xdsl_hw *hw,
			  u8 annex, bool vdsl_path);
void airoha_xdsl_ghs_reset(struct airoha_xdsl_ghs *ghs);
void airoha_xdsl_ghs_tx_tab_init(struct airoha_xdsl_ghs *ghs, bool issue2);
void airoha_xdsl_ghs_rx_tab_init(struct airoha_xdsl_ghs *ghs);
void airoha_xdsl_ghs_band_reset(struct airoha_xdsl_ghs *ghs);
void airoha_xdsl_ghs_fft_reset(struct airoha_xdsl_ghs *ghs);
void airoha_xdsl_ghs_filter_reset(struct airoha_xdsl_ghs *ghs);
int airoha_xdsl_ghs_start_probe(struct airoha_xdsl_ghs *ghs);
int airoha_xdsl_ghs_step(struct airoha_xdsl_ghs *ghs);

enum airoha_xdsl_vdsl2_profile {
	AIROHA_VDSL2_PROFILE_8A = 0,
	AIROHA_VDSL2_PROFILE_8B,
	AIROHA_VDSL2_PROFILE_8C,
	AIROHA_VDSL2_PROFILE_8D,
	AIROHA_VDSL2_PROFILE_12A,
	AIROHA_VDSL2_PROFILE_12B,
	AIROHA_VDSL2_PROFILE_17A,
	AIROHA_VDSL2_PROFILE_30A,
	AIROHA_VDSL2_PROFILE_35B,
};

enum airoha_xdsl_vdsl2_state {
	AIROHA_VDSL2_STATE_IDLE = 0,
	AIROHA_VDSL2_STATE_O_SIGNATURE,
	AIROHA_VDSL2_STATE_R_P_VECTOR1,
	AIROHA_VDSL2_STATE_O_P_CHANNEL_DISCOVERY,
	AIROHA_VDSL2_STATE_R_P_TRAINING,
	AIROHA_VDSL2_STATE_O_P_TRAINING,
	AIROHA_VDSL2_STATE_CHANNEL_ANALYSIS,
	AIROHA_VDSL2_STATE_EXCHANGE,
	AIROHA_VDSL2_STATE_SHOWTIME,
};

struct airoha_xdsl_vdsl2 {
	struct airoha_xdsl_hw *hw;
	enum airoha_xdsl_vdsl2_profile profile;
	enum airoha_xdsl_vdsl2_state state;
	enum airoha_xdsl_annex annex;
	u32 state_ticks;
	u32 ds_rate_kbps;
	u32 us_rate_kbps;
	s32 snr_margin_db_x10;
	bool showtime;
};

void airoha_xdsl_vdsl2_init(struct airoha_xdsl_vdsl2 *vdsl,
			    struct airoha_xdsl_hw *hw);
void airoha_xdsl_vdsl2_reset(struct airoha_xdsl_vdsl2 *vdsl);
int airoha_xdsl_vdsl2_configure_profile(struct airoha_xdsl_vdsl2 *vdsl,
					enum airoha_xdsl_vdsl2_profile profile,
					enum airoha_xdsl_annex annex);
bool airoha_xdsl_vdsl2_step(struct airoha_xdsl_vdsl2 *vdsl, u32 rx_sym_cnt);

struct airoha_xdsl_hw;

enum airoha_xdsl_adsl_std {
	AIROHA_XDSL_ADSL_G992_1_ADSL1 = 0,
	AIROHA_XDSL_ADSL_G992_2_GLITE,
	AIROHA_XDSL_ADSL_G992_3_ADSL2,
	AIROHA_XDSL_ADSL_G992_5_ADSL2PLUS,
};

enum airoha_xdsl_adsl_state {
	AIROHA_XDSL_ADSL_IDLE = 0,
	AIROHA_XDSL_ADSL_ACTIVATION,
	AIROHA_XDSL_ADSL_TRAINING,
	AIROHA_XDSL_ADSL_CHANNEL_ANALYSIS,
	AIROHA_XDSL_ADSL_EXCHANGE,
	AIROHA_XDSL_ADSL_SHOWTIME,
};

struct airoha_xdsl_adsl {
	struct airoha_xdsl_hw *hw;
	enum airoha_xdsl_adsl_std std;
	enum airoha_xdsl_adsl_state state;
	u8 annex;
	bool ptm_mode;
	u32 state_ticks;
	u32 ds_rate_kbps;
	u32 us_rate_kbps;
	s32 snr_db_x10;
	bool showtime;
};

void airoha_xdsl_adsl_init(struct airoha_xdsl_adsl *adsl,
			   struct airoha_xdsl_hw *hw,
			   enum airoha_xdsl_adsl_std std,
			   u8 annex, bool ptm_mode);
void airoha_xdsl_adsl_reset(struct airoha_xdsl_adsl *adsl);
int airoha_xdsl_adsl_configure(struct airoha_xdsl_adsl *adsl);
int airoha_xdsl_adsl_step(struct airoha_xdsl_adsl *adsl);

struct airoha_xdsl_nl_status {
	u8 running;
	u8 tc_mode;
	u8 dsl_mode;
	u8 annex;
	u8 rts_state;
	u8 ghs_state;
	u8 vdsl2_state;
	u8 adsl_state;
	u8 link;
	u32 uptime_s;
	u32 irq_cnt;
	u32 irq_spurious;
	u32 sym_cnt;
	u32 rx_afe_max;
	u32 ds_kbps;
	u32 us_kbps;
	u32 ds_attndr_kbps;
	u32 us_attndr_kbps;
	s32 ds_snr_x10;
	s32 us_snr_x10;
	s32 ds_attn_x10;
	s32 us_attn_x10;
	u32 ptm_tx0;
	u32 ptm_rx0;
	u32 ptm_crc_err;
	u32 atm_tx_cc;
	u32 atm_rx_cc;
	u32 atm_mis_rx;
	char version[32];
	char chipset[64];
};

struct airoha_xdsl_nl_ops {
	void (*get_status)(void *priv, struct airoha_xdsl_nl_status *st);
	int (*set_config)(void *priv, bool has_tc, u8 tc_mode,
			  bool has_dsl, u8 dsl_mode, bool has_annex, u8 annex);
};

int airoha_xdsl_nl_register(const struct airoha_xdsl_nl_ops *ops, void *priv);
void airoha_xdsl_nl_unregister(void);
void airoha_xdsl_nl_notify_state(void);



/* ==== AFE / PTM / Platform Constants ==== */
#define AFE_REG_CMD_DONE		0x0814
#define AFE_CMD_DONE_READ_BIT		BIT(0)
#define AFE_CMD_DONE_WRITE_BIT		BIT(8)
#define AFE_REG_READ_DATA		0x0818
#define AFE_REG_SLOT_DATA(s)		(0x081c + ((s) * 8))
#define AFE_REG_SLOT_ADDR(s)		(0x0820 + ((s) * 8))
#define AFE_REG_TRIG			0x0812
#define AFE_REG_COUNT			0x0813
#define AFE_REG_I2C_MODE		0x0842
#define AFE_REG_I2C_ID			0x0843
#define AFE_DIGITAL_BASE		0x1400
#define AFE_DIGITAL_REG(r)		(AFE_DIGITAL_BASE + ((r) * 0x10))
#define SCU_AFE_I2C_PINMUX		0x0860
#define SCU_AFE_I2C_PINMUX_MASK		0x02000000
#define SCU_AFE_I2C_PINMUX_VAL		0x01000000
#define AFE_CMD_POLL_MAX		4001

#define PTM_EN751627_BEARER_MASK	0xff

#define AIROHA_XDSL_DMT_PHYS_BASE	0x1f900000
#define AIROHA_XDSL_PTM_PHYS_BASE	0x1fb62000
#define AIROHA_XDSL_DMT_MIN_SIZE	0x2000
#define AIROHA_XDSL_PTM_MIN_SIZE	0x200
#define AIROHA_XDSL_NUM_DMT_IRQS	6

#define VERSION_DECODE(_ver)		(((_ver) >> 24) & 0xFF), (((_ver) >> 16) & 0xFF), \
					(((_ver) >> 8) & 0xFF), ((_ver) & 0xFF)

#endif /* __AIROHA_XDSL_H */
