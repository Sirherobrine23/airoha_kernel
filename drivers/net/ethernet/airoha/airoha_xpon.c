// SPDX-License-Identifier: GPL-2.0-only
/*
 * Airoha / EcoNet unified single-file xPON MAC driver.
 *
 * Supports GPON (G.984), XG-PON / XGS-PON (G.987 / G.9807.1), EPON (802.3ah),
 * XEPON (802.3av), Dying Gasp, and Time-of-Day (PTP PHC) across EN751221,
 * EN751627, EN7528, EN7580, EN7523, AN7552, AN7581 and AN7583.
 *
 * Registers asynchronously with net/xpon as an independent platform_driver:
 * PHY, BoB/optical and Ethernet (gdm2_pon) companions bind in any order
 * without ever failing or tearing down airoha_eth.
 */

#include <crypto/aes.h>
#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/ptp_clock_kernel.h>
#include <linux/random.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <net/xpon.h>
#include <net/xpon/diag.h>
#include <net/xpon/ploam.h>
#include <net/xpon/ploam_msg.h>

#include "airoha_eth.h"
#include "airoha_xpon.h"

struct airoha_xpon_tod {
	struct airoha_xpon *priv;
	void __iomem *base;
	struct mutex lock;
	spinlock_t irq_lock;
	struct completion load_done;
	struct ptp_clock_info info;
	struct ptp_clock *clock;
	int irq;
	bool pending;
	bool gpon_source;
	bool pps_enabled;
	bool synced;
	bool failed;
	bool dead;
};

enum airoha_epon_phase {
	AIROHA_EPON_WAIT,
	AIROHA_EPON_REQUEST,
	AIROHA_EPON_ACK_PENDING,
	AIROHA_EPON_ACK_SENT,
	AIROHA_EPON_REGISTERED,
};

struct airoha_xpon_llid {
	bool valid;
	bool admin_enabled;
	bool loopback;
	u16 value;
	u8 state;
	u8 mac_addr[ETH_ALEN];
	enum airoha_epon_phase phase;
	unsigned long deadline;
	u8 retry_gates;
};

struct airoha_xpon {
	struct device *dev;
	struct airoha_eth *eth;
	void *devres_group;
	struct xpon_device *xpon;
	struct xpon_mac_desc *desc;

	void __iomem *base;
	void __iomem *gpon_reg;
	void __iomem *xgspon_reg;
	void __iomem *epon_reg;
	struct regmap *scu;
	struct reset_control *mac_reset;

	int mac_irq;
	int dying_gasp_irq;
	atomic_t dying_gasp_irq_disabled;
	struct delayed_work dying_gasp_reenable_work;

	struct mutex lock;
	spinlock_t mbi_lock; /* serializes MBI TX pause with MAC start/stop */
	struct xpon_link_mode mode;
	bool started;
	bool xgs_keys_ready;
	bool xgs_msk_custom;
	bool gpon_tod_synced;
	bool dying_gasp_hw_en;
	u8 xepon_wan_mode;

	/* Cached GPON / XGS-PON state */
	u8 aes_key[16];
	u32 gpon_saved_aes_key[4];
	bool gpon_saved_aes_valid;
	u32 byte_delay;
	u8 bit_delay;
	u32 gpon_eqd;
	u32 gpon_key_sf;
	u16 xgs_onu_id;
	enum xgspon_state xgs_state;
	u32 xgs_eqd;
	u32 xgs_fifo_errors;
	u32 xgs_tx_errors;
	u32 xgs_rx_errors;
	u32 xgs_bwm_errors;
	u32 xgs_o6_prof_vld;
	u32 xgs_o6_cur_kidx;
	u8 xgs_msk[XGSPON_PLOAM_KEY_LEN_AES128];
	u8 xgs_pon_tag[8];
	u8 xgs_uc_key[2][XGSPON_PLOAM_KEY_LEN_AES128];
	bool xgs_uc_key_valid[2];
	u8 xgs_bc_key[2][XGSPON_PLOAM_KEY_LEN_AES128];
	bool xgs_bc_key_valid[2];
	bool xgs_o5;
	bool xgs_from_o6;
	bool gpon_o5;
	bool gpon_from_o6;
	bool aes_key_active;
	DECLARE_BITMAP(encrypted_gems, GPON_MAX_GEM_ID);
	DECLARE_BITMAP(gpon_valid_gems, GPON_MAX_GEM_ID);
	unsigned long *xgs_valid_gems;

	/* GPON PLOAM RX SPSC queue (drained in hard IRQ, processed in WQ) */
	spinlock_t ploam_tx_lock;
	struct gpon_ploam_msg ploam_q[128];
	u16 ploam_head;
	u16 ploam_tail;
	atomic_t gpon_diag_irq;
	atomic_t gpon_err_irq;
	atomic_t gpon_aes_switched;
	atomic_t xgs_reg_sent;
	atomic_t xgs_tx_resync;
	atomic_t xgs_mbi_recover;
	unsigned long xgs_mbi_ovr_window;
	unsigned int xgs_mbi_ovr_count;
	u32 gpon_o5_err_latch;
	unsigned long gpon_diag_next;
	unsigned long gpon_err_next;
	unsigned long gpon_resync_next;
	unsigned long xgs_resync_next;
	struct work_struct gpon_irq_work;
	struct work_struct xgs_irq_work;

	/* GPON periodic BER work */
	struct delayed_work ber_work;
	u32 ber_interval_ms;

	/* EPON / XEPON state */
	spinlock_t epon_lock;
	struct mutex epon_dba_lock;
	struct airoha_xpon_llid llid[XEPON_MAX_LLID];
	unsigned int registered_llids;
	unsigned long epon_retire_mask;
	unsigned long epon_report_mask;
	struct work_struct epon_retire_work;
	struct delayed_work epon_watchdog;
	unsigned long epon_rearm_mask;
	int epon_cmd_llid;
	unsigned long epon_cmd_deadline;
	u8 epon_next_llid;
	bool epon_reset_pending;
	bool epon_holdover_en;
	u32 epon_holdover_ms;
	u16 epon_sync_time;

	/* Optional Time of Day PTP hardware clock */
	struct airoha_xpon_tod *tod;
};

/* ---------------- Register Access Helpers ---------------- */

static inline u32 gpon_rr(struct airoha_xpon *p, u32 reg)
{
	return readl(p->gpon_reg + reg);
}

static inline void gpon_wr(struct airoha_xpon *p, u32 reg, u32 val)
{
	writel(val, p->gpon_reg + reg);
}

static inline void gpon_rmw(struct airoha_xpon *p, u32 reg, u32 mask, u32 val)
{
	u32 cur = gpon_rr(p, reg);

	gpon_wr(p, reg, (cur & ~mask) | (val & mask));
}

static inline u32 xgs_rr(struct airoha_xpon *p, u32 reg)
{
	return readl(p->xgspon_reg + reg);
}

static inline void xgs_wr(struct airoha_xpon *p, u32 reg, u32 val)
{
	writel(val, p->xgspon_reg + reg);
}

/* AN7581/AN7583 expand the IEEE block; logical offsets retain the EN7580
 * layout so the MPCP state machine can be shared without sharing MMIO maps.
 */
static u32 epon_reg_offset(struct airoha_xpon *p, u32 reg)
{
	if (!airoha_is(p->eth, 7581, 7583))
		return reg;
	if (reg >= EPON_LLID0_DSCVRY_STS && reg < EPON_LLID0_DSCVRY_STS + 8 * 4)
		return 0x080 + reg - EPON_LLID0_DSCVRY_STS;
	if (reg >= XEPON_EN7580_LLID8_STS && reg < XEPON_EN7580_LLID8_STS + 24 * 4)
		return 0x0a0 + reg - XEPON_EN7580_LLID8_STS;
	if (reg >= XEPON_EN7580_LLID8_11_CFG && reg < XEPON_EN7580_LLID8_11_CFG + 6 * 4)
		return 0x058 + reg - XEPON_EN7580_LLID8_11_CFG;

	switch (reg) {
	case EPON_LLID0_3_CFG:
		return 0x050;
	case EPON_LLID4_7_CFG:
		return 0x054;
	case EPON_INT_STATUS:
		return 0x010;
	case EPON_INT_EN:
		return 0x014;
	case EPON_DYINGGSP_CFG:
		return 0x2ac;
	case EPON_PENDING_GNT_NUM:
		return 0x100;
	case EPON_LLID_DSCVRY_CTRL:
		return 0x07c;
	case EPON_MAC_ADDR_CFG:
		return 0x104;
	case EPON_MAC_ADDR_VALUE:
		return 0x108;
	case EPON_SECURITY_KEY_CFG:
		return 0x10c;
	case EPON_SECURITY_KEY_DATA:
		return 0x110;
	case EPON_RPT_CFG:
		return 0x124;
	case EPON_RPT_QTHLD_CFG:
		return 0x12c;
	case EPON_LOCAL_TIME:
		return 0x6cc;
	case EPON_TXFETCH_CFG:
		return 0x200;
	case EPON_SYNC_TIME:
		return 0x1c4;
	case EPON_TX_CAL_CNST:
		return 0x204;
	case EPON_LASER_ONOFF_TIME:
		return 0x1c0;
	case EPON_GRD_THRSHLD:
		return 0x1d4;
	case EPON_MPCP_TIMEOUT_INTVL:
		return 0x1d8;
	case EPON_RPT_TIMEOUT_INTVL:
		return 0x1dc;
	case EPON_MAX_FUTURE_GNT:
		return 0x1e0;
	case EPON_MIN_PROC_TIME:
		return 0x1e4;
	case EPON_TRX_ADJUST_TIME1:
		return 0x1e8;
	case EPON_TRX_ADJUST_TIME2:
		return 0x1ec;
	case EPON_TIME_DRFT_STAT:
		return 0x6d0;
	case XEPON_EN7580_TRX_ADJTIME3:
		return 0x1f0;
	case XEPON_EN7580_TRX_ADJTIME4:
		return 0x1f4;
	case XEPON_EN7580_INT_STATUS3:
		return 0x020;
	case XEPON_EN7580_INT_EN3:
		return 0x024;
	case XEPON_EN7580_RPT_CFG2:
		return 0x128;
	default:
		return reg;
	}
}

static inline u32 epon_rr(struct airoha_xpon *p, u32 reg)
{
	return readl(p->epon_reg + epon_reg_offset(p, reg));
}

static inline void epon_wr(struct airoha_xpon *p, u32 reg, u32 val)
{
	writel(val, p->epon_reg + epon_reg_offset(p, reg));
}

static inline bool is_xgs_mode(const struct xpon_link_mode *m)
{
	return m->tech == XPON_TECH_XGSPON || m->tech == XPON_TECH_XGPON ||
	       m->tech == XPON_TECH_NGPON2;
}

static inline bool is_xepon_mode(const struct xpon_link_mode *m)
{
	return m->tech == XPON_TECH_XEPON;
}

static inline unsigned int ieee_llid_count(const struct airoha_xpon *p)
{
	return AIROHA_XGSPON(p->eth) ? XEPON_MAX_LLID : EPON_MAX_LLID;
}

/* ---------------- SCU WAN Mux & MAC Reset ---------------- */

static int airoha_xpon_select_wan(struct airoha_xpon *p,
				  const struct xpon_link_mode *m)
{
	u32 val;

	if (!p->scu)
		return 0;

	switch (m->tech) {
	case XPON_TECH_GPON:
		val = (m->tx_rate_mbps >= 2488) ? XPON_SCU_WAN_MODE_GPON_SYM :
						  XPON_SCU_WAN_MODE_GPON;
		break;
	case XPON_TECH_EPON:
		val = AIROHA_XGSPON(p->eth) ?
			XPON_SCU_WAN_MODE_XEPON_1G_1G : XPON_SCU_WAN_MODE_EPON;
		p->xepon_wan_mode = val;
		break;
	case XPON_TECH_XGPON:
		val = XPON_SCU_WAN_MODE_XGPON;
		break;
	case XPON_TECH_XGSPON:
		val = XPON_SCU_WAN_MODE_XGSPON;
		break;
	case XPON_TECH_XEPON:
		if (m->rx_rate_mbps >= 10000 && m->tx_rate_mbps >= 10000)
			val = XPON_SCU_WAN_MODE_XEPON_10G_10G;
		else if (m->rx_rate_mbps >= 10000)
			val = XPON_SCU_WAN_MODE_XEPON_10G_1G;
		else
			val = XPON_SCU_WAN_MODE_XEPON_1G_1G;
		p->xepon_wan_mode = val;
		break;
	default:
		return -EOPNOTSUPP;
	}

	return regmap_update_bits(p->scu, XPON_SCU_WAN_CONF,
				  XPON_SCU_WAN_MODE_MASK(p->eth),
				  val);
}

static int airoha_xpon_reset_mac(struct airoha_xpon *p)
{
	int ret;

	if (!p->mac_reset)
		return 0;

	ret = reset_control_assert(p->mac_reset);
	if (ret)
		return ret;
	udelay(10);
	ret = reset_control_deassert(p->mac_reset);
	if (ret)
		return ret;
	udelay(10);
	return 0;
}

/* ---------------- GPON 1G MAC Hardware Operations ---------------- */

static int gpon_wait_bits(struct airoha_xpon *p, u32 reg, u32 mask,
			  unsigned int timeout_us)
{
	u32 val;

	return read_poll_timeout_atomic(gpon_rr, val, (val & mask) == mask,
					1, timeout_us, false, p, reg);
}

static int gpon_stop_datapath(struct airoha_xpon *p, bool stop,
			      bool include_del_rx)
{
	bool has_mpi = airoha_is(p->eth, 7528, 7580, 7523, 7552, 7581, 7583);
	bool has_del = include_del_rx &&
		       airoha_is(p->eth, 7523, 7552, 7581, 7583);
	unsigned long flags;
	int ret = 0;

	if (stop) {
		if (has_del)
			gpon_rmw(p, GPON_MBI_MPI_STOP, DEL_RX_STOP,
				 DEL_RX_STOP);
		if (has_mpi) {
			gpon_rmw(p, GPON_MBI_MPI_STOP, MPI_RX_STOP,
				 MPI_RX_STOP);
			ret |= gpon_wait_bits(p, GPON_MBI_MPI_STOP,
					      MPI_RX_STOP_DONE,
					      GPON_CMD_TIMEOUT_US);
		}
		spin_lock_irqsave(&p->mbi_lock, flags);
		gpon_rmw(p, GPON_MBI_MPI_STOP, MBI_RX_STOP, MBI_RX_STOP);
		spin_unlock_irqrestore(&p->mbi_lock, flags);
		ret |= gpon_wait_bits(p, GPON_MBI_MPI_STOP, MBI_RX_STOP_DONE,
				      GPON_CMD_TIMEOUT_US);

		spin_lock_irqsave(&p->mbi_lock, flags);
		gpon_rmw(p, GPON_MBI_MPI_STOP, MBI_TX_STOP, MBI_TX_STOP);
		spin_unlock_irqrestore(&p->mbi_lock, flags);
		ret |= gpon_wait_bits(p, GPON_MBI_MPI_STOP, MBI_TX_STOP_DONE,
				      GPON_CMD_TIMEOUT_US);

		gpon_rmw(p, GPON_MBI_MPI_STOP, DBRU_STOP, DBRU_STOP);
		ret |= gpon_wait_bits(p, GPON_MBI_MPI_STOP, DBRU_STOP_DONE,
				      GPON_CMD_TIMEOUT_US);

		if (has_mpi) {
			gpon_rmw(p, GPON_MBI_MPI_STOP, MPI_TX_STOP,
				 MPI_TX_STOP);
			ret |= gpon_wait_bits(p, GPON_MBI_MPI_STOP,
					      MPI_TX_STOP_DONE,
					      GPON_CMD_TIMEOUT_US);
		}
		return ret ? -ETIMEDOUT : 0;
	}

	if (has_mpi)
		gpon_rmw(p, GPON_MBI_MPI_STOP, MPI_TX_STOP, 0);
	gpon_rmw(p, GPON_MBI_MPI_STOP, DBRU_STOP, 0);
	spin_lock_irqsave(&p->mbi_lock, flags);
	gpon_rmw(p, GPON_MBI_MPI_STOP, MBI_TX_STOP, 0);
	gpon_rmw(p, GPON_MBI_MPI_STOP, MBI_RX_STOP, 0);
	spin_unlock_irqrestore(&p->mbi_lock, flags);
	if (has_mpi)
		gpon_rmw(p, GPON_MBI_MPI_STOP, MPI_RX_STOP, 0);
	if (has_del)
		gpon_rmw(p, GPON_MBI_MPI_STOP, DEL_RX_STOP, 0);
	return 0;
}

static int gpon_gpidx_write(struct airoha_xpon *p, u8 addr, u16 data)
{
	u32 val;

	if (airoha_is(p->eth, 7580, 7528)) {
		/*
		 * Hardware erratum on EN7528/EN7580: issue a dummy read before
		 * writing GPIDX_TBL_CTRL so the target address latches cleanly.
		 */
		gpon_wr(p, GPON_GPIDX_TBL_CTRL,
			FIELD_PREP(GPON_GPIDX_ADDR_MASK, addr));
		(void)gpon_wait_bits(p, GPON_GPIDX_TBL_STS,
				     GPON_GPIDX_CMD_DONE, GPON_CMD_TIMEOUT_US);
	}

	val = GPON_GPIDX_CMD_WRITE |
	      FIELD_PREP(GPON_GPIDX_ADDR_MASK, addr) |
	      FIELD_PREP(GPON_GPIDX_WDATA_MASK, min_t(u16, data, 511));
	gpon_wr(p, GPON_GPIDX_TBL_CTRL, val);
	return gpon_wait_bits(p, GPON_GPIDX_TBL_STS, GPON_GPIDX_CMD_DONE,
			      GPON_CMD_TIMEOUT_US);
}

static void gpon_gpidx_sync_from(struct airoha_xpon *p, u16 gem_port_id)
{
	unsigned int start_chunk = gem_port_id / GPON_GPIDX_GEM_STRIDE;
	unsigned int chunk, bit;
	u16 idx = 0;

	for (bit = 0; bit < start_chunk * GPON_GPIDX_GEM_STRIDE; bit++)
		if (test_bit(bit, p->gpon_valid_gems))
			idx++;

	for (chunk = start_chunk; chunk < GPON_GPIDX_TBL_MAX_ADDR - 1; chunk++) {
		unsigned int base = chunk * GPON_GPIDX_GEM_STRIDE;

		for (bit = base; bit < base + GPON_GPIDX_GEM_STRIDE; bit++)
			if (test_bit(bit, p->gpon_valid_gems))
				idx++;
		if (gpon_gpidx_write(p, chunk + 1, idx))
			break;
	}
}

static inline u32 gpon_read_superframe(struct airoha_xpon *p)
{
	return gpon_rr(p, GPON_DBG_DS_SPF_CNT) & GPON_DBG_DS_SPF_MASK;
}

static inline bool gpon_is_sym_2g5(const struct airoha_xpon *p)
{
	return p->mode.tech == XPON_TECH_GPON &&
	       p->mode.tx_rate_mbps >= 2488 &&
	       airoha_is(p->eth, 7552, 7583);
}

static void gpon_apply_sym_2g5_regs(struct airoha_xpon *p)
{
	if (!gpon_is_sym_2g5(p))
		return;

	gpon_rmw(p, GPON_DBG_CAP_SETTING, DBG_CAP_MAX_RDM_DLY_MASK,
		 FIELD_PREP(DBG_CAP_MAX_RDM_DLY_MASK, 0x1d2));
	gpon_rmw(p, GPON_DBG_US_PREF_OFS, DBG_US_PREF_OFS_DT_MASK,
		 FIELD_PREP(DBG_US_PREF_OFS_DT_MASK, 0x800));
	gpon_rmw(p, GPON_DBG_DLY, DBG_DLY_PHY_TX_DLY_MASK,
		 FIELD_PREP(DBG_DLY_PHY_TX_DLY_MASK, 0x40));
	gpon_wr(p, GPON_RSP_TIME, GPON_RSP_TIME_SYM_2G5);
}

static void gpon_config_dying_gasp_hw(struct airoha_xpon *p, bool enable)
{
	gpon_rmw(p, GPON_DBG_US_DYING_GASP_CTRL,
		 GPON_DYING_GASP_NUM_MASK | GPON_DYING_GASP_HW_EN,
		 FIELD_PREP(GPON_DYING_GASP_NUM_MASK, 3) |
		 (enable ? GPON_DYING_GASP_HW_EN : 0));
}

static int gpon_sw_reset_datapath(struct airoha_xpon *p)
{
	gpon_rmw(p, GPON_MAC_SET, GPON_MAC_SET_SW_RST_N, 0);
	gpon_rr(p, GPON_MAC_SET);
	udelay(10);
	gpon_rmw(p, GPON_MAC_SET, GPON_MAC_SET_SW_RST_N, GPON_MAC_SET_SW_RST_N);
	gpon_rr(p, GPON_MAC_SET);
	return 0;
}

static int gpon_aes_key_switch_by_sw(struct airoha_xpon *p)
{
	gpon_wr(p, GPON_AES_KEY_SWITCH_BY_SW, AES_KEY_SWITCH_BY_SW_CMD);
	return gpon_wait_bits(p, GPON_AES_KEY_SWITCH_BY_SW,
			      AES_KEY_SWITCH_BY_SW_DONE,
			      GPON_CMD_TIMEOUT_US);
}

static void gpon_program_sn(struct airoha_xpon *p, const struct xpon_identity *id)
{
	gpon_wr(p, GPON_VENDOR_ID, get_unaligned_be32(id->serial_number));
	gpon_wr(p, GPON_VS_SN, get_unaligned_be32(id->serial_number + 4));
}

static void gpon_load_aes_shadow(struct airoha_xpon *p, const u8 key[16],
				 u32 switch_superframe)
{
	int i;

	/*
	 * Shadow key registers are ordered least-significant word first:
	 * word 0 receives key[12..15] and word 3 receives key[0..3].
	 */
	for (i = 0; i < 4; i++)
		gpon_wr(p, GPON_AES_SHADOW_KEY0 + i * 4,
			get_unaligned_be32(key + (3 - i) * 4));

	gpon_wr(p, GPON_AES_CFG, switch_superframe & AES_KEY_SWITCH_CNT_MASK);
}

static void gpon_reset_gem_table(struct airoha_xpon *p)
{
	u16 id;

	/*
	 * Wipe all 4096 hardware GEM entries (valid=0, encrypt=0), matching
	 * vendor gponDevResetGemInfo(). Without this, stale GEM valid/encrypt
	 * bits can survive across sessions and cause downstream CRC errors.
	 */
	for (id = 0; id < GPON_MAX_GEM_ID; id++) {
		gpon_wr(p, GPON_GEM_PORT_CFG, GEM_CMD_WRITE | id);
		udelay(1);
		(void)gpon_wait_bits(p, GPON_GEM_PORT_STS, GEM_CMD_DONE, 10);
		if ((id & 0xff) == 0xff)
			cond_resched();
	}
}

static int gpon_reset_mac(struct airoha_xpon *p)
{
	int ret;

	gpon_stop_datapath(p, true, true);
	udelay(1);

	ret = airoha_xpon_reset_mac(p);
	if (ret)
		return ret;

	/*
	 * Re-assert MBI/MPI/DBRU/DEL stop after releasing the SCU reset so
	 * the MAC stays quiescent until gpon_hw_prepare_regs() re-enables
	 * the datapath, matching vendor gponDevResetCtrl().
	 */
	gpon_stop_datapath(p, true, true);
	udelay(1);
	return 0;
}

static int gpon_hw_prepare_regs(struct airoha_xpon *p,
				const struct xpon_identity *id,
				bool reset_queues)
{
	struct net_device *ndev = xpon_device_netdev(p->xpon);
	u32 sn_cfg, mbi, stop_mask = MBI_RX_STOP | MBI_TX_STOP | DBRU_STOP;
	int ret;

	/*
	 * Match vendor gponDevMbiStop(XPON_DISABLE): release GPON/PSE MBI
	 * first, wait 1 ms, enable GDM2 RX channels, then wait another 1 ms.
	 */
	ret = gpon_stop_datapath(p, false, false);
	if (ret)
		return ret;
	mdelay(1);

	if (ndev) {
		ret = airoha_eth_set_xpon_datapath(ndev, XPON_TECH_GPON, true);
		if (ret)
			return ret;
		mdelay(1);
	}

	gpon_wr(p, GPON_DBG_GRP_0, ~0U);
	gpon_wr(p, GPON_DBG_GRP_1, ~0U);

	gpon_rmw(p, GPON_DBG_DLY, DBG_DLY_FINE_INT_MASK,
		 FIELD_PREP(DBG_DLY_FINE_INT_MASK, DBG_DLY_FINE_INT(p->eth)));
	gpon_rmw(p, GPON_DBG_IDLE_GEM_THLD, GENMASK(15, 0),
		 GPON_IDLE_GEM_THLD(p->eth));

	if (!airoha_is(p->eth, 751221, 751627, 7528, 7580))
		gpon_rmw(p, GPON_GBL_CFG, GBL_CFG_SR_BLK_SIZE_MASK,
			 GPON_DBRU_BLOCK_SIZE_48B);

	/*
	 * Match vendor gpon_dev_init() / modify_sleep_count(0xFFFFFFFF):
	 * reload the sleep counter to its maximum so the sleep block never
	 * expires and filters BWmap grants unexpectedly.
	 */
	gpon_wr(p, GPON_SLEEP_CNT, GPON_SLEEP_CNT_DEFAULT);
	gpon_rmw(p, GPON_SLEEP_GLB_CFG, SLEEP_GLB_CFG_RELOAD_CNT,
		 SLEEP_GLB_CFG_RELOAD_CNT);
	gpon_wr(p, GPON_DBG_PLOAMD_FILTER_IN_O5, 0);

	if (airoha_is(p->eth, 7528, 7580, 7523, 7552, 7581, 7583))
		gpon_rmw(p, GPON_DBG_SW_RDI_CTRL, DBG_SW_RDI_NUM_MASK,
			 FIELD_PREP(DBG_SW_RDI_NUM_MASK,
				    GPON_RDI_SEND_NUM_DEFAULT));
	if (airoha_is(p->eth, 7523, 7552, 7581, 7583))
		gpon_rmw(p, GPON_DBG_RDI_ERR_CTRL,
			 DBG_RDI_ERR_EN_MASK | DBG_RDI_ERR_THLD_MASK,
			 FIELD_PREP(DBG_RDI_ERR_EN_MASK,
				    GPON_RDI_ERR_EN_DEFAULT) |
			 FIELD_PREP(DBG_RDI_ERR_THLD_MASK,
				    GPON_RDI_ERR_THLD_DEFAULT));

	mbi = gpon_rr(p, GPON_MBI_MPI_STOP);
	if (airoha_is(p->eth, 7528, 7580, 7523, 7552, 7581, 7583))
		stop_mask |= MPI_RX_STOP | MPI_TX_STOP;
	if (mbi & stop_mask) {
		dev_err(p->dev, "failed to release GPON MBI/MPI: %#08x\n", mbi);
		return -EIO;
	}

	gpon_reset_gem_table(p);
	bitmap_zero(p->gpon_valid_gems, GPON_MAX_GEM_ID);
	gpon_wr(p, GPON_MIB_TBL_INIT, GPON_MIB_TBL_INIT_START);
	gpon_wr(p, GPON_GPIDX_TBL_INIT, GPON_GPIDX_TBL_INIT_START);
	gpon_wait_bits(p, GPON_MIB_TBL_INIT, GPON_MIB_TBL_INIT_DONE,
		       GPON_CMD_TIMEOUT_US);
	gpon_wait_bits(p, GPON_GPIDX_TBL_INIT, GPON_GPIDX_TBL_INIT_DONE,
		       GPON_CMD_TIMEOUT_US);
	gpon_gpidx_write(p, 0, 0);
	gpon_rmw(p, GPON_DBG_CAP_SETTING, DBG_CAP_GPON_MIB_EN,
		 DBG_CAP_GPON_MIB_EN);

	/* Reset activation context (IRQs stay masked until PLOAM enters O2) */
	gpon_wr(p, GPON_INT_ENABLE, 0);
	gpon_rmw(p, GPON_GBL_CFG, GBL_CFG_US_FEC_EN, 0);
	gpon_wr(p, GPON_ONU_ID, GPON_PLOAM_ONU_UNASSIGNED);
	gpon_wr(p, GPON_ACTIVATION_ST, GPON_O1_INITIAL);
	gpon_wr(p, GPON_PRE_ASSIGNED_DLY, 0);
	gpon_wr(p, GPON_EQD, 0);
	gpon_wr(p, GPON_RSP_TIME, gpon_is_sym_2g5(p) ?
		GPON_RSP_TIME_SYM_2G5 : GPON_RSP_TIME_ACT(p->eth));
	gpon_apply_sym_2g5_regs(p);
	gpon_config_dying_gasp_hw(p, p->dying_gasp_hw_en);

	sn_cfg = gpon_rr(p, GPON_SN_MSG_CFG);
	sn_cfg &= ~(SN_MSG_CFG_SN_REQ_THR_MASK | SN_MSG_CFG_RANDOM_DELAY_MASK);
	sn_cfg |= FIELD_PREP(SN_MSG_CFG_SN_REQ_THR_MASK, GPON_SN_REQ_THRESHOLD);
	if (airoha_is(p->eth, 751221, 751627, 7528)) {
		sn_cfg &= ~SN_MSG_CFG_TX_POWER_MODE_MASK;
		sn_cfg |= FIELD_PREP(SN_MSG_CFG_TX_POWER_MODE_MASK,
				     2);
	}
	gpon_wr(p, GPON_SN_MSG_CFG, sn_cfg);
	gpon_program_sn(p, id);
	gpon_load_aes_shadow(p, p->aes_key, 0);

	p->byte_delay = 0;
	p->bit_delay = 0;
	p->gpon_eqd = 0;
	p->gpon_key_sf = 0;
	p->gpon_o5 = false;
	p->gpon_from_o6 = false;
	p->aes_key_active = false;
	bitmap_zero(p->encrypted_gems, GPON_MAX_GEM_ID);
	if (reset_queues) {
		p->ploam_head = 0;
		p->ploam_tail = 0;
	}
	atomic_set(&p->gpon_diag_irq, 0);
	atomic_set(&p->gpon_err_irq, 0);
	atomic_set(&p->gpon_aes_switched, 0);
	p->gpon_o5_err_latch = 0;
	p->gpon_diag_next = jiffies;
	WRITE_ONCE(p->gpon_err_next, jiffies);
	p->gpon_resync_next = jiffies;
	return 0;
}

