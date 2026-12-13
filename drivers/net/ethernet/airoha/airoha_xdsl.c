// SPDX-License-Identifier: GPL-2.0-only
/**
 * Econet xDSL PTM/AFE/DMT driver
 *
 * Copyright (c) 2026 AIROHA Inc
 * Author: Matheus Sampaio Queiroga <srherobrine20@gmail.com>
 */
#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/ethtool.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of_net.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/sysfs.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/bitops.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/mutex.h>
#include <net/genetlink.h>

#include "airoha_eth.h"
#include "airoha_xdsl.h"

void airoha_xdsl_hal_set_tx_cp_cs(struct airoha_xdsl_hw *hw, u16 cp, u16 cs)
{
	writew(cp, hw->dmt_base + DMT_HAL_SYS_TX_CP);
	writew(cs, hw->dmt_base + DMT_HAL_SYS_TX_CS);
}

void airoha_xdsl_hal_set_tx_idft_point(struct airoha_xdsl_hw *hw, u8 val)
{
	writeb(val, hw->dmt_base + DMT_HAL_SYS_TX_IDFT_POINT);
}

void airoha_xdsl_hal_set_tx_ifft_point(struct airoha_xdsl_hw *hw, u8 val)
{
	writeb(val, hw->dmt_base + DMT_HAL_SYS_TX_IFFT_POINT);
}

void airoha_xdsl_hal_set_rx_idft_point(struct airoha_xdsl_hw *hw, u8 val)
{
	writeb(val, hw->dmt_base + DMT_HAL_SYS_RX_IDFT_POINT);
}

void airoha_xdsl_hal_set_rx_fft_point(struct airoha_xdsl_hw *hw, u8 val)
{
	writeb(val, hw->dmt_base + DMT_HAL_SYS_RX_FFT_POINT);
}

void airoha_xdsl_hal_set_rx_cp_ce(struct airoha_xdsl_hw *hw, u16 cp, u16 ce)
{
	writew(cp, hw->dmt_base + DMT_HAL_SYS_RX_CP);
	writew(ce, hw->dmt_base + DMT_HAL_SYS_RX_CE);
}

void airoha_xdsl_hal_set_rx_total_tone_num(struct airoha_xdsl_hw *hw, u16 num)
{
	writew(num, hw->dmt_base + DMT_HAL_SYS_RX_TOTAL_TONE_NUM);
	writeb(1, hw->dmt_base + DMT_HAL_SYS_RX_TONE_UPDATE);
}

void airoha_xdsl_hal_set_tx_total_tone_num(struct airoha_xdsl_hw *hw, u16 num)
{
	writew(num, hw->dmt_base + DMT_HAL_SYS_TX_TOTAL_TONE_NUM);
}

void airoha_xdsl_hal_set_xdsl_mode(struct airoha_xdsl_hw *hw, u8 mode)
{
	writeb(mode, hw->dmt_base + DMT_HAL_SYS_XDSL_MODE);
}

void airoha_xdsl_hal_set_annex_mode(struct airoha_xdsl_hw *hw, u8 annex)
{
	writeb(annex, hw->dmt_base + DMT_HAL_SYS_ANNEX_MODE);
}

void airoha_xdsl_hal_set_dmt_int_mask(struct airoha_xdsl_hw *hw, u8 idx, bool mask)
{
	u8 val = mask ? 1 : 0;

	switch (idx) {
	case 0:
		writeb(val, hw->dmt_base + DMT_HAL_SYS_INT_MASK0);
		break;
	case 1:
		writeb(val, hw->dmt_base + DMT_HAL_SYS_INT_MASK1);
		break;
	case 2:
		writeb(val, hw->dmt_base + DMT_HAL_SYS_INT_MASK2);
		break;
	case 3:
		writeb(val, hw->dmt_base + DMT_HAL_SYS_INT_MASK3);
		break;
	case 4:
		writeb(val, hw->dmt_base + DMT_HAL_SYS_INT_MASK4);
		break;
	default:
		break;
	}
}

u32 airoha_xdsl_hal_get_int_status(struct airoha_xdsl_hw *hw)
{
	return readl(hw->dmt_base + DMT_HAL_SYS_INT_STATUS);
}

void airoha_xdsl_hal_set_clr_isr(struct airoha_xdsl_hw *hw, u8 val)
{
	writeb(val, hw->dmt_base + DMT_HAL_SYS_CLR_ISR);
}

void airoha_xdsl_hal_set_pll(struct airoha_xdsl_hw *hw, bool enable)
{
	writeb(enable ? 1 : 0, hw->dmt_base + DMT_HAL_PLL_EN);
}

void airoha_xdsl_hal_diag_set_int_period(struct airoha_xdsl_hw *hw, u8 period)
{
	writeb(period, hw->dmt_base + DMT_HAL_DIAG_INT_PERIOD);
}

void airoha_xdsl_hal_diag_get_rx_sym_cnt(struct airoha_xdsl_hw *hw,
					 u16 *sym_cnt, u16 *sf_cnt)
{
	u32 val = readl(hw->dmt_base + DMT_HAL_DIAG_RX_SYM_CNT);

	if (sym_cnt)
		*sym_cnt = val & 0x1ff;
	if (sf_cnt)
		*sf_cnt = (val >> 16) & 0xff;
}

void airoha_xdsl_hal_diag_set_mode(struct airoha_xdsl_hw *hw, u8 mode)
{
	writeb(mode & 0xf, hw->dmt_base + DMT_HAL_DIAG_MODE);
}

int airoha_xdsl_hal_symgen_signal(struct airoha_xdsl_hw *hw, u32 val)
{
	if (!readb(hw->dmt_base + DMT_HAL_SYMGEN_TX_FIFO_RDY))
		return -EBUSY;

	writel(val, hw->dmt_base + DMT_HAL_SYMGEN_SIGNAL);
	return 0;
}

void airoha_xdsl_hal_symgen_generic_prbs(struct airoha_xdsl_hw *hw,
					 u32 prbs0, u32 prbs1)
{
	writel(prbs0 & DMT_HAL_SYMGEN_PRBS_MASK,
	       hw->dmt_base + DMT_HAL_SYMGEN_PRBS0);
	writel(prbs1 & DMT_HAL_SYMGEN_PRBS_MASK,
	       hw->dmt_base + DMT_HAL_SYMGEN_PRBS1);
}

void airoha_xdsl_hal_ifft_bit_steal(struct airoha_xdsl_hw *hw, u32 val)
{
	writeb(val & 0x3, hw->dmt_base + DMT_HAL_IFFT_BIT_STEAL_BASE + 3);
	writeb((val >> 2) & 0x3, hw->dmt_base + DMT_HAL_IFFT_BIT_STEAL_BASE + 2);
	writeb((val >> 4) & 0x3, hw->dmt_base + DMT_HAL_IFFT_BIT_STEAL_BASE + 1);
	writeb((val >> 6) & 0x3, hw->dmt_base + DMT_HAL_IFFT_BIT_STEAL_BASE + 0);
	writeb((val >> 8) & 0x3, hw->dmt_base + DMT_HAL_IFFT_BIT_STEAL_BASE + 7);
	writeb((val >> 10) & 0x3, hw->dmt_base + DMT_HAL_IFFT_BIT_STEAL_BASE + 6);
	writeb((val >> 12) & 0x3, hw->dmt_base + DMT_HAL_IFFT_BIT_STEAL_BASE + 5);
}

void airoha_xdsl_hal_qam_set_rms4_pwr(struct airoha_xdsl_hw *hw, u32 pwr)
{
	writel(pwr & DMT_HAL_QAM_RMS4_PWR_MASK,
	       hw->dmt_base + DMT_HAL_QAM_RMS4_PWR);
}

void airoha_xdsl_hal_rxfltr_set_afe_dc_offset(struct airoha_xdsl_hw *hw, s16 off)
{
	writew((u16)off, hw->dmt_base + DMT_HAL_RXFLTR_AFE_DC_OFFSET);
}

void airoha_xdsl_hal_teq_bypass(struct airoha_xdsl_hw *hw)
{
	writeb(0, hw->dmt_base + DMT_HAL_TEQ_BYPASS2);
	writeb(0, hw->dmt_base + DMT_HAL_TEQ_BYPASS1);
	writeb(0, hw->dmt_base + DMT_HAL_TEQ_BYPASS0);
}

void airoha_xdsl_hal_teq_write_coeff(struct airoha_xdsl_hw *hw,
				     u16 c0, u16 c1, u16 c2)
{
	writew(c0, hw->dmt_base + DMT_HAL_TEQ_COEFF0);
	writew(c1, hw->dmt_base + DMT_HAL_TEQ_COEFF1);
	writew(c2, hw->dmt_base + DMT_HAL_TEQ_COEFF2);
}

void airoha_xdsl_hal_tpstc_set_mode(struct airoha_xdsl_hw *hw, u32 mode)
{
	u32 val;

	val = readl(hw->dmt_base + DMT_HAL_TPSTC_TX_CFG);
	val = (val & ~DMT_HAL_TPSTC_MODE_MASK) | (mode & DMT_HAL_TPSTC_MODE_MASK);
	writel(val, hw->dmt_base + DMT_HAL_TPSTC_TX_CFG);

	val = readl(hw->dmt_base + DMT_HAL_TPSTC_RX_CFG);
	val = (val & ~DMT_HAL_TPSTC_MODE_MASK) | (mode & DMT_HAL_TPSTC_MODE_MASK);
	writel(val, hw->dmt_base + DMT_HAL_TPSTC_RX_CFG);
}

int airoha_xdsl_dmt_bank_set(struct airoha_xdsl_hw *hw)
{
	int ret;

	ret = regmap_write(hw->scu, SCU_DMT_BANK, SCU_DMT_BANK_VAL);
	if (ret)
		return ret;

	if (hw->dmt_reset) {
		ret = reset_control_assert(hw->dmt_reset);
		if (ret)
			return ret;
		msleep(200);
		ret = reset_control_deassert(hw->dmt_reset);
		if (ret)
			return ret;
	}

	return 0;
}

int airoha_xdsl_dmt_hw_init(struct airoha_xdsl_hw *hw,
			    enum airoha_xdsl_mode mode,
			    enum airoha_xdsl_annex annex)
{
	/* Configure Annex mode (0 = Annex A/L/M, 1 = Annex B/J). */
	airoha_xdsl_hal_set_annex_mode(hw, annex);

	if (mode <= AIROHA_XDSL_MODE_ADSL2PLUS_MULTI) {
		/* Match RtsSopDmtInit default TX IDFT point configuration. */
		airoha_xdsl_hal_set_tx_idft_point(hw, 0x2);
	}

	/* Arm G.hs QAM RMS4 power and diag mode (GhsDmtReset). */
	airoha_xdsl_hal_qam_set_rms4_pwr(hw, DMT_HAL_QAM_RMS4_PWR_GHS);
	airoha_xdsl_hal_diag_set_mode(hw, DMT_HAL_DIAG_MODE_GHS);

	/* Ensure read-to-clear mode on DMT_INT_STATUS0 (0x0057 = 0). */
	airoha_xdsl_hal_set_clr_isr(hw, 0);

	dev_dbg(hw->dev, "DMT HW init (mode=%d, annex=%d)\n", mode, annex);
	return 0;
}

int airoha_xdsl_dmt_ghs_hw_reset(struct airoha_xdsl_hw *hw, u8 int_period)
{
	int ret;

	/* GhsHwReset: PLL off, mask IRQ 0, set diag interrupt period */
	airoha_xdsl_hal_set_pll(hw, false);
	airoha_xdsl_hal_set_dmt_int_mask(hw, 0, true);
	airoha_xdsl_hal_diag_set_int_period(hw, int_period);

	/* GhsHwDmtSysReset: default G.hs DMT system & FFT/IDFT parameters */
	airoha_xdsl_hal_set_tx_cp_cs(hw, 0, 0);
	airoha_xdsl_hal_set_tx_idft_point(hw, 0);
	airoha_xdsl_hal_set_tx_ifft_point(hw, 2);
	airoha_xdsl_hal_set_rx_idft_point(hw, 4);
	airoha_xdsl_hal_set_rx_fft_point(hw, 2);
	airoha_xdsl_hal_set_rx_cp_ce(hw, 0, 0);
	airoha_xdsl_hal_set_xdsl_mode(hw, 3);
	airoha_xdsl_hal_symgen_generic_prbs(hw, 0x30, 6);
	airoha_xdsl_hal_ifft_bit_steal(hw, 0x2aaa);

	/* GhsHwSymGenReset: arm symbol generator (writes 0x00c00040 to 0x0500) */
	ret = airoha_xdsl_hal_symgen_signal(hw, DMT_HAL_SYMGEN_GHS_ARM_VAL);
	if (ret)
		return ret;

	/* GhsDmtReset: QAM RMS4 power, diag mode, TEQ bypass */
	airoha_xdsl_hal_qam_set_rms4_pwr(hw, DMT_HAL_QAM_RMS4_PWR_GHS);
	airoha_xdsl_hal_diag_set_mode(hw, DMT_HAL_DIAG_MODE_GHS);
	airoha_xdsl_hal_teq_bypass(hw);
	airoha_xdsl_hal_teq_write_coeff(hw, 0, 0, 0);

	/* Unmask IRQ 0 so symbol interrupts begin firing */
	airoha_xdsl_hal_set_dmt_int_mask(hw, 0, false);

	return 0;
}

void airoha_xdsl_dmt_get_rx_symbol_cnt(struct airoha_xdsl_hw *hw,
				       u16 *sym_cnt, u16 *sf_cnt)
{
	airoha_xdsl_hal_diag_get_rx_sym_cnt(hw, sym_cnt, sf_cnt);
}

void airoha_xdsl_dmt_unmask_all(struct airoha_xdsl_hw *hw)
{
	u8 i;

	for (i = 0; i < 5; i++)
		airoha_xdsl_hal_set_dmt_int_mask(hw, i, false);
}

u32 airoha_xdsl_dmt_irq_ack(struct airoha_xdsl_hw *hw)
{
	/* DMT_INT_STATUS0 (0x0004) is read-to-clear when 0x0057 == 0. */
	return airoha_xdsl_hal_get_int_status(hw);
}

struct afe_field_map {
	u16 sw_idx;
	u8 hw_reg;
	u8 width;
	u8 shift;
};

