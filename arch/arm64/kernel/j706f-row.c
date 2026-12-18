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
	/* Native boot and the test machine need no downstream translation. */
	if (row_passthrough(fdt))
		return;

	ret = row_handoff_tree(fdt, size, phys, __pa_symbol(_text), __pa_symbol(_end),
			       __dtb_j706f_native_begin,
			       __dtb_j706f_native_end - __dtb_j706f_native_begin,
			       row_fdt, sizeof(row_fdt));
	if (!ret)
		memcpy(fdt, row_fdt, fdt_totalsize(row_fdt));
	memzero_explicit(row_fdt, sizeof(row_fdt));
	if (!ret) {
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
