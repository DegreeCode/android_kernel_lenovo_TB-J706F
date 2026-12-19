/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_BOB_OWNER_H
#define J706F_BOB_OWNER_H

#include "j706f-bob-policy.h"
#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
#include <soc/qcom/j706f-vote-rails.h>
#endif
#ifdef CONFIG_TB_J706F_TOUCH_INHERIT_RAM
#include <soc/qcom/j706f-inherit.h>
#include <soc/qcom/j706f-vote-cache.h>
#endif

/* The two fixed votes are exact Lenovo requests, never PMIC readback.
 * Do not change the normal PMIC5 selector tables or round either value.
 */
static int j706f_bob_fixed_vote(struct rpmh_vreg *vreg, const struct regulation_constraints *c)
{
	static const struct linear_range bob = REGULATOR_LINEAR_RANGE(3296000, 0, 0, 0);
	static const struct linear_range l11 = REGULATOR_LINEAR_RANGE(2950000, 0, 0, 0);
	const struct linear_range *range;

	if (!strcmp(vreg->rdesc.name, "bob") && vreg->hw_data == &pmic5_bob)
		range = &bob;
	else if (!strcmp(vreg->rdesc.name, "ldo11") && vreg->hw_data == &pmic5_pldo)
		range = &l11;
	else
		return 0;
	if (c->min_uV != range->min || c->max_uV != range->min ||
	    c->always_on || c->boot_on || c->initial_mode)
		return -EINVAL;
	vreg->rdesc.linear_ranges = range;
	vreg->rdesc.n_linear_ranges = 1;
	vreg->rdesc.n_voltages = 1;
	return 0;
}

enum bob_id { BOB_PARENT, BOB_L7, BOB_L11, BOB_COUNT };

static const struct {
	const char *node, *name, *resource;
	const struct rpmh_vreg_hw_data *hw;
	int uv, selector;
} bob_desc[] = {
	{ "bob", "vreg_bob", "bobc1", &pmic5_bob, 3296000, 0 },
	{ "ldo7", "vreg_l7c", "ldoc7", &pmic5_pldo, 3000000, 187 },
	{ "ldo11", "vreg_l11c", "ldoc11", &pmic5_pldo, 2950000, 0 },
};

/* The parent and each LDO submit their cached selector on first enable.
 * The second cycle reuses all three selectors without another voltage vote.
 */
static const struct {
	u8 id, offset;
	u16 data;
} bob_words[] = {
	{ BOB_PARENT, 0, 3296 }, { BOB_PARENT, 4, 1 },
	{ BOB_L7, 0, 3000 }, { BOB_L7, 8, 4 }, { BOB_L7, 4, 1 },
	{ BOB_L11, 0, 2950 }, { BOB_L11, 8, 4 }, { BOB_L11, 4, 1 },
	{ BOB_L7, 4, 0 }, { BOB_L11, 4, 0 }, { BOB_PARENT, 4, 0 },
	{ BOB_PARENT, 4, 1 }, { BOB_L11, 4, 1 }, { BOB_L7, 4, 1 },
	{ BOB_L11, 4, 0 }, { BOB_L7, 4, 0 }, { BOB_PARENT, 4, 0 },
};

static const struct {
	u8 id, enable, words, l7, l11;
} bob_steps[] = {
	{ BOB_L7, 1, 5, 1, 0 }, { BOB_L11, 1, 8, 1, 1 },
	{ BOB_L7, 0, 9, 0, 1 }, { BOB_L11, 0, 11, 0, 0 },
	{ BOB_L11, 1, 13, 0, 1 }, { BOB_L7, 1, 14, 1, 1 },
	{ BOB_L11, 0, 15, 1, 0 }, { BOB_L7, 0, 17, 0, 0 },
};

struct bob_rail {
	struct device *child;
	struct rpmh_vreg *vreg;
	struct regulator_dev *rdev;
	struct regulator *client;
	u32 addr;
};

static struct {
	struct device *provider;
	struct bob_rail rail[BOB_COUNT];
	struct j706f_bob_status status;
	unsigned int step;
	u32 dummy_users, dummy_handles;
	bool fixture, running, cleanup, failed;
} bob_test;

static struct task_struct *bob_task;
static bool bob_rejected;

