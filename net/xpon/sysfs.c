// SPDX-License-Identifier: GPL-2.0-only
/*
 * 1:1 Sysfs mirror (/sys/class/xpon/xponN/) and Sysfs Agent.
 *
 * Exposes every config knob, global HW/SW state, optical DDMI, global and
 * per-port encryption status, ITU-T (PLOAM/T-CONTs/GEMs), IEEE (EPON/LLIDs),
 * OMCI, OAM, UNIs, endpoints, rules, and the shell-friendly Sysfs Agent
 * (agent/omci_rx, agent/omci_tx, agent/oam_rx, agent/oam_tx with poll()).
 */

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include "internal.h"

struct class xpon_class = {
	.name = "xpon",
};

static inline struct xpon_device *dev_to_xpon(struct device *dev)
{
	return dev_get_drvdata(dev);
}

/* ---------------- Root Attributes ---------------- */

static ssize_t mode_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	struct xpon_link_mode m;

	xpon_device_get_mode(xpon, &m);
	return sysfs_emit(buf, "%s %u/%u\n", xpon_tech_name(m.tech),
			  m.rx_rate_mbps, m.tx_rate_mbps);
}

static ssize_t mode_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	struct xpon_link_mode m;
	int ret;

	ret = xpon_parse_mode_string(buf, &m);
	if (ret)
		return ret;
	ret = xpon_set_mode(xpon, &m);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(mode);

static ssize_t available_modes_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	ssize_t len = 0;
	size_t i;

	mutex_lock(&xpon->mode_lock);
	for (i = 0; i < xpon->num_avail_modes; i++) {
		len += sysfs_emit_at(buf, len, "%s %u/%u\n",
				     xpon_tech_name(xpon->avail_modes[i].tech),
				     xpon->avail_modes[i].rx_rate_mbps,
				     xpon->avail_modes[i].tx_rate_mbps);
	}
	mutex_unlock(&xpon->mode_lock);
	return len;
}
static DEVICE_ATTR_RO(available_modes);

static struct attribute *xpon_root_attrs[] = {
	&dev_attr_mode.attr,
	&dev_attr_available_modes.attr,
	NULL,
};

static const struct attribute_group xpon_root_group = {
	.attrs = xpon_root_attrs,
};

/* ---------------- config/ (1:1 with Netlink) ---------------- */

static ssize_t cfg_str_show(struct xpon_device *xpon, u16 key, char *buf)
{
	char val[XPON_MAX_CONFIG_LEN + 1] = {};
	size_t len = XPON_MAX_CONFIG_LEN;
	u8 src;
	int ret;

	ret = xpon_config_get(xpon, key, val, &len, &src);
	if (ret)
		return ret;
	val[min_t(size_t, len, XPON_MAX_CONFIG_LEN)] = '\0';
	return sysfs_emit(buf, "%s\n", val);
}

static ssize_t cfg_str_store(struct xpon_device *xpon, u16 key,
			     const char *buf, size_t count)
{
	char tmp[XPON_MAX_CONFIG_LEN + 1];
	size_t len = min_t(size_t, count, XPON_MAX_CONFIG_LEN);
	int ret;

	memcpy(tmp, buf, len);
	tmp[len] = '\0';
	strim(tmp);
	ret = xpon_config_set(xpon, key, tmp, strlen(tmp), XPON_CFG_SRC_SYSFS);
	return ret ? ret : count;
}

static ssize_t cfg_bool_show(struct xpon_device *xpon, u16 key, char *buf)
{
	u8 v = 0;
	size_t len = sizeof(v);
	int ret = xpon_config_get(xpon, key, &v, &len, NULL);

	return ret ? ret : sysfs_emit(buf, "%u\n", v);
}

static ssize_t cfg_bool_store(struct xpon_device *xpon, u16 key,
			      const char *buf, size_t count)
{
	bool b;
	u8 v;
	int ret;

	ret = kstrtobool(buf, &b);
	if (ret)
		return ret;
	v = b ? 1 : 0;
	ret = xpon_config_set(xpon, key, &v, sizeof(v), XPON_CFG_SRC_SYSFS);
	return ret ? ret : count;
}

static ssize_t onu_type_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	u8 v = 0;
	size_t len = sizeof(v);

	xpon_config_get(xpon, XPON_CFG_ONU_TYPE, &v, &len, NULL);
	return sysfs_emit(buf, "%s\n", xpon_onu_type_name(v));
}

static ssize_t onu_type_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	u8 v;
	int ret;

	if (sysfs_streq(buf, "sfu"))
		v = XPON_ONU_TYPE_SFU;
	else if (sysfs_streq(buf, "hgu"))
		v = XPON_ONU_TYPE_HGU;
	else if (sysfs_streq(buf, "mdu"))
		v = XPON_ONU_TYPE_MDU;
	else if (sysfs_streq(buf, "sbu"))
		v = XPON_ONU_TYPE_SBU;
	else if (sysfs_streq(buf, "mtu"))
		v = XPON_ONU_TYPE_MTU;
	else if (sysfs_streq(buf, "cbu"))
		v = XPON_ONU_TYPE_CBU;
	else if (kstrtou8(buf, 0, &v))
		return -EINVAL;

	ret = xpon_config_set(xpon, XPON_CFG_ONU_TYPE, &v, 1, XPON_CFG_SRC_SYSFS);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(onu_type);

static ssize_t serial_number_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	u8 sn[XPON_SN_LEN] = {};
	size_t len = sizeof(sn);

	xpon_config_get(xpon, XPON_CFG_SERIAL_NUMBER, sn, &len, NULL);
	return sysfs_emit(buf, "%c%c%c%c%02x%02x%02x%02x\n",
			  sn[0], sn[1], sn[2], sn[3],
			  sn[4], sn[5], sn[6], sn[7]);
}

static ssize_t serial_number_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	u8 sn[XPON_SN_LEN];
	char tmp[32];
	size_t slen = min_t(size_t, count, sizeof(tmp) - 1);
	int ret;

	memcpy(tmp, buf, slen);
	tmp[slen] = '\0';
	strim(tmp);
	slen = strlen(tmp);

	if (slen == 12) {
		memcpy(sn, tmp, 4);
		if (hex2bin(&sn[4], &tmp[4], 4))
			return -EINVAL;
	} else if (slen == 16) {
		if (hex2bin(sn, tmp, 8))
			return -EINVAL;
	} else {
		return -EINVAL;
	}

	ret = xpon_config_set(xpon, XPON_CFG_SERIAL_NUMBER, sn, sizeof(sn),
			      XPON_CFG_SRC_SYSFS);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(serial_number);

