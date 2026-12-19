#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test the actual Qualcomm HCI UART power and baud helpers without a port."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('out', type=Path)
args = parser.parse_args()
args.out.mkdir(parents=True, exist_ok=True)
root = Path(__file__).resolve().parents[3]
bt = root / 'drivers/bluetooth'
header = (bt / 'btqca.h').read_text()
driver = (bt / 'hci_qca.c').read_text()
clocks = (root / 'drivers/clk/qcom/gcc-sm7150.c').read_text()
table = clocks.split('ftbl_gcc_qupv3_wrap0_s0_clk_src[] = {')[1].split('};')[0]
source = clocks.split('gcc_qupv3_wrap0_s3_clk_src = {')[1].split('};')[0]
rates = [int(x) for x in re.findall(r'F\((\d+),', table)]
if '.freq_tbl = ftbl_gcc_qupv3_wrap0_s0_clk_src' not in source:
    raise ValueError('unexpected SE3 clock source')
for baud in (2400, 115200, 3000000):
    for sampling in (16, 32):
        if not any(rate % (baud * sampling) == 0 and
                   1 <= rate // (baud * sampling) <= 4095 for rate in rates):
            raise ValueError(f'cannot synthesize {baud} with {sampling} samples')


def enum(source, name):
    start = source.index('enum ' + name + ' {')
    return source[start:source.index('};', start) + 2] + '\n'


test = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
typedef uint8_t u8;
struct hci_dev { struct hci_uart *hu; };
struct qca_data { int txq, flags, drop_ev_comp; };
struct hci_uart_proto { unsigned int init_speed, oper_speed; };
struct hci_uart {
	struct hci_dev *hdev;
	struct qca_data *priv;
	struct hci_uart_proto *proto;
	unsigned int init_speed, oper_speed;
	int serdev;
};
struct sk_buff { int type; u8 bytes[5]; };
static struct sk_buff packet;
static unsigned long jiffies;
static unsigned int ticks, drain_at, baud, flow, waits, acked, ack_waits;
static int returns, fail_alloc, pulse, delays;
#define QCA_DROP_VENDOR_EVENT 1
#define HCI_CMD_TIMEOUT 2000
#define HCI_COMMAND_PKT 1
#define bt_dev_dbg(...) do {} while (0)
#define bt_dev_err(...) do {} while (0)
#define time_after_eq(a, b) ((long)((a) - (b)) >= 0)
#define msecs_to_jiffies(t) (t)
#define hci_get_drvdata(h) ((h)->hu)
#define qca_soc_type(hu) QCA_WCN3990
#define bt_skb_alloc(n, f) (fail_alloc ? NULL : &packet)
#define hci_skb_pkt_type(skb) ((skb)->type)
#define skb_put_data(skb, src, len) memcpy((skb)->bytes, src, len)
#define hci_uart_tx_wakeup(hu) assert((hu)->priv->txq)
#define hci_uart_set_baudrate(hu, s) abort()
#define reinit_completion(comp) (*(comp) = 0)
#define set_bit(b, f) (*(f) |= (b))
#define clear_bit(b, f) (*(f) &= ~(b))
#define wait_for_completion_timeout(comp, t) (ack_waits++, acked)
#define msleep(t) do { delays = (t) * 1000; } while (0)
#define serdev_device_write_flush(d) assert((d) == 1)
static void usleep_range(unsigned int min, unsigned int max)
{
	assert(max >= min);
	if (min == 100) {
		assert(++ticks <= HCI_CMD_TIMEOUT);
		jiffies++;
	} else {
		delays = min;
	}
}
static void hci_uart_set_flow_control(struct hci_uart *hu, bool stop)
{
	assert(hu->serdev == 1 && flow != stop);
	flow = stop;
}
static void serdev_device_set_baudrate(int port, unsigned int s)
{
	assert(port == 1);
	baud = s;
}
static int serdev_device_write_buf(int port, const u8 *v, size_t n)
{
	assert(port == 1 && n == 1 && flow);
	pulse = *v;
	return returns;
}
static void serdev_device_wait_until_sent(int port, int timeout)
{
	assert(port == 1 && timeout == 100 && flow);
	waits++;
}
static void skb_queue_tail(int *queue, struct sk_buff *p)
{
	assert(flow && !*queue && p->type == 1);
	assert(!memcmp(p->bytes, (u8[]){1, 0x48, 0xfc, 1, 14}, 5));
	*queue = 1;
}
static bool skb_queue_empty(int *queue)
{
	if (ticks >= drain_at)
		*queue = 0;
	return !*queue;
}
"""
test += enum(header, 'qca_baudrate') + enum(header, 'qca_btsoc_type')
test += enum(driver, 'qca_speed_type')
for macro in ('QCA_WCN3990_POWERON_PULSE', 'QCA_WCN3990_POWEROFF_PULSE', 'CMD_TRANS_TIMEOUT_MS'):
    test += re.search(r'^#define ' + macro + r'\s+[^\n]+', header + driver, re.M)[0] + '\n'
test += driver[driver.index('static uint8_t qca_get_baudrate_value'):
               driver.index('static int qca_send_crashbuffer(struct hci_uart *hu)\n{')]
test += r"""
int main(void)
{
	struct hci_dev hdev;
	struct qca_data priv = {};
	struct hci_uart_proto proto = {115200, 3000000};
	struct hci_uart hu = {.hdev = &hdev, .priv = &priv, .proto = &proto, .serdev = 1};

	hdev.hu = &hu;
	assert(!qca_check_speeds(&hu));
	assert(!qca_set_speed(&hu, QCA_INIT_SPEED) && baud == 115200);
	for (int on = 0; on <= 1; on++) {
		int cases[] = {-ETIMEDOUT, -ENODEV, -EIO, 0, 1, 2};

		for (int i = 0; i < 6; i++) {
			waits = delays = 0;
			returns = cases[i];
			int rc = qca_send_power_pulse(&hu, on);
			assert(!flow && pulse == (on ? 0xfc : 0xc0));
			if (returns == 1) {
				assert(!rc && waits == 1 && delays == (on ? 100000 : 1000));
			} else {
				assert(rc == (returns < 0 ? returns : -EIO));
				assert(!waits && !delays);
			}
		}
	}
	for (int rollover = 0; rollover < 2; rollover++) {
		for (unsigned int n = 0; n < 6; n++) {
			unsigned int at[] = {0, 1, 100, 1999, 2001, UINT_MAX};
			drain_at = at[n];
			for (acked = 0; acked <= 1; acked++) {
				jiffies = rollover ? ULONG_MAX - 50 : 0;
				waits = ticks = ack_waits = 0;
				baud = 115200;
				priv.txq = 0;
				int rc = qca_set_speed(&hu, QCA_OPER_SPEED);
				assert(!flow && !priv.flags);
				if (drain_at > 2000) {
					assert(rc == -ETIMEDOUT && ticks == 2000);
					assert(!ack_waits && !waits && baud == 115200);
				} else {
					assert(rc == (acked ? 0 : -ETIMEDOUT));
					assert(waits == 1 && ticks == drain_at && ack_waits == 1);
					assert(baud == 3000000);
				}
			}
		}
	}
	fail_alloc = 1;
	ack_waits = 0;
	assert(qca_set_speed(&hu, QCA_OPER_SPEED) == -ENOMEM);
	assert(!ack_waits && !flow && !priv.flags);
	return 0;
}
"""
with tempfile.TemporaryDirectory(dir=args.out) as tmp:
    path = Path(tmp) / 'geni-uart'
    subprocess.run([os.getenv('HOSTCC', 'cc'), '-x', 'c', '-', '-std=gnu11',
                    '-O2', '-Wall', '-Wextra', '-Werror', '-o', path],
                   input=test, text=True, check=True)
    subprocess.run([path], check=True, timeout=5)
print('PASS WCN3990 3 clock rates, 12 pulse cases, 24 queue/ack cases and allocation error')
