/*
 *
 * Copyright (c) 2014-2015,2017 The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#include <linux/err.h>
#include <linux/errno.h>
#include <linux/input.h>
#include <linux/irq.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/slab.h>
#include <linux/pm.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>
#include <linux/kobject.h>

#define	LID_DEV_NAME	"hall_sensor"
#define HALL_INPUT	"/dev/input/hall_dev"

bool hall_disable_fp_pk = false;
#if IS_MODULE(CONFIG_GOODIX_FINGERPRINT) || \
	IS_MODULE(CONFIG_INPUT_QPNP_POWER_ON)
EXPORT_SYMBOL_GPL(hall_disable_fp_pk);
#endif

#if IS_REACHABLE(CONFIG_TOUCHSCREEN_GOODIX_GT738X)
int goodix_tp_reset(void);
#else
static inline int goodix_tp_reset(void)
{
	return 0;
}
#endif

struct hall_data {
	int gpio;	/* device use gpio number */
	int irq;	/* device request irq number */
	int active_low;	/* gpio active high or low for valid value */
	bool wakeup;	/* device can wakeup system or not */
	struct input_dev *hall_dev;
	struct regulator *vddio;
	u32 min_uv;	/* device allow minimum voltage */
	u32 max_uv;	/* device allow max voltage */
};

static irqreturn_t hall_interrupt_handler(int irq, void *dev)
{
	int value;
	char *envp[2] = { NULL, NULL };
	struct hall_data *data = dev;

	value = (gpio_get_value_cansleep(data->gpio) ? 1 : 0) ^
		data->active_low;
	input_report_switch(data->hall_dev, SW_LID, !value);
	hall_disable_fp_pk = false;
	if (value && goodix_tp_reset())
		dev_warn(&data->hall_dev->dev, "Touch reset failed on lid open\n");
	input_sync(data->hall_dev);

	envp[0] = value ? "HALL_STATUS=FAR" : "HALL_STATUS=NEAR";
	kobject_uevent_env(&data->hall_dev->dev.kobj, KOBJ_CHANGE, envp);

	return IRQ_HANDLED;
}

static int hall_input_init(struct platform_device *pdev,
		struct hall_data *data)
{
	int err;

	data->hall_dev = devm_input_allocate_device(&pdev->dev);
	if (!data->hall_dev) {
		dev_err(&pdev->dev, "input device allocation failed\n");
		return -ENOMEM;
	}
	data->hall_dev->name = LID_DEV_NAME;
	data->hall_dev->phys = HALL_INPUT;
	__set_bit(EV_SW, data->hall_dev->evbit);
	__set_bit(SW_LID, data->hall_dev->swbit);

	err = input_register_device(data->hall_dev);
	if (err < 0) {
		dev_err(&data->hall_dev->dev,
				"unable to register input device %s\n",
				LID_DEV_NAME);
		return err;
	}

	return 0;
}

static void hall_release_voltage(void *arg)
{
	struct hall_data *data = arg;

	regulator_set_voltage(data->vddio, 0, data->max_uv);
}

static void hall_power_off(void *arg)
{
	struct device *dev = arg;
	struct hall_data *data = dev_get_drvdata(dev);
	int ret;

	ret = regulator_disable(data->vddio);
	if (ret)
		dev_err(dev, "Failed to disable vddio: %d\n", ret);
}

static int hall_power_on(struct device *dev, struct hall_data *data)
{
	int ret;

	data->vddio = devm_regulator_get(dev, "vddio");
	if (IS_ERR(data->vddio))
		return PTR_ERR(data->vddio);

	if (regulator_count_voltages(data->vddio) > 0) {
		ret = regulator_set_voltage(data->vddio, data->min_uv,
					    data->max_uv);
		if (ret)
			return ret;
		ret = devm_add_action_or_reset(dev, hall_release_voltage, data);
		if (ret)
			return ret;
	}

	ret = regulator_enable(data->vddio);
	if (ret)
		return ret;
	return devm_add_action_or_reset(dev, hall_power_off, dev);
}

static void hall_disable_wake(void *arg)
{
	struct device *dev = arg;
	struct hall_data *data = dev_get_drvdata(dev);

	disable_irq_wake(data->irq);
	device_init_wakeup(dev, false);
}

