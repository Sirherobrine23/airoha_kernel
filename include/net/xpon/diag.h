/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_XPON_DIAG_H
#define _NET_XPON_DIAG_H

#include <linux/rcupdate.h>
#include <linux/types.h>

struct sk_buff;
struct xpon_device;

enum xpon_diag_frame_type {
	XPON_DIAG_FRAME_GPON_PLOAM = 1,
	XPON_DIAG_FRAME_XGS_PLOAM,
	XPON_DIAG_FRAME_OMCI,
	XPON_DIAG_FRAME_EPON_OAM,
};

#define XPON_DIAG_MON_MAGIC0		0x58 /* 'X' */
#define XPON_DIAG_MON_MAGIC1		0x50 /* 'P' */
#define XPON_DIAG_MON_VERSION		2
#define XPON_DIAG_MON_F_TX		BIT(0)
#define XPON_DIAG_MON_F_FAKED		BIT(1)
#define XPON_DIAG_MON_F_EXTENDED	BIT(2)

/**
 * struct xpon_diag_ops - passive, non-invasive diagnostics callbacks
 *
 * Registered at runtime by the optional loadable xpon-diag.ko module.
 * Callbacks must never mutate protocol state or sleep (may run in atomic
 * or mutex-held contexts).
 */
struct xpon_diag_ops {
	void (*frame)(struct xpon_device *xpon, bool tx,
		      enum xpon_diag_frame_type type, u16 port,
		      const void *data, size_t len, const struct sk_buff *skb);
	void (*ploam_rx)(struct xpon_device *xpon, bool is_xgs, u8 state,
			 u16 onu_id, u8 msg_id, u8 seq_no,
			 const u8 *content, size_t len);
	void (*ploam_tx)(struct xpon_device *xpon, bool is_xgs, u16 onu_id,
			 u8 msg_id, u8 seq_no, const u8 *content, size_t len,
			 int copies);
	void (*ploam_state)(struct xpon_device *xpon, bool is_xgs,
			    u8 old_state, u8 new_state, u16 onu_id, u32 eqd);
	void (*omci_rx)(struct xpon_device *xpon, u16 gem_port,
			const u8 *pdu, size_t len);
	void (*omci_tx)(struct xpon_device *xpon, u16 gem_port,
			const u8 *pdu, size_t len, bool faked, u8 orig_rc);
	void (*tcont)(struct xpon_device *xpon, u16 alloc_id, u16 me_id,
		      bool active);
	void (*gem)(struct xpon_device *xpon, u16 gem_port, u16 alloc_id,
		    u8 dir, bool encrypted, bool active);
	void (*link)(struct xpon_device *xpon, bool los, bool carrier,
		     u32 rx_power_nw, u32 tx_power_nw);
};

extern const struct xpon_diag_ops __rcu *xpon_diag_ops;

int xpon_diag_register(const struct xpon_diag_ops *ops);
void xpon_diag_unregister(const struct xpon_diag_ops *ops);
ssize_t xpon_diag_dump_devices(char *buf, size_t len, bool mask_secrets);

/* Supply either a linear buffer or an skb. Both remain owned by the caller. */
static inline void xpon_diag_frame(struct xpon_device *xpon, bool tx,
				   enum xpon_diag_frame_type type, u16 port,
				   const void *data, size_t len,
				   const struct sk_buff *skb)
{
	const struct xpon_diag_ops *ops;

	if (!rcu_access_pointer(xpon_diag_ops))
		return;
	rcu_read_lock();
	ops = rcu_dereference(xpon_diag_ops);
	if (ops && ops->frame)
		ops->frame(xpon, tx, type, port, data, len, skb);
	rcu_read_unlock();
}

static inline void xpon_diag_ploam_rx(struct xpon_device *xpon, bool is_xgs,
				      u8 state, u16 onu_id, u8 msg_id,
				      u8 seq_no, const u8 *content, size_t len)
{
	const struct xpon_diag_ops *ops;

	if (!rcu_access_pointer(xpon_diag_ops))
		return;
	rcu_read_lock();
	ops = rcu_dereference(xpon_diag_ops);
	if (ops && ops->ploam_rx)
		ops->ploam_rx(xpon, is_xgs, state, onu_id, msg_id, seq_no,
			      content, len);
	rcu_read_unlock();
}

