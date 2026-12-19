/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_RSC_H
#define J706F_RSC_H

#include <soc/qcom/j706f-diag.h>
#include <soc/qcom/j706f-rpmh.h>
#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
#include <soc/qcom/j706f-rsc-rails.h>
#endif

/* Compare the firmware's enabled command words privately. Never infer a
 * current vote from an inactive slot, command register or completion IRQ.
 */
struct j706f_tcs_image {
	u32 enable, wait;
	u32 command[MAX_CMDS_PER_TCS][3];
};

static struct {
	struct rsc_drv *drv;
	struct device *ready;
	const struct tcs_request *pending;
	struct j706f_tcs_image firmware[6];
	struct j706f_rsc_status status;
	u32 xo, denied, reason, id, cfg;
#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
	struct j706f_rsc_rails rails;
	u32 bases[3], addresses[2][MAX_CMDS_PER_TCS], after_first;
	bool saved, compared, classified;
#endif
} row_rsc;

static struct platform_driver rpmh_driver;

static int j706f_rsc_deny(u32 stage)
{
	if (!cmpxchg(&row_rsc.denied, 0, stage))
		pr_err(J706F_POWER_TAG "RSC DENIED stage=%u\n", stage);
	return -EPERM;
}

enum j706f_rsc_source {
	RSC_VALID, RSC_RESOURCE, RSC_DUPLICATE, RSC_APERTURE, RSC_REVISION,
	RSC_GEOMETRY, RSC_GROUPS, RSC_PARSE, RSC_IRQ,
};

static int j706f_rsc_check(enum j706f_rsc_source source)
{
	pr_info("J706F-RSC-CHECK source=%u major=%u minor=%u ncpt=%u capacity=%u\n",
		source, (row_rsc.id >> MAJOR_VER_SHIFT) & MAJOR_VER_MASK,
		(row_rsc.id >> MINOR_VER_SHIFT) & MINOR_VER_MASK,
		(row_rsc.cfg >> DRV_NCPT_SHIFT) & DRV_NCPT_MASK,
		(row_rsc.cfg >> (DRV_NUM_TCS_SHIFT * 2)) & DRV_NUM_TCS_MASK);
	return source ? j706f_rsc_deny(1) : 0;
}

/* Keep the first subsequent admission failure separate from the layout. */
static bool j706f_rsc_reject(u32 reason)
{
	if (!cmpxchg(&row_rsc.reason, 0, reason))
		pr_info("J706F-RSC-CHECK reason=%u\n", reason);
	return false;
}

bool j706f_rsc_verified(const struct device *rsc)
{
	/* Pair with publication after the pre-IRQ snapshot and driver setup. */
	return rsc && smp_load_acquire(&row_rsc.ready) == rsc &&
		dev_get_drvdata(rsc) == row_rsc.drv && !READ_ONCE(row_rsc.denied);
}

static bool j706f_rsc_resource(struct platform_device *pdev, const struct rsc_drv *drv)
{
	struct device_node *node __free(device_node) = of_find_node_by_path("/soc@0/rsc@18200000");
	const struct resource *res;

	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-rpmh") ||
#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
	    !of_machine_is_compatible("lenovo,tb-j706f-touch-votes") ||
	    !of_machine_is_compatible("lenovo,tb-j706f-touch-bob") ||
#endif
	    !node || pdev->dev.of_node != node || !of_device_is_available(node) ||
	    !of_device_is_compatible(node, "qcom,rpmh-rsc") || drv->id != 2)
		return false;
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "drv-2");
	return res && res->start == 0x18220000 && resource_size(res) == SZ_64K;
}

/* SM7150 APPS RSC 1.1 uses the same offsets as the ROW mailbox driver.
 * Recheck the complete hardware words, including bits outside the fields
 * used to choose the kernel's pre-v3 register table.
 */
