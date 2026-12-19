// SPDX-License-Identifier: GPL-2.0-only
/* J706F ROW: balance power handles before considering any touch pad change. */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <soc/qcom/j706f-touch-rail.h>
#include <soc/qcom/j706f-touch-cx.h>

#include "j706f-diag.h"
#include "j706f-touch-pads.h"
#include "j706f-touch-clock.h"
#include "j706f-bias-sequence.h"

#define TOUCH DIAG_TAG "TOUCH "

struct bias_sample {
	struct j706f_touch_pads pads;
	struct j706f_touch_clock clk;
	struct j706f_bias_info info;
};

struct bias_session {
	struct j706f_rail l7;
	struct j706f_cx_lease *lease;
	struct j706f_cx_state cx, end;
	struct bias_sample original;
	struct j706f_bias_result result;
	bool external;
};

/*
 * Called before each pad with the TLMM device locked. Never reacquire
 * TLMM here. The board has no independent external pull-up indication.
 * An input sampled high with a pull enabled cannot supply that proof.
 */
static bool bias_safe(void *arg)
{
	struct bias_session *s = arg;
	struct j706f_touch_clock clk;
	struct j706f_touch_pads gate = {};
	const struct j706f_touch_pads *pads = &s->original.pads;
	u32 flags = j706f_touch_pad_flags(pads);

	if (!j706f_rail_safe(&s->l7) || !j706f_cx_safe(s->lease) || !s->external ||
	    flags != GENMASK(9, 2))
		return false;
	if (j706f_touch_clock_sample(&clk) || memcmp(&clk, &s->original.clk, sizeof(clk)) ||
	    ((clk.votes | clk.running) & BIT(4)))
		return false;
	if (j706f_touch_read_provider("/soc@0/spmi@c440000/pmic@4/gpio@c000",
				      "qcom,pm6150l-gpio", "qcom-spmi-gpio",
				      &gate, j706f_touch_pmic))
		return false;
	return pads->mode == gate.mode && pads->source == gate.source &&
		pads->enable == gate.enable && pads->vin == gate.vin && pads->output == gate.output;
}

static int bias_provider(struct bias_session *s, struct bias_sample *sample)
{
	struct device_node *node;
	struct platform_device *pdev;
	int ret = -ENODEV;

	node = of_find_node_by_path("/soc@0/pinctrl@3500000");
	if (!node)
		return -ENODEV;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -ENODEV;
	device_lock(&pdev->dev);
	if (sample)
		ret = j706f_touch_bias_probe(pdev, &sample->pads, &sample->info);
	else if (bias_safe(s))
		ret = j706f_touch_bias(pdev, &s->original.pads, bias_safe, s, &s->result);
	else
		ret = -EACCES;
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}

static int bias_sample(struct bias_session *s, struct bias_sample *out)
{
	int ret;

	ret = j706f_touch_pads(&out->pads);
	if (ret)
		return ret;
	ret = j706f_touch_clock_sample(&out->clk);
	if (ret)
		return ret;
	ret = bias_provider(s, out);
	if (ret)
		return ret;
	return out->info.reserved == 3 ? 0 : -EBUSY;
}

static void bias_report(const struct bias_sample *sample)
{
	const struct j706f_touch_clock *c = &sample->clk;
	const struct j706f_bias_info *i = &sample->info;

	pr_info(TOUCH "PADS flags=%u\n", j706f_touch_pad_flags(&sample->pads));
	pr_info(TOUCH "CLOCK votes=%u running=%u hwcg=%u dfs=%u source=%u divider=%u cx=%u rate=%u\n",
		c->votes, c->running, c->hwcg, c->dfs, c->source, c->divider,
		c->cx_proven, c->rate_proven);
	pr_info(TOUCH "BIAS p6=%u p7=%u reserved=%u free=%u quiet=%u\n",
		i->pull[0], i->pull[1], i->reserved, i->irq_free, i->irq_quiet);
}

