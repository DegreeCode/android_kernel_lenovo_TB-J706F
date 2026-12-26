/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_BACKLIGHT_INTERNAL_H
#define _LINUX_BACKLIGHT_INTERNAL_H

#include <linux/backlight.h>

/* Private tracking leaves the exported backlight_device layout intact. */
struct backlight_data {
	struct backlight_device bd;
	int accepted_limit;
};

/*
 * Drivers that can queue an update and retry it outside update_status()
 * acknowledge the limit themselves. Serialize the entire request, including
 * retries, with ops_lock followed by update_lock.
 */
#define BL_CORE_EXPLICIT_LIMIT	(1 << 1)

static inline void backlight_limit_applied(struct backlight_device *bd,
					   int limit)
{
	struct backlight_data *data =
		container_of(bd, struct backlight_data, bd);

	WRITE_ONCE(data->accepted_limit, limit);
}

#endif
