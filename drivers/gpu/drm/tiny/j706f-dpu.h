/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_DPU_H
#define J706F_DPU_H

/*
 * SM7150 (DPU 5.2) moved tear checking and automatic refresh to the
 * DSI interfaces. See dpu_hw_intf_init() and dpu_hw_pingpong_init().
 * In particular, the pre-5.0 PP_AUTOREFRESH_CONFIG is not a valid probe.
 */
enum row_intf_reg {
	INTF_MUX, INTF_STATUS, INTF_TEAR_SYNC_CONFIG_VSYNC, INTF_TEAR_AUTOREFRESH_CONFIG,
	INTF_TEAR_INT_COUNT_VAL, INTF_TEAR_LINE_COUNT,
};

static const u32 row_intf_offsets[] = {
	[INTF_MUX] = 0x25c,
	[INTF_STATUS] = 0x26c,
	[INTF_TEAR_SYNC_CONFIG_VSYNC] = 0x288,
	[INTF_TEAR_AUTOREFRESH_CONFIG] = 0x2b4,
	[INTF_TEAR_INT_COUNT_VAL] = 0x298,
	[INTF_TEAR_LINE_COUNT] = 0x2b0,
};

/* The ROW continuous splash path checks DSC on the PP paired with each active LM. */
enum row_pp_reg {
	PP_DSC_MODE, PP_DCE_DATA_OUT_SWAP,
};

static const u32 row_pp_offsets[] = {
	[PP_DSC_MODE] = 0x0a0,
	[PP_DCE_DATA_OUT_SWAP] = 0x0c8,
};

struct row_dpu {
	const void __iomem *intf[2];
	const void __iomem *pp[2];
	unsigned int mask;
	bool fixture;
};

/* row_map checks the exact resource, page permissions and devm cleanup. */
static int row_dpu_map(struct platform_device *pdev, struct row_dpu *dpu,
		       unsigned int mask, bool fixture)
{
	unsigned int i;
	int ret;

	if (!mask || mask > 3)
		return -EINVAL;
	dpu->mask = mask;
	dpu->fixture = fixture;
	if (fixture)
		return 0;

	/* Use the shorter ROW INTF range, ending at AUTOREFRESH_CONFIG. */
	for (i = 0; i < ARRAY_SIZE(dpu->intf); i++) {
		ret = row_map(pdev, i ? "intf2" : "intf1", 0xae6b800 + i * 0x800,
			      0x2b8, &dpu->intf[i]);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(dpu->pp); i++) {
		if (!(mask & BIT(i)))
			continue;
		ret = row_map(pdev, i ? "pp1" : "pp0", 0xae71000 + i * 0x800,
			      0xd4, &dpu->pp[i]);
		if (ret)
			return ret;
	}
	return 0;
}

static int row_dpu_read(struct platform_device *pdev, const void __iomem *base, bool fixture,
			const u32 *offsets, unsigned int count, u32 *values)
{
	unsigned int i;

	for (i = 0; i < count; i++) {
		if (!j706f_kms_mdp_ready(pdev))
			return -EAGAIN;
		if (!fixture)
			values[i] = readl(base + offsets[i]);
		if (values[i] == U32_MAX)
			return -EIO;
	}
	return 0;
}

/* The caller rechecks the inherited dual-DSI route immediately before each phase. */
static int row_dpu_sample(struct platform_device *pdev, const struct row_dpu *dpu,
			  unsigned int phase)
{
	u32 intf[2][ARRAY_SIZE(row_intf_offsets)] = {};
	u32 pp[2][ARRAY_SIZE(row_pp_offsets)] = {};
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(intf); i++) {
		if (dpu->fixture) {
			intf[i][INTF_TEAR_SYNC_CONFIG_VSYNC] = BIT(20);
			intf[i][INTF_TEAR_AUTOREFRESH_CONFIG] = BIT(31) | 1;
			intf[i][INTF_TEAR_INT_COUNT_VAL] = phase << 16;
		}
		ret = row_dpu_read(pdev, dpu->intf[i], dpu->fixture, row_intf_offsets,
				   ARRAY_SIZE(row_intf_offsets), intf[i]);
		if (ret)
			goto fail;
	}
	for (i = 0; i < ARRAY_SIZE(pp); i++) {
		if (!(dpu->mask & BIT(i)))
			continue;
		ret = row_dpu_read(pdev, dpu->pp[i], dpu->fixture, row_pp_offsets,
				   ARRAY_SIZE(row_pp_offsets), pp[i]);
		if (ret)
			goto fail;
	}

	/* Sample both links before logging. Frame and read line share one word. */
	for (i = 0; i < ARRAY_SIZE(intf); i++) {
		u32 refresh = intf[i][INTF_TEAR_AUTOREFRESH_CONFIG];
		u32 count = intf[i][INTF_TEAR_INT_COUNT_VAL];

		pr_info(TAG "INTF phase=%u index=%u mux=%u timing=%u ext=%u auto=%u period=%u frame=%u rd=%u wr=%u\n",
			phase, i + 1, intf[i][INTF_MUX] & 15, intf[i][INTF_STATUS] & 1,
			!!(intf[i][INTF_TEAR_SYNC_CONFIG_VSYNC] & BIT(20)),
			!!(refresh & BIT(31)), refresh & 0xffff, count >> 16, count & 0xffff,
			intf[i][INTF_TEAR_LINE_COUNT] & 0xffff);
	}
	for (i = 0; i < ARRAY_SIZE(pp); i++) {
		if (dpu->mask & BIT(i))
			pr_info(TAG "PP phase=%u index=%u dsc=%u swap=%u\n",
				phase, i, pp[i][PP_DSC_MODE] & 1,
				!!(pp[i][PP_DCE_DATA_OUT_SWAP] & BIT(18)));
	}
	return 0;
fail:
	pr_err(TAG "DPU-FAIL phase=%u code=%d\n", phase, ret);
	return ret;
}

#endif /* J706F_DPU_H */
