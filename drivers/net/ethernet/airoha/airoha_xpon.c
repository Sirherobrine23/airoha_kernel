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
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <net/xpon.h>
#include <net/xpon/ploam.h>
#include <net/xpon/ploam_msg.h>

#include "airoha_eth.h"
#include "airoha_xpon.h"

struct airoha_xpon_match_data {
	enum airoha_ids version;
	u32 gpon_irq_mask;
	u8 gpon_fine_delay;
	u16 gpon_rsp_time_activation;
	u16 gpon_idle_gem_threshold;
	u8 gpon_guard_bits_override;
	u8 gpon_sn_tx_power_mode;
	bool has_10g;
	bool ieee_v2;
	bool gpon_dbru_48b;
	bool gpon_disable_bwm_len_check;
	bool gpon_has_del_rx_stop;
	bool gpon_reset_dbg_dly;
	bool mac_irq_via_eth;
	bool gpon_adjust_rx_delay;
	bool gpon_reset_on_start;
	bool gpon_has_mpi;
	bool scu_dying_gasp_status;
};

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
	const struct airoha_xpon_match_data *data;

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
	struct xpon_link_mode mode;
	bool started;
	bool xgs_keys_ready;
	u8 xepon_wan_mode;

	/* Cached GPON / XGS-PON state */
	u8 hw_sn[XPON_SN_LEN];
	u8 hw_reg_id[XPON_REG_ID_LEN];
	u8 aes_key[16];
	u32 byte_delay;
	u8 bit_delay;
	u32 gpon_eqd;
	u32 gpon_key_sf;
	u16 xgs_onu_id;
	u32 xgs_fifo_errors;
	bool gpon_o5;
	bool aes_key_active;
	DECLARE_BITMAP(encrypted_gems, GPON_MAX_GEM_ID);

	/* GPON PLOAM RX SPSC queue (drained in hard IRQ, processed in WQ) */
	spinlock_t ploam_tx_lock;
	struct gpon_ploam_msg ploam_q[128];
	u16 ploam_head;
	u16 ploam_tail;
	atomic_t gpon_diag_irq;
	atomic_t gpon_aes_switched;
	atomic_t xgs_reg_sent;
	unsigned long gpon_diag_next;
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
	if (!p->data->ieee_v2)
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
	return p->data->has_10g ? XEPON_MAX_LLID : EPON_MAX_LLID;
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
		val = p->data->has_10g ?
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
				  XPON_SCU_WAN_MODE_MASK(p->data->version),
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

static int gpon_set_mpi_stop(struct airoha_xpon *p, bool stop)
{
	u32 bits = MPI_RX_STOP | MPI_TX_STOP;

	if (!p->data->gpon_has_mpi)
		return 0;

	if (stop) {
		gpon_rmw(p, GPON_MBI_MPI_STOP, bits, bits);
		return gpon_wait_bits(p, GPON_MBI_MPI_STOP,
				      MPI_RX_STOP_DONE | MPI_TX_STOP_DONE,
				      GPON_CMD_TIMEOUT_US);
	}

	gpon_rmw(p, GPON_MBI_MPI_STOP, bits, 0);
	return 0;
}

static inline u32 gpon_read_superframe(struct airoha_xpon *p)
{
	return gpon_rr(p, GPON_DBG_DS_SPF_CNT) & GPON_DBG_DS_SPF_MASK;
}

static void gpon_program_sn(struct airoha_xpon *p)
{
	gpon_wr(p, GPON_VENDOR_ID, get_unaligned_be32(p->hw_sn));
	gpon_wr(p, GPON_VS_SN, get_unaligned_be32(p->hw_sn + 4));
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

static int gpon_hw_prepare(struct airoha_xpon *p)
{
	struct net_device *ndev = xpon_device_netdev(p->xpon);
	u32 sn_cfg, mbi, stop_mask = MBI_RX_STOP | MBI_TX_STOP;
	int ret;

	/*
	 * Match vendor gponDevMbiStop(XPON_DISABLE): release GPON/PSE MBI
	 * first, wait 1 ms, enable GDM2 RX channels, then wait another 1 ms.
	 */
	gpon_rmw(p, GPON_MBI_MPI_STOP, MBI_RX_STOP | MBI_TX_STOP, 0);
	ret = gpon_set_mpi_stop(p, false);
	if (ret)
		return ret;
	mdelay(1);

	if (ndev) {
		ret = airoha_eth_set_xpon_datapath(ndev, XPON_MODE_GPON, true);
		if (ret)
			return ret;
		mdelay(1);
	}

	gpon_wr(p, GPON_DBG_GRP_0, ~0U);
	gpon_wr(p, GPON_DBG_GRP_1, ~0U);

	if (p->data->gpon_reset_dbg_dly)
		gpon_wr(p, GPON_DBG_DLY, DBG_DLY_RESET_DEFAULT);
	gpon_rmw(p, GPON_DBG_DLY, DBG_DLY_FINE_INT_MASK,
		 FIELD_PREP(DBG_DLY_FINE_INT_MASK, p->data->gpon_fine_delay));
	gpon_rmw(p, GPON_DBG_IDLE_GEM_THLD, GENMASK(15, 0),
		 p->data->gpon_idle_gem_threshold);

	if (p->data->gpon_dbru_48b)
		gpon_rmw(p, GPON_GBL_CFG, GBL_CFG_SR_BLK_SIZE_MASK,
			 GPON_DBRU_BLOCK_SIZE_48B);
	if (p->data->gpon_disable_bwm_len_check)
		gpon_rmw(p, GPON_DBG_BWM_FILTER_CTRL,
			 BWM_FILTER_LEN_VALID_CHECK_EN, 0);

	mbi = gpon_rr(p, GPON_MBI_MPI_STOP);
	if (p->data->gpon_has_mpi)
		stop_mask |= MPI_RX_STOP | MPI_TX_STOP;
	if (mbi & stop_mask) {
		dev_err(p->dev, "failed to release GPON MBI/MPI: %#08x\n", mbi);
		return -EIO;
	}

	/* Reset activation context (IRQs stay masked until PLOAM enters O2) */
	gpon_wr(p, GPON_INT_ENABLE, 0);
	gpon_rmw(p, GPON_GBL_CFG, GBL_CFG_US_FEC_EN, 0);
	gpon_wr(p, GPON_ONU_ID, GPON_PLOAM_ONU_UNASSIGNED);
	gpon_wr(p, GPON_ACTIVATION_ST, GPON_O1_INITIAL);
	gpon_wr(p, GPON_PRE_ASSIGNED_DLY, 0);
	gpon_wr(p, GPON_EQD, 0);
	gpon_wr(p, GPON_RSP_TIME, p->data->gpon_rsp_time_activation);

	sn_cfg = gpon_rr(p, GPON_SN_MSG_CFG);
	sn_cfg &= ~(SN_MSG_CFG_SN_REQ_THR_MASK | SN_MSG_CFG_RANDOM_DELAY_MASK);
	sn_cfg |= FIELD_PREP(SN_MSG_CFG_SN_REQ_THR_MASK, GPON_SN_REQ_THRESHOLD);
	if (p->data->gpon_sn_tx_power_mode) {
		sn_cfg &= ~SN_MSG_CFG_TX_POWER_MODE_MASK;
		sn_cfg |= FIELD_PREP(SN_MSG_CFG_TX_POWER_MODE_MASK,
				     p->data->gpon_sn_tx_power_mode);
	}
	gpon_wr(p, GPON_SN_MSG_CFG, sn_cfg);
	gpon_program_sn(p);
	gpon_load_aes_shadow(p, p->aes_key, 0);

	p->byte_delay = 0;
	p->bit_delay = 0;
	p->gpon_eqd = 0;
	p->gpon_key_sf = 0;
	p->gpon_o5 = false;
	p->aes_key_active = false;
	bitmap_zero(p->encrypted_gems, GPON_MAX_GEM_ID);
	p->ploam_head = 0;
	p->ploam_tail = 0;
	atomic_set(&p->gpon_diag_irq, 0);
	atomic_set(&p->gpon_aes_switched, 0);
	p->gpon_diag_next = jiffies;
	return 0;
}

static void gpon_hw_stop(struct airoha_xpon *p)
{
	u32 stop = MBI_RX_STOP | MBI_TX_STOP;

	cancel_delayed_work(&p->ber_work);
	gpon_wr(p, GPON_INT_ENABLE, 0);
	gpon_wr(p, GPON_INT_STATUS, U32_MAX);
	gpon_wr(p, GPON_OMCI_ID, 0);
	gpon_wr(p, GPON_ONU_ID, GPON_PLOAM_ONU_UNASSIGNED);
	gpon_wr(p, GPON_ACTIVATION_ST, GPON_O1_INITIAL);
	gpon_wr(p, GPON_RSP_TIME, GPON_RSP_TIME_RESET);
	if (p->data->gpon_has_del_rx_stop)
		stop |= DEL_RX_STOP;
	gpon_rmw(p, GPON_MBI_MPI_STOP, stop, stop);
	gpon_set_mpi_stop(p, true);
	p->gpon_o5 = false;
	p->gpon_key_sf = 0;
	p->aes_key_active = false;
	bitmap_zero(p->encrypted_gems, GPON_MAX_GEM_ID);
}

static int gpon_set_tcont_hw(struct airoha_xpon *p, u16 slot, u16 alloc_id,
			     bool valid)
{
	struct net_device *ndev = xpon_device_netdev(p->xpon);
	int ret;

	if (slot >= GPON_MAX_TCONT)
		return -EINVAL;

	if (!valid && ndev)
		airoha_eth_set_xpon_tcont_channel(ndev, slot, false);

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

	if (valid && ndev)
		airoha_eth_set_xpon_tcont_channel(ndev, slot, true);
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
		if (!ret && read_valid == valid && read_encrypt == encrypt)
			return 0;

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
	return 0;
}

static void gpon_ploam_set_onu_id(struct xpon_device *xpon, u8 onu_id)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	if (onu_id == GPON_PLOAM_ONU_UNASSIGNED)
		gpon_wr(p, GPON_ONU_ID, GPON_PLOAM_ONU_UNASSIGNED);
	else
		gpon_wr(p, GPON_ONU_ID, ONU_ID_VLD | (onu_id & ONU_ID_MASK));
}

