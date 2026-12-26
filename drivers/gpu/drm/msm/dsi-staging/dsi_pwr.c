/*
 * Copyright (c) 2016-2019, The Linux Foundation. All rights reserved.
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

#include <linux/of.h>
#include <linux/delay.h>
#include <linux/slab.h>

#include "dsi_pwr.h"
#include "dsi_parser.h"

/*
 * dsi_pwr_parse_supply_node() - parse power supply node from root device node
 */
static int dsi_pwr_parse_supply_node(struct dsi_parser_utils *utils,
				     struct device_node *root,
				     struct dsi_regulator_info *regs)
{
	int rc = 0;
	int i = 0;
	u32 tmp = 0;
	struct device_node *node = NULL;

	dsi_for_each_child_node(root, node) {
		const char *st = NULL;

		rc = utils->read_string(node, "qcom,supply-name", &st);
		if (rc) {
			pr_err("failed to read name, rc = %d\n", rc);
			goto error;
		}

		snprintf(regs->vregs[i].vreg_name,
			 ARRAY_SIZE(regs->vregs[i].vreg_name),
			 "%s", st);

		rc = utils->read_u32(node, "qcom,supply-min-voltage", &tmp);
		if (rc) {
			pr_err("failed to read min voltage, rc = %d\n", rc);
			goto error;
		}
		regs->vregs[i].min_voltage = tmp;

		rc = utils->read_u32(node, "qcom,supply-max-voltage", &tmp);
		if (rc) {
			pr_err("failed to read max voltage, rc = %d\n", rc);
			goto error;
		}
		regs->vregs[i].max_voltage = tmp;

		rc = utils->read_u32(node, "qcom,supply-enable-load", &tmp);
		if (rc) {
			pr_err("failed to read enable load, rc = %d\n", rc);
			goto error;
		}
		regs->vregs[i].enable_load = tmp;

		rc = utils->read_u32(node, "qcom,supply-disable-load", &tmp);
		if (rc) {
			pr_err("failed to read disable load, rc = %d\n", rc);
			goto error;
		}
		regs->vregs[i].disable_load = tmp;

		/* Optional values */
		rc = utils->read_u32(node, "qcom,supply-off-min-voltage", &tmp);
		if (rc) {
			pr_debug("off-min-voltage not specified\n");
			rc = 0;
		} else {
			regs->vregs[i].off_min_voltage = tmp;
		}

		rc = utils->read_u32(node, "qcom,supply-pre-on-sleep", &tmp);
		if (rc) {
			pr_debug("pre-on-sleep not specified\n");
			rc = 0;
		} else {
			regs->vregs[i].pre_on_sleep = tmp;
		}

		rc = utils->read_u32(node, "qcom,supply-pre-off-sleep", &tmp);
		if (rc) {
			pr_debug("pre-off-sleep not specified\n");
			rc = 0;
		} else {
			regs->vregs[i].pre_off_sleep = tmp;
		}

		rc = utils->read_u32(node, "qcom,supply-post-on-sleep", &tmp);
		if (rc) {
			pr_debug("post-on-sleep not specified\n");
			rc = 0;
		} else {
			regs->vregs[i].post_on_sleep = tmp;
		}

		rc = utils->read_u32(node, "qcom,supply-post-off-sleep", &tmp);
		if (rc) {
			pr_debug("post-off-sleep not specified\n");
			rc = 0;
		} else {
			regs->vregs[i].post_off_sleep = tmp;
		}

		pr_debug("[%s] minv=%d maxv=%d, en_load=%d, dis_load=%d\n",
			 regs->vregs[i].vreg_name,
			 regs->vregs[i].min_voltage,
			 regs->vregs[i].max_voltage,
			 regs->vregs[i].enable_load,
			 regs->vregs[i].disable_load);
		++i;
	}

error:
	return rc;
}

/* All DSI supply arrays reserve this tail with DSI_VREG_ALLOC_SIZE. */
static u8 *dsi_pwr_pending(struct dsi_regulator_info *regs)
{
	return (u8 *)(regs->vregs + regs->count);
}

bool dsi_pwr_has_pending(struct dsi_regulator_info *regs)
{
	u8 *pending;
	int i;

	if (regs->refcount != 1 || !regs->vregs)
		return false;

	pending = dsi_pwr_pending(regs);
	for (i = 0; i < regs->count; i++)
		if (pending[i])
			return true;
	return false;
}

enum dsi_pwr_release {
	DSI_PWR_RETRY,
	DSI_PWR_OFF,
	DSI_PWR_ROLLBACK,
};

static int dsi_pwr_disable_vregs(struct dsi_regulator_info *regs, int count,
				 enum dsi_pwr_release mode)
{
	u8 *pending = dsi_pwr_pending(regs);
	int i, ret;