static const struct afe_field_map afe_a10627_map[] = {
	{ 0x000, 0x00, 0x20, 0 },
	{ 0x001, 0x01, 0x20, 0 },
	{ 0x002, 0x02, 0x20, 0 },
	{ 0x003, 0x03, 0x20, 0 },
	{ 0x004, 0x04, 0x20, 0 },
	{ 0x005, 0x05, 0x20, 0 },
	{ 0x006, 0x06, 0x20, 0 },
	{ 0x007, 0x07, 0x20, 0 },
	{ 0x008, 0x08, 0x20, 0 },
	{ 0x009, 0x09, 0x20, 0 },
	{ 0x00a, 0x0a, 0x20, 0 },
	{ 0x00b, 0x0b, 0x20, 0 },
	{ 0x00c, 0x0c, 0x20, 0 },
	{ 0x00d, 0x0d, 0x20, 0 },
	{ 0x00e, 0x0e, 0x20, 0 },
	{ 0x00f, 0x0f, 0x20, 0 },
	{ 0x010, 0x10, 0x20, 0 },
	{ 0x011, 0x11, 0x20, 0 },
	{ 0x012, 0x12, 0x20, 0 },
	{ 0x013, 0x13, 0x20, 0 },
	{ 0x014, 0x14, 0x20, 0 },
	{ 0x015, 0x15, 0x20, 0 },
	{ 0x016, 0x16, 0x20, 0 },
	{ 0x017, 0x17, 0x20, 0 },
	{ 0x018, 0x18, 0x20, 0 },
	{ 0x019, 0x19, 0x20, 0 },
	{ 0x01a, 0x1a, 0x20, 0 },
	{ 0x01b, 0x1b, 0x20, 0 },
	{ 0x01c, 0x1c, 0x20, 0 },
	{ 0x01d, 0x1d, 0x20, 0 },
	{ 0x01e, 0x1e, 0x20, 0 },
	{ 0x01f, 0x1f, 0x20, 0 },
	{ 0x020, 0x20, 0x20, 0 },
	{ 0x021, 0x21, 0x20, 0 },
	{ 0x022, 0x22, 0x20, 0 },
	{ 0x023, 0x23, 0x20, 0 },
	{ 0x024, 0x24, 0x20, 0 },
	{ 0x025, 0x25, 0x20, 0 },
	{ 0x026, 0x26, 0x20, 0 },
	{ 0x027, 0x27, 0x20, 0 },
	{ 0x028, 0x28, 0x20, 0 },
	{ 0x029, 0x29, 0x20, 0 },
	{ 0x02a, 0x2a, 0x20, 0 },
	{ 0x02b, 0x2b, 0x20, 0 },
	{ 0x02c, 0x00, 0x0c, 20 },
	{ 0x02d, 0x00, 0x01, 19 },
	{ 0x02e, 0x00, 0x02, 17 },
	{ 0x02f, 0x00, 0x05, 12 },
	{ 0x030, 0x00, 0x03, 9 },
	{ 0x031, 0x00, 0x02, 7 },
	{ 0x032, 0x00, 0x01, 6 },
	{ 0x033, 0x00, 0x02, 4 },
	{ 0x034, 0x00, 0x03, 1 },
	{ 0x035, 0x00, 0x01, 0 },
	{ 0x036, 0x01, 0x07, 25 },
	{ 0x037, 0x01, 0x01, 24 },
	{ 0x038, 0x01, 0x03, 21 },
	{ 0x039, 0x01, 0x03, 18 },
	{ 0x03a, 0x01, 0x03, 15 },
	{ 0x03b, 0x01, 0x02, 13 },
	{ 0x03c, 0x01, 0x03, 10 },
	{ 0x03d, 0x01, 0x03, 7 },
	{ 0x03e, 0x01, 0x03, 4 },
	{ 0x03f, 0x01, 0x01, 3 },
	{ 0x040, 0x01, 0x01, 2 },
	{ 0x041, 0x01, 0x01, 1 },
	{ 0x042, 0x01, 0x01, 0 },
	{ 0x043, 0x02, 0x01, 25 },
	{ 0x044, 0x02, 0x01, 24 },
	{ 0x045, 0x02, 0x02, 22 },
	{ 0x046, 0x02, 0x02, 20 },
	{ 0x047, 0x02, 0x02, 18 },
	{ 0x048, 0x02, 0x02, 16 },
	{ 0x049, 0x02, 0x01, 15 },
	{ 0x04a, 0x02, 0x01, 14 },
	{ 0x04b, 0x02, 0x02, 12 },
	{ 0x04c, 0x02, 0x01, 11 },
	{ 0x04d, 0x02, 0x01, 10 },
	{ 0x04e, 0x02, 0x01, 9 },
	{ 0x04f, 0x02, 0x01, 8 },
	{ 0x050, 0x02, 0x03, 4 },
	{ 0x051, 0x02, 0x03, 0 },
	{ 0x052, 0x03, 0x04, 24 },
	{ 0x053, 0x03, 0x04, 20 },
	{ 0x054, 0x03, 0x04, 16 },
	{ 0x055, 0x03, 0x04, 12 },
	{ 0x056, 0x03, 0x05, 4 },
	{ 0x057, 0x03, 0x03, 0 },
	{ 0x058, 0x04, 0x04, 28 },
	{ 0x059, 0x04, 0x02, 20 },
	{ 0x05a, 0x04, 0x01, 16 },
	{ 0x05b, 0x04, 0x04, 12 },
	{ 0x05c, 0x04, 0x04, 8 },
	{ 0x05d, 0x04, 0x01, 4 },
	{ 0x05e, 0x04, 0x01, 0 },
	{ 0x05f, 0x05, 0x01, 29 },
	{ 0x060, 0x05, 0x01, 28 },
	{ 0x061, 0x05, 0x02, 24 },
	{ 0x062, 0x05, 0x01, 23 },
	{ 0x063, 0x05, 0x03, 20 },
	{ 0x064, 0x05, 0x03, 16 },
	{ 0x065, 0x05, 0x02, 13 },
	{ 0x066, 0x05, 0x01, 12 },
	{ 0x067, 0x05, 0x01, 9 },
	{ 0x068, 0x05, 0x01, 8 },
	{ 0x069, 0x05, 0x01, 7 },
	{ 0x06a, 0x05, 0x01, 6 },
	{ 0x06b, 0x05, 0x01, 5 },
	{ 0x06c, 0x05, 0x01, 4 },
	{ 0x06d, 0x05, 0x01, 3 },
	{ 0x06e, 0x05, 0x01, 2 },
	{ 0x06f, 0x05, 0x01, 1 },
	{ 0x070, 0x05, 0x01, 0 },
	{ 0x071, 0x06, 0x06, 26 },
	{ 0x072, 0x06, 0x01, 25 },
	{ 0x073, 0x06, 0x01, 24 },
	{ 0x074, 0x06, 0x01, 4 },
	{ 0x075, 0x06, 0x01, 3 },
	{ 0x076, 0x06, 0x01, 2 },
	{ 0x077, 0x06, 0x01, 1 },
	{ 0x078, 0x06, 0x01, 0 },
	{ 0x079, 0x07, 0x04, 28 },
	{ 0x07a, 0x07, 0x08, 16 },
	{ 0x07b, 0x07, 0x0a, 4 },
	{ 0x07c, 0x07, 0x01, 0 },
	{ 0x07d, 0x08, 0x10, 16 },
	{ 0x07e, 0x08, 0x10, 0 },
	{ 0x07f, 0x09, 0x02, 24 },
	{ 0x080, 0x09, 0x02, 20 },
	{ 0x081, 0x09, 0x07, 8 },
	{ 0x082, 0x0a, 0x03, 25 },
	{ 0x083, 0x0a, 0x01, 24 },
	{ 0x084, 0x0a, 0x06, 18 },
	{ 0x085, 0x0a, 0x01, 17 },
	{ 0x086, 0x0a, 0x01, 16 },
	{ 0x087, 0x0a, 0x03, 12 },
	{ 0x088, 0x0a, 0x05, 4 },
	{ 0x089, 0x0a, 0x02, 2 },
	{ 0x08a, 0x0a, 0x02, 0 },
	{ 0x08b, 0x0b, 0x01, 29 },
	{ 0x08c, 0x0b, 0x01, 28 },
	{ 0x08d, 0x0b, 0x01, 27 },
	{ 0x08e, 0x0b, 0x01, 26 },
	{ 0x08f, 0x0b, 0x01, 25 },
	{ 0x090, 0x0b, 0x01, 24 },
	{ 0x091, 0x0b, 0x06, 16 },
	{ 0x092, 0x0b, 0x05, 8 },
	{ 0x093, 0x0b, 0x01, 6 },
	{ 0x094, 0x0b, 0x01, 5 },
	{ 0x095, 0x0b, 0x01, 4 },
	{ 0x096, 0x0b, 0x04, 0 },
	{ 0x097, 0x0c, 0x05, 16 },
	{ 0x098, 0x0c, 0x04, 12 },
	{ 0x099, 0x0c, 0x01, 8 },
	{ 0x09a, 0x0c, 0x01, 7 },
	{ 0x09b, 0x0c, 0x01, 6 },
	{ 0x09c, 0x0c, 0x01, 5 },
	{ 0x09d, 0x0c, 0x01, 4 },
	{ 0x09e, 0x0c, 0x01, 3 },
	{ 0x09f, 0x0c, 0x02, 1 },
	{ 0x0a0, 0x0c, 0x01, 0 },
	{ 0x0a1, 0x0d, 0x10, 8 },
	{ 0x0a2, 0x0e, 0x10, 16 },
	{ 0x0a3, 0x0e, 0x10, 0 },
	{ 0x0a4, 0x0f, 0x20, 0 },
	{ 0x0a5, 0x10, 0x20, 0 },
	{ 0x0a6, 0x11, 0x07, 1 },
	{ 0x0a7, 0x11, 0x01, 0 },
	{ 0x0a8, 0x12, 0x20, 0 },
	{ 0x0a9, 0x13, 0x01, 29 },
	{ 0x0aa, 0x13, 0x01, 28 },
	{ 0x0ab, 0x13, 0x01, 25 },
	{ 0x0ac, 0x13, 0x01, 24 },
	{ 0x0ad, 0x13, 0x01, 20 },
	{ 0x0ae, 0x13, 0x01, 16 },
	{ 0x0af, 0x13, 0x01, 12 },
	{ 0x0b0, 0x13, 0x01, 6 },
	{ 0x0b1, 0x13, 0x01, 5 },
	{ 0x0b2, 0x13, 0x01, 4 },
	{ 0x0b3, 0x13, 0x01, 0 },
	{ 0x0b4, 0x14, 0x1f, 0 },
	{ 0x0b5, 0x15, 0x1f, 0 },
	{ 0x0b6, 0x16, 0x07, 16 },
	{ 0x0b7, 0x16, 0x04, 12 },
	{ 0x0b8, 0x16, 0x01, 4 },
	{ 0x0b9, 0x16, 0x01, 0 },
	{ 0x0ba, 0x17, 0x01, 20 },
	{ 0x0bb, 0x17, 0x01, 16 },
	{ 0x0bc, 0x17, 0x01, 12 },
	{ 0x0bd, 0x17, 0x03, 8 },
	{ 0x0be, 0x17, 0x01, 2 },
	{ 0x0bf, 0x17, 0x01, 1 },
	{ 0x0c0, 0x17, 0x01, 0 },
	{ 0x0c1, 0x18, 0x01, 0 },
	{ 0x0c2, 0x19, 0x01, 31 },
	{ 0x0c3, 0x19, 0x1f, 0 },
	{ 0x0c4, 0x1a, 0x01, 2 },
	{ 0x0c5, 0x1a, 0x01, 1 },
	{ 0x0c6, 0x1a, 0x01, 0 },
	{ 0x0c7, 0x1b, 0x02, 26 },
	{ 0x0c8, 0x1b, 0x01, 24 },
	{ 0x0c9, 0x1b, 0x02, 20 },
	{ 0x0ca, 0x1b, 0x02, 16 },
	{ 0x0cb, 0x1b, 0x07, 8 },
	{ 0x0cc, 0x1b, 0x01, 3 },
	{ 0x0cd, 0x1b, 0x01, 2 },
	{ 0x0ce, 0x1b, 0x01, 1 },
	{ 0x0cf, 0x1c, 0x07, 8 },
	{ 0x0d0, 0x1d, 0x08, 21 },
	{ 0x0d1, 0x1d, 0x01, 16 },
	{ 0x0d2, 0x1d, 0x01, 15 },
	{ 0x0d3, 0x1d, 0x01, 14 },
	{ 0x0d4, 0x1d, 0x02, 12 },
	{ 0x0d5, 0x1d, 0x01, 9 },
	{ 0x0d6, 0x1d, 0x01, 8 },
	{ 0x0d7, 0x1d, 0x03, 4 },
	{ 0x0d8, 0x1d, 0x01, 1 },
	{ 0x0d9, 0x1d, 0x01, 0 },
	{ 0x0da, 0x1e, 0x10, 12 },
	{ 0x0db, 0x1e, 0x03, 8 },
	{ 0x0dc, 0x1e, 0x01, 2 },
	{ 0x0dd, 0x1e, 0x01, 1 },
	{ 0x0de, 0x1e, 0x01, 0 },
	{ 0x0df, 0x1f, 0x1f, 0 },
	{ 0x0e0, 0x20, 0x1f, 0 },
	{ 0x0e1, 0x21, 0x10, 16 },
	{ 0x0e2, 0x21, 0x10, 0 },
	{ 0x0e3, 0x22, 0x01, 21 },
	{ 0x0e4, 0x22, 0x01, 20 },
	{ 0x0e5, 0x22, 0x04, 16 },
	{ 0x0e6, 0x22, 0x02, 12 },
	{ 0x0e7, 0x22, 0x01, 9 },
	{ 0x0e8, 0x22, 0x01, 8 },
	{ 0x0e9, 0x22, 0x03, 4 },
	{ 0x0ea, 0x22, 0x03, 0 },
	{ 0x0eb, 0x23, 0x08, 16 },
	{ 0x0ec, 0x23, 0x01, 15 },
	{ 0x0ed, 0x23, 0x02, 12 },
	{ 0x0ee, 0x23, 0x01, 11 },
	{ 0x0ef, 0x23, 0x01, 10 },
	{ 0x0f0, 0x23, 0x01, 9 },
	{ 0x0f1, 0x23, 0x01, 8 },
	{ 0x0f2, 0x23, 0x01, 7 },
	{ 0x0f3, 0x23, 0x01, 6 },
	{ 0x0f4, 0x23, 0x01, 5 },
	{ 0x0f5, 0x23, 0x03, 1 },
	{ 0x0f6, 0x23, 0x01, 0 },
	{ 0x0f7, 0x24, 0x03, 8 },
	{ 0x0f8, 0x24, 0x01, 0 },
	{ 0x0f9, 0x25, 0x0b, 16 },
	{ 0x0fa, 0x25, 0x0b, 0 },
	{ 0x0fb, 0x26, 0x0b, 16 },
	{ 0x0fc, 0x26, 0x0b, 0 },
	{ 0x0fd, 0x27, 0x0b, 16 },
	{ 0x0fe, 0x27, 0x0b, 0 },
	{ 0x0ff, 0x28, 0x0b, 16 },
	{ 0x100, 0x28, 0x0b, 0 },
	{ 0x101, 0x29, 0x0b, 16 },
	{ 0x102, 0x29, 0x0b, 0 },
	{ 0x103, 0x2a, 0x0b, 16 },
	{ 0x104, 0x2a, 0x0b, 0 },
	{ 0x105, 0x2b, 0x12, 0 },
};

static const struct afe_field_map afe_en7556_map[] = {
	{ 0x000, 0x00, 0x08, 0 },
	{ 0x001, 0x01, 0x08, 0 },
	{ 0x002, 0x02, 0x08, 0 },
	{ 0x003, 0x03, 0x08, 0 },
	{ 0x004, 0x04, 0x08, 0 },
	{ 0x005, 0x05, 0x08, 0 },
	{ 0x006, 0x06, 0x08, 0 },
	{ 0x007, 0x07, 0x08, 0 },
	{ 0x008, 0x08, 0x08, 0 },
	{ 0x009, 0x09, 0x08, 0 },
	{ 0x00a, 0x0a, 0x08, 0 },
	{ 0x00b, 0x0b, 0x08, 0 },
	{ 0x00c, 0x0c, 0x08, 0 },
	{ 0x00d, 0x0d, 0x08, 0 },
	{ 0x00e, 0x0e, 0x08, 0 },
	{ 0x00f, 0x0f, 0x08, 0 },
	{ 0x010, 0x10, 0x08, 0 },
	{ 0x011, 0x11, 0x08, 0 },
	{ 0x012, 0x12, 0x08, 0 },
	{ 0x013, 0x13, 0x08, 0 },
	{ 0x014, 0x14, 0x08, 0 },
	{ 0x015, 0x15, 0x08, 0 },
	{ 0x016, 0x16, 0x08, 0 },
	{ 0x017, 0x17, 0x08, 0 },
	{ 0x018, 0x18, 0x08, 0 },
	{ 0x019, 0x19, 0x08, 0 },
	{ 0x01a, 0x1a, 0x08, 0 },
	{ 0x01b, 0x1b, 0x08, 0 },
	{ 0x01c, 0x1c, 0x08, 0 },
	{ 0x01d, 0x1d, 0x08, 0 },
	{ 0x01e, 0x1e, 0x08, 0 },
	{ 0x01f, 0x1f, 0x08, 0 },
	{ 0x020, 0x20, 0x08, 0 },
	{ 0x021, 0x21, 0x08, 0 },
	{ 0x022, 0x22, 0x08, 0 },
	{ 0x023, 0x23, 0x08, 0 },
	{ 0x024, 0x24, 0x08, 0 },
	{ 0x025, 0x25, 0x08, 0 },
	{ 0x026, 0x26, 0x08, 0 },
	{ 0x027, 0x27, 0x08, 0 },
	{ 0x028, 0x28, 0x08, 0 },
	{ 0x029, 0x29, 0x08, 0 },
	{ 0x02a, 0x2a, 0x08, 0 },
	{ 0x02b, 0x2b, 0x08, 0 },
	{ 0x02c, 0x2c, 0x08, 0 },
	{ 0x02d, 0x2d, 0x08, 0 },
	{ 0x02e, 0x2e, 0x08, 0 },
	{ 0x02f, 0x2f, 0x08, 0 },
	{ 0x030, 0x30, 0x08, 0 },
	{ 0x031, 0x31, 0x08, 0 },
	{ 0x032, 0x32, 0x08, 0 },
	{ 0x033, 0x33, 0x08, 0 },
	{ 0x034, 0x00, 0x01, 7 },
	{ 0x035, 0x00, 0x01, 6 },
	{ 0x036, 0x00, 0x01, 5 },
	{ 0x037, 0x00, 0x01, 4 },
	{ 0x038, 0x00, 0x01, 3 },
	{ 0x039, 0x00, 0x01, 2 },
	{ 0x03a, 0x00, 0x01, 1 },
	{ 0x03b, 0x00, 0x01, 0 },
	{ 0x03c, 0x01, 0x03, 5 },
	{ 0x03d, 0x01, 0x01, 4 },
	{ 0x03e, 0x01, 0x02, 2 },
	{ 0x03f, 0x01, 0x02, 0 },
	{ 0x040, 0x02, 0x02, 6 },
	{ 0x041, 0x02, 0x04, 2 },
	{ 0x042, 0x02, 0x02, 0 },
	{ 0x043, 0x03, 0x03, 5 },
	{ 0x044, 0x03, 0x04, 1 },
	{ 0x045, 0x03, 0x01, 0 },
	{ 0x046, 0x04, 0x01, 7 },
	{ 0x047, 0x04, 0x01, 6 },
	{ 0x048, 0x04, 0x01, 5 },
	{ 0x049, 0x04, 0x03, 2 },
	{ 0x04a, 0x04, 0x01, 1 },
	{ 0x04b, 0x04, 0x01, 0 },
	{ 0x04c, 0x05, 0x04, 4 },
	{ 0x04d, 0x05, 0x02, 2 },
	{ 0x04e, 0x05, 0x02, 0 },
	{ 0x04f, 0x06, 0x04, 4 },
	{ 0x050, 0x06, 0x04, 0 },
	{ 0x051, 0x07, 0x04, 4 },
	{ 0x052, 0x07, 0x01, 3 },
	{ 0x053, 0x07, 0x03, 0 },
	{ 0x054, 0x08, 0x04, 4 },
	{ 0x055, 0x08, 0x01, 3 },
	{ 0x056, 0x08, 0x03, 0 },
	{ 0x057, 0x09, 0x02, 6 },
	{ 0x058, 0x09, 0x02, 4 },
	{ 0x059, 0x09, 0x04, 0 },
	{ 0x05a, 0x0a, 0x01, 7 },
	{ 0x05b, 0x0a, 0x01, 6 },
	{ 0x05c, 0x0a, 0x01, 5 },
	{ 0x05d, 0x0a, 0x03, 2 },
	{ 0x05e, 0x0a, 0x01, 1 },
	{ 0x05f, 0x0a, 0x01, 0 },
	{ 0x060, 0x0b, 0x01, 7 },
	{ 0x061, 0x0b, 0x01, 6 },
	{ 0x062, 0x0b, 0x06, 0 },
	{ 0x063, 0x0c, 0x01, 7 },
	{ 0x064, 0x0c, 0x06, 1 },
	{ 0x065, 0x0c, 0x01, 0 },
	{ 0x066, 0x0d, 0x06, 2 },
	{ 0x067, 0x0d, 0x01, 1 },
	{ 0x068, 0x0d, 0x01, 0 },
	{ 0x069, 0x0e, 0x06, 2 },
	{ 0x06a, 0x0e, 0x01, 1 },
	{ 0x06b, 0x0e, 0x01, 0 },
	{ 0x06c, 0x0f, 0x06, 0 },
	{ 0x06d, 0x10, 0x01, 7 },
	{ 0x06e, 0x10, 0x01, 6 },
	{ 0x06f, 0x10, 0x05, 1 },
	{ 0x070, 0x10, 0x01, 0 },
	{ 0x071, 0x11, 0x01, 4 },
	{ 0x072, 0x11, 0x01, 3 },
	{ 0x073, 0x11, 0x01, 2 },
	{ 0x074, 0x11, 0x01, 1 },
	{ 0x075, 0x11, 0x01, 0 },
	{ 0x076, 0x12, 0x03, 5 },
	{ 0x077, 0x12, 0x01, 4 },
	{ 0x078, 0x12, 0x01, 3 },
	{ 0x079, 0x12, 0x02, 1 },
	{ 0x07a, 0x12, 0x01, 0 },
	{ 0x07b, 0x13, 0x05, 3 },
	{ 0x07c, 0x13, 0x01, 2 },
	{ 0x07d, 0x13, 0x02, 0 },
	{ 0x07e, 0x14, 0x02, 4 },
	{ 0x07f, 0x14, 0x02, 0 },
	{ 0x080, 0x15, 0x03, 4 },
	{ 0x081, 0x15, 0x03, 0 },
	{ 0x082, 0x16, 0x01, 4 },
	{ 0x083, 0x16, 0x01, 2 },
	{ 0x084, 0x16, 0x01, 1 },
	{ 0x085, 0x16, 0x01, 0 },
	{ 0x086, 0x17, 0x02, 4 },
	{ 0x087, 0x17, 0x01, 3 },
	{ 0x088, 0x17, 0x01, 2 },
	{ 0x089, 0x17, 0x01, 1 },
	{ 0x08a, 0x17, 0x01, 0 },
	{ 0x08b, 0x18, 0x01, 4 },
	{ 0x08c, 0x18, 0x03, 0 },
	{ 0x08d, 0x19, 0x08, 0 },
	{ 0x08e, 0x1a, 0x08, 0 },
	{ 0x08f, 0x1b, 0x08, 0 },
	{ 0x090, 0x1c, 0x08, 0 },
	{ 0x091, 0x1d, 0x08, 0 },
	{ 0x092, 0x1e, 0x08, 0 },
	{ 0x093, 0x1f, 0x08, 0 },
	{ 0x094, 0x20, 0x02, 6 },
	{ 0x094, 0x20, 0x02, 4 },
	{ 0x094, 0x20, 0x02, 2 },
	{ 0x094, 0x20, 0x02, 0 },
	{ 0x098, 0x21, 0x02, 6 },
	{ 0x099, 0x21, 0x02, 4 },
	{ 0x09a, 0x21, 0x02, 2 },
	{ 0x09b, 0x21, 0x02, 0 },
	{ 0x09c, 0x22, 0x08, 0 },
	{ 0x09d, 0x23, 0x08, 0 },
	{ 0x09e, 0x24, 0x08, 0 },
	{ 0x09f, 0x25, 0x08, 0 },
	{ 0x0a0, 0x26, 0x08, 0 },
	{ 0x0a1, 0x27, 0x02, 6 },
	{ 0x0a2, 0x27, 0x02, 4 },
	{ 0x0a3, 0x27, 0x02, 2 },
	{ 0x0a4, 0x27, 0x02, 0 },
	{ 0x0a5, 0x28, 0x02, 6 },
	{ 0x0a6, 0x28, 0x02, 4 },
	{ 0x0a7, 0x28, 0x02, 2 },
	{ 0x0a8, 0x28, 0x02, 0 },
	{ 0x0a9, 0x29, 0x01, 7 },
	{ 0x0aa, 0x29, 0x01, 6 },
	{ 0x0ab, 0x29, 0x01, 5 },
	{ 0x0ac, 0x29, 0x01, 4 },
	{ 0x0ad, 0x29, 0x01, 3 },
	{ 0x0ae, 0x29, 0x01, 2 },
	{ 0x0af, 0x29, 0x01, 1 },
	{ 0x0b0, 0x29, 0x01, 0 },
	{ 0x0b1, 0x2a, 0x01, 7 },
	{ 0x0b2, 0x2a, 0x01, 6 },
	{ 0x0b3, 0x2a, 0x01, 5 },
	{ 0x0b4, 0x2a, 0x01, 4 },
	{ 0x0b5, 0x2a, 0x01, 3 },
	{ 0x0b6, 0x2a, 0x01, 2 },
	{ 0x0b7, 0x2a, 0x01, 1 },
	{ 0x0b8, 0x2a, 0x01, 0 },
	{ 0x0b9, 0x2b, 0x07, 0 },
	{ 0x0ba, 0x2c, 0x07, 0 },
	{ 0x0bb, 0x2d, 0x01, 3 },
	{ 0x0bc, 0x2e, 0x08, 0 },
	{ 0x0bd, 0x2f, 0x08, 0 },
	{ 0x0be, 0x30, 0x02, 1 },
	{ 0x0bf, 0x30, 0x01, 0 },
	{ 0x0c0, 0x31, 0x01, 0 },
	{ 0x0c1, 0x32, 0x01, 0 },
	{ 0x0c2, 0x33, 0x01, 7 },
	{ 0x0c3, 0x33, 0x01, 6 },
	{ 0x0c4, 0x33, 0x01, 5 },
	{ 0x0c5, 0x33, 0x01, 4 },
	{ 0x0c6, 0x33, 0x02, 2 },
	{ 0x0c7, 0x33, 0x01, 1 },
	{ 0x0c8, 0x33, 0x01, 0 },
};

