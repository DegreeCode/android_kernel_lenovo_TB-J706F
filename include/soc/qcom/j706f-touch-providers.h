/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_TOUCH_PROVIDERS_H
#define __SOC_QCOM_J706F_TOUCH_PROVIDERS_H

#include <linux/types.h>

struct platform_device;

struct j706f_touch_pads {
	u32 ctl[4], io[4];
	u32 mode, vin, source, output, enable;
};

int j706f_touch_tlmm(struct platform_device *pdev, struct j706f_touch_pads *pads);
int j706f_touch_pmic(struct platform_device *pdev, struct j706f_touch_pads *pads);

#endif /* __SOC_QCOM_J706F_TOUCH_PROVIDERS_H */
