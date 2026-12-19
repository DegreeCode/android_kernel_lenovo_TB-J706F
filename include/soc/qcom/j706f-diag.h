/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_J706F_DIAG_H
#define __SOC_QCOM_J706F_DIAG_H

#ifdef CONFIG_TB_J706F_KMS_RAM
#define J706F_POWER_TAG "J706F-DIAG-v19 "
#elif defined(CONFIG_TB_J706F_SPLASH_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v12 "
#elif defined(CONFIG_TB_J706F_MDP_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v11 "
#elif defined(CONFIG_TB_J706F_HANDOFF_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v10 "
#elif defined(CONFIG_TB_J706F_SMMU_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v9 "
#elif defined(CONFIG_TB_J706F_ICC_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v8 "
#elif defined(CONFIG_TB_J706F_TOUCH_INHERIT_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v29 "
#elif defined(CONFIG_TB_J706F_TOUCH_VOTES_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v28 "
#elif defined(CONFIG_TB_J706F_TOUCH_RPMH_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v27 "
#elif defined(CONFIG_TB_J706F_TOUCH_BOB_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v26 "
#elif defined(CONFIG_TB_J706F_TOUCH_AO_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v25 "
#elif defined(CONFIG_TB_J706F_TOUCH_SYNC_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v24 "
#elif defined(CONFIG_TB_J706F_TOUCH_OWNER_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v23 "
#elif defined(CONFIG_TB_J706F_TOUCH_BIAS_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v22 "
#elif defined(CONFIG_TB_J706F_TOUCH_POWER_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v21 "
#elif defined(CONFIG_TB_J706F_TOUCH_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v20 "
#elif defined(CONFIG_TB_J706F_PINS_RAM)
#define J706F_POWER_TAG "J706F-DIAG-v7 "
#else
#define J706F_POWER_TAG "J706F-DIAG-v6 "
#endif

struct platform_device;
#ifdef CONFIG_TB_J706F_KMS_RAM
int j706f_kms_register(struct platform_device *pdev);
int j706f_kms_streams(struct platform_device *pdev);
int j706f_kms_streams_valid(struct platform_device *pdev);
int j706f_kms_clocks(struct platform_device *pdev, unsigned int phase);
bool j706f_kms_mdp_ready(struct platform_device *pdev);
struct j706f_tx {
	u32 busy, done, under;
	u32 fifo[2];
};
int j706f_kms_tx(struct platform_device *pdev, struct j706f_tx *tx, unsigned int sample);
int j706f_kms_route(struct platform_device *pdev, unsigned int *ctl, unsigned int *mixers);
int j706f_mdp_identity(struct platform_device *pdev);
bool j706f_mdp_ready(struct platform_device *pdev);
#endif
int j706f_splash_acquire(struct platform_device *pdev);

struct gpio_chip;
int j706f_check_reserved(const struct gpio_chip *chip, const char *name,
			 unsigned int expected);

#endif
