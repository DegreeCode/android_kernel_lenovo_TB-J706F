// SPDX-License-Identifier: GPL-2.0-only
/* Disposable ARM64 guest Binder freeze/thaw update coalescing stress test. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <linux/android/binderfs.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define STRESS_ROUNDS 32u
#define STRESS_UPDATES 4u
#define STRESS_CODE 23u
#define STRESS_DIR "/binderstress-binder"
#define STRESS_NODE "binderstress"
#define BINDER_MAP_SIZE ((size_t)131072)

struct stress_batch {
	struct binder_fd_object fd;
	struct binder_buffer_object ptr;
	struct binder_fd_array_object fda;
	uint32_t value;
};

_Static_assert(offsetof(struct stress_batch, ptr) ==
		       sizeof(struct binder_fd_object),
	       "stress_batch ptr offset");
_Static_assert(offsetof(struct stress_batch, fda) ==
		       sizeof(struct binder_fd_object) +
			       sizeof(struct binder_buffer_object),
	       "stress_batch fda offset");

struct stress_counts {
	unsigned rounds;
	unsigned sent;
	unsigned delivered;
	unsigned fd_payloads;
	unsigned fda_payloads;
	unsigned fds_checked;
};

static int transfer_cmd(int fd, uint32_t command, const void *data, size_t size)
{
	uint8_t buf[128];
	struct binder_write_read wr;

	if (size > sizeof(buf) - sizeof(command)) {
		errno = EINVAL;
		return -1;
	}
	memcpy(buf, &command, sizeof(command));
	if (size)
		memcpy(buf + sizeof(command), data, size);
	wr = (struct binder_write_read){
		.write_size = size + sizeof(command),
		.write_buffer = (uintptr_t)buf,
	};
	if (ioctl(fd, BINDER_WRITE_READ, &wr))
		return -1;
	if (wr.write_consumed != size + sizeof(command)) {
		errno = EIO;
		return -1;
	}
	return 0;
}

static int close_fds3(int a, int b, int c)
{
	int error = 0;

	if (a >= 0 && close(a))
		error = 1;
	if (b >= 0 && close(b))
		error = 1;
	if (c >= 0 && close(c))
		error = 1;
	return error;
}

static int in_mapping(uintptr_t ptr, size_t len, uintptr_t base, size_t size)
{
	return ptr >= base && len <= size && ptr - base <= size - len;
}

static int read_eventfd_value(int fd, uint64_t expected)
{
	uint64_t value = 0;

	if (fd < 0 || read(fd, &value, sizeof(value)) != (ssize_t)sizeof(value) ||
	    value != expected)
		return -1;
	return 0;
}

static int validate_transaction(const struct binder_transaction_data *tx,
				unsigned expected, uintptr_t map_base,
				size_t map_size, struct stress_counts *counts)
{
	struct stress_batch msg;
	int single = -1;
	int array_fds[2] = { -1, -1 };
	int ok = 1;

	if (tx->code != STRESS_CODE ||
	    tx->flags != (TF_ONE_WAY | TF_UPDATE_TXN) ||
	    tx->data_size != sizeof(msg) ||
	    tx->offsets_size != sizeof(binder_size_t) * 3u ||
	    !in_mapping((uintptr_t)tx->data.ptr.buffer, sizeof(msg),
			map_base, map_size)) {
		errno = EPROTO;
		return -1;
	}
	memcpy(&msg, (const void *)(uintptr_t)tx->data.ptr.buffer,
	       sizeof(msg));
	if (msg.fd.hdr.type == BINDER_TYPE_FD)
		single = (int)msg.fd.fd;
	else
		ok = 0;
	if (msg.ptr.hdr.type == BINDER_TYPE_PTR &&
	    msg.ptr.length == sizeof(array_fds) &&
	    in_mapping((uintptr_t)msg.ptr.buffer, sizeof(array_fds),
		       map_base, map_size))
		memcpy(array_fds, (const void *)(uintptr_t)msg.ptr.buffer,
		       sizeof(array_fds));
	else
		ok = 0;
	if (msg.fda.hdr.type != BINDER_TYPE_FDA || msg.fda.num_fds != 2u ||
	    msg.fda.parent != 1u || msg.fda.parent_offset != 0u ||
	    msg.value != expected)
		ok = 0;
	if (single < 0 || array_fds[0] < 0 || array_fds[1] < 0)
		ok = 0;
	if (ok &&
	    (read_eventfd_value(single, expected) ||
	     read_eventfd_value(array_fds[0], 0x100000u + expected) ||
	     read_eventfd_value(array_fds[1], 0x200000u + expected)))
		ok = 0;
	/* The FDA array fds are owned by the Binder buffer and closed on free. */
	if (single >= 0 && close(single))
		ok = 0;
	if (!ok) {
		errno = EPROTO;
		return -1;
	}
	counts->delivered++;
	counts->fd_payloads++;
	counts->fda_payloads++;
	counts->fds_checked += 3u;
	return 0;
}