static int gpon_hw_prepare(struct airoha_xpon *p, struct xpon_identity *id)
{
	return gpon_hw_prepare_regs(p, id, true);
}

static void gpon_hw_stop(struct airoha_xpon *p)
{
	cancel_delayed_work(&p->ber_work);
	gpon_wr(p, GPON_INT_ENABLE, 0);
	gpon_wr(p, GPON_INT_STATUS, U32_MAX);
	gpon_wr(p, GPON_OMCI_ID, 0);
	gpon_wr(p, GPON_ONU_ID, GPON_PLOAM_ONU_UNASSIGNED);
	gpon_wr(p, GPON_ACTIVATION_ST, GPON_O1_INITIAL);
	gpon_wr(p, GPON_RSP_TIME, GPON_RSP_TIME_RESET);
	gpon_stop_datapath(p, true, true);
	p->gpon_o5 = false;
	p->gpon_from_o6 = false;
	p->gpon_key_sf = 0;
	p->aes_key_active = false;
	bitmap_zero(p->encrypted_gems, GPON_MAX_GEM_ID);
	bitmap_zero(p->gpon_valid_gems, GPON_MAX_GEM_ID);
}

static int gpon_set_tcont_hw(struct airoha_xpon *p, u16 slot, u16 alloc_id,
			     bool valid)
{
	struct net_device *ndev = xpon_device_netdev(p->xpon);
	int ret;

	if (slot >= GPON_MAX_TCONT)
		return -EINVAL;

	if (!valid && ndev) {
		airoha_eth_set_xpon_tcont_channel(ndev, slot, false);
		udelay(1000);
	}

	if (slot < 16) {
		unsigned int reg = GPON_TCONT_ID_0_1 + (slot / 2) * 4;
		u32 val = gpon_rr(p, reg);

		if (slot & 1) {
			val &= ~((TCONT_ID_MASK << TCONT1_ID_SHIFT) |
				 TCONT1_VALID);
			if (valid)
				val |= ((alloc_id & TCONT_ID_MASK) <<
					TCONT1_ID_SHIFT) | TCONT1_VALID;
		} else {
			val &= ~(TCONT_ID_MASK | TCONT0_VALID);
			if (valid)
				val |= (alloc_id & TCONT_ID_MASK) | TCONT0_VALID;
		}
		gpon_wr(p, reg, val);
	} else {
		u32 cfg = TCONT16_CMD_EXEC | ((slot - 16) << TCONT16_IDX_SHIFT);

		if (valid)
			cfg |= TCONT16_VALID | (alloc_id & TCONT16_ALLOC_MASK);
		gpon_wr(p, GPON_TCONT_ID_16_31_CFG, cfg);
		ret = gpon_wait_bits(p, GPON_TCONT_ID_16_31_STS,
				     TCONT16_CMD_DONE, GPON_CMD_TIMEOUT_US);
		if (ret)
			return ret;
	}

	if (!valid && ndev) {
		airoha_eth_xpon_retire_channel(ndev, slot);
		airoha_ppe_xpon_purge_channel(p->eth, slot);
	} else if (valid && ndev) {
		airoha_eth_set_xpon_tcont_channel(ndev, slot, true);
	}
	return 0;
}

static int gpon_read_gem_hw(struct airoha_xpon *p, u16 gem_port_id,
			    bool *valid, bool *encrypt)
{
	u32 sts;

	gpon_wr(p, GPON_GEM_PORT_CFG, gem_port_id & 0xfff);
	/* Allow command engine to clear GEM_CMD_DONE from the previous op. */
	udelay(1);
	if (gpon_wait_bits(p, GPON_GEM_PORT_STS, GEM_CMD_DONE,
			   GPON_CMD_TIMEOUT_US))
		return -ETIMEDOUT;

	sts = gpon_rr(p, GPON_GEM_PORT_STS);
	*valid = !!(sts & GEM_STS_VALID);
	*encrypt = !!(sts & GEM_STS_ENCRYPT);
	return 0;
}

static int gpon_set_gem_hw(struct airoha_xpon *p, u16 gem_port_id,
			   bool valid, bool encrypt)
{
	bool read_valid, read_encrypt;
	u32 cfg;
	int ret, retry;

	if (gem_port_id >= GPON_MAX_GEM_ID)
		return -EINVAL;

	if (!gem_port_id || !valid)
		encrypt = false;

	cfg = GEM_CMD_WRITE | (gem_port_id & 0xfff);
	if (valid)
		cfg |= GEM_VALID;
	if (encrypt)
		cfg |= GEM_ENCRYPT;

	for (retry = 0; retry < 3; retry++) {
		gpon_wr(p, GPON_GEM_PORT_CFG, cfg);
		/* G_GEM_PORT_STS may still carry the prior GEM_CMD_DONE bit. */
		udelay(1);
		ret = gpon_wait_bits(p, GPON_GEM_PORT_STS, GEM_CMD_DONE,
				     GPON_CMD_TIMEOUT_US);
		if (ret)
			continue;

		ret = gpon_read_gem_hw(p, gem_port_id, &read_valid,
				       &read_encrypt);
		if (!ret && read_valid == valid && read_encrypt == encrypt) {
			bool prev_valid = test_bit(gem_port_id,
						   p->gpon_valid_gems);

			if (prev_valid != valid) {
				if (valid)
					__set_bit(gem_port_id,
						  p->gpon_valid_gems);
				else
					__clear_bit(gem_port_id,
						    p->gpon_valid_gems);
				gpon_gpidx_sync_from(p, gem_port_id);
			}
			return 0;
		}

		usleep_range(10, 20);
	}

	dev_err(p->dev,
		"GPON GEM port %u config failed: valid=%u encrypt=%u ret=%d\n",
		gem_port_id, valid, encrypt, ret);
	return ret ?: -EIO;
}

static int gpon_ploam_send_up(struct xpon_device *xpon,
			      const struct gpon_ploam_msg *msg, int times)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	u8 body[GPON_PLOAM_BODY_LEN];
	unsigned long flags;
	u32 avail;
	int t, i, ret;

	ret = gpon_ploam_build(body, sizeof(body), msg);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&p->ploam_tx_lock, flags);
	for (t = 0; t < times; t++) {
		ret = read_poll_timeout_atomic(gpon_rr, avail,
				(avail & PLOAMu_FIFO_AVAIL_MASK) >= 3,
				1, GPON_PLOAM_TX_TIMEOUT_US, false,
				p, GPON_PLOAMu_FIFO_STS);
		if (ret) {
			spin_unlock_irqrestore(&p->ploam_tx_lock, flags);
			return ret;
		}

		for (i = 0; i < 3; i++)
			gpon_wr(p, GPON_PLOAMu_WDATA,
				get_unaligned_be32(body + i * 4));
	}
	spin_unlock_irqrestore(&p->ploam_tx_lock, flags);
	xpon_diag_frame(xpon, true, XPON_DIAG_FRAME_GPON_PLOAM,
			msg->onu_id, body, sizeof(body), NULL);
	return 0;
}

static void gpon_ploam_set_onu_id(struct xpon_device *xpon, u8 onu_id)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	mutex_lock(&p->lock);
	if (onu_id == GPON_PLOAM_ONU_UNASSIGNED)
		gpon_wr(p, GPON_ONU_ID, GPON_PLOAM_ONU_UNASSIGNED);
	else
		gpon_wr(p, GPON_ONU_ID, ONU_ID_VLD | (onu_id & ONU_ID_MASK));
	mutex_unlock(&p->lock);
}

static void gpon_ploam_set_eqd_o4(struct xpon_device *xpon,
				  u32 byte_delay, u8 bit_delay)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	mutex_lock(&p->lock);
	p->byte_delay = byte_delay;
	p->bit_delay = bit_delay;
	p->gpon_eqd = (byte_delay & ~7U) | (bit_delay & 7U);
	gpon_wr(p, GPON_EQD, byte_delay);
	dev_dbg(p->dev, "GPON O4 EqD: byte_delay=%u bit_delay=%u eqd=%u\n",
		byte_delay, bit_delay, p->gpon_eqd);
	mutex_unlock(&p->lock);
}

static void gpon_ploam_adjust_eqd_o5(struct xpon_device *xpon, u32 new_eqd)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	int delta, int_byte_delay, K, A, B, a;

	mutex_lock(&p->lock);
	delta = (int)new_eqd - (int)p->gpon_eqd;
	if (!delta) {
		mutex_unlock(&p->lock);
		return;
	}

	int_byte_delay = gpon_rr(p, GPON_DBG_TX_SYNC_OFFSET) &
			 DBG_TX_SYNC_OFFSET_MASK;

	if (delta > 0) {
		K = delta + (int)p->bit_delay;
		A = K >> 3;
		B = K & 7;
		a = (((int_byte_delay + (A & 3)) <= 3) ? 0 : 8) +
		    (A - (A & 3)) - (A & 3);
		p->byte_delay += (u32)(a << 3);
		p->bit_delay = (u8)B;
	} else {
		K = -delta - (int)p->bit_delay;
		A = (K > 0) ? ((K >> 3) + ((K & 7) ? 1 : 0)) : 0;
		B = (A << 3) - K;
		a = ((int_byte_delay >= (A & 3)) ? 0 : 8) +
		    (A - (A & 3)) - (A & 3);
		p->byte_delay -= (u32)(a << 3);
		p->bit_delay = (u8)B;
	}

	p->gpon_eqd = new_eqd;
	gpon_wr(p, GPON_EQD, p->byte_delay);
	mutex_unlock(&p->lock);
}

static void gpon_ploam_enable_us_fec(struct xpon_device *xpon)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	mutex_lock(&p->lock);
	gpon_rmw(p, GPON_GBL_CFG, GBL_CFG_US_FEC_EN, GBL_CFG_US_FEC_EN);
	mutex_unlock(&p->lock);
}

static int gpon_ploam_set_overhead(struct xpon_device *xpon,
				   u8 guard_bits, u8 t1_pbits, u8 t2_pbits,
				   u8 t3_pbits, const u8 delim[3],
				   bool delay_mode, u16 delay_time)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	struct xpon_phy *phy = xpon_device_phy(xpon);
	u8 phy_guard = guard_bits ?: GPON_PHY_GUARD_BIT_NUM;
	u8 eff_guard = airoha_is(p->eth, 751221) ?
		       GPON_PHY_GUARD_BIT_NUM_EN751221 :
		       GPON_PHY_GUARD_BIT_NUM;
	u32 pre_dly;

	/*
	 * Airoha GPON MAC+PHY always programs the fixed PHY TX-enable guard
	 * length (20 bits, 24 on EN751221) rather than the OLT's guard_bits
	 * field, paired with the SoC activation response time in GPON_RSP_TIME.
	 */
	if (phy && eff_guard != phy_guard) {
		struct xpon_phy_gpon_overhead ovh = {
			.guard_bits = eff_guard,
			.t1_pbits = t1_pbits,
			.t2_pbits = t2_pbits,
			.t3_pattern = t3_pbits,
			.delimiter = { delim[0], delim[1], delim[2] },
		};
		xpon_phy_set_gpon_overhead(phy, &ovh);
	}

	mutex_lock(&p->lock);
	dev_dbg(p->dev,
		"GPON overhead: guard=%u(eff=%u) t1=%u t2=%u t3=%u delim=%02x:%02x:%02x delay_mode=%u delay=%u\n",
		guard_bits, eff_guard, t1_pbits, t2_pbits, t3_pbits,
		delim[0], delim[1], delim[2], delay_mode, delay_time);

	gpon_wr(p, GPON_PLOu_GUARD_BIT, eff_guard);
	gpon_wr(p, GPON_PLOu_PRMBL_TYPE1_2, ((u32)t2_pbits << 8) | t1_pbits);
	pre_dly = (delay_mode ? PRE_DLY_EN : 0) | (delay_time & PRE_DLY_MASK);
	gpon_wr(p, GPON_PRE_ASSIGNED_DLY, pre_dly);

	if (airoha_is(p->eth, 751221)) {
		u32 probe, rx_delay, rsp_time, fixed;

		gpon_wr(p, GPON_DBG_PROBE_CTRL, DBG_PROBE_RX_DELAY_SEL);
		probe = gpon_rr(p, GPON_DBG_PROBE_HIGH32);
		rx_delay = FIELD_GET(DBG_PROBE_RX_DELAY_MASK, probe);
		rsp_time = gpon_rr(p, GPON_RSP_TIME) & 0xffff;
		fixed = rx_delay / 2;
		if (rsp_time > GPON_RSP_TIME_BASE)
			fixed += 4 * (rsp_time - GPON_RSP_TIME_BASE);
		fixed &= FIELD_MAX(DBG_DLY_FIX_PHY_RX_DLY_MASK);
		gpon_rmw(p, GPON_DBG_DLY,
			 DBG_DLY_PHY_RX_DLY_SEL | DBG_DLY_FIX_PHY_RX_DLY_MASK,
			 DBG_DLY_PHY_RX_DLY_SEL |
			 FIELD_PREP(DBG_DLY_FIX_PHY_RX_DLY_MASK, fixed));
	}
	mutex_unlock(&p->lock);
	return 0;
}

static void gpon_ploam_set_t3_preamble(struct xpon_device *xpon,
				       u8 o3_t3, u8 o5_t3)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	struct xpon_phy *phy = xpon_device_phy(xpon);
	u32 guard, prmb12, delm, overhead, max_t3;
	u8 eff_o3, eff_o5;

	mutex_lock(&p->lock);
	guard = gpon_rr(p, GPON_PLOu_GUARD_BIT) & 0xff;
	prmb12 = gpon_rr(p, GPON_PLOu_PRMBL_TYPE1_2);
	delm = gpon_rr(p, GPON_PLOu_DELM_BIT) & 0xff;

	overhead = (guard + (prmb12 & 0xff) + ((prmb12 >> 8) & 0xff) + delm) >> 3;
	max_t3 = overhead < GPON_PLOU_MAX_OVERHEAD_BYTES ?
		 GPON_PLOU_MAX_OVERHEAD_BYTES - overhead : 0;
	eff_o3 = min_t(u32, o3_t3, max_t3);
	eff_o5 = min_t(u32, o5_t3, max_t3);

	dev_dbg(p->dev, "GPON T3 preamble: O3=%u(eff=%u) O5=%u(eff=%u)\n",
		o3_t3, eff_o3, o5_t3, eff_o5);
	gpon_wr(p, GPON_PLOu_PRMBL_TYPE3,
		PLOU_PRMBL_TYPE3_EBL_EN | ((u32)eff_o5 << 8) | eff_o3);
	mutex_unlock(&p->lock);

	if (phy && (eff_o3 != o3_t3 || eff_o5 != o5_t3)) {
		struct xpon_phy_gpon_ext_preamble ext = {
			.o3_o4_preamble = eff_o3,
			.o5_preamble = eff_o5,
		};
		xpon_phy_set_gpon_ext_preamble(phy, &ext);
	}
}

static void gpon_ploam_set_key_switch(struct xpon_device *xpon, u32 superframe)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	mutex_lock(&p->lock);
	p->gpon_key_sf = superframe & AES_KEY_SWITCH_CNT_MASK;
	gpon_wr(p, GPON_AES_CFG, p->gpon_key_sf);
	dev_info(p->dev, "GPON AES key switch superframe=%u (cur_sf=%u)\n",
		 p->gpon_key_sf, gpon_read_superframe(p));
	mutex_unlock(&p->lock);
}

static int gpon_ploam_generate_key(struct xpon_device *xpon, u8 key[16])
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	mutex_lock(&p->lock);
	dev_info(p->dev, "GPON generating a new AES key\n");
	get_random_bytes(key, 16);
	memcpy(p->aes_key, key, 16);
	p->aes_key_active = false;
	gpon_load_aes_shadow(p, key, 0);
	mutex_unlock(&p->lock);
	return 0;
}

static void gpon_ber_work_fn(struct work_struct *work)
{
	struct airoha_xpon *p = container_of(work, struct airoha_xpon,
					     ber_work.work);
	struct xpon_phy *phy = xpon_device_phy(p->xpon);
	u32 bip = 0, interval;

	if (!READ_ONCE(p->started) || !READ_ONCE(p->gpon_o5))
		return;
	if (phy && !xpon_phy_take_bip(phy, &bip))
		xpon_ploam_gpon_notify_ber(p->xpon, bip);
	interval = READ_ONCE(p->ber_interval_ms);
	if (interval && READ_ONCE(p->started) && READ_ONCE(p->gpon_o5))
		schedule_delayed_work(&p->ber_work, msecs_to_jiffies(interval));
}

static void gpon_ploam_set_ber_interval(struct xpon_device *xpon,
					u32 interval_ms)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	WRITE_ONCE(p->ber_interval_ms, interval_ms);
	if (interval_ms && READ_ONCE(p->gpon_o5))
		mod_delayed_work(system_wq, &p->ber_work,
				 msecs_to_jiffies(interval_ms));
	else
		cancel_delayed_work(&p->ber_work);
}

static void gpon_ploam_set_rdi(struct xpon_device *xpon, bool enable)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	mutex_lock(&p->lock);
	if (enable)
		gpon_rmw(p, GPON_DBG_SW_RDI_CTRL,
			 DBG_SW_RDI_EN | DBG_SW_RDI_TRIG,
			 DBG_SW_RDI_EN | DBG_SW_RDI_TRIG);
	else
		gpon_rmw(p, GPON_DBG_SW_RDI_CTRL,
			 DBG_SW_RDI_EN | DBG_SW_RDI_TRIG, 0);
	mutex_unlock(&p->lock);
}

static void gpon_sw_resync(struct airoha_xpon *p)
{
	lockdep_assert_held(&p->lock);
	/*
	 * Pulse GPON MAC software resync (0x364), clearing both enable and
	 * trigger bits afterwards (matching EcoNet private_econet
	 * gponDevSwResync()).
	 */
	gpon_wr(p, GPON_DBG_SW_RESYNC, DBG_SW_RESYNC_EN | DBG_SW_RESYNC_TRIG);
	usleep_range(GPON_SW_RESYNC_INTERVAL_US,
		     GPON_SW_RESYNC_INTERVAL_US + 200);
	gpon_wr(p, GPON_DBG_SW_RESYNC, 0);
}

static void gpon_ploam_state_changed(struct xpon_device *xpon,
				     enum gpon_state state)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	mutex_lock(&p->lock);
	if (p->gpon_o5 && state != GPON_O5_OPERATION)
		dev_dbg(p->dev,
			"GPON leaving O5->O%u: tx_bst=%u tx_gem=%u rx_gem=%u eqd=%u(bit=%u) omci_id=%#x\n",
			state, gpon_rr(p, GPON_DBG_TX_BST_CNT),
			gpon_rr(p, GPON_DBG_TX_GEM_CNT),
			gpon_rr(p, GPON_DBG_RX_GEM_CNT),
			gpon_rr(p, GPON_EQD), p->bit_delay,
			gpon_rr(p, GPON_OMCI_ID));
	gpon_wr(p, GPON_ACTIVATION_ST, state);
	p->gpon_o5 = (state == GPON_O5_OPERATION);

	if (state == GPON_O1_INITIAL) {
		p->gpon_from_o6 = false;
		gpon_wr(p, GPON_DBG_PLOAMD_FILTER_IN_O5, 0);
		gpon_wr(p, GPON_INT_ENABLE, 0);
		gpon_wr(p, GPON_INT_STATUS, U32_MAX);
	} else if (state == GPON_O2_STANDBY) {
		u32 irq_mask = GPON_INT_DEFAULT_MASK;
		int drain = 64;

		if (airoha_is(p->eth, 7581, 7583))
			irq_mask &= ~INT_CAL_GNT_SIZE_DONE;
		if (airoha_is(p->eth, 7523, 7552, 7581, 7583))
			irq_mask &= ~INT_TOD_UPDATE_DONE;
		if (p->dying_gasp_irq > 0)
			irq_mask &= ~INT_DYING_GASP;

		p->byte_delay = 0;
		p->bit_delay = 0;
		p->gpon_eqd = 0;
		p->gpon_from_o6 = false;
		while (drain-- > 0 &&
		       (gpon_rr(p, GPON_PLOAMd_FIFO_STS) & PLOAMd_FIFO_USED_MASK))
			(void)gpon_rr(p, GPON_PLOAMd_RDATA);
		gpon_wr(p, GPON_DBG_PLOAMD_FILTER_IN_O5, 0);
		gpon_wr(p, GPON_RSP_TIME, gpon_is_sym_2g5(p) ?
			GPON_RSP_TIME_SYM_2G5 : GPON_RSP_TIME_ACT(p->eth));
		gpon_apply_sym_2g5_regs(p);
		gpon_wr(p, GPON_INT_STATUS, U32_MAX);
		gpon_wr(p, GPON_INT_ENABLE, irq_mask);
	} else if (state == GPON_O6_POPUP) {
		u32 key_or = 0;
		int i;

		/*
		 * Type-B / LOS protection entry: save active AES key, disable
		 * the O5 PLOAM filter so POPUP / Swift_POPUP / Ranging_Time
		 * pass through, perform an ordered MBI/MPI/DBRU/DEL stop and SW
		 * datapath reset (DBG_GPON_MAC_SET BIT(0)).
		 */
		for (i = 0; i < 4; i++) {
			p->gpon_saved_aes_key[i] =
				gpon_rr(p, GPON_AES_ACTIVE_KEY0 + i * 4);
			key_or |= p->gpon_saved_aes_key[i];
		}
		p->gpon_saved_aes_valid = !!key_or;
		p->gpon_from_o6 = true;
		gpon_wr(p, GPON_DBG_PLOAMD_FILTER_IN_O5, 0);
		gpon_stop_datapath(p, true, true);
		gpon_sw_reset_datapath(p);
	} else if (state == GPON_O4_RANGING && p->gpon_from_o6) {
		/* Re-ranging on backup fiber after broadcast POPUP: resume TX. */
		gpon_wr(p, GPON_DBG_PLOAMD_FILTER_IN_O5, 0);
		gpon_stop_datapath(p, false, true);
	} else if (state == GPON_O5_OPERATION) {
		if (p->gpon_from_o6) {
			unsigned long gem;
			int i;

			gpon_stop_datapath(p, false, true);
			gpon_sw_resync(p);
			if (p->gpon_saved_aes_valid) {
				for (i = 0; i < 4; i++)
					gpon_wr(p, GPON_AES_SHADOW_KEY0 + i * 4,
						p->gpon_saved_aes_key[i]);
				if (gpon_aes_key_switch_by_sw(p))
					dev_warn(p->dev,
						 "GPON Type-B SW AES key switch timeout\n");
				else
					p->aes_key_active = true;
				p->gpon_saved_aes_valid = false;
			}
			for_each_set_bit(gem, p->encrypted_gems, GPON_MAX_GEM_ID)
				gpon_set_gem_hw(p, gem, true, true);
			p->gpon_from_o6 = false;
			dev_info(p->dev,
				 "GPON Type-B recovery complete (O6->O5)\n");
		}
		gpon_rmw(p, GPON_DBG_PLOAMD_FILTER_IN_O5, PLOAMD_FILTER_O5_MASK,
			 PLOAMD_FILTER_O5_MASK);
		if (airoha_is(p->eth, 7523, 7552, 7581, 7583))
			gpon_rmw(p, GPON_MBI_MPI_STOP, DEL_RX_STOP, 0);
		gpon_wr(p, GPON_DBG_GRP_0, U32_MAX);
		gpon_wr(p, GPON_DBG_GRP_1, U32_MAX);
		p->gpon_o5_err_latch = 0;
		atomic_set(&p->gpon_err_irq, 0);
		WRITE_ONCE(p->gpon_err_next, jiffies);
		p->gpon_resync_next = jiffies;
	} else if (state == GPON_O7_EMERGENCY_STOP) {
		p->gpon_from_o6 = false;
		gpon_wr(p, GPON_DBG_PLOAMD_FILTER_IN_O5, 0);
		gpon_wr(p, GPON_INT_STATUS, U32_MAX);
		gpon_wr(p, GPON_INT_ENABLE, INT_PLOAMD_RECV);
	}

	if (p->gpon_o5 && READ_ONCE(p->ber_interval_ms))
		mod_delayed_work(system_wq, &p->ber_work,
				 msecs_to_jiffies(READ_ONCE(p->ber_interval_ms)));
	else if (!p->gpon_o5)
		cancel_delayed_work(&p->ber_work);
	mutex_unlock(&p->lock);
}

