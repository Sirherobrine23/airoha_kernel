/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_XPON_PHY_H
#define _NET_XPON_PHY_H

#include <linux/bits.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/string.h>
#include <linux/types.h>
#include <uapi/linux/ethtool.h>

struct device;
struct fwnode_handle;
struct xpon_phy;
struct xpon_phy_sub;

/**
 * enum xpon_tech - Passive Optical Network line technology
 */
enum xpon_tech {
	XPON_TECH_UNSPEC = 0,
	XPON_TECH_GPON,		/* ITU-T G.984 */
	XPON_TECH_EPON,		/* IEEE 802.3ah */
	XPON_TECH_XGPON,	/* ITU-T G.987 */
	XPON_TECH_XGSPON,	/* ITU-T G.9807.1 */
	XPON_TECH_XEPON,	/* IEEE 802.3av */
	XPON_TECH_NGPON2,	/* ITU-T G.989 */
	XPON_TECH_25GSPON,	/* 25GS-PON MSA */
	XPON_TECH_50GPON,	/* ITU-T G.9804 */
	XPON_TECH_25GEPON,	/* IEEE 802.3ca */
	XPON_TECH_50GEPON,	/* IEEE 802.3ca */

	__XPON_TECH_MAX,
};
#define XPON_TECH_MAX (__XPON_TECH_MAX - 1)

#define XPON_LINK_MODE_F_FEC_DS		BIT(0)
#define XPON_LINK_MODE_F_FEC_US		BIT(1)
#define XPON_LINK_MODE_F_TURBO		BIT(2)

/**
 * struct xpon_link_mode - unambiguous PON operating mode (technology + rates)
 * @tech: PON protocol family
 * @rx_rate_mbps: nominal downstream rate in Mbit/s (0 = wildcard)
 * @tx_rate_mbps: nominal upstream rate in Mbit/s (0 = wildcard)
 * @flags: XPON_LINK_MODE_F_*
 */
struct xpon_link_mode {
	enum xpon_tech tech;
	u32 rx_rate_mbps;
	u32 tx_rate_mbps;
	u32 flags;
};

static inline bool xpon_link_mode_matches(const struct xpon_link_mode *cap,
					  const struct xpon_link_mode *req)
{
	if (cap->tech != req->tech)
		return false;
	if (cap->rx_rate_mbps && req->rx_rate_mbps &&
	    cap->rx_rate_mbps != req->rx_rate_mbps)
		return false;
	if (cap->tx_rate_mbps && req->tx_rate_mbps &&
	    cap->tx_rate_mbps != req->tx_rate_mbps)
		return false;
	return true;
}

static inline bool xpon_tech_is_itu(enum xpon_tech tech)
{
	switch (tech) {
	case XPON_TECH_GPON:
	case XPON_TECH_XGPON:
	case XPON_TECH_XGSPON:
	case XPON_TECH_NGPON2:
	case XPON_TECH_25GSPON:
	case XPON_TECH_50GPON:
		return true;
	default:
		return false;
	}
}

static inline bool xpon_tech_is_ieee(enum xpon_tech tech)
{
	switch (tech) {
	case XPON_TECH_EPON:
	case XPON_TECH_XEPON:
	case XPON_TECH_25GEPON:
	case XPON_TECH_50GEPON:
		return true;
	default:
		return false;
	}
}

/* Digital xPON PHY capabilities */
#define XPON_PHY_CAP_IRQ_EVENTS		BIT(0)
#define XPON_PHY_CAP_TX_CALIB_MODE	BIT(1)
#define XPON_PHY_CAP_GPON_OVERHEAD	BIT(2)
#define XPON_PHY_CAP_GPON_BIT_DELAY	BIT(3)
#define XPON_PHY_CAP_XGSPON_PROFILES	BIT(4)
#define XPON_PHY_CAP_BIP_COUNTER	BIT(5)
#define XPON_PHY_CAP_FEC_COUNTERS	BIT(6)
#define XPON_PHY_CAP_TX_COUNTERS	BIT(7)

/* Asynchronous events notified by the PHY or core fallback poller */
#define XPON_PHY_EVENT_LINK		BIT(0)
#define XPON_PHY_EVENT_LOS		BIT(1)
#define XPON_PHY_EVENT_FEC		BIT(2)
#define XPON_PHY_EVENT_FAULT		BIT(3)

