# SPDX-License-Identifier: GPL-2.0-only
"""Host checks for the gpubw_mon division and suspend guards."""
from pathlib import Path
from tempfile import TemporaryDirectory
import re, subprocess, unittest
ROOT = Path(__file__).resolve().parents[2]
SOURCE = (ROOT / "drivers/devfreq/governor_gpubw_mon.c").read_text()
FLAGS = ("cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
         "-fsanitize=undefined", "-fno-sanitize-recover=all")
def function(source, start):
    pos = source.index(start)
    return source[pos:source.index("\n}", pos) + 2]
class GpubwMonitorTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = TemporaryDirectory()
        cls.exe = Path(cls._tmp.name) / "gpubw_test"
        constants = "\n".join(
            re.findall(r"^#define\s+\w+\s+\d+\s*$", SOURCE, re.M))
        routines = [function(SOURCE, s) for s in (
            "static void _update_cutoff(",
            "static inline int devfreq_get_freq_level(",
            "static int devfreq_gpubw_get_target(",
            "static int devfreq_gpubw_event_handler(")]
        code = "\n".join([
            constants, STUBS,
            '#pragma GCC diagnostic push',
            '#pragma GCC diagnostic ignored "-Wsign-compare"',
            '#pragma GCC diagnostic ignored "-Wunused-parameter"',
            '#pragma GCC diagnostic ignored "-Wunused-but-set-variable"',
            *routines, '#pragma GCC diagnostic pop', CASES])
        subprocess.run([*FLAGS, "-x", "c", "-", "-o", str(cls.exe)],
                       input=code, text=True, check=True)
    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()
    def test_cases(self):
        for case in ("zero_ram_time", "total_time_wrap", "high_watermark",
                     "normal_fast_ab", "normal_slow", "percent_ab",
                     "sub_long_floor", "suspend_reset", "wait_active_fast",
                     "ram_time_wrap"):
            with self.subTest(case=case):
                r = subprocess.run([str(self.exe), case],
                                   capture_output=True, text=True)
                self.assertEqual(r.returncode, 0,
                                 msg=r.stderr or r.stdout)
STUBS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef unsigned int u32; typedef long long s64; typedef unsigned long long u64;
#define DEVFREQ_FLAG_FAST_HINT 0x4
#define DEVFREQ_FLAG_SLOW_HINT 0x8
#define DEVFREQ_GOV_START 0x1
#define DEVFREQ_GOV_STOP 0x2
#define DEVFREQ_GOV_SUSPEND 0x4
#define DEVFREQ_GOV_RESUME 0x5
#define container_of(ptr, type, member) \
    ((type *)((char *)(ptr) - offsetof(type, member)))
#define roundup(x, y) ({ \
    const typeof(y) __y = (y); (((x) + (__y - 1)) / __y) * __y; })
struct xstats { u64 ram_time, ram_wait; int mod; };
struct device { struct device *parent; };
struct mutex { int locked; };
struct devfreq_dev_status { unsigned long total_time, busy_time, current_frequency; void *private_data; };
struct devfreq_dev_profile { int (*get_dev_status)(struct device *, struct devfreq_dev_status *);
    unsigned long *freq_table; unsigned int max_state; };
struct devfreq { struct mutex lock; struct device dev; struct devfreq_dev_profile *profile;
    unsigned long previous_freq; void *data; };
struct notifier_block { void *next; };
struct devfreq_msm_adreno_tz_data {
    struct notifier_block nb;
    struct { s64 total_time, busy_time;
        u32 ctxt_aware_target_pwrlevel, ctxt_aware_busy_penalty; } bin;
    struct { u64 total_time, ram_time, ram_wait, gpu_time;
        u32 num, max, width; u32 *up, *down, *p_up, *p_down;
        unsigned int *index; uint64_t *ib; } bus;
    unsigned int device_id; bool is_64, disable_busy_time_burst, ctxt_aware_enable;
};
struct msm_busmon_extended_profile { u32 flag; unsigned long percent_ab, ab_mbytes;
    struct devfreq_msm_adreno_tz_data *private_data; struct devfreq_dev_profile profile; };
