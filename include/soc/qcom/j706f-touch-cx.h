/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_TOUCH_CX_H
#define __SOC_QCOM_J706F_TOUCH_CX_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_BIAS_RAM
struct j706f_cx_lease;

/*
 * Normal and active-only CX occupy bits 0 and 1. The levels are Linux
 * requests, zero when disabled. Clients excludes the diagnostic device.
 * Attachment is independent of a usable owner and of actual rail voltage.
 */
struct j706f_cx_state {
	u32 enabled, synced, level, peer, owner, clients, attached;
};

/* A successful open requires one close. Close consumes the lease on error too. */
int j706f_cx_open(struct j706f_cx_lease **lease, struct j706f_cx_state *before);
int j706f_cx_hold(struct j706f_cx_lease *lease);
bool j706f_cx_safe(struct j706f_cx_lease *lease);
int j706f_cx_drop(struct j706f_cx_lease *lease);
int j706f_cx_close(struct j706f_cx_lease *lease, struct j706f_cx_state *after);
#endif

#endif /* __SOC_QCOM_J706F_TOUCH_CX_H */