static ssize_t vendor_id_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	return cfg_str_show(dev_to_xpon(dev), XPON_CFG_VENDOR_ID, buf);
}
static ssize_t vendor_id_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	return cfg_str_store(dev_to_xpon(dev), XPON_CFG_VENDOR_ID, buf, count);
}
static DEVICE_ATTR_RW(vendor_id);

static ssize_t password_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	return cfg_str_show(dev_to_xpon(dev), XPON_CFG_PASSWORD, buf);
}
static ssize_t password_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	return cfg_str_store(dev_to_xpon(dev), XPON_CFG_PASSWORD, buf, count);
}
static DEVICE_ATTR_RW(password);

static ssize_t reg_id_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	return cfg_str_show(dev_to_xpon(dev), XPON_CFG_REG_ID, buf);
}
static ssize_t reg_id_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	return cfg_str_store(dev_to_xpon(dev), XPON_CFG_REG_ID, buf, count);
}
static DEVICE_ATTR_RW(reg_id);

static ssize_t loid_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	return cfg_str_show(dev_to_xpon(dev), XPON_CFG_LOID, buf);
}
static ssize_t loid_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	return cfg_str_store(dev_to_xpon(dev), XPON_CFG_LOID, buf, count);
}
static DEVICE_ATTR_RW(loid);

static ssize_t loid_password_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	return cfg_str_show(dev_to_xpon(dev), XPON_CFG_LOID_PASSWORD, buf);
}
static ssize_t loid_password_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	return cfg_str_store(dev_to_xpon(dev), XPON_CFG_LOID_PASSWORD, buf, count);
}
static DEVICE_ATTR_RW(loid_password);

static ssize_t equipment_id_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return cfg_str_show(dev_to_xpon(dev), XPON_CFG_EQUIPMENT_ID, buf);
}
static ssize_t equipment_id_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	return cfg_str_store(dev_to_xpon(dev), XPON_CFG_EQUIPMENT_ID, buf, count);
}
static DEVICE_ATTR_RW(equipment_id);

static ssize_t hw_version_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	return cfg_str_show(dev_to_xpon(dev), XPON_CFG_HW_VERSION, buf);
}
static ssize_t hw_version_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	return cfg_str_store(dev_to_xpon(dev), XPON_CFG_HW_VERSION, buf, count);
}
static DEVICE_ATTR_RW(hw_version);

static ssize_t sw_version_0_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return cfg_str_show(dev_to_xpon(dev), XPON_CFG_SW_VERSION_0, buf);
}
static ssize_t sw_version_0_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	return cfg_str_store(dev_to_xpon(dev), XPON_CFG_SW_VERSION_0, buf, count);
}
static DEVICE_ATTR_RW(sw_version_0);

static ssize_t sw_version_1_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return cfg_str_show(dev_to_xpon(dev), XPON_CFG_SW_VERSION_1, buf);
}
static ssize_t sw_version_1_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	return cfg_str_store(dev_to_xpon(dev), XPON_CFG_SW_VERSION_1, buf, count);
}
static DEVICE_ATTR_RW(sw_version_1);

static ssize_t omcc_version_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	u8 v = 0;
	size_t len = sizeof(v);

	xpon_config_get(dev_to_xpon(dev), XPON_CFG_OMCC_VERSION, &v, &len, NULL);
	return sysfs_emit(buf, "0x%02x\n", v);
}
static ssize_t omcc_version_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	u8 v;
	int ret;

	if (kstrtou8(buf, 0, &v))
		return -EINVAL;
	ret = xpon_config_set(dev_to_xpon(dev), XPON_CFG_OMCC_VERSION, &v, 1,
			      XPON_CFG_SRC_SYSFS);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(omcc_version);

static ssize_t veip_slot_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	u8 v = XPON_VEIP_SLOT_AUTO;
	size_t len = sizeof(v);

	xpon_config_get(dev_to_xpon(dev), XPON_CFG_VEIP_SLOT, &v, &len, NULL);
	if (v == XPON_VEIP_SLOT_AUTO)
		return sysfs_emit(buf, "auto\n");
	return sysfs_emit(buf, "0x%02x\n", v);
}

static ssize_t veip_slot_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	u16 raw;
	u8 v;
	int ret;

	if (sysfs_streq(buf, "auto")) {
		v = XPON_VEIP_SLOT_AUTO;
	} else {
		if (kstrtou16(buf, 0, &raw))
			return -EINVAL;
		if (!xpon_omci_parse_veip_slot(raw, &v))
			return -EINVAL;
	}

	ret = xpon_config_set(dev_to_xpon(dev), XPON_CFG_VEIP_SLOT, &v, 1,
			      XPON_CFG_SRC_SYSFS);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(veip_slot);

static int parse_olt_profile_name(const char *buf, bool allow_auto, u8 *out)
{
	if (allow_auto && sysfs_streq(buf, "auto"))
		*out = XPON_OLT_PROFILE_AUTO;
	else if (!allow_auto &&
		 (sysfs_streq(buf, "none") || sysfs_streq(buf, "unspecified") ||
		  sysfs_streq(buf, "off")))
		*out = XPON_OLT_PROFILE_UNSPEC;
	else if (sysfs_streq(buf, "generic"))
		*out = XPON_OLT_PROFILE_GENERIC;
	else if (sysfs_streq(buf, "nokia-alcl") || sysfs_streq(buf, "nokia"))
		*out = XPON_OLT_PROFILE_NOKIA_ALCL;
	else if (sysfs_streq(buf, "dasan"))
		*out = XPON_OLT_PROFILE_DASAN;
	else if (sysfs_streq(buf, "huawei"))
		*out = XPON_OLT_PROFILE_HUAWEI;
	else if (sysfs_streq(buf, "fiberhome"))
		*out = XPON_OLT_PROFILE_FIBERHOME;
	else if (sysfs_streq(buf, "zte"))
		*out = XPON_OLT_PROFILE_ZTE;
	else if (sysfs_streq(buf, "adtran"))
		*out = XPON_OLT_PROFILE_ADTRAN;
	else if (sysfs_streq(buf, "bt-pon") || sysfs_streq(buf, "btpon"))
		*out = XPON_OLT_PROFILE_BT_PON;
	else if (sysfs_streq(buf, "genexis"))
		*out = XPON_OLT_PROFILE_GENEXIS;
	else if (sysfs_streq(buf, "tp-link") || sysfs_streq(buf, "tplink"))
		*out = XPON_OLT_PROFILE_TPLINK;
	else if (sysfs_streq(buf, "zyxel"))
		*out = XPON_OLT_PROFILE_ZYXEL;
	else if (kstrtou8(buf, 0, out))
		return -EINVAL;
	return 0;
}

