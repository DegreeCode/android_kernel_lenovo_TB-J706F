// SPDX-License-Identifier: GPL-2.0-only
/*
 * Isolated MDSS client for the ROW boot mapping. The platform domain
 * represents firmware-owned translations. No map or unmap methods.
 */
#include <linux/bitmap.h>
#include <linux/iommu.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <soc/qcom/j706f-diag.h>

#include "j706f-boot.h"

enum mdp_owner {
	MDP_FIRMWARE,
	MDP_HELD,
	MDP_CLIENT,
};

struct mdp_link {
	struct arm_smmu_device *smmu;
	struct arm_smmu_smr match;
	struct arm_smmu_s2cr route;
	DECLARE_BITMAP(banks, ARM_SMMU_MAX_CBS);
	unsigned int slot;
	enum mdp_owner owner;
	struct device *client;
	bool bound;
	bool registered;
	struct notifier_block restart;
};

/* One provider and one endpoint in each of the two isolated trees. */
static struct mdp_link mdp;
static struct iommu_domain mdp_domain;

static int mdp_select(struct mdp_link *link, struct arm_smmu_device *smmu)
{
	unsigned int i, found = ROW_GROUPS;

	if (smmu->num_mapping_groups != ROW_GROUPS)
		return -EINVAL;
	for (i = 0; i < ROW_GROUPS; i++) {
		const struct arm_smmu_smr *m = &smmu->smrs[i];
		const struct arm_smmu_s2cr *r = &smmu->s2crs[i];

		if (!m->valid || ((m->id ^ ROW_MDP_ID) & ~(m->mask | ROW_MDP_MASK)))
			continue;

		/* Accept only a single inherited route entirely inside the MDSS set. */
		if (found != ROW_GROUPS || (m->mask & ~ROW_MDP_MASK) ||
		    !m->pinned || r->type != S2CR_TYPE_TRANS || r->count != 1 || r->group ||
		    r->cbndx >= smmu->num_context_banks || !test_bit(r->cbndx, smmu->context_map) ||
		    j706f_lookup(smmu, m->id, m->mask) != i)
			return -EINVAL;
		found = i;
	}
	if (found == ROW_GROUPS)
		return -ENOENT;
	link->smmu = smmu;
	link->slot = found;
	link->match = smmu->smrs[found];
	link->route = smmu->s2crs[found];
	bitmap_copy(link->banks, smmu->context_map, ARM_SMMU_MAX_CBS);
	return 0;
}

static bool mdp_intact(const struct mdp_link *link)
{
	const struct arm_smmu_device *smmu = link->smmu;
	const struct arm_smmu_smr *m = &smmu->smrs[link->slot];
	const struct arm_smmu_s2cr *r = &smmu->s2crs[link->slot];

	return m->valid && m->id == link->match.id && m->mask == link->match.mask &&
		m->pinned == (link->owner != MDP_CLIENT) &&
		r->type == S2CR_TYPE_TRANS && r->privcfg == link->route.privcfg &&
		r->cbndx == link->route.cbndx && r->count == (link->owner == MDP_HELD ? 2 : 1) &&
		bitmap_equal(link->banks, smmu->context_map, ARM_SMMU_MAX_CBS);
}

/* All transitions run under stream_map_mutex. Retain at least one reference. */
static int mdp_hold(struct mdp_link *link)
{
	if (link->owner != MDP_FIRMWARE || !mdp_intact(link))
		return -EINVAL;
	link->smmu->s2crs[link->slot].count++;
	link->owner = MDP_HELD;
	return 0;
}

static int mdp_transfer(struct mdp_link *link)
{
	if (link->owner != MDP_HELD || !mdp_intact(link))
		return -EINVAL;
	link->smmu->smrs[link->slot].pinned = false;
	link->smmu->s2crs[link->slot].count--;
	link->owner = MDP_CLIENT;
	return 0;
}

static int mdp_return(struct mdp_link *link)
{
	struct arm_smmu_s2cr *r = &link->smmu->s2crs[link->slot];

	if (link->owner == MDP_FIRMWARE || !mdp_intact(link))
		return -EINVAL;
	if (link->owner == MDP_CLIENT) {
		r->count++;
		link->smmu->smrs[link->slot].pinned = true;
	}
	r->group = NULL;
	r->count--;
	link->owner = MDP_FIRMWARE;
	return 0;
}

static struct iommu_device *mdp_probe_device(struct device *dev)
{
	struct iommu_fwspec *fw = dev_iommu_fwspec_get(dev);
	struct arm_smmu_device *smmu = mdp.smmu;
	int ret;

