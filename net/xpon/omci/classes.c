// SPDX-License-Identifier: GPL-2.0-only
/*
 * Table-driven ITU-T G.988 and vendor OMCI Managed Entity class descriptors.
 */

#include <linux/kernel.h>

#include "internal.h"

static const struct omci_me_attr_desc attrs_onu_data[] = {
	{ 1, 1, true, true, false },	/* MIB data sync */
};

static const struct omci_me_attr_desc attrs_cardholder[] = {
	{ 1, 1, true, false, false },	/* Actual plug-in unit type */
	{ 2, 1, true, true, false },	/* Expected plug-in unit type */
	{ 3, 1, true, true, false },	/* Expected port count */
	{ 4, 20, true, true, false },	/* Expected equipment ID */
	{ 5, 20, true, false, false },	/* Actual equipment ID */
	{ 6, 1, true, false, false },	/* Protection profile pointer */
	{ 7, 1, true, true, false },	/* Invoke protection switch */
	{ 8, 1, true, true, false },	/* ARC */
	{ 9, 1, true, true, false },	/* ARC interval */
};

static const struct omci_me_attr_desc attrs_circuit_pack[] = {
	{ 1, 1, true, true, true },	/* Type */
	{ 2, 1, true, false, false },	/* Number of ports */
	{ 3, 8, true, false, false },	/* Serial number */
	{ 4, 14, true, false, false },	/* Version */
	{ 5, 4, true, false, false },	/* Vendor ID */
	{ 6, 1, true, true, false },	/* Administrative state */
	{ 7, 1, true, false, false },	/* Operational state */
	{ 8, 1, true, true, false },	/* Bridged or IP ind */
	{ 9, 20, true, false, false },	/* Equipment ID */
	{ 10, 1, true, true, false },	/* Card configuration */
	{ 11, 1, true, false, false },	/* Total T-CONT buffer number */
	{ 12, 1, true, false, false },	/* Total priority queue number */
	{ 13, 1, true, false, false },	/* Total traffic scheduler number */
};

static const struct omci_me_attr_desc attrs_sw_image[] = {
	{ 1, 14, true, false, false },	/* Version */
	{ 2, 1, true, false, false },	/* Is committed */
	{ 3, 1, true, false, false },	/* Is active */
	{ 4, 1, true, false, false },	/* Is valid */
	{ 5, 25, true, false, false },	/* Product code */
	{ 6, 16, true, false, false },	/* Image hash */
};

static const struct omci_me_attr_desc attrs_pptp_eth_uni[] = {
	{ 1, 1, true, true, false },	/* Expected type */
	{ 2, 1, true, false, false },	/* Sensed type */
	{ 3, 1, true, true, false },	/* Auto detection config */
	{ 4, 1, true, true, false },	/* Ethernet loopback config */
	{ 5, 1, true, true, false },	/* Administrative state */
	{ 6, 1, true, false, false },	/* Operational state */
	{ 7, 1, true, false, false },	/* Configuration ind */
	{ 8, 2, true, true, false },	/* Max frame size */
	{ 9, 1, true, true, false },	/* DTE or DCE ind */
	{ 10, 2, true, true, false },	/* Pause time */
	{ 11, 1, true, true, false },	/* Bridged or IP ind */
	{ 12, 1, true, true, false },	/* ARC */
	{ 13, 1, true, true, false },	/* ARC interval */
	{ 14, 1, true, true, false },	/* PPPoE filter */
	{ 15, 1, true, true, false },	/* Power control */
};

static const struct omci_me_attr_desc attrs_mac_bridge_svc[] = {
	{ 1, 1, true, true, true },	/* Spanning tree ind */
	{ 2, 1, true, true, true },	/* Learning ind */
	{ 3, 1, true, true, true },	/* Port bridging ind */
	{ 4, 2, true, true, true },	/* Priority */
	{ 5, 2, true, true, true },	/* Max age */
	{ 6, 2, true, true, true },	/* Hello time */
	{ 7, 2, true, true, true },	/* Forward delay */
	{ 8, 1, true, true, true },	/* Unknown MAC discard */
	{ 9, 1, true, true, true },	/* MAC learning depth */
	{ 10, 4, true, true, true },	/* Dynamic filtering ageing time */
};

static const struct omci_me_attr_desc attrs_mac_bridge_port[] = {
	{ 1, 2, true, true, true },	/* Bridge ID pointer */
	{ 2, 1, true, true, true },	/* Port num */
	{ 3, 1, true, true, true },	/* TP type */
	{ 4, 2, true, true, true },	/* TP pointer */
	{ 5, 2, true, true, true },	/* Port priority */
	{ 6, 2, true, true, true },	/* Port path cost */
	{ 7, 1, true, true, true },	/* Port spanning tree ind */
	{ 8, 1, true, true, true },	/* Deprecated 1 */
	{ 9, 1, true, true, true },	/* Deprecated 2 */
	{ 10, 6, true, false, false },	/* Port MAC address */
	{ 11, 2, true, true, false },	/* Outbound TD pointer */
	{ 12, 2, true, true, false },	/* Inbound TD pointer */
	{ 13, 1, true, true, true },	/* MAC learning depth */
};

static const struct omci_me_attr_desc attrs_vlan_tag_op[] = {
	{ 1, 1, true, true, true },	/* Upstream VLAN tagging op mode */
	{ 2, 2, true, true, true },	/* Upstream VLAN tagging TCI */
	{ 3, 1, true, true, true },	/* Downstream VLAN tagging op mode */
	{ 4, 1, true, true, true },	/* Association type */
	{ 5, 2, true, true, true },	/* Associated ME pointer */
};

static const struct omci_me_attr_desc attrs_vlan_filter[] = {
	{ 1, 24, true, true, true },	/* VLAN filter list (12 * u16) */
	{ 2, 1, true, true, true },	/* Forward operation */
	{ 3, 1, true, true, true },	/* Number of entries */
};

static const struct omci_me_attr_desc attrs_8021p_mapper[] = {
	{ 1, 2, true, true, true },	/* TP pointer */
	{ 2, 2, true, true, true },	/* IWTP pointer P-bit 0 */
	{ 3, 2, true, true, true },	/* IWTP pointer P-bit 1 */
	{ 4, 2, true, true, true },	/* IWTP pointer P-bit 2 */
	{ 5, 2, true, true, true },	/* IWTP pointer P-bit 3 */
	{ 6, 2, true, true, true },	/* IWTP pointer P-bit 4 */
	{ 7, 2, true, true, true },	/* IWTP pointer P-bit 5 */
	{ 8, 2, true, true, true },	/* IWTP pointer P-bit 6 */
	{ 9, 2, true, true, true },	/* IWTP pointer P-bit 7 */
	{ 10, 1, true, true, true },	/* Unmarked frame option */
	{ 11, 24, true, true, false },	/* DSCP to P-bit mapping */
	{ 12, 1, true, true, true },	/* Default P-bit marking */
	{ 13, 1, true, true, true },	/* TP type */
};

static const struct omci_me_attr_desc attrs_olt_g[] = {
	{ 1, 4, true, true, false },	/* OLT vendor ID */
	{ 2, 20, true, true, false },	/* Equipment ID */
	{ 3, 14, true, true, false },	/* Version */
	{ 4, 14, true, true, false },	/* Time of day info */
};

static const struct omci_me_attr_desc attrs_ip_host_cfg[] = {
	{ 1, 1, true, true, false },	/* IP options */
	{ 2, 6, true, false, false },	/* MAC address */
	{ 3, 25, true, true, false },	/* ONU identifier */
	{ 4, 4, true, true, false },	/* IP address */
	{ 5, 4, true, true, false },	/* Mask */
	{ 6, 4, true, true, false },	/* Gateway */
	{ 7, 4, true, true, false },	/* Primary DNS */
	{ 8, 4, true, true, false },	/* Secondary DNS */
	{ 9, 4, true, false, false },	/* Current address */
	{ 10, 4, true, false, false },	/* Current mask */
	{ 11, 4, true, false, false },	/* Current gateway */
	{ 12, 4, true, false, false },	/* Current primary DNS */
	{ 13, 4, true, false, false },	/* Current secondary DNS */
	{ 14, 25, true, false, false },	/* Domain name */
	{ 15, 25, true, false, false },	/* Host name */
	{ 16, 2, true, true, false },	/* Relay agent options */
};

static const struct omci_me_attr_desc attrs_ext_vlan[] = {
	{ 1, 1, true, true, true },	/* Association type */
	{ 2, 2, true, false, false },	/* Received frame VLAN tagging op table max size */
	{ 3, 2, true, true, false },	/* Input TPID */
	{ 4, 2, true, true, false },	/* Output TPID */
	{ 5, 1, true, true, false },	/* Downstream mode */
	{ 6, 16, true, true, false, true }, /* Received frame VLAN tagging op table entry */
	{ 7, 2, true, true, true },	/* Associated ME pointer */
	{ 8, 24, true, true, false },	/* DSCP to P-bit mapping */
};

static const struct omci_me_attr_desc attrs_onu_g[] = {
	{ 1, 4, true, false, false },	/* Vendor ID */
	{ 2, 14, true, false, false },	/* Version */
	{ 3, 8, true, false, false },	/* Serial number */
	{ 4, 1, true, false, false },	/* Traffic management option */
	{ 5, 1, true, false, false },	/* Deprecated */
	{ 6, 1, true, true, false },	/* Battery backup */
	{ 7, 1, true, true, false },	/* Administrative state */
	{ 8, 1, true, false, false },	/* Operational state */
	{ 9, 1, true, true, false },	/* ONU survival time */
	{ 10, 24, true, false, false },	/* Logical ONU ID */
	{ 11, 12, true, false, false },	/* Logical password */
	{ 12, 1, true, true, false },	/* Credentials status */
	{ 13, 2, true, false, false },	/* Extended TC-layer options */
};

static const struct omci_me_attr_desc attrs_onu2_g[] = {
	{ 1, 20, true, false, false },	/* Equipment ID */
	{ 2, 1, true, false, false },	/* OMCC version */
	{ 3, 2, true, false, false },	/* Vendor product code */
	{ 4, 1, true, false, false },	/* Security capability */
	{ 5, 1, true, true, false },	/* Security mode */
	{ 6, 2, true, false, false },	/* Total priority queue number */
	{ 7, 1, true, false, false },	/* Total traffic scheduler number */
	{ 8, 1, true, false, false },	/* Deprecated */
	{ 9, 2, true, false, false },	/* Total GEM port-ID number */
	{ 10, 4, true, true, false },	/* SysUpTime */
	{ 11, 2, true, false, false },	/* Connectivity capability */
	{ 12, 1, true, true, false },	/* Current connectivity mode */
	{ 13, 2, true, false, false },	/* QoS configuration flexibility */
	{ 14, 2, true, true, false },	/* Priority queue scale factor */
};

static const struct omci_me_attr_desc attrs_tcont[] = {
	{ 1, 2, true, true, false },	/* Alloc-ID */
	{ 2, 1, true, false, false },	/* Deprecated */
	{ 3, 1, true, true, false },	/* Policy */
};

static const struct omci_me_attr_desc attrs_ani_g[] = {
	{ 1, 1, true, false, false },	/* SR indication */
	{ 2, 2, true, false, false },	/* Total T-CONT number */
	{ 3, 2, true, true, false },	/* GEM block length */
	{ 4, 1, true, false, false },	/* Piggyback DBA reporting */
	{ 5, 1, true, false, false },	/* Deprecated */
	{ 6, 1, true, true, false },	/* SF threshold */
	{ 7, 1, true, true, false },	/* SD threshold */
	{ 8, 1, true, true, false },	/* ARC */
	{ 9, 1, true, true, false },	/* ARC interval */
	{ 10, 2, true, false, false },	/* Optical signal level (RX, 0.002 dBm) */
	{ 11, 1, true, true, false },	/* Lower optical threshold */
	{ 12, 1, true, true, false },	/* Upper optical threshold */
	{ 13, 1, true, false, false },	/* ONU response time */
	{ 14, 2, true, false, false },	/* Transmit optical level (TX, 0.002 dBm) */
	{ 15, 1, true, true, false },	/* Lower transmit power threshold */
	{ 16, 1, true, true, false },	/* Upper transmit power threshold */
};

static const struct omci_me_attr_desc attrs_gem_iwtp[] = {
	{ 1, 2, true, true, true },	/* GEM port network CTP connectivity ptr */
	{ 2, 1, true, true, true },	/* Interworking option */
	{ 3, 2, true, true, true },	/* Service profile pointer */
	{ 4, 2, true, true, true },	/* Interworking TP pointer */
	{ 5, 1, true, false, false },	/* PPTP counter */
	{ 6, 1, true, false, false },	/* Operational state */
	{ 7, 2, true, true, true },	/* GAL profile pointer */
	{ 8, 1, true, true, false },	/* GAL loopback configuration */
};