static ssize_t olt_profile_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	u8 v = 0;
	size_t len = sizeof(v);

	xpon_config_get(dev_to_xpon(dev), XPON_CFG_OLT_PROFILE, &v, &len, NULL);
	return sysfs_emit(buf, "%s\n", xpon_omci_profile_name(v));
}
static ssize_t olt_profile_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	u8 v;
	int ret;

	ret = parse_olt_profile_name(buf, true, &v);
	if (ret)
		return ret;
	ret = xpon_config_set(dev_to_xpon(dev), XPON_CFG_OLT_PROFILE, &v, 1,
			      XPON_CFG_SRC_SYSFS);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(olt_profile);

static ssize_t olt_profile_force_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	u8 v = 0;
	size_t len = sizeof(v);

	xpon_config_get(dev_to_xpon(dev), XPON_CFG_OLT_PROFILE_FORCE,
			&v, &len, NULL);
	return sysfs_emit(buf, "%s\n", xpon_omci_profile_name(v));
}
static ssize_t olt_profile_force_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	u8 v;
	int ret;

	ret = parse_olt_profile_name(buf, false, &v);
	if (ret)
		return ret;
	ret = xpon_config_set(dev_to_xpon(dev), XPON_CFG_OLT_PROFILE_FORCE,
			      &v, 1, XPON_CFG_SRC_SYSFS);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(olt_profile_force);

static ssize_t ctc_extension_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	return cfg_bool_show(dev_to_xpon(dev), XPON_CFG_CTC_EXTENSION, buf);
}
static ssize_t ctc_extension_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	return cfg_bool_store(dev_to_xpon(dev), XPON_CFG_CTC_EXTENSION, buf, count);
}
static DEVICE_ATTR_RW(ctc_extension);

static ssize_t dying_gasp_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return cfg_bool_show(dev_to_xpon(dev), XPON_CFG_DYING_GASP, buf);
}
static ssize_t dying_gasp_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	return cfg_bool_store(dev_to_xpon(dev), XPON_CFG_DYING_GASP, buf, count);
}
static DEVICE_ATTR_RW(dying_gasp);

static ssize_t omci_permissive_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	return cfg_bool_show(dev_to_xpon(dev), XPON_CFG_OMCI_PERMISSIVE, buf);
}
static ssize_t omci_permissive_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	return cfg_bool_store(dev_to_xpon(dev), XPON_CFG_OMCI_PERMISSIVE, buf, count);
}
static DEVICE_ATTR_RW(omci_permissive);

static ssize_t omci_fake_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	return cfg_bool_show(dev_to_xpon(dev), XPON_CFG_OMCI_FAKE, buf);
}
static ssize_t omci_fake_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	return cfg_bool_store(dev_to_xpon(dev), XPON_CFG_OMCI_FAKE, buf, count);
}
static DEVICE_ATTR_RW(omci_fake);

static struct attribute *xpon_config_attrs[] = {
	&dev_attr_onu_type.attr,
	&dev_attr_serial_number.attr,
	&dev_attr_vendor_id.attr,
	&dev_attr_password.attr,
	&dev_attr_reg_id.attr,
	&dev_attr_loid.attr,
	&dev_attr_loid_password.attr,
	&dev_attr_equipment_id.attr,
	&dev_attr_hw_version.attr,
	&dev_attr_sw_version_0.attr,
	&dev_attr_sw_version_1.attr,
	&dev_attr_omcc_version.attr,
	&dev_attr_veip_slot.attr,
	&dev_attr_olt_profile.attr,
	&dev_attr_olt_profile_force.attr,
	&dev_attr_ctc_extension.attr,
	&dev_attr_dying_gasp.attr,
	&dev_attr_omci_permissive.attr,
	&dev_attr_omci_fake.attr,
	NULL,
};

static const struct attribute_group xpon_config_group = {
	.name = "config",
	.attrs = xpon_config_attrs,
};

/* ---------------- state/ ---------------- */

static ssize_t hw_readiness_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	unsigned long flags;
	enum xpon_hw_readiness r;

	spin_lock_irqsave(&xpon->state_lock, flags);
	r = xpon->state.readiness;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return sysfs_emit(buf, "%s\n", xpon_readiness_name(r));
}
static DEVICE_ATTR_RO(hw_readiness);

static ssize_t registration_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	unsigned long flags;
	enum xpon_registration_state s;

	spin_lock_irqsave(&xpon->state_lock, flags);
	s = xpon->state.registration;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return sysfs_emit(buf, "%s\n", xpon_registration_name(s));
}
static DEVICE_ATTR_RO(registration);

static ssize_t carrier_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	unsigned long flags;
	bool c;

	spin_lock_irqsave(&xpon->state_lock, flags);
	c = xpon->state.carrier;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return sysfs_emit(buf, "%u\n", c);
}
static DEVICE_ATTR_RO(carrier);

static ssize_t signal_detect_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	unsigned long flags;
	bool sd;

	spin_lock_irqsave(&xpon->state_lock, flags);
	sd = xpon->state.signal_detect;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return sysfs_emit(buf, "%u\n", sd);
}
static DEVICE_ATTR_RO(signal_detect);

static ssize_t los_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	unsigned long flags;
	bool los;

	spin_lock_irqsave(&xpon->state_lock, flags);
	los = xpon->state.los;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return sysfs_emit(buf, "%u\n", los);
}
static DEVICE_ATTR_RO(los);

static ssize_t rogue_onu_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	unsigned long flags;
	bool rogue;

	spin_lock_irqsave(&xpon->state_lock, flags);
	rogue = xpon->state.rogue_onu;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return sysfs_emit(buf, "%u\n", rogue);
}
static ssize_t rogue_onu_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	int ret;

	if (!sysfs_streq(buf, "0") && !sysfs_streq(buf, "rearm"))
		return -EINVAL;

	ret = xpon_clear_rogue_onu(xpon);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(rogue_onu);

static ssize_t gpon_alarms_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	unsigned long flags;
	u32 alarms;

	spin_lock_irqsave(&xpon->state_lock, flags);
	alarms = xpon->state.gpon_alarms;
	spin_unlock_irqrestore(&xpon->state_lock, flags);
	return sysfs_emit(buf, "0x%x\n", alarms);
}
static DEVICE_ATTR_RO(gpon_alarms);

static struct attribute *xpon_state_attrs[] = {
	&dev_attr_hw_readiness.attr,
	&dev_attr_registration.attr,
	&dev_attr_carrier.attr,
	&dev_attr_signal_detect.attr,
	&dev_attr_los.attr,
	&dev_attr_rogue_onu.attr,
	&dev_attr_gpon_alarms.attr,
	NULL,
};

static const struct attribute_group xpon_state_group = {
	.name = "state",
	.attrs = xpon_state_attrs,
};

/* ---------------- hw/ (superframes, EqD, ToD, FEC, PM) ---------------- */

