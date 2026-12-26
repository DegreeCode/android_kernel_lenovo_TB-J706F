/* Copyright (c) 2012-2020, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#include <linux/bitops.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <linux/of.h>
#include <linux/vmalloc.h>
#include <soc/qcom/scm.h>
#include "tsens.h"
#include "thermal_core.h"

#define TSENS_DRIVER_NAME			"msm-tsens"

#define TSENS_TM_INT_EN(n)			((n) + 0x4)
#define TSENS_TM_CRITICAL_INT_STATUS(n)		((n) + 0x14)
#define TSENS_TM_CRITICAL_INT_CLEAR(n)		((n) + 0x18)
#define TSENS_TM_CRITICAL_INT_MASK(n)		((n) + 0x1c)
#define TSENS_TM_CRITICAL_WD_BARK		BIT(31)
#define TSENS_TM_CRITICAL_CYCLE_MONITOR		BIT(30)
#define TSENS_TM_CRITICAL_INT_EN		BIT(2)
#define TSENS_TM_UPPER_INT_EN			BIT(1)
#define TSENS_TM_LOWER_INT_EN			BIT(0)
#define TSENS_TM_UPPER_LOWER_INT_DISABLE	0xffffffff
#define TSENS_TM_SN_UPPER_LOWER_THRESHOLD(n)	((n) + 0x20)
#define TSENS_TM_SN_ADDR_OFFSET			0x4
#define TSENS_TM_UPPER_THRESHOLD_SET(n)		((u32)(n) << 12)
#define TSENS_TM_UPPER_THRESHOLD_VALUE_SHIFT(n)	((n) >> 12)
#define TSENS_TM_LOWER_THRESHOLD_VALUE(n)	((n) & 0xfff)
#define TSENS_TM_UPPER_THRESHOLD_VALUE(n)	(((n) & 0xfff000) >> 12)
#define TSENS_TM_UPPER_THRESHOLD_MASK		0xfff000
#define TSENS_TM_LOWER_THRESHOLD_MASK		0xfff
#define TSENS_TM_UPPER_THRESHOLD_SHIFT		12
#define TSENS_TM_SN_CRITICAL_THRESHOLD(n)	((n) + 0x60)
#define TSENS_STATUS_ADDR_OFFSET		2
#define TSENS_TM_UPPER_INT_MASK(n)		(((n) & 0xffff0000) >> 16)
#define TSENS_TM_LOWER_INT_MASK(n)		((n) & 0xffff)
#define TSENS_TM_UPPER_LOWER_INT_STATUS(n)	((n) + 0x8)
#define TSENS_TM_UPPER_LOWER_INT_CLEAR(n)	((n) + 0xc)
#define TSENS_TM_UPPER_LOWER_INT_MASK(n)	((n) + 0x10)
#define TSENS_TM_UPPER_INT_SET(n)		BIT((n) + 16)
#define TSENS_TM_SN_CRITICAL_THRESHOLD_MASK	0xfff
#define TSENS_TM_SN_STATUS_VALID_BIT		BIT(21)
#define TSENS_TM_SN_STATUS_CRITICAL_STATUS	BIT(19)
#define TSENS_TM_SN_STATUS_UPPER_STATUS		BIT(18)
#define TSENS_TM_SN_STATUS_LOWER_STATUS		BIT(17)
#define TSENS_TM_SN_LAST_TEMP_MASK		0xfff
#define TSENS_TM_CODE_BIT_MASK			0xfff
#define TSENS_TM_CODE_SIGN_BIT			0x800
#define TSENS_TM_SCALE_DECI_MILLIDEG		100
#define TSENS_DEBUG_WDOG_TRIGGER_COUNT		5
#define TSENS_TM_WATCHDOG_LOG(n)		((n) + 0x13c)
#define TSENS_TM_WATCHDOG_LOG_v23(n)		((n) + 0x170)
#define TSENS_EN				BIT(0)
#define TSENS_CTRL_SENSOR_EN_MASK(n)		((n >> 3) & 0xffff)
#define TSENS_TM_TRDY(n)			((n) + 0xe4)
#define TSENS_TM_TRDY_FIRST_ROUND_COMPLETE	BIT(3)
#define TSENS_TM_TRDY_FIRST_ROUND_COMPLETE_SHIFT	3
#define TSENS_INIT_ID	0x5
#define TSENS_RECOVERY_LOOP_COUNT 5
#define TSENS_SCM_BUSY_RETRIES 2
#define TSENS_SCM_BUSY_MS 30
#define TSENS_SCM_MAX_BACKOFF 5
#define TSENS_SCM_INTERVAL (5 * HZ)
#define TSENS_REARM_ATTEMPTS 6
#define TSENS_REARM_DELAY_MS 20
#define TSENS_TM_INT_ENABLE_ALL (TSENS_TM_CRITICAL_INT_EN | \
				 TSENS_TM_UPPER_INT_EN | TSENS_TM_LOWER_INT_EN)

/* Includes probing controllers as soon as their MMIO is ready. */
static LIST_HEAD(tsens_recovery_group);
static atomic_t in_tsens_reinit;

static void msm_tsens_convert_temp(int last_temp, int *temp)
{
	int code_mask = ~TSENS_TM_CODE_BIT_MASK;

	if (last_temp & TSENS_TM_CODE_SIGN_BIT) {
		/* Sign extension for negative value */
		last_temp |= code_mask;
	}

	*temp = last_temp * TSENS_TM_SCALE_DECI_MILLIDEG;
}

