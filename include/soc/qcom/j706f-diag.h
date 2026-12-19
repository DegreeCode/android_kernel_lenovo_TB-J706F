/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_DIAG_H
#define __SOC_QCOM_J706F_DIAG_H

#ifdef CONFIG_TB_J706F_SPLASH_RAM
#define J706F_POWER_TAG "J706F-DIAG-v12 "
#elif defined(CONFIG_TB_J706F_MDP_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v11 "
#elif defined(CONFIG_TB_J706F_HANDOFF_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v10 "
#elif defined(CONFIG_TB_J706F_SMMU_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v9 "
#elif defined(CONFIG_TB_J706F_ICC_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v8 "
#elif defined(CONFIG_TB_J706F_PINS_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v7 "
#else
#define J706F_POWER_TAG "J706F-DIAG-v6 "
#endif

struct platform_device;
int j706f_splash_acquire(struct platform_device *pdev);

struct gpio_chip;
int j706f_check_reserved(const struct gpio_chip *chip, const char *name,
			 unsigned int expected);

#endif
