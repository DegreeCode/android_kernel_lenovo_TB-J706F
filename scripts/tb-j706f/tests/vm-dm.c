// SPDX-License-Identifier: GPL-2.0-only
/* Synthetic logical extents, verity and default-key on RAM or virtual UFS. */
#include <asm/errno.h>
#include <linux/fs.h>
#include <linux/mount.h>
#include <linux/time_types.h>
#include "vm-common.h"
#include "vm-dm.h"
#include "data.h"

#define PAGE 4096
#ifdef TEST_UFS
#define SYSTEM_DISK "/dev/sda"
#define CRYPTO_DISK "/dev/sdb"
#else
#define SYSTEM_DISK "/dev/ram0"
#define CRYPTO_DISK "/dev/ram1"
#endif
#define MARKER_SIZE (700 * 1024 + 37)
#define CRYPT_PARAMS "aes-xts-plain64 " DM_TEST_KEY \
		     " 4096 " CRYPTO_DISK " 16 2 sector_size:4096 iv_large_sectors"
#define VERITY_PARAMS "1 /dev/dm-0 /dev/dm-0 4096 4096 256 256 sha256 " DM_DIGEST " " DM_SALT

static _Alignas(PAGE) unsigned char page[PAGE], reference[PAGE];

static void require(const char *name, long ret, long expected)
{
	if (ret != expected)
		check(name, ret < 0 ? ret : -EIO);
}

static void close_fd(long fd)
{
	require("close", call(close, fd, 0, 0, 0, 0), 0);
}

static int same(const unsigned char *a, const unsigned char *b, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (a[i] != b[i])
			return 0;
	return 1;
}

static void read_page(long fd, unsigned int index, unsigned char *dst)
{
	require("read block", call(pread64, fd, dst, PAGE, index * PAGE, 0), PAGE);
}

static void write_page(long fd, unsigned int index)
{
	require("write block", call(pwrite64, fd, page, PAGE, index * PAGE, 0), PAGE);
}

static void load_ram(unsigned int change)
{
	long source = open_file("/logical.img", O_RDONLY);
	long raw = open_file(SYSTEM_DISK, O_WRONLY | O_DIRECT);

	/* Two noncontiguous extents deliberately in reverse physical order. */
	for (unsigned int i = 0; i < 259; i++) {
		read_page(source, i, page);
		if (i == change)
			page[0] ^= 1;
		write_page(raw, i < 128 ? 1024 + i : 256 + i - 128);
	}
	require("sync fixture", call(fsync, raw, 0, 0, 0, 0), 0);
	close_fd(raw);
	close_fd(source);
}

static void verify_volume(unsigned int change)
{
	struct dm_ioctl *io;
	size_t next;
	long fd;

	load_ram(change);
	vm_dm_create(0);
	vm_dm_reset(0, DM_READONLY_FLAG);
	next = vm_dm_target(sizeof(*io), "linear", 0, 1024, SYSTEM_DISK " 8192");
	vm_dm_target(next, "linear", 1024, 1048, SYSTEM_DISK " 2048");
	vm_dm_activate(0);
	vm_dm_create(1);
	vm_dm_reset(1, DM_READONLY_FLAG);
	vm_dm_target(sizeof(*io), "verity", 0, 2048, VERITY_PARAMS);
	vm_dm_activate(1);

	fd = open_file("/dev/dm-1", O_RDONLY | O_DIRECT);
	if (change < 259) {
		long n = call(pread64, fd, page, PAGE, 131 * PAGE, 0);

		require("dm-verity error", n, -EIO);
		check(change < 256 ? "reject damaged data block" : "reject damaged hash tree", 0);
		close_fd(fd);
	} else {
		long expected = open_file("/logical.img", O_RDONLY);

		for (unsigned int i = 0; i < 256; i++) {
			read_page(fd, i, page);
			read_page(expected, i, reference);
			if (!same(page, reference, PAGE))
				check("linear or verity mismatch", -EIO);
		}
		close_fd(expected);
		close_fd(fd);
		check("dm-linear, 256 blocks and two-level verity", 0);
		check("verified EROFS", call(mount, "/dev/dm-1", "/volume", "erofs",
					     MS_RDONLY | MS_NODEV | MS_NOSUID, 0));
		fd = open_file("/volume/marker", O_RDONLY);
		for (unsigned int i = 0; i < MARKER_SIZE; i += PAGE) {
			unsigned int n = MARKER_SIZE - i;

			if (n > PAGE)
				n = PAGE;
			require("read EROFS", call(read, fd, page, n, 0, 0), n);
			for (unsigned int k = 0; k < n; k++)
				if (page[k] != (((i + k) * 37 + i / PAGE + 23) & 255))
					check("verified file mismatch", -EIO);
		}
		close_fd(fd);
		check("verified file across extents", call(umount2, "/volume", 0, 0, 0, 0));
	}
	vm_dm_remove_map(1);
	vm_dm_remove_map(0);
}