static const struct omci_me_attr_desc attrs_gem_ctp[] = {
	{ 1, 2, true, true, true },	/* Port-ID */
	{ 2, 2, true, true, true },	/* T-CONT pointer */
	{ 3, 1, true, true, true },	/* Direction (1=UNI->ANI,2=ANI->UNI,3=bidir) */
	{ 4, 2, true, true, true },	/* Traffic management pointer US */
	{ 5, 2, true, true, true },	/* Traffic descriptor profile ptr US */
	{ 6, 1, true, false, false },	/* UNI counter */
	{ 7, 2, true, true, true },	/* Priority queue pointer DS */
	{ 8, 1, true, false, false },	/* Encryption state */
	{ 9, 2, true, true, true },	/* Traffic descriptor profile ptr DS */
	{ 10, 1, true, true, false },	/* Encryption key ring */
};

static const struct omci_me_attr_desc attrs_gal_eth_profile[] = {
	{ 1, 2, true, true, true },	/* Maximum GEM payload size */
};

static const struct omci_me_attr_desc attrs_traffic_desc[] = {
	{ 1, 4, true, true, true },	/* CIR (bytes/s) */
	{ 2, 4, true, true, true },	/* PIR (bytes/s) */
	{ 3, 4, true, true, true },	/* CBS (bytes) */
	{ 4, 4, true, true, true },	/* PBS (bytes) */
	{ 5, 1, true, true, true },	/* Colour mode */
	{ 6, 1, true, true, true },	/* Ingress colour marking */
	{ 7, 1, true, true, true },	/* Egress colour marking */
	{ 8, 1, true, true, true },	/* Meter type */
};

static const struct omci_me_attr_desc attrs_mcast_gem_iwtp[] = {
	{ 1, 2, true, true, true },	/* GEM port network CTP connectivity ptr */
	{ 2, 1, true, true, true },	/* Interworking option */
	{ 3, 2, true, true, true },	/* Service profile pointer */
	{ 4, 2, true, true, true },	/* Not used 1 */
	{ 5, 1, true, false, false },	/* PPTP counter */
	{ 6, 1, true, false, false },	/* Operational state */
	{ 7, 2, true, true, true },	/* GAL profile pointer */
	{ 8, 1, true, true, true },	/* Not used 2 */
	{ 9, 12, true, true, false, true }, /* IPv4 multicast address table */
	{ 10, 24, true, true, false, true }, /* IPv6 multicast address table */
};

static const struct omci_me_attr_desc attrs_pq[] = {
	{ 1, 1, true, false, false },	/* Queue configuration option */
	{ 2, 2, true, false, false },	/* Max queue size */
	{ 3, 2, true, true, false },	/* Allocated queue size */
	{ 4, 2, true, true, false },	/* Discard-block counter reset interval */
	{ 5, 2, true, true, false },	/* Threshold value for discarded blocks */
	{ 6, 4, true, true, false },	/* Related port */
	{ 7, 2, true, true, false },	/* Traffic scheduler pointer */
	{ 8, 1, true, true, false },	/* Weight */
	{ 9, 2, true, true, false },	/* Back pressure operation */
	{ 10, 4, true, true, false },	/* Back pressure time */
	{ 11, 2, true, true, false },	/* Back pressure occur queue threshold */
	{ 12, 2, true, true, false },	/* Back pressure clear queue threshold */
	{ 13, 8, true, true, false },	/* Packet drop queue thresholds */
	{ 14, 2, true, true, false },	/* Packet drop max_p */
	{ 15, 1, true, true, false },	/* Queue drop w_q */
	{ 16, 1, true, true, false },	/* Drop precedence colour marking */
};

static const struct omci_me_attr_desc attrs_sched[] = {
	{ 1, 2, true, false, false },	/* T-CONT pointer */
	{ 2, 2, true, false, false },	/* Traffic scheduler pointer */
	{ 3, 1, true, true, false },	/* Policy */
	{ 4, 1, true, true, false },	/* Priority/weight */
};

static const struct omci_me_attr_desc attrs_veip[] = {
	{ 1, 1, true, true, false },	/* Administrative state */
	{ 2, 1, true, false, false },	/* Operational state */
	{ 3, 25, true, true, false },	/* Interdomain name */
	{ 4, 2, true, false, false },	/* TCP/UDP pointer */
	{ 5, 2, true, false, false },	/* IANA assigned port */
};

/* Vendor-specific ME layouts (matching airoha_all) */
/*
 * ADTRAN fixed-size wire layouts documented by VOLTHA/OpenOMCI:
 * https://github.com/opencord/voltha/blob/master/voltha/adapters/adtran_onu/omci/omci_entities.py
 * Do not seed optional capabilities or TWDM channels on GPON devices.
 * Classes 65420 and 65422 need table/variable-length attribute support.
 */
static const struct omci_me_attr_desc attrs_adtran_ont_system[] = {
	{ 1, 8, true, true, false },	/* Time of day */
};

static const struct omci_me_attr_desc attrs_adtran_verizon_openomci[] = {
	{ 1, 4, true, false, false },	/* Supported specification */
	{ 2, 2, true, false, false },	/* PON device type */
	{ 3, 4, true, true, false },	/* Selected specification */
};

static const struct omci_me_attr_desc attrs_adtran_twdm_system[] = {
	{ 1, 1, true, false, false },	/* Channel count */
	{ 2, 1, true, true, false },	/* Partition index */
	{ 3, 4, true, true, false },	/* Partition waiver timer */
	{ 4, 4, true, true, false },	/* LODS reinitialization timer */
	{ 5, 4, true, true, false },	/* LODS protection timer */
	{ 6, 4, true, true, false },	/* Downstream tuning timer */
	{ 7, 4, true, true, false },	/* Upstream tuning timer */
	{ 8, 24, true, true, false },	/* Location label 1 */
	{ 9, 24, true, true, false },	/* Location label 2 */
};

static const struct omci_me_attr_desc attrs_adtran_twdm_channel[] = {
	{ 1, 1, true, false, false },	/* Active channel */
	{ 2, 1, true, false, false },	/* Operational channel */
	{ 3, 1, true, false, false },	/* Downstream wavelength */
	{ 4, 1, true, false, false },	/* Upstream wavelength */
};

static const struct omci_me_attr_desc attrs_adtran_watchdog[] = {
	{ 1, 4, true, false, false },	/* Timing drift capability */
	{ 2, 4, true, false, false },	/* Wavelength drift capability */
	{ 3, 4, true, false, false },	/* Optical power capability */
	{ 4, 4, true, false, false },	/* Out-of-channel PSD */
	{ 5, 4, true, false, false },	/* Optical PSD */
};

static const struct omci_me_attr_desc attrs_zte_ext_onu_g[] = {
	{ 1, 2, true, true, false },
	{ 2, 2, true, true, false },
	{ 3, 14, true, false, false },
	{ 4, 25, true, false, false },
};

static const struct omci_me_attr_desc attrs_huawei_350[] = {
	{ 1, 2, true, true, false },
	{ 2, 2, true, true, false },
	{ 3, 2, true, true, false },
	{ 4, 2, true, true, false },
	{ 5, 2, true, true, false },
	{ 6, 2, true, true, false },
	{ 7, 2, true, true, false },
	{ 8, 2, true, true, false },
	{ 9, 2, true, true, false },
	{ 10, 2, true, true, false },
	{ 11, 2, true, true, false },
	{ 12, 2, true, true, false },
	{ 13, 2, true, true, false },
	{ 14, 4, true, true, false },
	{ 15, 6, true, true, false },
	{ 16, 2, true, true, false },
};

static const struct omci_me_attr_desc attrs_huawei_353[] = {
	{ 1, 14, true, false, false },
	{ 2, 1, true, false, false },
	{ 3, 1, true, false, false },
	{ 4, 1, true, false, false },
	{ 5, 4, true, false, false },
};

static const struct omci_me_attr_desc attrs_huawei_370[] = {
	{ 1, 2, true, true, false },
	{ 2, 4, true, true, false },
	{ 3, 4, true, true, false },
};

static const struct omci_me_attr_desc attrs_huawei_373[] = {
	{ 1, 1, true, true, false },
	{ 2, 25, true, true, false },
	{ 3, 25, true, true, false },
	{ 4, 25, true, true, false },
	{ 5, 25, true, true, false },
	{ 6, 25, true, true, false },
	{ 7, 25, true, true, false },
	{ 8, 25, true, true, false },
	{ 9, 25, true, true, false },
	{ 10, 25, true, true, false },
	{ 11, 25, true, true, false },
	{ 12, 25, true, true, false },
	{ 13, 25, true, true, false },
	{ 14, 25, true, true, false },
	{ 15, 25, true, true, false },
	{ 16, 25, true, true, false },
};

static const struct omci_me_attr_desc attrs_nokia_65295[] = {
	{ 1, 1, true, false, false },
	{ 2, 2, true, false, false },
	{ 3, 1, true, false, false },
	{ 4, 2, true, false, false },
	{ 5, 1, true, false, false },
	{ 6, 2, true, false, false },
	{ 7, 1, true, false, false },
	{ 8, 2, true, false, false },
	{ 9, 1, true, false, false },
	{ 10, 2, true, false, false },
};

static const struct omci_me_attr_desc attrs_nokia_65296[] = {
	{ 1, 1, true, true, false },
	{ 2, 1, true, true, false },
	{ 3, 4, true, false, false },
	{ 4, 1, true, true, false },
	{ 5, 1, true, true, false },
	{ 6, 1, true, true, false },
	{ 7, 4, true, false, false },
	{ 8, 1, true, false, false },
	{ 9, 1, true, true, false },
	{ 10, 12, true, false, false },
	{ 11, 4, true, false, false },
	{ 12, 25, true, false, false },
};

static const struct omci_me_attr_desc attrs_nokia_65297[] = {
	{ 1, 1, true, true, false },
	{ 2, 1, true, true, false },
	{ 3, 2, true, true, false },
	{ 4, 1, true, true, false },
	{ 5, 1, true, true, false },
	{ 6, 1, true, true, false },
	{ 7, 1, true, true, false },
};

static const struct omci_me_attr_desc attrs_nokia_65300[] = {
	{ 1, 2, true, true, true },
	{ 2, 4, true, false, false },
	{ 3, 4, true, false, false },
};

static const struct omci_me_attr_desc attrs_nokia_65305[] = {
	{ 1, 1, true, true, true },
	{ 2, 6, true, true, false },
};

static const struct omci_me_attr_desc attrs_nokia_65306[] = {
	{ 1, 19, true, true, true },
};

/* Genexis Ethernet PM history data 4 (ME 255): 2 flags + 10 counters */
static const struct omci_me_attr_desc attrs_genexis_255[] = {
	{ 1, 1, true, false, false },
	{ 2, 2, true, true, true },
	{ 3, 1, true, true, true },
	{ 4, 4, true, false, false },
	{ 5, 4, true, false, false },
	{ 6, 4, true, false, false },
	{ 7, 4, true, false, false },
	{ 8, 4, true, false, false },
	{ 9, 4, true, false, false },
	{ 10, 4, true, false, false },
	{ 11, 4, true, false, false },
	{ 12, 4, true, false, false },
	{ 13, 4, true, false, false },
};

/* Genexis IP flow filter (ME 65305): 7 attributes (15 bytes) */
static const struct omci_me_attr_desc attrs_genexis_65305[] = {
	{ 1, 1, true, true, true },
	{ 2, 1, true, true, true },
	{ 3, 1, true, true, true },
	{ 4, 2, true, true, true },
	{ 5, 2, true, true, true },
	{ 6, 4, true, true, true },
	{ 7, 4, true, true, true },
};

static const struct omci_me_attr_desc attrs_ctc_65408[] = {
	{ 1, 1, true, true, false },
	{ 2, 1, true, true, false },
	{ 3, 2, true, true, false },
};

static const struct omci_me_attr_desc attrs_ctc_65527[] = {
	{ 1, 4, true, true, false },
	{ 2, 25, true, true, false },
	{ 3, 5, true, true, false },
};


/* Additional ITU-T G.988 & vendor ME layouts */

static const struct omci_me_attr_desc attrs_eth_pmhd[] = {
	{ 1, 1, true, false, false },	/* interval end time */
	{ 2, 2, true, true, true },	/* threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* fcs errors */
	{ 4, 4, true, false, false },	/* excessive collision cnt */
	{ 5, 4, true, false, false },	/* late collision cnt */
	{ 6, 4, true, false, false },	/* frames too long */
	{ 7, 4, true, false, false },	/* Buffer overflows on receive */
	{ 8, 4, true, false, false },	/* Buffer overflows on transmit */
	{ 9, 4, true, false, false },	/* single collision frame cnt */
	{ 10, 4, true, false, false },	/* multi collisions frame cnt */
	{ 11, 4, true, false, false },	/* sqe counter */
	{ 12, 4, true, false, false },	/* deferred transmission cnt */
	{ 13, 4, true, false, false },	/* internal mac trans error cnt */
	{ 14, 4, true, false, false },	/* carrier sense error cnt */
	{ 15, 4, true, false, false },	/* alignment error cnt */
	{ 16, 4, true, false, false },	/* internal mac recv error cnt */
};