static enum j706f_rsc_source j706f_rsc_identity(const struct rsc_drv *drv)
{
	u32 ncpt = (row_rsc.cfg >> DRV_NCPT_SHIFT) & DRV_NCPT_MASK;

#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
	if (drv->ver.major != 1 || drv->ver.minor != 1)
		return RSC_REVISION;
	if (ncpt != 16 || ((row_rsc.cfg >> (DRV_NUM_TCS_SHIFT * 2)) & DRV_NUM_TCS_MASK) != 8)
		return RSC_GEOMETRY;
#endif
	if (!drv->ver.major || drv->ver.major > 3 ||
	    (drv->ver.major == 1 && drv->ver.minor != 1) ||
	    drv->regs != (drv->ver.major == 3 ? rpmh_rsc_reg_offset_ver_3_0 :
					      rpmh_rsc_reg_offset_ver_2_7) ||
	    row_rsc.id == U32_MAX || readl_relaxed(drv->base + RSC_DRV_ID) != row_rsc.id ||
	    ((row_rsc.id >> MAJOR_VER_SHIFT) & MAJOR_VER_MASK) != drv->ver.major ||
	    ((row_rsc.id >> MINOR_VER_SHIFT) & MINOR_VER_MASK) != drv->ver.minor)
		return RSC_REVISION;
	if (row_rsc.cfg == U32_MAX || !ncpt || ncpt > MAX_CMDS_PER_TCS ||
	    ((row_rsc.cfg >> (DRV_NUM_TCS_SHIFT * 2)) & DRV_NUM_TCS_MASK) < 8 ||
	    readl_relaxed(drv->base + drv->regs[DRV_PRNT_CHLD_CONFIG]) != row_rsc.cfg)
		return RSC_GEOMETRY;
	return RSC_VALID;
}

static enum j706f_rsc_source j706f_rsc_layout(struct platform_device *pdev, struct rsc_drv *drv)
{
	static const struct {
		u32 offset, count, mask;
	} layout[] = {
		[ACTIVE_TCS] = { 0, 2, 3 }, [SLEEP_TCS] = { 2, 3, 0x1c },
		[WAKE_TCS] = { 5, 3, 0xe0 }, [CONTROL_TCS] = { 0, 1, 0 },
	};
	enum j706f_rsc_source source;
	unsigned int i;
	u32 ncpt;

	if (!j706f_rsc_resource(pdev, drv))
		return RSC_RESOURCE;
	if (!drv->base || drv->tcs_base != drv->base + 0xd00)
		return RSC_APERTURE;
	source = j706f_rsc_identity(drv);
	if (source)
		return source;
	ncpt = (row_rsc.cfg >> DRV_NCPT_SHIFT) & DRV_NCPT_MASK;
	if (drv->num_tcs != 8)
		return RSC_GROUPS;
	for (i = 0; i < ARRAY_SIZE(layout); i++) {
		const struct tcs_group *g = &drv->tcs[i];

		if (g->drv != drv || g->type != i || g->ncpt != ncpt ||
		    g->offset != layout[i].offset || g->num_tcs != layout[i].count ||
		    g->mask != layout[i].mask)
			return RSC_GROUPS;
	}
	return RSC_VALID;
}

static bool j706f_rsc_firmware(struct rsc_drv *drv, bool save)
{
	static const unsigned int fields[] = {
		RSC_DRV_CMD_MSGID, RSC_DRV_CMD_ADDR, RSC_DRV_CMD_DATA,
	};
	unsigned int i, j, k;
	u32 ncpt = row_rsc.status.ncpt, sleep = 0, wake = 0;

	if (!ncpt || ncpt > MAX_CMDS_PER_TCS)
		return j706f_rsc_reject(8);
	for (i = 2; i < 8; i++) {
		struct j706f_tcs_image sample = {};
		struct j706f_tcs_image *original = &row_rsc.firmware[i - 2];

		sample.enable = read_tcs_reg(drv, drv->regs[RSC_DRV_CMD_ENABLE], i);
		sample.wait = read_tcs_reg(drv, drv->regs[RSC_DRV_CMD_WAIT_FOR_CMPL], i);
		if ((sample.enable | sample.wait) & ~GENMASK(ncpt - 1, 0))
			return j706f_rsc_reject(9);
		for (j = 0; j < ncpt; j++) {
			if (!(sample.enable & BIT(j)))
				continue;
			for (k = 0; k < ARRAY_SIZE(fields); k++)
				sample.command[j][k] =
					read_tcs_cmd(drv, drv->regs[fields[k]], i, j);
		}
		if (sample.enable != read_tcs_reg(drv, drv->regs[RSC_DRV_CMD_ENABLE], i) ||
		    sample.wait != read_tcs_reg(drv, drv->regs[RSC_DRV_CMD_WAIT_FOR_CMPL], i))
			return j706f_rsc_reject(10);
		if (save)
			*original = sample;
		else if (memcmp(original, &sample, sizeof(sample)))
			return j706f_rsc_reject(11);
		if (sample.enable) {
			if (i < 5)
				sleep |= BIT(i - 2);
			else
				wake |= BIT(i - 5);
		}
	}
	row_rsc.status.sleep = sleep;
	row_rsc.status.wake = wake;
	return true;
}

/* Active slots must be quiet before IRQ enable too. Masked SLEEP/WAKE
 * completions belong to firmware and remain unacknowledged.
 */