static int bias_verify(struct bias_session *s)
{
	struct bias_sample end = {};
	struct j706f_bias_result *r = &s->result;
	int ret;

	if (s->l7.opened || s->l7.held || s->lease || s->end.attached ||
	    s->l7.before != s->l7.after || s->cx.clients != s->end.clients ||
	    s->cx.enabled != s->end.enabled || s->cx.synced != s->end.synced ||
	    s->cx.level != s->end.level || s->cx.peer != s->end.peer)
		return -ESTALE;
	usleep_range(2000, 2500);
	ret = bias_sample(s, &end);
	if (ret)
		return ret;
	if (memcmp(&end, &s->original, sizeof(end)))
		return -ESTALE;
	if (r->issued && (!r->exact || r->issued != 3 || r->released != 3 ||
			  r->restored != 3 || r->high != 3))
		return -EIO;
	r->exact = true;
	return 0;
}

static int bias_step(void *arg, enum bias_action step, struct bias_progress *p)
{
	struct bias_session *s = arg;
	struct j706f_rail *r = &s->l7;
	struct j706f_cx_state *c = &s->cx;
	int ret;

	switch (step) {
	case BIAS_OPEN_L7:
		ret = j706f_rail_open(r);
		if (!ret)
			pr_info(TOUCH "L7C consumer=%u users=%u cache=%u selector=%u target=%u eligible=%u\n",
				r->consumer, r->before, r->enabled, r->known,
				r->target, r->eligible);
		return ret;
	case BIAS_OPEN_CX:
		ret = j706f_cx_open(&s->lease, c);
		if (!ret)
			pr_info(TOUCH "CX attached=%u clients=%u enabled=%u synced=%u level=%u peer=%u owner=%u\n",
				c->attached, c->clients, c->enabled, c->synced, c->level,
				c->peer, c->owner);
		return ret;
	case BIAS_CAPTURE:
		ret = bias_sample(s, &s->original);
		if (!ret)
			bias_report(&s->original);
		return ret;
	case BIAS_HOLD_L7:
		ret = j706f_rail_hold(r);
		p->held_l7 = r->held;
		return ret;
	case BIAS_HOLD_CX:
		ret = j706f_cx_hold(s->lease);
		p->held_cx = !ret;
		return ret;
	case BIAS_TRIAL:
		/* ROW has no board witness for an external pull-up. */
		if (!s->external)
			return 0;
		return bias_provider(s, NULL);
	case BIAS_DROP_CX:
		ret = j706f_cx_drop(s->lease);
		p->held_cx = false;
		return ret;
	case BIAS_DROP_L7:
		ret = j706f_rail_drop(r);
		p->held_l7 = r->held;
		return ret;
	case BIAS_CLOSE_CX:
		ret = j706f_cx_close(s->lease, &s->end);
		s->lease = NULL;
		return ret;
	case BIAS_CLOSE_L7:
		return r->opened ? j706f_rail_close(r) : 0;
	case BIAS_COMPARE:
		return bias_verify(s);
	}
	return -EINVAL;
}

void __init j706f_touch_bias_observe(bool fixture, bool providers_ok)
{
	struct bias_progress progress = {};
	struct bias_session s = {};
	int ret = -ENODEV;

	if (fixture) {
		if (providers_ok && of_machine_is_compatible("linux,dummy-virt") &&
		    !j706f_bias_fixture())
			pr_info(TOUCH "VM-PASS\n");
		else
			pr_err(TOUCH "VM-FAIL\n");
		return;
	}

	pr_info(TOUCH "BEGIN\n");
	if (providers_ok && of_machine_is_compatible("lenovo,tb-j706f-touch-bias"))
		ret = bias_run(&s, bias_step, &progress);
	pr_info(TOUCH "LEASE l7=%u cx=%u external=%u\n",
		progress.acquired_l7, progress.acquired_cx, s.external);
	pr_info(TOUCH "RESTORE issued=%u changed=%u restored=%u exact=%u\n",
		s.result.issued, s.result.released, s.result.restored, s.result.exact);
	if (ret) {
		pr_err(TOUCH "ERROR stage=%u code=%d\n", progress.failed ?: 12, ret);
		return;
	}
	pr_info(TOUCH "RELEASE rail_closed=1 cx_closed=1 users=%u clients=%u\n",
		s.l7.after, s.end.clients);
	pr_info(TOUCH "UNCHANGED samples=2 transfers=0\n");
	pr_info(TOUCH "END\n");
}
