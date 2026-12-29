/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BOB_H
#define _LINUX_BOB_H

#include <linux/bits.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

struct attribute_group;
struct bob_device;
struct bob_sub;
struct device;
struct fwnode_handle;
struct seq_file;

/**
 * enum bob_protocol - optical line protocol supported by a BOSA-on-Board device
 */
enum bob_protocol {
	BOB_PROTO_UNSPEC = 0,
	BOB_PROTO_ETHERNET,
	BOB_PROTO_GPON,
	BOB_PROTO_EPON,
	BOB_PROTO_XGPON,
	BOB_PROTO_XGSPON,
	BOB_PROTO_XEPON,
	BOB_PROTO_NGPON2,
	BOB_PROTO_25GSPON,
	BOB_PROTO_50GPON,
	BOB_PROTO_25GEPON,
	BOB_PROTO_50GEPON,
};

#define BOB_MODE_F_BURST_TX		BIT(0)
#define BOB_MODE_F_CONT_TX		BIT(1)
#define BOB_MODE_F_BURST_RX		BIT(2)

/**
 * struct bob_mode - optical line operating mode and nominal rates
 * @protocol: line protocol
 * @tx_rate_mbps: nominal transmitter bit rate in Mbit/s (0 = wildcard)
 * @rx_rate_mbps: nominal receiver bit rate in Mbit/s (0 = wildcard)
 * @flags: BOB_MODE_F_* bitmap
 */
struct bob_mode {
	enum bob_protocol protocol;
	u32 tx_rate_mbps;
	u32 rx_rate_mbps;
	u32 flags;
};

/* Declarative hardware capabilities */
#define BOB_CAP_TEMP			BIT(0)
#define BOB_CAP_BOSA_TEMP		BIT(1)
#define BOB_CAP_VOLTAGE			BIT(2)
#define BOB_CAP_BIAS			BIT(3)
#define BOB_CAP_TX_POWER		BIT(4)
#define BOB_CAP_RX_POWER		BIT(5)
#define BOB_CAP_ALARMS			BIT(6)
#define BOB_CAP_TX_DISABLE		BIT(7)
#define BOB_CAP_TX_FAULT		BIT(8)
#define BOB_CAP_TX_REARM		BIT(9)
#define BOB_CAP_TX_TIMING_CAL		BIT(10)
#define BOB_CAP_RX_LOS			BIT(11)
#define BOB_CAP_RX_SD			BIT(12)
#define BOB_CAP_ROGUE_ONU		BIT(13)
#define BOB_CAP_APD			BIT(14)
#define BOB_CAP_EEPROM_PAGE		BIT(15)

/* Asynchronous events delivered to consumers */
#define BOB_EVENT_READY			BIT(0)
#define BOB_EVENT_LOS			BIT(1)
#define BOB_EVENT_TX_FAULT		BIT(2)
#define BOB_EVENT_ROGUE_ONU		BIT(3)
#define BOB_EVENT_ALARM			BIT(4)

/* Descriptor behavior flags */
#define BOB_DESC_F_ASYNC_CALIB		BIT(0)
#define BOB_DESC_F_REGISTER_HWMON	BIT(1)

/* Normalized state validity bits */
#define BOB_STATE_F_PRESENT		BIT(0)
#define BOB_STATE_F_READY		BIT(1)
#define BOB_STATE_F_CALIBRATED		BIT(2)
#define BOB_STATE_F_RX_LOS		BIT(3)
#define BOB_STATE_F_RX_SD		BIT(4)
#define BOB_STATE_F_TX_FAULT		BIT(5)
#define BOB_STATE_F_TX_ENABLED		BIT(6)
#define BOB_STATE_F_ROGUE_ONU		BIT(7)

struct bob_state {
	u32 valid;
	bool present;
	bool ready;
	bool calibrated;
	bool rx_los;
	bool rx_sd;
	bool tx_fault;
	bool tx_enabled;
	bool rogue_onu;
};

