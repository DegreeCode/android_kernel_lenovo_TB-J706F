// SPDX-License-Identifier: GPL-2.0-only
/* Disposable ARM64 QEMU virt filesystem smoke suite, PID 1 only.
 * Host-side images are copied into guest tmpfs and attached to loop devices.
 * No physical disks, host mounts, network or persistent files are used.
 */
#define _GNU_SOURCE
#include "console.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include "../../../include/uapi/linux/incrementalfs.h"
#include "../../../include/uapi/linux/fsverity.h"
#include <linux/reboot.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <unistd.h>

#ifndef FS_IOC_GETFLAGS
#define FS_IOC_GETFLAGS _IOR('f', 1, long)
#endif
#ifndef FS_IOC_SETFLAGS
#define FS_IOC_SETFLAGS _IOW('f', 2, long)
#endif
#ifndef FS_COMPR_FL
#define FS_COMPR_FL 0x00000004U
#endif
#ifndef FS_CASEFOLD_FL
#define FS_CASEFOLD_FL 0x40000000U
#endif

#define FS22_F2FS_IOC_GET_FEATURES _IOR(0xf5, 12, uint32_t)
#define FS22_F2FS_IOC_GET_COMPRESS_BLOCKS _IOR(0xf5, 17, uint64_t)
#define FS22_F2FS_FEATURE_CASEFOLD 0x1000U
#define FS22_F2FS_FEATURE_COMPRESSION 0x2000U
#define FS22_EROFS_SUPER_MAGIC 0xE0F5E1E2UL
#define FS22_INCFS_MAGIC 0x5346434e49UL
#define FS22_PATH 256
#define FS22_COMP_SIZE (64U * 1024U)

static unsigned failures, skips;
static unsigned char comp_buf[FS22_COMP_SIZE];
static unsigned char read_buf[FS22_COMP_SIZE];
static unsigned char copy_buf[64 * 1024];
static unsigned char cmp_a[4093];
static unsigned char cmp_b[4093];

static const char *const fixtures[] = {
	"alpha.txt",
	"beta.dat",
	"tiny.txt",
	"frag.bin",
};

static const char *const case_upper = "Caf\xc3\x89";
static const char *const case_fold = "cafe\xcc\x81";
static const char case_payload[] = "fs22 unicode casefold payload\n";

static void report(const char *name, const char *status, int error)
{
	printf("VIRT %s %s errno=%d\n", status, name, error);
	failures += !strcmp(status, "FAIL");
	skips += !strcmp(status, "SKIP");
}

static int directory(const char *path)
{
	return mkdir(path, 0755) == 0 || errno == EEXIST;
}

static int read_text(const char *path, char *buf, size_t cap)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;
	int error;

	if (fd < 0)
		return -1;
	n = read(fd, buf, cap - 1);
	error = errno;
	close(fd);
	if (n < 0) {
		errno = error;
		return -1;
	}
	buf[n] = 0;
	return 0;
}

