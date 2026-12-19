// SPDX-License-Identifier: GPL-2.0-only
/*
 * ROW firmware owns the application MMU-500. Initialize a read-only view
 * of GR0, never a DMA provider. No context bank or page table is mapped.
 */
#include <linux/io.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <soc/qcom/j706f-diag.h>

#include "j706f-boot.h"

struct j706f_monitor {
#ifdef CONFIG_TB_J706F_HANDOFF_RAM
	struct arm_smmu_device *smmu;
#endif
	const void __iomem *gr0;
	struct notifier_block reboot;
	struct j706f_snapshot first;
	struct j706f_snapshot last;
};

/* Both destinations are zero-filled. Read S2CR only for valid entries. */
static int j706f_snapshot_gr0(const void __iomem *gr0, struct j706f_snapshot *s)
{
	unsigned int i, groups, banks, valid = 0, translated = 0, mdp = 0;

	s->id0 = readl(gr0 + ARM_SMMU_GR0_ID0);
	groups = FIELD_GET(ARM_SMMU_ID0_NUMSMRG, s->id0);
	if (!(s->id0 & ARM_SMMU_ID0_SMS) || !(s->id0 & ARM_SMMU_ID0_S1TS) ||
	    groups != ROW_GROUPS)
		return -ENODEV;

	s->id1 = readl(gr0 + ARM_SMMU_GR0_ID1);
	banks = FIELD_GET(ARM_SMMU_ID1_NUMCB, s->id1);
	if (!banks || banks > ROW_CB_LIMIT || FIELD_GET(ARM_SMMU_ID1_NUMS2CB, s->id1) > banks)
		return -EINVAL;

	s->id2 = readl(gr0 + ARM_SMMU_GR0_ID2);
	if (s->id2 == U32_MAX || !(s->id2 & ARM_SMMU_ID2_PTFS_4K))
		return -ENODEV;

	s->cr0 = readl(gr0 + ARM_SMMU_GR0_sCR0);
	if (s->cr0 == U32_MAX || ((s->id0 & ARM_SMMU_ID0_EXIDS) &&
				 (s->cr0 & ARM_SMMU_sCR0_EXIDENABLE)))
		return -EOPNOTSUPP;

	pr_info(J706F_POWER_TAG "SMMU ID groups=%u banks=%u clients=%u\n",
		groups, banks, !(s->cr0 & ARM_SMMU_sCR0_CLIENTPD));

	for (i = 0; i < groups; i++) {
		u32 smr, type, mask, sid;

		smr = readl(gr0 + ARM_SMMU_GR0_SMR(i));
		s->smr[i] = smr;
		if (!(smr & ARM_SMMU_SMR_VALID))
			continue;

		valid++;
		s->s2cr[i] = readl(gr0 + ARM_SMMU_GR0_S2CR(i));
		type = FIELD_GET(ARM_SMMU_S2CR_TYPE, s->s2cr[i]);
		if (type > S2CR_TYPE_FAULT)
			return -EINVAL;
		if (type != S2CR_TYPE_TRANS)
			continue;
		if (FIELD_GET(ARM_SMMU_S2CR_CBNDX, s->s2cr[i]) >= banks)
			return -EINVAL;

		translated++;
		/* Overlap with the MDP stream set does not prove active scanout. */
		mask = FIELD_GET(ARM_SMMU_SMR_MASK, smr & ~ARM_SMMU_SMR_VALID);
		sid = FIELD_GET(ARM_SMMU_SMR_ID, smr);
		if (!((sid ^ ROW_MDP_ID) & ~(mask | ROW_MDP_MASK)))
			mdp++;
	}

	pr_info(J706F_POWER_TAG "SMMU STREAMS valid=%u translated=%u mdp=%u\n",
		valid, translated, mdp);
	return 0;
}

/* Run before device_shutdown(). A failed comparison must not block restart. */
static int j706f_smmu_recheck(struct notifier_block *nb, unsigned long event, void *data)
{
	struct j706f_monitor *m = container_of(nb, struct j706f_monitor, reboot);
	int ret;

	if (event != SYS_RESTART)
		return NOTIFY_DONE;

	pr_info(J706F_POWER_TAG "SMMU RECHECK\n");
	ret = j706f_snapshot_gr0(m->gr0, &m->last);
	if (ret)
		pr_err(J706F_POWER_TAG "SMMU REJECT %d\n", ret);
	else if (memcmp(&m->first, &m->last, sizeof(m->first)))
		pr_err(J706F_POWER_TAG "SMMU CHANGED\n");
#ifdef CONFIG_TB_J706F_HANDOFF_RAM
	else if (j706f_verify(m->smmu, &m->last))
		pr_err(J706F_POWER_TAG "HANDOFF MISMATCH\n");
#endif
	else
		pr_info(J706F_POWER_TAG "SMMU UNCHANGED\n");

	memzero_explicit(&m->first, sizeof(m->first));
	memzero_explicit(&m->last, sizeof(m->last));
	return NOTIFY_DONE;
}

