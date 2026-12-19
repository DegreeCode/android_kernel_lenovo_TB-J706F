// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the PM6150, BQ27541 and power-supply notifier path on ARM virt. */
#include <crypto/sha2.h>
#include <linux/i2c.h>
#include <linux/iio/adc/qcom-vadc-common.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/power/bq27xxx_battery.h>
#include <linux/power_supply.h>
#include <linux/spmi.h>
#include <linux/unaligned.h>

static struct platform_device *spmi_parent;
static struct platform_device *pack_parent;
static struct irq_domain *domain;
static struct spmi_controller *ctrl;
static struct power_supply *input;
static struct power_supply *gauge;
static struct bq27xxx_device_info *pack;
static atomic_t unexpected = ATOMIC_INIT(0);
static const unsigned int irqs[] = {4, 6, 7};
static bool controller_up, pack_up;

struct scenario {
	u8 rt, path, apsd, type;
	s16 current_ma;
	u16 flags;
	int present, online, usb, status;
};

#define IDLE		POWER_SUPPLY_STATUS_NOT_CHARGING
#define DISCHARGE	POWER_SUPPLY_STATUS_DISCHARGING
#define CHARGE		POWER_SUPPLY_STATUS_CHARGING
#define FULL		POWER_SUPPLY_STATUS_FULL
#define UNK		POWER_SUPPLY_USB_TYPE_UNKNOWN
#define SDP		POWER_SUPPLY_USB_TYPE_SDP
#define CDP		POWER_SUPPLY_USB_TYPE_CDP
#define DCP		POWER_SUPPLY_USB_TYPE_DCP
static const struct scenario states[] = {
	{ 0,    0,    0, 0,   -380, 0,      0, 0, UNK, DISCHARGE },
	{ 0x10, 0,    0, 0,   -125, 0,      1, 0, UNK, DISCHARGE },
	{ 0x10, 0x11, 1, 1,    110, 0,      1, 1, SDP, CHARGE },
	{ 0x10, 0x11, 1, 4,    420, 0,      1, 1, CDP, CHARGE },
	{ 0x10, 0x11, 1, 8,    650, 0,      1, 1, DCP, CHARGE },
	{ 0x10, 0x11, 1, 9,    100, 0,      1, 1, UNK, CHARGE },
	{ 0x10, 0x11, 1, 4,      0, 0,      1, 1, CDP, IDLE },
	{ 0x10, 0x11, 1, 4,      0, BIT(9), 1, 1, CDP, FULL },
	{ 0x10, 0x51, 1, 1,   -210, 0,      1, 0, SDP, DISCHARGE },
	{ 0x18, 0x11, 1, 4,   -355, 0,      1, 0, UNK, DISCHARGE },
	{ 0x14, 0x11, 1, 8,   -315, 0,      1, 0, UNK, DISCHARGE },
	{ 0x10, 0x11, 1, 1,    120, 0,      1, 1, SDP, CHARGE },
};

static const struct scenario *state = states;

static int pm_read(struct spmi_controller *c, u8 op, u8 sid, u16 addr, u8 *buf, size_t len)
{
	const struct scenario *s = READ_ONCE(state);

	if (op != SPMI_CMD_EXT_READL || sid || len != 1)
		goto bad;
	switch (addr) {
	case 0x101:
	case 0x102:
	case 0x103:
		*buf = 2;
		break;
	case 0x104:
		*buf = 0x51;
		break;
	case 0x105:
		*buf = 0x28;
		break;
	case 0x1310:
		*buf = s->rt;
		break;
	case 0x110b:
		*buf = s->path;
		break;
	case 0x1307:
		*buf = s->apsd;
		break;
	case 0x1308:
		*buf = s->type;
		break;
	default:
		goto bad;
	}
	return 0;
bad:
	atomic_inc(&unexpected);
	return -EIO;
}

static int pm_write(struct spmi_controller *c, u8 op, u8 sid, u16 addr,
		    const u8 *buf, size_t len)
{
	atomic_inc(&unexpected);
	return -EPERM;
}

static void mask(struct irq_data *data)
{
}

static int irq_type(struct irq_data *data, unsigned int type)
{
	return type == (data->hwirq == 4 ? IRQ_TYPE_EDGE_BOTH : IRQ_TYPE_EDGE_RISING) ? 0 : -EINVAL;
}

static struct irq_chip chip = {
	.name = "virtual-smblib",
	.irq_mask = mask,
	.irq_unmask = mask,
	.irq_set_type = irq_type,
};

static int irq_map(struct irq_domain *d, unsigned int irq, irq_hw_number_t hw)
{
	irq_set_chip_and_handler(irq, &chip, handle_simple_irq);
	return 0;
}