/* Normalized telemetry validity bits */
#define BOB_TELEM_F_TEMP		BIT(0)
#define BOB_TELEM_F_BOSA_TEMP		BIT(1)
#define BOB_TELEM_F_VOLTAGE		BIT(2)
#define BOB_TELEM_F_BIAS		BIT(3)
#define BOB_TELEM_F_TX_POWER		BIT(4)
#define BOB_TELEM_F_RX_POWER		BIT(5)
#define BOB_TELEM_F_ALARMS		BIT(6)
#define BOB_TELEM_F_WARNINGS		BIT(7)

/* Normalized optical alarm flags */
#define BOB_ALARM_TX_POWER_LOW		BIT(0)
#define BOB_ALARM_TX_POWER_HIGH		BIT(1)
#define BOB_ALARM_TX_BIAS_LOW		BIT(2)
#define BOB_ALARM_TX_BIAS_HIGH		BIT(3)
#define BOB_ALARM_RX_POWER_LOW		BIT(4)
#define BOB_ALARM_RX_POWER_HIGH		BIT(5)
#define BOB_ALARM_VOLTAGE_LOW		BIT(6)
#define BOB_ALARM_VOLTAGE_HIGH		BIT(7)
#define BOB_ALARM_TEMP_LOW		BIT(8)
#define BOB_ALARM_TEMP_HIGH		BIT(9)

/**
 * struct bob_telemetry - normalized live optical measurements
 * @valid: BOB_TELEM_F_* bitmap
 * @temp_mc: IC/transceiver temperature in milli-degrees Celsius
 * @bosa_temp_mc: BOSA diode temperature in milli-degrees Celsius (if distinct)
 * @voltage_uv: supply voltage in microvolts
 * @bias_ua: laser bias current in microamps
 * @tx_power_nw: transmitted optical power in nanowatts
 * @rx_power_nw: received optical power in nanowatts
 * @alarms: BOB_ALARM_* bitmap
 */
struct bob_telemetry {
	u32 valid;
	s32 temp_mc;
	s32 bosa_temp_mc;
	u32 voltage_uv;
	u32 bias_ua;
	u32 tx_power_nw;
	u32 rx_power_nw;
	u32 alarms;
	u32 warnings;
};

struct bob_thresholds {
	u32 valid; /* BOB_TELEM_F_* for alarm (crit/lcrit) thresholds */
	s32 temp_low_mc;
	s32 temp_high_mc;
	u32 voltage_low_uv;
	u32 voltage_high_uv;
	u32 bias_low_ua;
	u32 bias_high_ua;
	u32 tx_power_low_nw;
	u32 tx_power_high_nw;
	u32 rx_power_low_nw;
	u32 rx_power_high_nw;

	u32 warn_valid; /* BOB_TELEM_F_* for warning (min/max) thresholds */
	s32 temp_warn_low_mc;
	s32 temp_warn_high_mc;
	u32 voltage_warn_low_uv;
	u32 voltage_warn_high_uv;
	u32 bias_warn_low_ua;
	u32 bias_warn_high_ua;
	u32 tx_power_warn_low_nw;
	u32 tx_power_warn_high_nw;
	u32 rx_power_warn_low_nw;
	u32 rx_power_warn_high_nw;
};

/**
 * struct bob_desc - immutable description of a BOSA-on-Board provider
 *
 * Optical GPIO ownership is intentionally left to each BoB or xPON PHY driver
 * so chip-specific sequencing between I2C/PCS registers and board pins stays
 * under driver control.
 */
struct bob_desc {
	const char *name;
	const char *type;
	const char *vendor_name;
	u8 vendor_oui[3];
	const char *part_number;
	const char *serial;
	const char *date_code;

	u32 capabilities;
	u32 flags;
	const struct bob_mode *modes;
	size_t num_modes;
	const struct bob_thresholds *thresholds;
	u32 telemetry_cache_ms;
	const struct attribute_group **groups;
};

