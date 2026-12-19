// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goodix GT7386 input for Lenovo TB-J706F.
 *
 * The 7386 reports variable length touch and stylus records at a shared
 * address. Use the resident firmware. Writes only acknowledge interrupts
 * and request gesture mode when the user enables the wakeup source.
 */

#include <drm/drm_panel.h>

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>

#define GT_COMMAND	0x8040
#define GT_DOZE_CMD	0x08
#define GT_GESTURE	0x20
#define GT_GESTURE_LEN	37
#define GT_DOUBLE_TAP	0xcc
#define GT_VERSION	0x8240
#define GT_REPORT	0x824d
#define GT_READY	0x80
#define GT_PEN		0x20
#define GT_MAX		10
#define GT_HEADER	2
#define GT_FINGER_LEN	8
#define GT_PEN_LEN	12
#define GT_TRAILER	2
#define GT_FRAME_LEN	(GT_HEADER + (GT_MAX - 1) * GT_FINGER_LEN + \
			 GT_PEN_LEN + GT_TRAILER)
#define GT_UNUSED	0xff

struct gt7386_point {
	u16 x, y, size;
	u8 id;
};

struct gt7386_frame {
	struct gt7386_point points[GT_MAX];
	u8 fingers;
	bool pen;
	s16 tilt_x, tilt_y;
	u8 buttons;
};

static bool gt7386_checksum(const u8 *buf, size_t len)
{
	u8 sum = 0;

	while (len--)
		sum += *buf++;

	return sum == 0;
}

static int gt7386_size(const u8 *buf)
{
	unsigned int count = buf[1] & 0xf;
	bool pen = buf[1] & GT_PEN;

	if (!(buf[0] & GT_READY))
		return -ENODATA;
	if (!count)
		return GT_HEADER + GT_TRAILER;
	if (count > GT_MAX)
		return -EINVAL;
	return GT_HEADER + (count - pen) * GT_FINGER_LEN +
		pen * GT_PEN_LEN + GT_TRAILER;
}

/* Validate a complete frame before changing any tracking IDs or input state. */
static int gt7386_decode(const u8 *buf, size_t len, struct gt7386_frame *f)
{
	const u8 *record;
	int i, j, count;

	if (len < GT_HEADER || len > GT_FRAME_LEN || gt7386_size(buf) != len)
		return -EINVAL;
	count = buf[1] & 0xf;
	if (count && !gt7386_checksum(buf + 1, len - 1))
		return -EBADMSG;

	record = buf + GT_HEADER;
	f->pen = count && (buf[1] & GT_PEN);
	f->fingers = count - f->pen;
	for (i = 0; i < count; i++, record += GT_FINGER_LEN) {
		struct gt7386_point *p = &f->points[i];

		p->id = record[0];
		p->x = get_unaligned_le16(record + 1);
		p->y = get_unaligned_le16(record + 3);
		p->size = get_unaligned_le16(record + 5);
		if (p->x > 2560 || p->y > 1600)
			return -ERANGE;
		if (i == f->fingers) {
			if (p->size > 4096)
				return -ERANGE;
			f->tilt_x = (s16)get_unaligned_le16(record + 7) / 100;
			f->tilt_y = (s16)get_unaligned_le16(record + 9) / 100;
			if (f->tilt_x < -90 || f->tilt_x > 90 ||
			    f->tilt_y < -90 || f->tilt_y > 90)
				return -ERANGE;
			f->buttons = buf[len - GT_TRAILER] >> 4;
			continue;
		}
		if (p->id >= 0x80)
			return -EINVAL;
		for (j = 0; j < i; j++)
			if (f->points[j].id == p->id)
				return -EINVAL;
	}
	return 0;
}