#define NUM_LEVELS 4U
static unsigned long freq_table[NUM_LEVELS] = {
    100000000UL, 200000000UL, 300000000UL, 400000000UL };
static struct devfreq_dev_status sample_stats; static struct xstats sample_xstats; static int sample_result;
static void mutex_lock(struct mutex *l) { l->locked++; } static void mutex_unlock(struct mutex *l) { l->locked--; }
static int gpubw_start(struct devfreq *df) { (void)df; return 0; }
static int gpubw_stop(struct devfreq *df) { (void)df; return 0; }
static int get_status(struct device *parent, struct devfreq_dev_status *st)
{
    void *pd = st->private_data; (void)parent;
    *st = sample_stats; st->private_data = pd; *(struct xstats *)pd = sample_xstats; return sample_result;
}
struct fixture {
    struct devfreq df; struct msm_busmon_extended_profile bus_profile;
    struct devfreq_msm_adreno_tz_data priv;
    u32 up[NUM_LEVELS], down[NUM_LEVELS], p_up[NUM_LEVELS], p_down[NUM_LEVELS];
    unsigned int index[NUM_LEVELS]; uint64_t ib[NUM_LEVELS];
};
static void fixture_init(struct fixture *f, u32 width)
{
    memset(f, 0, sizeof(*f)); for (unsigned int i = 0; i < NUM_LEVELS; i++) { f->up[i] = 1000; f->p_up[i] = 100; f->index[i] = i; }
    f->bus_profile.profile.get_dev_status = get_status; f->bus_profile.profile.max_state = NUM_LEVELS;
    f->bus_profile.profile.freq_table = freq_table;
    f->bus_profile.private_data = &f->priv;
    f->priv.bus.num = NUM_LEVELS; f->priv.bus.max = 100; f->priv.bus.width = width;
    f->priv.bus.up = f->up; f->priv.bus.down = f->down; f->priv.bus.p_up = f->p_up;
    f->priv.bus.p_down = f->p_down; f->priv.bus.index = f->index; f->priv.bus.ib = f->ib;
    f->df.profile = &f->bus_profile.profile; f->df.data = &f->priv;
    sample_result = 0; sample_xstats = (struct xstats){ 0, 0, 0 };
}
static void set_sample(unsigned long total_time, unsigned long busy_time,
                       unsigned int level, u64 ram_time, u64 ram_wait, int mod)
{
    sample_stats = (struct devfreq_dev_status){ total_time, busy_time, freq_table[level], NULL };
    sample_xstats = (struct xstats){ ram_time, ram_wait, mod };
}
"""
CASES = r"""
static void assert_cleared(struct fixture *f)
{ assert(!f->priv.bus.total_time && !f->priv.bus.gpu_time && !f->priv.bus.ram_time && !f->priv.bus.ram_wait); }
static void case_zero_ram_time(void)
{
    struct fixture f; unsigned long freq = 0;
    fixture_init(&f, 8);
    f.bus_profile.ab_mbytes = 0xdeadUL; f.bus_profile.percent_ab = 777;
    set_sample(100000, 90000, 0, 0, 0, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(freq == freq_table[0] && !f.bus_profile.flag && !f.bus_profile.ab_mbytes && f.bus_profile.percent_ab == 777);
    assert_cleared(&f);
    f.bus_profile.ab_mbytes = 0xbeefUL;
    set_sample(100000, 90000, 0, 0, 1000, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(freq == freq_table[0] && !f.bus_profile.flag && !f.bus_profile.ab_mbytes && f.bus_profile.percent_ab == 777);
    assert_cleared(&f);
}
static void case_total_time_wrap(void)
{
    struct fixture f; unsigned long freq = 0;
    unsigned long total = (unsigned long)(1ULL << 32);
    fixture_init(&f, 8);
    f.bus_profile.ab_mbytes = 0xdeadUL; f.bus_profile.percent_ab = 777;
    set_sample(total, (unsigned long)(1ULL << 31), 0, 100000, 50000, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(freq == freq_table[0] && !f.bus_profile.flag && !f.bus_profile.ab_mbytes && f.bus_profile.percent_ab == 777);
    assert_cleared(&f);
}
static void case_high_watermark(void)
{
    struct fixture f; unsigned long freq = 0;
    fixture_init(&f, 8); f.priv.bus.max = 1;
    f.p_up[0] = 80; f.p_up[1] = 60; f.p_up[2] = 70; f.p_up[3] = 100;
    f.p_down[1] = 20; f.p_down[2] = 40; f.p_down[3] = 60;
    f.bus_profile.ab_mbytes = 0xdeadUL; f.bus_profile.percent_ab = 777;
    set_sample(60000, 50000, 0, 120000, 0, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(freq == freq_table[0]);
    assert(f.bus_profile.flag == DEVFREQ_FLAG_FAST_HINT && f.priv.bus.max == 2);
    assert(f.up[0] == 1 && f.up[1] == 1 && f.up[2] == 1 && f.up[3] == 2);
    assert(f.down[0] == 0 && f.down[1] == 0 && f.down[2] == 0 && f.down[3] == 1);
    assert(f.bus_profile.ab_mbytes == 160 && f.bus_profile.percent_ab == 777);
    assert_cleared(&f);
}
static void case_normal_fast_ab(void)
{
    struct fixture f; unsigned long freq = 0;
    fixture_init(&f, 8); f.priv.bus.max = 500; f.up[0] = 499;
    f.bus_profile.ab_mbytes = 0xdeadUL; f.bus_profile.percent_ab = 777;
    set_sample(100000, 80000, 0, 40000000, 0, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(freq == freq_table[0] && f.bus_profile.flag == DEVFREQ_FLAG_FAST_HINT);
    assert(f.bus_profile.ab_mbytes == 3200 && f.bus_profile.percent_ab == 777);
    assert_cleared(&f);
}
static void case_normal_slow(void)
{
    struct fixture f; unsigned long freq = 0;
    fixture_init(&f, 8); f.priv.bus.max = 100; f.up[1] = 100; f.down[1] = 10;
    f.bus_profile.ab_mbytes = 0xdeadUL; f.bus_profile.percent_ab = 777;
    set_sample(100000, 0, 1, 50000, 0, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(freq == freq_table[1] && f.bus_profile.flag == DEVFREQ_FLAG_SLOW_HINT);
    assert(f.bus_profile.ab_mbytes == 0 && f.bus_profile.percent_ab == 777);
    assert_cleared(&f);
}
static void case_percent_ab(void)
{
    struct fixture f; unsigned long freq = 0;
    fixture_init(&f, 0); f.priv.bus.max = 500; f.up[0] = 100;
    f.bus_profile.ab_mbytes = 0xbeefUL; f.bus_profile.percent_ab = 0xdeadUL;
    set_sample(100000, 80000, 0, 40000000, 0, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(f.bus_profile.flag == DEVFREQ_FLAG_FAST_HINT && f.bus_profile.percent_ab == 100 && f.bus_profile.ab_mbytes == 0xbeefUL);
    assert_cleared(&f);
    f.bus_profile.flag = 0; set_sample(100000, 80000, 0, 20000000, 0, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(f.bus_profile.flag == DEVFREQ_FLAG_FAST_HINT && f.bus_profile.percent_ab == 50 && f.bus_profile.ab_mbytes == 0xbeefUL);
    assert_cleared(&f);
}
static void case_wait_active_fast(void)
{
    struct fixture f; unsigned long freq = 0;
    fixture_init(&f, 8); f.priv.bus.max = 500;
    f.bus_profile.ab_mbytes = 0xdeadUL; f.bus_profile.percent_ab = 777;
    set_sample(100000, 80000, 0, 100000, 100000, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(freq == freq_table[0] && f.bus_profile.flag == DEVFREQ_FLAG_FAST_HINT);
    assert(f.bus_profile.ab_mbytes == 160 && f.bus_profile.percent_ab == 777);
    assert_cleared(&f);
}
static void case_ram_time_wrap(void)
{
    struct fixture f; unsigned long freq = 0;
    fixture_init(&f, 8); f.priv.bus.max = 100;
    f.bus_profile.ab_mbytes = 0xdeadUL; f.bus_profile.percent_ab = 777;
    set_sample(100000, 80000, 0, 1ULL << 32, 50000, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(freq == freq_table[0] && !f.bus_profile.flag && !f.bus_profile.ab_mbytes && f.bus_profile.percent_ab == 777);
    assert_cleared(&f);
}
static void case_sub_long_floor(void)
{
    struct fixture f; unsigned long freq = 0;
    fixture_init(&f, 8); f.priv.bus.max = 100; f.up[0] = 1000;
    f.bus_profile.flag = 0x42; f.bus_profile.ab_mbytes = 0xbeefUL;
    f.bus_profile.percent_ab = 777;
    set_sample(20000, 1000, 0, 500, 100, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(freq == freq_table[0] && f.priv.bus.total_time == 20000 && f.priv.bus.gpu_time == 1000 && f.priv.bus.ram_time == 500 && f.priv.bus.ram_wait == 100);
    assert(f.bus_profile.flag == 0x42 && f.bus_profile.ab_mbytes == 0xbeefUL && f.bus_profile.percent_ab == 777);
    set_sample(20000, 2000, 1, 700, 200, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(freq == freq_table[1] && f.priv.bus.total_time == 40000 && f.priv.bus.gpu_time == 3000 && f.priv.bus.ram_time == 1200 && f.priv.bus.ram_wait == 300);
    assert(f.bus_profile.flag == 0x42 && f.bus_profile.ab_mbytes == 0xbeefUL);
    set_sample(10000, 500, 0, 1000, 0, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(freq == freq_table[0] && f.bus_profile.flag == 0x42 && !f.bus_profile.ab_mbytes && f.bus_profile.percent_ab == 777);
    assert_cleared(&f);
}
static void case_suspend_reset(void)
{
    struct fixture f; unsigned long freq = 0;
    fixture_init(&f, 8);
    for (unsigned int i = 0; i < NUM_LEVELS; i++) f.up[i] = 5000;
    f.priv.bus.total_time = 200000; f.priv.bus.gpu_time = 100000;
    f.priv.bus.ram_time = 100000; f.priv.bus.ram_wait = 80000;
    f.df.previous_freq = freq_table[0];
    f.bus_profile.ab_mbytes = 0xdeadUL; f.bus_profile.percent_ab = 777;
    assert(devfreq_gpubw_event_handler(&f.df, DEVFREQ_GOV_SUSPEND, NULL) == 0);
    assert(f.df.lock.locked == 0);
    assert_cleared(&f);
    /* Stale ram_wait above would raise a spurious FAST_HINT here. */
    set_sample(100000, 80000, 0, 20000, 0, 0);
    assert(devfreq_gpubw_get_target(&f.df, &freq) == 0);
    assert(freq == freq_table[0] && !f.bus_profile.flag && !f.bus_profile.ab_mbytes && f.bus_profile.percent_ab == 777);
    assert_cleared(&f);
}
int main(int argc, char **argv)
{
    static const struct { const char *name; void (*fn)(void); } cases[] = {
        { "zero_ram_time", case_zero_ram_time },
        { "total_time_wrap", case_total_time_wrap },
        { "high_watermark", case_high_watermark },
        { "normal_fast_ab", case_normal_fast_ab },
        { "normal_slow", case_normal_slow },
        { "percent_ab", case_percent_ab },
        { "sub_long_floor", case_sub_long_floor },
        { "suspend_reset", case_suspend_reset },
        { "wait_active_fast", case_wait_active_fast },
        { "ram_time_wrap", case_ram_time_wrap },
    };
    if (argc != 2) return 2;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        if (!strcmp(argv[1], cases[i].name)) { cases[i].fn(); return 0; }
    return 2;
}
"""
