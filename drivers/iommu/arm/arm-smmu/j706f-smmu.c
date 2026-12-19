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

#include "arm-smmu.h"

#define ROW_GROUPS	79
#define ROW_CB_LIMIT	80
#define ROW_MDP_ID	0x800
#define ROW_MDP_MASK	0x440

struct j706f_snapshot {
	u32 id0, id1, id2, cr0;
	u32 smr[ROW_GROUPS];
	u32 s2cr[ROW_GROUPS];
};

struct j706f_monitor {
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

static int j706f_smmu_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	pgprot_t prot = pgprot_device(PAGE_KERNEL_RO);
	struct j706f_monitor *m;
	struct resource *res;
	void __iomem *base;
	int ret;

	BUILD_BUG_ON(PAGE_SIZE != SZ_4K);
	BUILD_BUG_ON(ARM_SMMU_GR0_S2CR(ROW_GROUPS - 1) + sizeof(u32) > SZ_4K);
	BUILD_BUG_ON(IS_ENABLED(CONFIG_IOMMU_SUPPORT) || IS_ENABLED(CONFIG_ARM_SMMU));

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start != 0x15000000 || resource_size(res) != SZ_4K ||
	    !of_machine_is_compatible("lenovo,tb-j706f-smmu"))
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

	m->reboot.notifier_call = j706f_smmu_recheck;
	return devm_register_reboot_notifier(dev, &m->reboot);
}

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
