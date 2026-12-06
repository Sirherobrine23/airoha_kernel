/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_XPON_OAM_INTERNAL_H
#define _NET_XPON_OAM_INTERNAL_H

#include <linux/mutex.h>
#include <linux/workqueue.h>
#include "../internal.h"

#define OAM_MAX_LINKS			XPON_MAX_LLIDS_SW
#define OAM_KEEPALIVE_MS		1000
#define OAM_PEER_TIMEOUT_MS		5000
#define OAM_MAX_PDU_SIZE		1518
#define OAM_MAX_TX_PPS			10

struct oam_link_ctx {
	bool up;
	enum xpon_oam_disc_state state;
	u8 remote_oui[3];
	u32 remote_vendor_info;
	const char *ext_name;
	bool loid_authenticated;
	atomic64_t rx_oam;
	atomic64_t tx_oam;
	u16 local_rev;
	u16 max_pdu_size;
	bool rx_seen;
	unsigned long last_rx;
	unsigned long last_tx;
	unsigned long tx_window_start;
	u8 tx_window_count;
	u8 local_info[16];
	u8 remote_info[16];
	bool remote_valid;
	bool local_satisfied;
	u16 remote_flags;
	bool churn_valid;
	u8 churn_index;
	u8 churn_key[9];
	u8 churn_key_len;
	u32 generation;
	u8 ctc_version;
	u8 ctc_info[32];
	u8 ctc_info_len;
	bool ctc_info_pending;
};

struct xpon_oam_ctx {
	struct xpon_device *xpon;
	struct mutex lock;
	bool active;
	struct oam_link_ctx links[OAM_MAX_LINKS];
	struct delayed_work keepalive_work;
};

int xpon_oam_send_pdu(struct xpon_oam_ctx *ctx, u16 link_id,
		      u16 flags, u8 code, const u8 *payload, size_t len);

/* ctc.c */
bool xpon_oam_ctc_match_oui(const u8 oui[3]);
void xpon_oam_ctc_handle(struct xpon_oam_ctx *ctx, u16 link_id,
			 const u8 *payload, size_t len);
void xpon_oam_ctc_info(struct oam_link_ctx *lc, const u8 *tlv, size_t len);

#endif /* _NET_XPON_OAM_INTERNAL_H */
