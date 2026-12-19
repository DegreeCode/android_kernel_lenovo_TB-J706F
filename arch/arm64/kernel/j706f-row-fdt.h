/* SPDX-License-Identifier: GPL-2.0-only */
/* No allocations, device access or external state. Also used by host tests. */
#ifndef J706F_ROW_FDT_H
#define J706F_ROW_FDT_H

#include "j706f-handoff.h"

#ifdef __KERNEL__
#define ROW_INIT __init
#else
#define ROW_INIT
#endif

#define ROW_TREE_SIZE		(128 * 1024)
#define ROW_MAX_INPUT		(2 * 1024 * 1024)
#define ROW_RAM_BASE		0x80000000ULL
#define ROW_KERNEL_END		0x85000000ULL
#define ROW_BOOT_END		0x85700000ULL
#define ROW_MAX_ARGS		1536

struct row_range {
	unsigned int base;
	unsigned int size;
};

/* Reading as cells also works on properties with only four-byte alignment. */
static inline uint64_t ROW_INIT row_u64(const fdt32_t *cells)
{
	return ((uint64_t)fdt32_to_cpu(cells[0]) << 32) | fdt32_to_cpu(cells[1]);
}

static inline bool ROW_INIT row_flag(const void *dt, int node, const char *name)
{
	int len;

	return fdt_getprop(dt, node, name, &len) && !len;
}

static inline bool ROW_INIT row_read_range(const fdt32_t *p, int len, struct row_range *r)
{
	if (!p || len != 16 || fdt32_to_cpu(p[0]) || fdt32_to_cpu(p[2]))
		return false;
	r->base = fdt32_to_cpu(p[1]);
	r->size = fdt32_to_cpu(p[3]);
	return r->base >= ROW_BOOT_END && r->size && !((r->base | r->size) & 0xfff) &&
		(uint64_t)r->base + r->size <= 0x100000000ULL;
}

static inline bool ROW_INIT row_overlaps(uint64_t a, uint64_t a_end, uint64_t b, uint64_t b_end)
{
	return a < b_end && b < a_end;
}

/* A single XBL resource can span several adjacent Linux no-map regions. */
static inline bool ROW_INIT row_covered(const struct row_range *map, unsigned int count,
			       const struct row_range *r)
{
	uint64_t end = (uint64_t)r->base + r->size;
	uint64_t cursor = r->base;
	unsigned int i;

	while (cursor < end) {
		for (i = 0; i < count; i++) {
			uint64_t limit = (uint64_t)map[i].base + map[i].size;

			if (map[i].base <= cursor && cursor < limit) {
				cursor = limit;
				break;
			}
		}
		if (i == count)
			return false;
	}
	return true;
}

/*
 * The video IOVA exclusion has no physical backing. Verify its exact extent
 * and both ends of the link before omitting it from the physical map.
 */
static inline int ROW_INIT row_video_iova(const void *native)
{
	const char *path = "/reserved-memory/video-iova";
	const char *vpu = "/soc@0/video-codec@aa00000";
	int node = fdt_path_offset(native, path);
	int video = fdt_path_offset(native, vpu);
	int fw = fdt_path_offset(native, "/reserved-memory/venus@93400000");
	unsigned int device_id, area, reserved;
	int at;

	if (node < 0 || video < 0 || fw < 0)
		return -FDT_ERR_NOTFOUND;
	device_id = fdt_get_phandle(native, video);
	area = fdt_get_phandle(native, fw);
	reserved = fdt_get_phandle(native, node);
	if (!device_id || !area || !reserved || area == reserved ||
	    area == device_id || reserved == device_id ||
	    !diag_cells(native, vpu, "memory-region", (unsigned int[]){ area, reserved }, 2) ||
	    !diag_cells(native, path, "iommu-addresses", (unsigned int[]){
			device_id, 0, 0, 0, 0x25800000,
			device_id, 0, 0xe0000000, 0, 0x20000000 }, 10) ||
	    fdt_first_subnode(native, node) != -FDT_ERR_NOTFOUND)
		return -FDT_ERR_BADVALUE;

	fdt_for_each_property_offset(at, native, node) {
		const char *key;

		if (!fdt_getprop_by_offset(native, at, &key, NULL) ||
		    (strcmp(key, "phandle") && strcmp(key, "iommu-addresses")))
			return -FDT_ERR_BADVALUE;
	}
	return at == -FDT_ERR_NOTFOUND ? node : -FDT_ERR_BADVALUE;
}