static const struct omci_me_attr_desc attrs_mac_bridge_cfg[] = {
	{ 1, 6, true, false, false },	/* Bridge MAC address */
	{ 2, 2, true, false, false },	/* Bridge priority */
	{ 3, 8, true, false, false },	/* Designated root */
	{ 4, 4, true, false, false },	/* Root path cost */
	{ 5, 1, true, false, false },	/* Bridge port count */
	{ 6, 2, true, false, false },	/* Root port num */
	{ 7, 2, true, false, false },	/* Hello time */
	{ 8, 2, true, false, false },	/* Forward delay */
};

static const struct omci_me_attr_desc attrs_mac_bridge_port_desig[] = {
	{ 1, 24, true, false, false },	/* bridge root cost port */
	{ 2, 1, true, false, false },	/* Port state */
};

static const struct omci_me_attr_desc attrs_mac_bridge_port_filter[] = {
	{ 1, 8, true, true, false, true }, /* Mac filter table */
};

static const struct omci_me_attr_desc attrs_mac_bridge_port_table[] = {
	{ 1, 4, true, false, false, true }, /* Bridge table */
};

static const struct omci_me_attr_desc attrs_mac_bridge_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* entry discard count */
};

static const struct omci_me_attr_desc attrs_mac_bridge_port_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* Forwarded frame cnt */
	{ 4, 4, true, false, false },	/* Delay exceeded discard cnt */
	{ 5, 4, true, false, false },	/* MTU exceeded discard cnt */
	{ 6, 4, true, false, false },	/* Received frame cnt */
	{ 7, 4, true, false, false },	/* Received and discarded cnt */
};

static const struct omci_me_attr_desc attrs_pptp_pots_uni[] = {
	{ 1, 1, true, true, false },	/* Administrative state */
	{ 2, 2, true, true, false },	/* Interworking TP pointer */
	{ 3, 1, true, true, false },	/* ARC */
	{ 4, 1, true, true, false },	/* ARC interval */
	{ 5, 1, true, true, false },	/* Impedance */
	{ 6, 1, true, true, false },	/* Transmission path */
	{ 7, 1, true, true, false },	/* Rx gain */
	{ 8, 1, true, true, false },	/* Tx gain */
	{ 9, 1, true, false, false },	/* Operational state */
	{ 10, 1, true, false, false },	/* Hook state */
	{ 11, 2, true, true, false },	/* POTS holdover time */
};

static const struct omci_me_attr_desc attrs_voice_svc_profile[] = {
	{ 1, 1, true, true, true },	/* Announcement type */
	{ 2, 2, true, true, true },	/* Jitter target */
	{ 3, 2, true, true, true },	/* Jitter buffer max */
	{ 4, 1, true, true, true },	/* Echo cancel ind */
	{ 5, 2, true, true, true },	/* PSTN protocol variant */
	{ 6, 2, true, true, true },	/* DTMF digit levels */
	{ 7, 2, true, true, true },	/* DTMF digit duration */
	{ 8, 2, true, true, true },	/* Hook flash min time */
	{ 9, 2, true, true, true },	/* Hook flash max time */
	{ 10, 20, true, true, false },	/* Tone pattern table */
	{ 11, 7, true, true, false },	/* Tone event table */
	{ 12, 5, true, true, false },	/* Ringing pattern table */
	{ 13, 7, true, true, false },	/* Ringing event table */
	{ 14, 2, true, true, true },	/* Network specific extensions ptr */
};

static const struct omci_me_attr_desc attrs_mac_bridge_port_preass[] = {
	{ 1, 1, true, true, false },	/* ipv4 multicast filter */
	{ 2, 1, true, true, false },	/* ipv6 multicast filter */
	{ 3, 1, true, true, false },	/* ipv4 broadcast filter */
	{ 4, 1, true, true, false },	/* RARP filter */
	{ 5, 1, true, true, false },	/* IPX filter */
	{ 6, 1, true, true, false },	/* NetBEUI filter */
	{ 7, 1, true, true, false },	/* AppleTalk filter */
	{ 8, 1, true, true, false },	/* Bridge manage info  filter */
	{ 9, 1, true, true, false },	/* ARP filter */
	{ 10, 1, true, true, false },	/* PPPoE broadcast filter */
};

static const struct omci_me_attr_desc attrs_eth_pmhd_2[] = {
	{ 1, 1, true, false, false },	/* interval end time */
	{ 2, 2, true, true, true },	/* threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* pppoe filtered frame cnt */
};

static const struct omci_me_attr_desc attrs_onu_power_shedding[] = {
	{ 1, 2, true, true, false },	/* Restore power timer reset */
	{ 2, 2, true, true, false },	/* Data class shedding */
	{ 4, 2, true, true, false },	/* Voice class shedding */
	{ 5, 2, true, true, false },	/* Video overlay class shedding */
	{ 6, 2, true, true, false },	/* Video return class shedding */
	{ 7, 2, true, true, false },	/* DSL class shedding */
	{ 8, 2, true, true, false },	/* ATM class shedding */
	{ 9, 2, true, true, false },	/* CES class shedding */
	{ 10, 2, true, true, false },	/* Frame class shedding */
	{ 11, 2, true, true, false },	/* Sdh-sonet class shedding */
	{ 12, 1, true, false, false },	/* Shedding status */
};

static const struct omci_me_attr_desc attrs_ip_host_pm[] = {
	{ 1, 1, true, false, false },	/* interval end time */
	{ 2, 2, true, true, true },	/* threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* icmp errors */
	{ 4, 4, true, false, false },	/* dns errors */
	{ 5, 2, true, false, false },	/* dhcp timeouts */
	{ 6, 2, true, false, false },	/* ip addr conflict */
	{ 7, 2, true, false, false },	/* out of memory */
	{ 8, 2, true, false, false },	/* internal error */
};

static const struct omci_me_attr_desc attrs_tcp_udp_cfg[] = {
	{ 1, 2, true, true, true },	/* port id */
	{ 2, 1, true, true, true },	/* protocol */
	{ 3, 1, true, true, true },	/* tos or diffserv field */
	{ 4, 2, true, true, true },	/* ip host pointer */
};

static const struct omci_me_attr_desc attrs_network_addr[] = {
	{ 1, 2, true, true, true },	/* Security pointer */
	{ 2, 2, true, true, true },	/* Address pointer */
};

static const struct omci_me_attr_desc attrs_voip_cfg_data[] = {
	{ 1, 1, true, false, false },	/* Available protocol */
	{ 2, 1, true, true, false },	/* protocol used */
	{ 3, 4, true, false, false },	/* Available voip cfg methods */
	{ 4, 1, true, true, false },	/* voip cfg methods used */
	{ 5, 2, true, true, false },	/* voip cfg addr pointer */
	{ 6, 1, true, false, false },	/* voip cfg state */
	{ 7, 1, false, true, false },	/* retrieve profile */
	{ 8, 25, true, false, false },	/* profile version */
};

static const struct omci_me_attr_desc attrs_voip_voice_ctp[] = {
	{ 1, 2, true, true, true },	/* User protocol pointer */
	{ 2, 2, true, true, true },	/* PPTP pointer */
	{ 3, 2, true, true, true },	/* VoIP media profile pointer */
	{ 4, 1, true, true, true },	/* Signalling code */
};

static const struct omci_me_attr_desc attrs_call_ctrl_pmhd[] = {
	{ 1, 1, true, false, false },	/* interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* Call setup failures */
	{ 4, 4, true, false, false },	/* Call setup timer */
	{ 5, 4, true, false, false },	/* Call terminate failures */
	{ 6, 4, true, false, false },	/* Analog port releases */
	{ 7, 4, true, false, false },	/* Analog port off-hook timer */
};

static const struct omci_me_attr_desc attrs_voip_line_status[] = {
	{ 1, 2, true, false, false },	/* voip codec used */
	{ 2, 1, true, false, false },	/* voip voice server status */
	{ 3, 1, true, false, false },	/* voip port session type */
	{ 4, 2, true, false, false },	/* voip call 1 packet period */
	{ 5, 2, true, false, false },	/* voip call 2 packet period */
	{ 6, 25, true, false, false },	/* voip call 1 dest addr */
	{ 7, 25, true, false, false },	/* voip call 2 dest addr */
};

static const struct omci_me_attr_desc attrs_voip_media_profile[] = {
	{ 1, 1, true, true, true },	/* Fax mode */
	{ 2, 2, true, true, true },	/* Voice serv profile pointer */
	{ 3, 1, true, true, true },	/* Codec select-1st order */
	{ 4, 1, true, true, true },	/* Pkt period select-1st order */
	{ 5, 1, true, true, true },	/* Silence -1st order */
	{ 6, 1, true, true, true },	/* Codec select-2nd order */
	{ 7, 1, true, true, true },	/* Pkt period select-2nd order */
	{ 8, 1, true, true, true },	/* Silence -2nd order */
	{ 9, 1, true, true, true },	/* Codec select-3rd order */
	{ 10, 1, true, true, true },	/* Pkt period select-3rd order */
	{ 11, 1, true, true, true },	/* Silence -3rd order */
	{ 12, 1, true, true, true },	/* Codec select-4th order */
	{ 13, 1, true, true, true },	/* Pkt period select-4th order */
	{ 14, 1, true, true, true },	/* Silence -4th order */
	{ 15, 1, true, true, true },	/* OOB DTMF */
	{ 16, 2, true, true, true },	/* RTP profile pointer */
};

static const struct omci_me_attr_desc attrs_rtp_profile_data[] = {
	{ 1, 2, true, true, true },	/* Local port min */
	{ 2, 2, true, true, true },	/* Local port max */
	{ 3, 1, true, true, true },	/* DSCP mark */
	{ 4, 1, true, true, true },	/* Piggyback events */
	{ 5, 1, true, true, true },	/* Tone events */
	{ 6, 1, true, true, true },	/* DTMF events */
	{ 7, 1, true, true, true },	/* CAS events */
	{ 8, 2, true, true, true },	/* IP host config ptr */
};

static const struct omci_me_attr_desc attrs_rtp_pmhd[] = {
	{ 1, 1, true, false, false },	/* interval end time */
	{ 2, 2, true, true, true },	/* threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* rtp errors */
	{ 4, 4, true, false, false },	/* packet loss */
	{ 5, 4, true, false, false },	/* maximum jitter */
	{ 6, 4, true, false, false },	/* maximum time between RTCP */
	{ 7, 4, true, false, false },	/* buffer underflows */
	{ 8, 4, true, false, false },	/* buffer overflows */
};

static const struct omci_me_attr_desc attrs_net_dial_plan_tbl[] = {
	{ 1, 2, true, false, false },	/* Dial plan number */
	{ 2, 2, true, false, true },	/* Dial plan tbl max size */
	{ 3, 2, true, true, true },	/* Critical dial timeout */
	{ 4, 2, true, true, true },	/* Partial dial timeout */
	{ 5, 1, true, true, true },	/* Dial plan format */
	{ 6, 30, true, true, false },	/* Dial plan tbl */
};

static const struct omci_me_attr_desc attrs_voip_app_svc_profile[] = {
	{ 1, 1, true, true, true },	/* CID features */
	{ 2, 1, true, true, true },	/* Call waiting features */
	{ 3, 2, true, true, true },	/* Call progress or transfer */
	{ 4, 2, true, true, true },	/* Call presentation features */
	{ 5, 1, true, true, true },	/* Direct connect feature */
	{ 6, 2, true, true, true },	/* Direct connect URI ptr */
	{ 7, 2, true, true, true },	/* Bridged line agent URI ptr */
	{ 8, 2, true, true, true },	/* Conference factory URI ptr */
	{ 9, 2, true, true, false },	/* Dial tone feature delay timer */
};

static const struct omci_me_attr_desc attrs_auth_sec_method[] = {
	{ 1, 1, true, true, false },	/* Validation scheme */
	{ 2, 25, true, true, false },	/* Username 1 */
	{ 3, 25, true, true, false },	/* Password */
	{ 4, 25, true, true, false },	/* Realm */
	{ 5, 25, true, true, false },	/* Username 2 */
};

static const struct omci_me_attr_desc attrs_sip_agent_cfg[] = {
	{ 1, 2, true, true, true },	/* Proxy server address pointer */
	{ 2, 2, true, true, true },	/* Outbound proxy address pointer */
	{ 3, 4, true, true, true },	/* Primary SIP DNS */
	{ 4, 4, true, true, true },	/* Secondary SIP DNS */
	{ 5, 2, true, true, false },	/* TCP/UDP pointer */
	{ 6, 4, true, true, false },	/* SIP reg exp time */
	{ 7, 4, true, true, false },	/* SIP rereg head start time */
	{ 8, 2, true, true, true },	/* Host part URI */
	{ 9, 1, true, false, false },	/* SIP status */
	{ 10, 2, true, true, true },	/* SIP registrar */
	{ 11, 4, true, true, true },	/* Softswitch */
	{ 13, 1, true, true, true },	/* SIP option transmit control */
	{ 14, 1, true, true, true },	/* SIP URI format */
	{ 15, 2, true, true, true },	/* Redundant SIP agent pointer */
};