	for (i = count - 1; i >= 0; i--) {
		struct dsi_vreg *vreg = &regs->vregs[i];

		if (mode == DSI_PWR_RETRY && !pending[i])
			continue;

		if (vreg->pre_off_sleep)
			msleep(vreg->pre_off_sleep);

		/* On retry only the regulator core vote is outstanding. */
		if (mode == DSI_PWR_OFF && vreg->off_min_voltage)
			regulator_set_voltage(vreg->vreg,
					      vreg->off_min_voltage,
					      vreg->max_voltage);
		if (mode != DSI_PWR_RETRY)
			regulator_set_load(vreg->vreg, vreg->disable_load);
		if (mode == DSI_PWR_ROLLBACK &&
		    regulator_count_voltages(vreg->vreg) > 0)
			regulator_set_voltage(vreg->vreg, 0, vreg->max_voltage);

		/* Resume the original sequence below the failed rail. */
		if (mode == DSI_PWR_RETRY)
			mode = pending[i];
		ret = regulator_disable(vreg->vreg);
		if (ret) {
			pr_err("disable failed for %s, rc=%d\n",
			       vreg->vreg_name, ret);
			pending[i] = mode;
			return ret;
		}
		pending[i] = 0;

		if (vreg->post_off_sleep)
			msleep(vreg->post_off_sleep);
	}

	return 0;
}

static int dsi_pwr_enable_vregs(struct dsi_regulator_info *regs)
{
	int rc = 0, i = 0;
	struct dsi_vreg *vreg;
	int num_of_v = 0;

	for (i = 0; i < regs->count; i++) {
		vreg = &regs->vregs[i];
		if (vreg->pre_on_sleep)
			msleep(vreg->pre_on_sleep);

		rc = regulator_set_load(vreg->vreg, vreg->enable_load);
		if (rc < 0) {
			pr_err("Setting optimum mode failed for %s\n",
			       vreg->vreg_name);
			/* The core stores the vote before applying it. */
			goto error_disable_opt_mode;
		}
		num_of_v = regulator_count_voltages(vreg->vreg);
		if (num_of_v > 0) {
			rc = regulator_set_voltage(vreg->vreg,
						   vreg->min_voltage,
						   vreg->max_voltage);
			if (rc) {
				pr_err("Set voltage(%s) fail, rc=%d\n",
				       vreg->vreg_name, rc);
				goto error_disable_opt_mode;
			}
		}

		rc = regulator_enable(vreg->vreg);
		if (rc) {
			pr_err("enable failed for %s, rc=%d\n",
			       vreg->vreg_name, rc);
			goto error_disable_voltage;
		}

		if (vreg->post_on_sleep)
			msleep(vreg->post_on_sleep);
	}

	return 0;
error_disable_voltage:
	if (num_of_v > 0)
		regulator_set_voltage(vreg->vreg, 0, vreg->max_voltage);
error_disable_opt_mode:
	regulator_set_load(vreg->vreg, vreg->disable_load);
	if (dsi_pwr_disable_vregs(regs, i, DSI_PWR_ROLLBACK))
		regs->refcount = 1;

	return rc;
}

/**
 * dsi_pwr_of_get_vreg_data - Parse regulator supply information
 * @of_node:        Device of node to parse for supply information.
 * @regs:           Pointer where regulator information will be copied to.
 * @supply_name:    Name of the supply node.
 *
 * return: error code in case of failure or 0 for success.
 */
int dsi_pwr_of_get_vreg_data(struct dsi_parser_utils *utils,
				 struct dsi_regulator_info *regs,
				 char *supply_name)
{
	int rc = 0;
	struct device_node *supply_root_node = NULL;

	if (!utils || !regs) {
		pr_err("Bad params\n");
		return -EINVAL;
	}

	regs->count = 0;
	supply_root_node = utils->get_child_by_name(utils->data, supply_name);
	if (!supply_root_node) {
		supply_root_node = of_parse_phandle(utils->node,
					supply_name, 0);
		if (!supply_root_node) {
			pr_debug("No supply entry present for %s\n",
					supply_name);
			return -EINVAL;
		}
	}

	regs->count = utils->get_available_child_count(supply_root_node);
	if (regs->count == 0) {
		pr_err("No vregs defined for %s\n", supply_name);
		return -EINVAL;
	}

	regs->vregs = kcalloc(regs->count, DSI_VREG_ALLOC_SIZE, GFP_KERNEL);
	if (!regs->vregs) {
		regs->count = 0;
		return -ENOMEM;
	}

	rc = dsi_pwr_parse_supply_node(utils, supply_root_node, regs);
	if (rc) {
		pr_err("failed to parse supply node for %s, rc = %d\n",
			supply_name, rc);

		kfree(regs->vregs);
		regs->vregs = NULL;
		regs->count = 0;
	}

	return rc;
}

/**
 * dsi_pwr_get_dt_vreg_data - parse regulator supply information
 * @dev:            Device whose of_node needs to be parsed.
 * @regs:           Pointer where regulator information will be copied to.
 * @supply_name:    Name of the supply node.
 *
 * return: error code in case of failure or 0 for success.
 */
