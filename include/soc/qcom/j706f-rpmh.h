/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_RPMH_H
#define __SOC_QCOM_J706F_RPMH_H

#include <linux/types.h>

#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
struct device;
struct rsc_drv;
struct tcs_request;

/* The critical clock's existing request. No addresses or payload dumps. */
struct j706f_rpmh_status {
	u32 wake, active, done, cached, clean, blocked;
};

struct j706f_rsc_status {
	u32 major, minor, ncpt, idle, sleep, wake;
	u32 attempts, triggered, irq, issued, complete, unchanged;
};

bool j706f_rsc_verified(const struct device *rsc);
bool j706f_rpmh_expected(const struct rsc_drv *drv, const struct tcs_request *msg);
int j706f_rpmh_observe(struct j706f_rpmh_status *s);
int j706f_rsc_observe(struct j706f_rsc_status *s);
#endif

#endif /* __SOC_QCOM_J706F_RPMH_H */
