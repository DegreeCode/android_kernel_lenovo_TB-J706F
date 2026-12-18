// SPDX-License-Identifier: GPL-2.0-only
/* Early, opt-in handoff for the isolated TB-J706F RAM test. */
#include <linux/arm-smccc.h>
#include <linux/cacheinfo.h>
#include <linux/init.h>
#include <linux/libfdt.h>
#include <linux/reboot.h>
#include <linux/timer.h>
#include <uapi/linux/psci.h>

#include <asm/boot.h>
#include <asm/memory.h>
#include <asm/sections.h>
#include <asm/setup.h>

#include "j706f-diag.h"
#include "j706f-handoff.h"

static u8 diag_fdt[DIAG_TREE_SIZE] __initdata __aligned(8);
static struct timer_list deadline;

static void diag_reset(struct timer_list *timer)
{
	pr_emerg(DIAG_TAG "DEADLINE\n");
	emergency_restart();
}

static int __init diag_deadline(void)
{
	timer_setup(&deadline, diag_reset, TIMER_PINNED);
	mod_timer(&deadline, jiffies + 10 * HZ);
	return 0;
}
/* Arm the boot CPU timer before bringing up any secondary interfaces. */
early_initcall(diag_deadline);

static int __init diag_report(void)
{
	const struct cpu_cacheinfo *ci = get_cpu_cacheinfo(0);
#ifdef CONFIG_TB_J706F_RAM_SMP
	unsigned int cpu, mapped = 0;
#endif

	/* Record only the alignment remainder, never a full kernel address. */
	pr_info(DIAG_TAG "IMAGE-MOD-2M=%#lx\n",
		(unsigned long)(__pa_symbol(_text) % MIN_KIMG_ALIGN));
	pr_info(DIAG_TAG "CACHE levels=%u leaves=%u mapped=%u\n",
		ci->num_levels, ci->num_leaves, ci->cpu_map_populated);
#ifdef CONFIG_TB_J706F_RAM_SMP
	for_each_online_cpu(cpu) {
		const struct cpu_cacheinfo *other = get_cpu_cacheinfo(cpu);

		if (other->cpu_map_populated && other->num_levels == ci->num_levels &&
		    other->num_leaves == ci->num_leaves)
			mapped++;
	}
	pr_info(DIAG_TAG "SMP online=%u mapped=%u\n", num_online_cpus(), mapped);
#endif
	return 0;
}
late_initcall_sync(diag_report);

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