static void gpon_ploam_deactivate(struct xpon_device *xpon)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	struct net_device *ndev = xpon_device_netdev(xpon);
	struct xpon_identity id;
	u16 slot;
	int ret;

	xpon_device_get_identity(xpon, &id);

	mutex_lock(&p->lock);
	cancel_delayed_work(&p->ber_work);
	if (p->gpon_o5) {
		u32 err_latch = p->gpon_o5_err_latch |
				atomic_xchg(&p->gpon_err_irq, 0);

		dev_info(p->dev,
			 "GPON deactivate diag: sfifo=%#08x bfifo=%#08x int=%#08x err=%#08x grp0=%#08x grp1=%#08x err_ctrl=%#08x dly=%#08x tx_bst=%u\n",
			 gpon_rr(p, GPON_DBG_BWM_SFIFO_STS),
			 gpon_rr(p, GPON_DBG_BWM_BFIFO_STS),
			 gpon_rr(p, GPON_INT_STATUS), err_latch,
			 gpon_rr(p, GPON_DBG_GRP_0),
			 gpon_rr(p, GPON_DBG_GRP_1),
			 gpon_rr(p, GPON_DBG_ERR_CTRL),
			 gpon_rr(p, GPON_DBG_DLY),
			 gpon_rr(p, GPON_DBG_TX_BST_CNT));
	}
	gpon_wr(p, GPON_INT_ENABLE, 0);
	gpon_wr(p, GPON_INT_STATUS, U32_MAX);
	if (p->mac_irq > 0)
		synchronize_irq(p->mac_irq);

	gpon_wr(p, GPON_OMCI_ID, 0);
	gpon_wr(p, GPON_EQD, 0);
	gpon_wr(p, GPON_PRE_ASSIGNED_DLY, 0);
	gpon_wr(p, GPON_PLOu_PRMBL_TYPE3, 0);
	gpon_wr(p, GPON_DBG_PLOAMD_FILTER_IN_O5, 0);
	gpon_rmw(p, GPON_GBL_CFG, GBL_CFG_US_FEC_EN, 0);
	gpon_wr(p, GPON_AES_CFG, 0);
	for (slot = 0; slot < GPON_MAX_TCONT; slot++)
		gpon_set_tcont_hw(p, slot, 0, false);

	p->gpon_o5 = false;
	p->byte_delay = 0;
	p->bit_delay = 0;
	p->gpon_eqd = 0;
	p->gpon_key_sf = 0;
	p->aes_key_active = false;
	p->gpon_o5_err_latch = 0;
	atomic_set(&p->gpon_err_irq, 0);
	atomic_set(&p->gpon_aes_switched, 0);
	bitmap_zero(p->encrypted_gems, GPON_MAX_GEM_ID);
	bitmap_zero(p->gpon_valid_gems, GPON_MAX_GEM_ID);

	if (p->started) {
		ret = gpon_reset_mac(p);
		if (ret)
			dev_warn(p->dev,
				 "GPON MAC reset on deactivate failed: %d\n",
				 ret);
	}

	if (ndev) {
		airoha_eth_xpon_retire_all(ndev);
		if (p->started)
			airoha_eth_set_xpon_datapath(ndev, XPON_TECH_GPON,
						     false);
	}

	if (p->started) {
		ret = gpon_hw_prepare_regs(p, &id, false);
		if (ret)
			dev_err(p->dev,
				"GPON MAC re-init after deactivate failed: %d\n",
				ret);
	}
	mutex_unlock(&p->lock);
}

static void gpon_handle_o5_errors(struct airoha_xpon *p, u32 err)
{
	u32 sfifo, bfifo, grp0, grp1, err_ctrl, sfifo_used, bfifo_used;
	bool need_resync;

	mutex_lock(&p->lock);
	if (!p->started || !p->gpon_o5) {
		mutex_unlock(&p->lock);
		return;
	}

	p->gpon_o5_err_latch |= err;
	sfifo = gpon_rr(p, GPON_DBG_BWM_SFIFO_STS);
	bfifo = gpon_rr(p, GPON_DBG_BWM_BFIFO_STS);
	grp0 = gpon_rr(p, GPON_DBG_GRP_0);
	grp1 = gpon_rr(p, GPON_DBG_GRP_1);
	err_ctrl = gpon_rr(p, GPON_DBG_ERR_CTRL);
	sfifo_used = FIELD_GET(DBG_BWM_FIFO_USED_MASK, sfifo);
	bfifo_used = FIELD_GET(DBG_BWM_FIFO_USED_MASK, bfifo);

	need_resync = (err & (INT_SFIFO_FULL | INT_BFIFO_FULL |
			      INT_BST_SGL_DIFF)) ||
		      sfifo_used >= GPON_BWM_FIFO_RESYNC_THRESH ||
		      bfifo_used >= GPON_BWM_FIFO_RESYNC_THRESH;

	if (need_resync && time_after_eq(jiffies, p->gpon_resync_next)) {
		u32 sfifo_after, bfifo_after;

		p->gpon_resync_next = jiffies +
			msecs_to_jiffies(GPON_SW_RESYNC_COOLDOWN_MS);
		gpon_sw_resync(p);
		sfifo_after = gpon_rr(p, GPON_DBG_BWM_SFIFO_STS);
		bfifo_after = gpon_rr(p, GPON_DBG_BWM_BFIFO_STS);
		dev_warn_ratelimited(p->dev,
				     "GPON O5 SW resync: irq=%#x sfifo=%#08x->%#08x bfifo=%#08x->%#08x grp1=%#08x err_ctrl=%#08x\n",
				     err, sfifo, sfifo_after, bfifo, bfifo_after,
				     grp1, err_ctrl);
		gpon_wr(p, GPON_DBG_GRP_0, U32_MAX);
		gpon_wr(p, GPON_DBG_GRP_1, U32_MAX);
	} else if (time_after_eq(jiffies, READ_ONCE(p->gpon_err_next))) {
		WRITE_ONCE(p->gpon_err_next, jiffies + 3 * HZ);
		dev_dbg(p->dev,
			"GPON O5 err: irq=%#x sfifo=%#08x bfifo=%#08x grp0=%#08x grp1=%#08x crc=%u hec_uc=%u err_ctrl=%#08x tx_bst=%u\n",
			err, sfifo, bfifo, grp0, grp1,
			gpon_rr(p, GPON_DBG_RX_CRC_ERR_CNT),
			gpon_rr(p, GPON_DBG_GEM_HEC_UC_ERR_CNT),
			err_ctrl, gpon_rr(p, GPON_DBG_TX_BST_CNT));
		gpon_wr(p, GPON_DBG_GRP_0, U32_MAX);
		gpon_wr(p, GPON_DBG_GRP_1, U32_MAX);
	}
	mutex_unlock(&p->lock);
}

static void gpon_irq_work_fn(struct work_struct *work)
{
	struct airoha_xpon *p = container_of(work, struct airoha_xpon,
					     gpon_irq_work);
	u32 diag, err;

	while (READ_ONCE(p->ploam_tail) != READ_ONCE(p->ploam_head)) {
		u16 tail = p->ploam_tail;
		struct gpon_ploam_msg msg = p->ploam_q[tail];
		u8 raw[GPON_PLOAM_BODY_LEN];

		smp_store_release(&p->ploam_tail, (tail + 1) & 127);
		if (gpon_ploam_build(raw, sizeof(raw), &msg) >= 0)
			xpon_diag_frame(p->xpon, false,
					XPON_DIAG_FRAME_GPON_PLOAM,
					msg.onu_id, raw, sizeof(raw), NULL);
		xpon_ploam_gpon_rx(p->xpon, &msg);
	}

	if (atomic_xchg(&p->gpon_aes_switched, 0) && READ_ONCE(p->started)) {
		p->aes_key_active = true;
		dev_info(p->dev, "GPON AES key switch done (sf=%u)\n",
			 gpon_read_superframe(p));
	}

	err = atomic_xchg(&p->gpon_err_irq, 0);
	if (err && READ_ONCE(p->started))
		gpon_handle_o5_errors(p, err);

	diag = atomic_xchg(&p->gpon_diag_irq, 0);
	if (diag && READ_ONCE(p->started) && !p->gpon_o5 &&
	    time_after_eq(jiffies, p->gpon_diag_next)) {
		struct xpon_phy *phy = xpon_device_phy(p->xpon);
		struct xpon_phy_stats pstats = {};

		p->gpon_diag_next = jiffies + 3 * HZ;
		if (phy)
			xpon_phy_get_stats(phy, &pstats,
					   XPON_PHY_STAT_F_TX_FRAMES);

		dev_dbg(p->dev,
			"GPON activation diag: irq=%#x act=%u sn=%08x%08x guard=%#x t12=%#x t3=%#x rsp=%#x mac_tx_bst=%u phy_tx_bst=%u\n",
			diag, gpon_rr(p, GPON_ACTIVATION_ST) & 0x7,
			gpon_rr(p, GPON_VENDOR_ID), gpon_rr(p, GPON_VS_SN),
			gpon_rr(p, GPON_PLOu_GUARD_BIT),
			 gpon_rr(p, GPON_PLOu_PRMBL_TYPE1_2),
			 gpon_rr(p, GPON_PLOu_PRMBL_TYPE3),
			 gpon_rr(p, GPON_RSP_TIME),
			 gpon_rr(p, GPON_DBG_TX_BST_CNT),
			 pstats.tx_bursts);
	}
}

/* ---------------- XGS-PON 10G MAC Hardware Operations ---------------- */

static int xgs_wait_bits(struct airoha_xpon *p, u32 reg, u32 mask,
			 unsigned int timeout_us)
{
	u32 val;

	return read_poll_timeout_atomic(xgs_rr, val, (val & mask) == mask,
					1, timeout_us, false, p, reg);
}

static void xgs_quiesce(struct airoha_xpon *p)
{
	xgs_wr(p, XGSPON_MAC_INT_ENABLE, 0);
	xgs_wr(p, XGSPON_MAC_PLOAMU_CTRL, XGSPON_MAC_PLOAMU_SW_CTRL);
	xgs_wr(p, XGSPON_MAC_DYING_GASP_CTRL, 0);
	xgs_wr(p, XGSPON_MAC_US_PROF_VLD, 0);
	xgs_wr(p, XGSPON_MAC_ONU_ID, XGSPON_PLOAM_ONU_ID_UNASSIGNED);
	xgs_wr(p, XGSPON_MAC_ACTIVATION_ST, XGSPON_O1);
	xgs_wr(p, XGSPON_MAC_MBI_MPI_STOP, XGSPON_MAC_STOP_MASK);
	xgs_rr(p, XGSPON_MAC_MBI_MPI_STOP);
}

static int xgs_key_gen(struct airoha_xpon *p, u32 cmd, u32 dst)
{
	int i, ret;
	u32 src;

	xgs_wr(p, XGSPON_MAC_INT_STATUS, XGSPON_MAC_INT_KEY_DONE);
	xgs_wr(p, XGSPON_MAC_KEY_GEN, cmd);
	ret = xgs_wait_bits(p, XGSPON_MAC_INT_STATUS, XGSPON_MAC_INT_KEY_DONE,
			    XGSPON_MAC_CMD_TIMEOUT_US);
	if (ret)
		return ret;
	xgs_wr(p, XGSPON_MAC_INT_STATUS, XGSPON_MAC_INT_KEY_DONE);
	if (dst) {
		src = (cmd == BIT(0)) ? XGSPON_MAC_REGMSK : XGSPON_MAC_HW_GENK;
		for (i = 0; i < 4; i++)
			xgs_wr(p, dst + i * 4, xgs_rr(p, src + i * 4));
	}
	return 0;
}

static void xgs_sw_resync(struct airoha_xpon *p);

static int xgs_gpidx_write(struct airoha_xpon *p, u16 addr, u16 data)
{
	u32 val = XGSPON_MAC_GPIDX_CMD_WRITE |
		  FIELD_PREP(XGSPON_MAC_GPIDX_ADDR_MASK, addr) |
		  FIELD_PREP(XGSPON_MAC_GPIDX_WDATA_MASK, min_t(u16, data, 511));

	xgs_wr(p, XGSPON_MAC_GPIDX_TBL_CTRL, val);
	return xgs_wait_bits(p, XGSPON_MAC_GPIDX_TBL_STS,
			     XGSPON_MAC_GPIDX_CMD_DONE,
			     XGSPON_MAC_CMD_TIMEOUT_US);
}

static void xgs_gpidx_sync_from(struct airoha_xpon *p, u16 gem_port_id)
{
	unsigned int start_chunk, chunk, bit;
	u16 idx = 0;

	if (!p->xgs_valid_gems)
		return;

	start_chunk = gem_port_id / XGSPON_MAC_GPIDX_GEM_STRIDE;
	for (bit = 0; bit < start_chunk * XGSPON_MAC_GPIDX_GEM_STRIDE; bit++)
		if (test_bit(bit, p->xgs_valid_gems))
			idx++;

	for (chunk = start_chunk; chunk < XGSPON_MAC_GPIDX_TBL_MAX_ADDR - 1;
	     chunk++) {
		unsigned int base = chunk * XGSPON_MAC_GPIDX_GEM_STRIDE;

		for (bit = base; bit < base + XGSPON_MAC_GPIDX_GEM_STRIDE; bit++)
			if (test_bit(bit, p->xgs_valid_gems))
				idx++;
		if (xgs_gpidx_write(p, chunk + 1, idx))
			break;
		if ((chunk & 0xff) == 0xff)
			cond_resched();
	}
}

static void xgs_config_dying_gasp_hw(struct airoha_xpon *p, bool enable)
{
	u32 val = ((u32)XGSPON_MAC_DYING_GASP_NUM_DEF <<
		   XGSPON_MAC_DYING_GASP_NUM_SHIFT(p->eth)) &
		  XGSPON_MAC_DYING_GASP_NUM_MASK(p->eth);

	if (enable)
		val |= XGSPON_MAC_DYING_GASP_HW_EN;
	xgs_wr(p, XGSPON_MAC_DYING_GASP_CTRL, val);
}

static int xgs_derive_session_keys(struct airoha_xpon *p, bool reset_kidx)
{
	static const u8 default_msk[16] = XGSPON_PLOAM_DEFAULT_MSK;
	int i, ret;

	p->xgs_keys_ready = false;
	for (i = 0; i < 4; i++) {
		xgs_wr(p, XGSPON_MAC_MSK + i * 4,
		       get_unaligned_be32(default_msk + (3 - i) * 4));
		xgs_wr(p, XGSPON_MAC_PIK1 + i * 4, 0x55555555);
	}

	ret = xgs_key_gen(p, BIT(1), 0) ?:
	      xgs_key_gen(p, BIT(2), XGSPON_MAC_OIK1) ?:
	      xgs_key_gen(p, BIT(4), XGSPON_MAC_KEK1);
	if (ret)
		return ret;

	if (p->xgs_msk_custom) {
		for (i = 0; i < 4; i++)
			xgs_wr(p, XGSPON_MAC_MSK + i * 4,
			       get_unaligned_be32(p->xgs_msk + (3 - i) * 4));
	} else {
		ret = xgs_key_gen(p, BIT(0), XGSPON_MAC_MSK);
		if (ret)
			return ret;
	}

	ret = xgs_key_gen(p, BIT(1), 0) ?:
	      xgs_key_gen(p, BIT(2), XGSPON_MAC_OIK0) ?:
	      xgs_key_gen(p, BIT(3), XGSPON_MAC_PIK0) ?:
	      xgs_key_gen(p, BIT(4), XGSPON_MAC_KEK0);
	if (ret)
		return ret;

	if (reset_kidx)
		xgs_wr(p, XGSPON_MAC_SW_SET_KIDX, XGSPON_MAC_DEFAULT_KEYS);
	p->xgs_keys_ready = true;
	return 0;
}

static int xgs_integrity_init(struct airoha_xpon *p)
{
	int i, ret;
	struct xpon_identity id;

	xpon_device_get_identity(p->xpon, &id);

	xgs_wr(p, XGSPON_MAC_VENDOR_ID, get_unaligned_be32(id.serial_number));
	xgs_wr(p, XGSPON_MAC_VS_SN, get_unaligned_be32(id.serial_number + 4));
	for (i = 0; i < 9; i++)
		xgs_wr(p, XGSPON_MAC_REG_ID + i * 4,
		       get_unaligned_be32(id.reg_id + (8 - i) * 4));

	ret = xgs_derive_session_keys(p, true);
	if (ret)
		return ret;

	xgs_wr(p, XGSPON_MAC_EPDROP_EN, XGSPON_MAC_DROP_BAD_MIC);
	xgs_wr(p, XGSPON_MAC_FIFO_ERR_STS, U32_MAX);
	xgs_wr(p, XGSPON_MAC_FIFO_ERR_ENABLE, XGSPON_MAC_FIFO_ERR_ENABLE_DEF);
	xgs_wr(p, XGSPON_MAC_TX_ERR_STS, U32_MAX);
	xgs_wr(p, XGSPON_MAC_TX_ERR_ENABLE, XGSPON_MAC_TX_ERR_ENABLE_DEF);
	xgs_wr(p, XGSPON_MAC_RX_ERR_STS, U32_MAX);
	xgs_wr(p, XGSPON_MAC_RX_ERR_ENABLE, XGSPON_MAC_RX_ERR_ENABLE_DEF);
	return 0;
}

static int xgs_hw_prepare(struct airoha_xpon *p, bool do_reset)
{
	u32 val;
	int i, ret;

	if (do_reset) {
		ret = airoha_xpon_reset_mac(p);
		if (ret)
			return ret;
	}

	xgs_wr(p, XGSPON_MAC_SW_RST, 0);
	xgs_rr(p, XGSPON_MAC_SW_RST);
	udelay(1);
	xgs_wr(p, XGSPON_MAC_SW_RST, XGSPON_MAC_RST_N);
	ret = xgs_wait_bits(p, XGSPON_MAC_SW_RST, XGSPON_MAC_RST_N,
			    XGSPON_MAC_CMD_TIMEOUT_US);
	if (ret)
		return ret;

	xgs_quiesce(p);
	xgs_wr(p, XGSPON_MAC_INT_STATUS, U32_MAX);
	xgs_wr(p, XGSPON_MAC_US_AES_KEY_CTRL, 0);
	xgs_wr(p, XGSPON_MAC_DS_AES_KEY_VLD, 0);
	for (i = 0; i < 4; i++) {
		xgs_wr(p, XGSPON_MAC_AES_UC_IDX0_KEY + i * 4, 0);
		xgs_wr(p, XGSPON_MAC_AES_UC_IDX1_KEY + i * 4, 0);
		xgs_wr(p, XGSPON_MAC_AES_BC_IDX0_KEY + i * 4, 0);
		xgs_wr(p, XGSPON_MAC_AES_BC_IDX1_KEY + i * 4, 0);
	}
	memzero_explicit(p->xgs_uc_key, sizeof(p->xgs_uc_key));
	memzero_explicit(p->xgs_bc_key, sizeof(p->xgs_bc_key));
	p->xgs_uc_key_valid[0] = false;
	p->xgs_uc_key_valid[1] = false;
	p->xgs_bc_key_valid[0] = false;
	p->xgs_bc_key_valid[1] = false;
	memset(p->xgs_pon_tag, 0, sizeof(p->xgs_pon_tag));
	p->xgs_state = XGSPON_O1;
	p->xgs_eqd = 0;
	p->xgs_o5 = false;
	p->xgs_from_o6 = false;
	if (p->xgs_valid_gems)
		bitmap_zero(p->xgs_valid_gems, XGSPON_MAX_GEM_ID);
	xgs_wr(p, XGSPON_MAC_RSP_TIME,
	       p->mode.tech == XPON_TECH_XGPON ?
	       XGSPON_MAC_RSP_TIME_XGPON : XGSPON_MAC_RSP_TIME_DEFAULT);
	val = xgs_rr(p, XGSPON_MAC_IDLE_GEM_CTRL);
	val &= ~XGSPON_MAC_IDLE_THRESHOLD;
	val |= FIELD_PREP(XGSPON_MAC_IDLE_THRESHOLD,
			  p->mode.tech == XPON_TECH_XGPON ?
			  XGSPON_MAC_IDLE_XGPON : XGSPON_MAC_IDLE_DEFAULT);
	xgs_wr(p, XGSPON_MAC_IDLE_GEM_CTRL, val);

	val = xgs_rr(p, XGSPON_MAC_DBG_CAP_SETTING);
	val |= XGSPON_MAC_DBG_CAP_US_OMCI_MIC |
	       XGSPON_MAC_DBG_CAP_DS_OMCI_MIC |
	       XGSPON_MAC_DBG_CAP_O52_IDLE_ONLY;
	xgs_wr(p, XGSPON_MAC_DBG_CAP_SETTING, val);

	val = xgs_rr(p, XGSPON_MAC_DBG_CAP_SETTING1);
	val &= ~(XGSPON_MAC_DBG_CAP1_FORCE_PLOAMD_BRO |
		 XGSPON_MAC_DBG_CAP1_FORCE_ALLOC_BRO);
	xgs_wr(p, XGSPON_MAC_DBG_CAP_SETTING1, val);

	if (airoha_is(p->eth, 7583)) {
		xgs_wr(p, XGSPON_MAC_BWMAP_LEN_LIMIT,
		       XGSPON_MAC_BWM_LEN_LIMIT_DEF);
		xgs_wr(p, XGSPON_MAC_DBG_BWM_CHK_CTRL,
		       XGSPON_MAC_BWM_CHK_CTRL_DEF);
	}
	if (airoha_is(p->eth, 7581, 7583)) {
		val = xgs_rr(p, XGSPON_MAC_DBG_RESYNC);
		val |= XGSPON_MAC_DBG_TX_LATE_RESYNC_EN;
		xgs_wr(p, XGSPON_MAC_DBG_RESYNC, val);
	}
	xgs_config_dying_gasp_hw(p, p->dying_gasp_hw_en);

	for (i = 0; i < XGSPON_MAC_TCONTS; i++) {
		xgs_wr(p, XGSPON_MAC_TCONT_ID_CFG,
		       XGSPON_MAC_TCONT_WRITE |
		       FIELD_PREP(XGSPON_MAC_TCONT_INDEX, i) |
		       XGSPON_PLOAM_ONU_ID_UNASSIGNED);
		ret = xgs_wait_bits(p, XGSPON_MAC_TCONT_ID_STS,
				    XGSPON_MAC_CMD_DONE,
				    XGSPON_MAC_CMD_TIMEOUT_US);
		if (ret)
			return ret;
	}

	xgs_wr(p, XGSPON_MAC_MIB_TBL_CONFIG, XGSPON_MAC_TABLE_START);
	xgs_wr(p, XGSPON_MAC_GPIDX_TBL_INIT, XGSPON_MAC_TABLE_START);
	xgs_wait_bits(p, XGSPON_MAC_MIB_TBL_CONFIG, XGSPON_MAC_TABLE_DONE,
		      XGSPON_MAC_TABLE_TIMEOUT_US);
	xgs_wait_bits(p, XGSPON_MAC_GPIDX_TBL_INIT, XGSPON_MAC_TABLE_DONE,
		      XGSPON_MAC_TABLE_TIMEOUT_US);
	xgs_gpidx_write(p, 0, 0);
	xgs_wr(p, XGSPON_MAC_MIB_CTRL, XGSPON_MAC_MIB_EN);

	p->xgs_onu_id = XGSPON_PLOAM_ONU_ID_UNASSIGNED;
	return xgs_integrity_init(p);
}

static int xgs_ploam_reset(struct xpon_device *xpon)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	int ret;

	mutex_lock(&p->lock);
	ret = xgs_hw_prepare(p, true);
	mutex_unlock(&p->lock);
	return ret;
}

static int xgs_ploam_set_state(struct xpon_device *xpon,
			       enum xgspon_state state)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	enum xgspon_state prev_state;
	bool tx = (state == XGSPON_O2_3 || state == XGSPON_O4 ||
		   state == XGSPON_O5);

	mutex_lock(&p->lock);
	prev_state = p->xgs_state;
	p->xgs_state = state;
	if (state == XGSPON_O6) {
		p->xgs_o6_prof_vld = xgs_rr(p, XGSPON_MAC_US_PROF_VLD);
		p->xgs_o6_cur_kidx = xgs_rr(p, XGSPON_MAC_CUR_KIDX);
		p->xgs_from_o6 = true;
		p->xgs_o5 = false;
		xgs_wr(p, XGSPON_MAC_MBI_MPI_STOP, XGSPON_MAC_STOP_MASK);
		xgs_wr(p, XGSPON_MAC_ACTIVATION_ST, state);
		xgs_wr(p, XGSPON_MAC_PLOAMU_CTRL, XGSPON_MAC_PLOAMU_SW_CTRL);
		mutex_unlock(&p->lock);
		return 0;
	}

	xgs_wr(p, XGSPON_MAC_MBI_MPI_STOP,
	       (state == XGSPON_O5) ? 0 :
	       (tx ? (XGSPON_MAC_MBI_RX_STOP | XGSPON_MAC_MBI_TX_STOP) :
		     XGSPON_MAC_STOP_MASK));
	xgs_wr(p, XGSPON_MAC_ACTIVATION_ST, state);
	xgs_wr(p, XGSPON_MAC_PLOAMU_CTRL, tx ? 0 : XGSPON_MAC_PLOAMU_SW_CTRL);

	if (state == XGSPON_O5 && p->xgs_from_o6) {
		u32 kidx = XGSPON_MAC_SW_SET_OIK_EN | XGSPON_MAC_SW_SET_PIK_EN;

		if (p->xgs_o6_cur_kidx & XGSPON_MAC_OIK_INDEX)
			kidx |= XGSPON_MAC_SW_SET_OIK_IDX;
		if (p->xgs_o6_cur_kidx & XGSPON_MAC_PIK_INDEX)
			kidx |= XGSPON_MAC_SW_SET_PIK_IDX;

		xgs_wr(p, XGSPON_MAC_US_PROF_VLD, p->xgs_o6_prof_vld);
		xgs_wr(p, XGSPON_MAC_SW_SET_KIDX, kidx);
		xgs_sw_resync(p);
		p->xgs_from_o6 = false;
		dev_info(p->dev, "XGS-PON Type-B recovery complete (O6->O5)\n");
	} else if (state == XGSPON_O5 && prev_state == XGSPON_O4) {
		u32 resync = 0;

		/*
		 * Wait at least two XG-PON frame boundaries (250 us) and poll
		 * TX_SYNC_RDY so the MAC latches EqD and O5 state before
		 * queueing the ranging ACK.
		 */
		usleep_range(250, 400);
		if (read_poll_timeout(xgs_rr, resync,
				      resync & XGSPON_MAC_DBG_TX_SYNC_RDY,
				      10, XGSPON_MAC_CMD_TIMEOUT_US, false,
				      p, XGSPON_MAC_DBG_RESYNC))
			dev_warn_ratelimited(p->dev,
					     "xgspon: tx_sync_rdy timeout on O4->O5\n");
	} else if (state == XGSPON_O1 || state == XGSPON_O2_3 ||
		   state == XGSPON_O7) {
		p->xgs_from_o6 = false;
	}

	p->xgs_o5 = (state == XGSPON_O5);
	if (state == XGSPON_O5)
		xgs_config_dying_gasp_hw(p, p->dying_gasp_hw_en);

	if (state == XGSPON_O7)
		xgs_wr(p, XGSPON_MAC_INT_ENABLE,
		       p->started ? XGSPON_MAC_INT_PLOAMD : 0);
	else
		xgs_wr(p, XGSPON_MAC_INT_ENABLE,
		       p->started ? XGSPON_MAC_INT_MASK : 0);
	mutex_unlock(&p->lock);
	return 0;
}

static int xgs_ploam_set_profile(struct xpon_device *xpon,
				 const struct xgspon_ploam_burst_profile *prof)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	bool pon_tag_changed;
	u32 reg, val, shift;
	int ret;

	if (prof->index >= 4)
		return -EINVAL;

	mutex_lock(&p->lock);
	val = xgs_rr(p, XGSPON_MAC_US_PROF_VLD);
	val &= ~BIT(prof->index * 8);
	xgs_wr(p, XGSPON_MAC_US_PROF_VLD, val);

	reg = XGSPON_MAC_PROF_LEN + (prof->index / 2) * 4;
	shift = (prof->index % 2) * 16;
	val = xgs_rr(p, reg) & ~(0xffffU << shift);
	val |= (prof->preamble_len * prof->preamble_repeat +
		prof->delimiter_len) << shift;
	xgs_wr(p, reg, val);

	pon_tag_changed = memcmp(p->xgs_pon_tag, prof->pon_tag,
				 sizeof(p->xgs_pon_tag)) != 0;
	xgs_wr(p, XGSPON_MAC_PON_TAG, get_unaligned_be32(prof->pon_tag + 4));
	xgs_wr(p, XGSPON_MAC_PON_TAG + 4, get_unaligned_be32(prof->pon_tag));
	if (pon_tag_changed) {
		memcpy(p->xgs_pon_tag, prof->pon_tag, sizeof(p->xgs_pon_tag));
		if (p->xgs_state == XGSPON_O2_3) {
			ret = xgs_derive_session_keys(p, false);
			if (ret)
				dev_warn(p->dev,
					 "XGS-PON key re-derivation on PON_TAG change failed: %d\n",
					 ret);
		}
	}

	shift = prof->index * 8;
	val = xgs_rr(p, XGSPON_MAC_US_PROF_VLD) & ~(0xffU << shift);
	val |= (1U | ((u32)prof->version << 4)) << shift;
	xgs_wr(p, XGSPON_MAC_US_PROF_VLD, val);
	mutex_unlock(&p->lock);
	return 0;
}

static int xgs_ploam_set_onu_id(struct xpon_device *xpon, u16 onu_id)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	mutex_lock(&p->lock);
	p->xgs_onu_id = onu_id;
	xgs_wr(p, XGSPON_MAC_ONU_ID, XGSPON_MAC_ONU_VALID | onu_id);
	mutex_unlock(&p->lock);
	return 0;
}

