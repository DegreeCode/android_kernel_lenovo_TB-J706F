// SPDX-License-Identifier: GPL-2.0-only
/* Native fixture tests for the same handoff code compiled into the image. */
#include <assert.h>
#include <stdio.h>
#include <libfdt.h>
#include "j706f-handoff.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

_Alignas(8) static unsigned char original[2097152];
_Alignas(8) static unsigned char fixture[2097152];
_Alignas(8) static unsigned char pearl[DIAG_TREE_SIZE];
_Alignas(8) static unsigned char virt[DIAG_TREE_SIZE];
_Alignas(8) static unsigned char out[DIAG_TREE_SIZE];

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

#ifdef CONFIG_TB_J706F_TOUCH_RAM
#define ROW_TEST_GPIO "/soc/qcom,spmi@c440000/qcom,pm6150l@4/pinctrl@c000"

static void reject_touch_property(const char *path, const char *key)
{
	unsigned char *p;
	int node, len;

	stock(34);
	node = fdt_path_offset(fixture, path);
	p = fdt_getprop_w(fixture, node, key, &len);
	assert(p && len >= 0);
	if (!len) {
		assert(!fdt_setprop_u32(fixture, node, key, 1));
		assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
	}
	/* Change each cell, including the last byte of each string list. */
	for (int i = len - 1; i >= 0; i -= 4) {
		p[i] ^= 1;
		assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
		p[i] ^= 1;
	}
	assert(!fdt_delprop(fixture, node, key));
	assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
}

static void check_touch_handoff(void)
{
	const char *se = "/soc/i2c@0xa84000";
	const char *gt = "/soc/i2c@0xa84000/goodix-gt738x@5d";
	const char *tlmm = "/soc/pinctrl@3400000";
	const char *gpio = ROW_TEST_GPIO;
	const char *gate = ROW_TEST_GPIO "/tp_avdden/gpio7_avdden_out_default";
	const char *supply = "/soc/rpmh-regulator-ldoc7/regulator-pm6150l-l7";
	const char *mic = "/soc/i2c@0x884000/ac108@35";
	const char * const se_keys[] = {
		"compatible", "reg", "#address-cells", "#size-cells", "interrupts",
		"qcom,wrapper-core", "clock-names", "clocks", "pinctrl-0", "qcom,i2c-touch-active",
	};
	const char * const gt_keys[] = {
		"compatible", "reg", "goodix,reset-gpio", "goodix,irq-gpio", "goodix,irq-flags",
		"goodix,avdd-en-gpio", "goodix,avdd-name", "avdd-supply", "pinctrl-0",
		"goodix,panel-max-x", "goodix,panel-max-y",
	};
	const char * const rail_keys[] = {
		"regulator-name", "regulator-min-microvolt", "regulator-max-microvolt",
		"qcom,init-voltage", "phandle",
	};
	const char * const active[] = {
		se, gt, tlmm, gpio, gate, supply, mic, "/soc/qcom,gcc@100000",
		"/soc/qcom,qupv3_1_geni_se@0xac0000", "/soc/rpmh-regulator-ldoc7",
	};
	const char * const alternatives[] = {
		"/soc/i2c@0xa84000/st_fts@49", "/soc/i2c@0xa84000/synaptics_dsx@20",
	};
	const char * const overrides[] = { "qcom,clk-cfg", "qcom,clk-freq-out" };
	int node;

	/* Both enabled spellings and the stock omitted Goodix status are valid. */
	for (unsigned int i = 0; i < 2; i++) {
		stock(34);
		node = fdt_path_offset(fixture, gt);
		assert(!fdt_setprop_string(fixture, node, "status", i ? "ok" : "okay"));
		assert(!convert(0x80200000, 0x81000000));
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(active); i++) {
		stock(34);
		node = fdt_path_offset(fixture, active[i]);
		assert(!fdt_setprop_string(fixture, node, "status", "disabled"));
		assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(alternatives); i++) {
		reject_touch_property(alternatives[i], "status");
		stock(34);
		node = fdt_path_offset(fixture, alternatives[i]);
		assert(!fdt_setprop_string(fixture, node, "status", "okay"));
		assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
	}
	stock(34);
	node = fdt_add_subnode(fixture, fdt_path_offset(fixture, se), "second@5d");
	assert(node > 0 && !fdt_setprop_u32(fixture, node, "reg", 0x5d));
	assert(!fdt_setprop_string(fixture, node, "compatible", "goodix,gt738x"));
	assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
	stock(34);
	node = fdt_path_offset(fixture, gt);
	assert(!fdt_setprop_u32(fixture, node, "phandle",
				fdt_get_phandle(fixture, fdt_path_offset(fixture, tlmm))));
	assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
	for (unsigned int i = 0; i < ARRAY_SIZE(overrides); i++) {
		stock(34);
		node = fdt_path_offset(fixture, se);
		assert(!fdt_setprop_u32(fixture, node, overrides[i], 400000));
		assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(se_keys); i++)
		reject_touch_property(se, se_keys[i]);
	for (unsigned int i = 0; i < ARRAY_SIZE(gt_keys); i++)
		reject_touch_property(gt, gt_keys[i]);
	for (unsigned int i = 0; i < ARRAY_SIZE(rail_keys); i++)
		reject_touch_property(supply, rail_keys[i]);
	reject_touch_property("/soc/qcom,gcc@100000", "phandle");
	reject_touch_property("/soc/qcom,qupv3_1_geni_se@0xac0000", "reg");
	reject_touch_property(tlmm, "reg");
	reject_touch_property(gpio, "reg");
	reject_touch_property(gate, "pins");
	reject_touch_property(gate, "function");
	reject_touch_property(gate, "power-source");
	reject_touch_property(gate, "input-disable");
	reject_touch_property("/soc/pinctrl@3400000/qupv3_se7_i2c_pins/qupv3_se7_i2c_active/mux",
			      "function");
	reject_touch_property("/soc/pinctrl@3400000/pmx_ts_active/ts_active/mux", "pins");
	reject_touch_property("/soc/rpmh-regulator-ldoc7", "qcom,resource-name");
	reject_touch_property(mic, "ac108_avcc_vccio_3v3-supply");
	puts("PASS ROW Goodix selection, SE7 clocks, pin routing and shared L7C checks");
}
#undef ROW_TEST_GPIO
#endif

