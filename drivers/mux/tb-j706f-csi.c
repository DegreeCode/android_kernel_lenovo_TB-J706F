// SPDX-License-Identifier: GPL-2.0-only
/* The rear auxiliary and front IR sensors share one CSI-2 D-PHY. */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mux/driver.h>
#include <linux/of.h>
#include <linux/platform_device.h>

struct j706f_switch {
	struct gpio_desc *enable;
	struct gpio_desc *select;
};

static int j706f_switch_disconnect(struct j706f_switch *sw)
{
	int ret;

	ret = gpiod_set_value_cansleep(sw->enable, 0);
	if (ret)
		ret = gpiod_set_value_cansleep(sw->enable, 0);
	return ret;
}

static int j706f_switch_set(struct mux_control *mux, int state)
{
	struct j706f_switch *sw = mux_chip_priv(mux->chip);
	int ret;

	if (state == MUX_IDLE_DISCONNECT)
		return j706f_switch_disconnect(sw);
	if (state != 0 && state != 1)
		return -EINVAL;

	/* Disconnect both inputs before changing the selected path. */
	ret = gpiod_set_value_cansleep(sw->enable, 0);
	if (ret)
		return ret;

	ret = gpiod_set_value_cansleep(sw->select, state);
	if (ret)
		return ret;

	fsleep(1000);
	ret = gpiod_set_value_cansleep(sw->enable, 1);
	if (ret)
		j706f_switch_disconnect(sw);
	return ret;
}

static const struct mux_control_ops j706f_switch_ops = {
	.set = j706f_switch_set,
};

static void j706f_switch_idle(void *data)
{
	j706f_switch_disconnect(data);
}

static int j706f_switch_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct j706f_switch *sw;
	struct mux_chip *chip;
	int ret;

	chip = devm_mux_chip_alloc(dev, 1, sizeof(*sw));
	if (IS_ERR(chip))
		return PTR_ERR(chip);
	sw = mux_chip_priv(chip);

	sw->enable = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(sw->enable))
		return dev_err_probe(dev, PTR_ERR(sw->enable), "Missing CSI gate\n");
	sw->select = devm_gpiod_get(dev, "select", GPIOD_OUT_LOW);
	if (IS_ERR(sw->select))
		return dev_err_probe(dev, PTR_ERR(sw->select), "Missing CSI select\n");

	ret = devm_add_action_or_reset(dev, j706f_switch_idle, sw);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, sw);
	chip->ops = &j706f_switch_ops;
	chip->mux->states = 2;
	chip->mux->idle_state = MUX_IDLE_DISCONNECT;

	return devm_mux_chip_register(dev, chip);
}

static void j706f_switch_shutdown(struct platform_device *pdev)
{
	j706f_switch_idle(platform_get_drvdata(pdev));
}

static const struct of_device_id j706f_switch_match[] = {
	{ .compatible = "lenovo,tb-j706f-csi-switch" },
	{}
};
MODULE_DEVICE_TABLE(of, j706f_switch_match);

static struct platform_driver j706f_switch_driver = {
	.driver = {
		.name = "tb-j706f-csi-switch",
		.of_match_table = j706f_switch_match,
	},
	.probe = j706f_switch_probe,
	.shutdown = j706f_switch_shutdown,
};
module_platform_driver(j706f_switch_driver);

MODULE_DESCRIPTION("Lenovo TB-J706F two-input camera switch");
MODULE_LICENSE("GPL");
