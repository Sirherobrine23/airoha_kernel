// SPDX-License-Identifier: GPL-2.0-only
/*
 * Shared ITU-T G.984.3 (GPON) and G.9807.1 (XGS-PON) PLOAM activation FSMs.
 *
 * MAC drivers only supply raw register/FIFO hooks via xpon_ploam_hw_ops and
 * feed received messages into xpon_ploam_gpon_rx() / xpon_ploam_xgs_rx().
 */

#include <linux/bob.h>
#include <linux/export.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/random.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <net/xpon/diag.h>

#include "../internal.h"

#define GPON_TO1_MS			10000
#define GPON_TO2_MS			100
/*
 * With only the generated serial (nothing from DT, NVMEM or the MAC),
 * userspace usually applies the real identity some 30 s after the MAC
 * starts. Ranging before that shows the OLT an unknown ONU each boot, and
 * repeated alarms can get a serial or PLOAM banned: stay dark until the
 * serial is set, or this long.
 */
#define GPON_IDENTITY_HOLD_MS		60000
/*
 * A second Deactivate_ONU-ID in a row within this long of O5 means the OLT
 * keeps refusing the ONU right after ranging; re-ranging every TO1 never
 * recovered (647 times in 5 h after a 1 s LOS), keeping upstream dark for
 * a while did, as a cold boot does.
 */
#define GPON_QUICK_DEACT_MS		60000
#define GPON_DEACT_BACKOFF_MS		60000

static enum xpon_registration_state gpon_to_reg_state(enum gpon_state st)
{
	switch (st) {
	case GPON_O1_INITIAL:
		return XPON_REGISTRATION_DOWN;
	case GPON_O2_STANDBY:
	case GPON_O3_SERIAL_NUMBER:
		return XPON_REGISTRATION_DISCOVERY;
	case GPON_O4_RANGING:
		return XPON_REGISTRATION_RANGING;
	case GPON_O5_OPERATION:
		return XPON_REGISTRATION_OPERATIONAL;
	case GPON_O6_POPUP:
		return XPON_REGISTRATION_POPUP;
	case GPON_O7_EMERGENCY_STOP:
		return XPON_REGISTRATION_EMERGENCY_STOP;
	default:
		return XPON_REGISTRATION_DOWN;
	}
}

static enum xpon_registration_state xgs_to_reg_state(enum xgspon_state st)
{
	switch (st) {
	case XGSPON_O1:
		return XPON_REGISTRATION_DOWN;
	case XGSPON_O2_3:
		return XPON_REGISTRATION_DISCOVERY;
	case XGSPON_O4:
		return XPON_REGISTRATION_RANGING;
	case XGSPON_O5:
		return XPON_REGISTRATION_OPERATIONAL;
	case XGSPON_O6:
		return XPON_REGISTRATION_POPUP;
	case XGSPON_O7:
		return XPON_REGISTRATION_EMERGENCY_STOP;
	default:
		return XPON_REGISTRATION_DOWN;
	}
}

static void ploam_set_tx_gate(struct xpon_device *xpon, bool enable)
{
	struct bob_device *bob = xpon_active_bob(xpon);
	int ret;

	if (enable) {
		/*
		 * Release any provider-local gate and the digital TX_DISABLE
		 * GPIO BEFORE re-arming the optical BoB safety circuit: on
		 * EN757x, pulsing SAFE_CIRCUIT_RESET while TX_DISABLE is still
		 * asserted leaves the transmitter latched off.
		 */
		if (bob)
			bob_tx_enable(bob, true);
		if (xpon->phy)
			xpon_phy_set_tx_enable(xpon->phy, true);
		if (bob) {
			ret = bob_tx_rearm(bob);
			if (ret && ret != -EOPNOTSUPP)
				dev_warn(xpon->parent,
					 "xpon%u: optical TX rearm failed: %d\n",
					 xpon->id, ret);
		}
	} else {
		if (xpon->phy)
			xpon_phy_set_tx_enable(xpon->phy, false);
		if (bob)
			bob_tx_enable(bob, false);
	}
}

static void ploam_gpon_set_state_locked(struct xpon_device *xpon,
					enum gpon_state st)
{
	struct xpon_ploam_state *p = &xpon->ploam;
	const struct xpon_ploam_hw_ops *hops = xpon->ops->ploam_ops;
	enum xpon_phy_gpon_state phy_st;
	enum gpon_state prev = p->state;

	if (p->state == st)
		return;

	WRITE_ONCE(p->state, st);

	/*
	 * Gate both PHY TX_DISABLE and BoB TX in O1/O7. Keep both armed across
	 * O2<->O3/O4/O5 standby transitions: in O2 the MAC (GPON_ACTIVATION_ST
	 * = 2) and PHY (XPON_PHY_GPON_DISABLED) already suppress all bursts,
	 * while asserting TX_DISABLE in O2 trips the EN757x BoB safety circuit
	 * and leaves TX latched off in O3 unless bob_tx_rearm() is re-run.
	 */
	if (st == GPON_O1_INITIAL || st == GPON_O7_EMERGENCY_STOP) {
		ploam_set_tx_gate(xpon, false);
	} else if (st == GPON_O2_STANDBY) {
		if (xpon->phy)
			xpon_phy_set_gpon_bit_delay(xpon->phy, 0);
		if (prev == GPON_O1_INITIAL || prev == GPON_O7_EMERGENCY_STOP)
			ploam_set_tx_gate(xpon, true);
	} else if (st == GPON_O3_SERIAL_NUMBER &&
		   (prev == GPON_O1_INITIAL || prev == GPON_O7_EMERGENCY_STOP)) {
		ploam_set_tx_gate(xpon, true);
	}

	/*
	 * Update the PHY GPON formatter state BEFORE writing the MAC
	 * activation state register so bursts triggered by entering O3/O4/O5
	 * immediately use the matching preamble/formatter mode.
	 */
	if (xpon->phy) {
		if (st == GPON_O5_OPERATION)
			phy_st = XPON_PHY_GPON_OPERATION;
		else if (st == GPON_O3_SERIAL_NUMBER || st == GPON_O4_RANGING ||
			 st == GPON_O6_POPUP)
			phy_st = XPON_PHY_GPON_RANGING;
		else
			phy_st = XPON_PHY_GPON_DISABLED;
		xpon_phy_set_gpon_state(xpon->phy, phy_st);
	}

	if (hops && hops->gpon_state_changed)
		hops->gpon_state_changed(xpon, st);

	if (st == GPON_O3_SERIAL_NUMBER || st == GPON_O4_RANGING)
		mod_delayed_work(system_wq, &p->to1_work,
				 msecs_to_jiffies(GPON_TO1_MS));
	else
		cancel_delayed_work(&p->to1_work);

	if (st == GPON_O6_POPUP)
		mod_delayed_work(system_wq, &p->to2_work,
				 msecs_to_jiffies(GPON_TO2_MS));
	else
		cancel_delayed_work(&p->to2_work);

	if (st == GPON_O5_OPERATION)
		p->o5_since = jiffies;
	else if (prev == GPON_O5_OPERATION &&
		 time_after_eq(jiffies, p->o5_since +
			       msecs_to_jiffies(GPON_QUICK_DEACT_MS)))
		p->quick_deacts = 0;	/* that O5 held */

	if (st == GPON_O5_OPERATION)
		dev_info(xpon->parent, "xpon%u: GPON O5 operational (ONU-ID=%u)\n",
			 xpon->id, p->onu_id);
	else
		dev_dbg(xpon->parent, "xpon%u: GPON state -> O%u\n",
			xpon->id, st);

	xpon_diag_ploam_state(xpon, false, prev, st, p->onu_id, p->eqd);
	xpon_report_registration(xpon, gpon_to_reg_state(st));
}

static void ploam_gpon_deactivate_locked(struct xpon_device *xpon,
					 enum gpon_state target)
{
	struct xpon_ploam_state *p = &xpon->ploam;
	const struct xpon_ploam_hw_ops *hops = xpon->ops->ploam_ops;

	if (p->omcc_valid) {
		p->omcc_valid = false;
		xpon_report_omcc(xpon, p->onu_id, p->omcc_gem_port, false);
		p->omcc_gem_port = 0;
	}

