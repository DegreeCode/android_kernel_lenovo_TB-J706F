# SPDX-License-Identifier: GPL-2.0-only
"""Run schedutil's target selection against a small synthetic cpufreq policy."""
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory
import unittest


SOURCE = Path(__file__).resolve().parents[2] / "kernel/sched/cpufreq_schedutil.c"


def function(source, name):
    pos = re.search(rf"^static (?:bool|void|unsigned int|unsigned long) {name}\(", source, re.M).start()
    return source[pos:source.index("\n}", pos) + 2]


STUBS = r"""
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
typedef uint64_t u64;
typedef int64_t s64;
struct cpufreq_policy {
    struct { unsigned int max_freq; } cpuinfo;
    unsigned int cur, min, max, cpus;
    bool fast_switch_enabled;
};
struct sugov_policy {
    struct cpufreq_policy *policy;
    struct { bool pl; unsigned int hispeed_freq, hispeed_load; } *tunables;
    unsigned int next_freq, cached_raw_freq;
    unsigned long max, hispeed_util, avg_cap;
    u64 last_freq_update_time, last_ws;
    s64 up_rate_delay_ns, down_rate_delay_ns, min_rate_limit_ns;
    bool work_in_progress, need_freq_update;
};
struct update_util_data { int unused; };
struct sugov_cpu {
    struct update_util_data update_util;
    struct sugov_policy *sg_policy;
    struct { unsigned long nl, pl, prev_window_util; u64 ws; } walt_load;
    u64 group_demand;
    unsigned long util, max;
    unsigned int cpu, flags, iowait_boost;
    bool iowait_boost_pending;
    u64 last_update;
} cpus[2];
static unsigned long demand[2];
static bool busy_cpu, fail, sysctl_sched_use_walt_cpu_util, walt_disabled;
static struct rq { u64 window_start; struct { u64 prev_runnable_sum; } grp_time; } runqueues[2];
static int test_sched_load_boost[2];
static unsigned int walt_cpu_util_freq_divisor = 1953100;
static int queued;
static const unsigned int stale_ns = 22500000;
#define TARGET_LOAD 80
#define NL_RATIO 75
#define SCHED_CPUFREQ_INTERCLUSTER_MIG 8
#define SCHED_CPUFREQ_RT_DL 1
#define SCHED_CPUFREQ_PL 2
#define SCHED_CPUFREQ_CONTINUE 4
#define container_of(h,t,m) ((t *)(h))
#define test_sugov_cpu cpus
#define per_cpu(name, i) test_##name[i]
#define cpu_rq(cpu) (&runqueues[cpu])
#define is_max_capacity_cpu(cpu) ((cpu) == 1)
#define for_each_cpu(i, n) for ((i) = 0; (i) < (n); (i)++)
#define arch_scale_freq_invariant() true
#define unlikely(x) (x)
#define cpufreq_can_do_remote_dvfs(p) true
#define use_pelt() (!sysctl_sched_use_walt_cpu_util || walt_disabled)
#define sugov_cpu_is_busy(c) busy_cpu
#define raw_spin_lock(...)
#define raw_spin_unlock(...)
#define sugov_track_cycles(...)
#define sugov_set_iowait_boost(...)
#define sugov_calc_avg_cap(...)
#define trace_sugov_util_update(...)
#define trace_sugov_next_freq(...)
#define trace_cpu_frequency(v,cpu) ((void)(v))
#define sugov_iowait_boost(...)
#define conservative_pl() false
#define max(a,b) ((a) > (b) ? (a) : (b))
#define irq_work_queue(arg) (queued++)
#define mult_frac(v,n,d) ((v) * (n) / (d))
static void sugov_get_util(unsigned long *util, unsigned long *max, int cpu)
{
    *max = 1000;
    *util = demand[cpu];
}
static unsigned int cpufreq_driver_resolve_freq(struct cpufreq_policy *p, unsigned int f)
{
    if (p->cpuinfo.max_freq == 2208000) {
        const unsigned int opp[] = {300000, 652800, 806400, 979200, 1094400,
            1209600, 1324800, 1555200, 1708800, 1843200, 1939200, 2169600, 2208000};
        for (int i = 0; i < sizeof(opp)/sizeof(opp[0]); ++i)
            if (opp[i] >= f) { f = opp[i]; break; }
    }
    return f < p->min ? p->min : f > p->max ? p->max : f;
}
static unsigned int cpufreq_driver_fast_switch(struct cpufreq_policy *p, unsigned int f)
{
    assert(f >= p->min && f <= p->max);
    return fail ? 0 : f;
}
"""