static int irq_xlate(struct irq_domain *d, struct device_node *node,
		     const u32 *spec, unsigned int n, unsigned long *hw, unsigned int *type)
{
	if (n != 4 || spec[0] || spec[1] != 0x13 ||
	    (spec[2] != 4 && spec[2] != 6 && spec[2] != 7))
		return -EINVAL;
	*hw = spec[2];
	*type = spec[3];
	return 0;
}

static const struct irq_domain_ops irq_ops = {
	.map = irq_map,
	.xlate = irq_xlate,
};

static int pack_read(struct i2c_adapter *a, struct i2c_msg *m, int count)
{
	const struct scenario *s = READ_ONCE(state);
	u16 value;

	if (count != 2 || m[0].addr != 0x55 || m[1].addr != 0x55 ||
	    m[0].len != 1 || m[1].len != 2 || m[0].flags || m[1].flags != I2C_M_RD)
		goto bad;
	switch (m->buf[0]) {
	case 0x06:
		value = 2964;
		break;
	case 0x08:
		value = 3956;
		break;
	case 0x0a:
		value = s->flags;
		break;
	case 0x0c:
		value = 8320;
		break;
	case 0x10:
		value = 6400;
		break;
	case 0x12:
		value = 8000;
		break;
	case 0x14:
		value = s->current_ma;
		break;
	case 0x16:
		value = 100;
		break;
	case 0x24:
		value = 400;
		break;
	case 0x2a:
		value = 98;
		break;
	case 0x2c:
		value = 80;
		break;
	case 0x3c:
		value = 8400;
		break;
	default:
		goto bad;
	}
	put_unaligned_le16(value, m[1].buf);
	return count;
bad:
	atomic_inc(&unexpected);
	return -EPERM;
}

static u32 functions(struct i2c_adapter *adapter)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm algo = {
	.xfer = pack_read,
	.functionality = functions,
};

static struct i2c_adapter adapter = {
	.owner = THIS_MODULE,
	.algo = &algo,
	.name = "Virtual BQ27541",
};

static bool value(struct power_supply *psy, enum power_supply_property p, int want)
{
	union power_supply_propval got = {};
	int ret;

	ret = power_supply_get_property(psy, p, &got);
	if (!ret && got.intval == want)
		return true;
	pr_err("vm-power: property %d wanted %d got %d/%d\n", p, want, ret, got.intval);
	return false;
}

/* Little-endian output of the Lenovo SMB, charger and connector scalers. */
static int adc_readings(void)
{
	static const u8 reference[SHA256_DIGEST_SIZE] = {
		0x48, 0x27, 0x2e, 0xd8, 0x6a, 0x67, 0x4f, 0x46,
		0xdf, 0x03, 0x40, 0xd7, 0x7c, 0x18, 0xad, 0x0f,
		0xa6, 0x4b, 0xf3, 0xb6, 0x1b, 0xb2, 0xec, 0x29,
		0x1b, 0x09, 0x20, 0xae, 0xbb, 0x74, 0x5c, 0xba,
	};
	static const struct adc5_data adc = { .full_scale_code_volt = 0x70e4 };
	static const enum vadc_scale_fn_type scales[] = {
		SCALE_HW_CALIB_PM5_SMB_TEMP, SCALE_HW_CALIB_PM5_CHG_TEMP,
		SCALE_HW_CALIB_THERM_100K_PULLUP,
	};
	struct sha256_ctx ctx;
	u8 digest[SHA256_DIGEST_SIZE];
	unsigned int code, i;
	int ret, temp;

	sha256_init(&ctx);
	for (code = 0; code <= U16_MAX; code++) {
		__le32 row[ARRAY_SIZE(scales)];

		for (i = 0; i < ARRAY_SIZE(scales); i++) {
			ret = qcom_adc5_hw_scale(scales[i], 0, &adc, code, &temp);
			if (ret)
				return ret;
			row[i] = cpu_to_le32(temp);
		}
		sha256_update(&ctx, (u8 *)row, sizeof(row));
		if (!(code % 1024))
			cond_resched();
	}
	sha256_final(&ctx, digest);
	if (memcmp(digest, reference, sizeof(digest))) {
		pr_err("J706F FAIL ADC digest %*phN\n", (int)sizeof(digest), digest);
		return -EBADMSG;
	}
	pr_info("J706F ADC PASS 196608 temperature conversions\n");
	return 0;
}

