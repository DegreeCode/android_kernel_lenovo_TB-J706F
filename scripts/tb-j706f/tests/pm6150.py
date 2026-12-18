#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test PM6150 SMB5 status decoding on a read-only register fixture."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('out', type=Path)
parser.add_argument('--object', type=Path)
args = parser.parse_args()
args.out.mkdir(exist_ok=True, parents=True)
src = Path(__file__).resolve().parents[3] / 'drivers/power/supply/qcom_pm6150_usbin.c'
driver = src.read_text()
if args.object:
    symbols = subprocess.check_output(['llvm-nm', '-u', args.object], text=True)
    bus = {line.split()[-1] for line in symbols.splitlines() if 'regmap_' in line}
    if bus != {'regmap_read'}:
        raise ValueError('unexpected register access: ' + str(bus))

test = r"""
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#define BIT(n) (1U << (n))
#define GENMASK(h, l) ((~0U >> (31 - (h))) & (~0U << (l)))
struct regmap {
	unsigned int rt, path, status, result, fault;
};
enum power_supply_property {
	POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_USB_TYPE
};
enum {
	POWER_SUPPLY_USB_TYPE_UNKNOWN, POWER_SUPPLY_USB_TYPE_SDP,
	POWER_SUPPLY_USB_TYPE_CDP, POWER_SUPPLY_USB_TYPE_DCP
};
union power_supply_propval { int intval; };
static int regmap_read(struct regmap *m, unsigned int addr, unsigned int *val)
{
	if (addr == m->fault)
		return -EIO;
	switch (addr) {
	case 0x1310: *val = m->rt; break;
	case 0x110b: *val = m->path; break;
	case 0x1307: *val = m->status; break;
	case 0x1308: *val = m->result; break;
	default: assert(0);
	}
	return 0;
}
"""
test += driver[driver.index('#define PM6150_USBIN'):driver.index('static int pm6150_usbin_get_property')]
test += r"""
static int query(struct regmap *m, enum power_supply_property prop)
{
	union power_supply_propval val = {.intval = -1};
	int rc = pm6150_read_input(m, prop, &val);

	return rc ? rc : val.intval;
}
int main(void)
{
	struct regmap m = {};
	unsigned int faults[] = {0x1310, 0x110b, 0x1307, 0x1308};

	for (m.rt = 0; m.rt < 256; m.rt++) {
		bool good = (m.rt & 0x1c) == 0x10;

		assert(query(&m, POWER_SUPPLY_PROP_PRESENT) == !!(m.rt & 0x10));
		for (m.path = 0; m.path < 256; m.path++) {
			bool active = (m.path & 0x51) == 0x11;

			assert(query(&m, POWER_SUPPLY_PROP_ONLINE) == (good && active));
		}
		for (m.result = 0; m.result < 256; m.result++) {
			unsigned int bits = m.result & 127;
			int type = bits == 1 ? POWER_SUPPLY_USB_TYPE_SDP :
				   bits == 4 ? POWER_SUPPLY_USB_TYPE_CDP :
				   bits == 8 ? POWER_SUPPLY_USB_TYPE_DCP :
				   POWER_SUPPLY_USB_TYPE_UNKNOWN;

			m.status = 0xfe;
			assert(query(&m, POWER_SUPPLY_PROP_USB_TYPE) == POWER_SUPPLY_USB_TYPE_UNKNOWN);
			m.status = 1;
			assert(query(&m, POWER_SUPPLY_PROP_USB_TYPE) == (good ? type : 0));
		}
	}
	m.rt = 0x10;
	m.status = 1;
	for (int i = 0; i < 4; i++) {
		m.fault = faults[i];
		assert(query(&m, i == 1 ? POWER_SUPPLY_PROP_ONLINE :
					     POWER_SUPPLY_PROP_USB_TYPE) == -EIO);
	}
	m.fault = 0;
	assert(query(&m, 999) == -EINVAL);
	return 0;
}
"""
with tempfile.TemporaryDirectory(dir=args.out) as tmp:
    exe = Path(tmp) / 'usbin'
    subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Werror', '-no-pie',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-x', 'c', '-', '-o', exe], input=test, text=True,
                   env=dict(os.environ, TMPDIR=tmp), check=True)
    subprocess.run([exe], cwd=tmp, check=True)
print('PASS PM6150 input presence, 65536 path states, 131072 APSD cases and four read errors')