	if (!smmu || !fw || fw->iommu_fwnode != dev_fwnode(smmu->dev) ||
	    fw->num_ids != 1 || FIELD_GET(ARM_SMMU_SMR_ID, fw->ids[0]) != ROW_MDP_ID ||
	    FIELD_GET(ARM_SMMU_SMR_MASK, fw->ids[0]) != ROW_MDP_MASK)
		return ERR_PTR(-ENODEV);

	mutex_lock(&smmu->stream_map_mutex);
	ret = mdp_hold(&mdp);
	if (!ret) {
		mdp.client = dev;
		dev_iommu_priv_set(dev, &mdp);
		pr_info(J706F_POWER_TAG "MDP HOLD refs=2\n");
	}
	mutex_unlock(&smmu->stream_map_mutex);
	return ret ? ERR_PTR(ret) : &smmu->iommu;
}

static int mdp_attach(struct iommu_domain *domain, struct device *dev)
{
	struct mdp_link *link = dev_iommu_priv_get(dev);
	int ret;

	if (domain != &mdp_domain || link != &mdp || link->client != dev || !dev->iommu_group)
		return -EINVAL;
	mutex_lock(&link->smmu->stream_map_mutex);
	ret = mdp_transfer(link);
	if (!ret) {
		link->smmu->s2crs[link->slot].group = dev->iommu_group;
		pr_info(J706F_POWER_TAG "MDP CLIENT refs=1\n");
	}
	mutex_unlock(&link->smmu->stream_map_mutex);
	return ret;
}

static void mdp_release(struct device *dev)
{
	struct mdp_link *link = dev_iommu_priv_get(dev);

	if (link != &mdp || link->client != dev)
		return;
	mutex_lock(&link->smmu->stream_map_mutex);
	if (mdp_return(link))
		pr_err(J706F_POWER_TAG "MDP RETURN-FAIL\n");
	else
		pr_info(J706F_POWER_TAG "MDP FIRMWARE refs=1\n");
	link->client = NULL;
	link->bound = false;
	dev_iommu_priv_set(dev, NULL);
	mutex_unlock(&link->smmu->stream_map_mutex);
}

static const struct iommu_domain_ops mdp_domain_ops = {
	.attach_dev = mdp_attach,
};

static struct iommu_domain mdp_domain = {
	.type = IOMMU_DOMAIN_PLATFORM,
	.ops = &mdp_domain_ops,
};

static const struct iommu_ops mdp_ops = {
	.of_xlate = j706f_mdp_xlate,
	.probe_device = mdp_probe_device,
	.device_group = generic_device_group,
	.default_domain = &mdp_domain,
	.release_device = mdp_release,
};

static bool mdp_connected(struct device *dev)
{
	struct mdp_link *link = dev_iommu_priv_get(dev);

	return link == &mdp && link->client == dev && dev->iommu_group &&
		iommu_get_domain_for_dev(dev) == &mdp_domain && link->owner == MDP_CLIENT &&
		link->smmu->s2crs[link->slot].group == dev->iommu_group && mdp_intact(link);
}

#ifdef CONFIG_TB_J706F_KMS_RAM
bool j706f_mdp_ready(struct platform_device *pdev)
{
	return mdp.bound && mdp.match.mask == ROW_MDP_MASK && mdp_connected(&pdev->dev);
}

#include "j706f-identity.h"
#endif

static int mdss_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *res;

	if (!of_machine_is_compatible("linux,dummy-virt")) {
		res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
		if (!res || res->start != 0xae00000 || resource_size(res) != SZ_4K)
			return -ENODEV;
	}
	if (!mdp_connected(dev))
		return -ENODEV;
#ifdef CONFIG_TB_J706F_SPLASH_RAM
	if (mdp.match.mask != ROW_MDP_MASK || j706f_splash_acquire(pdev))
		return -ENODEV;
#endif
	mdp.bound = true;
	pr_info(J706F_POWER_TAG "MDP LINKED\n");
#ifdef CONFIG_TB_J706F_KMS_RAM
	if (j706f_kms_register(pdev))
		pr_err(J706F_POWER_TAG "KMS REGISTER-FAIL\n");
#endif
	return 0;
}

static const struct of_device_id mdss_match[] = {
	{ .compatible = "lenovo,tb-j706f-mdss-handoff" },
	{ .compatible = "lenovo,j706f-mdp-fixture" },
	{}
};

static struct platform_driver mdss_driver = {
	.driver = {
		.name = "j706f-mdss-handoff",
		.of_match_table = mdss_match,
		.suppress_bind_attrs = true,
	},
	.probe = mdss_probe,
};

