/*
 * platform indepent driver interface
 *
 * Coypritht (c) 2017 Goodix
 */
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/of_gpio.h>
#include <linux/gpio.h>
#include <linux/regulator/consumer.h>
#include <linux/timer.h>
#include <linux/err.h>

#include "gf_spi.h"

#if defined(USE_SPI_BUS)
#include <linux/spi/spi.h>
#include <linux/spi/spidev.h>
#elif defined(USE_PLATFORM_BUS)
#include <linux/platform_device.h>
#endif

int gf_parse_dts(struct gf_dev *gf_dev)
{
	struct device *dev = &gf_dev->spi->dev;
	struct device_node *np = dev->of_node;
	int ret;

	gf_dev->vdden_gpio = of_get_named_gpio(np, "fp-gpio-envdd", 0);
	if (gf_dev->vdden_gpio < 0)
		return gf_dev->vdden_gpio;
	gf_dev->reset_gpio = of_get_named_gpio(np, "fp-gpio-reset", 0);
	if (gf_dev->reset_gpio < 0)
		return gf_dev->reset_gpio;
	gf_dev->irq_gpio = of_get_named_gpio(np, "fp-gpio-irq", 0);
	if (gf_dev->irq_gpio < 0)
		return gf_dev->irq_gpio;

	ret = devm_gpio_request_one(dev, gf_dev->vdden_gpio,
				    GPIOF_OUT_INIT_HIGH, "goodix_fpenvdd");
	if (ret)
		return ret;
	ret = devm_gpio_request_one(dev, gf_dev->reset_gpio,
				    GPIOF_OUT_INIT_HIGH, "goodix_reset");
	if (ret)
		goto free_vdd;
	ret = devm_gpio_request_one(dev, gf_dev->irq_gpio, GPIOF_IN,
				    "goodix_irq");
	if (ret)
		goto free_reset;
	return 0;

free_reset:
	devm_gpio_free(dev, gf_dev->reset_gpio);
free_vdd:
	devm_gpio_free(dev, gf_dev->vdden_gpio);
	return ret;
}

/* Only called after all three requests succeeded. */
void gf_cleanup(struct gf_dev *gf_dev)
{
	struct device *dev = &gf_dev->spi->dev;

	devm_gpio_free(dev, gf_dev->irq_gpio);
	devm_gpio_free(dev, gf_dev->reset_gpio);
	devm_gpio_free(dev, gf_dev->vdden_gpio);
	gf_dev->irq_gpio = -EINVAL;
	gf_dev->reset_gpio = -EINVAL;
	gf_dev->vdden_gpio = -EINVAL;
}

int gf_power_on(struct gf_dev *gf_dev)
{
	int rc = 0;

	/* TODO: add your power control here */
	return rc;
}

int gf_power_off(struct gf_dev *gf_dev)
{
	int rc = 0;

	/* TODO: add your power control here */

	return rc;
}

int gf_hw_reset(struct gf_dev *gf_dev, unsigned int delay_ms)
{
	int ret;

	if (!gf_dev)
		return -EINVAL;

	ret = gpio_direction_output(gf_dev->reset_gpio, 1);
	if (ret)
		return ret;
	gpio_set_value(gf_dev->reset_gpio, 0);
	mdelay(3);
	gpio_set_value(gf_dev->reset_gpio, 1);
	mdelay(delay_ms);
	return 0;
}

int gf_irq_num(struct gf_dev *gf_dev)
{
	if (gf_dev == NULL) {
		pr_info("Input buff is NULL.\n");
		return -1;
	} else {
		return gpio_to_irq(gf_dev->irq_gpio);
	}
}