static int j706f_owner_capture(struct rpmh_vreg *vreg, const struct tcs_cmd *cmd,
			      bool wait_for_ack)
{
	unsigned int i, n = bob_test.status.commands;
	const typeof(*bob_words) *word;

	if (READ_ONCE(bob_task) != current || !vreg || !cmd || cmd->wait ||
	    vreg->always_wait_for_ack)
		goto reject;
	/* A failed first child can release its parent inside regulator_enable(). */
	if (bob_test.running && (bob_test.step == 0 || bob_test.step == 4) &&
	    vreg == bob_test.rail[BOB_PARENT].vreg &&
	    cmd->addr == bob_test.rail[BOB_PARENT].addr + 4 && !cmd->data && !wait_for_ack) {
		bob_test.failed = true;
		return 0;
	}
	if (bob_test.cleanup || READ_ONCE(bob_rejected)) {
		for (i = 0; i < BOB_COUNT; i++)
			if (vreg == bob_test.rail[i].vreg &&
			    cmd->addr == bob_test.rail[i].addr + 4 &&
			    !cmd->data && !wait_for_ack)
				return 0;
		goto reject;
	}
	if (!bob_test.running || n >= ARRAY_SIZE(bob_words) ||
	    bob_test.step >= ARRAY_SIZE(bob_steps) || n >= bob_steps[bob_test.step].words)
		goto reject;
	word = &bob_words[n];
	if (vreg != bob_test.rail[word->id].vreg ||
	    cmd->addr != bob_test.rail[word->id].addr + word->offset ||
	    cmd->data != word->data || wait_for_ack != !!word->data)
		goto reject;
	bob_test.status.commands++;
	return 0;
reject:
	WRITE_ONCE(bob_rejected, true);
	return -EPERM;
}

static int bob_default_batch(void *ctx, int state, const struct tcs_cmd *cmd,
			     unsigned int n, bool sync)
{
	struct j706f_bob_status *s = &bob_test.status;
	u32 addr = bob_test.rail[BOB_PARENT].addr;
	static const int states[] = { RPMH_SLEEP_STATE, RPMH_WAKE_ONLY_STATE,
				      RPMH_ACTIVE_ONLY_STATE };
	unsigned int index = s->defaults / 2;

	if (ctx != s || index >= ARRAY_SIZE(states) || states[index] != state ||
	    !cmd || n != 2 || sync != (index == 2) || cmd[0].wait || cmd[1].wait ||
	    cmd[0].addr != addr || cmd[0].data != 3296 || cmd[1].addr != addr + 8 ||
	    cmd[1].data != (index ? PMIC5_BOB_MODE_AUTO : PMIC5_BOB_MODE_PASS))
		return -EINVAL;
	s->mv = cmd[0].data;
	if (!index)
		s->sleep = cmd[1].data;
	else if (index == 1)
		s->wake = cmd[1].data;
	else
		s->active = cmd[1].data;
	s->defaults += n;
	return 0;
}

static int bob_vm_register(void)
{
	static struct rpmh_vreg vm[BOB_COUNT];
	struct device *dev = root_device_register("j706f-bob");
	unsigned int i;

	if (IS_ERR(dev))
		return PTR_ERR(dev);
	bob_test.provider = dev;
	for (i = 0; i < BOB_COUNT; i++) {
		struct regulator_init_data init = {
			.constraints = {
				.name = bob_desc[i].name,
				.min_uV = bob_desc[i].uv, .max_uV = bob_desc[i].uv,
				.apply_uV = true, .valid_ops_mask = REGULATOR_CHANGE_STATUS,
			},
		};
		const struct rpmh_vreg_hw_data *hw = bob_desc[i].hw;
		struct rpmh_vreg *v = &vm[i];
		struct regulator_config config = {
			.dev = dev, .init_data = &init, .driver_data = v,
		};
		struct regulator_dev *rdev;
		int ret;

		*v = (struct rpmh_vreg) {
			.dev = dev, .hw_data = hw, .addr = 0x40020 + 16 * i,
			.enabled = -EINVAL, .voltage_selector = -ENOTRECOVERABLE,
			.rdesc = {
				.name = bob_desc[i].node, .type = REGULATOR_VOLTAGE,
				.supply_name = i ? "vreg_bob" : "regulator-dummy",
				.owner = THIS_MODULE, .ops = hw->ops,
				.linear_ranges = hw->voltage_ranges,
				.n_linear_ranges = hw->n_linear_ranges,
				.n_voltages = hw->n_voltages,
			},
		};
		ret = j706f_bob_fixed_vote(v, &init.constraints);
		if (ret)
			return ret;
		rdev = regulator_register(dev, &v->rdesc, &config);
		if (IS_ERR(rdev))
			return PTR_ERR(rdev);
		bob_test.rail[i].rdev = rdev;
	}
	return 0;
}

