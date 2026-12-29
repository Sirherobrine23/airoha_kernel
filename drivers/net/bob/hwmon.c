// SPDX-License-Identifier: GPL-2.0-only
/* Generic hwmon bridge for BOSA-on-Board (BoB) optical telemetry. */

#include <linux/bob.h>
#include <linux/device.h>
#include <linux/hwmon.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sysfs.h>

static u32 bob_hwmon_cap(enum hwmon_sensor_types type, int channel)
{
	switch (type) {
	case hwmon_temp:
		return channel ? BOB_CAP_BOSA_TEMP : BOB_CAP_TEMP;
	case hwmon_in:
		return BOB_CAP_VOLTAGE;
	case hwmon_curr:
		return BOB_CAP_BIAS;
	case hwmon_power:
		return channel ? BOB_CAP_RX_POWER : BOB_CAP_TX_POWER;
	default:
		return 0;
	}
}

static bool bob_hwmon_has_threshold(const struct bob_desc *desc,
				    enum hwmon_sensor_types type, int channel)
{
	const struct bob_thresholds *t = desc->thresholds;
	u32 flag;

	if (!t)
		return false;

	switch (type) {
	case hwmon_temp:
		if (channel)
			return false;
		flag = BOB_TELEM_F_TEMP;
		break;
	case hwmon_in:
		flag = BOB_TELEM_F_VOLTAGE;
		break;
	case hwmon_curr:
		flag = BOB_TELEM_F_BIAS;
		break;
	case hwmon_power:
		flag = channel ? BOB_TELEM_F_RX_POWER : BOB_TELEM_F_TX_POWER;
		break;
	default:
		return false;
	}

	return !!(t->valid & flag);
}

static bool bob_hwmon_is_input(enum hwmon_sensor_types type, u32 attr)
{
	return (type == hwmon_temp && attr == hwmon_temp_input) ||
	       (type == hwmon_in && attr == hwmon_in_input) ||
	       (type == hwmon_curr && attr == hwmon_curr_input) ||
	       (type == hwmon_power && attr == hwmon_power_input);
}

static bool bob_hwmon_is_label(enum hwmon_sensor_types type, u32 attr)
{
	return (type == hwmon_temp && attr == hwmon_temp_label) ||
	       (type == hwmon_in && attr == hwmon_in_label) ||
	       (type == hwmon_curr && attr == hwmon_curr_label) ||
	       (type == hwmon_power && attr == hwmon_power_label);
}

static bool bob_hwmon_is_threshold(enum hwmon_sensor_types type, u32 attr)
{
	return (type == hwmon_temp &&
		(attr == hwmon_temp_min || attr == hwmon_temp_max ||
		 attr == hwmon_temp_lcrit || attr == hwmon_temp_crit)) ||
	       (type == hwmon_in &&
		(attr == hwmon_in_min || attr == hwmon_in_max ||
		 attr == hwmon_in_lcrit || attr == hwmon_in_crit)) ||
	       (type == hwmon_curr &&
		(attr == hwmon_curr_min || attr == hwmon_curr_max ||
		 attr == hwmon_curr_lcrit || attr == hwmon_curr_crit)) ||
	       (type == hwmon_power &&
		(attr == hwmon_power_min || attr == hwmon_power_max ||
		 attr == hwmon_power_lcrit || attr == hwmon_power_crit));
}

static bool bob_hwmon_is_alarm(enum hwmon_sensor_types type, u32 attr)
{
	return (type == hwmon_temp &&
		(attr == hwmon_temp_min_alarm || attr == hwmon_temp_max_alarm ||
		 attr == hwmon_temp_lcrit_alarm || attr == hwmon_temp_crit_alarm)) ||
	       (type == hwmon_in &&
		(attr == hwmon_in_min_alarm || attr == hwmon_in_max_alarm ||
		 attr == hwmon_in_lcrit_alarm || attr == hwmon_in_crit_alarm)) ||
	       (type == hwmon_curr &&
		(attr == hwmon_curr_min_alarm || attr == hwmon_curr_max_alarm ||
		 attr == hwmon_curr_lcrit_alarm || attr == hwmon_curr_crit_alarm)) ||
	       (type == hwmon_power &&
		(attr == hwmon_power_min_alarm || attr == hwmon_power_max_alarm ||
		 attr == hwmon_power_lcrit_alarm || attr == hwmon_power_crit_alarm));
}

