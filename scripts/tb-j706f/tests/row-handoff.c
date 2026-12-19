// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the same memory and property checks used before Linux scans the FDT. */
#include <assert.h>
#include <stdio.h>
#include <libfdt.h>
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#include "j706f-row-fdt.h"

#define LOAD_ADDR	0x80200000ULL
#define LOAD_END	0x83200000ULL
#define DT_ADDR		0x85400000ULL
#define RD_START	0x85644000ULL
#define RD_END		0x856fe44fULL

_Alignas(8) static unsigned char source[ROW_MAX_INPUT], input[ROW_MAX_INPUT];
_Alignas(8) static unsigned char board[ROW_TREE_SIZE], native[ROW_TREE_SIZE];
_Alignas(8) static unsigned char output[ROW_TREE_SIZE];
static unsigned int rejected;
#define PANEL "msm_drm.dsi_display0=dsi_rm69380_edo_amoled_cmd_display:"
static const char args[] = "androidboot.hardware=qcom " PANEL " androidboot.slot_suffix=_a";

static void load(const char *path, unsigned char *dst, size_t size)
{
	FILE *file = fopen(path, "rb");
	size_t count;

	assert(file);
	count = fread(dst, 1, size, file);
	assert(feof(file) && count < size);
	assert(!fdt_check_full(dst, count) && fdt_totalsize(dst) == count);
	fclose(file);
}

static int node(const void *dt, const char *path)
{
	int found = fdt_path_offset(dt, path);

	assert(found >= 0);
	return found;
}

static void restore(void)
{
	const fdt32_t banks[] = {
		0, cpu_to_fdt32(0x80000000), 0, cpu_to_fdt32(0xc0000000),
		cpu_to_fdt32(1), cpu_to_fdt32(0x40000000), 0, cpu_to_fdt32(0xbcc00000),
	};
	static const char names[] = "qcom,sdmmagpiep-idp\0qcom,sdmmagpiep\0qcom,idp";
	const fdt32_t id[] = { cpu_to_fdt32(34), 0 };
	const unsigned char seed[512] = { 1, 2, 3 };
	int chosen;

	assert(!fdt_open_into(board, native, sizeof(native)));
	assert(!fdt_open_into(source, input, sizeof(input)));
	assert(!fdt_setprop(input, 0, "compatible", names, sizeof(names)));
	assert(!fdt_setprop(input, 0, "qcom,board-id", id, sizeof(id)));
	assert(!fdt_setprop(input, node(input, "/memory"), "reg", banks, sizeof(banks)));
	chosen = node(input, "/chosen");
	assert(!fdt_setprop(input, chosen, "bootargs", args, sizeof(args)));
	assert(!fdt_setprop_u64(input, chosen, "linux,initrd-start", RD_START));
	assert(!fdt_setprop_u64(input, chosen, "linux,initrd-end", RD_END));
	assert(!fdt_setprop_u64(input, chosen, "kaslr-seed", 0x12345678));
	assert(!fdt_setprop(input, chosen, "rng-seed", seed, sizeof(seed)));
	assert(!fdt_setprop_string(input, chosen, "unknown-property", "do not copy"));
	assert(!fdt_setprop_string(input, 0, "serial-number", "test-fixture"));
	assert(!fdt_add_mem_rsv(input, 0x84800000, 0x4000));
}

static int convert(uint64_t dt, uint64_t start, uint64_t end, int capacity)
{
	assert(!fdt_pack(input) && !fdt_pack(native));
	return row_handoff_tree(input, fdt_totalsize(input), dt, start, end, native,
				fdt_totalsize(native), output, capacity);
}

static void reject(void)
{
	assert(convert(DT_ADDR, LOAD_ADDR, LOAD_END, sizeof(output)) < 0);
	rejected++;
}

static void compare_prop(const char *path, const char *property)
{
	const void *a, *b;
	int na, nb;

	a = fdt_getprop(input, node(input, path), property, &na);
	b = fdt_getprop(output, node(output, path), property, &nb);
	assert(a && b && na == nb && !memcmp(a, b, na));
}

