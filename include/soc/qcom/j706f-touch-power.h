/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_TOUCH_POWER_H
#define __SOC_QCOM_J706F_TOUCH_POWER_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_POWER_RAM
/*
 * Provider metadata only. Neither observation establishes live power.
 * L7C cached enable is 0 unknown, 1 disabled, 2 enabled. A known selector
 * has target set only when it represents a request for exactly 3000000 uV.
 */
int j706f_l7c_observe(u32 *enabled, u32 *known, u32 *target);
int j706f_cx_observe(u32 *levels, u32 *low_svs, u32 *enabled, u32 *synced);
#endif

#endif /* __SOC_QCOM_J706F_TOUCH_POWER_H */