static const struct omci_me_attr_desc attrs_sip_agent_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 ID */
	{ 3, 4, true, false, false },	/* Transactions */
	{ 4, 4, true, false, false },	/* Rx invite reqs */
	{ 5, 4, true, false, false },	/* Rx invite retrans */
	{ 6, 4, true, false, false },	/* Rx non-invite reqs */
	{ 7, 4, true, false, false },	/* Rx non-invite retrans */
	{ 8, 4, true, false, false },	/* Rx response */
	{ 9, 4, true, false, false },	/* Rx response retrans */
	{ 10, 4, true, false, false },	/* Tx invite reqs */
	{ 11, 4, true, false, false },	/* Tx invite retrans */
	{ 12, 4, true, false, false },	/* Tx non-invite reqs */
	{ 13, 4, true, false, false },	/* Tx non-invite retrans */
	{ 14, 4, true, false, false },	/* Tx response */
	{ 15, 4, true, false, false },	/* Tx response retrans */
};

static const struct omci_me_attr_desc attrs_sip_call_init_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 ID */
	{ 3, 4, true, false, false },	/* Failed to connect */
	{ 4, 4, true, false, false },	/* Failed to validate */
	{ 5, 4, true, false, false },	/* Timeouts */
	{ 6, 4, true, false, false },	/* Failure received */
	{ 7, 4, true, false, false },	/* Failed to authenticate */
};

static const struct omci_me_attr_desc attrs_sip_user_data[] = {
	{ 1, 2, true, true, true },	/* SIP agent pointer */
	{ 2, 2, true, true, true },	/* User part AOR */
	{ 3, 25, true, true, false },	/* SIP display name */
	{ 4, 2, true, true, true },	/* Username,password */
	{ 5, 2, true, true, true },	/* voicemail server SIP URI */
	{ 6, 4, true, true, true },	/* voicemail subscri exp time */
	{ 7, 2, true, true, true },	/* network dial plan pointer */
	{ 8, 2, true, true, true },	/* App serv profile pointer */
	{ 9, 2, true, true, true },	/* feature code pointer */
	{ 10, 2, true, true, true },	/* PPTP pointer */
	{ 11, 1, true, true, false },	/* Release timer */
	{ 12, 1, true, true, false },	/* ROH timer */
};

static const struct omci_me_attr_desc attrs_mgc_cfg_data[] = {
	{ 1, 2, true, true, true },	/* Primary MGC */
	{ 2, 2, true, true, true },	/* Secondary MGC */
	{ 3, 2, true, true, true },	/* TCP-UDP pointer */
	{ 4, 1, true, true, true },	/* Version */
	{ 5, 1, true, true, true },	/* Message format */
	{ 6, 2, true, true, false },	/* Max retry time */
	{ 7, 2, true, true, true },	/* Max retry attempts */
	{ 8, 2, true, true, false },	/* service change delay */
	{ 9, 25, true, true, false },	/* Termination ID base */
	{ 10, 4, true, true, true },	/* Softswitch */
};

static const struct omci_me_attr_desc attrs_large_string[] = {
	{ 1, 1, true, true, false },	/* Number of parts */
	{ 2, 25, true, true, false },	/* Part 1 */
	{ 3, 25, true, true, false },	/* Part 2 */
	{ 4, 25, true, true, false },	/* Part 3 */
	{ 5, 25, true, true, false },	/* Part 4 */
	{ 6, 25, true, true, false },	/* Part 5 */
	{ 7, 25, true, true, false },	/* Part 6 */
	{ 8, 25, true, true, false },	/* Part 7 */
	{ 9, 25, true, true, false },	/* Part 8 */
	{ 10, 25, true, true, false },	/* Part 9 */
	{ 11, 25, true, true, false },	/* Part 10 */
	{ 12, 25, true, true, false },	/* Part 11 */
	{ 13, 25, true, true, false },	/* Part 12 */
	{ 14, 25, true, true, false },	/* Part 13 */
	{ 15, 25, true, true, false },	/* Part 14 */
	{ 16, 25, true, true, false },	/* Part 15 */
};

static const struct omci_me_attr_desc attrs_onu_remote_debug[] = {
	{ 1, 1, true, false, false },	/* Command format */
	{ 2, 25, false, true, false },	/* Command */
	{ 3, 4, true, false, false },	/* Reply table */
};

static const struct omci_me_attr_desc attrs_equip_prot_profile[] = {
	{ 1, 1, true, true, true },	/* Protect slot 1 */
	{ 2, 1, true, true, true },	/* Protect slot 2 */
	{ 3, 1, true, true, true },	/* Working slot 1 */
	{ 4, 1, true, true, true },	/* Working slot 2 */
	{ 5, 1, true, true, true },	/* Working slot 3 */
	{ 6, 1, true, true, true },	/* Working slot 4 */
	{ 7, 1, true, true, true },	/* Working slot 5 */
	{ 8, 1, true, true, true },	/* Working slot 6 */
	{ 9, 1, true, true, true },	/* Working slot 7 */
	{ 10, 1, true, true, true },	/* Working slot 8 */
	{ 11, 1, true, true, true },	/* Protect status 1 */
	{ 12, 1, true, true, true },	/* Protect status 2 */
	{ 13, 1, true, true, true },	/* Revertive ind */
	{ 14, 1, true, true, true },	/* Wait to restore time */
};

static const struct omci_me_attr_desc attrs_equip_ext_pkg[] = {
	{ 1, 2, true, true, false },	/* Environmental sense */
	{ 2, 2, true, true, false },	/* Contact closure */
};

static const struct omci_me_attr_desc attrs_uni_g[] = {
	{ 1, 2, true, true, false },	/* Deprecated */
	{ 2, 1, true, true, false },	/* Administrative state */
	{ 3, 1, true, false, false },	/* Management capability */
	{ 4, 2, true, true, false },	/* Non-OMCI manageid */
	{ 5, 2, true, true, false },	/* Relay Agent Options */
};

static const struct omci_me_attr_desc attrs_gem_port_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* Lost packets */
	{ 4, 4, true, false, false },	/* Misinserted packets */
	{ 5, 5, true, false, false },	/* Received packets */
	{ 6, 5, true, false, false },	/* Received blocks */
	{ 7, 5, true, false, false },	/* Transmitted blocks */
	{ 8, 4, true, false, false },	/* Impaired blocks */
};

static const struct omci_me_attr_desc attrs_threshold_data_1[] = {
	{ 1, 4, true, true, true },	/* Threshold value 1 */
	{ 2, 4, true, true, true },	/* Threshold value 2 */
	{ 3, 4, true, true, true },	/* Threshold value 3 */
	{ 4, 4, true, true, true },	/* Threshold value 4 */
	{ 5, 4, true, true, true },	/* Threshold value 5 */
	{ 6, 4, true, true, true },	/* Threshold value 6 */
	{ 7, 4, true, true, true },	/* Threshold value 7 */
};

static const struct omci_me_attr_desc attrs_threshold_data_2[] = {
	{ 1, 4, true, true, true },	/* Threshold value 8 */
	{ 2, 4, true, true, true },	/* Threshold value 9 */
	{ 3, 4, true, true, true },	/* Threshold value 10 */
	{ 4, 4, true, true, true },	/* Threshold value 11 */
	{ 5, 4, true, true, true },	/* Threshold value 12 */
	{ 6, 4, true, true, true },	/* Threshold value 13 */
	{ 7, 4, true, true, true },	/* Threshold value 14 */
};

static const struct omci_me_attr_desc attrs_gal_eth_pmhd[] = {
	{ 1, 1, true, false, false },	/* interval end time */
	{ 2, 2, true, true, true },	/* threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* discarded frames */
};

static const struct omci_me_attr_desc attrs_protection_data[] = {
	{ 1, 2, true, false, false },	/* Working pointer */
	{ 2, 2, true, false, false },	/* Protection pointer */
	{ 3, 1, true, false, false },	/* Protection type */
	{ 4, 1, true, false, false },	/* Revertive ind */
	{ 5, 2, true, true, false },	/* Wait to restore time */
	{ 6, 2, true, true, false },	/* Switching guard time */
};

static const struct omci_me_attr_desc attrs_omci[] = {
	{ 1, 2, true, false, false, true }, /* ME type table */
	{ 2, 1, true, false, false, true }, /* Message type table */
};

static const struct omci_me_attr_desc attrs_managed_entity[] = {
	{ 1, 25, true, false, false },	/* Name */
	{ 2, 4, true, false, false },	/* Attributes table */
	{ 3, 1, true, false, false },	/* Access */
	{ 4, 4, true, false, false },	/* Alarms table */
	{ 5, 4, true, false, false },	/* AVCs table */
	{ 6, 4, true, false, false },	/* Actions */
	{ 7, 4, true, false, false },	/* Instances table */
	{ 8, 1, true, false, false },	/* Support */
};

static const struct omci_me_attr_desc attrs_attribute[] = {
	{ 1, 25, true, false, false },	/* Name */
	{ 2, 4, true, false, false },	/* Size */
	{ 3, 1, true, false, false },	/* Access */
	{ 4, 1, true, false, false },	/* Format */
	{ 5, 4, true, false, false },	/* Lower limit */
	{ 6, 4, true, false, false },	/* Upper limit */
	{ 7, 4, true, false, false },	/* Bit field */
	{ 8, 4, true, false, false },	/* Code points table */
	{ 9, 1, true, false, false },	/* Support */
};

static const struct omci_me_attr_desc attrs_eth_pmhd_3[] = {
	{ 1, 1, true, false, false },	/* interval end time */
	{ 2, 2, true, true, true },	/* threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* drop events */
	{ 4, 4, true, false, false },	/* octets */
	{ 5, 4, true, false, false },	/* packets */
	{ 6, 4, true, false, false },	/* broadcast packets */
	{ 7, 4, true, false, false },	/* multicast packets */
	{ 8, 4, true, false, false },	/* undersize packets */
	{ 9, 4, true, false, false },	/* fragments */
	{ 10, 4, true, false, false },	/* jabbers */
	{ 11, 4, true, false, false },	/* packets 64 octets */
	{ 12, 4, true, false, false },	/* packets 65 to 127 octets */
	{ 13, 4, true, false, false },	/* packets 128 to 255 octets */
	{ 14, 4, true, false, false },	/* packets 256 to 511 octets */
	{ 15, 4, true, false, false },	/* packets 512 to 1023 octets */
	{ 16, 4, true, false, false },	/* packets 1024 to 1518 octets */
};

static const struct omci_me_attr_desc attrs_port_mapping_pkg[] = {
	{ 1, 1, true, false, false },	/* Max ports */
	{ 2, 16, true, false, false },	/* Port list 1 */
	{ 3, 16, true, false, false },	/* Port list 2 */
	{ 4, 16, true, false, false },	/* Port list 3 */
	{ 5, 16, true, false, false },	/* Port list 4 */
	{ 6, 16, true, false, false },	/* Port list 5 */
	{ 7, 16, true, false, false },	/* Port list 6 */
	{ 8, 16, true, false, false },	/* Port list 7 */
	{ 9, 16, true, false, false },	/* Port list 8 */
	{ 10, 4, true, false, false },	/* Combined port table */
};

static const struct omci_me_attr_desc attrs_dot1_rate_limiter[] = {
	{ 1, 2, true, true, true },	/* parent me pointer */
	{ 2, 1, true, true, true },	/* tp type */
	{ 3, 2, true, true, true },	/* us unicast flood rate ptr */
	{ 4, 2, true, true, true },	/* us broadcast rate ptr */
	{ 5, 2, true, true, true },	/* us multicast payload rate ptr */
};

static const struct omci_me_attr_desc attrs_dot1ag_maint_domain[] = {
	{ 1, 1, true, true, true },	/* MD level */
	{ 2, 1, true, true, true },	/* MD name format */
	{ 3, 25, true, true, false },	/* MD name 1 */
	{ 4, 25, true, true, false },	/* MD name 2 */
	{ 5, 1, true, true, true },	/* MHF creation */
	{ 6, 1, true, true, true },	/* sender id permission */
};

static const struct omci_me_attr_desc attrs_dot1ag_maint_assoc[] = {
	{ 1, 2, true, true, true },	/* MD pointer */
	{ 2, 1, true, true, true },	/* short MA name format */
	{ 3, 25, true, true, false },	/* short MA name 1 */
	{ 4, 25, true, true, false },	/* short MA name 2 */
	{ 5, 1, true, true, true },	/* CCM interval */
	{ 6, 24, true, true, false },	/* associated vlans */
	{ 7, 1, true, true, true },	/* MHF creation */
	{ 8, 1, true, true, true },	/* sender id permission */
};

