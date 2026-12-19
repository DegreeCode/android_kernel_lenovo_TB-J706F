// SPDX-License-Identifier: GPL-2.0-only
/* QEMU only. No firmware nodes, platform drivers or physical supplies. */
#include <linux/device.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>

#include <dt-bindings/power/qcom,rpmhpd.h>

#include "j706f-diag.h"

#define VM_SUPPLY	"j706f-vm-bias"
#define VM_UV		3000000

struct bias_vm {
	struct generic_pm_domain cx;
	unsigned int level;
	unsigned int enables, disables;
};

struct bias_client {
	struct device *dev;
	struct regulator *rail;
};

static int vm_rail_enable(struct regulator_dev *rdev)
{
	struct bias_vm *vm = rdev_get_drvdata(rdev);

	vm->enables++;
	return 0;
}

static int vm_rail_disable(struct regulator_dev *rdev)
{
	struct bias_vm *vm = rdev_get_drvdata(rdev);

	vm->disables++;
	return 0;
}

static int vm_rail_enabled(struct regulator_dev *rdev)
{
	struct bias_vm *vm = rdev_get_drvdata(rdev);

	return vm->enables != vm->disables;
}

static const struct regulator_ops vm_rail_ops = {
	.enable = vm_rail_enable,
	.disable = vm_rail_disable,
	.is_enabled = vm_rail_enabled,
};

static const struct regulator_desc vm_rail = {
	.name = "j706f-vm-rail",
	.type = REGULATOR_VOLTAGE,
	.n_voltages = 1,
	.fixed_uV = VM_UV,
	.ops = &vm_rail_ops,
};

static int vm_set_level(struct generic_pm_domain *cx, unsigned int level)
{
	struct bias_vm *vm = container_of(cx, struct bias_vm, cx);

	vm->level = level;
	return 0;
}

static int __init vm_attach(struct bias_vm *vm, struct bias_client *c, const char *name)
{
	int ret;

	c->dev = root_device_register(name);
	if (IS_ERR(c->dev))
		return PTR_ERR(c->dev);
	c->rail = regulator_get_optional(c->dev, VM_SUPPLY);
	if (IS_ERR(c->rail)) {
		ret = PTR_ERR(c->rail);
		goto unregister;
	}
	ret = -ENODEV;
	if (regulator_get_drvdata(c->rail) != vm)
		goto put;
	device_lock(c->dev);
	ret = pm_genpd_add_device(&vm->cx, c->dev);
	device_unlock(c->dev);
	if (ret)
		goto put;
	pm_runtime_enable(c->dev);
	return 0;

put:
	regulator_put(c->rail);
unregister:
	root_device_unregister(c->dev);
	return ret;
}

static int __init vm_detach(struct bias_client *c)
{
	int ret;

	pm_runtime_disable(c->dev);
	device_lock(c->dev);
	ret = pm_genpd_remove_device(c->dev);
	device_unlock(c->dev);
	regulator_put(c->rail);
	root_device_unregister(c->dev);
	return ret;
}

static int __init vm_release(struct bias_client *c)
{
	int ret, clear, disable;

	/* Suspend drops this client's vote. Clear the saved resume vote too. */
	ret = pm_runtime_put_sync_suspend(c->dev);
	clear = dev_pm_genpd_set_performance_state(c->dev, 0);
	disable = regulator_disable(c->rail);
	return ret < 0 ? ret : (clear ?: disable);
}

static int __init vm_request(struct bias_client *c, unsigned int level)
{
	int ret;

	ret = regulator_enable(c->rail);
	if (ret)
		return ret;
	ret = pm_runtime_resume_and_get(c->dev);
	if (ret) {
		regulator_disable(c->rail);
		return ret;
	}
	ret = dev_pm_genpd_set_performance_state(c->dev, level);
	if (ret)
		vm_release(c);
	return ret;
}

/* All requests are synchronous. Only this fixture can use either device. */
static bool __init vm_client_matches(struct bias_client *c, bool active)
{
	return atomic_read(&c->dev->power.usage_count) == active &&
		(active ? pm_runtime_active(c->dev) : pm_runtime_suspended(c->dev));
}

