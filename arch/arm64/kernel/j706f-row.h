/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_ROW_H
#define J706F_ROW_H

#ifdef CONFIG_TB_J706F_POWER_RAM
#ifdef CONFIG_TB_J706F_KMS_RAM
#define J706F_POWER_TREE __dtb_j706f_kms_begin
#elif defined(CONFIG_TB_J706F_SPLASH_RAM)
#define J706F_POWER_TREE __dtb_j706f_splash_begin
#elif defined(CONFIG_TB_J706F_MDP_RAM)
#define J706F_POWER_TREE __dtb_j706f_mdp_begin
#elif defined(CONFIG_TB_J706F_HANDOFF_RAM)
#define J706F_POWER_TREE __dtb_j706f_handoff_begin
#elif defined(CONFIG_TB_J706F_SMMU_RAM)
#define J706F_POWER_TREE __dtb_j706f_smmu_begin
#elif defined(CONFIG_TB_J706F_ICC_RAM)
#define J706F_POWER_TREE __dtb_j706f_icc_begin
#elif defined(CONFIG_TB_J706F_TOUCH_INHERIT_RAM)
#define J706F_POWER_TREE __dtb_j706f_touch_inherit_begin
#elif defined(CONFIG_TB_J706F_TOUCH_VOTES_RAM)
#define J706F_POWER_TREE __dtb_j706f_touch_votes_begin
#elif defined(CONFIG_TB_J706F_TOUCH_RPMH_RAM)
#define J706F_POWER_TREE __dtb_j706f_touch_rpmh_begin
#elif defined(CONFIG_TB_J706F_TOUCH_BOB_RAM)
#define J706F_POWER_TREE __dtb_j706f_touch_bob_begin
#elif defined(CONFIG_TB_J706F_TOUCH_AO_RAM)
#define J706F_POWER_TREE __dtb_j706f_touch_ao_begin
#elif defined(CONFIG_TB_J706F_TOUCH_SYNC_RAM)
#define J706F_POWER_TREE __dtb_j706f_touch_sync_begin
#elif defined(CONFIG_TB_J706F_TOUCH_OWNER_RAM)
#define J706F_POWER_TREE __dtb_j706f_touch_owner_begin
#elif defined(CONFIG_TB_J706F_TOUCH_BIAS_RAM)
#define J706F_POWER_TREE __dtb_j706f_touch_bias_begin
#elif defined(CONFIG_TB_J706F_TOUCH_POWER_RAM)
#define J706F_POWER_TREE __dtb_j706f_touch_power_begin
#elif defined(CONFIG_TB_J706F_TOUCH_RAM)
#define J706F_POWER_TREE __dtb_j706f_touch_id_begin
#elif defined(CONFIG_TB_J706F_PINS_RAM)
#define J706F_POWER_TREE __dtb_j706f_pins_begin
#else
#define J706F_POWER_TREE __dtb_j706f_power_begin
#endif
extern const u8 J706F_POWER_TREE[];
#ifdef CONFIG_TB_J706F_MDP_RAM
#define J706F_POWER_VIRT __dtb_j706f_mdp_virt_begin
#else
#define J706F_POWER_VIRT __dtb_j706f_power_virt_begin
#endif
extern const u8 J706F_POWER_VIRT[];
#elif defined(CONFIG_TB_J706F_SCREEN_RAM)
extern const u8 __dtb_j706f_screen_begin[];
extern const u8 __dtb_j706f_screen_virt_begin[];
#elif defined(CONFIG_TB_J706F_ACK_RAM)
extern const u8 __dtb_j706f_stage_begin[];
extern const u8 __dtb_j706f_stage_virt_begin[];
#endif

#ifdef CONFIG_TB_J706F_ROW_HANDOFF
extern const u8 __dtb_j706f_native_begin[];
extern const u8 __dtb_j706f_native_end[];
void __init j706f_row_handoff(void *fdt, phys_addr_t phys, int size);
#else
static inline void j706f_row_handoff(void *fdt, phys_addr_t phys, int size) { }
#endif

#endif
