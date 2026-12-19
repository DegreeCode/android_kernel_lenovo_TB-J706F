/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_OWNER_CX_H
#define __SOC_QCOM_J706F_OWNER_CX_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_OWNER_RAM
/* Maximum unsynced selectors and captured requests, never live rail levels. */
struct j706f_owner_cx_status {
	u32 cx_max, mx_max, commands, exact;
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	/* Selected ARC indices, MX performance level and current software sync bits. */
	u32 cx_target, mx_target, mx_level, synced;
#endif
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	u32 ao_users, ao_level, retained;
#endif
};

int j706f_owner_cx_open(bool fixture);
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
int j706f_owner_ao_get(void);
bool j706f_owner_ao_safe(void);
int j706f_owner_ao_abort(void);
#endif
int j706f_owner_cx_get(void);
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
int j706f_owner_cx_sync(void);
#endif
int j706f_owner_cx_put(void);
int j706f_owner_cx_close(void);
void j706f_owner_cx_status(struct j706f_owner_cx_status *s);
#endif

#endif /* __SOC_QCOM_J706F_OWNER_CX_H */
