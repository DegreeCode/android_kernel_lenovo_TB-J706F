/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_TOUCH_CLOCK_H
#define J706F_TOUCH_CLOCK_H

#ifdef CONFIG_TB_J706F_TOUCH_RAM
#include <linux/bitfield.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/string.h>

/* Bit order in both masks: core 2x, core, master AHB, slave AHB, SE1. */
struct j706f_touch_clock {
	u32 votes, running, hwcg;
	u32 dfs, source, divider;
	u32 cx_proven, rate_proven;
};

struct touch_gcc_state {
	u32 votes, branch[5], cmd, cfg, dfs, active;
};

/* SM7150 GCC only. WRAP1_S1_CMD_RCGR is at 0x18148, DFSR at +0x14. */
static int touch_gcc_read(struct regmap *map, struct touch_gcc_state *s)
{
	static const u32 offsets[] = {
		0x5200c, 0x18004, 0x18008, 0x1800c, 0x18010, 0x18144,
		0x18148, 0x1814c, 0x1815c,
	};
	u32 * const words[] = {
		&s->votes, &s->branch[0], &s->branch[1], &s->branch[2],
		&s->branch[3], &s->branch[4], &s->cmd, &s->cfg, &s->dfs,
	};
	unsigned int i, level;
	int ret;

	BUILD_BUG_ON(ARRAY_SIZE(words) != ARRAY_SIZE(offsets));
	for (i = 0; i < ARRAY_SIZE(offsets); i++) {
		ret = regmap_read(map, offsets[i], words[i]);
		if (ret || *words[i] == U32_MAX)
			return ret ?: -EIO;
	}
	s->votes &= GENMASK(21, 18) | BIT(23);
	s->active = s->cfg;
	if (!(s->dfs & BIT(0)))
		return 0;

	/* Keep to the eight levels supported by clk_rcg2_dfs_recalc_rate(). */
	level = FIELD_GET(GENMASK(4, 1), s->dfs);
	if (level >= 8)
		return -ERANGE;
	ret = regmap_read(map, 0x18164 + 4 * level, &s->active);
	if (ret || s->active == U32_MAX)
		return ret ?: -EIO;
	return 0;
}

/*
 * The built-in tree supplies the SC7180-compatible RPMh clock provider
 * with a 38.4 MHz XO. Its first output (BI_TCXO) divides that by two.
 * Confirm only the documented direct XO encoding, no PLL or M/N inference.
 */
static bool touch_gcc_xo(struct device_node *gcc)
{
	struct of_phandle_args parent;
	struct device_node *xo;
	u32 hz;
	bool match;

	if (of_parse_phandle_with_args(gcc, "clocks", "#clock-cells", 0, &parent))
		return false;
	xo = of_parse_phandle(parent.np, "clocks", 0);
	match = parent.args_count == 1 && !parent.args[0] &&
		of_device_is_compatible(parent.np, "qcom,sc7180-rpmh-clk") &&
		xo && of_device_is_compatible(xo, "fixed-clock") &&
		!of_property_read_u32(xo, "clock-frequency", &hz) && hz == 38400000;
	of_node_put(xo);
	of_node_put(parent.np);
	return match;
}

/* Success means two matching observations, including when branches are off. */
static int j706f_touch_clock_sample(struct j706f_touch_clock *out)
{
	const u32 fields = GENMASK(13, 12) | GENMASK(10, 8) | GENMASK(4, 0);
	struct touch_gcc_state a = {}, b = {};
	struct platform_device *pdev;
	const struct resource *res;
	struct device_node *node;
	struct regmap *map;
	unsigned int i;
	int ret = -ENODEV;

	*out = (struct j706f_touch_clock){};
#ifdef CONFIG_TB_J706F_TOUCH_BIAS_RAM
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-bias"))
#elif defined(CONFIG_TB_J706F_TOUCH_POWER_RAM)
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-power"))
#else
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-id"))
#endif
		return -ENODEV;
	node = of_find_node_by_path("/soc@0/clock-controller@100000");
	if (!node)
		return -ENODEV;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -ENODEV;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!of_device_is_compatible(pdev->dev.of_node, "qcom,sm7150-gcc") ||
	    !res || res->start != 0x100000 || resource_size(res) != 0x1f0000)
		goto put;
	map = dev_get_regmap(&pdev->dev, NULL);
	if (!map || regmap_get_max_register(map) != 0x1820b0)
		goto put;
	ret = touch_gcc_read(map, &a);
	if (!ret)
		ret = touch_gcc_read(map, &b);
	if (ret)
		goto put;
	if (memcmp(&a, &b, sizeof(a))) {
		ret = -EAGAIN;
		goto put;
	}
	if (!memchr_inv(&a, 0, sizeof(a))) {
		ret = -ENODATA;
		goto put;
	}
	out->votes = FIELD_GET(GENMASK(21, 18), a.votes) | ((a.votes & BIT(23)) >> 19);
	for (i = 0; i < ARRAY_SIZE(a.branch); i++)
		if (!(a.branch[i] & BIT(31)))
			out->running |= BIT(i);
	out->hwcg = !!(a.branch[3] & BIT(1));
	out->dfs = !!(a.dfs & BIT(0));
	out->source = FIELD_GET(GENMASK(10, 8), a.active);
	out->divider = FIELD_GET(GENMASK(4, 0), a.active);
	out->rate_proven = (out->votes & out->running & BIT(4)) &&
		!(a.cmd & (BIT(31) | GENMASK(7, 4) | BIT(0))) &&
		(a.cfg & fields) == 1 && (a.active & fields) == 1 &&
		touch_gcc_xo(pdev->dev.of_node);
	/* GCC cannot attest CX LOW_SVS. RPMh command DB lists supported levels. */
	out->cx_proven = 0;
put:
	put_device(&pdev->dev);
	return ret;
}

static inline bool j706f_touch_clock_ready(const struct j706f_touch_clock *s)
{
	return (s->votes & GENMASK(4, 2)) == GENMASK(4, 2) && s->running == GENMASK(4, 0) &&
		s->rate_proven && s->cx_proven;
}
#endif /* CONFIG_TB_J706F_TOUCH_RAM */

#endif /* J706F_TOUCH_CLOCK_H */