/* The single FD is closed by the receiver and FDA handles by BC_FREE_BUFFER. */
static int fd_count(void)
{
	DIR *dir = opendir("/proc/self/fd");
	struct dirent *entry;
	int count = 0;

	if (!dir)
		return -1;
	errno = 0;
	while ((entry = readdir(dir)))
		if (entry->d_name[0] != '.')
			count++;
	if (errno)
		count = -1;
	closedir(dir);
	return count;
}

static int receive_round(int fd, unsigned round, uintptr_t map_base,
			 size_t map_size, struct stress_counts *counts)
{
	unsigned received = 0;
	unsigned attempts;
	int before = fd_count();

	if (before < 0)
		return -1;
	for (attempts = 0; attempts < 1000u; attempts++) {
		uint8_t response[1024];
		struct binder_write_read wr = {
			.read_size = sizeof(response),
			.read_buffer = (uintptr_t)response,
		};
		size_t off = 0;

		if (ioctl(fd, BINDER_WRITE_READ, &wr)) {
			/* Sender has already exited. Demand an empty queue, even
			 * after the last round, and check that no FD was retained.
			 */
			if (errno == EAGAIN && received == 2u) {
				if (fd_count() == before)
					return 0;
				errno = EPROTO;
				return -1;
			}
			if (errno == EAGAIN || errno == EINTR) {
				usleep(1000);
				continue;
			}
			return -1;
		}
		if (wr.read_consumed > (binder_size_t)sizeof(response)) {
			errno = EPROTO;
			return -1;
		}
		while (off + sizeof(uint32_t) <= (size_t)wr.read_consumed) {
			uint32_t command;

			memcpy(&command, response + off, sizeof(command));
			off += sizeof(command);
			if (command == BR_TRANSACTION) {
				struct binder_transaction_data tx;
				binder_uintptr_t buffer;
				unsigned expected;
				int rc;

				if ((size_t)wr.read_consumed - off < sizeof(tx)) {
					errno = EPROTO;
					return -1;
				}
				memcpy(&tx, response + off, sizeof(tx));
				off += sizeof(tx);
				buffer = tx.data.ptr.buffer;
				if (received >= 2u) {
					(void)transfer_cmd(fd, BC_FREE_BUFFER,
							   &buffer,
							   sizeof(buffer));
					errno = EPROTO;
					return -1;
				}
				expected = round * STRESS_UPDATES +
					   (received == 0u ? 1u :
							    STRESS_UPDATES);
				rc = validate_transaction(&tx, expected,
							  map_base, map_size,
							  counts);
				if (transfer_cmd(fd, BC_FREE_BUFFER, &buffer,
						 sizeof(buffer)))
					return -1;
				if (rc)
					return -1;
				received++;
			} else {
				size_t payload = _IOC_SIZE(command);

				if (payload > (size_t)wr.read_consumed - off) {
					errno = EPROTO;
					return -1;
				}
				off += payload;
			}
		}
	}
	errno = ETIMEDOUT;
	return -1;
}

