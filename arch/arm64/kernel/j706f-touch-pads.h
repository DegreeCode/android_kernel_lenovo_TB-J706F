/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_TOUCH_PADS_H
#define J706F_TOUCH_PADS_H

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/device.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <soc/qcom/j706f-touch-providers.h>

/* Only the two built-in providers in the reserved diagnostic tree. */
static int j706f_touch_read_provider(const char *path, const char *compatible,
				     const char *driver, struct j706f_touch_pads *pads,
				     int (*read_pads)(struct platform_device *,
						      struct j706f_touch_pads *))
{
	struct platform_device *pdev;
	struct device_node *node;
	int ret = -ENODEV;

	node = of_find_node_by_path(path);
	if (!node)
		return -ENODEV;
	if (!of_device_is_available(node) || !of_device_is_compatible(node, compatible)) {
		of_node_put(node);
		return -ENODEV;
	}
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -ENODEV;

	/* Pin the driver's mappings until this group has been sampled. */
	device_lock(&pdev->dev);
	if (device_is_bound(&pdev->dev) && !strcmp(dev_driver_string(&pdev->dev), driver))
		ret = read_pads(pdev, pads);
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}

static int j706f_touch_pads(struct j706f_touch_pads *pads)
{
	struct j706f_touch_pads sample[2] = {};
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(sample); i++) {
		ret = j706f_touch_read_provider("/soc@0/pinctrl@3500000", "qcom,sm7150-tlmm",
						"sm7150-tlmm", &sample[i], j706f_touch_tlmm);
		if (ret)
			return ret;
		ret = j706f_touch_read_provider("/soc@0/spmi@c440000/pmic@4/gpio@c000",
						"qcom,pm6150l-gpio", "qcom-spmi-gpio",
						&sample[i], j706f_touch_pmic);
		if (ret)
			return ret;
	}
	if (memcmp(&sample[0], &sample[1], sizeof(sample[0])))
		return -ESTALE;
	*pads = sample[0];
	return 0;
}

/*
 * SM7150 NORTH: GPIO6/7 function 1 is QUP11 (SE7 I2C). GPIO8 is active-low
 * reset and GPIO9 is the falling-edge IRQ. Report observations separately
 * from the mux and direction required to interpret them.
 */
static u32 j706f_touch_pad_flags(const struct j706f_touch_pads *pads)
{
	u32 flags = 0;
	unsigned int i;

	for (i = 0; i < 2; i++) {
		if (FIELD_GET(GENMASK(5, 2), pads->ctl[i]) == 1)
			flags |= BIT(i);
		if (pads->io[i] & BIT(0))
			flags |= BIT(i + 2);
	}
	if ((pads->ctl[2] & (GENMASK(5, 2) | BIT(9))) == BIT(9))
		flags |= BIT(4);
	if ((pads->io[2] & GENMASK(1, 0)) == GENMASK(1, 0))
		flags |= BIT(5);
	if (!(pads->ctl[3] & (GENMASK(5, 2) | BIT(9))))
		flags |= BIT(6);
	if (pads->io[3] & BIT(0))
		flags |= BIT(7);

	/* PM6150L GPIO7 is an active-high gate. For LV/MV normal outputs
	 * the source inversion bit reports only the commanded level.
	 */
	if ((pads->enable & BIT(7)) && (pads->mode & 3) == 1 && (pads->vin & 7) == 1 &&
	    !(pads->source & 0xf) && !(pads->output & GENMASK(5, 4)))
		flags |= BIT(8);
	if (pads->source & BIT(7))
		flags |= BIT(9);
	return flags;
}

#endif /* J706F_TOUCH_PADS_H */
