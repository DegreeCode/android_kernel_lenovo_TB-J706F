#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the A618 HFI v1 boot protocol against two in-memory command queues."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('out', type=Path)
args = parser.parse_args()
src = Path(__file__).resolve().parents[3] / 'drivers/gpu/drm/msm/adreno'
code = (src / 'a6xx_hfi.c').read_text()
header = (src / 'a6xx_hfi.h').read_text()
catalog = (src / 'a6xx_catalog.c').read_text()
board = catalog.split('.machine = "lenovo,tb-j706f",', 1)[1].split('\n	}, {', 1)[0]


if '.gmu_min_fw_version = (1 << 28) | (8 << 16),' not in board:
    raise ValueError('missing Lenovo A618 GMU 1.8 requirement')


def function(name):
    start = re.search(r'^static (?:int|void|u32) ' + name + r'\(', code, re.M)
    return code[start.start():code.index('\n}', start.start())+2] + '\n'


test = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;
typedef int32_t s32;
typedef uint8_t u8;
typedef unsigned int atomic_t;
typedef int spinlock_t;
#define CIRC_SPACE(w,r,n) (((r) - (w) - 1U) & ((n) - 1))
#define CIRC_CNT(w,r,n) (((w) - (r)) & ((n) - 1))
#define ALIGN(n,a) (((n) + (a) - 1) & ~((a) - 1))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,v) ((x) = (v))
static const char *a6xx_hfi_msg_id[256];
#define DRM_DEV_ERROR(dev,...) do { if (0) fprintf(stderr,__VA_ARGS__); } while (0)
#define BUG_ON(x) assert(!(x))
#define dma_mb() ((void)0)
#define spin_lock(p) ((void)0)
#define spin_unlock(p) ((void)0)
#define atomic_inc_return(p) (++*(p))
#define container_of(p,t,m) ((t *)((char *)(p) - offsetof(t,m)))
#define min_t(t,a,b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define REG_A6XX_GMU_HOST2GMU_INTR_SET 1
"""
test += header[header.index('struct a6xx_hfi_queue_header {'):header.index('#define HFI_H2F_MSG_ACD')]
test += r"""
struct a6xx_gmu {
    struct a6xx_hfi_queue queues[2];
    struct { u32 iova, size; } debug;
    bool legacy;
    int nr_gpu_freqs, nr_gmu_freqs;
    u32 gx_arc_votes[16], cx_arc_votes[4], gpu_freqs[16], gmu_freqs[4];
};
struct a6xx_info { u32 gmu_min_fw_version; };
struct adreno_info { struct a6xx_info *a6xx; };
struct adreno_gpu { struct adreno_info *info; };
struct a6xx_gpu { struct adreno_gpu base; struct a6xx_gmu gmu; };
static const u32 ids[] = {0,1,4,3,5};
static u32 expected, received, boot, step, version_sent, fault_id;
static enum { NORMAL, REJECT, TIMEOUT, SHORT_VERSION, FULL } scenario;
static void response(struct a6xx_hfi_queue *r, u32 val)
{
    r->data[r->header->write_index] = val;
    r->header->write_index = (r->header->write_index + 1) % r->header->size;
}

static void gmu_write(struct a6xx_gmu *g, u32 reg, u32 val)
{
    struct a6xx_hfi_queue *q = &g->queues[HFI_COMMAND_QUEUE];
    struct a6xx_hfi_queue *r = &g->queues[HFI_RESPONSE_QUEUE];
    u32 cmd[256];
    u32 n = 0, words = 3;
    assert(reg == REG_A6XX_GMU_HOST2GMU_INTR_SET && val == 1);
    while (q->header->read_index != q->header->write_index) {
        assert(n < ARRAY_SIZE(cmd));
        cmd[n++] = q->data[q->header->read_index];
        q->header->read_index = (q->header->read_index + 1) % q->header->size;
    }
    assert(n && HFI_HEADER_SIZE(cmd[0]) == n && step < ARRAY_SIZE(ids));
    assert(HFI_HEADER_ID(cmd[0]) == ids[step]);
    switch (ids[step]) {
    case 0:
        assert(n == 5 && cmd[2] == 0x700000 && cmd[3] == 16384 && cmd[4] == boot);
        break;
    case 1:
        assert(n == 2);
        version_sent = cmd[1];
        if (scenario != SHORT_VERSION) words++;
        break;
    case 4:
        assert(n == 43 && cmd[1] == 8 && cmd[2] == 2);
        assert(cmd[6] == 180000 && cmd[18] == 700000 && cmd[38] == 200000);
        break;
    case 3:
        assert(n == 160 && cmd[1] == 1 && cmd[2] == 1 && cmd[3] == 3);
        assert(cmd[6] == 0x5007c && cmd[24] == 0x50000);
        break;
    case 5:
        assert(n == 1);
        break;
    }
    if (!(scenario == TIMEOUT && step == fault_id)) {
        response(r, HFI_F2H_MSG_ACK | (HFI_MSG_ACK_V1 << 16) | (words << 8));
        response(r, cmd[0]);
        response(r, scenario == REJECT && step == fault_id ? 1 : 0);
        if (words > 3) response(r, received);
    }
    step++;
}

