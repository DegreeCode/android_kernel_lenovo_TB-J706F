/*
 *  thermal_helpers.c - helper functions to handle thermal devices
 *
 *  Copyright (C) 2016 Eduardo Valentin <edubezval@gmail.com>
 *
 *  Highly based on original thermal_core.c
 *  Copyright (C) 2008 Intel Corp
 *  Copyright (C) 2008 Zhang Rui <rui.zhang@intel.com>
 *  Copyright (C) 2008 Sujith Thomas <sujith.thomas@intel.com>
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; version 2 of the License.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/sysfs.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/string.h>

#include <trace/events/thermal.h>

#include "thermal_core.h"

int get_tz_trend(struct thermal_zone_device *tz, int trip)
{
	enum thermal_trend trend;

	if (tz->emul_temperature || !tz->ops->get_trend ||
	    tz->ops->get_trend(tz, trip, &trend)) {
		if (tz->temperature > tz->last_temperature)
			trend = THERMAL_TREND_RAISING;
		else if (tz->temperature < tz->last_temperature)
			trend = THERMAL_TREND_DROPPING;
		else
			trend = THERMAL_TREND_STABLE;
	}

	return trend;
}
EXPORT_SYMBOL(get_tz_trend);

struct thermal_instance *
get_thermal_instance(struct thermal_zone_device *tz,
		     struct thermal_cooling_device *cdev, int trip)
{
	struct thermal_instance *pos = NULL;
	struct thermal_instance *target_instance = NULL;

	mutex_lock(&tz->lock);
	mutex_lock(&cdev->lock);

	list_for_each_entry(pos, &tz->thermal_instances, tz_node) {
		if (pos->tz == tz && pos->trip == trip && pos->cdev == cdev) {
			target_instance = pos;
			break;
		}
	}

	mutex_unlock(&cdev->lock);
	mutex_unlock(&tz->lock);

	return target_instance;
}
EXPORT_SYMBOL(get_thermal_instance);

int thermal_zone_get_temp_locked(struct thermal_zone_device *tz, int *temp)
{
	int ret = -EINVAL;
	int count;
	int crit_temp = INT_MAX;
	enum thermal_trip_type type;

	lockdep_assert_held(&tz->lock);
	/* A sensor may have detached while this reader waited for the lock. */
	if (!tz->ops->get_temp)
		return ret;
	ret = tz->ops->get_temp(tz, temp);
	if (ret)
		return ret;

	if (IS_ENABLED(CONFIG_THERMAL_EMULATION) && tz->emul_temperature) {
		for (count = 0; count < tz->trips; count++) {
			ret = tz->ops->get_trip_type(tz, count, &type);
			if (!ret && type == THERMAL_TRIP_CRITICAL) {
				ret = tz->ops->get_trip_temp(tz, count,
						&crit_temp);
				break;
			}
		}

		/*
		 * Only allow emulating a temperature when the real temperature
		 * is below the critical temperature so that the emulation code
		 * cannot hide critical conditions.
		 */
		if (!ret && *temp < crit_temp)
			*temp = tz->emul_temperature;
	}
	trace_thermal_query_temp(tz, *temp);
	return ret;
}

/**
 * thermal_zone_get_temp() - returns the temperature of a thermal zone
 * @tz: a valid pointer to a struct thermal_zone_device
 * @temp: a valid pointer to where to store the resulting temperature.
 *
 * When a valid thermal zone reference is passed, it will fetch its
 * temperature and fill @temp.
 *
 * Return: On success returns 0, an error code otherwise
 */