#ifdef CONFIG_TB_J706F_SPLASH_RAM
static void check_splash_windows(const void *dt)
{
	static const struct {
		const char *name;
		unsigned int addr, size;
	} windows[] = {
		{ "mdss", 0xae00000, 0x1000 }, { "gdsc", 0xaf03000, 0x1000 },
		{ "branches", 0xaf02000, 0x1000 }, { "dsi0", 0xae94000, 0x400 },
		{ "dsi1", 0xae96000, 0x400 }, { "ctl", 0xae02000, 0x1000 },
#ifdef CONFIG_TB_J706F_KMS_RAM
		{ "lm0", 0xae45000, 0x320 }, { "lm1", 0xae46000, 0x320 },
		{ "intf1", 0xae6b800, 0x2b8 }, { "intf2", 0xae6c000, 0x2b8 },
		{ "pp0", 0xae71000, 0xd4 }, { "pp1", 0xae71800, 0xd4 },
		{ "llcc-bwmon", 0x90cd000, 0x1000 },
		{ "vig0", 0xae05000, 0x1f0 }, { "vig1", 0xae07000, 0x1f0 },
		{ "dma0", 0xae25000, 0x1f0 }, { "dma1", 0xae27000, 0x1f0 },
		{ "qseed0", 0xae05a00, 0xa0 }, { "qseed1", 0xae07a00, 0xa0 },
		{ "ds-top", 0xae61000, 0x1c },
#endif
	};
	const char *path = "/soc@0/display-subsystem@ae00000";
	int node = fdt_path_offset(dt, path);
	unsigned int regs[ARRAY_SIZE(windows) * 4] = {};

	assert(fdt_stringlist_count(dt, node, "reg-names") == ARRAY_SIZE(windows));
	for (unsigned int i = 0; i < ARRAY_SIZE(windows); i++) {
		assert(fdt_stringlist_search(dt, node, "reg-names", windows[i].name) == i);
		regs[4 * i + 1] = windows[i].addr;
		regs[4 * i + 3] = windows[i].size;
	}
	assert(diag_cells(dt, path, "reg", regs, ARRAY_SIZE(regs)));
}
#endif

