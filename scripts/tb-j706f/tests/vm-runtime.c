// SPDX-License-Identifier: GPL-2.0-only
/* Linux interfaces used by Android, exercised in a diskless virt guest. */
#include <asm/errno.h>
#include <linux/android/binderfs.h>
#include <linux/bpf.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/memfd.h>
#include <linux/mman.h>
#include <linux/signal.h>
#include "vm-common.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BINDER_REGION (1024 * 1024)

static void expect(const char *label, int ok)
{
	check(label, ok ? 0 : -EIO);
}

static void close_fd(long fd)
{
	long rc = call(close, fd, 0, 0, 0, 0);

	if (rc < 0)
		check("close", rc);
}

static long mapped(long fd, size_t len, int prot, int flags)
{
	return check("mmap", syscall6(__NR_mmap, 0, len, prot, flags, fd, 0));
}

static void send_command(long fd, __u32 cmd, void *arg)
{
	unsigned char bytes[4 + sizeof(struct binder_transaction_data)];
	struct binder_write_read bwr = {
		.write_size = 4 + _IOC_SIZE(cmd),
		.write_buffer = (size_t)bytes,
	};

	__builtin_memcpy(bytes, &cmd, 4);
	switch (_IOC_SIZE(cmd)) {
	case sizeof(struct binder_transaction_data):
		__builtin_memcpy(bytes + 4, arg, sizeof(struct binder_transaction_data));
		break;
	case sizeof(binder_uintptr_t):
		__builtin_memcpy(bytes + 4, arg, sizeof(binder_uintptr_t));
		break;
	case 0:
		break;
	default:
		check("command size", -EINVAL);
	}
	long rc = call(ioctl, fd, BINDER_WRITE_READ, &bwr, 0, 0);

	if (rc || bwr.write_size != bwr.write_consumed)
		check("binder write", rc ?: -EIO);
}

static void receive(long fd, __u32 wanted, struct binder_transaction_data *result)
{
	__u32 words[128];

	for (int i = 0; i < 16; i++) {
		struct binder_write_read bwr = {
			.read_size = sizeof(words),
			.read_buffer = (size_t)words,
		};
		long rc = call(ioctl, fd, BINDER_WRITE_READ, &bwr, 0, 0);

		if (rc)
			check("binder read", rc);
		for (size_t pos = 0; pos + 4 <= bwr.read_consumed;) {
			__u32 cmd = words[pos / 4];

			pos += 4;
			if (cmd == wanted && pos + sizeof(*result) <= bwr.read_consumed) {
				__builtin_memcpy(result, words + pos / 4, sizeof(*result));
				return;
			}
			if (cmd != BR_NOOP && cmd != BR_TRANSACTION_COMPLETE &&
			    cmd != BR_SPAWN_LOOPER)
				check("unexpected binder command", -EPROTO);
			pos += _IOC_SIZE(cmd);
		}
	}
	check("binder timeout", -ETIMEDOUT);
}

static __u32 read_word(struct binder_transaction_data *tr, size_t base)
{
	binder_uintptr_t p = tr->data.ptr.buffer;

	if ((p & 3) || p < base || p > base + BINDER_REGION - 4 || tr->data_size != 4 ||
	    tr->offsets_size || (tr->flags & TF_STATUS_CODE))
		check("binder payload", -EINVAL);
	return *(const __u32 *)p;
}

static void wait_child(long pid, const char *name)
{
	int status = -1;

	expect(name, call(wait4, pid, &status, 0, 0, 0) == pid && !status);
}