static void j706f_unmap_gr0(void *addr)
{
	iounmap((void __iomem *)addr);
}

#ifdef CONFIG_TB_J706F_HANDOFF_RAM
int j706f_handoff_probe(struct platform_device *pdev, struct arm_smmu_device *smmu)
#else
static int j706f_smmu_probe(struct platform_device *pdev)
#endif
{
	struct device *dev = &pdev->dev;
	pgprot_t prot = pgprot_device(PAGE_KERNEL_RO);
	struct j706f_monitor *m;
	struct resource *res;
	void __iomem *base;
	int ret;
#ifdef CONFIG_TB_J706F_MDP_RAM
	u32 cells;
#endif

	BUILD_BUG_ON(PAGE_SIZE != SZ_4K);
	BUILD_BUG_ON(ARM_SMMU_GR0_S2CR(ROW_GROUPS - 1) + sizeof(u32) > SZ_4K);
#ifdef CONFIG_TB_J706F_HANDOFF_RAM
	if (!of_device_is_compatible(dev->of_node, "lenovo,tb-j706f-smmu-handoff") ||
	    !of_property_read_bool(dev->of_node, "qcom,skip-init"))
		return -ENODEV;
#ifdef CONFIG_TB_J706F_MDP_RAM
	if (!of_machine_is_compatible(IS_ENABLED(CONFIG_TB_J706F_KMS_RAM) ?
				      "lenovo,tb-j706f-kms" :
				      IS_ENABLED(CONFIG_TB_J706F_SPLASH_RAM) ?
				      "lenovo,tb-j706f-splash" : "lenovo,tb-j706f-mdp") ||
	    of_property_read_u32(dev->of_node, "#iommu-cells", &cells) || cells != 2)
		return -ENODEV;
#else
	if (!of_machine_is_compatible("lenovo,tb-j706f-handoff") ||
	    of_property_present(dev->of_node, "#iommu-cells"))
		return -ENODEV;
#endif
#else
	BUILD_BUG_ON(IS_ENABLED(CONFIG_IOMMU_SUPPORT) || IS_ENABLED(CONFIG_ARM_SMMU));
	if (!of_machine_is_compatible("lenovo,tb-j706f-smmu"))
		return -ENODEV;
#endif

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start != 0x15000000 || resource_size(res) != SZ_4K)
		return -ENODEV;

	if (!devm_request_mem_region(dev, res->start, SZ_4K, dev_name(dev)))
		return -EBUSY;
	m = devm_kzalloc(dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;

	if (!(pgprot_val(prot) & PTE_RDONLY) || (pgprot_val(prot) & (PTE_WRITE | PTE_USER)))
		return -EINVAL;
	base = __ioremap_prot(res->start, SZ_4K, prot);
	if (!base)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, j706f_unmap_gr0, (__force void *)base);
	if (ret)
		return ret;

	m->gr0 = base;
	pr_info(J706F_POWER_TAG "SMMU GR0-RO\n");
	ret = j706f_snapshot_gr0(m->gr0, &m->first);
	if (ret) {
		pr_err(J706F_POWER_TAG "SMMU REJECT %d\n", ret);
		return ret;
	}

#ifdef CONFIG_TB_J706F_HANDOFF_RAM
	m->smmu = smmu;
	smmu->base = base;
	smmu->ioaddr = res->start;
	/* Full aperture verified at ROW handoff. Only GR0 is CPU-mapped. */
	smmu->numpage = SZ_1M;
	ret = j706f_configure(smmu);
	if (!ret)
		ret = j706f_import(smmu, &m->first);
	if (!ret)
		ret = j706f_verify(smmu, &m->first);
	if (ret) {
		pr_err(J706F_POWER_TAG "HANDOFF REJECT %d\n", ret);
		return ret;
	}
	platform_set_drvdata(pdev, smmu);
	pr_info(J706F_POWER_TAG "HANDOFF READY\n");
#endif

	m->reboot.notifier_call = j706f_smmu_recheck;
	ret = devm_register_reboot_notifier(dev, &m->reboot);
#ifdef CONFIG_TB_J706F_MDP_RAM
	if (!ret)
		ret = j706f_mdp_register(smmu);
#endif
	return ret;
}

#ifndef CONFIG_TB_J706F_HANDOFF_RAM
static const struct of_device_id j706f_smmu_match[] = {
	{ .compatible = "lenovo,tb-j706f-smmu-monitor" },
	{}
};

static struct platform_driver j706f_smmu_driver = {
	.driver = {
		.name = "j706f-smmu-monitor",
		.of_match_table = j706f_smmu_match,
		.suppress_bind_attrs = true,
	},
	.probe = j706f_smmu_probe,
};
builtin_platform_driver(j706f_smmu_driver);
#endif