static const struct omci_me_attr_desc attrs_octet_string[] = {
	{ 1, 2, true, true, false },	/* Length */
	{ 2, 25, true, true, false },	/* Part 1 */
	{ 3, 25, true, true, false },	/* Part 2 */
	{ 4, 25, true, true, false },	/* Part 3 */
	{ 5, 25, true, true, false },	/* Part 4 */
	{ 6, 25, true, true, false },	/* Part 5 */
	{ 7, 25, true, true, false },	/* Part 6 */
	{ 8, 25, true, true, false },	/* Part 7 */
	{ 9, 25, true, true, false },	/* Part 8 */
	{ 10, 25, true, true, false },	/* Part 9 */
	{ 11, 25, true, true, false },	/* Part 10 */
	{ 12, 25, true, true, false },	/* Part 11 */
	{ 13, 25, true, true, false },	/* Part 12 */
	{ 14, 25, true, true, false },	/* Part 13 */
	{ 15, 25, true, true, false },	/* Part 14 */
	{ 16, 25, true, true, false },	/* Part 15 */
};

static const struct omci_me_attr_desc attrs_general_buffer[] = {
	{ 1, 4, true, true, true },	/* Maximum size */
	{ 2, 4, true, false, false },	/* Buffer Table */
};

static const struct omci_me_attr_desc attrs_mcast_ops_profile[] = {
	{ 1, 1, true, true, true },	/* IGMP version */
	{ 2, 1, true, true, true },	/* IGMP function */
	{ 3, 1, true, true, true },	/* immediate leave */
	{ 4, 2, true, true, true },	/* Upstream IGMP TCI */
	{ 5, 1, true, true, true },	/* Upsteam IGMP tag control */
	{ 6, 4, true, true, true },	/* Upstream IGMP rate */
	{ 7, 24, true, true, false, true }, /* Dynamic access control table */
	{ 8, 24, true, true, false, true }, /* static access control table */
	{ 9, 10, true, false, false, true }, /* Lost groups list table */
	{ 10, 1, true, true, true },	/* Robustness */
	{ 11, 4, true, true, true },	/* Querier IP address */
	{ 12, 4, true, true, true },	/* Query interval */
	{ 13, 4, true, true, true },	/* Query max response time */
	{ 14, 4, true, true, false },	/* Last member query interval */
	{ 15, 1, true, true, false },	/* Unauthorized join request */
	{ 16, 3, true, true, true },	/* Downstream IGMP and TCI */
};

static const struct omci_me_attr_desc attrs_mcast_sub_cfg_info[] = {
	{ 1, 1, true, true, true },	/* ME type */
	{ 2, 2, true, true, true },	/* operations profile pointer */
	{ 3, 2, true, true, true },	/* Max simultaneous groups */
	{ 4, 4, true, true, true },	/* Max multicast bandwidth */
	{ 5, 1, true, true, true },	/* Bandwidth enforcement */
	{ 6, 20, true, true, false, true }, /* service package table */
	{ 7, 22, true, true, false, true }, /* preview groups table */
};

static const struct omci_me_attr_desc attrs_mcast_sub_monitor[] = {
	{ 1, 1, true, true, true },	/* ME type */
	{ 2, 4, true, false, false },	/* Current multicast bandwidth */
	{ 3, 4, true, false, false },	/* Join messages counter */
	{ 4, 4, true, false, false },	/* Bandwidth exceeded counter */
	{ 5, 24, true, false, false, true }, /* IPv4 active group table */
	{ 6, 58, true, false, false, true }, /* IPv6 active group table */
};

static const struct omci_me_attr_desc attrs_fec_pmhd[] = {
	{ 1, 1, true, false, false },	/* interval end time */
	{ 2, 2, true, true, true },	/* threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* corrected bytes */
	{ 4, 4, true, false, false },	/* corrected code words */
	{ 5, 4, true, false, false },	/* uncorrected code words */
	{ 6, 4, true, false, false },	/* total code words */
	{ 7, 2, true, false, false },	/* fec seconds */
};

static const struct omci_me_attr_desc attrs_file_xfer_ctrl[] = {
	{ 1, 2, true, false, false },	/* Transfer protocols */
	{ 2, 2, true, true, false },	/* File type */
	{ 3, 2, true, true, false },	/* File instance */
	{ 4, 2, true, true, false },	/* Local file name */
	{ 5, 2, true, true, false },	/* Network address */
	{ 6, 1, true, true, false },	/* File transfer trigger */
	{ 7, 1, true, false, false },	/* File transfer status */
	{ 8, 2, true, true, false },	/* GEM IWTP pointer */
	{ 9, 2, true, true, false },	/* VLAN */
	{ 10, 4, true, true, false },	/* File size */
	{ 11, 4, true, false, false },	/* Directory listing */
};

static const struct omci_me_attr_desc attrs_eth_frame_ds_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* Drop events */
	{ 4, 4, true, false, false },	/* Octets */
	{ 5, 4, true, false, false },	/* Packets */
	{ 6, 4, true, false, false },	/* Broadcast packets */
	{ 7, 4, true, false, false },	/* Multicast packets */
	{ 8, 4, true, false, false },	/* CRC errored packets */
	{ 9, 4, true, false, false },	/* Undersize packets */
	{ 10, 4, true, false, false },	/* Oversize packets */
	{ 11, 4, true, false, false },	/* Packets 64 octets */
	{ 12, 4, true, false, false },	/* Packets 65~127 octets */
	{ 13, 4, true, false, false },	/* Packets 128~255 octets */
	{ 14, 4, true, false, false },	/* Packets 256~511 octets */
	{ 15, 4, true, false, false },	/* Packets 512~1023 octets */
	{ 16, 4, true, false, false },	/* Packets 1024~1518 octets */
};

static const struct omci_me_attr_desc attrs_eth_frame_us_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* Drop events */
	{ 4, 4, true, false, false },	/* Octets */
	{ 5, 4, true, false, false },	/* Packets */
	{ 6, 4, true, false, false },	/* Broadcast packets */
	{ 7, 4, true, false, false },	/* Multicast packets */
	{ 8, 4, true, false, false },	/* CRC errored packets */
	{ 9, 4, true, false, false },	/* Undersize packets */
	{ 10, 4, true, false, false },	/* Oversize packets */
	{ 11, 4, true, false, false },	/* Packets 64 octets */
	{ 12, 4, true, false, false },	/* Packets 65~127 octets */
	{ 13, 4, true, false, false },	/* Packets 128~255 octets */
	{ 14, 4, true, false, false },	/* Packets 256~511 octets */
	{ 15, 4, true, false, false },	/* Packets 512~1023 octets */
	{ 16, 4, true, false, false },	/* Packets 1024~1518 octets */
};

static const struct omci_me_attr_desc attrs_generic_status[] = {
	{ 1, 4, true, false, false },	/* Status document */
	{ 2, 4, true, false, false },	/* Configuration document */
	{ 3, 2, true, true, true },	/* AVC report rate */
};

static const struct omci_me_attr_desc attrs_onu_e[] = {
	{ 1, 4, true, false, false },	/* Vendor id */
	{ 2, 14, true, false, false },	/* Version */
	{ 3, 8, true, false, false },	/* Serial number */
};

static const struct omci_me_attr_desc attrs_enh_security_ctrl[] = {
	{ 1, 16, false, true, false },	/* OLT crypto capabilities */
	{ 2, 17, true, true, false },	/* OLT random challenge tb */
	{ 3, 1, true, true, false },	/* OLT challenge status */
	{ 4, 1, true, false, false },	/* ONU selected crypto */
	{ 5, 4, true, false, false },	/* ONU random challenge tb */
	{ 6, 4, true, false, false },	/* ONU authentication result tb */
	{ 7, 17, false, true, false },	/* OLT authentication result tb */
	{ 8, 1, true, true, false },	/* OLT result status */
	{ 9, 1, true, false, false },	/* ONU authentication state */
	{ 10, 16, true, false, false },	/* master session key name */
	{ 11, 18, true, true, false, true }, /* broadcast key table */
	{ 12, 2, true, false, false },	/* effective key length */
};

static const struct omci_me_attr_desc attrs_eth_frame_ext_pm[] = {
	{ 1, 1, true, false, false },	/* interval end time */
	{ 2, 16, true, true, true },	/* control block */
	{ 3, 4, true, false, false },	/* drop events */
	{ 4, 4, true, false, false },	/* octets */
	{ 5, 4, true, false, false },	/* frames */
	{ 6, 4, true, false, false },	/* broadcast frames */
	{ 7, 4, true, false, false },	/* multicast frames */
	{ 8, 4, true, false, false },	/* crc errored frames */
	{ 9, 4, true, false, false },	/* undersize frames */
	{ 10, 4, true, false, false },	/* oversize frames */
	{ 11, 4, true, false, false },	/* frames 64 octets */
	{ 12, 4, true, false, false },	/* frames 65 to 127 octets */
	{ 13, 4, true, false, false },	/* frames 128 to 255 octets */
	{ 14, 4, true, false, false },	/* frames 256 to 511 octets */
	{ 15, 4, true, false, false },	/* frames 512 to 1023 octets */
	{ 16, 4, true, false, false },	/* frames 1024 to 1518 octets */
};

static const struct omci_me_attr_desc attrs_snmp_cfg_data[] = {
	{ 1, 2, true, true, true },	/* SNMP version */
	{ 2, 2, true, true, true },	/* SNMP agent address */
	{ 3, 4, true, true, true },	/* SNMP server address */
	{ 4, 2, true, true, true },	/* SNMP server port */
	{ 5, 2, true, true, true },	/* Security name pointer */
	{ 6, 2, true, true, true },	/* Community for read */
	{ 7, 2, true, true, true },	/* Community for write */
	{ 8, 2, true, true, true },	/* Sys name pointer */
};

static const struct omci_me_attr_desc attrs_onu_dyn_pwr_mgmt[] = {
	{ 1, 1, true, false, false },	/* Power reduction */
	{ 2, 1, true, true, false },	/* Power reduction mode */
	{ 3, 2, true, false, false },	/* Itransinit */
	{ 4, 2, true, false, false },	/* Itxinit */
	{ 5, 4, true, true, false },	/* Max sleep interval */
	{ 6, 4, true, true, false },	/* Min aware interval */
	{ 7, 4, true, true, false },	/* Min active held interval */
};

static const struct omci_me_attr_desc attrs_tr069_mgmt_server[] = {
	{ 1, 1, true, true, false },	/* Administrative */
	{ 2, 2, true, true, false },	/* ACS network address */
	{ 3, 2, true, true, false },	/* Associated tag */
};

static const struct omci_me_attr_desc attrs_gem_port_ctp_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* Transmitted GEM frames */
	{ 4, 4, true, false, false },	/* Received GEM frames */
	{ 5, 8, true, false, false },	/* Received payload bytes */
	{ 6, 8, true, false, false },	/* Transmitted payload bytes */
	{ 7, 8, true, false, false },	/* Encryption key errors */
};

static const struct omci_me_attr_desc attrs_tcp_udp_pmhd[] = {
	{ 1, 1, true, false, false },	/* interval end time */
	{ 2, 2, true, true, true },	/* threshold data 1/2 id */
	{ 3, 2, true, false, false },	/* socket failed */
	{ 4, 2, true, false, false },	/* listen failed */
	{ 5, 2, true, false, false },	/* bind failed */
	{ 6, 2, true, false, false },	/* accept failed */
	{ 7, 2, true, false, false },	/* select failed */
};

static const struct omci_me_attr_desc attrs_energy_consump_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 id */
	{ 3, 4, true, false, false },	/* Doze time */
	{ 4, 4, true, false, false },	/* Cyclic sleep time */
	{ 5, 4, true, false, false },	/* Energy consumed */
};

static const struct omci_me_attr_desc attrs_xgpon_tc_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 ID */
	{ 3, 4, true, false, false },	/* PSBd HEC error count */
	{ 4, 4, true, false, false },	/* XGTC HEC error count */
	{ 5, 4, true, false, false },	/* Unknown profile count */
	{ 6, 4, true, false, false },	/* Transmitted XGEM frames */
	{ 7, 4, true, false, false },	/* Fragment XGEM frames */
	{ 8, 4, true, false, false },	/* XGEM HEC lost words */
	{ 9, 4, true, false, false },	/* XGEM key errors */
	{ 10, 4, true, false, false },	/* XGEM HEC error count */
	{ 11, 8, true, false, false },	/* Tx bytes non-idle XGEM */
	{ 12, 8, true, false, false },	/* Rx bytes non-idle XGEM */
	{ 13, 4, true, false, false },	/* LODS event count */
	{ 14, 4, true, false, false },	/* LODS event restored count */
	{ 15, 4, true, false, false },	/* ONU reactivation by LODS */
};

static const struct omci_me_attr_desc attrs_mac_bridge_icmpv6[] = {
	{ 1, 1, true, true, false },	/* icmpv6 error msg */
	{ 2, 1, true, true, false },	/* icmpv6 informational msg */
	{ 3, 1, true, true, false },	/* router solicitation */
	{ 4, 1, true, true, false },	/* router advertisement */
	{ 5, 1, true, true, false },	/* neighbor solicitation */
	{ 6, 1, true, true, false },	/* neighbor advertisement */
	{ 7, 1, true, true, false },	/* redirect */
	{ 8, 1, true, true, false },	/* multicast listener query */
	{ 9, 1, true, true, false },	/* unknown icmpv6 */
};

