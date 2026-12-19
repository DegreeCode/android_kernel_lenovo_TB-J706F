/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_SOURCE_H
#define J706F_SOURCE_H

/*
 * ROW's cont_splash_region, excluding the extra ramdump space. The legacy
 * SDE handoff uses a 1:1 mapping of this range. Decode a relative offset
 * only. This does not establish the live SMMU translation or authorize
 * access to memory.
 */
#define ROW_SPLASH_BASE	0x9c000000U
#define ROW_SPLASH_SIZE	0x01700000U
#define ROW_PITCH	(2560U * 4)
#define ROW_FRAME_BYTES	(ROW_PITCH * ROW_HEIGHT)

/*
 * CTL_LAYER shifts from sde_hw_ctl.c and dpu_hw_ctl.c. DMA2 requires
 * CTL_LAYER_EXT2, already rejected by row_route_check() along with all
 * extended stages and second rectangles.
 */
static const struct {
	const char *name;
	u32 addr, shift;
} row_pipes[] = {
	{ "vig0", 0xae05000, 0 },
	{ "vig1", 0xae07000, 3 },
	{ "dma0", 0xae25000, 18 },
	{ "dma1", 0xae27000, 21 },
};

/*
 * SRC_FORMAT encodes four 8-bit components (0xff), four bytes per pixel
 * (3 << 9), four components (3 << 12) and tight packing (bit 17). Bit 8
 * enables alpha. Linear RGB leaves the plane, chroma and fetch modes zero.
 * The unpack bytes are B,G,R,A or R,G,B,A as in mdp_format.c.
 */
#define ROW_FMT_8888	0x236ffU
#define ROW_UNPACK_RGB	0x03020001U
#define ROW_UNPACK_BGR	0x03010002U
#define ROW_PE_OVERRIDE	BIT(31)
#define ROW_SPLIT_RIGHT	BIT(4)
#define ROW_BORDER_OUT	BIT(24)

enum row_source_error {
	ROW_SRC_ROUTE = 1, ROW_SRC_DS, ROW_SRC_SECURE, ROW_SRC_RECT,
	ROW_SRC_SCALE, ROW_SRC_FORMAT, ROW_SRC_STRIDE, ROW_SRC_GEOMETRY,
	ROW_SRC_RANGE, ROW_SRC_DRIFT, ROW_SRC_POWER,
};

/* All other sampled words must stay zero throughout the transaction. */
struct row_fetch {
	u32 src_size, src_xy, out_size, out_xy, addr, pitch;
	u32 format, unpack, op, req[3], qseed;
};

struct row_source {
	const void __iomem *base[ARRAY_SIZE(row_pipes)];
	const void __iomem *qseed[2];
	const void __iomem *ds_top;
	struct row_fetch saved[2];
	unsigned int id[2], count;
	u32 offset, pitch;
	bool swap_rb, valid;
};

static int row_source_map(struct platform_device *pdev, struct row_source *s, bool fixture)
{
	static const u32 disabled[2];
	static const u32 vig[2][0x1f0 / 4] = {
		{
			[0] = (ROW_HEIGHT << 16) | 1280,
			[0x0c / 4] = (ROW_HEIGHT << 16) | 1280,
			[0x14 / 4] = ROW_SPLASH_BASE,
			[0x24 / 4] = ROW_PITCH,
			[0x30 / 4] = ROW_FMT_8888 | BIT(8),
			[0x34 / 4] = ROW_UNPACK_RGB,
			[0x38 / 4] = ROW_PE_OVERRIDE,
			[0x108 / 4] = (ROW_HEIGHT << 16) | 1280,
			[0x118 / 4] = (ROW_HEIGHT << 16) | 1280,
			[0x128 / 4] = (ROW_HEIGHT << 16) | 1280,
		}, {
			[0] = (ROW_HEIGHT << 16) | 1280,
			[0x08 / 4] = 1280,
			[0x0c / 4] = (ROW_HEIGHT << 16) | 1280,
			[0x10 / 4] = 1280,
			[0x14 / 4] = ROW_SPLASH_BASE,
			[0x24 / 4] = ROW_PITCH,
			[0x30 / 4] = ROW_FMT_8888 | BIT(8),
			[0x34 / 4] = ROW_UNPACK_RGB,
			[0x38 / 4] = ROW_PE_OVERRIDE,
			[0x108 / 4] = (ROW_HEIGHT << 16) | 1280,
			[0x118 / 4] = (ROW_HEIGHT << 16) | 1280,
			[0x128 / 4] = (ROW_HEIGHT << 16) | 1280,
		},
	};
	unsigned int i;
	int ret;

	if (fixture) {
		for (i = 0; i < ARRAY_SIZE(vig); i++) {
			s->base[i] = (__force const void __iomem *)vig[i];
			s->qseed[i] = (__force const void __iomem *)disabled;
		}
		s->ds_top = (__force const void __iomem *)disabled;
		return 0;
	}

	for (i = 0; i < ARRAY_SIZE(row_pipes); i++) {
		ret = row_map(pdev, row_pipes[i].name, row_pipes[i].addr, 0x1f0, &s->base[i]);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(s->qseed); i++) {
		ret = row_map(pdev, i ? "qseed1" : "qseed0", row_pipes[i].addr + 0xa00,
			      0xa0, &s->qseed[i]);
		if (ret)
			return ret;
	}
	return row_map(pdev, "ds-top", 0xae61000, 0x1c, &s->ds_top);
}