static void xgs_write_eqd(struct airoha_xpon *p, u32 eqd)
{
	u32 hw_eqd = (p->mode.tech == XPON_TECH_XGPON) ? eqd : (eqd << 2);

	xgs_wr(p, XGSPON_MAC_EQD, hw_eqd);
}

static int xgs_ploam_set_eqd(struct xpon_device *xpon, u32 eqd)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	u32 prev;

	mutex_lock(&p->lock);
	if (p->mode.tech != XPON_TECH_XGPON && eqd > U32_MAX / 4) {
		mutex_unlock(&p->lock);
		return -ERANGE;
	}
	prev = p->xgs_eqd;
	p->xgs_eqd = eqd;
	xgs_write_eqd(p, eqd);
	if (p->xgs_o5 && prev && abs_diff(eqd, prev) > 32)
		xgs_sw_resync(p);
	mutex_unlock(&p->lock);
	return 0;
}

static void xgs_write_uc_key(struct airoha_xpon *p, unsigned int slot,
			     const u8 key[XGSPON_PLOAM_KEY_LEN_AES128])
{
	u32 base = slot ? XGSPON_MAC_AES_UC_IDX1_KEY :
			  XGSPON_MAC_AES_UC_IDX0_KEY;
	int i;

	for (i = 0; i < 4; i++)
		xgs_wr(p, base + i * 4,
		       key ? get_unaligned_be32(key + (3 - i) * 4) : 0);
}

static void xgs_read_active_kek(struct airoha_xpon *p,
				u8 kek[XGSPON_PLOAM_KEY_LEN_AES128])
{
	bool use_default = !!(xgs_rr(p, XGSPON_MAC_CUR_KIDX) &
			      XGSPON_MAC_PIK_INDEX);
	u32 base = use_default ? XGSPON_MAC_KEK1 : XGSPON_MAC_KEK0;
	int i;

	for (i = 0; i < 4; i++)
		put_unaligned_be32(xgs_rr(p, base + i * 4), kek + (3 - i) * 4);
}

/*
 * RFC 4493 AES-128-CMAC over the 32-byte Key_Name input
 * (encryption_key || "3141592653589793"), G.9807.1 Table C.11.26.
 */
static void xgs_aes128_cmac_key_name(const struct crypto_aes_ctx *ctx,
				     const u8 key[XGSPON_PLOAM_KEY_LEN_AES128],
				     u8 out[XGSPON_PLOAM_KEY_LEN_AES128])
{
	static const u8 zero[16] = {};
	static const u8 c[XGSPON_PLOAM_KEY_NAME_CONSTANT_LEN] =
		XGSPON_PLOAM_KEY_NAME_CONSTANT;
	u8 l[16], k1[16], x1[16], m2[16];
	u8 carry = 0;
	int i;

	aes_encrypt(ctx, l, zero);
	for (i = 15; i >= 0; i--) {
		k1[i] = (l[i] << 1) | carry;
		carry = l[i] >> 7;
	}
	if (l[0] & 0x80)
		k1[15] ^= 0x87;

	aes_encrypt(ctx, x1, key);
	for (i = 0; i < 16; i++)
		m2[i] = x1[i] ^ c[i] ^ k1[i];
	aes_encrypt(ctx, out, m2);

	memzero_explicit(l, sizeof(l));
	memzero_explicit(k1, sizeof(k1));
	memzero_explicit(x1, sizeof(x1));
	memzero_explicit(m2, sizeof(m2));
}

static int xgs_ploam_key_report(struct xpon_device *xpon,
				const struct xgspon_ploam_key_control *req,
				struct xgspon_ploam_key_report *rep)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	u8 kek[XGSPON_PLOAM_KEY_LEN_AES128];
	struct crypto_aes_ctx ctx;
	unsigned int slot, other;
	u32 vld, ctrl;
	int ret = 0;

	if (req->key_index != XGSPON_PLOAM_KEY_INDEX_FIRST &&
	    req->key_index != XGSPON_PLOAM_KEY_INDEX_SECOND)
		return -EINVAL;

	if (req->key_length != XGSPON_PLOAM_KEY_LEN_AES128)
		return -EOPNOTSUPP;

	slot = req->key_index - 1;
	other = 1 - slot;

	mutex_lock(&p->lock);
	xgs_read_active_kek(p, kek);
	ret = aes_expandkey(&ctx, kek, sizeof(kek));
	if (ret)
		goto out;

	switch (req->control) {
	case XGSPON_PLOAM_KEY_CONTROL_GENERATE:
		get_random_bytes(p->xgs_uc_key[slot],
				 XGSPON_PLOAM_KEY_LEN_AES128);
		p->xgs_uc_key_valid[slot] = true;
		xgs_write_uc_key(p, slot, p->xgs_uc_key[slot]);

		vld = xgs_rr(p, XGSPON_MAC_DS_AES_KEY_VLD);
		vld |= slot ? XGSPON_MAC_DS_AES_UC_IDX1_VLD :
			      XGSPON_MAC_DS_AES_UC_IDX0_VLD;
		xgs_wr(p, XGSPON_MAC_DS_AES_KEY_VLD, vld);

		aes_encrypt(&ctx, rep->key, p->xgs_uc_key[slot]);
		rep->len = XGSPON_PLOAM_KEY_LEN_AES128;
		rep->type = XGSPON_PLOAM_KEY_REPORT_TYPE_NEW;
		rep->index = req->key_index;
		rep->num = XGSPON_PLOAM_KEY_FRAGMENT_FIRST;
		break;

	case XGSPON_PLOAM_KEY_CONTROL_CONFIRM:
		if (!p->xgs_uc_key_valid[slot]) {
			ret = -EINVAL;
			goto out;
		}

		/* Select TX key index first, then assert valid (mirrors SDK). */
		xgs_wr(p, XGSPON_MAC_INT_STATUS,
		       XGSPON_MAC_INT_US_KEY_SWITCH_DONE);
		ctrl = xgs_rr(p, XGSPON_MAC_US_AES_KEY_CTRL);
		if (slot)
			ctrl |= XGSPON_MAC_US_AES_KEY_IDX;
		else
			ctrl &= ~XGSPON_MAC_US_AES_KEY_IDX;
		xgs_wr(p, XGSPON_MAC_US_AES_KEY_CTRL, ctrl);
		ctrl |= XGSPON_MAC_US_AES_KEY_VLD;
		xgs_wr(p, XGSPON_MAC_US_AES_KEY_CTRL, ctrl);
		if (!xgs_wait_bits(p, XGSPON_MAC_INT_STATUS,
				   XGSPON_MAC_INT_US_KEY_SWITCH_DONE,
				   XGSPON_MAC_CMD_TIMEOUT_US))
			xgs_wr(p, XGSPON_MAC_INT_STATUS,
			       XGSPON_MAC_INT_US_KEY_SWITCH_DONE);

		/* Invalidate and scrub the previous unicast key slot. */
		vld = xgs_rr(p, XGSPON_MAC_DS_AES_KEY_VLD);
		vld &= ~(other ? XGSPON_MAC_DS_AES_UC_IDX1_VLD :
				 XGSPON_MAC_DS_AES_UC_IDX0_VLD);
		xgs_wr(p, XGSPON_MAC_DS_AES_KEY_VLD, vld);
		xgs_write_uc_key(p, other, NULL);
		memzero_explicit(p->xgs_uc_key[other],
				 XGSPON_PLOAM_KEY_LEN_AES128);
		p->xgs_uc_key_valid[other] = false;

		xgs_aes128_cmac_key_name(&ctx, p->xgs_uc_key[slot], rep->key);
		rep->len = XGSPON_PLOAM_KEY_LEN_AES128;
		rep->type = XGSPON_PLOAM_KEY_REPORT_TYPE_EXISTING;
		rep->index = req->key_index;
		rep->num = XGSPON_PLOAM_KEY_FRAGMENT_FIRST;
		break;

	default:
		ret = -EINVAL;
		break;
	}

out:
	mutex_unlock(&p->lock);
	memzero_explicit(&ctx, sizeof(ctx));
	memzero_explicit(kek, sizeof(kek));
	return ret;
}

static int xgs_ploam_key_clear(struct xpon_device *xpon, u8 key_index)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	u32 vld;

	mutex_lock(&p->lock);
	vld = xgs_rr(p, XGSPON_MAC_DS_AES_KEY_VLD);

	if (key_index == 0 || key_index == XGSPON_PLOAM_KEY_INDEX_FIRST) {
		vld &= ~XGSPON_MAC_DS_AES_UC_IDX0_VLD;
		xgs_write_uc_key(p, 0, NULL);
		memzero_explicit(p->xgs_uc_key[0], XGSPON_PLOAM_KEY_LEN_AES128);
		p->xgs_uc_key_valid[0] = false;
	}
	if (key_index == 0 || key_index == XGSPON_PLOAM_KEY_INDEX_SECOND) {
		vld &= ~XGSPON_MAC_DS_AES_UC_IDX1_VLD;
		xgs_write_uc_key(p, 1, NULL);
		memzero_explicit(p->xgs_uc_key[1], XGSPON_PLOAM_KEY_LEN_AES128);
		p->xgs_uc_key_valid[1] = false;
	}
	xgs_wr(p, XGSPON_MAC_DS_AES_KEY_VLD, vld);
	if (key_index == 0)
		xgs_wr(p, XGSPON_MAC_US_AES_KEY_CTRL, 0);
	mutex_unlock(&p->lock);
	return 0;
}

/*
 * XGS-PON 10G TX SW resync on tx_late_start_err
 * (mirrors SDK gponDevSwResyncCompleteProcess()).
 */
static void xgs_sw_resync(struct airoha_xpon *p)
{
	unsigned long flags;
	u32 prof_vld, val;

	lockdep_assert_held(&p->lock);
	if (!READ_ONCE(p->started))
		return;

	prof_vld = xgs_rr(p, XGSPON_MAC_US_PROF_VLD);
	xgs_wr(p, XGSPON_MAC_US_PROF_VLD,
	       prof_vld & ~XGSPON_MAC_US_PROF_VLD_MASK);

	spin_lock_irqsave(&p->mbi_lock, flags);
	val = xgs_rr(p, XGSPON_MAC_MBI_MPI_STOP);
	val |= XGSPON_MAC_MBI_TX_STOP;
	xgs_wr(p, XGSPON_MAC_MBI_MPI_STOP, val);
	val |= XGSPON_MAC_MPI_TX_STOP;
	xgs_wr(p, XGSPON_MAC_MBI_MPI_STOP, val);
	spin_unlock_irqrestore(&p->mbi_lock, flags);

	if (p->xgs_eqd)
		xgs_write_eqd(p, p->xgs_eqd);

	val = xgs_rr(p, XGSPON_MAC_DBG_RESYNC);
	val |= XGSPON_MAC_DBG_SW_RESYNC_EN | XGSPON_MAC_DBG_SW_RESYNC_START;
	xgs_wr(p, XGSPON_MAC_DBG_RESYNC, val);
	(void)read_poll_timeout(xgs_rr, val, val & XGSPON_MAC_DBG_TX_SYNC_RDY,
				10, XGSPON_MAC_CMD_TIMEOUT_US, false,
				p, XGSPON_MAC_DBG_RESYNC);

	spin_lock_irqsave(&p->mbi_lock, flags);
	val = xgs_rr(p, XGSPON_MAC_MBI_MPI_STOP) & ~XGSPON_MAC_MPI_TX_STOP;
	xgs_wr(p, XGSPON_MAC_MBI_MPI_STOP, val);
	spin_unlock_irqrestore(&p->mbi_lock, flags);

	if (read_poll_timeout(xgs_rr, val, val & XGSPON_MAC_DBG_TX_SYNC_RDY,
			      10, 200, false, p, XGSPON_MAC_DBG_RESYNC))
		dev_warn_ratelimited(p->dev,
				     "xgspon: tx_sync_rdy timeout during sw resync\n");

	spin_lock_irqsave(&p->mbi_lock, flags);
	val = xgs_rr(p, XGSPON_MAC_MBI_MPI_STOP) & ~XGSPON_MAC_MBI_TX_STOP;
	xgs_wr(p, XGSPON_MAC_MBI_MPI_STOP, val);
	spin_unlock_irqrestore(&p->mbi_lock, flags);

	xgs_wr(p, XGSPON_MAC_US_PROF_VLD, prof_vld);
}

static int xgs_ploam_send_up(struct xpon_device *xpon,
			     const u8 body[XGSPON_PLOAM_BODY_LEN],
			     bool registered)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	u32 words[XGSPON_MAC_TX_WORDS], avail, kidx;
	int i;

	avail = FIELD_GET(XGSPON_MAC_FIFO_COUNT,
			  xgs_rr(p, XGSPON_MAC_PLOAMU_FIFO_STS));
	if (avail < XGSPON_MAC_TX_WORDS)
		return -EAGAIN;

	kidx = xgs_rr(p, XGSPON_MAC_CUR_KIDX) & XGSPON_MAC_PIK_INDEX;
	airoha_xgspon_fifo_encode(words, body, !!kidx);
	for (i = 0; i < XGSPON_MAC_TX_WORDS; i++)
		xgs_wr(p, XGSPON_MAC_PLOAMU_WDATA, words[i]);
	xpon_diag_frame(xpon, true, XPON_DIAG_FRAME_XGS_PLOAM,
			get_unaligned_be16(body), body, XGSPON_PLOAM_BODY_LEN,
			NULL);
	return 0;
}

static int xgs_set_tcont_hw(struct airoha_xpon *p, u16 slot, u16 alloc_id,
			    bool valid)
{
	struct net_device *ndev = xpon_device_netdev(p->xpon);
	u32 cmd;
	int ret;

	if (slot >= XGSPON_MAC_TCONTS)
		return -EINVAL;

	if (!valid && ndev) {
		airoha_eth_set_xpon_tcont_channel(ndev, slot, false);
		udelay(1000);
	}

	cmd = XGSPON_MAC_TCONT_WRITE | FIELD_PREP(XGSPON_MAC_TCONT_INDEX, slot) |
	      (valid ? (XGSPON_MAC_TCONT_VALID | alloc_id) :
		       XGSPON_PLOAM_ONU_ID_UNASSIGNED);
	xgs_wr(p, XGSPON_MAC_TCONT_ID_CFG, cmd);
	ret = xgs_wait_bits(p, XGSPON_MAC_TCONT_ID_STS, XGSPON_MAC_CMD_DONE,
			    XGSPON_MAC_CMD_TIMEOUT_US);
	if (ret)
		return ret;

	if (!valid) {
		if (airoha_is(p->eth, 7583)) {
			xgs_wr(p, XGSPON_MAC_TX_FCS_TBL_CLEAR,
			       XGSPON_MAC_TX_FCS_CLR_EN |
			       FIELD_PREP(XGSPON_MAC_TX_FCS_CLR_TCONT_MASK, slot));
			xgs_wait_bits(p, XGSPON_MAC_TX_FCS_TBL_CLEAR,
				      XGSPON_MAC_TX_FCS_CLR_DONE,
				      XGSPON_MAC_CMD_TIMEOUT_US);
		} else {
			xgs_wr(p, XGSPON_MAC_G_TX_FCS_TBL_INIT,
			       xgs_rr(p, XGSPON_MAC_G_TX_FCS_TBL_INIT) |
			       XGSPON_MAC_TABLE_START);
			xgs_wait_bits(p, XGSPON_MAC_G_TX_FCS_TBL_INIT,
				      XGSPON_MAC_TABLE_DONE,
				      XGSPON_MAC_CMD_TIMEOUT_US);
		}
		if (ndev) {
			airoha_eth_xpon_retire_channel(ndev, slot);
			airoha_ppe_xpon_purge_channel(p->eth, slot);
		}
	} else if (ndev) {
		airoha_eth_set_xpon_tcont_channel(ndev, slot, true);
	}
	return 0;
}

static int xgs_read_gem_hw(struct airoha_xpon *p, u16 gem_port_id,
			   bool *valid, bool *unicast, bool *encrypt)
{
	u32 sts;

	xgs_wr(p, XGSPON_MAC_GEM_PORT_CFG, gem_port_id);
	udelay(1);
	if (xgs_wait_bits(p, XGSPON_MAC_GEM_PORT_STS, XGSPON_MAC_CMD_DONE,
			  XGSPON_MAC_CMD_TIMEOUT_US))
		return -ETIMEDOUT;

	sts = xgs_rr(p, XGSPON_MAC_GEM_PORT_STS);
	*valid = !!(sts & XGSPON_MAC_GEM_STS_VALID);
	*unicast = !!(sts & XGSPON_MAC_GEM_STS_UNICAST);
	*encrypt = !!(sts & XGSPON_MAC_GEM_STS_ENCRYPT);
	return 0;
}

static int xgs_set_gem_hw(struct airoha_xpon *p, u16 gem_port_id,
			  bool valid, bool encrypt, bool unicast)
{
	u32 cmd = XGSPON_MAC_GEM_WRITE | gem_port_id;
	int ret;

	if (valid)
		cmd |= XGSPON_MAC_GEM_VALID;
	if (unicast)
		cmd |= XGSPON_MAC_GEM_UNICAST;
	if (encrypt)
		cmd |= XGSPON_MAC_GEM_ENCRYPT;
	xgs_wr(p, XGSPON_MAC_GEM_PORT_CFG, cmd);
	ret = xgs_wait_bits(p, XGSPON_MAC_GEM_PORT_STS, XGSPON_MAC_CMD_DONE,
			    XGSPON_MAC_CMD_TIMEOUT_US);
	if (!ret && p->xgs_valid_gems) {
		bool prev_valid = test_bit(gem_port_id, p->xgs_valid_gems);

		if (prev_valid != valid) {
			if (valid)
				__set_bit(gem_port_id, p->xgs_valid_gems);
			else
				__clear_bit(gem_port_id, p->xgs_valid_gems);
			xgs_gpidx_sync_from(p, gem_port_id);
		}
	}
	return ret;
}

static void xgs_irq_work_fn(struct work_struct *work)
{
	struct airoha_xpon *p = container_of(work, struct airoha_xpon,
					     xgs_irq_work);
	int budget = 64;

	if (atomic_xchg(&p->xgs_tx_resync, 0) && READ_ONCE(p->started)) {
		if (time_after_eq(jiffies, p->xgs_resync_next)) {
			p->xgs_resync_next = jiffies + msecs_to_jiffies(200);
			dev_warn_ratelimited(p->dev,
					     "xgspon: tx_late_start_err, running sw resync\n");
			mutex_lock(&p->lock);
			xgs_sw_resync(p);
			mutex_unlock(&p->lock);
		}
	}

	if (atomic_xchg(&p->xgs_mbi_recover, 0) && READ_ONCE(p->started)) {
		unsigned long flags;
		u32 val;

		mutex_lock(&p->lock);
		if (p->xgs_o5) {
			dev_warn_ratelimited(p->dev,
					     "xgspon: repeated RX MBI FIFO overrun, recovering MBI RX path\n");
			spin_lock_irqsave(&p->mbi_lock, flags);
			val = xgs_rr(p, XGSPON_MAC_MBI_MPI_STOP);
			xgs_wr(p, XGSPON_MAC_MBI_MPI_STOP,
			       val | XGSPON_MAC_MBI_RX_STOP);
			spin_unlock_irqrestore(&p->mbi_lock, flags);

			usleep_range(250, 400);
			xgs_wr(p, XGSPON_MAC_FIFO_ERR_STS,
			       XGSPON_MAC_FIFO_RX_MBI_OVR_MASK);

			spin_lock_irqsave(&p->mbi_lock, flags);
			val = xgs_rr(p, XGSPON_MAC_MBI_MPI_STOP) &
			      ~XGSPON_MAC_MBI_RX_STOP;
			xgs_wr(p, XGSPON_MAC_MBI_MPI_STOP, val);
			spin_unlock_irqrestore(&p->mbi_lock, flags);

			xgs_sw_resync(p);
		}
		mutex_unlock(&p->lock);
	}

	if (atomic_xchg(&p->xgs_reg_sent, 0) && READ_ONCE(p->started))
		xpon_ploam_xgs_registration_sent(p->xpon);

	while (budget--) {
		u32 words[XGSPON_MAC_RX_WORDS];
		u8 body[XGSPON_PLOAM_BODY_LEN];
		u32 used;
		int i;

		used = FIELD_GET(XGSPON_MAC_FIFO_COUNT,
				 xgs_rr(p, XGSPON_MAC_PLOAMD_FIFO_STS));
		if (used < XGSPON_MAC_RX_WORDS)
			break;
		for (i = 0; i < XGSPON_MAC_RX_WORDS; i++)
			words[i] = xgs_rr(p, XGSPON_MAC_PLOAMD_RDATA);
		airoha_xgspon_fifo_decode(body, words);
		xpon_diag_frame(p->xpon, false, XPON_DIAG_FRAME_XGS_PLOAM,
				get_unaligned_be16(body), body, sizeof(body),
				NULL);
		xpon_ploam_xgs_rx(p->xpon, body, sizeof(body), p->xgs_keys_ready);
	}
}

/* ---------------- EPON / XEPON MAC Hardware Operations ---------------- */

static u32 epon_llid_off(struct airoha_xpon *p, int idx)
{
	if (AIROHA_XGSPON(p->eth) && idx >= 8)
		return XEPON_EN7580_LLID8_STS + (idx - 8) * 4;
	return EPON_LLID0_DSCVRY_STS + idx * 4;
}

static void epon_llid_decrypt(struct airoha_xpon *p, unsigned int idx,
			      bool enable, bool aes)
{
	u32 reg = idx < 8 ? EPON_LLID0_3_CFG + (idx / 4) * 4 :
		XEPON_EN7580_LLID8_11_CFG + ((idx - 8) / 4) * 4;
	u32 shift = (idx % 4) * 8;
	u32 mask = GENMASK(2, 1) << shift;
	u32 value;

	value = epon_rr(p, reg) & ~mask;
	if (enable) {
		value |= BIT(2) << shift;
		if (aes)
			value |= BIT(1) << shift;
	}
	epon_wr(p, reg, value);
}

static void epon_llid_set_fec(struct airoha_xpon *p, unsigned int idx, bool enable)
{
	struct net_device *ndev = xpon_device_netdev(p->xpon);
	u32 reg = idx < 8 ? EPON_LLID0_3_CFG + (idx / 4) * 4 :
		XEPON_EN7580_LLID8_11_CFG + ((idx - 8) / 4) * 4;
	u32 bit = BIT(3) << ((idx % 4) * 8);
	u32 value = epon_rr(p, reg);

	if (enable)
		value |= bit;
	else
		value &= ~bit;
	epon_wr(p, reg, value);

	if (ndev)
		airoha_eth_xpon_set_epon_fec_mode(ndev, idx, enable,
			p->xepon_wan_mode == XPON_SCU_WAN_MODE_XEPON_10G_10G);
}

static bool epon_llid_get_fec(struct airoha_xpon *p, unsigned int idx)
{
	u32 reg = idx < 8 ? EPON_LLID0_3_CFG + (idx / 4) * 4 :
		XEPON_EN7580_LLID8_11_CFG + ((idx - 8) / 4) * 4;
	u32 bit = BIT(3) << ((idx % 4) * 8);

	return !!(epon_rr(p, reg) & bit);
}

static bool epon_llid_any_decrypt(struct airoha_xpon *p)
{
	unsigned int i;

	for (i = 0; i < ieee_llid_count(p); i++) {
		u32 reg = i < 8 ? EPON_LLID0_3_CFG + (i / 4) * 4 :
			XEPON_EN7580_LLID8_11_CFG + ((i - 8) / 4) * 4;
		u32 bit = BIT(2) << ((i % 4) * 8);

		if (p->llid[i].valid && (epon_rr(p, reg) & bit))
			return true;
	}
	return false;
}

static void epon_derive_llid_mac(const u8 base[ETH_ALEN], unsigned int idx,
				 u8 out[ETH_ALEN])
{
	u32 nic = ((u32)base[3] << 16) | ((u32)base[4] << 8) | base[5];

	nic = (nic + idx) & 0xffffff;
	out[0] = base[0];
	out[1] = base[1];
	out[2] = base[2];
	out[3] = (nic >> 16) & 0xff;
	out[4] = (nic >> 8) & 0xff;
	out[5] = nic & 0xff;
}

static int epon_program_mac(struct airoha_xpon *p, int idx, const u8 mac[ETH_ALEN])
{
	u32 lo = get_unaligned_be32(&mac[2]);
	u32 hi = get_unaligned_be16(&mac[0]);
	u32 mask = ieee_llid_count(p) - 1;
	u32 cfg = MAC_ADDR_RWCMD | ((idx & mask) << MAC_ADDR_LLID_SHIFT);
	u32 val;

	if (read_poll_timeout_atomic(epon_rr, val, !(val & MAC_ADDR_DONE),
				     1, 1000, false, p, EPON_MAC_ADDR_CFG))
		return -ETIMEDOUT;
	epon_wr(p, EPON_MAC_ADDR_VALUE, lo);
	epon_wr(p, EPON_MAC_ADDR_CFG, cfg);
	if (read_poll_timeout_atomic(epon_rr, val, !(val & MAC_ADDR_DONE),
				     1, 1000, false, p, EPON_MAC_ADDR_CFG))
		return -ETIMEDOUT;
	epon_wr(p, EPON_MAC_ADDR_VALUE, hi);
	epon_wr(p, EPON_MAC_ADDR_CFG, cfg | MAC_ADDR_DW_IDX);
	return read_poll_timeout_atomic(epon_rr, val, !(val & MAC_ADDR_DONE),
					1, 1000, false, p, EPON_MAC_ADDR_CFG);
}

/* All MPCP commands share one hardware mailbox. Caller holds epon_lock. */
static void epon_send_ack(struct airoha_xpon *p)
{
	int i;

	if (p->epon_reset_pending || p->epon_cmd_llid >= 0 ||
	    !(epon_rr(p, EPON_LLID_DSCVRY_CTRL) & DSCVRY_MPCP_CMD_DONE))
		return;
	for (i = 0; i < ieee_llid_count(p); i++) {
		if (p->llid[i].phase != AIROHA_EPON_ACK_PENDING ||
		    test_bit(i, &p->epon_retire_mask) ||
		    test_bit(i, &p->epon_report_mask))
			continue;
		p->epon_cmd_llid = i;
		p->epon_cmd_deadline = jiffies + msecs_to_jiffies(EPON_MPCP_RETRY_MS);
		p->llid[i].phase = AIROHA_EPON_ACK_SENT;
		p->llid[i].deadline = jiffies + msecs_to_jiffies(EPON_MPCP_RETRY_MS);
		epon_wr(p, EPON_LLID_DSCVRY_CTRL,
			DSCVRY_MPCP_ACK | DSCVRY_RGSTR_ACK_FLG | i);
		break;
	}
}

static void epon_invalidate_llid(struct airoha_xpon *p, int idx, bool denied)
{
	struct airoha_xpon_llid *l = &p->llid[idx];

	if (l->valid)
		p->registered_llids--;
	l->valid = false;
	l->value = 0;
	l->phase = AIROHA_EPON_WAIT;
	l->state = l->admin_enabled ? XPON_LINK_REGISTERING : XPON_LINK_DISABLED;
	l->deadline = jiffies + (denied ? msecs_to_jiffies(EPON_MPCP_SILENT_MS) : 0);
	l->retry_gates = get_random_u32_below(8);
	set_bit(idx, &p->epon_retire_mask);
	set_bit(idx, &p->epon_rearm_mask);
	set_bit(idx, &p->epon_report_mask);
	schedule_work(&p->epon_retire_work);
}

static void epon_recover(struct airoha_xpon *p)
{
	int i;

	p->epon_cmd_llid = -1;
	p->epon_reset_pending = true;
	/* SDK recovery resets the MAC after draining its QDMA channels. */
	epon_wr(p, EPON_INT_EN, 0);
	if (AIROHA_XGSPON(p->eth))
		epon_wr(p, XEPON_EN7580_INT_EN3, 0);
	for (i = 0; i < ieee_llid_count(p); i++)
		epon_invalidate_llid(p, i, false);
}

