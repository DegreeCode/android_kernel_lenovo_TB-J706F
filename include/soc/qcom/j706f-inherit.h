/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_INHERIT_H
#define __SOC_QCOM_J706F_INHERIT_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_INHERIT_RAM
/* Bits 0..2 denote BOB, L7C and L11C device references. A successful
 * check describes Linux state only. It cannot establish live rail power.
 */
struct j706f_inherit_status {
	u32 held, released, unchanged, users, submitted;
};

int j706f_inherit_refs(struct j706f_inherit_status *s);
#endif

#endif /* __SOC_QCOM_J706F_INHERIT_H */