enum xpon_phy_tx_mode {
	XPON_PHY_TX_OFF = 0,
	XPON_PHY_TX_BURST,
	XPON_PHY_TX_CONTINUOUS,
	XPON_PHY_TX_CALIB_PRBS,
};

enum xpon_phy_gpon_state {
	XPON_PHY_GPON_DISABLED = 0,
	XPON_PHY_GPON_RANGING,
	XPON_PHY_GPON_OPERATION,
};

struct xpon_phy_gpon_overhead {
	u8 guard_bits;
	u8 t1_pbits;
	u8 t2_pbits;
	u8 t3_pattern;
	u8 delimiter[3];
};

struct xpon_phy_gpon_ext_preamble {
	u8 o3_o4_preamble;
	u8 o5_preamble;
};

struct xpon_phy_burst_profile {
	u8 index;
	u8 preamble[8];
	u8 preamble_len;
	u8 preamble_repeat;
	u8 delimiter[8];
	u8 delimiter_len;
	bool fec;
};

struct xpon_phy_epon_timing {
	u16 laser_on_tq;
	u16 laser_off_tq;
};

#define XPON_PHY_STATUS_F_READY		BIT(0)
#define XPON_PHY_STATUS_F_LOS		BIT(1)
#define XPON_PHY_STATUS_F_SD		BIT(2)
#define XPON_PHY_STATUS_F_RX_LOCK	BIT(3)
#define XPON_PHY_STATUS_F_TX_ENABLED	BIT(4)
#define XPON_PHY_STATUS_F_FEC_DS	BIT(5)
#define XPON_PHY_STATUS_F_FEC_US	BIT(6)

struct xpon_phy_status {
	u32 valid;
	bool ready;
	bool los;
	bool signal_detect;
	bool rx_lock;
	bool tx_enabled;
	bool fec_ds;
	bool fec_us;
};

#define XPON_PHY_STAT_F_BIP		BIT(0)
#define XPON_PHY_STAT_F_FEC_RX		BIT(1)
#define XPON_PHY_STAT_F_RX_FRAMES	BIT(2)
#define XPON_PHY_STAT_F_TX_FRAMES	BIT(3)

struct xpon_phy_stats {
	u32 valid;
	u32 bip_errors;	/* running total, wraps; REI uses take_bip() */
	u32 fec_corrected_bytes;
	u32 fec_corrected_cw;
	u32 fec_uncorrectable_cw;
	u32 fec_total_cw;
	u32 fec_seconds;
	u64 rx_frames;
	u32 rx_lof;
	u32 tx_frames;
	u32 tx_bursts;
};

struct xpon_phy_desc {
	const char *name;
	u32 capabilities;
	const struct xpon_link_mode *modes;
	size_t num_modes;
	u32 poll_interval_ms;
};

struct xpon_phy_ops {
	int (*init)(struct xpon_phy *phy);
	void (*shutdown)(struct xpon_phy *phy);
	int (*set_mode)(struct xpon_phy *phy, const struct xpon_link_mode *mode);
	int (*power_on)(struct xpon_phy *phy);
	int (*power_off)(struct xpon_phy *phy);
	int (*reset_rx)(struct xpon_phy *phy);

	int (*set_tx_enable)(struct xpon_phy *phy, bool enable);
	int (*set_tx_mode)(struct xpon_phy *phy, enum xpon_phy_tx_mode mode);

	int (*set_gpon_overhead)(struct xpon_phy *phy,
				 const struct xpon_phy_gpon_overhead *ovh);
	int (*set_gpon_ext_preamble)(struct xpon_phy *phy,
				     const struct xpon_phy_gpon_ext_preamble *ext);
	int (*set_gpon_state)(struct xpon_phy *phy,
			      enum xpon_phy_gpon_state state);
	int (*set_gpon_bit_delay)(struct xpon_phy *phy, u8 delay_bits);

	int (*set_burst_profile)(struct xpon_phy *phy,
				 const struct xpon_phy_burst_profile *profile);

	int (*set_epon_timing)(struct xpon_phy *phy,
			       const struct xpon_phy_epon_timing *timing);