static void gpon_ploam_set_eqd_o4(struct xpon_device *xpon,
				  u32 byte_delay, u8 bit_delay)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	p->byte_delay = byte_delay;
	p->bit_delay = bit_delay;
	p->gpon_eqd = (byte_delay & ~7U) | (bit_delay & 7U);
	gpon_wr(p, GPON_EQD, byte_delay);
	dev_dbg(p->dev, "GPON O4 EqD: byte_delay=%u bit_delay=%u eqd=%u\n",
		byte_delay, bit_delay, p->gpon_eqd);
}

static void gpon_ploam_adjust_eqd_o5(struct xpon_device *xpon, u32 new_eqd)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	int delta = (int)new_eqd - (int)p->gpon_eqd;
	int int_byte_delay, K, A, B, a;

	if (!delta)
		return;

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
}

static void gpon_ploam_enable_us_fec(struct xpon_device *xpon)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	gpon_rmw(p, GPON_GBL_CFG, GBL_CFG_US_FEC_EN, GBL_CFG_US_FEC_EN);
}

static int gpon_ploam_set_overhead(struct xpon_device *xpon,
				   u8 guard_bits, u8 t1_pbits, u8 t2_pbits,
				   u8 t3_pbits, const u8 delim[3],
				   bool delay_mode, u16 delay_time)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	u8 eff_guard = guard_bits;
	u32 pre_dly;

	if (p->data->gpon_guard_bits_override) {
		struct xpon_phy *phy = xpon_device_phy(xpon);

		eff_guard = p->data->gpon_guard_bits_override;
		if (phy) {
			struct xpon_phy_gpon_overhead ovh = {
				.guard_bits = eff_guard,
				.t1_pbits = t1_pbits,
				.t2_pbits = t2_pbits,
				.t3_pattern = t3_pbits,
				.delimiter = { delim[0], delim[1], delim[2] },
			};
			xpon_phy_set_gpon_overhead(phy, &ovh);
		}
	} else if (!eff_guard) {
		eff_guard = GPON_PHY_GUARD_BIT_NUM;
	}

	dev_dbg(p->dev,
		"GPON overhead: guard=%u(eff=%u) t1=%u t2=%u t3=%u delim=%02x:%02x:%02x delay_mode=%u delay=%u\n",
		guard_bits, eff_guard, t1_pbits, t2_pbits, t3_pbits,
		delim[0], delim[1], delim[2], delay_mode, delay_time);

	gpon_wr(p, GPON_PLOu_GUARD_BIT, eff_guard);
	gpon_wr(p, GPON_PLOu_PRMBL_TYPE1_2, ((u32)t1_pbits << 16) | t2_pbits);
	pre_dly = (delay_mode ? PRE_DLY_EN : 0) | (delay_time & PRE_DLY_MASK);
	gpon_wr(p, GPON_PRE_ASSIGNED_DLY, pre_dly);

	if (p->data->gpon_adjust_rx_delay) {
		u32 probe, rx_delay, rsp_time, fixed;

		gpon_wr(p, GPON_DBG_PROBE_CTRL, DBG_PROBE_RX_DELAY_SEL);
		probe = gpon_rr(p, GPON_DBG_PROBE_HIGH32);
		rx_delay = FIELD_GET(DBG_PROBE_RX_DELAY_MASK, probe);
		rsp_time = gpon_rr(p, GPON_RSP_TIME) & 0xffff;
		fixed = rx_delay / 2;
		if (rsp_time > p->data->gpon_rsp_time_activation)
			fixed += 4 * (rsp_time - p->data->gpon_rsp_time_activation);
		fixed &= FIELD_MAX(DBG_DLY_FIX_PHY_RX_DLY_MASK);
		gpon_rmw(p, GPON_DBG_DLY,
			 DBG_DLY_PHY_RX_DLY_SEL | DBG_DLY_FIX_PHY_RX_DLY_MASK,
			 DBG_DLY_PHY_RX_DLY_SEL |
			 FIELD_PREP(DBG_DLY_FIX_PHY_RX_DLY_MASK, fixed));
	}
	return 0;
}

static void gpon_ploam_set_t3_preamble(struct xpon_device *xpon,
				       u8 o3_t3, u8 o5_t3)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	dev_dbg(p->dev, "GPON T3 preamble: O3=%u O5=%u\n", o3_t3, o5_t3);
	gpon_wr(p, GPON_PLOu_PRMBL_TYPE3,
		BIT(24) | ((u32)o5_t3 << 8) | o3_t3);
}

static void gpon_ploam_set_key_switch(struct xpon_device *xpon, u32 superframe)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	p->gpon_key_sf = superframe & AES_KEY_SWITCH_CNT_MASK;
	gpon_wr(p, GPON_AES_CFG, p->gpon_key_sf);
	dev_info(p->dev, "GPON AES key switch superframe=%u (cur_sf=%u)\n",
		 p->gpon_key_sf, gpon_read_superframe(p));
}

static int gpon_ploam_generate_key(struct xpon_device *xpon, u8 key[16])
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	dev_info(p->dev, "GPON generating a new AES key\n");
	get_random_bytes(key, 16);
	memcpy(p->aes_key, key, 16);
	p->aes_key_active = false;
	gpon_load_aes_shadow(p, key, 0);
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

static void gpon_ploam_state_changed(struct xpon_device *xpon,
				     enum gpon_state state)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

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

	if (state == GPON_O2_STANDBY) {
		u32 irq_mask = p->data->gpon_irq_mask ?
			       p->data->gpon_irq_mask : GPON_INT_DEFAULT_MASK;
		int drain = 64;

		if (p->dying_gasp_irq > 0)
			irq_mask &= ~INT_DYING_GASP;

		p->byte_delay = 0;
		p->bit_delay = 0;
		p->gpon_eqd = 0;
		while (drain-- > 0 &&
		       (gpon_rr(p, GPON_PLOAMd_FIFO_STS) & PLOAMd_FIFO_USED_MASK))
			(void)gpon_rr(p, GPON_PLOAMd_RDATA);
		gpon_wr(p, GPON_RSP_TIME, p->data->gpon_rsp_time_activation);
		gpon_wr(p, GPON_INT_STATUS, U32_MAX);
		gpon_wr(p, GPON_INT_ENABLE, irq_mask);
	} else if (state == GPON_O5_OPERATION) {
		if (p->data->gpon_has_del_rx_stop)
			gpon_rmw(p, GPON_MBI_MPI_STOP, DEL_RX_STOP, 0);
	}

	if (p->gpon_o5 && READ_ONCE(p->ber_interval_ms))
		mod_delayed_work(system_wq, &p->ber_work,
				 msecs_to_jiffies(READ_ONCE(p->ber_interval_ms)));
	else if (!p->gpon_o5)
		cancel_delayed_work(&p->ber_work);
}

