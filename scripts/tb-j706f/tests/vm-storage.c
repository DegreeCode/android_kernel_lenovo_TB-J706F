// SPDX-License-Identifier: GPL-2.0-only
/* Isolated filesystem tests on RAM disks in an ARM64 virt guest. */
#include <stddef.h>
#include <asm/errno.h>
#include <linux/fs.h>
#include <linux/fscrypt.h>
#include <linux/fsverity.h>
#include <linux/mount.h>
#include "vm-common.h"
#include "vm-dm.h"

#define BLOCK 4096
#define KEY_LEN 64
#define BYTES (3 * BLOCK + 37)
#define DATA "/volume/private/probe"

static unsigned char src[BYTES], dst[BYTES];
static _Alignas(8) unsigned char keybuf[sizeof(struct fscrypt_add_key_arg) + KEY_LEN];
static _Alignas(8) unsigned char digbuf[sizeof(struct fsverity_digest) + 32];

static int same(const void *a, const void *b, size_t n)
{
	const unsigned char *aa = a, *bb = b;

	for (size_t i = 0; i < n; i++)
		if (aa[i] != bb[i])
			return 0;
	return 1;
}

static void close_fd(long fd)
{
	long ret = call(close, fd, 0, 0, 0, 0);

	if (ret)
		check("close", ret);
}

static void amount(const char *name, long rc, long expected)
{
	if (rc != expected)
		check(name, rc < 0 ? rc : -EIO);
}

static void require(const char *name, int ok)
{
	check(name, ok ? 0 : -EIO);
}

/* Only major 1 block nodes created by the test archive are used here. */
static void populate_disk(const char *path, const char *dev)
{
	unsigned char page[BLOCK];
	unsigned int index, previous = 0;
	long in = open_file(path, O_RDONLY);
	long out = open_file(dev, O_RDWR);
	unsigned long long size;
	long n;
	unsigned int count = 0;

	check("ram-size", call(ioctl, out, BLKGETSIZE64, &size, 0, 0));
	require("ramdisk capacity", size == 128UL * 1024 * 1024);
	while ((n = call(read, in, &index, sizeof(index), 0, 0))) {
		amount("read block number", n, sizeof(index));
		if (index >= size / BLOCK || (count && index <= previous))
			check("sparse index", -EINVAL);
		previous = index;
		amount("read page", call(read, in, page, BLOCK, 0, 0), BLOCK);
		n = call(pwrite64, out, page, BLOCK, (size_t)index * BLOCK, 0);
		amount("write page", n, BLOCK);
		count++;
	}
	require("nonempty seed", count > 0);
	check("sync RAM image", call(fsync, out, 0, 0, 0, 0));
	close_fd(in);
	close_fd(out);
}

static void read_data(const char *path)
{
	long fd = open_file(path, O_RDONLY);

	amount("read probe", call(read, fd, dst, BYTES, 0, 0), BYTES);
	require("cross-page content", same(src, dst, BYTES));
	amount("probe length", call(read, fd, dst, 1, 0, 0), 0);
	close_fd(fd);
}

static void release_disk(void)
{
	check("clean unmount", call(umount2, "/volume", 0, 0, 0, 0));
}

static void check_digest(long fd, int install)
{
	static struct fsverity_enable_arg enable = {
		.version = 1, .hash_algorithm = FS_VERITY_HASH_ALG_SHA256,
		.block_size = BLOCK,
	};
	struct fsverity_digest *digest = (void *)digbuf;
	static unsigned char first[32];

	if (install)
		check("enable fs-verity", call(ioctl, fd, FS_IOC_ENABLE_VERITY, &enable, 0, 0));
	digest->digest_size = sizeof(first);
	check("measure fs-verity", call(ioctl, fd, FS_IOC_MEASURE_VERITY, digest, 0, 0));
	require("SHA-256 digest", digest->digest_algorithm == FS_VERITY_HASH_ALG_SHA256 &&
		digest->digest_size == sizeof(first));
	require("independent fs-verity digest",
		same(expected, digest->digest, sizeof(expected)));
	if (install)
		for (int i = 0; i < sizeof(first); i++)
			first[i] = digest->digest[i];
	else
		require("digest after remount", same(first, digest->digest, sizeof(first)));
}

/*
 * AOSP libfscrypt maps the historical option "ice" to contents mode
 * 127. A successful standard fscrypt test cannot establish compatibility
 * with that policy. Query support on two empty VM-only directories.
 */