CASES = r"""
int main(void)
{
    struct cpufreq_policy p = { {2000000}, 300000, 300000, 2000000, 2, true };
    struct sugov_policy g = { .policy = &p, .next_freq = UINT_MAX,
        .up_rate_delay_ns = 500000, .down_rate_delay_ns = 20000000 };
    typeof(*g.tunables) tunables = {0};
    g.tunables = &tunables;
    cpus[0].sg_policy = cpus[1].sg_policy = &g;
    cpus[1].cpu = 1;

    // Same raw requests must be retried after their rate windows expire.
    sugov_update_single(&cpus[0].update_util, 1, 0);
    assert(g.next_freq == p.min);
    demand[0] = 800;
    sugov_update_single(&cpus[0].update_util, 500000, 0);
    assert(p.cur == p.min);
    sugov_update_single(&cpus[0].update_util, 500001, 0);
    assert(p.cur == p.max);
    demand[0] = 0;
    sugov_update_single(&cpus[0].update_util, 20500000, 0);
    assert(p.cur == p.max);
    busy_cpu = true;
    sugov_update_single(&cpus[0].update_util, 20500001, 0);
    assert(p.cur == p.max);
    busy_cpu = false;
    fail = true;
    sugov_update_single(&cpus[0].update_util, 20500002, 0);
    assert(g.last_freq_update_time == 500001 && g.next_freq == p.max);
    fail = false;
    sugov_update_single(&cpus[0].update_util, 20500003, 0);
    assert(p.cur == p.min);

    // Batched WALT samples must not consume the policy limit invalidation.
    g.min_rate_limit_ns = g.up_rate_delay_ns;
    g.need_freq_update = true;
    p.max = 1200000;
    demand[1] = 800;
    sugov_update_shared(&cpus[1].update_util, 20500005, SCHED_CPUFREQ_CONTINUE);
    assert(g.need_freq_update);
    sugov_update_shared(&cpus[0].update_util, 20500006, 0);
    assert(!g.need_freq_update && p.cur == p.max);
    cpus[1].iowait_boost = 100;
    cpus[1].iowait_boost_pending = true;
    sugov_update_shared(&cpus[0].update_util, 43000005, 0);
    assert(p.cur == p.max);
    sugov_update_shared(&cpus[0].update_util, 43000006, 0);
    assert(p.cur == p.min && !cpus[1].iowait_boost && !cpus[1].iowait_boost_pending);

    // Queued driver path still receives the clamped target.
    p.fast_switch_enabled = false;
    demand[0] = 800;
    sugov_update_shared(&cpus[0].update_util, 44000000, 0);
    assert(queued == 1 && g.work_in_progress && g.next_freq == p.max);

    // A zero capacity window must not make an idle sibling raise the policy.
    sysctl_sched_use_walt_cpu_util = true;
    g.avg_cap = 0;
    g.hispeed_util = 320;
    tunables.hispeed_load = 85;
    g.next_freq = UINT_MAX;
    cpus[0].last_update = cpus[1].last_update = 45000000;
    cpus[0].util = cpus[1].util = 0;
    assert(sugov_next_freq_shared(&cpus[0], 45000000) == p.min);
    cpus[0].util = 1;  // The 75% new-load threshold rounds to zero.
    assert(sugov_next_freq_shared(&cpus[0], 45000000) == 800000);
    cpus[0].util = 200;
    cpus[0].walt_load.nl = 150;
    assert(sugov_next_freq_shared(&cpus[0], 45000000) == p.max);
    // A stale new-load value alone cannot raise an otherwise idle policy.
    cpus[0].util = 0;
    g.avg_cap = 1;
    assert(sugov_next_freq_shared(&cpus[0], 45000000) == p.min);
    tunables.pl = true;
    cpus[1].walt_load.pl = 240;
    assert(sugov_next_freq_shared(&cpus[0], 45000000) == 600000);
    return 0;
}
"""

