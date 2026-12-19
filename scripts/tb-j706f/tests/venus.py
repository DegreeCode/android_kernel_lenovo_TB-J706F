#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test the SM7150 clock profile, virtual address gates, VPU5 registers and bandwidth."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
video = root / 'drivers/media/platform/qcom/venus'
cc = (root / 'drivers/clk/qcom/videocc-sm7150.c').read_text()
core = (video / 'core.c').read_text()
hfi = (video / 'hfi_venus.c').read_text()
io = (video / 'hfi_venus_io.h').read_text()
pm = (video / 'pm_helpers.c').read_text()


def function(source, name):
    start = re.search(r'^static (?:int|void) ' + name + r'\(', source, re.M)
    return source[start.start():source.index('\n}', start.start())+2] + '\n'


def table(source, name):
    start = source.index('static const struct ' + name + '[] = {')
    return source[start:source.index('\n};', start)+3] + '\n'


test = r"""
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
typedef uint32_t u32;
typedef uint64_t u64;
typedef unsigned long dma_addr_t;
#include "sm7150.h"
#define BIT(n) (1u << (n))
#define SZ_512M 0x20000000U
#define __iomem
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define dev_err(dev,...) ((void)(dev))
#define dev_dbg(dev,...) ((void)(dev))
#define F(hz, parent, div, a, b) {(hz), (div)}
#define kbps_to_icc(k) (k)
#define VIDC_SESSION_TYPE_DEC 1
#define VIDC_SESSION_TYPE_ENC 2
#define HFI_COLOR_FORMAT_10_BIT_BASE BIT(30)
#define IS_IRIS1(c) ((c)->iris)
#define IS_IRIS2(c) false
#define IS_IRIS2_1(c) false
#define IS_AR50_LITE(c) false
#define IS_V1(c) false
#define SHARED_QSIZE (3U << 20)
#define ALIGNED_SFR_SIZE 4096U
struct device { int error; bool tablet, cell; u32 sku; };
struct alpha_pll_config { unsigned int l; };
struct freq_tbl { unsigned int freq, div; };
static bool on_tablet;
#define of_machine_is_compatible(s) (on_tablet && !strcmp(s,"lenovo,tb-j706f"))
#define device_property_present(d,s) ((d)->cell && !strcmp(s,"nvmem-cells"))
static int nvmem_cell_read_variable_le_u32(struct device *d, const char *key, u32 *v)
{
    assert(!strcmp(key, "video-sku"));
    if (d->error) return d->error;
    if (!d->cell) return -ENOENT;
    *v = d->sku;
    return 0;
}
struct iommu_resv_region { int type; u64 start, length; struct iommu_resv_region *next; };
struct iommu_domain { unsigned int type; };
#define IOMMU_DOMAIN_DMA 1
#define IOMMU_RESV_RESERVED 2
static struct iommu_domain fake_domain;
static struct iommu_resv_region low_region, high_region;
static bool attached;
static int acquired;
#define LIST_HEAD(n) struct iommu_resv_region *n
#define iommu_get_domain_for_dev(dev) (attached ? &fake_domain : NULL)
#define iommu_get_resv_regions(dev,list) do { *(list) = &low_region; acquired++; } while (0)
#define iommu_put_resv_regions(dev,list) do { acquired--; } while (0)
#define list_for_each_entry(item,head,member) for (item=*(head); item; item=item->next)
struct bw_tbl { u32 mbs_per_sec, avg, peak, avg_10bit, peak_10bit; };
struct venus_resources {
    const struct bw_tbl *bw_tbl_enc, *bw_tbl_dec;
    unsigned int bw_tbl_enc_size, bw_tbl_dec_size;
};
struct venus_core {
    bool iris;
    void *dev, *video_path, *cpu_cs_base, *wrapper_base;
    struct venus_resources *res;
    struct venus_inst *instances;
};
struct venus_inst {
    struct venus_core *core;
    unsigned int session_type, dpb_fmt, mbs;
    struct venus_inst *next;
};
struct mem_desc { u64 da; };
struct venus_hfi_device { struct venus_core *core; struct mem_desc ifaceq_table, sfr; };
static u32 avg_bw, peak_bw, writes, configured, announces;
static u32 cpu[256], wrapper[4096];
#define load_per_instance(i) ((i)->mbs)
static int icc_set_bw(void *p, u32 avg, u32 peak)
{
    avg_bw = avg;
    peak_bw = peak;
    return 0;
}
static inline u32 readl(void *p) { return *(u32 *)p; }
static inline void writel(u32 v, void *p) { writes++; *(u32 *)p = v; }
#define usleep_range(min,max) ((void)0)
#define readl_poll_timeout(addr, reg, cond, delay, limit) ({ \
    assert(delay == 50 && limit == 100000); reg = readl(addr); (cond) ? 0 : -ETIMEDOUT; })
#define venus_hwversion(hdev) (announces++)
#define venus_set_registers(hdev) (configured++)
"""
test += table(cc, 'freq_tbl ftbl_videocc_iris_clk_src')
test += table(cc, 'freq_tbl ftbl_sm7150_single_pipe')
test += function(cc, 'videocc_sm7150_variant')
test += function(core, 'sm7150_check_video')
for direction in ['enc', 'dec']:
    test += table(core, 'bw_tbl sm7150_bw_table_' + direction)
