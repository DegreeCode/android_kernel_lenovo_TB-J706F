#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test the AC108 board sequencer with memory-only power rails and I2C."""
import argparse
from hashlib import sha256
import os
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('out', type=Path)
parser.add_argument('--object', type=Path)
args = parser.parse_args()
args.out.mkdir(exist_ok=True, parents=True)
driver = (Path(__file__).resolve().parents[3] / 'sound/soc/codecs/tb-j706f-ac108.c').read_text()
table = driver.split('static const u8 j706f_capture[][2] = {')[1].split('};')[0]
payload = bytes(int(x, 16) for x in re.findall(r'0x[\da-fA-F]{2}', table))
# Digest of the 37 writes in Lenovo's active ac108_hw_init(), including reset.
if sha256(bytes([0, 0x12])+payload).hexdigest() != 'b733468c063a28ed67f0c5d4077529964b224434d1dc9fb9d4a524de2038b874':
    raise ValueError('unexpected capture sequence')
if args.object:
    nm = subprocess.check_output(['llvm-nm', '-u', args.object], text=True)
    syms = {s.split()[-1] for s in nm.splitlines()}
    if {s for s in syms if s.startswith('regulator_')} != {
            'regulator_disable', 'regulator_enable', 'regulator_get_voltage'}:
        raise ValueError('unexpected voltage or supply controls')
    if any(s.startswith(('sysfs_', 'debugfs_', 'device_create_file')) for s in syms):
        raise ValueError('unexpected user controls')

test = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
typedef uint8_t u8;
#define BIT(x) (1U << (x))
#define ARRAY_SIZE(x) (sizeof(x)/sizeof((x)[0]))
struct regulator { int id, uv, fail_on, fail_off; };
struct mutex { int unused; };
struct i2c_client {
	unsigned int calls, fail_at, ptr, wrote, resets, reset_bad;
	int fault;
	u8 regs[256];
};
static int rails, sequence, ready;
static int regulator_enable(struct regulator *reg)
{
	assert(rails + 1 == reg->id);
	if (reg->fail_on)
		return -EAGAIN;
	rails++;
	return 0;
}
static int regulator_disable(struct regulator *reg)
{
	assert(rails == reg->id);
	if (reg->fail_off)
		return -EAGAIN;
	rails--;
	ready = 0;
	return 0;
}
static int regulator_get_voltage(struct regulator *reg) { return reg->uv; }
static void usleep_range(int a, int b)
{
	assert(rails == 2 && a == 2000 && b == 3000);
	ready = 1;
}
static void msleep(int ms)
{
	assert(rails == 2 && ms == 20);
	ready = 1;
}
static int i2c_master_send(struct i2c_client *, const u8 *, int);
static int i2c_master_recv(struct i2c_client *, u8 *, int);
"""
test += driver[driver.index('#define AC108_ID_RESET'):driver.index('static int j706f_adc_event(')]
test += r"""
static int i2c_master_send(struct i2c_client *bus, const u8 *data, int n)
{
	unsigned int reg = data[0];
	bool fail = ++bus->calls == bus->fail_at;
	int result = fail ? (int)bus->fault : n;

	assert(rails == 2);
	if (n == 1) {
		assert(ready && (reg == 0 || reg == 0x30 || reg == 0x61));
		bus->ptr = reg;
		return result;
	}
	assert(n == 2);
	bus->wrote++;
	if (!reg) {
		assert(data[1] == 0x12);
		if (result == 2 || result == -ENXIO) {
			ready = 0;
			bus->resets++;
			if (!bus->reset_bad)
				memset(bus->regs + 1, 0, 255);
		}
		return result;
	}
	if (fail)
		return result;
	if ((reg == 0x30 || reg == 0x61) && data[1] == 0) {
		sequence = 0;
	} else {
		assert(ready && sequence < 36);
		assert(!memcmp(j706f_capture[sequence], data, 2));
		sequence++;
	}
	bus->regs[reg] = data[1];
	return n;
}
static int i2c_master_recv(struct i2c_client *bus, u8 *value, int n)
{
	assert(rails == 2 && ready && n == 1);
	if (++bus->calls == bus->fail_at && bus->fault <= 0)
		return bus->fault;
	*value = bus->regs[bus->ptr];
	return n;
}

