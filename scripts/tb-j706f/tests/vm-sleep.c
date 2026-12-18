// SPDX-License-Identifier: GPL-2.0-only
/* Trigger suspend-to-idle in an isolated ARM64 virt guest only. */
#include <asm/errno.h>
#include <linux/time_types.h>
#include "vm-common.h"

#define CLOCK_MONOTONIC 1
#define CLOCK_BOOTTIME 7
#define NS 1000000000LL
#define ALARM "/sys/class/rtc/rtc0/wakealarm"

static void set_value(const char *name, const char *value, size_t len)
{
	long fd = open_file(name, O_WRONLY);
	long n = call(write, fd, value, len, 0, 0);

	call(close, fd, 0, 0, 0, 0);
	if (n != len)
		check(name, n < 0 ? n : -EIO);
}

static long read_value(const char *path, char *buf, size_t len)
{
	long fd = open_file(path, O_RDONLY);
	long n = call(read, fd, buf, len, 0, 0);

	call(close, fd, 0, 0, 0, 0);
	if (n <= 0)
		check("sysfs value", n ?: -EIO);
	return n;
}

static int number(const char *path)
{
	char buf[32];
	long len = read_value(path, buf, sizeof(buf));
	int n = 0;

	for (int i = 0; i < len && buf[i] != '\n'; i++) {
		if (buf[i] < '0' || buf[i] > '9' || n > 10000000)
			check("counter", -EINVAL);
		n = n * 10 + buf[i] - '0';
	}
	return n;
}

static long long now(int id)
{
	struct __kernel_timespec t;
	long rc = call(clock_gettime, id, &t, 0, 0, 0);

	if (rc)
		check("clock", rc);
	return t.tv_sec * NS + t.tv_nsec;
}

void _start(void)
{
	static const char machine[] = "linux,dummy-virt";
	const struct __kernel_timespec pause = { .tv_sec = 1 };
	char name[32];
	int success;

	mount_fs("proc", "/proc");
	mount_fs("sysfs", "/sys");
	if (read_value("/proc/device-tree/compatible", name, sizeof(name)) != sizeof(machine))
		check("wrong machine", -ENODEV);
	for (int i = 0; i < sizeof(machine); i++)
		if (name[i] != machine[i])
			check("wrong machine", -ENODEV);

	success = number("/sys/power/suspend_stats/success");
	for (int round = 0; round < 3; round++) {
		long long b, m, elapsed, monotonic;

		check("settle", call(nanosleep, &pause, 0, 0, 0, 0));
		set_value(ALARM, "0", 1);
		set_value(ALARM, "+5", 2);
		b = now(CLOCK_BOOTTIME);
		m = now(CLOCK_MONOTONIC);
		set_value("/sys/power/state", "freeze", 6);
		elapsed = now(CLOCK_BOOTTIME) - b;
		monotonic = now(CLOCK_MONOTONIC) - m;
		check("successful PM cycle",
		      number("/sys/power/suspend_stats/success") == ++success ? 0 : -EIO);
		check("no failed PM cycles", number("/sys/power/suspend_stats/fail") ? -EIO : 0);
		check("RTC wake interval", elapsed >= 3 * NS && elapsed <= 12 * NS ? 0 : -ETIME);
		/* s2idle_loop does not enter syscore_suspend. Both clocks run. */
		check("s2idle clock continuity",
		      monotonic >= 3 * NS && monotonic <= 12 * NS ? 0 : -ETIME);
	}
	write_str("J706F SLEEP PASS\n");
	finish();
}