static void map_crypto(void)
{
	struct dm_ioctl *io;
	struct dm_target_spec *spec;
	static const char prefix[] = "aes-xts-plain64 - 4096 ";

	vm_dm_create(2);
	io = vm_dm_reset(2, DM_SECURE_DATA_FLAG);
	vm_dm_target(sizeof(*io), "default-key", 0, 8192, CRYPT_PARAMS);
	vm_dm_activate(2);
	io = vm_dm_reset(2, DM_STATUS_TABLE_FLAG);
	vm_dm_command("crypto status", DM_TABLE_STATUS);
	if (io->target_count != 1 ||
	    io->data_start > sizeof(vm_dm_buffer) - sizeof(*spec) - sizeof(prefix))
		check("DM table response", -EIO);
	spec = (void *)(vm_dm_buffer + io->data_start);
	if (!same((void *)(spec + 1), (const void *)prefix, sizeof(prefix) - 1))
		check("default-key table redaction", -EIO);
	check("default-key table redaction", 0);
}

#ifdef TEST_UFS
static void set_value(const char *path, const char *value, int len)
{
	long fd = open_file(path, O_WRONLY);

	require(path, call(write, fd, value, len, 0, 0), len);
	close_fd(fd);
}

/* Run with dm-default-key active and two test pages durable in the LU. */
static void sleep_cycle(const char *level)
{
	static char trace[4096];
	long fd, len;

	set_value("/sys/bus/pci/devices/0000:00:01.0/spm_lvl", level, 1);
	mount_fs("tracefs", "/trace");
	close_fd(open_file("/trace/trace", O_WRONLY | O_TRUNC));
	set_value("/trace/events/ufs/ufshcd_profile_hibern8/enable", "1", 1);
	set_value("/trace/events/ufs/ufshcd_system_suspend/enable", "1", 1);
	set_value("/trace/events/ufs/ufshcd_system_resume/enable", "1", 1);
	set_value("/trace/tracing_on", "1", 1);
	set_value("/sys/class/rtc/rtc0/wakealarm", "0", 1);
	set_value("/sys/class/rtc/rtc0/wakealarm", "+5", 2);
	set_value("/sys/power/state", "freeze", 6);
	set_value("/trace/tracing_on", "0", 1);
	set_value("/trace/events/ufs/ufshcd_profile_hibern8/enable", "0", 1);
	set_value("/trace/events/ufs/ufshcd_system_suspend/enable", "0", 1);
	set_value("/trace/events/ufs/ufshcd_system_resume/enable", "0", 1);
	fd = open_file("/trace/trace", O_RDONLY);
	while ((len = call(read, fd, trace, sizeof(trace), 0, 0)) > 0)
		require("emit guest UFS events", call(write, 1, trace, len, 0, 0), len);
	require("read guest UFS events", len, 0);
	close_fd(fd);
	check("unmount traces", call(umount2, "/trace", 0, 0, 0, 0));
}
#endif

