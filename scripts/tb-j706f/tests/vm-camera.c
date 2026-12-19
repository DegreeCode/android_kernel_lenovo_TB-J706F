// SPDX-License-Identifier: GPL-2.0-only
/* Exercise PM8009 votes via the real regulator core. This test has no SPMI bus. */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <soc/qcom/cmd-db.h>
#include <soc/qcom/rpmh.h>

static const struct {
	const char *cmd;
	const char *name;
	unsigned int mv;
} rails[] = {
	{ "smpf2", "smps2", 2900 },
	{ "ldof1", "ldo1", 1100 },
	{ "ldof2", "ldo2", 1200 },
	{ "ldof3", "ldo3", 1200 },
	{ "ldof4", "ldo4", 1200 },
	{ "ldof5", "ldo5", 2800 },
	{ "ldof6", "ldo6", 2800 },
	{ "ldof7", "ldo7", 1800 },
};

static unsigned int votes[ARRAY_SIZE(rails)], enabled;
static int error, inject;

static u32 vm_resource(const char *name)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(rails); i++)
		if (!strcmp(name, rails[i].cmd))
			return 0x100 * (i + 1);
	return 0;
}

static int vm_vote(const struct device *dev, enum rpmh_state state,
		   const struct tcs_cmd *cmd, u32 count)
{
	unsigned int id = cmd->addr / 0x100 - 1, offset = cmd->addr % 0x100;

	if (count != 1 || state != RPMH_ACTIVE_ONLY_STATE || id >= ARRAY_SIZE(rails))
		return error = -EINVAL;
	if (inject > 0 && !--inject)
		return -EIO;
	switch (offset) {
	case 0:
		if (cmd->data != rails[id].mv)
			return error = -ERANGE;
		votes[id] = cmd->data;
		return 0;
	case 8:
		return 0;
	case 4:
		if (cmd->data == 1 && votes[id] == rails[id].mv) {
			enabled |= BIT(id);
			return 0;
		}
		if (!cmd->data) {
			enabled &= ~BIT(id);
			return 0;
		}
		break;
	}
	return error = -EINVAL;
}

/* Use a private copy behind this guest's mock resources and compatible only. */
#define cmd_db_read_addr vm_resource
#define rpmh_write vm_vote
#define rpmh_write_async vm_vote
#define of_machine_is_compatible(name) (!strcmp(name, "lenovo,tb-j706f"))
#undef module_platform_driver
#define module_platform_driver(drv)
#undef pr_fmt
#include "qcom-rpmh-regulator.c"
#undef of_machine_is_compatible
#undef rpmh_write_async
#undef rpmh_write
#undef cmd_db_read_addr

static const struct of_device_id mock_match[] = {
	{ .compatible = "linux,j706f-test-regulators", .data = pm8009_vreg_data },
	{}
};

static int exercise_rail(struct device *dev, unsigned int i)
{
	struct regulator *s;
	int ret, uv = rails[i].mv * 1000;

	s = regulator_get_optional(dev, rails[i].name);
	if (IS_ERR(s))
		return PTR_ERR(s);
	ret = -ERANGE;
	if (regulator_get_voltage(s) != uv ||
	    !regulator_set_voltage(s, uv - 1000, uv - 1000) ||
	    !regulator_set_voltage(s, uv + 1000, uv + 1000))
		goto out;
	ret = regulator_set_voltage(s, uv, uv);
	if (ret)
		goto out;
	/* A failed first vote must leave the rail off and permit a retry. */
	inject = 1;
	ret = regulator_enable(s);
	if (!ret) {
		regulator_disable(s);
		ret = -EINVAL;
		goto out;
	}
	if (enabled || votes[i] || inject)
		goto out;
	ret = regulator_enable(s);
	if (ret)
		goto out;
	if (enabled != BIT(i) || votes[i] != rails[i].mv || regulator_is_enabled(s) != 1)
		ret = -ERANGE;
	if (regulator_disable(s) || enabled || regulator_is_enabled(s))
		ret = -EIO;
out:
	regulator_put(s);
	return ret ?: error;
}

#undef pr_fmt
#define pr_fmt(fmt) "mock-camera: " fmt
#include <linux/i2c.h>
#include <linux/pm_runtime.h>
#include <media/v4l2-async.h>
#include <media/v4l2-device.h>
#include <media/v4l2-subdev.h>