static u32 a10627_sw_regs[AFE_A10627_REG_COUNT];
static u8 en7556_sw_regs[AFE_EN7556_REG_COUNT];

/*
 * Extracted from 7516/tc3162_dmt-5.12.10.0.ko:
 *   afeA10627_register_map (.data+0xace8, 262 entries)
 *   en7556_register_map    (.data+0xa830, 201 entries)
 */
static u32 afe_overwrite_bits(u32 orig, u32 val, u8 shift, u8 width)
{
	u32 mask;

	if (width >= 32)
		return val;
	mask = ((1U << width) - 1U) << shift;
	return (orig & ~mask) | ((val << shift) & mask);
}

static void afe_a10627_write_logical(struct airoha_xdsl_hw *hw, u16 sw_idx,
				     u32 val)
{
	const struct afe_field_map *m;

	if (sw_idx >= ARRAY_SIZE(afe_a10627_map))
		return;

	m = &afe_a10627_map[sw_idx];
	if (m->hw_reg >= AFE_A10627_REG_COUNT)
		return;

	a10627_sw_regs[m->hw_reg] = afe_overwrite_bits(a10627_sw_regs[m->hw_reg],
						       val, m->shift, m->width);
	airoha_xdsl_afe_write(hw, m->hw_reg, a10627_sw_regs[m->hw_reg]);
}

static void afe_en7556_write_logical(struct airoha_xdsl_hw *hw, u16 sw_idx,
				     u8 val)
{
	const struct afe_field_map *m;

	if (sw_idx >= ARRAY_SIZE(afe_en7556_map))
		return;

	m = &afe_en7556_map[sw_idx];
	if (m->hw_reg >= AFE_EN7556_REG_COUNT)
		return;

	en7556_sw_regs[m->hw_reg] = afe_overwrite_bits(en7556_sw_regs[m->hw_reg],
						       val, m->shift, m->width);
	airoha_xdsl_afe_write_slot(hw, 0, m->hw_reg, en7556_sw_regs[m->hw_reg]);
	airoha_xdsl_afe_write_enable(hw, AFE_I2C_ID_EN7556, 1);
}

struct airoha_xdsl_afe_reg_val {
	u8 reg;
	u32 val;
};

/* Default EN7556 external AFE registers (0x00..0x33) */
static const u8 en7556_default_regs[AFE_EN7556_REG_COUNT] = {
	[0x00 ... 0x33] = 0x00,
};

/* Default A10627 digital AFE registers programmed in HwAfeA10627HwInit */
static const struct airoha_xdsl_afe_reg_val a10627_init_regs[] = {
	{ 0x00, 0x0 }, { 0x01, 0x0 }, { 0x02, 0x0 }, { 0x03, 0x0 },
	{ 0x04, 0x0 }, { 0x05, 0x0 }, { 0x06, 0x0 }, { 0x09, 0x0 },
	{ 0x0a, 0x0 }, { 0x0b, 0x0 }, { 0x0c, 0x0 }, { 0x0d, 0x0 },
	{ 0x0e, 0x0 }, { 0x0f, 0x0 }, { 0x10, 0x0 }, { 0x12, 0x0 },
	{ 0x13, 0x0 }, { 0x14, 0x0 }, { 0x15, 0x0 }, { 0x16, 0x0 },
	{ 0x17, 0x0 }, { 0x18, 0x0 }, { 0x1b, 0x0 }, { 0x1c, 0x0 },
	{ 0x1d, 0x0 }, { 0x1e, 0x0 }, { 0x1f, 0x0 }, { 0x20, 0x0 },
	{ 0x21, 0x0 }, { 0x22, 0x0 }, { 0x23, 0x0 }, { 0x24, 0x0 },
	{ 0x25, 0x0 }, { 0x26, 0x0 }, { 0x27, 0x0 }, { 0x28, 0x0 },
	{ 0x29, 0x0 }, { 0x2a, 0x0 }, { 0x2b, 0x0 },
};

static bool airoha_xdsl_afe_cmd_done(struct airoha_xdsl_hw *hw, bool is_write)
{
	u32 val = readl(hw->dmt_base + AFE_REG_CMD_DONE);

	if (is_write)
		return !!(val & AFE_CMD_DONE_WRITE_BIT);

	return !!(val & AFE_CMD_DONE_READ_BIT);
}

static void airoha_xdsl_afe_scu_pinmux(struct airoha_xdsl_hw *hw)
{
	if (hw->scu)
		regmap_update_bits(hw->scu, SCU_AFE_I2C_PINMUX,
				   SCU_AFE_I2C_PINMUX_MASK |
				   SCU_AFE_I2C_PINMUX_VAL,
				   SCU_AFE_I2C_PINMUX_VAL);
}

void airoha_xdsl_afe_set_i2c_id(struct airoha_xdsl_hw *hw, u8 i2c_id)
{
	writeb(i2c_id, hw->dmt_base + AFE_REG_I2C_ID);
	writeb(i2c_id != AFE_I2C_ID_EN7556 ? 1 : 0,
	       hw->dmt_base + AFE_REG_I2C_MODE);
}

u32 airoha_xdsl_afe_read(struct airoha_xdsl_hw *hw, u8 i2c_id, u32 reg)
{
	u32 i;

	if (i2c_id == AFE_I2C_ID_A10627)
		return readl(hw->dmt_base + AFE_DIGITAL_REG(reg));

	if (i2c_id != AFE_I2C_ID_EN7556)
		return 0;

	airoha_xdsl_afe_scu_pinmux(hw);
	airoha_xdsl_afe_set_i2c_id(hw, AFE_I2C_ID_EN7556);
	writel(reg, hw->dmt_base + AFE_REG_SLOT_ADDR(0));
	writeb(0x1, hw->dmt_base + AFE_REG_TRIG);
	usleep_range(250, 350);

	for (i = 0; i < AFE_CMD_POLL_MAX; i++) {
		if (airoha_xdsl_afe_cmd_done(hw, false)) {
			u32 val = readl(hw->dmt_base + AFE_REG_READ_DATA);

			airoha_xdsl_afe_set_i2c_id(hw, AFE_I2C_ID_A10627);
			return val;
		}
		if (i && (i % 500) == 0) {
			writel(reg, hw->dmt_base + AFE_REG_SLOT_ADDR(0));
			writeb(0x1, hw->dmt_base + AFE_REG_TRIG);
		}
		usleep_range(250, 350);
	}

	dev_warn(hw->dev, "AFE read timeout (id=0x%02x reg=0x%02x)\n",
		 i2c_id, reg);
	return 0;
}

void airoha_xdsl_afe_write_multi_reset(struct airoha_xdsl_hw *hw)
{
	u8 slot;

	for (slot = 0; slot < 4; slot++) {
		writel(0x0, hw->dmt_base + AFE_REG_SLOT_ADDR(slot));
		writel(0x0, hw->dmt_base + AFE_REG_SLOT_DATA(slot));
	}
}

void airoha_xdsl_afe_write_slot(struct airoha_xdsl_hw *hw, u8 slot, u32 reg,
				u32 val)
{
	if (slot >= 4)
		return;

	writel(reg, hw->dmt_base + AFE_REG_SLOT_ADDR(slot));
	writel(val, hw->dmt_base + AFE_REG_SLOT_DATA(slot));
}

int airoha_xdsl_afe_write_enable(struct airoha_xdsl_hw *hw, u8 i2c_id,
				 u8 count)
{
	u32 i;

	if (i2c_id == AFE_I2C_ID_A10627 || !count)
		return 0;

	if (i2c_id == AFE_I2C_ID_EN7556)
		airoha_xdsl_afe_scu_pinmux(hw);

	airoha_xdsl_afe_set_i2c_id(hw, i2c_id);
	writeb(count - 1, hw->dmt_base + AFE_REG_COUNT);
	writeb(0x0, hw->dmt_base + AFE_REG_TRIG);

	for (i = 0; i < AFE_CMD_POLL_MAX; i++) {
		usleep_range(250, 350);
		if (airoha_xdsl_afe_cmd_done(hw, true))
			return 0;

		if (i && (i % 500) == 0) {
			airoha_xdsl_afe_set_i2c_id(hw, i2c_id);
			writeb(count - 1, hw->dmt_base + AFE_REG_COUNT);
			writeb(0x0, hw->dmt_base + AFE_REG_TRIG);
		}
	}

	dev_warn(hw->dev, "AFE write timeout (id=0x%02x count=%u)\n",
		 i2c_id, count);
	return -ETIMEDOUT;
}

void airoha_xdsl_afe_write(struct airoha_xdsl_hw *hw, u32 reg, u32 val)
{
	writel(val, hw->dmt_base + AFE_DIGITAL_REG(reg));
}

int airoha_xdsl_afe_a10627_init(struct airoha_xdsl_hw *hw)
{
	u32 reg2e;
	u8 reg;
	size_t i;

	airoha_xdsl_afe_write_multi_reset(hw);

	/* Preserve EN7556 reg 0x2e across default restoration. */
	reg2e = airoha_xdsl_afe_read(hw, AFE_I2C_ID_EN7556, 0x2e);
	dev_info(hw->dev, "AFE EN7556 reg 0x2e = 0x%08x\n", reg2e);

	/* Restore EN7556 registers 0x00..0x33 in 4-slot batches. */
	for (reg = 0; reg < AFE_EN7556_REG_COUNT; reg++) {
		u8 slot = reg & 3;

		airoha_xdsl_afe_write_slot(hw, slot, reg,
					   en7556_default_regs[reg]);
		if (slot == 3 || reg == AFE_EN7556_REG_COUNT - 1)
			airoha_xdsl_afe_write_enable(hw, AFE_I2C_ID_EN7556,
						     slot + 1);
	}

	/* Restore EN7556 reg 0x2e. */
	airoha_xdsl_afe_write_slot(hw, 0, 0x2e, reg2e & 0xff);
	airoha_xdsl_afe_write_enable(hw, AFE_I2C_ID_EN7556, 1);

	/* Program A10627 digital AFE registers (0x1400 + reg * 0x10). */
	for (i = 0; i < ARRAY_SIZE(a10627_init_regs); i++)
		airoha_xdsl_afe_write(hw, a10627_init_regs[i].reg,
				      a10627_init_regs[i].val);

	dev_dbg(hw->dev,
		"AFE A10627/EN7556 initialized (en7556=%u, a10627=%zu)\n",
		AFE_EN7556_REG_COUNT, ARRAY_SIZE(a10627_init_regs));
	return 0;
}

static void airoha_xdsl_afe_a10627_set_dsl_mode_other_param(struct airoha_xdsl_hw *hw,
							      enum airoha_xdsl_mode mode)
{
	if (mode != AIROHA_XDSL_MODE_VDSL2) {
		afe_en7556_write_logical(hw, 0x41, 0x03);
		afe_en7556_write_logical(hw, 0x44, 0x00);
		afe_en7556_write_logical(hw, 0x45, 0x00);
		return;
	}

	afe_en7556_write_logical(hw, 0x4c, 0x00);
	afe_en7556_write_logical(hw, 0x4d, 0x00);
	afe_en7556_write_logical(hw, 0x4f, 0x02);
	afe_en7556_write_logical(hw, 0x50, 0x0f);
	afe_en7556_write_logical(hw, 0x51, 0x00);
	afe_en7556_write_logical(hw, 0x52, 0x00);
	afe_en7556_write_logical(hw, 0x54, 0x00);
	afe_en7556_write_logical(hw, 0x55, 0x00);
	afe_en7556_write_logical(hw, 0x57, 0x02);
	afe_en7556_write_logical(hw, 0x59, 0x00);
	afe_en7556_write_logical(hw, 0x5f, 0x01);
}

int airoha_xdsl_afe_a10627_set_dsl_mode(struct airoha_xdsl_hw *hw,
					enum airoha_xdsl_mode mode)
{
	/* Ported from HwAfeA10627SetDslMode (tc3162_dmt.ko.c L181753-182075) */
	afe_a10627_write_logical(hw, 0x4f, 1);
	afe_a10627_write_logical(hw, 0x4e, 0);
	afe_a10627_write_logical(hw, 0x4d, 1);
	usleep_range(250, 350);
	afe_a10627_write_logical(hw, 0x4d, 0);

	afe_a10627_write_logical(hw, 0x5e, 1);
	afe_a10627_write_logical(hw, 0x61, 2);
	afe_a10627_write_logical(hw, 0x6a, 1);
	afe_a10627_write_logical(hw, 0x66, 1);
	afe_a10627_write_logical(hw, 0xbb, 0);