static inline bool ROW_INIT row_reservations(const void *dt, const void *native)
{
	static const struct row_range fixed[] = {
		{ 0x85700000, 0x00600000 }, { 0x85e00000, 0x001ff000 },
		{ 0x85fff000, 0x00001000 }, { 0x86000000, 0x00200000 },
		{ 0x86200000, 0x02d00000 }, { 0x8ab00000, 0x00500000 },
		{ 0x8b000000, 0x08400000 }, { 0x93400000, 0x00500000 },
		{ 0x93900000, 0x01e00000 }, { 0x95700000, 0x01e00000 },
		{ 0x97500000, 0x00180000 }, { 0x97680000, 0x00080000 },
		{ 0x97700000, 0x00010000 }, { 0x97710000, 0x00005000 },
		{ 0x97715000, 0x00002000 }, { 0x9e400000, 0x01400000 },
		{ 0x9f800000, 0x01e00000 }, { 0x9c000000, 0x01700000 },
		{ 0x9c000000, 0x01800000 }, { 0x9d700000, 0x00100000 },
		{ 0xfff00000, 0x00100000 },
	};
	const unsigned int nr_fixed = ARRAY_SIZE(fixed);
	struct row_range map[32], r;
	unsigned int count = 0, seen = 0, i;
	int node, root, len;
	const fdt32_t *p;
	int iova = row_video_iova(native);

	root = fdt_path_offset(native, "/reserved-memory");
	if (root < 0 || iova < 0)
		return false;
	fdt_for_each_subnode(node, native, root) {
		if (node == iova)
			continue;
		p = fdt_getprop(native, node, "reg", &len);
		if (count >= ARRAY_SIZE(map) ||
		    !row_flag(native, node, "no-map") || !row_read_range(p, len, &r) ||
		    fdt_getprop(native, node, "reusable", NULL) ||
		    fdt_getprop(native, node, "status", NULL))
			return false;
		for (i = 0; i < count; i++)
			if (row_overlaps(r.base, (uint64_t)r.base + r.size,
					 map[i].base, (uint64_t)map[i].base + map[i].size))
				return false;
		map[count++] = r;
	}
	if (node != -FDT_ERR_NOTFOUND)
		return false;

	root = fdt_path_offset(dt, "/reserved-memory");
	if (root < 0)
		return false;
	fdt_for_each_subnode(node, dt, root) {
		p = fdt_getprop(dt, node, "reg", &len);
		if (!p && len == -FDT_ERR_NOTFOUND) {
			/* Unallocated reusable pools do not identify fixed addresses. */
			p = fdt_getprop(dt, node, "size", &len);
			if (!p || len != 8 || !row_u64(p) ||
			    !row_flag(dt, node, "reusable") ||
			    fdt_getprop(dt, node, "no-map", NULL) ||
			    fdt_node_check_compatible(dt, node, "shared-dma-pool"))
				return false;
			continue;
		}
		if (!row_read_range(p, len, &r))
			return false;
		for (i = 0; i < nr_fixed; i++)
			if (fixed[i].base == r.base && fixed[i].size == r.size)
				break;
		if (i == nr_fixed || (seen & (1U << i)) || !row_covered(map, count, &r))
			return false;
		seen |= 1U << i;
	}
	return node == -FDT_ERR_NOTFOUND && seen == (1U << nr_fixed) - 1;
}

static inline bool ROW_INIT row_board(const void *dt)
{
	return diag_pearl(dt) &&
		diag_string(dt, "/soc/qcom,dsi-display@24", "label",
			    "dsi_rm69380_edo_amoled_cmd_display") &&
		diag_string(dt, "/soc/i2c@0xa8c000/bq27541@55", "compatible", "ti,bq27541") &&
		diag_string(dt, "/soc/i2c@0xa84000/goodix-gt738x@5d", "compatible",
			    "goodix,gt738x") &&
		diag_string(dt, "/soc/qusb@88e2000", "compatible", "qcom,qusb2phy-v2") &&
		diag_string(dt, "/soc/ssphy@88e8000", "compatible",
			    "qcom,usb-ssphy-qmp-dp-combo");
}

/* The same Lenovo DTB also describes RM692E6 and a video-mode panel. */
static inline bool ROW_INIT row_panel_selected(const char *args, unsigned int length)
{
	static const char prefix[] = "msm_drm.dsi_display";
	static const char token[] = "msm_drm.dsi_display0=dsi_rm69380_edo_amoled_cmd_display:";
	unsigned int pos = 0;
	bool selected = false;

	while (pos < length) {
		unsigned int start = pos, size;

		while (pos < length && args[pos] != ' ' && args[pos] != '\t')
			pos++;
		size = pos - start;
		pos++;
		if (size == 2 && !memcmp(args + start, "--", 2))
			break;
		if (size < sizeof(prefix) - 1 ||
		    memcmp(args + start, prefix, sizeof(prefix) - 1))
			continue;
		if (selected || size != sizeof(token) - 1 ||
		    memcmp(args + start, token, sizeof(token) - 1))
			return false;
		selected = true;
	}
	return selected;
}

