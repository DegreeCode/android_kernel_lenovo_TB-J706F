/* SPDX-License-Identifier: GPL-2.0-only */
/* Passive SM7150 LLCC to DDR observations. Do not start or reset BWMON. */
#ifndef J706F_BW_H
#define J706F_BW_H

struct row_bw {
	const void __iomem *base;
	bool fixture;
};

static void row_bw_unmap(void *addr)
{
	iounmap((void __iomem *)addr);
}

static int row_bw_map(struct platform_device *pdev, struct row_bw *bw, bool fixture)
{
	pgprot_t prot = pgprot_device(PAGE_KERNEL_RO);
	const struct resource *res;
	struct device *dev = &pdev->dev;
	void __iomem *base;

	bw->fixture = fixture;
	if (fixture)
		return 0;
	if (!(pgprot_val(prot) & PTE_RDONLY) || (pgprot_val(prot) & (PTE_WRITE | PTE_USER)))
		return -EINVAL;
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "llcc-bwmon");
	if (!res || res->start != 0x090cd000 || resource_size(res) != SZ_4K)
		return -EINVAL;
	if (!devm_request_mem_region(dev, res->start, SZ_4K, dev_name(dev)))
		return -EBUSY;
	base = __ioremap_prot(res->start, SZ_4K, prot);
	if (!base)
		return -ENOMEM;
	bw->base = base;
	return devm_add_action_or_reset(dev, row_bw_unmap, (__force void *)base);
}

/*
 * BWMON v5 (MON3 in the ROW driver). The maxima belong to firmware's
 * sampling windows. They are not a per-display byte count or a delta
 * over our observation period. Never read counters on a disabled unit.
 */
static int row_bw_sample(const struct row_bw *bw, unsigned int phase)
{
	u32 en, window, ticks = 0, zones[4] = {};
	unsigned int i;

	if (phase > 1 || (!bw->fixture && !bw->base))
		return -EINVAL;
	en = bw->fixture ? 0 : readl(bw->base + 0x010);
	if (en == U32_MAX)
		goto fail;
	if (en & BIT(0)) {
		window = readl(bw->base + 0x020);
		ticks = window & GENMASK(19, 0);
		if (window == U32_MAX || !ticks)
			goto fail;
		for (i = 0; i < ARRAY_SIZE(zones); i++) {
			u32 count = readl(bw->base + 0x044 + 4 * i);

			if (count == U32_MAX)
				goto fail;
			zones[i] = count & GENMASK(11, 0);
		}
		if (readl(bw->base + 0x020) != window || readl(bw->base + 0x010) != en)
			goto fail;
	}
	pr_info(J706F_POWER_TAG "KMS DDR phase=%u enabled=%u ticks=%u z0=%u z1=%u z2=%u z3=%u\n",
		phase, !!(en & BIT(0)), ticks, zones[0], zones[1], zones[2], zones[3]);
	return 0;
fail:
	pr_err(J706F_POWER_TAG "KMS DDR-FAIL phase=%u code=%d\n", phase, -EIO);
	return -EIO;
}

#endif