static void metadata(void)
{
	long test = open_file("/xts.img", O_RDONLY);
	long fd;

	map_crypto();
	fd = open_file("/dev/dm-2", O_RDWR | O_DIRECT);
	for (int i = 0; i < 2; i++) {
		read_page(test, i, page);
		write_page(fd, i);
	}
	require("sync test", call(fsync, fd, 0, 0, 0, 0), 0);
#ifdef TEST_UFS
	for (int cycle = 0; cycle < 2; cycle++) {
		sleep_cycle(cycle ? "5" : "3");
		for (int i = 0; i < 2; i++) {
			read_page(fd, i, page);
			read_page(test, i, reference);
			if (!same(page, reference, PAGE))
				check("data after wake", -EIO);
		}
		check("encrypted readback after UFS wake", 0);
	}
#endif
	close_fd(fd);
	vm_dm_remove_map(2);
	fd = open_file(CRYPTO_DISK, O_RDONLY | O_DIRECT);
	for (int i = 0; i < 2; i++) {
		read_page(fd, i + 2, page);
		read_page(test, i + 2, reference);
		if (!same(page, reference, PAGE))
			check("ciphertext mismatch", -EIO);
	}
	close_fd(fd);
	check("independent XTS ciphertext", 0);
	map_crypto();
	fd = open_file("/dev/dm-2", O_RDONLY | O_DIRECT);
	for (int i = 0; i < 2; i++) {
		read_page(fd, i, page);
		read_page(test, i, reference);
		if (!same(page, reference, PAGE))
			check("plaintext mismatch", -EIO);
	}
	check("default-key readback after rebuilding the mapping", 0);
	close_fd(fd);
	vm_dm_remove_map(2);
	close_fd(test);
}

#ifdef TEST_UFS
static void check_pci_id(const char *path, const char *want)
{
	long fd = open_file(path, O_RDONLY);

	require("PCI ID size", call(read, fd, page, PAGE, 0, 0), 7);
	close_fd(fd);
	if (!same(page, (const void *)want, 7))
		check("virtual UFS ID mismatch", -ENODEV);
}

static void check_lu(const char *node, const char *vendor)
{
	const struct __kernel_timespec tick = { .tv_nsec = 10000000 };
	unsigned long long size;
	int logical, physical;

	for (int i = 0; i < 1000; i++) {
		long fd = call(openat, AT_FDCWD, node, O_RDONLY, 0, 0);

		if (fd < 0) {
			call(nanosleep, &tick, 0, 0, 0, 0);
			continue;
		}
		check("UFS LU size", call(ioctl, fd, BLKGETSIZE64, &size, 0, 0));
		check("UFS logical block", call(ioctl, fd, BLKSSZGET, &logical, 0, 0));
		check("UFS physical block", call(ioctl, fd, BLKPBSZGET, &physical, 0, 0));
		close_fd(fd);
		if (size != 32UL * 1024 * 1024 || logical != PAGE || physical != PAGE)
			check("unexpected UFS geometry", -EINVAL);
		fd = open_file(vendor, O_RDONLY);
		require("QEMU LU vendor", call(read, fd, page, 4, 0, 0), 4);
		close_fd(fd);
		if (!same(page, (const void *)"QEMU", 4))
			check("non-QEMU LU", -ENODEV);
		return;
	}
	check("UFS LUs unavailable", -ETIMEDOUT);
}
#endif

void _start(void)
{
	long fd;

	mount_fs("sysfs", "/sys");
	fd = open_file("/sys/firmware/devicetree/base/compatible", O_RDONLY);
	require("virt model", call(read, fd, page, PAGE, 0, 0), sizeof("linux,dummy-virt"));
	close_fd(fd);
	if (!same(page, (const void *)"linux,dummy-virt", sizeof("linux,dummy-virt")))
		check("machine identity", -ENODEV);
	mount_fs("devtmpfs", "/dev");
#ifdef TEST_UFS
	check_pci_id("/sys/bus/pci/devices/0000:00:01.0/vendor", "0x1b36\n");
	check_pci_id("/sys/bus/pci/devices/0000:00:01.0/device", "0x0013\n");
	check_lu(SYSTEM_DISK, "/sys/class/block/sda/device/vendor");
	check_lu(CRYPTO_DISK, "/sys/class/block/sdb/device/vendor");
#endif
	vm_dm_ctl = open_file("/dev/mapper/control", O_RDWR);
	verify_volume(259);
	verify_volume(131);
	verify_volume(258);
	metadata();
	close_fd(vm_dm_ctl);
	write_str("J706F DM PASS\n");
	finish();
}