/* Quiesce only unmanaged lines. Do not acknowledge an active peer's IRQ. */
static int tsens2xxx_quiesce(struct tsens_device *tmdev, u32 slots)
{
	void __iomem *base = tmdev->tsens_tm_addr;
	void __iomem *mask_reg = TSENS_TM_UPPER_LOWER_INT_MASK(base);
	void __iomem *clear = TSENS_TM_UPPER_LOWER_INT_CLEAR(base);
	u32 mask, pending, bits = slots | (slots << 16);

	if (!bits)
		return 0;
	mask = readl_relaxed(mask_reg);
	if ((mask & bits) != bits)
		writel_relaxed(mask | bits, mask_reg);
	pending = readl_relaxed(TSENS_TM_UPPER_LOWER_INT_STATUS(base)) & bits;
	if (pending) {
		writel_relaxed(pending, clear);
		writel_relaxed(0, clear);
	}
	/* Finish masking and acknowledgment before IRQ enable. */
	mb();
	return (readl_relaxed(mask_reg) & bits) == bits ? 0 : -EIO;
}

static int tsens2xxx_mask_unused(struct tsens_device *tmdev, u32 srot)
{
	u32 active = TSENS_CTRL_SENSOR_EN_MASK(srot);
	int i;

	for (i = 0; i < TSENS_MAX_SENSORS; i++)
		if (IS_ERR_OR_NULL(tmdev->sensor[i].tzd))
			active &= ~BIT(i);
	return tsens2xxx_quiesce(tmdev, ~active & 0xffff);
}

static int __tsens2xxx_hw_init(struct tsens_device *tmdev, bool reset_trips)
{
	void __iomem *srot_addr;
	void __iomem *sensor_int_mask_addr;
	unsigned int srot_val, crit_mask, crit_val;
	void __iomem *int_mask_addr;
	unsigned long flags;

	srot_addr = TSENS_CTRL_ADDR(tmdev->tsens_srot_addr + 0x4);
	srot_val = readl_relaxed(srot_addr);
	if (!(srot_val & TSENS_EN)) {
		pr_err_ratelimited("TSENS device is not enabled\n");
		return -ENODEV;
	}

	spin_lock_irqsave(&tmdev->tsens_crit_lock, flags);
	if (tmdev->ctrl_data->cycle_monitor) {
		sensor_int_mask_addr =
			TSENS_TM_CRITICAL_INT_MASK(tmdev->tsens_tm_addr);
		crit_mask = readl_relaxed(sensor_int_mask_addr);
		crit_val = TSENS_TM_CRITICAL_CYCLE_MONITOR;
		if (tmdev->ctrl_data->cycle_compltn_monitor_mask)
			writel_relaxed((crit_mask | crit_val),
				(TSENS_TM_CRITICAL_INT_MASK
				(tmdev->tsens_tm_addr)));
		else
			writel_relaxed((crit_mask & ~crit_val),
				(TSENS_TM_CRITICAL_INT_MASK
				(tmdev->tsens_tm_addr)));
		/*Update critical cycle monitoring*/
		mb();
	}

	if (tmdev->ctrl_data->wd_bark) {
		sensor_int_mask_addr =
			TSENS_TM_CRITICAL_INT_MASK(tmdev->tsens_tm_addr);
		crit_mask = readl_relaxed(sensor_int_mask_addr);
		crit_val = TSENS_TM_CRITICAL_WD_BARK;
		if (tmdev->ctrl_data->wd_bark_mask)
			writel_relaxed((crit_mask | crit_val),
			(TSENS_TM_CRITICAL_INT_MASK
			(tmdev->tsens_tm_addr)));
		else
			writel_relaxed((crit_mask & ~crit_val),
			(TSENS_TM_CRITICAL_INT_MASK
			(tmdev->tsens_tm_addr)));
		/*Update watchdog monitoring*/
		mb();
	}

	spin_unlock_irqrestore(&tmdev->tsens_crit_lock, flags);

	spin_lock_irqsave(&tmdev->tsens_upp_low_lock, flags);
	/* Readback retries must preserve already armed windows. */
	if (reset_trips) {
		int_mask_addr =
			TSENS_TM_UPPER_LOWER_INT_MASK(tmdev->tsens_tm_addr);
		writel_relaxed(TSENS_TM_UPPER_LOWER_INT_DISABLE, int_mask_addr);
	} else if (tsens_controller(tmdev)->registered) {
		tsens2xxx_mask_unused(tmdev, srot_val);
	}

	writel_relaxed(TSENS_TM_INT_ENABLE_ALL,
		       TSENS_TM_INT_EN(tmdev->tsens_tm_addr));
	/* Finish mask and enable writes before any trip is rearmed. */
	mb();
	spin_unlock_irqrestore(&tmdev->tsens_upp_low_lock, flags);

	return 0;
}

/* A failed write is retried from work, never by sleeping under the lock. */
static int tsens2xxx_sync_for_scm(struct tsens_device *tmdev)
{
	void __iomem *reg = TSENS_TM_INT_EN(tmdev->tsens_tm_addr);

	writel_relaxed(TSENS_TM_CRITICAL_INT_EN, reg);
	if ((readl_relaxed(reg) & TSENS_TM_INT_ENABLE_ALL) ==
	    TSENS_TM_CRITICAL_INT_EN)
		return 0;
	return -ETIMEDOUT;
}

static int tsens2xxx_check_init(struct tsens_device *tmdev)
{
	void __iomem *ctrl = TSENS_CTRL_ADDR(tmdev->tsens_srot_addr + 0x4);
	void __iomem *reg = TSENS_TM_INT_EN(tmdev->tsens_tm_addr);
	u32 mask;

	if (!(readl_relaxed(ctrl) & TSENS_EN))
		return -ENODEV;
	if ((readl_relaxed(reg) & TSENS_TM_INT_ENABLE_ALL) !=
	    TSENS_TM_INT_ENABLE_ALL)
		return -EIO;

	/* Other bits belong to individual critical sensor interrupts. */
	mask = readl_relaxed(TSENS_TM_CRITICAL_INT_MASK(tmdev->tsens_tm_addr));
	if (tmdev->ctrl_data->cycle_monitor &&
	    !!(mask & TSENS_TM_CRITICAL_CYCLE_MONITOR) !=
	    !!tmdev->ctrl_data->cycle_compltn_monitor_mask)
		return -EIO;
	if (tmdev->ctrl_data->wd_bark &&
	    !!(mask & TSENS_TM_CRITICAL_WD_BARK) !=
	    !!tmdev->ctrl_data->wd_bark_mask)
		return -EIO;

	return 0;
}

