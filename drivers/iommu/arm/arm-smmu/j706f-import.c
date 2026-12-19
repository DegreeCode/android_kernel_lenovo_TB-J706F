// SPDX-License-Identifier: GPL-2.0-only
/*
 * ROW boot context handoff for the 6.18 ARM SMMU driver. The firmware
 * reference remains held until reboot. There are no DMA clients here.
 */
#include <linux/bitmap.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <soc/qcom/j706f-diag.h>

#include "j706f-boot.h"

static u16 row_mask(u32 smr)
{
	return FIELD_GET(ARM_SMMU_SMR_MASK, smr & ~ARM_SMMU_SMR_VALID);
}

static bool row_layout(const struct arm_smmu_device *smmu, const struct j706f_snapshot *s)
{
	return smmu->smrs && smmu->s2crs && smmu->num_mapping_groups == ROW_GROUPS &&
		smmu->num_mapping_groups == FIELD_GET(ARM_SMMU_ID0_NUMSMRG, s->id0) &&
		smmu->num_context_banks == FIELD_GET(ARM_SMMU_ID1_NUMCB, s->id1) &&
		smmu->num_context_banks && smmu->num_context_banks <= ROW_CB_LIMIT &&
		smmu->num_s2_context_banks <= smmu->num_context_banks &&
		!(s->cr0 & ARM_SMMU_sCR0_CLIENTPD) &&
		!((s->id0 & ARM_SMMU_ID0_EXIDS) && (s->cr0 & ARM_SMMU_sCR0_EXIDENABLE));
}

int j706f_import(struct arm_smmu_device *smmu, const struct j706f_snapshot *s)
{
	unsigned int i, j, count = 0;

	/* Probe owns this fresh device. Validate the whole input before publishing it. */
	if (!row_layout(smmu, s))
		return -EINVAL;
	if (!bitmap_empty(smmu->context_map, ARM_SMMU_MAX_CBS))
		return -EBUSY;

	for (i = 0; i < ROW_GROUPS; i++) {
		u32 smr = s->smr[i], route = s->s2cr[i];

		if (smmu->smrs[i].valid || smmu->smrs[i].pinned || smmu->s2crs[i].count ||
		    smmu->s2crs[i].group || smmu->s2crs[i].type != S2CR_TYPE_FAULT)
			return -EBUSY;

		if (!(smr & ARM_SMMU_SMR_VALID))
			continue;
		if (FIELD_GET(ARM_SMMU_S2CR_TYPE, route) != S2CR_TYPE_TRANS ||
		    FIELD_GET(ARM_SMMU_S2CR_CBNDX, route) >= smmu->num_context_banks)
			return -EINVAL;

		for (j = 0; j < i; j++) {
			u32 prev = s->smr[j];

			if ((prev & ARM_SMMU_SMR_VALID) &&
			    !((smr ^ prev) & ARM_SMMU_SMR_ID & ~(row_mask(smr) | row_mask(prev))))
				return -EINVAL;
		}
		count++;
	}
	if (!count)
		return -ENODATA;

	for (i = 0; i < ROW_GROUPS; i++) {
		u32 smr = s->smr[i], route = s->s2cr[i];
		u8 cb = FIELD_GET(ARM_SMMU_S2CR_CBNDX, route);

		if (!(smr & ARM_SMMU_SMR_VALID))
			continue;
		smmu->smrs[i] = (struct arm_smmu_smr) {
			.id = FIELD_GET(ARM_SMMU_SMR_ID, smr),
			.mask = row_mask(smr),
			.valid = true,
			.pinned = true,
		};
		smmu->s2crs[i] = (struct arm_smmu_s2cr) {
			.type = S2CR_TYPE_TRANS,
			.privcfg = FIELD_GET(ARM_SMMU_S2CR_PRIVCFG, route),
			.cbndx = cb,
			.count = 1,
		};
		__set_bit(cb, smmu->context_map);
	}
	return 0;
}