test += function(pm, 'mbs_to_bw') + function(pm, 'load_scale_bw')
for name in ('WRAPPER_INTR_MASK WRAPPER_INTR_MASK_A2HWD_BASK WRAPPER_INTR_MASK_A2HWD_BASK_V6 '
             'WRAPPER_INTR_MASK_A2HCPU_MASK WRAPPER_INTR_MASK_A2HVCODEC_MASK CPU_CS_SCIACMDARG3 '
             'VIDC_CTRL_INIT_CTRL_SHIFT VIDC_CTRL_INIT CPU_CS_SCIACMDARG0 CPU_CS_SCIACMDARG0_MASK '
             'CPU_CS_SCIACMDARG0_ERROR_STATUS_MASK CPU_CS_H2XSOFTINTEN_V6 CPU_CS_X2RPMH_V6 '
             'WRAPPER_CPU_CGC_DIS WRAPPER_CPU_CLOCK_CONFIG UC_REGION_ADDR UC_REGION_SIZE '
             'CPU_CS_SCIACMDARG2 CPU_CS_SCIACMDARG1 SFR_ADDR CPU_CS_DSP_QTBL_ADDR '
             'CPU_CS_DSP_UC_REGION_ADDR CPU_CS_DSP_UC_REGION_SIZE').split():
    test += re.search(r'^#define ' + name + r'\s+\S+', io, re.M)[0] + '\n'
