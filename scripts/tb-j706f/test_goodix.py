# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the GT7386 resume and watchdog code with a simulated I2C bus."""
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory
import unittest


DRIVER = Path(__file__).resolve().parents[2] / "drivers/input/touchscreen/goodix"


def function(source, name):
    start = re.search(rf"^(?:static )?(?:int|void) {name}\([^;{{]*\)\n{{", source, re.M).start()
    return source[start:source.index("\n}", start) + 2]


# No kernel headers, timers or actual hardware are needed for this fixture.
STUBS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
typedef unsigned char u8;
#define EBUS 1000
static void ts_info(const char *format, ...) {}
#define ts_err(...)
#define ts_debug(...)
#define mutex_lock(lock)
#define mutex_unlock(lock)
#define list_empty(head) true
#define list_for_each_entry_safe(it, tmp, head, field) for ((it)=(tmp)=NULL; it; it=tmp)
#define EVT_CANCEL_RESUME 1
#define NOTIFY_RESUME 1
#define WRITE_ONCE(dst, value) ((dst) = (value))
#define atomic_set(dst, value) (*(dst) = (value))
#define atomic_read(dst) (*(dst))
#define goodix_pm_state(core) (&state)
#define goodix_ts_release_connects(core)
#define goodix_reset_contact_history()
#define goodix_ts_blocking_notify(event, data) (notified = true)
#define HZ 1000
#define msecs_to_jiffies(ms) (ms)
#define container_of(p, type, field) ((type *)((char *)(p) - offsetof(type, field)))
#define to_delayed_work(p) container_of(p, struct delayed_work, work)
#define gipoenavdd 1
#define ts_hw_ops(core) ((core)->ts_dev->hw_ops)
#define board_data(core) (&board)
struct goodix_ts_board_data { int avdden_gpio, irq_gpio, irq_flags; } board;
struct goodix_ext_module;
struct goodix_ts_core;
typedef int (*resume_cb)(struct goodix_ts_core *, struct goodix_ext_module *);
struct goodix_ext_module {
    const char *name;
    struct { resume_cb before_resume, after_resume; } *funcs;
};
struct goodix_ts_device {
    struct { int esd, command, pid; u8 pid_len; } reg;
    struct { bool valid; char pid[8]; } chip_version;
    struct goodix_ts_hw_ops *hw_ops;
};
struct goodix_ts_hw_ops {
    int (*resume)(struct goodix_ts_device *);
    int (*reset)(struct goodix_ts_device *);
    int (*read)(struct goodix_ts_device *, unsigned, u8 *, unsigned);
    int (*check_hw)(struct goodix_ts_device *);
    int (*init_esd)(struct goodix_ts_device *);
};
struct work_struct { int dummy; };
struct delayed_work { struct work_struct work; };
struct goodix_ts_esd {
    struct goodix_ts_core *ts_core;
    struct delayed_work esd_work;
    int esd_on;
};
struct goodix_ts_core {
    struct goodix_ts_device *ts_dev;
    int suspended, irq_enabled, irq;
    struct goodix_ts_esd ts_esd;
};
struct goodix_ts_pm {
    struct goodix_ts_core core;
    bool gesture_active, resume_pending, resume_confirmed, restore_irq;
    bool irq_blocked, tool_irq_blocked, esd_disabled, tool_esd_disabled;
    bool screen_on, removing, fw_updating, resume_esd_pending;
} state;
#define IRQF_TRIGGER_FALLING 2
#define gpio_is_valid(g) ((g) >= 0)
static int line = 1, pending, replay, syncs;
static int gpio_get_value_cansleep(int gpio) { return line; }
static void synchronize_irq(int irq) { ++syncs; if (pending) line = 1; }
static void irq_wake_thread(int irq, void *cookie) {
    assert(cookie == &state.core && irq == state.core.irq && !line);
    assert(state.core.irq_enabled && !state.core.suspended && !state.resume_pending);
    ++replay;
}
static int reset_delay_time, pulses, writes, reads, delay;
static int drop_writes, read_error, write_error, esd_flag, power_cycles;
static unsigned long queued_ms;
static bool irq, notified;
static u8 marker, tick, cmd = 0xff;
static const char *pid = "7386";
static int goodix_ts_set_irq(struct goodix_ts_core *core, bool enabled)
{
    core->irq_enabled = irq = enabled;
    return 0;
}
static int gpio_direction_output(int gpio, int enabled)
{
    if (!enabled)
        ++power_cycles;
    return 0;
}
static bool schedule_delayed_work(struct delayed_work *work, unsigned long delay)
{
    assert(!queued_ms);
    queued_ms = delay;
    return true;
}
static int cancel_delayed_work_sync(struct delayed_work *work)
{
    queued_ms = 0;
    return 1;
}
static int goodix_reset_pulse(struct goodix_ts_device *dev, unsigned usecs)
{
    assert(!irq && usecs == 10000);
    if (state.resume_pending)
        assert(!notified);
    ++pulses;
    marker = tick = delay = 0;
    return 0;
}
static void msleep(unsigned ms) { delay += ms; }
static int goodix_i2c_write(struct goodix_ts_device *dev, unsigned reg, u8 *v, unsigned n)
{
    if (state.resume_pending)
        assert(!irq && !notified);
    assert(*v == 0xaa && n == 1);
    assert(delay == (pulses == 1 ? 250 : 440));
    ++writes;
    if (write_error)
        return write_error;
    if (reg == 0x8043)
        marker = pulses <= drop_writes ? 0 : *v;
    else {
        assert(dev->reg.esd && reg == dev->reg.esd);
        tick = *v;
    }
    return 0;
}
static int read_reg(struct goodix_ts_device *dev, unsigned reg, u8 *v, unsigned n)
{
    ++reads;
    if (state.resume_pending)
        assert(!irq && !notified);
    if (read_error)
        return read_error;
    if (reg == dev->reg.pid && n == 4) {
        memcpy(v, pid, n);
        return 0;
    }
    /* 0x8040 is the tick readback on devices with a dynamic watchdog. */
    if (!dev->reg.esd && reg == dev->reg.command && n == 1) {
        *v = cmd;
        return 0;
    }
    assert(n == 1 && (reg == 0x8043 || reg == 0x8040));
    *v = reg == 0x8043 ? marker : tick;
    return 0;
}
"""

CASES = r"""
static int resume(struct goodix_ts_device *dev)
{
    pulses = writes = reads = queued_ms = power_cycles = 0;
    reset_delay_time = irq = true;
    notified = false;
    state = (struct goodix_ts_pm){ .gesture_active = true, .resume_pending = true,
        .screen_on = true, .core = { .ts_dev = dev, .suspended = 1 } };
    state.core.ts_esd.ts_core = &state.core;
    int ret = goodix_ts_do_resume(&state.core);
    assert(!state.gesture_active && !reset_delay_time);
    assert(state.resume_pending == !!ret && state.core.suspended == !!ret);
    assert(irq == !ret && notified == !ret && state.resume_confirmed == !ret);
    if (notified)
        goodix_ts_restore_esd(&state, true);
    return ret;
}
static void run_watchdog(void)
{
    assert(queued_ms);
    queued_ms = 0;
    goodix_ts_esd_work(&state.core.ts_esd.esd_work.work);
}
int main(void)
{
    struct goodix_ts_hw_ops ops = {
        goodix_hw_reset, goodix_hw_reset, read_reg, goodix_esd_check, goodix_init_esd
    };
    struct goodix_ts_device dev = {
        .hw_ops = &ops, .reg = { .pid = 0x8240, .pid_len = 4, .command = 0x8040 },
        .chip_version = { .valid = true, .pid = "7386" },
    };

    board.irq_flags = IRQF_TRIGGER_FALLING;
    board.irq_gpio = 9;
    line = 0;
    pending = 1;
    assert(!resume(&dev) && syncs == 1 && !replay);
    line = pending = 0;
    assert(!resume(&dev) && syncs == 2 && replay == 1);
    line = -EIO;
    assert(!resume(&dev) && syncs == 2 && replay == 1);
    line = 0;
    board.irq_flags = 1;
    assert(!resume(&dev) && syncs == 2 && replay == 1);
    board.irq_flags = IRQF_TRIGGER_FALLING;
    line = 1;
    assert(!resume(&dev) && pulses == 1 && reads == 1 && writes == 1);
    assert(!goodix_esd_check(&dev));
    marker = 0;
    assert(goodix_esd_check(&dev) == -EIO);

    /* Firmware cleared 0x8043 after the initial successful readback. */
    assert(queued_ms == 500 && state.resume_esd_pending);
    run_watchdog();
    assert(irq && !power_cycles && pulses == 1 && marker == 0xaa && writes == 2);
    assert(!state.resume_esd_pending && queued_ms == 1500);
    /* The next scheduled check must treat even a second zero as a fault. */
    marker = 0;
    run_watchdog();
    assert(queued_ms == 2000 && irq && power_cycles == 1 && pulses == 2 && delay == 440);

    /* No write for an intact marker, no grace after cancellation. */
    assert(!resume(&dev));
    run_watchdog();
    assert(queued_ms == 1500 && writes == 1 && !state.resume_esd_pending);
    run_watchdog();
    assert(queued_ms == 2000 && !power_cycles);
    assert(!resume(&dev));
    goodix_ts_esd_off(&state.core);
    assert(!state.resume_esd_pending && !queued_ms);
    goodix_ts_restore_esd(&state, false);
    assert(queued_ms == 2000 && !state.resume_esd_pending);

    /* An unresponsive or different chip must still take full recovery. */
    for (int i = 0; i < 5; i++) {
        assert(!resume(&dev));
        marker = i == 0 ? 0x55 : 0;
        cmd = i == 1 ? 0 : 0xff;
        pid = i == 2 ? "1111" : "7386";
        drop_writes = i == 3 ? 1 : 0;
        read_error = i == 4 ? -EBUS : 0;
        run_watchdog();
        assert(power_cycles == 1 && pulses == 2 && !state.resume_esd_pending);
        drop_writes = read_error = 0;
    }

    /* An acknowledged write can still leave the static marker cleared. */
    drop_writes = 1;
    assert(!resume(&dev) && pulses == 2 && reads == 2);
    drop_writes = 2;
    assert(resume(&dev) == -EIO && pulses == 2);
    drop_writes = 0;
    read_error = -EBUS;
    assert(resume(&dev) == -EBUS && pulses == 2);
    read_error = 0;
    write_error = -EBUS;
    assert(resume(&dev) == -EBUS && pulses == 2 && !reads);
    write_error = 0;

    /* Other controller profiles stay on the strict two-second schedule. */
    dev.chip_version.valid = false;
    assert(!resume(&dev) && !state.resume_esd_pending && queued_ms == 2000);
    dev.chip_version.valid = true;
    dev.chip_version.pid[0] = '9';
    assert(!resume(&dev) && !state.resume_esd_pending && queued_ms == 2000);
    dev.chip_version.pid[0] = '7';

    /* Only the periodic watchdog may judge the dynamic tick. */
    dev.reg.esd = 0x8041;
    assert(!resume(&dev) && pulses == 1 && writes == 2 && reads == 1);
    assert(!state.resume_esd_pending && queued_ms == 2000);
    assert(goodix_esd_check(&dev) < 0);
    tick = 0;
    assert(!goodix_esd_check(&dev));
    return 0;
}
"""


class GoodixTest(unittest.TestCase):
    def test_resume_and_watchdog(self):
        i2c = (DRIVER / "goodix_ts_i2c.c").read_text()
        core = (DRIVER / "goodix_ts_core.c").read_text()
        header = (DRIVER / "goodix_ts_core.h").read_text()
        for callback in ("resume", "reset"):
            self.assertRegex(i2c, rf"\.{callback}\s*=\s*goodix_hw_reset,")
        constants = re.findall(
            r"^#define (?:TS_REG_STATIC_ESD|TS_REG_ESD_TICK_R|GOODIX_ESD_TICK_WRITE_DATA|"
            r"TS_CMD_REG_READY|GOODIX_RESUME_ESD_DELAY)\s+.*",
            i2c + header + core, re.M)
        functions = [function(i2c, name) for name in (
            "goodix_init_esd", "goodix_check_static_esd", "goodix_check_resume_esd",
            "goodix_hw_reset", "goodix_esd_check")]
        functions.extend(function(core, name) for name in (
            "goodix_ts_esd_work", "goodix_ts_esd_on", "goodix_ts_esd_off",
            "goodix_ts_restore_esd", "goodix_recheck_resume_irq", "goodix_ts_do_resume"))
        source = "\n".join([STUBS, *constants, *functions, CASES])
        with TemporaryDirectory() as tmp:
            binary = Path(tmp) / "goodix"
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-x", "c",
                            "-", "-o", binary], input=source, text=True, check=True)
            subprocess.run([binary], check=True, timeout=5, cwd=tmp)

    def test_resume_clears_tracking_ids(self):
        i2c = (DRIVER / "goodix_ts_i2c.c").read_text()
        core = (DRIVER / "goodix_ts_core.c").read_text()
        resume_fn = function(core, "goodix_ts_do_resume")
        self.assertLess(resume_fn.index("goodix_ts_set_irq(core_data, false)"),
                        resume_fn.index("goodix_reset_contact_history()"))
        self.assertLess(resume_fn.index("goodix_reset_contact_history()"),
                        resume_fn.index("goodix_ts_set_irq(core_data, true)"))
        self.assertLess(resume_fn.index("goodix_ts_set_irq(core_data, true)"),
                        resume_fn.index("goodix_recheck_resume_irq(core_data)"))
        source = """
