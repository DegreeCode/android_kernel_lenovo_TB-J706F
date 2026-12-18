// SPDX-License-Identifier: GPL-2.0-only
/* Freestanding AArch64 PID 1 for a disposable QEMU virt initramfs. */
#include <linux/android/binderfs.h>
#include <linux/bpf.h>
#include <linux/openat2.h>
#include "vm-common.h"

static void binder_check(void)
{
	static struct binderfs_device dev = { .name = "j706f-test" };
	struct binder_version ver = {};
	long fd;

	mount_fs("binder", "/binder");
	fd = open_file("/binder/binder-control", O_RDWR);
	check("BINDER_CTL_ADD", call(ioctl, fd, BINDER_CTL_ADD, &dev, 0, 0));
	fd = open_file("/binder/j706f-test", O_RDWR);
	check("BINDER_VERSION", call(ioctl, fd, BINDER_VERSION, &ver, 0, 0));
	check("binder-protocol", ver.protocol_version == BINDER_CURRENT_PROTOCOL_VERSION ? 0 : -1);
}

static void bpf_check(void)
{
	static union bpf_attr create = {
		.map_type = BPF_MAP_TYPE_ARRAY,
		.key_size = 4,
		.value_size = 4,
		.max_entries = 2,
		.map_name = "pearl_check",
	};
	static union bpf_attr elem, pin;
	unsigned int key = 1, value = 0x1700, readback = 0;
	long fd;

	mount_fs("bpf", "/bpf");
	fd = check("named-bpf-map", call(bpf, BPF_MAP_CREATE, &create, sizeof(create), 0, 0));
	elem.map_fd = fd;
	elem.key = (size_t)&key;
	elem.value = (size_t)&value;
	check("map-update", call(bpf, BPF_MAP_UPDATE_ELEM, &elem, sizeof(elem), 0, 0));
	pin.bpf_fd = fd;
	pin.pathname = (size_t)"/bpf/pearl_check";
	check("bpffs-pin", call(bpf, BPF_OBJ_PIN, &pin, sizeof(pin), 0, 0));
	pin.bpf_fd = 0;
	elem.map_fd = check("bpffs-get", call(bpf, BPF_OBJ_GET, &pin, sizeof(pin), 0, 0));
	elem.value = (size_t)&readback;
	check("map-lookup", call(bpf, BPF_MAP_LOOKUP_ELEM, &elem, sizeof(elem), 0, 0));
	check("map-roundtrip", readback == value ? 0 : -1);
}

void _start(void)
{
	struct open_how how = {};
	char buf[128];
	long fd, count;

	write_str("J706F guest init\n");
	mount_fs("proc", "/proc");
	mount_fs("sysfs", "/sys");
	mount_fs("tmpfs", "/tmp");
	mount_fs("cgroup2", "/cgroup");
	fd = open_file("/proc/sys/kernel/osrelease", O_RDONLY);
	count = check("osrelease", call(read, fd, buf, sizeof(buf), 0, 0));
	call(write, 1, buf, count, 0, 0);
	check("memfd", call(memfd_create, "pearl", 0, 0, 0, 0));
	check("pidfd", call(pidfd_open, 1, 0, 0, 0, 0));
	check("openat2", call(openat2, AT_FDCWD, "/tmp", &how, sizeof(how), 0));
	open_file("/proc/pressure/memory", O_RDONLY);
	open_file("/sys/kernel/btf/vmlinux", O_RDONLY);
	binder_check();
	bpf_check();
	write_str("J706F VM PASS\n");
	finish();
}