static ssize_t superframe_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct xpon_hw_status hw = {};

	xpon_status_get_hw(dev_to_xpon(dev), &hw, NULL, NULL);
	return sysfs_emit(buf, "%llu\n", hw.superframe);
}
static DEVICE_ATTR_RO(superframe);

static ssize_t onu_id_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct xpon_hw_status hw = {};

	xpon_status_get_hw(dev_to_xpon(dev), &hw, NULL, NULL);
	return sysfs_emit(buf, "%u\n", hw.onu_id);
}
static DEVICE_ATTR_RO(onu_id);

static ssize_t eqd_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct xpon_hw_status hw = {};

	xpon_status_get_hw(dev_to_xpon(dev), &hw, NULL, NULL);
	return sysfs_emit(buf, "%u\n", hw.eqd);
}
static DEVICE_ATTR_RO(eqd);

static ssize_t tod_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct xpon_hw_status hw = {};

	xpon_status_get_hw(dev_to_xpon(dev), &hw, NULL, NULL);
	return sysfs_emit(buf, "synced=%u sf=%u sec=%llu nsec=%u\n",
			  hw.tod_synced, hw.tod.superframe,
			  hw.tod.seconds, hw.tod.nanoseconds);
}

static ssize_t tod_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct xpon_tod tod = {};
	int ret;

	if (sscanf(buf, "%u %llu %u", &tod.superframe, &tod.seconds,
		   &tod.nanoseconds) != 3)
		return -EINVAL;

	ret = xpon_set_tod(dev_to_xpon(dev), &tod);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(tod);

static ssize_t fec_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct xpon_phy_status pst = {};
	struct xpon_phy_stats pm = {};

	xpon_status_get_hw(dev_to_xpon(dev), NULL, &pst, &pm);
	return sysfs_emit(buf, "ds=%u us=%u corr_bytes=%u corr_cw=%u uncorr_cw=%u total_cw=%u\n",
			  pst.fec_ds, pst.fec_us, pm.fec_corrected_bytes,
			  pm.fec_corrected_cw, pm.fec_uncorrectable_cw,
			  pm.fec_total_cw);
}
static DEVICE_ATTR_RO(fec);

static ssize_t counters_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct xpon_hw_status hw = {};
	struct xpon_phy_stats pm = {};

	xpon_status_get_hw(dev_to_xpon(dev), &hw, NULL, &pm);
	return sysfs_emit(buf,
			  "rx_frames=%llu tx_frames=%llu bip=%u crc_err=%llu hec_err=%llu lof=%u fifo_err=%u"
			  " hec_1bit=%u hec_2bit=%u hec_uc=%u phy_frames=%llu\n",
			  hw.rx_frames ? hw.rx_frames : pm.rx_frames,
			  hw.tx_frames ? hw.tx_frames : (u64)pm.tx_frames,
			  pm.bip_errors, hw.rx_crc_errors, hw.rx_hec_errors,
			  pm.rx_lof, hw.fifo_errors, hw.rx_hec_1bit,
			  hw.rx_hec_2bit, hw.rx_hec_uc, (u64)pm.rx_frames);
}
static DEVICE_ATTR_RO(counters);

static struct attribute *xpon_hw_attrs[] = {
	&dev_attr_superframe.attr,
	&dev_attr_onu_id.attr,
	&dev_attr_eqd.attr,
	&dev_attr_tod.attr,
	&dev_attr_fec.attr,
	&dev_attr_counters.attr,
	NULL,
};

static const struct attribute_group xpon_hw_group = {
	.name = "hw",
	.attrs = xpon_hw_attrs,
};

/* ---------------- telemetry/ ---------------- */

static ssize_t summary_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct xpon_optical_telemetry t = {};
	int ret = xpon_optical_get_telemetry(dev_to_xpon(dev), &t);

	if (ret)
		return ret;
	return sysfs_emit(buf,
			  "temp_mc=%d bosa_temp_mc=%d voltage_uv=%u bias_ua=%u tx_nw=%u rx_nw=%u alarms=0x%x los=%u tx_fault=%u rogue=%u\n",
			  t.temp_mc, t.bosa_temp_mc, t.voltage_uv, t.bias_ua,
			  t.tx_power_nw, t.rx_power_nw, t.alarms,
			  t.los, t.tx_fault, t.rogue_onu);
}
static DEVICE_ATTR_RO(summary);

static struct attribute *xpon_telemetry_attrs[] = {
	&dev_attr_summary.attr,
	NULL,
};

static const struct attribute_group xpon_telemetry_group = {
	.name = "telemetry",
	.attrs = xpon_telemetry_attrs,
};

/* ---------------- crypto/ (global + per-port) ---------------- */

static ssize_t crypto_status_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct xpon_crypto_status cs = {};

	xpon_status_get_crypto(dev_to_xpon(dev), &cs);
	return sysfs_emit(buf,
			  "mode=%s state=%s key_index=%u switch_sf=%u exchanges=%u ploam_ik=%u omcc_ik=%u\n",
			  xpon_crypto_mode_name(cs.mode),
			  xpon_crypto_state_name(cs.state),
			  cs.active_key_index, cs.key_switch_superframe,
			  cs.key_exchanges, cs.ploam_ik_active,
			  cs.omcc_ik_active);
}
static DEVICE_ATTR(status, 0444, crypto_status_show, NULL);

static ssize_t crypto_ports_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	struct xpon_gem_info *g;
	unsigned long idx;
	ssize_t len = 0;
	int i;

	mutex_lock(&xpon->prov_lock);
	xa_for_each(&xpon->gems, idx, g) {
		len += sysfs_emit_at(buf, len,
				     "gem=%u status=%s mode=%s dir=%u key_index=%u\n",
				     g->gem_port_id,
				     xpon_crypto_state_name(g->crypto.status),
				     xpon_crypto_mode_name(g->crypto.mode),
				     g->crypto.direction, g->crypto.key_index);
	}
	for (i = 0; i < XPON_MAX_LLIDS_SW; i++) {
		struct xpon_llid_info *l = &xpon->llids[i];

		if (!l->link_id)
			continue;
		len += sysfs_emit_at(buf, len,
				     "llid=%u status=%s mode=%s dir=%u key_index=%u\n",
				     l->llid,
				     xpon_crypto_state_name(l->crypto.status),
				     xpon_crypto_mode_name(l->crypto.mode),
				     l->crypto.direction, l->crypto.key_index);
	}
	mutex_unlock(&xpon->prov_lock);
	return len;
}
static DEVICE_ATTR(ports, 0444, crypto_ports_show, NULL);

static struct attribute *xpon_crypto_attrs[] = {
	&dev_attr_status.attr,
	&dev_attr_ports.attr,
	NULL,
};

