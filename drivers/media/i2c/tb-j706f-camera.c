// SPDX-License-Identifier: GPL-2.0-only
/* Factory 24 MHz RAW10 camera modules on the Lenovo TB-J706F. */
#include <crypto/sha2.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define PROFILE_PATH "qcom/sm7150/lenovo/tb-j706f/camera/"
#define XCLK_RATE 24000000

enum j706f_line {
	AVDD,
	DVDD,
	DOVDD,
	AFVDD,
	MCLK,
	RESET,
};

struct j706f_step {
	enum j706f_line line;
	u8 delay_ms;
};

struct j706f_sequence {
	const struct j706f_step *up;
	const struct j706f_step *down;
	unsigned int nup, ndown;
};

struct j706f_mode {
	const char *file;
	const u8 hash[SHA256_DIGEST_SIZE];
	u16 size;
	u16 entries;
	u16 id_reg;
	u16 id;
	u8 address_bytes;
	u8 lanes;
	u16 width, height;
	u32 code;
	struct v4l2_fract interval;
	s64 link;
	u32 pixels;
};

struct j706f_module {
	const struct j706f_mode *mode;
	struct j706f_sequence seq;
	u8 address;
	unsigned int digital_uv;
};

struct j706f_sensor {
	struct v4l2_subdev sd;
	struct v4l2_ctrl_handler ctrls;
	struct media_pad pad;
	const struct j706f_module *module;
	struct regulator *supplies[MCLK];
	struct gpio_desc *reset;
	struct clk *xclk;
	unsigned long active;
	bool streaming;
};

/*
 * Each sequence starts and ends in reset. A second RESET on the way
 * up releases the pin. The CSI switch is owned by the video mux.
 */
static const struct j706f_step ofilm_up[] = {
	{ RESET, 2 }, { AVDD }, { DVDD }, { DOVDD }, { MCLK, 10 }, { AFVDD }, { RESET, 2 },
};
static const struct j706f_step ofilm_down[] = {
	{ MCLK }, { RESET, 2 }, { AFVDD }, { DOVDD }, { DVDD }, { AVDD },
};
static const struct j706f_step galaxy_up[] = {
	{ RESET, 1 }, { DOVDD, 5 }, { DVDD, 5 }, { AVDD, 5 }, { MCLK, 5 }, { RESET, 1 },
};
static const struct j706f_step galaxy_down[] = {
	{ RESET, 1 }, { MCLK, 5 }, { AVDD, 5 }, { DVDD, 5 }, { DOVDD, 5 },
};
static const struct j706f_step samsung_up[] = {
	{ RESET, 1 }, { AVDD }, { DVDD }, { DOVDD }, { RESET, 1 }, { MCLK, 1 },
};
static const struct j706f_step samsung_down[] = {
	{ MCLK, 5 }, { RESET, 1 }, { DOVDD, 1 }, { DVDD, 1 }, { AVDD, 1 },
};

