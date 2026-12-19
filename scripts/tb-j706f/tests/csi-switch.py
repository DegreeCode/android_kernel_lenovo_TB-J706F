#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Simulate contention and failed GPIO writes on the J706F CSI switch."""
from pathlib import Path
import argparse
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('out', type=Path)
out = parser.parse_args().out.resolve()
out.mkdir(parents=True, exist_ok=True)
mux = Path(__file__).resolve().parents[3] / 'drivers/mux'
driver = (mux / 'tb-j706f-csi.c').read_text()
core = (mux / 'core.c').read_text()


def function(source, name):
    start = source.index('int ' + name + '(')
    return source[source.rindex('\n', 0, start) + 1:source.index('\n}', start) + 2] + '\n'


setup = r"""
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#include <stdio.h>

#define MUX_IDLE_AS_IS (-1)
#define MUX_IDLE_DISCONNECT (-2)
#define MUX_CACHE_UNKNOWN MUX_IDLE_AS_IS
#define WARN_ON(x) (x)
struct gpio_desc { int value; };
struct mux_control;
struct mux_control_ops { int (*set)(struct mux_control *, int); };
struct mux_chip { const struct mux_control_ops *ops; void *data; };
struct mux_control {
    int lock, cached_state, states, idle_state, last_change;
    struct mux_chip *chip;
};
static int elapsed, fault, ticks;
static struct gpio_desc gate, select_line;
static void *mux_chip_priv(struct mux_chip *chip) { return chip->data; }
static int down_trylock(int *lock) { if (*lock) return 1; *lock = 1; return 0; }
static void up(int *lock) { assert(*lock); *lock = 0; }
static int ktime_get(void) { return ticks; }
static void mux_control_delay(struct mux_control *mux, unsigned int delay) { assert(!delay); }
static void fsleep(unsigned int us) { elapsed += us; ticks += us; }
static int gpiod_set_value_cansleep(struct gpio_desc *desc, int value)
{
    assert(value == !!value);
    if (fault && !--fault) return -EIO;
    if (desc == &select_line) {
        assert(!gate.value);
        elapsed = 0;
    } else {
        assert(desc == &gate);
        if (value) assert(elapsed >= 1000);
    }
    desc->value = value;
    return 0;
}
"""
code = driver[driver.index('struct j706f_switch {'):driver.index('static int j706f_switch_probe(')]
for name in ['mux_control_set', '__mux_control_select', 'mux_control_try_select_delay',
             'mux_control_deselect']:
    code += function(core, name)

test = r"""
int main(void)
{
    struct j706f_switch sw = {&gate, &select_line};
    struct mux_chip chip = {&j706f_switch_ops, &sw};
    struct mux_control mux = {0, MUX_CACHE_UNKNOWN, 2, MUX_IDLE_DISCONNECT, 0, &chip};
    int failures = 0;
    for (int i = 0; i < 1024; ++i) {
        int path = i & 1;
        assert(!mux_control_try_select_delay(&mux, path, 0));
        assert(gate.value && select_line.value == path);
        assert(mux_control_try_select_delay(&mux, path ^ 1, 0) == -EBUSY);
        assert(mux_control_try_select_delay(&mux, path, 0) == -EBUSY);
        assert(gate.value && select_line.value == path);
        assert(!mux_control_deselect(&mux));
        assert(!gate.value && !mux.lock);
    }
    for (int path = 0; path <= 1; path++) {
        for (int i = 1; i <= 4; i++) {
            fault = i;
            int rc = mux_control_try_select_delay(&mux, path, 0);
            if (!rc) rc = mux_control_deselect(&mux);
            if (i <= 3) assert(rc == -EIO);
            assert(!fault && !mux.lock);
            if (gate.value) {
                failures++;
                j706f_switch_idle(&sw);
            }
        }
        assert(!mux_control_try_select_delay(&mux, path, 0));
        fault = 1;
        j706f_switch_idle(&sw);
        assert(!gate.value && !fault);
        assert(!mux_control_deselect(&mux));
    }
    if (failures) {
        fprintf(stderr, "CSI output left connected after %d failed writes\n", failures);
        return 1;
    }
    puts("PASS CSI switch 1024 routes, 2048 exclusions, 10 failed GPIO operations");
    return 0;
}
"""

with tempfile.TemporaryDirectory(dir=out) as tmp:
    exe = Path(tmp) / 'test'
    subprocess.run(['cc', '-std=c11', '-O1', '-Wall', '-Werror', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', '-fno-pie', '-no-pie', '-x', 'c', '-',
                    '-o', exe], text=True, input=setup + code + test, check=True)
    subprocess.run([exe], check=True)