static void gpon_ploam_deactivate(struct xpon_device *xpon)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	struct net_device *ndev = xpon_device_netdev(xpon);
	u16 slot;

	gpon_wr(p, GPON_OMCI_ID, 0);
	gpon_wr(p, GPON_EQD, 0);
	gpon_wr(p, GPON_PRE_ASSIGNED_DLY, 0);
	gpon_rmw(p, GPON_GBL_CFG, GBL_CFG_US_FEC_EN, 0);
	gpon_wr(p, GPON_AES_CFG, 0);
	for (slot = 0; slot < GPON_MAX_TCONT; slot++)
		gpon_set_tcont_hw(p, slot, 0, false);
	p->gpon_key_sf = 0;
	p->aes_key_active = false;
	atomic_set(&p->gpon_aes_switched, 0);
	bitmap_zero(p->encrypted_gems, GPON_MAX_GEM_ID);
	if (ndev)
		airoha_eth_xpon_retire_all(ndev);
}

static void gpon_irq_work_fn(struct work_struct *work)
{
	struct airoha_xpon *p = container_of(work, struct airoha_xpon,
					     gpon_irq_work);
	u32 diag;

	while (READ_ONCE(p->ploam_tail) != READ_ONCE(p->ploam_head)) {
		u16 tail = p->ploam_tail;
		struct gpon_ploam_msg msg = p->ploam_q[tail];

		smp_store_release(&p->ploam_tail, (tail + 1) & 127);
		xpon_ploam_gpon_rx(p->xpon, &msg);
	}

	if (atomic_xchg(&p->gpon_aes_switched, 0) && READ_ONCE(p->started)) {
		p->aes_key_active = true;
		dev_info(p->dev, "GPON AES key switch done (sf=%u)\n",
			 gpon_read_superframe(p));
	}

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

static int xgs_integrity_init(struct airoha_xpon *p)
{
	static const u8 default_msk[16] = XGSPON_PLOAM_DEFAULT_MSK;
	int i, ret;

	p->xgs_keys_ready = false;
	xgs_wr(p, XGSPON_MAC_VENDOR_ID, get_unaligned_be32(p->hw_sn));
	xgs_wr(p, XGSPON_MAC_VS_SN, get_unaligned_be32(p->hw_sn + 4));
	for (i = 0; i < 9; i++)
		xgs_wr(p, XGSPON_MAC_REG_ID + i * 4,
		       get_unaligned_be32(p->hw_reg_id + (8 - i) * 4));
	for (i = 0; i < 4; i++) {
		xgs_wr(p, XGSPON_MAC_MSK + i * 4,
		       get_unaligned_be32(default_msk + (3 - i) * 4));
		xgs_wr(p, XGSPON_MAC_PIK1 + i * 4, 0x55555555);
	}

	ret = xgs_key_gen(p, BIT(1), 0) ?:
	      xgs_key_gen(p, BIT(2), XGSPON_MAC_OIK1) ?:
	      xgs_key_gen(p, BIT(4), XGSPON_MAC_KEK1) ?:
	      xgs_key_gen(p, BIT(0), XGSPON_MAC_MSK) ?:
	      xgs_key_gen(p, BIT(1), 0) ?:
	      xgs_key_gen(p, BIT(2), XGSPON_MAC_OIK0) ?:
	      xgs_key_gen(p, BIT(3), XGSPON_MAC_PIK0) ?:
	      xgs_key_gen(p, BIT(4), XGSPON_MAC_KEK0);
	if (ret)
		return ret;

	xgs_wr(p, XGSPON_MAC_SW_SET_KIDX, XGSPON_MAC_DEFAULT_KEYS);
	xgs_wr(p, XGSPON_MAC_EPDROP_EN, XGSPON_MAC_DROP_BAD_MIC);
	xgs_wr(p, XGSPON_MAC_FIFO_ERR_STS, XGSPON_MAC_PLOAM_FIFO_ERRORS);
	xgs_wr(p, XGSPON_MAC_FIFO_ERR_ENABLE, XGSPON_MAC_PLOAM_FIFO_ERRORS);
	p->xgs_keys_ready = true;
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
	xgs_wr(p, XGSPON_MAC_RSP_TIME, XGSPON_MAC_RSP_TIME_DEFAULT);
	val = xgs_rr(p, XGSPON_MAC_IDLE_GEM_CTRL);
	val &= ~XGSPON_MAC_IDLE_THRESHOLD;
	val |= FIELD_PREP(XGSPON_MAC_IDLE_THRESHOLD, XGSPON_MAC_IDLE_DEFAULT);
	xgs_wr(p, XGSPON_MAC_IDLE_GEM_CTRL, val);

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

	p->xgs_onu_id = XGSPON_PLOAM_ONU_ID_UNASSIGNED;
	return xgs_integrity_init(p);
}

static int xgs_ploam_reset(struct xpon_device *xpon)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	return xgs_hw_prepare(p, true);
}

static int xgs_ploam_set_state(struct xpon_device *xpon,
			       enum xgspon_state state)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	bool tx = (state == XGSPON_O2_3 || state == XGSPON_O4 ||
		   state == XGSPON_O5);

	xgs_wr(p, XGSPON_MAC_MBI_MPI_STOP,
	       (state == XGSPON_O5) ? 0 :
	       (tx ? (XGSPON_MAC_MBI_RX_STOP | XGSPON_MAC_MBI_TX_STOP) :
		     XGSPON_MAC_STOP_MASK));
	xgs_wr(p, XGSPON_MAC_ACTIVATION_ST, state);
	xgs_wr(p, XGSPON_MAC_PLOAMU_CTRL, tx ? 0 : XGSPON_MAC_PLOAMU_SW_CTRL);
	xgs_wr(p, XGSPON_MAC_INT_ENABLE, p->started ? XGSPON_MAC_INT_MASK : 0);
	return 0;
}

static int xgs_ploam_set_profile(struct xpon_device *xpon,
				 const struct xgspon_ploam_burst_profile *prof)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	u32 reg, val, shift;

	if (prof->index >= 4)
		return -EINVAL;

	val = xgs_rr(p, XGSPON_MAC_US_PROF_VLD);
	val &= ~BIT(prof->index * 8);
	xgs_wr(p, XGSPON_MAC_US_PROF_VLD, val);

	reg = XGSPON_MAC_PROF_LEN + (prof->index / 2) * 4;
	shift = (prof->index % 2) * 16;
	val = xgs_rr(p, reg) & ~(0xffffU << shift);
	val |= (prof->preamble_len * prof->preamble_repeat +
		prof->delimiter_len) << shift;
	xgs_wr(p, reg, val);

	xgs_wr(p, XGSPON_MAC_PON_TAG, get_unaligned_be32(prof->pon_tag + 4));
	xgs_wr(p, XGSPON_MAC_PON_TAG + 4, get_unaligned_be32(prof->pon_tag));

	shift = prof->index * 8;
	val = xgs_rr(p, XGSPON_MAC_US_PROF_VLD) & ~(0xffU << shift);
	val |= (1U | ((u32)prof->version << 4)) << shift;
	xgs_wr(p, XGSPON_MAC_US_PROF_VLD, val);
	return 0;
}

static int xgs_ploam_set_onu_id(struct xpon_device *xpon, u16 onu_id)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	p->xgs_onu_id = onu_id;
	xgs_wr(p, XGSPON_MAC_ONU_ID, XGSPON_MAC_ONU_VALID | onu_id);
	return 0;
}

static int xgs_ploam_set_eqd(struct xpon_device *xpon, u32 eqd)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	if (eqd > U32_MAX / 4)
		return -ERANGE;
	xgs_wr(p, XGSPON_MAC_EQD, eqd << 2);
	return 0;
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

	kidx = (body[2] == XGSPON_PLOAM_UP_REGISTRATION) ? 0 :
	       (xgs_rr(p, XGSPON_MAC_CUR_KIDX) & XGSPON_MAC_PIK_INDEX);
	airoha_xgspon_fifo_encode(words, body, !!kidx);
	for (i = 0; i < XGSPON_MAC_TX_WORDS; i++)
		xgs_wr(p, XGSPON_MAC_PLOAMU_WDATA, words[i]);
	return 0;
}

static int xgs_set_tcont_hw(struct airoha_xpon *p, u16 slot, u16 alloc_id,
			    bool valid)
{
	u32 cmd;

	if (slot >= XGSPON_MAC_TCONTS)
		return -EINVAL;
	cmd = XGSPON_MAC_TCONT_WRITE | FIELD_PREP(XGSPON_MAC_TCONT_INDEX, slot) |
	      (valid ? (XGSPON_MAC_TCONT_VALID | alloc_id) :
		       XGSPON_PLOAM_ONU_ID_UNASSIGNED);
	xgs_wr(p, XGSPON_MAC_TCONT_ID_CFG, cmd);
	return xgs_wait_bits(p, XGSPON_MAC_TCONT_ID_STS, XGSPON_MAC_CMD_DONE,
			     XGSPON_MAC_CMD_TIMEOUT_US);
}