	WRITE_ONCE(p->onu_id, GPON_PLOAM_ONU_UNASSIGNED);
	p->eqd = 0;
	p->byte_delay = 0;
	p->bit_delay = 0;
	p->active_key_index = 0;
	p->key_switch_superframe = 0;
	p->dedup_prev_valid = false;
	p->dedup_same_cnt = 0;
	p->rei_seq = 0;

	if (hops && hops->gpon_deactivate)
		hops->gpon_deactivate(xpon);
	if (hops && hops->gpon_set_onu_id)
		hops->gpon_set_onu_id(xpon, GPON_PLOAM_ONU_UNASSIGNED);
	if (xpon->phy)
		xpon_phy_set_gpon_bit_delay(xpon->phy, 0);

	xpon_rules_clear_origin(xpon, XPON_UAPI_RULE_OMCI);
	xpon_status_clear_tables(xpon);
	ploam_gpon_set_state_locked(xpon, target);
}

/* Keep upstream dark (O7) for ms, then go back to O2 and range again. */
static void ploam_gpon_hold_locked(struct xpon_device *xpon, unsigned int ms)
{
	struct xpon_ploam_state *p = &xpon->ploam;

	ploam_gpon_deactivate_locked(xpon, GPON_O7_EMERGENCY_STOP);
	p->hold = true;
	p->identity_hold = false;
	mod_delayed_work(system_wq, &p->hold_work, msecs_to_jiffies(ms));
}

static void ploam_gpon_end_hold_locked(struct xpon_device *xpon)
{
	struct xpon_ploam_state *p = &xpon->ploam;

	if (!p->hold)
		return;
	p->hold = false;
	p->identity_hold = false;
	if (p->active && !p->is_xgs && p->state == GPON_O7_EMERGENCY_STOP)
		ploam_gpon_set_state_locked(xpon, GPON_O2_STANDBY);
}

static void ploam_gpon_send_ack_locked(struct xpon_device *xpon,
				       const struct gpon_ploam_msg *down)
{
	const struct xpon_ploam_hw_ops *hops = xpon->ops->ploam_ops;
	struct gpon_ploam_msg ack = {};

	if (!hops || !hops->gpon_send_upstream)
		return;

	ack.onu_id = xpon->ploam.onu_id;
	ack.msg_id = GPON_PLOAM_UP_ACK;
	ack.content[0] = down->msg_id;
	ack.content[1] = down->onu_id;
	ack.content[2] = down->msg_id;
	memcpy(&ack.content[3], down->content, 7);

	dev_dbg(xpon->parent,
		"xpon%u: PLOAM_TX ack onu=%u msg_id=0x%02x content=%10phN\n",
		xpon->id, ack.onu_id, ack.msg_id, ack.content);
	/* ITU-T G.984.3 Table 9-3 requires Acknowledge to be repeated 3x. */
	if (!hops->gpon_send_upstream(xpon, &ack, 3)) {
		xpon->ploam.tx_messages += 3;
		xpon_diag_ploam_tx(xpon, false, ack.onu_id, ack.msg_id, 0,
				   ack.content, GPON_PLOAM_CONTENT_LEN, 3);
	}
}

static void ploam_xgs_set_state_locked(struct xpon_device *xpon,
				       enum xgspon_state st)
{
	struct xpon_ploam_state *p = &xpon->ploam;
	const struct xpon_ploam_hw_ops *hops = xpon->ops->ploam_ops;
	enum xgspon_state prev = p->state;

	if (p->state == st)
		return;

	WRITE_ONCE(p->state, st);
	if (st == XGSPON_O1 || st == XGSPON_O7)
		ploam_set_tx_gate(xpon, false);
	else if (st == XGSPON_O2_3 && (prev == XGSPON_O1 || prev == XGSPON_O7))
		ploam_set_tx_gate(xpon, true);

	if (hops && hops->xgs_set_state)
		hops->xgs_set_state(xpon, st);

	if (st == XGSPON_O4)
		mod_delayed_work(system_wq, &p->to1_work,
				 msecs_to_jiffies(XGSPON_PLOAM_TO1_MS));
	else
		cancel_delayed_work(&p->to1_work);

	if (st == XGSPON_O5)
		dev_info(xpon->parent, "xpon%u: XGS-PON O5 operational (ONU-ID=%u)\n",
			 xpon->id, p->onu_id);

	xpon_diag_ploam_state(xpon, true, prev, st, p->onu_id, p->eqd);
	xpon_report_registration(xpon, xgs_to_reg_state(st));
}

static void ploam_xgs_send_ack_locked(struct xpon_device *xpon, u8 seq_no,
				      enum xgspon_ploam_ack code)
{
	const struct xpon_ploam_hw_ops *hops = xpon->ops->ploam_ops;
	struct xgspon_ploam_up up = {};
	u8 body[XGSPON_PLOAM_BODY_LEN];

	if (!hops || !hops->xgs_send_upstream)
		return;

	up.onu_id = xpon->ploam.onu_id;
	up.msg_id = XGSPON_PLOAM_UP_ACKNOWLEDGE;
	up.seq_no = seq_no;
	up.ack.code = code;

	if (xgspon_ploam_up_build(body, sizeof(body), &up) < 0)
		return;

	if (!hops->xgs_send_upstream(xpon, body, xpon->ploam.xgs_keys_ready)) {
		xpon->ploam.tx_messages++;
		xpon_diag_ploam_tx(xpon, true, up.onu_id, up.msg_id, up.seq_no,
				   body + 4, XGSPON_PLOAM_CONTENT_LEN, 1);
	}
}

static void ploam_to1_work(struct work_struct *work)
{
	struct xpon_ploam_state *p =
		container_of(work, struct xpon_ploam_state, to1_work.work);
	struct xpon_device *xpon = container_of(p, struct xpon_device, ploam);
	u8 expired_state = 0;
	u64 rx_msgs = 0;
	bool log_gpon = false;

	mutex_lock(&p->lock);
	if (!p->active) {
		mutex_unlock(&p->lock);
		return;
	}

	p->to1_failures++;
	if (p->is_xgs) {
		if (p->state == XGSPON_O4) {
			if (p->omcc_valid) {
				p->omcc_valid = false;
				xpon_report_omcc(xpon, p->onu_id,
						 p->omcc_gem_port, false);
			}
			p->onu_id = XGSPON_PLOAM_ONU_ID_UNASSIGNED;
			p->xgs_keys_ready = false;
			if (xpon->ops->ploam_ops && xpon->ops->ploam_ops->xgs_reset)
				xpon->ops->ploam_ops->xgs_reset(xpon);
			ploam_xgs_set_state_locked(xpon, XGSPON_O2_3);
		}
	} else {
		if (p->state == GPON_O3_SERIAL_NUMBER ||
		    p->state == GPON_O4_RANGING) {
			expired_state = p->state;
			rx_msgs = p->rx_messages;
			log_gpon = true;
			ploam_gpon_deactivate_locked(xpon, GPON_O2_STANDBY);
		}
	}
	mutex_unlock(&p->lock);

	if (log_gpon) {
		struct xpon_optical_telemetry telem = {};
		struct xpon_phy_status pstatus = {};

		xpon_optical_get_telemetry(xpon, &telem);
		if (xpon->phy)
			xpon_phy_get_status(xpon->phy, &pstatus);
		dev_info(xpon->parent,
			 "xpon%u: GPON TO1 expired in O%u (bob=%d rx_lock=%u los=%u tx_pwr=%u nW rx_pwr=%u nW bias=%u uA alarms=%#x rx_ploam=%llu)\n",
			 xpon->id, expired_state, !!xpon_active_bob(xpon),
			 pstatus.rx_lock, pstatus.los, telem.tx_power_nw,
			 telem.rx_power_nw, telem.bias_ua, telem.alarms,
			 rx_msgs);
	}
}

