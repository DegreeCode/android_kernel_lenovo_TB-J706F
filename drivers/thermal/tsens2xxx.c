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
#define TSENS_WRITE_RETRIES 100
#define TSENS_SCM_ATTEMPTS 3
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
	}

	writel_relaxed(TSENS_TM_INT_ENABLE_ALL,
		       TSENS_TM_INT_EN(tmdev->tsens_tm_addr));
	/* Finish mask and enable writes before any trip is rearmed. */
	mb();
	spin_unlock_irqrestore(&tmdev->tsens_upp_low_lock, flags);

	return 0;
}

/* The retry budget must not depend on whether TSENS_DBG evaluates its args. */
static int tsens2xxx_sync_for_scm(struct tsens_device *tmdev)
{
	void __iomem *reg = TSENS_TM_INT_EN(tmdev->tsens_tm_addr);
	int attempt;

	for (attempt = 0; attempt < TSENS_WRITE_RETRIES; attempt++) {
		writel_relaxed(TSENS_TM_CRITICAL_INT_EN, reg);
		if ((readl_relaxed(reg) & TSENS_TM_INT_ENABLE_ALL) ==
		    TSENS_TM_CRITICAL_INT_EN)
			return 0;

		if (attempt + 1 < TSENS_WRITE_RETRIES)
			usleep_range(2000, 2200);
	}

	/* Do not leave only the critical interrupt enabled on timeout. */
	writel_relaxed(TSENS_TM_INT_ENABLE_ALL, reg);
	/* Complete the restore before releasing recovery ownership. */
	mb();
	pr_err_ratelimited("TSENS write timed out before SCM recovery\n");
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

/* SCM resets the whole group. A disabled controller must take precedence. */
static int tsens2xxx_restore_group(void)
{
	struct tsens_controller *ctrl;
	int rc, err = 0;

	/* A disabled peer must not prevent the others being restored. */
	list_for_each_entry(ctrl, &tsens_recovery_group, recovery_list)
		__tsens2xxx_hw_init(&ctrl->tmdev, true);
	list_for_each_entry(ctrl, &tsens_recovery_group, recovery_list) {
		rc = tsens2xxx_verify_init(&ctrl->tmdev);
		if (rc == -ENODEV || !err)
			err = rc;
	}
	return err;
}

/* Called under tsens_reinit_lock. Never publish partial sensor arrays. */
static void tsens2xxx_request_rearm(struct tsens_controller *ctrl)
{
	if (ctrl->stopping)
		return;
	ctrl->rearm_error = 0;
	ctrl->generation++;
	ctrl->attempts = TSENS_REARM_ATTEMPTS;
	if (ctrl->registered)
		mod_delayed_work(ctrl->tmdev.tsens_reinit_work,
				 &ctrl->rearm, 0);
}

/* Compare the programmed window to the latest thermal framework request. */
static int tsens2xxx_check_trips(struct tsens_device *tmdev)
{
	void __iomem *base = tmdev->tsens_tm_addr;
	unsigned long flags;
	u32 mask, val, expected, high, low;
	int i, rc = 0;

	spin_lock_irqsave(&tmdev->tsens_upp_low_lock, flags);
	mask = readl_relaxed(TSENS_TM_UPPER_LOWER_INT_MASK(base));
	for (i = 0; i < TSENS_MAX_SENSORS; i++) {
		struct tsens_context *state = &tmdev->sensor[i].thr_state;

		if (IS_ERR_OR_NULL(tmdev->sensor[i].tzd))
			continue;
		high = BIT(i + 16);
		low = BIT(i);
		expected = (state->high_th_state ? 0 : high) |
			   (state->low_th_state ? 0 : low);
		val = readl_relaxed(TSENS_TM_SN_UPPER_LOWER_THRESHOLD(base) +
				    i * TSENS_TM_SN_ADDR_OFFSET);
		if ((mask & (high | low)) != expected ||
		    (state->high_th_state &&
		     TSENS_TM_UPPER_THRESHOLD_VALUE(val) !=
		     ((state->high_temp / TSENS_TM_SCALE_DECI_MILLIDEG) &
		      TSENS_TM_CODE_BIT_MASK)) ||
		    (state->low_th_state &&
		     TSENS_TM_LOWER_THRESHOLD_VALUE(val) !=
		     ((state->low_temp / TSENS_TM_SCALE_DECI_MILLIDEG) &
		      TSENS_TM_CODE_BIT_MASK))) {
			rc = -EIO;
			break;
		}
	}
	spin_unlock_irqrestore(&tmdev->tsens_upp_low_lock, flags);
	return rc;
}

/* Probe reads can reset trips registered earlier. */
void tsens2xxx_start_locked(struct tsens_controller *ctrl)
{
	struct tsens_device *tmdev = &ctrl->tmdev;

	if (ctrl->attempts || tsens2xxx_check_init(tmdev) ||
	    tsens2xxx_check_trips(tmdev))
		tsens2xxx_request_rearm(ctrl);
}

static bool tsens2xxx_can_recover(struct tsens_controller *ctrl)
{
	if (!ctrl->tmdev.tsens_reinit_wa)
		return false;
	return !ctrl->cooldown || time_after_eq(jiffies, ctrl->recover_after);
}

/*
 * The group mutex covers the complete SCM transaction and all sensor MMIO.
 * Callbacks into the thermal framework must run outside it. Limit each
 * burst so a disabled peer cannot indefinitely block the critical IRQ.
 */
static int tsens2xxx_recover_locked(struct tsens_controller *ctrl)
{
	struct tsens_device *tmdev = &ctrl->tmdev;
	struct tsens_controller *iter;
	int rc = 0, calls = 0;

	atomic_set_release(&in_tsens_reinit, 1);
	if (tmdev->ops->dbg)
		tmdev->ops->dbg(tmdev, 0, TSENS_DBG_LOG_BUS_ID_DATA, NULL);

	while (calls < TSENS_SCM_ATTEMPTS) {
		struct scm_desc desc = { 0 };

		rc = tsens2xxx_sync_for_scm(tmdev);
		if (rc)
			break;

		/* Even a failed call may have changed the entire group. */
		calls++;
		rc = scm_call2(SCM_SIP_FNID(SCM_SVC_TSENS, TSENS_INIT_ID),
			       &desc);
		if (rc || desc.ret[0]) {
			pr_err_ratelimited("TSENS SCM error %d, firmware %llu\n",
					   rc, (unsigned long long)desc.ret[0]);
			if (rc >= 0)
				rc = -EIO;
			writel_relaxed(TSENS_TM_INT_ENABLE_ALL,
				       TSENS_TM_INT_EN(tmdev->tsens_tm_addr));
			/* Undo the pre-SCM mask before releasing the group. */
			mb();
			break;
		}

		rc = tsens2xxx_restore_group();
		if (rc != -ENODEV || calls == TSENS_SCM_ATTEMPTS)
			break;
		usleep_range(2000, 2200);
	}

	if (!rc)
		tmdev->tsens_reinit_cnt++;
	else
		pr_err_ratelimited("TSENS recovery failed after %d calls: %d\n",
				   calls, rc);

	list_for_each_entry(iter, &tsens_recovery_group, recovery_list) {
		if (!calls && iter != ctrl)
			continue;
		iter->cooldown = true;
		iter->recover_after = jiffies + TSENS_SCM_INTERVAL;
		tsens2xxx_request_rearm(iter);
	}
	atomic_set_release(&in_tsens_reinit, 0);
	return rc ? rc : -EAGAIN;
}

/* The IRQ holds the group mutex from the sample through acknowledgment. */
static int tsens2xxx_read_locked(struct tsens_sensor *sensor, int *temp)
{
	struct tsens_device *tmdev = sensor->tmdev;
	struct tsens_controller *ctrl = tsens_controller(tmdev);
	void __iomem *sensor_addr = TSENS_TM_SN_STATUS(tmdev->tsens_tm_addr);
	void __iomem *trdy = TSENS_TM_TRDY(tmdev->tsens_tm_addr);
	unsigned int code;
	int last_temp, last_temp2, last_temp3, count;

	if (ctrl->stopping)
		return -ENODEV;
	code = readl_relaxed_no_log(trdy);
	if (!(code & TSENS_TM_TRDY_FIRST_ROUND_COMPLETE)) {
		for (count = 0; count < TSENS_RECOVERY_LOOP_COUNT; count++) {
			udelay(500);
			if (readl_relaxed_no_log(trdy) &
			    TSENS_TM_TRDY_FIRST_ROUND_COMPLETE)
				goto sensor_read;
		}

		/* Recheck just before starting an expensive group reset. */
		if (readl_relaxed_no_log(trdy) &
		    TSENS_TM_TRDY_FIRST_ROUND_COMPLETE)
			goto sensor_read;
		if (ctrl->notifying || !tsens2xxx_can_recover(ctrl)) {
			if (!ctrl->attempts)
				tsens2xxx_request_rearm(ctrl);
			return -EAGAIN;
		}
		return tsens2xxx_recover_locked(ctrl);
	}

sensor_read:
	tmdev->trdy_fail_ctr = 0;

	code = readl_relaxed_no_log(sensor_addr +
			(sensor->hw_id << TSENS_STATUS_ADDR_OFFSET));
	last_temp = code & TSENS_TM_SN_LAST_TEMP_MASK;

	if (code & TSENS_TM_SN_STATUS_VALID_BIT) {
		msm_tsens_convert_temp(last_temp, temp);
		goto dbg;
	}

	code = readl_relaxed_no_log(sensor_addr +
		(sensor->hw_id << TSENS_STATUS_ADDR_OFFSET));
	last_temp2 = code & TSENS_TM_SN_LAST_TEMP_MASK;
	if (code & TSENS_TM_SN_STATUS_VALID_BIT) {
		last_temp = last_temp2;
		msm_tsens_convert_temp(last_temp, temp);
		goto dbg;
	}

	code = readl_relaxed_no_log(sensor_addr +
			(sensor->hw_id <<
			TSENS_STATUS_ADDR_OFFSET));
	last_temp3 = code & TSENS_TM_SN_LAST_TEMP_MASK;
	if (code & TSENS_TM_SN_STATUS_VALID_BIT) {
		last_temp = last_temp3;
		msm_tsens_convert_temp(last_temp, temp);
		goto dbg;
	}

	if (last_temp == last_temp2)
		last_temp = last_temp2;
	else if (last_temp2 == last_temp3)
		last_temp = last_temp3;

	msm_tsens_convert_temp(last_temp, temp);

dbg:
	if (tmdev->ops->dbg)
		tmdev->ops->dbg(tmdev, (u32) sensor->hw_id,
					TSENS_DBG_LOG_TEMP_READS, temp);

	return 0;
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
	return rc;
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
		/* Never reset the group solely for an IRQ readback error. */
		if (ctrl->rearm_error && tsens2xxx_can_recover(ctrl)) {
			tsens2xxx_recover_locked(ctrl);
			goto out;
		}
		goto retry;
	}

	/* Thermal callbacks can take zone locks and read temperatures. */
	generation = ctrl->generation;
	ctrl->notifying = true;
	for (i = 0; i < TSENS_MAX_SENSORS; i++) {
		struct tsens_sensor *sensor = &tmdev->sensor[i];

		if (IS_ERR_OR_NULL(sensor->tzd))
			continue;
		if (!tmdev->ops->sensor_en(tmdev, i)) {
			rc = -ENODEV;
			continue;
		}
		if (tsens2xxx_read_locked(sensor, &temp)) {
			rc = -EAGAIN;
			continue;
		}
		mutex_unlock(&tsens_reinit_lock);
		of_thermal_handle_trip(sensor->tzd);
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
	else if (!(readl_relaxed_no_log(TSENS_TM_TRDY(tmdev->tsens_tm_addr)) &
		   TSENS_TM_TRDY_FIRST_ROUND_COMPLETE))
		rc = -EAGAIN;
	else if (!rc)
		rc = tsens2xxx_check_trips(tmdev) ?: irq_rc;
	if (!rc) {
		ctrl->attempts = 0;
		ctrl->rearm_error = 0;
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

static int tsens_tm_activate_trip_type(struct tsens_sensor *tm_sensor,
			int trip, enum thermal_device_mode mode)
{
	struct tsens_device *tmdev = NULL;
	unsigned int reg_cntl, mask;
	int rc = 0;

	/* clear the interrupt and unmask */
	if (!tm_sensor || trip < 0)
		return -EINVAL;

	tmdev = tm_sensor->tmdev;
	if (!tmdev)
		return -EINVAL;


	mask = (tm_sensor->hw_id);
	switch (trip) {
	case THERMAL_TRIP_CRITICAL:
		tmdev->sensor[tm_sensor->hw_id].thr_state.crit_th_state = mode;
		reg_cntl = readl_relaxed(TSENS_TM_CRITICAL_INT_MASK
						(tmdev->tsens_tm_addr));
		if (mode == THERMAL_DEVICE_DISABLED)
			writel_relaxed(reg_cntl | (1 << mask),
				(TSENS_TM_CRITICAL_INT_MASK
				(tmdev->tsens_tm_addr)));
		else
			writel_relaxed(reg_cntl & ~(1 << mask),
				(TSENS_TM_CRITICAL_INT_MASK
				(tmdev->tsens_tm_addr)));
		break;
	case THERMAL_TRIP_CONFIGURABLE_HI:
		tmdev->sensor[tm_sensor->hw_id].thr_state.high_th_state = mode;
		reg_cntl = readl_relaxed(TSENS_TM_UPPER_LOWER_INT_MASK
						(tmdev->tsens_tm_addr));
		if (mode == THERMAL_DEVICE_DISABLED)
			writel_relaxed(reg_cntl |
				(TSENS_TM_UPPER_INT_SET(mask)),
				(TSENS_TM_UPPER_LOWER_INT_MASK
				(tmdev->tsens_tm_addr)));
		else
			writel_relaxed(reg_cntl &
				~(TSENS_TM_UPPER_INT_SET(mask)),
				(TSENS_TM_UPPER_LOWER_INT_MASK
				(tmdev->tsens_tm_addr)));
		break;
	case THERMAL_TRIP_CONFIGURABLE_LOW:
		tmdev->sensor[tm_sensor->hw_id].thr_state.low_th_state = mode;
		reg_cntl = readl_relaxed(TSENS_TM_UPPER_LOWER_INT_MASK
						(tmdev->tsens_tm_addr));
		if (mode == THERMAL_DEVICE_DISABLED)
			writel_relaxed(reg_cntl | (1 << mask),
			(TSENS_TM_UPPER_LOWER_INT_MASK
						(tmdev->tsens_tm_addr)));
		else
			writel_relaxed(reg_cntl & ~(1 << mask),
			(TSENS_TM_UPPER_LOWER_INT_MASK
						(tmdev->tsens_tm_addr)));
		break;
	default:
		rc = -EINVAL;
	}

	/* Activate and enable the respective trip threshold setting */
	mb();

	return rc;
}

static int tsens2xxx_set_trip_temp(struct tsens_sensor *tm_sensor,
						int low_temp, int high_temp)
{
	unsigned int reg_cntl;
	unsigned long flags;
	struct tsens_device *tmdev = NULL;
	struct tsens_controller *ctrl;
	bool resetting;
	int rc = 0;

	if (!tm_sensor)
		return -EINVAL;

	tmdev = tm_sensor->tmdev;
	if (!tmdev)
		return -EINVAL;

	pr_debug("%s: sensor:%d low_temp(mdegC):%d, high_temp(mdegC):%d\n",
			__func__, tm_sensor->hw_id, low_temp, high_temp);

	/*
	 * Thermal core may issue set_trips after a failed temperature read.
	 * Its previous window must not overwrite settings during SCM.
	 */
	ctrl = tsens_controller(tmdev);
	resetting = atomic_read_acquire(&in_tsens_reinit);
	mutex_lock(&tsens_reinit_lock);
	if (ctrl->stopping) {
		rc = -ENODEV;
		goto out;
	}
	if (resetting || (ctrl->attempts && !ctrl->notifying &&
	    !(readl_relaxed_no_log(TSENS_TM_TRDY(tmdev->tsens_tm_addr)) &
	      TSENS_TM_TRDY_FIRST_ROUND_COMPLETE))) {
		if (!ctrl->attempts || ctrl->notifying)
			tsens2xxx_request_rearm(ctrl);
		goto out;
	}
	spin_lock_irqsave(&tmdev->tsens_upp_low_lock, flags);

	if (high_temp != INT_MAX) {
		tmdev->sensor[tm_sensor->hw_id].thr_state.high_temp = high_temp;
		reg_cntl = readl_relaxed((TSENS_TM_SN_UPPER_LOWER_THRESHOLD
				(tmdev->tsens_tm_addr)) +
				(tm_sensor->hw_id *
				TSENS_TM_SN_ADDR_OFFSET));
		high_temp /= TSENS_TM_SCALE_DECI_MILLIDEG;
		high_temp = TSENS_TM_UPPER_THRESHOLD_SET(high_temp);
		high_temp &= TSENS_TM_UPPER_THRESHOLD_MASK;
		reg_cntl &= ~TSENS_TM_UPPER_THRESHOLD_MASK;
		writel_relaxed(reg_cntl | high_temp,
			(TSENS_TM_SN_UPPER_LOWER_THRESHOLD
				(tmdev->tsens_tm_addr) +
			(tm_sensor->hw_id * TSENS_TM_SN_ADDR_OFFSET)));
	}

	if (low_temp != INT_MIN) {
		tmdev->sensor[tm_sensor->hw_id].thr_state.low_temp = low_temp;
		reg_cntl = readl_relaxed((TSENS_TM_SN_UPPER_LOWER_THRESHOLD
				(tmdev->tsens_tm_addr)) +
				(tm_sensor->hw_id *
				TSENS_TM_SN_ADDR_OFFSET));
		low_temp /= TSENS_TM_SCALE_DECI_MILLIDEG;
		low_temp &= TSENS_TM_LOWER_THRESHOLD_MASK;
		reg_cntl &= ~TSENS_TM_LOWER_THRESHOLD_MASK;
		writel_relaxed(reg_cntl | low_temp,
			(TSENS_TM_SN_UPPER_LOWER_THRESHOLD
				(tmdev->tsens_tm_addr) +
			(tm_sensor->hw_id * TSENS_TM_SN_ADDR_OFFSET)));
	}

	/* Set trip temperature thresholds */
	mb();

	if (high_temp != INT_MAX) {
		rc = tsens_tm_activate_trip_type(tm_sensor,
				THERMAL_TRIP_CONFIGURABLE_HI,
				THERMAL_DEVICE_ENABLED);
		if (rc) {
			pr_err("trip high enable error :%d\n", rc);
			goto fail;
		}
	} else {
		rc = tsens_tm_activate_trip_type(tm_sensor,
				THERMAL_TRIP_CONFIGURABLE_HI,
				THERMAL_DEVICE_DISABLED);
		if (rc) {
			pr_err("trip high disable error :%d\n", rc);
			goto fail;
		}
	}

	if (low_temp != INT_MIN) {
		rc = tsens_tm_activate_trip_type(tm_sensor,
				THERMAL_TRIP_CONFIGURABLE_LOW,
				THERMAL_DEVICE_ENABLED);
		if (rc) {
			pr_err("trip low enable activation error :%d\n", rc);
			goto fail;
		}
	} else {
		rc = tsens_tm_activate_trip_type(tm_sensor,
				THERMAL_TRIP_CONFIGURABLE_LOW,
				THERMAL_DEVICE_DISABLED);
		if (rc) {
			pr_err("trip low disable error :%d\n", rc);
			goto fail;
		}
	}

fail:
	spin_unlock_irqrestore(&tmdev->tsens_upp_low_lock, flags);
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
	mutex_unlock(&tsens_reinit_lock);

	return IRQ_HANDLED;
}

/*
 * The ONESHOT IRQ stays masked until SCM releases the group. Acknowledge
 * only asserted upper/lower lines, then replay every registered zone even
 * if another controller timed out before issuing the SCM call.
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
	/* A persistent line must not keep resetting the retry budget. */
	if (!ctrl->attempts || ctrl->notifying)
		tsens2xxx_request_rearm(ctrl);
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

	for (i = 0; i < TSENS_MAX_SENSORS; i++) {
		bool upper_thr = false, lower_thr = false;
		int high_code, low_code, rc;
		u32 int_mask, int_mask_val;

		if (IS_ERR_OR_NULL(tm->sensor[i].tzd))
			continue;

		rc = atomic_read_acquire(&in_tsens_reinit);
		mutex_lock(&tsens_reinit_lock);
		if (rc || tsens2xxx_read_locked(&tm->sensor[i], &temp)) {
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
			if (high_code > temp / TSENS_TM_SCALE_DECI_MILLIDEG) {
				pr_debug("Re-arm high threshold\n");
				rc = tsens_tm_activate_trip_type(
					&tm->sensor[i],
					THERMAL_TRIP_CONFIGURABLE_HI,
					THERMAL_DEVICE_ENABLED);
				if (rc)
					pr_err("high rearm failed:%d\n", rc);
			} else {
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
			if (low_code < temp / TSENS_TM_SCALE_DECI_MILLIDEG) {
				pr_debug("Re-arm low threshold\n");
				rc = tsens_tm_activate_trip_type(
					&tm->sensor[i],
					THERMAL_TRIP_CONFIGURABLE_LOW,
					THERMAL_DEVICE_ENABLED);
				if (rc)
					pr_err("low rearm failed:%d\n", rc);
			} else {
				lower_thr = true;
				tm->sensor[i].thr_state.low_th_state =
						THERMAL_DEVICE_DISABLED;
			}
		}
		/* Complete the ACK before the next group reset. */
		mb();
		spin_unlock_irqrestore(&tm->tsens_upp_low_lock, flags);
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
		tsens2xxx_request_rearm(tsens_controller(tmdev));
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
