/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_OWNER_CX_H
#define __SOC_QCOM_J706F_OWNER_CX_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_OWNER_RAM
/* Maximum unsynced selectors and captured requests, never live rail levels. */
struct j706f_owner_cx_status {
	u32 cx_max, mx_max, commands, exact;
};

int j706f_owner_cx_open(bool fixture);
int j706f_owner_cx_get(void);
int j706f_owner_cx_put(void);
int j706f_owner_cx_close(void);
void j706f_owner_cx_status(struct j706f_owner_cx_status *s);
#endif

#endif /* __SOC_QCOM_J706F_OWNER_CX_H */
