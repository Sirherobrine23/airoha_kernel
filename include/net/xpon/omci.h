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
#define OMCI_MT_SYNC_TIME		24
#define OMCI_MT_REBOOT			25
#define OMCI_MT_GET_NEXT		26
#define OMCI_MT_GET_CURRENT_DATA	28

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

/* Common ITU-T G.988 ME class IDs */
#define OMCI_ME_ONU_DATA		2
#define OMCI_ME_CARDHOLDER		5
#define OMCI_ME_CIRCUIT_PACK		6
#define OMCI_ME_SOFTWARE_IMAGE		7
#define OMCI_ME_PPTP_ETH_UNI		11
#define OMCI_ME_MAC_BRIDGE_SVC		45
#define OMCI_ME_MAC_BRIDGE_PORT		47
#define OMCI_ME_VLAN_TAG_OP_CFG		78
#define OMCI_ME_VLAN_TAG_FILTER		84
#define OMCI_ME_IEEE_8021P_MAPPER	130
#define OMCI_ME_OLT_G			131
#define OMCI_ME_IP_HOST_CFG		134
#define OMCI_ME_EXT_VLAN_TAG_OP		171
#define OMCI_ME_ONU_G			256
#define OMCI_ME_ONU2_G			257
#define OMCI_ME_TCONT			262
#define OMCI_ME_ANI_G			263
#define OMCI_ME_GEM_IWTP		266
#define OMCI_ME_GEM_PORT_CTP		268
#define OMCI_ME_GAL_ETH_PROFILE		272
#define OMCI_ME_PRIORITY_QUEUE		277
#define OMCI_ME_TRAFFIC_SCHEDULER	278
#define OMCI_ME_TRAFFIC_DESCRIPTOR	280
#define OMCI_ME_MCAST_GEM_IWTP		281
#define OMCI_ME_OMCI			287
#define OMCI_ME_VEIP			329

/* Vendor-specific ME class IDs */
#define OMCI_ME_ZTE_EXT_ONU_G		247
#define OMCI_ME_HUAWEI_MGMT		350
#define OMCI_ME_HUAWEI_VOIP_IMG		353
#define OMCI_ME_HUAWEI_QUEUE		370
#define OMCI_ME_HUAWEI_PRODUCT_ID	373
#define OMCI_ME_NOKIA_OPTICAL_SUP	65295
#define OMCI_ME_NOKIA_ONT_GENERIC_V2	65296
#define OMCI_ME_NOKIA_UNI_SUPP_V2	65297
#define OMCI_ME_NOKIA_GEM_PM_PART2	65300
#define OMCI_ME_NOKIA_VLAN_DS_SUPP	65305
#define OMCI_ME_NOKIA_VLAN_US_POLICER	65306
#define OMCI_ME_CTC_EXT_ONU_G		65408
#define OMCI_ME_CTC_OLT_LOCATION	65527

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
