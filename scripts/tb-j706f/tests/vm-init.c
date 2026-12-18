// SPDX-License-Identifier: GPL-2.0-only
/* Freestanding AArch64 PID 1 for a disposable QEMU virt initramfs. */
#include <asm/unistd.h>
#include <linux/android/binderfs.h>
#include <linux/bpf.h>
#include <linux/fcntl.h>
#include <linux/openat2.h>
#include <linux/reboot.h>

typedef unsigned long word;

static long syscall5(long n, word a, word b, word c, word d, word e)
{
	register word x0 __asm__("x0") = a;
	register word x1 __asm__("x1") = b;
	register word x2 __asm__("x2") = c;
	register word x3 __asm__("x3") = d;
	register word x4 __asm__("x4") = e;
	register long x8 __asm__("x8") = n;

	__asm__ volatile("svc #0" : "+r"(x0)
			 : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8)
			 : "memory", "cc");
	return (long)x0;
}

#define call(n, a, b, c, d, e) syscall5(__NR_##n, (word)(a), (word)(b), \
					(word)(c), (word)(d), (word)(e))

static void write_str(const char *s)
{
	word n = 0;

	while (s[n])
		n++;
	call(write, 1, s, n, 0, 0);
}

static __attribute__((noreturn)) void finish(void)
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
		write_str("J706F PASS ");
		write_str(name);
		write_str("\n");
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
	elem.key = (word)&key;
	elem.value = (word)&value;
	check("map-update", call(bpf, BPF_MAP_UPDATE_ELEM, &elem, sizeof(elem), 0, 0));
	pin.bpf_fd = fd;
	pin.pathname = (word)"/bpf/pearl_check";
	check("bpffs-pin", call(bpf, BPF_OBJ_PIN, &pin, sizeof(pin), 0, 0));
	pin.bpf_fd = 0;
	elem.map_fd = check("bpffs-get", call(bpf, BPF_OBJ_GET, &pin, sizeof(pin), 0, 0));
	elem.value = (word)&readback;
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
