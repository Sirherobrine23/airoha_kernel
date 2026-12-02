/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BOB_SFF8472_H
#define _LINUX_BOB_SFF8472_H

#include <linux/bob.h>
#include <linux/i2c.h>
#include <linux/mutex.h>
#include <linux/types.h>

#define BOB_SFF_I2C_A0_ADDR		0x50
#define BOB_SFF_I2C_A2_ADDR		0x51

#define BOB_SFF_A2_DDMI_TEMP		0x60
#define BOB_SFF_A2_DDMI_VCC		0x62
#define BOB_SFF_A2_DDMI_TX_BIAS		0x64
#define BOB_SFF_A2_DDMI_TX_POWER	0x66
#define BOB_SFF_A2_DDMI_RX_POWER	0x68
#define BOB_SFF_A2_STATUS_CTRL		0x6e
#define BOB_SFF_A2_ALARM_FLAGS_1	0x70
#define BOB_SFF_A2_ALARM_FLAGS_2	0x71
#define BOB_SFF_A2_PAGE_SELECT		0x7f

#define BOB_SFF_STATUS_TX_DISABLE	BIT(7)
#define BOB_SFF_STATUS_SOFT_TX_DISABLE	BIT(6)
#define BOB_SFF_STATUS_ROGUE_ONU	BIT(5)
#define BOB_SFF_STATUS_TX_FAULT		BIT(2)
#define BOB_SFF_STATUS_RX_LOS		BIT(1)
#define BOB_SFF_STATUS_DATA_NOT_READY	BIT(0)

#define BOB_SFF_ALARM1_TEMP_HIGH	BIT(7)
#define BOB_SFF_ALARM1_TEMP_LOW		BIT(6)
#define BOB_SFF_ALARM1_VCC_HIGH		BIT(5)
#define BOB_SFF_ALARM1_VCC_LOW		BIT(4)
#define BOB_SFF_ALARM1_TX_BIAS_HIGH	BIT(3)
#define BOB_SFF_ALARM1_TX_BIAS_LOW	BIT(2)
#define BOB_SFF_ALARM1_TX_POWER_HIGH	BIT(1)
#define BOB_SFF_ALARM1_TX_POWER_LOW	BIT(0)
#define BOB_SFF_ALARM2_RX_POWER_HIGH	BIT(7)
#define BOB_SFF_ALARM2_RX_POWER_LOW	BIT(6)

/**
 * struct bob_sff8472 - shared SFF-8472 I2C host-interface helper
 * @a2_client: primary I2C client bound to the A2 address (usually 0x51)
 * @a0_addr: optional A0 address (default 0x50, 0 if absent/MCU-only)
 * @page_lock: serializes page selection (0x7f) and upper-bank transactions
 * @write_delay_us: optional delay after single-byte register writes
 * @byte_writes: perform multi-byte writes one byte at a time
 */
struct bob_sff8472 {
	struct i2c_client *a2_client;
	u16 a0_addr;
	struct mutex page_lock;
	u32 write_delay_us;
	bool byte_writes;
};

void bob_sff8472_init(struct bob_sff8472 *sff, struct i2c_client *a2_client,
		      u16 a0_addr);

int bob_sff8472_read(struct bob_sff8472 *sff, u16 i2c_addr, u8 reg,
		     void *buf, size_t len);
int bob_sff8472_write(struct bob_sff8472 *sff, u16 i2c_addr, u8 reg,
		      const void *buf, size_t len);
int bob_sff8472_read8(struct bob_sff8472 *sff, u8 reg, u8 *val);
int bob_sff8472_write8(struct bob_sff8472 *sff, u8 reg, u8 val);
int bob_sff8472_update8(struct bob_sff8472 *sff, u8 reg, u8 mask, u8 val);

int bob_sff8472_read_page(struct bob_sff8472 *sff, u8 i2c_addr, u8 page,
			  u8 offset, void *buf, size_t len);
int bob_sff8472_write_page(struct bob_sff8472 *sff, u8 page, u8 offset,
			   const void *buf, size_t len);

int bob_sff8472_read_ddmi(struct bob_sff8472 *sff, struct bob_telemetry *telem);
int bob_sff8472_read_status(struct bob_sff8472 *sff, struct bob_state *state);
int bob_sff8472_soft_tx_enable(struct bob_sff8472 *sff, bool enable);

#endif /* _LINUX_BOB_SFF8472_H */
