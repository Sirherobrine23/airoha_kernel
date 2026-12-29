/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_XPON_OMCI_H
#define _NET_XPON_OMCI_H

#include <linux/types.h>
#include <uapi/linux/xpon.h>

struct xpon_device;
struct xpon_omci_ctx;

#define XPON_OMCI_BASELINE_DEV_ID	0x0a
#define XPON_OMCI_EXTENDED_DEV_ID	0x0b
#define XPON_OMCI_BASELINE_LEN		48
#define XPON_OMCI_BASELINE_NO_MIC_LEN	44
#define XPON_OMCI_EXT_HDR_LEN		10
#define XPON_OMCI_MIC_LEN		4
#define XPON_OMCI_VEIP_SLOT_DEFAULT	0x0a
#define XPON_OMCI_VEIP_SLOT_MAX		0x7f

static inline bool xpon_omci_veip_slot_valid(u8 slot)
{
	return slot <= XPON_OMCI_VEIP_SLOT_MAX;
}

/*
 * Slots 0x02..0x7f own a dedicated virtual Cardholder + CircuitPack (type 48).
 * Slot 0x00 represents a standalone VEIP (0x0001, G.988 §9.5.5) without a
 * Cardholder, and slot 0x01 shares the integrated GbE slot 0x0101.
 */
static inline bool xpon_omci_veip_slot_has_card(u8 slot)
{
	return slot >= 0x02 && slot <= XPON_OMCI_VEIP_SLOT_MAX;
}

static inline u16 xpon_omci_veip_slot_id(u8 slot)
{
	return 0x0100 | slot;
}

static inline u16 xpon_omci_veip_port_id(u8 slot)
{
	return ((u16)slot << 8) | 0x01;
}

static inline bool xpon_omci_parse_veip_slot(u16 raw, u8 *out)
{
	if (raw == XPON_VEIP_SLOT_AUTO) {
		*out = XPON_VEIP_SLOT_AUTO;
		return true;
	}
	if (raw <= XPON_OMCI_VEIP_SLOT_MAX) {
		*out = raw;
		return true;
	}
	if ((raw & 0xff) == 0x01 && (raw >> 8) <= XPON_OMCI_VEIP_SLOT_MAX) {
		*out = raw >> 8;
		return true;
	}
	if ((raw >> 8) == 0x01 && xpon_omci_veip_slot_has_card(raw & 0xff)) {
		*out = raw & 0xff;
		return true;
	}
	return false;
}

/* Standard ITU-T G.988 message types */
#define OMCI_MT_CREATE			4
#define OMCI_MT_DELETE			6
#define OMCI_MT_SET			8
#define OMCI_MT_GET			9
#define OMCI_MT_GET_ALL_ALARMS		11
#define OMCI_MT_GET_ALL_ALARMS_NEXT	12
#define OMCI_MT_MIB_UPLOAD		13
#define OMCI_MT_MIB_UPLOAD_NEXT		14
#define OMCI_MT_MIB_RESET		15
#define OMCI_MT_ALARM			16
#define OMCI_MT_AVC			17
#define OMCI_MT_TEST			18
#define OMCI_MT_START_SW_DOWNLOAD	19
#define OMCI_MT_DOWNLOAD_SECTION	20
#define OMCI_MT_END_SW_DOWNLOAD		21
#define OMCI_MT_ACTIVATE_IMAGE		22
#define OMCI_MT_COMMIT_IMAGE		23
#define OMCI_MT_SYNC_TIME		24
#define OMCI_MT_REBOOT			25
#define OMCI_MT_GET_NEXT		26
#define OMCI_MT_TEST_RESULT		27
#define OMCI_MT_GET_CURRENT_DATA	28
#define OMCI_MT_SET_TABLE		29

/* ITU-T G.988 Test types and ANI-G optical line supervision result types */
#define OMCI_TEST_TYPE_SELF_TEST	7
#define OMCI_ANI_G_TEST_VOLTAGE		1
#define OMCI_ANI_G_TEST_RX_POWER	3
#define OMCI_ANI_G_TEST_TX_POWER	5
#define OMCI_ANI_G_TEST_BIAS_CURRENT	9
#define OMCI_ANI_G_TEST_TEMPERATURE	12

/* Standard ITU-T G.988 result codes */
#define OMCI_RC_OK			0
#define OMCI_RC_PROC_ERR		1
#define OMCI_RC_NOT_SUPPORTED		2
#define OMCI_RC_PARAM_ERR		3
#define OMCI_RC_UNKNOWN_ME		4
#define OMCI_RC_UNKNOWN_INST		5
#define OMCI_RC_BUSY			6
#define OMCI_RC_INST_EXISTS		7
#define OMCI_RC_ATTR_FAILED		9

