// SPDX-License-Identifier: GPL-2.0-only
/*
 * First and last Linux consumers in a provider-only boot. Both providers
 * replace their RPMh transmit functions with bounded command checks. The
 * unsynced ARC clamp is intentional here. Never use this as power-good.
 */
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <soc/qcom/j706f-owner-cx.h>
#include <soc/qcom/j706f-owner-rail.h>

#include "j706f-diag.h"

#define TOUCH DIAG_TAG "TOUCH "

static int __init owner_check(bool active, u32 mx_max)
{
	struct j706f_owner_rail_status r;
	struct j706f_owner_cx_status c;

	j706f_owner_rail_status(&r);
	j706f_owner_cx_status(&c);
	if (r.users != active || r.commands != (active ? 2 : 3) ||
	    c.commands != (active ? 6 : 12) || c.cx_max != 6 ||
	    c.mx_max != mx_max || r.exact || c.exact)
		return -EIO;

	if (active)
		pr_info(TOUCH "ACQUIRE users=%u mv=3000 level=64 rail=%u arc=%u\n",
			r.users, r.commands, c.commands);
	else
		pr_info(TOUCH "RELEASE users=%u rail=%u arc=%u cx_max=%u mx_max=%u\n",
			r.users, r.commands, c.commands, c.cx_max, c.mx_max);
	return 0;
}

enum owner_step {
	BOARD = 1, OPEN_RAIL, OPEN_CX, BASELINE, GET_RAIL, GET_CX,
	ACQUIRED, PUT_CX, PUT_RAIL, RELEASED, CLOSE,
};

static int __init owner_cycle(bool fixture, u32 *mx_max, enum owner_step *stage)
{
	struct j706f_owner_rail_status r;
	struct j706f_owner_cx_status c;
	int ret, drop;

	*stage = OPEN_RAIL;
	ret = j706f_owner_rail_open(fixture);
	if (ret)
		return ret;
	*stage = OPEN_CX;
	ret = j706f_owner_cx_open(fixture);
	if (ret)
		goto close_rail;
	*stage = BASELINE;
	j706f_owner_rail_status(&r);
	j706f_owner_cx_status(&c);
	if (r.users || r.commands || r.exact || c.commands || c.exact ||
	    c.cx_max != 6 || !c.mx_max || c.mx_max > 15 || (fixture && c.mx_max != 6)) {
		ret = -EIO;
		goto close_cx;
	}
	*mx_max = c.mx_max;
	*stage = GET_RAIL;
	ret = j706f_owner_rail_get();
	if (ret)
		goto close_cx;
	*stage = GET_CX;
	ret = j706f_owner_cx_get();
	if (!ret) {
		*stage = ACQUIRED;
		ret = owner_check(true, *mx_max);
		if (!ret)
			*stage = PUT_CX;
		drop = j706f_owner_cx_put();
		ret = ret ?: drop;
	}
	if (!ret)
		*stage = PUT_RAIL;
	drop = j706f_owner_rail_put();
	ret = ret ?: drop;
	if (!ret) {
		*stage = RELEASED;
		ret = owner_check(false, *mx_max);
	}
	if (!ret)
		*stage = CLOSE;

	/* Close also unwinds a partially completed get or put. */
close_cx:
	drop = j706f_owner_cx_close();
	ret = ret ?: drop;
close_rail:
	drop = j706f_owner_rail_close();
	return ret ?: drop;
}

void __init j706f_touch_owner_observe(bool fixture, bool providers_ok)
{
	struct j706f_owner_rail_status r;
	struct j706f_owner_cx_status c;
	enum owner_step stage = BOARD;
	u32 mx_max = 0;
	int ret = -ENODEV;

	pr_info(TOUCH "BEGIN fixture=%u capture=1\n", fixture);
	if (providers_ok && (fixture ? of_machine_is_compatible("linux,dummy-virt") :
			     of_machine_is_compatible("lenovo,tb-j706f-touch-owner")))
		ret = owner_cycle(fixture, &mx_max, &stage);

	j706f_owner_rail_status(&r);
	j706f_owner_cx_status(&c);
	if (!ret && (r.exact != 1 || c.exact != 1 || r.users ||
		     r.commands != 3 || c.commands != 12 ||
		     c.cx_max != 6 || c.mx_max != mx_max))
		ret = -EIO;
	pr_info(TOUCH "CLOSED rail=%u cx=%u submitted=0 transfers=0\n", r.exact, c.exact);
	if (ret)
		pr_err(TOUCH "ERROR stage=%u code=%d\n", stage, ret);
	pr_info(TOUCH "END result=%d\n", ret);
}