static int bob_row_pin(void)
{
	struct device_node *np __free(device_node) =
		of_find_node_by_path("/soc@0/rsc@18200000/regulators-1");
	struct device_node *bob __free(device_node) = NULL;
	struct platform_device *pdev;
	unsigned int i;

	if (!np || !of_device_is_available(np) ||
	    !of_device_is_compatible(np, "qcom,pm6150l-rpmh-regulators") ||
	    of_property_present(np, "vdd-bob-supply"))
		return -ENODEV;
	pdev = of_find_device_by_node(np);
	if (!pdev)
		return -ENODEV;
	bob_test.provider = &pdev->dev;
	device_lock(&pdev->dev);
	if (!device_is_bound(&pdev->dev) || pdev->dev.driver != &rpmh_regulator_driver.driver ||
	    of_device_get_match_data(&pdev->dev) != pm6150l_vreg_data)
		return -ENODEV;
	bob = of_parse_phandle(np, "vdd-l7-l11-supply", 0);
	for (i = 0; i < BOB_COUNT; i++) {
		struct device_node *node __free(device_node) =
			of_get_child_by_name(np, bob_desc[i].node);
		struct bob_rail *rail = &bob_test.rail[i];

		if (!node || !of_device_is_available(node) || (!i && node != bob))
			return -ENODEV;
		rail->child = device_find_child(&pdev->dev, node, device_match_of_node);
		if (!rail->child || !rail->child->class ||
		    strcmp(rail->child->class->name, "regulator"))
			return -ENODEV;
		rail->rdev = dev_get_drvdata(rail->child);
		if (!rail->rdev || rdev_get_dev(rail->rdev) != rail->child)
			return -ENODEV;
	}
	return 0;
}

static bool bob_validate(unsigned int i)
{
	struct bob_rail *rail = &bob_test.rail[i];
	struct regulator_dev *rdev = rail->rdev;
	struct rpmh_vreg *v = rdev_get_drvdata(rdev);
	const struct regulation_constraints *c = rdev->constraints;
	unsigned int j;

	if (!v || v->dev != bob_test.provider || v->hw_data != bob_desc[i].hw ||
	    rdev->desc != &v->rdesc || rdev->desc->ops != v->hw_data->ops ||
	    strcmp(v->rdesc.name, bob_desc[i].node) ||
	    strcmp(rdev_get_name(rdev), bob_desc[i].name) ||
	    !c || !c->apply_uV || c->min_uV != bob_desc[i].uv || c->max_uV != bob_desc[i].uv ||
	    c->boot_on || c->always_on || c->valid_ops_mask != REGULATOR_CHANGE_STATUS ||
	    rdev->coupling_desc.n_coupled != 1 || v->always_wait_for_ack ||
	    v->enabled != -EINVAL || v->voltage_selector != bob_desc[i].selector ||
	    v->mode != REGULATOR_MODE_INVALID || v->bypassed ||
	    regulator_desc_list_voltage_linear_range(&v->rdesc, v->voltage_selector) !=
	    bob_desc[i].uv || !v->addr || !IS_ALIGNED(v->addr, 16) ||
	    v->addr >> 16 != CMD_DB_HW_VRM)
		return false;
	if (!bob_test.fixture &&
	    (v->addr != cmd_db_read_addr(bob_desc[i].resource) ||
	     cmd_db_read_slave_id(bob_desc[i].resource) != CMD_DB_HW_VRM))
		return false;
	for (j = 0; j < i; j++)
		if (v->addr == bob_test.rail[j].addr)
			return false;
	rail->vreg = v;
	rail->addr = v->addr;
	return true;
}

