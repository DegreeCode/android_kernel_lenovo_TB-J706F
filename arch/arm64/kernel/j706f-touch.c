// SPDX-License-Identifier: GPL-2.0-only
/* Passive GT7386 prerequisites. Only the QEMU fixture has a read callback. */
#include <linux/init.h>
#include <linux/printk.h>

#include "j706f-diag.h"
#include "j706f-touch-clock.h"
#include "j706f-touch-id.h"
#include "j706f-touch-pads.h"

#define TOUCH DIAG_TAG "TOUCH "

struct touch_fixture {
	unsigned int checks, reads, releases;
	unsigned int deny;
	bool drift;
};

static int fixture_status(void *ctx, unsigned int *elapsed)
{
	struct touch_fixture *f = ctx;

	*elapsed = 1;
	return ++f->checks == f->deny ? 0 : J706F_TOUCH_READY;
}

static int fixture_read(void *ctx, struct j706f_touch_packet *packet, unsigned int *elapsed)
{
	struct touch_fixture *f = ctx;
	u8 *data = packet->bytes;

	if (f->reads >= 2 || f->checks != f->reads + 1)
		return -EIO;
	*elapsed = 100;
	memcpy(data, "7386", 4);
	data[4] = f->drift && f->reads;
	data[11] = -('7' + '3' + '8' + '6' + data[4]);
	packet->received = sizeof(packet->bytes);
	f->reads++;
	return 2;
}

static int fixture_release(void *ctx, unsigned int attempts, unsigned int *elapsed)
{
	struct touch_fixture *f = ctx;

	*elapsed = 1;
	f->releases++;
	return f->reads == attempts ? 0 : -EINVAL;
}

static bool __init touch_fixture_check(void)
{
	static const struct j706f_touch_ops ops = {
		.status = fixture_status,
		.read_version = fixture_read,
		.release = fixture_release,
	};
	struct touch_fixture f = {};
	unsigned int i;

	if (j706f_touch_identify(&ops, &f) != J706F_TOUCH_OK || f.reads != 2 || f.releases != 1)
		return false;
	for (i = 1; i <= 2; i++) {
		f = (struct touch_fixture){ .deny = i };
		if (j706f_touch_identify(&ops, &f) != J706F_TOUCH_UNAVAILABLE ||
		    f.reads != i - 1 || f.releases != 1)
			return false;
	}
	f = (struct touch_fixture){ .drift = true };
	return j706f_touch_identify(&ops, &f) == J706F_TOUCH_UNSTABLE &&
		f.reads == 2 && f.releases == 1;
}

void __init j706f_touch_observe(bool fixture, bool providers_ok)
{
	struct j706f_touch_clock clk;
	struct j706f_touch_pads pads;
	unsigned int stage = 1;
	int ret = -ENODEV;

	if (fixture) {
		if (providers_ok && of_machine_is_compatible("linux,dummy-virt") &&
		    touch_fixture_check())
			pr_info(TOUCH "VM-PASS\n");
		else
			pr_err(TOUCH "VM-FAIL\n");
		return;
	}

	pr_info(TOUCH "BEGIN\n");
	if (!providers_ok || !of_machine_is_compatible("lenovo,tb-j706f-touch-id"))
		goto fail;
	stage = 2;
	ret = j706f_touch_pads(&pads);
	if (ret)
		goto fail;
	pr_info(TOUCH "PADS flags=%u\n", j706f_touch_pad_flags(&pads));
	stage = 3;
	ret = j706f_touch_clock_sample(&clk);
	if (ret)
		goto fail;
	pr_info(TOUCH "CLOCK votes=%u running=%u hwcg=%u dfs=%u source=%u divider=%u cx=%u rate=%u\n",
		clk.votes, clk.running, clk.hwcg, clk.dfs, clk.source, clk.divider,
		clk.cx_proven, clk.rate_proven);
	/*
	 * GPIO7 indicates a commanded gate level only. Neither the L7C
	 * supply nor CX can be verified from these providers. Never touch
	 * the serial engine, force the rail, reset the panel or vote clocks.
	 */
	pr_info(TOUCH "UNAVAILABLE rail=0 cx=0 transfers=0\n");
	pr_info(TOUCH "END\n");
	return;

fail:
	pr_err(TOUCH "ERROR stage=%u code=%d\n", stage, ret);
}
