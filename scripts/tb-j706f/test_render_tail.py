# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the real TB-J706F render gate extracted from tune.c."""
from pathlib import Path
from tempfile import TemporaryDirectory
import subprocess
import unittest
SOURCE_PATH = Path(__file__).resolve().parents[2] / "kernel/sched/tune.c"
def extract_render_helpers(source):
    start = source.index("#ifdef CONFIG_TB_J706F_RENDER_WALT",
                         source.index("int schedtune_cpu_boost("))
    end = source.index("\n#endif", start) + len("\n#endif")
    return source[start:end]
class RenderTail(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        body = extract_render_helpers(SOURCE_PATH.read_text())
        cls.tmp = TemporaryDirectory()
        cls.binary = Path(cls.tmp.name) / "render_gate"
        subprocess.run(
            ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=undefined", "-fno-sanitize-recover=all",
             "-x", "c", "-", "-o", str(cls.binary)],
            input=STUB + body + TESTS, text=True, check=True)
    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()
    def check(self, case):
        subprocess.run([str(self.binary), case], check=True)
    def test_arming(self):
        self.check("arming")
    def test_corroborated_placement(self):
        self.check("corroboration")
    def test_running_little_rescue(self):
        self.check("running")
    def test_direct_ui_wake(self):
        self.check("direct")
    def test_rejections(self):
        self.check("rejections")
    def test_art_boost(self):
        self.check("art")