static bool bob_check(void)
{
	struct j706f_bob_status *s = &bob_test.status;
	const typeof(*bob_steps) *step = bob_test.step ? &bob_steps[bob_test.step - 1] : NULL;
	unsigned int i;

	s->users = READ_ONCE(bob_test.rail[BOB_PARENT].rdev->use_count);
	s->l7 = READ_ONCE(bob_test.rail[BOB_L7].rdev->use_count);
	s->l11 = READ_ONCE(bob_test.rail[BOB_L11].rdev->use_count);
	if (READ_ONCE(bob_rejected) || s->commands != (step ? step->words : 0) ||
	    s->l7 != (step ? step->l7 : 0) || s->l11 != (step ? step->l11 : 0) ||
	    s->users != s->l7 + s->l11 ||
	    READ_ONCE(dummy_regulator_rdev->use_count) != bob_test.dummy_users + !!s->users ||
	    READ_ONCE(dummy_regulator_rdev->open_count) !=
	    bob_test.dummy_handles + bob_test.fixture)
		return false;
	for (i = 0; i < BOB_COUNT; i++) {
		struct bob_rail *rail = &bob_test.rail[i];
		struct regulator_dev *rdev = rail->rdev;
		struct regulator *parent = rdev->supply;
		unsigned int users = READ_ONCE(rdev->use_count);
		bool started = bob_test.step >= (i == BOB_L11 ? 2 : 1);
		int enable = started ? !!users : -EINVAL;
		int mode = i && started ? REGULATOR_MODE_IDLE : REGULATOR_MODE_INVALID;

		if (!parent || parent->rdev != (i ? bob_test.rail[BOB_PARENT].rdev :
						   dummy_regulator_rdev) ||
		    READ_ONCE(parent->enable_count) != !!users ||
		    READ_ONCE(rdev->open_count) != (i ? !!rail->client : 2) ||
		    READ_ONCE(rail->vreg->enabled) != enable ||
		    READ_ONCE(rail->vreg->voltage_selector) != bob_desc[i].selector ||
		    READ_ONCE(rail->vreg->mode) != mode || rail->vreg->bypassed ||
		    rail->vreg->addr != rail->addr)
			return false;
		if (rail->client &&
		    (READ_ONCE(rail->client->enable_count) != users ||
		     regulator_is_enabled(rail->client) != enable ||
		     regulator_get_voltage(rail->client) != bob_desc[i].uv))
			return false;
	}
	return true;
}

static int bob_release(void)
{
	int i, ret = 0;
	bool pinned = false;

	for (i = BOB_COUNT - 1; i >= 0; i--) {
		struct bob_rail *rail = &bob_test.rail[i];

		if (rail->client) {
			if (READ_ONCE(rail->client->enable_count))
				pinned = true;
			else
				regulator_put(rail->client);
		}
		if (rail->rdev && (READ_ONCE(rail->rdev->use_count) ||
		    (rail->rdev->supply && READ_ONCE(rail->rdev->supply->enable_count))))
			pinned = true;
		if (bob_test.fixture && !pinned && rail->rdev)
			regulator_unregister(rail->rdev);
		if (rail->child)
			put_device(rail->child);
	}
	if (bob_test.provider) {
		if (bob_test.fixture) {
			if (!pinned)
				root_device_unregister(bob_test.provider);
		} else {
			device_unlock(bob_test.provider);
			put_device(bob_test.provider);
		}
	}
	if (pinned || !dummy_regulator_rdev ||
	    READ_ONCE(dummy_regulator_rdev->use_count) != bob_test.dummy_users ||
	    READ_ONCE(dummy_regulator_rdev->open_count) != bob_test.dummy_handles)
		ret = -ESTALE;
	memset(bob_test.rail, 0, sizeof(bob_test.rail));
	bob_test.provider = NULL;
	return ret;
}

int j706f_bob_open(bool fixture)
{
	unsigned int i;
	int ret;

	if (cmpxchg(&bob_task, NULL, current))
		return -EBUSY;
	memset(&bob_test, 0, sizeof(bob_test));
	bob_test.fixture = fixture;
	ret = -ENODEV;
	if (!dummy_regulator_rdev || READ_ONCE(bob_rejected) ||
	    !of_machine_is_compatible(fixture ? "linux,dummy-virt" :
						 "lenovo,tb-j706f-touch-bob"))
		goto fail;
	bob_test.dummy_users = READ_ONCE(dummy_regulator_rdev->use_count);
	bob_test.dummy_handles = READ_ONCE(dummy_regulator_rdev->open_count);
	ret = fixture ? bob_vm_register() : bob_row_pin();
	if (ret)
		goto fail;
	ret = -EINVAL;
	for (i = 0; i < BOB_COUNT; i++)
		if (!bob_validate(i))
			goto fail;
	if (!bob_check())
		goto fail;
	for (i = BOB_L7; i < BOB_COUNT; i++) {
		struct regulator *r = regulator_get_optional(NULL, bob_desc[i].name);

		if (IS_ERR(r)) {
			ret = PTR_ERR(r);
			goto fail;
		}
		bob_test.rail[i].client = r;
		if (regulator_get_drvdata(r) != bob_test.rail[i].vreg || !bob_check())
			goto fail;
	}
	return 0;
fail:
	bob_release();
	WRITE_ONCE(bob_task, NULL);
	return ret;
}