static u32 j706f_rsc_pending(const struct rsc_drv *drv, u32 pending)
{
	u32 enabled = read_tcs_reg(drv, drv->regs[RSC_DRV_IRQ_ENABLE], 0);

	return pending & (3U | enabled);
}

/* The stock tcs_is_free() requires a nonzero STATUS as well as a free
 * software slot. A previous AMC control setting alone does not mean busy.
 */
static bool j706f_rsc_quiet(struct rsc_drv *drv, bool armed)
{
	u32 idle = 0;
	unsigned int i;

	if (j706f_rsc_identity(drv))
		return j706f_rsc_reject(8);
	if (!bitmap_empty(drv->tcs_in_use, MAX_TCS_NR))
		return j706f_rsc_reject(2);
	if (j706f_rsc_pending(drv, read_tcs_reg(drv, drv->regs[RSC_DRV_IRQ_STATUS], 0)))
		return j706f_rsc_reject(3);
	if (armed && read_tcs_reg(drv, drv->regs[RSC_DRV_IRQ_ENABLE], 0) != 3)
		return j706f_rsc_reject(4);
	for (i = 0; i < 2; i++) {
		u32 status = read_tcs_reg(drv, drv->regs[RSC_DRV_STATUS], i);

		if (!status || status == U32_MAX)
			j706f_rsc_reject(5);
		else if (read_tcs_reg(drv, drv->regs[RSC_DRV_CMD_ENABLE], i))
			j706f_rsc_reject(6);
		else if (read_tcs_reg(drv, drv->regs[RSC_DRV_CMD_WAIT_FOR_CMPL], i))
			j706f_rsc_reject(7);
		else
			idle |= BIT(i);
	}
	row_rsc.status.idle = idle;
	if (j706f_rsc_pending(drv, read_tcs_reg(drv, drv->regs[RSC_DRV_IRQ_STATUS], 0)))
		return j706f_rsc_reject(3);
	return idle == 3;
}

#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
/* The VRM blocks contain four word addresses. Do not normalize malformed
 * high bits or unaligned values into a match.
 */
static u32 j706f_rail_mask(u32 addr)
{
	unsigned int i;

	if (addr >> 16 != CMD_DB_HW_VRM || !IS_ALIGNED(addr, sizeof(u32)))
		return 0;
	for (i = 0; i < ARRAY_SIZE(row_rsc.bases); i++)
		if (cmd_db_match_resource_addr(row_rsc.bases[i], addr))
			return BIT(i);
	return 0;
}

static bool j706f_rail_resources(bool save)
{
	static const char * const names[] = { "bobc1", "ldoc7", "ldoc11" };
	unsigned int i, j;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		u32 base = cmd_db_read_addr(names[i]);

		if (base >> 16 != CMD_DB_HW_VRM || !IS_ALIGNED(base, 16) ||
		    cmd_db_read_slave_id(names[i]) != CMD_DB_HW_VRM)
			return false;
		for (j = 0; j < i; j++)
			if (base == row_rsc.bases[j])
				return false;
		if (save)
			row_rsc.bases[i] = base;
		else if (row_rsc.bases[i] != base)
			return false;
	}
	return true;
}

/* Sample only CMD_ADDR in the two idle ACTIVE slots. Never inspect residual
 * data or issue an RPMh read. The XO command can replace only slot 0 word 0.
 */
static bool j706f_rail_addresses(struct rsc_drv *drv, bool save, bool after)
{
	struct j706f_rsc_rails *s = &row_rsc.rails;
	u32 sample[2][MAX_CMDS_PER_TCS], mask = 0;
	unsigned int pass, i, j;

	if (!j706f_rsc_quiet(drv, !save))
		return false;
	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < ARRAY_SIZE(sample); i++) {
			for (j = 0; j < MAX_CMDS_PER_TCS; j++) {
				u32 addr = read_tcs_cmd(drv, drv->regs[RSC_DRV_CMD_ADDR], i, j);

				if (addr == U32_MAX || (pass && sample[i][j] != addr))
					return false;
				if (!save && (!after || i || j) && row_rsc.addresses[i][j] != addr)
					return false;
				sample[i][j] = addr;
				mask |= j706f_rail_mask(addr);
			}
		}
		if (!j706f_rsc_quiet(drv, !save))
			return false;
	}
	if (save) {
		memcpy(row_rsc.addresses, sample, sizeof(sample));
		s->before = mask;
		s->overwritten = j706f_rail_mask(sample[0][0]);
		for (i = 0; i < ARRAY_SIZE(row_rsc.firmware); i++) {
			const struct j706f_tcs_image *f = &row_rsc.firmware[i];
			u32 *set = i < 3 ? &s->sleep : &s->wake;

			for (j = 0; j < MAX_CMDS_PER_TCS; j++)
				if (f->enable & BIT(j))
					*set |= j706f_rail_mask(f->command[j][1]);
		}
	} else if (after) {
		if ((sample[0][0] && sample[0][0] != row_rsc.xo) ||
		    (row_rsc.compared && row_rsc.after_first != sample[0][0]) ||
		    (mask | s->overwritten) != s->before)
			return false;
		row_rsc.after_first = sample[0][0];
		row_rsc.compared = true;
		s->after = mask;
	}
	return true;
}
#endif