STUB = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CONFIG_TB_J706F_RENDER_WALT 1
typedef uint64_t u64; typedef uint32_t u32; typedef int32_t pid_t;
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, y) ((x) = (y))
#define smp_wmb() do { } while (0)
#define smp_rmb() do { } while (0)
#define NSEC_PER_MSEC 1000000LL
#define NSEC_PER_USEC 1000LL
#define TASK_RUNNING 0
#define TASK_INTERRUPTIBLE 1
#define TASK_WAKING 0x0200
#define PF_KTHREAD 0x00200000
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); \
} } while (0)
static u64 now = 1000000000ULL, boot = 2000000000ULL;
static u64 sched_ktime_clock(void) { return now; }
static u64 ktime_get_boot_fast_ns(void) { return boot; }
static unsigned int walt_disabled;
struct schedtune {
    u64 render_until, interact_until, ui_render_mark, rt_render_mark;
    int boost, colocate, prefer_idle, sched_boost_enabled;
};
struct task_struct {
    int state, flags, cpu; char comm[16]; pid_t tgid;
    struct task_struct *group_leader; u64 last_sleep_ts, last_wake_ts;
    struct { unsigned int curr_window, prev_window; } ravg;
    struct { u64 sum_exec_runtime, prev_sum_exec_runtime; int on_rq; } se;
};
static struct task_struct *current;
static bool task_context = true;
static bool in_task(void) { return task_context; }
static int task_cpu(const struct task_struct *p) { return p->cpu; }
static bool is_min_capacity_cpu(int cpu) { return cpu < 6; }
"""
TESTS = r"""
static void reset_time(void) { now = 1000000000ULL; boot = 2000000000ULL; walt_disabled = 0; }
static struct schedtune make_st(int col)
{
    struct schedtune st = { 0 };
    st.colocate = st.prefer_idle = st.sched_boost_enabled = col;
    return st;
}
static void init_common(struct task_struct *p, const char *comm, pid_t tgid)
{
    memset(p, 0, sizeof(*p));
    CHECK(strlen(comm) < sizeof(p->comm));
    strcpy(p->comm, comm);
    p->state = TASK_WAKING; p->tgid = tgid;
    p->last_sleep_ts = now - 10 * NSEC_PER_MSEC;
    p->ravg.prev_window = 1500000U; p->ravg.curr_window = 1000000U;
}
static void init_ui(struct task_struct *p, pid_t tgid)
{ init_common(p, "com.example.app", tgid); p->group_leader = p; }
static void init_render(struct task_struct *p, struct task_struct *leader, pid_t tgid)
{ init_common(p, "RenderThread", tgid); p->group_leader = leader; }
static void set_work(struct task_struct *p, u64 work_ns)
{
    p->ravg.prev_window = (unsigned int)(work_ns / 2);
    p->ravg.curr_window = (unsigned int)(work_ns - work_ns / 2);
}
static void pair(struct schedtune *st, struct task_struct *ui,
                 struct task_struct *rt, pid_t tgid)
{
    reset_time(); *st = make_st(1); init_ui(ui, tgid); init_render(rt, ui, tgid);
    current = NULL; task_context = true;
    set_work(ui, 3000 * NSEC_PER_USEC); set_work(rt, 3000 * NSEC_PER_USEC);
}
static void tap(struct schedtune *st, int boost)
{ st->boost = boost; update_render_tail(st, 0); st->boost = 0; }
static void setup_ind(struct schedtune *st, struct task_struct *ui, struct task_struct *rt)
{
    pair(st, ui, rt, 400); tap(st, 15);
    boot += 10 * NSEC_PER_MSEC; CHECK(!render_tail_active(st, ui));
    boot += 10 * NSEC_PER_MSEC;
}
static void check_mark(u64 mark, pid_t tgid, u64 at_boot)
{
    u64 tick = (at_boot >> 10) & RENDER_MARK_TICK_MASK;
    CHECK(tick && mark == pack_render_mark(tgid, tick));
    CHECK((pid_t)(mark >> RENDER_MARK_SHIFT) == tgid);
    CHECK((mark & RENDER_MARK_TICK_MASK) == tick);
}
static void test_arming(void)
{
    struct schedtune st; struct task_struct ui, rt; u64 interact, tail;
    pair(&st, &ui, &rt, 100); tap(&st, 1);
    CHECK(st.interact_until == boot + 1500 * NSEC_PER_MSEC);
    CHECK(st.render_until == boot + 180 * NSEC_PER_MSEC && render_tail_active(&st, &ui));
    pair(&st, &ui, &rt, 100); st.boost = 1; update_render_tail(&st, 10);
    CHECK(st.render_until == boot + 180 * NSEC_PER_MSEC);
    CHECK(st.interact_until == boot + 1500 * NSEC_PER_MSEC);
    interact = st.interact_until; tail = st.render_until;
    boot += 50 * NSEC_PER_MSEC; st.boost = 10; update_render_tail(&st, 0);
    CHECK(st.interact_until == interact && st.render_until == tail && render_tail_active(&st, &ui));
    pair(&st, &ui, &rt, 100); tap(&st, 15);
    CHECK(st.interact_until == boot + 1500 * NSEC_PER_MSEC && !st.render_until && !render_tail_active(&st, &ui));
    boot += 10 * NSEC_PER_MSEC; CHECK(!render_tail_active(&st, &ui));
    boot += 10 * NSEC_PER_MSEC; CHECK(render_tail_active(&st, &rt) && !st.render_until);
    pair(&st, &ui, &rt, 100); tap(&st, 10);
    CHECK(!st.render_until && !st.interact_until && !render_tail_active(&st, &ui));
    pair(&st, &ui, &rt, 100); update_render_tail(&st, 10);
    CHECK(!st.render_until && !st.interact_until);
    for (int b = 20; b <= 30; b += 10) {
        pair(&st, &ui, &rt, 100); tap(&st, b);
        CHECK(!st.render_until && st.interact_until == boot + 1500 * NSEC_PER_MSEC);
        CHECK(!render_tail_active(&st, &ui));
    }
    pair(&st, &ui, &rt, 100); tap(&st, 1); CHECK(st.render_until);
    st.boost = 0; update_render_tail(&st, 15); CHECK(!st.render_until);
    st.render_until = boot + 180 * NSEC_PER_MSEC; update_render_tail(&st, 1);
    CHECK(!st.render_until);
    pair(&st, &ui, &rt, 100); st.colocate = 0;
    tap(&st, 15); CHECK(!st.render_until && !st.interact_until);
    tap(&st, 1); CHECK(!st.render_until && !st.interact_until);
    st.render_until = boot + 180 * NSEC_PER_MSEC; update_render_tail(&st, 15);
    CHECK(!st.render_until);
    st.render_until = boot + 180 * NSEC_PER_MSEC; update_render_tail(&st, 1);
    CHECK(!st.render_until);
}
static void test_corroboration(void)
{
    struct schedtune st; struct task_struct ui, rt; u64 until, tick;
    pair(&st, &ui, &rt, 200); tap(&st, 1); until = st.render_until;
    boot = until - 10 * NSEC_PER_MSEC;
    CHECK(render_tail_active(&st, &ui)); check_mark(st.ui_render_mark, 200, boot);
    boot = until - 5 * NSEC_PER_MSEC;
    CHECK(render_tail_active(&st, &rt)); check_mark(st.rt_render_mark, 200, boot);
    boot = until;
    CHECK(render_tail_active(&st, &ui) && render_tail_active(&st, &rt) && st.render_until == until);
    check_mark(st.ui_render_mark, 200, boot); check_mark(st.rt_render_mark, 200, boot);
    pair(&st, &ui, &rt, 300); tap(&st, 15);
    boot += 10 * NSEC_PER_MSEC;
    CHECK(!render_tail_active(&st, &ui)); check_mark(st.ui_render_mark, 300, boot);
    boot += 20 * NSEC_PER_MSEC;
    CHECK(render_tail_active(&st, &rt)); check_mark(st.rt_render_mark, 300, boot);
    pair(&st, &ui, &rt, 301); tap(&st, 15);
    boot += 10 * NSEC_PER_MSEC;
    CHECK(!render_tail_active(&st, &rt)); check_mark(st.rt_render_mark, 301, boot);
    boot += 20 * NSEC_PER_MSEC;
    CHECK(render_tail_active(&st, &ui)); check_mark(st.ui_render_mark, 301, boot);
    for (int stale = 0; stale <= 1; stale++) {
        pair(&st, &ui, &rt, 302 + stale); tap(&st, 15);
        tick = (boot >> 10) + 1; boot = tick << 10;
        CHECK(!render_tail_active(&st, &ui));
        boot = (tick + RENDER_CORROBORATE_TICKS + stale) << 10;
        CHECK(!!render_tail_active(&st, &rt) == !stale);
        if (!stale) CHECK(!st.render_until);
    }
    pair(&st, &ui, &rt, 310); tap(&st, 15); until = st.interact_until;
    boot += 1400 * NSEC_PER_MSEC; CHECK(boot < until && !render_tail_active(&st, &ui));
    boot += 10 * NSEC_PER_MSEC; CHECK(render_tail_active(&st, &rt) && st.interact_until == until);
    pair(&st, &ui, &rt, 311); tap(&st, 15); until = st.interact_until;
    boot = until; CHECK(!render_tail_active(&st, &ui));
    boot = until + 5000 * NSEC_PER_MSEC; CHECK(!render_tail_active(&st, &rt));
    CHECK(!pack_render_mark(0, 1) && !pack_render_mark(1, 0));
    CHECK(!pack_render_mark((pid_t)(1U << 22), 1));
    CHECK(pack_render_mark((pid_t)((1U << 22) - 1), 1) ==
          (((u64)((1U << 22) - 1) << 42) | 1ULL));
    CHECK(pack_render_mark(1, (1ULL << 42) - 1) ==
          ((1ULL << 42) | ((1ULL << 42) - 1)));
    pair(&st, &ui, &rt, (pid_t)(RENDER_MARK_MAX_TGID - 1)); tap(&st, 15);
    boot += 10 * NSEC_PER_MSEC; CHECK(!render_tail_active(&st, &ui));
    check_mark(st.ui_render_mark, (pid_t)(RENDER_MARK_MAX_TGID - 1), boot);
    boot += 10 * NSEC_PER_MSEC; CHECK(render_tail_active(&st, &rt));
    pair(&st, &ui, &rt, (pid_t)RENDER_MARK_MAX_TGID); tap(&st, 15);
    boot += 10 * NSEC_PER_MSEC; CHECK(!render_tail_active(&st, &ui) && !st.ui_render_mark);
    boot += 10 * NSEC_PER_MSEC; CHECK(!render_tail_active(&st, &rt) && !st.rt_render_mark);
    ui.tgid = rt.tgid = (pid_t)(RENDER_MARK_MAX_TGID + 5); boot += 10 * NSEC_PER_MSEC;
    CHECK(!render_tail_active(&st, &ui) && !render_tail_active(&st, &rt));
}
static void setup_running(struct schedtune *st, struct task_struct *ui, struct task_struct *rt)
{
    pair(st, ui, rt, 320); tap(st, 1);
    boot = st->render_until - 1;
    st->ui_render_mark = pack_render_mark(ui->tgid, (boot >> 10) - 1);
    st->rt_render_mark = pack_render_mark(rt->tgid, (boot >> 10) - 2);
    CHECK(st->interact_until > st->render_until);
    ui->state = rt->state = TASK_RUNNING;
    ui->last_wake_ts = rt->last_wake_ts = now - 8 * NSEC_PER_MSEC;
    ui->se.prev_sum_exec_runtime = rt->se.prev_sum_exec_runtime = 100 * NSEC_PER_MSEC;
    ui->se.sum_exec_runtime = rt->se.sum_exec_runtime = 108 * NSEC_PER_MSEC;
    ui->se.on_rq = rt->se.on_rq = 1;
    current = rt;
}
#define REJECT_RUNNING(stmt) do { \
    setup_running(&st, &ui, &rt); stmt; CHECK(!render_tail_active(&st, &rt)); \
} while (0)
static void test_running(void)
{
    struct schedtune st, before; struct task_struct ui, rt;
    setup_running(&st, &ui, &rt); before = st;
    for (int i = 0; i < 2; i++) {
        current = i ? &ui : &rt;
        current->last_sleep_ts = current->last_wake_ts = 0;
        task_context = false;
        set_work(current, 0);
        CHECK(render_tail_active(&st, current));
        CHECK(st.render_until == before.render_until && st.interact_until == before.interact_until);
        CHECK(st.ui_render_mark == before.ui_render_mark && st.rt_render_mark == before.rt_render_mark);
        task_context = true;
        CHECK(render_tail_active(&st, current));
        set_work(current, 2500 * NSEC_PER_USEC);
        CHECK(render_tail_active(&st, current));
        CHECK(st.render_until == before.render_until && st.interact_until == before.interact_until);
        CHECK(st.ui_render_mark == before.ui_render_mark && st.rt_render_mark == before.rt_render_mark);
    }
    st.ui_render_mark = st.rt_render_mark = 0;
    task_context = true;
    for (int i = 0; i < 2; i++) {
        current = i ? &ui : &rt;
        CHECK(render_tail_active(&st, current));
        CHECK(!st.ui_render_mark && !st.rt_render_mark);
    }
    REJECT_RUNNING(current = &ui);
    REJECT_RUNNING(rt.se.on_rq = 0);
    REJECT_RUNNING(rt.cpu = 6);
    REJECT_RUNNING(boot = st.render_until);
    REJECT_RUNNING(st.render_until = 0);
    REJECT_RUNNING((rt.last_wake_ts = now - 20 * NSEC_PER_MSEC,
                    set_work(&rt, 3000 * NSEC_PER_USEC),
                    rt.se.sum_exec_runtime =
                        rt.se.prev_sum_exec_runtime + 8 * NSEC_PER_MSEC - 1));
    REJECT_RUNNING(rt.se.sum_exec_runtime = rt.se.prev_sum_exec_runtime - 1);
    REJECT_RUNNING(rt.se.sum_exec_runtime = rt.se.prev_sum_exec_runtime = 0);
    REJECT_RUNNING(strcpy(rt.comm, "VideoThread"));
    REJECT_RUNNING(rt.flags |= PF_KTHREAD);
    REJECT_RUNNING(st.colocate = 0);
    REJECT_RUNNING(st.prefer_idle = 0);
    REJECT_RUNNING(st.sched_boost_enabled = 0);
    REJECT_RUNNING(walt_disabled = 1);
    setup_running(&st, &ui, &rt); rt.state = TASK_INTERRUPTIBLE;
    CHECK(!render_tail_active(&st, &rt));
    setup_running(&st, &ui, &rt); ui.state = TASK_INTERRUPTIBLE; current = &ui;
    CHECK(!render_tail_active(&st, &ui));
}
#define REJECT_DIRECT(stmt) do { \
    pair(&st, &ui, &rt, 330); tap(&st, 15); current = &ui; \
    stmt; CHECK(!render_tail_active(&st, &rt)); \
} while (0)
static void test_direct(void)
{
    struct schedtune st; struct task_struct ui, rt, other;
    pair(&st, &ui, &rt, 330); tap(&st, 15); current = &ui;
    rt.last_sleep_ts = now - 40 * NSEC_PER_MSEC;
    CHECK(!st.render_until && !st.ui_render_mark && render_tail_active(&st, &rt));
    check_mark(st.rt_render_mark, 330, boot);
    CHECK(!st.render_until && !st.ui_render_mark);
    boot += 10 * NSEC_PER_MSEC; current = &rt;
    CHECK(render_tail_active(&st, &ui));
    check_mark(st.ui_render_mark, 330, boot);
    pair(&st, &ui, &rt, 331); tap(&st, 15); current = &ui;
    set_work(&ui, 0); set_work(&rt, 3000 * NSEC_PER_USEC);
    rt.last_sleep_ts = now - 10 * NSEC_PER_MSEC;
    CHECK(!st.render_until && !st.ui_render_mark && render_tail_active(&st, &rt));
    check_mark(st.rt_render_mark, 331, boot);
    REJECT_DIRECT(task_context = false);
    init_common(&other, "Worker", 330); other.group_leader = &ui;
    REJECT_DIRECT(current = &other);
    init_ui(&other, 331);
    REJECT_DIRECT(current = &other);
    REJECT_DIRECT(ui.tgid = 331);
    REJECT_DIRECT(ui.tgid = rt.tgid = 0);
    REJECT_DIRECT(set_work(&rt, 3000 * NSEC_PER_USEC - 1));
    REJECT_DIRECT(rt.last_sleep_ts = now - 40 * NSEC_PER_MSEC - 1);
    REJECT_DIRECT(boot = st.interact_until);
}
#define REJECT(stmt) do { \
    setup_ind(&st, &ui, &rt); stmt; CHECK(!render_tail_active(&st, &rt)); \
} while (0)
static void test_rejections(void)
{
    struct schedtune st; struct task_struct ui, rt, leader, other; u64 old;
    setup_ind(&st, &ui, &rt); CHECK(render_tail_active(&st, &rt));
    pair(&st, &ui, &rt, 406); tap(&st, 1);
    set_work(&rt, 2500 * NSEC_PER_USEC);
    CHECK(render_tail_active(&st, &rt));
    set_work(&rt, 2500 * NSEC_PER_USEC - 1);
    CHECK(!render_tail_active(&st, &rt));
    pair(&st, &ui, &rt, 406); tap(&st, 1);
    set_work(&rt, 3000 * NSEC_PER_USEC - 1);
    CHECK(render_tail_active(&st, &rt));
    CHECK(!st.ui_render_mark && !st.rt_render_mark);
    set_work(&rt, 3000 * NSEC_PER_USEC);
    rt.last_sleep_ts = now - 40 * NSEC_PER_MSEC;
    CHECK(render_tail_active(&st, &rt));
    rt.last_sleep_ts = now - 40 * NSEC_PER_MSEC - 1;
    CHECK(!render_tail_active(&st, &rt));
    REJECT(rt.tgid = 401);
    REJECT(boot = ((st.ui_render_mark & RENDER_MARK_TICK_MASK) +
                   RENDER_CORROBORATE_TICKS + 1) << 10);
    REJECT(set_work(&rt, 3000 * NSEC_PER_USEC - 1));
    REJECT(set_work(&rt, 2500 * NSEC_PER_USEC - 1));
    REJECT(rt.last_sleep_ts = 0); REJECT(rt.last_sleep_ts = now + 1);
    REJECT(rt.last_sleep_ts = now - 40 * NSEC_PER_MSEC - 1);
    REJECT(rt.flags |= PF_KTHREAD); REJECT(rt.state = 0);
    REJECT(st.colocate = 0); REJECT(st.prefer_idle = 0);
    REJECT(st.sched_boost_enabled = 0); REJECT(walt_disabled = 1);
    REJECT(st.interact_until = 0);
    setup_ind(&st, &ui, &rt);
    for (int i = 0; i < 2; i++) {
        boot += 10 * NSEC_PER_MSEC; CHECK(!render_tail_active(&st, &ui));
    }
    pair(&st, &ui, &rt, 402); tap(&st, 15);
    for (int i = 0; i < 2; i++) {
        boot += 10 * NSEC_PER_MSEC; CHECK(!render_tail_active(&st, &rt));
    }
    setup_ind(&st, &ui, &rt);
    boot = st.interact_until - 10 * NSEC_PER_MSEC; CHECK(!render_tail_active(&st, &ui));
    boot += NSEC_PER_MSEC; CHECK(render_tail_active(&st, &rt));
    boot = st.interact_until; CHECK(!render_tail_active(&st, &ui) && !render_tail_active(&st, &rt));
    setup_ind(&st, &ui, &rt); old = st.interact_until; boot = old + 5000 * NSEC_PER_MSEC;
    CHECK(!render_tail_active(&st, &rt));
    tap(&st, 30); CHECK(st.interact_until == boot + 1500 * NSEC_PER_MSEC && !st.render_until);
    boot += 10 * NSEC_PER_MSEC; CHECK(!render_tail_active(&st, &ui));
    boot += NSEC_PER_MSEC; CHECK(render_tail_active(&st, &rt));
    pair(&st, &ui, &rt, 403); set_work(&ui, 3000 * NSEC_PER_USEC - 1); tap(&st, 15);
    boot += 10 * NSEC_PER_MSEC; CHECK(!render_tail_active(&st, &ui) && !st.ui_render_mark);
    boot += 10 * NSEC_PER_MSEC; CHECK(!render_tail_active(&st, &rt));
    setup_ind(&st, &ui, &rt);
    init_common(&leader, "com.example.app", 404); leader.group_leader = &leader;
    init_common(&other, "ComponentLayout", 404); other.group_leader = &leader;
    set_work(&other, 3000 * NSEC_PER_USEC); CHECK(!render_tail_active(&st, &other));
    pair(&st, &ui, &rt, 405); init_common(&other, "VideoThread", 405); other.group_leader = &ui;
    set_work(&other, 3000 * NSEC_PER_USEC); tap(&st, 1);
    CHECK(!render_tail_active(&st, &other));
}
static void check_boost(const char *comm, bool leader, bool kthread, bool col, bool exempt)
{
    static const int low[] = { 15, 10, 1 }, high[] = { 16, 20, 30 };
    struct schedtune st = make_st(col); struct task_struct lt, p;
    reset_time(); init_common(&lt, "com.example.app", 500); lt.group_leader = &lt;
    init_common(&p, comm, 500); p.group_leader = leader ? &p : &lt;
    if (kthread) p.flags |= PF_KTHREAD;
    for (size_t i = 0; i < sizeof(low) / sizeof(low[0]); i++)
        CHECK(adjust_render_task_boost(&st, &p, low[i]) == ((exempt && col) ? 0 : low[i]));
    for (size_t i = 0; i < sizeof(high) / sizeof(high[0]); i++)
        CHECK(adjust_render_task_boost(&st, &p, high[i]) == high[i]);
}
static void test_art_boost(void)
{
    static const struct { const char *comm; bool exempt; } names[] = {
        { "Jit thread pool", true }, { "Profile Saver", true },
        { "HeapTaskDaemon", false }, { "FinalizerDaemon", false },
        { "RenderThread", false }, { "ComponentLayout", false },
        { "Profile Save", false }, { "Profile Saver2", false },
    };
    struct schedtune st; struct task_struct ui, leader, jit;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        check_boost(names[i].comm, false, false, true, names[i].exempt);
    check_boost("Jit thread pool", true, false, true, false);
    check_boost("Profile Saver", true, false, true, false);
    check_boost("Jit thread pool", false, true, true, false);
    check_boost("Jit thread pool", false, false, false, false);
    reset_time(); st = make_st(1); init_ui(&ui, 501);
    set_work(&ui, 3000 * NSEC_PER_USEC); tap(&st, 1);
    CHECK(adjust_render_task_boost(&st, &ui, 0) == 1);
    init_common(&leader, "com.example.app", 502); leader.group_leader = &leader;
    init_common(&jit, "Jit thread pool", 502); jit.group_leader = &leader;
    set_work(&jit, 3000 * NSEC_PER_USEC);
    CHECK(adjust_render_task_boost(&st, &jit, 0) == 0);
    st = make_st(1);
    CHECK(adjust_render_task_boost(&st, &ui, 0) == 0);
    CHECK(adjust_render_task_boost(&st, &jit, 0) == 0);
}
int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "arming")) test_arming();
    else if (!strcmp(argv[1], "corroboration")) test_corroboration();
    else if (!strcmp(argv[1], "running")) test_running();
    else if (!strcmp(argv[1], "direct")) test_direct();
    else if (!strcmp(argv[1], "rejections")) test_rejections();
    else if (!strcmp(argv[1], "art")) test_art_boost();
    else return 2;
    return 0;
}
"""
