// SPDX-License-Identifier: GPL-2.0-only
/* Observe the actual ROW providers. Exercise the transaction on QEMU only. */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <dt-bindings/power/qcom,rpmhpd.h>
#include <soc/qcom/j706f-touch-power.h>

#include "j706f-diag.h"
#include "j706f-touch-clock.h"
#include "j706f-touch-pads.h"
#include "j706f-touch-transaction.h"

#define TOUCH DIAG_TAG "TOUCH "

struct touch_mock {
	struct touch_words words;
	unsigned int changes, reads, fault;
	bool idle, running;
};

static int fixture_sample(void *ctx, struct touch_words *out)
{
	struct touch_mock *m = ctx;

	*out = m->words;
	return 0;
}

static bool fixture_ready(void *ctx, bool clocked, bool releasing)
{
	struct touch_mock *m = ctx;

	return m->idle && m->running == clocked;
}

/* Independently enforce clock, GPIO6, GPIO7, then the reverse order. */
static int fixture_change(void *ctx, const struct touch_words *from,
			  const struct touch_words *to)
{
	static const u8 route[] = { 0, 1, 2, 2, 1, 0 };
	struct touch_mock *m = ctx;
	struct touch_words expected = m->words;
	unsigned int slot;

	if (m->changes >= ARRAY_SIZE(route) || !touch_same(&m->words, from))
		return -EINVAL;
	slot = route[m->changes++];
	if (slot) {
		if (!m->running)
			return -EIO;
		expected.ctl[slot - 1] ^= TOUCH_QUP11;
	} else {
		expected.vote ^= TOUCH_SE1_VOTE;
	}
	if (!touch_same(&expected, to))
		return -EINVAL;
	m->words = expected;
	m->running = !!(expected.vote & TOUCH_SE1_VOTE);
	return 0;
}

static int fixture_status(void *ctx, unsigned int *elapsed)
{
	struct touch_mock *m = ctx;

	*elapsed = 1;
	if (m->changes != 3 || !m->idle || !m->running ||
	    (m->words.ctl[0] & TOUCH_PAD_FIELDS) != TOUCH_QUP11 ||
	    (m->words.ctl[1] & TOUCH_PAD_FIELDS) != TOUCH_QUP11)
		return 0;
	return J706F_TOUCH_READY;
}

static int fixture_read(void *ctx, struct j706f_touch_packet *packet, unsigned int *elapsed)
{
	struct touch_mock *m = ctx;

	if (m->reads >= 2 || fixture_status(m, elapsed) != J706F_TOUCH_READY)
		return -EIO;
	m->reads++;
	*elapsed = 100;
	packet->received = J706F_TOUCH_BYTES;
	memcpy(packet->bytes, "7386", 4);
	packet->bytes[11] = (u8)-('7' + '3' + '8' + '6');
	if (m->fault == m->reads)
		packet->bytes[11] ^= 1;
	return 2;
}

static int fixture_release(void *ctx, unsigned int attempts, unsigned int *elapsed)
{
	struct touch_mock *m = ctx;

	*elapsed = 1;
	return m->idle && attempts == m->reads ? 0 : -EIO;
}

static bool __init touch_power_fixture(void)
{
	static const struct touch_path_ops ops = {
		.sample = fixture_sample,
		.ready = fixture_ready,
		.change = fixture_change,
		.id = {
			.status = fixture_status,
			.read_version = fixture_read,
			.release = fixture_release,
		},
	};
	const struct touch_words original = {
		.vote = TOUCH_WRAP_VOTES | BIT(1),
		.ctl = { BIT(12), BIT(13) },
		.io = { 1, 3 },
	};
	struct touch_supply s = {
		.measured_uv = 3000000,
		.live_cx = RPMH_REGULATOR_LEVEL_LOW_SVS,
		.gate_high = true, .reset_released = true,
		.fabric_ready = true, .exclusive = true,
	};
	struct touch_mock m = { .idle = true, .words = original };
	unsigned int i;

	for (i = 0; i < 3; i++) {
		s.l7_valid = i & 1;
		s.cx_valid = i & 2;
		if (touch_run(&s, &ops, &m) != J706F_TOUCH_UNAVAILABLE ||
		    m.changes || m.reads || !touch_same(&m.words, &original))
			return false;
	}
	s.l7_valid = true;
	s.cx_valid = true;
	for (i = 0; i <= 2; i++) {
		enum j706f_touch_result expected = i ? J706F_TOUCH_BAD_ID : J706F_TOUCH_OK;

		m = (struct touch_mock){ .idle = true, .words = original, .fault = i };
		if (touch_run(&s, &ops, &m) != expected || m.changes != 6 ||
		    m.reads != (i ? i : 2) || m.running || !touch_same(&m.words, &original))
			return false;
	}
	return true;
}

