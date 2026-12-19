/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_BOB_OWNER_H
#define J706F_BOB_OWNER_H

#include "j706f-bob-policy.h"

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
#endif /* J706F_BOB_OWNER_H */