static void ploam_to2_work(struct work_struct *work)
{
	struct xpon_ploam_state *p =
		container_of(work, struct xpon_ploam_state, to2_work.work);
	struct xpon_device *xpon = container_of(p, struct xpon_device, ploam);

	unsigned long flags;
	bool sd;

	mutex_lock(&p->lock);
	if (p->active && !p->is_xgs && p->state == GPON_O6_POPUP) {
		ploam_gpon_deactivate_locked(xpon, GPON_O1_INITIAL);
		/*
		 * Light back before TO2 ran out: its LOS-clear event came in
		 * O6, where it does nothing, and no other event follows, so
		 * the ONU sat in O1 for good. The vendor SDK checks LOS at TO2
		 * expiry for the same case.
		 */
		spin_lock_irqsave(&xpon->state_lock, flags);
		sd = xpon->state.signal_detect;
		spin_unlock_irqrestore(&xpon->state_lock, flags);
		if (sd)
			ploam_gpon_set_state_locked(xpon, GPON_O2_STANDBY);
	}
	mutex_unlock(&p->lock);
}

static void ploam_hold_work(struct work_struct *work)
{
	struct xpon_ploam_state *p =
		container_of(work, struct xpon_ploam_state, hold_work.work);
	struct xpon_device *xpon = container_of(p, struct xpon_device, ploam);

	mutex_lock(&p->lock);
	ploam_gpon_end_hold_locked(xpon);
	mutex_unlock(&p->lock);
}

/* The real serial is in: end the start-up hold, but not a deactivate one. */
void xpon_ploam_serial_set(struct xpon_device *xpon)
{
	struct xpon_ploam_state *p = &xpon->ploam;

	mutex_lock(&p->lock);
	if (p->identity_hold)
		ploam_gpon_end_hold_locked(xpon);
	mutex_unlock(&p->lock);
}

void xpon_ploam_init(struct xpon_device *xpon)
{
	struct xpon_ploam_state *p = &xpon->ploam;

	mutex_init(&p->lock);
	INIT_DELAYED_WORK(&p->to1_work, ploam_to1_work);
	INIT_DELAYED_WORK(&p->to2_work, ploam_to2_work);
	INIT_DELAYED_WORK(&p->hold_work, ploam_hold_work);
	p->state = GPON_O1_INITIAL;
	p->onu_id = GPON_PLOAM_ONU_UNASSIGNED;
}

void xpon_ploam_cleanup(struct xpon_device *xpon)
{
	xpon_ploam_stop(xpon);
	cancel_delayed_work_sync(&xpon->ploam.to1_work);
	cancel_delayed_work_sync(&xpon->ploam.to2_work);
	cancel_delayed_work_sync(&xpon->ploam.hold_work);
}

void xpon_ploam_start(struct xpon_device *xpon, bool is_xgs)
{
	struct xpon_ploam_state *p = &xpon->ploam;
	bool generated_sn;

	mutex_lock(&p->lock);
	/* under p->lock, so a serial set meanwhile still finds the hold */
	mutex_lock(&xpon->cfg_lock);
	generated_sn = xpon->cfg.sn_src == XPON_CFG_SRC_DEFAULT;
	mutex_unlock(&xpon->cfg_lock);
	p->quick_deacts = 0;
	WRITE_ONCE(p->active, true);
	WRITE_ONCE(p->is_xgs, is_xgs);
	p->omcc_valid = false;
	p->omcc_gem_port = 0;
	p->eqd = 0;
	p->byte_delay = 0;
	p->bit_delay = 0;
	p->xgs_keys_ready = false;
	p->active_key_index = 0;
	p->key_switch_superframe = 0;
	p->dedup_prev_valid = false;
	p->dedup_same_cnt = 0;
	p->rei_seq = 0;

	if (is_xgs) {
		WRITE_ONCE(p->onu_id, XGSPON_PLOAM_ONU_ID_UNASSIGNED);
		WRITE_ONCE(p->state, XGSPON_O1);
		if (xpon->ops->ploam_ops && xpon->ops->ploam_ops->xgs_reset)
			xpon->ops->ploam_ops->xgs_reset(xpon);
		ploam_xgs_set_state_locked(xpon, XGSPON_O2_3);
	} else {
		WRITE_ONCE(p->onu_id, GPON_PLOAM_ONU_UNASSIGNED);
		WRITE_ONCE(p->state, GPON_O1_INITIAL);
		if (generated_sn) {
			dev_info(xpon->parent,
				 "xpon%u: GPON serial not set yet, upstream off until it is (%u s at most)\n",
				 xpon->id, GPON_IDENTITY_HOLD_MS / 1000);
			ploam_gpon_set_state_locked(xpon, GPON_O7_EMERGENCY_STOP);
			p->hold = true;
			p->identity_hold = true;
			mod_delayed_work(system_wq, &p->hold_work,
					 msecs_to_jiffies(GPON_IDENTITY_HOLD_MS));
		} else {
			ploam_gpon_set_state_locked(xpon, GPON_O2_STANDBY);
		}
	}
	mutex_unlock(&p->lock);
}

void xpon_ploam_stop(struct xpon_device *xpon)
{
	struct xpon_ploam_state *p = &xpon->ploam;

	mutex_lock(&p->lock);
	if (!p->active) {
		mutex_unlock(&p->lock);
		return;
	}
	WRITE_ONCE(p->active, false);
	p->hold = false;
	p->identity_hold = false;
	if (p->omcc_valid) {
		p->omcc_valid = false;
		xpon_report_omcc(xpon, p->onu_id, p->omcc_gem_port, false);
	}
	WRITE_ONCE(p->state, p->is_xgs ? XGSPON_O1 : GPON_O1_INITIAL);
	WRITE_ONCE(p->onu_id, p->is_xgs ? XGSPON_PLOAM_ONU_ID_UNASSIGNED :
					  GPON_PLOAM_ONU_UNASSIGNED);
	mutex_unlock(&p->lock);

	cancel_delayed_work_sync(&p->to1_work);
	cancel_delayed_work_sync(&p->to2_work);
	cancel_delayed_work_sync(&p->hold_work);
	xpon_report_registration(xpon, XPON_REGISTRATION_DOWN);
}

void xpon_ploam_get_status(struct xpon_device *xpon,
			   struct xpon_ploam_status *st)
{
	struct xpon_ploam_state *p = &xpon->ploam;

	memset(st, 0, sizeof(*st));
	mutex_lock(&p->lock);
	st->state = p->state;
	st->onu_id = p->onu_id;
	st->eqd = p->eqd;
	st->to1_failures = p->to1_failures;
	st->rx_messages = p->rx_messages;
	st->tx_messages = p->tx_messages;
	st->rx_drops = p->rx_drops;
	st->rx_rejected = p->rx_rejected;
	st->key_exchanges = p->key_exchanges;
	st->key_switch_superframe = p->key_switch_superframe;
	st->active_key_index = p->active_key_index;
	mutex_unlock(&p->lock);
}

/* ---------------- GPON G.984.3 Downstream Handler ---------------- */

/*
 * G.984.3 downstream PLOAM deduplication filter:
 * OLTs transmit critical downstream messages 3 times consecutively. Pass the
 * 1st message of every triple (same_cnt % 3 == 1) and suppress duplicates 2
 * and 3. For Ranging_Time, compare only onu_id, msg_id and content[0..4].
 */
static bool ploam_gpon_filter_suppress(struct xpon_ploam_state *p,
				       const struct gpon_ploam_msg *msg)
{
	bool same;

	if (!p->dedup_prev_valid) {
		p->dedup_prev = *msg;
		p->dedup_prev_valid = true;
		p->dedup_same_cnt = 1;
		return false;
	}

	if (msg->msg_id == GPON_PLOAM_DOWN_RANGING_TIME) {
		same = msg->onu_id == p->dedup_prev.onu_id &&
		       msg->msg_id == p->dedup_prev.msg_id &&
		       !memcmp(msg->content, p->dedup_prev.content, 5);
	} else {
		same = msg->onu_id == p->dedup_prev.onu_id &&
		       msg->msg_id == p->dedup_prev.msg_id &&
		       !memcmp(msg->content, p->dedup_prev.content,
			       GPON_PLOAM_CONTENT_LEN);
	}

	p->dedup_prev = *msg;
	if (!same) {
		p->dedup_same_cnt = 1;
		return false;
	}

	p->dedup_same_cnt++;
	return (p->dedup_same_cnt % 3) != 1;
}