#undef module_i2c_driver
#define module_i2c_driver(drv)
#include "tb-j706f-camera.c"

/* Validate every I2C transaction against the private factory profile in guest RAM. */
static const struct {
	unsigned int address;
	unsigned int mask;
	u16 chip;
	u16 first;
	unsigned int width, height, lanes;
	unsigned int entries;
	u32 link;
} expect[] = {
	{ 0x36, 0xa3, 0x0d42, 0x300b, 4208, 3120, 4, 167, 560000000 },
	{ 0x3f, 0xc8, 0x5035, 0x00f0, 2592, 1944, 2, 253, 526000000 },
	{ 0x10, 0xc4, 0x487b, 0x0000, 3264, 2448, 4, 95, 366000000 },
	{ 0x2d, 0xb0, 0x487b, 0x0000, 3264, 2448, 4, 95, 366000000 },
};
static const struct firmware *profile;
static unsigned int slot, transfers, registers, starts, stops;
static bool wrong_id;
static unsigned int short_at;
static struct v4l2_device bridge;
static struct media_device media;
static struct v4l2_async_notifier notify_sensor;

static int simulate_xfer(struct i2c_adapter *bus, struct i2c_msg *msg, int count)
{
	unsigned int ab = slot == 1 ? 1 : 2;
	u16 reg;
	u8 value;

	if (slot >= ARRAY_SIZE(expect) || !profile ||
	    msg[0].addr != expect[slot].address || enabled != expect[slot].mask ||
	    msg[0].flags & I2C_M_RD || msg[0].len < ab)
		return error = -EPERM;
	reg = ab == 2 ? get_unaligned_be16(msg[0].buf) : msg[0].buf[0];
	transfers++;
	if (short_at == transfers)
		return count - 1;
	if (count == 2 && transfers <= 2 && reg == expect[slot].first + transfers - 1 &&
	    msg[0].len == ab && msg[1].addr == msg[0].addr && msg[1].len == 1 &&
	    msg[1].flags & I2C_M_RD) {
		u16 chip = expect[slot].chip ^ wrong_id;

		msg[1].buf[0] = transfers == 1 ? chip >> 8 : chip;
		return 2;
	}

	if (count != 1 || msg[0].len != ab + 1 || transfers <= 2)
		return error = -EINVAL;
	if (registers < expect[slot].entries) {
		const u8 *target = profile->data + registers * (ab + 1);

		if (memcmp(msg[0].buf, target, ab + 1))
			return error = -EBADMSG;
		registers++;
		return 1;
	}
	value = msg[0].buf[ab];
	if (slot == 1 && reg == 0xfe && value == 0)
		return 1;
	if (reg != (slot == 1 ? 0x3e : 0x0100))
		return error = -EOPNOTSUPP;
	if (value == (slot == 1 ? 0x91 : 1))
		starts++;
	else if (value == (slot == 1 ? 1 : 0))
		stops++;
	else
		return error = -ERANGE;
	return 1;
}

static u32 simulate_support(struct i2c_adapter *bus)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm algorithm = {
	.xfer = simulate_xfer,
	.functionality = simulate_support,
};

static struct i2c_adapter adapter = {
	.name = "Virtual J706F sensors",
	.algo = &algorithm,
	.owner = THIS_MODULE,
};

static unsigned int attempts;

static void start_trial(void)
{
	transfers = 0;
	registers = 0;
	starts = 0;
	stops = 0;
	short_at = 0;
	inject = 0;
	wrong_id = false;
}

static unsigned int mismatches;

static int check_profiles(const struct j706f_mode *mode)
{
	struct firmware changed = { .size = profile->size };
	u8 *data = kmemdup(profile->data, profile->size, GFP_KERNEL);
	unsigned int i;
	int ret = -EBADMSG;

	if (!data)
		return -ENOMEM;
	changed.data = data;
	if (!j706f_profile_valid(&changed, mode))
		goto out;
	for (i = 0; i < profile->size; i++) {
		data[i] ^= BIT(i % 8);
		if (j706f_profile_valid(&changed, mode))
			goto out;
		data[i] ^= BIT(i % 8);
		mismatches++;
	}
	changed.size--;
	if (j706f_profile_valid(&changed, mode))
		goto out;
	ret = 0;
out:
	kfree(data);
	return ret;
}