static void epon_update_sync_time(struct airoha_xpon *p)
{
	u32 sync;

	/* SDK MPCP_SYNC_TIME_HANDLER(): retain the last nonzero OLT value. */
	sync = epon_rr(p, EPON_SYNC_TIME) & 0xffff;
	if (!sync)
		sync = p->epon_sync_time;
	sync = min_t(u32, sync, EPON_SYNC_TIME_MAX);
	epon_wr(p, EPON_SYNC_TIME, sync);
	if (!AIROHA_XGSPON(p->eth)) {
		u32 tmout = epon_rr(p, EPON_MPCP_TIMEOUT_INTVL) & ~GENMASK(31, 30);

		epon_wr(p, EPON_TRX_ADJUST_TIME1, 0x002ffff1 + (sync << 16));
		if (sync > 32)
			tmout |= BIT(30);
		epon_wr(p, EPON_MPCP_TIMEOUT_INTVL, tmout);
	}
	p->epon_sync_time = sync;
}

static void epon_config_dying_gasp_hw(struct airoha_xpon *p, bool enable)
{
	u32 count_mask = EPON_DYINGGSP_COUNT_MASK(p->eth);
	u32 dygsp = epon_rr(p, EPON_DYINGGSP_CFG);

	dygsp &= ~(EPON_DYINGGSP_FLAGS_MASK | EPON_DYINGGSP_HW_EN);
	dygsp |= EPON_DYINGGSP_FLAGS_DEFAULT;
	if (!(dygsp & count_mask))
		dygsp |= (3U << 8) & count_mask;
	if (enable)
		dygsp |= EPON_DYINGGSP_HW_EN;
	epon_wr(p, EPON_DYINGGSP_CFG, dygsp);
}

static void epon_send_local_deregister(struct airoha_xpon *p, int idx)
{
	u32 ctrl = epon_rr(p, EPON_LLID_DSCVRY_CTRL);

	if (p->epon_reset_pending || p->epon_cmd_llid >= 0 ||
	    !(ctrl & DSCVRY_MPCP_CMD_DONE))
		return;
	epon_wr(p, EPON_LLID_DSCVRY_CTRL,
		DSCVRY_MPCP_DEREG | DSCVRY_RGSTR_REQ_FLG |
		(idx & (ieee_llid_count(p) - 1)));
}

static int epon_hw_prepare(struct airoha_xpon *p)
{
	struct net_device *ndev = xpon_device_netdev(p->xpon);
	u32 cfg, int_en;
	int i, ret;

	epon_wr(p, EPON_INT_EN, 0);
	if (AIROHA_XGSPON(p->eth))
		epon_wr(p, XEPON_EN7580_INT_EN3, 0);

	ret = airoha_xpon_reset_mac(p);
	if (ret)
		return ret;

	if (AIROHA_XGSPON(p->eth)) {
		/*
		 * SDK epon_act.c reset order: program base timing registers
		 * after MAC reset, pulse SCU EPON logic reset, then apply
		 * mode-specific RTT / IPG / report settings after release.
		 */
		epon_wr(p, EPON_TRX_ADJUST_TIME1, 0xfff6);
		epon_wr(p, EPON_TRX_ADJUST_TIME2, EPON_TRX_ADJUST_TIME2_DEF);
		epon_wr(p, EPON_TXFETCH_CFG, 0x002a03e8);
		if (p->scu) {
			ret = regmap_set_bits(p->scu, XPON_SCU_SSR3,
					      XPON_SCU_EPON_LOGIC_RESET);
			if (ret)
				return ret;
			udelay(10);
			ret = regmap_clear_bits(p->scu, XPON_SCU_SSR3,
						XPON_SCU_EPON_LOGIC_RESET);
			if (ret)
				return ret;
			udelay(1);
		}
		cfg = epon_rr(p, EPON_GLB_CFG);
	} else {
		cfg = epon_rr(p, EPON_GLB_CFG);
		epon_wr(p, EPON_GLB_CFG, cfg | GLB_CFG_EPON_MAC_SW_RST);
		udelay(EPON_RESET_DELAY_US);
		cfg &= ~GLB_CFG_EPON_MAC_SW_RST;
	}
	epon_wr(p, EPON_GLB_CFG, cfg | GLB_CFG_RPT_TXPRI_CTRL);
	udelay(EPON_RESET_DELAY_US);

	if (!AIROHA_XGSPON(p->eth)) {
		/* Clear and seed default MPCP report FIFO per vendor eponMacSwReset(). */
		epon_wr(p, EPON_RPT_LEN, 0x100);
		for (i = 0; i < 8; i++)
			(void)epon_rr(p, EPON_RPT_LEN);
		epon_wr(p, EPON_RPT_LEN, 1);
		epon_wr(p, EPON_RPT_DATA, 0x0101a000);
		epon_wr(p, EPON_RPT_DATA, 0);
	}

	epon_wr(p, EPON_GRD_THRSHLD, EPON_GRD_THRSHLD_DEFAULT);
	if (AIROHA_XGSPON(p->eth)) {
		u32 v;

		if (p->xepon_wan_mode == XPON_SCU_WAN_MODE_XEPON_1G_1G) {
			v = epon_rr(p, EPON_TRX_ADJUST_TIME2);
			epon_wr(p, EPON_TRX_ADJUST_TIME2,
				(v & 0xffff0000) | EPON_TRX_ADJUST_TIME2_1G_10G_SOC);
		} else {
			v = epon_rr(p, XEPON_EN7580_TRX_ADJTIME4);
			epon_wr(p, XEPON_EN7580_TRX_ADJTIME4,
				(v & 0xffff) | (0xff90U << 16));
			if (p->xepon_wan_mode == XPON_SCU_WAN_MODE_XEPON_10G_10G) {
				v = epon_rr(p, XEPON_EN7580_TRX_ADJTIME3);
				epon_wr(p, XEPON_EN7580_TRX_ADJTIME3,
					(v & 0xffff0000) | 0x08);
			}
		}

		/* SDK default report method & IPG=8 for 10G SoCs */
		if (airoha_is(p->eth, 7581, 7583)) {
			writel(0xffff, p->epon_reg + XEPON_V2_RPT_BMAP);
			epon_wr(p, EPON_RPT_CFG, 0x1);
		} else if (p->xepon_wan_mode != XPON_SCU_WAN_MODE_XEPON_10G_10G) {
			v = readl(p->epon_reg + XEPON_EN7580_TXSCH_CFG);
			writel(v | XEPON_TXSCH_RPT_QSIZE_MGNT_SEL,
			       p->epon_reg + XEPON_EN7580_TXSCH_CFG);
			epon_wr(p, EPON_RPT_CFG, 0x1);
		} else {
			epon_wr(p, EPON_RPT_CFG, 0x1);
		}
		v = epon_rr(p, EPON_TX_CAL_CNST);
		epon_wr(p, EPON_TX_CAL_CNST,
			(v & ~EPON_TX_CAL_CNST_IPG_MASK) | EPON_IPG_10G_DEFAULT);
	} else {
		u32 cal_cnst = EPON_TX_CAL_CNST_DEFAULT;

		epon_wr(p, EPON_TRX_ADJUST_TIME1, EPON_TRX_ADJUST_TIME1_DEF);
		epon_wr(p, EPON_TRX_ADJUST_TIME2, EPON_TRX_ADJUST_TIME2_DEF);
		epon_wr(p, EPON_TXFETCH_CFG, EPON_TXFETCH_DEFAULT);
		epon_wr(p, EPON_LASER_ONOFF_TIME, EPON_LASER_ONOFF_DEFAULT);
		if (p->eth->soc->version == 0x7528)
			cal_cnst = 0x260c010c;
		cal_cnst = (cal_cnst & ~(EPON_TX_CAL_CNST_IPG_MASK |
					 EPON_TX_CAL_CNST_FEC_TAIL_MASK)) |
			   FIELD_PREP(EPON_TX_CAL_CNST_FEC_TAIL_MASK, 0x0c) |
			   EPON_IPG_1G_DEFAULT;
		epon_wr(p, EPON_TX_CAL_CNST, cal_cnst);
		epon_wr(p, EPON_RPT_CFG, 0x1);
		if (p->eth->soc->version == 0x7523 ||
		    p->eth->soc->version == 0x7552)
			epon_wr(p, EPON_SNF_MPCP_OAM_CTL, 0x382b0000);
	}

	cfg = epon_rr(p, EPON_GLB_CFG);
	cfg |= GLB_CFG_DISCV_BURST_EN;
	if (!AIROHA_XGSPON(p->eth))
		cfg |= GLB_CFG_LOC_CNT_SYNC_METHOD;
	if (p->eth->soc->version == 0x7528)
		cfg |= GLB_CFG_OAM_FAVOR_EN;
	cfg &= ~(GLB_CFG_MPCP_FWD | GLB_CFG_FCS_ERR_FWD |
		 GLB_CFG_TXMBI_STOP | GLB_CFG_RXMBI_STOP |
		 GLB_CFG_TXMPI_STOP | GLB_CFG_RXMPI_STOP);
	epon_wr(p, EPON_GLB_CFG, cfg);

	epon_wr(p, EPON_PENDING_GNT_NUM, EPON_PENDING_GNT_DEFAULT);
	epon_wr(p, EPON_MPCP_TIMEOUT_INTVL,
		AIROHA_XGSPON(p->eth) ?
		(EPON_MPCP_TMOUT_SHUT_DOWN_DISC | 0x1f4) :
		EPON_MPCP_TIMEOUT_DEFAULT);
	epon_wr(p, EPON_RPT_TIMEOUT_INTVL,
		AIROHA_XGSPON(p->eth) ? 0x10 : EPON_RPT_TIMEOUT_DEFAULT);
	epon_wr(p, EPON_MAX_FUTURE_GNT, EPON_MAX_FUTURE_GNT_DEFAULT);
	epon_wr(p, EPON_MIN_PROC_TIME, EPON_MIN_PROC_TIME_DEFAULT);

	epon_config_dying_gasp_hw(p, p->dying_gasp_hw_en);

	p->registered_llids = 0;
	p->epon_cmd_llid = -1;
	p->epon_next_llid = 0;
	p->epon_sync_time = EPON_SYNC_TIME_DEFAULT;
	p->epon_reset_pending = false;
	p->epon_rearm_mask = 0;
	p->epon_retire_mask = 0;
	p->epon_report_mask = 0;

	for (i = 0; i < ieee_llid_count(p); i++) {
		epon_llid_decrypt(p, i, false, false);
		p->llid[i].valid = false;
		p->llid[i].value = 0;
		p->llid[i].phase = AIROHA_EPON_WAIT;
		p->llid[i].deadline = jiffies;
		p->llid[i].retry_gates = get_random_u32_below(8);
		p->llid[i].state = p->llid[i].admin_enabled ?
			XPON_LINK_REGISTERING : XPON_LINK_DISABLED;
		if (ndev) {
			epon_derive_llid_mac(ndev->dev_addr, i,
					     p->llid[i].mac_addr);
			ret = epon_program_mac(p, i, p->llid[i].mac_addr);
			if (ret)
				return ret;
		}
		if (p->llid[i].admin_enabled) {
			u32 st = epon_rr(p, epon_llid_off(p, i));

			st &= ~(GENMASK(31, 30) | LLID_STS_VALID);
			st |= (1U << LLID_STS_DSCVRY_SHIFT);
			epon_wr(p, epon_llid_off(p, i), st);
		}
	}

	int_en = EPON_INT_DISCV_GATE | GENMASK(8, 1) | EPON_INT_MPCP_TIMEOUT |
		 EPON_INT_TIMEDRFT |
		 EPON_INT_REG_REQ_DONE | EPON_INT_REG_ACK_DONE;
	epon_wr(p, EPON_INT_STATUS, U32_MAX);
	epon_wr(p, EPON_INT_EN, int_en);
	if (AIROHA_XGSPON(p->eth)) {
		epon_wr(p, XEPON_EN7580_INT_STATUS3, GENMASK(23, 0));
		epon_wr(p, XEPON_EN7580_INT_EN3, GENMASK(23, 0));
	}
	return 0;
}

static void epon_report_prepared_llids(struct airoha_xpon *p)
{
	struct {
		bool admin;
		u8 mac[ETH_ALEN];
	} snap[XEPON_MAX_LLID];
	unsigned long flags;
	unsigned int count, i;

	spin_lock_irqsave(&p->epon_lock, flags);
	count = ieee_llid_count(p);
	for (i = 0; i < count; i++) {
		snap[i].admin = p->llid[i].admin_enabled;
		ether_addr_copy(snap[i].mac, p->llid[i].mac_addr);
	}
	spin_unlock_irqrestore(&p->epon_lock, flags);

	for (i = 0; i < count; i++) {
		if (snap[i].admin)
			xpon_report_llid(p->xpon, i + 1, 0, snap[i].mac,
					 XPON_LINK_REGISTERING, true, i);
	}
	xpon_report_registration(p->xpon, XPON_REGISTRATION_DISCOVERY);
}

static void epon_hw_stop(struct airoha_xpon *p)
{
	unsigned long flags;
	u32 stop_bits = GLB_CFG_TXMBI_STOP | GLB_CFG_RXMBI_STOP;
	u32 val;
	int i;

	epon_wr(p, EPON_INT_EN, 0);
	if (AIROHA_XGSPON(p->eth)) {
		epon_wr(p, XEPON_EN7580_INT_EN3, 0);
		epon_wr(p, XEPON_EN7580_INT_STATUS3, GENMASK(23, 0));
		stop_bits |= GLB_CFG_TXMPI_STOP | GLB_CFG_RXMPI_STOP;
	}
	epon_wr(p, EPON_INT_STATUS, U32_MAX);
	if (AIROHA_XGSPON(p->eth)) {
		u32 sts_reg = airoha_is(p->eth, 7581, 7583) ? XEPON_V2_GLB_STS1 :
						 XEPON_EN7580_GLB_STS;
		u32 done_mask = airoha_is(p->eth, 7581, 7583) ?
			(XEPON_V2_TXMBI_STOP_STS | XEPON_V2_TXMPI_STOP_STS) :
			(XEPON_EN7580_TXMBI_STOP_STS | XEPON_EN7580_TXMPI_STOP_STS);

		epon_wr(p, EPON_GLB_CFG, epon_rr(p, EPON_GLB_CFG) | stop_bits);
		read_poll_timeout_atomic(readl, val, (val & done_mask) == done_mask,
					 10, 1000, false, p->epon_reg + sts_reg);
	} else {
		/* Stop TXMBI first, then RXMBI, to drain in-flight frames cleanly. */
		epon_wr(p, EPON_GLB_CFG, epon_rr(p, EPON_GLB_CFG) | GLB_CFG_TXMBI_STOP);
		udelay(10);
		epon_wr(p, EPON_GLB_CFG, epon_rr(p, EPON_GLB_CFG) | GLB_CFG_RXMBI_STOP);
	}
	epon_wr(p, EPON_RPT_CFG, 0);
	if (AIROHA_XGSPON(p->eth)) {
		epon_wr(p, XEPON_EN7580_RPT_CFG2, 0);
		if (!airoha_is(p->eth, 7581, 7583))
			epon_wr(p, XEPON_EN7580_RPT_CFG3, 0);
	}
	spin_lock_irqsave(&p->epon_lock, flags);
	p->registered_llids = 0;
	p->epon_cmd_llid = -1;
	for (i = 0; i < ieee_llid_count(p); i++) {
		epon_llid_decrypt(p, i, false, false);
		epon_wr(p, epon_llid_off(p, i), 0);
		p->llid[i].valid = false;
		p->llid[i].value = 0;
		p->llid[i].phase = AIROHA_EPON_WAIT;
	}
	spin_unlock_irqrestore(&p->epon_lock, flags);
}

static void epon_retire_work_fn(struct work_struct *work)
{
	struct airoha_xpon *p = container_of(work, struct airoha_xpon,
					     epon_retire_work);
	struct net_device *ndev = xpon_device_netdev(p->xpon);
	struct {
		bool pending;
		bool admin_enabled;
		u16 value;
		u8 state;
		u8 mac_addr[ETH_ALEN];
	} reports[XEPON_MAX_LLID] = {};
	unsigned long flags;
	unsigned int reg_llids = 0, count;
	bool any_reported = false;
	bool recovered_ok = false;
	bool recovered_fail = false;
	int idx;

	/* Serialize channel retirement/rearming with MAC stop and mode changes. */
	mutex_lock(&p->lock);
	count = ieee_llid_count(p);
	for (idx = 0; idx < count; idx++) {
		struct airoha_xpon_llid snap;
		bool report, retire;

		spin_lock_irqsave(&p->epon_lock, flags);
		retire = test_and_clear_bit(idx, &p->epon_retire_mask);
		snap = p->llid[idx];
		spin_unlock_irqrestore(&p->epon_lock, flags);
		if (retire) {
			int ret;

			if (p->started) {
				reports[idx].pending = true;
				reports[idx].value = 0;
				reports[idx].state = snap.state;
				reports[idx].admin_enabled = snap.admin_enabled;
				ether_addr_copy(reports[idx].mac_addr,
						snap.mac_addr);
				any_reported = true;
			}
			ret = ndev ? 0 : -ENODEV;
			if (!ret && AIROHA_XGSPON(p->eth))
				ret = airoha_eth_set_xpon_tcont_channel(ndev, idx, false);
			if (!ret)
				ret = airoha_eth_xpon_retire_channel(ndev, idx);
			if (ret && p->started) {
				set_bit(idx, &p->epon_retire_mask);
				dev_warn_ratelimited(p->dev,
						     "EPON channel %d retirement failed: %d\n",
						     idx, ret);
				continue;
			}
		}
		if (!p->started)
			continue;
		if (retire)
			epon_llid_decrypt(p, idx, false, false);

		spin_lock_irqsave(&p->epon_lock, flags);
		if (test_bit(idx, &p->epon_retire_mask)) {
			spin_unlock_irqrestore(&p->epon_lock, flags);
			continue;
		}
		if (!p->epon_reset_pending &&
		    test_and_clear_bit(idx, &p->epon_rearm_mask)) {
			u32 st = epon_rr(p, epon_llid_off(p, idx));

			st &= ~(GENMASK(31, 30) | LLID_STS_VALID);
			epon_wr(p, epon_llid_off(p, idx), st);
			if (p->llid[idx].admin_enabled)
				epon_wr(p, epon_llid_off(p, idx),
					st | BIT(LLID_STS_DSCVRY_SHIFT));
		}
		report = test_and_clear_bit(idx, &p->epon_report_mask);
		snap = p->llid[idx];
		spin_unlock_irqrestore(&p->epon_lock, flags);
		if (!report)
			continue;
		if (snap.valid && AIROHA_XGSPON(p->eth)) {
			int ret = airoha_eth_set_xpon_tcont_channel(ndev, idx, true);

			if (ret) {
				set_bit(idx, &p->epon_report_mask);
				continue;
			}
		}
		reports[idx].pending = true;
		reports[idx].value = snap.valid ? snap.value : 0;
		reports[idx].state = snap.state;
		reports[idx].admin_enabled = snap.admin_enabled;
		ether_addr_copy(reports[idx].mac_addr, snap.mac_addr);
		any_reported = true;
	}
	if (p->started && p->epon_reset_pending && !p->epon_retire_mask) {
		int ret;

		WRITE_ONCE(p->started, false);
		ret = epon_hw_prepare(p);
		if (ret) {
			epon_hw_stop(p);
			recovered_fail = true;
			dev_err(p->dev, "EPON MAC recovery failed: %d\n", ret);
		} else {
			WRITE_ONCE(p->started, true);
			recovered_ok = true;
		}
		goto unlock;
	}
	spin_lock_irqsave(&p->epon_lock, flags);
	reg_llids = p->registered_llids;
	if (p->started)
		epon_send_ack(p);
	spin_unlock_irqrestore(&p->epon_lock, flags);
unlock:
	mutex_unlock(&p->lock);

	/*
	 * Report LLID and registration updates outside p->lock to avoid
	 * AB-BA lock inversion with xpon->prov_lock.
	 */
	for (idx = 0; idx < count; idx++) {
		if (!reports[idx].pending)
			continue;
		xpon_report_llid(p->xpon, idx + 1, reports[idx].value,
				 reports[idx].mac_addr, reports[idx].state,
				 reports[idx].admin_enabled, idx);
	}
	if (recovered_ok)
		epon_report_prepared_llids(p);
	else if (recovered_fail)
		xpon_report_registration(p->xpon, XPON_REGISTRATION_DOWN);
	else if (any_reported)
		xpon_report_registration(p->xpon,
			reg_llids ? XPON_REGISTRATION_OPERATIONAL :
				    XPON_REGISTRATION_DISCOVERY);
}

static void epon_watchdog_fn(struct work_struct *work)
{
	struct airoha_xpon *p = container_of(to_delayed_work(work),
					struct airoha_xpon, epon_watchdog);
	unsigned long flags;
	int i;

	mutex_lock(&p->lock);
	if (!p->started || !xpon_tech_is_ieee(p->mode.tech))
		goto out;
	spin_lock_irqsave(&p->epon_lock, flags);
	if (p->epon_cmd_llid >= 0 &&
	    time_after_eq(jiffies, p->epon_cmd_deadline)) {
		epon_recover(p);
		goto unlock;
	}
	for (i = 0; i < ieee_llid_count(p); i++) {
		struct airoha_xpon_llid *l = &p->llid[i];

		if (l->phase == AIROHA_EPON_WAIT ||
		    l->phase == AIROHA_EPON_REGISTERED ||
		    time_before(jiffies, l->deadline))
			continue;
		epon_invalidate_llid(p, i, false);
	}
	epon_send_ack(p);
unlock:
	spin_unlock_irqrestore(&p->epon_lock, flags);
	if (READ_ONCE(p->epon_retire_mask) || READ_ONCE(p->epon_report_mask))
		schedule_work(&p->epon_retire_work);
	schedule_delayed_work(&p->epon_watchdog, msecs_to_jiffies(100));
out:
	mutex_unlock(&p->lock);
}

static void epon_handle_irq(struct airoha_xpon *p)
{
	u32 status, llid_irqs, ctrl;
	bool reg_req_done = false;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&p->epon_lock, flags);
	if (!READ_ONCE(p->started))
		goto out;
	status = epon_rr(p, EPON_INT_STATUS) & epon_rr(p, EPON_INT_EN);
	llid_irqs = (status >> 1) & 0xff;
	epon_wr(p, EPON_INT_STATUS, status);
	if (AIROHA_XGSPON(p->eth)) {
		u32 extra = epon_rr(p, XEPON_EN7580_INT_STATUS3) &
			    epon_rr(p, XEPON_EN7580_INT_EN3);

		epon_wr(p, XEPON_EN7580_INT_STATUS3, extra);
		llid_irqs |= extra << 8;
	}
	if ((status & EPON_INT_DISCV_GATE) || llid_irqs)
		epon_update_sync_time(p);

	if (status & EPON_INT_MPCP_TIMEOUT) {
		if (airoha_is(p->eth, 7581, 7583)) {
			u32 mt = readl(p->epon_reg + XEPON_V2_MPCP_TIMEOUT);

			writel(mt, p->epon_reg + XEPON_V2_MPCP_TIMEOUT);
		} else {
			epon_wr(p, EPON_RPT_MPCP_TIMEOUT_LLID,
				epon_rr(p, EPON_RPT_MPCP_TIMEOUT_LLID));
			if (AIROHA_XGSPON(p->eth))
				epon_wr(p, XEPON_EN7580_RPT_MPCP_TIMEOUT2,
					epon_rr(p, XEPON_EN7580_RPT_MPCP_TIMEOUT2));
		}
		epon_recover(p);
		goto out;
	}
	if (status & EPON_INT_TIMEDRFT) {
		u32 drift = epon_rr(p, EPON_TIME_DRFT_STAT) & 0xff;

		/* EPON_TIME_DRFT_STAT is RO; 0xff is an invalid drift sample. */
		if (drift != 0xff && drift > EPON_TIMEDRIFT_THRSHLD) {
			epon_recover(p);
			goto out;
		}
	}

	ctrl = epon_rr(p, EPON_LLID_DSCVRY_CTRL);
	i = p->epon_cmd_llid;
	if (i >= 0 && (ctrl & DSCVRY_MPCP_CMD_DONE) &&
	    (ctrl & (ieee_llid_count(p) - 1)) == i) {
		struct airoha_xpon_llid *l = &p->llid[i];

		if (status & EPON_INT_REG_ACK_DONE) {
			u32 st = epon_rr(p, epon_llid_off(p, i));

			if (l->phase == AIROHA_EPON_ACK_SENT && l->admin_enabled) {
				if (!(st & LLID_STS_VALID)) {
					epon_invalidate_llid(p, i, false);
				} else {
					st = (st & ~GENMASK(31, 30)) |
					     (2U << LLID_STS_DSCVRY_SHIFT);
					epon_wr(p, epon_llid_off(p, i), st);
					l->phase = AIROHA_EPON_REGISTERED;
					l->state = XPON_LINK_REGISTERED;
					l->valid = true;
					p->registered_llids++;
					set_bit(i, &p->epon_report_mask);
					schedule_work(&p->epon_retire_work);
				}
			}
			/* Also release completions belonging to a disabled link. */
			p->epon_cmd_llid = -1;
		} else if (status & EPON_INT_REG_REQ_DONE) {
			if (AIROHA_XGSPON(p->eth)) {
				u32 tm = epon_rr(p, EPON_MPCP_TIMEOUT_INTVL);

				epon_wr(p, EPON_MPCP_TIMEOUT_INTVL,
					tm & ~EPON_MPCP_TMOUT_SHUT_DOWN_DISC);
			}
			p->epon_cmd_llid = -1;
			reg_req_done = true;
		}
	}

	for (i = 0; i < ieee_llid_count(p); i++) {
		struct airoha_xpon_llid *l = &p->llid[i];
		u32 st, rflg;

		if (!(llid_irqs & BIT(i)) || test_bit(i, &p->epon_rearm_mask))
			continue;
		if (!l->admin_enabled) {
			/* Send REGISTER_ACK(NACK) when OLT registers a disabled LLID. */
			if (p->epon_cmd_llid < 0 &&
			    (epon_rr(p, EPON_LLID_DSCVRY_CTRL) & DSCVRY_MPCP_CMD_DONE)) {
				p->epon_cmd_llid = i;
				p->epon_cmd_deadline = jiffies + msecs_to_jiffies(EPON_MPCP_RETRY_MS);
				epon_wr(p, EPON_LLID_DSCVRY_CTRL, DSCVRY_MPCP_ACK | i);
			}
			continue;
		}
		st = epon_rr(p, epon_llid_off(p, i));
		rflg = FIELD_GET(LLID_STS_RGST_FLG_MASK, st);
		if (p->epon_cmd_llid == i && l->phase == AIROHA_EPON_REQUEST &&
		    (ctrl & DSCVRY_MPCP_CMD_DONE))
			p->epon_cmd_llid = -1;
		if (rflg == MPCP_REG_NACK || rflg == MPCP_REG_DE_REGISTER) {
			epon_invalidate_llid(p, i, rflg == MPCP_REG_NACK);
		} else if ((rflg == MPCP_REG_ACK &&
			    l->phase == AIROHA_EPON_REQUEST) ||
			   (rflg == MPCP_REG_RE_REGISTER && l->valid)) {
			if (!(st & LLID_STS_VALID))
				continue;
			if (l->valid) {
				/* Suspend data until the new REGISTER_ACK completes. */
				l->valid = false;
				p->registered_llids--;
				st = (st & ~GENMASK(31, 30)) | BIT(LLID_STS_DSCVRY_SHIFT);
				epon_wr(p, epon_llid_off(p, i), st);
				set_bit(i, &p->epon_retire_mask);
				set_bit(i, &p->epon_report_mask);
				schedule_work(&p->epon_retire_work);
			}
			l->value = st & LLID_STS_VALUE_MASK;
			l->state = XPON_LINK_REGISTERING;
			l->phase = AIROHA_EPON_ACK_PENDING;
			l->deadline = jiffies + msecs_to_jiffies(EPON_MPCP_RETRY_MS);
		}
	}
	epon_send_ack(p);
	if (!(status & EPON_INT_DISCV_GATE) || p->epon_cmd_llid >= 0 ||
	    (reg_req_done && AIROHA_XGSPON(p->eth)) ||
	    !(epon_rr(p, EPON_LLID_DSCVRY_CTRL) & DSCVRY_MPCP_CMD_DONE))
		goto out;

	/* Rotate the first candidate so a rejected LLID cannot starve others. */
	for (i = 0; i < ieee_llid_count(p); i++) {
		unsigned int idx = (p->epon_next_llid + i) % ieee_llid_count(p);
		struct airoha_xpon_llid *l = &p->llid[idx];

		if (!l->admin_enabled || l->phase != AIROHA_EPON_WAIT ||
		    test_bit(idx, &p->epon_rearm_mask) ||
		    time_before(jiffies, l->deadline))
			continue;
		if (l->retry_gates) {
			l->retry_gates--;
			continue;
		}
		l->phase = AIROHA_EPON_REQUEST;
		l->deadline = jiffies + msecs_to_jiffies(EPON_MPCP_RETRY_MS);
		p->epon_cmd_llid = idx;
		p->epon_cmd_deadline = l->deadline;
		p->epon_next_llid = (idx + 1) % ieee_llid_count(p);
		epon_wr(p, EPON_LLID_DSCVRY_CTRL, DSCVRY_MPCP_REG_REQ | idx);
		break;
	}
