/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_VOTE_RAILS_H
#define __SOC_QCOM_J706F_VOTE_RAILS_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
/* Bits 0, 1 and 2 identify BOB, L7C and L11C, respectively.
 * These fields describe Linux references and cached requests only.
 */
struct j706f_vote_rails {
	u32 topology, defaults, enabled_known, mode_known, users, parent_unknown, captured;
};

int j706f_vote_rails_observe(struct j706f_vote_rails *s);
#endif

#endif /* __SOC_QCOM_J706F_VOTE_RAILS_H */