int dsi_pwr_get_dt_vreg_data(struct device *dev,
				 struct dsi_regulator_info *regs,
				 char *supply_name)
{
	int rc = 0;
	struct device_node *of_node = NULL;
	struct device_node *supply_node = NULL;
	struct device_node *supply_root_node = NULL;
	struct dsi_parser_utils utils = *dsi_parser_get_of_utils();

	if (!dev || !regs) {
		pr_err("Bad params\n");
		return -EINVAL;
	}

	of_node = dev->of_node;
	regs->count = 0;
	supply_root_node = of_get_child_by_name(of_node, supply_name);
	if (!supply_root_node) {
		supply_root_node = of_parse_phandle(of_node, supply_name, 0);
		if (!supply_root_node) {
			pr_debug("No supply entry present for %s\n",
					supply_name);
			return -EINVAL;
		}
	}

	for_each_child_of_node(supply_root_node, supply_node)
		regs->count++;

	if (regs->count == 0) {
		pr_err("No vregs defined for %s\n", supply_name);
		return -EINVAL;
	}

	regs->vregs = devm_kcalloc(dev, regs->count, DSI_VREG_ALLOC_SIZE,
				   GFP_KERNEL);
	if (!regs->vregs) {
		regs->count = 0;
		return -ENOMEM;
	}

	utils.data = of_node;
	utils.node = of_node;

	rc = dsi_pwr_parse_supply_node(&utils, supply_root_node, regs);
	if (rc) {
		pr_err("failed to parse supply node for %s, rc = %d\n",
		       supply_name, rc);
		devm_kfree(dev, regs->vregs);
		regs->vregs = NULL;
		regs->count = 0;
	}

	return rc;
}

/**
 * dsi_pwr_enable_regulator() - enable a set of regulators
 * @regs:       Pointer to set of regulators to enable or disable.
 * @enable:     Enable/Disable regulators.
 *
 * return: error code in case of failure or 0 for success.
 */
int dsi_pwr_enable_regulator(struct dsi_regulator_info *regs, bool enable)
{
	int rc = 0;

	if (regs->count == 0) {
		pr_debug("No valid regulators to enable\n");
		return 0;
	}

	if (!regs->vregs) {
		pr_err("Invalid params\n");
		return -EINVAL;
	}

	/*
	 * A partially released set keeps one cleanup reference. Drain it
	 * before starting a fresh enable, even if unprepare was skipped.
	 */
	if (dsi_pwr_has_pending(regs)) {
		rc = dsi_pwr_disable_vregs(regs, regs->count, DSI_PWR_RETRY);
		if (rc)
			return rc;
		regs->refcount = 0;
		if (!enable)
			return 0;
	}

	if (enable) {
		if (!regs->refcount) {
			rc = dsi_pwr_enable_vregs(regs);
			if (rc)
				return rc;
		}
		regs->refcount++;
	} else if (!regs->refcount) {
		pr_err("Unbalanced regulator off:%s\n",
		       regs->vregs->vreg_name);
	} else {
		if (regs->refcount == 1) {
			rc = dsi_pwr_disable_vregs(regs, regs->count,
						   DSI_PWR_OFF);
			if (rc)
				return rc;
		}
		regs->refcount--;
	}

	return rc;
}

/**
 * dsi_pwr_panel_regulator_mode_set()
 * set the AB/IBB regulator mode for OLED panel
 * AOD mode entry and exit
 * @regs:       Pointer to set of regulators to enable or disable.
 * @reg_name:	Name of panel power we want to set.
 * @regulator_mode:	Regulator mode values, like:
 *                  REGULATOR_MODE_INVALID
 *                  REGULATOR_MODE_FAST
 *                  REGULATOR_MODE_NORMAL
 *                  REGULATOR_MODE_IDLE
 *                  REGULATOR_MODE_STANDBY
 *
 * return: error code in case of failure or 0 for success.
 */
int dsi_pwr_panel_regulator_mode_set(struct dsi_regulator_info *regs,
					 const char *reg_name,
					 int regulator_mode)
{
	int i = 0, rc = 0;
	struct dsi_vreg *vreg;

	if (regs->count == 0)
		return -EINVAL;

	if (!regs->vregs)
		return -EINVAL;

	for (i = 0; i < regs->count; i++) {
		vreg = &regs->vregs[i];
		if (!strcmp(vreg->vreg_name, reg_name)) {
			rc = regulator_set_mode(vreg->vreg,
						regulator_mode);
			if (rc)
				pr_err("Regulator %s set mode %d failed\n",
				       vreg->vreg_name, rc);
			break;
		}
	}

	if (i >= regs->count) {
		pr_err("Regulator %s was not found\n", reg_name);
		return -EINVAL;
	}

	return rc;
}