int j706f_bob_defaults(void)
{
	struct j706f_bob_status *s = &bob_test.status;
	int ret;

	if (bob_task != current || s->defaults || bob_test.failed || !bob_check())
		return -EINVAL;
	ret = j706f_bob_capture_defaults(bob_test.rail[BOB_PARENT].addr, bob_default_batch, s);
	if (ret || s->defaults != 6 || !bob_check()) {
		bob_test.failed = true;
		return ret ?: -EIO;
	}
	return 0;
}

static int bob_transition(unsigned int ldo, bool enable)
{
	const typeof(*bob_steps) *step;
	struct regulator *client;
	int ret;

	if (bob_task != current || bob_test.failed || bob_test.status.defaults != 6 ||
	    bob_test.step >= ARRAY_SIZE(bob_steps) || !bob_check())
		return -EINVAL;
	step = &bob_steps[bob_test.step];
	if (ldo != (step->id == BOB_L7 ? 7 : 11) || enable != step->enable)
		return -EINVAL;
	client = bob_test.rail[step->id].client;
	bob_test.running = true;
	ret = enable ? regulator_enable(client) : regulator_disable(client);
	bob_test.running = false;
	if (ret) {
		bob_test.failed = true;
		return ret;
	}
	bob_test.step++;
	if (bob_test.failed || !bob_check()) {
		bob_test.failed = true;
		return -ESTALE;
	}
	return 0;
}

int j706f_bob_enable(unsigned int ldo)
{
	return bob_transition(ldo, true);
}

int j706f_bob_disable(unsigned int ldo)
{
	return bob_transition(ldo, false);
}

int j706f_bob_close(void)
{
	struct j706f_bob_status end;
	unsigned int i;
	int ret, release;

	if (bob_task != current)
		return -EINVAL;
	ret = bob_test.step == ARRAY_SIZE(bob_steps) && !bob_test.failed && bob_check() ?
		0 : -ECANCELED;
	bob_test.cleanup = true;
	for (i = 0; i < 2; i++) {
		unsigned int id = bob_test.step < 4 ? BOB_L11 - i : BOB_L7 + i;
		struct regulator *r = bob_test.rail[id].client;

		if (READ_ONCE(r->enable_count) && regulator_disable(r))
			ret = -EIO;
	}
	end = bob_test.status;
	for (i = 0; i < BOB_COUNT; i++) {
		struct bob_rail *rail = &bob_test.rail[i];

		if (READ_ONCE(rail->rdev->use_count) ||
		    READ_ONCE(rail->rdev->supply->enable_count)) {
			ret = -EBUSY;
			continue;
		}
		rail->vreg->enabled = -EINVAL;
		rail->vreg->voltage_selector = bob_desc[i].selector;
		rail->vreg->mode = REGULATOR_MODE_INVALID;
	}
	bob_test.step = 0;
	bob_test.status.commands = 0;
	if (!bob_check())
		ret = ret ?: -ESTALE;
	end.users = bob_test.status.users;
	end.l7 = bob_test.status.l7;
	end.l11 = bob_test.status.l11;
	release = bob_release();
	ret = ret ?: release;
	end.exact = !ret;
	bob_test.status = end;
	WRITE_ONCE(bob_task, NULL);
	return ret;
}

void j706f_bob_status(struct j706f_bob_status *s)
{
	if (s)
		*s = bob_test.status;
}

