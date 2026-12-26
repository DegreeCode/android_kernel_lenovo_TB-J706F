/* Copyright (c) 2017-2018, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/thermal.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/regulator/consumer.h>

#define REG_CDEV_DRIVER "reg-cooling-device"

struct reg_cooling_device {
	struct regulator		*reg;
	struct device			*dev;
	struct list_head		pending;
	unsigned int			release_floor;
	unsigned int			attempts;
	struct thermal_cooling_device	*cool_dev;
	unsigned int			min_reg_state;
	unsigned int			*lvl;
	unsigned int			lvl_ct;
	char				reg_name[THERMAL_NAME_LENGTH];
	bool				reg_enable;
	bool				floor_voted;
	bool				retry;
};

static DEFINE_MUTEX(rail_lock);

static int reg_get_max_state(struct thermal_cooling_device *cdev,
				 unsigned long *state)
{
	struct reg_cooling_device *reg_dev = cdev->devdata;

	*state = reg_dev->lvl_ct;
	return 0;
}

static int reg_get_min_state(struct thermal_cooling_device *cdev,
				 unsigned long *state)
{
	struct reg_cooling_device *reg_dev = cdev->devdata;

	*state = reg_dev->min_reg_state;
	return 0;
}

static int reg_set_min_state(struct thermal_cooling_device *cdev,
				 unsigned long state)
{
	struct reg_cooling_device *reg_dev = cdev->devdata;
	int ret = 0;

	if (state > reg_dev->lvl_ct)
		state = reg_dev->lvl_ct;

	if (!reg_dev->retry && reg_dev->min_reg_state == state)
		return ret;

	/* Voltage may change even if the following enable/disable fails. */
	reg_dev->retry = true;
	ret = regulator_set_voltage(reg_dev->reg,
			reg_dev->lvl[state], INT_MAX);
	if (ret) {
		dev_err(&cdev->device,
			"switching to floor %lu err:%d\n",
			state, ret);
		return ret;
	}
	reg_dev->floor_voted = state != reg_dev->lvl_ct;
	if (reg_dev->reg_enable && state == reg_dev->lvl_ct) {
		ret = regulator_disable(reg_dev->reg);
		if (ret) {
			dev_err(&cdev->device,
				"regulator disable err:%d\n", ret);
			return ret;
		}
		reg_dev->reg_enable = false;
	} else if (!reg_dev->reg_enable && state != reg_dev->lvl_ct) {
		ret = regulator_enable(reg_dev->reg);
		if (ret) {
			dev_err(&cdev->device,
				"regulator enable err:%d\n", ret);
			return ret;
		}
		reg_dev->reg_enable = true;
	}
	reg_dev->min_reg_state = state;
	reg_dev->retry = false;
	mutex_lock(&rail_lock);
	list_del_init(&reg_dev->pending);
	mutex_unlock(&rail_lock);

	return ret;
}

static int reg_get_cur_state(struct thermal_cooling_device *cdev,
				 unsigned long *state)
{
	*state = 0;
	return 0;
}

static struct thermal_cooling_device_ops reg_device_ops = {
	.get_max_state = reg_get_max_state,
	.get_cur_state = reg_get_cur_state,
	.set_min_state = reg_set_min_state,
	.get_min_state = reg_get_min_state,
};

/*
 * A failed disable leaves the consumer's enable count intact. Keep that
 * consumer alive until release succeeds, or hand the vote back to a new
 * binding of the same device. Never force another consumer's supply off.
 */
static LIST_HEAD(pending_rails);
static void reg_retry_release(struct work_struct *work);
static DECLARE_DELAYED_WORK(release_work, reg_retry_release);

static bool reg_release_votes(struct reg_cooling_device *rail)
{
	if (rail->floor_voted &&
	    !regulator_set_voltage(rail->reg, rail->release_floor, INT_MAX))
		rail->floor_voted = false;

	if (rail->reg_enable && !regulator_disable(rail->reg))
		rail->reg_enable = false;

	return !rail->reg_enable && !rail->floor_voted;
}

static void reg_free_rail(struct reg_cooling_device *rail)
{
	regulator_put(rail->reg);
	put_device(rail->dev);
	kfree(rail);
}