	afe_a10627_write_logical(hw, 0x30, 6);
	afe_a10627_write_logical(hw, 0x35, 0);
	afe_a10627_write_logical(hw, 0x38, 4);
	afe_a10627_write_logical(hw, 0x3a, 6);
	afe_a10627_write_logical(hw, 0x39, 3);
	afe_a10627_write_logical(hw, 0x3b, 1);
	afe_a10627_write_logical(hw, 0x3c, 5);
	afe_a10627_write_logical(hw, 0x3d, 4);
	afe_a10627_write_logical(hw, 0x3e, 4);
	afe_a10627_write_logical(hw, 0x40, 0);

	writeb(0x00, hw->dmt_base + 0x8c0);
	writeb(0x00, hw->dmt_base + 0x806);

	/* Enable EN7556 external AFE PLL/ADC/DAC/clocks */
	afe_en7556_write_logical(hw, 0x34, 0x01);
	afe_en7556_write_logical(hw, 0x6d, 0x00);
	afe_en7556_write_logical(hw, 0x75, 0x01);
	afe_en7556_write_logical(hw, 0x93, 0xff);

	writeb(1, hw->dmt_base + 0x86b);
	writeb(0, hw->dmt_base + 0x86b);
	writeb(1, hw->dmt_base + 0x805);

	airoha_xdsl_afe_a10627_set_dsl_mode_other_param(hw, mode);

	afe_en7556_write_logical(hw, 0x83, 0x01);
	afe_en7556_write_logical(hw, 0x75, 0x00);
	writeb(1, hw->dmt_base + 0x873);

	dev_info(hw->dev, "AFE A10627/EN7556 set DSL mode %d (PLL/ADC/DAC/0x873 on)\n",
		 mode);
	return 0;
}

void airoha_xdsl_afe_cfg(struct airoha_xdsl_hw *hw)
{
	airoha_xdsl_afe_write_multi_reset(hw);
}

void airoha_xdsl_afe_rx_set_gain(struct airoha_xdsl_hw *hw, u8 p1, u8 p2,
				 u8 p3)
{
	dev_dbg(hw->dev, "AFE rx_set_gain(%u, %u, %u)\n", p1, p2, p3);
}

void airoha_xdsl_afe_tx_write_dac_gain(struct airoha_xdsl_hw *hw, u8 gain)
{
	dev_dbg(hw->dev, "AFE tx_write_dac_gain(0x%02x)\n", gain);
}

void airoha_xdsl_afe_set_tx_upshift(struct airoha_xdsl_hw *hw, u8 factor)
{
	dev_dbg(hw->dev, "AFE set_tx_upshift(%u)\n", factor);
}

void airoha_xdsl_afe_tx_write_txf_fc(struct airoha_xdsl_hw *hw, u8 fc)
{
	dev_dbg(hw->dev, "AFE tx_write_txf_fc(%u)\n", fc);
}

void airoha_xdsl_afe_sf_ctrl(struct airoha_xdsl_hw *hw, u8 val)
{
	dev_dbg(hw->dev, "AFE sf_ctrl(%u)\n", val);
}

void airoha_xdsl_afe_set_dt_tune(struct airoha_xdsl_hw *hw)
{
	dev_dbg(hw->dev, "AFE set_dt_tune\n");
}

void airoha_xdsl_afe_set_clkm70_type(struct airoha_xdsl_hw *hw)
{
	dev_dbg(hw->dev, "AFE set_clkm70_type\n");
}

const struct airoha_xdsl_afe_ops airoha_xdsl_afe_a10627_ops = {
	.init = airoha_xdsl_afe_a10627_init,
	.set_dsl_mode = airoha_xdsl_afe_a10627_set_dsl_mode,
};

/* Extracted from tc3162_dmt_en7512_kernel_3_18.ko (.data+0x0000a7a0, 208 entries) */
static const struct afe_field_map afe_a60928_register_map[] = {
	{ 0x00, 0, 0x20 }, /* 0x00 */
	{ 0x01, 0, 0x20 }, /* 0x01 */
	{ 0x02, 0, 0x20 }, /* 0x02 */
	{ 0x03, 0, 0x20 }, /* 0x03 */
	{ 0x04, 0, 0x20 }, /* 0x04 */
	{ 0x05, 0, 0x20 }, /* 0x05 */
	{ 0x06, 0, 0x20 }, /* 0x06 */
	{ 0x07, 0, 0x20 }, /* 0x07 */
	{ 0x08, 0, 0x20 }, /* 0x08 */
	{ 0x09, 0, 0x20 }, /* 0x09 */
	{ 0x0a, 0, 0x20 }, /* 0x0a */
	{ 0x0b, 0, 0x20 }, /* 0x0b */
	{ 0x0c, 0, 0x20 }, /* 0x0c */
	{ 0x0d, 0, 0x20 }, /* 0x0d */
	{ 0x0e, 0, 0x20 }, /* 0x0e */
	{ 0x0f, 0, 0x20 }, /* 0x0f */
	{ 0x10, 0, 0x20 }, /* 0x10 */
	{ 0x11, 0, 0x20 }, /* 0x11 */
	{ 0x12, 0, 0x20 }, /* 0x12 */
	{ 0x13, 0, 0x20 }, /* 0x13 */
	{ 0x14, 0, 0x20 }, /* 0x14 */
	{ 0x15, 0, 0x20 }, /* 0x15 */
	{ 0x16, 0, 0x20 }, /* 0x16 */
	{ 0x17, 0, 0x20 }, /* 0x17 */
	{ 0x18, 0, 0x20 }, /* 0x18 */
	{ 0x19, 0, 0x20 }, /* 0x19 */
	{ 0x1a, 0, 0x20 }, /* 0x1a */
	{ 0x1b, 0, 0x20 }, /* 0x1b */
	{ 0x1c, 0, 0x20 }, /* 0x1c */
	{ 0x1d, 0, 0x20 }, /* 0x1d */
	{ 0x1e, 0, 0x20 }, /* 0x1e */
	{ 0x1f, 0, 0x20 }, /* 0x1f */
	{ 0x20, 0, 0x20 }, /* 0x20 */
	{ 0x21, 0, 0x20 }, /* 0x21 */
	{ 0x00, 20, 0x0c }, /* 0x22 */
	{ 0x00, 19, 0x01 }, /* 0x23 */
	{ 0x00, 17, 0x02 }, /* 0x24 */
	{ 0x00, 12, 0x05 }, /* 0x25 */
	{ 0x00, 9, 0x03 }, /* 0x26 */
	{ 0x00, 7, 0x02 }, /* 0x27 */
	{ 0x00, 6, 0x01 }, /* 0x28 */
	{ 0x00, 4, 0x02 }, /* 0x29 */
	{ 0x00, 1, 0x03 }, /* 0x2a */
	{ 0x00, 0, 0x01 }, /* 0x2b */
	{ 0x01, 25, 0x07 }, /* 0x2c */
	{ 0x01, 24, 0x01 }, /* 0x2d */
	{ 0x01, 21, 0x03 }, /* 0x2e */
	{ 0x01, 18, 0x03 }, /* 0x2f */
	{ 0x01, 15, 0x03 }, /* 0x30 */
	{ 0x01, 13, 0x02 }, /* 0x31 */
	{ 0x01, 10, 0x03 }, /* 0x32 */
	{ 0x01, 7, 0x03 }, /* 0x33 */
	{ 0x01, 4, 0x03 }, /* 0x34 */
	{ 0x01, 3, 0x01 }, /* 0x35 */
	{ 0x01, 2, 0x01 }, /* 0x36 */
	{ 0x01, 1, 0x01 }, /* 0x37 */
	{ 0x01, 0, 0x01 }, /* 0x38 */
	{ 0x02, 25, 0x01 }, /* 0x39 */
	{ 0x02, 24, 0x01 }, /* 0x3a */
	{ 0x02, 22, 0x02 }, /* 0x3b */
	{ 0x02, 20, 0x02 }, /* 0x3c */
	{ 0x02, 18, 0x02 }, /* 0x3d */
	{ 0x02, 16, 0x02 }, /* 0x3e */
	{ 0x02, 15, 0x01 }, /* 0x3f */
	{ 0x02, 14, 0x01 }, /* 0x40 */
	{ 0x02, 12, 0x02 }, /* 0x41 */
	{ 0x02, 11, 0x01 }, /* 0x42 */
	{ 0x02, 10, 0x01 }, /* 0x43 */
	{ 0x02, 9, 0x01 }, /* 0x44 */
	{ 0x02, 8, 0x01 }, /* 0x45 */
	{ 0x02, 4, 0x03 }, /* 0x46 */
	{ 0x02, 0, 0x03 }, /* 0x47 */
	{ 0x03, 24, 0x04 }, /* 0x48 */
	{ 0x03, 20, 0x04 }, /* 0x49 */
	{ 0x03, 16, 0x04 }, /* 0x4a */
	{ 0x03, 12, 0x04 }, /* 0x4b */
	{ 0x03, 4, 0x05 }, /* 0x4c */
	{ 0x03, 0, 0x03 }, /* 0x4d */
	{ 0x04, 28, 0x04 }, /* 0x4e */
	{ 0x04, 20, 0x02 }, /* 0x4f */
	{ 0x04, 16, 0x01 }, /* 0x50 */
	{ 0x04, 12, 0x04 }, /* 0x51 */
	{ 0x04, 8, 0x04 }, /* 0x52 */
	{ 0x04, 4, 0x01 }, /* 0x53 */
	{ 0x04, 0, 0x01 }, /* 0x54 */
	{ 0x05, 29, 0x01 }, /* 0x55 */
	{ 0x05, 28, 0x01 }, /* 0x56 */
	{ 0x05, 24, 0x02 }, /* 0x57 */
	{ 0x05, 23, 0x01 }, /* 0x58 */
	{ 0x05, 20, 0x03 }, /* 0x59 */
	{ 0x05, 16, 0x03 }, /* 0x5a */
	{ 0x05, 13, 0x02 }, /* 0x5b */
	{ 0x05, 12, 0x01 }, /* 0x5c */
	{ 0x05, 9, 0x01 }, /* 0x5d */
	{ 0x05, 8, 0x01 }, /* 0x5e */
	{ 0x05, 5, 0x01 }, /* 0x5f */
	{ 0x05, 4, 0x01 }, /* 0x60 */
	{ 0x05, 3, 0x01 }, /* 0x61 */
	{ 0x05, 2, 0x01 }, /* 0x62 */
	{ 0x05, 1, 0x01 }, /* 0x63 */
	{ 0x05, 0, 0x01 }, /* 0x64 */
	{ 0x06, 24, 0x08 }, /* 0x65 */
	{ 0x07, 28, 0x04 }, /* 0x66 */
	{ 0x07, 16, 0x08 }, /* 0x67 */
	{ 0x07, 4, 0x0a }, /* 0x68 */
	{ 0x07, 0, 0x01 }, /* 0x69 */
	{ 0x08, 16, 0x10 }, /* 0x6a */
	{ 0x08, 0, 0x10 }, /* 0x6b */
	{ 0x09, 24, 0x02 }, /* 0x6c */
	{ 0x09, 20, 0x02 }, /* 0x6d */
	{ 0x09, 8, 0x07 }, /* 0x6e */
	{ 0x0a, 25, 0x03 }, /* 0x6f */
	{ 0x0a, 24, 0x01 }, /* 0x70 */
	{ 0x0a, 18, 0x06 }, /* 0x71 */
	{ 0x0a, 17, 0x01 }, /* 0x72 */
	{ 0x0a, 16, 0x01 }, /* 0x73 */
	{ 0x0a, 12, 0x03 }, /* 0x74 */
	{ 0x0a, 4, 0x05 }, /* 0x75 */
	{ 0x0a, 2, 0x02 }, /* 0x76 */
	{ 0x0a, 0, 0x02 }, /* 0x77 */
	{ 0x0b, 29, 0x01 }, /* 0x78 */
	{ 0x0b, 28, 0x01 }, /* 0x79 */
	{ 0x0b, 27, 0x01 }, /* 0x7a */
	{ 0x0b, 26, 0x01 }, /* 0x7b */
	{ 0x0b, 25, 0x01 }, /* 0x7c */
	{ 0x0b, 24, 0x01 }, /* 0x7d */
	{ 0x0b, 16, 0x06 }, /* 0x7e */
	{ 0x0b, 8, 0x05 }, /* 0x7f */
	{ 0x0b, 6, 0x01 }, /* 0x80 */
	{ 0x0b, 5, 0x01 }, /* 0x81 */
	{ 0x0b, 4, 0x01 }, /* 0x82 */
	{ 0x0b, 0, 0x04 }, /* 0x83 */
	{ 0x0c, 16, 0x05 }, /* 0x84 */
	{ 0x0c, 12, 0x04 }, /* 0x85 */
	{ 0x0c, 8, 0x01 }, /* 0x86 */
	{ 0x0c, 7, 0x01 }, /* 0x87 */
	{ 0x0c, 6, 0x01 }, /* 0x88 */
	{ 0x0c, 5, 0x01 }, /* 0x89 */
	{ 0x0c, 4, 0x01 }, /* 0x8a */
	{ 0x0c, 3, 0x01 }, /* 0x8b */
	{ 0x0c, 1, 0x02 }, /* 0x8c */
	{ 0x0c, 0, 0x01 }, /* 0x8d */
	{ 0x0d, 8, 0x10 }, /* 0x8e */
	{ 0x0e, 16, 0x10 }, /* 0x8f */
	{ 0x0e, 0, 0x10 }, /* 0x90 */
	{ 0x0f, 0, 0x20 }, /* 0x91 */
	{ 0x10, 0, 0x20 }, /* 0x92 */
	{ 0x11, 1, 0x07 }, /* 0x93 */
	{ 0x11, 0, 0x01 }, /* 0x94 */
	{ 0x12, 0, 0x20 }, /* 0x95 */
	{ 0x13, 29, 0x01 }, /* 0x96 */
	{ 0x13, 28, 0x01 }, /* 0x97 */
	{ 0x13, 25, 0x01 }, /* 0x98 */
	{ 0x13, 24, 0x01 }, /* 0x99 */
	{ 0x13, 20, 0x01 }, /* 0x9a */
	{ 0x13, 16, 0x01 }, /* 0x9b */
	{ 0x13, 12, 0x01 }, /* 0x9c */
	{ 0x13, 6, 0x01 }, /* 0x9d */
	{ 0x13, 5, 0x01 }, /* 0x9e */
	{ 0x13, 4, 0x01 }, /* 0x9f */
	{ 0x13, 0, 0x01 }, /* 0xa0 */
	{ 0x14, 0, 0x1f }, /* 0xa1 */
	{ 0x15, 0, 0x1f }, /* 0xa2 */
	{ 0x16, 16, 0x07 }, /* 0xa3 */
	{ 0x16, 12, 0x04 }, /* 0xa4 */
	{ 0x16, 4, 0x01 }, /* 0xa5 */
	{ 0x16, 0, 0x01 }, /* 0xa6 */
	{ 0x17, 20, 0x01 }, /* 0xa7 */
	{ 0x17, 16, 0x01 }, /* 0xa8 */
	{ 0x17, 12, 0x01 }, /* 0xa9 */
	{ 0x17, 8, 0x03 }, /* 0xaa */
	{ 0x17, 2, 0x01 }, /* 0xab */
	{ 0x17, 1, 0x01 }, /* 0xac */
	{ 0x17, 0, 0x01 }, /* 0xad */
	{ 0x18, 0, 0x01 }, /* 0xae */
	{ 0x19, 31, 0x01 }, /* 0xaf */
	{ 0x19, 0, 0x1f }, /* 0xb0 */
	{ 0x1a, 2, 0x01 }, /* 0xb1 */
	{ 0x1a, 1, 0x01 }, /* 0xb2 */
	{ 0x1a, 0, 0x01 }, /* 0xb3 */
	{ 0x1b, 26, 0x02 }, /* 0xb4 */
	{ 0x1b, 24, 0x01 }, /* 0xb5 */
	{ 0x1b, 20, 0x02 }, /* 0xb6 */
	{ 0x1b, 16, 0x02 }, /* 0xb7 */
	{ 0x1b, 8, 0x07 }, /* 0xb8 */
	{ 0x1b, 3, 0x01 }, /* 0xb9 */
	{ 0x1b, 2, 0x01 }, /* 0xba */
	{ 0x1b, 1, 0x01 }, /* 0xbb */
	{ 0x1c, 8, 0x07 }, /* 0xbc */
	{ 0x1d, 21, 0x08 }, /* 0xbd */
	{ 0x1d, 16, 0x01 }, /* 0xbe */
	{ 0x1d, 15, 0x01 }, /* 0xbf */
	{ 0x1d, 14, 0x01 }, /* 0xc0 */
	{ 0x1d, 12, 0x02 }, /* 0xc1 */
	{ 0x1d, 9, 0x01 }, /* 0xc2 */
	{ 0x1d, 8, 0x01 }, /* 0xc3 */
	{ 0x1d, 4, 0x03 }, /* 0xc4 */
	{ 0x1d, 1, 0x01 }, /* 0xc5 */
	{ 0x1d, 0, 0x01 }, /* 0xc6 */
	{ 0x1e, 12, 0x10 }, /* 0xc7 */
	{ 0x1e, 8, 0x03 }, /* 0xc8 */
	{ 0x1e, 2, 0x01 }, /* 0xc9 */
	{ 0x1e, 1, 0x01 }, /* 0xca */
	{ 0x1e, 0, 0x01 }, /* 0xcb */
	{ 0x1f, 0, 0x1f }, /* 0xcc */
	{ 0x20, 0, 0x1f }, /* 0xcd */
	{ 0x21, 16, 0x10 }, /* 0xce */
	{ 0x21, 0, 0x10 }, /* 0xcf */
};

