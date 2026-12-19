#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the real GT7386 display, wakeup and PM transitions on a mock bus."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

src = Path(__file__).resolve().parents[3] / 'drivers/input/touchscreen/goodix_gt7386.c'
driver = src.read_text()
out = Path(sys.argv[1]).resolve()
out.mkdir(parents=True, exist_ok=True)


def function(name):
    at = driver.index(name + '(')
    start = driver.rindex('\nstatic ', 0, at)
    return driver[start:driver.index('\n}', at) + 2] + '\n'


test = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef int16_t s16;
struct regmap {};
struct mutex { bool held; };
struct touchscreen_properties {};
struct drm_panel_follower {};
struct device { int irq; bool awake; };
struct input_dev {};
#define KEY_WAKEUP 143
#define container_of(p, t, field) ((t *)((char *)(p) - offsetof(t, field)))
#define device_may_wakeup(d) ((d)->awake)
#define dev_warn_ratelimited(...) ((void)0)
#define to_i2c_client(d) (d)
"""
test += driver[driver.index('#define GT_COMMAND'):driver.index('static int gt7386_size(')]
test += driver[driver.index('enum gt7386_mode {'):driver.index('static void gt7386_report(')]
test += r"""
static struct device dev = { .irq = 9 };
static struct gt7386 ts;
static struct device *regmap_get_device(struct regmap *m) { return &dev; }
static struct gt7386 *dev_get_drvdata(struct device *d) { return &ts; }
static int depth, taps, syncs, wakes, reads, acks, commands, releases, starts;
static bool adapter_asleep, failed_read, failed_ack, failed_command, failed_start;
static u8 packet[GT_GESTURE_LEN];
static void mutex_lock(struct mutex *m) { assert(!m->held); m->held = true; }
static void mutex_unlock(struct mutex *m) { assert(m->held); m->held = false; }
static void disable_irq(int irq) { assert(irq == dev.irq && !depth); depth++; }
static void enable_irq(int irq) { assert(irq == dev.irq && depth == 1); depth--; }
static void pm_wakeup_event(struct device *d, int ms)
{
	assert(d == &dev && ms > 0);
	wakes++;
}
static void msleep(unsigned int ms) { assert(ms == 20 && !adapter_asleep); }
static int regmap_bulk_read(struct regmap *m, int reg, u8 *b, size_t len)
{
	assert(!adapter_asleep && reg == 0x824d && len == 37);
	reads++;
	if (failed_read)
		return -EIO;
	memcpy(b, packet, len);
	return 0;
}
static int regmap_write(struct regmap *m, int reg, int data)
{
	assert(!adapter_asleep && reg == 0x824d && data == 0);
	acks++;
	if (failed_ack)
		return -EIO;
	packet[0] = 0;
	return 0;
}
static int regmap_bulk_write(struct regmap *m, int reg, const u8 *b, size_t len)
{
	assert(!adapter_asleep && reg == 0x8040 && len == 3);
	assert(b[0] == 8 && b[1] == 0 && b[2] == 248);
	commands++;
	return failed_command ? -EIO : 0;
}
static void input_report_key(struct input_dev *d, int code, int value)
{
	assert(!adapter_asleep && dev.awake && code == KEY_WAKEUP);
	assert(value == !(syncs & 1));
	taps += value;
}
static void input_sync(struct input_dev *d) { syncs++; }
static void gt7386_report(struct gt7386 *p, const struct gt7386_frame *f)
{
	assert(depth == 1 && !f->fingers && !f->pen);
	releases++;
}
static void gt7386_stop(struct gt7386 *p) { assert(depth == 1 && !adapter_asleep); }
static int gt7386_start(struct gt7386 *p)
{
	assert(depth == 1 && !adapter_asleep);
	starts++;
	return failed_start ? -ENODEV : 0;
}
"""
for suffix in ('read', 'enter_doze', 'double_tap', 'gesture', 'doze_irq', 'writeable',
               'transition', 'panel_changed', 'panel_prepared', 'panel_unpreparing',
               'suspend', 'resume'):
    test += function('gt7386_' + suffix)
test += r"""
static void frame(int code)
{
	memset(packet, 0, sizeof(packet));
	packet[0] = 0x20;
	packet[2] = code;
	packet[36] = -0x20 - code;
}
static void blank(bool off)
{
	int rc = off ? gt7386_panel_unpreparing(&ts.follower) :
		       gt7386_panel_prepared(&ts.follower);
	assert(!rc);
}
static void system_sleep(bool off)
{
	if (off) {
		assert(!adapter_asleep);
		assert(!gt7386_suspend(&dev));
		adapter_asleep = true;
	} else {
		adapter_asleep = false;
		assert(!gt7386_resume(&dev));
	}
}
static void interrupt(void)
{
	assert(!depth && ts.mode == GT_DOZE);
	gt7386_doze_irq(&ts);
}
int main(void)
{
	for (int reg = 0; reg < 65536; reg++)
		assert(gt7386_writeable(&dev, reg) ==
		       ((reg >= 0x8040 && reg <= 0x8042) ||
			(reg >= 0x824d && reg <= 0x824e)));
	for (int code = 0; code < 256; code++) {
		frame(code);
		assert(gt7386_double_tap(packet, 37) == (code == 0xcc));
	}
	frame(0xcc);
	for (int len = 0; len < 37; len++)
		assert(!gt7386_double_tap(packet, len));
	assert(!gt7386_double_tap(packet, 38));
	for (int bit = 0; bit < 37 * 8; bit++) {
		packet[bit / 8] ^= 1 << (bit % 8);
		assert(!gt7386_double_tap(packet, 37));
		packet[bit / 8] ^= 1 << (bit % 8);
	}
	/* An ordinary touch frame cannot be a wake gesture. */
	packet[0] |= 0x80;
	packet[36] -= 0x80;
	assert(!gt7386_double_tap(packet, 37));

	blank(true);
	assert(depth && ts.mode == GT_OFF && releases == 1 && !commands);
	system_sleep(true);
	blank(false);
	assert(!starts && depth);
	system_sleep(false);
	assert(starts == 1 && !depth && ts.mode == GT_ACTIVE);

	dev.awake = true;
	blank(true);
	assert(commands == 1 && !depth && ts.mode == GT_DOZE);
	frame(0xcc);
	interrupt();
	assert(taps == 1 && syncs == 2 && acks == 1 && reads == 1);
	frame(0x4c);
	interrupt();
	assert(taps == 1);
	system_sleep(true);
	frame(0xcc);
	interrupt();
	interrupt();
	assert(ts.pending && taps == 1 && reads == 2 && wakes >= 3);
	blank(false);
	system_sleep(false);
	assert(!ts.pending && taps == 2 && syncs == 4 && reads == 3);
	assert(ts.mode == GT_ACTIVE && !depth);

	system_sleep(true);
	frame(0xcc);
	interrupt();
	dev.awake = false;
	system_sleep(false);
	assert(taps == 2 && !depth && !ts.pending);
	dev.awake = true;
	blank(true);
	dev.awake = false;
	frame(0xcc);
	int count = commands;
	interrupt();
	assert(taps == 2 && commands == count);
	blank(false);
	dev.awake = true;
	failed_command = true;
	blank(true);
	assert(ts.mode == GT_OFF && depth == 1);
	failed_command = false;
	failed_start = true;
	assert(gt7386_panel_prepared(&ts.follower) == -ENODEV);
	assert(ts.mode == GT_OFF && depth == 1);
	failed_start = false;
	blank(false);
	blank(true);
	frame(0xcc);
	failed_read = true;
	interrupt();
	failed_read = false;
	frame(0xcc);
	failed_ack = true;
	interrupt();
	failed_ack = false;
	assert(taps == 2);
	blank(false);

	/* Repeat both orders of system and panel callbacks. */
	for (int i = 0; i < 5000; i++) {
		dev.awake = i & 1;
		if (i & 2)
			blank(true);
		system_sleep(true);
		if (!(i & 2))
			blank(true);
		assert(ts.mode == (dev.awake ? GT_DOZE : GT_OFF));
		if (dev.awake) {
			frame((i & 4) ? 0xcc : 0x4c);
			interrupt();
		}
		if (i & 8)
			blank(false);
		system_sleep(false);
		if (!(i & 8))
			blank(false);
		assert(!ts.suspended && !ts.pending && !depth && !ts.lock.held);
		assert(ts.mode == GT_ACTIVE && syncs == 2 * taps);
	}
	assert(taps == 1252);
	return 0;
}
"""
with tempfile.TemporaryDirectory(dir=out) as tmp:
    exe = Path(tmp) / 'gt7386-pm'
    subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Werror', '-no-pie',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-x', 'c', '-', '-o', exe], input=test, text=True, check=True,
                   env=dict(os.environ, TMPDIR=tmp))
    subprocess.run([exe], cwd=tmp, check=True)
print('PASS GT7386 wake codes, 296 bit errors, IRQ depth, bus faults and 5000 PM cycles')