static const struct omci_me_attr_desc attrs_huawei_eth_pm[] = {
	{ 1, 1, true, false, false },	/* unknown attribute 1 */
	{ 2, 2, true, true, true },	/* unknown attribute 2 */
	{ 3, 1, true, false, false },	/* unknown attribute 3 */
	{ 4, 1, true, false, false },	/* unknown attribute 4 */
	{ 5, 1, true, false, false },	/* unknown attribute 5 */
	{ 6, 1, true, false, false },	/* unknown attribute 6 */
	{ 7, 1, true, false, false },	/* unknown attribute 7 */
	{ 8, 1, true, false, false },	/* unknown attribute 8 */
	{ 9, 1, true, false, false },	/* unknown attribute 9 */
	{ 10, 1, true, false, false },	/* unknown attribute 10 */
	{ 11, 1, true, false, false },	/* unknown attribute 11 */
	{ 12, 1, true, false, false },	/* unknown attribute 12 */
	{ 13, 1, true, false, false },	/* unknown attribute 13 */
	{ 14, 1, true, false, false },	/* unknown attribute 14 */
	{ 15, 1, true, false, false },	/* unknown attribute 15 */
	{ 16, 1, true, false, false },	/* unknown attribute 16 */
};

static const struct omci_me_attr_desc attrs_eth_frame_ext_pm_64[] = {
	{ 1, 1, true, false, false },	/* interval end time */
	{ 2, 16, true, true, true },	/* control block */
	{ 3, 8, true, false, false },	/* drop events */
	{ 4, 8, true, false, false },	/* octets */
	{ 5, 8, true, false, false },	/* frames */
	{ 6, 8, true, false, false },	/* broadcast frames */
	{ 7, 8, true, false, false },	/* multicast frames */
	{ 8, 8, true, false, false },	/* CRC errored frames */
	{ 9, 8, true, false, false },	/* undersize frames */
	{ 10, 8, true, false, false },	/* oversize frames */
	{ 11, 8, true, false, false },	/* frames 64 octets */
	{ 12, 8, true, false, false },	/* frames 65 to 127 octets */
	{ 13, 8, true, false, false },	/* frames 128 to 255 octets */
	{ 14, 8, true, false, false },	/* frames 256 to 511 octets */
	{ 15, 8, true, false, false },	/* frames 512 to 1023 octets */
	{ 16, 8, true, false, false },	/* frames 1024 to 1518 octets */
};

static const struct omci_me_attr_desc attrs_threshold_data_64[] = {
	{ 1, 8, true, true, true },	/* Threshold value 1 */
	{ 2, 8, true, true, true },	/* Threshold value 2 */
	{ 3, 8, true, true, true },	/* Threshold value 3 */
	{ 4, 8, true, true, true },	/* Threshold value 4 */
	{ 5, 8, true, true, true },	/* Threshold value 5 */
	{ 6, 8, true, true, true },	/* Threshold value 6 */
	{ 7, 8, true, true, true },	/* Threshold value 7 */
	{ 8, 8, true, true, true },	/* Threshold value 8 */
	{ 9, 8, true, true, true },	/* Threshold value 9 */
	{ 10, 8, true, true, true },	/* Threshold value 10 */
	{ 11, 8, true, true, true },	/* Threshold value 11 */
	{ 12, 8, true, true, true },	/* Threshold value 12 */
	{ 13, 8, true, true, true },	/* Threshold value 13 */
	{ 14, 8, true, true, true },	/* Threshold value 14 */
};

static const struct omci_me_attr_desc attrs_time_status_msg[] = {
	{ 1, 1, true, true, false },	/* Domain number */
	{ 2, 1, true, true, false },	/* Flag field */
	{ 3, 2, true, true, false },	/* Current UTC offset */
	{ 4, 1, true, true, false },	/* Priority 1 */
	{ 5, 1, true, true, false },	/* Clock class */
	{ 6, 1, true, true, false },	/* Accuracy */
	{ 7, 2, true, true, false },	/* Offset scaled log variance */
	{ 8, 1, true, true, false },	/* Priority 2 */
	{ 9, 8, true, true, false },	/* Grandmaster ID */
	{ 10, 2, true, true, false },	/* Steps removed */
	{ 11, 1, true, true, false },	/* Time source */
};

static const struct omci_me_attr_desc attrs_enh_fec_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 64-bit ID */
	{ 3, 8, true, false, false },	/* Corrected bytes */
	{ 4, 8, true, false, false },	/* Corrected code words */
	{ 5, 8, true, false, false },	/* Uncorrectable code words */
	{ 6, 8, true, false, false },	/* Total code words */
	{ 7, 2, true, false, false },	/* FEC seconds */
};

static const struct omci_me_attr_desc attrs_enh_tc_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 64-bit ID */
	{ 3, 4, true, false, false },	/* PSBd HEC error count */
	{ 4, 4, true, false, false },	/* XGTC HEC error count */
	{ 5, 4, true, false, false },	/* Unknown profile count */
	{ 6, 8, true, false, false },	/* Transmitted XGEM frames */
	{ 7, 8, true, false, false },	/* Fragment XGEM frames */
	{ 8, 8, true, false, false },	/* XGEM HEC lost words */
	{ 9, 8, true, false, false },	/* XGEM key errors */
	{ 10, 8, true, false, false },	/* XGEM HEC error count */
	{ 11, 8, true, false, false },	/* Tx bytes non-idle XGEM */
	{ 12, 8, true, false, false },	/* Rx bytes non-idle XGEM */
	{ 13, 4, true, false, false },	/* LODS event count */
	{ 14, 4, true, false, false },	/* LODS event restored count */
	{ 15, 4, true, false, false },	/* ONU reactivation by LODS */
};

static const struct omci_me_attr_desc attrs_ctc_onu_cap[] = {
	{ 1, 4, true, false, false },	/* Operator ID */
	{ 2, 1, true, false, false },	/* CTC Spec Version */
	{ 3, 1, true, false, false },	/* ONU type */
	{ 4, 1, true, false, false },	/* ONU Tx power supply control */
};

static const struct omci_me_attr_desc attrs_ctc_loid_auth[] = {
	{ 1, 4, true, false, false },	/* Operator ID */
	{ 2, 24, true, false, false },	/* LOID */
	{ 3, 12, true, false, false },	/* Password */
	{ 4, 1, true, true, false },	/* Authentication status */
};

static const struct omci_me_attr_desc attrs_ctc_ext_mcast[] = {
	{ 1, 1, true, true, true },	/* IGMP Version */
	{ 2, 1, true, true, true },	/* IGMP function */
	{ 3, 1, true, true, true },	/* Immediate leave */
	{ 4, 2, true, true, true },	/* Upstream IGMP TCI */
	{ 5, 1, true, true, true },	/* Upstream IGMP tag control */
	{ 6, 4, true, true, true },	/* Upstream IGMP rate */
	{ 7, 30, true, true, false, true }, /* Dynamic ACL table */
	{ 8, 30, true, true, false, true }, /* Static ACL table */
	{ 9, 16, true, false, false, true }, /* Lost groups list table */
	{ 10, 1, true, true, true },	/* Robustness */
	{ 11, 16, true, true, false },	/* Querier IP address */
	{ 12, 4, true, true, true },	/* Querier interval */
	{ 13, 4, true, true, true },	/* Querier max response time */
	{ 14, 4, true, true, false },	/* Last member query interval */
	{ 15, 1, true, true, false },	/* Unauthorized join request */
	{ 16, 3, true, true, true },	/* Downstream IGMP TCI */
};

static const struct omci_me_attr_desc attrs_xgpon_ds_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 ID */
	{ 3, 4, true, false, false },	/* PLOAM MIC error count */
	{ 4, 4, true, false, false },	/* Downstream PLOAM messages count */
	{ 5, 4, true, false, false },	/* Profile message received */
	{ 6, 4, true, false, false },	/* Ranging time message received */
	{ 7, 4, true, false, false },	/* Deactivate ONU-ID message received */
	{ 8, 4, true, false, false },	/* Disable SN message received */
	{ 9, 4, true, false, false },	/* Request registration message received */
	{ 10, 4, true, false, false },	/* Assign alloc-ID message received */
	{ 11, 4, true, false, false },	/* Key control message received */
	{ 12, 4, true, false, false },	/* Sleep allow message received */
	{ 13, 4, true, false, false },	/* Baseline OMCI messages received */
	{ 14, 4, true, false, false },	/* Extended OMCI messages received */
	{ 15, 4, true, false, false },	/* Assign ONU-ID message received */
	{ 16, 4, true, false, false },	/* OMCI MIC error count */
};

static const struct omci_me_attr_desc attrs_xgpon_us_pmhd[] = {
	{ 1, 1, true, false, false },	/* Interval end time */
	{ 2, 2, true, true, true },	/* Threshold data 1/2 ID */
	{ 3, 4, true, false, false },	/* Upstream PLOAM messages count */
	{ 4, 4, true, false, false },	/* Serial number ONU message count */
	{ 5, 4, true, false, false },	/* Registration message count */
	{ 6, 4, true, false, false },	/* Key report message count */
	{ 7, 4, true, false, false },	/* Acknowledge message count */
	{ 8, 4, true, false, false },	/* Sleep request message count */
};

static const struct omci_me_attr_desc attrs_ipv6_host_cfg[] = {
	{ 1, 1, true, true, false },	/* IP options */
	{ 2, 6, true, false, false },	/* MAC address */
	{ 3, 25, true, true, false },	/* ONU identifier */
	{ 4, 16, true, false, false },	/* IPv6 link local address */
	{ 5, 16, true, true, false },	/* IPv6 address */
	{ 6, 16, true, true, false },	/* Default router */
	{ 7, 16, true, true, false },	/* Primary DNS */
	{ 8, 16, true, true, false },	/* Secondary DNS */
	{ 9, 24, true, false, false, true }, /* Current address table */
	{ 10, 16, true, false, false, true }, /* Current default router table */
	{ 11, 16, true, false, false, true }, /* Current DNS table */
	{ 12, 14, true, false, false },	/* DUID */
	{ 13, 17, true, true, false, true }, /* On-link prefix */
	{ 14, 17, true, false, false, true }, /* Current on-link prefix table */
	{ 15, 2, true, true, false },	/* Relay agent options */
};

