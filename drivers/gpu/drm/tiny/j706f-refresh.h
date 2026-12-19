/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_REFRESH_H
#define J706F_REFRESH_H

/*
 * SM7150 ROW command-mode handoff. The first horizontal tile routes
 * PP0 to INTF1 (DSI0). INTF2 belongs to DSI1 and remains read-only.
 * Preserve firmware buffers, split and clocks throughout the handover.
 */
#define ROW_EXT_TE	BIT(20)
#define ROW_AUTO_EN	BIT(31)
#define ROW_MASTER_AR	(ROW_AUTO_EN | 2)
#define ROW_QUIET_US	100000
#define ROW_TRACK_MAX	125000
#define ROW_DRAIN_US	84000

static int row_refresh_map(struct row_kms *k)
{
	struct platform_device *pdev = k->pdev;
	struct device *dev = &pdev->dev;
	const struct resource *res;

	if (k->index || k->mask != 3 || k->dpu.mask != 3)
		return -ENODEV;
	if (k->fixture) {
		k->simulated[0] = ROW_EXT_TE | BIT(19);
		k->simulated[1] = ROW_MASTER_AR;
		return 0;
	}
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "intf1");
	if (!res || res->start != 0xae6b800 || resource_size(res) != 0x2b8)
		return -EINVAL;
	/* The read-only DPU view owns the resource and all readbacks. */
	k->master = devm_ioremap(dev, res->start + 0x288, 0x30);
	return k->master ? 0 : -ENOMEM;
}

static int row_controls_read(struct row_kms *k, struct row_controls *s)
{
	unsigned int i;

	for (i = 0; i < 2; i++) {
		const void __iomem *base = k->dpu.intf[i];
		const void __iomem *pp = k->dpu.pp[i];
		u32 mux, status, dsc, swap;

		if (!j706f_kms_mdp_ready(k->pdev))
			return -EAGAIN;
		if (k->fixture) {
			s->te[i] = i ? ROW_EXT_TE : k->simulated[0];
			s->ar[i] = i ? ROW_AUTO_EN : k->simulated[1];
			continue;
		}
		mux = readl(base + 0x25c);
		status = readl(base + 0x26c);
		dsc = readl(pp + 0xa0);
		swap = readl(pp + 0xc8);
		if ((mux & 15) != i || (status & 1) || (dsc & 1) || (swap & BIT(18)))
			return -ENODEV;
		s->te[i] = readl(base + 0x288);
		s->ar[i] = readl(base + 0x2b4);
		if (s->te[i] == U32_MAX || s->ar[i] == U32_MAX)
			return -EIO;
	}
	return 0;
}

static int row_controls_check(struct row_kms *k, const struct row_controls *expected,
			      unsigned int sample)
{
	struct row_controls live;
	int ret;

	ret = row_guard(k, sample);
	if (ret)
		return ret;
	ret = row_controls_read(k, &live);
	if (ret)
		return ret;
	return memcmp(&live, expected, sizeof(live)) ? -ESTALE : 0;
}

struct row_flow {
	u32 busy, pending, fifo;
};

static int row_flow_readout(struct row_kms *k, const struct j706f_tx *tx,
			    struct row_flow *flow)
{
	unsigned int i;

	flow->busy = tx->busy;
	flow->fifo = 0;
	flow->pending = 0;
	for (i = 0; i < 2; i++) {
		u32 line;

		if (tx->fifo[i])
			flow->fifo |= BIT(i);
		if (!j706f_kms_mdp_ready(k->pdev))
			return -EAGAIN;
		line = k->fixture ? ROW_HEIGHT : readl(k->dpu.intf[i] + 0x2b0);
		if (line == U32_MAX || (line & 0xffff) > ROW_HEIGHT)
			return -EIO;
		if ((line & 0xffff) && (line & 0xffff) < ROW_HEIGHT)
			flow->pending |= BIT(i);
	}
	return 0;
}