static umode_t bob_hwmon_is_visible(const void *data,
				    enum hwmon_sensor_types type,
				    u32 attr, int channel)
{
	struct bob_device *bob = (void *)data;
	const struct bob_desc *desc = bob_get_desc(bob);
	u32 cap = bob_hwmon_cap(type, channel);

	if (!cap || !(desc->capabilities & cap))
		return 0;

	if (bob_hwmon_is_input(type, attr) || bob_hwmon_is_label(type, attr))
		return 0444;

	if (bob_hwmon_is_threshold(type, attr))
		return bob_hwmon_has_threshold(desc, type, channel) ? 0444 : 0;

	if (bob_hwmon_is_alarm(type, attr)) {
		if (type == hwmon_temp && channel)
			return 0;
		return (desc->capabilities & BOB_CAP_ALARMS) ? 0444 : 0;
	}

	return 0;
}

static int bob_hwmon_read_string(struct device *dev,
				 enum hwmon_sensor_types type,
				 u32 attr, int channel, const char **str)
{
	switch (type) {
	case hwmon_temp:
		*str = channel ? "BOSA_temp" : "IC_temp";
		return 0;
	case hwmon_in:
		*str = "VCC";
		return 0;
	case hwmon_curr:
		*str = "TX_bias";
		return 0;
	case hwmon_power:
		*str = channel ? "RX_power" : "TX_power";
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int bob_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			  u32 attr, int channel, long *val)
{
	struct bob_device *bob = dev_get_drvdata(dev);
	struct bob_thresholds t;
	struct bob_telemetry telem;
	int ret;

	if (bob_hwmon_is_threshold(type, attr)) {
		bool is_warn = false;

		ret = bob_get_thresholds(bob, &t);
		if (ret)
			return ret;

		switch (type) {
		case hwmon_temp:
			is_warn = (attr == hwmon_temp_min ||
				   attr == hwmon_temp_max) &&
				  (t.warn_valid & BOB_TELEM_F_TEMP);
			if (is_warn)
				*val = (attr == hwmon_temp_min) ?
					       t.temp_warn_low_mc :
					       t.temp_warn_high_mc;
			else
				*val = (attr == hwmon_temp_min ||
					attr == hwmon_temp_lcrit) ?
					       t.temp_low_mc :
					       t.temp_high_mc;
			return 0;
		case hwmon_in:
			is_warn = (attr == hwmon_in_min ||
				   attr == hwmon_in_max) &&
				  (t.warn_valid & BOB_TELEM_F_VOLTAGE);
			if (is_warn)
				*val = DIV_ROUND_CLOSEST(
					attr == hwmon_in_min ?
						t.voltage_warn_low_uv :
						t.voltage_warn_high_uv,
					1000);
			else
				*val = DIV_ROUND_CLOSEST(
					(attr == hwmon_in_min ||
					 attr == hwmon_in_lcrit) ?
						t.voltage_low_uv :
						t.voltage_high_uv,
					1000);
			return 0;
		case hwmon_curr:
			is_warn = (attr == hwmon_curr_min ||
				   attr == hwmon_curr_max) &&
				  (t.warn_valid & BOB_TELEM_F_BIAS);
			if (is_warn)
				*val = DIV_ROUND_CLOSEST(
					attr == hwmon_curr_min ?
						t.bias_warn_low_ua :
						t.bias_warn_high_ua,
					1000);
			else
				*val = DIV_ROUND_CLOSEST(
					(attr == hwmon_curr_min ||
					 attr == hwmon_curr_lcrit) ?
						t.bias_low_ua :
						t.bias_high_ua,
					1000);
			return 0;
		case hwmon_power:
			if (channel) {
				is_warn = (attr == hwmon_power_min ||
					   attr == hwmon_power_max) &&
					  (t.warn_valid & BOB_TELEM_F_RX_POWER);
				if (is_warn)
					*val = DIV_ROUND_CLOSEST(
						attr == hwmon_power_min ?
							t.rx_power_warn_low_nw :
							t.rx_power_warn_high_nw,
						1000);
				else
					*val = DIV_ROUND_CLOSEST(
						(attr == hwmon_power_min ||
						 attr == hwmon_power_lcrit) ?
							t.rx_power_low_nw :
							t.rx_power_high_nw,
						1000);
			} else {
				is_warn = (attr == hwmon_power_min ||
					   attr == hwmon_power_max) &&
					  (t.warn_valid & BOB_TELEM_F_TX_POWER);
				if (is_warn)
					*val = DIV_ROUND_CLOSEST(
						attr == hwmon_power_min ?
							t.tx_power_warn_low_nw :
							t.tx_power_warn_high_nw,
						1000);
				else
					*val = DIV_ROUND_CLOSEST(
						(attr == hwmon_power_min ||
						 attr == hwmon_power_lcrit) ?
							t.tx_power_low_nw :
							t.tx_power_high_nw,
						1000);
			}
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	}

	ret = bob_get_telemetry(bob, &telem);
	if (ret)
		return ret;

	if (bob_hwmon_is_alarm(type, attr)) {
		bool is_crit = false;
		u32 bit = 0;
		u32 flags;

		switch (type) {
		case hwmon_temp:
			is_crit = (attr == hwmon_temp_lcrit_alarm ||
				   attr == hwmon_temp_crit_alarm);
			bit = (attr == hwmon_temp_min_alarm ||
			       attr == hwmon_temp_lcrit_alarm) ?
				      BOB_ALARM_TEMP_LOW :
				      BOB_ALARM_TEMP_HIGH;
			break;
		case hwmon_in:
			is_crit = (attr == hwmon_in_lcrit_alarm ||
				   attr == hwmon_in_crit_alarm);
			bit = (attr == hwmon_in_min_alarm ||
			       attr == hwmon_in_lcrit_alarm) ?
				      BOB_ALARM_VOLTAGE_LOW :
				      BOB_ALARM_VOLTAGE_HIGH;
			break;
		case hwmon_curr:
			is_crit = (attr == hwmon_curr_lcrit_alarm ||
				   attr == hwmon_curr_crit_alarm);
			bit = (attr == hwmon_curr_min_alarm ||
			       attr == hwmon_curr_lcrit_alarm) ?
				      BOB_ALARM_TX_BIAS_LOW :
				      BOB_ALARM_TX_BIAS_HIGH;
			break;
		case hwmon_power:
			is_crit = (attr == hwmon_power_lcrit_alarm ||
				   attr == hwmon_power_crit_alarm);
			if (channel)
				bit = (attr == hwmon_power_min_alarm ||
				       attr == hwmon_power_lcrit_alarm) ?
					      BOB_ALARM_RX_POWER_LOW :
					      BOB_ALARM_RX_POWER_HIGH;
			else
				bit = (attr == hwmon_power_min_alarm ||
				       attr == hwmon_power_lcrit_alarm) ?
					      BOB_ALARM_TX_POWER_LOW :
					      BOB_ALARM_TX_POWER_HIGH;
			break;
		default:
			return -EOPNOTSUPP;
		}

		if (!is_crit && (telem.valid & BOB_TELEM_F_WARNINGS))
			flags = telem.warnings;
		else if (telem.valid & BOB_TELEM_F_ALARMS)
			flags = telem.alarms;
		else
			return -ENODATA;

		*val = !!(flags & bit);
		return 0;
	}

	switch (type) {
	case hwmon_temp:
		if (channel) {
			if (!(telem.valid & BOB_TELEM_F_BOSA_TEMP))
				return -ENODATA;
			*val = telem.bosa_temp_mc;
		} else {
			if (!(telem.valid & BOB_TELEM_F_TEMP))
				return -ENODATA;
			*val = telem.temp_mc;
		}
		return 0;
	case hwmon_in:
		if (!(telem.valid & BOB_TELEM_F_VOLTAGE))
			return -ENODATA;
		*val = DIV_ROUND_CLOSEST(telem.voltage_uv, 1000);
		return 0;
	case hwmon_curr:
		if (!(telem.valid & BOB_TELEM_F_BIAS))
			return -ENODATA;
		*val = DIV_ROUND_CLOSEST(telem.bias_ua, 1000);
		return 0;
	case hwmon_power:
		if (channel) {
			if (!(telem.valid & BOB_TELEM_F_RX_POWER))
				return -ENODATA;
			*val = DIV_ROUND_CLOSEST(telem.rx_power_nw, 1000);
		} else {
			if (!(telem.valid & BOB_TELEM_F_TX_POWER))
				return -ENODATA;
			*val = DIV_ROUND_CLOSEST(telem.tx_power_nw, 1000);
		}
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static const struct hwmon_channel_info *const bob_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp,
			   HWMON_T_INPUT | HWMON_T_LABEL | HWMON_T_MIN |
			   HWMON_T_MAX | HWMON_T_LCRIT | HWMON_T_CRIT |
			   HWMON_T_MIN_ALARM | HWMON_T_MAX_ALARM |
			   HWMON_T_LCRIT_ALARM | HWMON_T_CRIT_ALARM,
			   HWMON_T_INPUT | HWMON_T_LABEL),
	HWMON_CHANNEL_INFO(in,
			   HWMON_I_INPUT | HWMON_I_LABEL | HWMON_I_MIN |
			   HWMON_I_MAX | HWMON_I_LCRIT | HWMON_I_CRIT |
			   HWMON_I_MIN_ALARM | HWMON_I_MAX_ALARM |
			   HWMON_I_LCRIT_ALARM | HWMON_I_CRIT_ALARM),
	HWMON_CHANNEL_INFO(curr,
			   HWMON_C_INPUT | HWMON_C_LABEL | HWMON_C_MIN |
			   HWMON_C_MAX | HWMON_C_LCRIT | HWMON_C_CRIT |
			   HWMON_C_MIN_ALARM | HWMON_C_MAX_ALARM |
			   HWMON_C_LCRIT_ALARM | HWMON_C_CRIT_ALARM),
	HWMON_CHANNEL_INFO(power,
			   HWMON_P_INPUT | HWMON_P_LABEL | HWMON_P_MIN |
			   HWMON_P_MAX | HWMON_P_LCRIT | HWMON_P_CRIT |
			   HWMON_P_MIN_ALARM | HWMON_P_MAX_ALARM |
			   HWMON_P_LCRIT_ALARM | HWMON_P_CRIT_ALARM,
			   HWMON_P_INPUT | HWMON_P_LABEL | HWMON_P_MIN |
			   HWMON_P_MAX | HWMON_P_LCRIT | HWMON_P_CRIT |
			   HWMON_P_MIN_ALARM | HWMON_P_MAX_ALARM |
			   HWMON_P_LCRIT_ALARM | HWMON_P_CRIT_ALARM),
	NULL
};

static const struct hwmon_ops bob_hwmon_ops = {
	.is_visible = bob_hwmon_is_visible,
	.read = bob_hwmon_read,
	.read_string = bob_hwmon_read_string,
};

static const struct hwmon_chip_info bob_hwmon_chip_info = {
	.ops = &bob_hwmon_ops,
	.info = bob_hwmon_info,
};

struct device *devm_bob_hwmon_register(struct bob_device *bob)
{
	struct device *provider = bob_get_provider(bob);
	const struct bob_desc *desc = bob_get_desc(bob);
	char *name;

	if (!bob || !provider || !desc)
		return ERR_PTR(-EINVAL);

	if (!(desc->capabilities & (BOB_CAP_TEMP | BOB_CAP_BOSA_TEMP |
				    BOB_CAP_VOLTAGE | BOB_CAP_BIAS |
				    BOB_CAP_TX_POWER | BOB_CAP_RX_POWER)))
		return NULL;

	name = devm_hwmon_sanitize_name(provider, desc->name);
	if (IS_ERR(name))
		return ERR_CAST(name);

	return devm_hwmon_device_register_with_info(provider, name, bob,
						    &bob_hwmon_chip_info, NULL);
}
EXPORT_SYMBOL_GPL(devm_bob_hwmon_register);
