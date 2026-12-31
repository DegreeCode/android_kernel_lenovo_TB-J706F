# SPDX-License-Identifier: GPL-2.0-only
"""Run schedutil's target selection against a small synthetic cpufreq policy."""
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory
import unittest


SOURCE = Path(__file__).resolve().parents[2] / "kernel/sched/cpufreq_schedutil.c"


def function(source, name):
    pos = re.search(rf"^static (?:bool|void|unsigned int) {name}\(", source, re.M).start()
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
    u64 last_freq_update_time;
    s64 up_rate_delay_ns, down_rate_delay_ns, min_rate_limit_ns;
    bool work_in_progress, need_freq_update;
};
struct update_util_data { int unused; };
struct sugov_cpu {
    struct update_util_data update_util;
    struct sugov_policy *sg_policy;
    struct { unsigned long nl, pl; } walt_load;
    unsigned long util, max;
    unsigned int cpu, flags, iowait_boost;
    bool iowait_boost_pending;
    u64 last_update;
} cpus[2];
static unsigned long demand[2];
static bool busy_cpu, fail, sysctl_sched_use_walt_cpu_util;
static int queued;
static const unsigned int stale_ns = 22500000;
#define TARGET_LOAD 80
#define NL_RATIO 75
#define SCHED_CPUFREQ_INTERCLUSTER_MIG 8
#define SCHED_CPUFREQ_RT_DL 1
#define SCHED_CPUFREQ_PL 2
#define SCHED_CPUFREQ_CONTINUE 4
#define container_of(h,t,m) ((t *)(h))
#define per_cpu(name, i) cpus[i]
#define for_each_cpu(i, n) for ((i) = 0; (i) < (n); (i)++)
#define arch_scale_freq_invariant() true
#define unlikely(x) (x)
#define cpufreq_can_do_remote_dvfs(p) true
#define use_pelt() true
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
#define freq_to_util(p,f) (f)
static void sugov_get_util(unsigned long *util, unsigned long *max, int cpu)
{
    *max = 1000;
    *util = demand[cpu];
}
static unsigned int cpufreq_driver_resolve_freq(struct cpufreq_policy *p, unsigned int f)
{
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


class SchedutilTest(unittest.TestCase):
    def test_repeated_targets_sibling_expiry_and_empty_walt_window(self):
        source = SOURCE.read_text()
        functions = ("sugov_should_update_freq", "sugov_up_down_rate_limit",
                     "sugov_update_commit", "get_next_freq", "sugov_walt_adjust",
                     "sugov_update_single",
                     "sugov_next_freq_shared", "sugov_update_shared")
        code = STUBS + "\n".join(function(source, name) for name in functions) + CASES
        with TemporaryDirectory() as tmp:
            binary = Path(tmp) / "schedutil"
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-x", "c",
                            "-", "-o", binary], input=code, text=True, check=True)
            subprocess.run([binary], cwd=tmp, check=True, timeout=5)