int thermal_zone_get_temp(struct thermal_zone_device *tz, int *temp)
{
	int ret;

	if (IS_ERR_OR_NULL(tz))
		return -EINVAL;

	mutex_lock(&tz->lock);
	ret = thermal_zone_get_temp_locked(tz, temp);
	mutex_unlock(&tz->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(thermal_zone_get_temp);

void thermal_zone_set_trips(struct thermal_zone_device *tz)
{
	int low = -INT_MAX;
	int high = INT_MAX;
	int trip_temp, hysteresis;
	int i, ret;

	mutex_lock(&tz->lock);

	if (!tz->ops->set_trips || !tz->ops->get_trip_hyst)
		goto exit;

	for (i = 0; i < tz->trips; i++) {
		int trip_low;

		tz->ops->get_trip_temp(tz, i, &trip_temp);
		tz->ops->get_trip_hyst(tz, i, &hysteresis);

		trip_low = trip_temp - hysteresis;

		if (trip_low < tz->temperature && trip_low > low)
			low = trip_low;

		if (trip_temp > tz->temperature && trip_temp < high)
			high = trip_temp;
	}

	tz->prev_low_trip = low;
	tz->prev_high_trip = high;

	dev_dbg(&tz->device,
		"new temperature boundaries: %d < x < %d\n", low, high);

	/*
	 * Set a temperature window. When this window is left the driver
	 * must inform the thermal core via thermal_zone_device_update.
	 */
	ret = tz->ops->set_trips(tz, low, high);
	if (ret)
		dev_err(&tz->device, "Failed to set trips: %d\n", ret);
	trace_thermal_set_trip(tz);

exit:
	mutex_unlock(&tz->lock);
}
EXPORT_SYMBOL_GPL(thermal_zone_set_trips);

int thermal_cdev_update_locked(struct thermal_cooling_device *cdev, bool retry)
{
	struct thermal_cooling_device_data *data =
		container_of(cdev, struct thermal_cooling_device_data, cdev);
	struct thermal_instance *instance;
	unsigned long current_target, min_target;
	int ret, min_ret = 0;

	lockdep_assert_held(&cdev->lock);
	if (data->removing)
		return -ENODEV;
	if (cdev->updated)
		return 0;

	/* Make sure cdev enters the deepest cooling state */
	current_target = cdev->sysfs_cur_state_req;
	min_target = cdev->sysfs_min_state_req;
	list_for_each_entry(instance, &cdev->thermal_instances, cdev_node) {
		struct thermal_governor *gov;
		unsigned long target = READ_ONCE(instance->target);

		dev_dbg(&cdev->device, "zone%d->target=%lu\n",
				instance->tz->id, target);
		if (target == THERMAL_NO_TARGET)
			continue;
		gov = READ_ONCE(instance->tz->governor);
		if (gov && gov->min_state_throttle) {
			if (target < min_target)
				min_target = target;
		} else {
			if (target > current_target)
				current_target = target;
		}
	}
	trace_cdev_update_start(cdev);
	if (cdev->ops->set_cur_state)
		ret = cdev->ops->set_cur_state(cdev, current_target);
	else
		ret = current_target ? -EOPNOTSUPP : 0;
	if (cdev->ops->set_min_state)
		min_ret = cdev->ops->set_min_state(cdev, min_target);
	cdev->updated = !ret && !min_ret;
	trace_cdev_update(cdev, current_target, min_target);
	if (ret || min_ret) {
		/* One delayed attempt, recomputing all votes under the lock. */
		if (!retry)
			queue_delayed_work(system_freezable_wq,
					   &data->retry_work,
					   msecs_to_jiffies(100));
		dev_warn_ratelimited(&cdev->device,
			"cooling update failed: cur=%lu (%d) min=%lu (%d)\n",
			current_target, ret, min_target, min_ret);
		ret = ret ?: min_ret;
		return ret < 0 ? ret : -EIO;
	}
	return 0;
}

void thermal_cdev_retry(struct work_struct *work)
{
	struct thermal_cooling_device_data *data =
		container_of(to_delayed_work(work),
			     struct thermal_cooling_device_data, retry_work);

	mutex_lock(&data->cdev.lock);
	thermal_cdev_update_locked(&data->cdev, true);
	mutex_unlock(&data->cdev.lock);
}

void thermal_cdev_cancel_retry(struct thermal_cooling_device *cdev)
{
	struct thermal_cooling_device_data *data =
		container_of(cdev, struct thermal_cooling_device_data, cdev);

	mutex_lock(&cdev->lock);
	data->removing = true;
	mutex_unlock(&cdev->lock);
	cancel_delayed_work_sync(&data->retry_work);
}

void thermal_cdev_update(struct thermal_cooling_device *cdev)
{
	mutex_lock(&cdev->lock);
	thermal_cdev_update_locked(cdev, false);
	mutex_unlock(&cdev->lock);
}
EXPORT_SYMBOL(thermal_cdev_update);

/**
 * thermal_zone_get_slope - return the slope attribute of the thermal zone
 * @tz: thermal zone device with the slope attribute
 *
 * Return: If the thermal zone device has a slope attribute, return it, else
 * return 1.
 */
int thermal_zone_get_slope(struct thermal_zone_device *tz)
{
	if (tz && tz->tzp)
		return tz->tzp->slope;
	return 1;
}
EXPORT_SYMBOL_GPL(thermal_zone_get_slope);

/**
 * thermal_zone_get_offset - return the offset attribute of the thermal zone
 * @tz: thermal zone device with the offset attribute
 *
 * Return: If the thermal zone device has a offset attribute, return it, else
 * return 0.
 */
int thermal_zone_get_offset(struct thermal_zone_device *tz)
{
	if (tz && tz->tzp)
		return tz->tzp->offset;
	return 0;
}
EXPORT_SYMBOL_GPL(thermal_zone_get_offset);