static void reg_retry_release(struct work_struct *work)
{
	struct reg_cooling_device *rail, *tmp;
	bool retry = false;

	mutex_lock(&rail_lock);
	list_for_each_entry_safe(rail, tmp, &pending_rails, pending) {
		/* A rebound consumer owns the vote until replay succeeds. */
		if (rail->lvl || rail->attempts >= 3)
			continue;
		if (reg_release_votes(rail)) {
			list_del(&rail->pending);
			reg_free_rail(rail);
		} else if (++rail->attempts < 3) {
			retry = true;
		} else {
			dev_err(rail->dev, "holding votes until rebind\n");
		}
	}
	if (retry)
		queue_delayed_work(system_freezable_wq, &release_work, HZ);
	mutex_unlock(&rail_lock);
}

static void reg_release_rail(struct reg_cooling_device *rail)
{
	if (reg_release_votes(rail) || reg_release_votes(rail)) {
		mutex_lock(&rail_lock);
		list_del_init(&rail->pending);
		mutex_unlock(&rail_lock);
		reg_free_rail(rail);
		return;
	}

	dev_warn(rail->dev, "retrying regulator release\n");
	mutex_lock(&rail_lock);
	rail->lvl = NULL;
	rail->cool_dev = NULL;
	rail->attempts = 0;
	rail->retry = true;
	if (list_empty(&rail->pending))
		list_add_tail(&rail->pending, &pending_rails);
	queue_delayed_work(system_freezable_wq, &release_work, HZ);
	mutex_unlock(&rail_lock);
}

static struct reg_cooling_device *reg_get_rail(struct device *dev,
					       unsigned int *levels)
{
	struct reg_cooling_device *rail;
	int ret;

	mutex_lock(&rail_lock);
	list_for_each_entry(rail, &pending_rails, pending) {
		if (rail->dev == dev) {
			rail->lvl = levels;
			mutex_unlock(&rail_lock);
			return rail;
		}
	}
	mutex_unlock(&rail_lock);

	rail = kzalloc(sizeof(*rail), GFP_KERNEL);
	if (!rail)
		return ERR_PTR(-ENOMEM);

	rail->reg = regulator_get(dev, "regulator-cdev");
	if (IS_ERR_OR_NULL(rail->reg)) {
		ret = rail->reg ? PTR_ERR(rail->reg) : -ENODEV;
		kfree(rail);
		return ERR_PTR(ret);
	}
	INIT_LIST_HEAD(&rail->pending);
	rail->lvl = levels;
	rail->dev = get_device(dev);
	return rail;
}

static int reg_cdev_probe(struct platform_device *pdev)
{
	struct device_node *np = dev_of_node(&pdev->dev);
	struct reg_cooling_device *rail;
	unsigned int *levels;
	int count, ret;

	if (!np)
		return -EINVAL;

	count = of_property_count_u32_elems(np, "regulator-levels");
	if (count <= 0)
		return count ?: -EINVAL;
	levels = devm_kcalloc(&pdev->dev, count, sizeof(*levels), GFP_KERNEL);
	if (!levels)
		return -ENOMEM;
	ret = of_property_read_u32_array(np, "regulator-levels", levels, count);
	if (ret)
		return ret;

	rail = reg_get_rail(&pdev->dev, levels);
	if (IS_ERR(rail))
		return PTR_ERR(rail);

	rail->lvl_ct = count - 1;
	rail->release_floor = levels[rail->lvl_ct];
	if (!rail->retry)
		rail->min_reg_state = rail->lvl_ct;
	strlcpy(rail->reg_name, np->name, THERMAL_NAME_LENGTH);

	rail->cool_dev = thermal_of_cooling_device_register(
				np, rail->reg_name, rail, &reg_device_ops);
	if (IS_ERR(rail->cool_dev)) {
		ret = PTR_ERR(rail->cool_dev);
		reg_release_rail(rail);
		return ret;
	}

	platform_set_drvdata(pdev, rail);
	if (READ_ONCE(rail->retry))
		thermal_cdev_update(rail->cool_dev);
	return 0;
}

static int reg_cdev_remove(struct platform_device *pdev)
{
	struct reg_cooling_device *rail = platform_get_drvdata(pdev);

	thermal_cooling_device_unregister(rail->cool_dev);
	platform_set_drvdata(pdev, NULL);
	reg_release_rail(rail);
	return 0;
}

static const struct of_device_id reg_cdev_of_match[] = {
	{.compatible = "qcom,regulator-cooling-device", },
	{}
};

static struct platform_driver reg_cdev_driver = {
	.driver = {
		.name = REG_CDEV_DRIVER,
		.of_match_table = reg_cdev_of_match,
	},
	.probe = reg_cdev_probe,
	.remove = reg_cdev_remove,
};
builtin_platform_driver(reg_cdev_driver);