#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
/* Only the untouched and fully closed states are meaningful observations. */
static int vote_capture_count(u32 *words)
{
	static const struct j706f_bob_status completed = {
		.commands = 17, .defaults = 6, .exact = 1, .mv = 3296,
		.sleep = PMIC5_BOB_MODE_PASS, .wake = PMIC5_BOB_MODE_AUTO,
		.active = PMIC5_BOB_MODE_AUTO,
	};

	if (READ_ONCE(bob_task) || READ_ONCE(bob_rejected) || bob_test.fixture ||
	    bob_test.running || bob_test.failed || bob_test.step || bob_test.provider ||
	    memchr_inv(bob_test.rail, 0, sizeof(bob_test.rail)))
		return -EBUSY;
	if (!bob_test.cleanup) {
		if (bob_test.dummy_users || bob_test.dummy_handles ||
		    memchr_inv(&bob_test.status, 0, sizeof(bob_test.status)))
			return -ESTALE;
		*words = 0;
	} else {
		if (memcmp(&bob_test.status, &completed, sizeof(completed)) ||
		    READ_ONCE(dummy_regulator_rdev->use_count) != bob_test.dummy_users ||
		    READ_ONCE(dummy_regulator_rdev->open_count) != bob_test.dummy_handles)
			return -ESTALE;
		*words = completed.commands + completed.defaults;
	}
	return 0;
}

/* Inspect the already registered child and its existing SUPPLY handle.
 * A regulator lookup here could resolve a missing parent or propagate votes.
 */
static int vote_rail_idle(struct device *dev, struct bob_rail *rails, unsigned int i,
			  struct j706f_vote_rails *s)
{
	struct regulator_dev *rdev = rails[i].rdev;
	struct rpmh_vreg *v = rdev_get_drvdata(rdev);
	const struct regulation_constraints *c = rdev->constraints;
	const struct regulator_desc *desc = rdev->desc;
	struct regulator *parent = READ_ONCE(rdev->supply);
	const struct linear_range *range;
	unsigned int j;
	int selector;

	if (!v || v->dev != dev || v->hw_data != bob_desc[i].hw ||
	    desc != &v->rdesc || desc->ops != v->hw_data->ops ||
	    v->hw_data->regulator_type != VRM || desc->type != REGULATOR_VOLTAGE ||
	    strcmp(desc->name, bob_desc[i].node) || strcmp(rdev_get_name(rdev), bob_desc[i].name) ||
	    !rdev->supply_name || strcmp(rdev->supply_name, i ? "vdd-l7-l11" : "vdd-bob") ||
	    !c || !c->apply_uV || c->min_uV != bob_desc[i].uv || c->max_uV != bob_desc[i].uv ||
	    c->always_on || c->boot_on || c->initial_mode || c->uV_offset ||
	    c->valid_ops_mask != REGULATOR_CHANGE_STATUS || rdev->coupling_desc.n_coupled != 1 ||
	    rdev->coupling_desc.n_resolved != 1 || rdev->exclusive || rdev->bypass_count ||
	    v->always_wait_for_ack || v->bypassed)
		return -EINVAL;
	if (!parent || parent->dev != rails[i].child || parent->bypass ||
	    parent->rdev != (i ? rails[BOB_PARENT].rdev : dummy_regulator_rdev) ||
	    READ_ONCE(parent->enable_count) || READ_ONCE(parent->deferred_disables) ||
	    READ_ONCE(parent->uA_load) || READ_ONCE(parent->voltage[PM_SUSPEND_ON].min_uV) ||
	    READ_ONCE(parent->voltage[PM_SUSPEND_ON].max_uV) ||
	    READ_ONCE(rdev->open_count) != (i ? 0 : 2))
		return -EBUSY;
	rails[i].addr = cmd_db_read_addr(bob_desc[i].resource);
	if (!rails[i].addr || !IS_ALIGNED(rails[i].addr, 16) ||
	    rails[i].addr >> 16 != CMD_DB_HW_VRM || rails[i].addr != v->addr ||
	    cmd_db_read_slave_id(bob_desc[i].resource) != CMD_DB_HW_VRM)
		return -EINVAL;
	for (j = 0; j < i; j++)
		if (rails[j].addr == rails[i].addr || rails[j].rdev == rdev ||
		    rails[j].rdev->supply == parent)
			return -EINVAL;
	s->topology |= BIT(i);
	if (!i)
		s->parent_unknown = 1;

	selector = READ_ONCE(v->voltage_selector);
	range = desc->linear_ranges;
	if (!range || desc->n_linear_ranges != 1 || selector != bob_desc[i].selector ||
	    desc->n_voltages != (i == BOB_L7 ? 256 : 1) || range->min_sel ||
	    range->max_sel != desc->n_voltages - 1 ||
	    range->min != (i == BOB_L7 ? 1504000 : bob_desc[i].uv) ||
	    range->step != (i == BOB_L7 ? 8000 : 0) ||
	    regulator_desc_list_voltage_linear_range(desc, selector) != bob_desc[i].uv)
		return -ERANGE;
	s->defaults |= BIT(i);
	if (READ_ONCE(v->enabled) != -EINVAL)
		s->enabled_known |= BIT(i);
	if (READ_ONCE(v->mode) != REGULATOR_MODE_INVALID)
		s->mode_known |= BIT(i);
	s->users = READ_ONCE(rdev->use_count);
	return s->users || s->enabled_known || s->mode_known ? -EBUSY : 0;
}

