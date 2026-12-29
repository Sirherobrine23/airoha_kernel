// SPDX-License-Identifier: GPL-2.0-only
/*
 * Pluggable OLT profile definitions, auto-detection, and quirk helpers for
 * in-kernel OMCI (matching airoha_all interoperability profiles).
 */

#include <linux/kernel.h>
#include <linux/string.h>

#include "internal.h"

struct omci_olt_profile_desc {
	u8 id;
	const char *name;
	u32 quirks;
	u16 veip_port_id;
};

static const struct omci_olt_profile_desc omci_profiles[] = {
	{
		.id = XPON_OLT_PROFILE_GENERIC,
		.name = "generic",
		.quirks = 0,
	},
	{
		.id = XPON_OLT_PROFILE_AUTO,
		.name = "auto",
		.quirks = 0,
	},
	{
		.id = XPON_OLT_PROFILE_NOKIA_ALCL,
		.name = "nokia-alcl",
		.quirks = OMCI_OLT_QUIRK_SANITIZE_VERSION |
			  OMCI_OLT_QUIRK_VENDOR_SPECIFIC_MES,
	},
	{
		.id = XPON_OLT_PROFILE_DASAN,
		.name = "dasan",
		.quirks = OMCI_OLT_QUIRK_ALLOW_SET_CREATE |
			  OMCI_OLT_QUIRK_FAKE_UNSUPPORTED_OK |
			  OMCI_OLT_QUIRK_IGNORE_UNSUPPORTED_UNI |
			  OMCI_OLT_QUIRK_DASAN_MCAST_ANI,
	},
	{
		.id = XPON_OLT_PROFILE_HUAWEI,
		.name = "huawei",
		.quirks = OMCI_OLT_QUIRK_VENDOR_SPECIFIC_MES,
	},
	{
		.id = XPON_OLT_PROFILE_FIBERHOME,
		.name = "fiberhome",
		.quirks = OMCI_OLT_QUIRK_ALLOW_SET_CREATE |
			  OMCI_OLT_QUIRK_FULL_UNI_ENTITY_ID,
	},
	{
		.id = XPON_OLT_PROFILE_ZTE,
		.name = "zte",
		.quirks = OMCI_OLT_QUIRK_ALLOW_SET_CREATE |
			  OMCI_OLT_QUIRK_ZTE_VLAN_TAG_MODE |
			  OMCI_OLT_QUIRK_VENDOR_SPECIFIC_MES,
	},
	{
		.id = XPON_OLT_PROFILE_ADTRAN,
		.name = "adtran",
		.quirks = OMCI_OLT_QUIRK_VENDOR_SPECIFIC_MES,
	},
	{
		.id = XPON_OLT_PROFILE_BT_PON,
		.name = "bt-pon",
		.quirks = 0,
	},
	{
		.id = XPON_OLT_PROFILE_GENEXIS,
		.name = "genexis",
		.quirks = OMCI_OLT_QUIRK_ALLOW_SET_CREATE |
			  OMCI_OLT_QUIRK_FAKE_UNSUPPORTED_OK |
			  OMCI_OLT_QUIRK_VENDOR_SPECIFIC_MES,
	},
	{
		.id = XPON_OLT_PROFILE_TPLINK,
		.name = "tp-link",
		.quirks = 0,
	},
	{
		.id = XPON_OLT_PROFILE_ZYXEL,
		.name = "zyxel",
		.quirks = 0,
	},
};

const char *xpon_omci_profile_name(u8 profile)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(omci_profiles); i++) {
		if (omci_profiles[i].id == profile)
			return omci_profiles[i].name;
	}
	return "unspecified";
}
EXPORT_SYMBOL_GPL(xpon_omci_profile_name);

u32 xpon_omci_profile_quirks(u8 profile)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(omci_profiles); i++) {
		if (omci_profiles[i].id == profile)
			return omci_profiles[i].quirks;
	}
	return 0;
}

u8 xpon_omci_profile_veip_slot(u8 profile)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(omci_profiles); i++) {
		if (omci_profiles[i].id == profile) {
			u16 port = omci_profiles[i].veip_port_id;

			if (port && (port & 0xff) == 0x01 &&
			    xpon_omci_veip_slot_valid(port >> 8))
				return port >> 8;
			return XPON_OMCI_VEIP_SLOT_DEFAULT;
		}
	}
	return XPON_OMCI_VEIP_SLOT_DEFAULT;
}

static bool omci_field_contains(const char *field, size_t len, const char *tok)
{
	size_t tlen = strlen(tok);
	size_t i;

	if (!tlen || tlen > len)
		return false;
	for (i = 0; i + tlen <= len && field[i]; i++) {
		if (!strncasecmp(field + i, tok, tlen))
			return true;
	}
	return false;
}

