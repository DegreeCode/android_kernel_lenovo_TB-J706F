#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the J706F panel sequence and backlight on a fake DSI host."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('out', type=Path)
args = parser.parse_args()
args.out.mkdir(exist_ok=True, parents=True)
src = Path(__file__).resolve().parents[3] / 'drivers/gpu/drm/panel/panel-raydium-rm69380.c'
code = src.read_text()


def part(first, end):
    start = code.index(first)
    return code[start:code.index(end, start)]


# Digest of the 151 two-byte payloads from the original timing@0.
table = part('rm69380_j706f_init[][2] = {', '};')
raw = bytes(int(b, 16) for b in re.findall(r'0x([0-9a-f]{2})', table))
if hashlib.sha256(raw).hexdigest() != '3dab0f755adba25fabc93085191829bd4f3f5d95c4db02340004722cdf32defc':
    raise ValueError('RM69380 initialization table does not match the original')

test = r"""
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <sys/types.h>
#include <pthread.h>

typedef uint8_t u8;
typedef uint16_t u16;
struct device { int id; };
struct gpio_desc { int asserted; };
struct regulator_bulk_data { int consumer; };
struct drm_panel { int id; };
struct mutex { pthread_mutex_t lock; };
static void unlock(struct mutex **m) { assert(!pthread_mutex_unlock(&(*m)->lock)); }
#define mutex_init(m) assert(!pthread_mutex_init(&(m)->lock, NULL))
#define guard(t) _guard
#define _guard(m) struct mutex *held __attribute__((cleanup(unlock))) = (m); \
	assert(!pthread_mutex_lock(&held->lock))
#define container_of(p,t,f) ((t *)((char *)(p) - offsetof(t, f)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define MIPI_DSI_MSG_USE_LPM 2
#define MIPI_DSI_MODE_LPM 2048
#define MIPI_DSI_DCS_LONG_WRITE 0x39
#define MIPI_DCS_SET_DISPLAY_BRIGHTNESS 0x51
#define BACKLIGHT_RAW 1
#define BACKLIGHT_POWER_OFF 4
struct mipi_dsi_msg { u8 channel, type; u16 flags; const u8 *tx_buf; size_t tx_len; };
struct mipi_dsi_host;
struct mipi_dsi_host_ops {
	ssize_t (*transfer)(struct mipi_dsi_host *, const struct mipi_dsi_msg *);
};
struct mipi_dsi_host { const struct mipi_dsi_host_ops *ops; };
struct mipi_dsi_device {
	struct device dev;
	unsigned int channel, mode_flags;
	struct mipi_dsi_host *host;
};
struct mipi_dsi_multi_context { struct mipi_dsi_device *dsi; int accum_err; };
struct backlight_properties { int type, brightness, power, max_brightness; };
struct backlight_device;
struct backlight_ops {
	int (*update_status)(struct backlight_device *);
	int (*get_brightness)(struct backlight_device *);
};
struct backlight_device {
	void *data;
	const struct backlight_ops *ops;
	struct backlight_properties props;
};
static struct backlight_device bd;
static const struct backlight_ops rm69380_bl_ops;
#define bl_get_data(b) ((b)->data)
#define backlight_get_brightness(b) ((b)->props.power ? 0 : (b)->props.brightness)
#define dev_name(d) "other-panel"
static struct backlight_device *devm_backlight_device_register(
	struct device *dev, const char *name, struct device *parent, void *p,
	const struct backlight_ops *ops, const struct backlight_properties *props)
{
	assert(dev == parent && dev->id == 0);
	assert(!strcmp(name, "panel0-backlight"));
	assert(props->max_brightness == 255 && props->brightness == 63 && props->power == 4);
	bd = (struct backlight_device){p, ops, *props};
	return &bd;
}
static int rails, fail_supply, seq, fault, short_at, delay_us, reset_step;
static int last_cmd, response, calls, display_off;
static struct mipi_dsi_device links[2];
static int regulator_enable(int n)
{
	assert(n == rails + 1);
	if (n == fail_supply)
		return -EIO;
	if (n == 2)
		assert(delay_us == 2000);
	rails++;
	return 0;
}
static void regulator_disable(int n)
{
	assert(n == rails--);
	if (fail_supply != 2)
		assert(delay_us == (n == 2 ? 2000 : 3000));
}
#define regulator_bulk_enable(...) (-EINVAL)
#define regulator_bulk_disable(...) assert(0)
static void gpiod_set_value_cansleep(struct gpio_desc *g, int value)
{
	assert(rails == 2);
	assert(value == (reset_step & 1));
	if (reset_step == 1 || reset_step == 2)
		assert(delay_us == (reset_step == 1 ? 15000 : 10000));
	g->asserted = value;
	reset_step++;
}
#define usleep_range(min, max) do { delay_us = min; } while (0)
#define msleep(n) assert(0)
#define mipi_dsi_dcs_write_seq_multi(...) assert(0)
#define mipi_dsi_dcs_set_tear_on_multi(...) assert(0)
static void short_cmd(struct mipi_dsi_multi_context *c, int cmd)
{
	if (c->accum_err)
		return;
	assert(rails == 2 && c->dsi == &links[1]);
	if (cmd == 0x11 || cmd == 0x29) {
		assert(links[1].mode_flags & MIPI_DSI_MODE_LPM);
		assert(seq == (cmd == 0x11 ? 151 : 152));
		if (cmd == 0x29)
			assert(delay_us == 20000);
		if (++seq == fault)
			c->accum_err = -EIO;
	} else {
		assert(!(links[1].mode_flags & MIPI_DSI_MODE_LPM));
		assert(cmd == (display_off ? 0x10 : 0x28));
		if (display_off)
			assert(delay_us == 35000);
		display_off++;
	}
}
#define mipi_dsi_dcs_exit_sleep_mode_multi(c) short_cmd(c, 0x11)
#define mipi_dsi_dcs_set_display_on_multi(c) short_cmd(c, 0x29)
#define mipi_dsi_dcs_set_display_off_multi(c) short_cmd(c, 0x28)
#define mipi_dsi_dcs_enter_sleep_mode_multi(c) short_cmd(c, 0x10)
#define mipi_dsi_msleep(c,n) do { if (!(c)->accum_err) delay_us = (n) * 1000; } while (0)
"""
test += part('struct rm69380_panel {', 'static const struct drm_display_mode rm69380_mode')
test += part('static int rm69380_j706f_bl_update(', 'static int rm69380_probe(')
test += r"""
static ssize_t transmit(struct mipi_dsi_host *host, const struct mipi_dsi_msg *msg)
{
	assert(host == links[1].host && msg->type == 0x39 && msg->channel == 0);
	assert(rails == 2 && reset_step == 3 && !display_off);
	if (msg->flags == MIPI_DSI_MSG_USE_LPM) {
		assert(msg->tx_len == 2 && delay_us == 10000);
		assert(seq < 151 && !memcmp(msg->tx_buf, rm69380_j706f_init[seq], 2));
		seq++;
		return seq == fault ? -EIO : seq == short_at ? 1 : 8;
	}
	assert(!msg->flags && msg->tx_len == 3 && msg->tx_buf[0] == 0x51);
	assert(seq == 153 && delay_us == 36000);
	last_cmd = (msg->tx_buf[1] << 8) | msg->tx_buf[2];
	calls++;
	return response;
}

int main(void)
{
	const struct mipi_dsi_host_ops ops = { .transfer = transmit };
	struct mipi_dsi_host hosts[2] = { { NULL }, { &ops } };
	struct gpio_desc gpio = { 1 };
	struct rm69380_panel c = {
		.j706f = true, .reset_gpio = &gpio,
		.dsi = { &links[0], &links[1] },
		.supplies = { { 1 }, { 2 } }
	};

	links[0].host = &hosts[0];
	links[1].host = &hosts[1];
	assert(rm69380_create_backlight(&c) == &bd);
	bd.props.power = 0;
	assert(!bd.ops->update_status(&bd) && !calls);
	for (int i = 1; i <= 2; i++) {
		fail_supply = i;
		assert(rm69380_prepare(&c.panel) == -EIO);
		assert(!rails && !reset_step && !c.bl_ready);
	}
	fail_supply = 0;
	for (int i = 1; i <= 304; i++) {
		fault = i <= 153 ? i : 0;
		short_at = i > 153 ? i - 153 : 0;
		reset_step = seq = 0;
		assert(rm69380_prepare(&c.panel) == -EIO);
		assert(gpio.asserted && !rails && !c.bl_ready);
		assert(seq == (fault ? fault : short_at));
		assert(!bd.ops->update_status(&bd) && !calls);
	}
	fault = short_at = 0;
	for (int pass = 0; pass < 4; pass++) {
		display_off = reset_step = seq = 0;
		assert(!rm69380_prepare(&c.panel) && rails == 2 && c.bl_ready);
		assert(!gpio.asserted && seq == 153);
		bd.props.power = 0;
		response = pass & 1 ? 3 : 8;
		for (int i = 0; i < 256; i++) {
			bd.props.brightness = i;
			assert(!bd.ops->update_status(&bd));
			assert(last_cmd == (i / 255) * 2047 + (i % 255) * 2047 / 255);
			assert(bd.ops->get_brightness(&bd) == i);
		}
		int n = calls;
		bd.props.brightness = 256;
		assert(bd.ops->update_status(&bd) == -EINVAL && calls == n);
		bd.props.brightness = 1;
		for (response = -1; response < 3; response++) {
			assert(bd.ops->update_status(&bd) == (response < 0 ? -1 : -EIO));
			assert(bd.ops->get_brightness(&bd) == 255);
			assert(links[1].mode_flags == MIPI_DSI_MODE_LPM);
		}
		bd.props.power = 4;
		assert(!bd.ops->update_status(&bd) && !last_cmd);
		assert(!rm69380_unprepare(&c.panel));
		assert(!rails && !c.bl_ready && gpio.asserted && display_off == 2);
		n = calls;
		assert(!bd.ops->update_status(&bd) && calls == n);
		assert(!bd.ops->get_brightness(&bd));
	}
	assert(!pthread_mutex_destroy(&c.bl_lock.lock));
	return 0;
}
"""
with tempfile.TemporaryDirectory(dir=args.out) as tmp:
    exe = Path(tmp) / 'panel'
    subprocess.run([os.getenv('HOSTCC', 'cc'), '-x', 'c', '-', '-std=gnu11', '-O2',
                    '-Wall', '-Wextra', '-Werror', '-pthread', '-o', exe],
                   input=test, text=True, check=True)
    subprocess.run([exe], check=True)
print('PASS RM69380 power, 153 commands, 304 transfer failures, all 256 levels and four cycles')