static int tsens2xxx_verify_init(struct tsens_device *tmdev)
{
	int rc;

	if (!tsens2xxx_check_init(tmdev))
		return 0;

	rc = __tsens2xxx_hw_init(tmdev, false);
	return rc ? rc : tsens2xxx_check_init(tmdev);
}

/* Called under tsens_reinit_lock. Never publish partial sensor arrays. */
static void tsens2xxx_request_rearm(struct tsens_controller *ctrl,
				    unsigned long delay)
{
	if (ctrl->stopping)
		return;
	ctrl->rearm_error = 0;
	ctrl->generation++;
	ctrl->attempts = TSENS_REARM_ATTEMPTS;
	if (ctrl->registered)
		mod_delayed_work(ctrl->tmdev.tsens_reinit_work,
				 &ctrl->rearm, delay);
}

static void tsens2xxx_queue_check(struct tsens_controller *ctrl, u32 replay)
{
	ctrl->replay |= replay;
	if (!ctrl->attempts)
		tsens2xxx_request_rearm(ctrl, 0);
}

/*
 * Compare just this slot against the aggregate request. Repair from the
 * cache without notifying governors or changing any other sensor's bits.
 * The group mutex serializes this with SCM and both threaded IRQs.
 */
static int tsens2xxx_window(struct tsens_sensor *sensor, bool repair)
{
	struct tsens_context *state = &sensor->thr_state;
	void __iomem *base = sensor->tmdev->tsens_tm_addr;
	void __iomem *reg = TSENS_TM_SN_UPPER_LOWER_THRESHOLD(base) +
			     sensor->hw_id * TSENS_TM_SN_ADDR_OFFSET;
	void __iomem *mask_reg = TSENS_TM_UPPER_LOWER_INT_MASK(base);
	u32 high = BIT(sensor->hw_id + 16), low = BIT(sensor->hw_id);
	u32 expected = 0, fields = 0, value = 0;
	u32 threshold, mask;

	if (state->high_th_state) {
		fields |= TSENS_TM_UPPER_THRESHOLD_MASK;
		value |= TSENS_TM_UPPER_THRESHOLD_SET(
			state->high_temp / TSENS_TM_SCALE_DECI_MILLIDEG) &
			TSENS_TM_UPPER_THRESHOLD_MASK;
	} else {
		expected |= high;
	}
	if (state->low_th_state) {
		fields |= TSENS_TM_LOWER_THRESHOLD_MASK;
		value |= (state->low_temp / TSENS_TM_SCALE_DECI_MILLIDEG) &
			 TSENS_TM_LOWER_THRESHOLD_MASK;
	} else {
		expected |= low;
	}

	threshold = readl_relaxed(reg);
	mask = readl_relaxed(mask_reg);
	if (repair && (threshold & fields) != value) {
		writel_relaxed((threshold & ~fields) | value, reg);
		/* Do not unmask a window with an unverified threshold. */
		mb();
		threshold = readl_relaxed(reg);
	}
	if ((threshold & fields) != value)
		return -EIO;
	if (repair && (mask & (high | low)) != expected) {
		writel_relaxed((mask & ~(high | low)) | expected, mask_reg);
		/* Check the final mask before handing off to the IRQ. */
		mb();
		mask = readl_relaxed(mask_reg);
	}
	return (mask & (high | low)) == expected ? 0 : -EIO;
}

static int tsens2xxx_check_trips(struct tsens_device *tmdev, bool repair)
{
	u32 srot = readl_relaxed(tmdev->tsens_srot_addr + 0x4);
	int i, rc;

	/* Unbound or disabled channels have no window callback to mask them. */
	rc = tsens2xxx_mask_unused(tmdev, srot);

	for (i = 0; i < TSENS_MAX_SENSORS; i++) {
		struct tsens_sensor *sensor = &tmdev->sensor[i];

		if (IS_ERR_OR_NULL(sensor->tzd))
			continue;
		if (!tmdev->ops->sensor_en(tmdev, i))
			continue;
		if (tsens2xxx_window(sensor, repair))
			rc = -EIO;
	}
	return rc;
}

/* Probe reads can reset trips registered earlier. */
void tsens2xxx_start_locked(struct tsens_controller *ctrl)
{
	struct tsens_device *tmdev = &ctrl->tmdev;

	if (ctrl->attempts || tsens2xxx_check_init(tmdev) ||
	    tsens2xxx_check_trips(tmdev, false))
		tsens2xxx_request_rearm(ctrl, 0);
}

static bool tsens2xxx_can_recover(struct tsens_controller *ctrl)
{
	if (!ctrl->tmdev.tsens_reinit_wa)
		return false;
	return !ctrl->cooldown || time_after_eq(jiffies, ctrl->recover_after);
}

/* Restore ready peers immediately, even if another controller stays off. */
static int tsens2xxx_restore_group(void)
{
	struct tsens_controller *ctrl;
	int rc, err = 0;

	list_for_each_entry(ctrl, &tsens_recovery_group, recovery_list) {
		struct tsens_device *tmdev = &ctrl->tmdev;

		/* Never blanket-mask the live windows of a healthy peer. */
		rc = __tsens2xxx_hw_init(tmdev, !ctrl->registered);
		if (!rc)
			rc = tsens2xxx_verify_init(tmdev);
		if (rc != -ENODEV && ctrl->registered &&
		    tsens2xxx_check_trips(tmdev, true))
			rc = -EIO;
		if (rc == -ENODEV || !err)
			err = rc;
	}
	return err;
}

static void tsens2xxx_backoff(struct tsens_controller *ctrl)
{
	ctrl->busy_retries = 0;
	ctrl->cooldown = true;
	ctrl->recover_after = jiffies + (TSENS_SCM_INTERVAL << ctrl->backoff);
	if (ctrl->backoff < TSENS_SCM_MAX_BACKOFF)
		ctrl->backoff++;
}