static inline bool ROW_INIT row_passthrough(const void *dt)
{
	static const char compatible[] = "lenovo,tb-j706f\0qcom,sm7150";
	const char *names;
	int len;

	if (diag_string(dt, "/", "compatible", "linux,dummy-virt"))
		return diag_string(dt, "/psci", "method", "hvc") &&
			fdt_path_offset(dt, "/intc@8000000") >= 0;
	names = fdt_getprop(dt, 0, "compatible", &len);
	return names && len == sizeof(compatible) && !memcmp(names, compatible, len) &&
		fdt_path_offset(dt, "/soc@0/ufshc@1d84000") >= 0;
}

static inline int ROW_INIT row_handoff_tree(const void *dt, unsigned int size, uint64_t addr,
				   uint64_t text, uint64_t end, const void *native,
				   unsigned int native_size, void *out, int capacity)
{
	static const char * const keys[] = {
		"bootargs", "linux,initrd-start", "linux,initrd-end", "rng-seed", "kaslr-seed",
	};
	const unsigned int pair[] = { 34, 0 }, platform[] = { 366, 0 };
	uint64_t ramdisk, limit;
	const void *value;
	int chosen, len, count, i;
	unsigned int j;

	if (!dt || !native || !out || size < sizeof(struct fdt_header) ||
	    size > ROW_MAX_INPUT || fdt_check_header(dt) || fdt_totalsize(dt) != size ||
	    native_size < sizeof(struct fdt_header) || native_size > ROW_TREE_SIZE ||
	    fdt_check_header(native) || fdt_totalsize(native) != native_size)
		return -FDT_ERR_BADMAGIC;
	if (!row_board(dt) || fdt_node_check_compatible(native, 0, "lenovo,tb-j706f") ||
	    !diag_cells(native, "/", "qcom,board-id", pair, 2) ||
	    !diag_cells(native, "/", "qcom,msm-id", platform, 2) ||
	    !diag_cpu_map(native, true) || !row_reservations(dt, native))
		return -FDT_ERR_BADVALUE;

	if (text < ROW_RAM_BASE || (text & 0x1fffff) || text >= end || end > ROW_KERNEL_END ||
	    addr < ROW_RAM_BASE || (addr & 7) || addr > ROW_BOOT_END - size ||
	    row_overlaps(text, end, addr, addr + size))
		return -FDT_ERR_BADLAYOUT;
	chosen = fdt_path_offset(dt, "/chosen");
	value = fdt_getprop(dt, chosen, "linux,initrd-start", &len);
	if (!value || len != 8)
		return -FDT_ERR_BADVALUE;
	ramdisk = row_u64(value);
	value = fdt_getprop(dt, chosen, "linux,initrd-end", &len);
	if (!value || len != 8)
		return -FDT_ERR_BADVALUE;
	limit = row_u64(value);
	if (ramdisk < ROW_KERNEL_END || (ramdisk & 0xfff) || limit > ROW_BOOT_END ||
	    ramdisk >= limit || row_overlaps(ramdisk, limit, addr, addr + size))
		return -FDT_ERR_BADLAYOUT;

	if (fdt_open_into(native, out, capacity))
		return -FDT_ERR_NOSPACE;
	count = fdt_num_mem_rsv(dt);
	if (count < 0 || count > 64)
		return -FDT_ERR_BADLAYOUT;
	for (i = 0; i < count; i++) {
		uint64_t base, length;

		if (fdt_get_mem_rsv(dt, i, &base, &length) ||
		    !length || length > ~base || row_overlaps(base, base + length, text, end) ||
		    row_overlaps(base, base + length, ramdisk, limit) ||
		    fdt_add_mem_rsv(out, base, length))
			return -FDT_ERR_BADLAYOUT;
	}
	value = fdt_getprop(dt, fdt_path_offset(dt, "/memory"), "reg", &len);
	if (!value || len != 32 ||
	    fdt_setprop_namelen(out, fdt_path_offset(out, "/memory"), "reg", 3, value, len))
		return -FDT_ERR_BADVALUE;

	for (j = 0; j < ARRAY_SIZE(keys); j++) {
		value = fdt_getprop(dt, chosen, keys[j], &len);
		if (!value && len == -FDT_ERR_NOTFOUND && j >= 3)
			continue;
		if (!value || len < 1 ||
		    (j == 0 && (len > ROW_MAX_ARGS ||
				memchr(value, 0, len) != (const char *)value + len - 1 ||
				!row_panel_selected(value, len - 1))) ||
		    (j == 3 && len > 512) || (j == 4 && len != 8))
			return -FDT_ERR_BADVALUE;
		if (fdt_setprop_namelen(out, fdt_path_offset(out, "/chosen"),
					keys[j], strlen(keys[j]), value, len))
			return -FDT_ERR_NOSPACE;
	}
	if (fdt_pack(out) || fdt_totalsize(out) > size)
		return -FDT_ERR_NOSPACE;
	return 0;
}

#undef ROW_INIT
#endif
