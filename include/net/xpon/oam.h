/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_XPON_OAM_H
#define _NET_XPON_OAM_H

#include <linux/types.h>
#include <uapi/linux/xpon.h>

#define XPON_OAM_SUBTYPE		0x03

/* Standard IEEE 802.3ah OAMPDU codes */
#define OAM_CODE_INFORMATION		0x00
#define OAM_CODE_EVENT_NOTIFICATION	0x01
#define OAM_CODE_VAR_REQUEST		0x02
#define OAM_CODE_VAR_RESPONSE		0x03
#define OAM_CODE_LOOPBACK_CTRL		0x04
#define OAM_CODE_ORG_SPECIFIC		0xfe

/* 802.3ah OAM flags */
#define OAM_FLAG_LINK_FAULT		BIT(0)
#define OAM_FLAG_DYING_GASP		BIT(1)
#define OAM_FLAG_CRITICAL_EVENT		BIT(2)
#define OAM_FLAG_LOCAL_EVALUATING	BIT(3)
#define OAM_FLAG_LOCAL_STABLE		BIT(4)
#define OAM_FLAG_REMOTE_EVALUATING	BIT(5)
#define OAM_FLAG_REMOTE_STABLE		BIT(6)

enum xpon_oam_disc_state {
	XPON_OAM_DISC_FAULT = 0,
	XPON_OAM_DISC_ACTIVE_SEND_LOCAL,
	XPON_OAM_DISC_PASSIVE_WAIT,
	XPON_OAM_DISC_SEND_LOCAL_REMOTE,
	XPON_OAM_DISC_SEND_LOCAL_REMOTE_OK,
	XPON_OAM_DISC_SEND_ANY,
};

struct xpon_oam_link_status {
	u16 link_id;
	enum xpon_oam_disc_state state;
	u8 remote_oui[3];
	u32 remote_vendor_info;
	const char *ext_name;
	bool loid_authenticated;
	bool loopback_active;
	u64 rx_oam;
	u64 tx_oam;
};

struct xpon_oam_status {
	u8 owner;		/* enum xpon_ctrl_owner_uapi */
	bool active;
	u16 active_links;
	u64 rx_packets;
	u64 tx_packets;
	u64 rx_dropped;
	u64 tx_errors;
};

#endif /* _NET_XPON_OAM_H */
