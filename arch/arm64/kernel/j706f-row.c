// SPDX-License-Identifier: GPL-2.0-only
/* Lenovo's ROW bootloader applies a downstream overlay before entering Linux. */
#include <linux/arm-smccc.h>
#include <linux/array_size.h>
#include <linux/init.h>
#include <linux/libfdt.h>
#include <linux/printk.h>
#include <uapi/linux/psci.h>

#include <asm/memory.h>
#include <asm/processor.h>
#include <asm/sections.h>

#include "j706f-row.h"
#include "j706f-row-fdt.h"

static u8 row_fdt[ROW_TREE_SIZE] __initdata __aligned(8);

void __init j706f_row_handoff(void *fdt, phys_addr_t phys, int size)
{
	struct arm_smccc_res res;
	int ret;

	/* Let the normal early scanner handle a missing or invalid FDT header. */
	if (!fdt || size < (int)sizeof(struct fdt_header) || fdt_check_header(fdt))
		return;
#if defined(CONFIG_TB_J706F_ACK_RAM) || defined(CONFIG_TB_J706F_SCREEN_RAM) || \
	defined(CONFIG_TB_J706F_POWER_RAM)
	BUILD_BUG_ON(IS_ENABLED(CONFIG_TB_J706F_POWER_RAM) &&
		     (((IS_ENABLED(CONFIG_DRM) || IS_ENABLED(CONFIG_I2C)) &&
		       !IS_ENABLED(CONFIG_TB_J706F_KMS_RAM)) ||
		      IS_ENABLED(CONFIG_INPUT) || IS_ENABLED(CONFIG_FB) ||
		      IS_ENABLED(CONFIG_I2C_QCOM_GENI) || IS_ENABLED(CONFIG_DRM_MSM) ||
		      IS_ENABLED(CONFIG_NET) || IS_ENABLED(CONFIG_DEVTMPFS)));
	BUILD_BUG_ON(IS_ENABLED(CONFIG_TB_J706F_KMS_RAM) &&
		     (!IS_ENABLED(CONFIG_TB_J706F_SPLASH_RAM) ||
		      IS_ENABLED(CONFIG_DRM_SIMPLEDRM) || IS_ENABLED(CONFIG_DRM_MIPI_DSI)));
	BUILD_BUG_ON(IS_ENABLED(CONFIG_BLOCK) || IS_ENABLED(CONFIG_MODULES) ||
		     IS_ENABLED(CONFIG_SCSI_UFSHCD) || IS_ENABLED(CONFIG_MMC) ||
		     IS_ENABLED(CONFIG_USB_SUPPORT) || IS_ENABLED(CONFIG_MTD) ||
		     IS_ENABLED(CONFIG_SOUND) || IS_ENABLED(CONFIG_PCI) ||
		     (IS_ENABLED(CONFIG_TB_J706F_ACK_RAM) && IS_ENABLED(CONFIG_SPMI)) ||
		     (IS_ENABLED(CONFIG_TB_J706F_SCREEN_RAM) && IS_ENABLED(CONFIG_NET)) ||
		     !IS_ENABLED(CONFIG_CMDLINE_FORCE) || !IS_ENABLED(CONFIG_INITRAMFS_FORCE));
#else
	/* Native boot and the test machine need no downstream translation. */
	if (row_passthrough(fdt))
		return;
#endif
	if ((IS_ENABLED(CONFIG_TB_J706F_ACK_RAM) ||
	     IS_ENABLED(CONFIG_TB_J706F_SCREEN_RAM) ||
	     IS_ENABLED(CONFIG_TB_J706F_POWER_RAM)) && diag_virt(fdt)) {
		ret = 0;
	} else {
		ret = row_handoff_tree(fdt, size, phys, __pa_symbol(_text), __pa_symbol(_end),
				       __dtb_j706f_native_begin,
				       __dtb_j706f_native_end - __dtb_j706f_native_begin,
				       row_fdt, sizeof(row_fdt));
	}
#ifdef CONFIG_TB_J706F_POWER_RAM
	/* The normal board validates the handoff only. No peripheral consumers. */
	if (!ret)
		ret = diag_build_tree(fdt, size, __pa_symbol(_text), __pa_symbol(_end),
				      J706F_POWER_TREE, J706F_POWER_VIRT,
				      row_fdt, sizeof(row_fdt));
#elif defined(CONFIG_TB_J706F_SCREEN_RAM)
	/* Never probe the unrestricted native tree in the screen profile. */
	if (!ret)
		ret = diag_build_tree(fdt, size, __pa_symbol(_text), __pa_symbol(_end),
				      __dtb_j706f_screen_begin, __dtb_j706f_screen_virt_begin,
				      row_fdt, sizeof(row_fdt));
#elif defined(CONFIG_TB_J706F_ACK_RAM)
	/* Validate the real tree above but expose only the isolated test tree. */
	if (!ret)
		ret = diag_build_tree(fdt, size, __pa_symbol(_text), __pa_symbol(_end),
				      __dtb_j706f_stage_begin, __dtb_j706f_stage_virt_begin,
				      row_fdt, sizeof(row_fdt));
#endif
	if (!ret)
		memcpy(fdt, row_fdt, fdt_totalsize(row_fdt));
	memzero_explicit(row_fdt, sizeof(row_fdt));
	if (!ret) {
		if (IS_ENABLED(CONFIG_TB_J706F_KMS_RAM))
			pr_info("TB-J706F: isolated kms test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_SPLASH_RAM))
			pr_info("TB-J706F: isolated splash test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_MDP_RAM))
			pr_info("TB-J706F: isolated mdp test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_HANDOFF_RAM))
			pr_info("TB-J706F: isolated handoff test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_SMMU_RAM))
			pr_info("TB-J706F: isolated smmu test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_ICC_RAM))
			pr_info("TB-J706F: isolated icc test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_TOUCH_INHERIT_RAM))
			pr_info("TB-J706F: isolated touch-inherit test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_TOUCH_VOTES_RAM))
			pr_info("TB-J706F: isolated touch-votes test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_TOUCH_RPMH_RAM))
			pr_info("TB-J706F: isolated touch-rpmh test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_TOUCH_BOB_RAM))
			pr_info("TB-J706F: isolated touch-bob test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_TOUCH_AO_RAM))
			pr_info("TB-J706F: isolated touch-ao test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_TOUCH_SYNC_RAM))
			pr_info("TB-J706F: isolated touch-sync test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_TOUCH_OWNER_RAM))
			pr_info("TB-J706F: isolated touch-owner test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_TOUCH_BIAS_RAM))
			pr_info("TB-J706F: isolated touch-bias test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_TOUCH_POWER_RAM))
			pr_info("TB-J706F: isolated touch-power test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_TOUCH_RAM))
			pr_info("TB-J706F: isolated touch-id test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_PINS_RAM))
			pr_info("TB-J706F: isolated pins test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_POWER_RAM))
			pr_info("TB-J706F: isolated power test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_SCREEN_RAM))
			pr_info("TB-J706F: isolated screen test tree selected\n");
		else if (IS_ENABLED(CONFIG_TB_J706F_ACK_RAM))
			pr_info("TB-J706F: isolated ACK test tree selected\n");
		else
			pr_info("TB-J706F: accepted ROW handoff into the native board tree\n");
		return;
	}

	/* Never enumerate a rejected legacy device tree. */
	pr_crit("TB-J706F: incompatible firmware handoff (%d)\n", ret);
	if (!fdt_node_check_compatible(fdt, fdt_path_offset(fdt, "/psci"), "arm,psci-1.0")) {
		if (diag_string(fdt, "/psci", "method", "smc"))
			arm_smccc_smc(PSCI_0_2_FN_SYSTEM_RESET, 0, 0, 0, 0, 0, 0, 0, &res);
		else if (diag_string(fdt, "/psci", "method", "hvc"))
			arm_smccc_hvc(PSCI_0_2_FN_SYSTEM_RESET, 0, 0, 0, 0, 0, 0, 0, &res);
	}
	for (;;)
		cpu_relax();
}