/* A separate outage must not inherit a recovered controller's penalty. */
static void tsens2xxx_recovered(struct tsens_controller *ctrl)
{
	unsigned long now = jiffies;

	ctrl->attempts = 0;
	ctrl->rearm_error = 0;
	ctrl->busy_retries = 0;
	ctrl->backoff = 0;
	if (!ctrl->cooldown || time_after_eq(now, ctrl->recover_after))
		ctrl->cooldown = false;
	else if (time_after(ctrl->recover_after, now + TSENS_SCM_INTERVAL))
		ctrl->recover_after = now + TSENS_SCM_INTERVAL;
}

/*
 * Only one non-retrying SCM call may block a critical IRQ. The SCM layer
 * translates secure-world busy to -EBUSY. Restore INT_EN before waiting
 * for the next work item, and leave unrelated controllers untouched.
 */
static int tsens2xxx_recover_locked(struct tsens_controller *ctrl)
{
	struct tsens_device *tmdev = &ctrl->tmdev;
	struct tsens_controller *iter;
	struct scm_desc desc = { 0 };
	unsigned long delay = 0;
	bool called = false;
	int rc, restore;

	atomic_set_release(&in_tsens_reinit, 1);
	rc = tsens2xxx_sync_for_scm(tmdev);
	if (!rc) {
		called = true;
		rc = scm_call2_noretry(SCM_SIP_FNID(SCM_SVC_TSENS,
						    TSENS_INIT_ID), &desc);
	}

	if (!called || rc == -EBUSY) {
		writel_relaxed(TSENS_TM_INT_ENABLE_ALL,
			       TSENS_TM_INT_EN(tmdev->tsens_tm_addr));
		/* Do not retain critical-only mode across delayed work. */
		mb();
		if (ctrl->busy_retries < TSENS_SCM_BUSY_RETRIES) {
			ctrl->busy_retries++;
			delay = msecs_to_jiffies(TSENS_SCM_BUSY_MS);
			ctrl->cooldown = true;
			ctrl->recover_after = jiffies + delay;
		} else {
			tsens2xxx_backoff(ctrl);
		}
		ctrl->replay = 0xffff;
		tsens2xxx_request_rearm(ctrl, delay);
		goto done;
	}

	/* An error after entry to firmware may still have reset the group. */
	restore = tsens2xxx_restore_group();
	if (rc > 0 || (!rc && desc.ret[0]))
		rc = -EIO;
	if (!rc)
		rc = restore;
	if (!rc)
		tmdev->tsens_reinit_cnt++;

	list_for_each_entry(iter, &tsens_recovery_group, recovery_list) {
		tsens2xxx_backoff(iter);
		iter->replay = 0xffff;
		tsens2xxx_request_rearm(iter, 0);
	}
done:
	atomic_set_release(&in_tsens_reinit, 0);
	if (rc)
		pr_err_ratelimited("TSENS recovery: %d, firmware %llu\n",
				   rc, (unsigned long long)desc.ret[0]);
	return rc ? rc : -EAGAIN;
}

static bool tsens2xxx_controller_enabled(struct tsens_device *tmdev)
{
	return readl_relaxed(tmdev->tsens_srot_addr + 0x4) & TSENS_EN;
}

/* Mask this slot only. Preserve the aggregate request until it returns. */
static void tsens2xxx_sensor_offline(struct tsens_sensor *sensor)
{
	tsens2xxx_quiesce(sensor->tmdev, BIT(sensor->hw_id));
	tsens2xxx_queue_check(tsens_controller(sensor->tmdev),
			      BIT(sensor->hw_id));
}

/* The IRQ holds the group mutex from the sample through acknowledgment. */
static int tsens2xxx_read_locked(struct tsens_sensor *sensor, int *temp)
{
	struct tsens_device *tmdev = sensor->tmdev;
	struct tsens_controller *ctrl = tsens_controller(tmdev);
	void __iomem *sensor_addr = TSENS_TM_SN_STATUS(tmdev->tsens_tm_addr);
	void __iomem *trdy = TSENS_TM_TRDY(tmdev->tsens_tm_addr);
	unsigned int code;
	int last_temp, last_temp2, last_temp3, count, sample;

	if (ctrl->stopping)
		return -ENODEV;
	if (!tsens2xxx_controller_enabled(tmdev))
		goto not_ready;
	code = readl_relaxed_no_log(trdy);
	if (!(code & TSENS_TM_TRDY_FIRST_ROUND_COMPLETE)) {
		/* Only the rearm worker already confirmed TRDY. */
		if (ctrl->notifying)
			goto not_ready;
		for (count = 0; count < TSENS_RECOVERY_LOOP_COUNT; count++) {
			udelay(500);
			if (readl_relaxed_no_log(trdy) &
			    TSENS_TM_TRDY_FIRST_ROUND_COMPLETE)
				goto sensor_read;
		}
		if (!(readl_relaxed_no_log(trdy) &
		      TSENS_TM_TRDY_FIRST_ROUND_COMPLETE))
			goto not_ready;
	}

sensor_read:
	if (!tmdev->ops->sensor_en(tmdev, sensor->hw_id))
		goto offline;
	tmdev->trdy_fail_ctr = 0;

	code = readl_relaxed_no_log(sensor_addr +
			(sensor->hw_id << TSENS_STATUS_ADDR_OFFSET));
	last_temp = code & TSENS_TM_SN_LAST_TEMP_MASK;

	if (code & TSENS_TM_SN_STATUS_VALID_BIT) {
		msm_tsens_convert_temp(last_temp, &sample);
		goto dbg;
	}

	code = readl_relaxed_no_log(sensor_addr +
		(sensor->hw_id << TSENS_STATUS_ADDR_OFFSET));
	last_temp2 = code & TSENS_TM_SN_LAST_TEMP_MASK;
	if (code & TSENS_TM_SN_STATUS_VALID_BIT) {
		last_temp = last_temp2;
		msm_tsens_convert_temp(last_temp, &sample);
		goto dbg;
	}

	code = readl_relaxed_no_log(sensor_addr +
			(sensor->hw_id <<
			TSENS_STATUS_ADDR_OFFSET));
	last_temp3 = code & TSENS_TM_SN_LAST_TEMP_MASK;
	if (code & TSENS_TM_SN_STATUS_VALID_BIT) {
		last_temp = last_temp3;
		msm_tsens_convert_temp(last_temp, &sample);
		goto dbg;
	}

	/* Without VALID, accept only a code repeated in the three reads. */
	if (last_temp != last_temp2 && last_temp != last_temp3) {
		if (last_temp2 != last_temp3) {
			tsens2xxx_queue_check(ctrl, BIT(sensor->hw_id));
			return -EAGAIN;
		}
		last_temp = last_temp2;
	}

	msm_tsens_convert_temp(last_temp, &sample);

dbg:
	if (!tsens2xxx_controller_enabled(tmdev))
		goto not_ready;
	if (!tmdev->ops->sensor_en(tmdev, sensor->hw_id))
		goto offline;
	*temp = sample;
	if (tmdev->ops->dbg)
		tmdev->ops->dbg(tmdev, (u32) sensor->hw_id,
					TSENS_DBG_LOG_TEMP_READS, temp);

	return 0;

offline:
	tsens2xxx_sensor_offline(sensor);
	return -ENODATA;

not_ready:
	if (!ctrl->notifying && tsens2xxx_can_recover(ctrl))
		return tsens2xxx_recover_locked(ctrl);
	tsens2xxx_queue_check(ctrl, BIT(sensor->hw_id));
	return -EAGAIN;
}

