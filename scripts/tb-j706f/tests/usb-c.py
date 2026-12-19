#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise PM6150 sink detection and the NB7VPQ904M using mock registers."""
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
root = Path(__file__).resolve().parents[3]
cc = (root/'drivers/usb/typec/qcom-pm6150-cc.c').read_text()
nb = (root/'drivers/usb/typec/mux/nb7vpq904m.c').read_text()
if args.object:
    nm = subprocess.check_output(['llvm-nm', '-u', args.object], text=True)
    symbols = {s.split()[-1] for s in nm.splitlines()}
    if {s for s in symbols if s.startswith('regmap_')} != {'regmap_read'}:
        raise ValueError('PM6150 status access must be read-only')
    if any(s.startswith(('regulator_', 'usb_role_switch_')) for s in symbols):
        raise ValueError('unexpected power or role control')

test = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8;
typedef int atomic_t;
struct delayed_work { int active; };
enum typec_orientation { TYPEC_ORIENTATION_NONE, TYPEC_ORIENTATION_NORMAL,
			 TYPEC_ORIENTATION_REVERSE };
enum { TYPEC_STATE_SAFE, TYPEC_STATE_USB, TYPEC_DP_STATE_C,
       TYPEC_DP_STATE_D, TYPEC_DP_STATE_E, TYPEC_DP_STATE_F };
