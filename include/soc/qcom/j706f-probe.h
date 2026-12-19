/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_PROBE_H
#define __SOC_QCOM_J706F_PROBE_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_INHERIT_RAM
/* BOB, L7C and L11C use bits 0, 1 and 2 in registration order. */
struct j706f_probe_status {
	u32 registered, cached, early;
};

int j706f_inherit_probe(struct j706f_probe_status *s);
#endif

#endif /* __SOC_QCOM_J706F_PROBE_H */