#define J706F_SEQUENCE(name) { .up = name##_up, .down = name##_down, \
			       .nup = ARRAY_SIZE(name##_up), .ndown = ARRAY_SIZE(name##_down) }

/*
 * A profile is an exact sequence of (big endian address, byte value)
 * tuples. Only the initial block and the first, full-size mode are used.
 * No module EEPROM, flash or actuator transactions are part of a profile.
 */
static const struct j706f_mode ov13b10 = {
	.file = PROFILE_PATH "ov13b10.bin",
	.hash = {
		0xbe, 0x1b, 0xa9, 0xd2, 0x86, 0x5f, 0x42, 0x7f,
		0x55, 0x0f, 0xb5, 0xd5, 0x89, 0x5e, 0xe0, 0x4d,
		0xa4, 0xe9, 0x0d, 0x88, 0x38, 0x2e, 0x6f, 0xbf,
		0x3b, 0x16, 0xa9, 0x89, 0xd3, 0x48, 0xbe, 0x7f,
	},
	.size = 747,
	.entries = 167,
	.id_reg = 0x300b,
	.id = 0x0d42,
	.address_bytes = 2,
	.lanes = 4,
	.width = 4208,
	.height = 3120,
	.code = MEDIA_BUS_FMT_SBGGR10_1X10,
	.interval = { 1, 30 },
	.link = 560000000,
	.pixels = 448000000,
};

static const struct j706f_mode gc5035 = {
	.file = PROFILE_PATH "gc5035.bin",
	.hash = {
		0xad, 0xb8, 0x28, 0xa2, 0xd1, 0x72, 0x2a, 0xc8,
		0xa6, 0x6a, 0xd0, 0x44, 0xbf, 0xeb, 0xe8, 0xde,
		0x34, 0x6f, 0xfa, 0x9a, 0xd9, 0x53, 0x0e, 0xcc,
		0xa3, 0xaa, 0xc5, 0x91, 0xc9, 0x9e, 0x45, 0xad,
	},
	.size = 886,
	.entries = 253,
	.id_reg = 0x00f0,
	.id = 0x5035,
	.address_bytes = 1,
	.lanes = 2,
	.width = 2592,
	.height = 1944,
	.code = MEDIA_BUS_FMT_SRGGB10_1X10,
	.interval = { 1, 30 },
	.link = 526000000,
	.pixels = 210400000,
};

static const struct j706f_mode s5k4h7 = {
	.file = PROFILE_PATH "s5k4h7.bin",
	.hash = {
		0x13, 0x49, 0x30, 0x87, 0xe0, 0x58, 0xec, 0x95,
		0xc1, 0x29, 0xf2, 0x72, 0xaa, 0xde, 0xa6, 0x59,
		0x3e, 0x76, 0xaf, 0xc8, 0xca, 0xb4, 0xdb, 0xad,
		0xe8, 0xb4, 0x54, 0x58, 0xa5, 0x81, 0x74, 0xf5,
	},
	.size = 285,
	.entries = 95,
	.id_reg = 0x0000,
	.id = 0x487b,
	.address_bytes = 2,
	.lanes = 4,
	.width = 3264,
	.height = 2448,
	.code = MEDIA_BUS_FMT_SGBRG10_1X10,
	.interval = { 100, 3003 },
	.link = 366000000,
	.pixels = 292800000,
};

static const struct j706f_module ofilm_rear = {
	.mode = &ov13b10,
	.seq = J706F_SEQUENCE(ofilm),
	.address = 0x36,
	.digital_uv = 1100000,
};

static const struct j706f_module kingcome_rear = {
	.mode = &gc5035,
	.seq = J706F_SEQUENCE(galaxy),
	.address = 0x3f,
	.digital_uv = 1200000,
};

static const struct j706f_module lce_front = {
	.mode = &s5k4h7,
	.seq = J706F_SEQUENCE(samsung),
	.address = 0x10,
	.digital_uv = 1200000,
};

static const struct j706f_module kingcome_front = {
	.mode = &s5k4h7,
	.seq = J706F_SEQUENCE(samsung),
	.address = 0x2d,
	.digital_uv = 1200000,
};

static struct j706f_sensor *to_j706f(struct v4l2_subdev *sd)
{
	return container_of(sd, struct j706f_sensor, sd);
}

static int j706f_power_off(struct device *dev)
{
	struct j706f_sensor *sensor = to_j706f(dev_get_drvdata(dev));
	const struct j706f_sequence *seq = &sensor->module->seq;
	unsigned int i;
	int err = 0;

	for (i = 0; i < seq->ndown; i++) {
		enum j706f_line line = seq->down[i].line;
		int ret = 0;

		if (line == RESET) {
			ret = gpiod_set_value_cansleep(sensor->reset, 1);
			if (ret)
				ret = gpiod_set_value_cansleep(sensor->reset, 1);
		} else if (!(sensor->active & BIT(line))) {
			continue;
		} else if (line == MCLK) {
			clk_disable_unprepare(sensor->xclk);
		} else {
			ret = regulator_disable(sensor->supplies[line]);
			if (ret)
				ret = regulator_disable(sensor->supplies[line]);
		}
		if (ret)
			err = err ?: ret;
		else
			sensor->active &= ~BIT(line);
		if (seq->down[i].delay_ms)
			fsleep(seq->down[i].delay_ms * 1000);
	}
	if (err)
		dev_err(dev, "Camera power down incomplete (%d)\n", err);
	return err;
}

static int j706f_power_on(struct device *dev)
{
	struct j706f_sensor *sensor = to_j706f(dev_get_drvdata(dev));
	const struct j706f_sequence *seq = &sensor->module->seq;
	unsigned int i;
	int ret;

	if (sensor->active)
		return -EIO;

	for (i = 0; i < seq->nup; i++) {
		enum j706f_line line = seq->up[i].line;

		if (line == RESET)
			ret = gpiod_set_value_cansleep(sensor->reset, !i);
		else if (line == MCLK)
			ret = clk_prepare_enable(sensor->xclk);
		else
			ret = regulator_enable(sensor->supplies[line]);
		if (ret) {
			j706f_power_off(dev);
			return ret;
		}
		sensor->active |= BIT(line);
		if (seq->up[i].delay_ms)
			fsleep(seq->up[i].delay_ms * 1000);
	}

	return 0;
}

static int j706f_read_byte(struct i2c_client *client, unsigned int ab, u16 reg, u8 *val)
{
	u8 buf[2] = { reg >> 8, reg };
	struct i2c_msg msg[] = {
		{ .addr = client->addr, .len = ab, .buf = &buf[2 - ab] },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = 1, .buf = val },
	};
	int ret = i2c_transfer(client->adapter, msg, ARRAY_SIZE(msg));

	return ret == ARRAY_SIZE(msg) ? 0 : ret < 0 ? ret : -EIO;
}