static bool __init vm_state(struct bias_vm *vm, struct bias_client *owner,
			    struct bias_client *probe, bool shared, unsigned int level)
{
	bool on = level != 0;

	return vm_client_matches(owner, on) && vm_client_matches(probe, shared) &&
		dev_pm_genpd_is_on(owner->dev) == on && vm->level == level &&
		vm->cx.performance_state == level && vm->enables == 1 &&
		vm->disables == !on && regulator_is_enabled(owner->rail) == on &&
		regulator_get_voltage(owner->rail) == VM_UV;
}

static int __init vm_exercise(struct bias_vm *vm, struct bias_client *owner,
			      struct bias_client *probe)
{
	const unsigned int low = RPMH_REGULATOR_LEVEL_LOW_SVS;
	const unsigned int high = RPMH_REGULATOR_LEVEL_SVS;
	int ret, drop;

	ret = vm_request(owner, low);
	if (ret)
		return ret;
	/* Test both raising the aggregate and joining a higher existing vote. */
	for (unsigned int i = 0; i < 2; i++) {
		unsigned int baseline = i ? high : low;

		ret = dev_pm_genpd_set_performance_state(owner->dev, baseline);
		if (ret)
			break;
		if (!vm_state(vm, owner, probe, false, baseline)) {
			ret = -EIO;
			break;
		}
		ret = vm_request(probe, i ? low : high);
		if (ret)
			break;
		if (!vm_state(vm, owner, probe, true, high))
			ret = -EIO;
		drop = vm_release(probe);
		if (ret || drop || !vm_state(vm, owner, probe, false, baseline)) {
			ret = ret ?: drop ?: -EIO;
			break;
		}
	}
	drop = vm_release(owner);
	if (ret || drop)
		return ret ?: drop;
	return vm_state(vm, owner, probe, false, 0) ? 0 : -EIO;
}

int __init j706f_bias_fixture(void)
{
	struct regulator_consumer_supply supplies[] = {
		REGULATOR_SUPPLY(VM_SUPPLY, "j706f-vm-owner"),
		REGULATOR_SUPPLY(VM_SUPPLY, "j706f-vm-probe"),
	};
	struct regulator_init_data init = {
		.constraints.valid_ops_mask = REGULATOR_CHANGE_STATUS,
		.num_consumer_supplies = ARRAY_SIZE(supplies),
		.consumer_supplies = supplies,
	};
	struct regulator_config config = { .init_data = &init };
	struct bias_client owner, probe;
	struct regulator_dev *rdev;
	struct bias_vm *vm;
	int ret, drop;

	if (!of_machine_is_compatible("linux,dummy-virt"))
		return -ENODEV;
	config.dev = root_device_register("j706f-vm-provider");
	if (IS_ERR(config.dev))
		return PTR_ERR(config.dev);
	vm = devm_kzalloc(config.dev, sizeof(*vm), GFP_KERNEL);
	if (!vm) {
		ret = -ENOMEM;
		goto unregister;
	}
	config.driver_data = vm;
	rdev = regulator_register(config.dev, &vm_rail, &config);
	if (IS_ERR(rdev)) {
		ret = PTR_ERR(rdev);
		goto unregister;
	}
	vm->cx.name = "j706f-vm-cx";
	vm->cx.set_performance_state = vm_set_level;
	ret = pm_genpd_init(&vm->cx, NULL, true);
	if (ret)
		goto rail;
	ret = vm_attach(vm, &owner, supplies[0].dev_name);
	if (ret)
		goto domain;
	ret = vm_attach(vm, &probe, supplies[1].dev_name);
	if (ret)
		goto detach_owner;
	ret = vm_exercise(vm, &owner, &probe);
	drop = vm_detach(&probe);
	ret = ret ?: drop;
detach_owner:
	drop = vm_detach(&owner);
	ret = ret ?: drop;
domain:
	drop = pm_genpd_remove(&vm->cx);
	ret = ret ?: drop;
rail:
	regulator_unregister(rdev);
unregister:
	root_device_unregister(config.dev);
	return ret;
}