static inline void xpon_diag_ploam_tx(struct xpon_device *xpon, bool is_xgs,
				      u16 onu_id, u8 msg_id, u8 seq_no,
				      const u8 *content, size_t len, int copies)
{
	const struct xpon_diag_ops *ops;

	if (!rcu_access_pointer(xpon_diag_ops))
		return;
	rcu_read_lock();
	ops = rcu_dereference(xpon_diag_ops);
	if (ops && ops->ploam_tx)
		ops->ploam_tx(xpon, is_xgs, onu_id, msg_id, seq_no,
			      content, len, copies);
	rcu_read_unlock();
}

static inline void xpon_diag_ploam_state(struct xpon_device *xpon, bool is_xgs,
					 u8 old_state, u8 new_state,
					 u16 onu_id, u32 eqd)
{
	const struct xpon_diag_ops *ops;

	if (!rcu_access_pointer(xpon_diag_ops))
		return;
	rcu_read_lock();
	ops = rcu_dereference(xpon_diag_ops);
	if (ops && ops->ploam_state)
		ops->ploam_state(xpon, is_xgs, old_state, new_state,
				 onu_id, eqd);
	rcu_read_unlock();
}

static inline void xpon_diag_omci_rx(struct xpon_device *xpon, u16 gem_port,
				     const u8 *pdu, size_t len)
{
	const struct xpon_diag_ops *ops;

	if (!rcu_access_pointer(xpon_diag_ops))
		return;
	rcu_read_lock();
	ops = rcu_dereference(xpon_diag_ops);
	if (ops && ops->omci_rx)
		ops->omci_rx(xpon, gem_port, pdu, len);
	rcu_read_unlock();
}

static inline void xpon_diag_omci_tx(struct xpon_device *xpon, u16 gem_port,
				     const u8 *pdu, size_t len,
				     bool faked, u8 orig_rc)
{
	const struct xpon_diag_ops *ops;

	if (!rcu_access_pointer(xpon_diag_ops))
		return;
	rcu_read_lock();
	ops = rcu_dereference(xpon_diag_ops);
	if (ops && ops->omci_tx)
		ops->omci_tx(xpon, gem_port, pdu, len, faked, orig_rc);
	rcu_read_unlock();
}

static inline void xpon_diag_tcont(struct xpon_device *xpon, u16 alloc_id,
				   u16 me_id, bool active)
{
	const struct xpon_diag_ops *ops;

	if (!rcu_access_pointer(xpon_diag_ops))
		return;
	rcu_read_lock();
	ops = rcu_dereference(xpon_diag_ops);
	if (ops && ops->tcont)
		ops->tcont(xpon, alloc_id, me_id, active);
	rcu_read_unlock();
}

static inline void xpon_diag_gem(struct xpon_device *xpon, u16 gem_port,
				 u16 alloc_id, u8 dir, bool encrypted,
				 bool active)
{
	const struct xpon_diag_ops *ops;

	if (!rcu_access_pointer(xpon_diag_ops))
		return;
	rcu_read_lock();
	ops = rcu_dereference(xpon_diag_ops);
	if (ops && ops->gem)
		ops->gem(xpon, gem_port, alloc_id, dir, encrypted, active);
	rcu_read_unlock();
}

static inline void xpon_diag_link(struct xpon_device *xpon, bool los,
				  bool carrier, u32 rx_power_nw,
				  u32 tx_power_nw)
{
	const struct xpon_diag_ops *ops;

	if (!rcu_access_pointer(xpon_diag_ops))
		return;
	rcu_read_lock();
	ops = rcu_dereference(xpon_diag_ops);
	if (ops && ops->link)
		ops->link(xpon, los, carrier, rx_power_nw, tx_power_nw);
	rcu_read_unlock();
}

#endif /* _NET_XPON_DIAG_H */