static int tsens2xxx_get_temp(struct tsens_sensor *sensor, int *temp)
{
	int rc;

	if (!sensor)
		return -EINVAL;
	if (atomic_read_acquire(&in_tsens_reinit))
		return -EAGAIN;

	mutex_lock(&tsens_reinit_lock);
	rc = tsens2xxx_read_locked(sensor, temp);
	mutex_unlock(&tsens_reinit_lock);
	return rc == -ENODATA ? -EAGAIN : rc;
}

void tsens2xxx_rearm(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct tsens_controller *ctrl =
		container_of(dwork, struct tsens_controller, rearm);
	struct tsens_device *tmdev = &ctrl->tmdev;
	unsigned int generation;
	int rc, irq_rc, i, temp;

	mutex_lock(&tsens_reinit_lock);
	if (!ctrl->registered || !ctrl->attempts)
		goto out;

	/* A bad IRQ control bit does not invalidate a ready sensor. */
	irq_rc = tsens2xxx_verify_init(tmdev);
	rc = irq_rc == -ENODEV ? -ENODEV : 0;
	if (!rc && !(readl_relaxed_no_log(TSENS_TM_TRDY(tmdev->tsens_tm_addr)) &
		     TSENS_TM_TRDY_FIRST_ROUND_COMPLETE))
		rc = -EAGAIN;
	if (rc) {
		if ((ctrl->busy_retries || ctrl->rearm_error) &&
		    tsens2xxx_can_recover(ctrl)) {
			tsens2xxx_recover_locked(ctrl);
			goto out;
		}
		goto retry;
	}

	generation = ctrl->generation;
	ctrl->notifying = true;
	for (i = 0; i < TSENS_MAX_SENSORS; i++) {
		struct tsens_sensor *sensor = &tmdev->sensor[i];
		struct tsens_context *state = &sensor->thr_state;
		bool replay = ctrl->replay & BIT(i);

		ctrl->replay &= ~BIT(i);
		if (IS_ERR_OR_NULL(sensor->tzd))
			continue;
		if (tsens2xxx_read_locked(sensor, &temp)) {
			rc = -EAGAIN;
			continue;
		}
		/*
		 * Recheck the current window silently during control-register
		 * repair. Only a reset, missed sample or actual crossing needs
		 * a thermal update, which can emit userspace notifications.
		 */
		if (!replay && !(state->high_th_state &&
				 temp >= state->high_temp) &&
		    !(state->low_th_state && temp <= state->low_temp)) {
			if (tsens2xxx_window(sensor, true))
				rc = -EIO;
			continue;
		}
		mutex_unlock(&tsens_reinit_lock);
		if (replay)
			of_thermal_handle_trip(sensor->tzd);
		else
			of_thermal_handle_trip_temp(sensor->tzd, temp);
		mutex_lock(&tsens_reinit_lock);
		if (!ctrl->registered || generation != ctrl->generation)
			break;
	}
	ctrl->notifying = false;
	if (!ctrl->registered || generation != ctrl->generation)
		goto out;
	irq_rc = tsens2xxx_check_init(tmdev);
	if (irq_rc == -ENODEV)
		rc = -ENODEV;
	else if (ctrl->replay ||
		 !(readl_relaxed_no_log(TSENS_TM_TRDY(tmdev->tsens_tm_addr)) &
		   TSENS_TM_TRDY_FIRST_ROUND_COMPLETE))
		rc = -EAGAIN;
	else if (!rc)
		rc = tsens2xxx_check_trips(tmdev, false) ?: irq_rc;
	if (!rc) {
		tsens2xxx_recovered(ctrl);
		goto out;
	}
retry:
	if (--ctrl->attempts) {
		unsigned int shift = TSENS_REARM_ATTEMPTS - ctrl->attempts - 1;

		queue_delayed_work(tmdev->tsens_reinit_work, &ctrl->rearm,
			msecs_to_jiffies(TSENS_REARM_DELAY_MS << shift));
	} else {
		/* IRQ-only zones have no periodic reader after a lost trip. */
		ctrl->attempts = 1;
		ctrl->rearm_error = rc;
		queue_delayed_work(tmdev->tsens_reinit_work, &ctrl->rearm, HZ);
		pr_err_ratelimited("TSENS %pa failed to restore trips: %d\n",
				   &tmdev->phys_addr_tm, rc);
	}
out:
	mutex_unlock(&tsens_reinit_lock);
}