static int airoha_xdsl_afe_a60928_init(struct airoha_xdsl_hw *hw)
{
	u32 reg2e;
	u8 reg;

	airoha_xdsl_afe_write_multi_reset(hw);
	reg2e = airoha_xdsl_afe_read(hw, AFE_A10627_I2C_ID, 0x2e);
	dev_info(hw->dev, "AFE EN7556 reg 0x2e = 0x%08x\n", reg2e);

	for (reg = 0; reg < 0x34; reg++) {
		u8 slot = reg & 3;

		airoha_xdsl_afe_write_slot(hw, slot, reg, 0x00);
		if (slot == 3 || reg == 0x33)
			airoha_xdsl_afe_write_enable(hw, AFE_A10627_I2C_ID,
						     slot + 1);
	}

	airoha_xdsl_afe_write_slot(hw, 0, 0x2e, reg2e & 0xff);
	airoha_xdsl_afe_write_enable(hw, AFE_A10627_I2C_ID, 1);

	for (reg = 0; reg < 0x22; reg++)
		airoha_xdsl_afe_write(hw, reg, 0x00);

	dev_info(hw->dev, "AFE A60928/EN7556 initialized (en7556=52, a60928=34)\n");
	return 0;
}

static int airoha_xdsl_afe_a60928_set_dsl_mode(struct airoha_xdsl_hw *hw,
					       enum airoha_xdsl_mode mode)
{
	writeb(0x00, hw->dmt_base + 0x8c0);
	writeb(0x00, hw->dmt_base + 0x806);

	afe_en7556_write_logical(hw, 0x34, 0x01);
	afe_en7556_write_logical(hw, 0x6d, 0x00);
	afe_en7556_write_logical(hw, 0x75, 0x01);
	afe_en7556_write_logical(hw, 0x93, 0xff);

	writeb(1, hw->dmt_base + 0x86b);
	writeb(0, hw->dmt_base + 0x86b);
	writeb(1, hw->dmt_base + 0x805);

	if (mode != AIROHA_XDSL_MODE_VDSL2) {
		afe_en7556_write_logical(hw, 0x41, 0x03);
		afe_en7556_write_logical(hw, 0x44, 0x00);
		afe_en7556_write_logical(hw, 0x45, 0x00);
	} else {
		afe_en7556_write_logical(hw, 0x4c, 0x00);
		afe_en7556_write_logical(hw, 0x4d, 0x00);
		afe_en7556_write_logical(hw, 0x4f, 0x02);
		afe_en7556_write_logical(hw, 0x50, 0x0f);
		afe_en7556_write_logical(hw, 0x51, 0x00);
		afe_en7556_write_logical(hw, 0x52, 0x00);
		afe_en7556_write_logical(hw, 0x54, 0x00);
		afe_en7556_write_logical(hw, 0x55, 0x00);
		afe_en7556_write_logical(hw, 0x57, 0x02);
		afe_en7556_write_logical(hw, 0x59, 0x00);
		afe_en7556_write_logical(hw, 0x5f, 0x01);
	}

	afe_en7556_write_logical(hw, 0x83, 0x01);
	afe_en7556_write_logical(hw, 0x75, 0x00);
	writeb(1, hw->dmt_base + 0x873);

	return 0;
}

static const struct airoha_xdsl_afe_ops airoha_xdsl_afe_a60928_ops = {
	.init = airoha_xdsl_afe_a60928_init,
	.set_dsl_mode = airoha_xdsl_afe_a60928_set_dsl_mode,
};



void airoha_xdsl_ptm_reset(void __iomem *ptm_base)
{
	u32 val;

	val = readl(ptm_base + PTM_RST_REG);
	val |= PTM_RST_SW_RESET | PTM_RST_RESET;
	writel(val, ptm_base + PTM_RST_REG);
	udelay(10);

	val &= ~(PTM_RST_SW_RESET | PTM_RST_RESET);
	writel(val, ptm_base + PTM_RST_REG);
}

void airoha_xdsl_ptm_init(void __iomem *ptm_base)
{
	u32 val;

	airoha_xdsl_ptm_reset(ptm_base);

	/* Disable dummy U-cell accesses and keep TX/RX disabled until showtime. */
	val = readl(ptm_base + PTM_CTRL);
	val &= ~(PTM_CTRL_U_CELL_BASE_MODE | PTM_CTRL_TX_EN | PTM_CTRL_RX_EN);
	writel(val, ptm_base + PTM_CTRL);

	writel(0, ptm_base + PTM_BACP_FIELD_EN);
	airoha_xdsl_ptm_clear_stats(ptm_base);
}

void airoha_xdsl_ptm_set_enable(void __iomem *ptm_base, bool enable)
{
	u32 val;

	val = readl(ptm_base + PTM_CTRL);
	val &= ~(PTM_CTRL_TX_EN | PTM_CTRL_RX_EN);
	if (enable)
		val |= PTM_CTRL_TX_EN | PTM_CTRL_RX_EN;
	writel(val, ptm_base + PTM_CTRL);
}

void airoha_xdsl_ptm_read_stats(void __iomem *ptm_base,
				struct airoha_xdsl_ptm_stats *stats)
{
	int i;

	for (i = 0; i < AIROHA_XDSL_PTM_MAX_BEARERS; i++) {
		stats->tx_pkts[i] =
			readl(ptm_base + PTM_TMAC_PKT_CNT_BASE + (i << 2));
		stats->rx_pkts[i] =
			readl(ptm_base + PTM_RMAC_PKT_CNT_BASE + (i << 2));
		stats->rx_crc_err[i] =
			readl(ptm_base + PTM_RMAC_CRCE_CNT_BASE + (i << 2));
	}

	stats->utxm_pkts = readl(ptm_base + PTM_UTXM_PKT_CNT_P0);
	stats->urxm_pkts = readl(ptm_base + PTM_URXM_PKT_CNT_P0);
}

void airoha_xdsl_ptm_clear_stats(void __iomem *ptm_base)
{
	writel(PTM_EN751627_BEARER_MASK, ptm_base + PTM_TMAC_PKT_CNT_CLR);
	writel(0, ptm_base + PTM_TMAC_PKT_CNT_CLR);

	writel(PTM_EN751627_BEARER_MASK, ptm_base + PTM_RMAC_PKT_CNT_CLR);
	writel(0, ptm_base + PTM_RMAC_PKT_CNT_CLR);

	writel(PTM_EN751627_BEARER_MASK, ptm_base + PTM_RMAC_CRCE_CNT_CLR);
	writel(0, ptm_base + PTM_RMAC_CRCE_CNT_CLR);
}

int airoha_xdsl_tc_set_mode(struct regmap *scu, void __iomem *dmt_base,
			    enum airoha_xdsl_tc_mode mode)
{
	u32 scu_mode, tpstc_mode, val;
	int ret;

	if (mode == AIROHA_XDSL_TC_PTM) {
		scu_mode = SCU_WAN_MODE_PTM;
		tpstc_mode = DMT_TPSTC_PTM_MODE;
	} else {
		scu_mode = SCU_WAN_MODE_ATM;
		tpstc_mode = DMT_TPSTC_ATM_MODE;
	}

	ret = regmap_update_bits(scu, SCU_WAN_CONF,
				 SCU_WAN_MODE_MASK, scu_mode);
	if (ret)
		return ret;

	val = readl(dmt_base + DMT_TPSTC_TX_CFG);
	val &= ~DMT_TPSTC_MODE_MASK;
	val |= FIELD_PREP(DMT_TPSTC_MODE_MASK, tpstc_mode);
	writel(val, dmt_base + DMT_TPSTC_TX_CFG);

	val = readl(dmt_base + DMT_TPSTC_RX_CFG);
	val &= ~DMT_TPSTC_MODE_MASK;
	val |= FIELD_PREP(DMT_TPSTC_MODE_MASK, tpstc_mode);
	writel(val, dmt_base + DMT_TPSTC_RX_CFG);

	return 0;
}

void airoha_xdsl_atm_reset(void __iomem *sar_base)
{
	u32 val;

	val = readl(sar_base + TSARM_GFR);
	val |= TSARM_GFR_SW_RESET;
	writel(val, sar_base + TSARM_GFR);
	udelay(10);

	val &= ~TSARM_GFR_SW_RESET;
	writel(val, sar_base + TSARM_GFR);
}

void airoha_xdsl_atm_init(void __iomem *sar_base)
{
	int i;

	airoha_xdsl_atm_reset(sar_base);
	writel(0, sar_base + TSARM_GFR);

	for (i = 0; i < AIROHA_XDSL_ATM_MAX_VCS; i++) {
		writel(0, sar_base + TSARM_TX_VC_CFG_BASE + (i << 2));
		writel(0, sar_base + TSARM_RX_VC_CFG_BASE + (i << 2));
	}
}

void airoha_xdsl_atm_set_enable(void __iomem *sar_base, bool enable)
{
	u32 val;

	val = readl(sar_base + TSARM_GFR);
	val &= ~(TSARM_GFR_TX_EN | TSARM_GFR_RX_EN);
	if (enable)
		val |= TSARM_GFR_TX_EN | TSARM_GFR_RX_EN;
	writel(val, sar_base + TSARM_GFR);
}

int airoha_xdsl_atm_vc_open(void __iomem *sar_base, unsigned int vc,
			    u8 vpi, u16 vci)
{
	u32 cfg;

	if (vc >= AIROHA_XDSL_ATM_MAX_VCS)
		return -EINVAL;

	cfg = TSARM_VC_CFG_EN |
	      ((u32)vpi << TSARM_VC_VPI_SHIFT) |
	      ((u32)vci << TSARM_VC_VCI_SHIFT);

	writel(cfg, sar_base + TSARM_TX_VC_CFG_BASE + (vc << 2));
	writel(cfg, sar_base + TSARM_RX_VC_CFG_BASE + (vc << 2));

	return 0;
}

void airoha_xdsl_atm_vc_close(void __iomem *sar_base, unsigned int vc)
{
	if (vc >= AIROHA_XDSL_ATM_MAX_VCS)
		return;

	writel(0, sar_base + TSARM_TX_VC_CFG_BASE + (vc << 2));
	writel(0, sar_base + TSARM_RX_VC_CFG_BASE + (vc << 2));
}

void airoha_xdsl_atm_read_stats(void __iomem *sar_base,
				struct airoha_xdsl_atm_stats *stats)
{
	stats->tx_cc_pkts = readl(sar_base + TSARM_MIB_CC_TX);
	stats->rx_cc_pkts = readl(sar_base + TSARM_MIB_CC_RX);
	stats->rx_mis_pkts = readl(sar_base + TSARM_MIB_MIS_RX);
}

void airoha_xdsl_rts_init(struct airoha_xdsl_rts *rts,
			  struct airoha_xdsl_hw *hw,
			  airoha_xdsl_rts_link_cb link_notify, void *priv)
{
	rts->hw = hw;
	rts->link_notify = link_notify;
	rts->priv = priv;
	rts->mode = AIROHA_XDSL_MODE_VDSL2;
	rts->annex = AIROHA_XDSL_ANNEX_A;
	rts->tc_mode = AIROHA_XDSL_RTS_TC_PTM;
	airoha_xdsl_rts_reset(rts);
}

void airoha_xdsl_rts_reset(struct airoha_xdsl_rts *rts)
{
	bool was_up = rts->link_up;

	rts->state = AIROHA_XDSL_RTS_IDLE;
	rts->sym_cnt = 0;
	rts->sf_cnt = 0;
	rts->state_ticks = 0;
	rts->link_up = false;
	rts->ds_rate_kbps = 0;
	rts->us_rate_kbps = 0;

	if (was_up && rts->link_notify)
		rts->link_notify(rts->priv, false, 0, 0);
}

int airoha_xdsl_rts_start(struct airoha_xdsl_rts *rts,
			  enum airoha_xdsl_mode mode,
			  enum airoha_xdsl_annex annex,
			  enum airoha_xdsl_rts_tc_mode tc_mode)
{
	airoha_xdsl_rts_reset(rts);
	rts->mode = mode;
	rts->annex = annex;
	rts->tc_mode = tc_mode;
	rts->state = AIROHA_XDSL_RTS_GHS_PROBE;

	if (rts->hw && rts->hw->dev)
		dev_dbg(rts->hw->dev,
			"RTS start: mode=%d annex=%d tc=%d -> GHS_PROBE\n",
			mode, annex, tc_mode);
	return 0;
}

void airoha_xdsl_rts_stop(struct airoha_xdsl_rts *rts)
{
	rts->state = AIROHA_XDSL_RTS_TEARDOWN;
	airoha_xdsl_rts_reset(rts);
}

void airoha_xdsl_rts_symbol_tick(struct airoha_xdsl_rts *rts, u32 rx_sym_cnt)
{
	rts->sym_cnt = rx_sym_cnt & 0x1ff;
	rts->sf_cnt = rx_sym_cnt >> 16;
	rts->state_ticks++;
}

s16 airoha_xdsl_q15_mul(s16 a, s16 b)
{
	s32 prod = ((s32)a * (s32)b) >> 15;

	if (prod > 32767)
		return 32767;
	if (prod < -32768)
		return -32768;
	return (s16)prod;
}

s32 airoha_xdsl_q31_sat(s64 val)
{
	if (val > S32_MAX)
		return S32_MAX;
	if (val < S32_MIN)
		return S32_MIN;
	return (s32)val;
}

u32 airoha_xdsl_log2_q8(u32 val)
{
	u32 msb;
	u32 frac;

	if (!val)
		return 0;

	msb = fls(val) - 1;
	if (msb >= 8)
		frac = (val >> (msb - 8)) & 0xff;
	else
		frac = (val << (8 - msb)) & 0xff;

	return (msb << 8) | frac;
}

s32 airoha_xdsl_snr_db_x10(u32 signal_pwr, u32 noise_pwr)
{
	s32 log_sig;
	s32 log_noise;

	if (!signal_pwr || !noise_pwr)
		return 0;

	log_sig = (s32)airoha_xdsl_log2_q8(signal_pwr);
	log_noise = (s32)airoha_xdsl_log2_q8(noise_pwr);

	/* 10 * log10(2) ~= 3.0103; in Q8: (diff * 301) >> 8 / 10 */
	return ((log_sig - log_noise) * 301) >> 11;
}

u16 airoha_xdsl_crc16_ccitt(const u8 *data, size_t len)
{
	u16 crc = 0xffff;
	size_t i;
	int bit;

	for (i = 0; i < len; i++) {
		crc ^= (u16)data[i] << 8;
		for (bit = 0; bit < 8; bit++) {
			if (crc & 0x8000)
				crc = (crc << 1) ^ 0x1021;
			else
				crc <<= 1;
		}
	}
	return crc ^ 0xffff;
}

u8 airoha_xdsl_crc8(const u8 *data, size_t len)
{
	u8 crc = 0;
	size_t i;
	int bit;

	for (i = 0; i < len; i++) {
		crc ^= data[i];
		for (bit = 0; bit < 8; bit++) {
			if (crc & 0x80)
				crc = (crc << 1) ^ 0x07;
			else
				crc <<= 1;
		}
	}
	return crc;
}

/* G.994.1 A43 / B43 / V43 carrier sets (tone indices) */
static const u16 ghs_a43_tones[4] = { 9, 17, 25, 0 };
static const u16 ghs_b43_tones[4] = { 37, 45, 53, 0 };

void airoha_xdsl_ghs_init(struct airoha_xdsl_ghs *ghs,
			  struct airoha_xdsl_hw *hw,
			  u8 annex, bool vdsl_path)
{
	memset(ghs, 0, sizeof(*ghs));
	ghs->hw = hw;
	ghs->annex = annex;
	ghs->vdsl_path = vdsl_path;
	ghs->state = AIROHA_XDSL_GHS_SILENT;
	ghs->neg_mode = AIROHA_XDSL_GHS_NEG_NONE;
	ghs->neg_tc = vdsl_path ? AIROHA_XDSL_GHS_TC_PTM : AIROHA_XDSL_GHS_TC_ATM;
}

void airoha_xdsl_ghs_reset(struct airoha_xdsl_ghs *ghs)
{
	ghs->state = AIROHA_XDSL_GHS_SILENT;
	ghs->neg_mode = AIROHA_XDSL_GHS_NEG_NONE;
	ghs->tick_count = 0;
	ghs->state_ticks = 0;
	ghs->rx_len = 0;
	ghs->tx_len = 0;
	ghs->handshake_done = false;
}

void airoha_xdsl_ghs_tx_tab_init(struct airoha_xdsl_ghs *ghs, bool issue2)
{
	const u16 *tones = ghs->annex ? ghs_b43_tones : ghs_a43_tones;

	memcpy(ghs->tx_tones, tones, sizeof(ghs->tx_tones));
	(void)issue2;
}

void airoha_xdsl_ghs_rx_tab_init(struct airoha_xdsl_ghs *ghs)
{
	const u16 *tones = ghs->annex ? ghs_b43_tones : ghs_a43_tones;

	memcpy(ghs->rx_tones, tones, sizeof(ghs->rx_tones));
}

void airoha_xdsl_ghs_band_reset(struct airoha_xdsl_ghs *ghs)
{
	struct airoha_xdsl_hw *hw = ghs->hw;

	if (ghs->vdsl_path)
		airoha_xdsl_hal_set_tx_total_tone_num(hw, 0x07a2);
	else
		airoha_xdsl_hal_set_tx_total_tone_num(hw, 0x0040);

	airoha_xdsl_hal_set_rx_total_tone_num(hw, 0x0200);
}

void airoha_xdsl_ghs_fft_reset(struct airoha_xdsl_ghs *ghs)
{
	struct airoha_xdsl_hw *hw = ghs->hw;

	airoha_xdsl_hal_ifft_bit_steal(hw, ghs->vdsl_path ? 0x2aaa : 0x0e90);
}

void airoha_xdsl_ghs_filter_reset(struct airoha_xdsl_ghs *ghs)
{
	airoha_xdsl_hal_rxfltr_set_afe_dc_offset(ghs->hw, 0);
}

int airoha_xdsl_ghs_start_probe(struct airoha_xdsl_ghs *ghs)
{
	struct airoha_xdsl_hw *hw = ghs->hw;
	int ret;

	airoha_xdsl_ghs_reset(ghs);
	airoha_xdsl_ghs_band_reset(ghs);
	airoha_xdsl_ghs_fft_reset(ghs);
	airoha_xdsl_ghs_rx_tab_init(ghs);
	airoha_xdsl_ghs_tx_tab_init(ghs, true);
	airoha_xdsl_ghs_filter_reset(ghs);

	airoha_xdsl_hal_qam_set_rms4_pwr(hw, DMT_HAL_QAM_RMS4_PWR_GHS);
	airoha_xdsl_hal_diag_set_mode(hw, DMT_HAL_DIAG_MODE_GHS);
	airoha_xdsl_hal_teq_bypass(hw);
	airoha_xdsl_hal_teq_write_coeff(hw, 0, 0, 0);

	ret = airoha_xdsl_hal_symgen_signal(hw, DMT_HAL_SYMGEN_GHS_ARM_VAL);
	if (ret)
		return ret;

	ghs->state = AIROHA_XDSL_GHS_R_TONES_REQ;
	return 0;
}