static int sender_round(const char *path, int manager_fd,
			void *manager_map, unsigned round)
{
	struct binder_freeze_info freeze = {
		.pid = (__u32)getppid(),
		.enable = 1u,
		.timeout_ms = 1000u,
	};
	int sender = -1;
	void *sender_map = MAP_FAILED;
	int frozen = 0;
	int status = 1;

	alarm(10);
	if (manager_fd >= 0) {
		int old_fd = manager_fd;

		manager_fd = -1;
		if (close(old_fd))
			goto out;
	}
	if (manager_map != MAP_FAILED) {
		void *old_map = manager_map;

		manager_map = MAP_FAILED;
		if (munmap(old_map, BINDER_MAP_SIZE))
			goto out;
	}
	sender = open(path, O_RDWR | O_CLOEXEC);
	if (sender < 0)
		goto out;
	sender_map = mmap(NULL, BINDER_MAP_SIZE, PROT_READ, MAP_PRIVATE,
			  sender, 0);
	if (sender_map == MAP_FAILED)
		goto out;
	if (ioctl(sender, BINDER_FREEZE, &freeze))
		goto out;
	frozen = 1;

	for (unsigned i = 0; i < STRESS_UPDATES; i++) {
		unsigned token = round * STRESS_UPDATES + i + 1u;
		int single = eventfd(token, EFD_NONBLOCK | EFD_CLOEXEC);
		int fds[2] = {
			eventfd(0x100000u + token,
				EFD_NONBLOCK | EFD_CLOEXEC),
			eventfd(0x200000u + token,
				EFD_NONBLOCK | EFD_CLOEXEC),
		};
		struct stress_batch msg;
		binder_size_t offsets[3];
		struct binder_transaction_data_sg tx;
		int rc;

		if (single < 0 || fds[0] < 0 || fds[1] < 0) {
			(void)close_fds3(single, fds[0], fds[1]);
			goto out;
		}
		msg = (struct stress_batch){
			.fd = {
				.hdr.type = BINDER_TYPE_FD,
				.fd = (__u32)single,
			},
			.ptr = {
				.hdr.type = BINDER_TYPE_PTR,
				.buffer = (binder_uintptr_t)(uintptr_t)fds,
				.length = sizeof(fds),
			},
			.fda = {
				.hdr.type = BINDER_TYPE_FDA,
				.num_fds = 2u,
				.parent = 1u,
			},
			.value = token,
		};
		offsets[0] = 0;
		offsets[1] = offsetof(struct stress_batch, ptr);
		offsets[2] = offsetof(struct stress_batch, fda);
		tx = (struct binder_transaction_data_sg){
			.transaction_data = {
				.code = STRESS_CODE,
				.flags = TF_ONE_WAY | TF_UPDATE_TXN,
				.data_size = sizeof(msg),
				.offsets_size = sizeof(offsets),
				.data.ptr.buffer =
					(binder_uintptr_t)(uintptr_t)&msg,
				.data.ptr.offsets =
					(binder_uintptr_t)(uintptr_t)offsets,
			},
			.buffers_size = sizeof(fds),
		};
		rc = transfer_cmd(sender, BC_TRANSACTION_SG, &tx, sizeof(tx));
		if (close_fds3(single, fds[0], fds[1]))
			rc = -1;
		if (rc)
			goto out;
	}

	freeze.enable = 0u;
	if (ioctl(sender, BINDER_FREEZE, &freeze))
		goto out;
	frozen = 0;
	status = 0;
out:
	if (frozen) {
		freeze.enable = 0u;
		(void)ioctl(sender, BINDER_FREEZE, &freeze);
	}
	if (sender_map != MAP_FAILED &&
	    munmap(sender_map, BINDER_MAP_SIZE))
		status = 1;
	if (sender >= 0 && close(sender))
		status = 1;
	if (manager_map != MAP_FAILED &&
	    munmap(manager_map, BINDER_MAP_SIZE))
		status = 1;
	if (manager_fd >= 0 && close(manager_fd))
		status = 1;
	return status;
}