static int xgs_set_gem_hw(struct airoha_xpon *p, u16 gem_port_id,
			  bool valid, bool encrypt)
{
	u32 cmd = XGSPON_MAC_GEM_WRITE | XGSPON_MAC_GEM_UNICAST | gem_port_id;

	if (valid)
		cmd |= XGSPON_MAC_GEM_VALID;
	if (encrypt)
		cmd |= XGSPON_MAC_GEM_ENCRYPT;
	xgs_wr(p, XGSPON_MAC_GEM_PORT_CFG, cmd);
	return xgs_wait_bits(p, XGSPON_MAC_GEM_PORT_STS, XGSPON_MAC_CMD_DONE,
			     XGSPON_MAC_CMD_TIMEOUT_US);
}

static void xgs_irq_work_fn(struct work_struct *work)
{
	struct airoha_xpon *p = container_of(work, struct airoha_xpon,
					     xgs_irq_work);
	int budget = 64;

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
		xpon_ploam_xgs_rx(p->xpon, body, sizeof(body), p->xgs_keys_ready);
	}
}

/* ---------------- EPON / XEPON MAC Hardware Operations ---------------- */

static u32 epon_llid_off(struct airoha_xpon *p, int idx)
{
	if (p->data->has_10g && idx >= 8)
		return XEPON_EN7580_LLID8_STS + (idx - 8) * 4;
	return EPON_LLID0_DSCVRY_STS + idx * 4;
}

static void epon_llid_decrypt(struct airoha_xpon *p, unsigned int idx, bool enable)
{
	u32 reg = idx < 8 ? EPON_LLID0_3_CFG + (idx / 4) * 4 :
		XEPON_EN7580_LLID8_11_CFG + ((idx - 8) / 4) * 4;
	u32 shift = (idx % 4) * 8;
	u32 value = epon_rr(p, reg);

	/* Select triple churning rather than AES, then enable after key loading. */
	value &= ~(GENMASK(2, 1) << shift);
	if (enable)
		value |= BIT(2) << shift;
	epon_wr(p, reg, value);
}

static void epon_llid_set_fec(struct airoha_xpon *p, unsigned int idx, bool enable)
{
	u32 reg = idx < 8 ? EPON_LLID0_3_CFG + (idx / 4) * 4 :
		XEPON_EN7580_LLID8_11_CFG + ((idx - 8) / 4) * 4;
	u32 bit = BIT(3) << ((idx % 4) * 8);
	u32 value = epon_rr(p, reg);

	if (enable)
		value |= bit;
	else
		value &= ~bit;
	epon_wr(p, reg, value);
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
	if (p->data->has_10g)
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
	if (!p->data->has_10g)
		epon_wr(p, EPON_TRX_ADJUST_TIME1, 0x002ffff1 + (sync << 16));
	p->epon_sync_time = sync;
}

static int epon_hw_prepare(struct airoha_xpon *p)
{
	struct net_device *ndev = xpon_device_netdev(p->xpon);
	u32 cfg, int_en, dygsp;
	int i, ret;

	epon_wr(p, EPON_INT_EN, 0);
	if (p->data->has_10g)
		epon_wr(p, XEPON_EN7580_INT_EN3, 0);

	ret = airoha_xpon_reset_mac(p);
	if (ret)
		return ret;

	if (p->data->has_10g) {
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

	epon_wr(p, EPON_GRD_THRSHLD,
		p->data->has_10g ? 8 : EPON_TIMEDRIFT_THRSHLD);
	if (p->data->has_10g) {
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
		if (p->data->ieee_v2) {
			writel(0xffff, p->epon_reg + XEPON_V2_RPT_BMAP);
			epon_wr(p, EPON_RPT_CFG, 0x1);
		} else if (p->xepon_wan_mode != XPON_SCU_WAN_MODE_XEPON_10G_10G) {
			v = readl(p->epon_reg + XEPON_EN7580_TXSCH_CFG);
			writel(v | XEPON_TXSCH_RPT_QSIZE_MGNT_SEL,
			       p->epon_reg + XEPON_EN7580_TXSCH_CFG);
		}
		v = epon_rr(p, EPON_TX_CAL_CNST);
		epon_wr(p, EPON_TX_CAL_CNST,
			(v & ~EPON_TX_CAL_CNST_IPG_MASK) | EPON_IPG_DEFAULT);
	} else {
		u32 cal_cnst = EPON_TX_CAL_CNST_DEFAULT;

		epon_wr(p, EPON_TRX_ADJUST_TIME1, EPON_TRX_ADJUST_TIME1_DEF);
		epon_wr(p, EPON_TRX_ADJUST_TIME2, EPON_TRX_ADJUST_TIME2_DEF);
		epon_wr(p, EPON_TXFETCH_CFG, EPON_TXFETCH_DEFAULT);
		epon_wr(p, EPON_LASER_ONOFF_TIME, EPON_LASER_ONOFF_DEFAULT);
		if (p->data->version == econet_en7528)
			cal_cnst = 0x2612010c;
		cal_cnst = (cal_cnst & ~EPON_TX_CAL_CNST_IPG_MASK) | EPON_IPG_DEFAULT;
		epon_wr(p, EPON_TX_CAL_CNST, cal_cnst);
		if (p->data->version == airoha_en7523 ||
		    p->data->version == airoha_an7552)
			epon_wr(p, EPON_SNF_MPCP_OAM_CTL, 0x382b0000);
	}

	cfg = epon_rr(p, EPON_GLB_CFG);
	cfg |= GLB_CFG_DISCV_BURST_EN;
	if (!p->data->has_10g)
		cfg |= GLB_CFG_LOC_CNT_SYNC_METHOD;
	cfg &= ~(GLB_CFG_MPCP_FWD | GLB_CFG_FCS_ERR_FWD |
		 GLB_CFG_TXMBI_STOP | GLB_CFG_RXMBI_STOP |
		 GLB_CFG_TXMPI_STOP | GLB_CFG_RXMPI_STOP);
	epon_wr(p, EPON_GLB_CFG, cfg);

	epon_wr(p, EPON_PENDING_GNT_NUM, EPON_PENDING_GNT_DEFAULT);
	epon_wr(p, EPON_MPCP_TIMEOUT_INTVL,
		p->data->has_10g ?
		(EPON_MPCP_TMOUT_SHUT_DOWN_DISC | 0x1f4) :
		EPON_MPCP_TIMEOUT_DEFAULT);
	epon_wr(p, EPON_RPT_TIMEOUT_INTVL,
		p->data->has_10g ? 0x10 : EPON_RPT_TIMEOUT_DEFAULT);
	epon_wr(p, EPON_MAX_FUTURE_GNT, EPON_MAX_FUTURE_GNT_DEFAULT);
	epon_wr(p, EPON_MIN_PROC_TIME, EPON_MIN_PROC_TIME_DEFAULT);

	dygsp = epon_rr(p, EPON_DYINGGSP_CFG);
	if (!(dygsp & EPON_DYINGGSP_COUNT_MASK))
		dygsp |= (p->data->has_10g ? 3U : 1U) << 8;
	epon_wr(p, EPON_DYINGGSP_CFG, dygsp | EPON_DYINGGSP_HW_EN);

	p->registered_llids = 0;
	p->epon_cmd_llid = -1;
	p->epon_next_llid = 0;
	p->epon_sync_time = EPON_SYNC_TIME_DEFAULT;
	p->epon_reset_pending = false;
	p->epon_rearm_mask = 0;
	p->epon_retire_mask = 0;
	p->epon_report_mask = 0;

	for (i = 0; i < ieee_llid_count(p); i++) {
		epon_llid_decrypt(p, i, false);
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
			xpon_report_llid(p->xpon, i + 1, 0, p->llid[i].mac_addr,
					 XPON_LINK_REGISTERING, true, i);
		}
	}

	int_en = EPON_INT_DISCV_GATE | GENMASK(8, 1) | EPON_INT_MPCP_TIMEOUT |
		 EPON_INT_TIMEDRFT |
		 EPON_INT_REG_REQ_DONE | EPON_INT_REG_ACK_DONE;
	epon_wr(p, EPON_INT_STATUS, U32_MAX);
	epon_wr(p, EPON_INT_EN, int_en);
	if (p->data->has_10g) {
		epon_wr(p, XEPON_EN7580_INT_STATUS3, GENMASK(23, 0));
		epon_wr(p, XEPON_EN7580_INT_EN3, GENMASK(23, 0));
	}
	xpon_report_registration(p->xpon, XPON_REGISTRATION_DISCOVERY);
	return 0;
}