/* Verify the real stream lookup and exercise the allocator on a private copy. */
int j706f_verify(struct arm_smmu_device *smmu, const struct j706f_snapshot *s)
{
	DECLARE_BITMAP(reserved, ARM_SMMU_MAX_CBS);
	unsigned int i, inherited = 0, banks, free = 0, mdp = 0;
	int slot;

	if (!row_layout(smmu, s))
		return -EINVAL;

	bitmap_zero(reserved, ARM_SMMU_MAX_CBS);
	for (i = 0; i < ROW_GROUPS; i++) {
		const struct arm_smmu_smr *smr = &smmu->smrs[i];
		const struct arm_smmu_s2cr *r = &smmu->s2crs[i];
		u32 raw = s->s2cr[i];

		if (r->group)
			return -EINVAL;
		if (!(s->smr[i] & ARM_SMMU_SMR_VALID)) {
			if (smr->valid || smr->pinned || r->count || r->type != S2CR_TYPE_FAULT)
				return -EINVAL;
			continue;
		}
		if (!smr->valid || !smr->pinned || r->count != 1 ||
		    smr->id != FIELD_GET(ARM_SMMU_SMR_ID, s->smr[i]) ||
		    smr->mask != row_mask(s->smr[i]) ||
		    r->type != S2CR_TYPE_TRANS || r->type != FIELD_GET(ARM_SMMU_S2CR_TYPE, raw) ||
		    r->privcfg != FIELD_GET(ARM_SMMU_S2CR_PRIVCFG, raw) ||
		    r->cbndx != FIELD_GET(ARM_SMMU_S2CR_CBNDX, raw) ||
		    r->cbndx >= smmu->num_context_banks ||
		    j706f_lookup(smmu, smr->id, smr->mask) != i)
			return -EINVAL;

		if (!((smr->id ^ ROW_MDP_ID) & ~(smr->mask | ROW_MDP_MASK)))
			mdp++;
		__set_bit(r->cbndx, reserved);
		inherited++;
	}
	if (!inherited || !bitmap_equal(reserved, smmu->context_map, ARM_SMMU_MAX_CBS))
		return -EINVAL;

	banks = bitmap_weight(reserved, smmu->num_context_banks);
	while ((slot = __arm_smmu_alloc_bitmap(reserved, 0, smmu->num_context_banks)) >= 0) {
		if (test_bit(slot, smmu->context_map) || ++free > smmu->num_context_banks)
			return -EINVAL;
	}
	if (slot != -ENOSPC || banks + free != smmu->num_context_banks)
		return -EINVAL;

	if (!of_machine_is_compatible("linux,dummy-virt"))
		pr_info(J706F_POWER_TAG "HANDOFF routes=%u pinned=%u banks=%u free=%u mdp=%u\n",
			inherited, inherited, banks, free, mdp);
	return 0;
}

/* Run the same discovery, import and lookup code on RAM only in QEMU. */
static int __init j706f_mock_handoff(void)
{
	struct arm_smmu_device *smmu;
	struct j706f_snapshot *s;
	struct device *dev;
	u32 *id;
	int ret = -ENOMEM;

	if (!of_machine_is_compatible("linux,dummy-virt"))
		return 0;
	dev = root_device_register("j706f-handoff-fixture");
	if (IS_ERR(dev))
		return PTR_ERR(dev);
	smmu = devm_kzalloc(dev, sizeof(*smmu), GFP_KERNEL);
	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	id = devm_kzalloc(dev, SZ_4K, GFP_KERNEL);
	if (!smmu || !s || !id)
		goto out;

	smmu->dev = dev;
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
	ret = j706f_configure(smmu);
	if (ret)
		goto out;

	ret = -EINVAL;
	if (j706f_import(smmu, s) != -ENODATA)
		goto out;
	s->smr[0] = ARM_SMMU_SMR_VALID | ROW_MDP_ID | (ROW_MDP_MASK << 16);
	s->s2cr[0] = 3;
	s->smr[15] = ARM_SMMU_SMR_VALID | 5;
	s->s2cr[15] = 3 | FIELD_PREP(ARM_SMMU_S2CR_PRIVCFG, S2CR_PRIVCFG_PRIV);
	s->smr[78] = ARM_SMMU_SMR_VALID | 0x200;
	s->s2cr[78] = 61;
	if (j706f_import(smmu, s) != -EINVAL || smmu->smrs[0].valid)
		goto out;
	s->s2cr[78] = 60;
	s->smr[78] = ARM_SMMU_SMR_VALID | (ROW_MDP_ID | 0x40);
	if (j706f_import(smmu, s) != -EINVAL || smmu->s2crs[0].count)
		goto out;
	s->smr[78] = ARM_SMMU_SMR_VALID | 0x200;
	if (j706f_import(smmu, s) || j706f_verify(smmu, s) ||
	    bitmap_weight(smmu->context_map, ARM_SMMU_MAX_CBS) != 2 ||
	    j706f_lookup(smmu, ROW_MDP_ID | 0x40, 0) != 0 ||
	    j706f_lookup(smmu, 0x200, 0) != 78 ||
	    j706f_import(smmu, s) != -EBUSY)
		goto out;
	__clear_bit(3, smmu->context_map);
	if (!j706f_verify(smmu, s))
		goto out;
	__set_bit(3, smmu->context_map);
	smmu->s2crs[15].count++;
	if (!j706f_verify(smmu, s))
		goto out;
	smmu->s2crs[15].count--;
	ret = j706f_verify(smmu, s);
out:
	root_device_unregister(dev);
	if (ret)
		pr_err(J706F_POWER_TAG "HANDOFF VM-FAIL\n");
	else
		pr_info(J706F_POWER_TAG "HANDOFF VM-PASS\n");
	return ret;
}
late_initcall_sync(j706f_mock_handoff);
