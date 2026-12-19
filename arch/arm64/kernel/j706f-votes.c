// SPDX-License-Identifier: GPL-2.0-only
/* Observe the three VRM resources without sending a read or write. */
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <soc/qcom/j706f-rsc-rails.h>
#include <soc/qcom/j706f-vote-cache.h>
#include <soc/qcom/j706f-vote-rails.h>

#include "j706f-diag.h"
#include "j706f-vote-policy.h"

#define VOTES DIAG_TAG "VOTES "

struct vote_sample {
	struct j706f_vote_cache cache;
	struct j706f_vote_rails rails;
	struct j706f_rsc_rails rsc;
};

static int __init vote_sample(struct vote_sample *s, u32 captured)
{
	struct j706f_vote_cache *c = &s->cache;
	struct j706f_vote_rails *r = &s->rails;
	struct j706f_rsc_rails *t = &s->rsc;
	int ret;

	ret = j706f_vote_cache_observe(c);
	if (ret)
		return ret;
	ret = j706f_vote_rails_observe(r);
	if (ret)
		return ret;
	ret = j706f_rsc_rails_observe(t);
	if (ret)
		return ret;
	if (c->resources != VOTE_RAILS || c->sleep || c->wake || c->active || c->readback)
		return -ESTALE;
	if (r->topology != VOTE_RAILS || r->defaults != VOTE_RAILS || r->enabled_known ||
	    r->mode_known || r->users || r->parent_unknown != 1 || r->captured != captured)
		return -ESTALE;
	if ((t->before | t->after | t->overwritten | t->sleep | t->wake) & ~VOTE_RAILS ||
	    (t->overwritten & (t->overwritten - 1)) ||
	    t->before != (t->after | t->overwritten) || t->stable != 1 || t->submitted)
		return -EPROTO;
	return 0;
}

static int __init vote_report(const struct vote_sample *s)
{
	const struct j706f_vote_cache *c = &s->cache;
	const struct j706f_vote_rails *r = &s->rails;
	const struct j706f_rsc_rails *t = &s->rsc;
	/*
	 * No supported per-voter readback on this RSC. Do not substitute
	 * last command addresses, wake requests, or cached regulator values.
	 * The isolated tree cannot prove exclusive ownership or rollback.
	 */
	const struct vote_evidence evidence = {
		.readable = c->readback,
		.parent_known = !r->parent_unknown,
	};
	u32 denied = j706f_vote_denials(&evidence);

	pr_info(VOTES "RSC before=%u after=%u overwritten=%u sleep=%u wake=%u stable=%u\n",
		t->before, t->after, t->overwritten, t->sleep, t->wake, t->stable);
	pr_info(VOTES "CACHE resources=%u sleep=%u wake=%u active=%u readback=%u\n",
		c->resources, c->sleep, c->wake, c->active, c->readback);
	pr_info(VOTES "RAILS topology=%u defaults=%u enabled_known=%u mode_known=%u users=%u parent_unknown=%u captured=%u\n",
		r->topology, r->defaults, r->enabled_known, r->mode_known, r->users,
		r->parent_unknown, r->captured);
	pr_info(VOTES "GATE known=%u denied=%u allowed=%u submitted=%u\n",
		evidence.known, denied, !denied, t->submitted);

	return denied == (NO_READBACK | NO_BASELINE | NO_SUPPLY | NO_OWNERSHIP | NO_RECOVERY) ?
		0 : -EPERM;
}

int __init j706f_votes_test(bool fixture, bool providers_ok)
{
	struct vote_sample before = {}, after = {};
	u32 samples = 0, stable = 0;
	int ret = -ENODEV;

	if (providers_ok && !fixture &&
	    of_machine_is_compatible("lenovo,tb-j706f-touch-votes") &&
	    of_machine_is_compatible("lenovo,tb-j706f-touch-rpmh") &&
	    of_machine_is_compatible("lenovo,tb-j706f-touch-bob")) {
		ret = vote_sample(&before, 0);
		samples++;
	}

	/*
	 * v27 independently checks the sole XO transaction and keeps the
	 * regulator and domain workload entirely in software.
	 */
	j706f_rpmh_test(fixture, providers_ok);
	pr_info(VOTES "BEGIN fixture=%u\n", fixture);
	if (fixture) {
		if (providers_ok && of_machine_is_compatible("linux,dummy-virt")) {
			pr_info(VOTES "VIRTUAL hardware=0\n");
			ret = 0;
		}
		goto out;
	}
	if (ret)
		goto out;
	ret = vote_sample(&after, 23);
	samples++;
	if (ret)
		goto out;
	/* Only the verified count of intercepted regulator commands changes. */
	before.rails.captured = after.rails.captured;
	if (memcmp(&before, &after, sizeof(before))) {
		ret = -ESTALE;
		goto out;
	}
	ret = vote_report(&after);
	stable = !ret;
out:
	pr_info(VOTES "END samples=%u stable=%u result=%d\n", samples, stable, ret);
	return ret;
}