static int scenarios(void)
{
	unsigned int i;

	if (gauge->num_supplies != 1 || strcmp(gauge->supplied_from[0], "pm6150-usb"))
		return -EINVAL;
	flush_delayed_work(&input->deferred_register_work);
	flush_work(&input->changed_work);
	for (i = 0; i < ARRAY_SIZE(states); i++) {
		unsigned int irq = irq_find_mapping(domain, irqs[i % ARRAY_SIZE(irqs)]);
		const struct scenario *s = &states[i];

		cancel_delayed_work_sync(&pack->work);
		WRITE_ONCE(state, s);
		if (!irq || generic_handle_irq_safe(irq))
			return -EIO;
		synchronize_irq(irq);
		flush_work(&input->changed_work);
		if (!delayed_work_pending(&pack->work))
			return -ETIMEDOUT;
		flush_delayed_work(&pack->work);
		if (!value(input, POWER_SUPPLY_PROP_PRESENT, s->present) ||
		    !value(input, POWER_SUPPLY_PROP_ONLINE, s->online) ||
		    !value(input, POWER_SUPPLY_PROP_USB_TYPE, s->usb) ||
		    !value(gauge, POWER_SUPPLY_PROP_STATUS, s->status) ||
		    !value(gauge, POWER_SUPPLY_PROP_CURRENT_NOW, s->current_ma * 1000) ||
		    power_supply_am_i_supplied(gauge) != s->online)
			return -EINVAL;
	}
	return 0;
}

static void vm_power_remove(void)
{
	unsigned int i;

	if (gauge)
		power_supply_put(gauge);
	if (pack_up)
		i2c_del_adapter(&adapter);
	if (input)
		power_supply_put(input);
	if (controller_up)
		spmi_controller_remove(ctrl);
	if (ctrl)
		spmi_controller_put(ctrl);
	if (domain) {
		for (i = 0; i < ARRAY_SIZE(irqs); i++) {
			unsigned int irq = irq_find_mapping(domain, irqs[i]);

			if (irq)
				irq_dispose_mapping(irq);
		}
		irq_domain_remove(domain);
	}
	if (pack_parent)
		put_device(&pack_parent->dev);
	if (spmi_parent)
		put_device(&spmi_parent->dev);
}

static struct platform_device *lookup(const char *name)
{
	struct device_node *node = of_find_node_by_path(name);
	struct platform_device *pdev;

	if (!node)
		return NULL;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	return pdev;
}

static int __init vm_power_init(void)
{
	int ret = -ENODEV;

	if (!of_machine_is_compatible("linux,dummy-virt") || !is_module_sig_enforced())
		return ret;
	ret = adc_readings();
	if (ret)
		return ret;
	ret = -ENODEV;
	spmi_parent = lookup("/virtual-spmi");
	pack_parent = lookup("/virtual-pack");
	if (!spmi_parent || !pack_parent)
		goto out;
	domain = irq_domain_create_linear(dev_fwnode(&spmi_parent->dev), 8, &irq_ops, NULL);
	if (!domain)
		goto out;
	ctrl = spmi_controller_alloc(&spmi_parent->dev, 0);
	if (IS_ERR(ctrl)) {
		ret = PTR_ERR(ctrl);
		ctrl = NULL;
		goto out;
	}
	ctrl->read_cmd = pm_read;
	ctrl->write_cmd = pm_write;
	ret = spmi_controller_add(ctrl);
	if (ret)
		goto out;
	controller_up = true;
	input = power_supply_get_by_name("pm6150-usb");
	if (!input) {
		ret = -ENODEV;
		goto out;
	}
	adapter.dev.parent = &pack_parent->dev;
	device_set_node(&adapter.dev, dev_fwnode(&pack_parent->dev));
	ret = i2c_add_adapter(&adapter);
	if (ret)
		goto out;
	pack_up = true;
	gauge = power_supply_get_by_name("bq27541-0");
	if (!gauge) {
		ret = -ENXIO;
		goto out;
	}
	pack = power_supply_get_drvdata(gauge);
	if (!pack || pack->chip != BQ27541) {
		ret = -EINVAL;
		goto out;
	}
	ret = scenarios();
	if (ret || atomic_read(&unexpected))
		goto out;
	pr_info("J706F POWER PASS 12 USB and battery states, 3 IRQs and no writes\n");
	return 0;
out:
	vm_power_remove();
	return ret ?: -EPERM;
}

static void __exit vm_power_exit(void)
{
	vm_power_remove();
	if (atomic_read(&unexpected))
		pr_err("J706F FAIL unexpected transaction during teardown\n");
}

module_init(vm_power_init);
module_exit(vm_power_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("PM6150 and BQ27541 on virtual SPMI and I2C");
