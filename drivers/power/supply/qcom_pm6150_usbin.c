// SPDX-License-Identifier: GPL-2.0-only
/*
 * PM6150 SMB5 USB input status. No control of charging, current limits,
 * thermal protection, VBUS or power negotiation.
 */
#include <linux/bitops.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>

#include <soc/qcom/qcom-spmi-pmic.h>

#define PM6150_USBIN			0x1300
#define PM6150_DCDC			0x1100
#define PM6150_USBIN_RT			(PM6150_USBIN + 0x10)
#define PM6150_PLUGIN			BIT(4)
#define PM6150_OVER_VOLTAGE		BIT(3)
#define PM6150_UNDER_VOLTAGE		BIT(2)
#define PM6150_PATH			(PM6150_DCDC + 0x0b)
#define PM6150_PATH_SUSPENDED		BIT(6)
#define PM6150_PATH_USB			BIT(4)
#define PM6150_PATH_VALID		BIT(0)
#define PM6150_APSD_STATUS		(PM6150_USBIN + 0x07)
#define PM6150_APSD_DONE		BIT(0)
#define PM6150_APSD_RESULT		(PM6150_USBIN + 0x08)
#define PM6150_APSD_MASK		GENMASK(6, 0)
#define PM6150_APSD_DCP			BIT(3)
#define PM6150_APSD_CDP			BIT(2)
#define PM6150_APSD_SDP			BIT(0)

static int pm6150_usb_type(unsigned int result)
{
	/* Do not infer PD or proprietary modes from a BC1.2 status bit. */
	switch (result & PM6150_APSD_MASK) {
	case PM6150_APSD_SDP:
		return POWER_SUPPLY_USB_TYPE_SDP;
	case PM6150_APSD_CDP:
		return POWER_SUPPLY_USB_TYPE_CDP;
	case PM6150_APSD_DCP:
		return POWER_SUPPLY_USB_TYPE_DCP;
	default:
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;
	}
}

static int pm6150_read_input(struct regmap *map, enum power_supply_property prop,
			     union power_supply_propval *value)
{
	unsigned int rt, path, status, result;
	bool valid;
	int ret;

	ret = regmap_read(map, PM6150_USBIN_RT, &rt);
	if (ret)
		return ret;
	valid = (rt & PM6150_PLUGIN) &&
		!(rt & (PM6150_OVER_VOLTAGE | PM6150_UNDER_VOLTAGE));

	switch (prop) {
	case POWER_SUPPLY_PROP_PRESENT:
		value->intval = !!(rt & PM6150_PLUGIN);
		return 0;
	case POWER_SUPPLY_PROP_ONLINE:
		if (!valid) {
			value->intval = 0;
			return 0;
		}
		ret = regmap_read(map, PM6150_PATH, &path);
		if (ret)
			return ret;
		value->intval = (path & PM6150_PATH_USB) && (path & PM6150_PATH_VALID) &&
				!(path & PM6150_PATH_SUSPENDED);
		return 0;
	case POWER_SUPPLY_PROP_USB_TYPE:
		value->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		if (!valid)
			return 0;
		ret = regmap_read(map, PM6150_APSD_STATUS, &status);
		if (ret || !(status & PM6150_APSD_DONE))
			return ret;
		ret = regmap_read(map, PM6150_APSD_RESULT, &result);
		if (ret)
			return ret;
		value->intval = pm6150_usb_type(result);
		return 0;
	default:
		return -EINVAL;
	}
}

static int pm6150_usbin_get_property(struct power_supply *psy,
				     enum power_supply_property prop,
				     union power_supply_propval *value)
{
	return pm6150_read_input(power_supply_get_drvdata(psy), prop, value);
}

static enum power_supply_property pm6150_usbin_properties[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
};

static const struct power_supply_desc pm6150_usbin_desc = {
	.name = "pm6150-usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
		     BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP),
	.properties = pm6150_usbin_properties,
	.num_properties = ARRAY_SIZE(pm6150_usbin_properties),
	.get_property = pm6150_usbin_get_property,
};

static irqreturn_t pm6150_usbin_changed(int irq, void *data)
{
	power_supply_changed(data);
	return IRQ_HANDLED;
}

static int pm6150_usbin_probe(struct platform_device *pdev)
{
	static const char * const names[] = { "plugin", "source-change", "icl-change" };
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = { .fwnode = dev_fwnode(dev) };
	const struct qcom_spmi_pmic *pmic;
	struct power_supply *psy;
	u32 bases[2];
	int ret, irq, i;

	pmic = qcom_pmic_get(dev);
	if (IS_ERR(pmic))
		return dev_err_probe(dev, PTR_ERR(pmic), "Cannot identify PMIC\n");
	if (pmic->subtype != PM6150_SUBTYPE)
		return -ENODEV;
	ret = device_property_read_u32_array(dev, "reg", bases, ARRAY_SIZE(bases));
	if (ret || bases[0] != PM6150_USBIN || bases[1] != PM6150_DCDC)
		return dev_err_probe(dev, -EINVAL, "Unexpected PM6150 input registers\n");

	cfg.drv_data = dev_get_regmap(dev->parent, NULL);
	if (!cfg.drv_data)
		return -ENODEV;
	psy = devm_power_supply_register(dev, &pm6150_usbin_desc, &cfg);
	if (IS_ERR(psy))
		return dev_err_probe(dev, PTR_ERR(psy), "Cannot register USB input\n");
	platform_set_drvdata(pdev, psy);

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		irq = platform_get_irq_byname(pdev, names[i]);
		if (irq < 0)
			return irq;
		ret = devm_request_threaded_irq(dev, irq, NULL, pm6150_usbin_changed,
						IRQF_ONESHOT, names[i], psy);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to register %s IRQ\n", names[i]);
	}
	return 0;
}

static int pm6150_usbin_resume(struct device *dev)
{
	power_supply_changed(dev_get_drvdata(dev));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(pm6150_usbin_pm, NULL, pm6150_usbin_resume);

static const struct of_device_id pm6150_usbin_match[] = {
	{ .compatible = "qcom,pm6150-usbin" },
	{}
};
MODULE_DEVICE_TABLE(of, pm6150_usbin_match);

static struct platform_driver pm6150_usbin_driver = {
	.probe = pm6150_usbin_probe,
	.driver = {
		.name = "qcom-pm6150-usbin",
		.of_match_table = pm6150_usbin_match,
		.pm = pm_sleep_ptr(&pm6150_usbin_pm),
	},
};
module_platform_driver(pm6150_usbin_driver);

MODULE_DESCRIPTION("Qualcomm PM6150 USB input status");
MODULE_LICENSE("GPL");