static void probe_legacy_policy(long root)
{
	struct fscrypt_policy_v1 v1 = {
		.version = FSCRYPT_POLICY_V1,
		.contents_encryption_mode = FSCRYPT_MODE_AES_256_XTS,
		.filenames_encryption_mode = FSCRYPT_MODE_AES_256_CTS,
		.flags = FSCRYPT_POLICY_FLAGS_PAD_4,
		.master_key_descriptor = { 1 },
	};
	long dir, rc;

	check("create v1 control", call(mkdirat, root, "control", 0700, 0, 0));
	dir = open_file("/volume/control", O_RDONLY | O_DIRECTORY);
	check("v1 AES-XTS policy", call(ioctl, dir, FS_IOC_SET_ENCRYPTION_POLICY, &v1, 0, 0));
	close_fd(dir);

	v1.contents_encryption_mode = 127;
	check("create legacy probe", call(mkdirat, root, "legacy", 0700, 0, 0));
	dir = open_file("/volume/legacy", O_RDONLY | O_DIRECTORY);
	rc = call(ioctl, dir, FS_IOC_SET_ENCRYPTION_POLICY, &v1, 0, 0);
	close_fd(dir);
	if (!rc)
		write_str("J706F ICE-v1 policy accepted, data compatibility unknown\n");
	else if (rc == -EINVAL)
		write_str("J706F ICE-v1 policy unsupported (EINVAL)\n");
	else if (rc == -EOPNOTSUPP)
		write_str("J706F ICE-v1 policy unsupported (EOPNOTSUPP)\n");
	else
		check("unexpected legacy probe result", rc);
}

static void encrypted_volume(const char *dev, const char *type, int probe_ice)
{
	static struct fscrypt_policy_v2 policy = {
		.version = FSCRYPT_POLICY_V2,
		.contents_encryption_mode = FSCRYPT_MODE_AES_256_XTS,
		.filenames_encryption_mode = FSCRYPT_MODE_AES_256_CTS,
		.flags = FSCRYPT_POLICY_FLAGS_PAD_16,
	};
	struct fscrypt_add_key_arg *key = (void *)keybuf;
	struct fscrypt_remove_key_arg rm = {};
	struct fscrypt_get_key_status_arg stat = {};
	long root, dir, fd;

	check(type, call(mount, dev, "/volume", type, MS_NODEV | MS_NOSUID, "inlinecrypt"));
	root = open_file("/volume", O_RDONLY | O_DIRECTORY);
	if (probe_ice)
		probe_legacy_policy(root);
	key->key_spec.type = FSCRYPT_KEY_SPEC_TYPE_IDENTIFIER;
	key->raw_size = KEY_LEN;
	amount("volatile key", call(getrandom, key->raw, KEY_LEN, 0, 0, 0), KEY_LEN);
	check("add fscrypt key", call(ioctl, root, FS_IOC_ADD_ENCRYPTION_KEY, key, 0, 0));
	rm.key_spec = stat.key_spec = key->key_spec;
	check("key status", call(ioctl, root, FS_IOC_GET_ENCRYPTION_KEY_STATUS, &stat, 0, 0));
	require("key active", stat.status == FSCRYPT_KEY_STATUS_PRESENT);
	for (int i = 0; i < FSCRYPT_KEY_IDENTIFIER_SIZE; i++)
		policy.master_key_identifier[i] = key->key_spec.u.identifier[i];
	check("private directory", call(mkdirat, root, "private", 0700, 0, 0));
	dir = open_file("/volume/private", O_RDONLY | O_DIRECTORY);
	check("set fscrypt v2", call(ioctl, dir, FS_IOC_SET_ENCRYPTION_POLICY, &policy, 0, 0));
	fd = check("create encrypted file", call(openat, dir, "probe",
						O_CREAT | O_EXCL | O_WRONLY, 0600, 0));
	amount("write probe", call(write, fd, src, BYTES, 0, 0), BYTES);
	check("sync file", call(fsync, fd, 0, 0, 0, 0));
	close_fd(fd);
	close_fd(dir);
	fd = open_file(DATA, O_RDONLY);
	check_digest(fd, 1);
	close_fd(fd);
	fd = call(openat, AT_FDCWD, DATA, O_WRONLY, 0, 0);
	require("sealed file rejects writes", fd == -EPERM || fd == -EACCES);
	read_data(DATA);
	check("remove fscrypt key", call(ioctl, root, FS_IOC_REMOVE_ENCRYPTION_KEY, &rm, 0, 0));
	check("removed key status",
	      call(ioctl, root, FS_IOC_GET_ENCRYPTION_KEY_STATUS, &stat, 0, 0));
	require("key evicted", stat.status == FSCRYPT_KEY_STATUS_ABSENT);
	close_fd(root);
	release_disk();

	check("remount", call(mount, dev, "/volume", type, MS_NODEV | MS_NOSUID, "inlinecrypt"));
	root = open_file("/volume", O_RDONLY | O_DIRECTORY);
	fd = call(openat, AT_FDCWD, DATA, O_RDONLY, 0, 0);
	require("plaintext name hidden", fd == -ENOENT || fd == -ENOKEY);
	check("restore test key", call(ioctl, root, FS_IOC_ADD_ENCRYPTION_KEY, key, 0, 0));
	require("same key identifier", same(key->key_spec.u.identifier,
			policy.master_key_identifier, FSCRYPT_KEY_IDENTIFIER_SIZE));
	read_data(DATA);
	fd = open_file(DATA, O_RDONLY);
	check_digest(fd, 0);
	close_fd(fd);
	close_fd(root);
	release_disk();
	for (int i = 0; i < sizeof(keybuf); i++)
		keybuf[i] = 0;
	__asm__ volatile("" : : "r"(keybuf) : "memory");
}

