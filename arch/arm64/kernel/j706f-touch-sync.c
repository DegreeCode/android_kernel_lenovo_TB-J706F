// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exercise an overlapping L7C handoff while both power domains are held.
 * The drivers validate each command instead of submitting it to RPMh.
 * The four software sync bits never grant permission to power a peripheral.
 */
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <soc/qcom/j706f-owner-cx.h>
#include <soc/qcom/j706f-owner-rail.h>

#include "j706f-diag.h"

#define TOUCH DIAG_TAG "TOUCH "

enum sync_step {
	BOARD = 1, OPEN_RAIL, OPEN_CX, BASELINE, GET_RAIL, GET_CX, ACQUIRED,
	SYNC_PAIRS, JOIN_RAIL, HAND_OFF, PUT_CX, PUT_RAIL, RELEASED, CLOSE,
};

struct sync_trial {
	struct j706f_owner_rail_status r;
	struct j706f_owner_cx_status c, table;
	enum sync_step step;
};

static void __init sample(struct sync_trial *t)
{
	j706f_owner_rail_status(&t->r);
	j706f_owner_cx_status(&t->c);
}

/* Reject selector drift even across calls which only affect L7C. */
static bool __init matches(const struct sync_trial *t, u32 users, u32 rail,
			   u32 arc, u32 synced, u32 exact)
{
	const struct j706f_owner_cx_status *c = &t->c, *base = &t->table;

	return t->r.users == users && t->r.commands == rail && t->r.exact == exact &&
		c->commands == arc && c->synced == synced && c->exact == exact &&
		c->cx_max == base->cx_max && c->mx_max == base->mx_max &&
		c->cx_target == base->cx_target && c->mx_target == base->mx_target &&
		c->mx_level == base->mx_level;
}

static int __init transfer(struct sync_trial *t, bool fixture)
{
	struct j706f_owner_cx_status *c = &t->c;
	struct j706f_owner_rail_status *r = &t->r;
	int ret;

	t->step = BASELINE;
	sample(t);
	t->table = *c;
	if (!matches(t, 0, 0, 0, 0, 0) ||
	    c->cx_max != 6 || c->mx_max != (fixture ? 6 : 4) ||
	    !c->cx_target || c->cx_target > c->cx_max ||
	    !c->mx_target || c->mx_target > c->mx_max ||
	    c->mx_level < 64 || c->mx_level >= 65535 ||
	    (fixture && (c->cx_target != 3 || c->mx_target != 3 || c->mx_level != 64)))
		return -EINVAL;

	t->step = GET_RAIL;
	ret = j706f_owner_rail_get();
	if (ret)
		return ret;
	t->step = GET_CX;
	ret = j706f_owner_cx_get();
	if (ret)
		return ret;
	t->step = ACQUIRED;
	sample(t);
	if (!matches(t, 1, 2, 6, 0, 0))
		return -ESTALE;
	pr_info(TOUCH "ACQUIRE users=%u rail=%u arc=%u cx_max=%u mx_max=%u\n",
		r->users, r->commands, c->commands, c->cx_max, c->mx_max);

	t->step = SYNC_PAIRS;
	ret = j706f_owner_cx_sync();
	if (ret)
		return ret;
	sample(t);
	if (!matches(t, 1, 2, 18, 15, 0))
		return -ESTALE;
	pr_info(TOUCH "SYNC mask=%u cx=%u mx=%u mx_level=%u arc=%u\n",
		c->synced, c->cx_target, c->mx_target, c->mx_level, c->commands);

	t->step = JOIN_RAIL;
	ret = j706f_owner_rail_join();
	if (ret)
		return ret;
	sample(t);
	if (!matches(t, 2, 2, 18, 15, 0))
		return -ESTALE;
	pr_info(TOUCH "JOIN users=%u rail=%u\n", r->users, r->commands);

	t->step = HAND_OFF;
	ret = j706f_owner_rail_handoff();
	if (ret)
		return ret;
	sample(t);
	if (!matches(t, 1, 2, 18, 15, 0))
		return -ESTALE;
	pr_info(TOUCH "HANDOFF users=%u rail=%u\n", r->users, r->commands);

	t->step = PUT_CX;
	ret = j706f_owner_cx_put();
	if (ret)
		return ret;
	t->step = PUT_RAIL;
	ret = j706f_owner_rail_put();
	if (ret)
		return ret;
	t->step = RELEASED;
	sample(t);
	if (!matches(t, 0, 3, 24, 15, 0))
		return -ESTALE;
	pr_info(TOUCH "RELEASE users=%u rail=%u arc=%u zero=1\n",
		r->users, r->commands, c->commands);
	return 0;
}

static int __init sync_run(struct sync_trial *t, bool fixture)
{
	int ret, clean;

	t->step = OPEN_RAIL;
	ret = j706f_owner_rail_open(fixture);
	if (ret)
		return ret;
	t->step = OPEN_CX;
	ret = j706f_owner_cx_open(fixture);
	if (!ret) {
		ret = transfer(t, fixture);
		if (!ret)
			t->step = CLOSE;
		/* Close also unwinds partially completed operations. */
		clean = j706f_owner_cx_close();
		ret = ret ?: clean;
	}
	clean = j706f_owner_rail_close();
	return ret ?: clean;
}

void __init j706f_touch_sync_observe(bool fixture, bool providers_ok)
{
	struct sync_trial t = { .step = BOARD };
	int ret = -ENODEV;

	pr_info(TOUCH "BEGIN fixture=%u capture=1\n", fixture);
	if (providers_ok && (fixture ? of_machine_is_compatible("linux,dummy-virt") :
			     of_machine_is_compatible("lenovo,tb-j706f-touch-sync")))
		ret = sync_run(&t, fixture);

	sample(&t);
	if (!ret && !matches(&t, 0, 3, 24, 0, 1))
		ret = -EIO;
	pr_info(TOUCH "CLOSED rail=%u cx=%u mask=%u submitted=0 transfers=0\n",
		t.r.exact, t.c.exact, t.c.synced);
	if (ret)
		pr_err(TOUCH "ERROR stage=%u code=%d\n", t.step, ret);
	pr_info(TOUCH "END result=%d\n", ret);
}
