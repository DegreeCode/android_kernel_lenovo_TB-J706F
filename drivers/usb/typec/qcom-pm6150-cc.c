// SPDX-License-Identifier: GPL-2.0-only
/*
 * Observe a PM6150 Type-C sink managed by firmware. The PMIC is read only.
 * Route data only after two matching samples of a stable, ordinary sink.
 */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/usb/typec.h>
#include <linux/usb/typec_altmode.h>
#include <linux/usb/typec_retimer.h>

#include <soc/qcom/qcom-spmi-pmic.h>

#define PM6150_CC_BASE		0x1500
#define PM6150_CC_SNK		(PM6150_CC_BASE + 0x06)
#define PM6150_CC_RP_STD	BIT(3)
#define PM6150_CC_RP_1P5	BIT(2)
#define PM6150_CC_RP_3P0	BIT(1)
#define PM6150_CC_MISC		(PM6150_CC_BASE + 0x0b)
#define PM6150_CC_WATER		BIT(7)
#define PM6150_CC_SOURCE	BIT(6)
#define PM6150_CC_VBUS		BIT(5)
#define PM6150_CC_FAULT		BIT(4)
#define PM6150_CC_DEBOUNCED	BIT(3)
#define PM6150_CC_REVERSE	BIT(1)
#define PM6150_CC_ATTACHED	BIT(0)

#define PM6150_CC_TRIES		3
#define PM6150_CC_RETRY_MS	25

struct pm6150_cc {
	struct device *dev;
	struct regmap *map;
	struct typec_port *port;
	struct typec_retimer *retimer;
	struct typec_partner *partner;
	struct delayed_work update;
	atomic_t retries;
	enum typec_orientation orientation;
	bool valid;
};

static int pm6150_cc_sample(struct regmap *map, enum typec_orientation *orientation)
{
	const unsigned int required = PM6150_CC_ATTACHED | PM6150_CC_DEBOUNCED | PM6150_CC_VBUS;
	unsigned int misc, snk;
	int ret;

	*orientation = TYPEC_ORIENTATION_NONE;
	ret = regmap_read(map, PM6150_CC_MISC, &misc);
	if (ret)
		return ret;
	if (!(misc & PM6150_CC_ATTACHED) ||
	    (misc & (PM6150_CC_SOURCE | PM6150_CC_FAULT | PM6150_CC_WATER)))
		return 0;
	if ((misc & required) != required)
		return -EAGAIN;

	ret = regmap_read(map, PM6150_CC_SNK, &snk);
	if (ret)
		return ret;
	switch (snk & GENMASK(6, 0)) {
	case PM6150_CC_RP_STD:
	case PM6150_CC_RP_1P5:
	case PM6150_CC_RP_3P0:
		*orientation = misc & PM6150_CC_REVERSE ?
			TYPEC_ORIENTATION_REVERSE : TYPEC_ORIENTATION_NORMAL;
		return 0;
	default:
		/* Reject accessories, shorts and contradictory pulls. */
		return -EAGAIN;
	}
}

static int pm6150_cc_sense(struct regmap *map, enum typec_orientation *orientation)
{
	enum typec_orientation first, second;
	int ret;

	*orientation = TYPEC_ORIENTATION_NONE;
	ret = pm6150_cc_sample(map, &first);
	if (ret || first == TYPEC_ORIENTATION_NONE)
		return ret;
	usleep_range(10000, 12000);
	ret = pm6150_cc_sample(map, &second);
	if (ret)
		return ret;
	if (first != second)
		return -EAGAIN;
	*orientation = second;
	return 0;
}

static int pm6150_cc_disconnect(struct pm6150_cc *cc)
{
	struct typec_retimer_state safe = { .mode = TYPEC_STATE_SAFE };
	int ret, err;

	if (cc->partner) {
		typec_unregister_partner(cc->partner);
		cc->partner = NULL;
	}
	ret = typec_retimer_set(cc->retimer, &safe);
	err = typec_set_orientation(cc->port, TYPEC_ORIENTATION_NONE);
	cc->orientation = TYPEC_ORIENTATION_NONE;
	cc->valid = !ret && !err;
	return ret ?: err;
}

static int pm6150_cc_route(struct pm6150_cc *cc, enum typec_orientation orientation)
{
	struct typec_retimer_state usb = { .mode = TYPEC_STATE_USB };
	struct typec_partner_desc desc = { .accessory = TYPEC_ACCESSORY_NONE };
	struct typec_partner *partner;
	int ret;

	if (cc->valid && cc->orientation == orientation)
		return 0;

	/* Disable the old pair before changing the PHY orientation. */
	ret = pm6150_cc_disconnect(cc);
	if (ret || orientation == TYPEC_ORIENTATION_NONE)
		return ret;
	ret = typec_set_orientation(cc->port, orientation);
	if (ret)
		goto safe;
	ret = typec_retimer_set(cc->retimer, &usb);
	if (ret)
		goto safe;
	partner = typec_register_partner(cc->port, &desc);
	if (IS_ERR(partner)) {
		ret = PTR_ERR(partner);
		goto safe;
	}
	cc->partner = partner;
	cc->orientation = orientation;
	cc->valid = true;
	return 0;

safe:
	pm6150_cc_disconnect(cc);
	return ret;
}

