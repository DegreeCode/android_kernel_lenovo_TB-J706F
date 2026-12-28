/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_TIME_TYPES_H
#define _UAPI_LINUX_TIME_TYPES_H

#include <linux/types.h>

/* Fixed layout for time64 system calls on both 32-bit and 64-bit ABIs. */
struct __kernel_timespec {
	__s64	tv_sec;
	__s64	tv_nsec;
};

#endif /* _UAPI_LINUX_TIME_TYPES_H */