static const struct omci_me_class_desc omci_classes[] = {
	{ OMCI_ME_ONU_DATA, "ONU-Data", 0,
	  OMCI_ME_F_NO_FAKE,
	  ARRAY_SIZE(attrs_onu_data), attrs_onu_data },
	{ OMCI_ME_CARDHOLDER, "Cardholder", 0,
	  0,
	  ARRAY_SIZE(attrs_cardholder), attrs_cardholder },
	{ OMCI_ME_CIRCUIT_PACK, "CircuitPack", 0,
	  0,
	  ARRAY_SIZE(attrs_circuit_pack), attrs_circuit_pack },
	{ OMCI_ME_SOFTWARE_IMAGE, "SoftwareImage", 0,
	  0,
	  ARRAY_SIZE(attrs_sw_image), attrs_sw_image },
	{ OMCI_ME_PPTP_ETH_UNI, "PPTP-Eth-UNI", 0,
	  OMCI_ME_F_DATAPATH,
	  ARRAY_SIZE(attrs_pptp_eth_uni), attrs_pptp_eth_uni },
	{ OMCI_ME_ETH_PMHD, "Eth-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_eth_pmhd), attrs_eth_pmhd },
	{ OMCI_ME_MAC_BRIDGE_SVC, "MAC-Bridge-Svc", 0,
	  OMCI_ME_F_DATAPATH,
	  ARRAY_SIZE(attrs_mac_bridge_svc), attrs_mac_bridge_svc },
	{ OMCI_ME_MAC_BRIDGE_CFG, "MAC-Bridge-Cfg", 0,
	  0,
	  ARRAY_SIZE(attrs_mac_bridge_cfg), attrs_mac_bridge_cfg },
	{ OMCI_ME_MAC_BRIDGE_PORT, "MAC-Bridge-Port", 0,
	  OMCI_ME_F_DATAPATH,
	  ARRAY_SIZE(attrs_mac_bridge_port), attrs_mac_bridge_port },
	{ OMCI_ME_MAC_BRIDGE_PORT_DESIG, "MAC-Bridge-Port-Desig", 0,
	  0,
	  ARRAY_SIZE(attrs_mac_bridge_port_desig), attrs_mac_bridge_port_desig },
	{ OMCI_ME_MAC_BRIDGE_PORT_FILTER, "MAC-Bridge-Port-Filter", 0,
	  0,
	  ARRAY_SIZE(attrs_mac_bridge_port_filter), attrs_mac_bridge_port_filter },
	{ OMCI_ME_MAC_BRIDGE_PORT_TABLE, "MAC-Bridge-Port-Table", 0,
	  0,
	  ARRAY_SIZE(attrs_mac_bridge_port_table), attrs_mac_bridge_port_table },
	{ OMCI_ME_MAC_BRIDGE_PMHD, "MAC-Bridge-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_mac_bridge_pmhd), attrs_mac_bridge_pmhd },
	{ OMCI_ME_MAC_BRIDGE_PORT_PMHD, "MAC-Bridge-Port-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_mac_bridge_port_pmhd), attrs_mac_bridge_port_pmhd },
	{ OMCI_ME_PPTP_POTS_UNI, "PPTP-POTS-UNI", 0,
	  0,
	  ARRAY_SIZE(attrs_pptp_pots_uni), attrs_pptp_pots_uni },
	{ OMCI_ME_VOICE_SVC_PROFILE, "Voice-Svc-Profile", 0,
	  0,
	  ARRAY_SIZE(attrs_voice_svc_profile), attrs_voice_svc_profile },
	{ OMCI_ME_VLAN_TAG_OP_CFG, "VLAN-Tag-Op", 0,
	  OMCI_ME_F_DATAPATH,
	  ARRAY_SIZE(attrs_vlan_tag_op), attrs_vlan_tag_op },
	{ OMCI_ME_MAC_BRIDGE_PORT_PREASS, "MAC-Bridge-Port-Preass", 0,
	  0,
	  ARRAY_SIZE(attrs_mac_bridge_port_preass), attrs_mac_bridge_port_preass },
	{ OMCI_ME_VLAN_TAG_FILTER, "VLAN-Tag-Filter", 0,
	  OMCI_ME_F_DATAPATH,
	  ARRAY_SIZE(attrs_vlan_filter), attrs_vlan_filter },
	{ OMCI_ME_ETH_PMHD_2, "Eth-PMHD-2", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_eth_pmhd_2), attrs_eth_pmhd_2 },
	{ OMCI_ME_IEEE_8021P_MAPPER, "802.1p-Mapper", 0,
	  OMCI_ME_F_DATAPATH,
	  ARRAY_SIZE(attrs_8021p_mapper), attrs_8021p_mapper },
	{ OMCI_ME_OLT_G, "OLT-G", 0,
	  OMCI_ME_F_NO_FAKE,
	  ARRAY_SIZE(attrs_olt_g), attrs_olt_g },
	{ OMCI_ME_ONU_POWER_SHEDDING, "ONU-Power-Shedding", 0,
	  0,
	  ARRAY_SIZE(attrs_onu_power_shedding), attrs_onu_power_shedding },
	{ OMCI_ME_IP_HOST_CFG, "IP-Host-Config", 0,
	  0,
	  ARRAY_SIZE(attrs_ip_host_cfg), attrs_ip_host_cfg },
	{ OMCI_ME_IP_HOST_PM, "IP-Host-PM", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_ip_host_pm), attrs_ip_host_pm },
	{ OMCI_ME_TCP_UDP_CFG, "TCP-UDP-Cfg", 0,
	  0,
	  ARRAY_SIZE(attrs_tcp_udp_cfg), attrs_tcp_udp_cfg },
	{ OMCI_ME_NETWORK_ADDR, "Network-Address", 0,
	  0,
	  ARRAY_SIZE(attrs_network_addr), attrs_network_addr },
	{ OMCI_ME_VOIP_CFG_DATA, "VoIP-Cfg-Data", 0,
	  0,
	  ARRAY_SIZE(attrs_voip_cfg_data), attrs_voip_cfg_data },
	{ OMCI_ME_VOIP_VOICE_CTP, "VoIP-Voice-CTP", 0,
	  0,
	  ARRAY_SIZE(attrs_voip_voice_ctp), attrs_voip_voice_ctp },
	{ OMCI_ME_CALL_CTRL_PMHD, "Call-Ctrl-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_call_ctrl_pmhd), attrs_call_ctrl_pmhd },
	{ OMCI_ME_VOIP_LINE_STATUS, "VoIP-Line-Status", 0,
	  0,
	  ARRAY_SIZE(attrs_voip_line_status), attrs_voip_line_status },
	{ OMCI_ME_VOIP_MEDIA_PROFILE, "VoIP-Media-Profile", 0,
	  0,
	  ARRAY_SIZE(attrs_voip_media_profile), attrs_voip_media_profile },
	{ OMCI_ME_RTP_PROFILE_DATA, "RTP-Profile-Data", 0,
	  0,
	  ARRAY_SIZE(attrs_rtp_profile_data), attrs_rtp_profile_data },
	{ OMCI_ME_RTP_PMHD, "RTP-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_rtp_pmhd), attrs_rtp_pmhd },
	{ OMCI_ME_NET_DIAL_PLAN_TBL, "Net-Dial-Plan-Tbl", 0,
	  0,
	  ARRAY_SIZE(attrs_net_dial_plan_tbl), attrs_net_dial_plan_tbl },
	{ OMCI_ME_VOIP_APP_SVC_PROFILE, "VoIP-App-Svc-Profile", 0,
	  0,
	  ARRAY_SIZE(attrs_voip_app_svc_profile), attrs_voip_app_svc_profile },
	{ OMCI_ME_AUTH_SEC_METHOD, "Auth-Sec-Method", 0,
	  0,
	  ARRAY_SIZE(attrs_auth_sec_method), attrs_auth_sec_method },
	{ OMCI_ME_SIP_AGENT_CFG, "SIP-Agent-Cfg", 0,
	  0,
	  ARRAY_SIZE(attrs_sip_agent_cfg), attrs_sip_agent_cfg },
	{ OMCI_ME_SIP_AGENT_PMHD, "SIP-Agent-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_sip_agent_pmhd), attrs_sip_agent_pmhd },
	{ OMCI_ME_SIP_CALL_INIT_PMHD, "SIP-Call-Init-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_sip_call_init_pmhd), attrs_sip_call_init_pmhd },
	{ OMCI_ME_SIP_USER_DATA, "SIP-User-Data", 0,
	  0,
	  ARRAY_SIZE(attrs_sip_user_data), attrs_sip_user_data },
	{ OMCI_ME_MGC_CFG_DATA, "MGC-Cfg-Data", 0,
	  0,
	  ARRAY_SIZE(attrs_mgc_cfg_data), attrs_mgc_cfg_data },
	{ OMCI_ME_LARGE_STRING, "Large-String", 0,
	  0,
	  ARRAY_SIZE(attrs_large_string), attrs_large_string },
	{ OMCI_ME_ONU_REMOTE_DEBUG, "ONU-Remote-Debug", 0,
	  0,
	  ARRAY_SIZE(attrs_onu_remote_debug), attrs_onu_remote_debug },
	{ OMCI_ME_EQUIP_PROT_PROFILE, "Equip-Prot-Profile", 0,
	  0,
	  ARRAY_SIZE(attrs_equip_prot_profile), attrs_equip_prot_profile },
	{ OMCI_ME_EQUIP_EXT_PKG, "Equip-Ext-Pkg", 0,
	  0,
	  ARRAY_SIZE(attrs_equip_ext_pkg), attrs_equip_ext_pkg },
	{ OMCI_ME_EXT_VLAN_TAG_OP, "Ext-VLAN-Tag-Op", 0,
	  OMCI_ME_F_DATAPATH,
	  ARRAY_SIZE(attrs_ext_vlan), attrs_ext_vlan },
	{ OMCI_ME_ZTE_EXT_ONU_G, "ZTE-Ext-ONU-G", OMCI_PROFILE_BIT(XPON_OLT_PROFILE_ZTE),
	  OMCI_ME_F_VENDOR | OMCI_ME_F_NO_FAKE,
	  ARRAY_SIZE(attrs_zte_ext_onu_g), attrs_zte_ext_onu_g },
	{ OMCI_ME_ONU_G, "ONU-G", 0,
	  OMCI_ME_F_NO_FAKE,
	  ARRAY_SIZE(attrs_onu_g), attrs_onu_g },
	{ OMCI_ME_ONU2_G, "ONU2-G", 0,
	  OMCI_ME_F_NO_FAKE,
	  ARRAY_SIZE(attrs_onu2_g), attrs_onu2_g },
	{ OMCI_ME_TCONT, "T-CONT", 0,
	  OMCI_ME_F_DATAPATH,
	  ARRAY_SIZE(attrs_tcont), attrs_tcont },
	{ OMCI_ME_ANI_G, "ANI-G", 0,
	  OMCI_ME_F_NO_FAKE,
	  ARRAY_SIZE(attrs_ani_g), attrs_ani_g },
	{ OMCI_ME_UNI_G, "UNI-G", 0,
	  0,
	  ARRAY_SIZE(attrs_uni_g), attrs_uni_g },
	{ OMCI_ME_GEM_IWTP, "GEM-IWTP", 0,
	  OMCI_ME_F_DATAPATH,
	  ARRAY_SIZE(attrs_gem_iwtp), attrs_gem_iwtp },
	{ OMCI_ME_GEM_PORT_PMHD, "GEM-Port-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_gem_port_pmhd), attrs_gem_port_pmhd },
	{ OMCI_ME_GEM_PORT_CTP, "GEM-Port-CTP", 0,
	  OMCI_ME_F_DATAPATH,
	  ARRAY_SIZE(attrs_gem_ctp), attrs_gem_ctp },
	{ OMCI_ME_GAL_ETH_PROFILE, "GAL-Eth-Profile", 0,
	  0,
	  ARRAY_SIZE(attrs_gal_eth_profile), attrs_gal_eth_profile },
	{ OMCI_ME_THRESHOLD_DATA_1, "Threshold-Data-1", 0,
	  0,
	  ARRAY_SIZE(attrs_threshold_data_1), attrs_threshold_data_1 },
	{ OMCI_ME_THRESHOLD_DATA_2, "Threshold-Data-2", 0,
	  0,
	  ARRAY_SIZE(attrs_threshold_data_2), attrs_threshold_data_2 },
	{ OMCI_ME_GAL_ETH_PMHD, "GAL-Eth-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_gal_eth_pmhd), attrs_gal_eth_pmhd },
	{ OMCI_ME_PRIORITY_QUEUE, "Priority-Queue", 0,
	  0,
	  ARRAY_SIZE(attrs_pq), attrs_pq },
	{ OMCI_ME_TRAFFIC_SCHEDULER, "Traffic-Scheduler", 0,
	  0,
	  ARRAY_SIZE(attrs_sched), attrs_sched },
	{ OMCI_ME_PROTECTION_DATA, "Protection-Data", 0,
	  0,
	  ARRAY_SIZE(attrs_protection_data), attrs_protection_data },
	{ OMCI_ME_TRAFFIC_DESCRIPTOR, "Traffic-Descriptor", 0,
	  0,
	  ARRAY_SIZE(attrs_traffic_desc), attrs_traffic_desc },
	{ OMCI_ME_MCAST_GEM_IWTP, "MCast-GEM-IWTP", 0,
	  OMCI_ME_F_DATAPATH,
	  ARRAY_SIZE(attrs_mcast_gem_iwtp), attrs_mcast_gem_iwtp },
	{ OMCI_ME_OMCI, "OMCI", 0,
	  OMCI_ME_F_NO_UPLOAD,
	  ARRAY_SIZE(attrs_omci), attrs_omci },
	{ OMCI_ME_MANAGED_ENTITY, "Managed-Entity", 0,
	  OMCI_ME_F_NO_UPLOAD,
	  ARRAY_SIZE(attrs_managed_entity), attrs_managed_entity },
	{ OMCI_ME_ATTRIBUTE, "Attribute", 0,
	  OMCI_ME_F_NO_UPLOAD,
	  ARRAY_SIZE(attrs_attribute), attrs_attribute },
	{ OMCI_ME_ETH_PMHD_3, "Eth-PMHD-3", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_eth_pmhd_3), attrs_eth_pmhd_3 },
	{ OMCI_ME_PORT_MAPPING_PKG, "Port-Mapping-Pkg", 0,
	  0,
	  ARRAY_SIZE(attrs_port_mapping_pkg), attrs_port_mapping_pkg },
	{ OMCI_ME_DOT1_RATE_LIMITER, "Dot1-Rate-Limiter", 0,
	  0,
	  ARRAY_SIZE(attrs_dot1_rate_limiter), attrs_dot1_rate_limiter },
	{ OMCI_ME_DOT1AG_MAINT_DOMAIN, "Dot1ag-Maint-Domain", 0,
	  0,
	  ARRAY_SIZE(attrs_dot1ag_maint_domain), attrs_dot1ag_maint_domain },
	{ OMCI_ME_DOT1AG_MAINT_ASSOC, "Dot1ag-Maint-Assoc", 0,
	  0,
	  ARRAY_SIZE(attrs_dot1ag_maint_assoc), attrs_dot1ag_maint_assoc },
	{ OMCI_ME_OCTET_STRING, "Octet-String", 0,
	  0,
	  ARRAY_SIZE(attrs_octet_string), attrs_octet_string },
	{ OMCI_ME_GENERAL_BUFFER, "General-Buffer", 0,
	  0,
	  ARRAY_SIZE(attrs_general_buffer), attrs_general_buffer },
	{ OMCI_ME_MCAST_OPS_PROFILE, "MCast-Ops-Profile", 0,
	  0,
	  ARRAY_SIZE(attrs_mcast_ops_profile), attrs_mcast_ops_profile },
	{ OMCI_ME_MCAST_SUB_CFG_INFO, "MCast-Sub-Cfg", 0,
	  0,
	  ARRAY_SIZE(attrs_mcast_sub_cfg_info), attrs_mcast_sub_cfg_info },
	{ OMCI_ME_MCAST_SUB_MONITOR, "MCast-Sub-Monitor", 0,
	  0,
	  ARRAY_SIZE(attrs_mcast_sub_monitor), attrs_mcast_sub_monitor },
	{ OMCI_ME_FEC_PMHD, "FEC-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_fec_pmhd), attrs_fec_pmhd },
	{ OMCI_ME_FILE_XFER_CTRL, "File-Xfer-Ctrl", 0,
	  0,
	  ARRAY_SIZE(attrs_file_xfer_ctrl), attrs_file_xfer_ctrl },
	{ OMCI_ME_ETH_FRAME_DS_PMHD, "Eth-Frame-DS-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_eth_frame_ds_pmhd), attrs_eth_frame_ds_pmhd },
	{ OMCI_ME_ETH_FRAME_US_PMHD, "Eth-Frame-US-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_eth_frame_us_pmhd), attrs_eth_frame_us_pmhd },
	{ OMCI_ME_VEIP, "VEIP", 0,
	  OMCI_ME_F_DATAPATH,
	  ARRAY_SIZE(attrs_veip), attrs_veip },
	{ OMCI_ME_GENERIC_STATUS, "Generic-Status", 0,
	  0,
	  ARRAY_SIZE(attrs_generic_status), attrs_generic_status },
	{ OMCI_ME_ONU_E, "ONU-E", 0,
	  0,
	  ARRAY_SIZE(attrs_onu_e), attrs_onu_e },
	{ OMCI_ME_ENH_SECURITY_CTRL, "Enh-Security-Ctrl", 0,
	  0,
	  ARRAY_SIZE(attrs_enh_security_ctrl), attrs_enh_security_ctrl },
	{ OMCI_ME_ETH_FRAME_EXT_PM, "Eth-Frame-Ext-PM", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_eth_frame_ext_pm), attrs_eth_frame_ext_pm },
	{ OMCI_ME_SNMP_CFG_DATA, "SNMP-Cfg-Data", 0,
	  0,
	  ARRAY_SIZE(attrs_snmp_cfg_data), attrs_snmp_cfg_data },
	{ OMCI_ME_ONU_DYN_PWR_MGMT, "ONU-Dyn-Pwr-Mgmt", 0,
	  0,
	  ARRAY_SIZE(attrs_onu_dyn_pwr_mgmt), attrs_onu_dyn_pwr_mgmt },
	{ OMCI_ME_TR069_MGMT_SERVER, "TR069-Mgmt-Server", 0,
	  0,
	  ARRAY_SIZE(attrs_tr069_mgmt_server), attrs_tr069_mgmt_server },
	{ OMCI_ME_GEM_PORT_CTP_PMHD, "GEM-Port-CTP-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_gem_port_ctp_pmhd), attrs_gem_port_ctp_pmhd },
	{ OMCI_ME_TCP_UDP_PMHD, "TCP-UDP-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_tcp_udp_pmhd), attrs_tcp_udp_pmhd },
	{ OMCI_ME_ENERGY_CONSUMP_PMHD, "Energy-Consump-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_energy_consump_pmhd), attrs_energy_consump_pmhd },
	{ OMCI_ME_XGPON_TC_PMHD, "XGPON-TC-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_xgpon_tc_pmhd), attrs_xgpon_tc_pmhd },
	{ OMCI_ME_XGPON_DS_PMHD, "XGPON-DS-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_xgpon_ds_pmhd), attrs_xgpon_ds_pmhd },
	{ OMCI_ME_XGPON_US_PMHD, "XGPON-US-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_xgpon_us_pmhd), attrs_xgpon_us_pmhd },
	{ OMCI_ME_IPV6_HOST_CFG, "IPv6-Host-Config", 0,
	  0,
	  ARRAY_SIZE(attrs_ipv6_host_cfg), attrs_ipv6_host_cfg },
	{ OMCI_ME_MAC_BRIDGE_ICMPV6, "MAC-Bridge-ICMPv6", 0,
	  0,
	  ARRAY_SIZE(attrs_mac_bridge_icmpv6), attrs_mac_bridge_icmpv6 },
	{ OMCI_ME_HUAWEI_MGMT, "Huawei-ONU-Mgmt", OMCI_PROFILE_BIT(XPON_OLT_PROFILE_HUAWEI),
	  OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_huawei_350), attrs_huawei_350 },
	{ OMCI_ME_HUAWEI_ETH_PM, "Huawei-Eth-PM", 0,
	  OMCI_ME_F_VENDOR | OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_huawei_eth_pm), attrs_huawei_eth_pm },
	{ OMCI_ME_HUAWEI_VOIP_IMG, "Huawei-VoIP-Image", OMCI_PROFILE_BIT(XPON_OLT_PROFILE_HUAWEI),
	  OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_huawei_353), attrs_huawei_353 },
	{ OMCI_ME_HUAWEI_QUEUE, "Huawei-UNI-QoS", OMCI_PROFILE_BIT(XPON_OLT_PROFILE_HUAWEI),
	  OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_huawei_370), attrs_huawei_370 },
	{ OMCI_ME_HUAWEI_PRODUCT_ID, "Huawei-Product-ID", OMCI_PROFILE_BIT(XPON_OLT_PROFILE_HUAWEI),
	  OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_huawei_373), attrs_huawei_373 },
	{ OMCI_ME_ETH_FRAME_EXT_PM_64, "Eth-Frame-Ext-PM-64", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_eth_frame_ext_pm_64), attrs_eth_frame_ext_pm_64 },
	{ OMCI_ME_THRESHOLD_DATA_64, "Threshold-Data-64", 0,
	  0,
	  ARRAY_SIZE(attrs_threshold_data_64), attrs_threshold_data_64 },
	{ OMCI_ME_TIME_STATUS_MSG, "Time-Status-Msg", 0,
	  0,
	  ARRAY_SIZE(attrs_time_status_msg), attrs_time_status_msg },
	{ OMCI_ME_ENH_FEC_PMHD, "Enh-FEC-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_enh_fec_pmhd), attrs_enh_fec_pmhd },
	{ OMCI_ME_ENH_TC_PMHD, "Enh-TC-PMHD", 0,
	  OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_enh_tc_pmhd), attrs_enh_tc_pmhd },
	{ OMCI_ME_ADTRAN_ONT_SYSTEM, "Adtran-ONT-System",
	  OMCI_PROFILE_BIT(XPON_OLT_PROFILE_ADTRAN), OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_adtran_ont_system), attrs_adtran_ont_system },
	{ OMCI_ME_ADTRAN_VERIZON_OPENOMCI, "Adtran-Verizon-OpenOMCI",
	  OMCI_PROFILE_BIT(XPON_OLT_PROFILE_ADTRAN), OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_adtran_verizon_openomci), attrs_adtran_verizon_openomci },
	{ OMCI_ME_ADTRAN_TWDM_SYSTEM, "Adtran-TWDM-System",
	  OMCI_PROFILE_BIT(XPON_OLT_PROFILE_ADTRAN), OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_adtran_twdm_system), attrs_adtran_twdm_system },
	{ OMCI_ME_ADTRAN_TWDM_CHANNEL, "Adtran-TWDM-Channel",
	  OMCI_PROFILE_BIT(XPON_OLT_PROFILE_ADTRAN), OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_adtran_twdm_channel), attrs_adtran_twdm_channel },
	{ OMCI_ME_ADTRAN_WATCHDOG, "Adtran-Watchdog",
	  OMCI_PROFILE_BIT(XPON_OLT_PROFILE_ADTRAN), OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_adtran_watchdog), attrs_adtran_watchdog },
	{ OMCI_ME_NOKIA_OPTICAL_SUP, "Nokia-Optical-Sup", OMCI_PROFILE_BIT(XPON_OLT_PROFILE_NOKIA_ALCL),
	  OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_nokia_65295), attrs_nokia_65295 },
	{ OMCI_ME_NOKIA_ONT_GENERIC_V2, "Nokia-ONT-Gen-V2", OMCI_PROFILE_BIT(XPON_OLT_PROFILE_NOKIA_ALCL),
	  OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_nokia_65296), attrs_nokia_65296 },
	{ OMCI_ME_NOKIA_UNI_SUPP_V2, "Nokia-UNI-Supp-V2", OMCI_PROFILE_BIT(XPON_OLT_PROFILE_NOKIA_ALCL),
	  OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_nokia_65297), attrs_nokia_65297 },
	{ OMCI_ME_NOKIA_GEM_PM_PART2, "Nokia-GEM-PM2", OMCI_PROFILE_BIT(XPON_OLT_PROFILE_NOKIA_ALCL),
	  OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_nokia_65300), attrs_nokia_65300 },
	{ OMCI_ME_NOKIA_VLAN_DS_SUPP, "Nokia-VLAN-DS-Supp", OMCI_PROFILE_BIT(XPON_OLT_PROFILE_NOKIA_ALCL),
	  OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_nokia_65305), attrs_nokia_65305 },
	{ OMCI_ME_NOKIA_VLAN_US_POLICER, "Nokia-VLAN-US-Policer", OMCI_PROFILE_BIT(XPON_OLT_PROFILE_NOKIA_ALCL),
	  OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_nokia_65306), attrs_nokia_65306 },
	{ OMCI_ME_GENEXIS_ETH_PM4, "Genexis-Eth-PM4", OMCI_PROFILE_BIT(XPON_OLT_PROFILE_GENEXIS),
	  OMCI_ME_F_VENDOR | OMCI_ME_F_PM,
	  ARRAY_SIZE(attrs_genexis_255), attrs_genexis_255 },
	{ OMCI_ME_GENEXIS_IP_FILTER, "Genexis-IP-Filter",
	  OMCI_PROFILE_BIT(XPON_OLT_PROFILE_GENEXIS), OMCI_ME_F_VENDOR,
	  ARRAY_SIZE(attrs_genexis_65305), attrs_genexis_65305 },
	{ OMCI_ME_CTC_EXT_ONU_G, "CTC-Ext-ONU-G", 0,
	  OMCI_ME_F_VENDOR | OMCI_ME_F_CTC,
	  ARRAY_SIZE(attrs_ctc_65408), attrs_ctc_65408 },
	{ OMCI_ME_CTC_OLT_LOCATION, "CTC-OLT-Location", 0,
	  OMCI_ME_F_VENDOR | OMCI_ME_F_CTC,
	  ARRAY_SIZE(attrs_ctc_65527), attrs_ctc_65527 },
	{ OMCI_ME_CTC_ONU_CAPABILITY, "CTC-ONU-Capability", 0,
	  OMCI_ME_F_VENDOR | OMCI_ME_F_CTC,
	  ARRAY_SIZE(attrs_ctc_onu_cap), attrs_ctc_onu_cap },
	{ OMCI_ME_CTC_LOID_AUTH, "CTC-LOID-Auth", 0,
	  OMCI_ME_F_VENDOR | OMCI_ME_F_CTC | OMCI_ME_F_NO_UPLOAD,
	  ARRAY_SIZE(attrs_ctc_loid_auth), attrs_ctc_loid_auth },
	{ OMCI_ME_CTC_EXT_MCAST_PROFILE, "CTC-Ext-MCast-Profile", 0,
	  OMCI_ME_F_VENDOR | OMCI_ME_F_CTC,
	  ARRAY_SIZE(attrs_ctc_ext_mcast), attrs_ctc_ext_mcast },
};

const struct omci_me_class_desc *omci_find_class_profile(u8 profile, u16 class_id)
{
	const struct omci_me_class_desc *common = NULL;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(omci_classes); i++) {
		const struct omci_me_class_desc *d = &omci_classes[i];

		if (d->class_id != class_id)
			continue;
		if (!d->profile_mask) {
			if (!common)
				common = d;
		} else if (profile && profile < 32 &&
			 (d->profile_mask & OMCI_PROFILE_BIT(profile))) {
			return d;
		}
	}
	return common;
}

size_t omci_classes_list(u8 profile, u16 *out, size_t max_entries)
{
	size_t i, j, count = 0;

	for (i = 0; i < ARRAY_SIZE(omci_classes) && count < max_entries; i++) {
		const struct omci_me_class_desc *d = &omci_classes[i];
		bool dup = false;

		if (d->profile_mask &&
		    (!profile || profile >= 32 ||
		     !(d->profile_mask & OMCI_PROFILE_BIT(profile))))
			continue;

		for (j = 0; j < count; j++) {
			if (out[j] == d->class_id) {
				dup = true;
				break;
			}
		}
		if (!dup)
			out[count++] = d->class_id;
	}
	return count;
}
