/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_OPENAT2_H
#define _UAPI_LINUX_OPENAT2_H

#include <linux/types.h>

/* Zero-fill unused fields. Unknown flags and invalid modes return EINVAL. */
struct open_how {
	__u64 flags;	/* O_* flags */
	__u64 mode;	/* Creation mode for O_CREAT or O_TMPFILE */
	__u64 resolve;	/* RESOLVE_* flags */
};

#define RESOLVE_NO_XDEV		0x01	/* Reject mount crossings */
#define RESOLVE_NO_MAGICLINKS	0x02	/* Reject procfs-style magic links */
#define RESOLVE_NO_SYMLINKS	0x04	/* Reject all symlink traversal */
#define RESOLVE_BENEATH		0x08	/* Reject paths escaping dirfd */
#define RESOLVE_IN_ROOT		0x10	/* Treat dirfd as the root */
#define RESOLVE_CACHED		0x20	/* Use cached lookup or return EAGAIN */

#endif /* _UAPI_LINUX_OPENAT2_H */