struct bob_ops {
	int (*set_mode)(struct bob_device *bob, const struct bob_mode *mode);
	int (*get_modes)(struct bob_device *bob, const struct bob_mode **modes,
			 size_t *num_modes);
	int (*tx_enable)(struct bob_device *bob, bool enable);
	int (*tx_rearm)(struct bob_device *bob);
	int (*tx_timing_calibrate)(struct bob_device *bob);
	int (*set_link_state)(struct bob_device *bob, bool up);
	int (*set_apd_enable)(struct bob_device *bob, bool enable);
	int (*get_state)(struct bob_device *bob, struct bob_state *state);
	int (*get_telemetry)(struct bob_device *bob, struct bob_telemetry *telem);
	int (*get_thresholds)(struct bob_device *bob,
			      struct bob_thresholds *thresh);
	int (*read_page)(struct bob_device *bob, u8 i2c_addr, u8 page,
			 u8 offset, void *buf, size_t len);
	void (*diag_show)(struct bob_device *bob, struct seq_file *s);
};

struct bob_consumer_ops {
	void (*attached)(void *priv, struct bob_device *bob);
	void (*ready)(void *priv, struct bob_device *bob);
	void (*event)(void *priv, struct bob_device *bob, u32 events);
	void (*detaching)(void *priv, struct bob_device *bob);
};

#if IS_REACHABLE(CONFIG_BOB)
struct bob_device *devm_bob_register(struct device *dev,
				     const struct bob_desc *desc,
				     const struct bob_ops *ops,
				     void *drvdata);

struct bob_sub *bob_subscribe_fwnode(struct fwnode_handle *fwnode,
				     const struct bob_consumer_ops *ops,
				     void *priv);
void bob_unsubscribe(struct bob_sub *sub);

void bob_notify_ready(struct bob_device *bob);
void bob_notify_event(struct bob_device *bob, u32 events);

struct bob_device *bob_get(struct bob_device *bob);
void bob_put(struct bob_device *bob);

void *bob_get_drvdata(struct bob_device *bob);
struct bob_device *bob_from_dev(struct device *dev);
struct device *bob_get_device(struct bob_device *bob);
struct device *bob_get_provider(struct bob_device *bob);
struct device *bob_get_hwmon(struct bob_device *bob);
const struct bob_desc *bob_get_desc(struct bob_device *bob);

int bob_get_modes(struct bob_device *bob, const struct bob_mode **modes,
		  size_t *num_modes);
bool bob_supports_mode(struct bob_device *bob, const struct bob_mode *mode);
int bob_set_mode(struct bob_device *bob, const struct bob_mode *mode);
int bob_get_mode(struct bob_device *bob, struct bob_mode *mode);
int bob_tx_enable(struct bob_device *bob, bool enable);
int bob_tx_rearm(struct bob_device *bob);
int bob_tx_timing_calibrate(struct bob_device *bob);
void bob_set_tx_pause_cb(struct bob_device *bob,
			 int (*cb)(void *priv, bool pause), void *priv);
int bob_tx_pause(struct bob_device *bob, bool pause);
int bob_set_link_state(struct bob_device *bob, bool up);
int bob_set_apd_enable(struct bob_device *bob, bool enable);
int bob_get_state(struct bob_device *bob, struct bob_state *state);
int bob_get_telemetry(struct bob_device *bob, struct bob_telemetry *telem);
int bob_get_thresholds(struct bob_device *bob, struct bob_thresholds *thresh);
void bob_invalidate_telemetry(struct bob_device *bob);
int bob_read_page(struct bob_device *bob, u8 i2c_addr, u8 page,
		  u8 offset, void *buf, size_t len);
const char *bob_protocol_name(enum bob_protocol protocol);
#else
static inline struct bob_device *
devm_bob_register(struct device *dev, const struct bob_desc *desc,
		  const struct bob_ops *ops, void *drvdata)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static inline struct bob_sub *
bob_subscribe_fwnode(struct fwnode_handle *fwnode,
		     const struct bob_consumer_ops *ops, void *priv)
{
	return NULL;
}

