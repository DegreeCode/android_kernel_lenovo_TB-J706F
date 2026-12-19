# SPDX-License-Identifier: GPL-2.0
obj-$(CONFIG_TB_J706F_SMMU_RAM) += j706f-smmu.o
obj-$(CONFIG_QCOM_IOMMU) += qcom_iommu.o
obj-$(CONFIG_ARM_SMMU) += arm_smmu.o
arm_smmu-objs += arm-smmu.o
ifdef CONFIG_TB_J706F_HANDOFF_RAM
arm_smmu-objs += j706f-smmu.o j706f-import.o
arm_smmu-$(CONFIG_TB_J706F_MDP_RAM) += j706f-mdp.o
else
arm_smmu-objs += arm-smmu-impl.o arm-smmu-nvidia.o
arm_smmu-$(CONFIG_ARM_SMMU_QCOM) += arm-smmu-qcom.o
arm_smmu-$(CONFIG_ARM_SMMU_QCOM_DEBUG) += arm-smmu-qcom-debug.o
endif
arm_smmu-$(CONFIG_TB_J706F_MDP_RAM) += j706f-mdp.o
