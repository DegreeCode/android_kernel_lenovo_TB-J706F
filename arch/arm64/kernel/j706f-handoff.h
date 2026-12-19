/* SPDX-License-Identifier: GPL-2.0-only */
/* Shared with the offline DT handoff tests. Include libfdt first. */
#ifndef J706F_HANDOFF_H
#define J706F_HANDOFF_H

#ifdef CONFIG_TB_J706F_SCREEN_RAM
#define DIAG_TREE_SIZE (128 * 1024)
#elif defined(CONFIG_TB_J706F_SMMU_RAM) || defined(CONFIG_TB_J706F_HANDOFF_RAM)
#define DIAG_TREE_SIZE (16 * 1024)
#else
#define DIAG_TREE_SIZE 8192
#endif

static inline bool diag_string(const void *dt, const char *node,
			       const char *key, const char *want)
{
	int len;
	const char *s = fdt_getprop(dt, fdt_path_offset(dt, node), key, &len);

	return s && len == strlen(want) + 1 && !memcmp(s, want, len);
}

static inline bool diag_cells(const void *dt, const char *node, const char *key,
			      const unsigned int *expected, unsigned int n)
{
	int len;
	unsigned int i;
	const fdt32_t *p = fdt_getprop(dt, fdt_path_offset(dt, node), key, &len);

	if (!p || len != n * sizeof(*p))
		return false;
	for (i = 0; i < n; i++)
		if (fdt32_to_cpu(p[i]) != expected[i])
			return false;
	return true;
}

#define MATCH_CELLS(dt, path, prop, ...) \
	diag_cells(dt, path, prop, (const unsigned int[]){ __VA_ARGS__ }, \
		   sizeof((const unsigned int[]){ __VA_ARGS__ }) / sizeof(unsigned int))

#ifdef CONFIG_TB_J706F_KMS_RAM
/* Called after checking the range for overflow. Include the DFPS tail. */
static inline bool diag_display_overlap(uint64_t base, uint64_t size)
{
	return base < 0x9d800000 && base + size > 0x9c000000;
}
#endif

/* The ROW firmware must not claim any part of the working RAM window. */
static inline bool diag_reservations(const void *dt)
{
	int root = fdt_path_offset(dt, "/reserved-memory");
	int node;
#ifdef CONFIG_TB_J706F_KMS_RAM
	int pixels = fdt_path_offset(dt, "/reserved-memory/cont_splash_region@9c000000");
	int dump = fdt_path_offset(dt, "/reserved-memory/disp_rdump_region@9c000000");
	int dfps = fdt_path_offset(dt, "/reserved-memory/dfps_data_region@9d700000");
#endif

	if (root < 0 || !MATCH_CELLS(dt, "/reserved-memory", "#address-cells", 2) ||
	    !MATCH_CELLS(dt, "/reserved-memory", "#size-cells", 2))
		return false;
	fdt_for_each_subnode(node, dt, root) {
		int len;
		const fdt32_t *p = fdt_getprop(dt, node, "reg", &len);

		if (!p && len == -FDT_ERR_NOTFOUND)
			continue;
		if (!p || len <= 0 || len % 16)
			return false;
		for (; len; p += 4, len -= 16) {
			uint64_t base = ((uint64_t)fdt32_to_cpu(p[0]) << 32) |
					fdt32_to_cpu(p[1]);
			uint64_t size = ((uint64_t)fdt32_to_cpu(p[2]) << 32) |
					fdt32_to_cpu(p[3]);

			if (size > ~base || (base < 0x85000000 &&
					    base + size > 0x80000000))
				return false;
#ifdef CONFIG_TB_J706F_KMS_RAM
			/* The display dump aliases both exact regions checked below. */
			if (diag_display_overlap(base, size) &&
			    ((node != pixels && node != dump && node != dfps) ||
			     fdt_getprop(dt, node, "reusable", NULL) ||
			     fdt_getprop(dt, node, "status", NULL)))
				return false;
#endif
		}
	}
	return node == -FDT_ERR_NOTFOUND;
}

