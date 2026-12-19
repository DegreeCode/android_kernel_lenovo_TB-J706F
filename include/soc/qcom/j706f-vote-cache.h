/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_VOTE_CACHE_H
#define __SOC_QCOM_J706F_VOTE_CACHE_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
/*
 * Resource bits 0..2 denote bobc1, ldoc7 and ldoc11. Each evidence mask
 * uses three bits per resource for voltage, enable and mode, in that order.
 * A set bit denotes a known field, including an explicit zero request.
 */
struct j706f_vote_cache {
	u32 resources, sleep, wake, active, readback;
};

int j706f_vote_cache_observe(struct j706f_vote_cache *s);
#endif

#endif /* __SOC_QCOM_J706F_VOTE_CACHE_H */