static void epon_hw_stop(struct airoha_xpon *p)
{
	unsigned long flags;
	u32 stop_bits = GLB_CFG_TXMBI_STOP | GLB_CFG_RXMBI_STOP;
	u32 val;
	int i;

	epon_wr(p, EPON_INT_EN, 0);
	if (p->data->has_10g) {
		epon_wr(p, XEPON_EN7580_INT_EN3, 0);
		epon_wr(p, XEPON_EN7580_INT_STATUS3, GENMASK(23, 0));
		stop_bits |= GLB_CFG_TXMPI_STOP | GLB_CFG_RXMPI_STOP;
	}
	epon_wr(p, EPON_INT_STATUS, U32_MAX);
	epon_wr(p, EPON_GLB_CFG, epon_rr(p, EPON_GLB_CFG) | stop_bits);
	if (p->data->has_10g) {
		u32 sts_reg = p->data->ieee_v2 ? XEPON_V2_GLB_STS1 :
						 XEPON_EN7580_GLB_STS;
		u32 done_mask = p->data->ieee_v2 ?
			(XEPON_V2_TXMBI_STOP_STS | XEPON_V2_TXMPI_STOP_STS) :
			(XEPON_EN7580_TXMBI_STOP_STS | XEPON_EN7580_TXMPI_STOP_STS);

		read_poll_timeout_atomic(readl, val, (val & done_mask) == done_mask,
					 10, 1000, false, p->epon_reg + sts_reg);
	}
	spin_lock_irqsave(&p->epon_lock, flags);
	p->registered_llids = 0;
	p->epon_cmd_llid = -1;
	for (i = 0; i < ieee_llid_count(p); i++) {
		epon_llid_decrypt(p, i, false);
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
	unsigned long flags;
	unsigned int reg_llids;
	bool any_reported = false;
	int idx;

	/* Serialize channel retirement/rearming with MAC stop and mode changes. */
	mutex_lock(&p->lock);
	for (idx = 0; idx < ieee_llid_count(p); idx++) {
		struct airoha_xpon_llid snap;
		bool report, retire;

		spin_lock_irqsave(&p->epon_lock, flags);
		retire = test_and_clear_bit(idx, &p->epon_retire_mask);
		snap = p->llid[idx];
		spin_unlock_irqrestore(&p->epon_lock, flags);
		if (retire) {
			int ret;

			if (p->started) {
				xpon_report_llid(p->xpon, idx + 1, 0, snap.mac_addr,
						 snap.state, snap.admin_enabled, idx);
				any_reported = true;
			}
			ret = ndev ? 0 : -ENODEV;
			if (!ret && p->data->has_10g)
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
			epon_llid_decrypt(p, idx, false);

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
		if (snap.valid && p->data->has_10g) {
			int ret = airoha_eth_set_xpon_tcont_channel(ndev, idx, true);

			if (ret) {
				set_bit(idx, &p->epon_report_mask);
				continue;
			}
		}
		xpon_report_llid(p->xpon, idx + 1, snap.valid ? snap.value : 0,
				 snap.mac_addr, snap.state, snap.admin_enabled, idx);
		any_reported = true;
	}
	if (p->started && p->epon_reset_pending && !p->epon_retire_mask) {
		int ret;

		WRITE_ONCE(p->started, false);
		ret = epon_hw_prepare(p);
		if (ret) {
			epon_hw_stop(p);
			xpon_report_registration(p->xpon, XPON_REGISTRATION_DOWN);
			dev_err(p->dev, "EPON MAC recovery failed: %d\n", ret);
		} else {
			WRITE_ONCE(p->started, true);
		}
		goto out;
	}
	spin_lock_irqsave(&p->epon_lock, flags);
	reg_llids = p->registered_llids;
	if (p->started)
		epon_send_ack(p);
	spin_unlock_irqrestore(&p->epon_lock, flags);
	if (any_reported)
		xpon_report_registration(p->xpon,
			reg_llids ? XPON_REGISTRATION_OPERATIONAL :
				    XPON_REGISTRATION_DISCOVERY);
out:
	mutex_unlock(&p->lock);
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
	unsigned long flags;
	int i;

	spin_lock_irqsave(&p->epon_lock, flags);
	if (!READ_ONCE(p->started))
		goto out;
	status = epon_rr(p, EPON_INT_STATUS) & epon_rr(p, EPON_INT_EN);
	llid_irqs = (status >> 1) & 0xff;
	epon_wr(p, EPON_INT_STATUS, status);
	if (p->data->has_10g) {
		u32 extra = epon_rr(p, XEPON_EN7580_INT_STATUS3) &
			    epon_rr(p, XEPON_EN7580_INT_EN3);

		epon_wr(p, XEPON_EN7580_INT_STATUS3, extra);
		llid_irqs |= extra << 8;
	}
	if ((status & EPON_INT_DISCV_GATE) || llid_irqs)
		epon_update_sync_time(p);

	if (status & EPON_INT_MPCP_TIMEOUT) {
		if (p->data->ieee_v2) {
			u32 mt = readl(p->epon_reg + XEPON_V2_MPCP_TIMEOUT);

			writel(mt, p->epon_reg + XEPON_V2_MPCP_TIMEOUT);
		} else {
			epon_wr(p, EPON_RPT_MPCP_TIMEOUT_LLID,
				epon_rr(p, EPON_RPT_MPCP_TIMEOUT_LLID));
			if (p->data->has_10g)
				epon_wr(p, XEPON_EN7580_RPT_MPCP_TIMEOUT2,
					epon_rr(p, XEPON_EN7580_RPT_MPCP_TIMEOUT2));
		}
		epon_recover(p);
		goto out;
	}
	if (status & EPON_INT_TIMEDRFT) {
		u32 drift = epon_rr(p, EPON_TIME_DRFT_STAT) & 0xff;

		epon_wr(p, EPON_TIME_DRFT_STAT, 0);
		/* The SDK ignores 0xff, which is an invalid drift sample. */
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
			if (p->data->has_10g) {
				u32 tm = epon_rr(p, EPON_MPCP_TIMEOUT_INTVL);

				epon_wr(p, EPON_MPCP_TIMEOUT_INTVL,
					tm & ~EPON_MPCP_TMOUT_SHUT_DOWN_DISC);
			}
			p->epon_cmd_llid = -1;
		}
	}

	for (i = 0; i < ieee_llid_count(p); i++) {
		struct airoha_xpon_llid *l = &p->llid[i];
		u32 st, rflg;

		if (!(llid_irqs & BIT(i)) || !l->admin_enabled ||
		    test_bit(i, &p->epon_rearm_mask))
			continue;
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
			 const struct timespec64 *ts, bool gpon, u32 sf)
{
	unsigned long flags;
	u32 ctrl, cfg;

	if (tod->dead)
		return -ENODEV;
	if (ts->tv_sec < 0 || ts->tv_sec > TOD_MAX_SECONDS ||
	    (unsigned long)ts->tv_nsec >= NSEC_PER_SEC)
		return -ERANGE;

	spin_lock_irqsave(&tod->irq_lock, flags);
	ctrl = gpon ? 0 : TOD_SOURCE_CPU;
	writel(ctrl, tod->base + TOD_CTRL);
	writel(TOD_INT_LOAD_DONE, tod->base + TOD_INT_STATUS);
	reinit_completion(&tod->load_done);

	if (gpon) {
		writel(6, tod->base + TOD_ADD_UNIT_INT);
		writel(209, tod->base + TOD_ADD_UNIT_NUM);
		writel(486, tod->base + TOD_ADD_UNIT_DEN);
		cfg = gpon_rr(tod->priv, GPON_TOD_CFG) & ~GPON_TOD_SUPERFRAME_MASK;
		gpon_wr(tod->priv, GPON_TOD_CFG, cfg | (sf & GPON_TOD_SUPERFRAME_MASK));
	} else {
		writel(5, tod->base + TOD_ADD_UNIT_INT);
		writel(0, tod->base + TOD_ADD_UNIT_NUM);
		writel(1, tod->base + TOD_ADD_UNIT_DEN);
	}

	writel((u64)ts->tv_sec >> 32, tod->base + TOD_NEW_SEC_HI);
	writel(lower_32_bits(ts->tv_sec), tod->base + TOD_NEW_SEC_LO);
	writel(ts->tv_nsec, tod->base + TOD_NEW_NSEC);
	WRITE_ONCE(tod->pending, true);
	tod->gpon_source = gpon;
	writel(ctrl | TOD_LOAD, tod->base + TOD_CTRL);
	spin_unlock_irqrestore(&tod->irq_lock, flags);

	if (gpon) {
		tod->synced = true;
		return 0;
	}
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
	ret = tod_load_time(tod, ts, false, 0);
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
	tod_load_time(tod, &now, false, 0);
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
	if (memcmp(raw + 3, p->hw_sn, sizeof(p->hw_sn)))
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
		u32 diag;

		if (!st)
			return IRQ_NONE;
		gpon_wr(p, GPON_INT_STATUS, st);

		if (st & INT_DYING_GASP)
			xpon_report_dying_gasp(p->xpon);

		if (st & INT_AES_KEY_SWITCH_DONE) {
			atomic_set(&p->gpon_aes_switched, 1);
			schedule_work(&p->gpon_irq_work);
		}

		diag = st & (INT_SN_REQ_RECV | INT_SN_ONU_SEND_O3 |
			     INT_RANGING_REQ_RECV | INT_SN_ONU_SEND_O4 |
			     INT_TX_LATE_START);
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
		if (st & XGSPON_MAC_INT_FIFO_ERR) {
			p->xgs_fifo_errors++;
			xgs_wr(p, XGSPON_MAC_FIFO_ERR_STS,
			       xgs_rr(p, XGSPON_MAC_FIFO_ERR_STS));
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

static void airoha_xpon_qdma_mac_irq(void *data)
{
	airoha_xpon_mac_irq(0, data);
}

static void airoha_dying_gasp_reenable_work(struct work_struct *work)
{
	struct airoha_xpon *p = container_of(work, struct airoha_xpon,
					     dying_gasp_reenable_work.work);

	if (p->data->scu_dying_gasp_status && p->scu)
		regmap_write(p->scu, XPON_SCU_DYING_GASP,
			     XPON_SCU_DYING_GASP_STATUS);
	if (atomic_xchg(&p->dying_gasp_irq_disabled, 0))
		enable_irq(p->dying_gasp_irq);
}

static irqreturn_t airoha_dying_gasp_irq(int irq, void *data)
{
	struct airoha_xpon *p = data;

	if (p->data->scu_dying_gasp_status && p->scu)
		regmap_write(p->scu, XPON_SCU_DYING_GASP,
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
	if (mode->tech != XPON_TECH_GPON || p->data->gpon_reset_on_start) {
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

	xpon_device_get_identity(xpon, &id);

	mutex_lock(&p->lock);
	memcpy(p->hw_sn, id.serial_number, XPON_SN_LEN);
	memcpy(p->hw_reg_id, id.reg_id, XPON_REG_ID_LEN);

	if (p->mode.tech == XPON_TECH_GPON)
		ret = gpon_hw_prepare(p);
	else if (is_xgs_mode(&p->mode))
		ret = xgs_hw_prepare(p, false);
	else if (xpon_tech_is_ieee(p->mode.tech))
		ret = epon_hw_prepare(p);
	else
		ret = -EOPNOTSUPP;

	if (ret && xpon_tech_is_ieee(p->mode.tech))
		epon_hw_stop(p);
	if (!ret) {
		WRITE_ONCE(p->started, true);
		if (p->data->mac_irq_via_eth && ndev) {
			ret = airoha_eth_register_xpon_mac_irq(ndev,
							       airoha_xpon_qdma_mac_irq,
							       p);
			if (ret) {
				WRITE_ONCE(p->started, false);
				if (p->mode.tech == XPON_TECH_GPON)
					gpon_hw_stop(p);
				else if (is_xgs_mode(&p->mode))
					xgs_quiesce(p);
				else if (xpon_tech_is_ieee(p->mode.tech))
					epon_hw_stop(p);
			}
		}
	}
	if (!ret && xpon_tech_is_ieee(p->mode.tech))
		schedule_delayed_work(&p->epon_watchdog, msecs_to_jiffies(100));
	mutex_unlock(&p->lock);
	return ret;
}

static void airoha_mac_stop(struct xpon_device *xpon)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	struct net_device *ndev = xpon_device_netdev(xpon);

	mutex_lock(&p->lock);
	WRITE_ONCE(p->started, false);
	if (p->mode.tech == XPON_TECH_GPON)
		gpon_hw_stop(p);
	else if (is_xgs_mode(&p->mode))
		xgs_quiesce(p);
	else if (xpon_tech_is_ieee(p->mode.tech))
		epon_hw_stop(p);
	if (ndev && p->mode.tech != XPON_TECH_UNSPEC)
		airoha_eth_set_xpon_datapath(ndev, (enum xpon_mode)p->mode.tech,
					     false);
	if (p->data->mac_irq_via_eth && ndev)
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
	memcpy(p->hw_sn, id->serial_number, XPON_SN_LEN);
	memcpy(p->hw_reg_id, id->reg_id, XPON_REG_ID_LEN);
	if (p->started && p->mode.tech == XPON_TECH_GPON)
		gpon_program_sn(p);
	mutex_unlock(&p->lock);
	return 0;
}

static int airoha_mac_set_tod(struct xpon_device *xpon,
			      const struct xpon_tod *tod_req)
{
#if IS_REACHABLE(CONFIG_PTP_1588_CLOCK)
	struct airoha_xpon *p = xpon_device_priv(xpon);
	struct timespec64 ts;
	int ret;

	if (!p->tod)
		return -EOPNOTSUPP;
	ts.tv_sec = tod_req->seconds;
	ts.tv_nsec = tod_req->nanoseconds;
	mutex_lock(&p->tod->lock);
	ret = tod_load_time(p->tod, &ts, p->gpon_o5, tod_req->superframe);
	mutex_unlock(&p->tod->lock);
	return ret;
#else
	return -EOPNOTSUPP;
#endif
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
		ret = xgs_set_gem_hw(p, gem->gem_port_id, valid, enc);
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
			if (!ret)
				ret = gpon_set_gem_hw(p, gem_port_id, true, false);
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
				ret = xgs_set_gem_hw(p, gem_port_id, true, false);
		} else {
			xgs_set_gem_hw(p, gem_port_id, false, false);
			xgs_set_tcont_hw(p, 0, 0, false);
		}
	}
	mutex_unlock(&p->lock);
	return ret;
}

static int airoha_mac_set_port_crypto(struct xpon_device *xpon,
				      const struct xpon_crypto_port_info *cfg)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);
	bool enc = (cfg->status == XPON_UAPI_CRYPTO_ACTIVE);
	int ret = 0;

	/* G.984.3 §12.2: OMCC (GEM 0) is never encrypted even if OLT announces it. */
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
		ret = xgs_set_gem_hw(p, cfg->port_id, true, enc);
	} else {
		ret = -EOPNOTSUPP;
	}
	mutex_unlock(&p->lock);
	return ret;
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
	words = is_xepon_mode(&p->mode) ? 3 : 1;
	if (len != words * 3 || link_id > ieee_llid_count(p)) {
		ret = -EINVAL;
		goto out;
	}
	if (!p->started || !READ_ONCE(p->llid[link_id - 1].valid)) {
		ret = -ENOLINK;
		goto out;
	}
	cmd = SEC_KEY_WRITE_CMD |
	      ((link_id - 1) << (p->data->ieee_v2 ? 8 : SEC_KEY_LLID_SHIFT)) |
	      (index << (p->data->ieee_v2 ? 4 : SEC_KEY_IDX_SHIFT));
	if (p->data->ieee_v2)
		epon_llid_decrypt(p, link_id - 1, true);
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
	if (!p->data->ieee_v2)
		epon_llid_decrypt(p, link_id - 1, true);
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
		p->llid[idx].admin_enabled = enable;
		if (p->started)
			epon_invalidate_llid(p, idx, false);
	}
	spin_unlock_irqrestore(&p->epon_lock, flags);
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
	    cfg->set >= 4 || (write && (cfg->sets > 3 || cfg->threshold_tq > 0xffff)))
		return -EINVAL;
	if (!READ_ONCE(p->started))
		return -EHOSTDOWN;
	if (p->data->ieee_v2) {
		reg = slot >= 16 ? XEPON_EN7580_RPT_CFG2 : EPON_RPT_CFG;
		shift = (slot % 16) * 2;
	} else if (p->data->has_10g) {
		if (slot >= 16) {
			reg = XEPON_EN7580_RPT_CFG3;
			shift = (slot - 16) * 2;
		} else if (slot >= 8) {
			reg = XEPON_EN7580_RPT_CFG2;
			shift = (slot - 8) * 2;
		}
	}

	mutex_lock(&p->epon_dba_lock);
	if (!p->data->ieee_v2 && p->data->has_10g)
		epon_wr(p, XEPON_EN7580_RPT_QTHLD_CFG2, slot / 8);
	cmd = (p->data->ieee_v2 ? slot << 24 : (slot & 7) << 3) |
	      (cfg->set << 6) | cfg->queue;
	if (write)
		cmd |= BIT(31) | ((cfg->threshold_tq & 0xffff) << 8);
	epon_wr(p, EPON_RPT_QTHLD_CFG, cmd);
	ret = read_poll_timeout(epon_rr, val, val & BIT(30), 1, 100, false,
				p, EPON_RPT_QTHLD_CFG);
	if (!ret) {
		rpt = epon_rr(p, reg);
		if (write) {
			rpt = (rpt & ~(3U << shift)) | ((cfg->sets & 3U) << shift);
			epon_wr(p, reg, rpt);
		} else {
			cfg->threshold_tq = FIELD_GET(GENMASK(23, 8), val);
			cfg->sets = (rpt >> shift) & 3;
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
		st->rx_hec_errors = gpon_rr(p, GPON_DBG_GEM_HEC_ONE_ERR_CNT) +
				    gpon_rr(p, GPON_DBG_GEM_HEC_TWO_ERR_CNT) +
				    gpon_rr(p, GPON_DBG_GEM_HEC_UC_ERR_CNT);
	} else if (is_xgs_mode(&p->mode)) {
		u32 sf_h1, sf_l, sf_h2;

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
		st->eqd = xgs_rr(p, XGSPON_MAC_EQD) >> 2;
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
	}
#endif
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

	.xgs_reset		= xgs_ploam_reset,
	.xgs_set_state		= xgs_ploam_set_state,
	.xgs_set_profile	= xgs_ploam_set_profile,
	.xgs_set_onu_id		= xgs_ploam_set_onu_id,
	.xgs_set_eqd		= xgs_ploam_set_eqd,
	.xgs_send_upstream	= xgs_ploam_send_up,
};