/*
 * Accept just one occupied stage. In addition to BASE and STAGE_0 above
 * the border, ROW boots with VIG0 and VIG1 on separate STAGE_3 mixers.
 * A common stage map across both mixers can describe one full-width pipe or
 * two half-width pipes. Distinct maps must name one separate pipe apiece.
 */
static bool row_source_route(struct row_source *s, u32 lm0, u32 lm1)
{
	u32 known = ROW_BORDER_OUT, stage = 0;
	unsigned int i;

	if (!(lm0 & ~ROW_BORDER_OUT) || !(lm1 & ~ROW_BORDER_OUT) ||
	    ((lm0 ^ lm1) & ROW_BORDER_OUT))
		return false;
	s->count = 0;
	for (i = 0; i < ARRAY_SIZE(row_pipes); i++) {
		u32 shift = row_pipes[i].shift;
		u32 a = (lm0 >> shift) & 7, b = (lm1 >> shift) & 7;

		known |= 7U << shift;
		if (!a && !b)
			continue;
		if ((a && b && lm0 != lm1) || s->count == ARRAY_SIZE(s->id))
			return false;
		if (stage && stage != (a | b))
			return false;
		stage = a | b;
		s->id[s->count++] = i;
	}
	if ((lm0 | lm1) & ~known)
		return false;
	return stage == 1 || (stage == 2 && (lm0 & ROW_BORDER_OUT)) ||
	       (lm0 == (ROW_BORDER_OUT | 5) && lm1 == (ROW_BORDER_OUT | (5U << 3)));
}

/*
 * Read only the selected pipes. Check SRC_ADDR_SW_STATUS before reading
 * addresses. Solo, single-plane RGB needs neither secondary addresses nor
 * extra strides. QSEED3 may have its depth and alpha bits set in bypass.
 */
static unsigned int row_source_read(struct platform_device *pdev, const struct row_source *s,
				    struct row_fetch *fetch)
{
	unsigned int i, j;

	if (!s->ds_top)
		return ROW_SRC_ROUTE;
	if (!j706f_kms_mdp_ready(pdev))
		return ROW_SRC_POWER;
	if (readl(s->ds_top))
		return ROW_SRC_DS;
	for (i = 0; i < s->count; i++) {
		unsigned int id = s->id[i];
		const void __iomem *base = s->base[id];
		struct row_fetch *f = &fetch[i];

		if (!base || (id < ARRAY_SIZE(s->qseed) && !s->qseed[id]))
			return ROW_SRC_ROUTE;
		if (!j706f_kms_mdp_ready(pdev))
			return ROW_SRC_POWER;
		if (readl(base + 0x70))
			return ROW_SRC_SECURE;
		if (readl(base + 0x170) || readl(base + 0x40))
			return ROW_SRC_RECT;
		if (readl(base + 0xb4))
			return ROW_SRC_SCALE;
		f->src_size = readl(base);
		f->src_xy = readl(base + 0x08);
		f->out_size = readl(base + 0x0c);
		f->out_xy = readl(base + 0x10);
		f->format = readl(base + 0x30);
		f->unpack = readl(base + 0x34);
		f->op = readl(base + 0x38);
		if ((f->format & ~BIT(8)) != ROW_FMT_8888 ||
		    (f->unpack != ROW_UNPACK_RGB && f->unpack != ROW_UNPACK_BGR) ||
		    (f->op & ~(ROW_PE_OVERRIDE | ROW_SPLIT_RIGHT)))
			return ROW_SRC_FORMAT;
		f->pitch = readl(base + 0x24);
		if (f->pitch != ROW_PITCH || readl(base + 0x28) ||
		    readl(base + 0x18) || readl(base + 0x1c) || readl(base + 0x20))
			return ROW_SRC_STRIDE;
		f->addr = readl(base + 0x14);
		for (j = 0; j < ARRAY_SIZE(f->req); j++) {
			const void __iomem *pe = base + 0x100 + j * 0x10;

			/* C0, C1/C2 and C3 must not fetch or repeat any extra pixels. */
			if (readl(pe) || readl(pe + 4))
				return ROW_SRC_SCALE;
			f->req[j] = readl(pe + 8);
			if ((f->req[j] || (f->op & ROW_PE_OVERRIDE)) &&
			    f->req[j] != f->src_size)
				return ROW_SRC_SCALE;
		}
		if (id < ARRAY_SIZE(s->qseed)) {
			if (!j706f_kms_mdp_ready(pdev))
				return ROW_SRC_POWER;
			f->qseed = readl(s->qseed[id] + 4);
			if (f->qseed & ~(BIT(14) | BIT(10) | BIT(29) | BIT(30)))
				return ROW_SRC_SCALE;
		}
	}
	return 0;
}