static void j706f_rsc_release(void *data)
{
	/* Withdraw the published identity before dropping the private data. */
	smp_store_release(&row_rsc.ready, NULL);
	memzero_explicit(row_rsc.firmware, sizeof(row_rsc.firmware));
#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
	memzero_explicit(row_rsc.addresses, sizeof(row_rsc.addresses));
	memzero_explicit(row_rsc.bases, sizeof(row_rsc.bases));
	row_rsc.after_first = 0;
#endif
}

/* Run before claiming the IRQ or enabling the active interrupt mask. */
static int j706f_rsc_prepare(struct platform_device *pdev, struct rsc_drv *drv)
{
	struct j706f_rsc_status *s = &row_rsc.status;
	int ret;

	ret = j706f_rsc_check(row_rsc.drv ? RSC_DUPLICATE : j706f_rsc_layout(pdev, drv));
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(&pdev->dev, j706f_rsc_release, drv);
	if (ret)
		return ret;
	row_rsc.drv = drv;
	row_rsc.xo = cmd_db_read_addr("xo.lvl");
	s->major = drv->ver.major;
	s->minor = drv->ver.minor;
	s->ncpt = drv->tcs[ACTIVE_TCS].ncpt;
	if (!row_rsc.xo || cmd_db_read_slave_id("xo.lvl") != CMD_DB_HW_ARC) {
		j706f_rsc_reject(1);
		return j706f_rsc_deny(2);
	}
	if (!j706f_rsc_quiet(drv, false))
		return j706f_rsc_deny(2);
	if (!j706f_rsc_firmware(drv, true) || !j706f_rsc_firmware(drv, false) ||
	    !j706f_rsc_quiet(drv, false))
		return j706f_rsc_deny(3);
#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
	/* Ambiguous disabled-slot residue invalidates only the evidence. */
	row_rsc.saved = j706f_rail_resources(true) && j706f_rail_addresses(drv, true, false);
#endif
	return 0;
}

static bool j706f_rsc_payload(struct rsc_drv *drv)
{
	return read_tcs_cmd(drv, drv->regs[RSC_DRV_CMD_MSGID], 0, 0) ==
		(CMD_MSGID_LEN | CMD_MSGID_WRITE | CMD_MSGID_RESP_REQ) &&
		read_tcs_cmd(drv, drv->regs[RSC_DRV_CMD_ADDR], 0, 0) == row_rsc.xo &&
		read_tcs_cmd(drv, drv->regs[RSC_DRV_CMD_DATA], 0, 0) == 3;
}

static bool j706f_rsc_allow(struct rsc_drv *drv, const struct tcs_request *msg)
{
	lockdep_assert_held(&drv->lock);
	if (!j706f_rsc_verified(drv->dev) || drv != row_rsc.drv ||
	    !j706f_rpmh_expected(drv, msg) || msg->cmds->addr != row_rsc.xo ||
	    row_rsc.status.attempts)
		return j706f_rsc_reject(12);
	row_rsc.status.attempts = 1;
#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
	if (row_rsc.saved)
		row_rsc.saved = j706f_rail_addresses(drv, false, false);
#endif
	return j706f_rsc_quiet(drv, true) && j706f_rsc_firmware(drv, false) &&
		j706f_rsc_quiet(drv, true);
}