static __maybe_unused void airoha_xdsl_ghs_build_frame(struct airoha_xdsl_ghs *ghs,
						       enum airoha_xdsl_ghs_msg_type msg)
{
	ghs->tx_frame[0] = 0x7e; /* HDLC flag */
	ghs->tx_frame[1] = (u8)msg;
	ghs->tx_frame[2] = ghs->vdsl_path ? 0x04 : 0x01; /* VDSL2 vs ADSL */
	ghs->tx_frame[3] = (u8)ghs->neg_tc;
	ghs->tx_len = 4;
}

int airoha_xdsl_ghs_step(struct airoha_xdsl_ghs *ghs)
{
	u16 sym_cnt = 0;

	ghs->tick_count++;
	ghs->state_ticks++;

	switch (ghs->state) {
	case AIROHA_XDSL_GHS_SILENT:
		break;
	case AIROHA_XDSL_GHS_R_TONES_REQ:
		/*
		 * Stay in R_TONES_REQ transmitting/probing until real peer
		 * C_TONES carrier energy is detected in hardware.
		 */
		airoha_xdsl_hal_diag_get_rx_sym_cnt(ghs->hw, &sym_cnt, NULL);
		(void)sym_cnt;
		break;
	case AIROHA_XDSL_GHS_C_TONES:
	case AIROHA_XDSL_GHS_R_TONE1:
	case AIROHA_XDSL_GHS_C_GALF1:
	case AIROHA_XDSL_GHS_R_FLAG1:
	case AIROHA_XDSL_GHS_CL_RX:
	case AIROHA_XDSL_GHS_CLR_TX:
	case AIROHA_XDSL_GHS_MS_EXCHANGE:
	case AIROHA_XDSL_GHS_ACK_DONE:
		break;
	}

	return 0;
}

struct airoha_vdsl2_profile_cfg {
	u8 tx_idft_pt;
	u8 tx_ifft_pt;
	u8 rx_idft_pt;
	u8 rx_fft_pt;
	u16 tx_tones;
	u16 rx_tones;
	u32 max_ds_kbps;
	u32 max_us_kbps;
};

static const struct airoha_vdsl2_profile_cfg vdsl2_profiles[] = {
	[AIROHA_VDSL2_PROFILE_8A]  = { 0, 2, 4, 2, 1972, 1972,  50000,  10000 },
	[AIROHA_VDSL2_PROFILE_8B]  = { 0, 2, 4, 2, 1972, 1972,  50000,  10000 },
	[AIROHA_VDSL2_PROFILE_8C]  = { 0, 2, 4, 2, 1972, 1972,  50000,  10000 },
	[AIROHA_VDSL2_PROFILE_8D]  = { 0, 2, 4, 2, 1972, 1972,  50000,  10000 },
	[AIROHA_VDSL2_PROFILE_12A] = { 0, 2, 4, 2, 2783, 2783,  68000,  22000 },
	[AIROHA_VDSL2_PROFILE_12B] = { 0, 2, 4, 2, 2783, 2783,  68000,  22000 },
	[AIROHA_VDSL2_PROFILE_17A] = { 0, 2, 4, 2, 4096, 4096, 100000,  40000 },
	[AIROHA_VDSL2_PROFILE_30A] = { 0, 2, 4, 2, 4096, 4096, 200000, 100000 },
	[AIROHA_VDSL2_PROFILE_35B] = { 0, 2, 4, 2, 8192, 8192, 300000, 100000 },
};

void airoha_xdsl_vdsl2_init(struct airoha_xdsl_vdsl2 *vdsl,
			    struct airoha_xdsl_hw *hw)
{
	vdsl->hw = hw;
	vdsl->profile = AIROHA_VDSL2_PROFILE_17A;
	vdsl->annex = AIROHA_XDSL_ANNEX_A;
	airoha_xdsl_vdsl2_reset(vdsl);
}

void airoha_xdsl_vdsl2_reset(struct airoha_xdsl_vdsl2 *vdsl)
{
	vdsl->state = AIROHA_VDSL2_STATE_IDLE;
	vdsl->state_ticks = 0;
	vdsl->ds_rate_kbps = 0;
	vdsl->us_rate_kbps = 0;
	vdsl->snr_margin_db_x10 = 0;
	vdsl->showtime = false;
}

int airoha_xdsl_vdsl2_configure_profile(struct airoha_xdsl_vdsl2 *vdsl,
					enum airoha_xdsl_vdsl2_profile profile,
					enum airoha_xdsl_annex annex)
{
	const struct airoha_vdsl2_profile_cfg *cfg;
	struct airoha_xdsl_hw *hw = vdsl->hw;

	if (profile >= ARRAY_SIZE(vdsl2_profiles))
		return -EINVAL;

	cfg = &vdsl2_profiles[profile];
	vdsl->profile = profile;
	vdsl->annex = annex;
	vdsl->state = AIROHA_VDSL2_STATE_O_SIGNATURE;
	vdsl->state_ticks = 0;
	vdsl->showtime = false;

	airoha_xdsl_hal_set_xdsl_mode(hw, 3);
	airoha_xdsl_hal_set_annex_mode(hw, annex);
	airoha_xdsl_hal_set_tx_idft_point(hw, cfg->tx_idft_pt);
	airoha_xdsl_hal_set_tx_ifft_point(hw, cfg->tx_ifft_pt);
	airoha_xdsl_hal_set_rx_idft_point(hw, cfg->rx_idft_pt);
	airoha_xdsl_hal_set_rx_fft_point(hw, cfg->rx_fft_pt);
	airoha_xdsl_hal_set_tx_total_tone_num(hw, cfg->tx_tones);
	airoha_xdsl_hal_set_rx_total_tone_num(hw, cfg->rx_tones);
	airoha_xdsl_hal_ifft_bit_steal(hw, 0x2aaa);

	airoha_xdsl_afe_a10627_set_dsl_mode(hw, AIROHA_XDSL_MODE_VDSL2);
	airoha_xdsl_afe_rx_set_gain(hw, 1, 0, 1);
	airoha_xdsl_afe_set_tx_upshift(hw, 1);
	airoha_xdsl_afe_tx_write_dac_gain(hw, 0x0d);

	return 0;
}

bool airoha_xdsl_vdsl2_step(struct airoha_xdsl_vdsl2 *vdsl, u32 rx_sym_cnt)
{
	(void)rx_sym_cnt;
	vdsl->state_ticks++;

	/*
	 * Stay in current state until real hardware RX frame/sync lock is
	 * detected; never advance unconditionally to SHOWTIME.
	 */
	return vdsl->showtime;
}

void airoha_xdsl_adsl_init(struct airoha_xdsl_adsl *adsl,
			   struct airoha_xdsl_hw *hw,
			   enum airoha_xdsl_adsl_std std,
			   u8 annex, bool ptm_mode)
{
	memset(adsl, 0, sizeof(*adsl));
	adsl->hw = hw;
	adsl->std = std;
	adsl->annex = annex;
	adsl->ptm_mode = ptm_mode;
	adsl->state = AIROHA_XDSL_ADSL_IDLE;
}

void airoha_xdsl_adsl_reset(struct airoha_xdsl_adsl *adsl)
{
	adsl->state = AIROHA_XDSL_ADSL_IDLE;
	adsl->state_ticks = 0;
	adsl->ds_rate_kbps = 0;
	adsl->us_rate_kbps = 0;
	adsl->snr_db_x10 = 0;
	adsl->showtime = false;
}

int airoha_xdsl_adsl_configure(struct airoha_xdsl_adsl *adsl)
{
	struct airoha_xdsl_hw *hw = adsl->hw;
	u16 rx_tones = (adsl->std == AIROHA_XDSL_ADSL_G992_5_ADSL2PLUS) ? 512 : 256;
	u16 tx_tones = (adsl->annex == 1) ? 64 : 32;

	/* RtsSopDmtInit ADSL1/2/2+ DMT setup */
	airoha_xdsl_hal_set_tx_ifft_point(hw, 2);
	airoha_xdsl_hal_set_tx_total_tone_num(hw, tx_tones);
	airoha_xdsl_hal_set_rx_idft_point(hw, 4);
	airoha_xdsl_hal_set_rx_fft_point(hw, 2);
	airoha_xdsl_hal_set_rx_total_tone_num(hw, rx_tones);
	airoha_xdsl_hal_set_annex_mode(hw, adsl->annex);
	airoha_xdsl_hal_ifft_bit_steal(hw, adsl->annex ? 0x0e60 : 0x0e90);
	airoha_xdsl_hal_rxfltr_set_afe_dc_offset(hw, 0);
	airoha_xdsl_hal_set_tx_idft_point(hw, 2);

	/* TPSTC ATM vs PTM */
	airoha_xdsl_hal_tpstc_set_mode(hw, adsl->ptm_mode ?
				       DMT_HAL_TPSTC_MODE_PTM :
				       DMT_HAL_TPSTC_MODE_ATM);

	adsl->state = AIROHA_XDSL_ADSL_ACTIVATION;
	adsl->state_ticks = 0;
	return 0;
}

int airoha_xdsl_adsl_step(struct airoha_xdsl_adsl *adsl)
{
	adsl->state_ticks++;

	switch (adsl->state) {
	case AIROHA_XDSL_ADSL_IDLE:
	case AIROHA_XDSL_ADSL_ACTIVATION:
		/*
		 * Stay in ACTIVATION until real peer signal and frame/sync
		 * lock are detected in hardware; never fake SHOWTIME.
		 */
		break;
	case AIROHA_XDSL_ADSL_TRAINING:
	case AIROHA_XDSL_ADSL_CHANNEL_ANALYSIS:
	case AIROHA_XDSL_ADSL_EXCHANGE:
	case AIROHA_XDSL_ADSL_SHOWTIME:
		break;
	}

	return 0;
}

static DEFINE_MUTEX(airoha_xdsl_nl_lock);
static const struct airoha_xdsl_nl_ops *nl_ops;
static void *nl_priv;
static bool nl_registered;

static const struct nla_policy airoha_xdsl_nl_policy[AIROHA_XDSL_ATTR_MAX + 1] = {
	[AIROHA_XDSL_ATTR_TC_MODE] = { .type = NLA_U8 },
	[AIROHA_XDSL_ATTR_DSL_MODE] = { .type = NLA_U8 },
	[AIROHA_XDSL_ATTR_ANNEX] = { .type = NLA_U8 },
};

static int airoha_xdsl_nl_fill_status(struct sk_buff *msg,
				      const struct airoha_xdsl_nl_status *st)
{
	if (nla_put_u8(msg, AIROHA_XDSL_ATTR_RUNNING, st->running) ||
	    nla_put_u8(msg, AIROHA_XDSL_ATTR_TC_MODE, st->tc_mode) ||
	    nla_put_u8(msg, AIROHA_XDSL_ATTR_DSL_MODE, st->dsl_mode) ||
	    nla_put_u8(msg, AIROHA_XDSL_ATTR_ANNEX, st->annex) ||
	    nla_put_u8(msg, AIROHA_XDSL_ATTR_RTS_STATE, st->rts_state) ||
	    nla_put_u8(msg, AIROHA_XDSL_ATTR_GHS_STATE, st->ghs_state) ||
	    nla_put_u8(msg, AIROHA_XDSL_ATTR_VDSL2_STATE, st->vdsl2_state) ||
	    nla_put_u8(msg, AIROHA_XDSL_ATTR_ADSL_STATE, st->adsl_state) ||
	    nla_put_u8(msg, AIROHA_XDSL_ATTR_LINK, st->link) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_UPTIME_S, st->uptime_s) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_IRQ_CNT, st->irq_cnt) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_IRQ_SPURIOUS, st->irq_spurious) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_SYM_CNT, st->sym_cnt) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_RX_AFE_MAX, st->rx_afe_max) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_DS_KBPS, st->ds_kbps) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_US_KBPS, st->us_kbps) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_DS_ATTNDR_KBPS, st->ds_attndr_kbps) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_US_ATTNDR_KBPS, st->us_attndr_kbps) ||
	    nla_put_s32(msg, AIROHA_XDSL_ATTR_DS_SNR_X10, st->ds_snr_x10) ||
	    nla_put_s32(msg, AIROHA_XDSL_ATTR_US_SNR_X10, st->us_snr_x10) ||
	    nla_put_s32(msg, AIROHA_XDSL_ATTR_DS_ATTN_X10, st->ds_attn_x10) ||
	    nla_put_s32(msg, AIROHA_XDSL_ATTR_US_ATTN_X10, st->us_attn_x10) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_PTM_TX0, st->ptm_tx0) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_PTM_RX0, st->ptm_rx0) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_PTM_CRC_ERR, st->ptm_crc_err) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_ATM_TX_CC, st->atm_tx_cc) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_ATM_RX_CC, st->atm_rx_cc) ||
	    nla_put_u32(msg, AIROHA_XDSL_ATTR_ATM_MIS_RX, st->atm_mis_rx) ||
	    nla_put_string(msg, AIROHA_XDSL_ATTR_VERSION, st->version) ||
	    nla_put_string(msg, AIROHA_XDSL_ATTR_CHIPSET, st->chipset) ||
	    nla_put_string(msg, AIROHA_XDSL_ATTR_DRIVER_VERSION, "1.0") ||
	    nla_put_string(msg, AIROHA_XDSL_ATTR_API_VERSION, "1.0"))
		return -EMSGSIZE;

	return 0;
}

static struct genl_family airoha_xdsl_nl_family;

static int airoha_xdsl_nl_get_status(struct sk_buff *skb, struct genl_info *info)
{
	struct airoha_xdsl_nl_status st = {};
	struct sk_buff *msg;
	void *hdr;

	mutex_lock(&airoha_xdsl_nl_lock);
	if (!nl_ops || !nl_ops->get_status) {
		mutex_unlock(&airoha_xdsl_nl_lock);
		return -ENODEV;
	}
	nl_ops->get_status(nl_priv, &st);
	mutex_unlock(&airoha_xdsl_nl_lock);

	msg = genlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &airoha_xdsl_nl_family, 0,
			  AIROHA_XDSL_CMD_GET_STATUS);
	if (!hdr) {
		nlmsg_free(msg);
		return -EMSGSIZE;
	}

	if (airoha_xdsl_nl_fill_status(msg, &st)) {
		genlmsg_cancel(msg, hdr);
		nlmsg_free(msg);
		return -EMSGSIZE;
	}

	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
}

static int airoha_xdsl_nl_set_config(struct sk_buff *skb, struct genl_info *info)
{
	bool has_tc = false, has_dsl = false, has_annex = false;
	u8 tc_mode = 0, dsl_mode = 0, annex = 0;
	int ret;

	if (info->attrs[AIROHA_XDSL_ATTR_TC_MODE]) {
		has_tc = true;
		tc_mode = nla_get_u8(info->attrs[AIROHA_XDSL_ATTR_TC_MODE]);
	}
	if (info->attrs[AIROHA_XDSL_ATTR_DSL_MODE]) {
		has_dsl = true;
		dsl_mode = nla_get_u8(info->attrs[AIROHA_XDSL_ATTR_DSL_MODE]);
	}
	if (info->attrs[AIROHA_XDSL_ATTR_ANNEX]) {
		has_annex = true;
		annex = nla_get_u8(info->attrs[AIROHA_XDSL_ATTR_ANNEX]);
	}

	mutex_lock(&airoha_xdsl_nl_lock);
	if (!nl_ops || !nl_ops->set_config) {
		mutex_unlock(&airoha_xdsl_nl_lock);
		return -ENODEV;
	}
	ret = nl_ops->set_config(nl_priv, has_tc, tc_mode,
				 has_dsl, dsl_mode, has_annex, annex);
	mutex_unlock(&airoha_xdsl_nl_lock);

	if (!ret)
		airoha_xdsl_nl_notify_state();

	return ret;
}

static const struct genl_small_ops airoha_xdsl_nl_ops[] = {
	{
		.cmd = AIROHA_XDSL_CMD_GET_STATUS,
		.doit = airoha_xdsl_nl_get_status,
	},
	{
		.cmd = AIROHA_XDSL_CMD_SET_CONFIG,
		.doit = airoha_xdsl_nl_set_config,
		.flags = GENL_ADMIN_PERM,
	},
};

static const struct genl_multicast_group airoha_xdsl_nl_mcgrps[] = {
	{ .name = AIROHA_XDSL_MCGRP_EVENTS },
};

static struct genl_family airoha_xdsl_nl_family = {
	.name = AIROHA_XDSL_GENL_NAME,
	.version = AIROHA_XDSL_GENL_VERSION,
	.maxattr = AIROHA_XDSL_ATTR_MAX,
	.policy = airoha_xdsl_nl_policy,
	.module = THIS_MODULE,
	.small_ops = airoha_xdsl_nl_ops,
	.n_small_ops = ARRAY_SIZE(airoha_xdsl_nl_ops),
	.mcgrps = airoha_xdsl_nl_mcgrps,
	.n_mcgrps = ARRAY_SIZE(airoha_xdsl_nl_mcgrps),
};

int airoha_xdsl_nl_register(const struct airoha_xdsl_nl_ops *ops, void *priv)
{
	int ret;

	mutex_lock(&airoha_xdsl_nl_lock);
	if (nl_registered) {
		mutex_unlock(&airoha_xdsl_nl_lock);
		return -EBUSY;
	}
	nl_ops = ops;
	nl_priv = priv;
	ret = genl_register_family(&airoha_xdsl_nl_family);
	if (!ret)
		nl_registered = true;
	else {
		nl_ops = NULL;
		nl_priv = NULL;
	}
	mutex_unlock(&airoha_xdsl_nl_lock);

	return ret;
}