static int j706f_identify(struct i2c_client *client, const struct j706f_mode *m)
{
	u8 id[2];
	int ret;

	ret = j706f_read_byte(client, m->address_bytes, m->id_reg, id);
	if (ret)
		return ret;
	ret = j706f_read_byte(client, m->address_bytes, m->id_reg + 1, &id[1]);
	if (ret)
		return ret;

	/* Match the physical chip, not vendor-specific module labels. */
	return get_unaligned_be16(id) == m->id ? 0 : -ENODEV;
}

static int j706f_write(struct i2c_client *client, const u8 *data, int len)
{
	int ret = i2c_master_send(client, data, len);

	return ret == len ? 0 : ret < 0 ? ret : -EIO;
}

static int j706f_gate(struct i2c_client *client, const struct j706f_mode *m, bool on)
{
	u8 page[] = { 0xfe, 0 };
	u8 gc_gate[] = { 0x3e, on ? 0x91 : 1 };
	u8 gate[] = { 0x01, 0x00, on };
	int ret;

	if (m != &gc5035)
		return j706f_write(client, gate, sizeof(gate));

	ret = j706f_write(client, page, sizeof(page));
	if (ret)
		return ret;
	return j706f_write(client, gc_gate, sizeof(gc_gate));
}

static bool j706f_profile_valid(const struct firmware *fw, const struct j706f_mode *m)
{
	u8 digest[SHA256_DIGEST_SIZE];

	if (fw->size != m->size || m->entries * (m->address_bytes + 1) > fw->size)
		return false;
	sha256(fw->data, fw->size, digest);
	return !memcmp(digest, m->hash, sizeof(digest));
}

static int j706f_enable(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			u32 pad, u64 streams)
{
	const struct j706f_mode *m = to_j706f(sd)->module->mode;
	struct i2c_client *client = v4l2_get_subdevdata(sd);
	struct device *dev = &client->dev;
	const struct firmware *fw;
	unsigned int i, stride = m->address_bytes + 1;
	int ret;

	if (pad || streams != BIT_ULL(0))
		return -EINVAL;

	/* Never power up with a missing, stale or malformed profile. */
	ret = request_firmware_direct(&fw, m->file, dev);
	if (ret)
		return ret;
	if (!j706f_profile_valid(fw, m)) {
		ret = -EBADMSG;
		goto release;
	}

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		goto release;
	ret = j706f_identify(client, m);
	if (ret)
		goto power_off;
	for (i = 0; i < m->entries; i++) {
		ret = j706f_write(client, fw->data + i * stride, stride);
		if (ret)
			goto power_off;
	}

	ret = j706f_gate(client, m, true);
	if (!ret) {
		to_j706f(sd)->streaming = true;
		goto release;
	}
	j706f_gate(client, m, false);

power_off:
	pm_runtime_put_sync_suspend(dev);
release:
	release_firmware(fw);
	return ret;
}