static int row_read_flow(struct row_kms *k, const struct row_controls *state,
			 unsigned int sample, struct row_flow *flow)
{
	struct j706f_tx tx;
	int ret;

	ret = row_controls_check(k, state, sample);
	if (ret)
		return ret;
	ret = j706f_kms_tx(k->pdev, &tx, sample);
	/* A later failed IRQ or line read must not hide a FIFO fault. */
	if ((k->dirty & BIT(1)) && (tx.under || tx.fifo[0] || tx.fifo[1]))
		k->frame_fault = true;
	if (ret)
		return ret;
	if (k->fixture && (!k->simulated[1] || !(k->simulated[0] & ROW_EXT_TE)))
		tx.busy = 0;
	return row_flow_readout(k, &tx, flow);
}

#include "j706f-frame.h"

/* No arbitrary offsets or values. The only legal changes are the saved
 * master TE bit and the exact validated automatic refresh word.
 */
static int row_switch(struct row_kms *k, struct row_controls *state,
		      const struct row_controls *orig, bool automatic, bool enable)
{
	u32 value = automatic ? orig->ar[0] : orig->te[0];
	int ret;

	ret = j706f_kms_streams_valid(k->pdev);
	if (ret)
		return ret;
	if (automatic && enable) {
		struct row_flow flow;

		if (k->frame_dirty || k->pattern || k->frame_fault)
			return -EIO;
		ret = row_read_flow(k, state, 0, &flow);
		if (!ret && (flow.busy || flow.pending || flow.fifo))
			return -EBUSY;
	} else {
		ret = row_controls_check(k, state, 0);
	}
	if (ret)
		return ret;
	if (!enable)
		value = automatic ? 0 : value & ~ROW_EXT_TE;
	if (!j706f_kms_mdp_ready(k->pdev))
		return -EAGAIN;
	if (k->fixture)
		k->simulated[automatic] = value;
	else if (automatic)
		writel(value, k->master + 0x2c);
	else
		writel(value, k->master);
	/* Own a field only once we have issued the store. A failed readback
	 * still needs the guarded cleanup below.
	 */
	k->dirty |= BIT(automatic);
	if (automatic)
		state->ar[0] = value;
	else
		state->te[0] = value;
	ret = row_controls_check(k, state, 0);
	if (!ret && enable)
		k->dirty &= ~BIT(automatic);
	return ret;
}

/* Check sustained silence with TE reconnected. A single idle sample
 * is common during periodic command-mode refresh.
 */
static int row_track(struct row_kms *k, const struct row_controls *state, unsigned int phase)
{
	u32 seen = 0, idle = 0, previous = 0, rises[2] = {}, fifo = 0;
	u32 us = 0, gap = 0, samples = 0;
	u64 start = 0, last = 0;
	int ret = 0;

	while (samples < 512) {
		struct row_flow flow;
		u64 now;
		u32 delta, next;
		unsigned int i;

		if (samples) {
			usleep_range(300, 500);
			if (ktime_get_ns() - start > ROW_TRACK_MAX * NSEC_PER_USEC) {
				ret = -ETIMEDOUT;
				break;
			}
		}
		ret = row_read_flow(k, state, samples, &flow);
		if (ret)
			break;
		now = ktime_get_ns();
		if (!samples)
			start = now;
		if (now - start > ROW_TRACK_MAX * NSEC_PER_USEC) {
			ret = -ETIMEDOUT;
			break;
		}
		next = (now - start) / NSEC_PER_USEC;
		delta = next - us;
		if (samples && (now - last < 200 * NSEC_PER_USEC ||
				now - last > 5000 * NSEC_PER_USEC)) {
			ret = -ETIMEDOUT;
			break;
		}
		if (delta > gap)
			gap = delta;
		us = next;
		last = now;
		for (i = 0; i < 2; i++)
			if (samples && (flow.busy & ~previous & BIT(i)))
				rises[i]++;
		previous = flow.busy;
		seen |= flow.busy;
		idle |= ~flow.busy & 3;
		fifo |= flow.fifo;
		samples++;
		if (fifo || (phase == 1 && (flow.busy || flow.pending))) {
			ret = fifo ? -EIO : -EBUSY;
			break;
		}
		if (us >= ROW_QUIET_US)
			break;
	}
	pr_info(TAG "TRACK phase=%u samples=%u us=%u gap=%u seen=%u idle=%u rises0=%u rises1=%u fifo=%u\n",
		phase, samples, us, gap, seen, idle, rises[0], rises[1], fifo);
	if (ret)
		return ret;
	if (us < ROW_QUIET_US)
		return -ETIMEDOUT;
	if (idle != 3 || (phase != 1 && (rises[0] < 2 || rises[1] < 2)))
		return -ENODATA;
	return 0;
}