/* Never issue PSCI CPU_ON to unverified affinity IDs. */
static inline bool diag_cpu_map(const void *dt, bool row)
{
#if defined(CONFIG_TB_J706F_RAM_SMP) || defined(CONFIG_TB_J706F_ROW_HANDOFF)
	const char * const paths[] = {
		"/cpus/cpu@0", "/cpus/cpu@100", "/cpus/cpu@200", "/cpus/cpu@300",
		"/cpus/cpu@400", "/cpus/cpu@500", "/cpus/cpu@600", "/cpus/cpu@700"
	};
	const char * const virt_paths[] = {
		"/cpus/cpu@0", "/cpus/cpu@1", "/cpus/cpu@2", "/cpus/cpu@3",
		"/cpus/cpu@4", "/cpus/cpu@5", "/cpus/cpu@6", "/cpus/cpu@7"
	};
	unsigned int i;

	if (!MATCH_CELLS(dt, "/cpus", "#address-cells", row ? 2 : 1) ||
	    !MATCH_CELLS(dt, "/cpus", "#size-cells", 0))
		return false;
	for (i = 0; i < 8; i++) {
		const char *path = row ? paths[i] : virt_paths[i];
		int node = fdt_path_offset(dt, path);
		int len;

		if (node < 0 || !diag_string(dt, path, "device_type", "cpu") ||
		    !diag_string(dt, path, "enable-method", "psci"))
			return false;
		if (fdt_getprop(dt, node, "status", &len)) {
			if (!diag_string(dt, path, "status", "okay"))
				return false;
		} else if (len != -FDT_ERR_NOTFOUND) {
			return false;
		}
		if (row ? !MATCH_CELLS(dt, path, "reg", 0, i << 8) :
			  !MATCH_CELLS(dt, path, "reg", i))
			return false;
	}
#endif
	return true;
}

#ifdef CONFIG_TB_J706F_TOUCH_RAM
#define ROW_SE7		"/soc/i2c@0xa84000"
#define ROW_TLMM	"/soc/pinctrl@3400000"
#define ROW_SE7_PINS	ROW_TLMM "/qupv3_se7_i2c_pins/qupv3_se7_i2c_active"
#define ROW_TS_PINS	ROW_TLMM "/pmx_ts_active/ts_active"
#define ROW_SPMI	"/soc/qcom,spmi@c440000"
#define ROW_PMIC	ROW_SPMI "/qcom,pm6150l@4"
#define ROW_GPIO	ROW_PMIC "/pinctrl@c000"
#define ROW_GATE	ROW_GPIO "/tp_avdden/gpio7_avdden_out_default"
#define ROW_L7C		"/soc/rpmh-regulator-ldoc7"

static inline bool diag_touch_enabled(const void *dt, const char *path)
{
	int len, node = fdt_path_offset(dt, path);
	const char *s;

	if (node < 0)
		return false;
	s = fdt_getprop(dt, node, "status", &len);
	if (!s)
		return len == -FDT_ERR_NOTFOUND;
	return (len == 3 && !memcmp(s, "ok", 3)) || (len == 5 && !memcmp(s, "okay", 5));
}

static inline bool diag_touch_prop(const void *dt, const char *path, const char *key,
				   const char *expected, int size)
{
	int len;
	const char *p = fdt_getprop(dt, fdt_path_offset(dt, path), key, &len);

	if (!expected)
		return !p && len == -FDT_ERR_NOTFOUND;
	return p && len == size && !memcmp(p, expected, size);
}

#define TOUCH_STRINGS(path, key, value) diag_touch_prop(dt, path, key, value, sizeof(value))

static inline bool diag_touch_pins(const void *dt)
{
	return TOUCH_STRINGS(ROW_SE7_PINS "/mux", "pins", "gpio6\0gpio7") &&
		diag_string(dt, ROW_SE7_PINS "/mux", "function", "qup11") &&
		TOUCH_STRINGS(ROW_SE7_PINS "/config", "pins", "gpio6\0gpio7") &&
		MATCH_CELLS(dt, ROW_SE7_PINS "/config", "drive-strength", 2) &&
		diag_touch_prop(dt, ROW_SE7_PINS "/config", "bias-disable", "", 0) &&
		TOUCH_STRINGS(ROW_TS_PINS "/mux", "pins", "gpio8\0gpio9") &&
		diag_string(dt, ROW_TS_PINS "/mux", "function", "gpio") &&
		TOUCH_STRINGS(ROW_TS_PINS "/config", "pins", "gpio8\0gpio9") &&
		MATCH_CELLS(dt, ROW_TS_PINS "/config", "drive-strength", 8) &&
		diag_touch_prop(dt, ROW_TS_PINS "/config", "bias-pull-up", "", 0) &&
		diag_string(dt, ROW_GATE, "pins", "gpio7") &&
		diag_string(dt, ROW_GATE, "function", "normal") &&
		MATCH_CELLS(dt, ROW_GATE, "power-source", 1) &&
		diag_touch_prop(dt, ROW_GATE, "input-disable", "", 0);
}

