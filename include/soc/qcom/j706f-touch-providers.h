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

#ifdef CONFIG_TB_J706F_TOUCH_BIAS_RAM
/* Masks use bits 0 and 1 for TLMM GPIO6 and GPIO7. */
struct j706f_bias_info {
	u32 pull[2], reserved, irq_free, irq_quiet;
};

struct j706f_bias_result {
	u32 issued, released, restored, high;
	bool exact;
};

/*
 * The caller holds the bound TLMM device lock. safe() must certify external
 * bias, power and exclusive control for the whole interval, engine inactivity
 * and the original PMIC gate. It must not acquire the TLMM device lock.
 */
int j706f_touch_bias_probe(struct platform_device *pdev, const struct j706f_touch_pads *expected,
			   struct j706f_bias_info *info);
int j706f_touch_bias(struct platform_device *pdev, const struct j706f_touch_pads *expected,
		     bool (*safe)(void *), void *ctx, struct j706f_bias_result *result);
#endif

#endif /* __SOC_QCOM_J706F_TOUCH_PROVIDERS_H */