static void binder_ipc(void)
{
	static const char * const devices[] = {
		"/binder/binder", "/binder/hwbinder", "/binder/vndbinder",
	};
	struct binder_version version = {};
	struct binder_transaction_data rx = {}, tx = {};
	__u32 value = 0x17061839, threads = 1;
	long child, fd, base;

	mount_fs("binder", "/binder");
	for (int i = 0; i < ARRAY_SIZE(devices); i++) {
		fd = open_file(devices[i], O_RDWR);
		check("binder version", call(ioctl, fd, BINDER_VERSION, &version, 0, 0));
		expect("binder protocol",
		       version.protocol_version == BINDER_CURRENT_PROTOCOL_VERSION);
		close_fd(fd);
	}
	fd = open_file("/binder/binder", O_RDWR | O_CLOEXEC);
	base = mapped(fd, BINDER_REGION, PROT_READ, MAP_PRIVATE);
	check("context manager", call(ioctl, fd, BINDER_SET_CONTEXT_MGR, 0, 0, 0));
	check("binder thread limit", call(ioctl, fd, BINDER_SET_MAX_THREADS, &threads, 0, 0));
	child = call(clone, SIGCHLD, 0, 0, 0, 0);
	if (child < 0)
		check("clone", child);
	if (!child) {
		close_fd(fd);
		fd = open_file("/binder/binder", O_RDWR);
		base = mapped(fd, BINDER_REGION, PROT_READ, MAP_PRIVATE);
		tx.code = 77;
		tx.data_size = sizeof(value);
		tx.data.ptr.buffer = (size_t)&value;
		send_command(fd, BC_TRANSACTION, &tx);
		receive(fd, BR_REPLY, &rx);
		expect("binder reply", read_word(&rx, base) == value + 1);
		send_command(fd, BC_FREE_BUFFER, &rx.data.ptr.buffer);
		call(exit_group, 0, 0, 0, 0, 0);
		__builtin_unreachable();
	}
	send_command(fd, BC_ENTER_LOOPER, NULL);
	receive(fd, BR_TRANSACTION, &rx);
	expect("binder sender and code", rx.sender_pid == child && rx.code == 77);
	expect("binder request", read_word(&rx, base) == value);
	value++;
	tx.data_size = sizeof(value);
	tx.data.ptr.buffer = (size_t)&value;
	send_command(fd, BC_REPLY, &tx);
	send_command(fd, BC_FREE_BUFFER, &rx.data.ptr.buffer);
	wait_child(child, "two-process binder round trip");
	close_fd(fd);

	child = call(clone, SIGCHLD, 0, 0, 0, 0);
	if (child < 0)
		check("compat clone", child);
	if (!child) {
		static const char * const argv[] = { "/compat", NULL };

		call(execve, argv[0], argv, NULL, 0, 0);
		call(exit_group, 2, 0, 0, 0, 0);
		__builtin_unreachable();
	}
	wait_child(child, "AArch32 hwbinder protocol 8");
}

static void buffers(void)
{
	struct dma_heap_allocation_data alloc = {
		.len = 16384, .fd_flags = O_CLOEXEC | O_RDWR,
	};
	struct dma_buf_sync fence = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
	struct dma_buf_export_sync_file sync_file = { .flags = DMA_BUF_SYNC_READ };
	long heap = open_file("/dev/dma_heap/system", O_RDWR);
	unsigned char *a, *b;
	long fd;

	check("DMA heap allocation", call(ioctl, heap, DMA_HEAP_IOCTL_ALLOC, &alloc, 0, 0));
	close_fd(heap);
	fd = alloc.fd;
	a = (void *)mapped(fd, alloc.len, PROT_READ | PROT_WRITE, MAP_SHARED);
	b = (void *)mapped(fd, alloc.len, PROT_READ, MAP_SHARED);
	check("DMA start write", call(ioctl, fd, DMA_BUF_IOCTL_SYNC, &fence, 0, 0));
	for (int i = 0; i < alloc.len; i++)
		a[i] = (unsigned char)(i * 17 + 19);
	fence.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
	check("DMA end write", call(ioctl, fd, DMA_BUF_IOCTL_SYNC, &fence, 0, 0));
	fence.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
	check("DMA start read", call(ioctl, fd, DMA_BUF_IOCTL_SYNC, &fence, 0, 0));
	for (int i = 0; i < alloc.len; i++)
		if (b[i] != (unsigned char)(i * 17 + 19))
			check("DMA content", -EIO);
	fence.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
	check("DMA coherent readback", call(ioctl, fd, DMA_BUF_IOCTL_SYNC, &fence, 0, 0));
	check("DMA sync file", call(ioctl, fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &sync_file, 0, 0));
	close_fd(sync_file.fd);
	call(munmap, a, alloc.len, 0, 0, 0);
	call(munmap, b, alloc.len, 0, 0, 0);
	close_fd(fd);

	fd = check("sealable memfd", call(memfd_create, "sample", MFD_ALLOW_SEALING, 0, 0, 0));
	check("memfd seals", call(fcntl, fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SEAL, 0, 0));
	expect("seal enforced", call(write, fd, "x", 1, 0, 0) == -EPERM);
	close_fd(fd);
}