static int a6xx_hfi_wait_for_msg_interrupt(struct a6xx_gmu *g, u32 id, u32 seq)
{
    struct a6xx_hfi_queue_header *h = g->queues[HFI_RESPONSE_QUEUE].header;
    return h->read_index == h->write_index ? -ETIMEDOUT : 0;
}
"""
for name in ('a6xx_hfi_queue_read', 'a6xx_hfi_queue_write', 'a6xx_hfi_wait_for_ack',
             'a6xx_hfi_send_msg', 'a6xx_hfi_send_gmu_init', 'a6xx_hfi_get_fw_version',
             'a6xx_hfi_send_perf_table_v1', 'a618_build_bw_table', 'a6xx_hfi_send_test'):
    test += function(name)
test += r"""
static int a6xx_hfi_send_bw_table(struct a6xx_gmu *g)
{
    struct a6xx_hfi_msg_bw_table msg = {};
    a618_build_bw_table(&msg);
    return a6xx_hfi_send_msg(g, HFI_H2F_MSG_BW_TABLE, &msg, sizeof(msg), NULL, 0);
}
"""
test += function('a6xx_hfi_start_v1')
test += r"""
static int run(int mode, u32 fail, u32 report, u32 offset)
{
    struct a6xx_info chip = { .gmu_min_fw_version = expected };
    struct adreno_info info = { .a6xx = &chip };
    struct a6xx_gpu gpu = { .base.info = &info };
    struct a6xx_gmu *g = &gpu.gmu;
    struct a6xx_hfi_queue_header h[2] = {};
    u32 rings[2][256] = {};
    const u32 mhz[] = {0,180,267,355,430,565,650,700};

    for (int i = 0; i < 2; i++) {
        g->queues[i].data = rings[i];
        g->queues[i].header = &h[i];
        g->queues[i].seqnum = offset * 20;
        h[i].size = 256;
        h[i].read_index = h[i].write_index = offset;
    }
    if (mode == FULL) h[0].write_index = 255;
    g->legacy = true;
    g->debug.iova = 0x700000;
    g->debug.size = 16384;
    g->nr_gpu_freqs = 8;
    g->nr_gmu_freqs = 2;
    for (int i=0; i<8; i++) g->gpu_freqs[i] = mhz[i]*1000000;
    g->gmu_freqs[1] = 200000000;
    boot = offset & 1;
    scenario = mode;
    fault_id = fail;
    received = report;
    step = version_sent = 0;
    return a6xx_hfi_start_v1(g, boot);
}

int main(void)
{
    unsigned int bad = 0, ignored = 0;
    expected = 0x10080000;
    for (unsigned int i=0; i<256; i++) {
        int rc = run(NORMAL, 0, expected + i, i);
        bad += rc || step != 5 || version_sent != expected;
        for (unsigned int j=0; j<5; j++) {
            rc = run(REJECT, j, expected, i);
            ignored += !rc || step != j+1;
            rc = run(TIMEOUT, j, expected, i);
            ignored += rc != -ETIMEDOUT || step != j+1;
        }
    }
    printf("negotiated=%08x unexpected=%u ignored=%u\n", version_sent,bad,ignored);
    if (bad || ignored) return 1;
    assert(run(SHORT_VERSION,0,expected,0) == -EPROTO && step == 2);
    assert(run(FULL,0,expected,0) == -ENOSPC && step == 0);
    assert(run(NORMAL,0,0x1007ffff,0) == -EPROTO && step == 2);
    assert(run(NORMAL,0,0x20080000,0) == -EPROTO && step == 2);
    assert(!run(NORMAL,0,0x100a0000,0) && step == 5);
    expected = 0;
    assert(!run(NORMAL,0,0,0) && step == 5 && version_sent == 0x100a0000);
    puts("PASS A618 HFI v1, 256 queue offsets, 2560 transport failures and version checks");
    return 0;
}
"""
args.out.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(dir=args.out.resolve()) as tmp:
    exe = Path(tmp) / 'hfi'
    subprocess.run(['gcc', '-std=gnu11', '-Wall', '-Werror', '-O2', '-no-pie',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-x', 'c', '-', '-o', exe], input=test, text=True,
                   env=dict(os.environ, TMPDIR=tmp), check=True)
    subprocess.run([exe], cwd=tmp, check=True)
