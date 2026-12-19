// SPDX-License-Identifier: GPL-2.0-only
/*
 * Replay the two BOB policies and exercise independent LDOs on one input.
 * The providers capture every command. A Linux use count proves neither
 * hardware enablement nor a measured voltage.
 */
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <soc/qcom/j706f-ao-clock.h>
#include <soc/qcom/j706f-bob.h>
#include <soc/qcom/j706f-owner-cx.h>

#include "j706f-diag.h"

#define TOUCH DIAG_TAG "TOUCH "

enum bob_step {
	BOARD = 1, CLOCKS, OPEN_BOB, OPEN_CX, GET_AO, DEFAULTS, GET_CX, SYNC_PAIRS,
	FIRST_ON, FIRST_BOTH, FIRST_DROP, FIRST_OFF,
	SECOND_ON, SECOND_BOTH, SECOND_DROP, SECOND_OFF,
	PUT_CX, CLOSE, VERIFY, RECHECK,
};

struct bob_trial {
	struct j706f_bob_status b;
	struct j706f_owner_cx_status c;
	enum bob_step step;
	bool fixture;
};

static void __init sample(struct bob_trial *t)
{
	j706f_bob_status(&t->b);
	j706f_owner_cx_status(&t->c);
}

static bool __init domain_ok(const struct bob_trial *t, u32 arc, u32 mask, u32 exact)
{
	const struct j706f_owner_cx_status *c = &t->c;
	const u32 target = t->fixture ? 3 : 2;

	return c->commands == arc && c->synced == mask && c->exact == exact &&
		c->cx_max == 6 && c->mx_max == (t->fixture ? 6 : 4) &&
		c->cx_target == target && c->mx_target == target &&
		c->mx_level == (t->fixture ? 64 : 192) &&
		c->ao_users == !!arc && c->ao_level == (arc ? 64 : 0) &&
		c->retained == (arc == 30);
}