#define TYPEC_ACCESSORY_NONE 0
#define USB_TYPEC_DP_SID 0xff01
#define BIT(n) (1UL << (n))
#define GENMASK(h,l) ((BIT((h)+1)-1) & ~(BIT(l)-1))
#define FIELD_PREP(mask,x) ((((unsigned long)(x)) << __builtin_ctzl(mask)) & (mask))
#define FIELD_FIT(mask,x) (!((((unsigned long)(x)) << __builtin_ctzl(mask)) & ~(mask)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
struct device { int len, err, sleep; u8 eq[4]; };
struct i2c_client { struct device dev; };
#define device_property_read_bool(d,n) ((d)->sleep)
#define device_property_present(d,n) ((void)(n), (d)->len >= 0)
#define device_property_count_u8(d,n) ((d)->len)
static int device_property_read_u8_array(struct device *dev, const char *prop, u8 *v, size_t n)
{
	assert(!strcmp(prop, "onnn,usb-equalization") && n == 4);
	memcpy(v, dev->eq, n);
	return dev->err;
}
struct mutex { int depth; };
static void mutex_lock(struct mutex *m) { assert(!m->depth++); }
static void mutex_unlock(struct mutex *m) { assert(!--m->depth); }
static void unlock(struct mutex **m) { mutex_unlock(*m); }
#define guard(t) _guard
#define _guard(m) struct mutex *held __attribute__((cleanup(unlock))) = (m); mutex_lock(held)
struct regmap {
	u8 regs[32], misc[2], snk[2];
	int reads, read_error, writes, write_error;
};
static int regmap_read(struct regmap *map, int addr, unsigned int *out)
{
	int n = map->reads++;
	assert(n < 4 && addr == (n % 2 ? 0x1506 : 0x150b));
	if (n + 1 == map->read_error)
		return -EIO;
	*out = (n % 2 ? map->snk : map->misc)[n/2];
	return 0;
}
static int regmap_write(struct regmap *map, unsigned int addr, u8 val)
{
	assert(addr < sizeof(map->regs));
	if (++map->writes == map->write_error)
		return -EIO;
	map->regs[addr] = val;
	return 0;
}
static int regmap_update_bits(struct regmap *map, unsigned int addr, u8 mask, u8 val)
{
	assert(addr < sizeof(map->regs));
	return regmap_write(map, addr, (map->regs[addr] & ~mask) | (val & mask));
}
#define usleep_range(a,b) assert((a) == 10000 && (b) == 12000)
struct typec_switch { int error; };
struct typec_mux { int error; };
struct typec_switch_dev { struct nb7vpq904m *nb; };
struct typec_retimer { struct nb7vpq904m *nb; };
struct typec_altmode { unsigned int svid; };
struct typec_mux_state { struct typec_altmode *alt; unsigned long mode; void *data; };
struct typec_retimer_state { struct typec_altmode *alt; unsigned long mode; void *data; };
struct typec_port { struct typec_switch_dev *sw; };
struct typec_partner { int registered; };
struct typec_partner_desc { int accessory; };
#define typec_switch_get_drvdata(s) ((s)->nb)
#define typec_retimer_get_drvdata(s) ((s)->nb)
#define typec_switch_set(s,o) ((s)->error)
#define typec_mux_set(s,m) ((void)(m), (s)->error)
static struct typec_partner partner;
static bool partner_error;
#define IS_ERR(p) ((intptr_t)(p) < 0)
#define PTR_ERR(p) ((intptr_t)(p))
static struct typec_partner *typec_register_partner(struct typec_port *p, struct typec_partner_desc *d)
{
	assert(p && !d->accessory && !partner.registered);
	if (partner_error)
		return (void *)(intptr_t)-ENOMEM;
	partner.registered = 1;
	return &partner;
}
static void typec_unregister_partner(struct typec_partner *p)
{
	assert(p == &partner && p->registered);
	p->registered = 0;
}
"""
test += nb[nb.index('#define NB7_CHNA'):nb.index('static const struct regmap_config nb7_regmap')]
test += r"""
#define typec_set_orientation(p,o) nb7vpq904m_sw_set((p)->sw, o)
#define typec_retimer_set(r,s) nb7vpq904m_retimer_set(r, s)
"""
test += cc[cc.index('#define PM6150_CC_BASE'):cc.index('static void pm6150_cc_update')]
test += r"""
static void detection(void)
{
	struct regmap m = {};
	enum typec_orientation o;

	for (int s = 0; s < 256; s++) {
		for (int r = 0; r < 256; r++) {
			m.misc[0] = m.misc[1] = s;
			m.snk[0] = m.snk[1] = r;
			m.reads = 0;
			int ret = pm6150_cc_sense(&m, &o);
			int pull = r & 127;
			if ((s & 0xf9) == 0x29 && (pull == 2 || pull == 4 || pull == 8)) {
				assert(!ret && m.reads == 4 && o == ((s & 2) ? 2 : 1));
			} else {
				assert(o == TYPEC_ORIENTATION_NONE && (!ret || ret == -EAGAIN));
			}
			assert(!m.writes);
		}
	}
	m.misc[0] = m.misc[1] = 0x29;
	m.snk[0] = m.snk[1] = 8;
	for (int i = 1; i <= 4; i++) {
		m.reads = 0;
		m.read_error = i;
		assert(pm6150_cc_sense(&m, &o) == -EIO && !o);
	}
	m.read_error = 0;
	for (int i = 0; i < 8; i++) {
		m.misc[1] = 0x29 ^ (1 << i);
		m.reads = 0;
		int rc = pm6150_cc_sense(&m, &o);
		assert(i == 2 ? (!rc && o == 1) : (rc && !o));
	}
}

static void check_pair(struct regmap *map, unsigned int first)
{
	assert(map->regs[0] == (first ? 0xcb : 0x3b) && map->regs[9] == 2);
	for (unsigned int n = first; n <= first + 1; n++) {
		bool outer = n == 0 || n == 3;
		assert((map->regs[1 + n*2] & 14) == (outer ? 14 : 8));
		assert((map->regs[2 + n*2] & 6) == 6);
		assert((map->regs[24 + n*2] & 3) == (outer ? 3 : 1));
		assert((map->regs[25 + n*2] & 3) == (outer ? 1 : 3));
		assert((map->regs[1 + n*2] & ~14) == (0xa1 & ~14));
		assert((map->regs[2 + n*2] & ~6) == (0xa1 & ~6));
	}
}

