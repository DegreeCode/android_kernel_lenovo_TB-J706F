// SPDX-License-Identifier: GPL-2.0-only
/* Shared restart deadline and non-identifying RAM diagnostic markers. */
#include <linux/cacheinfo.h>
#include <linux/init.h>
#include <linux/reboot.h>
#include <linux/timer.h>

#include <asm/boot.h>
#include <asm/memory.h>
#include <asm/sections.h>

#include "j706f-diag.h"

static struct timer_list deadline;

static void diag_reset(struct timer_list *timer)
{
	pr_emerg(DIAG_TAG "DEADLINE\n");
	emergency_restart();
}

static int __init diag_deadline(void)
{
	unsigned int seconds = IS_ENABLED(CONFIG_TB_J706F_ACK_RAM) ? 20 : 10;

	if (IS_ENABLED(CONFIG_TB_J706F_SCREEN_RAM))
		seconds = 90;
	if (IS_ENABLED(CONFIG_TB_J706F_POWER_RAM))
		seconds = 25;
	timer_setup(&deadline, diag_reset, TIMER_PINNED);
	mod_timer(&deadline, jiffies + seconds * HZ);
	return 0;
}
/* Arm the boot CPU timer before bringing up any secondary interfaces. */
early_initcall(diag_deadline);

static int __init diag_report(void)
{
	const struct cpu_cacheinfo *ci = get_cpu_cacheinfo(0);
#if defined(CONFIG_TB_J706F_RAM_SMP) || defined(CONFIG_TB_J706F_ROW_HANDOFF)
	unsigned int cpu, mapped = 0;
#endif

	/* Record only the alignment remainder, never a full kernel address. */
	pr_info(DIAG_TAG "IMAGE-MOD-2M=%#lx\n",
		(unsigned long)(__pa_symbol(_text) % MIN_KIMG_ALIGN));
	pr_info(DIAG_TAG "CACHE levels=%u leaves=%u mapped=%u\n",
		ci->num_levels, ci->num_leaves, ci->cpu_map_populated);
#if defined(CONFIG_TB_J706F_RAM_SMP) || defined(CONFIG_TB_J706F_ROW_HANDOFF)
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