RENDER_CASES = r"""
int main(void)
{
    // A load vote is scoped to active floors and must go through the resolver.
    struct cpufreq_policy p = { {2208000}, 806400, 806400, 2208000, 2, true };
    struct sugov_policy g = { .policy = &p, .next_freq = UINT_MAX,
        .max = 1000, .avg_cap = 400, .last_ws = 20000000 };
    typeof(*g.tunables) tunables = { .hispeed_load = 85 };
    g.tunables = &tunables;
    sysctl_sched_use_walt_cpu_util = true;
    cpus[0] = (struct sugov_cpu) { .sg_policy = &g };
    cpus[1] = (struct sugov_cpu) { .sg_policy = &g, .cpu = 1 };
    cpus[1].walt_load.prev_window_util = 200;
    cpus[1].walt_load.ws = g.last_ws;
    runqueues[0].window_start = runqueues[1].window_start = g.last_ws;
    demand[0] = 0;
    demand[1] = 220;
    test_sched_load_boost[1] = -6;
    // 45% or 60% of the frequency-scaled previous window, rounded up.
    u64 tail = ((u64)400 * 45 * walt_cpu_util_freq_divisor + 9399) / 9400;
    u64 drag = ((u64)400 * 60 * walt_cpu_util_freq_divisor + 9399) / 9400;
    runqueues[1].grp_time.prev_runnable_sum = tail - 1;
    sugov_update_shared(&cpus[1].update_util, 50000000, 0);
    assert(p.cur == 806400);
    runqueues[1].grp_time.prev_runnable_sum = tail;
    cpus[1].walt_load.nl = 220; // Lower group threshold cannot engage NL-to-max.
    sugov_update_shared(&cpus[1].update_util, 50000001, 0);
    assert(p.cur == 1209600);
    p.min = 1209600;
    runqueues[1].grp_time.prev_runnable_sum = drag - 1;
    sugov_update_shared(&cpus[1].update_util, 50000002, 0);
    assert(p.cur == 1209600);
    runqueues[1].grp_time.prev_runnable_sum = drag;
    sugov_update_shared(&cpus[1].update_util, 50000003, 0);
    assert(p.cur == 1555200);
    // More work than the new vote already warrants a higher target.
    cpus[1].walt_load.nl = 0;
    demand[1] = 700;
    sugov_update_shared(&cpus[1].update_util, 50000004, 0);
    assert(p.cur == 1939200);
    demand[1] = 220;
    // Thermal cap and expiry of the HAL hint both apply immediately.
    p.max = 1324800;
    g.need_freq_update = true;
    sugov_update_shared(&cpus[1].update_util, 50000004, 0);
    assert(p.cur == 1324800);
    p.max = 2208000;
    p.min = 300000;
    g.need_freq_update = true;
    sugov_update_shared(&cpus[1].update_util, 50000005, 0);
    assert(p.cur == 652800);
    p.min = 979200; // Not an interaction vote.
    g.need_freq_update = true;
    sugov_update_shared(&cpus[1].update_util, 50000006, 0);
    assert(p.cur == 979200);
    // An older sibling, migration, disabled WALT or empty demand cannot lift the floor.
    p.min = 806400;
    g.need_freq_update = true;
    sugov_update_shared(&cpus[1].update_util, 50000006, SCHED_CPUFREQ_INTERCLUSTER_MIG);
    assert(p.cur == 806400);
    cpus[1].walt_load.ws = 1;
    sugov_update_shared(&cpus[1].update_util, 50000007, 0);
    assert(p.cur == 806400);
    cpus[1].walt_load.ws = g.last_ws;
    runqueues[1].window_start += 20000000;
    sugov_update_shared(&cpus[1].update_util, 50000008, 0);
    assert(p.cur == 806400);
    runqueues[1].window_start = g.last_ws;
    walt_disabled = true;
    sugov_update_shared(&cpus[1].update_util, 50000008, 0);
    assert(p.cur == 806400);
    walt_disabled = false;
    cpus[1].walt_load.prev_window_util = 0;
    sugov_update_shared(&cpus[1].update_util, 50000009, 0);
    assert(p.cur == 806400);
    cpus[1].walt_load.prev_window_util = 200;
    runqueues[1].grp_time.prev_runnable_sum = 0;
    sugov_update_shared(&cpus[1].update_util, 50000010, 0);
    assert(p.cur == 806400);
    runqueues[1].grp_time.prev_runnable_sum = drag;
    sugov_update_shared(&cpus[1].update_util, 50000011, SCHED_CPUFREQ_CONTINUE);
    sugov_update_shared(&cpus[0].update_util, 50000012, 0);
    assert(p.cur == 1209600);
    sugov_update_shared(&cpus[0].update_util, 73000012, 0);
    assert(p.cur == 806400);
    runqueues[0].grp_time.prev_runnable_sum = drag;
    cpus[0].walt_load.prev_window_util = 200;
    cpus[0].walt_load.ws = g.last_ws;
    demand[0] = 220;
    sugov_update_shared(&cpus[0].update_util, 73000013, 0);
    assert(p.cur == 806400);
    g.avg_cap = 0;
    sugov_update_single(&cpus[1].update_util, 73000014, 0);
    assert(p.cur == 806400);
    g.avg_cap = 400;
    sugov_update_single(&cpus[1].update_util, 73000015, 0);
    assert(p.cur == 1209600);
    demand[1] = 900;
    sugov_update_single(&cpus[1].update_util, 73000016, 0);
    assert(p.cur == p.max);
    g.need_freq_update = true;
    p.min = 300000;
    demand[1] = 0;
    sugov_update_single(&cpus[1].update_util, 73000017, 0);
    assert(p.cur == 300000);
    return 0;
}
"""