static int write_all(int fd, const void *data, size_t len)
{
	const unsigned char *p = data;
	size_t off = 0;

	while (off < len) {
		ssize_t n = write(fd, p + off, len - off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (!n) {
			errno = EIO;
			return -1;
		}
		off += (size_t)n;
	}
	return 0;
}

static int make_device(const char *sys_path, const char *node, mode_t kind)
{
	char buf[64];
	unsigned int major_id, minor_id;

	if (read_text(sys_path, buf, sizeof(buf)) ||
	    sscanf(buf, "%u:%u", &major_id, &minor_id) != 2) {
		errno = EINVAL;
		return -1;
	}
	if (mknod(node, kind | 0600, makedev(major_id, minor_id)) &&
	    errno != EEXIST)
		return -1;
	return 0;
}

static int copy_file(const char *src, const char *dst)
{
	int in = -1, out = -1, error = 0;

	in = open(src, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (in < 0)
		return -1;
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (out < 0) {
		error = errno;
		goto out;
	}
	for (;;) {
		ssize_t n = read(in, copy_buf, sizeof(copy_buf));

		if (n < 0) {
			if (errno == EINTR)
				continue;
			error = errno;
			goto out;
		}
		if (!n)
			break;
		if (write_all(out, copy_buf, (size_t)n)) {
			error = errno;
			goto out;
		}
	}
	if (fsync(out)) {
		error = errno;
		goto out;
	}
out:
	if (out >= 0)
		close(out);
	close(in);
	if (error) {
		errno = error;
		return -1;
	}
	return 0;
}

static int compare_file(const char *expected, const char *actual)
{
	int a = -1, b = -1, error = 0;
	struct stat sa, sb;

	a = open(expected, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (a < 0)
		return -1;
	b = open(actual, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (b < 0) {
		error = errno;
		goto out;
	}
	if (fstat(a, &sa) || fstat(b, &sb)) {
		error = errno;
		goto out;
	}
	if (!S_ISREG(sa.st_mode) || !S_ISREG(sb.st_mode) ||
	    sa.st_size <= 0 || sa.st_size != sb.st_size) {
		error = EIO;
		goto out;
	}
	for (off_t off = 0; off < sa.st_size; ) {
		size_t n = (size_t)(sa.st_size - off);

		if (n > sizeof(cmp_a))
			n = sizeof(cmp_a);
		if (pread(a, cmp_a, n, off) != (ssize_t)n ||
		    pread(b, cmp_b, n, off) != (ssize_t)n ||
		    memcmp(cmp_a, cmp_b, n)) {
			error = EIO;
			goto out;
		}
		off += (off_t)n;
	}
	if (pread(b, cmp_a, 1, sa.st_size) != 0) {
		error = EIO;
		goto out;
	}
out:
	if (b >= 0)
		close(b);
	close(a);
	if (error) {
		errno = error;
		return -1;
	}
	return 0;
}

static int compare_fixtures(const char *mnt)
{
	char expected[FS22_PATH], actual[FS22_PATH];
	size_t i;

	for (i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); ++i) {
		if (snprintf(expected, sizeof(expected), "/fixtures/%s",
			     fixtures[i]) >= (int)sizeof(expected) ||
		    snprintf(actual, sizeof(actual), "%s/%s", mnt,
			     fixtures[i]) >= (int)sizeof(actual)) {
			errno = ENAMETOOLONG;
			return -1;
		}
		if (compare_file(expected, actual))
			return -1;
	}
	return 0;
}

static void erofs_test(const char *name, const char *image)
{
	char src[FS22_PATH] = "", dst[FS22_PATH] = "";
	int img = -1, loop = -1, attached = 0, mounted = 0;
	struct loop_info64 info = {0};
	struct statfs fs;
	int error = 0;

	if (snprintf(src, sizeof(src), "/images/%s", image) >=
		    (int)sizeof(src) ||
	    snprintf(dst, sizeof(dst), "/tmp/%s", image) >=
		    (int)sizeof(dst)) {
		error = ENAMETOOLONG;
		goto bad;
	}
	if (copy_file(src, dst)) {
		error = errno;
		goto bad;
	}
	img = open(dst, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (img < 0) {
		error = errno;
		goto bad;
	}
	loop = open("/dev/loop0", O_RDONLY | O_CLOEXEC);
	if (loop < 0) {
		error = errno;
		goto bad;
	}
	if (ioctl(loop, LOOP_SET_FD, img)) {
		error = errno;
		goto bad;
	}
	attached = 1;
	if (ioctl(loop, LOOP_GET_STATUS64, &info)) {
		error = errno;
		goto bad;
	}
	if (!(info.lo_flags & LO_FLAGS_READ_ONLY)) {
		error = EROFS;
		goto bad;
	}
	if (mount("/dev/loop0", "/mnt", "erofs",
		  MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL)) {
		error = errno;
		goto bad;
	}
	mounted = 1;
	if (statfs("/mnt", &fs)) {
		error = errno;
		goto bad;
	}
	if ((unsigned long)fs.f_type != FS22_EROFS_SUPER_MAGIC ||
	    !(fs.f_flags & MS_RDONLY)) {
		error = EINVAL;
		goto bad;
	}
	if (compare_fixtures("/mnt")) {
		error = errno;
		goto bad;
	}
	report(name, "PASS", 0);
	goto cleanup;
bad:
	report(name, "FAIL", error ? error : errno);
cleanup:
	if (mounted && umount("/mnt"))
		report("erofs_cleanup", "FAIL", errno);
	if (attached && ioctl(loop, LOOP_CLR_FD, 0))
		report("erofs_cleanup", "FAIL", errno);
	if (loop >= 0)
		close(loop);
	if (img >= 0)
		close(img);
	if (dst[0] && unlink(dst) && errno != ENOENT)
		report("erofs_cleanup", "FAIL", errno);
}

static void make_comp_payload(unsigned char *buf, size_t len, unsigned int seed)
{
	size_t i;

	for (i = 0; i < len; ++i) {
		unsigned int v = (unsigned int)((i + seed * 17U) & 15U);

		buf[i] = (unsigned char)('a' + v);
		if ((i % 67U) == 66U)
			buf[i] = '\n';
	}
}

static int check_f2fs_features(void)
{
	int fd = open("/mnt", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	uint32_t features = 0;
	int error;

	if (fd < 0)
		return -1;
	if (ioctl(fd, FS22_F2FS_IOC_GET_FEATURES, &features)) {
		error = errno;
		close(fd);
		errno = error;
		return -1;
	}
	close(fd);
	if ((features & (FS22_F2FS_FEATURE_CASEFOLD |
			 FS22_F2FS_FEATURE_COMPRESSION)) !=
	    (FS22_F2FS_FEATURE_CASEFOLD |
	     FS22_F2FS_FEATURE_COMPRESSION)) {
		errno = EOPNOTSUPP;
		return -1;
	}
	return 0;
}

static int create_compressed(const char *path, unsigned int seed)
{
	int fd = -1, error = 0;
	uint32_t flags = 0;

	fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	if (ioctl(fd, FS_IOC_GETFLAGS, &flags)) {
		error = errno;
		goto out;
	}
	flags |= FS_COMPR_FL;
	if (ioctl(fd, FS_IOC_SETFLAGS, &flags)) {
		error = errno;
		goto out;
	}
	make_comp_payload(comp_buf, FS22_COMP_SIZE, seed);
	if (write_all(fd, comp_buf, FS22_COMP_SIZE)) {
		error = errno;
		goto out;
	}
	if (fsync(fd)) {
		error = errno;
		goto out;
	}
	flags = 0;
	if (ioctl(fd, FS_IOC_GETFLAGS, &flags)) {
		error = errno;
		goto out;
	}
	if (!(flags & FS_COMPR_FL)) {
		error = EIO;
		goto out;
	}
out:
	if (fd >= 0)
		close(fd);
	if (error) {
		errno = error;
		return -1;
	}
	return 0;
}

static int verify_compressed(const char *path, unsigned int seed,
			     uint64_t *blocks_out)
{
	int fd = -1, error = 0;
	uint32_t flags = 0;
	uint64_t blocks = 0;
	size_t got = 0;

	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -1;
	if (ioctl(fd, FS_IOC_GETFLAGS, &flags)) {
		error = errno;
		goto out;
	}
	if (!(flags & FS_COMPR_FL)) {
		error = EIO;
		goto out;
	}
	if (ioctl(fd, FS22_F2FS_IOC_GET_COMPRESS_BLOCKS, &blocks)) {
		error = errno;
		goto out;
	}
	if (!blocks) {
		error = EIO;
		goto out;
	}
	make_comp_payload(comp_buf, FS22_COMP_SIZE, seed);
	while (got < FS22_COMP_SIZE) {
		ssize_t n = read(fd, read_buf + got, FS22_COMP_SIZE - got);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			error = errno;
			goto out;
		}
		if (!n) {
			error = EIO;
			goto out;
		}
		got += (size_t)n;
	}
	if (memcmp(read_buf, comp_buf, FS22_COMP_SIZE) ||
	    read(fd, read_buf, 1) != 0) {
		error = EIO;
		goto out;
	}
out:
	if (fd >= 0)
		close(fd);
	if (error) {
		errno = error;
		return -1;
	}
	if (blocks_out)
		*blocks_out = blocks;
	return 0;
}

static int setup_casefold(void)
{
	int fd = -1, error = 0;
	uint32_t flags = 0;
	char path[FS22_PATH];

	if (mkdir("/mnt/case", 0700) && errno != EEXIST)
		return -1;
	fd = open("/mnt/case", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (ioctl(fd, FS_IOC_GETFLAGS, &flags)) {
		error = errno;
		goto out;
	}
	flags |= FS_CASEFOLD_FL;
	if (ioctl(fd, FS_IOC_SETFLAGS, &flags)) {
		error = errno;
		goto out;
	}
	flags = 0;
	if (ioctl(fd, FS_IOC_GETFLAGS, &flags)) {
		error = errno;
		goto out;
	}
	if (!(flags & FS_CASEFOLD_FL)) {
		error = EIO;
		goto out;
	}
	close(fd);
	fd = -1;
	if (snprintf(path, sizeof(path), "/mnt/case/%s", case_upper) >=
	    (int)sizeof(path)) {
		error = ENAMETOOLONG;
		goto out;
	}
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0) {
		error = errno;
		goto out;
	}
	if (write_all(fd, case_payload, sizeof(case_payload) - 1) || fsync(fd)) {
		error = errno;
		goto out;
	}
out:
	if (fd >= 0)
		close(fd);
	if (error) {
		errno = error;
		return -1;
	}
	return 0;
}

static int check_casefold_state(void)
{
	int dfd = -1, fd = -1, dup = -1, error = 0;
	uint32_t flags = 0;
	char path[FS22_PATH], buf[64];
	ssize_t n;

	dfd = open("/mnt/case", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dfd < 0)
		return -1;
	if (ioctl(dfd, FS_IOC_GETFLAGS, &flags)) {
		error = errno;
		goto out;
	}
	if (!(flags & FS_CASEFOLD_FL)) {
		error = EIO;
		goto out;
	}
	close(dfd);
	dfd = -1;
	if (snprintf(path, sizeof(path), "/mnt/case/%s", case_fold) >=
	    (int)sizeof(path)) {
		error = ENAMETOOLONG;
		goto out;
	}
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		error = errno;
		goto out;
	}
	n = read(fd, buf, sizeof(buf));
	if (n != (ssize_t)(sizeof(case_payload) - 1) ||
	    memcmp(buf, case_payload, sizeof(case_payload) - 1)) {
		error = EIO;
		goto out;
	}
	close(fd);
	fd = -1;
	dup = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (dup >= 0) {
		error = EEXIST;
		goto out;
	}
	if (errno != EEXIST) {
		error = errno;
		goto out;
	}
out:
	if (dup >= 0)
		close(dup);
	if (fd >= 0)
		close(fd);
	if (dfd >= 0)
		close(dfd);
	if (error) {
		errno = error;
		return -1;
	}
	return 0;
}

static void incfs_test(void);
int test_fuse_passthrough(void);

static void f2fs_test(void)
{
	const char *opts_lz4 =
		"nodiscard,background_gc=off,noinline_data,noinline_dentry,"
		"compress_algorithm=lz4,compress_log_size=2";
	const char *opts_zstd =
		"nodiscard,background_gc=off,noinline_data,noinline_dentry,"
		"compress_algorithm=zstd,compress_log_size=2";
	int img = -1, loop = -1, attached = 0, mounted = 0;
	int done_features = 0, done_lz4 = 0, done_case = 0;
	int done_zstd = 0, done_remount = 0;
	int fatal = 0;
	uint64_t lz4_blocks = 0, zstd_blocks = 0;

	if (copy_file("/images/f2fs.img", "/tmp/f2fs.img")) {
		fatal = errno;
		goto cleanup;
	}
	img = open("/tmp/f2fs.img", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	if (img < 0) {
		fatal = errno;
		goto cleanup;
	}
	loop = open("/dev/loop0", O_RDWR | O_CLOEXEC);
	if (loop < 0) {
		fatal = errno;
		goto cleanup;
	}
	if (ioctl(loop, LOOP_SET_FD, img)) {
		fatal = errno;
		goto cleanup;
	}
	attached = 1;

	if (mount("/dev/loop0", "/mnt", "f2fs", MS_NOSUID | MS_NODEV,
		  opts_lz4)) {
		fatal = errno;
		goto cleanup;
	}
	mounted = 1;
	if (check_f2fs_features()) {
		report("f2fs_features", "FAIL", errno);
	} else {
		report("f2fs_features", "PASS", 0);
	}
	done_features = 1;
	if (create_compressed("/mnt/lz4.dat", 0x11) ||
	    verify_compressed("/mnt/lz4.dat", 0x11, &lz4_blocks)) {
		report("f2fs_lz4", "FAIL", errno);
	} else {
		report("f2fs_lz4", "PASS", 0);
	}
	done_lz4 = 1;
	if (setup_casefold() || check_casefold_state()) {
		report("f2fs_casefold", "FAIL", errno);
	} else {
		report("f2fs_casefold", "PASS", 0);
	}
	done_case = 1;
	sync();
	if (umount("/mnt")) {
		fatal = errno;
		goto cleanup;
	}
	mounted = 0;

	if (mount("/dev/loop0", "/mnt", "f2fs", MS_NOSUID | MS_NODEV,
		  opts_zstd)) {
		fatal = errno;
		goto cleanup;
	}
	mounted = 1;
	if (create_compressed("/mnt/zstd.dat", 0x22) ||
	    verify_compressed("/mnt/zstd.dat", 0x22, &zstd_blocks)) {
		report("f2fs_zstd", "FAIL", errno);
	} else {
		report("f2fs_zstd", "PASS", 0);
	}
	done_zstd = 1;
	sync();
	if (umount("/mnt")) {
		fatal = errno;
		goto cleanup;
	}
	mounted = 0;

	if (mount("/dev/loop0", "/mnt", "f2fs", MS_NOSUID | MS_NODEV,
		  opts_zstd)) {
		fatal = errno;
		goto cleanup;
	}
	mounted = 1;
	if (verify_compressed("/mnt/lz4.dat", 0x11, &lz4_blocks) ||
	    verify_compressed("/mnt/zstd.dat", 0x22, &zstd_blocks) ||
	    check_casefold_state()) {
		report("f2fs_remount", "FAIL", errno);
	} else {
		report("f2fs_remount", "PASS", 0);
		printf("VIRT F2FS lz4_blocks=%llu zstd_blocks=%llu "
		       "casefold=1 remount=1\n",
		       (unsigned long long)lz4_blocks,
		       (unsigned long long)zstd_blocks);
	}
	done_remount = 1;
	incfs_test();
	{
		int result = make_device("/sys/class/misc/fuse/dev", "/dev/fuse",
					 S_IFCHR) ? errno : test_fuse_passthrough();

		report("fuse_passthrough_aio_nowait", result ? "FAIL" : "PASS", result);
	}

cleanup:
	if (mounted && umount("/mnt"))
		report("f2fs_cleanup", "FAIL", errno);
	if (attached && ioctl(loop, LOOP_CLR_FD, 0))
		report("f2fs_cleanup", "FAIL", errno);
	if (loop >= 0)
		close(loop);
	if (img >= 0)
		close(img);
	if (unlink("/tmp/f2fs.img") && errno != ENOENT)
		report("f2fs_cleanup", "FAIL", errno);
	if (!fatal)
		fatal = EIO;
	if (!done_features)
		report("f2fs_features", "FAIL", fatal);
	if (!done_lz4)
		report("f2fs_lz4", "FAIL", fatal);
	if (!done_case)
		report("f2fs_casefold", "FAIL", fatal);
	if (!done_zstd)
		report("f2fs_zstd", "FAIL", fatal);
	if (!done_remount)
		report("f2fs_remount", "FAIL", fatal);
}

static int check_incfs_verity(int fd)
{
	/* SHA-256 of the unsalted v1 descriptor for a block of 'A' bytes. */
	static const uint8_t expected[32] = {
		0x3f, 0xd7, 0xa7, 0x81, 0x01, 0x89, 0x9a, 0x79,
		0xcd, 0x33, 0x7b, 0x1b, 0x4e, 0x54, 0x14, 0xbe,
		0x8b, 0xcb, 0x37, 0x6b, 0x13, 0x33, 0x70, 0x15,
		0x6e, 0xf6, 0xe6, 0x50, 0x26, 0xd9, 0x30, 0xed
	};
	struct fsverity_enable_arg enable = {
		.version = 1, .hash_algorithm = FS_VERITY_HASH_ALG_SHA256,
		.block_size = 4096,
	};
	struct {
		uint16_t algorithm, size;
		uint8_t digest[32];
	} measurement = { .size = 32 };
	uint8_t descriptor[256];
	struct fsverity_read_metadata_arg metadata = {
		.metadata_type = FS_VERITY_METADATA_TYPE_DESCRIPTOR,
		.length = sizeof(descriptor),
		.buf_ptr = (uintptr_t)descriptor,
	};
	int bytes;

	if (ioctl(fd, FS_IOC_ENABLE_VERITY, &enable) ||
	    ioctl(fd, FS_IOC_MEASURE_VERITY, &measurement))
		return errno;
	if (measurement.algorithm != FS_VERITY_HASH_ALG_SHA256 ||
	    measurement.size != 32 ||
	    memcmp(measurement.digest, expected, sizeof(expected)))
		return EIO;
	bytes = ioctl(fd, FS_IOC_READ_VERITY_METADATA, &metadata);
	if (bytes < 0)
		return errno;
	return bytes == 256 && descriptor[0] == 1 && descriptor[1] == 1 &&
	       descriptor[2] == 12 && descriptor[3] == 0 ? 0 : EIO;
}

static int incfs_v2(int control)
{
	/* A single Zstd frame containing 4096 'A' bytes. */
	static const unsigned char frame[] = {
		0x28, 0xb5, 0x2f, 0xfd, 0x60, 0, 0x0f, 0x4d, 0, 0,
		0x10, 0x41, 0x41, 1, 0, 0xfb, 0xf7, 1, 0x16
	};
	struct incfs_per_uid_read_timeouts given = {
		.uid = 1000, .max_pending_time_us = 25000,
	}, actual = {0};
	struct incfs_set_read_timeouts_args set = {
		.timeouts_array = (uintptr_t)&given,
		.timeouts_array_size = sizeof(given),
	};
	struct incfs_get_read_timeouts_args get = {
		.timeouts_array = (uintptr_t)&actual,
		.timeouts_array_size = sizeof(actual),
	};
	struct incfs_new_file_args file = {
		.file_id.bytes = { 0x22 }, .size = 4096, .mode = 0644,
		.file_name = (uintptr_t)"source",
	};
	struct incfs_create_mapped_file_args mapped = {
		.source_file_id = file.file_id, .size = 3001, .mode = 0644,
		.file_name = (uintptr_t)"view",
	};
	struct incfs_fill_block block = {
		.data_len = sizeof(frame), .data = (uintptr_t)frame,
		.compression = COMPRESSION_ZSTD,
	};
	struct incfs_fill_blocks fill = {
		.count = 1, .fill_blocks = (uintptr_t)&block,
	};
	struct incfs_get_block_count_args count = {0};
	const char *incomplete = "/tmp/incfs-mnt/.incomplete/"
				 "22000000000000000000000000000000";
	struct stat state;
	struct incfs_permit_fill permit = {0};
	unsigned char *view;
	int fd, rc, error;

	if (ioctl(control, INCFS_IOC_SET_READ_TIMEOUTS, &set) ||
	    ioctl(control, INCFS_IOC_GET_READ_TIMEOUTS, &get))
		return errno;
	if (get.timeouts_array_size_out != sizeof(actual) ||
	    memcmp(&given, &actual, sizeof(given)))
		return EIO;
	fd = open("/tmp/incfs-mnt/.blocks_written", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return errno;
	close(fd);
	if (ioctl(control, INCFS_IOC_CREATE_FILE, &file) || stat(incomplete, &state))
		return errno;
	fd = open("/tmp/incfs-mnt/source", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return errno;
	permit.file_descriptor = fd;
	rc = ioctl(control, INCFS_IOC_PERMIT_FILL, &permit);
	if (!rc)
		rc = ioctl(fd, INCFS_IOC_FILL_BLOCKS, &fill);
	if (rc == 1)
		rc = ioctl(fd, INCFS_IOC_GET_BLOCK_COUNT, &count);
	error = errno;
	if (rc == 0) {
		int result = check_incfs_verity(fd);

		report("incfs_verity", result ? "FAIL" : "PASS", result);
	}
	close(fd);
	if (rc < 0)
		return error;
	if (!stat(incomplete, &state) || errno != ENOENT)
		return EIO;
	if (count.total_data_blocks_out != 1 || count.filled_data_blocks_out != 1)
		return EIO;
	if (ioctl(control, INCFS_IOC_CREATE_MAPPED_FILE, &mapped))
		return errno;
	fd = open("/tmp/incfs-mnt/view", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return errno;
	rc = read(fd, read_buf, 4096);
	error = errno;
	if (rc != (int)mapped.size) {
		close(fd);
		return rc < 0 ? error : EIO;
	}
	view = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
	error = errno;
	close(fd);
	if (view == MAP_FAILED)
		return error;
	memset(comp_buf, 'A', mapped.size);
	memset(comp_buf + mapped.size, 0, 4096 - mapped.size);
	error = memcmp(read_buf, comp_buf, mapped.size) ||
		memcmp(view, comp_buf, 4096) ? EIO : 0;
	munmap(view, 4096);
	return error;
}

static void incfs_test(void)
{
	const char *backing = "/mnt/incfs-backing";
	const char *mnt = "/tmp/incfs-mnt";
	const char *features[] = {
		"corefs",
		"bugfix_inode_eviction",
		"mounter_context_for_backing_rw",
		"zstd",
		"v2",
	};
	char path[FS22_PATH], buf[64];
	struct statfs fs;
	struct stat st;
	int fd = -1, mounted = 0, mount_ok = 0, okay = 1, error = 0;
	size_t i;

	if (!directory(backing) || !directory(mnt)) {
		error = errno;
		goto mount_fail;
	}
	if (mount(backing, mnt, "incremental-fs", 0,
		  "read_timeout_ms=25,readahead=4,report_uid")) {
		error = errno;
		goto mount_fail;
	}
	mounted = 1;
	if (statfs(mnt, &fs)) {
		okay = 0;
		error = errno;
		goto mount_done;
	}
	if ((unsigned long)fs.f_type != FS22_INCFS_MAGIC) {
		okay = 0;
		error = EINVAL;
		goto mount_done;
	}
	if (snprintf(path, sizeof(path), "%s/.index", backing) >=
	    (int)sizeof(path)) {
		okay = 0;
		error = ENAMETOOLONG;
		goto mount_done;
	}
	if (stat(path, &st)) {
		okay = 0;
		error = errno;
		goto mount_done;
	}
	if (!S_ISDIR(st.st_mode)) {
		okay = 0;
		error = EIO;
		goto mount_done;
	}
	if (snprintf(path, sizeof(path), "%s/.pending_reads", mnt) >=
	    (int)sizeof(path)) {
		okay = 0;
		error = ENAMETOOLONG;
		goto mount_done;
	}
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		okay = 0;
		error = errno;
		goto mount_done;
	}
	error = incfs_v2(fd);
	report("incfs_v2", error ? "FAIL" : "PASS", error);
	close(fd);
	fd = -1;
	if (snprintf(path, sizeof(path), "%s/.log", mnt) >=
	    (int)sizeof(path)) {
		okay = 0;
		error = ENAMETOOLONG;
		goto mount_done;
	}
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		okay = 0;
		error = errno;
		goto mount_done;
	}
	close(fd);
	fd = -1;

mount_fail:
	if (!mounted) {
		report("incfs_mount", "FAIL", error);
		goto features;
	}
mount_done:
	mount_ok = okay;
	report("incfs_mount", mount_ok ? "PASS" : "FAIL",
	       mount_ok ? 0 : error);
	if (mounted && umount(mnt))
		report("incfs_cleanup", "FAIL", errno);
features:
	okay = 1;
	error = 0;
	for (i = 0; i < sizeof(features) / sizeof(features[0]); ++i) {
		if (snprintf(path, sizeof(path),
			     "/sys/fs/incremental-fs/features/%s",
			     features[i]) >= (int)sizeof(path)) {
			okay = 0;
			error = ENAMETOOLONG;
			break;
		}
		if (read_text(path, buf, sizeof(buf))) {
			okay = 0;
			error = errno;
			break;
		}
		if (strcmp(buf, "supported\n")) {
			okay = 0;
			error = EIO;
			break;
		}
	}
	report("incfs_features", okay ? "PASS" : "FAIL",
	       okay ? 0 : error);
	if (okay && mount_ok)
		printf("VIRT INCFS features=5 magic=ok index=ok pending_reads=ok\n");
}

int main(void)
{
	char dt[256];

	if (getpid() != 1)
		return 2;
	if (guest_console())
		return 3;
	setvbuf(stdout, NULL, _IONBF, 0);
	puts("VIRT START fs22");

	if (!directory("/sys") || mount("sysfs", "/sys", "sysfs", 0, NULL)) {
		report("require_qemu_virt", "FAIL", errno);
		goto done;
	}
	if (read_text("/sys/firmware/devicetree/base/compatible", dt,
		      sizeof(dt))) {
		report("require_qemu_virt", "FAIL", errno);
		goto done;
	}
	if (strcmp(dt, "linux,dummy-virt")) {
		report("require_qemu_virt", "FAIL", EINVAL);
		goto done;
	}
	if (!directory("/proc") || mount("proc", "/proc", "proc", 0, NULL))
		report("proc", "FAIL", errno);
#ifdef J706F_LOCKDEP
	report("lockdep_start", check_lockdep() == 0 ? "PASS" : "FAIL", 0);
#endif
	if (!directory("/dev")) {
		report("devices", "FAIL", errno);
		goto done;
	}
	if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, "mode=0755")) {
		if (mount("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755") ||
		    make_device("/sys/class/block/loop0/dev",
				"/dev/loop0", S_IFBLK)) {
			report("devices", "FAIL", errno);
			goto done;
		}
	}
	if (!directory("/tmp") ||
	    mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, NULL)) {
		report("tmpfs", "FAIL", errno);
		goto done;
	}
	if (!directory("/mnt")) {
		report("mountpoint", "FAIL", errno);
		goto done;
	}

	erofs_test("erofs_lz4", "erofs-lz4.img");
	erofs_test("erofs_zstd", "erofs-zstd.img");
	erofs_test("erofs_tail", "erofs-ztail.img");
	erofs_test("erofs_fragments", "erofs-fragments.img");
	erofs_test("erofs_chunked", "erofs-chunked.img");
	f2fs_test();
#ifdef J706F_LOCKDEP
	report("lockdep_end", check_lockdep() == 0 ? "PASS" : "FAIL", 0);
#endif

done:
	printf("VIRT DONE failures=%u skips=%u\n", failures, skips);
	sync();
	syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
		LINUX_REBOOT_CMD_POWER_OFF, NULL);
	report("poweroff", "FAIL", errno);
	for (;;)
		pause();
}
