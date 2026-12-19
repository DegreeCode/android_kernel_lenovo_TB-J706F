/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_FRAME_H
#define J706F_FRAME_H

/* The two 1280-pixel mixers each cover half of every horizontal band. */
#define CTL_PREPARE	0x0d0
#define FILL_MODE	(FILL_ENABLE | BIT(8))
#define BAND_HEIGHT	400
#define FRAME_SAMPLES	2000
#define FRAME_TIMEOUT_NS	(200000ULL * NSEC_PER_USEC)

static const u32 palette[] = { 0x982020, 0x209840, 0x2048b0, 0x909090 };

static void row_plan(struct row_lm *lm)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(stages); i++) {
		u32 color = palette[i];
		u32 *p = lm->programmed[i];

		/* The mixer takes green, blue and red in components 0, 1 and 2. */
		p[0] = FILL_MODE;
		p[1] = 0xff << 16;
		p[2] = (((color >> 8) & 0xff) << 4) | ((color & 0xff) << 20);
		p[3] = (((color >> 16) & 0xff) << 4) | (0xffU << 20);
		p[4] = (BAND_HEIGHT << 16) | 1280;
		p[5] = (i * BAND_HEIGHT) << 16;
	}
}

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
	/* Keep console output out of the interval between START and sampling. */
	fifo = (tx.fifo[0] ? BIT(0) : 0) | (tx.fifo[1] ? BIT(1) : 0);
	us = elapsed / NSEC_PER_USEC;
	pr_info(TAG "PREPARE restore=%u\n", restore);
	pr_info(TAG "TX restore=%u samples=%u us=%u busy=%u fresh=%u idle=%u fifo=%u under=%u\n",
		restore, samples, us, busy, fresh, idle, fifo, tx.under);
	return ret;
}

static noinline int row_program(struct row_kms *k, const struct row_controls *state,
				bool restore)
{
	u32 bits = BIT(17) | (k->mask << 6);
	struct j706f_tx prior;
	unsigned int i, j, n;
	int ret, check;

	if (k->index || k->mask != 3 || k->dpu.mask != 3 || k->dirty != BIT(1) ||
	    k->pattern != restore || k->frame_dirty != restore || k->frame_fault ||
	    !(state->te[0] & ROW_EXT_TE) || !(state->te[1] & ROW_EXT_TE) ||
	    state->ar[0] || state->ar[1] != ROW_AUTO_EN)
		return -EINVAL;

	if (!restore)
		for (i = 0; i < ARRAY_SIZE(k->lm); i++)
			row_plan(&k->lm[i]);
	for (i = 0; i < 2; i++) {
		ret = row_frame_idle(k, state, i, &prior);
		if (ret)
			return ret;
	}
	if (!j706f_kms_mdp_ready(k->pdev))
		return -EAGAIN;

	/* Keep the two guarded idle samples, staging and kickoff together. */
	k->frame_dirty = true;
	writel(1, k->ctl + CTL_PREPARE);
	for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
		struct row_lm *lm = &k->lm[i];

		if (!j706f_kms_mdp_ready(k->pdev))
			goto lost_power;
		for (j = 0; j < ARRAY_SIZE(stages); j++) {
			void __iomem *stage = lm->base + stages[j];
			const u32 *p = restore ? lm->saved[j] : lm->programmed[j];

			for (n = 1; n < ARRAY_SIZE(lm->saved[j]); n++)
				writel(p[n], stage + 4 * n);
			writel(p[0], stage);
		}
		writel(lm->op | (restore ? 0 : GENMASK(11, 8)), lm->base + LM_OP);
	}
	k->pattern = !restore;
	if (!j706f_kms_mdp_ready(k->pdev))
		goto lost_power;
	/* Make both LM images visible to the controller before latching them. */
	wmb();
	writel(bits, k->ctl + CTL_FLUSH);
	writel(1, k->ctl + CTL_START);
	if (k->fixture) {
		/* Only the in-memory controller needs explicit consumption. */
		writel(0, k->ctl + CTL_START);
		writel(0, k->ctl + CTL_FLUSH);
	}
	ret = row_wait_frame(k, state, restore, prior.done);

	/* Report register state independently of the transmission result. */
	check = row_route_check(k, 0, NULL);
	if (check)
		return ret ? ret : check;
	check = row_compare(k, 0);
	pr_info(TAG "READBACK restore=%u match=%u\n", restore, !check);
	if (ret || check)
		return ret ? ret : check;
	ret = row_frame_idle(k, state, 0, &prior);
	if (!ret && restore)
		k->frame_dirty = false;
	return ret;

lost_power:
	/* Partial staging cannot safely be attributed to either full image. */
	k->frame_fault = true;
	return -EAGAIN;
}

#endif /* J706F_FRAME_H */