/* ROW retains an obsolete parent selector. Only the Goodix child is active. */
static inline bool diag_touch_children(const void *dt)
{
	const char *st = ROW_SE7 "/st_fts@49";
	const char *syn = ROW_SE7 "/synaptics_dsx@20";
	int child, count = 0;

	fdt_for_each_subnode(child, dt, fdt_path_offset(dt, ROW_SE7))
		count++;
	return child == -FDT_ERR_NOTFOUND && count == 3 &&
		diag_string(dt, ROW_SE7, "qcom,i2c-touch-active", "st,fts") &&
		diag_string(dt, st, "status", "disabled") &&
		diag_string(dt, syn, "status", "disabled") &&
		diag_touch_enabled(dt, ROW_SE7 "/goodix-gt738x@5d");
}

/* Resolve the ROW providers once. A phandle must have exactly one owner. */
static inline bool diag_touch_handoff(const void *dt)
{
	enum { GCC, WRAPPER, TLMM, GPIO, BUS_PINS, TS_PINS, GATE, AVDD, NR_REFS };
	static const char * const paths[NR_REFS] = {
		[GCC] = "/soc/qcom,gcc@100000",
		[WRAPPER] = "/soc/qcom,qupv3_1_geni_se@0xac0000",
		[TLMM] = ROW_TLMM, [GPIO] = ROW_GPIO, [BUS_PINS] = ROW_SE7_PINS,
		[TS_PINS] = ROW_TS_PINS, [GATE] = ROW_GATE,
		[AVDD] = ROW_L7C "/regulator-pm6150l-l7",
	};
	const char *gt = ROW_SE7 "/goodix-gt738x@5d";
	const char *mic = "/soc/i2c@0x884000/ac108@35";
	unsigned int ref[NR_REFS];
	int i, node, owner[NR_REFS];

	if (!diag_touch_enabled(dt, ROW_SE7) || !diag_touch_children(dt))
		return false;
	for (i = 0; i < NR_REFS; i++) {
		if (!diag_touch_enabled(dt, paths[i]))
			return false;
		owner[i] = fdt_path_offset(dt, paths[i]);
		ref[i] = fdt_get_phandle(dt, owner[i]);
		if (!ref[i] || ref[i] == ~0U)
			return false;
	}
	for (node = fdt_next_node(dt, -1, NULL); node >= 0; node = fdt_next_node(dt, node, NULL)) {
		unsigned int handle = fdt_get_phandle(dt, node);

		for (i = 0; i < NR_REFS; i++)
			if (handle == ref[i] && node != owner[i])
				return false;
	}
	if (node != -FDT_ERR_NOTFOUND ||
	    !diag_string(dt, ROW_SE7, "compatible", "qcom,i2c-geni") ||
	    !MATCH_CELLS(dt, ROW_SE7, "reg", 0xa84000, 0x4000) ||
	    !MATCH_CELLS(dt, ROW_SE7, "#address-cells", 1) ||
	    !MATCH_CELLS(dt, ROW_SE7, "#size-cells", 0) ||
	    !MATCH_CELLS(dt, ROW_SE7, "interrupts", 0, 354, 0) ||
	    !diag_string(dt, paths[WRAPPER], "compatible", "qcom,qupv3-geni-se") ||
	    !MATCH_CELLS(dt, paths[WRAPPER], "reg", 0xac0000, 0x2000) ||
	    !MATCH_CELLS(dt, ROW_SE7, "qcom,wrapper-core", ref[WRAPPER]) ||
	    !TOUCH_STRINGS(paths[GCC], "compatible", "qcom,gcc-sdmmagpie\0syscon") ||
	    !MATCH_CELLS(dt, paths[GCC], "reg", 0x100000, 0x1f0000) ||
	    !MATCH_CELLS(dt, paths[GCC], "#clock-cells", 1) ||
	    !TOUCH_STRINGS(ROW_SE7, "clock-names", "se-clk\0m-ahb\0s-ahb") ||
	    !MATCH_CELLS(dt, ROW_SE7, "clocks", ref[GCC], 0x59, ref[GCC], 0x69, ref[GCC], 0x6a) ||
	    !diag_touch_prop(dt, ROW_SE7, "qcom,clk-cfg", NULL, 0) ||
	    !diag_touch_prop(dt, ROW_SE7, "qcom,clk-freq-out", NULL, 0))
		return false;

	if (!diag_string(dt, ROW_TLMM, "compatible", "qcom,sdmmagpie-pinctrl") ||
	    !MATCH_CELLS(dt, ROW_TLMM, "reg", 0x3400000, 0xdc2000, 0x17c000f0, 0x60) ||
	    !MATCH_CELLS(dt, ROW_TLMM, "#gpio-cells", 2) ||
	    !diag_touch_enabled(dt, ROW_SPMI) || !MATCH_CELLS(dt, ROW_SPMI, "qcom,ee", 0) ||
	    !diag_touch_enabled(dt, ROW_PMIC) || !MATCH_CELLS(dt, ROW_PMIC, "reg", 4, 0) ||
	    !diag_string(dt, ROW_GPIO, "compatible", "qcom,spmi-gpio") ||
	    !MATCH_CELLS(dt, ROW_GPIO, "reg", 0xc000, 0xc00) ||
	    !MATCH_CELLS(dt, ROW_GPIO, "#gpio-cells", 2) ||
	    !MATCH_CELLS(dt, ROW_SE7, "pinctrl-0", ref[BUS_PINS]) ||
	    !MATCH_CELLS(dt, gt, "pinctrl-0", ref[TS_PINS], ref[GATE]) ||
	    !diag_touch_pins(dt))
		return false;

	/* Wiring and configured votes cannot establish live power or gate state. */
	return diag_string(dt, gt, "compatible", "goodix,gt738x") &&
		MATCH_CELLS(dt, gt, "reg", 0x5d) &&
		MATCH_CELLS(dt, gt, "goodix,reset-gpio", ref[TLMM], 8, 0) &&
		MATCH_CELLS(dt, gt, "goodix,irq-gpio", ref[TLMM], 9, 0x2008) &&
		MATCH_CELLS(dt, gt, "goodix,irq-flags", 2) &&
		MATCH_CELLS(dt, gt, "goodix,panel-max-x", 2560) &&
		MATCH_CELLS(dt, gt, "goodix,panel-max-y", 1600) &&
		MATCH_CELLS(dt, gt, "goodix,avdd-en-gpio", ref[GPIO], 7, 0) &&
		diag_string(dt, gt, "goodix,avdd-name", "avdd") &&
		MATCH_CELLS(dt, gt, "avdd-supply", ref[AVDD]) &&
		diag_touch_enabled(dt, ROW_L7C) &&
		diag_string(dt, ROW_L7C, "compatible", "qcom,rpmh-vrm-regulator") &&
		diag_string(dt, ROW_L7C, "qcom,resource-name", "ldoc7") &&
		diag_string(dt, ROW_L7C, "qcom,regulator-type", "pmic5-ldo") &&
		diag_string(dt, paths[AVDD], "regulator-name", "pm6150l_l7") &&
		MATCH_CELLS(dt, paths[AVDD], "regulator-min-microvolt", 3000000) &&
		MATCH_CELLS(dt, paths[AVDD], "regulator-max-microvolt", 3312000) &&
		MATCH_CELLS(dt, paths[AVDD], "qcom,init-voltage", 3000000) &&
		diag_touch_enabled(dt, "/soc/i2c@0x884000") && diag_touch_enabled(dt, mic) &&
		diag_string(dt, mic, "compatible", "MicArray_0") &&
		MATCH_CELLS(dt, mic, "reg", 0x35) &&
		MATCH_CELLS(dt, mic, "ac108_avcc_vccio_3v3-supply", ref[AVDD]);
}

