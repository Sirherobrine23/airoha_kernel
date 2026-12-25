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
#include <linux/math64.h>
#include <linux/of.h>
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

static struct attribute *xpon_state_attrs[] = {
	&dev_attr_hw_readiness.attr,
	&dev_attr_registration.attr,
	&dev_attr_carrier.attr,
	&dev_attr_signal_detect.attr,
	&dev_attr_los.attr,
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
static DEVICE_ATTR_RO(tod);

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

	mutex_lock(&xpon->prov_lock);
	for (i = 0; i < XPON_MAX_LLIDS_SW; i++) {
		struct xpon_llid_info *l = &xpon->llids[i];

		if (!l->link_id)
			continue;
		len += sysfs_emit_at(buf, len,
				     "link=%u llid=0x%04x mac=%pM state=%u admin=%u rtt=%u drift=%u crypto=%s rx_oam=%llu tx_oam=%llu\n",
				     l->link_id, l->llid, l->mac_addr, l->state,
				     l->admin_enabled, l->rtt_tq, l->time_drift,
				     xpon_crypto_state_name(l->crypto.status),
				     l->rx_oam, l->tx_oam);
	}
	mutex_unlock(&xpon->prov_lock);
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

static ssize_t mib_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	return xpon_omci_mib_dump_text(dev_to_xpon(dev), buf, PAGE_SIZE);
}
static DEVICE_ATTR_RO(mib);

static ssize_t omci_ctl_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	int ret = xpon_omci_ctl_cmd(dev_to_xpon(dev), buf);

	return ret ? ret : count;
}
static DEVICE_ATTR(ctl, 0200, NULL, omci_ctl_store);

static struct attribute *xpon_omci_attrs[] = {
	&dev_attr_omci_status.attr,
	&dev_attr_mib.attr,
	&dev_attr_ctl.attr,
	NULL,
};

static const struct attribute_group xpon_omci_group = {
	.name = "omci",
	.attrs = xpon_omci_attrs,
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
				     "id=%u origin=%u dir=%u prio=%u uni=%u wire=%u tcont=%u offloaded=%u match_vid=%u pop=%u push_vid=%u drop=%u\n",
				     r->id, r->origin, r->dir, r->priority,
				     r->uni_id, r->wire_id, r->tcont_alloc_id,
				     r->offloaded, r->match.outer_vid,
				     r->action.pop_tags, r->action.new_outer_vid,
				     r->action.drop);
	}
	mutex_unlock(&xpon->prov_lock);
	return len;
}
static DEVICE_ATTR_RO(rules);

static struct attribute *xpon_tables_attrs[] = {
	&dev_attr_unis.attr,
	&dev_attr_rules.attr,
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

/* ---------------- debug/ (MAC / PHY / BoB stats) ---------------- */

#define XPON_DEBUG_LINE_LEN		73
#define XPON_DEBUG_COMBINED_LINE_LEN	77

static const char *xpon_debug_source_prefix(u8 source)
{
	switch (source) {
	case XPON_DEBUG_SOURCE_MAC:
		return "mac";
	case XPON_DEBUG_SOURCE_PHY:
		return "phy";
	case XPON_DEBUG_SOURCE_BOB:
		return "bob";
	default:
		return "unk";
	}
}

static ssize_t xpon_debug_bin_read(struct xpon_device *xpon, u32 comp_mask,
				   bool prefixed, char *buf, loff_t off,
				   size_t count)
{
	size_t line_len = prefixed ? XPON_DEBUG_COMBINED_LINE_LEN :
				     XPON_DEBUG_LINE_LEN;
	struct xpon_debug_stats_snap snap;
	size_t total, idx, item_idx, written = 0;
	unsigned int sec_idx;
	u32 rem;
	int ret;

	if (off < 0 || !count)
		return 0;

	total = xpon_debug_stats_count(xpon, comp_mask);
	if (!total || off >= (loff_t)total * line_len)
		return 0;

	ret = xpon_debug_stats_collect(xpon, comp_mask, &snap);
	if (ret)
		return ret;
	if (!snap.total || off >= (loff_t)snap.total * line_len)
		goto out;

	idx = div_u64_rem((u64)off, line_len, &rem);
	sec_idx = 0;
	item_idx = 0;
	while (sec_idx < snap.num_sections &&
	       idx >= snap.sections[sec_idx].count) {
		idx -= snap.sections[sec_idx].count;
		sec_idx++;
	}
	item_idx = idx;

	while (written < count && sec_idx < snap.num_sections) {
		const struct xpon_debug_stat_section *sec =
			&snap.sections[sec_idx];

		if (item_idx >= sec->count) {
			sec_idx++;
			item_idx = 0;
			continue;
		}

		{
			char line[XPON_DEBUG_COMBINED_LINE_LEN + 1];
			const char *name = sec->names +
					   item_idx * ETH_GSTRING_LEN;
			u64 val = sec->values[item_idx];
			size_t chunk;

			if (prefixed) {
				char label[36];

				scnprintf(label, sizeof(label), "%s.%.31s",
					  xpon_debug_source_prefix(sec->source),
					  name);
				scnprintf(line, sizeof(line),
					  "%-35.35s: %20llu 0x%016llx\n",
					  label, val, val);
			} else {
				scnprintf(line, sizeof(line),
					  "%-31.31s: %20llu 0x%016llx\n",
					  name, val, val);
			}
			chunk = min_t(size_t, count - written, line_len - rem);
			memcpy(buf + written, line + rem, chunk);
			written += chunk;
			rem = 0;
			item_idx++;
		}
	}

out:
	xpon_debug_stats_free(&snap);
	return written;
}

static ssize_t mac_read(struct file *filp, struct kobject *kobj,
			const struct bin_attribute *attr, char *buf,
			loff_t off, size_t count)
{
	return xpon_debug_bin_read(dev_to_xpon(kobj_to_dev(kobj)),
				   XPON_DEBUG_COMP_MAC, false, buf, off, count);
}
static BIN_ATTR_RO(mac, 0);

static ssize_t phy_read(struct file *filp, struct kobject *kobj,
			const struct bin_attribute *attr, char *buf,
			loff_t off, size_t count)
{
	return xpon_debug_bin_read(dev_to_xpon(kobj_to_dev(kobj)),
				   XPON_DEBUG_COMP_PHY, false, buf, off, count);
}
static BIN_ATTR_RO(phy, 0);

static ssize_t bob_read(struct file *filp, struct kobject *kobj,
			const struct bin_attribute *attr, char *buf,
			loff_t off, size_t count)
{
	return xpon_debug_bin_read(dev_to_xpon(kobj_to_dev(kobj)),
				   XPON_DEBUG_COMP_BOB, false, buf, off, count);
}
static BIN_ATTR_RO(bob, 0);

static ssize_t stats_read(struct file *filp, struct kobject *kobj,
			  const struct bin_attribute *attr, char *buf,
			  loff_t off, size_t count)
{
	return xpon_debug_bin_read(dev_to_xpon(kobj_to_dev(kobj)),
				   XPON_DEBUG_COMP_ALL, true, buf, off, count);
}
static BIN_ATTR_RO(stats, 0);

static const struct bin_attribute *const xpon_debug_bin_attrs[] = {
	&bin_attr_mac,
	&bin_attr_phy,
	&bin_attr_bob,
	&bin_attr_stats,
	NULL,
};

static const struct attribute_group xpon_debug_group = {
	.name = "debug",
	.bin_attrs = xpon_debug_bin_attrs,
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
	&xpon_debug_group,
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