static const struct xpon_mac_ops airoha_mac_ops = {
	.prepare_mode		= airoha_mac_prepare_mode,
	.start			= airoha_mac_start,
	.stop			= airoha_mac_stop,
	.set_identity		= airoha_mac_set_identity,
	.set_tod		= airoha_mac_set_tod,
	.set_tcont		= airoha_mac_set_tcont,
	.set_gem		= airoha_mac_set_gem,
	.set_omcc		= airoha_mac_set_omcc,
	.set_llid_admin		= airoha_mac_set_llid_admin,
	.set_llid_key		= airoha_mac_set_llid_key,
	.get_llid_fec		= airoha_mac_get_llid_fec,
	.set_llid_fec		= airoha_mac_set_llid_fec,
	.get_report		= airoha_mac_get_report,
	.set_report		= airoha_mac_set_report,
	.set_port_crypto	= airoha_mac_set_port_crypto,
	.resolve_endpoint	= airoha_mac_resolve_endpoint,
	.get_hw_status		= airoha_mac_get_hw_status,
	.get_crypto_status	= airoha_mac_get_crypto_status,
	.ploam_ops		= &airoha_ploam_hw_ops,
};

/* ---------------- SoC Mode & Limit Descriptors ---------------- */

static const struct xpon_link_mode airoha_1g_modes[] = {
	{ .tech = XPON_TECH_GPON, .rx_rate_mbps = 2488, .tx_rate_mbps = 1244 },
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

static const struct xpon_link_mode en7580_modes[] = {
	{ .tech = XPON_TECH_XGSPON, .rx_rate_mbps = 9953, .tx_rate_mbps = 9953 },
	{ .tech = XPON_TECH_GPON, .rx_rate_mbps = 2488, .tx_rate_mbps = 1244 },
	{ .tech = XPON_TECH_EPON, .rx_rate_mbps = 1250, .tx_rate_mbps = 1250 },
	{ .tech = XPON_TECH_XGPON, .rx_rate_mbps = 9953, .tx_rate_mbps = 2488 },
	{ .tech = XPON_TECH_XEPON, .rx_rate_mbps = 10312, .tx_rate_mbps = 1250 },
	{ .tech = XPON_TECH_XEPON, .rx_rate_mbps = 10312, .tx_rate_mbps = 10312 },
};

static int airoha_mac_get_limits(struct xpon_device *xpon,
				 const struct xpon_link_mode *mode,
				 struct xpon_mac_limits *lim)
{
	struct airoha_xpon *p = xpon_device_priv(xpon);

	lim->max_tconts = GPON_MAX_TCONT;
	lim->max_gems = is_xgs_mode(mode) ? 4096 : GPON_MAX_GEM_ID;
	lim->max_llids = p->data->has_10g ?
			 XEPON_MAX_LLID : EPON_MAX_LLID;
	lim->max_endpoints = 32;
	lim->max_queues = 8;
	lim->max_report_sets = 4;
	lim->capabilities = XPON_MAC_CAP_DYING_GASP |
			    XPON_MAC_CAP_ENDPOINTS | XPON_MAC_CAP_REPORT |
			    XPON_MAC_CAP_LINK_ADMIN | XPON_MAC_CAP_SUPERFRAME;
	lim->capabilities |= XPON_MAC_CAP_CRYPTO;
	if (p->tod)
		lim->capabilities |= XPON_MAC_CAP_TOD;
	if (is_xgs_mode(mode))
		lim->capabilities |= XPON_MAC_CAP_HW_MIC;
	return 0;
}

static const struct xpon_mac_desc airoha_1g_desc = {
	.name		= "airoha-xpon-1g",
	.modes		= airoha_1g_modes,
	.num_modes	= ARRAY_SIZE(airoha_1g_modes),
	.get_limits	= airoha_mac_get_limits,
};

static const struct xpon_mac_desc airoha_10g_desc = {
	.name		= "airoha-xpon-10g",
	.modes		= airoha_10g_modes,
	.num_modes	= ARRAY_SIZE(airoha_10g_modes),
	.get_limits	= airoha_mac_get_limits,
};

static const struct xpon_mac_desc en7580_desc = {
	.name = "airoha-xpon-en7580",
	.modes = en7580_modes,
	.num_modes = ARRAY_SIZE(en7580_modes),
	.get_limits = airoha_mac_get_limits,
};

static const struct airoha_xpon_match_data en751221_xpon_data = {
	.version = econet_en751221,
	.gpon_fine_delay = 0x1c,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN751221,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_DEFAULT,
	.gpon_guard_bits_override = GPON_PHY_GUARD_BIT_NUM_EN751221,
	.gpon_sn_tx_power_mode = GPON_SN_TX_POWER_MODE_LEGACY,
	.gpon_adjust_rx_delay = true,
	.mac_irq_via_eth = true,
	.scu_dying_gasp_status = true,
};

static const struct airoha_xpon_match_data en7528_xpon_data = {
	.version = econet_en7528,
	.gpon_fine_delay = 0x1c,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN7528,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_DEFAULT,
	.gpon_sn_tx_power_mode = GPON_SN_TX_POWER_MODE_LEGACY,
	.gpon_reset_dbg_dly = true,
	.mac_irq_via_eth = true,
	.gpon_reset_on_start = true,
	.gpon_has_mpi = true,
	.scu_dying_gasp_status = true,
};

static const struct airoha_xpon_match_data en7580_xpon_data = {
	.version = econet_en7580,
	.has_10g = true,
	.gpon_fine_delay = DBG_DLY_FINE_INT_DEFAULT,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN7523,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_EN7523,
	.gpon_disable_bwm_len_check = true,
	.gpon_reset_on_start = true,
};

static const struct airoha_xpon_match_data en7523_xpon_data = {
	.version = airoha_en7523,
	.gpon_fine_delay = DBG_DLY_FINE_INT_DEFAULT,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN7523,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_EN7523,
	.gpon_dbru_48b = true,
	.gpon_reset_dbg_dly = true,
	.gpon_disable_bwm_len_check = true,
	.gpon_reset_on_start = true,
};

static const struct airoha_xpon_match_data an7552_xpon_data = {
	.version = airoha_an7552,
	.gpon_fine_delay = DBG_DLY_FINE_INT_DEFAULT,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN7523,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_AN7552,
	.gpon_dbru_48b = true,
	.gpon_reset_dbg_dly = true,
	.gpon_disable_bwm_len_check = true,
	.gpon_reset_on_start = true,
};

static const struct airoha_xpon_match_data an7581_xpon_data = {
	.ieee_v2 = true,
	.version = airoha_en7581,
	.has_10g = true,
	.gpon_fine_delay = DBG_DLY_FINE_INT_DEFAULT,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN7523,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_EN7523,
	.gpon_irq_mask = GPON_INT_DEFAULT_MASK & ~INT_CAL_GNT_SIZE_DONE,
	.gpon_dbru_48b = true,
	.gpon_has_del_rx_stop = true,
	.gpon_reset_on_start = true,
	.scu_dying_gasp_status = true,
};

static const struct airoha_xpon_match_data an7583_xpon_data = {
	.ieee_v2 = true,
	.version = airoha_an7583,
	.has_10g = true,
	.gpon_fine_delay = DBG_DLY_FINE_INT_DEFAULT,
	.gpon_rsp_time_activation = GPON_RSP_TIME_ACT_EN7523,
	.gpon_idle_gem_threshold = GPON_IDLE_GEM_THLD_EN7523,
	.gpon_irq_mask = GPON_INT_DEFAULT_MASK & ~INT_CAL_GNT_SIZE_DONE,
	.gpon_dbru_48b = true,
	.gpon_has_del_rx_stop = true,
	.gpon_reset_on_start = true,
	.scu_dying_gasp_status = true,
};

static const struct of_device_id airoha_xpon_of_match[] = {
	{ .compatible = "econet,en751221-xpon", .data = &en751221_xpon_data },
	{ .compatible = "airoha,en751221-xpon", .data = &en751221_xpon_data },
	{ .compatible = "airoha,en751627-xpon", .data = &en7528_xpon_data },
	{ .compatible = "airoha,en7528-xpon", .data = &en7528_xpon_data },
	{ .compatible = "airoha,en7580-xpon", .data = &en7580_xpon_data },
	{ .compatible = "airoha,en7523-xpon", .data = &en7523_xpon_data },
	{ .compatible = "airoha,an7552-xpon", .data = &an7552_xpon_data },
	{ .compatible = "airoha,an7581-xpon", .data = &an7581_xpon_data },
	{ .compatible = "airoha,an7583-xpon", .data = &an7583_xpon_data },
	{}
};

static const struct airoha_xpon_match_data *
airoha_xpon_match_soc(enum airoha_ids version)
{
	switch (version) {
	case econet_en751221:
		return &en751221_xpon_data;
	case econet_en751627:
	case econet_en7528:
		return &en7528_xpon_data;
	case econet_en7580:
		return &en7580_xpon_data;
	case airoha_en7523:
		return &en7523_xpon_data;
	case airoha_an7552:
		return &an7552_xpon_data;
	case airoha_en7581:
		return &an7581_xpon_data;
	case airoha_an7583:
		return &an7583_xpon_data;
	default:
		return NULL;
	}
}

bool airoha_xpon_node_match(struct device_node *np)
{
	return of_match_node(airoha_xpon_of_match, np) != NULL;
}

/* ---------------- Frame-Engine Integrated Lifecycle ---------------- */

int airoha_xpon_add_hw(struct airoha_eth *eth, struct device_node *np,
		       struct net_device *netdev)
{
	struct platform_device *pdev = to_platform_device(eth->dev);
	struct device *dev = eth->dev;
	const struct of_device_id *match;
	const struct airoha_xpon_match_data *data;
	const struct xpon_mac_desc *desc;
	struct airoha_xpon *p;
	void *group;
	int ret;

	match = of_match_node(airoha_xpon_of_match, np);
	data = match ? match->data : airoha_xpon_match_soc(eth->soc->version);
	if (!data)
		return dev_err_probe(dev, -ENODEV,
				     "unsupported xPON SoC/compatible on %pOF\n",
				     np);

	group = devres_open_group(dev, NULL, GFP_KERNEL);
	if (!group)
		return -ENOMEM;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p) {
		ret = -ENOMEM;
		goto err_release;
	}

	p->dev = dev;
	p->eth = eth;
	p->devres_group = group;
	p->data = data;

	mutex_init(&p->lock);
	mutex_init(&p->epon_dba_lock);
	spin_lock_init(&p->ploam_tx_lock);
	spin_lock_init(&p->epon_lock);
	INIT_WORK(&p->gpon_irq_work, gpon_irq_work_fn);
	INIT_WORK(&p->xgs_irq_work, xgs_irq_work_fn);
	p->llid[0].admin_enabled = true;
	INIT_WORK(&p->epon_retire_work, epon_retire_work_fn);
	INIT_DELAYED_WORK(&p->epon_watchdog, epon_watchdog_fn);
	INIT_DELAYED_WORK(&p->ber_work, gpon_ber_work_fn);
	INIT_DELAYED_WORK(&p->dying_gasp_reenable_work,
			  airoha_dying_gasp_reenable_work);

	p->base = devm_platform_ioremap_resource_byname(pdev, "xmac");
	if (IS_ERR(p->base)) {
		ret = dev_err_probe(dev, PTR_ERR(p->base),
				    "failed to map xmac registers\n");
		goto err_release;
	}

	p->gpon_reg = p->base + GPON_REG_OFFSET;
	p->xgspon_reg = p->base + XGSPON_REG_OFFSET;
	p->epon_reg = p->base + EPON_REG_OFFSET;

	p->scu = syscon_regmap_lookup_by_phandle_optional(dev->of_node,
							  "airoha,scu");
	if (!p->scu)
		p->scu = syscon_regmap_lookup_by_phandle_optional(np,
								  "airoha,scu");
	if (IS_ERR(p->scu)) {
		ret = PTR_ERR(p->scu);
		goto err_release;
	}

	p->mac_reset = devm_reset_control_get_optional_exclusive(dev, "xmac");
	if (IS_ERR(p->mac_reset)) {
		ret = PTR_ERR(p->mac_reset);
		goto err_release;
	}

	tod_init(pdev, p);

	desc = p->data->version == econet_en7580 ? &en7580_desc :
		(p->data->has_10g ? &airoha_10g_desc : &airoha_1g_desc);
	p->xpon = xpon_device_alloc(dev, desc, &airoha_mac_ops, p);
	if (IS_ERR(p->xpon)) {
		ret = PTR_ERR(p->xpon);
		tod_remove(p);
		goto err_release;
	}

	if (!p->data->mac_irq_via_eth) {
		p->mac_irq = platform_get_irq_byname_optional(pdev, "xmac");
		if (p->mac_irq > 0) {
			ret = devm_request_irq(dev, p->mac_irq,
					       airoha_xpon_mac_irq, 0,
					       "airoha-xpon-mac", p);
			if (ret) {
				dev_err_probe(dev, ret,
					      "failed to request xmac IRQ\n");
				xpon_device_free(p->xpon);
				tod_remove(p);
				goto err_release;
			}
		}
	}

	p->dying_gasp_irq = platform_get_irq_byname_optional(pdev, "gasp");
	if (p->dying_gasp_irq <= 0)
		p->dying_gasp_irq = platform_get_irq_byname_optional(pdev,
								     "dying-gasp");
	if (p->dying_gasp_irq > 0) {
		ret = devm_request_irq(dev, p->dying_gasp_irq,
				       airoha_dying_gasp_irq, 0,
				       "airoha-xpon-dg", p);
		if (ret) {
			dev_warn(dev, "dying-gasp IRQ request failed: %d\n", ret);
			p->dying_gasp_irq = 0;
		}
	}

	/* Bind fwnode to the GDM2 xPON child node (phys/bobs/xpon-unis/netdev) */
	xpon_device_set_fwnode(p->xpon, of_fwnode_handle(np));

	ret = xpon_device_register(p->xpon);
	if (ret) {
		if (p->mac_irq > 0)
			devm_free_irq(dev, p->mac_irq, p);
		if (p->dying_gasp_irq > 0)
			disable_irq(p->dying_gasp_irq);
		cancel_delayed_work_sync(&p->dying_gasp_reenable_work);
		if (p->dying_gasp_irq > 0)
			devm_free_irq(dev, p->dying_gasp_irq, p);
		xpon_device_free(p->xpon);
		tod_remove(p);
		goto err_release;
	}

	eth->xpon = p;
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
	struct airoha_xpon *p = eth->xpon;
	struct device *dev = eth->dev;
	void *group;

	if (!p)
		return;

	eth->xpon = NULL;
	group = p->devres_group;
	xpon_device_unregister(p->xpon);
	if (p->mac_irq > 0)
		devm_free_irq(dev, p->mac_irq, p);
	if (p->dying_gasp_irq > 0)
		disable_irq(p->dying_gasp_irq);
	cancel_delayed_work_sync(&p->dying_gasp_reenable_work);
	if (p->dying_gasp_irq > 0)
		devm_free_irq(dev, p->dying_gasp_irq, p);
	xpon_device_free(p->xpon);
	tod_remove(p);
	devres_release_group(dev, group);
}

void airoha_xpon_shutdown_hw(struct airoha_eth *eth)
{
	struct airoha_xpon *p = eth->xpon;

	if (!p || !p->xpon)
		return;

	airoha_mac_stop(p->xpon);
}