/* Match sde_encoder_phys_cmd_prepare_commit() and the 6.18 INTF
 * write-pointer test, additionally checking both command hosts.
 */
static int row_drain(struct row_kms *k, const struct row_controls *state)
{
	struct row_flow flow = {};
	u64 start = ktime_get_ns(), last = start;
	unsigned int n = 0;
	u32 us = 0;
	int ret;

	do {
		u64 now;

		usleep_range(2000, 2200);
		now = ktime_get_ns();
		if (now - last < 2000 * NSEC_PER_USEC ||
		    now - start >= ROW_DRAIN_US * NSEC_PER_USEC)
			return -ETIMEDOUT;
		ret = row_read_flow(k, state, n, &flow);
		if (ret || flow.fifo)
			return ret ? ret : -EIO;
		n++;
		last = ktime_get_ns();
		us = (last - start) / NSEC_PER_USEC;
		if (us >= ROW_DRAIN_US || us < 2000 * n)
			return -ETIMEDOUT;
	} while ((flow.busy || flow.pending) && n < 42);
	pr_info(TAG "DRAIN samples=%u us=%u busy=%u pending=%u\n",
		n, us, flow.busy, flow.pending);
	return flow.busy || flow.pending ? -ETIMEDOUT : 0;
}

/* Restore only our own changes. Do not overwrite unexpected settings or
 * rearm the master against an active transfer. Never trigger CTL_START.
 */
static int row_recover(struct row_kms *k, const struct row_controls *orig)
{
	struct row_controls live;
	int ret;

	if (k->frame_dirty || k->pattern)
		return -EBUSY;
	ret = row_guard(k, 0);
	if (ret)
		return ret;
	ret = row_controls_read(k, &live);
	if (ret)
		return ret;
	if (live.te[1] != orig->te[1] || live.ar[1] != orig->ar[1] ||
	    (!(k->dirty & BIT(0)) && live.te[0] != orig->te[0]) ||
	    (!(k->dirty & BIT(1)) && live.ar[0] != orig->ar[0]) ||
	    (live.te[0] != orig->te[0] && live.te[0] != (orig->te[0] & ~ROW_EXT_TE)) ||
	    (live.ar[0] && live.ar[0] != orig->ar[0]))
		return -ESTALE;
	if (live.te[0] != orig->te[0]) {
		ret = row_switch(k, &live, orig, false, true);
		if (ret)
			return ret;
	}
	if (live.ar[0] != orig->ar[0]) {
		ret = row_switch(k, &live, orig, true, true);
		if (ret)
			return ret;
	}
	ret = row_controls_check(k, orig, 0);
	if (!ret)
		k->dirty = 0;
	return ret;
}

/* A latched FIFO fault precludes a further display command. If the
 * reader is demonstrably idle we can still restore the memory contents.
 * Never credit that as a successful display or control restoration.
 */
static void row_buffer_recover(struct row_kms *k)
{
	struct row_flow flow;
	unsigned int i;

	if (!k->frame_dirty || !k->saved_valid || k->dirty != BIT(1) || k->state.ar[0])
		return;
	for (i = 0; i < 2; i++) {
		if (i)
			usleep_range(2000, 2200);
		if (j706f_kms_streams_valid(k->pdev) ||
		    row_read_flow(k, &k->state, i, &flow) || flow.busy || flow.pending)
			return;
	}
	if (!row_pixels_copy(k, true))
		pr_info(TAG "BUFFER-RESTORED\n");
}

/*
 * The initial modeset and the disable callback span the PID 1 sequence.
 * Only a confirmed pixel restoration permits automatic refresh again.
 * A second DRM shutdown must never repeat an uncertain hardware request.
 */