static const struct attribute_group xpon_crypto_group = {
	.name = "crypto",
	.attrs = xpon_crypto_attrs,
};

/* ---------------- itu/ (PLOAM, T-CONTs, GEM ports) ---------------- */

static ssize_t ploam_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct xpon_ploam_status ps = {};

	xpon_ploam_get_status(dev_to_xpon(dev), &ps);
	return sysfs_emit(buf,
			  "state=O%u onu_id=%u eqd=%u to1_fails=%u rx=%u tx=%u drops=%u rejected=%u key_exch=%u key_sf=%u key_idx=%u\n",
			  ps.state, ps.onu_id, ps.eqd, ps.to1_failures,
			  ps.rx_messages, ps.tx_messages, ps.rx_drops,
			  ps.rx_rejected, ps.key_exchanges,
			  ps.key_switch_superframe, ps.active_key_index);
}
static DEVICE_ATTR_RO(ploam);

static ssize_t tconts_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	struct xpon_tcont_info *tc;
	unsigned long idx;
	ssize_t len = 0;

	mutex_lock(&xpon->prov_lock);
	xa_for_each(&xpon->tconts, idx, tc) {
		len += sysfs_emit_at(buf, len,
				     "alloc=%u me=0x%04x slot=%u policy=%u hw_active=%u gems=%u\n",
				     tc->alloc_id, tc->me_id, tc->hw_slot,
				     tc->policy, tc->hw_active, tc->gem_count);
	}
	mutex_unlock(&xpon->prov_lock);
	return len;
}
static DEVICE_ATTR_RO(tconts);

static ssize_t gems_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	struct xpon_gem_info *g;
	unsigned long idx;
	ssize_t len = 0;

	mutex_lock(&xpon->prov_lock);
	xa_for_each(&xpon->gems, idx, g) {
		struct xpon_port_stats st = g->stats;

		if (xpon->ops->get_gem_stats)
			xpon->ops->get_gem_stats(xpon, g->gem_port_id, &st);
		len += sysfs_emit_at(buf, len,
				     "gem=%u me=0x%04x tcont=%u tcont_me=0x%04x dir=%s type=%s crypto=%s(%s) hw=%u ifindex=%d rx_pkts=%llu tx_pkts=%llu\n",
				     g->gem_port_id, g->me_id, g->tcont_alloc_id,
				     g->tcont_me_id,
				     xpon_gem_dir_name(g->direction),
				     xpon_gem_type_name(g->type),
				     xpon_crypto_state_name(g->crypto.status),
				     xpon_crypto_mode_name(g->crypto.mode),
				     g->hw_active, g->endpoint_ifindex,
				     st.rx_packets, st.tx_packets);
	}
	mutex_unlock(&xpon->prov_lock);
	return len;
}
static DEVICE_ATTR_RO(gems);

static struct attribute *xpon_itu_attrs[] = {
	&dev_attr_ploam.attr,
	&dev_attr_tconts.attr,
	&dev_attr_gems.attr,
	NULL,
};

static const struct attribute_group xpon_itu_group = {
	.name = "itu",
	.attrs = xpon_itu_attrs,
};

/* ---------------- epon/ ---------------- */

static ssize_t llids_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	ssize_t len = 0;
	int i;

	for (i = 0; i < XPON_MAX_LLIDS_SW; i++) {
		struct xpon_llid_info snap;
		struct xpon_port_stats st = {};

		mutex_lock(&xpon->prov_lock);
		snap = xpon->llids[i];
		mutex_unlock(&xpon->prov_lock);

		if (!snap.link_id)
			continue;
		if (xpon->ops->get_llid_stats)
			xpon->ops->get_llid_stats(xpon, snap.link_id, &st);
		len += sysfs_emit_at(buf, len,
				     "link=%u llid=0x%04x mac=%pM state=%u admin=%u rtt=%u drift=%u crypto=%s rx_oam=%llu tx_oam=%llu rx_pkts=%llu rx_bytes=%llu tx_pkts=%llu tx_bytes=%llu\n",
				     snap.link_id, snap.llid, snap.mac_addr,
				     snap.state, snap.admin_enabled,
				     snap.rtt_tq, snap.time_drift,
				     xpon_crypto_state_name(snap.crypto.status),
				     snap.rx_oam, snap.tx_oam,
				     st.rx_packets, st.rx_bytes,
				     st.tx_packets, st.tx_bytes);
	}
	return len;
}
static DEVICE_ATTR_RO(llids);

static struct attribute *xpon_epon_attrs[] = {
	&dev_attr_llids.attr,
	NULL,
};

static const struct attribute_group xpon_epon_group = {
	.name = "epon",
	.attrs = xpon_epon_attrs,
};

/* ---------------- omci/ (separate status + MIB dump + ctl) ---------------- */

static ssize_t omci_status_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct xpon_omci_status st = {};
	char veip_slot[8] = "none";
	char veip_port[8] = "none";

	xpon_omci_get_status(dev_to_xpon(dev), &st);
	if (xpon_omci_veip_slot_valid(st.veip_slot_effective)) {
		snprintf(veip_slot, sizeof(veip_slot), "0x%02x",
			 st.veip_slot_effective);
		snprintf(veip_port, sizeof(veip_port), "0x%04x",
			 xpon_omci_veip_port_id(st.veip_slot_effective));
	}
	return sysfs_emit(buf,
			  "owner=%s channel_up=%u operational=%u onu_id=%u omcc=%u mib_sync=%u mib_objects=%u profile=%s quirks=0x%x veip_slot=%s veip_port=%s olt_vendor=%s rx=%llu tx=%llu rsp=%llu dup=%llu unsup=%llu fake=%llu\n",
			  xpon_ctrl_owner_name(st.owner), st.channel_up,
			  st.operational, st.onu_id, st.omcc_gem_port,
			  st.mib_sync, st.mib_objects,
			  xpon_omci_profile_name(st.profile_effective),
			  st.profile_quirks,
			  veip_slot, veip_port,
			  st.olt_g.valid ? st.olt_g.vendor_id : "none",
			  st.rx_packets, st.tx_packets, st.responses,
			  st.duplicates, st.unsupported, st.fake_responses);
}
static DEVICE_ATTR(omci_status, 0444, omci_status_show, NULL);

/* Binary attributes: the MIB text outgrows PAGE_SIZE and is read in slices. */
static ssize_t omci_text_read(struct kobject *kobj, char *buf, loff_t off,
			      size_t count, bool rules)
{
	struct device *dev = kobj_to_dev(kobj);
	size_t len;
	char *text = xpon_omci_mib_dump_text(dev_to_xpon(dev), rules, &len);
	ssize_t ret = 0;

	if (text && off < len) {
		ret = min_t(size_t, count, len - off);
		memcpy(buf, text + off, ret);
	}
	kvfree(text);
	return ret;
}