static int inject_errors(struct v4l2_subdev *sd)
{
	unsigned int gates = slot == 1 ? 2 : 1;
	unsigned int total = 2 + expect[slot].entries + gates;
	int ret;

	for (unsigned int i = 0; i <= total; i++) {
		start_trial();
		short_at = i;
		wrong_id = !i;
		ret = v4l2_subdev_enable_streams(sd, 0, BIT_ULL(0));
		if (ret != (i ? -EIO : -ENODEV) || starts || enabled || error ||
		    !pm_runtime_suspended(sd->dev) || v4l2_subdev_is_streaming(sd)) {
			pr_err("Failed sensor transfer %u, ret %d\n", i, ret);
			return -EBADE;
		}
		attempts++;
	}

	for (unsigned int i = 1; i <= hweight32(expect[slot].mask); i++) {
		start_trial();
		inject = i;
		ret = v4l2_subdev_enable_streams(sd, 0, BIT_ULL(0));
		if (ret != -EIO || transfers || enabled || v4l2_subdev_is_streaming(sd)) {
			pr_err("Power failure %u returned %d, retained rails %#x\n",
			       i, ret, enabled);
			return -EBADMSG;
		}
	}
	start_trial();
	ret = v4l2_subdev_enable_streams(sd, 0, BIT_ULL(0));
	if (ret) {
		pr_err("Camera power retry failed %d\n", ret);
		return ret;
	}
	short_at = transfers + gates;
	ret = v4l2_subdev_disable_streams(sd, 0, BIT_ULL(0));
	if (ret || starts != 1 || stops || enabled || !pm_runtime_suspended(sd->dev))
		return -EREMOTEIO;
	return 0;
}

static int run_sensor(struct v4l2_subdev *sd)
{
	const struct j706f_mode *m = to_j706f(sd)->module->mode;
	struct v4l2_subdev_state *state;
	struct v4l2_subdev_format fmt = { .which = V4L2_SUBDEV_FORMAT_ACTIVE };
	struct v4l2_mbus_config bus;
	int ret;

	if (sd->entity.graph_obj.mdev != &media || !pm_runtime_suspended(sd->dev))
		return -ENODEV;
	state = v4l2_subdev_lock_and_get_active_state(sd);
	ret = v4l2_subdev_call(sd, pad, get_fmt, state, &fmt);
	v4l2_subdev_unlock_state(state);
	if (ret || fmt.format.width != expect[slot].width ||
	    fmt.format.height != expect[slot].height)
		return -ERANGE;
	ret = v4l2_subdev_call(sd, pad, get_mbus_config, 0, &bus);
	if (ret || bus.bus.mipi_csi2.num_data_lanes != expect[slot].lanes ||
	    v4l2_get_link_freq(&sd->entity.pads[0], 10, 2 * m->lanes) != expect[slot].link)
		return -EINVAL;
	ret = request_firmware_direct(&profile, m->file, sd->dev);
	if (ret)
		return ret;
	ret = check_profiles(m);
	if (ret)
		goto out;
	ret = inject_errors(sd);
	if (ret)
		goto out;
	start_trial();
	ret = v4l2_subdev_enable_streams(sd, 0, BIT_ULL(0));
	if (ret)
		goto out;
	if (starts != 1 || stops || registers != expect[slot].entries || !enabled ||
	    j706f_suspend(sd->dev) != -EBUSY ||
	    v4l2_subdev_enable_streams(sd, 0, BIT_ULL(0)) != -EALREADY)
		ret = -EPROTO;
	if (v4l2_subdev_disable_streams(sd, 0, BIT_ULL(0)) ||
	    enabled || stops != 1 || !pm_runtime_suspended(sd->dev) || j706f_suspend(sd->dev))
		ret = -EIO;
out:
	release_firmware(profile);
	profile = NULL;
	return ret ?: error;
}

