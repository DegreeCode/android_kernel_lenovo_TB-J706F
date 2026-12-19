#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise Q6 PAS power ownership on memory-only clocks and domains."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('out', type=Path)
args = parser.parse_args()
src = Path(__file__).resolve().parents[3] / 'drivers/remoteproc'
pas = (src / 'qcom_q6v5_pas.c').read_text()
q6 = (src / 'qcom_q6v5.c').read_text()


def function(code, name):
    start = re.search(r'^(?:static )?(?:int|void|irqreturn_t) ' + name + r'\(', code, re.M)
    return code[start.start():code.index('\n}', start.start())+2] + '\n'


test = r"""
#include <stdbool.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>

#define dev_err(...) ((void)0)
#define container_of(p,t,m) ((t *)((char *)(p) - offsetof(t,m)))
#define msecs_to_jiffies(n) (n)
#define IRQ_HANDLED 1
#define reinit_completion(p) (*(p) = 0)
#define qcom_pil_info_store(...) ((void)0)
#define qcom_smem_bust_hwspin_lock_by_host(...) 0
#define qcom_pas_shutdown_poll_decrypt(...) 0
#define smp_store_release(p,v) (*(p) = (v))
#define smp_load_acquire(p) (*(p))
#define WRITE_ONCE(x,v) ((x) = (v))
#define READ_ONCE(x) (x)
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
typedef int irqreturn_t;
struct device { int users, level; };
struct rproc { void *priv; const char *firmware; };
struct qcom_q6v5 {
    int handover_irq, start_done, stop_done;
    bool running, handover_issued;
    void (*handover)(struct qcom_q6v5 *);
    void *path;
};
struct qcom_pas {
    struct qcom_q6v5 q6v5;
    struct device *proxy_pds[3];
    int proxy_pd_count;
    int *xo, *aggre2_clk, *cx_supply, *px_supply;
    int pas_id, dtb_pas_id, pas_metadata, dtb_pas_metadata;
    void *sysmon;
    bool decrypt_shutdown, smem_host_id, proxy_active;
    const char *firmware;
};
static struct qcom_pas p;
enum stage { NONE, BANDWIDTH, QMP, VOTE0, VOTE1, VOTE2, DOMAIN0, DOMAIN1,
             DOMAIN2, XO, AGG, CX, PX, METADATA, IMAGE, AUTH, READY };
enum event { NO_IRQ, AT_ENABLE, AT_READY, TWICE, AT_STOP, AT_SHUTDOWN, AT_MASK };
static struct device domains[3];
static int clocks[4], irq, qmp, bw, running, fault, signal_at, underflow;
static unsigned int runs, bad, skipped, leaks, underflows;
static irqreturn_t q6v5_handover_interrupt(int irq, void *data);

static void notify(int when)
{
    if (signal_at == when && irq)
        q6v5_handover_interrupt(1, &p.q6v5);
}

static int icc_set_bw(void *path, unsigned int lo, unsigned int hi)
{
    if (hi && fault == BANDWIDTH)
        return -EIO;
    bw = !!hi;
    return 0;
}

static int q6v5_load_state_toggle(struct qcom_q6v5 *q, bool value)
{
    if (value && fault == QMP)
        return -EIO;
    qmp = value;
    return 0;
}

static void enable_irq(int n)
{
    assert(irq == 0);
    irq++;
    notify(AT_ENABLE);
}

static void disable_irq(int n)
{
    assert(irq == 1);
    notify(AT_MASK);
    irq--;
}

static int dev_pm_genpd_set_performance_state(struct device *d, int v)
{
    if (v && fault == VOTE0 + (d - domains))
        return -EIO;
    d->level = v;
    return 0;
}

static int pm_runtime_get_sync(struct device *d)
{
    d->users++;
    return fault == DOMAIN0 + (d - domains) ? -EIO : 1;
}

static void pm_runtime_put(struct device *d)
{
    if (--d->users < 0)
        underflow++;
}
#define pm_runtime_put_noidle pm_runtime_put

static int clk_prepare_enable(int *c)
{
    if (!c)
        return 0;
    if (fault == XO + (c - clocks))
        return -EIO;
    (*c)++;
    return 0;
}
static void clk_disable_unprepare(int *c)
{
    if (c && --*c < 0)
        underflow++;
}
#define regulator_enable clk_prepare_enable
#define regulator_disable clk_disable_unprepare
#define qcom_mdt_pas_init(d,f,n,id,a,m) (fault == METADATA ? -EIO : ((*(m) = 1), 0))
#define qcom_mdt_load_no_init(...) (fault == IMAGE ? -EIO : 0)

static void qcom_scm_pas_metadata_release(int *m)
{
    assert(*m);
    *m = 0;
}
static int qcom_scm_pas_auth_and_reset(int id)
{
    assert(id == p.pas_id && p.pas_metadata);
    if (fault == AUTH)
        return -EIO;
    running = 1;
    return 0;
}
static int qcom_scm_pas_shutdown(int id)
{
    assert(id == p.pas_id);
    notify(AT_SHUTDOWN);
    running = 0;
    return 0;
}
static int wait_for_completion_timeout(int *done, int timeout)
{
    assert(timeout > 0 && running);
    notify(AT_READY);
    notify(TWICE);
    notify(TWICE);
    return fault != READY;
}
static int qcom_q6v5_request_stop(struct qcom_q6v5 *q, void *sysmon)
{
    q->running = false;
    notify(AT_STOP);
    return 0;
}
"""
for name in ('qcom_q6v5_prepare', 'qcom_q6v5_unprepare', 'qcom_q6v5_wait_for_start',
             'q6v5_handover_interrupt'):
    test += function(q6, name)