out:
	spin_unlock_irqrestore(&p->epon_lock, flags);
}

/* ---------------- Time of Day (PTP Hardware Clock) ---------------- */

static u32 airoha_tod_calc_delay_ns(struct airoha_xpon *p, bool xgs)
{
	u64 eqd, tresp, phy_dly, up_rate, down_rate, n_ds, n_us;
	u64 d1, d2, d3, left, right;

	if (xgs) {
		eqd = (p->mode.tech == XPON_TECH_XGPON) ?
		      p->xgs_eqd : ((u64)p->xgs_eqd << 2);
		tresp = (xgs_rr(p, XGSPON_MAC_RSP_TIME) & 0xffff) * 64ULL;
		phy_dly = xgs_rr(p, XGSPON_MAC_DBG_RX_PHY_DLY_OFS) &
			  XGSPON_MAC_RX_PHY_DLY_OFS_MASK;
		up_rate = (p->mode.tech == XPON_TECH_XGPON) ? 248832 : 995328;
		down_rate = 995328;
		n_ds = 14682; /* 1577 nm */
		n_us = 14677; /* 1270 nm */
	} else {
		eqd = p->gpon_eqd;
		tresp = (gpon_rr(p, GPON_RSP_TIME) & 0xffff) * 32ULL;
		phy_dly = gpon_rr(p, GPON_PHY_RX_DLY) & GPON_PHY_RX_DLY_MASK;
		up_rate = gpon_is_sym_2g5(p) ? 248832 : 124416;
		down_rate = 248832;
		n_ds = 14682; /* 1490 nm */
		n_us = 14677; /* 1310 nm */
	}

	d1 = (eqd + tresp) * 100000ULL;
	d2 = n_ds;
	d3 = phy_dly * 100000ULL;
	left = div64_u64(div64_u64(d1, up_rate) * d2, n_us + n_ds);
	right = div64_u64(d3, down_rate);
	return left > right ? (u32)(left - right) : 0;
}

static void airoha_tod_sub_ns(struct timespec64 *ts, u32 delta_ns)
{
	if (delta_ns <= ts->tv_nsec) {
		ts->tv_nsec -= delta_ns;
	} else if (ts->tv_sec > 0) {
		ts->tv_sec -= 1;
		ts->tv_nsec = ts->tv_nsec + NSEC_PER_SEC - delta_ns;
	} else {
		ts->tv_nsec = 0;
	}
}

static void gpon_embedded_tod_set(struct airoha_xpon *p,
				  const struct xpon_tod *tod_req)
{
	struct timespec64 ts = {
		.tv_sec = tod_req->seconds,
		.tv_nsec = tod_req->nanoseconds,
	};
	u32 cfg;

	if (p->gpon_o5)
		airoha_tod_sub_ns(&ts, airoha_tod_calc_delay_ns(p, false));

	p->gpon_tod_synced = false;
	gpon_wr(p, GPON_TOD_CLK_PERIOD, GPON_TOD_CLK_PERIOD_DEFAULT);
	gpon_wr(p, GPON_TOD_NEW_SEC_L32, lower_32_bits(ts.tv_sec));
	gpon_wr(p, GPON_TOD_NEW_NSEC, ts.tv_nsec);
	gpon_wr(p, GPON_TOD_1PPS_WD_CTRL, GPON_TOD_1PPS_WD_TICKS_DEFAULT);
	cfg = gpon_rr(p, GPON_TOD_CFG) & ~GPON_TOD_SUPERFRAME_MASK;
	gpon_wr(p, GPON_TOD_CFG, cfg | (tod_req->superframe & GPON_TOD_SUPERFRAME_MASK));
}

#if IS_REACHABLE(CONFIG_PTP_1588_CLOCK)
static int tod_read_time(struct airoha_xpon_tod *tod, struct timespec64 *ts,
			 struct ptp_system_timestamp *sts)
{
	u32 hi, lo, ns, hi2, lo2;
	int i;

	for (i = 0; i < 4; i++) {
		hi = readl(tod->base + TOD_CUR_SEC_HI) & TOD_SEC_HI_MASK;
		lo = readl(tod->base + TOD_CUR_SEC_LO);
		ptp_read_system_prets(sts);
		ns = readl(tod->base + TOD_CUR_NSEC);
		ptp_read_system_postts(sts);
		lo2 = readl(tod->base + TOD_CUR_SEC_LO);
		hi2 = readl(tod->base + TOD_CUR_SEC_HI) & TOD_SEC_HI_MASK;
		if (hi == hi2 && lo == lo2 && ns < NSEC_PER_SEC) {
			ts->tv_sec = ((u64)hi << 32) | lo;
			ts->tv_nsec = ns;
			return 0;
		}
	}
	return -EAGAIN;
}

static int tod_load_time(struct airoha_xpon_tod *tod,
			 const struct timespec64 *ts_in, bool pon_sync,
			 bool xgs, u32 sf)
{
	struct timespec64 ts = *ts_in;
	unsigned long flags;
	u32 ctrl, cfg;

	if (tod->dead)
		return -ENODEV;
	if (ts.tv_sec < 0 || ts.tv_sec > TOD_MAX_SECONDS ||
	    (unsigned long)ts.tv_nsec >= NSEC_PER_SEC)
		return -ERANGE;

	if (pon_sync)
		airoha_tod_sub_ns(&ts, airoha_tod_calc_delay_ns(tod->priv, xgs));

	spin_lock_irqsave(&tod->irq_lock, flags);
	ctrl = pon_sync ? 0 : TOD_SOURCE_CPU;
	writel(ctrl, tod->base + TOD_CTRL);
	writel(TOD_INT_LOAD_DONE, tod->base + TOD_INT_STATUS);
	reinit_completion(&tod->load_done);

	if (pon_sync) {
		writel(6, tod->base + TOD_ADD_UNIT_INT);
		writel(209, tod->base + TOD_ADD_UNIT_NUM);
		writel(486, tod->base + TOD_ADD_UNIT_DEN);
		if (xgs) {
			u32 spf_l = xgs_rr(tod->priv, XGSPON_MAC_DBG_DS_SPF_CNT_L);
			u32 spf_h = xgs_rr(tod->priv, XGSPON_MAC_DBG_DS_SPF_CNT_H);

			xgs_wr(tod->priv, XGSPON_MAC_TOD_SFC_L,
			       (sf & GPON_TOD_SUPERFRAME_MASK) |
			       (spf_l & 0xc0000000U));
			xgs_wr(tod->priv, XGSPON_MAC_TOD_SFC_H, spf_h);
			xgs_wr(tod->priv, XGSPON_MAC_TOD_UPD_CTRL,
			       xgs_rr(tod->priv, XGSPON_MAC_TOD_UPD_CTRL) |
			       XGSPON_MAC_TOD_UPD_EN);
		} else {
			cfg = gpon_rr(tod->priv, GPON_TOD_CFG) & ~GPON_TOD_SUPERFRAME_MASK;
			gpon_wr(tod->priv, GPON_TOD_CFG,
				cfg | (sf & GPON_TOD_SUPERFRAME_MASK));
		}
	} else {
		writel(5, tod->base + TOD_ADD_UNIT_INT);
		writel(0, tod->base + TOD_ADD_UNIT_NUM);
		writel(1, tod->base + TOD_ADD_UNIT_DEN);
	}

	writel((u64)ts.tv_sec >> 32, tod->base + TOD_NEW_SEC_HI);
	writel(lower_32_bits(ts.tv_sec), tod->base + TOD_NEW_SEC_LO);
	writel(ts.tv_nsec, tod->base + TOD_NEW_NSEC);
	WRITE_ONCE(tod->pending, true);
	tod->gpon_source = pon_sync;
	writel(ctrl | TOD_LOAD, tod->base + TOD_CTRL);
	spin_unlock_irqrestore(&tod->irq_lock, flags);

	if (pon_sync)
		return 0;
	if (wait_for_completion_timeout(&tod->load_done, msecs_to_jiffies(100)))
		return 0;
	return -ETIMEDOUT;
}

static int tod_gettimex(struct ptp_clock_info *info, struct timespec64 *ts,
			struct ptp_system_timestamp *sts)
{
	struct airoha_xpon_tod *tod = container_of(info, typeof(*tod), info);
	int ret;

	mutex_lock(&tod->lock);
	ret = tod->dead ? -ENODEV : tod_read_time(tod, ts, sts);
	mutex_unlock(&tod->lock);
	return ret;
}

static int tod_settime(struct ptp_clock_info *info, const struct timespec64 *ts)
{
	struct airoha_xpon_tod *tod = container_of(info, typeof(*tod), info);
	int ret;

	mutex_lock(&tod->lock);
	ret = tod_load_time(tod, ts, false, false, 0);
	mutex_unlock(&tod->lock);
	return ret;
}

static int tod_adjtime(struct ptp_clock_info *info, s64 delta)
{
	struct airoha_xpon_tod *tod = container_of(info, typeof(*tod), info);
	u64 mag = delta < 0 ? -(delta + 1) + 1ULL : delta;
	u32 ns, ctrl;
	u64 sec = div_u64_rem(mag, NSEC_PER_SEC, &ns);
	int ret;

	mutex_lock(&tod->lock);
	ctrl = readl(tod->base + TOD_CTRL) & TOD_SOURCE_CPU;
	writel(ctrl, tod->base + TOD_CTRL);
	writel(upper_32_bits(sec) | (delta < 0 ? TOD_OFFSET_NEGATIVE : 0),
	       tod->base + TOD_OFFSET_SEC_HI);
	writel(lower_32_bits(sec), tod->base + TOD_OFFSET_SEC_LO);
	writel(ns, tod->base + TOD_OFFSET_NSEC);
	writel(ctrl | TOD_ADJUST_OFFSET, tod->base + TOD_CTRL);
	ret = readl_poll_timeout(tod->base + TOD_CTRL, ctrl,
				 !(ctrl & TOD_ADJUST_OFFSET), 10, 10000);
	mutex_unlock(&tod->lock);
	return ret;
}

static int tod_adjfine(struct ptp_clock_info *info, long scaled_ppm)
{
	return scaled_ppm ? -EOPNOTSUPP : 0;
}

static int tod_enable(struct ptp_clock_info *info,
		      struct ptp_clock_request *req, int on)
{
	struct airoha_xpon_tod *tod = container_of(info, typeof(*tod), info);
	unsigned long flags;
	u32 mask = TOD_INT_LOAD_DONE;

	if (req->type != PTP_CLK_REQ_PPS)
		return -EOPNOTSUPP;
	spin_lock_irqsave(&tod->irq_lock, flags);
	if (on) {
		writel(1, tod->base + TOD_1PPS_WIDTH);
		mask |= TOD_INT_1PPS;
	}
	WRITE_ONCE(tod->pps_enabled, !!on);
	writel(TOD_INT_1PPS, tod->base + TOD_INT_STATUS);
	writel(mask, tod->base + TOD_INT_ENABLE);
	spin_unlock_irqrestore(&tod->irq_lock, flags);
	return 0;
}

static irqreturn_t tod_irq(int irq, void *data)
{
	struct airoha_xpon_tod *tod = data;
	struct ptp_clock_event ev = { .type = PTP_CLOCK_PPS };
	unsigned long flags;
	u32 st, active;

	spin_lock_irqsave(&tod->irq_lock, flags);
	st = readl(tod->base + TOD_INT_STATUS);
	if (!st) {
		spin_unlock_irqrestore(&tod->irq_lock, flags);
		return IRQ_NONE;
	}
	active = st & readl(tod->base + TOD_INT_ENABLE);
	writel(st, tod->base + TOD_INT_STATUS);
	if ((active & TOD_INT_LOAD_DONE) && tod->pending) {
		WRITE_ONCE(tod->pending, false);
		if (tod->gpon_source)
			tod->synced = true;
		complete(&tod->load_done);
	}
	spin_unlock_irqrestore(&tod->irq_lock, flags);
	if ((active & TOD_INT_1PPS) && READ_ONCE(tod->pps_enabled) && tod->clock)
		ptp_clock_event(tod->clock, &ev);
	return IRQ_HANDLED;
}

static void tod_init(struct platform_device *pdev, struct airoha_xpon *p)
{
	struct resource *res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "tod");
	struct airoha_xpon_tod *tod;
	struct timespec64 now;

	if (!res || resource_size(res) < TOD_RESOURCE_SIZE)
		return;
	tod = devm_kzalloc(&pdev->dev, sizeof(*tod), GFP_KERNEL);
	if (!tod)
		return;
	tod->priv = p;
	mutex_init(&tod->lock);
	spin_lock_init(&tod->irq_lock);
	init_completion(&tod->load_done);
	tod->base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(tod->base))
		return;
	tod->irq = platform_get_irq_byname_optional(pdev, "tod");
	if (tod->irq <= 0)
		return;
	writel(0, tod->base + TOD_INT_ENABLE);
	writel(TOD_INT_ALL, tod->base + TOD_INT_STATUS);
	if (devm_request_irq(&pdev->dev, tod->irq, tod_irq, 0, "xpon-tod", tod))
		return;
	writel(TOD_INT_LOAD_DONE, tod->base + TOD_INT_ENABLE);
	ktime_get_real_ts64(&now);
	mutex_lock(&tod->lock);
	tod_load_time(tod, &now, false, false, 0);
	mutex_unlock(&tod->lock);

	tod->info = (struct ptp_clock_info) {
		.owner = THIS_MODULE,
		.name = "airoha-xpon-tod",
		.pps = 1,
		.gettimex64 = tod_gettimex,
		.settime64 = tod_settime,
		.adjtime = tod_adjtime,
		.adjfine = tod_adjfine,
		.enable = tod_enable,
	};
	tod->clock = ptp_clock_register(&tod->info, &pdev->dev);
	if (IS_ERR(tod->clock)) {
		tod->clock = NULL;
		return;
	}
	p->tod = tod;
}

static void tod_remove(struct airoha_xpon *p)
{
	struct airoha_xpon_tod *tod = p->tod;

	if (!tod)
		return;
	mutex_lock(&tod->lock);
	tod->dead = true;
	writel(0, tod->base + TOD_INT_ENABLE);
	writel(TOD_SOURCE_CPU, tod->base + TOD_CTRL);
	mutex_unlock(&tod->lock);
	synchronize_irq(tod->irq);
	if (tod->clock)
		ptp_clock_unregister(tod->clock);
}
#else
static void tod_init(struct platform_device *pdev, struct airoha_xpon *p) {}
static void tod_remove(struct airoha_xpon *p) {}
#endif

/* ---------------- Shared Interrupt Handlers ---------------- */

static void gpon_fastpath_assign_onu_id(struct airoha_xpon *p,
					const u8 raw[GPON_PLOAM_BODY_LEN])
{
	u8 onu_id;

	if (raw[0] != GPON_PLOAM_ONU_BCAST ||
	    raw[1] != GPON_PLOAM_DOWN_ASSIGN_ONU_ID)
		return;
	if ((gpon_rr(p, GPON_ACTIVATION_ST) & 0x7) != GPON_O3_SERIAL_NUMBER)
		return;
	if (get_unaligned_be32(raw + 3) != gpon_rr(p, GPON_VENDOR_ID) ||
	    get_unaligned_be32(raw + 7) != gpon_rr(p, GPON_VS_SN))
		return;

	onu_id = raw[2] & ONU_ID_MASK;
	gpon_wr(p, GPON_ACTIVATION_ST, GPON_O4_RANGING);
	wmb();
	gpon_wr(p, GPON_ONU_ID, ONU_ID_VLD | onu_id);
}

static irqreturn_t airoha_xpon_mac_irq(int irq, void *data)
{
	struct airoha_xpon *p = data;

	if (!READ_ONCE(p->started))
		return IRQ_NONE;

	if (p->mode.tech == XPON_TECH_GPON) {
		u32 st = gpon_rr(p, GPON_INT_STATUS) & gpon_rr(p, GPON_INT_ENABLE);
		u32 diag, err;

		if (!st)
			return IRQ_NONE;
		gpon_wr(p, GPON_INT_STATUS, st);

		if (st & INT_DYING_GASP)
			xpon_report_dying_gasp(p->xpon);

		if (st & INT_TOD_UPDATE_DONE)
			p->gpon_tod_synced = true;

		if (st & INT_LOSS_GEM_DEL)
			xpon_report_alarms(p->xpon, XPON_GPON_ALARM_LCDG,
					   XPON_GPON_ALARM_LCDG);

		if (st & INT_AES_KEY_SWITCH_DONE) {
			atomic_set(&p->gpon_aes_switched, 1);
			schedule_work(&p->gpon_irq_work);
		}

		err = st & GPON_INT_ERR_MASK;
		if (err) {
			atomic_or(err, &p->gpon_err_irq);
			if ((err & GPON_INT_TX_SYNC_ERR_MASK) ||
			    time_after_eq(jiffies, READ_ONCE(p->gpon_err_next)))
				schedule_work(&p->gpon_irq_work);
		}

		diag = st & (INT_SN_REQ_RECV | INT_SN_ONU_SEND_O3 |
			     INT_RANGING_REQ_RECV | INT_SN_ONU_SEND_O4 |
			     INT_SN_REQ_CRS | INT_O5_EQD_ADJ_DONE |
			     INT_OLT_DS_FEC_CHG | INT_ONU_US_FEC_CHG |
			     INT_POPUP_RECV_IN_O6 | INT_TX_LATE_START);
		if (diag) {
			atomic_or(diag, &p->gpon_diag_irq);
			schedule_work(&p->gpon_irq_work);
		}

		if (st & INT_PLOAMD_RECV) {
			while ((gpon_rr(p, GPON_PLOAMd_FIFO_STS) &
				PLOAMd_FIFO_USED_MASK) >= 3) {
				u8 raw[GPON_PLOAM_BODY_LEN];
				u16 head = p->ploam_head;
				u16 next = (head + 1) & 127;
				int i;

				for (i = 0; i < 3; i++)
					put_unaligned_be32(gpon_rr(p, GPON_PLOAMd_RDATA),
							   raw + i * 4);
				gpon_fastpath_assign_onu_id(p, raw);
				if (next != smp_load_acquire(&p->ploam_tail)) {
					gpon_ploam_parse(raw, sizeof(raw),
							 &p->ploam_q[head]);
					smp_store_release(&p->ploam_head, next);
				}
			}
			schedule_work(&p->gpon_irq_work);
		}
		return IRQ_HANDLED;
	}

	if (is_xgs_mode(&p->mode)) {
		u32 st = xgs_rr(p, XGSPON_MAC_INT_STATUS) &
			 xgs_rr(p, XGSPON_MAC_INT_ENABLE);

		if (!st)
			return IRQ_NONE;
		xgs_wr(p, XGSPON_MAC_INT_STATUS, st);
		if (st & XGSPON_MAC_INT_DYING_GASP)
			xpon_report_dying_gasp(p->xpon);
		if (st & XGSPON_MAC_INT_BWM_CHK_ERR) {
			p->xgs_bwm_errors++;
			xgs_wr(p, XGSPON_MAC_DBG_BWM_CHK_STS,
			       xgs_rr(p, XGSPON_MAC_DBG_BWM_CHK_STS));
		}
		if (st & XGSPON_MAC_INT_FIFO_ERR) {
			u32 fifo_err = xgs_rr(p, XGSPON_MAC_FIFO_ERR_STS);

			p->xgs_fifo_errors++;
			xgs_wr(p, XGSPON_MAC_FIFO_ERR_STS, fifo_err);
			if (fifo_err & XGSPON_MAC_FIFO_RX_MBI_OVR_MASK) {
				unsigned long now = jiffies;

				if (!p->xgs_mbi_ovr_count ||
				    time_after_eq(now,
						  p->xgs_mbi_ovr_window + 10 * HZ)) {
					p->xgs_mbi_ovr_window = now;
					p->xgs_mbi_ovr_count = 0;
				}
				if (++p->xgs_mbi_ovr_count == 4) {
					atomic_set(&p->xgs_mbi_recover, 1);
					schedule_work(&p->xgs_irq_work);
				}
			}
		}
		if (st & XGSPON_MAC_INT_TX_ERR) {
			u32 tx_err = xgs_rr(p, XGSPON_MAC_TX_ERR_STS);

			p->xgs_tx_errors++;
			xgs_wr(p, XGSPON_MAC_TX_ERR_STS, tx_err);
			if (tx_err & XGSPON_MAC_TX_LATE_START_ERR) {
				atomic_set(&p->xgs_tx_resync, 1);
				schedule_work(&p->xgs_irq_work);
			}
		}
		if (st & XGSPON_MAC_INT_RX_ERR) {
			u32 rx_err = xgs_rr(p, XGSPON_MAC_RX_ERR_STS);

			p->xgs_rx_errors++;
			xgs_wr(p, XGSPON_MAC_RX_ERR_STS, rx_err);
			if (rx_err & XGSPON_MAC_RX_LCDG_ERR)
				xpon_report_alarms(p->xpon,
						   XPON_GPON_ALARM_LCDG,
						   XPON_GPON_ALARM_LCDG);
		}
		if (st & XGSPON_MAC_INT_REG_SENT) {
			atomic_set(&p->xgs_reg_sent, 1);
			schedule_work(&p->xgs_irq_work);
		}
		if (st & XGSPON_MAC_INT_PLOAMD)
			schedule_work(&p->xgs_irq_work);
		return IRQ_HANDLED;
	}

	if (xpon_tech_is_ieee(p->mode.tech)) {
		epon_handle_irq(p);
		return IRQ_HANDLED;
	}

	return IRQ_NONE;
}

static void airoha_dying_gasp_reenable_work(struct work_struct *work)
{
	struct airoha_xpon *p = container_of(work, struct airoha_xpon,
					     dying_gasp_reenable_work.work);

	if (p->scu)
		regmap_set_bits(p->scu, XPON_SCU_DYING_GASP,
				XPON_SCU_DYING_GASP_STATUS);
	if (atomic_xchg(&p->dying_gasp_irq_disabled, 0))
		enable_irq(p->dying_gasp_irq);
}

static irqreturn_t airoha_dying_gasp_irq(int irq, void *data)
{
	struct airoha_xpon *p = data;

	if (p->scu)
		regmap_set_bits(p->scu, XPON_SCU_DYING_GASP,
				XPON_SCU_DYING_GASP_STATUS);

	/*
	 * The gasp GIC SPI is level-high and stays asserted while DC power is
	 * absent. Mask it immediately so the CPU is not trapped in an IRQ
	 * storm and the high-priority workqueue can send OMCI/OAM Dying Gasp
	 * before bulk capacitors drain; re-enable after a cooldown in case of
	 * a transient brownout.
	 */
	if (!atomic_xchg(&p->dying_gasp_irq_disabled, 1)) {
		disable_irq_nosync(irq);
		schedule_delayed_work(&p->dying_gasp_reenable_work,
				      msecs_to_jiffies(500));
	}

	if (READ_ONCE(p->started) && p->xpon)
		xpon_report_dying_gasp(p->xpon);
	return IRQ_HANDLED;
}

/* ---------------- net/xpon MAC Ops ---------------- */

static int airoha_mac_prepare_mode(struct xpon_device *xpon,
				   const struct xpon_link_mode *mode)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	int ret;

	mutex_lock(&p->lock);
	p->mode = *mode;

	/*
	 * Reset the xPON MAC (when required by the SoC) and select the shared
	 * SCU WAN mux BEFORE the digital xPON PHY enters PON mode.
	 */
	if (mode->tech != XPON_TECH_GPON || airoha_is(p->eth, 7528, 7580, 7523, 7552, 7581, 7583)) {
		ret = airoha_xpon_reset_mac(p);
		if (ret) {
			mutex_unlock(&p->lock);
			return ret;
		}
	}

	ret = airoha_xpon_select_wan(p, mode);
	mutex_unlock(&p->lock);
	return ret;
}

static int airoha_mac_start(struct xpon_device *xpon)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	struct net_device *ndev = xpon_device_netdev(xpon);
	struct xpon_identity id;
	int ret = 0;

	bool report_epon = false;

	xpon_device_get_identity(xpon, &id);

	mutex_lock(&p->lock);

	if (p->mode.tech == XPON_TECH_GPON)
		ret = gpon_hw_prepare(p, &id);
	else if (is_xgs_mode(&p->mode))
		ret = xgs_hw_prepare(p, false);
	else if (xpon_tech_is_ieee(p->mode.tech))
		ret = epon_hw_prepare(p);
	else
		ret = -EOPNOTSUPP;

	if (ret && xpon_tech_is_ieee(p->mode.tech))
		epon_hw_stop(p);
	if (!ret) {
		unsigned long flags;

		spin_lock_irqsave(&p->mbi_lock, flags);
		WRITE_ONCE(p->started, true);
		spin_unlock_irqrestore(&p->mbi_lock, flags);
		if (airoha_is(p->eth, 751221, 751627, 7528) && ndev) {
			ret = airoha_eth_register_xpon_mac_irq(ndev,
							       airoha_xpon_mac_irq,
							       p);
			if (ret) {
				spin_lock_irqsave(&p->mbi_lock, flags);
				WRITE_ONCE(p->started, false);
				spin_unlock_irqrestore(&p->mbi_lock, flags);
				if (p->mode.tech == XPON_TECH_GPON)
					gpon_hw_stop(p);
				else if (is_xgs_mode(&p->mode))
					xgs_quiesce(p);
				else if (xpon_tech_is_ieee(p->mode.tech))
					epon_hw_stop(p);
			}
		}
	}
	if (!ret && xpon_tech_is_ieee(p->mode.tech)) {
		schedule_delayed_work(&p->epon_watchdog, msecs_to_jiffies(100));
		report_epon = true;
	}
	mutex_unlock(&p->lock);
	if (report_epon)
		epon_report_prepared_llids(p);
	return ret;
}

static void airoha_mac_stop(struct xpon_device *xpon)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	struct net_device *ndev = xpon_device_netdev(xpon);
	unsigned long flags;

	mutex_lock(&p->lock);
	spin_lock_irqsave(&p->mbi_lock, flags);
	WRITE_ONCE(p->started, false);
	spin_unlock_irqrestore(&p->mbi_lock, flags);
	if (p->mode.tech == XPON_TECH_GPON)
		gpon_hw_stop(p);
	else if (is_xgs_mode(&p->mode))
		xgs_quiesce(p);
	else if (xpon_tech_is_ieee(p->mode.tech))
		epon_hw_stop(p);
	if (ndev && p->mode.tech != XPON_TECH_UNSPEC)
		airoha_eth_set_xpon_datapath(ndev, (enum xpon_tech)p->mode.tech,
					     false);
	if (airoha_is(p->eth, 751221, 751627, 7528) && ndev)
		airoha_eth_register_xpon_mac_irq(ndev, NULL, NULL);
	mutex_unlock(&p->lock);

	cancel_delayed_work_sync(&p->ber_work);
	cancel_delayed_work_sync(&p->epon_watchdog);
	flush_work(&p->gpon_irq_work);
	flush_work(&p->xgs_irq_work);
	flush_work(&p->epon_retire_work);
}

static int airoha_mac_set_identity(struct xpon_device *xpon,
				   const struct xpon_identity *id)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	mutex_lock(&p->lock);
	if (p->started && p->mode.tech == XPON_TECH_GPON)
		gpon_program_sn(p, id);
	mutex_unlock(&p->lock);
	return 0;
}