/* Call after the new EqD is in the hardware: a slow console must not delay it. */
static void ploam_gpon_log_eqd(struct xpon_device *xpon, u32 old_eqd)
{
	u32 eqd = xpon->ploam.eqd;

	if (eqd != old_eqd)
		dev_info_ratelimited(xpon->parent,
				     "xpon%u: GPON O5 EqD adjustment: eqd=%u delta=%d\n",
				     xpon->id, eqd, (int)(eqd - old_eqd));
}

void xpon_ploam_gpon_rx(struct xpon_device *xpon,
			const struct gpon_ploam_msg *msg)
{
	struct xpon_ploam_state *p;
	const struct xpon_ploam_hw_ops *hops;
	struct xpon_identity id;
	bool for_me;

	if (!xpon || !msg)
		return;

	p = &xpon->ploam;
	hops = xpon->ops->ploam_ops;
	xpon_device_get_identity(xpon, &id);

	mutex_lock(&p->lock);
	if (!p->active || p->is_xgs) {
		p->rx_drops++;
		mutex_unlock(&p->lock);
		return;
	}

	p->rx_messages++;

	/* Ignore unicast messages addressed to another ONU */
	for_me = (msg->onu_id == GPON_PLOAM_ONU_BCAST) ||
		 (p->onu_id != GPON_PLOAM_ONU_UNASSIGNED &&
		  msg->onu_id == p->onu_id);
	if (!for_me) {
		mutex_unlock(&p->lock);
		return;
	}

	if (ploam_gpon_filter_suppress(p, msg)) {
		mutex_unlock(&p->lock);
		return;
	}

	xpon_diag_ploam_rx(xpon, false, p->state, msg->onu_id, msg->msg_id, 0,
			   msg->content, GPON_PLOAM_CONTENT_LEN);
	dev_dbg(xpon->parent,
		"xpon%u: PLOAM_RX state=O%u onu=%u msg_id=0x%02x content=%10phN\n",
		xpon->id, p->state, msg->onu_id, msg->msg_id, msg->content);

	/* Emergency stop only accepts Disable_SN (participate) */
	if (p->state == GPON_O7_EMERGENCY_STOP &&
	    msg->msg_id != GPON_PLOAM_DOWN_DISABLE_SN) {
		p->rx_rejected++;
		mutex_unlock(&p->lock);
		return;
	}

	switch (msg->msg_id) {
	case GPON_PLOAM_DOWN_UPSTREAM_OVERHEAD: {
		u8 guard = msg->content[0];
		u8 t1 = msg->content[1];
		u8 t2 = msg->content[2];
		u8 t3 = msg->content[3];
		const u8 *delim = &msg->content[4];
		u8 status = msg->content[7];
		bool delay_mode = !!(status & BIT(5));
		u16 delay_time = get_unaligned_be16(&msg->content[8]);

		if (msg->onu_id != GPON_PLOAM_ONU_BCAST)
			break;
		if (p->state == GPON_O1_INITIAL)
			ploam_gpon_set_state_locked(xpon, GPON_O2_STANDBY);
		if (p->state != GPON_O2_STANDBY)
			break;

		if (xpon->phy) {
			struct xpon_phy_gpon_overhead ovh = {
				.guard_bits = guard ? guard : 20,
				.t1_pbits = t1,
				.t2_pbits = t2,
				.t3_pattern = t3,
				.delimiter = { delim[0], delim[1], delim[2] },
			};
			if (xpon_phy_set_gpon_overhead(xpon->phy, &ovh))
				break;
		}
		if (hops && hops->gpon_set_overhead &&
		    hops->gpon_set_overhead(xpon, guard, t1, t2, t3, delim,
					    delay_mode, delay_time))
			break;

		ploam_gpon_set_state_locked(xpon, GPON_O3_SERIAL_NUMBER);
		break;
	}

	case GPON_PLOAM_DOWN_EXTENDED_BURST_LEN: {
		u8 o3_t3 = msg->content[0];
		u8 o5_t3 = msg->content[1];

		if (msg->onu_id != GPON_PLOAM_ONU_BCAST ||
		    p->state != GPON_O3_SERIAL_NUMBER)
			break;

		if (xpon->phy) {
			struct xpon_phy_gpon_ext_preamble ext = {
				.o3_o4_preamble = o3_t3,
				.o5_preamble = o5_t3,
			};
			xpon_phy_set_gpon_ext_preamble(xpon->phy, &ext);
		}
		if (hops && hops->gpon_set_t3_preamble)
			hops->gpon_set_t3_preamble(xpon, o3_t3, o5_t3);
		break;
	}

	case GPON_PLOAM_DOWN_ASSIGN_ONU_ID: {
		u8 assigned = msg->content[0];

		if (msg->onu_id != GPON_PLOAM_ONU_BCAST ||
		    p->state != GPON_O3_SERIAL_NUMBER)
			break;

		if (!memcmp(&msg->content[1], id.serial_number, XPON_SN_LEN)) {
			WRITE_ONCE(p->onu_id, assigned);
			if (hops && hops->gpon_set_onu_id)
				hops->gpon_set_onu_id(xpon, assigned);
			ploam_gpon_set_state_locked(xpon, GPON_O4_RANGING);
			dev_dbg(xpon->parent,
				"xpon%u: GPON Assign_ONU-ID=%u (SN %8phN)\n",
				xpon->id, assigned, &msg->content[1]);
		} else {
			/*
			 * Another ONU on the splitter. Its serial is all some
			 * OLTs need to admit it, and logs get shared: only the
			 * vendor code goes in the log, never the serial.
			 */
			dev_info_ratelimited(xpon->parent,
					     "xpon%u: GPON Assign_ONU-ID=%u for another ONU (vendor %4pE)\n",
					     xpon->id, assigned, &msg->content[1]);
		}
		break;
	}

	case GPON_PLOAM_DOWN_RANGING_TIME: {
		u32 eqd = get_unaligned_be32(&msg->content[1]);

		if (msg->onu_id != p->onu_id)
			break;
		if (msg->content[0] & BIT(0))
			break;
		if (p->state == GPON_O4_RANGING) {
			p->eqd = eqd;
			p->byte_delay = eqd & ~7U;
			p->bit_delay = eqd & 0x7;
			if (hops && hops->gpon_set_eqd_o4)
				hops->gpon_set_eqd_o4(xpon, p->byte_delay,
						      p->bit_delay);
			if (xpon->phy)
				xpon_phy_set_gpon_bit_delay(xpon->phy,
							    p->bit_delay);
			if (hops && hops->gpon_enable_us_fec)
				hops->gpon_enable_us_fec(xpon);
			ploam_gpon_set_state_locked(xpon, GPON_O5_OPERATION);
		} else if (p->state == GPON_O5_OPERATION) {
			u32 old_eqd = p->eqd;

			p->eqd = eqd;
			p->byte_delay = eqd & ~7U;
			p->bit_delay = eqd & 0x7;
			if (hops && hops->gpon_adjust_eqd_o5)
				hops->gpon_adjust_eqd_o5(xpon, eqd);
			if (xpon->phy)
				xpon_phy_set_gpon_bit_delay(xpon->phy,
							    p->bit_delay);
			ploam_gpon_log_eqd(xpon, old_eqd);
		}
		break;
	}

	case GPON_PLOAM_DOWN_RANGING_ADJUSTMENT: {
		u32 delta = get_unaligned_be32(&msg->content[1]);
		bool positive = !(msg->content[0] & BIT(1));
		u32 old_eqd = p->eqd;

		if (msg->onu_id != p->onu_id || p->state != GPON_O5_OPERATION)
			break;
		if (msg->content[0] & BIT(0))
			break;
		if (positive)
			p->eqd += delta;
		else if (p->eqd > delta)
			p->eqd -= delta;
		else
			p->eqd = 0;

		p->byte_delay = p->eqd & ~7U;
		p->bit_delay = p->eqd & 0x7;
		if (hops && hops->gpon_adjust_eqd_o5)
			hops->gpon_adjust_eqd_o5(xpon, p->eqd);
		if (xpon->phy)
			xpon_phy_set_gpon_bit_delay(xpon->phy, p->bit_delay);
		ploam_gpon_log_eqd(xpon, old_eqd);
		break;
	}

	case GPON_PLOAM_DOWN_DEACTIVATE_ONU_ID:
		dev_info(xpon->parent,
			 "xpon%u: GPON Deactivate_ONU-ID (msg_onu=%u my_onu=%u state=O%u)\n",
			 xpon->id, msg->onu_id, p->onu_id, p->state);
		if (p->state == GPON_O5_OPERATION &&
		    time_before(jiffies, p->o5_since +
				msecs_to_jiffies(GPON_QUICK_DEACT_MS))) {
			if (++p->quick_deacts >= 2) {
				p->quick_deacts = 0;
				dev_warn(xpon->parent,
					 "xpon%u: GPON deactivated twice right after O5, upstream off for %u s\n",
					 xpon->id, GPON_DEACT_BACKOFF_MS / 1000);
				ploam_gpon_hold_locked(xpon,
						       GPON_DEACT_BACKOFF_MS);
				break;
			}
		}
		if (p->state == GPON_O4_RANGING ||
		    p->state == GPON_O5_OPERATION ||
		    p->state == GPON_O6_POPUP)
			ploam_gpon_deactivate_locked(xpon, GPON_O2_STANDBY);
		break;

	case GPON_PLOAM_DOWN_DISABLE_SN: {
		u8 mode = msg->content[0];
		bool sn_match = !memcmp(&msg->content[1], id.serial_number,
					XPON_SN_LEN);

		if (mode == GPON_PLOAM_DISABLE_DENIED_ALL ||
		    (mode == GPON_PLOAM_DISABLE_DENIED && sn_match)) {
			/* the stop from the OLT outlasts any hold of ours */
			p->hold = false;
			p->identity_hold = false;
			dev_warn(xpon->parent,
				 "xpon%u: GPON Disable_SN denied (mode=0x%02x match=%u)\n",
				 xpon->id, mode, sn_match);
			if (p->state != GPON_O7_EMERGENCY_STOP)
				ploam_gpon_deactivate_locked(xpon,
							     GPON_O7_EMERGENCY_STOP);
		} else if (p->state == GPON_O7_EMERGENCY_STOP &&
			   (mode == GPON_PLOAM_DISABLE_PARTICIPATE_ALL ||
			    (mode == GPON_PLOAM_DISABLE_PARTICIPATE && sn_match))) {
			dev_info(xpon->parent,
				 "xpon%u: GPON Disable_SN participate (mode=0x%02x)\n",
				 xpon->id, mode);
			ploam_gpon_set_state_locked(xpon, GPON_O2_STANDBY);
		}
		break;
	}

	case GPON_PLOAM_DOWN_REQUEST_PASSWORD: {
		struct gpon_ploam_msg rsp = {};
		bool has_pw = false;
		int i;

		if (msg->onu_id != p->onu_id ||
		    (p->state != GPON_O4_RANGING &&
		     p->state != GPON_O5_OPERATION))
			break;
		for (i = 0; i < XPON_PASSWORD_LEN; i++) {
			if (id.password[i]) {
				has_pw = true;
				break;
			}
		}
		if (hops && hops->gpon_send_upstream) {
			rsp.onu_id = p->onu_id;
			rsp.msg_id = GPON_PLOAM_UP_PASSWORD;
			memcpy(rsp.content, id.password, XPON_PASSWORD_LEN);
			if (!hops->gpon_send_upstream(xpon, &rsp, 3)) {
				p->tx_messages += 3;
				xpon_diag_ploam_tx(xpon, false, rsp.onu_id,
						   rsp.msg_id, 0, rsp.content,
						   GPON_PLOAM_CONTENT_LEN, 3);
			}
		}
		dev_dbg(xpon->parent,
			"xpon%u: GPON Request_Password (onu=%u password=%s)\n",
			xpon->id, p->onu_id, has_pw ? "set" : "empty");
		break;
	}

	case GPON_PLOAM_DOWN_CONFIGURE_PORT_ID: {
		bool activate = !!(msg->content[0] & BIT(0));
		u16 port_id = ((u16)msg->content[1] << 4) |
			      ((msg->content[2] >> 4) & 0x0f);
		u16 onu_id = p->onu_id;
		int ret = 0;

		if (msg->onu_id != p->onu_id || p->state != GPON_O5_OPERATION)
			break;
		mutex_unlock(&p->lock);

		if (xpon->ops->set_omcc)
			ret = xpon->ops->set_omcc(xpon, port_id, activate);
		if (!ret)
			xpon_report_omcc(xpon, onu_id, port_id, activate);

		mutex_lock(&p->lock);
		if (ret)
			break;
		p->omcc_gem_port = activate ? port_id : 0;
		p->omcc_valid = activate;
		ploam_gpon_send_ack_locked(xpon, msg);
		if (activate) {
			mutex_unlock(&p->lock);
			xpon_omci_reconcile(xpon);
			mutex_lock(&p->lock);
		}
		break;
	}

	case GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID: {
		u16 alloc_id = ((u16)msg->content[0] << 4) |
			       ((msg->content[1] >> 4) & 0x0f);
		u8 type = msg->content[2];
		u16 onu_id = p->onu_id;

		if (msg->onu_id != p->onu_id || p->state != GPON_O5_OPERATION)
			break;
		dev_dbg(xpon->parent,
			"xpon%u: GPON Assign_Alloc-ID=%u type=0x%02x (onu=%u)\n",
			xpon->id, alloc_id, type, onu_id);
		mutex_unlock(&p->lock);
		if (alloc_id != onu_id) {
			if (type == 1)
				xpon_tcont_set(xpon, alloc_id, 0, 0, true);
			else if (type == 0xff)
				xpon_tcont_set(xpon, alloc_id, 0, 0, false);
		}
		mutex_lock(&p->lock);
		/*
		 * Acknowledge Assign_Alloc-ID before replaying OMCI datapath
		 * provisioning so back-to-back PLOAM messages do not time out.
		 */
		ploam_gpon_send_ack_locked(xpon, msg);
		if (alloc_id != onu_id && type == 1) {
			mutex_unlock(&p->lock);
			xpon_omci_reconcile(xpon);
			mutex_lock(&p->lock);
		}
		break;
	}

	case GPON_PLOAM_DOWN_ENCRYPTED_PORT_ID: {
		u8 encrypt_mode = msg->content[0] & 0x03;
		bool encrypted = (encrypt_mode == 3);
		u16 port_id = ((u16)msg->content[1] << 4) |
			      ((msg->content[2] >> 4) & 0x0f);
		struct xpon_crypto_port_info ci;

		if (msg->onu_id != p->onu_id || p->state != GPON_O5_OPERATION)
			break;
		/*
		 * Port-ID 0 stays clear (an ALCL OLT announces it with its
		 * service ports). The OMCC is honoured: a Huawei OLT with OMCC
		 * encryption on sends every OMCI message after the key switch
		 * encrypted. Left clear, each one fails CRC and goes unanswered.
		 */
		if (!port_id)
			encrypted = false;

		ci = (struct xpon_crypto_port_info){
			.port_id = port_id,
			.port_type = XPON_ENDPOINT_GEM,
			.status = encrypted ? XPON_UAPI_CRYPTO_ACTIVE :
					      XPON_UAPI_CRYPTO_OFF,
			.mode = encrypted ? XPON_UAPI_CRYPTO_GPON_AES128_CTR :
					    XPON_UAPI_CRYPTO_NONE,
			.direction = encrypted ? XPON_UAPI_CRYPTO_DIR_DOWNSTREAM :
						 XPON_UAPI_CRYPTO_DIR_NONE,
			.key_index = p->active_key_index,
		};
		mutex_unlock(&p->lock);
		if (xpon->ops->set_port_crypto)
			xpon->ops->set_port_crypto(xpon, &ci);
		xpon_report_port_crypto(xpon, &ci);
		mutex_lock(&p->lock);
		ploam_gpon_send_ack_locked(xpon, msg);
		break;
	}

	case GPON_PLOAM_DOWN_REQUEST_KEY: {
		struct gpon_ploam_msg rsp = {};
		u8 send_idx;

		if (msg->onu_id != p->onu_id || p->state != GPON_O5_OPERATION)
			break;
		if (hops && hops->gpon_generate_key) {
			if (hops->gpon_generate_key(xpon, p->aes_key))
				break;
		} else {
			get_random_bytes(p->aes_key, sizeof(p->aes_key));
		}

		/*
		 * Announce the new key under the current index and toggle
		 * afterwards (0 <-> 1), matching G.984.3 / Nokia OLT behavior.
		 */
		send_idx = p->active_key_index;
		p->key_exchanges++;

		if (hops && hops->gpon_send_upstream) {
			/* Fragment 0: bytes 0..7 */
			rsp.onu_id = p->onu_id;
			rsp.msg_id = GPON_PLOAM_UP_ENCRYPT_KEY;
			rsp.content[0] = send_idx;
			rsp.content[1] = 0;
			memcpy(&rsp.content[2], &p->aes_key[0], 8);
			if (!hops->gpon_send_upstream(xpon, &rsp, 3)) {
				p->tx_messages += 3;
				xpon_diag_ploam_tx(xpon, false, rsp.onu_id,
						   rsp.msg_id, 0, rsp.content,
						   GPON_PLOAM_CONTENT_LEN, 3);
			}

			/* Fragment 1: bytes 8..15 */
			rsp.content[1] = 1;
			memcpy(&rsp.content[2], &p->aes_key[8], 8);
			if (!hops->gpon_send_upstream(xpon, &rsp, 3)) {
				p->tx_messages += 3;
				xpon_diag_ploam_tx(xpon, false, rsp.onu_id,
						   rsp.msg_id, 0, rsp.content,
						   GPON_PLOAM_CONTENT_LEN, 3);
			}
		}
		p->active_key_index ^= 1;

		mutex_lock(&xpon->prov_lock);
		xpon->crypto.mode = XPON_UAPI_CRYPTO_GPON_AES128_CTR;
		xpon->crypto.state = XPON_UAPI_CRYPTO_PENDING;
		xpon->crypto.active_key_index = send_idx;
		xpon->crypto.key_exchanges = p->key_exchanges;
		mutex_unlock(&xpon->prov_lock);
		xpon_queue_event(xpon, XPON_EVENT_CRYPTO);
		break;
	}

	case GPON_PLOAM_DOWN_KEY_SWITCHING_TIME: {
		u32 sf = get_unaligned_be32(&msg->content[0]) & 0x3fffffff;

		if (msg->onu_id != p->onu_id)
			break;
		if (p->state == GPON_O5_OPERATION) {
			p->key_switch_superframe = sf;
			if (hops && hops->gpon_set_key_switch_time)
				hops->gpon_set_key_switch_time(xpon, sf);

			mutex_lock(&xpon->prov_lock);
			xpon->crypto.mode = XPON_UAPI_CRYPTO_GPON_AES128_CTR;
			xpon->crypto.state = XPON_UAPI_CRYPTO_ACTIVE;
			xpon->crypto.key_switch_superframe = sf;
			mutex_unlock(&xpon->prov_lock);
			xpon_queue_event(xpon, XPON_EVENT_CRYPTO);
		}
		ploam_gpon_send_ack_locked(xpon, msg);
		break;
	}

	case GPON_PLOAM_DOWN_BER_INTERVAL: {
		u32 frames = get_unaligned_be32(&msg->content[0]);
		u32 ms = max_t(u32, frames / 8, 100);

		p->ber_interval_ms = ms;
		if (hops && hops->gpon_set_ber_interval)
			hops->gpon_set_ber_interval(xpon, ms);
		if (msg->onu_id == p->onu_id)
			ploam_gpon_send_ack_locked(xpon, msg);
		break;
	}

	case GPON_PLOAM_DOWN_POPUP:
	case GPON_PLOAM_DOWN_SWIFT_POPUP:
		if (p->state == GPON_O6_POPUP) {
			if (msg->onu_id == p->onu_id)
				ploam_gpon_set_state_locked(xpon,
							    GPON_O5_OPERATION);
			else
				ploam_gpon_set_state_locked(xpon,
							    GPON_O4_RANGING);
		}
		break;

	case GPON_PLOAM_DOWN_PST:
	case GPON_PLOAM_DOWN_PEE:
	case GPON_PLOAM_DOWN_CHANGE_POWER_LEVEL:
	case GPON_PLOAM_DOWN_PON_ID:
	case GPON_PLOAM_DOWN_SLEEP_ALLOW:
		if (msg->onu_id == p->onu_id && p->state == GPON_O5_OPERATION)
			ploam_gpon_send_ack_locked(xpon, msg);
		break;

	default:
		p->rx_drops++;
		break;
	}

	mutex_unlock(&p->lock);
}
EXPORT_SYMBOL_GPL(xpon_ploam_gpon_rx);

