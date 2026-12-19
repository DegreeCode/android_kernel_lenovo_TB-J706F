/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_BOB_H
#define __SOC_QCOM_J706F_BOB_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_BOB_RAM
/* All command counts and mode words describe capture, never hardware. */
struct j706f_bob_status {
	u32 users, l7, l11, commands, defaults, exact;
	u32 mv, sleep, wake, active;
};

int j706f_bob_open(bool fixture);
int j706f_bob_defaults(void);
int j706f_bob_enable(unsigned int ldo);
int j706f_bob_disable(unsigned int ldo);
int j706f_bob_close(void);
void j706f_bob_status(struct j706f_bob_status *s);
#endif

#endif /* __SOC_QCOM_J706F_BOB_H */