static noinline int row_finish(struct row_kms *k)
{
	int ret, rollback;

	if (k->restore_attempted || !k->frame_dirty)
		return -EINVAL;
	k->restore_attempted = true;
	pr_info(TAG "RESTORE-BEGIN\n");
	if (k->frame_fault || !k->pattern || k->dirty != BIT(1)) {
		ret = -EIO;
		goto frame_fail;
	}
	ret = row_program(k, &k->state, true);
	if (ret)
		goto frame_fail;
	if (k->frame_dirty || k->pattern || k->frame_fault) {
		ret = -EIO;
		goto frame_fail;
	}
	pr_info(TAG "PIXELS-RESTORED\n");

	ret = row_switch(k, &k->state, &k->orig, true, true);
	if (ret)
		goto recover;
	ret = row_controls_check(k, &k->orig, 0);
	if (ret)
		goto fail;
	pr_info(TAG "CONFIG-RESTORED\n");
	ret = row_track(k, &k->orig, 2);
	if (!ret)
		ret = j706f_kms_streams_valid(k->pdev);
	if (!ret)
		ret = row_controls_check(k, &k->orig, 0);
	if (ret)
		goto fail;
	pr_info(TAG "RESUMED\n");
	return 0;

frame_fail:
	pr_err(TAG "FRAME-FAIL index=%u code=%d\n", ROW_FRAMES, ret);
	if (k->frame_fault)
		row_buffer_recover(k);
	goto fail;
recover:
	if (k->dirty && !k->frame_fault) {
		rollback = row_recover(k, &k->orig);
		pr_err(TAG "ROLLBACK code=%d\n", rollback);
	}
fail:
	pr_err(TAG "RESTORE-FAIL code=%d\n", ret);
	return ret;
}

static noinline int row_handover(struct row_kms *k)
{
	struct row_controls *orig = &k->orig, *state = &k->state;
	struct row_flow flow;
	unsigned int step = 0;
	int ret, rollback;

	if (k->index || k->mask != 3 || (!k->fixture && !k->master))
		return -ENODEV;
	ret = row_guard(k, 0);
	if (ret)
		return ret;
	ret = row_controls_read(k, orig);
	if (ret)
		return ret;
	if (!(orig->te[0] & ROW_EXT_TE) || !(orig->te[1] & ROW_EXT_TE) ||
	    orig->ar[0] != ROW_MASTER_AR || orig->ar[1] != ROW_AUTO_EN)
		return -EINVAL;
	*state = *orig;
	pr_info(TAG "MASTER intf=1 period=2 peer=0\n");
	ret = row_track(k, state, 0);
	if (ret)
		goto fail;
	step = 1;
	ret = row_read_flow(k, state, 0, &flow);
	if (ret || flow.fifo) {
		ret = ret ? ret : -EIO;
		goto fail;
	}

	step = 2;
	ret = row_switch(k, state, orig, false, false);
	if (ret)
		goto recover;
	step = 3;
	ret = row_switch(k, state, orig, true, false);
	if (ret)
		goto recover;
	pr_info(TAG "TE-OFF\n");
	pr_info(TAG "AUTO-OFF\n");
	step = 4;
	ret = row_drain(k, state);
	if (ret)
		goto recover;
	step = 5;
	ret = row_switch(k, state, orig, false, true);
	if (ret)
		goto recover;
	pr_info(TAG "TE-ON\n");
	step = 6;
	ret = row_track(k, state, 1);
	if (ret)
		goto recover;
	step = 7;
	ret = row_program(k, state, false);
	if (!ret && (!k->frame_dirty || !k->pattern || k->frame_fault || k->frames != 1))
		ret = -EIO;
	if (!ret)
		return 0;
	pr_err(TAG "FRAME-FAIL index=0 code=%d\n", ret);
	if (k->frame_dirty) {
		row_finish(k);
		goto fail;
	}
recover:
	if (k->dirty) {
		rollback = row_recover(k, orig);
		pr_err(TAG "ROLLBACK code=%d\n", rollback);
	}
fail:
	pr_err(TAG "HANDOVER-FAIL step=%u code=%d\n", step, ret);
	return ret;
}

#endif /* J706F_REFRESH_H */