void xpon_ploam_notify_signal(struct xpon_device *xpon, bool signal_ok)
{
	struct xpon_ploam_state *p;
	const struct xpon_ploam_hw_ops *hops;

	if (!xpon)
		return;
	p = &xpon->ploam;
	hops = xpon->ops->ploam_ops;

	mutex_lock(&p->lock);
	if (!p->active) {
		mutex_unlock(&p->lock);
		return;
	}

	if (p->is_xgs) {
		if (!signal_ok) {
			if (p->state >= XGSPON_O2_3 && p->state <= XGSPON_O6) {
				if (p->omcc_valid) {
					p->omcc_valid = false;
					xpon_report_omcc(xpon, p->onu_id,
							 p->omcc_gem_port,
							 false);
					p->omcc_gem_port = 0;
				}
				p->onu_id = XGSPON_PLOAM_ONU_ID_UNASSIGNED;
				p->xgs_keys_ready = false;
				xpon_rules_clear_origin(xpon,
							XPON_UAPI_RULE_OMCI);
				xpon_status_clear_tables(xpon);
				if (hops && hops->xgs_reset)
					hops->xgs_reset(xpon);
				ploam_xgs_set_state_locked(xpon, XGSPON_O1);
			}
		} else if (p->state == XGSPON_O1) {
			ploam_xgs_set_state_locked(xpon, XGSPON_O2_3);
		}
	} else {
		if (!signal_ok) {
			if (p->state == GPON_O5_OPERATION) {
				/*
				 * A Popup copy that came before O6 must not
				 * hide the next ones.
				 */
				p->dedup_prev_valid = false;
				ploam_gpon_set_state_locked(xpon,
							    GPON_O6_POPUP);
			} else if (p->state == GPON_O3_SERIAL_NUMBER ||
				   p->state == GPON_O4_RANGING) {
				ploam_gpon_deactivate_locked(xpon,
							     GPON_O1_INITIAL);
			} else if (p->state == GPON_O2_STANDBY) {
				ploam_gpon_set_state_locked(xpon,
							    GPON_O1_INITIAL);
			}
		} else if (p->state == GPON_O1_INITIAL) {
			ploam_gpon_set_state_locked(xpon, GPON_O2_STANDBY);
		}
	}
	mutex_unlock(&p->lock);
}
EXPORT_SYMBOL_GPL(xpon_ploam_notify_signal);