#ifdef CONFIG_OF
static int hall_parse_dt(struct device *dev, struct hall_data *data)
{
	unsigned int tmp;
	u32 tempval;
	int rc;
	struct device_node *np = dev->of_node;

	data->gpio = of_get_named_gpio_flags(dev->of_node,
			"linux,gpio-int", 0, &tmp);
	if (!gpio_is_valid(data->gpio)) {
		dev_err(dev, "hall gpio is not valid\n");
		return data->gpio < 0 ? data->gpio : -EINVAL;
	}
	data->active_low = tmp & OF_GPIO_ACTIVE_LOW ? 0 : 1;

	data->wakeup = of_property_read_bool(np, "linux,wakeup");

	rc = of_property_read_u32(np, "linux,max-uv", &tempval);
	if (rc) {
		dev_err(dev, "unable to read max-uv\n");
		return -EINVAL;
	}
	data->max_uv = tempval;

	rc = of_property_read_u32(np, "linux,min-uv", &tempval);
	if (rc) {
		dev_err(dev, "unable to read min-uv\n");
		return -EINVAL;
	}
	data->min_uv = tempval;

	return 0;
}
#else
static int hall_parse_dt(struct device *dev, struct hall_data *data)
{
	return -EINVAL;
}
#endif

static ssize_t hall_int_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	/* place holder for future use */
	return -EPERM;
}

static ssize_t hall_int_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct hall_data *data = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%d\n",
			 gpio_get_value_cansleep(data->gpio));
}

static DEVICE_ATTR(hall_int_gpio, S_IRUGO|S_IWUSR, hall_int_show, hall_int_store);

static struct attribute *hall_attributes[] = {
	&dev_attr_hall_int_gpio.attr,
	NULL
};

static struct attribute_group hall_attribute_group = {
	.attrs = hall_attributes
};

static int hall_driver_probe(struct platform_device *dev)
{
	struct hall_data *data;
	int err = 0;
	int irq_flags;

	dev_dbg(&dev->dev, "hall_driver probe\n");
	data = devm_kzalloc(&dev->dev, sizeof(struct hall_data), GFP_KERNEL);
	if (data == NULL) {
		err = -ENOMEM;
		dev_err(&dev->dev,
				"failed to allocate memory %d\n", err);
		goto exit;
	}
	dev_set_drvdata(&dev->dev, data);
	if (dev->dev.of_node) {
		err = hall_parse_dt(&dev->dev, data);
		if (err < 0) {
			dev_err(&dev->dev, "Failed to parse device tree\n");
			goto exit;
		}
	} else if (dev->dev.platform_data != NULL) {
		memcpy(data, dev->dev.platform_data, sizeof(*data));
	} else {
		dev_err(&dev->dev, "No valid platform data.\n");
		err = -ENODEV;
		goto exit;
	}

	err = hall_input_init(dev, data);
	if (err < 0) {
		dev_err(&dev->dev, "input init failed\n");
		goto exit;
	}

	if (!gpio_is_valid(data->gpio)) {
		dev_err(&dev->dev, "gpio is not valid\n");
		err = -EINVAL;
		goto exit;
	}

	err = devm_gpio_request_one(&dev->dev, data->gpio, GPIOF_IN,
				    "hall_sensor_irq");
	if (err)
		return err;

	data->irq = gpio_to_irq(data->gpio);
	if (data->irq < 0)
		return data->irq;

	/* Release the threaded IRQ before dropping power or the GPIO. */
	err = hall_power_on(&dev->dev, data);
	if (err)
		return err;

	irq_flags = IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING | IRQF_ONESHOT;
	err = devm_request_threaded_irq(&dev->dev, data->irq, NULL,
					hall_interrupt_handler, irq_flags,
					"hall_sensor", data);
	if (err)
		return err;

	if (data->wakeup) {
		err = device_init_wakeup(&dev->dev, true);
		if (!err)
			err = enable_irq_wake(data->irq);
		if (err) {
			device_init_wakeup(&dev->dev, false);
			return err;
		}
		err = devm_add_action_or_reset(&dev->dev, hall_disable_wake,
					       &dev->dev);
		if (err)
			return err;
	}

	err = devm_device_add_group(&dev->dev, &hall_attribute_group);
	if (err)
		return err;

	return sysfs_create_link(NULL, &dev->dev.kobj, "hall_sensor");
exit:
	return err;
}

static int hall_driver_remove(struct platform_device *dev)
{
	sysfs_remove_link(NULL, "hall_sensor");
	return 0;
}

static struct platform_device_id hall_id[] = {
	{LID_DEV_NAME, 0 },
	{ },
};


#ifdef CONFIG_OF
static struct of_device_id hall_match_table[] = {
	{.compatible = "hall-switch", },
	{ },
};
#endif

static struct platform_driver hall_driver = {
	.driver = {
		.name = LID_DEV_NAME,
		.owner = THIS_MODULE,
		.of_match_table = of_match_ptr(hall_match_table),
	},
	.probe = hall_driver_probe,
	.remove = hall_driver_remove,
	.id_table = hall_id,
};

static int __init hall_init(void)
{
	return platform_driver_register(&hall_driver);
}

static void __exit hall_exit(void)
{
	platform_driver_unregister(&hall_driver);
}

module_init(hall_init);
module_exit(hall_exit);
MODULE_DESCRIPTION("Hall sensor driver");
MODULE_LICENSE("GPL v2");