static void valid(void)
{
	char same_size[966];
	uint64_t addr, size;
	int chosen, len;

	restore();
	assert(!convert(DT_ADDR, LOAD_ADDR, LOAD_END, sizeof(output)));
	assert(!fdt_check_full(output, fdt_totalsize(output)));
	assert(!row_passthrough(input));
	assert(row_passthrough(output));
	assert(fdt_totalsize(output) <= fdt_totalsize(input));
	assert(!fdt_node_check_compatible(output, 0, "lenovo,tb-j706f"));
	assert(!fdt_getprop(output, 0, "serial-number", &len) && len == -FDT_ERR_NOTFOUND);
	assert(fdt_path_offset(output, "/firmware/android/fstab") < 0);
	assert(fdt_path_offset(output, "/soc/i2c@0xa84000") < 0);
	assert(node(output, "/soc@0/geniqup@ac0000/i2c@a84000/touchscreen@5d") > 0);
	assert(node(output, "/soc@0/ufshc@1d84000") > 0);
	compare_prop("/memory", "reg");
	compare_prop("/chosen", "bootargs");
	compare_prop("/chosen", "linux,initrd-start");
	compare_prop("/chosen", "linux,initrd-end");
	compare_prop("/chosen", "rng-seed");
	compare_prop("/chosen", "kaslr-seed");
	chosen = node(output, "/chosen");
	assert(!fdt_getprop(output, chosen, "unknown-property", &len));
	assert(fdt_num_mem_rsv(output) == 1);
	assert(!fdt_get_mem_rsv(output, 0, &addr, &size));
	assert(addr == 0x84800000 && size == 0x4000);
	restore();
	chosen = node(input, "/chosen");
	assert(!fdt_delprop(input, chosen, "rng-seed"));
	assert(!fdt_delprop(input, chosen, "kaslr-seed"));
	assert(!convert(DT_ADDR, LOAD_ADDR, LOAD_END, sizeof(output)));

	/* Recreate the observed ROW lengths without device identifiers or real seeds. */
	restore();
	memset(same_size, ' ', sizeof(same_size));
	memcpy(same_size + sizeof(same_size) - sizeof(PANEL), PANEL, sizeof(PANEL));
	assert(!fdt_setprop(input, node(input, "/chosen"), "bootargs",
			    same_size, sizeof(same_size)));
	assert(!fdt_del_mem_rsv(input, 0));
	assert(!convert(DT_ADDR, LOAD_ADDR, LOAD_END, sizeof(output)));
	assert(!fdt_num_mem_rsv(output));
	compare_prop("/chosen", "bootargs");
	compare_prop("/chosen", "rng-seed");
	compare_prop("/chosen", "kaslr-seed");
}

static void bad_layouts(void)
{
	static const uint64_t bad[][3] = {
		{ DT_ADDR, LOAD_ADDR + 4096, LOAD_END },
		{ DT_ADDR, LOAD_END, LOAD_ADDR },
		{ DT_ADDR, LOAD_ADDR, ROW_KERNEL_END + 1 },
		{ DT_ADDR, 0x7fe00000, LOAD_END },
		{ DT_ADDR + 1, LOAD_ADDR, LOAD_END },
		{ LOAD_ADDR, LOAD_ADDR, LOAD_END },
		{ RD_START, LOAD_ADDR, LOAD_END },
		{ ~7ULL, LOAD_ADDR, LOAD_END },
	};
	static const uint64_t rd[][2] = {
		{ 0x84000000, RD_END }, { RD_START + 1, RD_END },
		{ DT_ADDR, RD_END }, { RD_START, RD_START },
		{ RD_START, ROW_BOOT_END + 1 }, { RD_START, ~0ULL },
	};
	int chosen;

	restore();
	for (unsigned int i = 0; i < ARRAY_SIZE(bad); i++) {
		assert(convert(bad[i][0], bad[i][1], bad[i][2], sizeof(output)) < 0);
		rejected++;
	}
	assert(convert(DT_ADDR, LOAD_ADDR, LOAD_END, 256) < 0);
	rejected++;
	for (unsigned int i = 0; i < ARRAY_SIZE(rd); i++) {
		restore();
		chosen = node(input, "/chosen");
		assert(!fdt_setprop_u64(input, chosen, "linux,initrd-start", rd[i][0]));
		assert(!fdt_setprop_u64(input, chosen, "linux,initrd-end", rd[i][1]));
		reject();
	}
}