void xpon_ploam_gpon_notify_los(struct xpon_device *xpon)
{
	xpon_ploam_notify_signal(xpon, false);
}
EXPORT_SYMBOL_GPL(xpon_ploam_gpon_notify_los);

void xpon_ploam_gpon_notify_ber(struct xpon_device *xpon, u32 bip_count)
{
	struct xpon_ploam_state *p;
	const struct xpon_ploam_hw_ops *hops;
	struct gpon_ploam_msg rei = {};

	if (!xpon)
		return;
	p = &xpon->ploam;
	hops = xpon->ops->ploam_ops;

	mutex_lock(&p->lock);
	if (!p->active || p->is_xgs || p->state != GPON_O5_OPERATION ||
	    !hops || !hops->gpon_send_upstream) {
		mutex_unlock(&p->lock);
		return;
	}

	rei.onu_id = p->onu_id;
	rei.msg_id = GPON_PLOAM_UP_REI;
	put_unaligned_be32(bip_count, &rei.content[0]);
	rei.content[4] = p->rei_seq & 0x0f;
	if (!hops->gpon_send_upstream(xpon, &rei, 1)) {
		p->rei_seq = (p->rei_seq + 1) & 0x0f;
		p->tx_messages++;
	}
	mutex_unlock(&p->lock);
}
EXPORT_SYMBOL_GPL(xpon_ploam_gpon_notify_ber);