struct touch_observation {
	u32 cache, selector, target;
	u32 levels, low_svs, enabled, synced;
	struct j706f_touch_pads pads;
	struct j706f_touch_clock clk;
};

static int __init touch_observe_once(struct touch_observation *s, unsigned int *stage)
{
	int ret;

	*stage = 2;
	ret = j706f_l7c_observe(&s->cache, &s->selector, &s->target);
	if (ret)
		return ret;
	*stage = 3;
	ret = j706f_cx_observe(&s->levels, &s->low_svs, &s->enabled, &s->synced);
	if (ret)
		return ret;
	*stage = 4;
	ret = j706f_touch_pads(&s->pads);
	if (ret)
		return ret;
	*stage = 5;
	return j706f_touch_clock_sample(&s->clk);
}

void __init j706f_touch_power_observe(bool fixture, bool providers_ok)
{
	struct touch_observation a = {}, b = {};
	struct touch_supply supply = {};
	unsigned int stage = 1, i;
	u32 gpio = 0, oe = 0, bias = 0, drive = 0, flags;
	int ret = -ENODEV;

	if (fixture) {
		if (providers_ok && of_machine_is_compatible("linux,dummy-virt") &&
		    touch_power_fixture())
			pr_info(TOUCH "VM-PASS\n");
		else
			pr_err(TOUCH "VM-FAIL\n");
		return;
	}

	pr_info(TOUCH "BEGIN\n");
	if (!providers_ok || !of_machine_is_compatible("lenovo,tb-j706f-touch-power"))
		goto fail;
	ret = touch_observe_once(&a, &stage);
	if (ret)
		goto fail;
	pr_info(TOUCH "L7C cache=%u selector=%u target=%u live=0\n",
		a.cache, a.selector, a.target);
	pr_info(TOUCH "CX levels=%u low_svs=%u enabled=%u synced=%u live=0\n",
		a.levels, a.low_svs, a.enabled, a.synced);
	flags = j706f_touch_pad_flags(&a.pads);
	pr_info(TOUCH "PADS flags=%u\n", flags);
	pr_info(TOUCH "CLOCK votes=%u running=%u hwcg=%u dfs=%u source=%u divider=%u cx=%u rate=%u\n",
		a.clk.votes, a.clk.running, a.clk.hwcg, a.clk.dfs, a.clk.source,
		a.clk.divider, a.clk.cx_proven, a.clk.rate_proven);
	for (i = 0; i < 2; i++) {
		u32 ctl = a.pads.ctl[i];

		if (!(ctl & GENMASK(5, 2)))
			gpio |= BIT(i);
		if (ctl & BIT(9))
			oe |= BIT(i);
		if (!(ctl & GENMASK(1, 0)))
			bias |= BIT(i);
		if (!(ctl & GENMASK(8, 6)))
			drive |= BIT(i);
	}
	pr_info(TOUCH "BUS gpio=%u oe=%u bias=%u drive=%u\n", gpio, oe, bias, drive);
	/*
	 * No provider here measures L7C or CX. Neither a table entry nor
	 * a request can supply those proofs. No physical bus ops are bound.
	 */
	stage = 6;
	supply.gate_high = (flags & GENMASK(9, 8)) == GENMASK(9, 8);
	supply.reset_released = (flags & GENMASK(5, 4)) == GENMASK(5, 4);
	if (touch_run(&supply, NULL, NULL) != J706F_TOUCH_UNAVAILABLE) {
		ret = -EINVAL;
		goto fail;
	}
	pr_info(TOUCH "BLOCKED rail=0 cx=0 transfers=0\n");
	usleep_range(2000, 2500);
	ret = touch_observe_once(&b, &stage);
	if (ret)
		goto fail;
	stage = 7;
	if (memcmp(&a, &b, sizeof(a))) {
		ret = -ESTALE;
		goto fail;
	}
	pr_info(TOUCH "UNCHANGED samples=2 writes=0\n");
	pr_info(TOUCH "END\n");
	return;

fail:
	pr_err(TOUCH "ERROR stage=%u code=%d\n", stage, ret);
}