static int tsens2xxx_set_trip_temp(struct tsens_sensor *sensor,
				   int low_temp, int high_temp)
{
	struct tsens_device *tmdev;
	struct tsens_controller *ctrl;
	struct tsens_context *state;
	bool resetting;
	int rc = 0;

	if (!sensor || !sensor->tmdev)
		return -EINVAL;
	tmdev = sensor->tmdev;
	ctrl = tsens_controller(tmdev);
	state = &sensor->thr_state;
	resetting = atomic_read_acquire(&in_tsens_reinit);
	mutex_lock(&tsens_reinit_lock);
	if (ctrl->stopping) {
		rc = -ENODEV;
		goto out;
	}

	/* A disable request remains valid even when the last sample failed. */
	if ((low_temp != INT_MIN || high_temp != INT_MAX) &&
	    (resetting || (ctrl->attempts && !ctrl->notifying &&
	     !(readl_relaxed_no_log(TSENS_TM_TRDY(tmdev->tsens_tm_addr)) &
	       TSENS_TM_TRDY_FIRST_ROUND_COMPLETE)))) {
		tsens2xxx_queue_check(ctrl, BIT(sensor->hw_id));
		goto out;
	}

	state->high_temp = high_temp;
	state->low_temp = low_temp;
	state->high_th_state = high_temp == INT_MAX ?
		THERMAL_DEVICE_DISABLED : THERMAL_DEVICE_ENABLED;
	state->low_th_state = low_temp == INT_MIN ?
		THERMAL_DEVICE_DISABLED : THERMAL_DEVICE_ENABLED;
	if (!tsens2xxx_controller_enabled(tmdev)) {
		tsens2xxx_queue_check(ctrl, BIT(sensor->hw_id));
		goto out;
	}
	if (!tmdev->ops->sensor_en(tmdev, sensor->hw_id)) {
		tsens2xxx_sensor_offline(sensor);
		goto out;
	}
	rc = tsens2xxx_window(sensor, true);
	if (rc)
		tsens2xxx_queue_check(ctrl, 0);
out:
	mutex_unlock(&tsens_reinit_lock);
	return rc;
}

static irqreturn_t tsens_tm_critical_irq_thread(int irq, void *data)
{
	struct tsens_device *tm = data;
	void __iomem *base = tm->tsens_tm_addr;
	void __iomem *clear = TSENS_TM_CRITICAL_INT_CLEAR(base);
	unsigned long flags;
	u32 pending, mask, status, wd_log;
	bool retry = false;
	int i;

	mutex_lock(&tsens_reinit_lock);
	pending = readl_relaxed(TSENS_TM_CRITICAL_INT_STATUS(base));
	if (tm->ctrl_data->wd_bark) {
		if (pending & TSENS_TM_CRITICAL_WD_BARK) {
			/* Preserve simultaneous sensor alarms. */
			writel_relaxed(TSENS_TM_CRITICAL_WD_BARK, clear);
			writel_relaxed(0, clear);
			/* Finish clearing before reading the count. */
			mb();
			if (tm->ctrl_data->ver_major == 2 &&
			    tm->ctrl_data->ver_minor == 3)
				wd_log = readl_relaxed(
					TSENS_TM_WATCHDOG_LOG_v23(base));
			else
				wd_log = readl_relaxed(
					TSENS_TM_WATCHDOG_LOG(base));
			if (wd_log >= TSENS_DEBUG_WDOG_TRIGGER_COUNT) {
				pr_err("Watchdog count:%u\n", wd_log);
				if (tm->ops->dbg)
					tm->ops->dbg(tm, 0,
						TSENS_DBG_LOG_BUS_ID_DATA,
						NULL);
				mutex_unlock(&tsens_reinit_lock);
				BUG();
			}
		}
	}

	/* A hardware IRQ needs acknowledgment even without a thermal zone. */
	spin_lock_irqsave(&tm->tsens_crit_lock, flags);
	if (tm->ctrl_data->cycle_monitor &&
	    tm->ctrl_data->cycle_compltn_monitor_mask &&
	    (pending & TSENS_TM_CRITICAL_CYCLE_MONITOR)) {
		/* Leave watchdog and sensor trip bits untouched. */
		void __iomem *reg = TSENS_TM_CRITICAL_INT_MASK(base);

		mask = readl_relaxed(reg);
		if (!(mask & TSENS_TM_CRITICAL_CYCLE_MONITOR))
			writel_relaxed(mask | TSENS_TM_CRITICAL_CYCLE_MONITOR,
				       reg);
		writel_relaxed(TSENS_TM_CRITICAL_CYCLE_MONITOR, clear);
		writel_relaxed(0, clear);
		/* Order the cycle acknowledgment before checking its mask. */
		mb();
		retry = !(readl_relaxed(reg) & TSENS_TM_CRITICAL_CYCLE_MONITOR);
	}
	for (i = 0; i < TSENS_MAX_SENSORS; i++) {
		if (!(pending & BIT(i))) {
			status = readl_relaxed(TSENS_TM_SN_STATUS(base) +
					       i * TSENS_TM_SN_ADDR_OFFSET);
			if (!(status & TSENS_TM_SN_STATUS_CRITICAL_STATUS))
				continue;
		}
		mask = readl_relaxed(TSENS_TM_CRITICAL_INT_MASK(base));
		if (mask & BIT(i))
			continue;
		writel_relaxed(mask | BIT(i), TSENS_TM_CRITICAL_INT_MASK(base));
		writel_relaxed(BIT(i), clear);
		writel_relaxed(0, clear);
		tm->sensor[i].thr_state.crit_th_state = THERMAL_DEVICE_DISABLED;
	}
	/* Complete masking and clearing before the line is enabled again. */
	mb();
	spin_unlock_irqrestore(&tm->tsens_crit_lock, flags);
	if (retry)
		tsens2xxx_queue_check(tsens_controller(tm), 0);
	mutex_unlock(&tsens_reinit_lock);

	return IRQ_HANDLED;
}

