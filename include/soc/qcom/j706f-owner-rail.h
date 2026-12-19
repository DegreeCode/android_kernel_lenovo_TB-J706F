/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_OWNER_RAIL_H
#define __SOC_QCOM_J706F_OWNER_RAIL_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_OWNER_RAM
/* One synchronous test on the init task. Counts describe software only. */
struct j706f_owner_rail_status {
	u32 users, commands, exact;
};

int j706f_owner_rail_open(bool fixture);
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
/* Shared input in the PMIC catalog and identity of the Linux parent. */
int j706f_owner_rail_parent(u32 *shared, u32 *dummy);
#endif
int j706f_owner_rail_get(void);
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
int j706f_owner_rail_join(void);
int j706f_owner_rail_handoff(void);
#endif
int j706f_owner_rail_put(void);
int j706f_owner_rail_close(void);
void j706f_owner_rail_status(struct j706f_owner_rail_status *s);
#endif

#endif /* __SOC_QCOM_J706F_OWNER_RAIL_H */
