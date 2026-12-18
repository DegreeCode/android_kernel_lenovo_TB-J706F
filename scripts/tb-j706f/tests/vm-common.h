/* SPDX-License-Identifier: GPL-2.0-only */
/* Freestanding AArch64 helpers for disposable QEMU virt guests. */
#ifndef TB_J706F_VM_COMMON_H
#define TB_J706F_VM_COMMON_H
#include <stddef.h>
#include <asm/unistd.h>
#include <linux/fcntl.h>
#include <linux/reboot.h>

static long syscall6(long n, size_t a, size_t b, size_t c,
		     size_t d, size_t e, size_t f)
{
	register size_t x0 __asm__("x0") = a;
	register size_t x1 __asm__("x1") = b;
	register size_t x2 __asm__("x2") = c;
	register size_t x3 __asm__("x3") = d;
	register size_t x4 __asm__("x4") = e;
	register size_t x5 __asm__("x5") = f;
	register long x8 __asm__("x8") = n;

	__asm__ volatile("svc #0" : "+r"(x0)
			 : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
			 : "memory", "cc");
	return (long)x0;
}

#define call(n, a, b, c, d, e) syscall6(__NR_##n, (size_t)(a), (size_t)(b), \
					(size_t)(c), (size_t)(d), (size_t)(e), 0)

static void write_str(const char *s)
{
	size_t n = 0;

	while (s[n])
		n++;
	call(write, 1, s, n, 0, 0);
}

static _Noreturn void finish(void)
{
	call(reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
	     LINUX_REBOOT_CMD_POWER_OFF, 0, 0);
	for (;;)
		__asm__ volatile("wfe");
}

static long check(const char *name, long rc)
{
	char text[24];
	unsigned int n = sizeof(text) - 1;

	if (rc >= 0) {
		/* Keep each marker intact alongside asynchronous console output. */
		static const char prefix[] = "J706F PASS ";
		char line[192];
		size_t at = sizeof(prefix) - 1;

		__builtin_memcpy(line, prefix, at);
		while (*name && at < sizeof(line) - 1)
			line[at++] = *name++;
		line[at++] = '\n';
		call(write, 1, line, at, 0, 0);
		return rc;
	}
	write_str("J706F FAIL ");
	write_str(name);
	write_str(" errno=");
	text[n] = 0;
	rc = -rc;
	do {
		text[--n] = '0' + rc % 10;
		rc /= 10;
	} while (rc);
	write_str(text + n);
	write_str("\n");
	finish();
}

static void mount_fs(const char *type, const char *at)
{
	check(type, call(mount, type, at, type, 0, 0));
}

static long open_file(const char *path, int flags)
{
	return check(path, call(openat, AT_FDCWD, path, flags, 0, 0));
}

#endif
