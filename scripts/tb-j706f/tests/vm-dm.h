/* SPDX-License-Identifier: GPL-2.0-only */
/* Private ARM64 initramfs guest helpers for synthetic device-mapper tables. */
#ifndef TB_J706F_VM_DM_H
#define TB_J706F_VM_DM_H

#include <linux/dm-ioctl.h>

static _Alignas(8) unsigned char vm_dm_buffer[4096];
static const char *const vm_dm_names[] = { "vm-system", "vm-verity", "vm-default-key" };
static long vm_dm_ctl;

static void vm_dm_clear(void *memory, size_t n)
{
	unsigned char *p = memory;

	for (size_t i = 0; i < n; i++)
		p[i] = 0;
	__asm__ volatile("" : : "r"(memory) : "memory");
}

static size_t vm_dm_copy(char *dst, const char *src, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		dst[i] = src[i];
		if (!src[i])
			return i + 1;
	}
	check("DM parameter overflow", -E2BIG);
	return 0;
}

static struct dm_ioctl *vm_dm_reset(unsigned int index, unsigned int flags)
{
	struct dm_ioctl *io = (void *)vm_dm_buffer;

	if (index >= sizeof(vm_dm_names) / sizeof(vm_dm_names[0]))
		check("DM test slot", -EINVAL);
	vm_dm_clear(vm_dm_buffer, sizeof(vm_dm_buffer));
	io->version[0] = DM_VERSION_MAJOR;
	io->version[1] = DM_VERSION_MINOR;
	io->version[2] = DM_VERSION_PATCHLEVEL;
	io->data_size = sizeof(vm_dm_buffer);
	io->data_start = sizeof(*io);
	io->flags = flags;
	vm_dm_copy(io->name, vm_dm_names[index], sizeof(io->name));
	return io;
}

static void vm_dm_command(const char *name, unsigned long op)
{
	struct dm_ioctl *io = (void *)vm_dm_buffer;
	long ret = call(ioctl, vm_dm_ctl, op, io, 0, 0);

	if (ret)
		check(name, ret < 0 ? ret : -EIO);
	if (io->version[0] != DM_VERSION_MAJOR || (io->flags & DM_BUFFER_FULL_FLAG))
		check("DM ioctl result", -EINVAL);
}

static void vm_dm_create(unsigned int index)
{
	struct dm_ioctl *io = vm_dm_reset(index, DM_PERSISTENT_DEV_FLAG);

	io->dev = index;
	vm_dm_command("DM create", DM_DEV_CREATE);
}

static void vm_dm_remove_map(unsigned int index)
{
	vm_dm_reset(index, 0);
	vm_dm_command("DM remove", DM_DEV_REMOVE);
}

static size_t vm_dm_target(size_t at, const char *name, size_t sector, size_t len,
			   const char *args)
{
	struct dm_ioctl *io = (void *)vm_dm_buffer;
	struct dm_target_spec *spec;
	size_t n;

	if (at < sizeof(*io) || at % 8 || at > sizeof(vm_dm_buffer) - sizeof(*spec))
		check("DM target bounds", -EINVAL);
	spec = (void *)(vm_dm_buffer + at);
	spec->sector_start = sector;
	spec->length = len;
	vm_dm_copy(spec->target_type, name, sizeof(spec->target_type));
	n = vm_dm_copy((char *)(spec + 1), args, sizeof(vm_dm_buffer) - at - sizeof(*spec));
	spec->next = (sizeof(*spec) + n + 7) & ~7UL;
	io->target_count++;
	return at + spec->next;
}

static void vm_dm_activate(unsigned int index)
{
	struct dm_ioctl *io;

	vm_dm_command("DM table", DM_TABLE_LOAD);
	io = vm_dm_reset(index, 0);
	vm_dm_command("DM resume", DM_DEV_SUSPEND);
	if (!(io->flags & DM_ACTIVE_PRESENT_FLAG) || io->flags & DM_SUSPEND_FLAG)
		check("DM inactive", -ENODEV);
}

#endif