static unsigned int row_source_layout(struct row_source *s, u32 lm0, u32 lm1)
{
	const struct row_fetch *left = NULL, *right = NULL;
	u32 size = (ROW_HEIGHT << 16) | (s->count == 1 ? 2560 : 1280);
	unsigned int i;

	for (i = 0; i < s->count; i++) {
		const struct row_fetch *f = &s->saved[i];
		u32 mask = 7U << row_pipes[s->id[i]].shift;

		if (f->src_size != size || f->out_size != size)
			return ROW_SRC_GEOMETRY;
		/* OUT_XY is relative to the whole CRTC ROI, even on LM1. */
		if (!f->out_xy && !left && (lm0 & mask)) {
			if (f->src_xy || (f->op & ROW_SPLIT_RIGHT))
				return ROW_SRC_GEOMETRY;
			left = f;
		} else if (f->out_xy == 1280 && !right && (lm1 & mask)) {
			right = f;
		} else {
			return ROW_SRC_GEOMETRY;
		}
	}
	if (!left)
		return ROW_SRC_GEOMETRY;
	/* Bound by subtraction before doing any address arithmetic. */
	if (left->addr < ROW_SPLASH_BASE || (left->addr & (PAGE_SIZE - 1)) ||
	    left->addr - ROW_SPLASH_BASE > ROW_SPLASH_SIZE - ROW_FRAME_BYTES)
		return ROW_SRC_RANGE;
	if (right) {
		if (left->format != right->format || left->unpack != right->unpack)
			return ROW_SRC_FORMAT;
		/*
		 * The right half must start exactly 5120 bytes into the same
		 * scanline, expressed either as a crop or as an address delta.
		 */
		if (!((right->addr == left->addr && right->src_xy == 1280) ||
		      (right->addr == left->addr + ROW_PITCH / 2 && !right->src_xy)))
			return ROW_SRC_RANGE;
	}
	s->offset = left->addr - ROW_SPLASH_BASE;
	s->pitch = left->pitch;
	s->swap_rb = left->unpack == ROW_UNPACK_BGR;
	return 0;
}

static int row_source_fail(unsigned int reason)
{
	pr_err(TAG "SOURCE-FAIL reason=%u\n", reason);
	if (reason == ROW_SRC_POWER)
		return -EAGAIN;
	return reason == ROW_SRC_DRIFT ? -ESTALE : -EINVAL;
}

static int row_source_match(struct platform_device *pdev, const struct row_source *s)
{
	struct row_fetch live[2] = {};
	unsigned int reason;

	reason = row_source_read(pdev, s, live);
	if (reason == ROW_SRC_POWER)
		return row_source_fail(reason);
	if (reason || memcmp(live, s->saved, sizeof(live)))
		return row_source_fail(ROW_SRC_DRIFT);
	return 0;
}

/* row_route_check() separately requires bit-identical CTL staging. */
static int row_source_check(struct platform_device *pdev, const struct row_source *s)
{
	return s->valid ? row_source_match(pdev, s) : -EINVAL;
}

static int row_source_snapshot(struct platform_device *pdev, struct row_source *s, u32 lm0, u32 lm1)
{
	unsigned int reason;
	int ret;

	if (s->valid || !row_source_route(s, lm0, lm1))
		return row_source_fail(ROW_SRC_ROUTE);
	memset(s->saved, 0, sizeof(s->saved));
	reason = row_source_read(pdev, s, s->saved);
	if (!reason)
		reason = row_source_layout(s, lm0, lm1);
	if (reason)
		return row_source_fail(reason);
	ret = row_source_match(pdev, s);
	if (ret)
		return ret;
	s->valid = true;
	pr_info(TAG "SOURCE pipes=%u width=2560 height=1600 pitch=%u swap=%u\n",
		s->count, s->pitch, s->swap_rb);
	return 0;
}

#endif /* J706F_SOURCE_H */
