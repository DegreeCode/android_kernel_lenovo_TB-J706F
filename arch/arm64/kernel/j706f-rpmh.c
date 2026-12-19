// SPDX-License-Identifier: GPL-2.0-only
/*
 * Correlate the existing clock request with RSC completion. This observer
 * never submits a command. An idle controller cannot reveal which earlier
 * votes firmware has applied, so only compare the enabled slot contents.
 */
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <soc/qcom/j706f-rpmh.h>

#include "j706f-diag.h"

#define TRACE_RPMH DIAG_TAG "RPMH "

struct rpmh_sample {
	struct j706f_rpmh_status client;
	struct j706f_rsc_status rsc;
};

static int __init observe(struct rpmh_sample *sample)
{
	struct j706f_rpmh_status *c = &sample->client;
	struct j706f_rsc_status *r = &sample->rsc;
	int client, rsc;

	client = j706f_rpmh_observe(c);
	rsc = j706f_rsc_observe(r);
	if (client || rsc)
		return client ?: rsc;
	if (c->wake != 1 || c->active != 1 || c->done != 1 ||
	    c->cached != 1 || c->clean != 1 || c->blocked)
		return -EPROTO;
	if ((r->major != 2 && r->major != 3 && !(r->major == 1 && r->minor == 1)) ||
	    r->minor > 255 ||
	    !r->ncpt || r->ncpt > 16 || r->idle != 3 || r->sleep > 7 || r->wake > 7)
		return -EINVAL;
	if (r->attempts != 1 || r->triggered != 1 || r->irq != 1 ||
	    r->issued != 1 || r->complete != 1 || r->unchanged != 1)
		return -ESTALE;
	return 0;
}

static void __init report(const struct rpmh_sample *sample)
{
	const struct j706f_rpmh_status *c = &sample->client;
	const struct j706f_rsc_status *r = &sample->rsc;

	pr_info(TRACE_RPMH "CLIENT wake=%u active=%u done=%u cached=%u clean=%u blocked=%u\n",
		c->wake, c->active, c->done, c->cached, c->clean, c->blocked);
	pr_info(TRACE_RPMH "RSC major=%u minor=%u ncpt=%u idle=%u sleep=%u wake=%u\n",
		r->major, r->minor, r->ncpt, r->idle, r->sleep, r->wake);
	pr_info(TRACE_RPMH "TX attempts=%u triggered=%u irq=%u issued=%u complete=%u unchanged=%u\n",
		r->attempts, r->triggered, r->irq, r->issued, r->complete, r->unchanged);
}

void __init j706f_rpmh_test(bool fixture, bool providers_ok)
{
	struct rpmh_sample before = {}, after = {};
	u32 samples = 0, stable = 0;
	int ret = -ENODEV;

	pr_info(TRACE_RPMH "BEGIN fixture=%u\n", fixture);
	if (!providers_ok)
		goto out;
	if (fixture) {
		if (!of_machine_is_compatible("linux,dummy-virt"))
			goto out;
		pr_info(TRACE_RPMH "VIRTUAL hardware=0\n");
		j706f_touch_bob_observe(true, true);
		ret = 0;
		goto out;
	}
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-rpmh") ||
	    !of_machine_is_compatible("lenovo,tb-j706f-touch-bob"))
		goto out;
	ret = observe(&before);
	report(&before);
	samples++;
	if (ret)
		goto out;

	/* Both transport-disabled power providers are exercised here. */
	j706f_touch_bob_observe(false, true);
	ret = observe(&after);
	samples++;
	if (!ret && memcmp(&before, &after, sizeof(before)))
		ret = -ESTALE;
	stable = !ret;
out:
	/* END covers only the transport. The BOB result is checked separately. */
	pr_info(TRACE_RPMH "END samples=%u stable=%u added=0 result=%d\n", samples, stable, ret);
}
