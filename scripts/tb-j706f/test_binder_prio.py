# SPDX-License-Identifier: GPL-2.0-only
"""Exercise Binder node minimum priorities with and without RT inheritance."""
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import unittest


SOURCE = Path(__file__).resolve().parents[2] / "drivers/android/binder.c"


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index("\n}", start) + 2]


STUBS = r"""
#include <assert.h>
#include <stdbool.h>
enum { SCHED_NORMAL, SCHED_FIFO, SCHED_RR };
#define NICE_TO_PRIO(n) (120 + (n))
struct task_struct { unsigned int policy; int normal_prio; };
struct binder_priority { unsigned int sched_policy; int prio; };
struct binder_transaction {
    struct binder_priority priority, saved_priority;
    bool set_priority_called;
};
static void binder_set_priority(struct task_struct *task, struct binder_priority p)
{
    task->policy = p.sched_policy;
    task->normal_prio = p.prio;
}
"""

CASES = r"""
#define NORMAL(n) ((struct binder_priority){SCHED_NORMAL, NICE_TO_PRIO(n)})
static void check(struct binder_priority caller, bool inherit_rt,
                  struct binder_priority node, struct binder_priority expected)
{
    struct task_struct task = {SCHED_NORMAL, NICE_TO_PRIO(10)};
    struct binder_transaction t = {.priority = caller};
    binder_transaction_priority(&task, &t, node, inherit_rt);
    assert(t.set_priority_called);
    assert(t.saved_priority.sched_policy == SCHED_NORMAL &&
           t.saved_priority.prio == NICE_TO_PRIO(10));
    assert(task.policy == expected.sched_policy && task.normal_prio == expected.prio);
    binder_transaction_priority(&task, &t, (struct binder_priority){SCHED_FIFO, 1}, true);
    assert(task.policy == expected.sched_policy && task.normal_prio == expected.prio);
}

int main(void)
{
    const struct binder_priority rr = {SCHED_RR, 40}, fifo = {SCHED_FIFO, 40};
    const struct binder_priority lower_fifo = {SCHED_FIFO, 60};
    check(rr, false, NORMAL(-5), NORMAL(-5));
    check(rr, false, NORMAL(0), NORMAL(0));
    check(rr, false, NORMAL(5), NORMAL(0));
    check(rr, false, lower_fifo, lower_fifo);
    check(fifo, false, rr, rr);
    check(rr, true, lower_fifo, rr);
    check(rr, true, fifo, fifo);
    check(fifo, true, rr, fifo);
    check(NORMAL(-5), false, NORMAL(0), NORMAL(-5));
    check(NORMAL(5), false, NORMAL(0), NORMAL(0));
    return 0;
}
"""


class BinderPriorityTest(unittest.TestCase):
    def test_transaction_priority(self):
        source = SOURCE.read_text()
        code = "\n".join((STUBS, function(source, "static bool is_rt_policy("),
                          function(source, "static void binder_transaction_priority("), CASES))
        with TemporaryDirectory() as tmp:
            binary = Path(tmp) / "binder_prio"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=undefined", "-fno-sanitize-recover=undefined",
                            "-x", "c", "-", "-o", binary], input=code, text=True, check=True)
            subprocess.run([binary], cwd=tmp, check=True, timeout=5)