/* Called under drv->lock immediately before the existing trigger store. */
static bool j706f_rsc_arm(struct rsc_drv *drv, int slot)
{
	lockdep_assert_held(&drv->lock);
	if (slot || drv != row_rsc.drv || row_rsc.status.triggered || row_rsc.denied ||
	    !row_rsc.pending || !test_bit(0, drv->tcs_in_use) ||
	    drv->tcs[ACTIVE_TCS].req[0] != row_rsc.pending ||
	    !j706f_rpmh_expected(drv, row_rsc.pending) ||
	    read_tcs_reg(drv, drv->regs[RSC_DRV_CMD_ENABLE], 0) != BIT(0) ||
	    read_tcs_reg(drv, drv->regs[RSC_DRV_CMD_WAIT_FOR_CMPL], 0) ||
	    !j706f_rsc_payload(drv) || j706f_rsc_identity(drv) ||
	    j706f_rsc_pending(drv, read_tcs_reg(drv, drv->regs[RSC_DRV_IRQ_STATUS], 0)))
		return false;
#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
	/* The exact request was checked against the staged register above. */
	row_rsc.rails.submitted |= j706f_rail_mask(row_rsc.pending->cmds[0].addr);
	row_rsc.classified = row_rsc.saved;
#endif
	row_rsc.status.triggered = 1;
	return true;
}

/* Only the exact in-flight command can be reclaimed by the normal ISR.
 * A foreign pending bit must never index another command array or TCS.
 */
static unsigned long j706f_rsc_irq(struct rsc_drv *drv, u32 pending, bool *foreign)
{
	struct j706f_rsc_status *s = &row_rsc.status;
	const struct tcs_request *msg;
	bool own;
	u32 status;

	spin_lock(&drv->lock);
	pending = j706f_rsc_pending(drv, pending);
	msg = row_rsc.pending;
	own = (pending & BIT(0)) && drv == row_rsc.drv && msg &&
		drv->tcs[ACTIVE_TCS].req[0] == msg && test_bit(0, drv->tcs_in_use) &&
		s->triggered && !s->irq;
	if (own) {
		status = read_tcs_cmd(drv, drv->regs[RSC_DRV_CMD_STATUS], 0, 0);
		s->irq = 1;
		s->issued = status != U32_MAX && !!(status & CMD_STATUS_ISSUED);
		s->complete = status != U32_MAX && !!(status & CMD_STATUS_COMPL);
		if (!s->issued || !s->complete || !j706f_rpmh_expected(drv, msg) ||
		    !j706f_rsc_payload(drv))
			j706f_rsc_deny(7);
		row_rsc.pending = NULL;
	}
	*foreign = pending & ~(own ? BIT(0) : 0);
	if (*foreign)
		j706f_rsc_deny(7);
	spin_unlock(&drv->lock);
	return own ? BIT(0) : 0;
}

#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
static int j706f_rsc_sample(struct j706f_rsc_status *s, struct j706f_rsc_rails *rails)
#else
int j706f_rsc_observe(struct j706f_rsc_status *s)
#endif
{
	struct j706f_rsc_status *r = &row_rsc.status;
	struct platform_device *pdev;
	struct device_node *node;
	struct rsc_drv *drv;
	unsigned long flags;
	int ret = -ENODEV;

	if (!s)
		return -EINVAL;
	*s = (struct j706f_rsc_status){};
	node = of_find_node_by_path("/soc@0/rsc@18200000");
	if (!node)
		return -ENODEV;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -ENODEV;
	device_lock(&pdev->dev);
	drv = platform_get_drvdata(pdev);
	if (!device_is_bound(&pdev->dev) || pdev->dev.driver != &rpmh_driver.driver ||
	    !drv || drv != row_rsc.drv || j706f_rsc_layout(pdev, drv))
		goto out;
	spin_lock_irqsave(&drv->lock, flags);
	r->unchanged = j706f_rsc_quiet(drv, true) && j706f_rsc_firmware(drv, false) &&
		       j706f_rsc_quiet(drv, true);
	*s = *r;
	if (j706f_rsc_verified(drv->dev) && !row_rsc.pending && r->unchanged &&
	    r->attempts && r->triggered && r->irq && r->issued && r->complete)
		ret = 0;
	else
		ret = j706f_rsc_deny(8);
#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
	if (rails) {
		row_rsc.saved = !ret && row_rsc.saved && row_rsc.classified &&
			!row_rsc.rails.submitted && j706f_rail_resources(false) &&
			j706f_rail_addresses(drv, false, true);
		row_rsc.rails.stable = row_rsc.saved;
		*rails = row_rsc.rails;
		if (!row_rsc.saved)
			ret = ret ?: -ESTALE;
	}
#endif
	spin_unlock_irqrestore(&drv->lock, flags);
out:
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}

#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
int j706f_rsc_observe(struct j706f_rsc_status *s)
{
	return j706f_rsc_sample(s, NULL);
}

int j706f_rsc_rails_observe(struct j706f_rsc_rails *s)
{
	struct j706f_rsc_status status;

	if (!s)
		return -EINVAL;
	*s = (struct j706f_rsc_rails){};
	return j706f_rsc_sample(&status, s);
}
#endif

#endif /* J706F_RSC_H */
