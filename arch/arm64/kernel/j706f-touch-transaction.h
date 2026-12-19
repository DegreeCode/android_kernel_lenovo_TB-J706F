/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_TOUCH_TRANSACTION_H
#define J706F_TOUCH_TRANSACTION_H

#include "j706f-touch-id.h"

/*
 * Gates are independent. Never derive live rail or CX proof from a Linux
 * request, the CMD DB, the gate output, or a previous boot.
 */
struct touch_supply {
	u32 measured_uv;
	u32 live_cx;
	bool l7_valid, cx_valid;
	bool gate_high, reset_released, fabric_ready, exclusive;
};

static bool touch_power_safe(const struct touch_supply *s)
{
	return s && s->l7_valid && s->measured_uv == 3000000 && s->cx_valid &&
		(s->live_cx == RPMH_REGULATOR_LEVEL_LOW_SVS ||
		 s->live_cx == RPMH_REGULATOR_LEVEL_SVS) &&
		s->gate_high && s->reset_released && s->fabric_ready && s->exclusive;
}

/*
 * Reversible sequence for one stopped SE1 with the wrapper already on.
 * Capture the complete vote and pad words. Change only AP bit 23 and
 * selector 1 (QUP11) in bits [5:2] of GPIO6, then GPIO7. Preserve IO and
 * the pad drive, bias and direction. A running wrapper is never acquired.
 * Only the virtual fixture implements these operations in this profile.
 */
#define TOUCH_SE1_VOTE	BIT(23)
#define TOUCH_WRAP_VOTES GENMASK(21, 18)
#define TOUCH_QUP11	BIT(2)
#define TOUCH_PAD_FIELDS GENMASK(9, 0)

struct touch_words {
	u32 vote, ctl[2], io[2];
};

struct touch_path_ops {
	/* Snapshot only stable, exclusively owned state. */
	int (*sample)(void *ctx, struct touch_words *out);
	/*
	 * clocked is an expectation, never proof. Recheck live power,
	 * ownership, the SE1 vote and branch before any engine access.
	 * Require an idle bus and two high inputs through rollback.
	 */
	bool (*ready)(void *ctx, bool clocked, bool releasing);
	/* Compare the expected state and change one field with a bounded wait. */
	int (*change)(void *ctx, const struct touch_words *from,
		      const struct touch_words *to);
	struct j706f_touch_ops id;
};

static bool touch_same(const struct touch_words *a, const struct touch_words *b)
{
	return !memcmp(a, b, sizeof(*a));
}

static bool touch_entry(const struct touch_words *w)
{
	return w->io[0] != ~0U && w->io[1] != ~0U &&
		(w->vote & (TOUCH_WRAP_VOTES | TOUCH_SE1_VOTE)) == TOUCH_WRAP_VOTES &&
		!((w->ctl[0] | w->ctl[1]) & TOUCH_PAD_FIELDS) &&
		(w->io[0] & w->io[1] & 1);
}

static enum j706f_touch_result
touch_run(const struct touch_supply *s, const struct touch_path_ops *ops, void *ctx)
{
	struct touch_words saved[4], live;
	enum j706f_touch_result result = J706F_TOUCH_UNAVAILABLE;
	bool release_error = false;
	unsigned int depth = 0;
	int ret;

	if (!touch_power_safe(s))
		return result;
	if (!ops || !ops->sample || !ops->ready || !ops->change ||
	    !ops->id.status || !ops->id.read_version || !ops->id.release || !ctx)
		return J706F_TOUCH_INVALID;
	if (ops->sample(ctx, &saved[0]) || !touch_entry(&saved[0]))
		return result;
	saved[1] = saved[0];
	saved[1].vote |= TOUCH_SE1_VOTE;
	saved[2] = saved[1];
	saved[2].ctl[0] |= TOUCH_QUP11;
	saved[3] = saved[2];
	saved[3].ctl[1] |= TOUCH_QUP11;

	while (depth < 3) {
		if (!ops->ready(ctx, depth != 0, false) ||
		    ops->sample(ctx, &live) || !touch_same(&live, &saved[depth]))
			goto release;
		ret = ops->change(ctx, &saved[depth], &saved[depth + 1]);
		/* A failed operation may still have taken effect. */
		if (ops->sample(ctx, &live))
			return J706F_TOUCH_RELEASE_FAILED;
		if (touch_same(&live, &saved[depth]))
			goto release;
		if (!touch_same(&live, &saved[depth + 1]))
			return J706F_TOUCH_RELEASE_FAILED;
		depth++;
		if (ret)
			goto release;
	}
	if (ops->ready(ctx, true, false) && !ops->sample(ctx, &live) &&
	    touch_same(&live, &saved[depth]))
		result = j706f_touch_identify(&ops->id, ctx);

release:
	/* Failure to quiesce must not unplug an active engine. */
	if (result == J706F_TOUCH_RELEASE_FAILED)
		return result;
	while (depth) {
		if (!ops->ready(ctx, true, true) || ops->sample(ctx, &live) ||
		    !touch_same(&live, &saved[depth]))
			return J706F_TOUCH_RELEASE_FAILED;
		if (ops->change(ctx, &saved[depth], &saved[depth - 1]))
			release_error = true;
		if (ops->sample(ctx, &live) || !touch_same(&live, &saved[depth - 1]))
			return J706F_TOUCH_RELEASE_FAILED;
		depth--;
	}
	if (ops->sample(ctx, &live) || !touch_same(&live, &saved[0]) ||
	    !ops->ready(ctx, false, true) || ops->sample(ctx, &live) ||
	    !touch_same(&live, &saved[0]))
		return J706F_TOUCH_RELEASE_FAILED;
	return release_error ? J706F_TOUCH_RELEASE_FAILED : result;
}

#endif /* J706F_TOUCH_TRANSACTION_H */