/* Layer standard fscrypt and fs-verity above encrypted F2FS metadata. */
static void metadata_volume(void)
{
	static _Alignas(BLOCK) unsigned char zeros[256 * BLOCK];
	static const char prefix[] = "aes-xts-plain64 ";
	static const char suffix[] = " 0 /dev/ram3 0 3 allow_discards"
				     " sector_size:4096 iv_large_sectors";
	static const char hex[] = "0123456789abcdef";
	unsigned char key[64];
	char args[sizeof(prefix) + 2 * sizeof(key) + sizeof(suffix)];
	size_t pos;
	long fd;

	mount_fs("devtmpfs", "/dev");
	vm_dm_ctl = open_file("/dev/mapper/control", O_RDWR);
	amount("metadata key", call(getrandom, key, sizeof(key), 0, 0, 0), sizeof(key));
	pos = vm_dm_copy(args, prefix, sizeof(args)) - 1;
	for (size_t i = 0; i < sizeof(key); i++) {
		args[pos++] = hex[key[i] >> 4];
		args[pos++] = hex[key[i] & 15];
	}
	vm_dm_clear(key, sizeof(key));
	vm_dm_copy(args + pos, suffix, sizeof(args) - pos);
	vm_dm_create(2);
	vm_dm_reset(2, DM_SECURE_DATA_FLAG);
	vm_dm_target(sizeof(struct dm_ioctl), "default-key", 0, 262144, args);
	vm_dm_clear(args, sizeof(args));
	vm_dm_activate(2);
	/* A zero-filled base RAM disk does not decrypt to zero-filled pages. */
	fd = open_file("/dev/dm-2", O_WRONLY | O_DIRECT);
	for (int i = 0; i < 128; i++)
		amount("prepare encrypted disk", call(write, fd, zeros, sizeof(zeros), 0, 0),
		       sizeof(zeros));
	check("flush encrypted disk", call(fsync, fd, 0, 0, 0, 0));
	close_fd(fd);
	populate_disk("/f2fs.seed", "/dev/dm-2");
	encrypted_volume("/dev/dm-2", "f2fs", 0);
	vm_dm_remove_map(2);
	close_fd(vm_dm_ctl);
	write_str("J706F METADATA PASS F2FS with default-key, fscrypt and fs-verity\n");
}

void _start(void)
{
	static const char virt[] = "linux,dummy-virt";
	char model[sizeof(virt) + 1];
	long fd;

	mount_fs("proc", "/proc");
	mount_fs("sysfs", "/sys");
	fd = open_file("/proc/device-tree/compatible", O_RDONLY);
	amount("virt compatible", call(read, fd, model, sizeof(model), 0, 0), sizeof(virt));
	require("QEMU-only", same(model, virt, sizeof(virt)));
	close_fd(fd);
	for (int i = 0; i < BYTES; i++)
		src[i] = i * 17 + i / BLOCK + 7;
	populate_disk("/ext4.seed", "/ram0");
	populate_disk("/f2fs.seed", "/ram1");
	populate_disk("/erofs.seed", "/ram2");
	encrypted_volume("/ram0", "ext4", 0);
	encrypted_volume("/ram1", "f2fs", 1);
	check("erofs", call(mount, "/ram2", "/volume", "erofs",
			     MS_RDONLY | MS_NODEV | MS_NOSUID, 0));
	read_data("/volume/probe");
	fd = call(openat, AT_FDCWD, "/volume/probe", O_WRONLY, 0, 0);
	require("EROFS read only", fd == -EROFS);
	release_disk();
	metadata_volume();
	write_str("J706F STORAGE PASS\n");
	finish();
}
