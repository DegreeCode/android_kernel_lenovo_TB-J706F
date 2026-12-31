# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the CPU boost input handler with a simulated clock and work queue."""
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory
import unittest

DRIVER = Path(__file__).resolve().parents[2] / "drivers/cpufreq/cpu-boost.c"


class InputBoostTest(unittest.TestCase):
    def test_only_activity_uses_the_cooldown(self):
        source = DRIVER.read_text()
        start = source.index("static void cpuboost_input_event(")
        handler = source[start:source.index("\n}", start) + 2]
        interval = re.search(r"^#define MIN_INPUT_INTERVAL .*", source, re.M).group()
        mock = r"""
#include <assert.h>
#include <linux/input.h>
#include <stdbool.h>
#include <stdint.h>
typedef uint64_t u64;
struct input_handle { int unused; };
static u64 last_input_time, now_us;
static int queued;
static bool pending, input_boost_enabled = true;
#define USEC_PER_MSEC 1000
#define ktime_get() now_us
#define ktime_to_us(t) (t)
#define work_pending(p) pending
#define queue_work(wq, work) (++queued)
"""
        cases = r"""
int main(void)
{
    now_us = MIN_INPUT_INTERVAL;
    cpuboost_input_event(0, EV_SYN, SYN_REPORT, 0);
    cpuboost_input_event(0, EV_SW, SW_LID, 1);
    cpuboost_input_event(0, EV_ABS, ABS_MT_TRACKING_ID, -1);
    cpuboost_input_event(0, EV_KEY, BTN_TOUCH, 0);
    cpuboost_input_event(0, EV_KEY, KEY_POWER, 2);
    assert(!queued && !last_input_time);
    cpuboost_input_event(0, EV_KEY, BTN_TOUCH, 1);
    assert(queued == 1 && last_input_time == now_us);
    now_us += MIN_INPUT_INTERVAL - 1;
    cpuboost_input_event(0, EV_ABS, ABS_MT_POSITION_X, 300);
    assert(queued == 1);
    ++now_us;
    cpuboost_input_event(0, EV_ABS, ABS_MT_POSITION_Y, 200);
    assert(queued == 2);
    now_us += MIN_INPUT_INTERVAL;
    pending = true;
    cpuboost_input_event(0, EV_REL, REL_WHEEL, 1);
    assert(queued == 2);
    pending = false;
    cpuboost_input_event(0, EV_ABS, ABS_MT_TRACKING_ID, 0);
    assert(queued == 3);
    now_us += MIN_INPUT_INTERVAL;
    cpuboost_input_event(0, EV_KEY, KEY_A, 1);
    assert(queued == 4);
    return 0;
}
"""
        with TemporaryDirectory() as td:
            binary = Path(td) / "input"
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-x", "c", "-",
                            "-o", binary], input="\n".join([mock, interval, handler, cases]),
                           check=True, text=True)
            subprocess.run([binary], check=True, cwd=td)