test += function(hfi, 'venus_boot_core') + function(hfi, 'venus_run')
test += r"""
static void gates(void)
{
    const struct freq_tbl *common = ftbl_videocc_iris_clk_src;
    struct device dev = {};
    struct alpha_pll_config pll = { .l = 0x19 };
    const struct freq_tbl *rates = common;
    assert(!videocc_sm7150_variant(&dev, &pll, &rates));
    assert(rates == common && rates[0].freq == 240000000 && pll.l == 0x19);
    on_tablet = true;
    assert(videocc_sm7150_variant(&dev, &pll, &rates) == -ENOENT);
    dev.cell = true;
    dev.error = -EAGAIN;
    assert(videocc_sm7150_variant(&dev, &pll, &rates) == -EAGAIN);
    dev.error = 0;
    for (unsigned int i = 0; i < 256; i++) {
        dev.sku = i;
        if (i == 1) continue;
        assert(videocc_sm7150_variant(&dev, &pll, &rates) == -ENODEV);
        assert(sm7150_check_video(&dev) == -ENODEV);
        assert(rates == common && pll.l == 0x19);
    }
    dev.sku = 1;
    assert(!videocc_sm7150_variant(&dev, &pll, &rates));
    assert(pll.l == 0x14 && rates[0].freq == 200000000 && rates[0].div == 2 && !rates[1].freq);
    assert(sm7150_check_video(&dev) == -ENODEV);
    attached = true;
    assert(sm7150_check_video(&dev) == -ENODEV);
    fake_domain.type = IOMMU_DOMAIN_DMA;
    low_region.next = &high_region;
    low_region.type = high_region.type = IOMMU_RESV_RESERVED;
    low_region.length = 0x25800000;
    high_region.start = 0xe0000000;
    high_region.length = 0x20000000;
    assert(!sm7150_check_video(&dev));
    for (int i = 0; i < 32; i++) {
        for (int j = 0; j < 4; j++) {
            u64 *regions[] = {&low_region.start, &low_region.length,
                              &high_region.start, &high_region.length};
            *regions[j] ^= BIT(i);
            assert(sm7150_check_video(&dev) == -EINVAL && !acquired);
            *regions[j] ^= BIT(i);
        }
    }
    assert(!sm7150_check_video(&dev) && !acquired);
    assert(!sm7150_video_range(0x257fffff, 1) && !sm7150_video_range(0x25800000, 0));
    assert(sm7150_video_range(0x25800000, 0xba800000));
    assert(!sm7150_video_range(0x25800000, 0xba800001));
    assert(sm7150_video_range(0xdfffffff, 1) && !sm7150_video_range(0xdfffffff, 2));
    assert(!sm7150_video_range(0x25800000, UINT64_MAX));
}

static void rates(void)
{
    struct venus_resources res = { sm7150_bw_table_enc, sm7150_bw_table_dec,
        ARRAY_SIZE(sm7150_bw_table_enc), ARRAY_SIZE(sm7150_bw_table_dec) };
    struct venus_core core = { .res = &res, .iris = true };
    struct venus_inst enc = {.core = &core, .session_type = VIDC_SESSION_TYPE_ENC};
    struct venus_inst dec = {.core = &core, .session_type = VIDC_SESSION_TYPE_DEC, .next = &enc};
    core.instances = &dec;
    assert(!load_scale_bw(&core) && avg_bw == 1000 && !peak_bw);
    dec.mbs = 1036800;
    enc.mbs = 244800;
    assert(!load_scale_bw(&core) && avg_bw == 3487000);
    dec.dpb_fmt = enc.dpb_fmt = HFI_COLOR_FORMAT_10_BIT_BASE;
    assert(!load_scale_bw(&core) && avg_bw == 4513000);
    enc.mbs++;
    assert(load_scale_bw(&core) == -ERANGE && avg_bw == 4513000);
    enc.mbs = 0;
    dec.mbs = 960000;
    assert(!load_scale_bw(&core) && avg_bw == 3551000);
    for (int ten = 0; ten < 2; ten++) {
        dec.dpb_fmt = enc.dpb_fmt = ten ? HFI_COLOR_FORMAT_10_BIT_BASE : 0;
        for (int type = 0; type < 2; type++) {
            u32 previous = 0;
            for (u32 mbs = 1; mbs <= SM7150_VIDEO_LOAD; mbs += 127) {
                dec.mbs = type ? 0 : mbs;
                enc.mbs = type ? mbs : 0;
                assert(!load_scale_bw(&core) && !peak_bw && avg_bw >= previous);
                previous = avg_bw;
            }
        }
    }
}

static void interface(void)
{
    struct venus_core c = {.iris = true, .cpu_cs_base = cpu, .wrapper_base = wrapper};
    struct venus_hfi_device d = { .core = &c };
    d.ifaceq_table.da = 0x257ff000;
    assert(venus_run(&d) == -ERANGE && !writes && !configured);
    d.ifaceq_table.da = 0xe0000000 - SHARED_QSIZE + 4096;
    assert(venus_run(&d) == -ERANGE && !writes && !configured);
    d.ifaceq_table.da = 0x25800000;
    d.sfr.da = 0xdffff001;
    assert(venus_run(&d) == -ERANGE && !writes && !configured);
    d.sfr.da = 0xdffff000;
    for (unsigned int n = 0; n < 512; n++) {
        memset(wrapper, 255, sizeof(wrapper));
        wrapper[0x10/4] = n;
        cpu[0x4c/4] = 1;
        assert(!venus_run(&d));
        assert(wrapper[0x10/4] == (n & ~0x14U));
        assert(!wrapper[0x2000/4] && !wrapper[0x2010/4]);
        assert(cpu[0x34/4] == d.ifaceq_table.da && cpu[0x38/4] == d.ifaceq_table.da);
        assert(cpu[0x3c/4] == SHARED_QSIZE && cpu[0x48/4] == 1);
        assert(cpu[0x50/4] == 1 && cpu[0x54/4] == d.ifaceq_table.da);
        assert(cpu[0x5c/4] == d.sfr.da && cpu[0x64/4] == d.ifaceq_table.da);
        assert(cpu[0x68/4] == SHARED_QSIZE);
    }
    for (unsigned int i = 0; i < 256; i++) {
        cpu[0x4c/4] = i | BIT(30);
        assert(venus_run(&d) == (i == 1 ? 0 : i ? -EIO : -ETIMEDOUT));
    }
    assert(announces == 513);
}
int main(void)
{
    gates();
    rates();
    interface();
    return 0;
}
"""
args = argparse.ArgumentParser(description=__doc__)
args.add_argument('out', type=Path)
out = args.parse_args().out.resolve()
out.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(dir=out) as tmp:
    exe = Path(tmp) / 'video'
    subprocess.run(['gcc', '-O2', '-Wall', '-Werror', '-no-pie', '-std=gnu11',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I', video, '-x', 'c', '-', '-o', exe], text=True, input=test,
                   env=dict(os.environ, TMPDIR=tmp), check=True)
    subprocess.run([exe], cwd=tmp, check=True)
print('PASS Venus SKU, 128 IOVA changes, DDR, 512 IRQ masks and 256 response states')
