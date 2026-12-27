// SPDX-License-Identifier: GPL-2.0-only
/* Bounded RAM boot diagnostics. No access to old or raw logs from userspace. */
#include <linux/crc32.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kdebug.h>
#include <linux/kmsg_dump.h>
#include <linux/notifier.h>
#include <linux/pearl_boot_audit.h>
#include <generated/utsrelease.h>
#include <linux/kobject.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>

/*
 * Normal printk replay reaches the reserved console when ramoops binds.
 * The slot is a one-based index in this build's initcall table. It names
 * the current synchronous initcall, which is not necessarily the culprit.
 * Stage names are string literals with lifetime beyond free_initmem().
 */
static const char *current_stage = "start";
static unsigned int current_slot;

void pearl_boot_stage(const char *stage)
{
	WRITE_ONCE(current_slot, 0);
	smp_wmb(); /* Clear the previous slot before publishing the stage. */
	WRITE_ONCE(current_stage, stage);
	smp_wmb(); /* Publish the stage before its first nonzero slot. */
	pr_notice("pearl-audit release=%s stage=%s\n", UTS_RELEASE, stage);
}

void __init pearl_boot_slot(unsigned int slot)
{
	WRITE_ONCE(current_slot, slot);
}

void pearl_boot_fault(const char *kind)
{
	const char *stage = READ_ONCE(current_stage);
	unsigned int slot;

	smp_rmb(); /* A new stage must not see the previous slot. */
	slot = READ_ONCE(current_slot);
	smp_rmb(); /* A new slot must also see the stage change. */
	/* A panic can interrupt the writer. Never spin waiting for it. */
	if (stage != READ_ONCE(current_stage))
		slot = 0;

	pr_emerg("pearl-audit release=%s fault=%s phase=%s slot=%u\n",
		 UTS_RELEASE, kind, stage, slot);
}

static int audit_panic(struct notifier_block *nb, unsigned long event, void *arg)
{
	pearl_boot_fault("panic");
	return NOTIFY_DONE;
}

static int audit_die(struct notifier_block *nb, unsigned long event, void *arg)
{
	if (event == DIE_OOPS)
		pearl_boot_fault("oops");
	return NOTIFY_DONE;
}

static struct notifier_block panic_nb = {
	.notifier_call = audit_panic,
	.priority = INT_MAX,
};

static struct notifier_block die_nb = {
	.notifier_call = audit_die,
	.priority = INT_MAX,
};

static int __init pearl_fault_init(void)
{
	int ret = register_die_notifier(&die_nb);

	if (ret)
		return ret;
	return atomic_notifier_chain_register(&panic_notifier_list, &panic_nb);
}
early_initcall(pearl_fault_init);

static struct kobject *audit_dir;
static struct kmsg_dumper cursor = { .active = true };
static char line[4096];
static unsigned long published;
static bool unavailable;

static ssize_t present_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "1\n");
}

#define OBSERVATION(name) __ATTR(name, 0444, present_show, NULL)
enum observation {
	BOOT, BUG_SEEN, OOPS, WARN_SEEN, REFCOUNT, PANIC, GAP,
	SEC_60, SEC_180, SEC_300, FINISHED, PSTORE_READY, CFI, SCS, KFENCE, BARK
};

static struct kobj_attribute markers[] = {
	[BOOT] = OBSERVATION(banner),
	[BUG_SEEN] = OBSERVATION(bug),
	[OOPS] = OBSERVATION(oops),
	[WARN_SEEN] = OBSERVATION(warning),
	[REFCOUNT] = OBSERVATION(refcount),
	[PANIC] = OBSERVATION(panic),
	[GAP] = OBSERVATION(incomplete),
	[SEC_60] = OBSERVATION(sample_60),
	[SEC_180] = OBSERVATION(sample_180),
	[SEC_300] = OBSERVATION(sample_300),
	[FINISHED] = OBSERVATION(finished),
	[PSTORE_READY] = OBSERVATION(ramoops),
	[CFI] = OBSERVATION(cfi),
	[SCS] = OBSERVATION(scs),
	[KFENCE] = OBSERVATION(kfence),
	[BARK] = OBSERVATION(watchdog),
};

static void publish(enum observation id)
{
	if (published & BIT(id))
		return;
	if (sysfs_create_file(audit_dir, &markers[id].attr)) {
		unavailable = true;
		return;
	}
	published |= BIT(id);
}

/*
 * Keep only a bounded identifier for the warning site. Match it against
 * the exact build's symbols offline. Never export a log line, caller
 * address, PID, path, register value or stack contents.
 */
