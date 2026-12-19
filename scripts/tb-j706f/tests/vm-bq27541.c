// SPDX-License-Identifier: GPL-2.0-only
/* Disposable virt guest test for the built-in BQ27541 I2C client. */
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power/bq27xxx_battery.h>
#include <linux/power_supply.h>
#include <linux/unaligned.h>

static atomic_t unexpected = ATOMIC_INIT(0);

struct probe_case {
	struct task_struct *task;
	int reg;
	int result;
	unsigned int remaining;
	unsigned int calls;
	u16 flags;
	u16 soc;
	u16 temp;
	s16 milliamps;
};

static struct probe_case fixture;

static int gauge_transfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int count)
{
	bool test = READ_ONCE(fixture.task) == current;
	u8 reg;
	u16 value;

	if (count != 2 || msgs[0].addr != 0x55 || msgs[1].addr != 0x55 ||
	    msgs[0].flags || msgs[0].len != 1 || msgs[1].flags != I2C_M_RD ||
	    msgs[1].len != 2) {
		atomic_inc(&unexpected);
		return -EPERM;
	}

	reg = msgs[0].buf[0];
	if (test && fixture.reg == reg) {
		fixture.calls++;
		if (fixture.remaining) {
			fixture.remaining--;
			return fixture.result;
		}
	}
	switch (reg) {
	case 0x06:
		value = test ? fixture.temp : 2731 + 235;
		break;
	case 0x08:
		value = 3956;
		break;
	case 0x0a:
		value = test ? fixture.flags : 0;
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
		value = test ? fixture.milliamps : 120;
		break;
	case 0x16:
		value = 75;
		break;
	case 0x24:
		value = 400;
		break;
	case 0x2a:
		value = 98;
		break;
	case 0x2c:
		value = test ? fixture.soc : 80;
		break;
	case 0x3c:
		value = 8400;
		break;
	default:
		atomic_inc(&unexpected);
		return -EINVAL;
	}
	put_unaligned_le16(value, msgs[1].buf);
	return count;
}