static bool __init supply_ok(const struct bob_trial *t, bool l7, bool l11, u32 words,
			     bool defaults, bool closed)
{
	const struct j706f_bob_status *b = &t->b;

	return b->users == (u32)l7 + l11 && b->l7 == l7 && b->l11 == l11 &&
		b->commands == words && b->exact == closed &&
		b->defaults == (defaults ? 6 : 0) && b->mv == (defaults ? 3296 : 0) &&
		b->sleep == (defaults ? 2 : 0) && b->wake == (defaults ? 6 : 0) &&
		b->active == (defaults ? 6 : 0);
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

/* Drop the older reference first so each LDO must keep its sibling alive. */
static int __init cycle(struct bob_trial *t, bool reverse)
{
	const unsigned int first = reverse ? 11 : 7;
	const unsigned int second = reverse ? 7 : 11;
	u32 both, survivor, users, full, single;
	int ret;

	t->step = reverse ? SECOND_ON : FIRST_ON;
	ret = j706f_bob_enable(first);
	if (ret)
		return ret;
	sample(t);
	if (!supply_ok(t, !reverse, reverse, reverse ? 13 : 5, true, false) ||
	    !domain_ok(t, 24, 15, 0))
		return -ESTALE;

	t->step = reverse ? SECOND_BOTH : FIRST_BOTH;
	ret = j706f_bob_enable(second);
	if (ret)
		return ret;
	sample(t);
	if (!supply_ok(t, true, true, reverse ? 14 : 8, true, false) ||
	    !domain_ok(t, 24, 15, 0))
		return -ESTALE;
	both = t->b.users;
	full = t->b.commands;

	t->step = reverse ? SECOND_DROP : FIRST_DROP;
	ret = j706f_bob_disable(first);
	if (ret)
		return ret;
	sample(t);
	if (!supply_ok(t, reverse, !reverse, reverse ? 15 : 9, true, false) ||
	    !domain_ok(t, 24, 15, 0))
		return -ESTALE;
	survivor = t->b.l7 ? 7 : 11;
	users = t->b.users;
	single = t->b.commands;

	t->step = reverse ? SECOND_OFF : FIRST_OFF;
	ret = j706f_bob_disable(second);
	if (ret)
		return ret;
	sample(t);
	if (!supply_ok(t, false, false, reverse ? 17 : 11, true, false) ||
	    !domain_ok(t, 24, 15, 0))
		return -ESTALE;

	if (reverse)
		pr_info(TOUCH "SECOND both=%u survivor=%u users=%u full=%u single=%u off=%u\n",
			both, survivor, users, full, single, t->b.commands);
	else
		pr_info(TOUCH "FIRST both=%u survivor=%u users=%u full=%u single=%u off=%u\n",
			both, survivor, users, full, single, t->b.commands);
	return 0;
}

static int __init transfer(struct bob_trial *t)
{
	const struct j706f_owner_cx_status *c = &t->c;
	const struct j706f_bob_status *b = &t->b;
	int ret;

	sample(t);
	if (!domain_ok(t, 0, 0, 0) || !supply_ok(t, false, false, 0, false, false))
		return -ESTALE;
	t->step = GET_AO;
	ret = j706f_owner_ao_get();
	if (ret)
		return ret;
	sample(t);
	if (!domain_ok(t, 6, 0, 0) || !supply_ok(t, false, false, 0, false, false))
		return -ESTALE;
	pr_info(TOUCH "AO users=%u level=%u arc=%u\n", c->ao_users, c->ao_level, c->commands);

	t->step = DEFAULTS;
	ret = j706f_bob_defaults();
	if (ret)
		return ret;
	sample(t);
	if (!domain_ok(t, 6, 0, 0) || !supply_ok(t, false, false, 0, true, false))
		return -ESTALE;
	pr_info(TOUCH "DEFAULT mv=%u sleep=%u wake=%u active=%u words=%u\n",
		b->mv, b->sleep, b->wake, b->active, b->defaults);

	t->step = GET_CX;
	ret = j706f_owner_cx_get();
	if (ret)
		return ret;
	sample(t);
	if (!domain_ok(t, 12, 0, 0) || !supply_ok(t, false, false, 0, true, false))
		return -ESTALE;
	t->step = SYNC_PAIRS;
	ret = j706f_owner_cx_sync();
	if (ret)
		return ret;
	sample(t);
	if (!domain_ok(t, 24, 15, 0) || !supply_ok(t, false, false, 0, true, false))
		return -ESTALE;
	pr_info(TOUCH "SYNC mask=%u cx=%u mx=%u mx_level=%u arc=%u\n",
		c->synced, c->cx_target, c->mx_target, c->mx_level, c->commands);

	ret = cycle(t, false);
	if (!ret)
		ret = cycle(t, true);
	if (ret)
		return ret;

	t->step = PUT_CX;
	ret = j706f_owner_cx_put();
	if (ret)
		return ret;
	sample(t);
	if (!domain_ok(t, 30, 15, 0) || !supply_ok(t, false, false, 17, true, false) ||
	    !j706f_owner_ao_safe())
		return -ESTALE;
	pr_info(TOUCH "FLOOR users=%u cx=%u mx=%u arc=%u\n",
		c->ao_users, c->cx_target, c->mx_target, c->commands);
	return 0;
}

static int __init bob_run(struct bob_trial *t)
{
	u32 hz, branches;
	int ret, clean;

	t->step = CLOCKS;
	ret = check_bus(t->fixture, &hz, &branches);
	if (ret)
		return ret;
	pr_info(TOUCH "SOURCE hz=%u branches=%u\n", hz, branches);
	t->step = OPEN_BOB;
	ret = j706f_bob_open(t->fixture);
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
	clean = j706f_bob_close();
	return ret ?: clean;
}

void __init j706f_touch_bob_observe(bool fixture, bool providers_ok)
{
	struct bob_trial t = { .step = BOARD, .fixture = fixture };
	u32 hz, branches;
	int ret = -ENODEV;

	pr_info(TOUCH "BEGIN fixture=%u capture=1\n", fixture);
	if (providers_ok && (fixture ? of_machine_is_compatible("linux,dummy-virt") :
			     of_machine_is_compatible("lenovo,tb-j706f-touch-bob")))
		ret = bob_run(&t);
	if (!ret)
		msleep(250);
	sample(&t);
	if (!ret) {
		t.step = VERIFY;
		if (!domain_ok(&t, 30, 15, 1) || !supply_ok(&t, false, false, 17, true, true) ||
		    !j706f_owner_ao_safe()) {
			ret = -ESTALE;
		} else {
			t.step = RECHECK;
			ret = check_bus(fixture, &hz, &branches);
		}
	}
	if (ret && t.step >= OPEN_CX) {
		int clean = j706f_owner_ao_abort();

		sample(&t);
		if (clean)
			t.c.exact = 0;
	}
	pr_info(TOUCH "CLOSED bob=%u cx=%u mask=%u retained=%u users=%u submitted=0 transfers=0\n",
		t.b.exact, t.c.exact, t.c.synced, t.c.retained, t.b.users);
	if (ret)
		pr_err(TOUCH "ERROR stage=%u code=%d\n", t.step, ret);
	pr_info(TOUCH "END result=%d\n", ret);
}