	int (*get_status)(struct xpon_phy *phy, struct xpon_phy_status *status);
	int (*get_stats)(struct xpon_phy *phy, struct xpon_phy_stats *stats,
			 u32 mask);
	/* Atomic-safe read-and-clear BIP counter for periodic BER timers. */
	int (*take_bip)(struct xpon_phy *phy, u32 *count);

	/* Ethtool-style debug counters & hardware register dumps */
	int (*get_sset_count)(struct xpon_phy *phy);
	void (*get_strings)(struct xpon_phy *phy, u8 *data);
	int (*get_debug_stats)(struct xpon_phy *phy, u64 *data);
};

static inline void xpon_phy_debug_put_str(u8 **data, const char *str)
{
	strscpy_pad((char *)*data, str, ETH_GSTRING_LEN);
	*data += ETH_GSTRING_LEN;
}

struct xpon_phy_consumer_ops {
	void (*attached)(void *priv, struct xpon_phy *phy);
	void (*event)(void *priv, struct xpon_phy *phy, u32 events,
		      const struct xpon_phy_status *status);
	void (*detaching)(void *priv, struct xpon_phy *phy);
};

const char *xpon_tech_name(enum xpon_tech tech);

#if IS_REACHABLE(CONFIG_XPON_PHY)
struct xpon_phy *devm_xpon_phy_register(struct device *dev,
					const struct xpon_phy_desc *desc,
					const struct xpon_phy_ops *ops,
					void *drvdata);
void xpon_phy_notify_event(struct xpon_phy *phy, u32 events);

struct xpon_phy_sub *
xpon_phy_subscribe_fwnode(struct fwnode_handle *fwnode,
			  const struct xpon_phy_consumer_ops *ops,
			  void *priv);
void xpon_phy_unsubscribe(struct xpon_phy_sub *sub);

struct xpon_phy *xpon_phy_get(struct xpon_phy *phy);
void xpon_phy_put(struct xpon_phy *phy);

void *xpon_phy_get_drvdata(struct xpon_phy *phy);
struct device *xpon_phy_get_device(struct xpon_phy *phy);
struct device *xpon_phy_get_provider(struct xpon_phy *phy);
const struct xpon_phy_desc *xpon_phy_get_desc(struct xpon_phy *phy);

bool xpon_phy_supports_mode(struct xpon_phy *phy,
			    const struct xpon_link_mode *mode);
int xpon_phy_init(struct xpon_phy *phy);
void xpon_phy_shutdown(struct xpon_phy *phy);
int xpon_phy_set_mode(struct xpon_phy *phy, const struct xpon_link_mode *mode);
int xpon_phy_get_mode(struct xpon_phy *phy, struct xpon_link_mode *mode);
int xpon_phy_power_on(struct xpon_phy *phy);
int xpon_phy_power_off(struct xpon_phy *phy);
int xpon_phy_reset_rx(struct xpon_phy *phy);

int xpon_phy_set_tx_enable(struct xpon_phy *phy, bool enable);
int xpon_phy_set_tx_mode(struct xpon_phy *phy, enum xpon_phy_tx_mode mode);

int xpon_phy_set_gpon_overhead(struct xpon_phy *phy,
			       const struct xpon_phy_gpon_overhead *ovh);
int xpon_phy_set_gpon_ext_preamble(struct xpon_phy *phy,
				   const struct xpon_phy_gpon_ext_preamble *ext);
int xpon_phy_set_gpon_state(struct xpon_phy *phy,
			    enum xpon_phy_gpon_state state);
int xpon_phy_set_gpon_bit_delay(struct xpon_phy *phy, u8 delay_bits);
int xpon_phy_set_burst_profile(struct xpon_phy *phy,
			       const struct xpon_phy_burst_profile *profile);
int xpon_phy_set_epon_timing(struct xpon_phy *phy,
			     const struct xpon_phy_epon_timing *timing);

int xpon_phy_get_status(struct xpon_phy *phy, struct xpon_phy_status *status);
int xpon_phy_get_stats(struct xpon_phy *phy, struct xpon_phy_stats *stats,
		       u32 mask);