#ifdef CONFIG_TB_J706F_KMS_RAM
static void reject_kms_property(const char *path, const char *key)
{
	int node, len;
	unsigned char *p;

	stock(34);
	node = fdt_path_offset(fixture, path);
	p = fdt_getprop_w(fixture, node, key, &len);
	assert(p && len >= 0);
	if (!len) {
		assert(!fdt_setprop_u32(fixture, node, key, 0));
		assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
	}
	/* Exercise same-length changes, including each string terminator. */
	for (int i = 0; i < len; i++) {
		p[i] ^= 1;
		assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
		p[i] ^= 1;
	}
	assert(!fdt_delprop(fixture, node, key));
	assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
}

static void check_kms_sources(const char *mdp)
{
	const char *vig = "/soc/qcom,mdss_mdp@ae00000/qcom,sde-sspp-vig-blocks";
	const char * const source_keys[] = {
		"qcom,sde-sspp-type", "qcom,sde-sspp-off", "qcom,sde-sspp-src-size",
		"qcom,sde-sspp-xin-id", "qcom,sde-sspp-linewidth", "qcom,sde-mixer-linewidth",
		"qcom,sde-has-src-split", "qcom,sde-qseed-type", "qcom,sde-sspp-qseed-off",
		"qcom,sde-has-dest-scaler", "qcom,sde-dest-scaler-top-off",
		"qcom,sde-dest-scaler-top-size",
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(source_keys); i++)
		reject_kms_property(mdp, source_keys[i]);
	reject_kms_property(vig, "qcom,sde-vig-qseed-off");
	reject_kms_property(vig, "qcom,sde-vig-qseed-size");
	puts("PASS missing and altered ROW SSPP, QSEED and destination scaler properties rejected");
}

static void check_kms_reservations(void)
{
	static const char * const regions[] = {
		"/reserved-memory/cont_splash_region@9c000000",
		"/reserved-memory/dfps_data_region@9d700000",
		"/reserved-memory/disp_rdump_region@9c000000",
	};
	static const unsigned int overlaps[] = {
		0x9bfff000, 0x9c000000, 0x9d6ff000, 0x9d700000, 0x9d7ff000,
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(regions); i++) {
		int node;

		reject_kms_property(regions[i], "reg");
		stock(34);
		node = fdt_path_offset(fixture, regions[i]);
		assert(!fdt_setprop_empty(fixture, node, "reusable"));
		assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
		assert(!fdt_delprop(fixture, node, "reusable"));
		assert(!fdt_setprop_string(fixture, node, "status", "disabled"));
		assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(overlaps); i++) {
		fdt32_t reg[] = { 0, cpu_to_fdt32(overlaps[i]), 0, cpu_to_fdt32(0x2000) };
		int node;

		stock(34);
		node = fdt_add_subnode(fixture, fdt_path_offset(fixture, "/reserved-memory"),
				       "display-conflict");
		assert(node > 0 && !fdt_setprop(fixture, node, "reg", reg, sizeof(reg)));
		assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADVALUE);
		stock(34);
		assert(!fdt_add_mem_rsv(fixture, overlaps[i], 0x2000));
		assert(convert(0x80200000, 0x81000000) == -FDT_ERR_BADLAYOUT);
	}
	stock(34);
	assert(!fdt_add_mem_rsv(fixture, 0x9bfff000, 0x1000));
	assert(!fdt_add_mem_rsv(fixture, 0x9d800000, 0x1000));
	assert(!convert(0x80200000, 0x81000000));
	puts("PASS exact ROW splash, DFPS and dump alias, conflicting reservations rejected");
}
#endif

static int check_caches(const void *dt, int node, int last)
{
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
	return node;
}