for name in ('qcom_pas_pds_enable', 'qcom_pas_pds_disable', 'qcom_pas_unprepare', 'qcom_pas_handover',
             'qcom_pas_start', 'qcom_pas_stop'):
    test += function(pas, name)
test += r"""
static void exercise(int ndomains, int supplies, int inject, int event)
{
    struct rproc r = { .priv = &p, .firmware = "test.mdt" };
    int i, rc, err, leak;
    int want = inject == READY ? -ETIMEDOUT : inject ? -EIO : 0;

    p = (struct qcom_pas){ .q6v5.handover = qcom_pas_handover, .proxy_pd_count = ndomains,
                           .pas_id = 1, .firmware = r.firmware, .xo = &clocks[0] };
    for (i = 0; i < ndomains; i++)
        p.proxy_pds[i] = &domains[i];
    if (supplies & 1)
        p.aggre2_clk = &clocks[1];
    if (supplies & 2)
        p.cx_supply = &clocks[2];
    if (supplies & 4)
        p.px_supply = &clocks[3];
    memset(clocks, 0, sizeof(clocks));
    memset(domains, 0, sizeof(domains));
    irq = qmp = bw = running = underflow = 0;
    signal_at = event;
    fault = inject;
    rc = qcom_pas_start(&r);
    err = rc != want;
    if (!rc) {
        if (!running || !irq || !qmp)
            err = 1;
        if (qcom_pas_stop(&r))
            err = 1;
    }
    leak = running || irq || qmp || bw || p.pas_metadata || p.firmware || p.q6v5.running;
    for (i = 0; i < 4; i++)
        leak |= clocks[i] != 0;
    for (i = 0; i < 3; i++)
        leak |= domains[i].users || domains[i].level;
    runs++;
    if (err || leak || underflow) {
        if (ndomains == 2 && supplies == 0 && ((inject == READY && event == AT_READY) ||
            (inject == VOTE1 && event == NO_IRQ) || (inject == NONE && event == AT_ENABLE)))
            printf("case step=%d signal=%d ret=%d expected=%d releases=%d active=%d\n",
                   inject, event, rc, want, underflow, p.q6v5.running);
        bad++;
        skipped += err;
        leaks += !!leak;
        underflows += !!underflow;
    }
}

int main(void)
{
    for (int count = 1; count <= 3; count++)
        for (int optional = 0; optional < 8; optional++)
            for (int step = NONE; step <= READY; step++) {
                if ((step >= VOTE0 && step <= VOTE2 && step-VOTE0 >= count) ||
                    (step >= DOMAIN0 && step <= DOMAIN2 && step-DOMAIN0 >= count) ||
                    (step >= AGG && step <= PX && !(optional & (1 << (step-AGG)))))
                    continue;
                for (int event = NO_IRQ; event <= AT_MASK; event++)
                    exercise(count, optional, step, event);
            }
    if (bad) {
        printf("FAIL %u/%u cases, %u ignored errors, %u stale states, %u imbalanced releases\n",
               bad, runs, skipped, leaks, underflows);
        return 1;
    }
    printf("PASS %u Q6 PAS vote, start, handover, timeout and shutdown cases\n", runs);
    return 0;
}
"""
args.out.mkdir(exist_ok=True, parents=True)
with tempfile.TemporaryDirectory(dir=args.out.resolve()) as tmp:
    binary = Path(tmp) / 'q6'
    subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Werror', '-no-pie',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-x', 'c', '-', '-o', binary],
                   input=test, text=True, check=True, env=dict(os.environ, TMPDIR=tmp))
    subprocess.run([binary], cwd=tmp, check=True)