int xpon_phy_take_bip(struct xpon_phy *phy, u32 *count);
int xpon_phy_get_sset_count(struct xpon_phy *phy);
int xpon_phy_get_strings(struct xpon_phy *phy, u8 *data, size_t count);
int xpon_phy_get_debug_values(struct xpon_phy *phy, u64 *data, size_t count);
int xpon_phy_get_debug_stats(struct xpon_phy *phy, u8 **names, u64 **values,
			     size_t *count);
#else
static inline struct xpon_phy *
devm_xpon_phy_register(struct device *dev, const struct xpon_phy_desc *desc,
		       const struct xpon_phy_ops *ops, void *drvdata)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static inline void xpon_phy_notify_event(struct xpon_phy *phy, u32 events)
{
}

static inline struct xpon_phy_sub *
xpon_phy_subscribe_fwnode(struct fwnode_handle *fwnode,
			  const struct xpon_phy_consumer_ops *ops,
			  void *priv)
{
	return NULL;
}

static inline void xpon_phy_unsubscribe(struct xpon_phy_sub *sub)
{
}

static inline struct xpon_phy *xpon_phy_get(struct xpon_phy *phy)
{
	return NULL;
}

static inline void xpon_phy_put(struct xpon_phy *phy)
{
}

static inline void *xpon_phy_get_drvdata(struct xpon_phy *phy)
{
	return NULL;
}

static inline struct device *xpon_phy_get_device(struct xpon_phy *phy)
{
	return NULL;
}

static inline struct device *xpon_phy_get_provider(struct xpon_phy *phy)
{
	return NULL;
}

static inline const struct xpon_phy_desc *xpon_phy_get_desc(struct xpon_phy *phy)
{
	return NULL;
}

static inline bool xpon_phy_supports_mode(struct xpon_phy *phy,
					  const struct xpon_link_mode *mode)
{
	return false;
}

static inline int xpon_phy_init(struct xpon_phy *phy)
{
	return -EOPNOTSUPP;
}

static inline void xpon_phy_shutdown(struct xpon_phy *phy)
{
}

static inline int xpon_phy_set_mode(struct xpon_phy *phy,
				    const struct xpon_link_mode *mode)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_get_mode(struct xpon_phy *phy,
				    struct xpon_link_mode *mode)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_power_on(struct xpon_phy *phy)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_power_off(struct xpon_phy *phy)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_reset_rx(struct xpon_phy *phy)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_set_tx_enable(struct xpon_phy *phy, bool enable)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_set_tx_mode(struct xpon_phy *phy,
				       enum xpon_phy_tx_mode mode)
{
	return -EOPNOTSUPP;
}

static inline int
xpon_phy_set_gpon_overhead(struct xpon_phy *phy,
			   const struct xpon_phy_gpon_overhead *ovh)
{
	return -EOPNOTSUPP;
}

static inline int
xpon_phy_set_gpon_ext_preamble(struct xpon_phy *phy,
			       const struct xpon_phy_gpon_ext_preamble *ext)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_set_gpon_state(struct xpon_phy *phy,
					  enum xpon_phy_gpon_state state)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_set_gpon_bit_delay(struct xpon_phy *phy,
					      u8 delay_bits)
{
	return -EOPNOTSUPP;
}

static inline int
xpon_phy_set_burst_profile(struct xpon_phy *phy,
			   const struct xpon_phy_burst_profile *profile)
{
	return -EOPNOTSUPP;
}

static inline int
xpon_phy_set_epon_timing(struct xpon_phy *phy,
			 const struct xpon_phy_epon_timing *timing)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_get_status(struct xpon_phy *phy,
				      struct xpon_phy_status *status)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_get_stats(struct xpon_phy *phy,
				     struct xpon_phy_stats *stats, u32 mask)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_take_bip(struct xpon_phy *phy, u32 *count)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_get_sset_count(struct xpon_phy *phy)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_get_strings(struct xpon_phy *phy, u8 *data,
				       size_t count)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_get_debug_values(struct xpon_phy *phy, u64 *data,
					    size_t count)
{
	return -EOPNOTSUPP;
}

static inline int xpon_phy_get_debug_stats(struct xpon_phy *phy, u8 **names,
					   u64 **values, size_t *count)
{
	return -EOPNOTSUPP;
}
#endif

#endif /* _NET_XPON_PHY_H */