#undef TOUCH_STRINGS
#undef ROW_L7C
#undef ROW_GATE
#undef ROW_GPIO
#undef ROW_PMIC
#undef ROW_SPMI
#undef ROW_TS_PINS
#undef ROW_SE7_PINS
#undef ROW_TLMM
#undef ROW_SE7
#endif

#if defined(CONFIG_TB_J706F_SMMU_RAM) || defined(CONFIG_TB_J706F_HANDOFF_RAM)
static inline bool diag_smmu_handoff(const void *dt)
{
	const char *path = "/soc/apps-smmu@0x15000000";
	int len, node = fdt_path_offset(dt, path);
	unsigned int handle;

	if (node < 0 || !fdt_getprop(dt, node, "qcom,skip-init", &len) || len)
		return false;

	handle = fdt_get_phandle(dt, node);
	return handle && fdt_node_offset_by_phandle(dt, handle) == node &&
		diag_string(dt, path, "compatible", "qcom,qsmmu-v500") &&
		MATCH_CELLS(dt, path, "reg", 0x15000000, 0x100000, 0x15182000, 0x20) &&
		MATCH_CELLS(dt, path, "#iommu-cells", 2) &&
		MATCH_CELLS(dt, "/soc/qcom,mdss_mdp@ae00000", "iommus", handle, 0x800, 0x440) &&
		MATCH_CELLS(dt, "/reserved-memory/cont_splash_region@9c000000",
			    "reg", 0, 0x9c000000, 0, 0x1700000);
}
#endif

