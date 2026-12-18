// SPDX-License-Identifier: GPL-2.0-only
/* Freestanding arm64 PID 1. No runtime loader, filesystem mounts or shell. */
#include <asm/unistd.h>
#include <linux/fcntl.h>
#include <linux/reboot.h>
#include <linux/sysinfo.h>
#include <linux/time_types.h>
#include <linux/utsname.h>

static long sys(long nr, unsigned long a, unsigned long b,
		unsigned long c, unsigned long d)
{
	register unsigned long x0 __asm__("x0") = a;
	register unsigned long x1 __asm__("x1") = b;
	register unsigned long x2 __asm__("x2") = c;
	register unsigned long x3 __asm__("x3") = d;
	register long x8 __asm__("x8") = nr;

	__asm__ volatile("svc #0" : "+r"(x0)
			 : "r"(x1), "r"(x2), "r"(x3), "r"(x8)
			 : "memory", "cc");
	return (long)x0;
}

static long logfd;

static void note(const char *s)
{
	unsigned long n = 0;

	while (s[n])
		n++;
	if (logfd < 0 || sys(__NR_write, logfd, (unsigned long)s, n, 0) != n)
		sys(__NR_write, 1, (unsigned long)s, n, 0);
}

static int equal(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

void _start(void)
{
	struct new_utsname name;
	struct sysinfo info;
	struct __kernel_timespec a, b;
	const struct __kernel_timespec delay = { .tv_sec = 1 };
	int ok;

	/* Check the initial console before opening the log descriptor. */
	ok = sys(__NR_fcntl, 0, F_GETFD, 0, 0) >= 0 &&
	     sys(__NR_fcntl, 1, F_GETFD, 0, 0) >= 0 &&
	     sys(__NR_fcntl, 2, F_GETFD, 0, 0) >= 0;
	logfd = sys(__NR_openat, AT_FDCWD, (unsigned long)"/dev/kmsg", O_WRONLY, 0);
	note("<3>J706F-DIAG-v2 START\n");
	if (ok)
		note("<3>J706F-DIAG-v2 CONSOLE-PASS\n");
	ok = ok && sys(__NR_getpid, 0, 0, 0, 0) == 1 &&
	     !sys(__NR_uname, (unsigned long)&name, 0, 0, 0) &&
	     equal(name.machine, "aarch64") && equal(name.release, DIAG_RELEASE) &&
	     !sys(__NR_sysinfo, (unsigned long)&info, 0, 0, 0) &&
	     info.totalram * info.mem_unit >= 16UL * 1024 * 1024;
	if (ok)
		note("<3>J706F-DIAG-v2 PID1-ARM64-RAM\n");
	ok = ok && !sys(__NR_clock_gettime, 1, (unsigned long)&a, 0, 0) &&
	     !sys(__NR_nanosleep, (unsigned long)&delay, 0, 0, 0) &&
	     !sys(__NR_clock_gettime, 1, (unsigned long)&b, 0, 0) &&
	     (b.tv_sec - a.tv_sec) * 1000000000L + b.tv_nsec - a.tv_nsec >= 1000000000L;
	if (ok)
		note("<3>J706F-DIAG-v2 TIMER-PASS\n");
	note(ok ? "<3>J706F-DIAG-v2 PASS-RESTART\n" :
		  "<3>J706F-DIAG-v2 FAIL-RESTART\n");
	sys(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
	    LINUX_REBOOT_CMD_RESTART, 0);
	note("<3>J706F-DIAG-v2 RESET-FAILED\n");
	/* Exiting PID 1 invokes the configured panic restart. */
	sys(__NR_exit_group, 1, 0, 0, 0);
	for (;;)
		__asm__ volatile("wfe");
}
