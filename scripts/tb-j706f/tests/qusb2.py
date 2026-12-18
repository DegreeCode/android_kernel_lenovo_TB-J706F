#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare QUSB2 v2 device-mode programming in RAM against the Lenovo register map."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('dtb', type=Path)
parser.add_argument('out', type=Path)
parser.add_argument('--stock', type=Path, nargs='+', default=[])
args = parser.parse_args()
args.out.mkdir(parents=True, exist_ok=True)

# Device-mode pairs of (value, offset) from both ROW and ZUI.
sequence = [
    (0x23, 0x210), (0x03, 0x04), (0x7c, 0x18c), (0x80, 0x2c), (0x0a, 0x184),
    (0x19, 0xb4), (0x40, 0x194), (0x22, 0x198), (0x21, 0x214), (0x08, 0x220),
    (0x58, 0x224), (0x77, 0x240), (0x29, 0x244), (0xca, 0x248), (0x04, 0x24c),
    (0x03, 0x250), (0x30, 0x23c), (0x22, 0x210),
]


def cells(path, node, key):
    data = subprocess.check_output(['fdtget', '-tx', path, node, key], text=True)
    return [int(v, 16) for v in data.split()]


for dtb in args.stock:
    data = cells(dtb, '/soc/qusb@88e2000', 'qcom,qusb-phy-init-seq')
    if data != [x for pair in sequence for x in pair]:
        raise ValueError('unexpected Lenovo USB2 device initialization')

driver = (root / 'drivers/phy/qualcomm/phy-qcom-qusb2.c').read_text()


def section(begin, end):
    i = driver.index(begin)
    return driver[i:driver.index(end, i)]


test = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <dt-bindings/phy/phy-qcom-qusb2.h>
#define BIT(i) (1U << (i))
#define GENMASK(h, l) ((~0U >> (31 - (h))) & (~0U << (l)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define __iomem
typedef uint32_t u32;
typedef uint8_t u8;
static u32 regs[0x400 / 4], accessed[0x400 / 4];
static size_t index_of(void *p)
{
	uintptr_t off = (uintptr_t)p - (uintptr_t)regs;
	assert(off < sizeof(regs) && (off & 3) == 0);
	return off / 4;
}
static void writel(u32 value, void *p)
{
	regs[index_of(p)] = value;
	accessed[index_of(p)]++;
}
static u32 readl(void *p) { return regs[index_of(p)]; }
"""
test += section('#define QUSB2PHY_PLL\t', 'static const struct qusb2_phy_init_tbl ipq6018')
test += section('static const unsigned int qusb2_v2_regs_layout',
                'static const struct qusb2_phy_cfg msm8996')
test += section('static const struct qusb2_phy_cfg qusb2_v2_phy_cfg',
                'static const struct qusb2_phy_cfg sdm660')
test += section('struct override_param {', '/**\n * struct qusb2_phy -')
test += r"""
struct qusb2_phy {
	void *base;
	const struct qusb2_phy_cfg *cfg;
	struct override_params overrides;
};
"""
test += section('static inline void qusb2_write_mask', '/*\n * Fetches HS Tx tuning value')
test += 'static int of_property_read_u32(int node, const char *key, u32 *val)\n{\n'
for field in ('imp-res-offset-value', 'bias-ctrl-value', 'charge-ctrl-value',
              'hstx-trim-value', 'preemphasis-level', 'preemphasis-width'):
    value, = cells(args.dtb, '/soc@0/phy@88e2000', 'qcom,' + field)
    test += f' if (!strcmp(key, "qcom,{field}")) {{ *val = {value}; return 0; }}\n'
test += r"""
	return -1;
}
static void apply_props(struct override_params *or)
{
	struct { int of_node; } stub = {0}, *dev = &stub;
	u32 value;
"""
test += section('	if (!of_property_read_u32(dev->of_node, "qcom,imp-res-offset-value"',
                '	dev_set_drvdata(dev, qphy);')
test += r"""
}
int main(void)
{
	const struct qusb2_phy_cfg *cfg = &qusb2_v2_phy_cfg;
	struct qusb2_phy phy = { .base = regs, .cfg = cfg };
	unsigned int power = cfg->regs[QUSB2PHY_PORT_POWERDOWN];

	apply_props(&phy.overrides);
	qusb2_setbits(phy.base, power, cfg->disable_ctrl);
	assert(regs[0x210 / 4] == 0x23);
	qcom_qusb2_phy_configure(phy.base, cfg->regs, cfg->tbl, cfg->tbl_num);
	qusb2_phy_override_phy_params(&phy);
	qusb2_clrbits(phy.base, power, POWER_DOWN);
"""
for offset, expected in {off: val for val, off in sequence}.items():
    test += f' assert(regs[{offset}/4] == {expected} && accessed[{offset}/4]);\n'
    test += f' accessed[{offset}/4] = 0;\n'
test += r"""
	for (unsigned int i = 0; i < ARRAY_SIZE(accessed); i++)
		assert(!accessed[i]);
	return 0;
}
"""
with tempfile.TemporaryDirectory(dir=args.out) as tmp:
    exe = Path(tmp) / 'qusb2'
    subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Werror', '-no-pie',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-idirafter', root / 'include', '-x', 'c', '-', '-o', exe],
                   input=test, text=True, env=dict(os.environ, TMPDIR=tmp), check=True)
    subprocess.run([exe], cwd=tmp, check=True)
print('PASS 17 QUSB2 v2 final register values on a mock bus, no unexpected offsets')
