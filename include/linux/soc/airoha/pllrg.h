/* SPDX-License-Identifier: GPL-2.0 */

#ifndef __LINUX_SOC_AIROHA_PLLRG_H
#define __LINUX_SOC_AIROHA_PLLRG_H

#include <linux/kconfig.h>

#if IS_ENABLED(CONFIG_COMMON_CLK_EN7523)
/**
 * airoha_pllrg_lock() - Serialize access to the chip-SCU PLLRG_PROTECT register
 *
 * Several Airoha subsystems (CPU clock/PLL scaling, ATF AVS SMC handlers, and
 * the thermal ADC mux) temporarily write an unlock key to chip-SCU
 * PLLRG_PROTECT (0x264 / 0x268) and restore it afterwards. Hold this lock
 * across the entire unlock -> register update -> restore window so concurrent
 * callers cannot re-lock PLLRG_PROTECT mid-sequence.
 *
 * Context: Process context. May sleep.
 */
void airoha_pllrg_lock(void);

/**
 * airoha_pllrg_unlock() - Release the chip-SCU PLLRG_PROTECT serialization lock
 *
 * Context: Process context.
 */
void airoha_pllrg_unlock(void);
#else
static inline void airoha_pllrg_lock(void)
{
}

static inline void airoha_pllrg_unlock(void)
{
}
#endif

#endif /* __LINUX_SOC_AIROHA_PLLRG_H */