static int __init mdss_init(void)
{
	return platform_driver_register(&mdss_driver);
}
late_initcall(mdss_init);

static void mdp_unregister(void *data)
{
	struct mdp_link *link = data;
	struct iommu_device *iommu = &link->smmu->iommu;

	if (!link->registered)
		return;
	link->registered = false;
	if (link->bound && link->client)
		device_release_driver(link->client);
	iommu_device_unregister(iommu);
	iommu_device_sysfs_remove(iommu);
}

static int mdp_restart(struct notifier_block *nb, unsigned long event, void *data)
{
	struct mdp_link *link = container_of(nb, struct mdp_link, restart);
	bool ok;

	if (event != SYS_RESTART)
		return NOTIFY_DONE;
	ok = link->bound && link->client && mdp_connected(link->client);
	mdp_unregister(link);
	if (ok && !link->client && link->owner == MDP_FIRMWARE && mdp_intact(link) &&
	    !link->smmu->s2crs[link->slot].group)
		pr_info(J706F_POWER_TAG "MDP RESTORED\n");
	else
		pr_err(J706F_POWER_TAG "MDP RESTORE-FAIL\n");
	return NOTIFY_DONE;
}

int j706f_mdp_register(struct arm_smmu_device *smmu)
{
	struct device *dev = smmu->dev;
	int ret;

	if (mdp.smmu)
		return -EBUSY;
	ret = mdp_select(&mdp, smmu);
	if (ret)
		return ret;

	pr_info(J706F_POWER_TAG "MDP MATCH %s\n",
		mdp.match.mask == ROW_MDP_MASK ? "exact" : "subset");
	ret = iommu_device_sysfs_add(&smmu->iommu, dev, NULL, "j706f-mdp");
	if (ret)
		return ret;
	ret = iommu_device_register(&smmu->iommu, &mdp_ops, dev);
	if (ret) {
		iommu_device_sysfs_remove(&smmu->iommu);
		return ret;
	}
	mdp.registered = true;
	ret = devm_add_action_or_reset(dev, mdp_unregister, &mdp);
	if (ret)
		return ret;
	/* Restore firmware ownership before the GR0 comparison at priority 0. */
	mdp.restart.priority = 100;
	mdp.restart.notifier_call = mdp_restart;
	return devm_register_reboot_notifier(dev, &mdp.restart);
}

int j706f_mdp_fixture(struct arm_smmu_device *smmu)
{
	struct device *dev = smmu->dev;
	struct j706f_snapshot *s;
	u32 *id;
	int ret;

	if (!of_machine_is_compatible("linux,dummy-virt"))
		return -ENODEV;
	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	id = devm_kzalloc(dev, SZ_4K, GFP_KERNEL);
	if (!s || !id)
		return -ENOMEM;
	smmu->model = ARM_MMU500;
	smmu->version = ARM_SMMU_V2;
	smmu->numpage = SZ_1M;
	smmu->base = (__force void __iomem *)id;
	s->id0 = ARM_SMMU_ID0_S1TS | ARM_SMMU_ID0_SMS | ROW_GROUPS |
		 FIELD_PREP(ARM_SMMU_ID0_NUMSIDB, 15);
	s->id1 = FIELD_PREP(ARM_SMMU_ID1_NUMPAGENDXB, 6) | 61;
	s->id2 = ARM_SMMU_ID2_PTFS_4K;
	id[ARM_SMMU_GR0_ID0 / 4] = s->id0;
	id[ARM_SMMU_GR0_ID1 / 4] = s->id1;
	id[ARM_SMMU_GR0_ID2 / 4] = s->id2;
	s->smr[2] = ARM_SMMU_SMR_VALID | ROW_MDP_ID | (ROW_MDP_MASK << 16);
	s->s2cr[2] = 3;
	s->smr[78] = ARM_SMMU_SMR_VALID | 7;
	s->s2cr[78] = 3;
#ifdef CONFIG_TB_J706F_KMS_RAM
	/* The KMS identity check also reads the live stream entries in GR0. */
	id[ARM_SMMU_GR0_SMR(2) / 4] = s->smr[2];
	id[ARM_SMMU_GR0_S2CR(2) / 4] = s->s2cr[2];
	id[ARM_SMMU_GR0_SMR(78) / 4] = s->smr[78];
	id[ARM_SMMU_GR0_S2CR(78) / 4] = s->s2cr[78];
#endif
	ret = j706f_configure(smmu);
	if (!ret)
		ret = j706f_import(smmu, s);
	if (!ret)
		ret = j706f_verify(smmu, s);
	if (ret)
		return ret;
	return j706f_mdp_register(smmu);
}