/* A frame can replace every finger, and hardware IDs need not be dense. */
static void gt7386_slots(u8 *ids, const struct gt7386_frame *f, int *slots)
{
	int i, j;

	for (i = 0; i < GT_MAX; i++) {
		for (j = 0; j < f->fingers; j++)
			if (f->points[j].size && f->points[j].id == ids[i])
				break;
		if (j == f->fingers)
			ids[i] = GT_UNUSED;
		slots[i] = -1;
	}

	for (j = 0; j < f->fingers; j++) {
		if (!f->points[j].size)
			continue;
		for (i = 0; i < GT_MAX; i++)
			if (ids[i] == f->points[j].id)
				break;
		if (i == GT_MAX)
			for (i = 0; i < GT_MAX && ids[i] != GT_UNUSED; i++)
				;
		if (i < GT_MAX) {
			ids[i] = f->points[j].id;
			slots[i] = j;
		}
	}
}

enum gt7386_mode {
	GT_ACTIVE,
	GT_DOZE,
	GT_OFF,
};

struct gt7386 {
	struct regmap *map;
	struct gpio_desc *reset;
	struct gpio_desc *enable;
	struct input_dev *touch;
	struct input_dev *pen;
	struct touchscreen_properties props;
	u8 ids[GT_MAX];
	struct drm_panel_follower follower;
	/* Serializes display and PM transitions. The IRQ never takes this lock. */
	struct mutex lock;
	enum gt7386_mode mode;
	bool panel_off;
	bool suspended;
	bool pending;
};