static int j706f_disable(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			 u32 pad, u64 streams)
{
	const struct j706f_mode *m = to_j706f(sd)->module->mode;
	struct i2c_client *client = v4l2_get_subdevdata(sd);
	int ret;

	if (pad || streams != BIT_ULL(0))
		return -EINVAL;
	if (!to_j706f(sd)->streaming)
		return -EIO;
	ret = j706f_gate(client, m, false);
	if (ret)
		dev_warn(&client->dev, "Stop failed (%d), forcing power off\n", ret);

	to_j706f(sd)->streaming = false;
	ret = pm_runtime_put_sync_suspend(&client->dev);
	return ret < 0 ? ret : 0;
}

static int j706f_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		      struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->pad || code->index)
		return -EINVAL;
	code->code = to_j706f(sd)->module->mode->code;
	return 0;
}

static int j706f_size(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		      struct v4l2_subdev_frame_size_enum *fse)
{
	const struct j706f_mode *m = to_j706f(sd)->module->mode;

	if (fse->pad || fse->index || fse->code != m->code)
		return -EINVAL;
	fse->min_width = m->width;
	fse->max_width = m->width;
	fse->min_height = m->height;
	fse->max_height = m->height;
	return 0;
}

static int j706f_interval(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			   struct v4l2_subdev_frame_interval_enum *fie)
{
	const struct j706f_mode *m = to_j706f(sd)->module->mode;

	if (fie->pad || fie->index || fie->code != m->code ||
	    fie->width != m->width || fie->height != m->height)
		return -EINVAL;
	fie->interval = m->interval;
	return 0;
}

static int j706f_format(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			struct v4l2_subdev_format *fmt)
{
	const struct j706f_mode *m = to_j706f(sd)->module->mode;

	if (fmt->pad)
		return -EINVAL;
	fmt->format = (struct v4l2_mbus_framefmt) {
		.width = m->width,
		.height = m->height,
		.code = m->code,
		.field = V4L2_FIELD_NONE,
		.colorspace = V4L2_COLORSPACE_RAW,
		.quantization = V4L2_QUANTIZATION_FULL_RANGE,
		.xfer_func = V4L2_XFER_FUNC_NONE,
	};
	*v4l2_subdev_state_get_format(state, 0) = fmt->format;
	*v4l2_subdev_state_get_interval(state, 0) = m->interval;
	return 0;
}

static int j706f_init_state(struct v4l2_subdev *sd, struct v4l2_subdev_state *state)
{
	struct v4l2_subdev_format fmt = {};

	return j706f_format(sd, state, &fmt);
}

static int j706f_bus(struct v4l2_subdev *sd, unsigned int pad, struct v4l2_mbus_config *bus)
{
	const struct j706f_mode *m = to_j706f(sd)->module->mode;
	unsigned int i;

	if (pad)
		return -EINVAL;
	*bus = (struct v4l2_mbus_config) {
		.type = V4L2_MBUS_CSI2_DPHY,
		.bus.mipi_csi2.num_data_lanes = m->lanes,
	};
	for (i = 0; i < m->lanes; i++)
		bus->bus.mipi_csi2.data_lanes[i] = i + 1;
	return 0;
}

static const struct v4l2_subdev_video_ops j706f_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops j706f_pad_ops = {
	.enum_mbus_code = j706f_code,
	.enum_frame_size = j706f_size,
	.enum_frame_interval = j706f_interval,
	.get_frame_interval = v4l2_subdev_get_frame_interval,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = j706f_format,
	.get_mbus_config = j706f_bus,
	.enable_streams = j706f_enable,
	.disable_streams = j706f_disable,
};