static int airoha_mac_set_tod(struct xpon_device *xpon,
			      const struct xpon_tod *tod_req)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

#if IS_REACHABLE(CONFIG_PTP_1588_CLOCK)
	if (p->tod) {
		struct timespec64 ts = {
			.tv_sec = tod_req->seconds,
			.tv_nsec = tod_req->nanoseconds,
		};
		bool xgs = is_xgs_mode(&p->mode);
		bool pon_sync = xgs ? p->xgs_o5 : p->gpon_o5;
		int ret;

		mutex_lock(&p->tod->lock);
		ret = tod_load_time(p->tod, &ts, pon_sync, xgs,
				    tod_req->superframe);
		mutex_unlock(&p->tod->lock);
		return ret;
	}
#endif
	if (p->mode.tech == XPON_TECH_GPON) {
		mutex_lock(&p->lock);
		gpon_embedded_tod_set(p, tod_req);
		mutex_unlock(&p->lock);
		return 0;
	}
	return -EOPNOTSUPP;
}

static int airoha_mac_send_dying_gasp(struct xpon_device *xpon)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	int ret = 0;

	mutex_lock(&p->lock);
	if (!p->started) {
		mutex_unlock(&p->lock);
		return -ENETDOWN;
	}

	if (p->mode.tech == XPON_TECH_GPON) {
		u32 onu = gpon_rr(p, GPON_ONU_ID);
		struct gpon_ploam_msg msg = {
			.onu_id = (onu & ONU_ID_VLD) ? (onu & ONU_ID_MASK) :
				  GPON_PLOAM_ONU_UNASSIGNED,
			.msg_id = GPON_PLOAM_UP_DYING_GASP,
		};
		int i;

		for (i = 0; i < 3; i++) {
			ret = gpon_ploam_send_up(xpon, &msg, 1);
			if (ret)
				break;
			if (i < 2)
				udelay(250);
		}
		gpon_rmw(p, GPON_DBG_US_DYING_GASP_CTRL,
			 GPON_DYING_GASP_TEST, GPON_DYING_GASP_TEST);
		mutex_unlock(&p->lock);
		return ret;
	}

	if (is_xgs_mode(&p->mode)) {
		u32 val = xgs_rr(p, XGSPON_MAC_DYING_GASP_CTRL);

		val &= ~(XGSPON_MAC_DYING_GASP_NUM_MASK(p->eth) |
			 XGSPON_MAC_DYING_GASP_HW_EN |
			 XGSPON_MAC_DYING_GASP_SW_TRIG(p->eth));
		val |= ((u32)XGSPON_MAC_DYING_GASP_NUM_DEF <<
			XGSPON_MAC_DYING_GASP_NUM_SHIFT(p->eth)) &
		       XGSPON_MAC_DYING_GASP_NUM_MASK(p->eth);
		xgs_wr(p, XGSPON_MAC_DYING_GASP_CTRL, val);
		xgs_wr(p, XGSPON_MAC_DYING_GASP_CTRL,
		       val | XGSPON_MAC_DYING_GASP_SW_TRIG(p->eth));
		mutex_unlock(&p->lock);
		return 0;
	}

	if (xpon_tech_is_ieee(p->mode.tech)) {
		epon_config_dying_gasp_hw(p, true);
		mutex_unlock(&p->lock);
		return 0;
	}

	mutex_unlock(&p->lock);
	return -EOPNOTSUPP;
}

static int airoha_mac_set_dying_gasp_hw(struct xpon_device *xpon, bool enable)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	mutex_lock(&p->lock);
	p->dying_gasp_hw_en = enable;
	if (p->started) {
		if (p->mode.tech == XPON_TECH_GPON)
			gpon_config_dying_gasp_hw(p, enable);
		else if (is_xgs_mode(&p->mode))
			xgs_config_dying_gasp_hw(p, enable);
		else if (xpon_tech_is_ieee(p->mode.tech))
			epon_config_dying_gasp_hw(p, enable);
	}
	mutex_unlock(&p->lock);
	return 0;
}

static int airoha_mac_set_holdover(struct xpon_device *xpon, bool enable,
				   u32 time_ms)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	if (time_ms > 1000)
		return -EINVAL;

	mutex_lock(&p->lock);
	p->epon_holdover_en = enable;
	p->epon_holdover_ms = enable ? time_ms : 0;
	mutex_unlock(&p->lock);
	return 0;
}

static int airoha_mac_set_msk(struct xpon_device *xpon, const u8 *msk,
			      size_t len)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	int ret = 0;

	if (!msk || len != XGSPON_PLOAM_KEY_LEN_AES128)
		return -EINVAL;

	mutex_lock(&p->lock);
	memcpy(p->xgs_msk, msk, sizeof(p->xgs_msk));
	p->xgs_msk_custom = true;
	if (p->started && is_xgs_mode(&p->mode) &&
	    p->xgs_state <= XGSPON_O2_3)
		ret = xgs_derive_session_keys(p, false);
	mutex_unlock(&p->lock);
	return ret;
}

static int airoha_mac_set_tcont_qos(struct xpon_device *xpon,
				    const struct xpon_tcont_qos *qos)
{
	struct net_device *ndev = xpon_device_netdev(xpon);

	if (!ndev)
		return -ENODEV;
	return airoha_qdma_set_xpon_tcont_qos(ndev, qos);
}

static int airoha_mac_set_tcont_trtcm(struct xpon_device *xpon,
				      const struct xpon_tcont_trtcm *trtcm)
{
	struct net_device *ndev = xpon_device_netdev(xpon);

	if (!ndev)
		return -ENODEV;
	return airoha_qdma_set_xpon_tcont_trtcm(ndev, trtcm);
}

static int airoha_mac_set_queue_drop(struct xpon_device *xpon,
				     const struct xpon_queue_drop_cfg *cfg)
{
	struct net_device *ndev = xpon_device_netdev(xpon);

	if (!ndev)
		return -ENODEV;
	return airoha_qdma_set_xpon_queue_drop(ndev, cfg);
}

static int airoha_mac_set_tcont(struct xpon_device *xpon, u16 hw_slot,
				u16 alloc_id, bool valid)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	int ret;

	mutex_lock(&p->lock);
	if (p->mode.tech == XPON_TECH_GPON)
		ret = gpon_set_tcont_hw(p, hw_slot, alloc_id, valid);
	else if (is_xgs_mode(&p->mode))
		ret = xgs_set_tcont_hw(p, hw_slot, alloc_id, valid);
	else
		ret = -EOPNOTSUPP;
	mutex_unlock(&p->lock);
	return ret;
}

static int airoha_mac_set_gem(struct xpon_device *xpon,
			      const struct xpon_gem_info *gem, bool valid)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	bool enc = (gem->crypto.status == XPON_UAPI_CRYPTO_ACTIVE);
	int ret;

	mutex_lock(&p->lock);
	if (p->mode.tech == XPON_TECH_GPON) {
		/*
		 * Preserve PLOAM-announced GEM encryption when OMCI creates
		 * or updates the GEM port without setting the encryption flag.
		 */
		if (valid && gem->gem_port_id < GPON_MAX_GEM_ID &&
		    test_bit(gem->gem_port_id, p->encrypted_gems))
			enc = true;
		ret = gpon_set_gem_hw(p, gem->gem_port_id, valid, enc);
	} else if (is_xgs_mode(&p->mode)) {
		bool unicast = (gem->type != XPON_UAPI_GEM_MULTICAST);

		ret = xgs_set_gem_hw(p, gem->gem_port_id, valid, enc, unicast);
	} else {
		ret = -EOPNOTSUPP;
	}
	mutex_unlock(&p->lock);
	return ret;
}

static int airoha_mac_set_omcc(struct xpon_device *xpon, u16 gem_port_id,
			       bool valid)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	int ret = 0;

	mutex_lock(&p->lock);
	if (p->mode.tech == XPON_TECH_GPON) {
		if (valid) {
			u32 onu_reg = gpon_rr(p, GPON_ONU_ID);
			u16 onu_id = onu_reg & ONU_ID_MASK;

			if (!(onu_reg & ONU_ID_VLD)) {
				mutex_unlock(&p->lock);
				return -EINVAL;
			}
			ret = gpon_set_tcont_hw(p, 0, onu_id, true);
			/* keep an OMCC encryption the OLT already announced */
			if (!ret)
				ret = gpon_set_gem_hw(p, gem_port_id, true,
						      gem_port_id < GPON_MAX_GEM_ID &&
						      test_bit(gem_port_id,
							       p->encrypted_gems));
			if (!ret) {
				gpon_wr(p, GPON_OMCI_ID,
					OMCI_PORT_VLD | (gem_port_id & OMCI_GPID_MASK));
				dev_dbg(p->dev,
					"GPON OMCC enabled: onu=%u tcont=0 gem=%u\n",
					onu_id, gem_port_id);
			} else {
				gpon_set_tcont_hw(p, 0, 0, false);
			}
		} else {
			gpon_wr(p, GPON_OMCI_ID, 0);
			gpon_set_gem_hw(p, gem_port_id, false, false);
			gpon_set_tcont_hw(p, 0, 0, false);
			dev_dbg(p->dev, "GPON OMCC disabled: gem=%u\n",
				gem_port_id);
		}
	} else if (is_xgs_mode(&p->mode)) {
		if (valid) {
			ret = xgs_set_tcont_hw(p, 0, p->xgs_onu_id, true);
			if (!ret)
				ret = xgs_set_gem_hw(p, gem_port_id, true,
						     false, true);
		} else {
			xgs_set_gem_hw(p, gem_port_id, false, false, true);
			xgs_set_tcont_hw(p, 0, 0, false);
		}
	}
	mutex_unlock(&p->lock);
	return ret;
}

static int airoha_mac_set_broadcast_key(struct xpon_device *xpon, u8 key_index,
					const u8 *key, size_t len, bool valid)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	unsigned int slot;
	u32 base, vld, bit;
	int i;

	if (!is_xgs_mode(&p->mode))
		return -EOPNOTSUPP;
	if (key_index != XGSPON_PLOAM_KEY_INDEX_FIRST &&
	    key_index != XGSPON_PLOAM_KEY_INDEX_SECOND)
		return -EINVAL;
	if (valid && (!key || len != XGSPON_PLOAM_KEY_LEN_AES128))
		return -EINVAL;

	slot = (key_index == XGSPON_PLOAM_KEY_INDEX_SECOND) ? 1 : 0;
	base = slot ? XGSPON_MAC_AES_BC_IDX1_KEY : XGSPON_MAC_AES_BC_IDX0_KEY;
	bit = slot ? XGSPON_MAC_DS_AES_BC_IDX1_VLD :
		     XGSPON_MAC_DS_AES_BC_IDX0_VLD;

	mutex_lock(&p->lock);
	if (valid) {
		memcpy(p->xgs_bc_key[slot], key, XGSPON_PLOAM_KEY_LEN_AES128);
		p->xgs_bc_key_valid[slot] = true;
		for (i = 0; i < 4; i++)
			xgs_wr(p, base + i * 4,
			       get_unaligned_be32(key + (3 - i) * 4));
		vld = xgs_rr(p, XGSPON_MAC_DS_AES_KEY_VLD) | bit;
		xgs_wr(p, XGSPON_MAC_DS_AES_KEY_VLD, vld);
	} else {
		vld = xgs_rr(p, XGSPON_MAC_DS_AES_KEY_VLD) & ~bit;
		xgs_wr(p, XGSPON_MAC_DS_AES_KEY_VLD, vld);
		for (i = 0; i < 4; i++)
			xgs_wr(p, base + i * 4, 0);
		memzero_explicit(p->xgs_bc_key[slot],
				 XGSPON_PLOAM_KEY_LEN_AES128);
		p->xgs_bc_key_valid[slot] = false;
	}
	mutex_unlock(&p->lock);
	return 0;
}

static int airoha_mac_set_port_crypto(struct xpon_device *xpon,
				      const struct xpon_crypto_port_info *cfg)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	bool enc = (cfg->status == XPON_UAPI_CRYPTO_ACTIVE);
	int ret = 0;

	/* Port-ID 0 is never encrypted, even if the OLT announces it. */
	if (p->mode.tech == XPON_TECH_GPON && !cfg->port_id)
		enc = false;

	mutex_lock(&p->lock);
	if (p->mode.tech == XPON_TECH_GPON) {
		if (cfg->port_id < GPON_MAX_GEM_ID) {
			if (cfg->port_id && enc)
				__set_bit(cfg->port_id, p->encrypted_gems);
			else
				__clear_bit(cfg->port_id, p->encrypted_gems);
		}
		ret = gpon_set_gem_hw(p, cfg->port_id, true,
				      cfg->port_id < GPON_MAX_GEM_ID &&
				      test_bit(cfg->port_id, p->encrypted_gems));
		if (!ret)
			dev_dbg(p->dev, "GPON GEM crypto: port=%u encrypted=%u\n",
				cfg->port_id,
				cfg->port_id < GPON_MAX_GEM_ID &&
				test_bit(cfg->port_id, p->encrypted_gems));
	} else if (is_xgs_mode(&p->mode)) {
		bool cur_valid = false, cur_uc = true, cur_enc = false;

		ret = xgs_read_gem_hw(p, cfg->port_id, &cur_valid, &cur_uc,
				      &cur_enc);
		if (!ret)
			ret = xgs_set_gem_hw(p, cfg->port_id, cur_valid, enc,
					     cur_valid ? cur_uc : true);
	} else if (xpon_tech_is_ieee(p->mode.tech)) {
		if (!cfg->port_id || cfg->port_id > ieee_llid_count(p))
			ret = -EINVAL;
		else if (enc && cfg->mode == XPON_UAPI_CRYPTO_EPON_AES128 &&
			 !airoha_is(p->eth, 7581, 7583))
			ret = -EOPNOTSUPP;
		else if (!enc)
			epon_llid_decrypt(p, cfg->port_id - 1, false, false);
		else
			epon_llid_decrypt(p, cfg->port_id - 1, true,
					  cfg->mode == XPON_UAPI_CRYPTO_EPON_AES128);
	} else {
		ret = -EOPNOTSUPP;
	}
	mutex_unlock(&p->lock);
	return ret;
}

static int epon_v2_program_aes_olt_mac(struct airoha_xpon *p, unsigned int idx)
{
	u32 mac_h = readl(p->epon_reg + XEPON_V2_OLT_MACADDR_H) &
		    XEPON_V2_DESEC_SRCADDR_H_MASK;
	u32 mac_l = readl(p->epon_reg + XEPON_V2_OLT_MACADDR_L);
	u32 cfg, val;

	writel(mac_l, p->epon_reg + XEPON_V2_DESEC_SRCADDR_VAL);
	cfg = XEPON_V2_DESEC_SRCADDR_RWCMD |
	      FIELD_PREP(XEPON_V2_DESEC_SRCADDR_LLID_MASK, idx) |
	      FIELD_PREP(XEPON_V2_DESEC_SRCADDR_H_MASK, mac_h);
	writel(cfg, p->epon_reg + XEPON_V2_DESEC_SRCADDR_CFG);
	return read_poll_timeout(readl, val, val & XEPON_V2_DESEC_SRCADDR_DONE,
				 1, 1000, false,
				 p->epon_reg + XEPON_V2_DESEC_SRCADDR_CFG);
}

static int airoha_mac_set_llid_key(struct xpon_device *xpon, u16 link_id,
				   u8 index, const u8 *key, size_t len)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	struct xpon_crypto_port_info info = {
		.port_id = link_id,
		.port_type = XPON_ENDPOINT_LLID,
		.mode = XPON_UAPI_CRYPTO_EPON_TRIPLE_CHURN,
		.status = XPON_UAPI_CRYPTO_ACTIVE,
		.direction = XPON_UAPI_CRYPTO_DIR_DOWNSTREAM,
		.key_index = index,
	};
	bool is_aes = (len == 16);
	u32 val, cmd;
	size_t words, i;
	int ret;

	if (!key || index > 1 || !link_id)
		return -EINVAL;
	mutex_lock(&p->lock);
	if (!xpon_tech_is_ieee(p->mode.tech)) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (is_aes && !airoha_is(p->eth, 7581, 7583)) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (link_id > ieee_llid_count(p)) {
		ret = -EINVAL;
		goto out;
	}
	words = is_aes ? 4 : (is_xepon_mode(&p->mode) ? 3 : 1);
	if (!is_aes && len != words * 3) {
		ret = -EINVAL;
		goto out;
	}
	if (!p->started || !READ_ONCE(p->llid[link_id - 1].valid)) {
		ret = -ENOLINK;
		goto out;
	}
	cmd = SEC_KEY_WRITE_CMD |
	      ((link_id - 1) << (airoha_is(p->eth, 7581, 7583) ? 8 : SEC_KEY_LLID_SHIFT)) |
	      (index << (airoha_is(p->eth, 7581, 7583) ? 4 : SEC_KEY_IDX_SHIFT));

	if (is_aes) {
		u32 crpt = readl(p->epon_reg + XEPON_V2_CRPT_CFG);
		bool is_1g = (p->xepon_wan_mode == XPON_SCU_WAN_MODE_XEPON_1G_1G);

		info.mode = XPON_UAPI_CRYPTO_EPON_AES128;
		epon_llid_decrypt(p, link_id - 1, true, true);
		crpt &= ~XEPON_V2_CRPT_DECRPT_MODE_MASK;
		crpt |= FIELD_PREP(XEPON_V2_CRPT_DECRPT_MODE_MASK,
				   is_1g ? 3 : 2); /* 3=CFB, 2=CTR */
		writel(crpt, p->epon_reg + XEPON_V2_CRPT_CFG);
		if (!is_1g) {
			ret = epon_v2_program_aes_olt_mac(p, link_id - 1);
			if (ret)
				goto out;
		}

		for (i = 0; i < 4; i++) {
			val = get_unaligned_be32(key + i * 4);
			epon_wr(p, EPON_SECURITY_KEY_DATA, val);
			epon_wr(p, EPON_SECURITY_KEY_CFG, cmd | (3 - i));
			ret = read_poll_timeout(epon_rr, val, val & SEC_KEY_DONE,
						1, 1000, false, p,
						EPON_SECURITY_KEY_CFG);
			if (ret)
				goto out;
		}

		xpon_report_port_crypto(xpon, &info);
		goto out;
	}

	if (airoha_is(p->eth, 7581, 7583))
		epon_llid_decrypt(p, link_id - 1, true, false);
	/* XEPON has three network-order 24-bit keys per inactive index. */
	for (i = 0; i < words; i++) {
		val = ((u32)key[i * 3] << 16) | ((u32)key[i * 3 + 1] << 8) |
		      key[i * 3 + 2];
		epon_wr(p, EPON_SECURITY_KEY_DATA, val);
		epon_wr(p, EPON_SECURITY_KEY_CFG, cmd | i);
		ret = read_poll_timeout(epon_rr, val, val & SEC_KEY_DONE, 1, 1000,
					false, p, EPON_SECURITY_KEY_CFG);
		if (ret)
			goto out;
	}
	if (!airoha_is(p->eth, 7581, 7583))
		epon_llid_decrypt(p, link_id - 1, true, false);
	xpon_report_port_crypto(xpon, &info);
out:
	mutex_unlock(&p->lock);
	return ret;
}

static int airoha_mac_get_llid_fec(struct xpon_device *xpon, u16 link_id,
				   bool *enable)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	if (!enable || !link_id)
		return -EINVAL;
	mutex_lock(&p->lock);
	if (!xpon_tech_is_ieee(p->mode.tech) || link_id > ieee_llid_count(p)) {
		mutex_unlock(&p->lock);
		return -EINVAL;
	}
	*enable = (p->xepon_wan_mode == XPON_SCU_WAN_MODE_XEPON_10G_10G) ?
		  true : epon_llid_get_fec(p, link_id - 1);
	mutex_unlock(&p->lock);
	return 0;
}

static int airoha_mac_set_llid_fec(struct xpon_device *xpon, u16 link_id,
				   bool enable)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	if (!link_id)
		return -EINVAL;
	mutex_lock(&p->lock);
	if (!xpon_tech_is_ieee(p->mode.tech) || link_id > ieee_llid_count(p)) {
		mutex_unlock(&p->lock);
		return -EINVAL;
	}
	/* 10G/10G XEPON enforces RS-FEC in hardware. */
	if (p->xepon_wan_mode != XPON_SCU_WAN_MODE_XEPON_10G_10G)
		epon_llid_set_fec(p, link_id - 1, enable);
	mutex_unlock(&p->lock);
	return 0;
}

static int airoha_mac_set_llid_admin(struct xpon_device *xpon, u16 link_id,
				     bool enable)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	unsigned long flags;
	int idx = link_id - 1;

	mutex_lock(&p->lock);
	if (!xpon_tech_is_ieee(p->mode.tech) ||
	    !link_id || link_id > ieee_llid_count(p)) {
		mutex_unlock(&p->lock);
		return -EINVAL;
	}
	spin_lock_irqsave(&p->epon_lock, flags);
	if (p->llid[idx].admin_enabled != enable) {
		bool was_valid = p->llid[idx].valid;

		p->llid[idx].admin_enabled = enable;
		if (p->started) {
			if (!enable && was_valid)
				epon_send_local_deregister(p, idx);
			epon_invalidate_llid(p, idx, false);
		}
	}
	spin_unlock_irqrestore(&p->epon_lock, flags);
	mutex_unlock(&p->lock);
	return 0;
}

static int airoha_mac_set_llid_mac(struct xpon_device *xpon, u16 link_id,
				   const u8 *mac_addr)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	int idx = link_id - 1;
	int ret = 0;

	if (!mac_addr || !is_valid_ether_addr(mac_addr))
		return -EINVAL;

	mutex_lock(&p->lock);
	if (!xpon_tech_is_ieee(p->mode.tech) ||
	    !link_id || link_id > ieee_llid_count(p)) {
		mutex_unlock(&p->lock);
		return -EINVAL;
	}
	ether_addr_copy(p->llid[idx].mac_addr, mac_addr);
	if (p->started)
		ret = epon_program_mac(p, idx, mac_addr);
	mutex_unlock(&p->lock);
	return ret;
}

static int airoha_mac_set_llid_loopback(struct xpon_device *xpon, u16 link_id,
					bool enable)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	unsigned int idx = link_id - 1;
	u32 reg, bit, val;

	mutex_lock(&p->lock);
	if (!xpon_tech_is_ieee(p->mode.tech) ||
	    !link_id || link_id > ieee_llid_count(p)) {
		mutex_unlock(&p->lock);
		return -EINVAL;
	}
	reg = idx < 8 ? EPON_LLID0_3_CFG + (idx / 4) * 4 :
	      XEPON_EN7580_LLID8_11_CFG + ((idx - 8) / 4) * 4;
	bit = BIT(0) << ((idx % 4) * 8);
	val = epon_rr(p, reg);
	if (enable)
		val |= bit;
	else
		val &= ~bit;
	epon_wr(p, reg, val);
	p->llid[idx].loopback = enable;
	mutex_unlock(&p->lock);
	return 0;
}

static int airoha_mac_get_llid_stats(struct xpon_device *xpon, u16 link_id,
				     struct xpon_port_stats *stats)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	if (!stats || !link_id)
		return -EINVAL;

	mutex_lock(&p->lock);
	if (!xpon_tech_is_ieee(p->mode.tech) || link_id > ieee_llid_count(p)) {
		mutex_unlock(&p->lock);
		return -EINVAL;
	}
	if (!p->started || link_id > 1) {
		/*
		 * Hardware only exposes global MAC-level RX/TX Ethernet
		 * counters rather than per-LLID counters; report them on
		 * link_id 1 only to avoid duplicating counts across LLIDs.
		 */
		mutex_unlock(&p->lock);
		return 0;
	}
	if (airoha_is(p->eth, 7581, 7583)) {
		stats->rx_packets = readl(p->epon_reg + XEPON_V2_RXMBI_ETH_CNT);
		stats->tx_packets = readl(p->epon_reg + XEPON_V2_TXMBI_ETH_CNT);
	} else {
		stats->rx_packets = epon_rr(p, EPON_RXMBI_ETH_CNT);
		stats->tx_packets = epon_rr(p, EPON_TXMBI_ETH_CNT);
	}
	stats->valid = true;
	mutex_unlock(&p->lock);
	return 0;
}

static int airoha_epon_report_rw(struct airoha_xpon *p, u16 link_id,
				 struct xpon_report_config *cfg, bool write)
{
	u32 slot = link_id - 1;
	u32 reg = EPON_RPT_CFG, shift = slot * 2;
	u32 cmd, val, rpt;
	int ret;

	if (!xpon_tech_is_ieee(p->mode.tech))
		return -EOPNOTSUPP;
	if (!link_id || link_id > ieee_llid_count(p) || cfg->queue >= 8 ||
	    cfg->set >= 3 || (write && (cfg->sets > 3 || cfg->threshold_tq > 0xffff)))
		return -EINVAL;
	if (!READ_ONCE(p->started))
		return -EHOSTDOWN;
	if (airoha_is(p->eth, 7581, 7583)) {
		reg = slot >= 16 ? XEPON_EN7580_RPT_CFG2 : EPON_RPT_CFG;
		shift = (slot % 16) * 2;
	} else if (AIROHA_XGSPON(p->eth)) {
		if (slot >= 16) {
			reg = XEPON_EN7580_RPT_CFG3;
			shift = (slot - 16) * 2;
		} else if (slot >= 8) {
			reg = XEPON_EN7580_RPT_CFG2;
			shift = (slot - 8) * 2;
		}
	}

	mutex_lock(&p->epon_dba_lock);
	if (!airoha_is(p->eth, 7581, 7583) && AIROHA_XGSPON(p->eth))
		epon_wr(p, XEPON_EN7580_RPT_QTHLD_CFG2, slot / 8);
	cmd = (airoha_is(p->eth, 7581, 7583) ? slot << 24 : (slot & 7) << 3) |
	      (cfg->set << 6) | cfg->queue;
	if (write)
		cmd |= BIT(31) | ((cfg->threshold_tq & 0xffff) << 8);
	epon_wr(p, EPON_RPT_QTHLD_CFG, cmd);
	udelay(1);
	ret = read_poll_timeout(epon_rr, val, val & BIT(30), 1, 100, false,
				p, EPON_RPT_QTHLD_CFG);
	if (!ret) {
		rpt = epon_rr(p, reg);
		if (write) {
			rpt = (rpt & ~(3U << shift)) | ((cfg->sets & 3U) << shift);
			epon_wr(p, reg, rpt);
			if (airoha_is(p->eth, 7581, 7583) && cfg->queue_bitmap) {
				u32 bmap = cfg->queue_bitmap & 0xff;

				writel((bmap << 8) | bmap,
				       p->epon_reg + XEPON_V2_RPT_BMAP);
			}
		} else {
			cfg->threshold_tq = FIELD_GET(GENMASK(23, 8), val);
			cfg->sets = (rpt >> shift) & 3;
			if (airoha_is(p->eth, 7581, 7583))
				cfg->queue_bitmap =
					readl(p->epon_reg + XEPON_V2_RPT_BMAP) & 0xff;
		}
	}
	mutex_unlock(&p->epon_dba_lock);
	return ret;
}

static int airoha_mac_get_report(struct xpon_device *xpon, u16 link_id,
				 struct xpon_report_config *cfg)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	int ret;

	mutex_lock(&p->lock);
	ret = airoha_epon_report_rw(p, link_id, cfg, false);
	mutex_unlock(&p->lock);
	return ret;
}

static int airoha_mac_set_report(struct xpon_device *xpon, u16 link_id,
				 const struct xpon_report_config *cfg)
{
	struct xpon_report_config tmp = *cfg;
	struct airoha_xpon *p = xpon_device_priv(xpon);
	int ret;

	mutex_lock(&p->lock);
	ret = airoha_epon_report_rw(p, link_id, &tmp, true);
	mutex_unlock(&p->lock);
	return ret;
}

static int airoha_mac_resolve_endpoint(struct xpon_device *xpon,
				       struct xpon_endpoint_config *ep)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	unsigned long flags;

	if (ep->type == XPON_ENDPOINT_LLID) {
		if (!xpon_tech_is_ieee(p->mode.tech) || !ep->link_id ||
		    ep->link_id > ieee_llid_count(p))
			return -EINVAL;
		spin_lock_irqsave(&p->epon_lock, flags);
		ep->channel = ep->link_id - 1;
		ep->wire_id = p->llid[ep->channel].value;
		spin_unlock_irqrestore(&p->epon_lock, flags);
	}
	return 0;
}