/* Standard ITU-T G.988 ME class IDs */
#define OMCI_ME_ONU_DATA		2
#define OMCI_ME_CARDHOLDER		5
#define OMCI_ME_CIRCUIT_PACK		6
#define OMCI_ME_SOFTWARE_IMAGE		7
#define OMCI_ME_PPTP_ETH_UNI		11
#define OMCI_ME_ETH_PMHD		24
#define OMCI_ME_MAC_BRIDGE_SVC		45
#define OMCI_ME_MAC_BRIDGE_CFG		46
#define OMCI_ME_MAC_BRIDGE_PORT		47
#define OMCI_ME_MAC_BRIDGE_PORT_DESIG	48
#define OMCI_ME_MAC_BRIDGE_PORT_FILTER	49
#define OMCI_ME_MAC_BRIDGE_PORT_TABLE	50
#define OMCI_ME_MAC_BRIDGE_PMHD		51
#define OMCI_ME_MAC_BRIDGE_PORT_PMHD	52
#define OMCI_ME_PPTP_POTS_UNI		53
#define OMCI_ME_VOICE_SVC_PROFILE	58
#define OMCI_ME_VLAN_TAG_OP_CFG		78
#define OMCI_ME_MAC_BRIDGE_PORT_PREASS	79
#define OMCI_ME_VLAN_TAG_FILTER		84
#define OMCI_ME_ETH_PMHD_2		89
#define OMCI_ME_IEEE_8021P_MAPPER	130
#define OMCI_ME_OLT_G			131
#define OMCI_ME_ONU_POWER_SHEDDING	133
#define OMCI_ME_IP_HOST_CFG		134
#define OMCI_ME_IP_HOST_PM		135
#define OMCI_ME_TCP_UDP_CFG		136
#define OMCI_ME_NETWORK_ADDR		137
#define OMCI_ME_VOIP_CFG_DATA		138
#define OMCI_ME_VOIP_VOICE_CTP		139
#define OMCI_ME_CALL_CTRL_PMHD		140
#define OMCI_ME_VOIP_LINE_STATUS	141
#define OMCI_ME_VOIP_MEDIA_PROFILE	142
#define OMCI_ME_RTP_PROFILE_DATA	143
#define OMCI_ME_RTP_PMHD		144
#define OMCI_ME_NET_DIAL_PLAN_TBL	145
#define OMCI_ME_VOIP_APP_SVC_PROFILE	146
#define OMCI_ME_AUTH_SEC_METHOD		148
#define OMCI_ME_SIP_AGENT_CFG		150
#define OMCI_ME_SIP_AGENT_PMHD		151
#define OMCI_ME_SIP_CALL_INIT_PMHD	152
#define OMCI_ME_SIP_USER_DATA		153
#define OMCI_ME_MGC_CFG_DATA		155
#define OMCI_ME_LARGE_STRING		157
#define OMCI_ME_ONU_REMOTE_DEBUG	158
#define OMCI_ME_EQUIP_PROT_PROFILE	159
#define OMCI_ME_EQUIP_EXT_PKG		160
#define OMCI_ME_EXT_VLAN_TAG_OP		171
#define OMCI_ME_ONU_G			256
#define OMCI_ME_ONU2_G			257
#define OMCI_ME_TCONT			262
#define OMCI_ME_ANI_G			263
#define OMCI_ME_UNI_G			264
#define OMCI_ME_GEM_IWTP		266
#define OMCI_ME_GEM_PORT_PMHD		267
#define OMCI_ME_GEM_PORT_CTP		268
#define OMCI_ME_GAL_ETH_PROFILE		272
#define OMCI_ME_THRESHOLD_DATA_1	273
#define OMCI_ME_THRESHOLD_DATA_2	274
#define OMCI_ME_GAL_ETH_PMHD		276
#define OMCI_ME_PRIORITY_QUEUE		277
#define OMCI_ME_TRAFFIC_SCHEDULER	278
#define OMCI_ME_PROTECTION_DATA		279
#define OMCI_ME_TRAFFIC_DESCRIPTOR	280
#define OMCI_ME_MCAST_GEM_IWTP		281
#define OMCI_ME_OMCI			287
#define OMCI_ME_MANAGED_ENTITY		288
#define OMCI_ME_ATTRIBUTE		289
#define OMCI_ME_ETH_PMHD_3		296
#define OMCI_ME_PORT_MAPPING_PKG	297
#define OMCI_ME_DOT1_RATE_LIMITER	298
#define OMCI_ME_DOT1AG_MAINT_DOMAIN	299
#define OMCI_ME_DOT1AG_MAINT_ASSOC	300
#define OMCI_ME_OCTET_STRING		307
#define OMCI_ME_GENERAL_BUFFER		308
#define OMCI_ME_MCAST_OPS_PROFILE	309
#define OMCI_ME_MCAST_SUB_CFG_INFO	310
#define OMCI_ME_MCAST_SUB_MONITOR	311
#define OMCI_ME_FEC_PMHD		312
#define OMCI_ME_FILE_XFER_CTRL		318
#define OMCI_ME_ETH_FRAME_DS_PMHD	321
#define OMCI_ME_ETH_FRAME_US_PMHD	322
#define OMCI_ME_VEIP			329
#define OMCI_ME_GENERIC_STATUS		330
#define OMCI_ME_ONU_E			331
#define OMCI_ME_ENH_SECURITY_CTRL	332
#define OMCI_ME_ETH_FRAME_EXT_PM	334
#define OMCI_ME_SNMP_CFG_DATA		335
#define OMCI_ME_ONU_DYN_PWR_MGMT	336
#define OMCI_ME_TR069_MGMT_SERVER	340
#define OMCI_ME_GEM_PORT_CTP_PMHD	341
#define OMCI_ME_TCP_UDP_PMHD		342
#define OMCI_ME_ENERGY_CONSUMP_PMHD	343
#define OMCI_ME_XGPON_TC_PMHD		344
#define OMCI_ME_XGPON_DS_PMHD		345
#define OMCI_ME_XGPON_US_PMHD		346
#define OMCI_ME_IPV6_HOST_CFG		347
#define OMCI_ME_MAC_BRIDGE_ICMPV6	348
#define OMCI_ME_ETH_FRAME_EXT_PM_64	425
#define OMCI_ME_THRESHOLD_DATA_64	426
#define OMCI_ME_TIME_STATUS_MSG		440
#define OMCI_ME_ENH_FEC_PMHD		453
#define OMCI_ME_ENH_TC_PMHD		454