static const struct v4l2_subdev_ops j706f_ops = {
	.video = &j706f_video_ops,
	.pad = &j706f_pad_ops,
};

static const struct v4l2_subdev_internal_ops j706f_internal_ops = {
	.init_state = j706f_init_state,
};

static const struct media_entity_operations j706f_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static int j706f_check_endpoint(struct device *dev, const struct j706f_mode *m)
{
	struct v4l2_fwnode_endpoint bus = { .bus_type = V4L2_MBUS_CSI2_DPHY };
	struct v4l2_mbus_config_mipi_csi2 *csi = &bus.bus.mipi_csi2;
	struct fwnode_handle *ep;
	unsigned int i;
	int ret;

	ep = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!ep)
		return -EINVAL;
	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus);
	fwnode_handle_put(ep);
	if (ret)
		return ret;
	ret = -EINVAL;
	if (bus.nr_of_link_frequencies != 1 || bus.link_frequencies[0] != m->link ||
	    csi->num_data_lanes != m->lanes || csi->clock_lane || csi->lane_polarities[0] ||
	    csi->flags & V4L2_MBUS_CSI2_NONCONTINUOUS_CLOCK)
		goto out;
	for (i = 0; i < m->lanes; i++)
		if (csi->data_lanes[i] != i + 1 || csi->lane_polarities[i + 1])
			goto out;
	ret = 0;
out:
	v4l2_fwnode_endpoint_free(&bus);
	return ret;
}

static int j706f_resources(struct device *dev, struct j706f_sensor *sensor)
{
	static const char * const names[] = { "avdd", "dvdd", "dovdd", "afvdd" };
	static const int load[] = { 80000, 105000, 0, 100000 };
	const struct j706f_module *mod = sensor->module;
	const int uv[] = { 2800000, mod->digital_uv, 1800000, 2900000 };
	unsigned int i, count = mod->mode == &ov13b10 ? 4 : 3;
	int ret;

	sensor->xclk = devm_v4l2_sensor_clk_get(dev, NULL);
	if (IS_ERR(sensor->xclk))
		return PTR_ERR(sensor->xclk);
	if (clk_get_rate(sensor->xclk) != XCLK_RATE)
		return -EINVAL;
	for (i = 0; i < count; i++) {
		struct regulator *supply;

		/* Do not accept a dummy supply for an unconnected rail. */
		supply = devm_regulator_get_optional(dev, names[i]);
		if (IS_ERR(supply))
			return PTR_ERR(supply);
		sensor->supplies[i] = supply;
		ret = regulator_get_voltage(supply);
		if (ret < 0)
			return ret;
		if (ret != uv[i])
			return -ERANGE;
		ret = regulator_set_load(supply, load[i]);
		if (ret)
			return ret;
	}

	sensor->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	return PTR_ERR_OR_ZERO(sensor->reset);
}

static int j706f_controls(struct j706f_sensor *sensor)
{
	const struct j706f_mode *m = sensor->module->mode;
	struct v4l2_ctrl_handler *hdl = &sensor->ctrls;
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl *ctrl;
	int ret;

	ret = v4l2_fwnode_device_parse(sensor->sd.dev, &props);
	if (ret)
		return ret;
	ret = v4l2_ctrl_handler_init(hdl, 4);
	if (ret)
		return ret;
	sensor->sd.ctrl_handler = hdl;
	ctrl = v4l2_ctrl_new_int_menu(hdl, NULL, V4L2_CID_LINK_FREQ, 0, 0, &m->link);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	ctrl = v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_PIXEL_RATE,
				 m->pixels, m->pixels, 1, m->pixels);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	ret = v4l2_ctrl_new_fwnode_properties(hdl, NULL, &props);
	return ret ?: hdl->error;
}