static struct warning_site {
	struct kobj_attribute attr;
	char name[40];
} sites[8];

static void record_site(const char *warning, size_t len)
{
	const char *at = strnstr(warning, " at ", len);
	const char *end, *name, *colon;
	unsigned int lineno = 0;
	unsigned int i;
	u32 id;
	char key[40];

	if (!at)
		return;
	at += 4;
	end = strnchr(at, len - (at - warning), '+');
	if (!end)
		return;
	name = end;
	while (name > at && name[-1] != ' ')
		name--;
	if (name == end || end - name >= 128)
		return;
	if (name > at) {
		colon = strnchr(at, len - (at - warning), ':');
		if (colon && colon < name) {
			while (++colon < name && *colon >= '0' && *colon <= '9')
				lineno = lineno * 10 + *colon - '0';
		}
	}
	id = crc32_le(~0U, name, end - name) ^ ~0U;
	scnprintf(key, sizeof(key), "site_%08x_%u", id, lineno);
	for (i = 0; i < ARRAY_SIZE(sites); i++) {
		struct warning_site *site = &sites[i];

		if (!strcmp(site->name, key))
			return;
		if (site->name[0])
			continue;
		strlcpy(site->name, key, sizeof(site->name));
		sysfs_attr_init(&site->attr.attr);
		site->attr.attr.name = site->name;
		site->attr.attr.mode = 0444;
		site->attr.show = present_show;
		if (sysfs_create_file(audit_dir, &site->attr.attr))
			unavailable = true;
		return;
	}
	publish(GAP);
}

static void inspect_record(size_t len)
{
	if (!len || len >= sizeof(line) - 1) {
		publish(GAP);
		return;
	}
	line[len] = 0;
	if (strnstr(line, "Linux version ", len))
		publish(BOOT);
	if (strnstr(line, "pearl-audit release=" UTS_RELEASE " store=ready", len))
		publish(PSTORE_READY);
	if (strnstr(line, "CFI failure", len))
		publish(CFI);
	if (strnstr(line, "corrupted shadow stack", len))
		publish(SCS);
	if (strnstr(line, "BUG: KFENCE", len))
		publish(KFENCE);
	if (strnstr(line, "Watchdog bark!", len))
		publish(BARK);
	if (strnstr(line, "BUG:", len))
		publish(BUG_SEEN);
	if (strnstr(line, "Oops:", len) ||
	    strnstr(line, "Internal error:", len))
		publish(OOPS);
	if (strnstr(line, "WARNING: CPU:", len)) {
		publish(WARN_SEEN);
		record_site(line, len);
	}
	if (strnstr(line, "refcount_t:", len))
		publish(REFCOUNT);
	if (strnstr(line, "Kernel panic", len))
		publish(PANIC);
}

static void sample(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(audit_work, sample);

/*
 * There is one reader. kmsg_dump_get_line() advances over overwritten
 * records, so a sequence jump makes a negative result inconclusive.
 * The cursor starts at sequence zero, independent of userspace clear_seq.
 */
static void sample(struct work_struct *work)
{
	unsigned int limit = 8192;
	u64 seq = cursor.cur_seq;
	u64 elapsed = ktime_get_boot_ns() / NSEC_PER_SEC;
	size_t len;

	while (kmsg_dump_get_line(&cursor, false, line, sizeof(line), &len)) {
		seq++;
		if (cursor.cur_seq != seq) {
			publish(GAP);
			seq = cursor.cur_seq;
		}
		inspect_record(len);
		if (!--limit) {
			schedule_delayed_work(&audit_work, 1);
			return;
		}
		cond_resched();
	}
	memset(line, 0, sizeof(line));
	if (test_taint(TAINT_WARN))
		publish(WARN_SEEN);
	if (test_taint(TAINT_DIE))
		publish(OOPS);
	if (unavailable)
		publish(GAP);
	if (elapsed >= 60)
		publish(SEC_60);
	if (elapsed >= 180)
		publish(SEC_180);
	if (elapsed >= 300)
		publish(SEC_300);
	if (elapsed >= 900) {
		publish(FINISHED);
		return;
	}
	schedule_delayed_work(&audit_work, 3 * HZ);
}

static int __init pearl_boot_audit_init(void)
{
	audit_dir = kobject_create_and_add("pearl_boot", kernel_kobj);
	if (!audit_dir)
		return -ENOMEM;
	schedule_delayed_work(&audit_work, 0);
	return 0;
}
late_initcall(pearl_boot_audit_init);
