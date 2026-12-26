// SPDX-License-Identifier: GPL-2.0-only
/* Keep PM internals separate from the public hardware information symbols. */
#include <linux/kernel.h>
#include <linux/suspend.h>
#include <linux/timekeeping.h>
#include <misc/hardware.h>

ssize_t hwinfo_sleep_status(char *buf, size_t size)
{
	/* The boot offset excludes time spent awake with the screen off. */
	s64 asleep_ms = ktime_to_ms(ktime_mono_to_any(0, TK_OFFS_BOOT));

	return scnprintf(buf, size,
			 "system_sleep: success=%d fail=%d asleep_ms=%lld\n",
			 READ_ONCE(suspend_stats.success),
			 READ_ONCE(suspend_stats.fail), asleep_ms);
}