static void folder(const char *path)
{
	check(path, call(mkdirat, AT_FDCWD, path, 0700, 0, 0));
}

static void remove_dir(const char *path)
{
	long rc = call(unlinkat, AT_FDCWD, path, AT_REMOVEDIR, 0, 0);

	if (rc < 0)
		check("remove test directory", rc);
}

#define GADGET "/config/usb_gadget/probe"
#define FN GADGET "/functions/"

static void gadget(void)
{
	static const char * const nodes[] = {
		FN "ffs.adb", FN "ffs.mtp", FN "ffs.ptp", FN "rndis.usb0", FN "ncm.usb0",
	};
	static const char * const names[] = { "adb", "mtp", "ptp" };
	char udc[8];
	long fd, n;

	mount_fs("configfs", "/config");
	folder(GADGET);
	for (int i = 0; i < ARRAY_SIZE(nodes); i++)
		folder(nodes[i]);
	for (int i = 0; i < ARRAY_SIZE(names); i++) {
		check("FunctionFS mount", call(mount, names[i], "/ffs", "functionfs", 0, 0));
		fd = open_file("/ffs/ep0", O_RDWR);
		close_fd(fd);
		check("FunctionFS unmount", call(umount2, "/ffs", 0, 0, 0, 0));
	}
	/* Inspect only. Never write the UDC attribute. */
	fd = open_file(GADGET "/UDC", O_RDONLY);
	n = call(read, fd, udc, sizeof(udc), 0, 0);
	expect("USB functions unbound", n == 0 || (n == 1 && udc[0] == '\n'));
	close_fd(fd);
	for (int i = ARRAY_SIZE(nodes) - 1; i >= 0; i--)
		remove_dir(nodes[i]);
	remove_dir(GADGET);
}

static void cgroup_bpf(void)
{
	static const struct bpf_insn program[] = {
		{ .code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_0, .imm = 1 },
		{ .code = BPF_JMP | BPF_EXIT },
	};
	static union bpf_attr load, attach;
	long fd, cg;

	mount_fs("cgroup2", "/cgroup");
	folder("/cgroup/probe");
	cg = open_file("/cgroup/probe", O_RDONLY | O_DIRECTORY);
	load.prog_type = BPF_PROG_TYPE_CGROUP_SKB;
	load.expected_attach_type = BPF_CGROUP_INET_EGRESS;
	load.insn_cnt = ARRAY_SIZE(program);
	load.insns = (size_t)program;
	load.license = (size_t)"GPL";
	fd = check("load allow-all cgroup program",
		   call(bpf, BPF_PROG_LOAD, &load, sizeof(load), 0, 0));
	attach.target_fd = cg;
	attach.attach_bpf_fd = fd;
	attach.attach_type = BPF_CGROUP_INET_EGRESS;
	check("attach empty cgroup", call(bpf, BPF_PROG_ATTACH, &attach, sizeof(attach), 0, 0));
	check("detach cgroup", call(bpf, BPF_PROG_DETACH, &attach, sizeof(attach), 0, 0));
	close_fd(fd);
	close_fd(cg);
	remove_dir("/cgroup/probe");
}

void _start(void)
{
	mount_fs("proc", "/proc");
	mount_fs("sysfs", "/sys");
	mount_fs("devtmpfs", "/dev");
	binder_ipc();
	buffers();
	gadget();
	cgroup_bpf();
	write_str("J706F RUNTIME PASS\n");
	finish();
}