void xpon_ploam_gpon_notify_dying_gasp(struct xpon_device *xpon)
{
	struct xpon_ploam_state *p;
	const struct xpon_ploam_hw_ops *hops;
	struct gpon_ploam_msg dg = {};
	u16 onu_id;

	if (!xpon)
		return;
	p = &xpon->ploam;
	hops = xpon->ops->ploam_ops;

	/*
	 * Invoked directly from hardirq context when power fails so the
	 * 3x PLOAMu Dying Gasp burst goes out before bulk capacitors drain.
	 * Avoid sleeping locks here; hops->gpon_send_upstream() is atomic.
	 */
	if (!READ_ONCE(p->active) || READ_ONCE(p->is_xgs) ||
	    READ_ONCE(p->state) != GPON_O5_OPERATION ||
	    !hops || !hops->gpon_send_upstream)
		return;

	onu_id = READ_ONCE(p->onu_id);
	if (onu_id == GPON_PLOAM_ONU_UNASSIGNED)
		return;

	dg.onu_id = onu_id;
	dg.msg_id = GPON_PLOAM_UP_DYING_GASP;
	if (!hops->gpon_send_upstream(xpon, &dg, 3))
		WRITE_ONCE(p->tx_messages, READ_ONCE(p->tx_messages) + 3);
}
EXPORT_SYMBOL_GPL(xpon_ploam_gpon_notify_dying_gasp);

/* ---------------- XGS-PON G.9807.1 Downstream Handler ---------------- */

