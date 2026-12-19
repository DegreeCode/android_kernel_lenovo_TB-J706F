// SPDX-License-Identifier: GPL-2.0-only
/* Preserve unknown firmware requests while taking Linux device references. */
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <soc/qcom/j706f-inherit.h>
#include <soc/qcom/j706f-probe.h>
#include <soc/qcom/j706f-rsc-rails.h>
#include <soc/qcom/j706f-vote-cache.h>
#include <soc/qcom/j706f-vote-rails.h>

#include "j706f-diag.h"
#include "j706f-inherit-policy.h"

#define INHERIT DIAG_TAG "INHERIT "

struct inherit_sample {
	struct j706f_probe_status probe;
	struct j706f_vote_cache cache;
	struct j706f_vote_rails rails;
	struct j706f_rsc_rails rsc;
};

static int __init inherit_sample(struct inherit_sample *s)
{
	const struct j706f_probe_status *p = &s->probe;
	const struct j706f_vote_cache *c = &s->cache;
	const struct j706f_vote_rails *r = &s->rails;
	const struct j706f_rsc_rails *t = &s->rsc;
	int ret;

	ret = j706f_inherit_probe(&s->probe);
	if (ret)
		return ret;
	if (p->registered != VOTE_RAILS || p->cached != VOTE_RAILS || p->early)
		return -ESTALE;
	ret = j706f_vote_cache_observe(&s->cache);
	if (ret)
		return ret;
	if (c->resources != VOTE_RAILS || c->sleep || c->wake || c->active || c->readback)
		return -ESTALE;
	ret = j706f_vote_rails_observe(&s->rails);
	if (ret)
		return ret;
	if (r->topology != VOTE_RAILS || r->defaults != VOTE_RAILS || r->enabled_known ||
	    r->mode_known || r->users || r->parent_unknown != 1 || r->captured != 23)
		return -ESTALE;
	ret = j706f_rsc_rails_observe(&s->rsc);
	if (ret)
		return ret;
	if (t->before || t->after || t->overwritten || t->sleep || t->wake ||
	    t->stable != 1 || t->submitted)
		return -ESTALE;
	return 0;
}

static struct vote_evidence __init inherit_evidence(const struct inherit_sample *s)
{
	/*
	 * This controller offers no supported passive ACTIVE readback.
	 * A local selector or an empty command slot cannot populate words.
	 */
	return (struct vote_evidence){
		.readable = s->cache.readback,
		.parent_known = !s->rails.parent_unknown,
	};
}

void __init j706f_inherit_test(bool fixture, bool providers_ok)
{
	struct inherit_sample before = {}, after = {};
	struct j706f_inherit_status refs = {};
	struct j706f_inherited state;
	struct vote_evidence evidence;
	u32 samples = 0, stable = 0;
	int ret;

	ret = j706f_votes_test(fixture, providers_ok);
	pr_info(INHERIT "BEGIN fixture=%u\n", fixture);
	if (ret)
		goto out;
	ret = -ENODEV;
	if (!providers_ok)
		goto out;
	if (fixture) {
		if (of_machine_is_compatible("linux,dummy-virt")) {
			pr_info(INHERIT "VIRTUAL hardware=0\n");
			ret = 0;
		}
		goto out;
	}
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-inherit") ||
	    !of_machine_is_compatible("lenovo,tb-j706f-touch-votes") ||
	    !of_machine_is_compatible("lenovo,tb-j706f-touch-rpmh") ||
	    !of_machine_is_compatible("lenovo,tb-j706f-touch-bob"))
		goto out;

	ret = inherit_sample(&before);
	samples++;
	pr_info(INHERIT "PROBE registered=%u cached=%u early=%u\n",
		before.probe.registered, before.probe.cached, before.probe.early);
	if (ret)
		goto out;

	evidence = inherit_evidence(&before);
	state = j706f_inherit_plan(&evidence);
	ret = j706f_inherit_refs(&refs);
	pr_info(INHERIT "REFS held=%u released=%u unchanged=%u users=%u submitted=%u\n",
		refs.held, refs.released, refs.unchanged, refs.users, refs.submitted);
	if (ret)
		goto out;
	if (refs.held != VOTE_RAILS || refs.released != refs.held ||
	    refs.unchanged != refs.held || refs.users || refs.submitted) {
		ret = -EIO;
		goto out;
	}

	ret = inherit_sample(&after);
	samples++;
	if (ret)
		goto out;
	if (memcmp(&before, &after, sizeof(before))) {
		ret = -ESTALE;
		goto out;
	}
	evidence = inherit_evidence(&after);
	ret = j706f_inherit_finish(&state, &evidence);
	if (ret)
		goto out;
	pr_info(INHERIT "STATE known=%u adopted=%u deferred=%u changed=%u\n",
		state.known, state.adopted, state.deferred, state.changed);
	if (state.known || state.adopted || state.deferred != VOTE_RAILS || state.changed)
		ret = -EPERM;
	stable = !ret;
out:
	pr_info(INHERIT "END samples=%u stable=%u result=%d\n", samples, stable, ret);
}