void airoha_xdsl_nl_unregister(void)
{
	mutex_lock(&airoha_xdsl_nl_lock);
	if (nl_registered) {
		genl_unregister_family(&airoha_xdsl_nl_family);
		nl_registered = false;
	}
	nl_ops = NULL;
	nl_priv = NULL;
	mutex_unlock(&airoha_xdsl_nl_lock);
}

void airoha_xdsl_nl_notify_state(void)
{
	struct airoha_xdsl_nl_status st = {};
	struct sk_buff *msg;
	void *hdr;

	mutex_lock(&airoha_xdsl_nl_lock);
	if (!nl_registered || !nl_ops || !nl_ops->get_status) {
		mutex_unlock(&airoha_xdsl_nl_lock);
		return;
	}
	nl_ops->get_status(nl_priv, &st);
	mutex_unlock(&airoha_xdsl_nl_lock);

	msg = genlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!msg)
		return;

	hdr = genlmsg_put(msg, 0, 0, &airoha_xdsl_nl_family, 0,
			  AIROHA_XDSL_CMD_EVENT_STATE);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}

	if (airoha_xdsl_nl_fill_status(msg, &st)) {
		genlmsg_cancel(msg, hdr);
		nlmsg_free(msg);
		return;
	}

	genlmsg_end(msg, hdr);
	genlmsg_multicast(&airoha_xdsl_nl_family, msg, 0, 0, GFP_KERNEL);
}

enum airoha_xdsl_afe {
	AIROHA_XDSL_AFE_A60928,
	AIROHA_XDSL_AFE_A10627,
};

struct airoha_xdsl_soc_data {
	enum airoha_xdsl_afe afe;
	const struct airoha_xdsl_afe_ops *afe_ops;
};

enum airoha_xdsl_req_mode {
	AIROHA_XDSL_REQ_VDSL2 = 0,
	AIROHA_XDSL_REQ_ADSL2PLUS,
	AIROHA_XDSL_REQ_ADSL2,
	AIROHA_XDSL_REQ_ADSL1,
};

struct airoha_xdsl {
	struct device *dev;
	void *devres_group;
	struct airoha_xdsl_soc_data *soc;
	void __iomem *dmt_base;
	void __iomem *ptm_base;
	void __iomem *sar_base;
	struct regmap *scu;
	struct reset_control *dmt_reset;
	struct reset_control *ptm_reset;
	struct net_device *gdm_dev;
	struct airoha_xdsl_hw hw;
	struct airoha_xdsl_rts rts;
	struct airoha_xdsl_ghs ghs;
	struct airoha_xdsl_vdsl2 vdsl2;
	struct airoha_xdsl_adsl adsl;
	atomic_t pending_sym_cnt;
	atomic_t irq_cnt;
	atomic_t irq_spurious;
	enum airoha_xdsl_tc_mode tc_mode;
	enum airoha_xdsl_req_mode req_mode;
	enum airoha_xdsl_annex annex;
	time64_t link_up_time;
	bool train_configured;
	bool showtime_notified;
	/* Serializes hardware state changes from netdev open/close and remove. */
	struct mutex state_lock;
	atomic64_t irq_count[AIROHA_XDSL_NUM_DMT_IRQS];
	u32 dmt_version;
	int dmt_irq;
	int gasp_irq;
	bool irq_enabled;
	bool running;
	bool registered;
};

static void airoha_xdsl_publish_link(struct airoha_xdsl *priv, bool link,
				     u64 downstream, u64 upstream);

static void airoha_xdsl_rts_link_notify(void *data, bool up,
					u32 ds_kbps, u32 us_kbps)
{
	struct airoha_xdsl *priv = data;

	if (up) {
		airoha_xdsl_tc_set_mode(priv->scu, priv->dmt_base,
					priv->tc_mode);
		if (priv->tc_mode == AIROHA_XDSL_TC_PTM) {
			airoha_xdsl_ptm_set_enable(priv->ptm_base, true);
			if (priv->sar_base)
				airoha_xdsl_atm_set_enable(priv->sar_base,
							   false);
		} else {
			airoha_xdsl_ptm_set_enable(priv->ptm_base, false);
			if (priv->sar_base)
				airoha_xdsl_atm_set_enable(priv->sar_base,
							   true);
		}
		priv->link_up_time = ktime_get_boottime_seconds();
		airoha_xdsl_publish_link(priv, true, (u64)ds_kbps * 1000ULL,
					 (u64)us_kbps * 1000ULL);
	} else {
		airoha_xdsl_ptm_set_enable(priv->ptm_base, false);
		if (priv->sar_base)
			airoha_xdsl_atm_set_enable(priv->sar_base, false);
		airoha_xdsl_publish_link(priv, false, 0, 0);
	}
	airoha_xdsl_nl_notify_state();
}

static irqreturn_t airoha_xdsl_irq_thread(int irq, void *data)
{
	struct airoha_xdsl *priv = data;
	u32 sym_cnt = atomic_read(&priv->pending_sym_cnt);
	bool is_vdsl;

	if (!priv->running)
		return IRQ_HANDLED;

	airoha_xdsl_rts_symbol_tick(&priv->rts, sym_cnt);

	if (!priv->ghs.handshake_done) {
		airoha_xdsl_ghs_step(&priv->ghs);
		return IRQ_HANDLED;
	}

	is_vdsl = priv->req_mode == AIROHA_XDSL_REQ_VDSL2 ||
		  priv->ghs.neg_mode == AIROHA_XDSL_GHS_NEG_VDSL2;

	if (!priv->train_configured) {
		if (is_vdsl) {
			airoha_xdsl_vdsl2_configure_profile(&priv->vdsl2,
							    AIROHA_VDSL2_PROFILE_17A,
							    AIROHA_XDSL_ANNEX_A);
		} else {
			enum airoha_xdsl_adsl_std std =
				AIROHA_XDSL_ADSL_G992_5_ADSL2PLUS;

			if (priv->req_mode == AIROHA_XDSL_REQ_ADSL2)
				std = AIROHA_XDSL_ADSL_G992_3_ADSL2;
			else if (priv->req_mode == AIROHA_XDSL_REQ_ADSL1)
				std = AIROHA_XDSL_ADSL_G992_1_ADSL1;

			airoha_xdsl_adsl_init(&priv->adsl, &priv->hw, std,
					      AIROHA_XDSL_ANNEX_A,
					      priv->tc_mode == AIROHA_XDSL_TC_PTM);
			airoha_xdsl_adsl_configure(&priv->adsl);
		}
		priv->train_configured = true;
	}

	if (is_vdsl) {
		airoha_xdsl_vdsl2_step(&priv->vdsl2, sym_cnt);
		if (priv->vdsl2.showtime && !priv->showtime_notified) {
			priv->rts.ds_rate_kbps = priv->vdsl2.ds_rate_kbps;
			priv->rts.us_rate_kbps = priv->vdsl2.us_rate_kbps;
			priv->rts.link_up = true;
			priv->showtime_notified = true;
			airoha_xdsl_rts_link_notify(priv, true,
						    priv->vdsl2.ds_rate_kbps,
						    priv->vdsl2.us_rate_kbps);
		}
	} else {
		airoha_xdsl_adsl_step(&priv->adsl);
		if (priv->adsl.showtime && !priv->showtime_notified) {
			priv->rts.ds_rate_kbps = priv->adsl.ds_rate_kbps;
			priv->rts.us_rate_kbps = priv->adsl.us_rate_kbps;
			priv->rts.link_up = true;
			priv->showtime_notified = true;
			airoha_xdsl_rts_link_notify(priv, true,
						    priv->adsl.ds_rate_kbps,
						    priv->adsl.us_rate_kbps);
		}
	}

	return IRQ_HANDLED;
}

static void airoha_xdsl_dmt_mask_all(struct airoha_xdsl *priv)
{
	writeb(DMT_INT_MASKED, priv->dmt_base + DMT_INT_MASK0);
	writeb(DMT_INT_MASKED, priv->dmt_base + DMT_INT_MASK1);
	writeb(DMT_INT_MASKED, priv->dmt_base + DMT_INT_MASK2);
	writeb(DMT_INT_MASKED, priv->dmt_base + DMT_INT_MASK3);
	writeb(DMT_INT_MASKED, priv->dmt_base + DMT_INT_MASK4);
}

static void airoha_xdsl_publish_link(struct airoha_xdsl *priv, bool link,
				     u64 downstream, u64 upstream)
{
	struct airoha_xdsl_link_state state = {
		.valid = true,
		.link = link,
		.speed = link ? div_u64(downstream, 1000000) : SPEED_UNKNOWN,
		.duplex = link ? DUPLEX_FULL : DUPLEX_UNKNOWN,
		.autoneg = AUTONEG_DISABLE,
		.port = PORT_OTHER,
		.rx_line_rate_bps = downstream,
		.tx_line_rate_bps = upstream,
	};

	airoha_eth_xdsl_update_link(priv->gdm_dev, &state);
}

static int airoha_xdsl_reset_deassert(struct reset_control *reset)
{
	int ret;

	ret = reset_control_assert(reset);
	if (ret)
		return ret;

	msleep(20);
	ret = reset_control_deassert(reset);
	if (ret)
		return ret;

	msleep(20);
	return 0;
}

static int airoha_xdsl_hw_start(struct airoha_xdsl *priv)
{
	int ret;

	mutex_lock(&priv->state_lock);
	if (priv->running) {
		ret = 0;
		goto out_unlock;
	}

	ret = regmap_update_bits(priv->scu, SCU_WAN_CONF,
				 SCU_WAN_MODE_MASK, SCU_WAN_MODE_PTM);
	if (ret)
		goto out_unlock;

	ret = airoha_xdsl_reset_deassert(priv->dmt_reset);
	if (ret)
		goto out_unlock;

	ret = airoha_xdsl_dmt_bank_set(&priv->hw);
	if (ret)
		goto err_assert_dmt;

	airoha_xdsl_dmt_mask_all(priv);
	/* DMT_INT_STATUS0 is read-to-clear. */
	readl(priv->dmt_base + DMT_INT_STATUS0);
	priv->dmt_version = readl(priv->dmt_base + DMT_VERSION);

	if (priv->soc->afe_ops && priv->soc->afe_ops->init) {
		ret = priv->soc->afe_ops->init(&priv->hw);
		if (ret)
			goto err_assert_dmt;
	}

	if (priv->soc->afe_ops && priv->soc->afe_ops->set_dsl_mode) {
		ret = priv->soc->afe_ops->set_dsl_mode(&priv->hw,
						       AIROHA_XDSL_MODE_VDSL2);
		if (ret)
			goto err_assert_dmt;
	}

	ret = airoha_xdsl_dmt_hw_init(&priv->hw, AIROHA_XDSL_MODE_VDSL2,
				      AIROHA_XDSL_ANNEX_A);
	if (ret)
		goto err_assert_dmt;

	ret = airoha_xdsl_dmt_ghs_hw_reset(&priv->hw, 16);
	if (ret)
		goto err_assert_dmt;

	{
		u32 sym0 = readl(priv->dmt_base + 0x0c34);
		u32 sym1;

		msleep(50);
		sym1 = readl(priv->dmt_base + 0x0c34);

		dev_info(priv->dev,
			 "DMT diag: mask0..4=%#x/%#x/%#x/%#x/%#x 0x0507=%#x 0x0c0b=%#x sym0=%#x sym1=%#x\n",
			 readb(priv->dmt_base + DMT_INT_MASK0),
			 readb(priv->dmt_base + DMT_INT_MASK1),
			 readb(priv->dmt_base + DMT_INT_MASK2),
			 readb(priv->dmt_base + DMT_INT_MASK3),
			 readb(priv->dmt_base + DMT_INT_MASK4),
			 readb(priv->dmt_base + 0x0507),
			 readb(priv->dmt_base + 0x0c0b),
			 sym0, sym1);
	}

	ret = airoha_xdsl_reset_deassert(priv->ptm_reset);
	if (ret)
		goto err_assert_dmt;

	airoha_xdsl_ptm_init(priv->ptm_base);
	if (priv->sar_base)
		airoha_xdsl_atm_init(priv->sar_base);

	ret = airoha_xdsl_tc_set_mode(priv->scu, priv->dmt_base, priv->tc_mode);
	if (ret)
		goto err_assert_dmt;

	priv->train_configured = false;
	priv->showtime_notified = false;
	airoha_xdsl_vdsl2_reset(&priv->vdsl2);
	airoha_xdsl_adsl_reset(&priv->adsl);
	airoha_xdsl_rts_start(&priv->rts, AIROHA_XDSL_MODE_VDSL2,
			      priv->annex,
			      priv->tc_mode == AIROHA_XDSL_TC_PTM ?
			      AIROHA_XDSL_RTS_TC_PTM : AIROHA_XDSL_RTS_TC_ATM);
	airoha_xdsl_ghs_start_probe(&priv->ghs);

	WRITE_ONCE(priv->running, true);
	wmb();
	airoha_xdsl_dmt_irq_ack(&priv->hw);
	if (!priv->irq_enabled) {
		enable_irq(priv->dmt_irq);
		priv->irq_enabled = true;
	}

	/* Unmask DMT IRQs for line-engine / G.hs bring-up. */
	{
		struct airoha_xdsl_hw hw = {
			.dev = priv->dev,
			.dmt_base = priv->dmt_base,
			.scu = priv->scu,
			.dmt_reset = priv->dmt_reset,
		};

		airoha_xdsl_dmt_unmask_all(&hw);
	}
	priv->running = true;
	airoha_xdsl_publish_link(priv, false, 0, 0);

	dev_info(priv->dev,
		 "DMT Version %u.%u.%u.%u, PTM frontend started; waiting for a line engine\n",
		 VERSION_DECODE(priv->dmt_version));
	mutex_unlock(&priv->state_lock);
	airoha_xdsl_nl_notify_state();
	return 0;

err_assert_dmt:
	reset_control_assert(priv->dmt_reset);
out_unlock:
	mutex_unlock(&priv->state_lock);
	return ret;
}

static void airoha_xdsl_hw_stop(struct airoha_xdsl *priv)
{
	bool need_disable;

	mutex_lock(&priv->state_lock);
	if (!priv->running)
		goto out_unlock;

	WRITE_ONCE(priv->running, false);
	airoha_xdsl_dmt_mask_all(priv);
	need_disable = priv->irq_enabled;
	priv->irq_enabled = false;
	mutex_unlock(&priv->state_lock);

	if (need_disable)
		disable_irq(priv->dmt_irq);

	mutex_lock(&priv->state_lock);
	airoha_xdsl_rts_stop(&priv->rts);
	airoha_xdsl_ghs_reset(&priv->ghs);
	airoha_xdsl_vdsl2_reset(&priv->vdsl2);
	airoha_xdsl_adsl_reset(&priv->adsl);
	priv->train_configured = false;
	priv->showtime_notified = false;
	airoha_xdsl_publish_link(priv, false, 0, 0);
	airoha_xdsl_ptm_set_enable(priv->ptm_base, false);
	if (priv->sar_base)
		airoha_xdsl_atm_set_enable(priv->sar_base, false);
	reset_control_assert(priv->ptm_reset);
	reset_control_assert(priv->dmt_reset);

out_unlock:
	mutex_unlock(&priv->state_lock);
	airoha_xdsl_nl_notify_state();
}

static int airoha_xdsl_netdev_start(void *data)
{
	return airoha_xdsl_hw_start(data);
}

static void airoha_xdsl_netdev_stop(void *data)
{
	airoha_xdsl_hw_stop(data);
}

static const struct airoha_xdsl_link_ops airoha_xdsl_link_ops = {
	.start = airoha_xdsl_netdev_start,
	.stop = airoha_xdsl_netdev_stop,
};

static irqreturn_t airoha_xdsl_irq(int irq, void *data)
{
	struct airoha_xdsl *priv = data;
	u32 status, unknown;
	int i;

	if (!priv->running)
		return IRQ_NONE;

	status = airoha_xdsl_dmt_irq_ack(&priv->hw);
	if (!status) {
		atomic_inc(&priv->irq_spurious);
		return IRQ_NONE;
	}

	for (i = 0; i < AIROHA_XDSL_NUM_DMT_IRQS; i++)
		if (status & BIT(i))
			atomic64_inc(&priv->irq_count[i]);

	if (status & DMT_INT_SYMBOL_IRQ) {
		u16 sym_cnt = 0, sf_cnt = 0;

		airoha_xdsl_dmt_get_rx_symbol_cnt(&priv->hw, &sym_cnt,
						  &sf_cnt);
		atomic_inc(&priv->irq_cnt);
		atomic_set(&priv->pending_sym_cnt, sym_cnt & 0x1ff);
		return IRQ_WAKE_THREAD;
	}

	if (status & DMT_INT_DYING_GASP) {
		dev_warn_ratelimited(priv->dev, "DMT dying gasp IRQ\n");
		airoha_xdsl_dmt_mask_all(priv);
	}

	unknown = status & ~(DMT_INT_SYMBOL_IRQ | DMT_INT_DYING_GASP);
	if (unknown) {
		airoha_xdsl_dmt_mask_all(priv);
		dev_dbg_ratelimited(priv->dev,
				    "masked unsupported DMT IRQ status %#x\n",
				    unknown);
	}

	return IRQ_HANDLED;
}

static int airoha_xdsl_map_resource(struct platform_device *pdev,
				    const char *name, resource_size_t start,
				    resource_size_t min_size, void __iomem **base)
{
	struct device *dev = &pdev->dev;
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res)
		return dev_err_probe(dev, -EINVAL, "missing %s resource\n", name);
	if (res->start != start)
		return dev_err_probe(dev, -EINVAL,
				     "unexpected %s base %pa\n", name, &res->start);
	if (resource_size(res) < min_size)
		return dev_err_probe(dev, -EINVAL,
				     "%s resource is too small\n", name);

	*base = devm_ioremap_resource(dev, res);
	return PTR_ERR_OR_ZERO(*base);
}

