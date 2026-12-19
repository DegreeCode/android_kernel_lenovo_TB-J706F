/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_DIAG_H
#define J706F_DIAG_H

#ifdef CONFIG_TB_J706F_POWER_RAM
#include <soc/qcom/j706f-diag.h>
#define DIAG_TAG J706F_POWER_TAG
#ifdef CONFIG_TB_J706F_TOUCH_INHERIT_RAM
void __init j706f_inherit_test(bool fixture, bool providers_ok);
#endif
#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
int __init j706f_votes_test(bool fixture, bool providers_ok);
#endif
#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
void __init j706f_rpmh_test(bool fixture, bool providers_ok);
#endif
#ifdef CONFIG_TB_J706F_TOUCH_BOB_RAM
void __init j706f_touch_bob_observe(bool fixture, bool providers_ok);
#elif defined(CONFIG_TB_J706F_TOUCH_AO_RAM)
void __init j706f_touch_ao_observe(bool fixture, bool providers_ok);
#elif defined(CONFIG_TB_J706F_TOUCH_SYNC_RAM)
void __init j706f_touch_sync_observe(bool fixture, bool providers_ok);
#elif defined(CONFIG_TB_J706F_TOUCH_OWNER_RAM)
void __init j706f_touch_owner_observe(bool fixture, bool providers_ok);
#elif defined(CONFIG_TB_J706F_TOUCH_BIAS_RAM)
int __init j706f_bias_fixture(void);
void __init j706f_touch_bias_observe(bool fixture, bool providers_ok);
#elif defined(CONFIG_TB_J706F_TOUCH_POWER_RAM)
void __init j706f_touch_power_observe(bool fixture, bool providers_ok);
#elif defined(CONFIG_TB_J706F_TOUCH_RAM)
void __init j706f_touch_observe(bool fixture, bool providers_ok);
#endif
#elif defined(CONFIG_TB_J706F_SCREEN_RAM)
#define DIAG_TAG "J706F-DIAG-v5 "
#elif defined(CONFIG_TB_J706F_ACK_RAM)
#define DIAG_TAG "J706F-DIAG-v4 "
#endif

#ifdef CONFIG_TB_J706F_RAM_DIAG
#ifdef CONFIG_TB_J706F_RAM_SMP
#define DIAG_TAG "J706F-DIAG-v3 "
#define DIAG_ROW __dtb_j706f_diag_smp_begin
#define DIAG_VIRT __dtb_j706f_virt_smp_begin
#else
#define DIAG_TAG "J706F-DIAG-v2 "
#define DIAG_ROW __dtb_j706f_diag_begin
#define DIAG_VIRT __dtb_j706f_virt_begin
#endif
extern const u8 DIAG_ROW[];
extern const u8 DIAG_VIRT[];
void __init j706f_diag_handoff(void *dt, int size);
#else
static inline void j706f_diag_handoff(void *dt, int size) { }
#endif

#endif
