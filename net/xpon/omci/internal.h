/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_XPON_OMCI_INTERNAL_H
#define _NET_XPON_OMCI_INTERNAL_H

#include <linux/mutex.h>
#include <linux/xarray.h>
#include "../internal.h"

#define OMCI_ME_MAX_ATTRS	16
#define OMCI_ME_DATA_MAX	384
#define OMCI_EXT_VLAN_MAX_RULES	32
#define OMCI_UPLOAD_PAYLOAD_MAX	26

#define OMCI_ME_F_DATAPATH	BIT(0)
#define OMCI_ME_F_NO_FAKE	BIT(1)
#define OMCI_ME_F_VENDOR	BIT(2)
#define OMCI_ME_F_CTC		BIT(3)
#define OMCI_ME_F_NO_UPLOAD	BIT(4)
#define OMCI_ME_F_PM		BIT(5)

#define OMCI_PROFILE_BIT(_p)	BIT(_p)

struct omci_me_attr_desc {
	u8 bit;		/* 1..16 (bit 1 -> mask 0x8000) */
	u8 size;	/* attribute size in bytes */
	bool readable;
	bool writable;
	bool set_by_create;
};

struct omci_me_class_desc {
	u16 class_id;
	const char *name;
	u32 profile_mask;	/* 0 = standard/all profiles */
	u32 flags;
	u8 num_attrs;
	const struct omci_me_attr_desc *attrs;
};

/* Who created an ME instance, reported in omci/mib. */
#define OMCI_ME_ORIGIN_DEFAULT	0	/* ONU MIB reset seed */
#define OMCI_ME_ORIGIN_LOCAL	1	/* netlink local set */
#define OMCI_ME_ORIGIN_OLT	2	/* OLT Create or Set */

struct omci_me_obj {
	u16 class_id;
	u16 entity_id;
	u16 present_mask;
	u8 owner_profile;
	bool seeded;
	u8 origin;		/* OMCI_ME_ORIGIN_* */
	u8 data[OMCI_ME_DATA_MAX];
	u16 attr_off[OMCI_ME_MAX_ATTRS];
	u8 attr_len[OMCI_ME_MAX_ATTRS];
	u8 ext_vlan_rules[OMCI_EXT_VLAN_MAX_RULES][16];
	u8 ext_vlan_count;
};

struct omci_upload_item {
	u16 class_id;
	u16 entity_id;
	u16 attr_mask;
	u8 data[32];
	u8 data_len;
};

struct xpon_omci_ctx {
	struct xpon_device *xpon;
	struct mutex lock;

	bool channel_up;
	bool operational;
	u16 onu_id;
	u16 omcc_gem_port;
	u16 mib_sync;

	/* Last transaction duplicate cache */
	u16 last_tid;
	bool last_valid;
	bool last_faked;
	u8 last_orig_rc;
	u8 last_rsp[XPON_OMCI_PDU_MAX];
	size_t last_rsp_len;

	/* MIB storage: key = (class_id << 16) | entity_id */
	struct xarray mib;
	u32 mib_objects;

	/* Active MIB upload snapshot */
	struct omci_upload_item *upload_items;
	u16 upload_count;

	/* OLT profile & detection */
	u8 profile_effective;
	u32 profile_quirks;
	u8 veip_slot_effective;
	u8 veip_slot_detected;
	struct xpon_omci_olt_g olt_g;

	/* Counters */
	u64 responses;
	u64 duplicates;
	u64 unsupported;
	u64 fake_responses;
};

static inline unsigned long omci_mib_key(u16 class_id, u16 entity_id)
{
	return ((unsigned long)class_id << 16) | entity_id;
}

/* profiles.c */
u32 xpon_omci_profile_quirks(u8 profile);
u8 xpon_omci_profile_veip_slot(u8 profile);
u8 xpon_omci_profile_detect(const struct xpon_omci_olt_g *olt_g);
void xpon_omci_profile_sanitize_olt_g(struct xpon_omci_olt_g *olt_g, u32 quirks);
void xpon_omci_profile_refresh(struct xpon_omci_ctx *ctx);

/* mib.c */
s16 omci_nw_to_dbm_2e3(u32 power_nw);
s16 omci_nw_to_dbuw_2e3(u32 power_nw);
const struct omci_me_class_desc *omci_find_class_profile(u8 profile, u16 class_id);
void omci_mib_init_baseline(struct xpon_omci_ctx *ctx);
void omci_mib_reconcile_profile(struct xpon_omci_ctx *ctx, u8 old_profile,
				u8 new_profile);
void omci_mib_refresh_identity(struct xpon_omci_ctx *ctx);
void omci_mib_sync_ctc_extension(struct xpon_omci_ctx *ctx);
void omci_mib_sync_veip_slot(struct xpon_omci_ctx *ctx);
bool omci_mib_autodetect_veip_slot(struct xpon_omci_ctx *ctx, u8 mt,
				   u16 class_id, u16 entity_id,
				   const u8 *content, size_t content_len);
void omci_mib_clear(struct xpon_omci_ctx *ctx);
struct omci_me_obj *omci_mib_find(struct xpon_omci_ctx *ctx,
				  u16 class_id, u16 entity_id);
struct omci_me_obj *omci_mib_create_obj(struct xpon_omci_ctx *ctx,
					u16 class_id, u16 entity_id);
int omci_mib_write_attr(struct omci_me_obj *obj, u8 attr_idx,
			const void *val, u8 len);
int omci_mib_read_attr(struct omci_me_obj *obj, u8 attr_idx,
		       void *buf, u8 buf_len);
int omci_mib_pack_attrs(struct xpon_omci_ctx *ctx, struct omci_me_obj *obj,
			u16 req_mask, u8 *out, size_t max_len,
			u16 *out_mask, size_t *out_len);
int omci_mib_apply_attrs(struct xpon_omci_ctx *ctx, struct omci_me_obj *obj,
			 u16 mask, const u8 *in, size_t in_len, bool is_create);
int omci_mib_delete_obj(struct xpon_omci_ctx *ctx, u16 class_id, u16 entity_id);
u16 omci_mib_prepare_upload(struct xpon_omci_ctx *ctx);
void omci_mib_apply_provisioning(struct xpon_omci_ctx *ctx,
				 struct omci_me_obj *obj, bool removed);
void omci_mib_replay_provisioning(struct xpon_omci_ctx *ctx);

#endif /* _NET_XPON_OMCI_INTERNAL_H */