#ifdef CONFIG_TB_J706F_KMS_RAM
static inline bool diag_kms_source(const void *dt, const char *mdp)
{
	static const char sspp_types[] = "vig\0vig\0dma\0dma\0dma";
	const char *vig = "/soc/qcom,mdss_mdp@ae00000/qcom,sde-sspp-vig-blocks";
	int len, node = fdt_path_offset(dt, mdp);
	const char *types = fdt_getprop(dt, node, "qcom,sde-sspp-type", &len);

	/* Check all five ROW source entries even though DMA2 is never mapped. */
	return types && len == sizeof(sspp_types) && !memcmp(types, sspp_types, len) &&
		MATCH_CELLS(dt, mdp, "qcom,sde-sspp-off", 0x5000, 0x7000,
			    0x25000, 0x27000, 0x29000) &&
		MATCH_CELLS(dt, mdp, "qcom,sde-sspp-src-size", 0x1f0) &&
		MATCH_CELLS(dt, mdp, "qcom,sde-sspp-xin-id", 0, 4, 1, 5, 9) &&
		MATCH_CELLS(dt, mdp, "qcom,sde-sspp-linewidth", 0xb40) &&
		MATCH_CELLS(dt, mdp, "qcom,sde-mixer-linewidth", 0xa00) &&
		fdt_getprop(dt, node, "qcom,sde-has-src-split", &len) && !len &&
		diag_string(dt, mdp, "qcom,sde-qseed-type", "qseedv3lite") &&
		MATCH_CELLS(dt, mdp, "qcom,sde-sspp-qseed-off", 0xa00) &&
		MATCH_CELLS(dt, vig, "qcom,sde-vig-qseed-off", 0xa00) &&
		MATCH_CELLS(dt, vig, "qcom,sde-vig-qseed-size", 0xa0) &&
		fdt_getprop(dt, node, "qcom,sde-has-dest-scaler", &len) && !len &&
		MATCH_CELLS(dt, mdp, "qcom,sde-dest-scaler-top-off", 0x61000) &&
		MATCH_CELLS(dt, mdp, "qcom,sde-dest-scaler-top-size", 0x1c);
}
#endif