static int j706f_probe(struct i2c_client *client)
{
	const struct j706f_module *mod = device_get_match_data(&client->dev);
	struct device *dev = &client->dev;
	struct j706f_sensor *sensor;
	struct v4l2_subdev *sd;
	int ret;

	if (!mod || client->addr != mod->address || client->flags & I2C_CLIENT_TEN)
		return -ENODEV;
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	ret = j706f_check_endpoint(dev, mod->mode);
	if (ret)
		return dev_err_probe(dev, ret, "Invalid camera endpoint\n");
	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;
	sensor->module = mod;
	ret = j706f_resources(dev, sensor);
	if (ret)
		return dev_err_probe(dev, ret, "Invalid camera power resources\n");

	sd = &sensor->sd;
	v4l2_i2c_subdev_init(sd, client, &j706f_ops);
	sd->internal_ops = &j706f_internal_ops;
	sd->entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sd->entity.ops = &j706f_entity_ops;
	sd->flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = j706f_controls(sensor);
	if (ret)
		goto free_controls;
	ret = media_entity_pads_init(&sd->entity, 1, &sensor->pad);
	if (ret)
		goto free_controls;
	sd->state_lock = sensor->ctrls.lock;
	ret = v4l2_subdev_init_finalize(sd);
	if (ret)
		goto cleanup_entity;

	/* Binding must not start a sensor or touch a module EEPROM. */
	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);
	ret = v4l2_async_register_subdev_sensor(sd);
	if (!ret)
		return 0;

	pm_runtime_disable(dev);
	v4l2_subdev_cleanup(sd);
cleanup_entity:
	media_entity_cleanup(&sd->entity);
free_controls:
	v4l2_ctrl_handler_free(&sensor->ctrls);
	return ret;
}

static void j706f_shutdown(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct device *dev = &client->dev;
	struct v4l2_subdev_state *state;

	/* The async bridge may have already detached the media entity. */
	state = v4l2_subdev_lock_and_get_active_state(sd);
	if (to_j706f(sd)->streaming)
		j706f_disable(sd, state, 0, BIT_ULL(0));
	pm_runtime_disable(dev);
	if (to_j706f(sd)->active)
		j706f_power_off(dev);
	pm_runtime_set_suspended(dev);
	v4l2_subdev_unlock_state(state);
}

static void j706f_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);

	v4l2_async_unregister_subdev(sd);
	j706f_shutdown(client);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(sd->ctrl_handler);
}

static int j706f_suspend(struct device *dev)
{
	/* The receiver must stop the pipeline before system sleep. */
	return pm_runtime_suspended(dev) ? 0 : -EBUSY;
}

static const struct dev_pm_ops j706f_pm_ops = {
	RUNTIME_PM_OPS(j706f_power_off, j706f_power_on, NULL)
	SYSTEM_SLEEP_PM_OPS(j706f_suspend, NULL)
};

static const struct of_device_id j706f_sensor_match[] = {
	{ .compatible = "lenovo,tb-j706f-ofilm-ov13b10", .data = &ofilm_rear },
	{ .compatible = "lenovo,tb-j706f-kingcome-gc5035", .data = &kingcome_rear },
	{ .compatible = "lenovo,tb-j706f-lce-s5k4h7", .data = &lce_front },
	{ .compatible = "lenovo,tb-j706f-kingcome-s5k4h7ir", .data = &kingcome_front },
	{}
};
MODULE_DEVICE_TABLE(of, j706f_sensor_match);

static struct i2c_driver j706f_camera_driver = {
	.driver = {
		.name = "tb-j706f-camera",
		.of_match_table = j706f_sensor_match,
		.pm = pm_ptr(&j706f_pm_ops),
	},
	.probe = j706f_probe,
	.remove = j706f_remove,
	.shutdown = j706f_shutdown,
};
module_i2c_driver(j706f_camera_driver);

MODULE_FIRMWARE(PROFILE_PATH "ov13b10.bin");
MODULE_FIRMWARE(PROFILE_PATH "gc5035.bin");
MODULE_FIRMWARE(PROFILE_PATH "s5k4h7.bin");
MODULE_DESCRIPTION("Lenovo TB-J706F factory 24 MHz RAW10 sensors");
MODULE_LICENSE("GPL");
