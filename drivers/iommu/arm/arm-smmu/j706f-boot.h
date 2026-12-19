/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_BOOT_H
#define J706F_BOOT_H

#include "arm-smmu.h"

#define ROW_GROUPS	79
#define ROW_CB_LIMIT	80
#define ROW_MDP_ID	0x800
#define ROW_MDP_MASK	0x440

struct j706f_snapshot {
	u32 id0, id1, id2, cr0;
	u32 smr[ROW_GROUPS];
	u32 s2cr[ROW_GROUPS];
};

#ifdef CONFIG_TB_J706F_HANDOFF_RAM
struct platform_device;

#ifdef CONFIG_TB_J706F_MDP_RAM
int j706f_mdp_register(struct arm_smmu_device *smmu);
int j706f_mdp_fixture(struct arm_smmu_device *smmu);
int j706f_mdp_xlate(struct device *dev, const struct of_phandle_args *spec);
#endif

int j706f_handoff_probe(struct platform_device *pdev, struct arm_smmu_device *smmu);
int j706f_configure(struct arm_smmu_device *smmu);
int j706f_lookup(struct arm_smmu_device *smmu, u16 id, u16 mask);
int j706f_import(struct arm_smmu_device *smmu, const struct j706f_snapshot *s);
int j706f_verify(struct arm_smmu_device *smmu, const struct j706f_snapshot *s);
#endif
#endif