static void pm6150_cc_update(struct work_struct *work)
{
	struct pm6150_cc *cc = container_of(to_delayed_work(work), struct pm6150_cc, update);
	enum typec_orientation orientation;
	int ret, err;

	ret = pm6150_cc_sense(cc->map, &orientation);
	err = pm6150_cc_route(cc, orientation);
	if (!ret && !err)
		return;

	if (atomic_dec_if_positive(&cc->retries) >= 0)
		mod_delayed_work(system_freezable_wq, &cc->update,
				 msecs_to_jiffies(PM6150_CC_RETRY_MS));
	else if (err || ret != -EAGAIN)
		dev_warn_ratelimited(cc->dev, "CC read %d, data routing %d\n", ret, err);
}

static void pm6150_cc_schedule(struct pm6150_cc *cc)
{
	atomic_set(&cc->retries, PM6150_CC_TRIES);
	mod_delayed_work(system_freezable_wq, &cc->update, 0);
}

static irqreturn_t pm6150_cc_changed(int irq, void *data)
{
	pm6150_cc_schedule(data);
	return IRQ_HANDLED;
}

static void pm6150_cc_release(void *data)
{
	struct pm6150_cc *cc = data;

	pm6150_cc_disconnect(cc);
	typec_unregister_port(cc->port);
	typec_retimer_put(cc->retimer);
}

static int pm6150_cc_probe(struct platform_device *pdev)
{
	static const char * const names[] = { "cc-state-change", "vbus-change", "attach-detach" };
	struct typec_capability cap = {
		.orientation_aware = true,
		.no_mode_control = true,
		.prefer_role = TYPEC_NO_PREFERRED_ROLE,
	};
	struct device *dev = &pdev->dev;
	const struct qcom_spmi_pmic *pmic;
	struct pm6150_cc *cc;
	int irq, ret;
	u32 base;

	pmic = qcom_pmic_get(dev);
	if (IS_ERR(pmic))
		return dev_err_probe(dev, PTR_ERR(pmic), "Cannot identify PMIC\n");
	if (pmic->subtype != PM6150_SUBTYPE)
		return -ENODEV;
	if (device_property_count_u32(dev, "reg") != 1 ||
	    device_property_read_u32(dev, "reg", &base) || base != PM6150_CC_BASE ||
	    device_property_present(dev, "vdd-vbus-supply") ||
	    device_property_present(dev, "vdd-pdphy-supply"))
		return -EINVAL;

	cc = devm_kzalloc(dev, sizeof(*cc), GFP_KERNEL);
	if (!cc)
		return -ENOMEM;
	cc->dev = dev;
	cc->map = dev_get_regmap(dev->parent, NULL);
	if (!cc->map)
		return -ENODEV;

	struct fwnode_handle *node __free(fwnode_handle) =
		device_get_named_child_node(dev, "connector");

	if (!node || !fwnode_device_is_available(node))
		return -ENODEV;
	ret = typec_get_fw_cap(&cap, node);
	if (ret || cap.type != TYPEC_PORT_SNK || cap.data != TYPEC_PORT_UFP ||
	    !fwnode_property_read_bool(node, "pd-disable") ||
	    fwnode_property_present(node, "vbus-supply"))
		return dev_err_probe(dev, -EINVAL, "A fixed USB sink is required\n");

	cc->retimer = fwnode_typec_retimer_get(node);
	if (IS_ERR_OR_NULL(cc->retimer))
		return dev_err_probe(dev, cc->retimer ? PTR_ERR(cc->retimer) : -ENODEV,
				     "Missing data retimer\n");
	cc->port = typec_register_port(dev, &cap);
	if (IS_ERR(cc->port)) {
		typec_retimer_put(cc->retimer);
		return dev_err_probe(dev, PTR_ERR(cc->port), "Cannot register Type-C port\n");
	}
	ret = devm_add_action_or_reset(dev, pm6150_cc_release, cc);
	if (ret)
		return ret;

	ret = devm_delayed_work_autocancel(dev, &cc->update, pm6150_cc_update);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, cc);
	for (unsigned int i = 0; i < ARRAY_SIZE(names); i++) {
		irq = platform_get_irq_byname(pdev, names[i]);
		if (irq < 0)
			return irq;
		ret = devm_request_threaded_irq(dev, irq, NULL, pm6150_cc_changed,
						IRQF_ONESHOT, names[i], cc);
		if (ret)
			return dev_err_probe(dev, ret, "Cannot register %s IRQ\n", names[i]);
	}
	pm6150_cc_schedule(cc);
	return 0;
}

static int pm6150_cc_resume(struct device *dev)
{
	pm6150_cc_schedule(dev_get_drvdata(dev));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(pm6150_cc_pm, NULL, pm6150_cc_resume);

static const struct of_device_id pm6150_cc_match[] = {
	{ .compatible = "qcom,pm6150-cc-monitor" },
	{ }
};
MODULE_DEVICE_TABLE(of, pm6150_cc_match);

static struct platform_driver pm6150_cc_driver = {
	.probe = pm6150_cc_probe,
	.driver = {
		.name = "qcom-pm6150-cc",
		.of_match_table = pm6150_cc_match,
		.pm = pm_sleep_ptr(&pm6150_cc_pm),
	},
};
module_platform_driver(pm6150_cc_driver);

MODULE_DESCRIPTION("Read-only PM6150 Type-C orientation monitor");
MODULE_LICENSE("GPL");
