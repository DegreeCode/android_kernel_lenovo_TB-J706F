/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_TOUCH_RAIL_H
#define __SOC_QCOM_J706F_TOUCH_RAIL_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_BIAS_RAM
struct device;
struct regulator;

/*
 * Zero-initialize for each transaction. Open and close on the same task.
 * Counts are Linux enable users. The request fields follow j706f_l7c_observe().
 * Even a successful hold cannot establish the physical voltage.
 * A drop error closes the provider pin. If held remains true, the active
 * reference is retained until reboot and must never be put or retried.
 */
struct j706f_rail {
	u32 before, during, after;
	u32 enabled, known, target;
	bool opened, consumer, eligible, held;
	int selector;
	struct device *provider, *supply;
	struct regulator *handle;
};

int j706f_rail_open(struct j706f_rail *r);
int j706f_rail_hold(struct j706f_rail *r);
bool j706f_rail_safe(const struct j706f_rail *r);
int j706f_rail_drop(struct j706f_rail *r);
int j706f_rail_close(struct j706f_rail *r);
#endif

#endif /* __SOC_QCOM_J706F_TOUCH_RAIL_H */