# ifdef CONFIG_TB_J706F_TOUCH_INHERIT_RAM
static int inherit_hold(struct device *dev, struct bob_rail *rails,
			struct j706f_inherit_status *status);

static int vote_rails_visit(struct j706f_vote_rails *s, struct j706f_inherit_status *status)
# else
int j706f_vote_rails_observe(struct j706f_vote_rails *s)
# endif
{
	struct device_node *np __free(device_node) = NULL;
	struct device_node *bob __free(device_node) = NULL;
	struct j706f_vote_rails sample = {};
	struct bob_rail rails[BOB_COUNT] = {};
	struct platform_device *pdev;
	u32 enabled, known, target, before;
	const char *id;
	unsigned int i;
	int ret;

	if (!s)
		return -EINVAL;
	*s = (struct j706f_vote_rails){};
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-votes") ||
	    !of_machine_is_compatible("lenovo,tb-j706f-touch-rpmh") ||
	    !of_machine_is_compatible("lenovo,tb-j706f-touch-bob") ||
	    !dummy_regulator_rdev || cmd_db_ready())
		return -ENODEV;
	ret = vote_capture_count(&before);
	if (ret)
		return ret;
	np = of_find_node_by_path("/soc@0/rsc@18200000/regulators-1");
	if (!np || !of_device_is_available(np) ||
	    !of_device_is_compatible(np, "qcom,pm6150l-rpmh-regulators") ||
	    of_property_read_string(np, "qcom,pmic-id", &id) || strcmp(id, "c") ||
	    of_property_present(np, "vdd-bob-supply") ||
	    of_property_count_u32_elems(np, "vdd-l7-l11-supply") != 1)
		return -ENODEV;
	bob = of_parse_phandle(np, "vdd-l7-l11-supply", 0);
	pdev = of_find_device_by_node(np);
	if (!pdev)
		return -ENODEV;
	device_lock(&pdev->dev);
	ret = -ENODEV;
	if (pdev->dev.of_node != np || !device_is_bound(&pdev->dev) ||
	    pdev->dev.driver != &rpmh_regulator_driver.driver ||
	    of_device_get_match_data(&pdev->dev) != pm6150l_vreg_data ||
	    j706f_l7c_observe(&enabled, &known, &target) || enabled || !known || !target)
		goto out;
	for (i = 0; i < BOB_COUNT; i++) {
		struct device_node *node __free(device_node) =
			of_get_child_by_name(np, bob_desc[i].node);
		struct device *child;

		ret = -ENODEV;
		if (!node || !of_device_is_available(node) || (!i && node != bob))
			goto out;
		child = device_find_child(&pdev->dev, node, device_match_of_node);
		rails[i].child = child;
		if (!child || child->class != &regulator_class || child->parent != &pdev->dev)
			goto out;
		rails[i].rdev = dev_get_drvdata(child);
		if (!rails[i].rdev || rdev_get_dev(rails[i].rdev) != child)
			goto out;
		ret = vote_rail_idle(&pdev->dev, rails, i, &sample);
		if (ret)
			goto out;
	}
	ret = vote_capture_count(&sample.captured);
	if (!ret && sample.captured != before)
		ret = -ESTALE;
# ifdef CONFIG_TB_J706F_TOUCH_INHERIT_RAM
	if (!ret && status)
		ret = inherit_hold(&pdev->dev, rails, status);
# endif
	if (!ret)
		*s = sample;
out:
	for (i = 0; i < BOB_COUNT; i++)
		put_device(rails[i].child);
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}
#endif

#ifdef CONFIG_TB_J706F_TOUCH_INHERIT_RAM
int j706f_vote_rails_observe(struct j706f_vote_rails *s)
{
	return vote_rails_visit(s, NULL);
}

/* Revalidate the entire supply chain, including the siblings not touched
 * by the last reference operation. Keep the original discovery pins until
 * after the final check so all dereferences remain valid during unwind.
 */
