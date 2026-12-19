#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the actual BQ27xxx readers against a simulated I2C transfer."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

power = Path(__file__).resolve().parents[3] / 'drivers/power/supply'
out = Path(sys.argv[1]).resolve()
out.mkdir(parents=True, exist_ok=True)
driver = (power / 'bq27xxx_battery.c').read_text()
bus = (power / 'bq27xxx_battery_i2c.c').read_text()


def function(src, name):
    start = src.index(name + '(')
    start = src.rindex('\nstatic ', 0, start)
    return src[start:src.index('\n}', start) + 2] + '\n'


test = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(n) (1U << (n))
#define I2C_M_RD 1
#define dev_err(...) ((void)0)
#define dev_dbg(...) ((void)0)
#define to_i2c_client(p) (p)
typedef uint8_t u8;
typedef int16_t s16;
struct i2c_msg { unsigned addr, flags, len; u8 *buf; };
struct i2c_client { void *adapter; unsigned addr; };
struct bq27xxx_device_info { struct i2c_client *dev; unsigned opts; };
struct bq27xxx_reg_cache { int flags; };
union power_supply_propval { int intval; };
enum { POWER_SUPPLY_STATUS_FULL, POWER_SUPPLY_STATUS_CHARGING,
       POWER_SUPPLY_STATUS_DISCHARGING, POWER_SUPPLY_STATUS_NOT_CHARGING };
static unsigned registers[256], retries, pauses, calls;
static int transfer_count = 2;
static void usleep_range(int low, int high)
{
	assert(low > 0 && high >= low);
	pauses++;
}
static int get_unaligned_le16(const u8 *d) { return d[0] | d[1] << 8; }
static int i2c_transfer(void *adapter, struct i2c_msg *m, int n)
{
	assert(adapter && n == 2 && m[0].addr == 0x55 && m[1].addr == 0x55);
	assert(m[0].len == 1 && !m[0].flags && m[1].flags == I2C_M_RD);
	assert(m[1].len == 1 || m[1].len == 2);
	calls++;
	if (retries) {
		retries--;
		return -EBUSY;
	}
	if (transfer_count == 2) {
		unsigned raw = registers[m[0].buf[0]];
		m[1].buf[0] = raw;
		if (m[1].len == 2)
			m[1].buf[1] = raw >> 8;
	}
	return transfer_count;
}
"""
for key in ('BQ27XXX_O_ZERO', 'BQ27XXX_O_OTDC', 'BQ27Z561_O_BITS', 'BQ27XXX_RS',
            'BQ27XXX_CURRENT_CONSTANT', 'BQ27XXX_FLAG_FC', 'BQ27000_FLAG_FC',
            'BQ27000_FLAG_CHGS', 'BQ27Z561_FLAG_FC'):
    test += re.search(r'^#define ' + key + r'\s+.+$', driver, re.M).group(0) + '\n'
table = driver.split('bq27541_regs[BQ27XXX_REG_MAX] = {', 1)[1].split('},', 1)[0]
for key, val in re.findall(r'\[(BQ27XXX_REG_\w+)\] = (0x\w+)', table):
    test += f'#define {key} {val}\n'
test += function(driver, 'bq27541_validate')
test += function(bus, 'bq27xxx_battery_i2c_read')
test += '#define bq27xxx_read bq27xxx_battery_i2c_read\n'
for name in ('voltage', 'read_temperature', 'read_charge', 'read_cyct',
             'is_full', 'current_and_status'):
    test += function(driver, 'bq27xxx_battery_' + name)
test += r"""
int main(void)
{
	struct i2c_client client = { registers, 0x55 };
	struct bq27xxx_device_info di = { &client, BQ27XXX_O_OTDC };
	union power_supply_propval value, status;

	for (int i = 0; i < 65536; i++) {
		assert(bq27541_validate(BQ27XXX_REG_SOC, i) == (i > 100 ? -ERANGE : i));
		assert(bq27541_validate(BQ27XXX_REG_AI, i) == i);
		assert(bq27541_validate(BQ27XXX_REG_TEMP, i) == (i == 65535 ? -ENODATA : i));
		assert(bq27541_validate(BQ27XXX_REG_FLAGS, i) == (i == 65535 ? -ENODATA : i));
	}
	registers[0x06] = 2731 + 238;
	registers[0x08] = 4358;
	registers[0x12] = 7332;
	registers[0x2a] = 312;
	assert(!bq27xxx_battery_read_temperature(&di, &value) && value.intval == 238);
	assert(!bq27xxx_battery_voltage(&di, &value) && value.intval == 4358000);
	assert(!bq27xxx_battery_read_charge(&di, BQ27XXX_REG_FCC, &value));
	assert(value.intval == 7332000);
	assert(!bq27xxx_battery_read_cyct(&di, &value) && value.intval == 312);
	for (int i = -32768; i <= 32767; i++) {
		registers[0x14] = (uint16_t)i;
		assert(!bq27xxx_battery_current_and_status(&di, &value, &status, NULL));
		assert(value.intval == 1000 * i);
		assert(status.intval == (i > 0 ? POWER_SUPPLY_STATUS_CHARGING :
					 i < 0 ? POWER_SUPPLY_STATUS_DISCHARGING :
						 POWER_SUPPLY_STATUS_NOT_CHARGING));
	}
	registers[0x0a] = BIT(9);
	assert(!bq27xxx_battery_current_and_status(&di, &value, &status, NULL));
	assert(status.intval == POWER_SUPPLY_STATUS_FULL);
	retries = 2;
	calls = 0;
	assert(bq27xxx_read(&di, 0x08, false) == 4358 && calls == 3 && pauses == 2);
	retries = 3;
	calls = pauses = 0;
	assert(bq27xxx_read(&di, 0x08, false) == -EBUSY && calls == 3 && pauses == 2);
	for (int n = -1; n < 2; n++) {
		int err = n < 0 ? -EREMOTEIO : -EIO;
		transfer_count = n < 0 ? -EREMOTEIO : n;
		value.intval = 777;
		assert(bq27xxx_read(&di, 0x08, true) == err);
		assert(bq27xxx_battery_voltage(&di, &value) == err);
		assert(bq27xxx_battery_read_cyct(&di, &value) == err);
		assert(value.intval == 777);
	}
	client.adapter = NULL;
	assert(bq27xxx_read(&di, 0x08, false) == -ENODEV);
	return 0;
}
"""
with tempfile.TemporaryDirectory(dir=out) as tmp:
    exe = Path(tmp) / 'bq27541-test'
    subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Werror', '-no-pie',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-x', 'c', '-', '-o', exe], input=test, text=True,
                   env=dict(os.environ, TMPDIR=tmp), check=True)
    subprocess.run([exe], cwd=tmp, check=True)
print('PASS BQ27541 units, 65536 currents, SOC values, temperature and flag words, transfer failures')