static ssize_t mib_read(struct file *f, struct kobject *kobj,
			const struct bin_attribute *a, char *buf, loff_t off,
			size_t count)
{
	return omci_text_read(kobj, buf, off, count, false);
}
static const BIN_ATTR_RO(mib, 0);

static ssize_t ext_vlan_read(struct file *f, struct kobject *kobj,
			     const struct bin_attribute *a, char *buf,
			     loff_t off, size_t count)
{
	return omci_text_read(kobj, buf, off, count, true);
}
static const BIN_ATTR_RO(ext_vlan, 0);

static ssize_t omci_ctl_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	int ret = xpon_omci_ctl_cmd(dev_to_xpon(dev), buf);

	return ret ? ret : count;
}
static DEVICE_ATTR(ctl, 0200, NULL, omci_ctl_store);

static struct attribute *xpon_omci_attrs[] = {
	&dev_attr_omci_status.attr,
	&dev_attr_ctl.attr,
	NULL,
};

static const struct bin_attribute *const xpon_omci_bin_attrs[] = {
	&bin_attr_mib,
	&bin_attr_ext_vlan,
	NULL,
};

static const struct attribute_group xpon_omci_group = {
	.name = "omci",
	.attrs = xpon_omci_attrs,
	.bin_attrs = xpon_omci_bin_attrs,
};

/* ---------------- oam/ (separate status + ctl) ---------------- */

static ssize_t oam_status_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct xpon_oam_status st = {};
	struct xpon_oam_link_status lst = {};

	xpon_oam_get_status(dev_to_xpon(dev), &st);
	xpon_oam_get_link_status(dev_to_xpon(dev), 1, &lst);
	return sysfs_emit(buf,
			  "owner=%s active=%u links=%u state=%u remote_oui=%02x:%02x:%02x ext=%s loid_auth=%u rx=%llu tx=%llu\n",
			  xpon_ctrl_owner_name(st.owner), st.active,
			  st.active_links, lst.state,
			  lst.remote_oui[0], lst.remote_oui[1], lst.remote_oui[2],
			  lst.ext_name ? lst.ext_name : "none",
			  lst.loid_authenticated, st.rx_packets, st.tx_packets);
}
static DEVICE_ATTR(oam_status, 0444, oam_status_show, NULL);

static ssize_t oam_ctl_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	int ret = xpon_oam_ctl_cmd(dev_to_xpon(dev), buf);

	return ret ? ret : count;
}
static DEVICE_ATTR(oam_ctl, 0200, NULL, oam_ctl_store);

static struct attribute *xpon_oam_attrs[] = {
	&dev_attr_oam_status.attr,
	&dev_attr_oam_ctl.attr,
	NULL,
};

static const struct attribute_group xpon_oam_group = {
	.name = "oam",
	.attrs = xpon_oam_attrs,
};

/* ---------------- tables (unis, endpoints, rules) ---------------- */

static ssize_t unis_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	ssize_t len = 0;
	int i;

	for (i = 0; i < xpon->uni_count; i++) {
		struct net_device *ndev = xpon_uni_get_netdev(xpon, i + 1);

		len += sysfs_emit_at(buf, len, "uni=%d netdev=%s ifindex=%d admin=%u\n",
				     i + 1, ndev ? ndev->name : "unbound",
				     ndev ? ndev->ifindex : 0,
				     xpon->unis[i].admin_enabled);
		dev_put(ndev);
	}
	return len;
}
static DEVICE_ATTR_RO(unis);

static ssize_t rules_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	struct xpon_rule *r;
	unsigned long idx;
	ssize_t len = 0;

	mutex_lock(&xpon->prov_lock);
	xa_for_each(&xpon->rules, idx, r) {
		len += sysfs_emit_at(buf, len,
				     "id=%u origin=%u dir=%u prio=%u uni=%u ani=%u wire=%u tcont=%u meter=%u offloaded=%u hw_flags=0x%x match_tags=%u match_vid=%u pop=%u push_vid=%u drop=%u\n",
				     r->id, r->origin, r->dir, r->priority,
				     r->uni_id, r->ani_id, r->wire_id,
				     r->tcont_alloc_id, r->meter_id,
				     r->offloaded, r->hw_flags,
				     r->match.tag_count, r->match.outer_vid,
				     r->action.pop_tags, r->action.new_outer_vid,
				     r->action.drop);
	}
	mutex_unlock(&xpon->prov_lock);
	return len;
}
static DEVICE_ATTR_RO(rules);

static ssize_t vlan_cfg_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	struct xpon_datapath_caps caps = {};
	struct xpon_vlan_cfg *cfg;
	ssize_t len = 0;
	int ret, i;

	cfg = kzalloc(sizeof(*cfg), GFP_KERNEL);
	if (!cfg)
		return -ENOMEM;

	xpon_datapath_get_caps(xpon, &caps);
	ret = xpon_vlan_get_cfg(xpon, cfg);
	if (ret) {
		kfree(cfg);
		return ret == -ENOENT ? 0 : ret;
	}

	len += sysfs_emit_at(buf, len,
			     "caps match=0x%llx act=0x%llx filter=0x%x\n",
			     caps.rule_match_caps, caps.rule_action_caps,
			     caps.filter_caps);
	len += sysfs_emit_at(buf, len,
			     "vlan_en=%u uni_flt_en=%u ani_map_en=%u ds_bcast_1n=%u pcp_mode=%u igmp_en=%u igmp_mode=%u igmp_tci=0x%04x\n",
			     cfg->vlan_enable, cfg->uni_filter_enable,
			     cfg->ani_map_enable, cfg->ds_bcast_1_to_n,
			     cfg->pcp_mode, cfg->igmp.enable, cfg->igmp.mode,
			     cfg->igmp.tci);
	len += sysfs_emit_at(buf, len,
			     "port=default in_tpid=0x%04x out_tpid=0x%04x ds_mode=%u ds_mask=0x%x ds_unmatch=%u def_rule=%u\n",
			     cfg->default_port_cfg.input_tpid,
			     cfg->default_port_cfg.output_tpid,
			     cfg->default_port_cfg.ds_mode,
			     cfg->default_port_cfg.ds_mode_mask,
			     cfg->default_port_cfg.ds_unmatch,
			     cfg->default_port_cfg.enable_default_rule);
	for (i = 0; i < min_t(int, xpon->uni_count, XPON_DP_MAX_UNIS); i++) {
		const struct xpon_vlan_port_cfg *p = &cfg->uni_port_cfg[i];

		if (!p->input_tpid && !p->output_tpid && !p->ds_mode &&
		    !p->ds_unmatch)
			continue;
		len += sysfs_emit_at(buf, len,
				     "port=uni%d in_tpid=0x%04x out_tpid=0x%04x ds_mode=%u ds_mask=0x%x ds_unmatch=%u def_rule=%u\n",
				     i + 1, p->input_tpid, p->output_tpid,
				     p->ds_mode, p->ds_mode_mask,
				     p->ds_unmatch, p->enable_default_rule);
	}
	len += sysfs_emit_at(buf, len, "dscp_map=");
	for (i = 0; i < XPON_DSCP_MAP_SIZE; i++)
		len += sysfs_emit_at(buf, len, "%u", cfg->dscp_map[i] & 0x7);
	len += sysfs_emit_at(buf, len, "\n");
	kfree(cfg);
	return len;
}
static DEVICE_ATTR_RO(vlan_cfg);