#include <string.h>
#include <assert.h>
static unsigned char remap_array[10];
static unsigned pre_finger_num, pre_pen_num, pre_finger_map;
static unsigned pen_key_map_prev, panel_key_map_prev;
""" + function(i2c, "goodix_reset_contact_history") + """
int main(void) {
    pre_finger_num = 2;
    pre_pen_num = 1;
    pre_finger_map = 3;
    pen_key_map_prev = panel_key_map_prev = 1;
    goodix_reset_contact_history();
    assert(!pre_finger_num && !pre_pen_num && !pre_finger_map);
    assert(!panel_key_map_prev && !pen_key_map_prev);
    for (int i = 0; i < 10; ++i) assert(remap_array[i] == 0xff);
    return 0;
}
"""
        with TemporaryDirectory() as tmp:
            binary = Path(tmp) / "contacts"
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-x", "c",
                            "-", "-o", binary], input=source, text=True, check=True)
            subprocess.run([binary], check=True, timeout=5, cwd=tmp)

    def test_recovery_stays_armed(self):
        core = (DRIVER / "goodix_ts_core.c").read_text()
        work = function(core, "goodix_ts_esd_work")
        self.assertLess(work.index("hw_ops->check_hw("), work.index("hw_ops->reset("))
        self.assertIn("unsigned long delay = 2 * HZ", work)
        self.assertIn("schedule_delayed_work(&ts_esd->esd_work, delay)", work)
        self.assertIn("goodix_ts_restore_esd(pm, action == NOTIFY_RESUME)",
                      function(core, "goodix_esd_notifier_callback"))
        self.assertIn("schedule_delayed_work(&pm->resume_work, HZ)",
                      function(core, "goodix_ts_try_resume"))


if __name__ == "__main__":
    unittest.main()