static void bad_props(void)
{
	static const char * const bad[][2] = {
		{ "/", "qcom,board-id" }, { "/", "qcom,msm-id" },
		{ "/memory", "reg" }, { "/psci", "method" },
		{ "/chosen", "bootargs" }, { "/chosen", "linux,initrd-start" },
		{ "/chosen", "linux,initrd-end" }, { "/cpus/cpu@700", "reg" },
		{ "/soc/i2c@0xa8c000/bq27541@55", "compatible" },
		{ "/soc/i2c@0xa84000/goodix-gt738x@5d", "compatible" },
		{ "/soc/ssphy@88e8000", "compatible" },
		{ "/soc/qusb@88e2000", "compatible" },
		{ "/soc/qcom,dsi-display@24", "label" },
		{ "/reserved-memory/linux,cma", "reusable" },
	};
	static const char long_args[ROW_MAX_ARGS + 1] = {};
	static const char seed[513] = {};

	for (unsigned int i = 0; i < ARRAY_SIZE(bad); i++) {
		restore();
		assert(!fdt_delprop(input, node(input, bad[i][0]), bad[i][1]));
		reject();
	}
	restore();
	assert(!fdt_setprop(input, node(input, "/chosen"), "bootargs",
			    long_args, sizeof(long_args)));
	reject();
	restore();
	assert(!fdt_setprop(input, node(input, "/chosen"), "bootargs", "a\0b", 4));
	reject();
	restore();
	assert(!fdt_setprop(input, node(input, "/chosen"), "rng-seed", seed, sizeof(seed)));
	reject();
	restore();
	assert(!fdt_setprop_u32(input, node(input, "/chosen"), "kaslr-seed", 0));
	reject();
}

static void panel_selection(void)
{
	static const char * const bad[] = {
		"", "androidboot.hardware=qcom", "copy=" PANEL, PANEL "wrong",
		"msm_drm.dsi_display0=dsi_rm692e6_edo_amoled_cmd_display:",
		"msm_drm.dsi_display0=dsi_rm69380_edo_amoled_video_display:",
		"msm_drm.dsi_display1=dsi_rm69380_edo_amoled_cmd_display:",
		PANEL " " PANEL, PANEL " msm_drm.dsi_display0=other",
		"msm_drm.dsi_display0=other " PANEL, "quiet -- " PANEL,
	};
	static const char spaced[] = "  \t" PANEL "   \t";

	assert(row_panel_selected(PANEL, sizeof(PANEL) - 1));
	assert(row_panel_selected(spaced, sizeof(spaced) - 1));
	for (unsigned int i = 0; i < ARRAY_SIZE(bad); i++) {
		restore();
		assert(!fdt_setprop_string(input, node(input, "/chosen"), "bootargs", bad[i]));
		reject();
	}
}

static void bad_reservations(void)
{
	const char *path = "/reserved-memory";
	int at;

	fdt_for_each_subnode(at, board, node(board, path)) {
		const char *name = fdt_get_name(board, at, NULL);
		int target;

		restore();
		target = fdt_subnode_offset(native, node(native, path), name);
		assert(!fdt_delprop(native, target,
				    strcmp(name, "video-iova") ? "no-map" : "iommu-addresses"));
		reject();
	}
	restore();
	at = node(native, "/reserved-memory/video-iova");
	assert(!fdt_setprop_empty(native, at, "no-map"));
	reject();
	restore();
	at = node(native, "/reserved-memory/video-iova");
	assert(!fdt_setprop_u32(native, at, "size", 4096));
	reject();
	restore();
	at = node(native, "/reserved-memory/video-iova");
	assert(!fdt_del_node(native, at));
	reject();
	restore();
	at = node(native, "/soc@0/video-codec@aa00000");
	assert(!fdt_setprop_u32(native, at, "memory-region", 1));
	reject();
	for (int i = 0; i < 10; i++) {
		int len;
		fdt32_t *data;

		restore();
		at = node(native, "/reserved-memory/video-iova");
		data = fdt_getprop_w(native, at, "iommu-addresses", &len);
		assert(data && len == 40);
		data[i] ^= cpu_to_fdt32(1);
		reject();
	}
	fdt_for_each_subnode(at, source, node(source, path)) {
		int target;

		if (!fdt_getprop(source, at, "reg", NULL))
			continue;
		restore();
		target = fdt_subnode_offset(input, node(input, path),
					    fdt_get_name(source, at, NULL));
		assert(!fdt_del_node(input, target));
		reject();
	}
	restore();
	assert(!fdt_add_mem_rsv(input, LOAD_ADDR, 0x1000));
	reject();
	restore();
	assert(!fdt_add_mem_rsv(input, RD_START, 0x1000));
	reject();
	restore();
	assert(!fdt_add_mem_rsv(input, ~0xfffULL, 0x4000));
	reject();
	restore();
	for (int i = 0; i < 64; i++)
		assert(!fdt_add_mem_rsv(input, 0x84000000 + i * 4096, 4096));
	reject();
}

int main(int argc, char **argv)
{
	assert(argc == 3);
	load(argv[1], source, sizeof(source));
	load(argv[2], board, sizeof(board));
	valid();
	bad_layouts();
	bad_props();
	panel_selection();
	bad_reservations();
	printf("PASS ROW firmware handoff, three valid fixtures and %u rejected inputs\n", rejected);
	return 0;
}
