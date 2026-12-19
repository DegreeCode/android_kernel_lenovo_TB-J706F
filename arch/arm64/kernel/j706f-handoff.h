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