static u32 gauge_functionality(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm algo = {
	.xfer = gauge_transfer,
	.functionality = gauge_functionality,
};

static struct i2c_adapter adapter = {
	.owner = THIS_MODULE,
	.algo = &algo,
	.name = "J706F simulated pack",
};

static int expect_value(struct power_supply *psy, enum power_supply_property prop,
			int expected)
{
	union power_supply_propval value = {};
	int ret;

	ret = power_supply_get_property(psy, prop, &value);
	if (!ret && value.intval == expected)
		return 0;

	pr_err("J706F simulated property %u got %d/%d, expected %d\n",
	       prop, ret, value.intval, expected);
	return ret ?: -ERANGE;
}

static int check_pm(struct bq27xxx_device_info *di)
{
	const struct dev_pm_ops *pm = di->dev->driver->pm;
	unsigned int n;
	int ret;

	if (!pm || !pm->suspend || !pm->resume)
		return -ENODEV;
	for (n = 0; n < 32; n++) {
		bool pending;

		power_supply_external_power_changed(di->bat);
		if (!delayed_work_pending(&di->work))
			return -EIO;
		ret = pm->suspend(di->dev);
		if (ret)
			return ret;
		power_supply_external_power_changed(di->bat);
		pending = delayed_work_pending(&di->work);
		ret = pm->resume(di->dev);
		if (ret)
			return ret;
		if (pending) {
			pr_err("J706F battery poll queued during suspend\n");
			return -EBUSY;
		}
		flush_delayed_work(&di->work);
	}
	pr_info("J706F GAUGE PASS 32 cable events during suspend and recovery\n");
	return 0;
}

static int check_samples(struct bq27xxx_device_info *di)
{
	union power_supply_propval value;
	unsigned int i;
	int ret;

	fixture.flags = 0;
	fixture.milliamps = -1;
	if (expect_value(di->bat, POWER_SUPPLY_PROP_CURRENT_AVG, -1000))
		return -EIO;
	for (i = 0; i < 2; i++) {
		fixture.flags = BIT(14 + i);
		bq27xxx_battery_update(di);
		if (expect_value(di->bat, POWER_SUPPLY_PROP_HEALTH, POWER_SUPPLY_HEALTH_OVERHEAT))
			return -EIO;
	}
	fixture.flags = 0xffff;
	bq27xxx_battery_update(di);
	if (expect_value(di->bat, POWER_SUPPLY_PROP_PRESENT, 0))
		return -EIO;
	fixture.flags = 0;
	fixture.soc = 101;
	bq27xxx_battery_update(di);
	ret = power_supply_get_property(di->bat, POWER_SUPPLY_PROP_CAPACITY, &value);
	if (ret != -ERANGE)
		return -EINVAL;
	fixture.temp = 0xffff;
	ret = power_supply_get_property(di->bat, POWER_SUPPLY_PROP_TEMP, &value);
	if (ret != -ENODATA)
		return -EINVAL;
	fixture.soc = 80;
	fixture.temp = 2731 + 235;
	bq27xxx_battery_update(di);
	if (expect_value(di->bat, POWER_SUPPLY_PROP_HEALTH, POWER_SUPPLY_HEALTH_GOOD) ||
	    expect_value(di->bat, POWER_SUPPLY_PROP_CAPACITY, 80) ||
	    expect_value(di->bat, POWER_SUPPLY_PROP_TEMP, 235))
		return -EIO;
	pr_info("J706F GAUGE PASS two thermal flags, invalid readings and recovery\n");
	return 0;
}

static int check_gauge(struct power_supply *psy)
{
	static const struct {
		enum power_supply_property prop;
		int expected;
	} readings[] = {
		{ POWER_SUPPLY_PROP_PRESENT, 1 },
		{ POWER_SUPPLY_PROP_VOLTAGE_NOW, 3956000 },
		{ POWER_SUPPLY_PROP_CURRENT_NOW, 120000 },
		{ POWER_SUPPLY_PROP_STATUS, POWER_SUPPLY_STATUS_CHARGING },
		{ POWER_SUPPLY_PROP_CAPACITY, 80 },
		{ POWER_SUPPLY_PROP_TEMP, 235 },
		{ POWER_SUPPLY_PROP_CHARGE_FULL, 8000000 },
		{ POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN, 8400000 },
		{ POWER_SUPPLY_PROP_CHARGE_NOW, 6400000 },
		{ POWER_SUPPLY_PROP_CURRENT_AVG, 120000 },
		{ POWER_SUPPLY_PROP_CYCLE_COUNT, 98 },
		{ POWER_SUPPLY_PROP_HEALTH, POWER_SUPPLY_HEALTH_GOOD },
	};
	union power_supply_propval val;
	unsigned int i;
	int ret;

	fixture.milliamps = 120;
	fixture.soc = 80;
	fixture.temp = 2731 + 235;
	for (i = 0; i < ARRAY_SIZE(readings); i++) {
		ret = expect_value(psy, readings[i].prop, readings[i].expected);
		if (ret)
			return ret;
	}
	fixture.milliamps = -321;
	if (expect_value(psy, POWER_SUPPLY_PROP_CURRENT_NOW, -321000) ||
	    expect_value(psy, POWER_SUPPLY_PROP_STATUS, POWER_SUPPLY_STATUS_DISCHARGING))
		return -EIO;
	fixture.milliamps = 0;
	fixture.flags = BIT(9);
	if (expect_value(psy, POWER_SUPPLY_PROP_STATUS, POWER_SUPPLY_STATUS_FULL))
		return -EIO;
	pr_info("J706F GAUGE units and charging states passed\n");

	fixture.reg = 0x08;
	fixture.remaining = 2;
	fixture.result = -EBUSY;
	if (expect_value(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, 3956000) || fixture.calls != 3)
		return -EIO;

	pr_info("J706F GAUGE injecting three deliberate I2C faults\n");
	for (i = 0; i < 2; i++) {
		fixture.result = i;
		fixture.remaining = 1;
		ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &val);
		if (ret != -EIO)
			return -EINVAL;
	}
	fixture.reg = 0x2a;
	fixture.remaining = 1;
	fixture.result = -EREMOTEIO;
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_CYCLE_COUNT, &val);
	if (ret != -EREMOTEIO)
		return -EINVAL;
	return 0;
}

static int __init vm_gauge_init(void)
{
	struct i2c_board_info info = { I2C_BOARD_INFO("bq27541", 0x55) };
	struct bq27xxx_device_info *di;
	struct i2c_client *client;
	int ret;

	if (!of_device_is_compatible(of_root, "linux,dummy-virt") || !is_module_sig_enforced())
		return -ENODEV;
	ret = i2c_add_adapter(&adapter);
	if (ret)
		return ret;
	client = i2c_new_client_device(&adapter, &info);
	if (IS_ERR(client)) {
		ret = PTR_ERR(client);
		goto out;
	}
	di = i2c_get_clientdata(client);
	if (di && di->chip == BQ27541 && di->bat) {
		WRITE_ONCE(fixture.task, current);
		ret = check_gauge(di->bat);
		if (check_pm(di))
			ret = ret ?: -EBUSY;
		if (check_samples(di))
			ret = ret ?: -EINVAL;
		WRITE_ONCE(fixture.task, NULL);
	} else {
		ret = -ENODEV;
	}
	i2c_unregister_device(client);
out:
	i2c_del_adapter(&adapter);
	if (atomic_read(&unexpected))
		return -EPERM;
	if (!ret)
		pr_info("J706F GAUGE PASS no register writes on virtual bus\n");
	return ret;
}

static void __exit vm_gauge_exit(void)
{
}

module_init(vm_gauge_init);
module_exit(vm_gauge_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TB-J706F BQ27541 virtual bus selftest");
