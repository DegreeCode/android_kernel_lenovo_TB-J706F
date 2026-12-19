// SPDX-License-Identifier: GPL-2.0-only
/* Freestanding arm64 PID 1. No runtime loader, filesystem mounts or shell. */
#include <asm/unistd.h>
#include <linux/fcntl.h>
#include <linux/reboot.h>
#include <linux/sysinfo.h>
#include <linux/time_types.h>
#include <linux/utsname.h>

#ifdef DIAG_KMS
#define TAG "<3>J706F-DIAG-v19 "
#elif defined(DIAG_SPLASH)
#define TAG "<3>J706F-DIAG-v12 "
#elif defined(DIAG_MDP)
#define TAG "<3>J706F-DIAG-v11 "
#elif defined(DIAG_HANDOFF)
#define TAG "<3>J706F-DIAG-v10 "
#elif defined(DIAG_SMMU)
#define TAG "<3>J706F-DIAG-v9 "
#elif defined(DIAG_ICC)
#define TAG "<3>J706F-DIAG-v8 "
#elif defined(DIAG_TOUCH_INHERIT)
#define TAG "<3>J706F-DIAG-v29 "
#elif defined(DIAG_TOUCH_VOTES)
#define TAG "<3>J706F-DIAG-v28 "
#elif defined(DIAG_TOUCH_RPMH)
#define TAG "<3>J706F-DIAG-v27 "
#elif defined(DIAG_TOUCH_BOB)
#define TAG "<3>J706F-DIAG-v26 "
#elif defined(DIAG_TOUCH_AO)
#define TAG "<3>J706F-DIAG-v25 "
#elif defined(DIAG_TOUCH_SYNC)
#define TAG "<3>J706F-DIAG-v24 "
#elif defined(DIAG_TOUCH_OWNER)
#define TAG "<3>J706F-DIAG-v23 "
#elif defined(DIAG_TOUCH_BIAS)
#define TAG "<3>J706F-DIAG-v22 "
#elif defined(DIAG_TOUCH_POWER)
#define TAG "<3>J706F-DIAG-v21 "
#elif defined(DIAG_TOUCH)
#define TAG "<3>J706F-DIAG-v20 "
#elif defined(DIAG_PINS)
#define TAG "<3>J706F-DIAG-v7 "
#elif defined(DIAG_POWER)
#define TAG "<3>J706F-DIAG-v6 "
#elif defined(DIAG_SCREEN)
#define TAG "<3>J706F-DIAG-v5 "
#elif defined(DIAG_ACK)
#define TAG "<3>J706F-DIAG-v4 "
#elif defined(DIAG_SMP)
#define TAG "<3>J706F-DIAG-v3 "
#else
#define TAG "<3>J706F-DIAG-v2 "
#endif

static long sys(long nr, unsigned long a, unsigned long b,
		unsigned long c, unsigned long d)
{
	register unsigned long x0 __asm__("x0") = a;
	register unsigned long x1 __asm__("x1") = b;
	register unsigned long x2 __asm__("x2") = c;
	register unsigned long x3 __asm__("x3") = d;
	register unsigned long x4 __asm__("x4") = 0;
	register long x8 __asm__("x8") = nr;

	__asm__ volatile("svc #0" : "+r"(x0)
			 : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8)
			 : "memory", "cc");
	return (long)x0;
}

#ifdef DIAG_ACK
#include "ack-check.h"
#endif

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

#ifdef DIAG_SCREEN
#include "screen.h"
#elif defined(DIAG_KMS)
#include "kms.h"
#endif

#ifdef DIAG_SMP
/* Move the same task through every CPU, then return it to CPU 0. */
static int check_cpus(void)
{
	const struct __kernel_timespec delay = { .tv_nsec = 2000000 };
	struct __kernel_timespec start, end;
	unsigned long mask;
	unsigned int i, cpu;

	for (i = 0; i <= 8; i++) {
		mask = 1UL << (i % 8);
		if (sys(__NR_sched_setaffinity, 0, sizeof(mask), (unsigned long)&mask, 0) ||
		    sys(__NR_getcpu, (unsigned long)&cpu, 0, 0, 0) || cpu != i % 8 ||
		    sys(__NR_clock_gettime, 1, (unsigned long)&start, 0, 0) ||
		    sys(__NR_nanosleep, (unsigned long)&delay, 0, 0, 0) ||
		    sys(__NR_clock_gettime, 1, (unsigned long)&end, 0, 0) ||
		    (end.tv_sec - start.tv_sec) * 1000000000L +
			    end.tv_nsec - start.tv_nsec < delay.tv_nsec ||
		    sys(__NR_getcpu, (unsigned long)&cpu, 0, 0, 0) || cpu != i % 8)
			return 0;
	}
	return 1;
}
#endif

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
	note(TAG "START\n");
	if (ok)
		note(TAG "CONSOLE-PASS\n");
	ok = ok && sys(__NR_getpid, 0, 0, 0, 0) == 1 &&
	     !sys(__NR_uname, (unsigned long)&name, 0, 0, 0) &&
	     equal(name.machine, "aarch64") && equal(name.release, DIAG_RELEASE) &&
	     !sys(__NR_sysinfo, (unsigned long)&info, 0, 0, 0) &&
	     info.totalram * info.mem_unit >= 16UL * 1024 * 1024;
#if defined(DIAG_ACK) || defined(DIAG_SCREEN) || defined(DIAG_POWER)
	ok = ok && info.totalram * info.mem_unit >= 192UL * 1024 * 1024 &&
		info.totalram * info.mem_unit <= 336UL * 1024 * 1024;
#endif
	if (ok)
		note(TAG "PID1-ARM64-RAM\n");
#ifdef DIAG_SMP
	ok = ok && check_cpus();
	if (ok)
		note(TAG "CPU-TIMERS-8-PASS\n");
#endif
#ifdef DIAG_ACK
	ok = ok && check_binder();
	if (ok)
		note(TAG "BINDER8-PASS\n");
	ok = ok && check_map();
	if (ok)
		note(TAG "BPF-MAP-PASS\n");
	ok = ok && check_memory();
	if (ok)
		note(TAG "MEMFD-PASS\n");
#endif
#ifdef DIAG_SCREEN
	ok = ok && screen_test();
#elif defined(DIAG_KMS)
	ok = ok && test_frame();
#endif
	ok = ok && !sys(__NR_clock_gettime, 1, (unsigned long)&a, 0, 0) &&
	     !sys(__NR_nanosleep, (unsigned long)&delay, 0, 0, 0) &&
	     !sys(__NR_clock_gettime, 1, (unsigned long)&b, 0, 0) &&
	     (b.tv_sec - a.tv_sec) * 1000000000L + b.tv_nsec - a.tv_nsec >= 1000000000L;
	if (ok)
		note(TAG "TIMER-PASS\n");
	note(ok ? TAG "PASS-RESTART\n" :
		  TAG "FAIL-RESTART\n");
#if defined(DIAG_SCREEN) || defined(DIAG_POWER)
	/* Let both consoles drain before initiating a firmware reset. */
	const struct __kernel_timespec drain = { .tv_nsec = 150000000 };

	sys(__NR_nanosleep, (unsigned long)&drain, 0, 0, 0);
#endif
	sys(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
	    LINUX_REBOOT_CMD_RESTART, 0);
	note(TAG "RESET-FAILED\n");
	/* Exiting PID 1 invokes the configured panic restart. */
	sys(__NR_exit_group, 1, 0, 0, 0);
	for (;;)
		__asm__ volatile("wfe");
}