static ssize_t tc_mode_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct airoha_eth *eth = dev_get_drvdata(dev);
	struct airoha_xdsl *priv = eth ? eth->xdsl : NULL;

	if (!priv)
		return -ENODEV;

	return sysfs_emit(buf, "%s\n",
			  priv->tc_mode == AIROHA_XDSL_TC_PTM ? "ptm" : "atm");
}

static ssize_t tc_mode_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct airoha_eth *eth = dev_get_drvdata(dev);
	struct airoha_xdsl *priv = eth ? eth->xdsl : NULL;
	enum airoha_xdsl_tc_mode mode;

	if (!priv)
		return -ENODEV;

	if (sysfs_streq(buf, "ptm"))
		mode = AIROHA_XDSL_TC_PTM;
	else if (sysfs_streq(buf, "atm"))
		mode = AIROHA_XDSL_TC_ATM;
	else
		return -EINVAL;

	mutex_lock(&priv->state_lock);
	priv->tc_mode = mode;
	if (priv->running)
		airoha_xdsl_tc_set_mode(priv->scu, priv->dmt_base, mode);
	mutex_unlock(&priv->state_lock);

	return count;
}
static DEVICE_ATTR_RW(tc_mode);

static ssize_t dsl_mode_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct airoha_eth *eth = dev_get_drvdata(dev);
	struct airoha_xdsl *priv = eth ? eth->xdsl : NULL;
	const char *str = "vdsl2";

	if (!priv)
		return -ENODEV;

	switch (priv->req_mode) {
	case AIROHA_XDSL_REQ_ADSL2PLUS:
		str = "adsl2plus";
		break;
	case AIROHA_XDSL_REQ_ADSL2:
		str = "adsl2";
		break;
	case AIROHA_XDSL_REQ_ADSL1:
		str = "adsl1";
		break;
	case AIROHA_XDSL_REQ_VDSL2:
	default:
		str = "vdsl2";
		break;
	}

	return sysfs_emit(buf, "%s\n", str);
}

static ssize_t dsl_mode_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct airoha_eth *eth = dev_get_drvdata(dev);
	struct airoha_xdsl *priv = eth ? eth->xdsl : NULL;
	enum airoha_xdsl_req_mode mode;

	if (!priv)
		return -ENODEV;

	if (sysfs_streq(buf, "vdsl2"))
		mode = AIROHA_XDSL_REQ_VDSL2;
	else if (sysfs_streq(buf, "adsl2plus"))
		mode = AIROHA_XDSL_REQ_ADSL2PLUS;
	else if (sysfs_streq(buf, "adsl2"))
		mode = AIROHA_XDSL_REQ_ADSL2;
	else if (sysfs_streq(buf, "adsl1"))
		mode = AIROHA_XDSL_REQ_ADSL1;
	else
		return -EINVAL;

	mutex_lock(&priv->state_lock);
	priv->req_mode = mode;
	mutex_unlock(&priv->state_lock);

	return count;
}
static DEVICE_ATTR_RW(dsl_mode);

static ssize_t annex_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct airoha_eth *eth = dev_get_drvdata(dev);
	struct airoha_xdsl *priv = eth ? eth->xdsl : NULL;

	if (!priv)
		return -ENODEV;

	return sysfs_emit(buf, "%s\n",
			  priv->annex == AIROHA_XDSL_ANNEX_B ? "b" : "a");
}

static ssize_t annex_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct airoha_eth *eth = dev_get_drvdata(dev);
	struct airoha_xdsl *priv = eth ? eth->xdsl : NULL;
	enum airoha_xdsl_annex annex;

	if (!priv)
		return -ENODEV;

	if (sysfs_streq(buf, "a"))
		annex = AIROHA_XDSL_ANNEX_A;
	else if (sysfs_streq(buf, "b"))
		annex = AIROHA_XDSL_ANNEX_B;
	else
		return -EINVAL;

	mutex_lock(&priv->state_lock);
	priv->annex = annex;
	mutex_unlock(&priv->state_lock);

	return count;
}
static DEVICE_ATTR_RW(annex);

static ssize_t dsl_status_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct airoha_eth *eth = dev_get_drvdata(dev);
	struct airoha_xdsl *priv = eth ? eth->xdsl : NULL;
	struct airoha_xdsl_ptm_stats ptm_stats = {};
	struct airoha_xdsl_atm_stats atm_stats = {};

	u32 rx_afe_max = 0, uptime_s = 0;

	if (!priv)
		return -ENODEV;

	mutex_lock(&priv->state_lock);
	if (priv->running) {
		rx_afe_max = readl(priv->dmt_base + 0x0808) & 0xffff;
		if (priv->ptm_base)
			airoha_xdsl_ptm_read_stats(priv->ptm_base, &ptm_stats);
		if (priv->sar_base)
			airoha_xdsl_atm_read_stats(priv->sar_base, &atm_stats);
	}
	if (priv->rts.link_up && priv->link_up_time)
		uptime_s = (u32)(ktime_get_boottime_seconds() -
				 priv->link_up_time);
	mutex_unlock(&priv->state_lock);

	return sysfs_emit(buf,
			  "running=%d tc=%s rts_state=%d ghs_state=%d vdsl2_state=%d adsl_state=%d mode=%d annex=%d irq_cnt=%d irq_spurious=%d sym_cnt=%u rx_afe_max=%u link=%d ds_kbps=%u us_kbps=%u ptm_tx0=%u ptm_rx0=%u atm_tx_cc=%u atm_rx_cc=%u version=%u.%u.%u.%u uptime_s=%u ds_attndr_kbps=%u us_attndr_kbps=%u ds_snr_x10=%d us_snr_x10=%d ds_attn_x10=%d us_attn_x10=%d ptm_crc_err=%u atm_mis_rx=%u\n",
			  priv->running,
			  priv->tc_mode == AIROHA_XDSL_TC_PTM ? "ptm" : "atm",
			  priv->rts.state, priv->ghs.state,
			  priv->vdsl2.state, priv->adsl.state,
			  priv->rts.mode,
			  priv->rts.annex, atomic_read(&priv->irq_cnt),
			  atomic_read(&priv->irq_spurious),
			  priv->rts.sym_cnt, rx_afe_max, priv->rts.link_up,
			  priv->rts.ds_rate_kbps, priv->rts.us_rate_kbps,
			  ptm_stats.tx_pkts[0], ptm_stats.rx_pkts[0],
			  atm_stats.tx_cc_pkts, atm_stats.rx_cc_pkts,
			  VERSION_DECODE(priv->dmt_version), uptime_s,
			  0U, 0U, 0, 0, 0, 0,
			  ptm_stats.rx_crc_err[0], atm_stats.rx_mis_pkts);
}
static DEVICE_ATTR_RO(dsl_status);

static struct attribute *airoha_xdsl_attrs[] = {
	&dev_attr_tc_mode.attr,
	&dev_attr_dsl_mode.attr,
	&dev_attr_annex.attr,
	&dev_attr_dsl_status.attr,
	NULL,
};

static const struct attribute_group airoha_xdsl_attr_group = {
	.attrs = airoha_xdsl_attrs,
};

static void airoha_xdsl_get_nl_status(void *data,
				      struct airoha_xdsl_nl_status *st)
{
	struct airoha_xdsl *priv = data;
	struct airoha_xdsl_ptm_stats ptm_stats = {};
	struct airoha_xdsl_atm_stats atm_stats = {};

	mutex_lock(&priv->state_lock);
	if (priv->running) {
		if (priv->ptm_base)
			airoha_xdsl_ptm_read_stats(priv->ptm_base, &ptm_stats);
		if (priv->sar_base)
			airoha_xdsl_atm_read_stats(priv->sar_base, &atm_stats);
		st->rx_afe_max = readl(priv->dmt_base + 0x0808) & 0xffff;
	}

	st->running = priv->running;
	st->tc_mode = priv->tc_mode;
	st->dsl_mode = priv->rts.mode;
	st->annex = priv->annex;
	st->rts_state = priv->rts.state;
	st->ghs_state = priv->ghs.state;
	st->vdsl2_state = priv->vdsl2.state;
	st->adsl_state = priv->adsl.state;
	st->link = priv->rts.link_up;
	if (priv->rts.link_up && priv->link_up_time)
		st->uptime_s = (u32)(ktime_get_boottime_seconds() -
				     priv->link_up_time);
	st->irq_cnt = atomic_read(&priv->irq_cnt);
	st->irq_spurious = atomic_read(&priv->irq_spurious);
	st->sym_cnt = priv->rts.sym_cnt;
	st->ds_kbps = priv->rts.ds_rate_kbps;
	st->us_kbps = priv->rts.us_rate_kbps;
	st->ptm_tx0 = ptm_stats.tx_pkts[0];
	st->ptm_rx0 = ptm_stats.rx_pkts[0];
	st->ptm_crc_err = ptm_stats.rx_crc_err[0];
	st->atm_tx_cc = atm_stats.tx_cc_pkts;
	st->atm_rx_cc = atm_stats.rx_cc_pkts;
	st->atm_mis_rx = atm_stats.rx_mis_pkts;
	snprintf(st->version, sizeof(st->version), "%u.%u.%u.%u",
		 VERSION_DECODE(priv->dmt_version));
	snprintf(st->chipset, sizeof(st->chipset), "%s",
		 priv->soc->afe == AIROHA_XDSL_AFE_A60928 ?
		 "Airoha EN751221 (AFE A60928/EN7556)" :
		 "Airoha EN751627 (AFE A10627/EN7556)");
	mutex_unlock(&priv->state_lock);
}

static int airoha_xdsl_set_nl_config(void *data, bool has_tc, u8 tc_mode,
				     bool has_dsl, u8 dsl_mode,
				     bool has_annex, u8 annex)
{
	struct airoha_xdsl *priv = data;

	if (has_tc && tc_mode != AIROHA_XDSL_TC_ATM &&
	    tc_mode != AIROHA_XDSL_TC_PTM)
		return -EINVAL;
	if (has_annex && annex != AIROHA_XDSL_ANNEX_A &&
	    annex != AIROHA_XDSL_ANNEX_B)
		return -EINVAL;

	mutex_lock(&priv->state_lock);
	if (has_tc) {
		priv->tc_mode = tc_mode;
		if (priv->running)
			airoha_xdsl_tc_set_mode(priv->scu, priv->dmt_base,
						tc_mode);
	}
	if (has_dsl) {
		if (dsl_mode == AIROHA_XDSL_MODE_VDSL2)
			priv->req_mode = AIROHA_XDSL_REQ_VDSL2;
		else
			priv->req_mode = AIROHA_XDSL_REQ_ADSL2PLUS;
	}
	if (has_annex)
		priv->annex = annex;
	mutex_unlock(&priv->state_lock);

	return 0;
}

static const struct airoha_xdsl_nl_ops airoha_xdsl_nl_cb = {
	.get_status = airoha_xdsl_get_nl_status,
	.set_config = airoha_xdsl_set_nl_config,
};

int airoha_xdsl_add_hw(struct airoha_eth *eth, struct device_node *np,
		       struct net_device *netdev)
{
	struct platform_device *pdev = to_platform_device(eth->dev);
	struct device *dev = eth->dev;
	struct airoha_xdsl_soc_data *soc;
	struct airoha_xdsl *priv;
	void __iomem *xmac_base;
	void *group;
	int ret;

	group = devres_open_group(dev, NULL, GFP_KERNEL);
	if (!group)
		return -ENOMEM;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv) {
		ret = -ENOMEM;
		goto err_release;
	}

	soc = devm_kzalloc(dev, sizeof(*soc), GFP_KERNEL);
	if (!soc) {
		ret = -ENOMEM;
		goto err_release;
	}

	if (airoha_is(eth, 751221)) {
		soc->afe = AIROHA_XDSL_AFE_A60928;
		soc->afe_ops = &airoha_xdsl_afe_a60928_ops;
	} else if (airoha_is(eth, 751627)) {
		soc->afe = AIROHA_XDSL_AFE_A10627;
		soc->afe_ops = &airoha_xdsl_afe_a10627_ops;
	} else
		return dev_err_probe(dev, -ENODEV,
				     "unsupported xDSL SoC\n");

	priv->dev = dev;
	priv->devres_group = group;
	priv->soc = soc;
	priv->gdm_dev = netdev;
	priv->tc_mode = AIROHA_XDSL_TC_PTM;
	mutex_init(&priv->state_lock);

	ret = airoha_xdsl_map_resource(pdev, "dmt",
				       AIROHA_XDSL_DMT_PHYS_BASE,
				       AIROHA_XDSL_DMT_MIN_SIZE,
				       &priv->dmt_base);
	if (ret)
		goto err_release;

	if (platform_get_resource_byname(pdev, IORESOURCE_MEM, "ptm")) {
		ret = airoha_xdsl_map_resource(pdev, "ptm",
					       AIROHA_XDSL_PTM_PHYS_BASE,
					       AIROHA_XDSL_PTM_MIN_SIZE,
					       &priv->ptm_base);
		if (ret)
			goto err_release;
	} else {
		xmac_base = devm_platform_ioremap_resource_byname(pdev, "xmac");
		if (IS_ERR(xmac_base)) {
			ret = PTR_ERR(xmac_base);
			goto err_release;
		}
		priv->ptm_base = xmac_base + 0x2000;
		priv->sar_base = xmac_base;
	}

	priv->scu = syscon_regmap_lookup_by_phandle_optional(dev->of_node,
							     "airoha,scu");
	if (!priv->scu)
		priv->scu = syscon_regmap_lookup_by_phandle(np, "airoha,scu");
	if (IS_ERR(priv->scu)) {
		ret = dev_err_probe(dev, PTR_ERR(priv->scu),
				    "failed to get SCU regmap\n");
		goto err_release;
	}

	priv->hw.dev = dev;
	priv->hw.dmt_base = priv->dmt_base;
	priv->hw.scu = priv->scu;
	priv->hw.dmt_reset = priv->dmt_reset;
	airoha_xdsl_rts_init(&priv->rts, &priv->hw,
			     airoha_xdsl_rts_link_notify, priv);
	airoha_xdsl_ghs_init(&priv->ghs, &priv->hw, AIROHA_XDSL_ANNEX_A, true);
	airoha_xdsl_vdsl2_init(&priv->vdsl2, &priv->hw);
	airoha_xdsl_adsl_init(&priv->adsl, &priv->hw,
			      AIROHA_XDSL_ADSL_G992_5_ADSL2PLUS,
			      AIROHA_XDSL_ANNEX_A, true);

	if (!priv->sar_base && platform_get_resource_byname(pdev, IORESOURCE_MEM, "sar")) {
		ret = airoha_xdsl_map_resource(pdev, "sar",
					       AIROHA_XDSL_ATM_PHYS_BASE,
					       AIROHA_XDSL_ATM_MIN_SIZE,
					       &priv->sar_base);
		if (ret)
			dev_warn(dev, "optional SAR resource unavailable: %d\n",
				 ret);
	}

	priv->dmt_irq = platform_get_irq_byname(pdev, "dmt");
	if (priv->dmt_irq < 0) {
		ret = dev_err_probe(dev, priv->dmt_irq,
				    "failed to get DMT interrupt\n");
		goto err_release;
	}

	priv->gasp_irq = platform_get_irq_byname_optional(pdev, "gasp");
	if (priv->gasp_irq <= 0)
		priv->gasp_irq = platform_get_irq_byname_optional(pdev, "dying-gasp");
	if (priv->gasp_irq < 0) {
		ret = dev_err_probe(dev, priv->gasp_irq,
				    "failed to get gasp interrupt\n");
		goto err_release;
	}

	priv->dmt_reset = devm_reset_control_get_exclusive(dev, "dmt");
	if (IS_ERR(priv->dmt_reset)) {
		ret = dev_err_probe(dev, PTR_ERR(priv->dmt_reset),
				    "failed to get DMT reset\n");
		goto err_release;
	}

	priv->ptm_reset = devm_reset_control_get_exclusive(dev, "ptm");
	if (IS_ERR(priv->ptm_reset)) {
		ret = dev_err_probe(dev, PTR_ERR(priv->ptm_reset),
				    "failed to get PTM reset\n");
		goto err_release;
	}

	ret = devm_request_threaded_irq(dev, priv->dmt_irq, airoha_xdsl_irq,
					airoha_xdsl_irq_thread,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					"airoha-xdsl-dmt", priv);
	if (ret) {
		dev_err_probe(dev, ret, "failed to request DMT interrupt\n");
		goto err_release;
	}

	ret = airoha_eth_register_xdsl(priv->gdm_dev, &airoha_xdsl_link_ops,
				       priv);
	if (ret) {
		dev_err_probe(dev, ret,
			      "failed to register GDM2 xDSL frontend\n");
		goto err_release;
	}
	priv->registered = true;
	eth->xdsl = priv;
	ret = devm_device_add_group(dev, &airoha_xdsl_attr_group);
	if (ret)
		dev_warn(dev, "failed to add xDSL sysfs group: %d\n", ret);
	ret = airoha_xdsl_nl_register(&airoha_xdsl_nl_cb, priv);
	if (ret)
		dev_warn(dev, "failed to register xDSL genetlink: %d\n", ret);
	else
		dev_info(dev, "xDSL genl family '%s' registered\n",
			 AIROHA_XDSL_GENL_NAME);
	devres_close_group(dev, group);

	airoha_xdsl_publish_link(priv, false, 0, 0);
	dev_info(dev, "xDSL/PTM frontend, AFE %s, IRQ %d\n",
		priv->soc->afe == AIROHA_XDSL_AFE_A60928 ? "A60928" : "A10627",
		 priv->dmt_irq);
	return 0;

err_release:
	devres_release_group(dev, group);
	return ret;
}

void airoha_xdsl_del_hw(struct airoha_eth *eth)
{
	struct airoha_xdsl *priv = eth->xdsl;
	struct device *dev = eth->dev;
	void *group;

	if (!priv)
		return;

	airoha_xdsl_nl_unregister();
	eth->xdsl = NULL;
	group = priv->devres_group;
	if (priv->registered)
		airoha_eth_unregister_xdsl(priv->gdm_dev,
					   &airoha_xdsl_link_ops, priv);
	airoha_xdsl_hw_stop(priv);
	devres_release_group(dev, group);
}