static int inherit_idle(struct device *dev, const struct bob_rail *rails,
			struct j706f_inherit_status *status)
{
	struct j706f_vote_rails sample = {};
	struct bob_rail live[BOB_COUNT];
	unsigned int i;
	int ret;

	memcpy(live, rails, sizeof(live));
	for (i = 0; i < BOB_COUNT; i++) {
		struct device *child = rails[i].child;

		if (child->class != &regulator_class || child->parent != dev ||
		    dev_get_drvdata(child) != rails[i].rdev ||
		    rdev_get_dev(rails[i].rdev) != child ||
		    rdev_get_drvdata(rails[i].rdev) != rails[i].vreg ||
		    READ_ONCE(rails[i].rdev->supply) != rails[i].client)
			return -ESTALE;
		ret = vote_rail_idle(dev, live, i, &sample);
		if (ret)
			return ret;
		if (live[i].addr != rails[i].addr)
			return -ESTALE;
	}
	ret = vote_capture_count(&sample.captured);
	if (ret)
		return ret;
	if (sample.topology != 7 || sample.defaults != 7 || sample.users ||
	    sample.enabled_known || sample.mode_known || sample.parent_unknown != 1 ||
	    sample.captured != 23)
		return -ESTALE;
	status->users = sample.users;
	return 0;
}

static int inherit_hold(struct device *dev, struct bob_rail *rails,
			struct j706f_inherit_status *status)
{
	struct device *pins[BOB_COUNT] = {};
	int i, ret, check;

	for (i = 0; i < BOB_COUNT; i++) {
		rails[i].vreg = rdev_get_drvdata(rails[i].rdev);
		rails[i].client = READ_ONCE(rails[i].rdev->supply);
	}
	ret = inherit_idle(dev, rails, status);
	if (ret)
		return ret;
	for (i = 0; i < BOB_COUNT; i++) {
		pins[i] = get_device(rails[i].child);
		if (!pins[i]) {
			ret = -ENODEV;
			break;
		}
		status->held |= BIT(i);
		ret = inherit_idle(dev, rails, status);
		if (ret)
			break;
	}
	for (i = BOB_COUNT - 1; i >= 0; i--) {
		if (!pins[i])
			continue;
		put_device(pins[i]);
		status->released |= BIT(i);
		check = inherit_idle(dev, rails, status);
		ret = ret ?: check;
	}
	if (ret)
		return ret;
	if (status->held != 7 || status->released != status->held)
		return -ESTALE;
	status->unchanged = status->released;
	return 0;
}

/* Check the existing XO-only software cache outside the regulator provider
 * lock. The capture-only regulator driver has no RPMh submission path.
 */
static int inherit_cache(void)
{
	struct j706f_vote_cache cache;
	int ret = j706f_vote_cache_observe(&cache);

	if (ret)
		return ret;
	if (cache.resources != 7 || cache.sleep || cache.wake || cache.active || cache.readback)
		return -ESTALE;
	return 0;
}

int j706f_inherit_refs(struct j706f_inherit_status *s)
{
	static const char * const roots[] = {
		"lenovo,tb-j706f-touch-inherit", "lenovo,tb-j706f-touch-votes",
		"lenovo,tb-j706f-touch-rpmh", "lenovo,tb-j706f-touch-bob",
	};
	struct j706f_inherit_status status = {};
	struct j706f_vote_rails sample;
	unsigned int i;
	u32 captured;
	int ret;

	if (!s)
		return -EINVAL;
	*s = (struct j706f_inherit_status){};
	if (!of_root || of_property_count_strings(of_root, "compatible") != ARRAY_SIZE(roots) ||
	    !dummy_regulator_rdev)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(roots); i++)
		if (of_property_match_string(of_root, "compatible", roots[i]) != i)
			return -ENODEV;
	ret = vote_capture_count(&captured);
	if (ret || captured != 23)
		return ret ?: -ESTALE;
	ret = inherit_cache();
	if (ret)
		return ret;
	ret = vote_rails_visit(&sample, &status);
	if (ret)
		return ret;
	ret = inherit_cache();
	if (ret)
		return ret;
	ret = vote_capture_count(&captured);
	if (ret || captured != 23 || sample.captured != captured)
		return ret ?: -ESTALE;
	*s = status;
	return 0;
}
#endif /* CONFIG_TB_J706F_TOUCH_INHERIT_RAM */
#endif /* J706F_BOB_OWNER_H */
