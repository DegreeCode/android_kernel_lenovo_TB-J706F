// SPDX-License-Identifier: GPL-2.0-only
/*
 * Keep the active-only CPU bus consumer separate from the temporary
 * normal user. Inspect its active and wake floor after the latter leaves.
 * This is a RAM-only provider test. No captured request reaches RPMh.
 */
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <soc/qcom/j706f-ao-clock.h>
#include <soc/qcom/j706f-owner-cx.h>
#include <soc/qcom/j706f-owner-rail.h>

#include "j706f-diag.h"

#define TOUCH DIAG_TAG "TOUCH "

enum ao_step {
	BOARD = 1, OPEN_RAIL, OPEN_CX, BASELINE, SOURCE, GET_AO, GET_RAIL, GET_CX,
	ACQUIRED, SYNC_PAIRS, JOIN_RAIL, HAND_OFF, PUT_CX, PUT_RAIL, RELEASED,
	CLOSE, VERIFY,
};

struct ao_trial {
	struct j706f_owner_rail_status r;
	struct j706f_owner_cx_status c;
	enum ao_step step;
	bool fixture;
};

static void __init sample(struct ao_trial *t)
{
	j706f_owner_rail_status(&t->r);
	j706f_owner_cx_status(&t->c);
}

/* Check the board and fixture separately, including both ARC level tables. */
static bool __init matches(const struct ao_trial *t, u32 users, u32 rail,
			   u32 arc, u32 mask, u32 exact)
{
	const struct j706f_owner_cx_status *c = &t->c;
	const u32 target = t->fixture ? 3 : 2;

	return t->r.users == users && t->r.commands == rail && t->r.exact == exact &&
		c->commands == arc && c->synced == mask && c->exact == exact &&
		c->cx_max == 6 && c->mx_max == (t->fixture ? 6 : 4) &&
		c->cx_target == target && c->mx_target == target &&
		c->mx_level == (t->fixture ? 64 : 192) &&
		c->ao_users == !!arc && c->ao_level == (arc ? 64 : 0) &&
		c->retained == (arc == 30);
}

static int __init check_bus(bool fixture, u32 *hz, u32 *branches)
{
	int ret = 0;

	if (fixture) {
		*hz = 19200000;
		*branches = 3;
	} else {
		ret = j706f_ao_clock(hz, branches);
	}
	if (ret)
		return ret;
	return *hz == 19200000 && *branches == 3 ? 0 : -ESTALE;
}

static int __init transfer(struct ao_trial *t)
{
	const struct j706f_owner_rail_status *r = &t->r;
	const struct j706f_owner_cx_status *c = &t->c;
	u32 hz, branches, shared, dummy;
	int ret;

	t->step = BASELINE;
	sample(t);
	if (!matches(t, 0, 0, 0, 0, 0))
		return -EINVAL;
	t->step = SOURCE;
	ret = j706f_owner_rail_parent(&shared, &dummy);
	if (ret || shared != !t->fixture || dummy != 1)
		return ret ?: -ENODEV;
	ret = check_bus(t->fixture, &hz, &branches);
	if (ret)
		return ret;
	pr_info(TOUCH "SOURCE hz=%u branches=%u shared=%u dummy=%u\n",
		hz, branches, shared, dummy);

	t->step = GET_AO;
	ret = j706f_owner_ao_get();
	if (ret)
		return ret;
	sample(t);
	if (!matches(t, 0, 0, 6, 0, 0))
		return -ESTALE;
	pr_info(TOUCH "AO users=%u level=%u arc=%u\n", c->ao_users, c->ao_level, c->commands);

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
	if (!matches(t, 1, 2, 12, 0, 0))
		return -ESTALE;
	pr_info(TOUCH "ACQUIRE users=%u rail=%u arc=%u cx_max=%u mx_max=%u\n",
		r->users, r->commands, c->commands, c->cx_max, c->mx_max);

	t->step = SYNC_PAIRS;
	ret = j706f_owner_cx_sync();
	if (ret)
		return ret;
	sample(t);
	if (!matches(t, 1, 2, 24, 15, 0))
		return -ESTALE;
	pr_info(TOUCH "SYNC mask=%u cx=%u mx=%u mx_level=%u arc=%u\n",
		c->synced, c->cx_target, c->mx_target, c->mx_level, c->commands);

	t->step = JOIN_RAIL;
	ret = j706f_owner_rail_join();
	if (ret)
		return ret;
	sample(t);
	if (!matches(t, 2, 2, 24, 15, 0))
		return -ESTALE;
	pr_info(TOUCH "JOIN users=%u rail=%u\n", r->users, r->commands);

	t->step = HAND_OFF;
	ret = j706f_owner_rail_handoff();
	if (ret)
		return ret;
	sample(t);
	if (!matches(t, 1, 2, 24, 15, 0))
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
	if (!matches(t, 0, 3, 30, 15, 0) || !j706f_owner_ao_safe())
		return -ESTALE;
	ret = j706f_owner_rail_parent(&shared, &dummy);
	if (ret || shared != !t->fixture || dummy != 1)
		return ret ?: -ESTALE;
	pr_info(TOUCH "RELEASE users=%u rail=%u arc=%u\n", r->users, r->commands, c->commands);
	/* The provider checked both ACTIVE/WAKE/SLEEP triplets before setting retained. */
	pr_info(TOUCH "FLOOR users=%u active_cx=%u active_mx=%u wake_cx=%u wake_mx=%u sleep=0\n",
		c->ao_users, c->cx_target, c->mx_target, c->cx_target, c->mx_target);
	return 0;
}

static int __init ao_run(struct ao_trial *t)
{
	int ret, clean;

	t->step = OPEN_RAIL;
	ret = j706f_owner_rail_open(t->fixture);
	if (ret)
		return ret;
	t->step = OPEN_CX;
	ret = j706f_owner_cx_open(t->fixture);
	if (!ret) {
		ret = transfer(t);
		if (!ret)
			t->step = CLOSE;
		clean = j706f_owner_cx_close();
		ret = ret ?: clean;
	}
	clean = j706f_owner_rail_close();
	return ret ?: clean;
}

void __init j706f_touch_ao_observe(bool fixture, bool providers_ok)
{
	struct ao_trial t = { .step = BOARD, .fixture = fixture };
	u32 hz, branches;
	int ret = -ENODEV;

	pr_info(TOUCH "BEGIN fixture=%u capture=1\n", fixture);
	if (providers_ok && (fixture ? of_machine_is_compatible("linux,dummy-virt") :
			     of_machine_is_compatible("lenovo,tb-j706f-touch-ao")))
		ret = ao_run(&t);

	/* Let pending domain idle work run after both normal handles close. */
	if (!ret)
		msleep(250);
	sample(&t);
	if (!ret) {
		t.step = VERIFY;
		if (!matches(&t, 0, 3, 30, 15, 1) || !j706f_owner_ao_safe())
			ret = -ESTALE;
		else
			ret = check_bus(fixture, &hz, &branches);
	}
	if (ret && t.step != BOARD) {
		int clean = j706f_owner_ao_abort();

		sample(&t);
		if (clean)
			t.c.exact = 0;
	}
	pr_info(TOUCH "CLOSED rail=%u cx=%u mask=%u retained=%u submitted=0 transfers=0\n",
		t.r.exact, t.c.exact, t.c.synced, t.c.retained);
	if (ret)
		pr_err(TOUCH "ERROR stage=%u code=%d\n", t.step, ret);
	pr_info(TOUCH "END result=%d\n", ret);
}