int main(void)
{
	struct regmap regs = {};
	struct i2c_client client = { .dev = { .len = -1 } };
	struct typec_switch upstream = {};
	struct typec_mux mux = {};
	struct nb7vpq904m nb = { .client = &client, .regmap = &regs,
				  .typec_switch = &upstream, .typec_mux = &mux };
	struct typec_switch_dev sw = { &nb };
	struct typec_retimer retimer = { &nb };
	struct typec_port port = { &sw };
	struct pm6150_cc monitor = { .port = &port, .retimer = &retimer };

	detection();
	assert(!nb7vpq904m_read_tuning(&nb));
	assert(!memcmp(nb.usb_eq, (u8[]){4,4,4,4}, 4));
	for (int i = 0; i < 8; i++) {
		client.dev.len = i;
		assert(nb7vpq904m_read_tuning(&nb) == (i == 4 ? 0 : -EINVAL));
	}
	client.dev = (struct device){ .sleep = 1, .len = 4, .eq = {7,4,4,7} };
	for (int i = 0; i < 4; i++) {
		u8 saved = client.dev.eq[i];
		for (int v = 8; v < 256; v++) {
			client.dev.eq[i] = v;
			assert(nb7vpq904m_read_tuning(&nb) == -EINVAL);
		}
		client.dev.eq[i] = saved;
	}
	client.dev.err = -EIO;
	assert(nb7vpq904m_read_tuning(&nb) == -EIO);
	client.dev.err = 0;
	assert(!nb7vpq904m_read_tuning(&nb));
	memset(regs.regs, 0xa1, sizeof(regs.regs));
	assert(!pm6150_cc_route(&monitor, 0) && regs.regs[0] == 0xfa);
	for (int flipped = 0; flipped < 2; flipped++) {
		nb.swap_data_lanes = flipped;
		for (int i = 0; i < 1000; i++) {
			int o = 1 + (i & 1);
			assert(!pm6150_cc_route(&monitor, o) && partner.registered);
			check_pair(&regs, (flipped ^ (o == 2)) ? 0 : 2);
			int n = regs.writes;
			assert(!pm6150_cc_route(&monitor, o) && regs.writes == n);
		}
		assert(!pm6150_cc_route(&monitor, 0) && !partner.registered);
		assert(regs.regs[0] == 0xfa);
	}
	nb.swap_data_lanes = false;
	for (int o = 1; o <= 2; o++) {
		for (int i = 1; i <= 11; i++) {
			regs.write_error = regs.writes + i;
			assert(pm6150_cc_route(&monitor, o) == -EIO && !partner.registered);
			assert(regs.regs[0] == 0xfa);
			assert(!pm6150_cc_route(&monitor, o));
			check_pair(&regs, o == 1 ? 2 : 0);
			assert(!pm6150_cc_route(&monitor, 0));
		}
	}
	partner_error = true;
	assert(pm6150_cc_route(&monitor, 1) == -ENOMEM && !partner.registered);
	partner_error = false;
	assert(!pm6150_cc_route(&monitor, 2));
	upstream.error = -ENXIO;
	assert(pm6150_cc_route(&monitor, 1) == -ENXIO && !partner.registered);
	upstream.error = 0;
	assert(!pm6150_cc_route(&monitor, 1));
	mux.error = -EBUSY;
	assert(pm6150_cc_route(&monitor, 2) == -EBUSY && !partner.registered);
	mux.error = 0;
	assert(!pm6150_cc_route(&monitor, 2));
	assert(!pm6150_cc_route(&monitor, 0) && !partner.registered);
	assert(!nb.lock.depth);
	return 0;
}
"""
with tempfile.TemporaryDirectory(dir=args.out) as tmp:
    path = Path(tmp) / 'cc'
    subprocess.run([os.getenv('HOSTCC', 'cc'), '-x', 'c', '-', '-std=gnu11',
                    '-O2', '-Wall', '-Wextra', '-Werror', '-o', path],
                   input=test, text=True, check=True)
    subprocess.run([path], check=True, timeout=5)
print('PASS 65536 CC cases, 2000 route changes, 22 I2C retries and 992 invalid USB EQ codes')