static void check_topology(const void *dt, bool row)
{
	int node, shared = -1;
	unsigned int seen = 0;
#if defined(CONFIG_TB_J706F_RAM_SMP) || defined(CONFIG_TB_J706F_ROW_HANDOFF)
	const unsigned int count = 8;
#else
	const unsigned int count = 1;
#endif

	assert(diag_cpu_map(dt, row));
	fdt_for_each_subnode(node, dt, fdt_path_offset(dt, "/cpus")) {
		char path[32];
		int last;

		if (strncmp(fdt_get_name(dt, node, NULL), "cpu@", 4))
			continue;
		snprintf(path, sizeof(path), "/cpus/cpu@%x", row ? seen << 8 : seen);
		assert(node == fdt_path_offset(dt, path));
		last = check_caches(dt, node, row ? 3 : 2);
		if (shared < 0)
			shared = last;
		assert(last == shared);
		seen++;
	}
	assert(node == -FDT_ERR_NOTFOUND && seen == count);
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
	check_topology(out, true);
	assert(!fdt_check_full(out, fdt_totalsize(out)));
#ifdef CONFIG_TB_J706F_POWER_RAM
#ifdef CONFIG_TB_J706F_PINS_RAM
#ifdef CONFIG_TB_J706F_ICC_RAM
#ifdef CONFIG_TB_J706F_HANDOFF_RAM
#ifdef CONFIG_TB_J706F_SPLASH_RAM
#ifdef CONFIG_TB_J706F_KMS_RAM
	assert(!fdt_node_check_compatible(out, 0, "lenovo,tb-j706f-kms"));
#else
	assert(!fdt_node_check_compatible(out, 0, "lenovo,tb-j706f-splash"));
#endif
	check_splash_windows(out);
	assert(fdt_path_offset(out, "/reserved-memory/framebuffer@9c000000") > 0);
	assert(fdt_path_offset(out, "/reserved-memory/dfps@9d700000") > 0);
#elif defined(CONFIG_TB_J706F_MDP_RAM)
	assert(!fdt_node_check_compatible(out, 0, "lenovo,tb-j706f-mdp"));
#else
	assert(!fdt_node_check_compatible(out, 0, "lenovo,tb-j706f-handoff"));
#endif
	assert(diag_cells(out, "/soc@0/smmu-handoff@15000000", "reg",
			  (unsigned int[]){ 0, 0x15000000, 0, 0x1000 }, 4));
	node = fdt_path_offset(out, "/soc@0/smmu-handoff@15000000");
	assert(node > 0 && fdt_getprop(out, node, "qcom,skip-init", NULL));
#ifdef CONFIG_TB_J706F_MDP_RAM
	assert(diag_cells(out, "/soc@0/display-subsystem@ae00000", "iommus",
			  (unsigned int[]){ fdt_get_phandle(out, node), 0x800, 0x440 }, 3));
#else
	assert(!fdt_getprop(out, node, "#iommu-cells", NULL));
#endif
	assert(fdt_path_offset(out, "/soc@0/smmu-monitor@15000000") < 0);
#elif defined(CONFIG_TB_J706F_SMMU_RAM)
	assert(!fdt_node_check_compatible(out, 0, "lenovo,tb-j706f-smmu"));
	assert(diag_cells(out, "/soc@0/smmu-monitor@15000000", "reg",
			  (unsigned int[]){ 0, 0x15000000, 0, 0x1000 }, 4));
	assert(fdt_path_offset(out, "/soc@0/iommu@15000000") < 0);
	assert(fdt_path_offset(out, "/soc@0/iommu@5040000") < 0);
#else
	assert(!fdt_node_check_compatible(out, 0, "lenovo,tb-j706f-icc"));
	assert(fdt_path_offset(out, "/soc@0/smmu-monitor@15000000") < 0);
#endif
	assert(fdt_path_offset(out, "/soc@0/rsc@18200000/bcm-voter") > 0);
	assert(fdt_path_offset(out, "/soc@0/interconnect@1620000/interconnect-0") > 0);
	assert(fdt_path_offset(out, "/soc@0/interconnect@18321000") < 0);
#else
#ifdef CONFIG_TB_J706F_TOUCH_RAM
#ifdef CONFIG_TB_J706F_TOUCH_INHERIT_RAM
	{
		static const char ids[] = "lenovo,tb-j706f-touch-inherit\0"
					  "lenovo,tb-j706f-touch-votes\0"
					  "lenovo,tb-j706f-touch-rpmh\0lenovo,tb-j706f-touch-bob";
		int size;
		const void *prop = fdt_getprop(out, 0, "compatible", &size);

		assert(prop && size == (int)sizeof(ids) && !memcmp(prop, ids, sizeof(ids)));
	}
#elif defined(CONFIG_TB_J706F_TOUCH_VOTES_RAM)
	{
		static const char ids[] = "lenovo,tb-j706f-touch-votes\0"
					  "lenovo,tb-j706f-touch-rpmh\0lenovo,tb-j706f-touch-bob";
		int size;
		const void *prop = fdt_getprop(out, 0, "compatible", &size);

		assert(prop && size == (int)sizeof(ids) && !memcmp(prop, ids, sizeof(ids)));
	}
#elif defined(CONFIG_TB_J706F_TOUCH_RPMH_RAM)
	{
		static const char ids[] = "lenovo,tb-j706f-touch-rpmh\0lenovo,tb-j706f-touch-bob";
		int size;
		const void *prop = fdt_getprop(out, 0, "compatible", &size);

		assert(prop && size == (int)sizeof(ids) && !memcmp(prop, ids, sizeof(ids)));
	}
#elif defined(CONFIG_TB_J706F_TOUCH_BOB_RAM)
	assert(diag_string(out, "/", "compatible", "lenovo,tb-j706f-touch-bob"));
#elif defined(CONFIG_TB_J706F_TOUCH_AO_RAM)
	assert(diag_string(out, "/", "compatible", "lenovo,tb-j706f-touch-ao"));
#elif defined(CONFIG_TB_J706F_TOUCH_SYNC_RAM)
	assert(diag_string(out, "/", "compatible", "lenovo,tb-j706f-touch-sync"));
#elif defined(CONFIG_TB_J706F_TOUCH_OWNER_RAM)
	assert(diag_string(out, "/", "compatible", "lenovo,tb-j706f-touch-owner"));
#elif defined(CONFIG_TB_J706F_TOUCH_BIAS_RAM)
	assert(diag_string(out, "/", "compatible", "lenovo,tb-j706f-touch-bias"));
#elif defined(CONFIG_TB_J706F_TOUCH_POWER_RAM)
	assert(diag_string(out, "/", "compatible", "lenovo,tb-j706f-touch-power"));
#else
	assert(diag_string(out, "/", "compatible", "lenovo,tb-j706f-touch-id"));
#endif
	assert(fdt_path_offset(out, "/soc@0/i2c@0xa84000") < 0);
	assert(fdt_path_offset(out, "/soc@0/geniqup@ac0000") < 0);
#else
	assert(!fdt_node_check_compatible(out, 0, "lenovo,tb-j706f-pins"));
#endif
	assert(fdt_path_offset(out, "/soc@0/interconnect@1620000") < 0);
#endif
	assert(fdt_path_offset(out, "/soc@0/pinctrl@3500000") > 0);
	assert(fdt_path_offset(out, "/soc@0/spmi@c440000/pmic@4/gpio@c000") > 0);
#else
	assert(!fdt_node_check_compatible(out, 0, "lenovo,tb-j706f-power"));
	assert(fdt_path_offset(out, "/soc@0/pinctrl@3500000") < 0);
	assert(fdt_path_offset(out, "/soc@0/spmi@c440000/pmic@4/gpio@c000") < 0);
#endif
	assert(fdt_path_offset(out, "/memory@a2000000") > 0);
	assert(fdt_path_offset(out, "/soc@0/clock-controller@100000") > 0);
	assert(fdt_path_offset(out, "/soc@0/rsc@18200000/power-controller") > 0);
	assert(fdt_path_offset(out, "/soc@0/spmi@c440000/pmic@4") > 0);
	assert(fdt_path_offset(out, "/soc@0/ufshc@1d84000") < 0);
#ifndef CONFIG_TB_J706F_MDP_RAM
	assert(fdt_path_offset(out, "/soc@0/display-subsystem@ae00000") < 0);
#endif
	assert(fdt_path_offset(out, "/soc@0/geniqup@ac0000") < 0);
#elif defined(CONFIG_TB_J706F_SCREEN_RAM)
	assert(!fdt_node_check_compatible(out, 0, "lenovo,tb-j706f"));
	assert(fdt_path_offset(out, "/memory@a2000000") > 0);
	assert(fdt_path_offset(out, "/memory@80000000") > 0);
	assert(diag_string(out, "/soc@0/ufshc@1d84000", "status", "disabled"));
	assert(diag_string(out, "/soc@0/mmc@8804000", "status", "disabled"));
	assert(diag_string(out, "/soc@0/usb@a6f8800", "status", "disabled"));
	assert(diag_string(out, "/soc@0/display-subsystem@ae00000", "status", "okay"));
	assert(diag_string(out, "/soc@0/geniqup@ac0000/i2c@a84000", "status", "okay"));
#elif defined(CONFIG_TB_J706F_ACK_RAM)
	assert(!fdt_node_check_compatible(out, 0, "lenovo,tb-j706f-ackram"));
	assert(fdt_path_offset(out, "/memory@a2000000") > 0);
	assert(fdt_path_offset(out, "/memory@80000000") > 0);
#else
	assert(!fdt_node_check_compatible(out, 0, "lenovo,tb-j706f-ramdiag"));
#endif
	assert(!fdt_get_mem_rsv(out, fdt_num_mem_rsv(out) - 1, &addr, &size));
	assert(addr == 0x84f00000 && size == 0x10000);
#ifndef CONFIG_TB_J706F_SCREEN_RAM
#ifndef CONFIG_TB_J706F_POWER_RAM
	assert(fdt_path_offset(out, "/soc") < 0);
#endif
	assert(fdt_path_offset(out, "/firmware") < 0);
#endif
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
#if defined(CONFIG_TB_J706F_SMMU_RAM) || defined(CONFIG_TB_J706F_HANDOFF_RAM)
	{
		const char *smmu = "/soc/apps-smmu@0x15000000";
		const char *mdp = "/soc/qcom,mdss_mdp@ae00000";
		const char *splash = "/reserved-memory/cont_splash_region@9c000000";
		const char * const keys[] = { "compatible", "reg", "qcom,skip-init",
					      "#iommu-cells", "phandle" };

		for (unsigned int i = 0; i < ARRAY_SIZE(keys); i++) {
			stock(34);
			node = fdt_path_offset(fixture, smmu);
			assert(!fdt_setprop_u32(fixture, node, keys[i], 0));
			assert(convert(0x80200000, 0x81000000) < 0);
		}
		stock(34);
		assert(!fdt_delprop(fixture, fdt_path_offset(fixture, smmu), "qcom,skip-init"));
		assert(convert(0x80200000, 0x81000000) < 0);
		stock(34);
		assert(!fdt_delprop(fixture, fdt_path_offset(fixture, mdp), "iommus"));
		assert(convert(0x80200000, 0x81000000) < 0);
		stock(34);
		assert(!fdt_delprop(fixture, fdt_path_offset(fixture, splash), "reg"));
		assert(convert(0x80200000, 0x81000000) < 0);
		puts("PASS ROW SMMU handoff and eight rejected inputs");
	}
#endif
#ifdef CONFIG_TB_J706F_SPLASH_RAM
	{
		const char * const resources[] = {
			"/soc/qcom,dispcc@af00000", "/soc/qcom,gdsc@0f03000",
			"/soc/qcom,mdss_dsi_ctrl0@ae94000", "/soc/qcom,mdss_dsi_ctrl1@ae96000",
			"/soc/qcom,mdss_mdp@ae00000", "/reserved-memory/dfps_data_region@9d700000",
		};

		for (unsigned int i = 0; i < ARRAY_SIZE(resources); i++) {
			stock(34);
			node = fdt_path_offset(fixture, resources[i]);
			assert(node > 0 && !fdt_delprop(fixture, node, "reg"));
			assert(convert(0x80200000, 0x81000000) < 0);
		}
		stock(34);
		node = fdt_path_offset(fixture, "/soc/qcom,mdss_mdp@ae00000");
		assert(!fdt_delprop(fixture, node, "qcom,sde-ctl-off"));
		assert(convert(0x80200000, 0x81000000) < 0);
		stock(34);
		node = fdt_path_offset(fixture, "/soc/qcom,dsi-display@24");
		assert(!fdt_setprop_string(fixture, node, "label", "unsupported"));
		assert(convert(0x80200000, 0x81000000) < 0);
		puts("PASS continuous splash handoff and eight rejected inputs");
	}
#endif
#ifdef CONFIG_TB_J706F_KMS_RAM
	{
		const char *mdp = "/soc/qcom,mdss_mdp@ae00000";
		const char *bwmon = "/soc/qcom,cpu-llcc-ddr-bwmon@90cd000";
		const char * const mixer_keys[] = {
			"qcom,sde-mixer-off", "qcom,sde-mixer-size", "qcom,sde-ctl-size",
			"qcom,sde-mixer-blend-op-off",
		};
		const char * const dpu_keys[] = {
			"qcom,sde-off", "qcom,sde-intf-off", "qcom,sde-intf-size",
			"qcom,sde-intf-type", "qcom,sde-pp-off", "qcom,sde-pp-size",
			"qcom,sde-pp-slave", "qcom,sde-pp-merge-3d-id",
		};
		const char * const bwmon_keys[] = {
			"compatible", "reg", "reg-names", "qcom,hw-timer-hz", "qcom,count-unit",
		};

		for (unsigned int i = 0; i < ARRAY_SIZE(mixer_keys); i++)
			reject_kms_property(mdp, mixer_keys[i]);
		puts("PASS four rejected mixer layouts");
		for (unsigned int i = 0; i < ARRAY_SIZE(dpu_keys); i++)
			reject_kms_property(mdp, dpu_keys[i]);
		for (unsigned int i = 0; i < ARRAY_SIZE(bwmon_keys); i++)
			reject_kms_property(bwmon, bwmon_keys[i]);
		puts("PASS missing and altered ROW INTF, PP and LLCC properties rejected");
		check_kms_sources(mdp);
		check_kms_reservations();
	}
#endif
#ifdef CONFIG_TB_J706F_TOUCH_RAM
	check_touch_handoff();
#endif
	stock(35);
	assert(convert(0x80080000, 0x81000000) < 0);
	for (unsigned int i = 0; i < ARRAY_SIZE(paths); i++) {
		stock(34);
		assert(!fdt_delprop(fixture, fdt_path_offset(fixture, paths[i]), props[i]));
		assert(convert(0x80080000, 0x81000000) < 0);
	}

#if defined(CONFIG_TB_J706F_RAM_SMP) || defined(CONFIG_TB_J706F_ROW_HANDOFF)
	for (unsigned int i = 1; i < 8; i++) {
		char path[32];

		snprintf(path, sizeof(path), "/cpus/cpu@%x", i << 8);
		stock(34);
		node = fdt_path_offset(fixture, path);
		assert(node > 0 && !fdt_setprop_u64(fixture, node, "reg", 0));
		assert(convert(0x80200000, 0x81000000) < 0);
		stock(34);
		node = fdt_path_offset(fixture, path);
		assert(!fdt_setprop_string(fixture, node, "status", "disabled"));
		assert(convert(0x80200000, 0x81000000) < 0);
		stock(34);
		node = fdt_path_offset(fixture, path);
		assert(!fdt_setprop_string(fixture, node, "enable-method", "spin-table"));
		assert(convert(0x80200000, 0x81000000) < 0);
	}
#endif
	load(argv[4], fixture, sizeof(fixture));
	assert(!convert(0x40200000, 0x41000000));
	check_topology(out, false);
	assert(!fdt_node_check_compatible(out, 0, "linux,dummy-virt"));
	assert(fdt_path_offset(out, "/pl011@9000000") > 0);
#if defined(CONFIG_TB_J706F_ROW_HANDOFF)
	assert(fdt_path_offset(out, "/memory@48000000") > 0);
#endif
	assert(convert(0x80080000, 0x81000000) < 0);
	puts("PASS ROW and virt handoff, reserve map, blocked storage and incorrect identities");
	return 0;
}