#ifdef CONFIG_TB_J706F_SPLASH_RAM
static inline bool diag_splash_handoff(const void *dt)
{
	const char *mdp = "/soc/qcom,mdss_mdp@ae00000";

#ifdef CONFIG_TB_J706F_KMS_RAM
	static const char intf_types[] = "dp\0dsi\0dsi\0dp";
	const char *bwmon = "/soc/qcom,cpu-llcc-ddr-bwmon@90cd000";
	int len;
	const char *types = fdt_getprop(dt, fdt_path_offset(dt, mdp), "qcom,sde-intf-type", &len);

	if (!diag_kms_source(dt, mdp) ||
	    !MATCH_CELLS(dt, "/reserved-memory/disp_rdump_region@9c000000",
			 "reg", 0, 0x9c000000, 0, 0x1800000))
		return false;
	if (!types || len != sizeof(intf_types) || memcmp(types, intf_types, len) ||
	    !MATCH_CELLS(dt, mdp, "qcom,sde-off", 0x1000) ||
	    !MATCH_CELLS(dt, mdp, "qcom,sde-intf-off", 0x6b000, 0x6b800, 0x6c000, 0x6c800) ||
	    !MATCH_CELLS(dt, mdp, "qcom,sde-intf-size", 0x2b8) ||
	    !MATCH_CELLS(dt, mdp, "qcom,sde-pp-off", 0x71000, 0x71800, 0x72000, 0x72800) ||
	    !MATCH_CELLS(dt, mdp, "qcom,sde-pp-size", 0xd4) ||
	    !MATCH_CELLS(dt, mdp, "qcom,sde-pp-slave", 0, 0, 0, 0) ||
	    !MATCH_CELLS(dt, mdp, "qcom,sde-pp-merge-3d-id", 0, 0, 1, 1))
		return false;
	if (!diag_string(dt, bwmon, "compatible", "qcom,bimc-bwmon5") ||
	    !diag_string(dt, bwmon, "reg-names", "base") ||
	    !MATCH_CELLS(dt, bwmon, "reg", 0x90cd000, 0x1000) ||
	    !MATCH_CELLS(dt, bwmon, "qcom,hw-timer-hz", 19200000) ||
	    !MATCH_CELLS(dt, bwmon, "qcom,count-unit", 65536))
		return false;
	if (!MATCH_CELLS(dt, mdp, "qcom,sde-mixer-off", 0x45000, 0x46000,
			 0x47000, 0x48000, 0, 0) ||
	    !MATCH_CELLS(dt, mdp, "qcom,sde-mixer-size", 0x320) ||
	    !MATCH_CELLS(dt, mdp, "qcom,sde-ctl-size", 0x1e0) ||
	    !MATCH_CELLS(dt, mdp, "qcom,sde-mixer-blend-op-off", 0x20, 0x38, 0x50,
			 0x68, 0x80, 0x98, 0xb0, 0xc8, 0xe0, 0xf8, 0x110))
		return false;
#endif
	return MATCH_CELLS(dt, "/soc/qcom,dispcc@af00000", "reg", 0xaf00000, 0x20000) &&
		MATCH_CELLS(dt, "/soc/qcom,gdsc@0f03000", "reg", 0xaf03000, 4) &&
		MATCH_CELLS(dt, "/soc/qcom,mdss_dsi_ctrl0@ae94000", "reg",
			    0xae94000, 0x400, 0xaf08000, 4) &&
		MATCH_CELLS(dt, "/soc/qcom,mdss_dsi_ctrl1@ae96000", "reg",
			    0xae96000, 0x400, 0xaf08000, 4) &&
		MATCH_CELLS(dt, mdp, "reg", 0xae00000, 0x84208, 0xaeb0000, 0x2008,
			    0xaeac000, 0x214) &&
		MATCH_CELLS(dt, mdp, "qcom,sde-ctl-off", 0x2000, 0x2200, 0x2400,
			    0x2600, 0x2800, 0x2a00) &&
		MATCH_CELLS(dt, "/reserved-memory/dfps_data_region@9d700000",
			    "reg", 0, 0x9d700000, 0, 0x100000) &&
		diag_string(dt, "/soc/qcom,dsi-display@24", "label",
			    "dsi_rm69380_edo_amoled_cmd_display");
}
#endif

static inline bool diag_pearl(const void *dt)
{
	return !fdt_node_check_compatible(dt, 0, "qcom,sdmmagpiep-idp") &&
		diag_reservations(dt) && diag_cpu_map(dt, true) &&
		MATCH_CELLS(dt, "/", "qcom,msm-id", 366, 0) &&
		MATCH_CELLS(dt, "/", "qcom,board-id", 34, 0) &&
		MATCH_CELLS(dt, "/cpus/cpu@0", "reg", 0, 0) &&
		diag_string(dt, "/memory", "device_type", "memory") &&
		!fdt_node_check_compatible(dt, fdt_path_offset(dt, "/psci"), "arm,psci-1.0") &&
		MATCH_CELLS(dt, "/memory", "reg", 0, 0x80000000, 0, 0xc0000000,
			    1, 0x40000000, 0, 0xbcc00000) &&
		MATCH_CELLS(dt, "/reserved-memory/pstore_reserve_mem_region@fff00000",
			    "reg", 0, 0xfff00000, 0, 0x100000) &&
		MATCH_CELLS(dt, "/soc/interrupt-controller@17a00000", "reg",
			    0x17a00000, 0x10000, 0x17a60000, 0x100000) &&
		MATCH_CELLS(dt, "/soc/timer", "clock-frequency", 19200000) &&
		MATCH_CELLS(dt, "/soc/timer", "interrupts", 1, 1, 0xf08,
			    1, 2, 0xf08, 1, 3, 0xf08, 1, 0, 0xf08) &&
		diag_string(dt, "/psci", "method", "smc");
}

