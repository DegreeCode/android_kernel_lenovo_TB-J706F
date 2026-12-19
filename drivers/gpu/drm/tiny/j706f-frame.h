/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_FRAME_H
#define J706F_FRAME_H

/* Reuse the active linear scanout. Do not program an SSPP or mixer. */
#define CTL_PREPARE	0x0d0
#define FRAME_SAMPLES	2000
#define FRAME_TIMEOUT_NS	(200000ULL * NSEC_PER_USEC)

/* Preserve FIFO faults even if a later register in the same sample fails. */
static int row_frame_flow(struct row_kms *k, unsigned int sample, struct j706f_tx *tx,
			  struct row_flow *flow)
{
	int ret;

	ret = j706f_kms_tx(k->pdev, tx, sample);
	if (tx->under || tx->fifo[0] || tx->fifo[1])
		k->frame_fault = true;
	if (ret)
		return ret;
	ret = row_flow_readout(k, tx, flow);
	if (ret)
		return ret;
	return flow->fifo || tx->under ? -EIO : 0;
}

/* With the master stopped, even a single busy sample is unexpected. */
static int row_frame_idle(struct row_kms *k, const struct row_controls *state,
			  unsigned int sample, struct j706f_tx *tx)
{
	struct row_flow flow;
	int ret;

	ret = j706f_kms_streams_valid(k->pdev);
	if (ret)
		return ret;
	ret = row_controls_check(k, state, sample);
	if (ret)
		return ret;
	ret = row_frame_flow(k, sample, tx, &flow);
	if (ret)
		return ret;
	return flow.busy || flow.pending ? -EBUSY : 0;
}

/*
 * Only our own START and FLUSH may be pending here. Check both hosts and
 * write pointers during the transfer, even while CTL consumes the kick.
 * A completion bit already latched before START cannot prove a transfer.
 */
static int row_wait_frame(struct row_kms *k, const struct row_controls *state,
			  bool restore, u32 prior)
{
	u64 start = ktime_get_ns(), elapsed = 0;
	struct j706f_tx tx = {};
	u32 samples = 0, busy = 0, fresh = 0, fifo, us;
	bool idle = false;
	int ret;

	for (;;) {
		struct row_controls live;
		struct row_flow flow;
		u32 pending;

		idle = false;
		elapsed = ktime_get_ns() - start;
		if (samples >= FRAME_SAMPLES || elapsed >= FRAME_TIMEOUT_NS) {
			ret = -ETIMEDOUT;
			break;
		}
		ret = row_route_check(k, samples, &pending);
		if (ret)
			break;
		ret = row_controls_read(k, &live);
		if (ret)
			break;
		if (memcmp(&live, state, sizeof(live))) {
			ret = -ESTALE;
			break;
		}
		ret = j706f_kms_streams_valid(k->pdev);
		if (ret)
			break;
		/* The fixture models one BUSY pulse over samples 2 through 5. */
		ret = row_frame_flow(k, samples + (k->fixture ? 2 : 0), &tx, &flow);
		samples++;
		elapsed = ktime_get_ns() - start;
		if (ret)
			break;
		busy |= tx.busy;
		fresh |= tx.done & ~prior;
		idle = !pending && !tx.busy && !flow.pending;
		if (elapsed >= FRAME_TIMEOUT_NS ||
		    elapsed < (samples - 1) * 80 * NSEC_PER_USEC) {
			ret = -ETIMEDOUT;
			break;
		}
		if (idle && ((busy | fresh | (fresh >> 2)) & 3) == 3)
			break;
		if (samples < FRAME_SAMPLES)
			usleep_range(80, 120);
	}
	/* Emit one bounded record per synchronous transfer, after polling. */
	fifo = (tx.fifo[0] ? BIT(0) : 0) | (tx.fifo[1] ? BIT(1) : 0);
	us = elapsed / NSEC_PER_USEC;
	pr_info(TAG "FRAME index=%u samples=%u us=%u busy=%u fresh=%u idle=%u fifo=%u under=%u\n",
		restore ? ROW_FRAMES : k->frames, samples, us, busy, fresh, idle, fifo, tx.under);
	return ret;
}

static noinline int row_program(struct row_kms *k, const struct row_controls *state,
				bool restore)
{
	u32 bits = BIT(17) | (k->mask << 6);
	struct j706f_tx prior;
	unsigned int i;
	int ret;

	if (k->index || k->mask != 3 || k->dpu.mask != 3 || k->dirty != BIT(1) ||
	    !k->source.valid || k->frame_fault || (restore && !k->frame_dirty) ||
	    (!restore && (k->frames >= ROW_FRAMES || !k->buffer)) ||
	    !(state->te[0] & ROW_EXT_TE) || !(state->te[1] & ROW_EXT_TE) ||
	    state->ar[0] || state->ar[1] != ROW_AUTO_EN)
		return -EINVAL;

	ret = row_frame_idle(k, state, 0, &prior);
	if (ret)
		return ret;
	if (!restore && !k->frames) {
		ret = row_pixels_save(k);
		if (ret)
			goto bad_pixels;
	}
	ret = row_frame_idle(k, state, 1, &prior);
	if (ret)
		return ret;
	ret = row_pixels_copy(k, restore);
	if (ret)
		goto bad_pixels;
	for (i = 0; i < 2; i++) {
		ret = row_frame_idle(k, state, i, &prior);
		if (ret)
			return ret;
	}
	if (!j706f_kms_mdp_ready(k->pdev))
		return -EAGAIN;

	/* Latch the same inherited route on both halves without
	 * changing any source or mixer registers.
	 */
	writel(1, k->ctl + CTL_PREPARE);
	wmb();
	writel(bits, k->ctl + CTL_FLUSH);
	writel(1, k->ctl + CTL_START);
	if (k->fixture) {
		writel(0, k->ctl + CTL_START);
		writel(0, k->ctl + CTL_FLUSH);
	}
	ret = row_wait_frame(k, state, restore, prior.done);
	if (ret)
		return ret;
	ret = row_frame_idle(k, state, 0, &prior);
	if (ret)
		return ret;
	ret = row_pixels_ready(k);
	if (ret)
		return ret;
	if (restore) {
		k->frame_dirty = false;
		k->pattern = false;
	} else {
		k->frames++;
	}
	return 0;

bad_pixels:
	pr_err(TAG "PIXELS-FAIL index=%u code=%d\n", restore ? ROW_FRAMES : k->frames, ret);
	return ret;
}

#endif /* J706F_FRAME_H */