static struct i2c_client bus;
static struct regulator dv, av;
static struct j706f_adc adc;
static void reset_case(void)
{
	assert(!rails);
	sequence = ready = 0;
	bus = (struct i2c_client){};
	bus.regs[0] = 0x4a;
	dv = (struct regulator){ .id = 1, .uv = 1800000 };
	av = (struct regulator){ .id = 2, .uv = 3300000 };
	adc = (struct j706f_adc){ .bus = &bus, .dvcc = &dv, .avcc = &av };
}
int main(void)
{
	const int faults[] = {0, -EIO, -ENXIO, -ETIMEDOUT};

	reset_case();
	assert(!j706f_adc_stop(&adc) && !bus.calls && !rails);
	assert(!j706f_adc_start(&adc) && bus.resets == 1 && sequence == 36);
	assert(adc.running && rails == 2 && bus.calls == 45);
	assert(!j706f_adc_start(&adc) && bus.calls == 45);
	assert(!j706f_adc_stop(&adc) && !adc.running && !rails && bus.calls == 54);
	assert(!j706f_adc_stop(&adc) && bus.calls == 54);
	for (int id = 0; id < 256; id++) {
		if (id == 0x4a)
			continue;
		reset_case();
		bus.regs[0] = id;
		assert(j706f_adc_start(&adc) == -ENODEV && !bus.wrote && !rails);
	}
	for (int i = 0; i < 4; i++) {
		reset_case();
		if (i == 0)
			dv.uv = 0;
		else
			av.uv = (int[]){0, 3000000, 3295999, 3304001}[i];
		assert(j706f_adc_start(&adc) == -ERANGE && !bus.calls && !rails);
	}
	for (int i = 0; i < 2; i++) {
		reset_case();
		struct regulator *r = i ? &av : &dv;
		r->fail_on = 1;
		assert(j706f_adc_start(&adc) == -EAGAIN && !bus.calls && !rails);
		r->fail_on = 0;
		av.uv = i ? 3304000 : 3296000;
		assert(!j706f_adc_start(&adc));
		r->fail_off = 1;
		assert(j706f_adc_stop(&adc) == -EAGAIN && !adc.running && rails == i + 1);
		r->fail_off = 0;
		assert(!j706f_adc_stop(&adc) && !rails);
	}
	for (int i = 0; i < 2; i++) {
		reset_case();
		bus.fail_at = 3;
		bus.fault = -ENXIO;
		bus.reset_bad = 1;
		bus.regs[i ? 0x61 : 0x30] = i ? 16 : 4;
		assert(j706f_adc_start(&adc) == -EIO && !rails && !adc.running && !sequence);
	}
	for (unsigned int index = 1; index <= 54; index++) {
		for (unsigned int i = 0; i < ARRAY_SIZE(faults); i++) {
			reset_case();
			bus.fail_at = index;
			bus.fault = faults[i];
			bool accepted = (index == 3 || index == 48) && faults[i] == -ENXIO;
			int start = j706f_adc_start(&adc);
			assert(!!start == (index <= 45 && !accepted));
			if (!start) {
				int stop = j706f_adc_stop(&adc);
				assert(!!stop == (index > 45 && !accepted));
			}
			assert(!adc.running && !rails && !adc.analog && !adc.digital);
			assert(!(bus.regs[0x30] & 4) && !(bus.regs[0x61] & 16));
		}
	}
	return 0;
}
"""
with tempfile.TemporaryDirectory(dir=args.out) as tmp:
    exe = Path(tmp) / 'adc'
    subprocess.run([os.getenv('HOSTCC', 'cc'), '-std=gnu11', '-O2', '-Wall', '-Wextra',
                    '-Werror', '-x', 'c', '-', '-o', exe], input=test, text=True, check=True)
    subprocess.run([exe], check=True)
print('PASS AC108 37 original writes, 255 wrong IDs, voltage and power faults, 216 bus failures')
