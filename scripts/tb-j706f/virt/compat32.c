// SPDX-License-Identifier: GPL-2.0-only
/* ARM EABI smoke tests for the 64-bit kernel's compat syscall table. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <linux/time_types.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef __NR_openat2
#define __NR_openat2 437
#endif
#ifndef __NR_epoll_pwait2
#define __NR_epoll_pwait2 441
#endif

_Static_assert(sizeof(void *) == 4, "requires an ARM32 executable");
_Static_assert(sizeof(struct open_how) == 24, "openat2 ABI");
_Static_assert(sizeof(struct __kernel_timespec) == 16, "time64 ABI");

#define CHECK(expr) do { \
	if (!(expr)) { \
		fprintf(stderr, "compat32 line %d: %s errno=%d\n", __LINE__, #expr, errno); \
		return 1; \
	} \
} while (0)

int main(void)
{
	struct open_how how = { .flags = O_RDONLY | O_CLOEXEC };
	struct __kernel_timespec ts = { .tv_nsec = (1LL << 32) | 1 };
	struct epoll_event event;
	uint64_t mask = 0;
	int fd, ep;

	alarm(5);
	fd = syscall(__NR_openat2, AT_FDCWD, "/compat32", &how, sizeof(how));
	CHECK(fd >= 0);
	CHECK(!close(fd));
	CHECK(syscall(__NR_openat2, AT_FDCWD, "/compat32", &how, sizeof(how) - 1)
	      == -1 && errno == EINVAL);

	ep = epoll_create1(EPOLL_CLOEXEC);
	CHECK(ep >= 0);
	/* Compat libc can leave padding above the 32-bit nanoseconds field. */
	CHECK(syscall(__NR_epoll_pwait2, ep, &event, 1, &ts, &mask, sizeof(mask)) == 0);
	ts.tv_nsec = 1000000000;
	CHECK(syscall(__NR_epoll_pwait2, ep, &event, 1, &ts, &mask, sizeof(mask))
	      == -1 && errno == EINVAL);
	ts.tv_nsec = 0;
	CHECK(syscall(__NR_epoll_pwait2, ep, &event, 1, &ts, &mask, sizeof(mask) - 1)
	      == -1 && errno == EINVAL);
	CHECK(!close(ep));
	puts("VIRT COMPAT32 openat2 epoll_pwait2 ok");
	return 0;
}