u8 xpon_omci_profile_detect(const struct xpon_omci_olt_g *olt_g)
{
	if (!olt_g || !olt_g->valid)
		return XPON_OLT_PROFILE_GENERIC;

	if (!strncasecmp(olt_g->vendor_id, "ALCL", 4) ||
	    !strncasecmp(olt_g->vendor_id, "NOKI", 4) ||
	    !strncasecmp(olt_g->vendor_id, "NOKG", 4) ||
	    !strncasecmp(olt_g->vendor_id, "NOKW", 4))
		return XPON_OLT_PROFILE_NOKIA_ALCL;
	if (!strncasecmp(olt_g->vendor_id, "DSNW", 4) ||
	    !strncasecmp(olt_g->vendor_id, "DASA", 4))
		return XPON_OLT_PROFILE_DASAN;
	if (!strncasecmp(olt_g->vendor_id, "HWTC", 4) ||
	    !strncasecmp(olt_g->vendor_id, "HWTI", 4))
		return XPON_OLT_PROFILE_HUAWEI;
	if (!strncasecmp(olt_g->vendor_id, "FHTT", 4) ||
	    !strncasecmp(olt_g->vendor_id, "FHTC", 4))
		return XPON_OLT_PROFILE_FIBERHOME;
	if (!strncasecmp(olt_g->vendor_id, "ZTEG", 4) ||
	    !strncasecmp(olt_g->vendor_id, "ZTEC", 4))
		return XPON_OLT_PROFILE_ZTE;

	if (!strncasecmp(olt_g->vendor_id, "ADTN", 4))
		return XPON_OLT_PROFILE_ADTRAN;
	if (!strncasecmp(olt_g->vendor_id, "GNXS", 4))
		return XPON_OLT_PROFILE_GENEXIS;
	if (!strncasecmp(olt_g->vendor_id, "TPLG", 4))
		return XPON_OLT_PROFILE_TPLINK;
	if (!strncasecmp(olt_g->vendor_id, "ZYXE", 4) ||
	    !strncasecmp(olt_g->vendor_id, "ZYWN", 4))
		return XPON_OLT_PROFILE_ZYXEL;

	if (olt_g->equipment_id[0]) {
		if (omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "NOKIA") ||
		    omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "ALCATEL"))
			return XPON_OLT_PROFILE_NOKIA_ALCL;
		if (omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "DASAN"))
			return XPON_OLT_PROFILE_DASAN;
		if (omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "HUAWEI"))
			return XPON_OLT_PROFILE_HUAWEI;
		if (omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "FIBERHOME"))
			return XPON_OLT_PROFILE_FIBERHOME;
		if (omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "ZTE"))
			return XPON_OLT_PROFILE_ZTE;
		if (omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "ADTRAN"))
			return XPON_OLT_PROFILE_ADTRAN;
		if (omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "BT-PON") ||
		    omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "BTPON"))
			return XPON_OLT_PROFILE_BT_PON;
		if (omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "GENEXIS"))
			return XPON_OLT_PROFILE_GENEXIS;
		if (omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "TP-LINK") ||
		    omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "TPLINK"))
			return XPON_OLT_PROFILE_TPLINK;
		if (omci_field_contains(olt_g->equipment_id,
					XPON_EQUIP_ID_LEN, "ZYXEL"))
			return XPON_OLT_PROFILE_ZYXEL;
	}

	return XPON_OLT_PROFILE_GENERIC;
}

void xpon_omci_profile_sanitize_olt_g(struct xpon_omci_olt_g *olt_g, u32 quirks)
{
	unsigned int i;

	if (!olt_g || !(quirks & OMCI_OLT_QUIRK_SANITIZE_VERSION))
		return;

	for (i = 0; i < XPON_VERSION_LEN && olt_g->version[i]; i++) {
		if (olt_g->version[i] < ' ' || olt_g->version[i] > '~')
			olt_g->version[i] = ' ';
	}
}

void xpon_omci_profile_refresh(struct xpon_omci_ctx *ctx)
{
	struct xpon_device *xpon = ctx->xpon;
	u8 old_profile = ctx->profile_effective;
	u32 old_quirks = ctx->profile_quirks;
	u8 cfg_prof, force_prof, effective;

	mutex_lock(&xpon->cfg_lock);
	cfg_prof = xpon->cfg.olt_profile;
	force_prof = xpon->cfg.olt_profile_force;
	mutex_unlock(&xpon->cfg_lock);

	if (force_prof && force_prof != XPON_OLT_PROFILE_UNSPEC) {
		effective = force_prof;
	} else if (cfg_prof == XPON_OLT_PROFILE_AUTO ||
		   cfg_prof == XPON_OLT_PROFILE_UNSPEC) {
		effective = xpon_omci_profile_detect(&ctx->olt_g);
	} else {
		effective = cfg_prof;
	}

	if (effective == XPON_OLT_PROFILE_UNSPEC ||
	    effective == XPON_OLT_PROFILE_AUTO)
		effective = XPON_OLT_PROFILE_GENERIC;

	ctx->profile_effective = effective;
	ctx->profile_quirks = xpon_omci_profile_quirks(effective);
	ctx->calix_olt = ctx->olt_g.valid &&
			 (!strncasecmp(ctx->olt_g.vendor_id, "CXNK", 4) ||
			  omci_field_contains(ctx->olt_g.equipment_id,
					      XPON_EQUIP_ID_LEN, "CALIX"));
	if (ctx->calix_olt)
		ctx->profile_quirks |= OMCI_OLT_QUIRK_ALLOW_SET_CREATE |
				       OMCI_OLT_QUIRK_IGNORE_UNSUPPORTED_UNI;
	xpon_omci_profile_sanitize_olt_g(&ctx->olt_g, ctx->profile_quirks);

	if (old_profile != effective)
		omci_mib_reconcile_profile(ctx, old_profile, effective);
	omci_mib_sync_veip_slot(ctx);

	if (old_profile != effective || old_quirks != ctx->profile_quirks) {
		dev_dbg(xpon->parent,
			"xpon%u: OMCI OLT profile: configured=%s effective=%s forced=%s quirks=0x%x olt_vendor=%s\n",
			xpon->id, xpon_omci_profile_name(cfg_prof),
			xpon_omci_profile_name(effective),
			xpon_omci_profile_name(force_prof),
			ctx->profile_quirks,
			ctx->olt_g.valid ? ctx->olt_g.vendor_id : "unknown");
	}
}