/*
 * The ONESHOT IRQ stays masked until SCM releases the group. Acknowledge
 * only asserted upper/lower lines and replay the corresponding slots.
 */
static void tsens2xxx_defer_irq_locked(struct tsens_device *tm)
{
	struct tsens_controller *ctrl = tsens_controller(tm);
	void __iomem *base = tm->tsens_tm_addr;
	unsigned long flags;
	u32 pending, mask;

	spin_lock_irqsave(&tm->tsens_upp_low_lock, flags);
	pending = readl_relaxed(TSENS_TM_UPPER_LOWER_INT_STATUS(base));
	mask = readl_relaxed(TSENS_TM_UPPER_LOWER_INT_MASK(base));
	writel_relaxed(mask | pending, TSENS_TM_UPPER_LOWER_INT_MASK(base));
	writel_relaxed(pending, TSENS_TM_UPPER_LOWER_INT_CLEAR(base));
	writel_relaxed(0, TSENS_TM_UPPER_LOWER_INT_CLEAR(base));
	/* Complete the acknowledgment before releasing the IRQ. */
	mb();
	spin_unlock_irqrestore(&tm->tsens_upp_low_lock, flags);
	/* Only the acknowledged slots need a fresh thermal update. */
	tsens2xxx_queue_check(ctrl, (pending >> 16) | (pending & 0xffff));
}

static irqreturn_t tsens_tm_irq_thread(int irq, void *data)
{
	struct tsens_device *tm = data;
	unsigned int i, status, threshold;
	unsigned long flags;
	int temp;
	void __iomem *sensor_status_addr;
	void __iomem *sensor_int_mask_addr;
	void __iomem *sensor_upper_lower_addr;
	u32 addr_offset = 0;

	sensor_status_addr = TSENS_TM_SN_STATUS(tm->tsens_tm_addr);
	sensor_int_mask_addr =
		TSENS_TM_UPPER_LOWER_INT_MASK(tm->tsens_tm_addr);
	sensor_upper_lower_addr =
		TSENS_TM_SN_UPPER_LOWER_THRESHOLD(tm->tsens_tm_addr);

	mutex_lock(&tsens_reinit_lock);
	if (tsens_controller(tm)->registered) {
		u32 srot = readl_relaxed(tm->tsens_srot_addr + 0x4);

		if ((srot & TSENS_EN) && tsens2xxx_mask_unused(tm, srot))
			tsens2xxx_queue_check(tsens_controller(tm), 0);
	}
	mutex_unlock(&tsens_reinit_lock);

	for (i = 0; i < TSENS_MAX_SENSORS; i++) {
		bool upper_thr = false, lower_thr = false;
		int high_code, low_code, rc;
		u32 int_mask, int_mask_val = 0;

		if (IS_ERR_OR_NULL(tm->sensor[i].tzd))
			continue;

		rc = atomic_read_acquire(&in_tsens_reinit);
		mutex_lock(&tsens_reinit_lock);
		if (!rc)
			rc = tsens2xxx_read_locked(&tm->sensor[i], &temp);
		if (rc == -ENODATA) {
			mutex_unlock(&tsens_reinit_lock);
			continue;
		}
		if (rc) {
			tsens2xxx_defer_irq_locked(tm);
			mutex_unlock(&tsens_reinit_lock);
			break;
		}

		spin_lock_irqsave(&tm->tsens_upp_low_lock, flags);
		addr_offset = tm->sensor[i].hw_id *
						TSENS_TM_SN_ADDR_OFFSET;
		status = readl_relaxed(sensor_status_addr + addr_offset);
		threshold = readl_relaxed(sensor_upper_lower_addr +
								addr_offset);
		int_mask = readl_relaxed(sensor_int_mask_addr);
		/* Both hardware thresholds are signed 12-bit deci-degrees. */
		high_code = sign_extend32(
			TSENS_TM_UPPER_THRESHOLD_VALUE(threshold), 11);
		low_code = sign_extend32(
			TSENS_TM_LOWER_THRESHOLD_VALUE(threshold), 11);

		if ((status & TSENS_TM_SN_STATUS_UPPER_STATUS) &&
		    !(int_mask & TSENS_TM_UPPER_INT_SET(tm->sensor[i].hw_id))) {
			int_mask = readl_relaxed(sensor_int_mask_addr);
			int_mask_val = TSENS_TM_UPPER_INT_SET(
					tm->sensor[i].hw_id);
			/* Mask the corresponding interrupt for the sensors */
			writel_relaxed(int_mask | int_mask_val,
					TSENS_TM_UPPER_LOWER_INT_MASK(
						tm->tsens_tm_addr));
			/* Clear the corresponding sensors interrupt */
			writel_relaxed(int_mask_val,
				TSENS_TM_UPPER_LOWER_INT_CLEAR(
					tm->tsens_tm_addr));
			writel_relaxed(0,
				TSENS_TM_UPPER_LOWER_INT_CLEAR(
					tm->tsens_tm_addr));
			if (high_code <= temp / TSENS_TM_SCALE_DECI_MILLIDEG) {
				upper_thr = true;
				tm->sensor[i].thr_state.high_th_state =
						THERMAL_DEVICE_DISABLED;
			}
		}

		if ((status & TSENS_TM_SN_STATUS_LOWER_STATUS) &&
		    !(int_mask & BIT(tm->sensor[i].hw_id))) {
			int_mask = readl_relaxed(sensor_int_mask_addr);
			int_mask_val = BIT(tm->sensor[i].hw_id);
			/* Mask the corresponding interrupt for the sensors */
			writel_relaxed(int_mask | int_mask_val,
					TSENS_TM_UPPER_LOWER_INT_MASK(
						tm->tsens_tm_addr));
			/* Clear the corresponding sensors interrupt */
			writel_relaxed(int_mask_val,
				TSENS_TM_UPPER_LOWER_INT_CLEAR(
					tm->tsens_tm_addr));
			writel_relaxed(0,
				TSENS_TM_UPPER_LOWER_INT_CLEAR(
					tm->tsens_tm_addr));
			if (low_code >= temp / TSENS_TM_SCALE_DECI_MILLIDEG) {
				lower_thr = true;
				tm->sensor[i].thr_state.low_th_state =
						THERMAL_DEVICE_DISABLED;
			}
		}
		/* Complete the ACK before the next group reset. */
		mb();
		spin_unlock_irqrestore(&tm->tsens_upp_low_lock, flags);
		if (int_mask_val && tsens2xxx_window(&tm->sensor[i], true))
			tsens2xxx_queue_check(tsens_controller(tm), 0);
		mutex_unlock(&tsens_reinit_lock);

		if (upper_thr || lower_thr) {
			/* Use id for multiple controllers */
			pr_debug("sensor:%d trigger temp (%d degC)\n",
				tm->sensor[i].hw_id, temp);
			of_thermal_handle_trip_temp(tm->sensor[i].tzd, temp);
		}
	}

	/* Disable monitoring sensor trip threshold for triggered sensor */
	mb();

	if (tm->ops->dbg)
		tm->ops->dbg(tm, 0, TSENS_DBG_LOG_INTERRUPT_TIMESTAMP, NULL);

	return IRQ_HANDLED;
}

