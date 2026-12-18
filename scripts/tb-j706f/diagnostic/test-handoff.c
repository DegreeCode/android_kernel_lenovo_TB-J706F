// SPDX-License-Identifier: GPL-2.0-only
/* Native fixture tests for the same handoff code compiled into the image. */
#include <assert.h>
#include <stdio.h>
#include <libfdt.h>
#include "j706f-handoff.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

_Alignas(8) static unsigned char original[2097152];
_Alignas(8) static unsigned char fixture[2097152];
_Alignas(8) static unsigned char pearl[4096];
_Alignas(8) static unsigned char virt[4096];
_Alignas(8) static unsigned char out[4096];

static void load(const char *name, void *data, size_t capacity)
{
	FILE *f = fopen(name, "rb");
	size_t n;

	assert(f);
	n = fread(data, 1, capacity, f);
	assert(feof(f) && n < capacity && !fdt_check_full(data, n));
	fclose(f);
}

static int convert(unsigned long start, unsigned long end)
{
	return diag_build_tree(fixture, fdt_totalsize(fixture), start, end,
			       pearl, virt, out, sizeof(out));
}

static void stock(unsigned int id)
{
	fdt32_t memory[] = {
		0, cpu_to_fdt32(0x80000000), 0, cpu_to_fdt32(0xc0000000),
		cpu_to_fdt32(1), cpu_to_fdt32(0x40000000), 0, cpu_to_fdt32(0xbcc00000)
	};
	fdt32_t board[] = { cpu_to_fdt32(id), 0 };
	static const char compatible[] = "qcom,sdmmagpiep-idp\0qcom,sdmmagpiep\0qcom,idp";

	assert(!fdt_open_into(original, fixture, sizeof(fixture)));
	/* UFDT alone does not supply the firmware's root identity and RAM. */
	assert(!fdt_setprop(fixture, 0, "qcom,board-id", board, sizeof(board)));
	assert(!fdt_setprop(fixture, 0, "compatible", compatible, sizeof(compatible)));
	assert(!fdt_setprop(fixture, fdt_path_offset(fixture, "/memory"),
			    "reg", memory, sizeof(memory)));
	assert(!fdt_setprop_string(fixture, fdt_path_offset(fixture, "/chosen"),
				   "bootargs", "root=/dev/test init=/untrusted"));
	assert(!fdt_setprop_u64(fixture, fdt_path_offset(fixture, "/chosen"),
				"linux,initrd-start", 0x85644000));
	assert(!fdt_add_mem_rsv(fixture, 0x84f00000, 0x10000));
}

static void check_caches(const void *dt, int last)
{
	int node = fdt_path_offset(dt, "/cpus/cpu@0");
	int len;
	const fdt32_t *next;

	assert(node >= 0);
	for (int level = 2; level <= last; level++) {
		next = fdt_getprop(dt, node, "next-level-cache", &len);
		assert(next && len == sizeof(*next));
		node = fdt_node_offset_by_phandle(dt, fdt32_to_cpu(*next));
		assert(node >= 0 && !fdt_node_check_compatible(dt, node, "cache"));
		assert(fdt_getprop(dt, node, "cache-unified", &len) && !len);
		next = fdt_getprop(dt, node, "cache-level", &len);
		assert(next && len == sizeof(*next) && fdt32_to_cpu(*next) == (unsigned int)level);
	}
	assert(!fdt_getprop(dt, node, "next-level-cache", &len));
	assert(len == -FDT_ERR_NOTFOUND);
}

int main(int argc, char **argv)
{
	uint64_t addr, size;
	static const char * const paths[] = {
		"/", "/memory", "/cpus/cpu@0", "/psci", "/soc/timer",
		"/soc/interrupt-controller@17a00000",
		"/reserved-memory/pstore_reserve_mem_region@fff00000"
	};
	static const char * const props[] = {
		"qcom,msm-id", "reg", "reg", "method", "interrupts", "reg", "reg"
	};
	fdt32_t conflict[] = {0, cpu_to_fdt32(0x84000000), 0, cpu_to_fdt32(0x1000)};
	int node;

	assert(argc == 5);
	load(argv[1], original, sizeof(original));
	load(argv[2], pearl, sizeof(pearl));
	load(argv[3], virt, sizeof(virt));
	assert(!fdt_open_into(original, fixture, sizeof(fixture)));
	assert(convert(0x80080000, 0x81000000) < 0);
	stock(34);
	assert(!convert(0x80200000, 0x81000000));
	check_caches(out, 3);
	assert(!fdt_check_full(out, fdt_totalsize(out)));
	assert(!fdt_node_check_compatible(out, 0, "lenovo,tb-j706f-ramdiag"));
	assert(!fdt_get_mem_rsv(out, fdt_num_mem_rsv(out) - 1, &addr, &size));
	assert(addr == 0x84f00000 && size == 0x10000);
	assert(fdt_path_offset(out, "/soc") < 0);
	assert(fdt_path_offset(out, "/firmware") < 0);
	assert(fdt_path_offset(out, "/reserved-memory/ramoops@fff40000") > 0);
	node = fdt_path_offset(out, "/chosen");
	assert(node > 0 && fdt_first_property_offset(out, node) == -FDT_ERR_NOTFOUND);
	assert(!convert(0x80000000, 0x81000000));
	assert(convert(0x80080000, 0x85700000) < 0);
	assert(convert(0x40080000, 0x41000000) < 0);
	node = fdt_add_subnode(fixture, fdt_path_offset(fixture, "/reserved-memory"),
			       "conflict@84000000");
	assert(node > 0);
	assert(!fdt_setprop(fixture, node, "reg", conflict, sizeof(conflict)));
	assert(convert(0x80080000, 0x81000000) < 0);
	stock(35);
	assert(convert(0x80080000, 0x81000000) < 0);
	for (unsigned int i = 0; i < ARRAY_SIZE(paths); i++) {
		stock(34);
		assert(!fdt_delprop(fixture, fdt_path_offset(fixture, paths[i]), props[i]));
		assert(convert(0x80080000, 0x81000000) < 0);
	}

	load(argv[4], fixture, sizeof(fixture));
	assert(!convert(0x40200000, 0x41000000));
	check_caches(out, 2);
	assert(!fdt_node_check_compatible(out, 0, "linux,dummy-virt"));
	assert(fdt_path_offset(out, "/pl011@9000000") > 0);
	assert(convert(0x80080000, 0x81000000) < 0);
	puts("PASS ROW and virt handoff, reserve map, blocked storage and incorrect identities");
	return 0;
}
