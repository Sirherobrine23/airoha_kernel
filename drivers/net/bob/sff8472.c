// SPDX-License-Identifier: GPL-2.0-only
/* Shared SFF-8472 I2C paged transport and DDMI/status decoder for BoB drivers. */

#include <linux/bob_sff8472.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

void bob_sff8472_init(struct bob_sff8472 *sff, struct i2c_client *a2_client,
		      u16 a0_addr)
{
	memset(sff, 0, sizeof(*sff));
	sff->a2_client = a2_client;
	sff->a0_addr = a0_addr;
	mutex_init(&sff->page_lock);
}
EXPORT_SYMBOL_GPL(bob_sff8472_init);

int bob_sff8472_read(struct bob_sff8472 *sff, u16 i2c_addr, u8 reg,
		     void *buf, size_t len)
{
	struct i2c_msg msgs[] = {
		{
			.addr = i2c_addr,
			.len = 1,
			.buf = &reg,
		},
		{
			.addr = i2c_addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret;

	if (!sff || !sff->a2_client || !buf || !len)
		return -EINVAL;

	ret = i2c_transfer(sff->a2_client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret == ARRAY_SIZE(msgs))
		return 0;
	return ret < 0 ? ret : -EIO;
}
EXPORT_SYMBOL_GPL(bob_sff8472_read);

static int bob_sff8472_write_chunk(struct bob_sff8472 *sff, u16 i2c_addr,
				   u8 reg, const u8 *data, size_t len)
{
	struct i2c_msg msg;
	u8 stack_buf[33];
	u8 *buf = stack_buf;
	int ret;

	if (len + 1 > sizeof(stack_buf)) {
		buf = kmalloc(len + 1, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
	}

	buf[0] = reg;
	memcpy(buf + 1, data, len);

	msg.addr = i2c_addr;
	msg.flags = 0;
	msg.len = len + 1;
	msg.buf = buf;

	ret = i2c_transfer(sff->a2_client->adapter, &msg, 1);
	if (buf != stack_buf)
		kfree(buf);

	if (ret != 1)
		return ret < 0 ? ret : -EIO;

	if (sff->write_delay_us)
		fsleep(sff->write_delay_us);

	return 0;
}

int bob_sff8472_write(struct bob_sff8472 *sff, u16 i2c_addr, u8 reg,
		      const void *buf, size_t len)
{
	const u8 *data = buf;
	size_t i;
	int ret;

	if (!sff || !sff->a2_client || !buf || !len)
		return -EINVAL;

	if (sff->byte_writes && len > 1) {
		for (i = 0; i < len; i++) {
			ret = bob_sff8472_write_chunk(sff, i2c_addr, reg + i,
						      &data[i], 1);
			if (ret)
				return ret;
		}
		return 0;
	}

	return bob_sff8472_write_chunk(sff, i2c_addr, reg, data, len);
}
EXPORT_SYMBOL_GPL(bob_sff8472_write);

int bob_sff8472_read8(struct bob_sff8472 *sff, u8 reg, u8 *val)
{
	return bob_sff8472_read(sff, sff->a2_client->addr, reg, val, 1);
}
EXPORT_SYMBOL_GPL(bob_sff8472_read8);

int bob_sff8472_write8(struct bob_sff8472 *sff, u8 reg, u8 val)
{
	return bob_sff8472_write(sff, sff->a2_client->addr, reg, &val, 1);
}
EXPORT_SYMBOL_GPL(bob_sff8472_write8);

int bob_sff8472_update8(struct bob_sff8472 *sff, u8 reg, u8 mask, u8 val)
{
	u8 old;
	int ret;

	mutex_lock(&sff->page_lock);
	ret = bob_sff8472_read8(sff, reg, &old);
	if (!ret)
		ret = bob_sff8472_write8(sff, reg, (old & ~mask) | (val & mask));
	mutex_unlock(&sff->page_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_sff8472_update8);

int bob_sff8472_read_page(struct bob_sff8472 *sff, u8 i2c_addr, u8 page,
			  u8 offset, void *buf, size_t len)
{
	u16 addr;
	int ret;

	if (!sff || !buf || !len)
		return -EINVAL;
	if ((size_t)offset + len > 256)
		return -EINVAL;

	if (i2c_addr == BOB_SFF_I2C_A0_ADDR) {
		if (!sff->a0_addr)
			return -EOPNOTSUPP;
		addr = sff->a0_addr;
	} else if (i2c_addr == BOB_SFF_I2C_A2_ADDR ||
		   i2c_addr == sff->a2_client->addr) {
		addr = sff->a2_client->addr;
	} else {
		return -EINVAL;
	}

	mutex_lock(&sff->page_lock);
	if (addr == sff->a2_client->addr && offset >= 0x80) {
		ret = bob_sff8472_write8(sff, BOB_SFF_A2_PAGE_SELECT, page);
		if (ret)
			goto out;
	}
	ret = bob_sff8472_read(sff, addr, offset, buf, len);
out:
	mutex_unlock(&sff->page_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bob_sff8472_read_page);

int bob_sff8472_write_page(struct bob_sff8472 *sff, u8 page, u8 offset,
			   const void *buf, size_t len)
{
	int ret;

	if (!sff || !buf || !len || offset < 0x80 || (size_t)offset + len > 256)
		return -EINVAL;

	mutex_lock(&sff->page_lock);
	ret = bob_sff8472_write8(sff, BOB_SFF_A2_PAGE_SELECT, page);
	if (!ret)
		ret = bob_sff8472_write(sff, sff->a2_client->addr, offset,
					buf, len);
	mutex_unlock(&sff->page_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(bob_sff8472_write_page);

#define BOB_SFF_A2_THRESHOLDS		0x00
#define BOB_SFF_A2_THRESHOLDS_LEN	40
#define BOB_SFF_A2_WARN_FLAGS_1		0x74

static u32 bob_sff8472_decode_flags(const u8 raw[2])
{
	u32 flags = 0;

	if (raw[0] & BOB_SFF_ALARM1_TEMP_HIGH)
		flags |= BOB_ALARM_TEMP_HIGH;
	if (raw[0] & BOB_SFF_ALARM1_TEMP_LOW)
		flags |= BOB_ALARM_TEMP_LOW;
	if (raw[0] & BOB_SFF_ALARM1_VCC_HIGH)
		flags |= BOB_ALARM_VOLTAGE_HIGH;
	if (raw[0] & BOB_SFF_ALARM1_VCC_LOW)
		flags |= BOB_ALARM_VOLTAGE_LOW;
	if (raw[0] & BOB_SFF_ALARM1_TX_BIAS_HIGH)
		flags |= BOB_ALARM_TX_BIAS_HIGH;
	if (raw[0] & BOB_SFF_ALARM1_TX_BIAS_LOW)
		flags |= BOB_ALARM_TX_BIAS_LOW;
	if (raw[0] & BOB_SFF_ALARM1_TX_POWER_HIGH)
		flags |= BOB_ALARM_TX_POWER_HIGH;
	if (raw[0] & BOB_SFF_ALARM1_TX_POWER_LOW)
		flags |= BOB_ALARM_TX_POWER_LOW;
	if (raw[1] & BOB_SFF_ALARM2_RX_POWER_HIGH)
		flags |= BOB_ALARM_RX_POWER_HIGH;
	if (raw[1] & BOB_SFF_ALARM2_RX_POWER_LOW)
		flags |= BOB_ALARM_RX_POWER_LOW;

	return flags;
}

int bob_sff8472_read_thresholds(struct bob_sff8472 *sff,
				struct bob_thresholds *thresh)
{
	u8 raw[BOB_SFF_A2_THRESHOLDS_LEN];
	int ret;

	if (!sff || !thresh)
		return -EINVAL;

	mutex_lock(&sff->page_lock);
	ret = bob_sff8472_read(sff, sff->a2_client->addr,
			       BOB_SFF_A2_THRESHOLDS, raw, sizeof(raw));
	mutex_unlock(&sff->page_lock);
	if (ret)
		return ret;

	memset(thresh, 0, sizeof(*thresh));
	thresh->temp_high_mc = ((s32)(s16)get_unaligned_be16(&raw[0]) * 1000) / 256;
	thresh->temp_low_mc = ((s32)(s16)get_unaligned_be16(&raw[2]) * 1000) / 256;
	thresh->temp_warn_high_mc = ((s32)(s16)get_unaligned_be16(&raw[4]) * 1000) / 256;
	thresh->temp_warn_low_mc = ((s32)(s16)get_unaligned_be16(&raw[6]) * 1000) / 256;

	thresh->voltage_high_uv = (u32)get_unaligned_be16(&raw[8]) * 100;
	thresh->voltage_low_uv = (u32)get_unaligned_be16(&raw[10]) * 100;
	thresh->voltage_warn_high_uv = (u32)get_unaligned_be16(&raw[12]) * 100;
	thresh->voltage_warn_low_uv = (u32)get_unaligned_be16(&raw[14]) * 100;

	thresh->bias_high_ua = (u32)get_unaligned_be16(&raw[16]) * 2;
	thresh->bias_low_ua = (u32)get_unaligned_be16(&raw[18]) * 2;
	thresh->bias_warn_high_ua = (u32)get_unaligned_be16(&raw[20]) * 2;
	thresh->bias_warn_low_ua = (u32)get_unaligned_be16(&raw[22]) * 2;

	thresh->tx_power_high_nw = (u32)get_unaligned_be16(&raw[24]) * 100;
	thresh->tx_power_low_nw = (u32)get_unaligned_be16(&raw[26]) * 100;
	thresh->tx_power_warn_high_nw = (u32)get_unaligned_be16(&raw[28]) * 100;
	thresh->tx_power_warn_low_nw = (u32)get_unaligned_be16(&raw[30]) * 100;

	thresh->rx_power_high_nw = (u32)get_unaligned_be16(&raw[32]) * 100;
	thresh->rx_power_low_nw = (u32)get_unaligned_be16(&raw[34]) * 100;
	thresh->rx_power_warn_high_nw = (u32)get_unaligned_be16(&raw[36]) * 100;
	thresh->rx_power_warn_low_nw = (u32)get_unaligned_be16(&raw[38]) * 100;

	thresh->valid = BOB_TELEM_F_TEMP | BOB_TELEM_F_VOLTAGE |
			BOB_TELEM_F_BIAS | BOB_TELEM_F_TX_POWER |
			BOB_TELEM_F_RX_POWER;
	thresh->warn_valid = thresh->valid;

	return 0;
}
EXPORT_SYMBOL_GPL(bob_sff8472_read_thresholds);

int bob_sff8472_read_ddmi(struct bob_sff8472 *sff, struct bob_telemetry *telem)
{
	u8 raw[10];
	u8 alarms[2];
	u8 warns[2];
	s16 temp_raw;
	u16 vcc_raw, bias_raw, tx_raw, rx_raw;
	int ret, warn_ret;

	if (!sff || !telem)
		return -EINVAL;

	mutex_lock(&sff->page_lock);
	ret = bob_sff8472_read(sff, sff->a2_client->addr,
			       BOB_SFF_A2_DDMI_TEMP, raw, sizeof(raw));
	if (!ret)
		ret = bob_sff8472_read(sff, sff->a2_client->addr,
				       BOB_SFF_A2_ALARM_FLAGS_1,
				       alarms, sizeof(alarms));
	warn_ret = ret ? ret :
		   bob_sff8472_read(sff, sff->a2_client->addr,
				    BOB_SFF_A2_WARN_FLAGS_1,
				    warns, sizeof(warns));
	mutex_unlock(&sff->page_lock);
	if (ret)
		return ret;

	temp_raw = (s16)get_unaligned_be16(&raw[0]);
	vcc_raw = get_unaligned_be16(&raw[2]);
	bias_raw = get_unaligned_be16(&raw[4]);
	tx_raw = get_unaligned_be16(&raw[6]);
	rx_raw = get_unaligned_be16(&raw[8]);

	/* SFF-8472 units -> normalized BoB units (mdegC, uV, uA, nW). */
	telem->temp_mc = ((s32)temp_raw * 1000) / 256;
	telem->voltage_uv = (u32)vcc_raw * 100;
	telem->bias_ua = (u32)bias_raw * 2;
	telem->tx_power_nw = (u32)tx_raw * 100;
	telem->rx_power_nw = (u32)rx_raw * 100;

	telem->alarms = bob_sff8472_decode_flags(alarms);
	telem->valid = BOB_TELEM_F_TEMP | BOB_TELEM_F_VOLTAGE |
		       BOB_TELEM_F_BIAS | BOB_TELEM_F_TX_POWER |
		       BOB_TELEM_F_RX_POWER | BOB_TELEM_F_ALARMS;
	if (!warn_ret) {
		telem->warnings = bob_sff8472_decode_flags(warns);
		telem->valid |= BOB_TELEM_F_WARNINGS;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(bob_sff8472_read_ddmi);

int bob_sff8472_read_status(struct bob_sff8472 *sff, struct bob_state *state)
{
	u8 reg;
	int ret;

	if (!sff || !state)
		return -EINVAL;

	mutex_lock(&sff->page_lock);
	ret = bob_sff8472_read8(sff, BOB_SFF_A2_STATUS_CTRL, &reg);
	mutex_unlock(&sff->page_lock);
	if (ret)
		return ret;

	state->present = true;
	state->ready = !(reg & BOB_SFF_STATUS_DATA_NOT_READY);
	state->rx_los = !!(reg & BOB_SFF_STATUS_RX_LOS);
	state->tx_fault = !!(reg & BOB_SFF_STATUS_TX_FAULT);
	/* SFF-8472 byte 110 bit 5 is RS(1) State, not a standard Rogue ONU bit. */
	state->rogue_onu = false;
	state->tx_enabled = !(reg & (BOB_SFF_STATUS_TX_DISABLE |
				     BOB_SFF_STATUS_SOFT_TX_DISABLE));
	state->valid = BOB_STATE_F_PRESENT | BOB_STATE_F_READY |
		       BOB_STATE_F_RX_LOS | BOB_STATE_F_TX_FAULT |
		       BOB_STATE_F_ROGUE_ONU | BOB_STATE_F_TX_ENABLED;

	return 0;
}
EXPORT_SYMBOL_GPL(bob_sff8472_read_status);

int bob_sff8472_soft_tx_enable(struct bob_sff8472 *sff, bool enable)
{
	return bob_sff8472_update8(sff, BOB_SFF_A2_STATUS_CTRL,
				   BOB_SFF_STATUS_SOFT_TX_DISABLE,
				   enable ? 0 : BOB_SFF_STATUS_SOFT_TX_DISABLE);
}
EXPORT_SYMBOL_GPL(bob_sff8472_soft_tx_enable);

MODULE_DESCRIPTION("SFF-8472 I2C helper for BOSA-on-Board drivers");
MODULE_LICENSE("GPL");