/* Vendor-specific ME class IDs */
#define OMCI_ME_ZTE_EXT_ONU_G		247
#define OMCI_ME_HUAWEI_MGMT		350
#define OMCI_ME_HUAWEI_ETH_PM		351
#define OMCI_ME_HUAWEI_VOIP_IMG		353
#define OMCI_ME_HUAWEI_QUEUE		370
#define OMCI_ME_HUAWEI_PRODUCT_ID	373
#define OMCI_ME_NOKIA_OPTICAL_SUP	65295
#define OMCI_ME_NOKIA_ONT_GENERIC_V2	65296
#define OMCI_ME_NOKIA_UNI_SUPP_V2	65297
#define OMCI_ME_NOKIA_GEM_PM_PART2	65300
#define OMCI_ME_NOKIA_VLAN_DS_SUPP	65305
#define OMCI_ME_NOKIA_VLAN_US_POLICER	65306
#define OMCI_ME_GENEXIS_ETH_PM4		255
#define OMCI_ME_GENEXIS_IP_FILTER	65305
#define OMCI_ME_ADTRAN_ONT_SYSTEM	65300
#define OMCI_ME_ADTRAN_VERIZON_OPENOMCI	65400
#define OMCI_ME_ADTRAN_TWDM_SYSTEM	65401
#define OMCI_ME_ADTRAN_TWDM_CHANNEL	65402
#define OMCI_ME_ADTRAN_WATCHDOG		65403
#define OMCI_ME_CTC_EXT_ONU_G		65408
#define OMCI_ME_CTC_OLT_LOCATION	65527
#define OMCI_ME_CTC_ONU_CAPABILITY	65529
#define OMCI_ME_CTC_LOID_AUTH		65530
#define OMCI_ME_CTC_EXT_MCAST_PROFILE	65531

#define OMCI_OLT_QUIRK_ALLOW_SET_CREATE		BIT(0)
#define OMCI_OLT_QUIRK_FAKE_UNSUPPORTED_OK	BIT(1)
#define OMCI_OLT_QUIRK_IGNORE_UNSUPPORTED_UNI	BIT(2)
#define OMCI_OLT_QUIRK_FULL_UNI_ENTITY_ID	BIT(3)
#define OMCI_OLT_QUIRK_SANITIZE_VERSION		BIT(4)
#define OMCI_OLT_QUIRK_ZTE_VLAN_TAG_MODE	BIT(5)
#define OMCI_OLT_QUIRK_VENDOR_SPECIFIC_MES	BIT(6)
#define OMCI_OLT_QUIRK_DASAN_MCAST_ANI		BIT(7)

struct xpon_omci_olt_g {
	char vendor_id[XPON_VENDOR_ID_LEN + 1];
	char equipment_id[XPON_EQUIP_ID_LEN + 1];
	char version[XPON_VERSION_LEN + 1];
	bool valid;
};

struct xpon_omci_status {
	u8 owner;		/* enum xpon_ctrl_owner_uapi */
	bool channel_up;
	bool operational;
	u16 onu_id;
	u16 omcc_gem_port;
	u16 mib_sync;
	u32 mib_objects;
	u8 profile_configured;
	u8 profile_effective;
	u32 profile_quirks;
	u8 veip_slot_configured;
	u8 veip_slot_effective;
	struct xpon_omci_olt_g olt_g;
	u64 rx_packets;
	u64 rx_bytes;
	u64 rx_dropped;
	u64 tx_packets;
	u64 tx_bytes;
	u64 tx_errors;
	u64 responses;
	u64 duplicates;
	u64 unsupported;
	u64 fake_responses;
};

const char *xpon_omci_profile_name(u8 profile);

#endif /* _NET_XPON_OMCI_H */
