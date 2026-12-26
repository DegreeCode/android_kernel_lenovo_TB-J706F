/*
 *  Copyright (C) 2012 Intel Corp
 *  Copyright (C) 2012 Durgadoss R <durgadoss.r@intel.com>
 *  Copyright (c) 2017, The Linux Foundation. All rights reserved.
 *
 *  ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; version 2 of the License.
 *
 *  This program is distributed in the hope that it will be useful, but
 *  WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  General Public License for more details.
 *
 *  ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 */

#include <linux/slab.h>
#include <linux/thermal.h>
#include <trace/events/thermal.h>

#include "thermal_core.h"

/* All cooling devices on a trip share its hysteresis, even across rebind. */
static int low_limits_bind(struct thermal_zone_device *tz)
{
	struct thermal_instance *instance;
	unsigned long *active;

	active = devm_kzalloc(&tz->device, sizeof(*active), GFP_KERNEL);
	if (!active)
		return -ENOMEM;
	/* Re-selecting the current policy also unbinds and binds it. */
	if (tz->governor && tz->governor->bind_to_tz == low_limits_bind) {
		list_for_each_entry(instance, &tz->thermal_instances, tz_node)
			if (instance->trip >= 0 && instance->trip < tz->trips &&
			    instance->target != THERMAL_NO_TARGET)
				*active |= BIT(instance->trip);
	}
	tz->governor_data = active;
	tz->passive = hweight_long(*active);
	return 0;
}

static void low_limits_unbind(struct thermal_zone_device *tz)
{
	devm_kfree(&tz->device, tz->governor_data);
	tz->governor_data = NULL;
	tz->passive = 0;
}

static void thermal_zone_trip_update(struct thermal_zone_device *tz, int trip)
{
	int trip_temp, hyst = 0;
	enum thermal_trip_type trip_type;
	struct thermal_instance *instance;
	unsigned long *active, target;
	bool throttle, old;

	if (trip < 0 || trip >= tz->trips ||
	    tz->ops->get_trip_temp(tz, trip, &trip_temp) ||
	    tz->ops->get_trip_type(tz, trip, &trip_type))
		return;
	if (tz->ops->get_trip_hyst &&
	    tz->ops->get_trip_hyst(tz, trip, &hyst))
		return;

	mutex_lock(&tz->lock);
	if (!tz->governor || tz->governor->bind_to_tz != low_limits_bind ||
	    !tz->governor_data || tz->temperature == THERMAL_TEMP_INVALID ||
	    tz->temperature == THERMAL_TEMP_INVALID_LOW)
		goto out;

	active = tz->governor_data;
	/* A mode change explicitly clears passive requests. */
	if (!tz->passive)
		*active = 0;
	old = !!(*active & BIT(trip));
	throttle = tz->temperature <= trip_temp ||
		   (old && tz->temperature < (s64)trip_temp + hyst);
	if (throttle)
		*active |= BIT(trip);
	else
		*active &= ~BIT(trip);
	tz->passive = hweight_long(*active);
	if (old != throttle)
		trace_thermal_zone_trip(tz, trip, trip_type, throttle);

	list_for_each_entry(instance, &tz->thermal_instances, tz_node) {
		if (instance->trip != trip)
			continue;

		target = throttle ? instance->upper : THERMAL_NO_TARGET;
		if (instance->initialized && instance->target == target)
			continue;

		/* Publish the target after any older retry has finished. */
		mutex_lock(&instance->cdev->lock);
		instance->target = target;
		instance->cdev->updated = false;
		mutex_unlock(&instance->cdev->lock);
		instance->initialized = true;
	}
out:
	mutex_unlock(&tz->lock);
}

/**
 * low_limits_throttle - throttles devices associated with the given zone
 * @tz - thermal_zone_device
 * @trip - the trip point
 *
 * Throttling Logic: If the sensor reading goes below a trip point, the
 * pre-defined mitigation will be applied for the cooling device.
 * If the sensor reading goes above the trip hysteresis, the
 * mitigation will be removed.
 */
static int low_limits_throttle(struct thermal_zone_device *tz, int trip)
{
	struct thermal_instance *instance;

	thermal_zone_trip_update(tz, trip);

	mutex_lock(&tz->lock);

	list_for_each_entry(instance, &tz->thermal_instances, tz_node)
		thermal_cdev_update(instance->cdev);

	mutex_unlock(&tz->lock);

	return 0;
}

static struct thermal_governor thermal_gov_low_limits_floor = {
	.name		= "low_limits_floor",
	.bind_to_tz	= low_limits_bind,
	.unbind_from_tz = low_limits_unbind,
	.throttle	= low_limits_throttle,
	.min_state_throttle = 1,
};

static struct thermal_governor thermal_gov_low_limits_cap = {
	.name		= "low_limits_cap",
	.bind_to_tz	= low_limits_bind,
	.unbind_from_tz = low_limits_unbind,
	.throttle	= low_limits_throttle,
};

int thermal_gov_low_limits_register(void)
{
	thermal_register_governor(&thermal_gov_low_limits_cap);
	return thermal_register_governor(&thermal_gov_low_limits_floor);
}

void thermal_gov_low_limits_unregister(void)
{
	thermal_unregister_governor(&thermal_gov_low_limits_cap);
	thermal_unregister_governor(&thermal_gov_low_limits_floor);
}