static void gt7386_report(struct gt7386 *ts, const struct gt7386_frame *f)
{
	struct input_dev *input = ts->touch;
	const struct gt7386_point *p;
	int i, slots[GT_MAX];
	u8 old[GT_MAX];

	memcpy(old, ts->ids, sizeof(old));
	gt7386_slots(ts->ids, f, slots);
	for (i = 0; i < GT_MAX; i++) {
		if (slots[i] < 0)
			continue;
		p = &f->points[slots[i]];
		input_mt_slot(input, i);
		if (old[i] != GT_UNUSED && old[i] != p->id)
			input_mt_report_slot_state(input, MT_TOOL_FINGER, false);
		input_mt_report_slot_state(input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(input, &ts->props, p->x, p->y, true);
		input_report_abs(input, ABS_MT_TOUCH_MAJOR, min_t(u16, p->size, 2368));
	}
	input_mt_sync_frame(input);
	input_sync(input);

	input = ts->pen;
	input_report_key(input, BTN_TOOL_PEN, f->pen);
	input_report_key(input, BTN_STYLUS, f->pen && (f->buttons & 1));
	input_report_key(input, BTN_STYLUS2, f->pen && (f->buttons & 2));
	if (f->pen) {
		p = &f->points[f->fingers];
		touchscreen_report_pos(input, &ts->props, p->x, p->y, false);
		input_report_abs(input, ABS_PRESSURE, p->size);
		input_report_key(input, BTN_TOUCH, !!p->size);
		input_report_abs(input, ABS_TILT_X, f->tilt_x);
		input_report_abs(input, ABS_TILT_Y, f->tilt_y);
	} else {
		input_report_abs(input, ABS_PRESSURE, 0);
		input_report_key(input, BTN_TOUCH, 0);
	}
	input_sync(input);
}

/* The controller keeps the current packet until the host acknowledges it. */
static int gt7386_read(struct gt7386 *ts, unsigned int reg, u8 *buf, size_t len)
{
	int attempt, ret;

	for (attempt = 0; ; attempt++) {
		ret = regmap_bulk_read(ts->map, reg, buf, len);
		if (attempt == 2 || (ret != -EIO && ret != -EREMOTEIO && ret != -ENXIO))
			return ret;
		msleep(20);
	}
}

static int gt7386_enter_doze(struct gt7386 *ts)
{
	const u8 cmd[] = { GT_DOZE_CMD, 0, 0x100 - GT_DOZE_CMD };

	return regmap_bulk_write(ts->map, GT_COMMAND, cmd, sizeof(cmd));
}

static bool gt7386_double_tap(const u8 *buf, size_t len)
{
	return len == GT_GESTURE_LEN &&
		(buf[0] & (GT_READY | GT_GESTURE)) == GT_GESTURE &&
		buf[2] == GT_DOUBLE_TAP && gt7386_checksum(buf, len);
}

static void gt7386_gesture(struct gt7386 *ts, bool rearm)
{
	struct device *dev = regmap_get_device(ts->map);
	u8 packet[GT_GESTURE_LEN];
	bool matched;
	int ret;

	ret = gt7386_read(ts, GT_REPORT, packet, sizeof(packet));
	matched = !ret && device_may_wakeup(dev) &&
		  gt7386_double_tap(packet, sizeof(packet));
	if (ret)
		dev_warn_ratelimited(dev, "Gesture read failed (%d)\n", ret);

	ret = regmap_write(ts->map, GT_REPORT, 0);
	if (ret) {
		dev_warn_ratelimited(dev, "Gesture acknowledgment failed (%d)\n", ret);
		return;
	}
	if (matched) {
		pm_wakeup_event(dev, 1000);
		input_report_key(ts->touch, KEY_WAKEUP, 1);
		input_sync(ts->touch);
		input_report_key(ts->touch, KEY_WAKEUP, 0);
		input_sync(ts->touch);
	}
	if (rearm && device_may_wakeup(dev)) {
		ret = gt7386_enter_doze(ts);
		if (ret)
			dev_warn_ratelimited(dev, "Gesture rearm failed (%d)\n", ret);
	}
}

static void gt7386_doze_irq(struct gt7386 *ts)
{
	if (ts->suspended) {
		/* Defer I2C until the parent adapter has resumed. */
		ts->pending = true;
		pm_wakeup_event(regmap_get_device(ts->map), 1000);
	} else {
		gt7386_gesture(ts, true);
	}
}

static irqreturn_t gt7386_irq(int irq, void *data)
{
	struct gt7386 *ts = data;
	struct gt7386_frame frame = {};
	u8 buf[GT_FRAME_LEN];
	const u8 ack[2] = {};
	int len, ret;

	if (ts->mode == GT_DOZE) {
		gt7386_doze_irq(ts);
		return IRQ_HANDLED;
	}

	ret = gt7386_read(ts, GT_REPORT, buf, GT_HEADER);
	if (ret)
		goto release;
	len = gt7386_size(buf);
	if (len == -ENODATA)
		return IRQ_HANDLED;
	if (len > 0) {
		ret = gt7386_read(ts, GT_REPORT + GT_HEADER,
				       buf + GT_HEADER, len - GT_HEADER);
		if (ret)
			goto release;
		if (!gt7386_decode(buf, len, &frame))
			gt7386_report(ts, &frame);
	}
	goto ack;

release:
	/* An unreadable release event must not leave contacts held indefinitely. */
	dev_warn_ratelimited(regmap_get_device(ts->map), "Report read failed (%d)\n", ret);
	gt7386_report(ts, &frame);
ack:
	ret = regmap_bulk_write(ts->map, GT_REPORT, ack, sizeof(ack));
	if (ret)
		dev_warn_ratelimited(regmap_get_device(ts->map),
				     "IRQ acknowledgement failed (%d)\n", ret);
	return IRQ_HANDLED;
}

static void gt7386_stop(void *data)
{
	struct gt7386 *ts = data;

	gpiod_set_value_cansleep(ts->reset, 1);
	gpiod_set_value_cansleep(ts->enable, 0);
}

static int gt7386_start(struct gt7386 *ts)
{
	u8 version[12];
	int ret;

	gpiod_set_value_cansleep(ts->enable, 1);
	gpiod_set_value_cansleep(ts->reset, 1);
	usleep_range(12000, 14000);
	gpiod_set_value_cansleep(ts->reset, 0);
	msleep(440);

	ret = gt7386_read(ts, GT_VERSION, version, sizeof(version));
	if (ret)
		return ret;
	if (!gt7386_checksum(version, sizeof(version)) ||
	    memcmp(version, "7386", 4))
		return -ENODEV;
	return 0;
}

static bool gt7386_writeable(struct device *dev, unsigned int reg)
{
	return (reg >= GT_COMMAND && reg <= GT_COMMAND + 2) ||
		(reg >= GT_REPORT && reg <= GT_REPORT + 1);
}

static const struct regmap_config gt7386_map = {
	.writeable_reg = gt7386_writeable,
	.reg_bits = 16,
	.val_bits = 8,
	.reg_format_endian = REGMAP_ENDIAN_BIG,
	.max_register = GT_REPORT + GT_FRAME_LEN - 1,
};

/*
 * The I2C core owns the wake IRQ when the DT has wakeup-source. Drain
 * the normal threaded handler before changing mode. GT_OFF always owns
 * one disable_irq(), including after an unsuccessful restart.
 */
static int gt7386_transition(struct gt7386 *ts, bool suspend, bool panel_off)
{
	struct device *dev = regmap_get_device(ts->map);
	struct gt7386_frame empty = {};
	int irq = to_i2c_client(dev)->irq;
	enum gt7386_mode next;
	int ret = 0;

	if (suspend || panel_off)
		next = device_may_wakeup(dev) ? GT_DOZE : GT_OFF;
	else
		next = GT_ACTIVE;

	if (ts->mode != GT_OFF)
		disable_irq(irq);
	ts->suspended = suspend;
	ts->panel_off = panel_off;
	if (ts->pending && !suspend) {
		gt7386_gesture(ts, next == GT_DOZE);
		ts->pending = false;
	}
	if (ts->mode == next)
		goto out;

	if (ts->mode == GT_ACTIVE)
		gt7386_report(ts, &empty);

	if (next == GT_OFF)
		goto stop;
	if (ts->mode == GT_OFF || next == GT_ACTIVE) {
		ret = gt7386_start(ts);
		if (ret)
			goto stop;
	}
	if (next == GT_DOZE) {
		ret = gt7386_enter_doze(ts);
		if (ret)
			goto stop;
	}
	ts->mode = next;
out:
	if (ts->mode != GT_OFF)
		enable_irq(irq);
	return 0;
stop:
	gt7386_stop(ts);
	ts->mode = GT_OFF;
	ts->pending = false;
	if (ret)
		dev_warn_ratelimited(dev, "Touch transition to %d failed (%d)\n",
				     next, ret);
	/* Fall back to powered-down suspend if gesture mode is unavailable. */
	return next == GT_ACTIVE ? ret : 0;
}

static int gt7386_panel_changed(struct drm_panel_follower *follower, bool off)
{
	struct gt7386 *ts = container_of(follower, struct gt7386, follower);
	int ret = 0;

	mutex_lock(&ts->lock);
	if (ts->suspended)
		ts->panel_off = off;
	else
		ret = gt7386_transition(ts, false, off);
	mutex_unlock(&ts->lock);
	return ret;
}

static int gt7386_panel_prepared(struct drm_panel_follower *follower)
{
	return gt7386_panel_changed(follower, false);
}

static int gt7386_panel_unpreparing(struct drm_panel_follower *follower)
{
	return gt7386_panel_changed(follower, true);
}

static const struct drm_panel_follower_funcs gt7386_panel_ops = {
	.panel_prepared = gt7386_panel_prepared,
	.panel_unpreparing = gt7386_panel_unpreparing,
};

static int gt7386_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct gt7386 *ts;
	struct input_dev *input;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	if (client->irq <= 0)
		return -EINVAL;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	i2c_set_clientdata(client, ts);
	mutex_init(&ts->lock);
	if (device_can_wakeup(dev)) {
		/* Userspace opts in via the standard power/wakeup control. */
		device_set_wakeup_enable(dev, false);
	}
	memset(ts->ids, GT_UNUSED, sizeof(ts->ids));

	ts->map = devm_regmap_init_i2c(client, &gt7386_map);
	if (IS_ERR(ts->map))
		return dev_err_probe(dev, PTR_ERR(ts->map), "regmap\n");
	ts->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset))
		return dev_err_probe(dev, PTR_ERR(ts->reset), "reset GPIO\n");
	ts->enable = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(ts->enable))
		return dev_err_probe(dev, PTR_ERR(ts->enable), "enable GPIO\n");

	ret = devm_regulator_get_enable(dev, "avdd");
	if (ret)
		return dev_err_probe(dev, ret, "AVDD\n");
	ret = devm_add_action_or_reset(dev, gt7386_stop, ts);
	if (ret)
		return ret;
	ret = gt7386_start(ts);
	if (ret)
		return dev_err_probe(dev, ret, "GT7386 identification\n");

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	ts->touch = input;
	input->name = "Goodix GT7386";
	if (device_can_wakeup(dev))
		input_set_capability(input, EV_KEY, KEY_WAKEUP);
	input->id.bustype = BUS_I2C;
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, 2560, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, 1600, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 2368, 0, 0);
	touchscreen_parse_properties(input, true, &ts->props);
	ret = input_mt_init_slots(input, GT_MAX, INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;
	ret = input_register_device(input);
	if (ret)
		return ret;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	ts->pen = input;
	input->name = "Goodix GT7386 Pen";
	input->id.bustype = BUS_I2C;
	__set_bit(INPUT_PROP_DIRECT, input->propbit);
	input_set_capability(input, EV_KEY, BTN_TOOL_PEN);
	input_set_capability(input, EV_KEY, BTN_TOUCH);
	input_set_capability(input, EV_KEY, BTN_STYLUS);
	input_set_capability(input, EV_KEY, BTN_STYLUS2);
	input_set_abs_params(input, ABS_X, 0, input_abs_get_max(ts->touch, ABS_MT_POSITION_X), 0, 0);
	input_set_abs_params(input, ABS_Y, 0, input_abs_get_max(ts->touch, ABS_MT_POSITION_Y), 0, 0);
	input_set_abs_params(input, ABS_PRESSURE, 0, 4096, 0, 0);
	input_set_abs_params(input, ABS_TILT_X, -90, 90, 0, 0);
	input_set_abs_params(input, ABS_TILT_Y, -90, 90, 0, 0);
	ret = input_register_device(input);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, client->irq, NULL, gt7386_irq,
					IRQF_ONESHOT, dev_name(dev), ts);
	if (ret)
		return ret;
	if (!drm_is_panel_follower(dev))
		return 0;
	ts->follower.funcs = &gt7386_panel_ops;
	return devm_drm_panel_add_follower(dev, &ts->follower);
}

static int gt7386_suspend(struct device *dev)
{
	struct gt7386 *ts = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&ts->lock);
	ret = gt7386_transition(ts, true, ts->panel_off);
	mutex_unlock(&ts->lock);
	return ret;
}

static int gt7386_resume(struct device *dev)
{
	struct gt7386 *ts = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&ts->lock);
	ret = gt7386_transition(ts, false, ts->panel_off);
	mutex_unlock(&ts->lock);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(gt7386_pm, gt7386_suspend, gt7386_resume);

static const struct of_device_id gt7386_of_match[] = {
	{ .compatible = "goodix,gt7386" },
	{}
};
MODULE_DEVICE_TABLE(of, gt7386_of_match);

static struct i2c_driver gt7386_driver = {
	.driver = {
		.name = "goodix-gt7386",
		.of_match_table = gt7386_of_match,
		.pm = pm_sleep_ptr(&gt7386_pm),
	},
	.probe = gt7386_probe,
};
module_i2c_driver(gt7386_driver);

MODULE_DESCRIPTION("Goodix GT7386 touchscreen and stylus");
MODULE_LICENSE("GPL");
