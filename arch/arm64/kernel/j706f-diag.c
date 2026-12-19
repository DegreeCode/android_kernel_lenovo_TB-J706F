// SPDX-License-Identifier: GPL-2.0-only
/* Early, opt-in handoff for the isolated TB-J706F RAM test. */
#include <linux/arm-smccc.h>
#include <linux/init.h>
#include <linux/libfdt.h>
#include <uapi/linux/psci.h>

#include <asm/boot.h>
#include <asm/memory.h>
#include <asm/processor.h>
#include <asm/sections.h>
#include <asm/setup.h>

#include "j706f-diag.h"
#include "j706f-handoff.h"

static u8 diag_fdt[DIAG_TREE_SIZE] __initdata __aligned(8);

void __init j706f_diag_handoff(void *dt, int size)
{
	struct arm_smccc_res res;

	BUILD_BUG_ON(IS_ENABLED(CONFIG_BLOCK) || IS_ENABLED(CONFIG_MODULES) ||
		     IS_ENABLED(CONFIG_NET) || IS_ENABLED(CONFIG_ARCH_QCOM) ||
		     IS_ENABLED(CONFIG_BOOT_CONFIG) || IS_ENABLED(CONFIG_EFI) ||
		     !IS_ENABLED(CONFIG_CMDLINE_FORCE) ||
		     !IS_ENABLED(CONFIG_INITRAMFS_FORCE));

	if (size > 0 && !diag_build_tree(dt, size, __pa_symbol(_text),
					 __pa_symbol(_end), DIAG_ROW,
					 DIAG_VIRT, diag_fdt, sizeof(diag_fdt))) {
		/* The original fixmap covers at least the packed replacement. */
		memcpy(dt, diag_fdt, fdt_totalsize(diag_fdt));
		memzero_explicit(diag_fdt, sizeof(diag_fdt));
		return;
	}

	/* No normal boot or probing of the incoming tree on rejection. */
	if (dt && size >= sizeof(struct fdt_header) && !fdt_check_header(dt) &&
	    !fdt_node_check_compatible(dt, fdt_path_offset(dt, "/psci"), "arm,psci-1.0")) {
		if (diag_string(dt, "/psci", "method", "smc"))
			arm_smccc_smc(PSCI_0_2_FN_SYSTEM_RESET, 0, 0, 0, 0, 0, 0, 0, &res);
		else if (diag_string(dt, "/psci", "method", "hvc"))
			arm_smccc_hvc(PSCI_0_2_FN_SYSTEM_RESET, 0, 0, 0, 0, 0, 0, 0, &res);
	}
	for (;;)
		cpu_relax();
}