int binderstress(void)
{
	struct stress_counts counts = { 0 };
	long cpus = sysconf(_SC_NPROCESSORS_ONLN);
	struct binderfs_device device;
	struct flat_binder_object mgr;
	char path[320];
	void *map = MAP_FAILED;
	int ctl = -1;
	int fd = -1;
	int mounted = 0;
	int have_dir = 0;
	int error = 0;
	unsigned coalesced;

	if (cpus < 0)
		cpus = 0;
	if (mkdir(STRESS_DIR, 0700)) {
		error = errno;
		goto out;
	}
	have_dir = 1;
	if (mount("binder", STRESS_DIR, "binder", 0, "max=8")) {
		error = errno;
		goto out;
	}
	mounted = 1;
	snprintf(path, sizeof(path), "%s/binder-control", STRESS_DIR);
	ctl = open(path, O_RDWR | O_CLOEXEC);
	if (ctl < 0) {
		error = errno;
		goto out;
	}
	memset(&device, 0, sizeof(device));
	snprintf(device.name, sizeof(device.name), "%s", STRESS_NODE);
	if (ioctl(ctl, BINDER_CTL_ADD, &device)) {
		error = errno;
		goto out;
	}
	if (strcmp(device.name, STRESS_NODE)) {
		error = EPROTO;
		goto out;
	}
	{
		int old_ctl = ctl;

		ctl = -1;
		if (close(old_ctl)) {
			error = errno;
			goto out;
		}
	}
	snprintf(path, sizeof(path), "%s/%s", STRESS_DIR, device.name);
	fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		error = errno;
		goto out;
	}
	map = mmap(NULL, BINDER_MAP_SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
	if (map == MAP_FAILED) {
		error = errno;
		goto out;
	}
	mgr = (struct flat_binder_object){
		.hdr.type = BINDER_TYPE_BINDER,
		.flags = FLAT_BINDER_FLAG_ACCEPTS_FDS,
		.binder = 1,
		.cookie = 2,
	};
	if (ioctl(fd, BINDER_SET_CONTEXT_MGR_EXT, &mgr)) {
		error = errno;
		goto out;
	}
	if (transfer_cmd(fd, BC_ENTER_LOOPER, NULL, 0)) {
		error = errno;
		goto out;
	}

	for (unsigned round = 0; round < STRESS_ROUNDS; round++) {
		pid_t child = fork();
		int status = 0;
		pid_t got;

		if (child < 0) {
			error = errno;
			goto out;
		}
		if (child == 0)
			_exit(sender_round(path, fd, map, round) ? 1 : 0);
		do {
			got = waitpid(child, &status, 0);
		} while (got < 0 && errno == EINTR);
		if (got != child) {
			error = errno ? errno : ECHILD;
			goto out;
		}
		if (!WIFEXITED(status) || WEXITSTATUS(status)) {
			error = EIO;
			goto out;
		}
		counts.sent += STRESS_UPDATES;
		if (receive_round(fd, round, (uintptr_t)map, BINDER_MAP_SIZE,
				  &counts)) {
			error = errno ? errno : EPROTO;
			goto out;
		}
		counts.rounds++;
	}

out:
	if (ctl >= 0)
		close(ctl);
	if (map != MAP_FAILED) {
		if (munmap(map, BINDER_MAP_SIZE) && !error)
			error = errno;
		map = MAP_FAILED;
	}
	if (fd >= 0) {
		if (close(fd) && !error)
			error = errno;
		fd = -1;
	}
	if (mounted) {
		if (umount(STRESS_DIR) && !error)
			error = errno;
		mounted = 0;
	}
	if (have_dir) {
		if (rmdir(STRESS_DIR) && !error)
			error = errno;
		have_dir = 0;
	}
	coalesced = counts.sent > counts.delivered ?
			    counts.sent - counts.delivered : 0u;
	printf("VIRT BINDERSTRESS rounds=%u cpus=%ld updates=%u sent=%u "
	       "delivered=%u coalesced=%u fd_payloads=%u fda_payloads=%u "
	       "fds_checked=%u result=%s\n",
	       counts.rounds, cpus, STRESS_UPDATES, counts.sent,
	       counts.delivered, coalesced, counts.fd_payloads,
	       counts.fda_payloads, counts.fds_checked,
	       error ? "fail" : "pass");
	if (error) {
		fprintf(stderr, "binderstress failed errno=%d\n", error);
		errno = error;
		return 1;
	}
	return 0;
}