static inline bool diag_virt(const void *dt)
{
#if defined(CONFIG_TB_J706F_ROW_HANDOFF)
	const unsigned int size = 0x20000000;
#else
	const unsigned int size = 0x08000000;
#endif

	return diag_string(dt, "/", "compatible", "linux,dummy-virt") &&
		diag_string(dt, "/psci", "method", "hvc") && diag_cpu_map(dt, false) &&
		MATCH_CELLS(dt, "/memory", "reg", 0, 0x40000000, 0, size) &&
		MATCH_CELLS(dt, "/intc@8000000", "reg",
			    0, 0x8000000, 0, 0x10000, 0, 0x80a0000, 0, 0xf60000);
}

#undef MATCH_CELLS

/*
 * Only a verified memory layout may select one of the built-in trees.
 * Preserve the reserve map and random seed, never the firmware's device
 * nodes, initrd locations, boot arguments or storage configuration.
 */
#ifdef __KERNEL__
#define DIAG_INIT __init
#else
#define DIAG_INIT
#endif
static inline int DIAG_INIT diag_build_tree(const void *dt, unsigned long size,
				   unsigned long long start, unsigned long long end,
				   const void *pearl, const void *virt,
				   void *output, int capacity)
{
	unsigned long long base;
	const void *template, *seed;
	int i, count, chosen, len;

	if (!dt || size < sizeof(struct fdt_header) || fdt_check_header(dt) ||
	    fdt_totalsize(dt) != size)
		return -FDT_ERR_BADMAGIC;
	if (diag_pearl(dt)) {
#ifdef CONFIG_TB_J706F_TOUCH_RAM
		if (!diag_touch_handoff(dt))
			return -FDT_ERR_BADVALUE;
#endif
#if defined(CONFIG_TB_J706F_SMMU_RAM) || defined(CONFIG_TB_J706F_HANDOFF_RAM)
		if (!diag_smmu_handoff(dt))
			return -FDT_ERR_BADVALUE;
#endif
#ifdef CONFIG_TB_J706F_SPLASH_RAM
		if (!diag_splash_handoff(dt))
			return -FDT_ERR_BADVALUE;
#endif
		template = pearl;
		base = 0x80000000ULL;
	} else if (diag_virt(dt)) {
		template = virt;
		base = 0x40000000ULL;
	} else {
		return -FDT_ERR_BADVALUE;
	}
	if (start < base || start >= end || end > base + 0x05000000)
		return -FDT_ERR_BADLAYOUT;

	if (fdt_open_into(template, output, capacity))
		return -FDT_ERR_NOSPACE;
	count = fdt_num_mem_rsv(dt);
	if (count < 0 || count > 64)
		return -FDT_ERR_BADLAYOUT;
	for (i = 0; i < count; i++) {
		uint64_t addr, length;

		if (fdt_get_mem_rsv(dt, i, &addr, &length) || length > ~addr)
			return -FDT_ERR_BADLAYOUT;
#ifdef CONFIG_TB_J706F_KMS_RAM
		if (template == pearl && diag_display_overlap(addr, length))
			return -FDT_ERR_BADLAYOUT;
#endif
		if (fdt_add_mem_rsv(output, addr, length))
			return -FDT_ERR_BADLAYOUT;
	}

	chosen = fdt_path_offset(dt, "/chosen");
	if (chosen >= 0) {
		seed = fdt_getprop(dt, chosen, "rng-seed", &len);
		if (seed && len > 0 && len <= 512 &&
		    fdt_setprop_namelen(output, fdt_path_offset(output, "/chosen"),
					"rng-seed", 8, seed, len))
			return -FDT_ERR_NOSPACE;
	}
	if (fdt_pack(output) || fdt_totalsize(output) > size)
		return -FDT_ERR_NOSPACE;
	return 0;
}
#undef DIAG_INIT

#endif
