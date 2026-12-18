#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check all possible J706F GPU speed bytes without accessing fuses or a GPU."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[3] / 'drivers/gpu/drm/msm/adreno'
out = Path(sys.argv[1]).resolve()
out.mkdir(parents=True, exist_ok=True)
src = (root/'a6xx_gpu.c').read_text()
hdr = (root/'adreno_gpu.h').read_text()
catalog = (root/'a6xx_catalog.c').read_text()
device = catalog.split('.machine = "lenovo,tb-j706f",', 1)[1].split('\n	}, {', 1)[0]
for key in ('ADRENO_QUIRK_REQUIRE_SPEEDBIN', 'ADRENO_QUIRK_REQUIRE_ZAP',
            'ADRENO_CHIP_IDS(0x06010800)', '"a618_gmu.bin"', '"a630_sqe.fw"'):
    if key not in device:
        raise ValueError('missing TB-J706F GPU constraint: ' + key)
if catalog.index('.machine = "lenovo,tb-j706f"') > catalog.index('.machine = "qcom,sm7150"'):
    raise ValueError('generic SM7150 entry would mask the specific machine')

test = r"""
#include <stdint.h>
#include <limits.h>
#include <assert.h>
#include <errno.h>
typedef uint32_t u32;
#define BIT(i) (1U << (i))
#define DRM_DEV_ERROR(...) ((void)0)
struct device { int rc; unsigned int fuse, mask; };
static int dev_err_probe(struct device *d, int rc, const char *msg, ...) { return rc; }
static int adreno_read_speedbin(struct device *d, u32 *bin)
{
	*bin = d->fuse;
	return d->rc;
}
static int devm_pm_opp_set_supported_hw(struct device *d, u32 *mask, unsigned int n)
{
	assert(n == 1 && !d->mask);
	d->mask = *mask;
	return 0;
}
"""
test += re.search(r'struct adreno_speedbin \{[^}]+\};', hdr).group(0) + '\n'
test += 'struct adreno_info { struct adreno_speedbin *speedbins; uint64_t quirks; };\n'
for line in hdr.splitlines():
    if line.startswith(('#define ADRENO_SPEEDBINS(', '#define ADRENO_QUIRK_REQUIRE_')):
        test += line + '\n'
test += src[src.index('static u32 fuse_to_supp_hw('):src.index('static const struct adreno_gpu_funcs funcs')]
test += 'static struct adreno_info info = { .quirks = ADRENO_QUIRK_REQUIRE_SPEEDBIN,\n'
test += device[device.index('.speedbins ='):].strip() + '\n};\n'
test += r"""
int main(void)
{
	static const unsigned int valid[256] = {
		[0] = 1, [128] = 2, [146] = 4, [167] = 8, [172] = 16
	};
	struct device dev = {};

	for (dev.fuse = 0; dev.fuse < 256; dev.fuse++) {
		dev.mask = 0;
		int ret = a6xx_set_supported_hw(&dev, &info);
		assert(ret == (valid[dev.fuse] ? 0 : -ENODEV));
		assert(dev.mask == valid[dev.fuse]);
	}
	dev.rc = -EIO;
	assert(a6xx_set_supported_hw(&dev, &info) == -EIO && !dev.mask);
	dev.rc = -ENOENT;
	assert(a6xx_set_supported_hw(&dev, &info) == -ENOENT && !dev.mask);
	info.quirks = 0;
	assert(!a6xx_set_supported_hw(&dev, &info) && !dev.mask);
	dev.rc = 0;
	assert(!a6xx_set_supported_hw(&dev, &info) && dev.mask == BIT(0));
	return 0;
}
"""
with tempfile.TemporaryDirectory(dir=out) as tmp:
    exe = Path(tmp) / 'adreno-test'
    subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Werror', '-no-pie',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-x', 'c', '-', '-o', exe], input=test, text=True,
                   env=dict(os.environ, TMPDIR=tmp), check=True)
    subprocess.run([exe], cwd=tmp, check=True)
print('PASS five Adreno bins, 251 unknown values, missing fuse, I/O errors and generic defaults')
