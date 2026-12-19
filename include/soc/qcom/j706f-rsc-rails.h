/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_RSC_RAILS_H
#define __SOC_QCOM_J706F_RSC_RAILS_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
/* Resource bits 0..2 correspond to BOB, L7C and L11C. An idle ACTIVE
 * address is a residual value, with no implied vote or ownership.
 */
struct j706f_rsc_rails {
	u32 before, after, overwritten, sleep, wake, stable, submitted;
};

int j706f_rsc_rails_observe(struct j706f_rsc_rails *s);
#endif

#endif /* __SOC_QCOM_J706F_RSC_RAILS_H */