static ssize_t emit_vlan_filter_line(char *buf, ssize_t len, const char *type,
				     const struct xpon_vlan_filter *flt)
{
	u8 i;

	len += sysfs_emit_at(buf, len,
			     "type=%s id=%u frame=0x%x untag=%u tag=%u hw=0x%x n=%u list=",
			     type, flt->port_id, flt->frame_type,
			     flt->untagged_action, flt->tagged_action,
			     flt->hw_flags, flt->num_entries);
	for (i = 0; i < flt->num_entries && i < XPON_VLAN_FILTER_MAX_LIST; i++)
		len += sysfs_emit_at(buf, len, "%s0x%04x",
				     i ? "," : "", flt->tci_list[i]);
	return len + sysfs_emit_at(buf, len, "\n");
}

static ssize_t vlan_filters_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	struct xpon_vlan_filter flt;
	struct xpon_gem_info *g;
	u16 gem_ids[64], seen_ani[32];
	unsigned long idx;
	ssize_t len = 0;
	u16 id, max_uni = min_t(u16, max_t(u16, xpon->uni_count, 1), XPON_DP_MAX_UNIS);
	int n_gems = 0, n_ani = 0, i, j, k;

	for (id = 1; id <= max_uni; id++) {
		if (!xpon_vlan_filter_get(xpon, id, XPON_VLAN_FILTER_PORT_UNI, &flt))
			len = emit_vlan_filter_line(buf, len, "uni", &flt);
	}

	mutex_lock(&xpon->prov_lock);
	xa_for_each(&xpon->gems, idx, g) {
		if (n_gems >= ARRAY_SIZE(gem_ids))
			break;
		gem_ids[n_gems++] = g->gem_port_id;
	}
	mutex_unlock(&xpon->prov_lock);

	for (i = 0; i < n_gems; i++) {
		struct xpon_ani_map_entry amap = {};

		if (xpon_ani_map_get(xpon, gem_ids[i], &amap))
			continue;
		for (j = 0; j < amap.ani_count && j < XPON_GEM_MAX_ANIS; j++) {
			u16 aid = amap.ani_ids[j];
			bool dup = false;

			for (k = 0; k < n_ani; k++)
				if (seen_ani[k] == aid)
					dup = true;
			if (dup || n_ani >= ARRAY_SIZE(seen_ani))
				continue;
			seen_ani[n_ani++] = aid;
			if (!xpon_vlan_filter_get(xpon, aid,
						  XPON_VLAN_FILTER_PORT_ANI,
						  &flt))
				len = emit_vlan_filter_line(buf, len, "ani",
							    &flt);
		}
	}
	return len;
}
static DEVICE_ATTR_RO(vlan_filters);

static ssize_t mappings_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);
	struct xpon_gem_info *g;
	u16 gem_ids[64];
	unsigned long idx;
	ssize_t len = 0;
	int n_gems = 0, i;

	mutex_lock(&xpon->prov_lock);
	xa_for_each(&xpon->gems, idx, g) {
		if (n_gems >= ARRAY_SIZE(gem_ids))
			break;
		gem_ids[n_gems++] = g->gem_port_id;
	}
	mutex_unlock(&xpon->prov_lock);

	for (i = 0; i < n_gems; i++) {
		struct xpon_ani_map_entry amap = {};
		struct xpon_queue_map_rule qmap = {};
		struct xpon_ds_map_rule dmap = {};

		if (!xpon_ani_map_get(xpon, gem_ids[i], &amap) && amap.ani_count)
			len += sysfs_emit_at(buf, len,
					     "ani_map gem=%u ani_cnt=%u\n",
					     amap.gem_port_id, amap.ani_count);
		if (!xpon_queue_map_get(xpon, gem_ids[i], &qmap))
			len += sysfs_emit_at(buf, len,
					     "pq_map gem=%u alloc=%u mode=%u q=%u shape=%u/%u\n",
					     qmap.gem_port_id, qmap.alloc_id,
					     qmap.pq_mode, qmap.queue,
					     qmap.shaping_enable,
					     qmap.shaping_channel);
		if (!xpon_ds_map_get(xpon, gem_ids[i], &dmap))
			len += sysfs_emit_at(buf, len,
					     "ds_map gem=%u uni_mask=0x%x pq=%u q=%u meter=%u/%u\n",
					     dmap.gem_port_id, dmap.uni_mask,
					     dmap.pq_enable, dmap.queue,
					     dmap.meter_enable, dmap.meter_id);
	}
	for (i = 1; i <= min_t(int, xpon->uni_count, XPON_DP_MAX_UNIS); i++) {
		struct xpon_port_llid_map lmap = {};

		if (!xpon_port_llid_map_get(xpon, i, &lmap) && lmap.enable)
			len += sysfs_emit_at(buf, len,
					     "llid_map uni=%d def=%u mask=0x%x\n",
					     lmap.uni_id, lmap.default_llid,
					     lmap.llid_mask);
	}
	for (i = 1; i <= XPON_MAX_LLIDS_SW; i++) {
		struct xpon_llid_queue_cfg lq = {};

		if (!xpon_llid_queue_get(xpon, i, &lq) && lq.num_queues)
			len += sysfs_emit_at(buf, len,
					     "llid_q link=%u mode=%u sp=%u n=%u\n",
					     lq.link_id, lq.sched_mode,
					     lq.sp_queues, lq.num_queues);
	}
	return len;
}
static DEVICE_ATTR_RO(mappings);

static struct attribute *xpon_tables_attrs[] = {
	&dev_attr_unis.attr,
	&dev_attr_rules.attr,
	&dev_attr_vlan_cfg.attr,
	&dev_attr_vlan_filters.attr,
	&dev_attr_mappings.attr,
	NULL,
};

static const struct attribute_group xpon_tables_group = {
	.name = "tables",
	.attrs = xpon_tables_attrs,
};

/* ---------------- agent/ (Sysfs Agent for shell scripts) ---------------- */

