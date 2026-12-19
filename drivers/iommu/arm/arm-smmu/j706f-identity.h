/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_IDENTITY_H
#define J706F_IDENTITY_H

/*
 * A matching S2CR_TYPE_TRANS alone says nothing about the pixel addresses.
 * Accept only the MMU-500 bypass configuration used in qcom_smmu_cfg_probe():
 * stage 2 bypass and stage 1 translation disabled. Never inspect a table,
 * request an address translation or change a context.
 */
struct mdp_identity_regs {
	u32 id0, id1, id2, cr0, smr, s2cr;
	u32 cbar, sctlr;
};

static bool mdp_identity_gr0(const struct arm_smmu_device *s, struct mdp_identity_regs *r)
{
	const void __iomem *base = s->base;
	unsigned int i;

	r->id0 = readl(base + ARM_SMMU_GR0_ID0);
	r->id1 = readl(base + ARM_SMMU_GR0_ID1);
	r->id2 = readl(base + ARM_SMMU_GR0_ID2);
	r->cr0 = readl(base + ARM_SMMU_GR0_sCR0);
	if (!(r->id0 & ARM_SMMU_ID0_SMS) || !(r->id0 & ARM_SMMU_ID0_S1TS) ||
	    (r->id0 & (ARM_SMMU_ID0_S2TS | ARM_SMMU_ID0_NTS)) ||
	    FIELD_GET(ARM_SMMU_ID0_NUMSMRG, r->id0) != ROW_GROUPS ||
	    (r->id1 & (ARM_SMMU_ID1_PAGESIZE | ARM_SMMU_ID1_NUMS2CB)) ||
	    FIELD_GET(ARM_SMMU_ID1_NUMPAGENDXB, r->id1) != 6 ||
	    FIELD_GET(ARM_SMMU_ID1_NUMCB, r->id1) != 61 ||
	    r->id2 == U32_MAX || !(r->id2 & ARM_SMMU_ID2_PTFS_4K) ||
	    (r->cr0 & (ARM_SMMU_sCR0_CLIENTPD | ARM_SMMU_sCR0_EXIDENABLE)))
		return false;

	/* Check all matches against the non-overlapping imported set. */
	for (i = 0; i < ROW_GROUPS; i++) {
		const struct arm_smmu_smr *m = &s->smrs[i];
		u32 smr = readl(base + ARM_SMMU_GR0_SMR(i));

		if (!!(smr & ARM_SMMU_SMR_VALID) != m->valid ||
		    (m->valid && smr != (ARM_SMMU_SMR_VALID | m->id |
					 FIELD_PREP(ARM_SMMU_SMR_MASK, m->mask))))
			return false;
		if (i == mdp.slot)
			r->smr = smr;
	}
	r->s2cr = readl(base + ARM_SMMU_GR0_S2CR(mdp.slot));
	return FIELD_GET(ARM_SMMU_S2CR_TYPE, r->s2cr) == S2CR_TYPE_TRANS &&
		FIELD_GET(ARM_SMMU_S2CR_PRIVCFG, r->s2cr) == mdp.route.privcfg &&
		FIELD_GET(ARM_SMMU_S2CR_CBNDX, r->s2cr) == mdp.route.cbndx;
}

static void mdp_identity_unmap(void *page)
{
	iounmap((void __iomem *)page);
}

/* The provider owns these pages until after the MDSS shutdown callback. */
static int mdp_identity_map(struct device *dev, phys_addr_t addr, const void __iomem **page)
{
	pgprot_t prot = pgprot_device(PAGE_KERNEL_RO);
	void __iomem *base;
	int ret;

	if (*page)
		return 0;
	if (!(pgprot_val(prot) & PTE_RDONLY) || (pgprot_val(prot) & (PTE_WRITE | PTE_USER)))
		return -EINVAL;
	if (!devm_request_mem_region(dev, addr, SZ_4K, dev_name(dev)))
		return -EBUSY;
	base = __ioremap_prot(addr, SZ_4K, prot);
	if (!base)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, mdp_identity_unmap, (__force void *)base);
	if (!ret)
		*page = base;
	return ret;
}

int j706f_mdp_identity(struct platform_device *pdev)
{
	static const u32 fixture_gr1[] = {
		[ARM_SMMU_GR1_CBAR(3) / 4] = CBAR_TYPE_S1_TRANS_S2_BYPASS << 16,
	};
	static const u32 fixture_cb;
	static const void __iomem *gr1, *cb;
	static struct mdp_identity_regs first;
	struct arm_smmu_device *s = mdp.smmu;
	struct mdp_identity_regs live = {}, confirm = {};
	bool fixture = of_machine_is_compatible("linux,dummy-virt");
	unsigned int n = mdp.route.cbndx, stage = 1;
	int ret = -ENODEV;

	/* The ROW handoff validates the 1 MiB aperture. ID1 must agree. */
	if (!s || !s->base || !pdev || mdp.slot >= ROW_GROUPS || n >= 61 ||
	    s->num_mapping_groups != ROW_GROUPS || s->num_context_banks != 61 ||
	    s->num_s2_context_banks || s->pgshift != 12 || s->numpage != 128 ||
	    s->ipa_size < 32 || s->pa_size < 32 ||
	    s->ioaddr != (fixture ? 0 : 0x15000000) ||
	    (mdp.match.id & ~ROW_MDP_MASK) != ROW_MDP_ID || !j706f_mdp_ready(pdev))
		goto fail;

	mutex_lock(&s->stream_map_mutex);
	stage = 2;
	ret = -ESTALE;
	if (!mdp_identity_gr0(s, &live))
		goto out;
	if (fixture) {
		if (n != 3)
			goto out;
		gr1 = (__force const void __iomem *)fixture_gr1;
		cb = (__force const void __iomem *)&fixture_cb;
	} else {
		stage = 3;
		ret = mdp_identity_map(s->dev, 0x15001000, &gr1);
		if (ret)
			goto out;
	}
	stage = 4;
	ret = -EOPNOTSUPP;
	live.cbar = readl(gr1 + ARM_SMMU_GR1_CBAR(n));
	if (FIELD_GET(ARM_SMMU_CBAR_TYPE, live.cbar) != CBAR_TYPE_S1_TRANS_S2_BYPASS)
		goto out;

	if (!fixture) {
		stage = 5;
		ret = mdp_identity_map(s->dev, 0x15080000 + n * SZ_4K, &cb);
		if (ret)
			goto out;
	}
	stage = 6;
	ret = -EOPNOTSUPP;
	live.sctlr = readl(cb + ARM_SMMU_CB_SCTLR);
	if (live.sctlr & ARM_SMMU_SCTLR_M)
		goto out;

	/* Detect changes during page setup and between successive frames. */
	stage = 7;
	ret = -ESTALE;
	if (first.smr && memcmp(&first, &live, sizeof(live)))
		goto out;
	stage = 8;
	confirm.sctlr = readl(cb + ARM_SMMU_CB_SCTLR);
	confirm.cbar = readl(gr1 + ARM_SMMU_GR1_CBAR(n));
	if (!mdp_identity_gr0(s, &confirm) || memcmp(&live, &confirm, sizeof(live)))
		goto out;
	first = live;
	ret = 0;
out:
	mutex_unlock(&s->stream_map_mutex);
	if (!ret)
		return 0;
fail:
	pr_err(J706F_POWER_TAG "KMS IDENTITY-FAIL code=%d stage=%u\n", ret, stage);
	return ret;
}

#endif /* J706F_IDENTITY_H */
