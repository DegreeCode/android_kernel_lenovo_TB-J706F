/* SPDX-License-Identifier: GPL-2.0-only */
/* PID 1 interfaces available in the diskless ACK profile. */
#ifndef J706F_ACK_CHECK_H
#define J706F_ACK_CHECK_H

#include <linux/android/binderfs.h>
#include <linux/bpf.h>
#include <linux/memfd.h>

static int check_binder(void)
{
	static const char type[] = "binder";
	static const char dir[] = "/binder";
	static const char node[] = "/binder/binder";
	struct binder_version version = {};
	long fd, ret;

	/* The only mount is a private, memory-only Binder filesystem. */
	if (sys(__NR_mount, (unsigned long)type, (unsigned long)dir, (unsigned long)type, 0))
		return 0;
	fd = sys(__NR_openat, AT_FDCWD, (unsigned long)node, O_RDWR, 0);
	ret = fd;
	if (fd >= 0) {
		ret = sys(__NR_ioctl, fd, BINDER_VERSION, (unsigned long)&version, 0);
		sys(__NR_close, fd, 0, 0, 0);
	}
	return !sys(__NR_umount2, (unsigned long)dir, 0, 0, 0) && !ret &&
		version.protocol_version == BINDER_CURRENT_PROTOCOL_VERSION;
}

static int check_map(void)
{
	static union bpf_attr create = {
		.map_type = BPF_MAP_TYPE_ARRAY,
		.key_size = 4,
		.value_size = 4,
		.max_entries = 1,
	};
	static union bpf_attr elem;
	unsigned int key = 0, value = 0x170618, result = 0;
	long fd, ret;

	fd = sys(__NR_bpf, BPF_MAP_CREATE, (unsigned long)&create, sizeof(create), 0);
	if (fd < 0)
		return 0;
	elem.map_fd = fd;
	elem.key = (unsigned long)&key;
	elem.value = (unsigned long)&value;
	ret = sys(__NR_bpf, BPF_MAP_UPDATE_ELEM, (unsigned long)&elem, sizeof(elem), 0);
	if (!ret) {
		elem.value = (unsigned long)&result;
		ret = sys(__NR_bpf, BPF_MAP_LOOKUP_ELEM, (unsigned long)&elem, sizeof(elem), 0);
	}
	sys(__NR_close, fd, 0, 0, 0);
	return !ret && result == value;
}

static int check_memory(void)
{
	const unsigned int value = 0x706f;
	unsigned int result = 0;
	long fd, ok;

	fd = sys(__NR_memfd_create, (unsigned long)"ram", MFD_CLOEXEC, 0, 0);
	if (fd < 0)
		return 0;
	ok = sys(__NR_write, fd, (unsigned long)&value, sizeof(value), 0) == sizeof(value) &&
	     sys(__NR_pread64, fd, (unsigned long)&result, sizeof(result), 0) == sizeof(result);
	sys(__NR_close, fd, 0, 0, 0);
	return ok && result == value;
}

#endif