static int run_cameras(struct device *parent)
{
	struct v4l2_async_connection *asc[ARRAY_SIZE(expect)];
	unsigned int i;
	int ret;

	media.dev = parent;
	media_device_init(&media);
	bridge.mdev = &media;
	strscpy(bridge.name, "mock-camera");
	ret = v4l2_device_register(parent, &bridge);
	if (ret)
		goto cleanup_media;
	ret = i2c_add_driver(&j706f_camera_driver);
	if (ret)
		goto cleanup_video;
	adapter.dev.parent = parent;
	device_set_node(&adapter.dev, dev_fwnode(parent));
	ret = i2c_add_adapter(&adapter);
	if (ret)
		goto driver;
	v4l2_async_nf_init(&notify_sensor, &bridge);
	for (i = 0; i < ARRAY_SIZE(expect); i++) {
		asc[i] = v4l2_async_nf_add_i2c(&notify_sensor, adapter.nr,
					       expect[i].address, struct v4l2_async_connection);
		if (IS_ERR(asc[i])) {
			ret = PTR_ERR(asc[i]);
			goto cleanup_notifier;
		}
	}

	ret = v4l2_async_nf_register(&notify_sensor);
	if (ret)
		goto cleanup_notifier;
	if (enabled || transfers || error) {
		ret = -EPERM;
		goto unregister;
	}
	for (slot = 0; slot < ARRAY_SIZE(expect); slot++) {
		ret = asc[slot]->sd ? run_sensor(asc[slot]->sd) : -ENODEV;
		if (ret) {
			pr_err("slot %u failed %d, votes=%#x xfers=%u registers=%u fault=%d\n",
			       slot, ret, enabled, transfers, registers, error);
			break;
		}
	}

	/* Detach an active sensor after its bridge has already gone away. */
	if (!ret) {
		struct v4l2_subdev *sd;

		slot = 0;
		sd = asc[slot]->sd;
		start_trial();
		ret = request_firmware_direct(&profile, to_j706f(sd)->module->mode->file,
					      sd->dev);
		if (!ret)
			ret = v4l2_subdev_call(sd, video, s_stream, 1);
	}
unregister:
	v4l2_async_nf_unregister(&notify_sensor);
cleanup_notifier:
	v4l2_async_nf_cleanup(&notify_sensor);
	i2c_del_adapter(&adapter);
	if (profile) {
		release_firmware(profile);
		profile = NULL;
	}
	if (!ret && (enabled || starts != 1 || stops != 1 || error))
		ret = -EUCLEAN;
driver:
	i2c_del_driver(&j706f_camera_driver);
cleanup_video:
	v4l2_device_unregister(&bridge);
cleanup_media:
	media_device_cleanup(&media);
	if (!ret) {
		pr_info("J706F RAW10 PASS 4 modules, 610 register writes, %u negative tests\n",
			attempts);
		pr_info("J706F CAMPM PASS active detach, 13 power failures, %u changed bytes\n",
			mismatches);
	}
	return ret;
}

static int __init exercise(void)
{
	struct platform_device *client;
	struct device_node *node;
	unsigned int i;
	int ret;

	if (!of_machine_is_compatible("linux,dummy-virt") || !is_module_sig_enforced())
		return -ENODEV;

	node = of_find_node_by_path("/virtual-camera");
	client = of_find_device_by_node(node);
	of_node_put(node);
	if (!client)
		return -ENODEV;
	rpmh_regulator_driver.driver.name = "virtual-pm8009";
	rpmh_regulator_driver.driver.probe_type = PROBE_FORCE_SYNCHRONOUS;
	rpmh_regulator_driver.driver.of_match_table = mock_match;
	ret = platform_driver_register(&rpmh_regulator_driver);
	if (ret)
		goto put;
	for (i = 0; i < ARRAY_SIZE(rails); i++) {
		ret = exercise_rail(&client->dev, i);
		if (ret) {
			pr_err("Virtual camera rail %s failed (%d)\n", rails[i].name, ret);
			break;
		}
	}
	if (!ret)
		ret = run_cameras(&client->dev);
	platform_driver_unregister(&rpmh_regulator_driver);
put:
	put_device(&client->dev);
	if (!ret)
		pr_info("J706F CAMERA PASS 8 PM8009 votes, 16 invalid requests, 8 retries\n");
	return ret;
}
module_init(exercise);

static void __exit done(void)
{
}
module_exit(done);