static ssize_t owner_parse_store(struct xpon_ctrl_channel *ch,
				 const char *buf, size_t count)
{
	u8 owner;
	int ret;

	if (sysfs_streq(buf, "kernel"))
		owner = XPON_CTRL_OWNER_KERNEL;
	else if (sysfs_streq(buf, "sysfs"))
		owner = XPON_CTRL_OWNER_SYSFS;
	else
		return -EINVAL;

	ret = xpon_ctrl_set_owner(ch, owner, NULL, 0, true);
	return ret ? ret : count;
}

static ssize_t omci_owner_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);

	return sysfs_emit(buf, "%s\n",
			  xpon_ctrl_owner_name(READ_ONCE(xpon->omci_chan.owner)));
}
static ssize_t omci_owner_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	return owner_parse_store(&dev_to_xpon(dev)->omci_chan, buf, count);
}
static DEVICE_ATTR_RW(omci_owner);

static ssize_t oam_owner_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct xpon_device *xpon = dev_to_xpon(dev);

	return sysfs_emit(buf, "%s\n",
			  xpon_ctrl_owner_name(READ_ONCE(xpon->oam_chan.owner)));
}
static ssize_t oam_owner_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	return owner_parse_store(&dev_to_xpon(dev)->oam_chan, buf, count);
}
static DEVICE_ATTR_RW(oam_owner);

static ssize_t omci_rx_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	return xpon_ctrl_sysfs_pop_rx(&dev_to_xpon(dev)->omci_chan, buf, PAGE_SIZE);
}
static DEVICE_ATTR_RO(omci_rx);

static ssize_t omci_tx_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	return xpon_ctrl_sysfs_push_tx(&dev_to_xpon(dev)->omci_chan, buf, count);
}
static DEVICE_ATTR_WO(omci_tx);

static ssize_t oam_rx_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	return xpon_ctrl_sysfs_pop_rx(&dev_to_xpon(dev)->oam_chan, buf, PAGE_SIZE);
}
static DEVICE_ATTR_RO(oam_rx);

static ssize_t oam_tx_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	return xpon_ctrl_sysfs_push_tx(&dev_to_xpon(dev)->oam_chan, buf, count);
}
static DEVICE_ATTR_WO(oam_tx);

static struct attribute *xpon_agent_attrs[] = {
	&dev_attr_omci_owner.attr,
	&dev_attr_oam_owner.attr,
	&dev_attr_omci_rx.attr,
	&dev_attr_omci_tx.attr,
	&dev_attr_oam_rx.attr,
	&dev_attr_oam_tx.attr,
	NULL,
};

static const struct attribute_group xpon_agent_group = {
	.name = "agent",
	.attrs = xpon_agent_attrs,
};

static const struct attribute_group *xpon_dev_groups[] = {
	&xpon_root_group,
	&xpon_config_group,
	&xpon_state_group,
	&xpon_hw_group,
	&xpon_telemetry_group,
	&xpon_crypto_group,
	&xpon_itu_group,
	&xpon_epon_group,
	&xpon_omci_group,
	&xpon_oam_group,
	&xpon_tables_group,
	&xpon_agent_group,
	NULL,
};

/* ---------------- Lifecycle & Notifications ---------------- */

void xpon_sysfs_refresh_links(struct xpon_device *xpon)
{
	struct net_device *ndev;
	struct device *phy_dev, *bob_dev;
	struct bob_device *bob;

	if (!xpon->class_dev)
		return;

	sysfs_remove_link(&xpon->class_dev->kobj, "netdev");
	ndev = xpon_device_netdev(xpon);
	if (ndev)
		WARN_ON(sysfs_create_link(&xpon->class_dev->kobj,
					  &ndev->dev.kobj, "netdev"));

	sysfs_remove_link(&xpon->class_dev->kobj, "phy");
	if (xpon->phy) {
		phy_dev = xpon_phy_get_device(xpon->phy);
		if (phy_dev)
			WARN_ON(sysfs_create_link(&xpon->class_dev->kobj,
						  &phy_dev->kobj, "phy"));
	}

	sysfs_remove_link(&xpon->class_dev->kobj, "bob");
	bob = xpon_active_bob(xpon);
	if (bob) {
		bob_dev = bob_get_device(bob);
		if (bob_dev)
			WARN_ON(sysfs_create_link(&xpon->class_dev->kobj,
						  &bob_dev->kobj, "bob"));
	}
}

int xpon_sysfs_register(struct xpon_device *xpon)
{
	struct device *dev;

	dev = device_create_with_groups(&xpon_class, xpon->parent, MKDEV(0, 0),
					xpon, xpon_dev_groups,
					"xpon%u", xpon->id);
	if (IS_ERR(dev))
		return PTR_ERR(dev);

	xpon->class_dev = dev;
	dev->of_node = of_node_get(to_of_node(xpon_fwnode(xpon)));
	xpon_sysfs_refresh_links(xpon);
	return 0;
}

void xpon_sysfs_unregister(struct xpon_device *xpon)
{
	if (!xpon->class_dev)
		return;

	sysfs_remove_link(&xpon->class_dev->kobj, "netdev");
	sysfs_remove_link(&xpon->class_dev->kobj, "phy");
	sysfs_remove_link(&xpon->class_dev->kobj, "bob");
	of_node_put(xpon->class_dev->of_node);
	xpon->class_dev->of_node = NULL;
	device_unregister(xpon->class_dev);
	xpon->class_dev = NULL;
}

void xpon_sysfs_notify_state(struct xpon_device *xpon, u32 events)
{
	if (!xpon->class_dev)
		return;

	if (events & (XPON_EVENT_READINESS | XPON_EVENT_REGISTRATION |
		      XPON_EVENT_CARRIER | XPON_EVENT_OPTICAL)) {
		sysfs_notify(&xpon->class_dev->kobj, "state", "hw_readiness");
		sysfs_notify(&xpon->class_dev->kobj, "state", "registration");
		sysfs_notify(&xpon->class_dev->kobj, "state", "carrier");
	}
	if (events & (XPON_EVENT_ALARM | XPON_EVENT_OPTICAL |
		      XPON_EVENT_READINESS)) {
		sysfs_notify(&xpon->class_dev->kobj, "state", "rogue_onu");
		sysfs_notify(&xpon->class_dev->kobj, "state", "gpon_alarms");
	}
}

void xpon_sysfs_notify_ctrl_rx(struct xpon_ctrl_channel *ch)
{
	if (!ch->xpon || !ch->xpon->class_dev)
		return;

	sysfs_notify(&ch->xpon->class_dev->kobj, "agent",
		     ch->is_omci ? "omci_rx" : "oam_rx");
}

int xpon_sysfs_init(void)
{
	return class_register(&xpon_class);
}

void xpon_sysfs_exit(void)
{
	class_unregister(&xpon_class);
}
