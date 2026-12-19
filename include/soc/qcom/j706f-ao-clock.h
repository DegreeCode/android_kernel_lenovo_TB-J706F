/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_AO_CLOCK_H
#define __SOC_QCOM_J706F_AO_CLOCK_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
/*
 * Cached CPUSS AHB source rate in Hz and critical CCF references for
 * CPUSS AHB (bit 0) and SYS NOC CPUSS AHB (bit 1). No gate readback.
 */
int j706f_ao_clock(u32 *rate, u32 *branches);
#endif

#endif /* __SOC_QCOM_J706F_AO_CLOCK_H */