static inline void bob_unsubscribe(struct bob_sub *sub)
{
}

static inline void bob_notify_ready(struct bob_device *bob)
{
}

static inline void bob_notify_event(struct bob_device *bob, u32 events)
{
}

static inline struct bob_device *bob_get(struct bob_device *bob)
{
	return NULL;
}

static inline void bob_put(struct bob_device *bob)
{
}

static inline void *bob_get_drvdata(struct bob_device *bob)
{
	return NULL;
}

static inline struct bob_device *bob_from_dev(struct device *dev)
{
	return NULL;
}

static inline struct device *bob_get_device(struct bob_device *bob)
{
	return NULL;
}

static inline struct device *bob_get_provider(struct bob_device *bob)
{
	return NULL;
}

static inline struct device *bob_get_hwmon(struct bob_device *bob)
{
	return NULL;
}

static inline const struct bob_desc *bob_get_desc(struct bob_device *bob)
{
	return NULL;
}

static inline int bob_get_modes(struct bob_device *bob,
				const struct bob_mode **modes,
				size_t *num_modes)
{
	return -EOPNOTSUPP;
}

static inline bool bob_supports_mode(struct bob_device *bob,
				     const struct bob_mode *mode)
{
	return false;
}

static inline int bob_set_mode(struct bob_device *bob,
			       const struct bob_mode *mode)
{
	return -EOPNOTSUPP;
}

static inline int bob_get_mode(struct bob_device *bob, struct bob_mode *mode)
{
	return -EOPNOTSUPP;
}

static inline int bob_tx_enable(struct bob_device *bob, bool enable)
{
	return -EOPNOTSUPP;
}

static inline int bob_tx_rearm(struct bob_device *bob)
{
	return -EOPNOTSUPP;
}

static inline int bob_tx_timing_calibrate(struct bob_device *bob)
{
	return -EOPNOTSUPP;
}

static inline void bob_set_tx_pause_cb(struct bob_device *bob,
				       int (*cb)(void *priv, bool pause),
				       void *priv)
{
}

static inline int bob_tx_pause(struct bob_device *bob, bool pause)
{
	return 0;
}

static inline int bob_set_link_state(struct bob_device *bob, bool up)
{
	return -EOPNOTSUPP;
}

static inline int bob_set_apd_enable(struct bob_device *bob, bool enable)
{
	return -EOPNOTSUPP;
}

static inline int bob_get_state(struct bob_device *bob, struct bob_state *state)
{
	return -EOPNOTSUPP;
}

static inline int bob_get_telemetry(struct bob_device *bob,
				    struct bob_telemetry *telem)
{
	return -EOPNOTSUPP;
}

static inline int bob_get_thresholds(struct bob_device *bob,
				     struct bob_thresholds *thresh)
{
	return -EOPNOTSUPP;
}

static inline void bob_invalidate_telemetry(struct bob_device *bob)
{
}

static inline int bob_read_page(struct bob_device *bob, u8 i2c_addr, u8 page,
				u8 offset, void *buf, size_t len)
{
	return -EOPNOTSUPP;
}

static inline const char *bob_protocol_name(enum bob_protocol protocol)
{
	return "unspecified";
}
#endif

struct bob_sff8472;
#if IS_REACHABLE(CONFIG_BOB_SFF8472)
int bob_sff8472_read_thresholds(struct bob_sff8472 *sff,
				struct bob_thresholds *thresh);
#else
static inline int bob_sff8472_read_thresholds(struct bob_sff8472 *sff,
					      struct bob_thresholds *thresh)
{
	return -EOPNOTSUPP;
}
#endif

#if IS_REACHABLE(CONFIG_BOB_HWMON)
struct device *devm_bob_hwmon_register(struct bob_device *bob);
#else
static inline struct device *devm_bob_hwmon_register(struct bob_device *bob)
{
	return NULL;
}
#endif

#endif /* _LINUX_BOB_H */
