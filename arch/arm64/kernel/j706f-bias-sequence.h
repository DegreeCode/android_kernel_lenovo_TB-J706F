/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_BIAS_SEQUENCE_H
#define J706F_BIAS_SEQUENCE_H

/*
 * Non-voting handles and power holds have distinct lifetimes. The rail
 * callback may set held before an error, so always consult its output.
 * A missing owner is an observation. Other failures stop the transaction.
 */
enum bias_action {
	BIAS_OPEN_L7 = 1,
	BIAS_OPEN_CX,
	BIAS_CAPTURE,
	BIAS_HOLD_L7,
	BIAS_HOLD_CX,
	BIAS_TRIAL,
	BIAS_DROP_CX,
	BIAS_DROP_L7,
	BIAS_CLOSE_CX,
	BIAS_CLOSE_L7,
	BIAS_COMPARE,
};

struct bias_progress {
	bool rail_open, cx_open, held_l7, held_cx;
	bool acquired_l7, acquired_cx;
	unsigned int failed;
};

typedef int (*bias_step_fn)(void *context, enum bias_action step, struct bias_progress *p);

static int bias_run(void *context, bias_step_fn step, struct bias_progress *p)
{
	int ret, check;

	*p = (struct bias_progress){};
	p->failed = BIAS_OPEN_L7;
	ret = step(context, BIAS_OPEN_L7, p);
	if (ret)
		return ret;
	p->rail_open = true;
	p->failed = BIAS_OPEN_CX;
	ret = step(context, BIAS_OPEN_CX, p);
	if (ret)
		goto close_l7;
	p->cx_open = true;
	p->failed = BIAS_CAPTURE;
	ret = step(context, BIAS_CAPTURE, p);
	if (ret)
		goto close_cx;
	p->failed = BIAS_HOLD_L7;
	ret = step(context, BIAS_HOLD_L7, p);
	if (ret == -EAGAIN && !p->held_l7)
		ret = 0;
	if (ret)
		goto drop;
	p->acquired_l7 = p->held_l7;
	if (p->held_l7) {
		p->failed = BIAS_HOLD_CX;
		ret = step(context, BIAS_HOLD_CX, p);
		if (ret == -EAGAIN && !p->held_cx)
			ret = 0;
		if (ret)
			goto drop;
		p->acquired_cx = p->held_cx;
		if (p->held_cx) {
			p->failed = BIAS_TRIAL;
			ret = step(context, BIAS_TRIAL, p);
		}
	}
drop:
	/* Always finish independent cleanup, even when an earlier step failed. */
	if (p->held_cx) {
		check = step(context, BIAS_DROP_CX, p);
		if (check) {
			p->failed = BIAS_DROP_CX;
			ret = check;
		}
	}
	if (p->held_l7) {
		check = step(context, BIAS_DROP_L7, p);
		if (check) {
			p->failed = BIAS_DROP_L7;
			ret = check;
		}
	}
close_cx:
	check = step(context, BIAS_CLOSE_CX, p);
	if (check) {
		p->failed = BIAS_CLOSE_CX;
		ret = check;
	} else {
		p->cx_open = false;
	}
close_l7:
	check = step(context, BIAS_CLOSE_L7, p);
	if (check) {
		p->failed = BIAS_CLOSE_L7;
		ret = check;
	} else {
		p->rail_open = false;
	}
	if (ret)
		return ret;
	p->failed = BIAS_COMPARE;
	if (p->held_l7 || p->held_cx)
		return -EBUSY;
	ret = step(context, BIAS_COMPARE, p);
	if (!ret)
		p->failed = 0;
	return ret;
}
#endif /* J706F_BIAS_SEQUENCE_H */