class SchedutilTest(unittest.TestCase):
    def test_predicted_load_defaults_off(self):
        core = SOURCE.with_name("core.c").read_text()
        walt = SOURCE.with_name("walt.c").read_text()
        self.assertIn("__read_mostly bool sched_predl = 0;", core.splitlines())
        self.assertIn('early_param("sched_predl", set_sched_predl);', walt.splitlines())
        # Fresh tunables are zeroed. Only a cached policy restores pl.
        source = SOURCE.read_text()
        self.assertIn("tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);", source)
        self.assertEqual(re.findall(r"\btunables->pl\s*=\s*([^;]+);", source), ["cached->pl"])

    def test_repeated_targets_sibling_expiry_and_empty_walt_window(self):
        self.run_cases(CASES)

    def test_interaction_group_load_and_policy_bounds(self):
        self.run_cases(RENDER_CASES)

    def run_cases(self, cases):
        source = SOURCE.read_text()
        functions = ("freq_to_util", "sugov_record_group_demand", "sugov_adjust_for_rendering",
                     "sugov_should_update_freq", "sugov_up_down_rate_limit",
                     "sugov_update_commit", "get_next_freq", "sugov_walt_adjust",
                     "sugov_update_single",
                     "sugov_next_freq_shared", "sugov_update_shared")
        code = STUBS + "\n".join(function(source, name) for name in functions) + cases
        with TemporaryDirectory() as tmp:
            binary = Path(tmp) / "schedutil"
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-x", "c",
                            "-", "-o", binary], input=code, text=True, check=True)
            subprocess.run([binary], cwd=tmp, check=True, timeout=5)