static int tsens2xxx_hw_sensor_en(struct tsens_device *tmdev,
					u32 sensor_id)
{
	void __iomem *srot_addr;
	unsigned int srot_val, sensor_en;

	srot_addr = TSENS_CTRL_ADDR(tmdev->tsens_srot_addr + 0x4);
	srot_val = readl_relaxed(srot_addr);
	srot_val = TSENS_CTRL_SENSOR_EN_MASK(srot_val);

	sensor_en = ((1 << sensor_id) & srot_val);

	return sensor_en;
}

static int tsens2xxx_hw_init(struct tsens_device *tmdev)
{
	int rc = 0;

	spin_lock_init(&tmdev->tsens_crit_lock);
	spin_lock_init(&tmdev->tsens_upp_low_lock);

	mutex_lock(&tsens_reinit_lock);
	rc = __tsens2xxx_hw_init(tmdev, true);
	if (!rc)
		rc = tsens2xxx_verify_init(tmdev);
	if (rc == -EIO) {
		/* Keep zones available during IRQ repair. */
		pr_err_ratelimited("TSENS probe IRQ readback failed\n");
		tsens2xxx_request_rearm(tsens_controller(tmdev), 0);
		rc = 0;
	}
	if (!rc)
		list_add_tail(&tsens_controller(tmdev)->recovery_list,
			      &tsens_recovery_group);
	mutex_unlock(&tsens_reinit_lock);
	if (rc)
		return rc;

	if (tmdev->ctrl_data->mtc) {
		if (tmdev->ops->dbg)
			tmdev->ops->dbg(tmdev, 0, TSENS_DBG_MTC_DATA, NULL);
	}

	return 0;
}

static const struct tsens_irqs tsens2xxx_irqs[] = {
	{ "tsens-upper-lower", tsens_tm_irq_thread},
	{ "tsens-critical", tsens_tm_critical_irq_thread},
};

static void tsens2xxx_disable_irq_wake(void *data)
{
	disable_irq_wake((unsigned long)data);
}

static int tsens2xxx_register_interrupts(struct tsens_device *tmdev)
{
	struct platform_device *pdev;
	int i, rc;

	if (!tmdev)
		return -EINVAL;

	pdev = tmdev->pdev;

	for (i = 0; i < ARRAY_SIZE(tsens2xxx_irqs); i++) {
		int irq;

		irq = platform_get_irq_byname(pdev, tsens2xxx_irqs[i].name);
		if (irq < 0) {
			dev_err(&pdev->dev, "failed to get irq %s\n",
					tsens2xxx_irqs[i].name);
			return irq;
		}

		rc = devm_request_threaded_irq(&pdev->dev, irq, NULL,
				tsens2xxx_irqs[i].handler,
				IRQF_TRIGGER_HIGH | IRQF_ONESHOT,
				tsens2xxx_irqs[i].name, tmdev);
		if (rc) {
			dev_err(&pdev->dev, "failed to get irq %s\n",
					tsens2xxx_irqs[i].name);
			return rc;
		}
		rc = enable_irq_wake(irq);
		if (rc) {
			dev_warn(&pdev->dev, "cannot enable wake on %s: %d\n",
				 tsens2xxx_irqs[i].name, rc);
			continue;
		}
		rc = devm_add_action_or_reset(&pdev->dev,
					      tsens2xxx_disable_irq_wake,
					      (void *)(unsigned long)irq);
		if (rc)
			return rc;
	}

	return 0;
}

static const struct tsens_ops ops_tsens2xxx = {
	.hw_init	= tsens2xxx_hw_init,
	.get_temp	= tsens2xxx_get_temp,
	.set_trips	= tsens2xxx_set_trip_temp,
	.interrupts_reg	= tsens2xxx_register_interrupts,
	.dbg		= tsens2xxx_dbg,
	.sensor_en	= tsens2xxx_hw_sensor_en,
};

const struct tsens_data data_tsens2xxx = {
	.cycle_monitor			= false,
	.cycle_compltn_monitor_mask	= 1,
	.wd_bark			= false,
	.wd_bark_mask			= 1,
	.ops				= &ops_tsens2xxx,
	.mtc				= true,
};

const struct tsens_data data_tsens23xx = {
	.cycle_monitor			= true,
	.cycle_compltn_monitor_mask	= 1,
	.wd_bark			= true,
	.wd_bark_mask			= 1,
	.ops				= &ops_tsens2xxx,
	.mtc				= false,
	.ver_major			= 2,
	.ver_minor			= 3,
};

const struct tsens_data data_tsens24xx = {
	.cycle_monitor			= true,
	.cycle_compltn_monitor_mask	= 1,
	.wd_bark			= true,
	/* Enable Watchdog monitoring by unmasking */
	.wd_bark_mask			= 0,
	.ops				= &ops_tsens2xxx,
	.mtc				= false,
};
