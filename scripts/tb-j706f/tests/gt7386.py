#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the GT7386 report parser and tracking code with synthetic frames."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[3]
out = Path(sys.argv[1]).resolve()
out.mkdir(exist_ok=True, parents=True)
driver = (root / "drivers/input/touchscreen/goodix_gt7386.c").read_text()
test = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef int16_t s16;
static u16 get_unaligned_le16(const u8 *p) { return p[0] | p[1] << 8; }
"""
test += driver[driver.index("#define GT_VERSION"):driver.index("struct gt7386 {")]
test += r"""
static void close_frame(u8 *b, int n)
{
	b[n-1] = 0;
	for (int i = 1; i < n-1; i++)
		b[n-1] -= b[i];
}
int main(void)
{
	struct gt7386_frame f = {};
	u8 b[GT_FRAME_LEN] = {GT_READY};
	u8 ids[GT_MAX];
	int slots[GT_MAX];

	memset(ids, GT_UNUSED, sizeof(ids));
	for (int flags = 0; flags < 256; flags++) {
		b[1] = flags;
		int n = gt7386_size(b);
		int count = flags & 15;
		int pen = count && (flags & GT_PEN);
		if (count > GT_MAX) {
			assert(n < 0);
			continue;
		}
		assert(n == 4 + 8 * count + 4 * pen && n <= GT_FRAME_LEN);
		memset(b+2, 0, sizeof(b)-2);
		for (int j = 0; j < count; j++) {
			u8 *p = b + 2 + j * 8;
			p[0] = j * 11;
			p[2] = 10;
			p[3] = 64;
			p[4] = 6;
			p[5] = 100;
		}
		if (pen) {
			u8 *p = b + 2 + (count-1)*8;
			p[0] = 0x80;
			p[7] = 0x18; p[8] = 0xfc;
			p[9] = 0xe8; p[10] = 0x03;
			b[n-2] = 0x30;
		}
		close_frame(b,n);
		for (int len = 0; len < n; len++)
			assert(gt7386_decode(b, len, &f) < 0);
		assert(!gt7386_decode(b, n, &f));
		assert(f.fingers == count - pen && f.pen == pen);
		if (pen)
			assert(f.tilt_x == -10 && f.tilt_y == 10 && f.buttons == 3);
		gt7386_slots(ids, &f, slots);
		for (int i = 0; i < f.fingers; i++) {
			assert(f.points[i].x == 2560 && f.points[i].y == 1600);
			assert(ids[i] == i * 11 && slots[i] == i);
		}
		if (count) {
			b[n-1] ^= 1;
			assert(gt7386_decode(b,n,&f) == -EBADMSG);
		}
	}
	b[0] = 0;
	assert(gt7386_size(b) == -ENODATA);
	b[0] = GT_READY;
	b[1] = 2;
	b[2] = b[10] = 4;
	close_frame(b,20);
	assert(gt7386_decode(b,20,&f) == -EINVAL);
	b[10] = 3;
	b[4] = 11;
	close_frame(b,20);
	assert(gt7386_decode(b,20,&f) == -ERANGE);

	memset(ids, GT_UNUSED, GT_MAX);
	f.fingers = GT_MAX;
	for (int run = 0; run < 5000; run++) {
		for (int j = 0; j < GT_MAX; j++) {
			f.points[j].id = (run % 2) * 10 + j;
			f.points[j].size = 16;
		}
		gt7386_slots(ids,&f,slots);
		for (int j = 0; j < GT_MAX; j++) {
			assert(slots[j] == j);
			assert(ids[j] == f.points[j].id);
		}
	}
	f.points[0].id = 19;
	f.points[9].id = 10;
	f.points[3].size = 0;
	gt7386_slots(ids,&f,slots);
	assert(slots[9] == 0 && slots[0] == 9 && slots[3] == -1);
	return 0;
}
"""
with tempfile.TemporaryDirectory(dir=out) as tmp:
    exe = Path(tmp) / "gt7386-test"
    subprocess.run(["gcc", "-std=gnu11", "-O2", "-Wall", "-Werror", "-no-pie",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-x", "c", "-", "-o", exe], input=test, text=True, check=True,
                   env=dict(os.environ, TMPDIR=tmp))
    subprocess.run([exe], cwd=tmp, check=True)
print("GT7386 report flags, lengths, checksums, touch, stylus and slot reuse passed")