int xpon_ploam_xgs_rx(struct xpon_device *xpon, const void *body, size_t len,
		      bool mic_valid)
{
	struct xpon_ploam_state *p;
	const struct xpon_ploam_hw_ops *hops;
	struct xgspon_ploam_down msg;
	struct xpon_identity id;
	int ret;

	if (!xpon || !body)
		return -EINVAL;

	p = &xpon->ploam;
	hops = xpon->ops->ploam_ops;
	xpon_device_get_identity(xpon, &id);

	mutex_lock(&p->lock);
	if (!p->active || !p->is_xgs) {
		p->rx_drops++;
		mutex_unlock(&p->lock);
		return -ENODEV;
	}

	if (!mic_valid) {
		p->rx_rejected++;
		mutex_unlock(&p->lock);
		return -EBADMSG;
	}

	ret = xgspon_ploam_down_parse(body, len, &msg);
	if (ret) {
		p->rx_drops++;
		mutex_unlock(&p->lock);
		return ret;
	}

	p->rx_messages++;
	xpon_diag_ploam_rx(xpon, true, p->state, msg.onu_id, msg.msg_id,
			   msg.seq_no, (const u8 *)body + 4,
			   len > 4 ? len - 4 : 0);

	if (p->state == XGSPON_O7 &&
	    msg.msg_id != XGSPON_PLOAM_DOWN_DISABLE_SN) {
		p->rx_rejected++;
		mutex_unlock(&p->lock);
		return 0;
	}

	switch (msg.msg_id) {
	case XGSPON_PLOAM_DOWN_BURST_PROFILE:
		if (!xgspon_ploam_profile_is_broadcast(msg.onu_id) &&
		    msg.onu_id != p->onu_id)
			break;
		if (hops && hops->xgs_set_profile)
			hops->xgs_set_profile(xpon, &msg.burst_profile);
		if (xpon->phy) {
			struct xpon_phy_burst_profile bp = {};

			bp.index = msg.burst_profile.index;
			bp.preamble_len = min_t(u8, msg.burst_profile.preamble_len, 8);
			bp.preamble_repeat = msg.burst_profile.preamble_repeat;
			bp.delimiter_len = min_t(u8, msg.burst_profile.delimiter_len, 8);
			bp.fec = !!msg.burst_profile.fec;
			memcpy(bp.preamble, msg.burst_profile.preamble,
			       bp.preamble_len);
			memcpy(bp.delimiter, msg.burst_profile.delimiter,
			       bp.delimiter_len);
			xpon_phy_set_burst_profile(xpon->phy, &bp);
		}
		break;

	case XGSPON_PLOAM_DOWN_ASSIGN_ONU_ID:
		if (!xgspon_ploam_is_broadcast(msg.onu_id) ||
		    p->state != XGSPON_O2_3)
			break;
		if (memcmp(msg.assign_onu_id.sn, id.serial_number,
			   XPON_SN_LEN))
			break;
		if (!xgspon_ploam_is_assignable(msg.assign_onu_id.onu_id))
			break;
		p->onu_id = msg.assign_onu_id.onu_id;
		if (hops && hops->xgs_set_onu_id)
			hops->xgs_set_onu_id(xpon, p->onu_id);
		ploam_xgs_set_state_locked(xpon, XGSPON_O4);
		break;

	case XGSPON_PLOAM_DOWN_RANGING_TIME:
		if (msg.onu_id != p->onu_id)
			break;
		if (msg.ranging_time.absolute) {
			p->eqd = msg.ranging_time.eqd;
		} else if (msg.ranging_time.positive) {
			p->eqd += msg.ranging_time.eqd;
		} else if (p->eqd > msg.ranging_time.eqd) {
			p->eqd -= msg.ranging_time.eqd;
		} else {
			p->eqd = 0;
		}
		if (hops && hops->xgs_set_eqd)
			hops->xgs_set_eqd(xpon, p->eqd);

		if (p->state == XGSPON_O4) {
			ploam_xgs_set_state_locked(xpon, XGSPON_O5);
			/* In XGS-PON, default OMCC XGEM Port-ID equals ONU-ID */
			p->omcc_gem_port = p->onu_id;
			p->omcc_valid = true;
			mutex_unlock(&p->lock);
			if (xpon->ops->set_omcc)
				xpon->ops->set_omcc(xpon, p->onu_id, true);
			xpon_report_omcc(xpon, p->onu_id, p->onu_id, true);
			return 0;
		}
		break;

	case XGSPON_PLOAM_DOWN_REQUEST_REG:
		if (msg.onu_id != p->onu_id)
			break;
		p->xgs_reg_seq = msg.seq_no;
		mutex_unlock(&p->lock);
		return xpon_ploam_xgs_registration(xpon, msg.seq_no);

	case XGSPON_PLOAM_DOWN_ASSIGN_ALLOC_ID:
		if (msg.onu_id != p->onu_id || p->state != XGSPON_O5)
			break;
		if (!xgspon_ploam_alloc_is_assignable(msg.assign_alloc_id.alloc_id)) {
			ploam_xgs_send_ack_locked(xpon, msg.seq_no,
						  XGSPON_PLOAM_ACK_PARAM_ERR);
			break;
		}
		mutex_unlock(&p->lock);
		if (msg.assign_alloc_id.type == XGSPON_PLOAM_ALLOC_ASSIGN)
			xpon_tcont_set(xpon, msg.assign_alloc_id.alloc_id,
				       0, 0, true);
		else if (msg.assign_alloc_id.type == XGSPON_PLOAM_ALLOC_DEALLOCATE)
			xpon_tcont_set(xpon, msg.assign_alloc_id.alloc_id,
				       0, 0, false);
		mutex_lock(&p->lock);
		ploam_xgs_send_ack_locked(xpon, msg.seq_no,
					  XGSPON_PLOAM_ACK_OK);
		if (msg.assign_alloc_id.type == XGSPON_PLOAM_ALLOC_ASSIGN) {
			mutex_unlock(&p->lock);
			xpon_omci_reconcile(xpon);
			mutex_lock(&p->lock);
		}
		break;

	case XGSPON_PLOAM_DOWN_KEY_CONTROL: {
		struct xgspon_ploam_key_report rep = {};
		struct xgspon_ploam_up up = {};
		u8 tx_body[XGSPON_PLOAM_BODY_LEN];

		if (msg.onu_id != p->onu_id || p->state != XGSPON_O5)
			break;
		if (!hops || !hops->xgs_key_report || !hops->xgs_send_upstream) {
			ploam_xgs_send_ack_locked(xpon, msg.seq_no,
						  XGSPON_PLOAM_ACK_PROCESS_ERR);
			break;
		}
		ret = hops->xgs_key_report(xpon, &msg.key_control, &rep);
		if (ret) {
			ploam_xgs_send_ack_locked(xpon, msg.seq_no,
						  XGSPON_PLOAM_ACK_PARAM_ERR);
			break;
		}
		up.onu_id = p->onu_id;
		up.msg_id = XGSPON_PLOAM_UP_KEY_REPORT;
		up.seq_no = msg.seq_no;
		up.key_report = rep;
		if (xgspon_ploam_up_build(tx_body, sizeof(tx_body), &up) > 0) {
			if (!hops->xgs_send_upstream(xpon, tx_body,
						     p->xgs_keys_ready)) {
				p->tx_messages++;
				xpon_diag_ploam_tx(xpon, true, up.onu_id,
						   up.msg_id, up.seq_no,
						   tx_body + 4,
						   XGSPON_PLOAM_CONTENT_LEN, 1);
			}
		}

		p->active_key_index = rep.index;
		p->key_exchanges++;
		mutex_lock(&xpon->prov_lock);
		xpon->crypto.mode = XPON_UAPI_CRYPTO_XGSPON_AES128_CTR;
		xpon->crypto.state = XPON_UAPI_CRYPTO_ACTIVE;
		xpon->crypto.active_key_index = rep.index;
		xpon->crypto.key_exchanges = p->key_exchanges;
		mutex_unlock(&xpon->prov_lock);
		xpon_queue_event(xpon, XPON_EVENT_CRYPTO);
		break;
	}

	case XGSPON_PLOAM_DOWN_DEACTIVATE:
		if (!xgspon_ploam_is_broadcast(msg.onu_id) &&
		    msg.onu_id != p->onu_id)
			break;
		if (p->omcc_valid) {
			p->omcc_valid = false;
			xpon_report_omcc(xpon, p->onu_id, p->omcc_gem_port,
					 false);
		}
		p->onu_id = XGSPON_PLOAM_ONU_ID_UNASSIGNED;
		p->xgs_keys_ready = false;
		xpon_status_clear_tables(xpon);
		if (hops && hops->xgs_reset)
			hops->xgs_reset(xpon);
		ploam_xgs_set_state_locked(xpon, XGSPON_O2_3);
		break;

	case XGSPON_PLOAM_DOWN_DISABLE_SN: {
		bool sn_match = !memcmp(msg.disable_sn.sn, id.serial_number,
					XPON_SN_LEN);

		if (msg.disable_sn.mode == XGSPON_PLOAM_DISABLE_DENY_ALL ||
		    (msg.disable_sn.mode == XGSPON_PLOAM_DISABLE_DENY_ONE &&
		     sn_match)) {
			if (p->omcc_valid) {
				p->omcc_valid = false;
				xpon_report_omcc(xpon, p->onu_id,
						 p->omcc_gem_port, false);
			}
			p->onu_id = XGSPON_PLOAM_ONU_ID_UNASSIGNED;
			xpon_status_clear_tables(xpon);
			ploam_xgs_set_state_locked(xpon, XGSPON_O7);
		} else if (p->state == XGSPON_O7 &&
			   (msg.disable_sn.mode == XGSPON_PLOAM_DISABLE_ALLOW_ALL ||
			    (msg.disable_sn.mode == XGSPON_PLOAM_DISABLE_ALLOW_ONE &&
			     sn_match))) {
			ploam_xgs_set_state_locked(xpon, XGSPON_O2_3);
		}
		break;
	}

	case XGSPON_PLOAM_DOWN_REBOOT_ONU:
		if (!xgspon_ploam_is_broadcast(msg.onu_id) &&
		    msg.onu_id != p->onu_id)
			break;
		if (msg.reboot.depth == 0) {
			mutex_unlock(&p->lock);
			xpon_omci_mib_reset(xpon);
			mutex_lock(&p->lock);
			ploam_xgs_send_ack_locked(xpon, msg.seq_no,
						  XGSPON_PLOAM_ACK_OK);
		} else if (hops && hops->xgs_reboot) {
			hops->xgs_reboot(xpon, &msg.reboot);
		}
		break;

	default:
		if (msg.onu_id == p->onu_id)
			ploam_xgs_send_ack_locked(xpon, msg.seq_no,
						  XGSPON_PLOAM_ACK_UNKNOWN_TYPE);
		break;
	}

	mutex_unlock(&p->lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_ploam_xgs_rx);

int xpon_ploam_xgs_serial_number(struct xpon_device *xpon, u32 random_delay)
{
	const struct xpon_ploam_hw_ops *hops;
	struct xgspon_ploam_up up = {};
	struct xpon_identity id;
	u8 body[XGSPON_PLOAM_BODY_LEN];
	int ret;

	if (!xpon)
		return -EINVAL;
	hops = xpon->ops->ploam_ops;
	if (!hops || !hops->xgs_send_upstream)
		return -EOPNOTSUPP;

	xpon_device_get_identity(xpon, &id);
	up.onu_id = XGSPON_PLOAM_ONU_ID_UNASSIGNED;
	up.msg_id = XGSPON_PLOAM_UP_SERIAL_NUMBER;
	up.seq_no = 0;
	memcpy(up.sn.sn, id.serial_number, XPON_SN_LEN);
	up.sn.random_delay = random_delay;

	ret = xgspon_ploam_up_build(body, sizeof(body), &up);
	if (ret < 0)
		return ret;

	ret = hops->xgs_send_upstream(xpon, body, false);
	if (!ret) {
		mutex_lock(&xpon->ploam.lock);
		xpon->ploam.tx_messages++;
		mutex_unlock(&xpon->ploam.lock);
		xpon_diag_ploam_tx(xpon, true, up.onu_id, up.msg_id, up.seq_no,
				   body + 4, XGSPON_PLOAM_CONTENT_LEN, 1);
	}
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_ploam_xgs_serial_number);

int xpon_ploam_xgs_registration(struct xpon_device *xpon, u8 seq_no)
{
	const struct xpon_ploam_hw_ops *hops;
	struct xgspon_ploam_up up = {};
	struct xpon_identity id;
	u8 body[XGSPON_PLOAM_BODY_LEN];
	int ret;

	if (!xpon)
		return -EINVAL;
	hops = xpon->ops->ploam_ops;
	if (!hops || !hops->xgs_send_upstream)
		return -EOPNOTSUPP;

	xpon_device_get_identity(xpon, &id);
	mutex_lock(&xpon->ploam.lock);
	up.onu_id = xpon->ploam.onu_id;
	up.msg_id = XGSPON_PLOAM_UP_REGISTRATION;
	up.seq_no = seq_no;
	memcpy(up.registration.reg_id, id.reg_id, XPON_REG_ID_LEN);

	ret = xgspon_ploam_up_build(body, sizeof(body), &up);
	if (ret >= 0) {
		ret = hops->xgs_send_upstream(xpon, body, false);
		if (!ret) {
			xpon->ploam.tx_messages++;
			xpon_diag_ploam_tx(xpon, true, up.onu_id, up.msg_id,
					   up.seq_no, body + 4,
					   XGSPON_PLOAM_CONTENT_LEN, 1);
		}
	}
	mutex_unlock(&xpon->ploam.lock);
	return ret;
}
EXPORT_SYMBOL_GPL(xpon_ploam_xgs_registration);

int xpon_ploam_xgs_registration_sent(struct xpon_device *xpon)
{
	if (!xpon)
		return -EINVAL;

	mutex_lock(&xpon->ploam.lock);
	xpon->ploam.xgs_keys_ready = true;
	mutex_unlock(&xpon->ploam.lock);

	mutex_lock(&xpon->prov_lock);
	xpon->crypto.ploam_ik_active = true;
	xpon->crypto.omcc_ik_active = true;
	mutex_unlock(&xpon->prov_lock);
	xpon_queue_event(xpon, XPON_EVENT_CRYPTO);
	return 0;
}
EXPORT_SYMBOL_GPL(xpon_ploam_xgs_registration_sent);