static int airoha_mac_get_hw_status(struct xpon_device *xpon,
				    struct xpon_hw_status *st)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	if (!READ_ONCE(p->started))
		return 0;

	if (p->mode.tech == XPON_TECH_GPON) {
		u32 onu = gpon_rr(p, GPON_ONU_ID);

		st->valid |= XPON_HW_F_SUPERFRAME | XPON_HW_F_ONU_ID |
			     XPON_HW_F_EQD | XPON_HW_F_COUNTERS;
		st->superframe = gpon_read_superframe(p);
		st->onu_id = (onu & ONU_ID_VLD) ? (onu & ONU_ID_MASK) :
			     GPON_PLOAM_ONU_UNASSIGNED;
		st->eqd = p->gpon_eqd;
		st->eqd_byte_delay = p->byte_delay;
		st->eqd_bit_delay = p->bit_delay;
		st->rx_frames = gpon_rr(p, GPON_DBG_RX_GEM_CNT);
		st->tx_frames = gpon_rr(p, GPON_DBG_TX_GEM_CNT);
		st->rx_crc_errors = gpon_rr(p, GPON_DBG_RX_CRC_ERR_CNT);
		st->rx_hec_1bit = gpon_rr(p, GPON_DBG_GEM_HEC_ONE_ERR_CNT);
		st->rx_hec_2bit = gpon_rr(p, GPON_DBG_GEM_HEC_TWO_ERR_CNT);
		st->rx_hec_uc = gpon_rr(p, GPON_DBG_GEM_HEC_UC_ERR_CNT);
		st->rx_hec_errors = (u64)st->rx_hec_1bit + st->rx_hec_2bit +
				    st->rx_hec_uc;
	} else if (is_xgs_mode(&p->mode)) {
		u32 sf_h1, sf_l, sf_h2;
		u32 hlend_hec, alloc_hec, hdr_hec, phy_hec;

		do {
			sf_h1 = xgs_rr(p, XGSPON_MAC_DBG_DS_SPF_CNT_H) &
				XGSPON_MAC_DBG_DS_SPF_H_MASK;
			sf_l = xgs_rr(p, XGSPON_MAC_DBG_DS_SPF_CNT_L);
			sf_h2 = xgs_rr(p, XGSPON_MAC_DBG_DS_SPF_CNT_H) &
				XGSPON_MAC_DBG_DS_SPF_H_MASK;
		} while (sf_h1 != sf_h2);

		st->valid |= XPON_HW_F_SUPERFRAME | XPON_HW_F_ONU_ID |
			     XPON_HW_F_EQD | XPON_HW_F_COUNTERS;
		st->superframe = ((u64)sf_h1 << 32) | sf_l;
		st->onu_id = p->xgs_onu_id;
		st->eqd = (p->mode.tech == XPON_TECH_XGPON) ?
			  xgs_rr(p, XGSPON_MAC_EQD) :
			  (xgs_rr(p, XGSPON_MAC_EQD) >> 2);
		st->rx_frames = xgs_rr(p, XGSPON_MAC_RX_XGEM_CNT);
		st->tx_frames = xgs_rr(p, XGSPON_MAC_TX_XGEM_CNT);
		st->rx_crc_errors = xgs_rr(p, XGSPON_MAC_RX_ETH_FCS_ERR_CNT);
		hlend_hec = xgs_rr(p, XGSPON_MAC_RX_HLEND_HEC_CNT);
		alloc_hec = xgs_rr(p, XGSPON_MAC_RX_ALLOC_HEC_CNT);
		hdr_hec = xgs_rr(p, XGSPON_MAC_RX_HDR_HEC_CNT);
		phy_hec = xgs_rr(p, XGSPON_MAC_RX_PHY_HEC_ERR_CNT);
		st->rx_hec_errors =
			(u64)(hlend_hec & 0xff) + ((hlend_hec >> 8) & 0xff) +
			((hlend_hec >> 16) & 0xff) +
			(alloc_hec & 0xff) + ((alloc_hec >> 8) & 0xff) +
			((alloc_hec >> 16) & 0xff) +
			(hdr_hec & 0xff) + ((hdr_hec >> 8) & 0xff) +
			((hdr_hec >> 16) & 0xff) +
			(phy_hec & 0xffff) + (phy_hec >> 16);
		st->fifo_errors = p->xgs_fifo_errors;
	} else if (xpon_tech_is_ieee(p->mode.tech)) {
		st->valid |= XPON_HW_F_SUPERFRAME;
		st->superframe = epon_rr(p, EPON_LOCAL_TIME);
	}

#if IS_REACHABLE(CONFIG_PTP_1588_CLOCK)
	if (p->tod) {
		struct timespec64 ts;

		mutex_lock(&p->tod->lock);
		if (!tod_read_time(p->tod, &ts, NULL)) {
			st->valid |= XPON_HW_F_TOD;
			st->tod_synced = p->tod->synced;
			st->tod.seconds = ts.tv_sec;
			st->tod.nanoseconds = ts.tv_nsec;
		}
		mutex_unlock(&p->tod->lock);
	} else
#endif
	if (p->mode.tech == XPON_TECH_GPON) {
		st->valid |= XPON_HW_F_TOD;
		st->tod_synced = p->gpon_tod_synced;
		st->tod.seconds = gpon_rr(p, GPON_TOD_CUR_SEC_L32);
		st->tod.nanoseconds = gpon_rr(p, GPON_TOD_CUR_NSEC);
	}
	return 0;
}

static int airoha_mac_get_crypto_status(struct xpon_device *xpon,
					struct xpon_crypto_status *cs)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	if (!READ_ONCE(p->started))
		return 0;

	if (p->mode.tech == XPON_TECH_GPON) {
		u32 cfg_sf = gpon_rr(p, GPON_AES_CFG) & AES_KEY_SWITCH_CNT_MASK;
		u32 active_key_or = 0;
		int i;

		for (i = 0; i < 4; i++)
			active_key_or |= gpon_rr(p, GPON_AES_ACTIVE_KEY0 + i * 4);

		if (cfg_sf)
			cs->key_switch_superframe = cfg_sf;
		else if (p->gpon_key_sf && !cs->key_switch_superframe)
			cs->key_switch_superframe = p->gpon_key_sf;

		if (active_key_or || p->aes_key_active ||
		    cs->key_switch_superframe) {
			cs->mode = XPON_UAPI_CRYPTO_GPON_AES128_CTR;
			if (active_key_or || p->aes_key_active)
				cs->state = XPON_UAPI_CRYPTO_ACTIVE;
			else if (cs->state == XPON_UAPI_CRYPTO_OFF)
				cs->state = XPON_UAPI_CRYPTO_PENDING;
		}
	} else if (is_xgs_mode(&p->mode) && p->xgs_keys_ready) {
		u32 kidx = xgs_rr(p, XGSPON_MAC_CUR_KIDX);

		cs->mode = XPON_UAPI_CRYPTO_XGSPON_AES128_CTR;
		if (cs->state == XPON_UAPI_CRYPTO_OFF)
			cs->state = XPON_UAPI_CRYPTO_ACTIVE;
		cs->ploam_ik_active = !(kidx & XGSPON_MAC_PIK_INDEX);
		cs->omcc_ik_active = !(kidx & XGSPON_MAC_OIK_INDEX);
	} else if (xpon_tech_is_ieee(p->mode.tech) && epon_llid_any_decrypt(p)) {
		cs->mode = XPON_UAPI_CRYPTO_EPON_TRIPLE_CHURN;
		cs->state = XPON_UAPI_CRYPTO_ACTIVE;
	}
	return 0;
}

static int gpon_read_gem_mib(struct airoha_xpon *p, u16 gem_port_id, u8 type,
			     u64 *out)
{
	u32 cmd = FIELD_PREP(GPON_MIB_TYPE_MASK, type) |
		  FIELD_PREP(GPON_MIB_GPID_MASK, gem_port_id);

	gpon_wr(p, GPON_MIB_CTRL_STS, cmd);
	udelay(1);
	if (gpon_wait_bits(p, GPON_MIB_CTRL_STS, GPON_MIB_CMD_DONE,
			   GPON_CMD_TIMEOUT_US))
		return -ETIMEDOUT;

	*out = ((u64)gpon_rr(p, GPON_MIB_RDATA_H32) << 32) |
	       gpon_rr(p, GPON_MIB_RDATA_L32);
	return 0;
}

static int xgs_read_gem_mib(struct airoha_xpon *p, u16 gem_port_id, u8 type,
			    u64 *out)
{
	u32 cfg, cmd;

	cfg = xgs_rr(p, XGSPON_MAC_MIB_TBL_CONFIG) & ~XGSPON_MAC_MIB_TBL_RD_CLR;
	xgs_wr(p, XGSPON_MAC_MIB_TBL_CONFIG, cfg);

	cmd = FIELD_PREP(XGSPON_MAC_MIB_TYPE_MASK, type) |
	      FIELD_PREP(XGSPON_MAC_MIB_GPID_MASK, gem_port_id);
	xgs_wr(p, XGSPON_MAC_MIB_CTRL_STS, cmd);
	udelay(1);
	if (xgs_wait_bits(p, XGSPON_MAC_MIB_CTRL_STS, XGSPON_MAC_MIB_CMD_DONE,
			  XGSPON_MAC_CMD_TIMEOUT_US))
		return -ETIMEDOUT;

	*out = ((u64)xgs_rr(p, XGSPON_MAC_MIB_RDATA_H32) << 32) |
	       xgs_rr(p, XGSPON_MAC_MIB_RDATA_L32);
	return 0;
}

static int airoha_mac_get_gem_stats(struct xpon_device *xpon, u16 gem_port_id,
				    struct xpon_port_stats *stats)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	u64 rx_pkts = 0, rx_bytes = 0, tx_pkts = 0, tx_bytes = 0;
	int ret = 0;

	mutex_lock(&p->lock);
	if (!p->started)
		goto out_unlock;

	if (p->mode.tech == XPON_TECH_GPON) {
		if (gem_port_id >= GPON_MAX_GEM_ID) {
			ret = -EINVAL;
			goto out_unlock;
		}
		ret = gpon_read_gem_mib(p, gem_port_id, 0, &rx_pkts) ?:
		      gpon_read_gem_mib(p, gem_port_id, 1, &rx_bytes) ?:
		      gpon_read_gem_mib(p, gem_port_id, 2, &tx_pkts) ?:
		      gpon_read_gem_mib(p, gem_port_id, 3, &tx_bytes);
	} else if (is_xgs_mode(&p->mode)) {
		if (gem_port_id == 0xffff) {
			ret = -EINVAL;
			goto out_unlock;
		}
		ret = xgs_read_gem_mib(p, gem_port_id, 0, &rx_pkts) ?:
		      xgs_read_gem_mib(p, gem_port_id, 1, &rx_bytes) ?:
		      xgs_read_gem_mib(p, gem_port_id, 2, &tx_pkts) ?:
		      xgs_read_gem_mib(p, gem_port_id, 3, &tx_bytes);
	} else {
		goto out_unlock;
	}

	if (!ret) {
		stats->rx_packets = rx_pkts;
		stats->rx_bytes = rx_bytes;
		stats->tx_packets = tx_pkts;
		stats->tx_bytes = tx_bytes;
		stats->valid = true;
	}

out_unlock:
	mutex_unlock(&p->lock);
	return ret;
}

static const struct xpon_ploam_hw_ops airoha_ploam_hw_ops = {
	.gpon_send_upstream	= gpon_ploam_send_up,
	.gpon_set_onu_id	= gpon_ploam_set_onu_id,
	.gpon_set_eqd_o4	= gpon_ploam_set_eqd_o4,
	.gpon_adjust_eqd_o5	= gpon_ploam_adjust_eqd_o5,
	.gpon_enable_us_fec	= gpon_ploam_enable_us_fec,
	.gpon_set_overhead	= gpon_ploam_set_overhead,
	.gpon_set_t3_preamble	= gpon_ploam_set_t3_preamble,
	.gpon_set_key_switch_time = gpon_ploam_set_key_switch,
	.gpon_generate_key	= gpon_ploam_generate_key,
	.gpon_set_ber_interval	= gpon_ploam_set_ber_interval,
	.gpon_state_changed	= gpon_ploam_state_changed,
	.gpon_deactivate	= gpon_ploam_deactivate,
	.gpon_set_rdi		= gpon_ploam_set_rdi,

	.xgs_reset		= xgs_ploam_reset,
	.xgs_set_state		= xgs_ploam_set_state,
	.xgs_set_profile	= xgs_ploam_set_profile,
	.xgs_set_onu_id		= xgs_ploam_set_onu_id,
	.xgs_set_eqd		= xgs_ploam_set_eqd,
	.xgs_send_upstream	= xgs_ploam_send_up,
	.xgs_key_report		= xgs_ploam_key_report,
	.xgs_key_clear		= xgs_ploam_key_clear,
};

/*
 * Briefly pause/resume MAC TX MBI bursts while a BoB updates multi-byte DAC
 * registers across an 8-bit MSB boundary (mirrors vendor mbi_ctrl_set()).
 */
static int airoha_mac_set_tx_pause(struct xpon_device *xpon, bool pause)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	unsigned long flags;
	enum xpon_tech tech;

	spin_lock_irqsave(&p->mbi_lock, flags);
	if (!READ_ONCE(p->started)) {
		spin_unlock_irqrestore(&p->mbi_lock, flags);
		return 0;
	}

	tech = READ_ONCE(p->mode.tech);
	if (tech == XPON_TECH_GPON) {
		gpon_rmw(p, GPON_MBI_MPI_STOP, MBI_TX_STOP,
			 pause ? MBI_TX_STOP : 0);
		gpon_rr(p, GPON_MBI_MPI_STOP);
	} else if (xpon_tech_is_ieee(tech)) {
		u32 val = epon_rr(p, EPON_GLB_CFG);

		if (pause)
			val |= GLB_CFG_TXMBI_STOP;
		else
			val &= ~GLB_CFG_TXMBI_STOP;
		epon_wr(p, EPON_GLB_CFG, val);
		epon_rr(p, EPON_GLB_CFG);
	} else if (is_xgs_mode(&p->mode)) {
		u32 val = xgs_rr(p, XGSPON_MAC_MBI_MPI_STOP);

		if (pause)
			val |= XGSPON_MAC_MBI_TX_STOP;
		else
			val &= ~XGSPON_MAC_MBI_TX_STOP;
		xgs_wr(p, XGSPON_MAC_MBI_MPI_STOP, val);
		xgs_rr(p, XGSPON_MAC_MBI_MPI_STOP);
	}
	spin_unlock_irqrestore(&p->mbi_lock, flags);

	return 0;
}

static const struct xpon_mac_ops airoha_mac_ops = {
	.prepare_mode		= airoha_mac_prepare_mode,
	.start			= airoha_mac_start,
	.stop			= airoha_mac_stop,
	.set_identity		= airoha_mac_set_identity,
	.set_tod		= airoha_mac_set_tod,
	.send_dying_gasp	= airoha_mac_send_dying_gasp,
	.set_dying_gasp_hw	= airoha_mac_set_dying_gasp_hw,
	.set_tx_pause		= airoha_mac_set_tx_pause,
	.set_holdover		= airoha_mac_set_holdover,
	.set_msk		= airoha_mac_set_msk,
	.set_tcont		= airoha_mac_set_tcont,
	.set_tcont_qos		= airoha_mac_set_tcont_qos,
	.set_tcont_trtcm	= airoha_mac_set_tcont_trtcm,
	.set_queue_drop		= airoha_mac_set_queue_drop,
	.set_gem		= airoha_mac_set_gem,
	.set_omcc		= airoha_mac_set_omcc,
	.set_llid_admin		= airoha_mac_set_llid_admin,
	.set_llid_mac		= airoha_mac_set_llid_mac,
	.set_llid_loopback	= airoha_mac_set_llid_loopback,
	.set_llid_key		= airoha_mac_set_llid_key,
	.get_llid_fec		= airoha_mac_get_llid_fec,
	.set_llid_fec		= airoha_mac_set_llid_fec,
	.get_llid_stats		= airoha_mac_get_llid_stats,
	.get_report		= airoha_mac_get_report,
	.set_report		= airoha_mac_set_report,
	.set_port_crypto	= airoha_mac_set_port_crypto,
	.set_broadcast_key	= airoha_mac_set_broadcast_key,
	.resolve_endpoint	= airoha_mac_resolve_endpoint,
	.get_hw_status		= airoha_mac_get_hw_status,
	.get_crypto_status	= airoha_mac_get_crypto_status,
	.get_gem_stats		= airoha_mac_get_gem_stats,
	.ploam_ops		= &airoha_ploam_hw_ops,
};

/* ---------------- SoC Mode & Limit Descriptors ---------------- */

static const struct xpon_link_mode airoha_1g_modes[] = {
	{ .tech = XPON_TECH_GPON, .rx_rate_mbps = 2488, .tx_rate_mbps = 1244 },
	{ .tech = XPON_TECH_EPON, .rx_rate_mbps = 1250, .tx_rate_mbps = 1250 },
};

static const struct xpon_link_mode airoha_1g_sym_modes[] = {
	{ .tech = XPON_TECH_GPON, .rx_rate_mbps = 2488, .tx_rate_mbps = 1244 },
	{ .tech = XPON_TECH_GPON, .rx_rate_mbps = 2488, .tx_rate_mbps = 2488 },
	{ .tech = XPON_TECH_EPON, .rx_rate_mbps = 1250, .tx_rate_mbps = 1250 },
};

static const struct xpon_link_mode airoha_10g_modes[] = {
	{ .tech = XPON_TECH_GPON, .rx_rate_mbps = 2488, .tx_rate_mbps = 1244 },
	{ .tech = XPON_TECH_EPON, .rx_rate_mbps = 1250, .tx_rate_mbps = 1250 },
	{ .tech = XPON_TECH_XGPON, .rx_rate_mbps = 9953, .tx_rate_mbps = 2488 },
	{ .tech = XPON_TECH_XGSPON, .rx_rate_mbps = 9953, .tx_rate_mbps = 9953 },
	{ .tech = XPON_TECH_XEPON, .rx_rate_mbps = 10312, .tx_rate_mbps = 1250 },
	{ .tech = XPON_TECH_XEPON, .rx_rate_mbps = 10312, .tx_rate_mbps = 10312 },
};

static const struct xpon_link_mode airoha_10g_sym_modes[] = {
	{ .tech = XPON_TECH_GPON, .rx_rate_mbps = 2488, .tx_rate_mbps = 1244 },
	{ .tech = XPON_TECH_GPON, .rx_rate_mbps = 2488, .tx_rate_mbps = 2488 },
	{ .tech = XPON_TECH_EPON, .rx_rate_mbps = 1250, .tx_rate_mbps = 1250 },
	{ .tech = XPON_TECH_XGPON, .rx_rate_mbps = 9953, .tx_rate_mbps = 2488 },
	{ .tech = XPON_TECH_XGSPON, .rx_rate_mbps = 9953, .tx_rate_mbps = 9953 },
	{ .tech = XPON_TECH_XEPON, .rx_rate_mbps = 10312, .tx_rate_mbps = 1250 },
	{ .tech = XPON_TECH_XEPON, .rx_rate_mbps = 10312, .tx_rate_mbps = 10312 },
};

static int airoha_mac_get_limits(struct xpon_device *xpon,
				 const struct xpon_link_mode *mode,
				 struct xpon_mac_limits *lim)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	lim->max_tconts = GPON_MAX_TCONT;
	lim->max_gems = GPON_MAX_GEM_ID;
	lim->max_llids = EPON_MAX_LLID;
	if (AIROHA_XGSPON(p->eth))
		lim->max_llids = XEPON_MAX_LLID;
	lim->max_endpoints = 32;
	lim->max_queues = 8;
	lim->max_report_sets = 3;
	lim->capabilities = XPON_MAC_CAP_DYING_GASP | XPON_MAC_CAP_CRYPTO |
			    XPON_MAC_CAP_ENDPOINTS | XPON_MAC_CAP_REPORT |
			    XPON_MAC_CAP_LINK_ADMIN | XPON_MAC_CAP_SUPERFRAME |
			    XPON_MAC_CAP_QOS_TRTCM |
			    XPON_MAC_CAP_LOOPBACK | XPON_MAC_CAP_HOLDOVER;
	if (!xpon_tech_is_ieee(mode->tech) || airoha_is(p->eth, 7581, 7583))
		lim->capabilities |= XPON_MAC_CAP_AES128;
	if (p->tod || mode->tech == XPON_TECH_GPON)
		lim->capabilities |= XPON_MAC_CAP_TOD;
	if (is_xgs_mode(mode))
		lim->capabilities |= XPON_MAC_CAP_HW_MIC | XPON_MAC_CAP_BC_KEY;

	return 0;
}

int airoha_xpon_add_hw(struct airoha_eth *eth, struct device_node *np,
		       struct net_device *netdev)
{
	struct platform_device *pdev = to_platform_device(eth->dev);
	struct device *dev = eth->dev;
	struct xpon_mac_desc *desc;
	struct airoha_xpon *priv;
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

	desc = devm_kzalloc(dev, sizeof(*desc), GFP_KERNEL);
	if (!desc) {
		ret = -ENOMEM;
		dev_err(dev, "failed to allocate xpon_mac_desc\n");
		goto err_release;
	}

	priv->dev = dev;
	priv->eth = eth;
	priv->devres_group = group;
	priv->desc = desc;
	priv->dying_gasp_hw_en = true;

	if (AIROHA_XGSPON(eth)) {
		priv->xgs_valid_gems = devm_bitmap_zalloc(dev,
							  XGSPON_MAX_GEM_ID,
							  GFP_KERNEL);
		if (!priv->xgs_valid_gems) {
			ret = -ENOMEM;
			goto err_release;
		}
	}

	mutex_init(&priv->lock);
	spin_lock_init(&priv->mbi_lock);
	mutex_init(&priv->epon_dba_lock);
	spin_lock_init(&priv->ploam_tx_lock);
	spin_lock_init(&priv->epon_lock);
	INIT_WORK(&priv->gpon_irq_work, gpon_irq_work_fn);
	INIT_WORK(&priv->xgs_irq_work, xgs_irq_work_fn);
	priv->llid[0].admin_enabled = true;
	INIT_WORK(&priv->epon_retire_work, epon_retire_work_fn);
	INIT_DELAYED_WORK(&priv->epon_watchdog, epon_watchdog_fn);
	INIT_DELAYED_WORK(&priv->ber_work, gpon_ber_work_fn);
	INIT_DELAYED_WORK(&priv->dying_gasp_reenable_work,
			  airoha_dying_gasp_reenable_work);

	priv->base = devm_platform_ioremap_resource_byname(pdev, "xmac");
	if (IS_ERR(priv->base)) {
		ret = dev_err_probe(dev, PTR_ERR(priv->base),
				    "failed to map xmac registers\n");
		goto err_release;
	}

	priv->gpon_reg = priv->base + GPON_REG_OFFSET;
	priv->xgspon_reg = priv->base + XGSPON_REG_OFFSET;
	priv->epon_reg = priv->base + EPON_REG_OFFSET;

	priv->scu = syscon_regmap_lookup_by_phandle_optional(dev->of_node,
							  "airoha,scu");
	if (!priv->scu)
		priv->scu = syscon_regmap_lookup_by_phandle_optional(np,
								  "airoha,scu");
	if (IS_ERR(priv->scu)) {
		ret = PTR_ERR(priv->scu);
		dev_err(dev, "error on get scu regmap: %d\n", ret);
		goto err_release;
	}

	priv->mac_reset = devm_reset_control_get_optional_exclusive(dev, "xmac");
	if (IS_ERR(priv->mac_reset)) {
		ret = PTR_ERR(priv->mac_reset);
		goto err_release;
	}

	tod_init(pdev, priv);

	desc->get_limits = airoha_mac_get_limits;
	desc->name = AIROHA_XGSPON(priv->eth) ? "airoha-10g" : "airoha-1g";
	if (airoha_is(priv->eth, 7583)) {
		desc->modes = airoha_10g_sym_modes;
		desc->num_modes = ARRAY_SIZE(airoha_10g_sym_modes);
	} else if (AIROHA_XGSPON(priv->eth)) {
		desc->modes = airoha_10g_modes;
		desc->num_modes = ARRAY_SIZE(airoha_10g_modes);
	} else if (airoha_is(priv->eth, 7552)) {
		desc->modes = airoha_1g_sym_modes;
		desc->num_modes = ARRAY_SIZE(airoha_1g_sym_modes);
	} else {
		desc->modes = airoha_1g_modes;
		desc->num_modes = ARRAY_SIZE(airoha_1g_modes);
	}
	
	priv->xpon = xpon_device_alloc(dev, priv->desc, &airoha_mac_ops, priv);
	if (IS_ERR(priv->xpon)) {
		ret = PTR_ERR(priv->xpon);
		tod_remove(priv);
		goto err_release;
	}

	if (!airoha_is(priv->eth, 751221, 751627, 7528)) {
		priv->mac_irq = platform_get_irq_byname_optional(pdev, "xmac");
		if (priv->mac_irq > 0) {
			ret = devm_request_irq(dev, priv->mac_irq,
					       airoha_xpon_mac_irq, 0,
					       "airoha-xpon-mac", priv);
			if (ret) {
				dev_err_probe(dev, ret,
					      "failed to request xmac IRQ\n");
				xpon_device_free(priv->xpon);
				tod_remove(priv);
				goto err_release;
			}
		}
	}

	priv->dying_gasp_irq = platform_get_irq_byname_optional(pdev, "gasp");
	if (priv->dying_gasp_irq <= 0)
		priv->dying_gasp_irq = platform_get_irq_byname_optional(pdev,
								     "dying-gasp");
	if (priv->dying_gasp_irq > 0) {
		ret = devm_request_irq(dev, priv->dying_gasp_irq,
				       airoha_dying_gasp_irq, 0,
				       "airoha-xpon-dg", priv);
		if (ret) {
			dev_warn(dev, "dying-gasp IRQ request failed: %d\n", ret);
			priv->dying_gasp_irq = 0;
		}
	}

	/* Bind fwnode to the GDM2 xPON child node (phys/bobs/xpon-unis/netdev) */
	xpon_device_set_fwnode(priv->xpon, of_fwnode_handle(np));

	ret = xpon_device_register(priv->xpon);
	if (ret) {
		if (priv->mac_irq > 0)
			devm_free_irq(dev, priv->mac_irq, priv);
		if (priv->dying_gasp_irq > 0)
			disable_irq(priv->dying_gasp_irq);
		cancel_delayed_work_sync(&priv->dying_gasp_reenable_work);
		if (priv->dying_gasp_irq > 0)
			devm_free_irq(dev, priv->dying_gasp_irq, priv);
		xpon_device_free(priv->xpon);
		tod_remove(priv);
		goto err_release;
	}

	eth->xpon = priv;
	devres_close_group(dev, group);
	dev_info(dev, "registered Airoha %s MAC on %pOF (async PHY/BoB bind)\n",
		 desc->name, np);
	return 0;

err_release:
	devres_release_group(dev, group);
	return ret;
}

void airoha_xpon_del_hw(struct airoha_eth *eth)
{
	struct airoha_xpon *priv = eth->xpon;
	struct device *dev = eth->dev;
	void *group;

	if (!priv)
		return;

	eth->xpon = NULL;
	group = priv->devres_group;
	xpon_device_unregister(priv->xpon);
	if (priv->mac_irq > 0)
		devm_free_irq(dev, priv->mac_irq, priv);
	if (priv->dying_gasp_irq > 0)
		disable_irq(priv->dying_gasp_irq);
	cancel_delayed_work_sync(&priv->dying_gasp_reenable_work);
	if (priv->dying_gasp_irq > 0)
		devm_free_irq(dev, priv->dying_gasp_irq, priv);
	xpon_device_free(priv->xpon);
	tod_remove(priv);
	devres_release_group(dev, group);
}

void airoha_xpon_shutdown_hw(struct airoha_eth *eth)
{
	struct airoha_xpon *p = eth->xpon;

	if (!p || !p->xpon)
		return;

	airoha_mac_stop(p->xpon);
}
