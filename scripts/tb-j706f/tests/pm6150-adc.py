#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare PM6150 ADC scalers to the Lenovo 4.14 conversion functions."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
SOURCE = 'drivers/iio/adc/qcom-vadc-common.c'
REFERENCE = '48272ed86a674f46df0340d77c18ad0fa64bf3b61bb2ec291b0920aebb745cba'

BASE = r"""
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#include <stdbool.h>
#include <assert.h>
typedef int32_t s32;
typedef int64_t s64;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint16_t u16;
#define ARRAY_SIZE(a) (sizeof(a)/sizeof(a[0]))
#define do_div(n,d) ((n) /= (d))
#define div64_s64(a,b) ((s64)(a)/(s64)(b))
struct u32_fract { u32 numerator, denominator; };
struct vadc_prescale_ratio { u32 num, den; };
struct adc5_data { u32 full_scale_code_volt; };
struct adc_data { u32 full_scale_code_volt; };
struct vadc_map_pt { s32 x, y; };
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "run on a little-endian host");
_Static_assert(sizeof(int) == 4, "32-bit integers required");
"""

MAIN = r"""
    for (int n = 0; n <= UINT16_MAX; n++) {
        int result[3];

        assert(!qcom_vadc_scale_hw_smb_temp(&one, &adc, n, &result[0]));
        assert(!qcom_vadc_scale_hw_chg5_temp(&one, &adc, n, &result[1]));
        assert(!qcom_vadc_scale_hw_calib_therm(&one, &adc, n, &result[2]));
        assert(fwrite(result, sizeof(*result), 3, stdout) == 3);
#ifndef LEGACY
        for (size_t i = 0; i < ARRAY_SIZE(adc5_prescale_ratios); i++) {
            const struct u32_fract *p = &adc5_prescale_ratios[i];
            int sample;
            s64 uv = n > 0x7fff ? 0 : (s64)n * 1875000 / 0x70e4;
            int expect = 419400 - uv * p->denominator * 100 / (p->numerator * 356);

            assert(!qcom_vadc_scale_hw_smb_temp(p, &adc, n, &sample));
            assert(sample == expect);
        }
#endif
    }
    return 0;
}
"""


def function(source, name):
    prefix = 'static inline int ' if name.startswith('fixp') else 'static int '
    start = source.rindex(prefix + name + '(')
    return source[start:source.index('\n}', start) + 2] + '\n'


def table(source, declaration):
    start = source.index('static const struct ' + declaration + '[]')
    return source[start:source.index('\n};', start)+3] + '\n'


def exercise(root, tmp, legacy):
    source = (root / SOURCE).read_text()
    header = (root / ('drivers/iio/adc/qcom-vadc-common.h' if legacy else
                      'include/linux/iio/adc/qcom-vadc-common.h')).read_text()
    code = BASE
    names = ['VADC5_MAX_CODE', 'PMIC5_SMB_TEMP_CONSTANT', 'PMIC5_SMB_TEMP_SCALE_FACTOR',
             'PMIC5_CHG_TEMP_SCALE_FACTOR']
    if legacy:
        names.append('ADC_HC_VDD_REF')
    for name in names:
        code += re.search(r'^#define ' + name + r'\s+\S+', header, re.M)[0] + '\n'
    if legacy:
        code += '#define LEGACY 1\n'
    else:
        code += function((root / 'include/linux/fixp-arith.h').read_text(),
                         'fixp_linear_interpolate')
        code += function(source, 'qcom_vadc_scale_code_voltage_factor')
        code += table(source, 'u32_fract adc5_prescale_ratios')
    code += table(source, 'vadc_map_pt adcmap_100k_104ef_104fb_1875_vref')
    for name in ('map_voltage_temp', 'scale_hw_calib_therm', 'scale_hw_smb_temp',
                 'scale_hw_chg5_temp'):
        code += function(source, 'qcom_vadc_' + name)
    code += 'int main(void) {\n'
    code += 'struct ' + ('vadc_prescale_ratio' if legacy else 'u32_fract') + ' one = {1, 1};\n'
    code += 'struct ' + ('adc_data' if legacy else 'adc5_data') + ' adc = {0x70e4};\n'
    exe = Path(tmp) / 'scalers'
    subprocess.run(['gcc', '-std=gnu11', '-Wall', '-Werror', '-O2', '-no-pie',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-x', 'c', '-', '-o', exe], input=code + MAIN,
                   env=dict(os.environ, TMPDIR=tmp), text=True, check=True)
    output = subprocess.check_output([exe], cwd=tmp)
    if len(output) != 65536 * 12 or hashlib.sha256(output).hexdigest() != REFERENCE:
        raise ValueError('SMB, charger or connector temperature conversion mismatch')
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('out', type=Path)
    parser.add_argument('--legacy', type=Path, help='optional trusted Lenovo 4.14 kernel source')
    args = parser.parse_args()
    args.out.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=args.out.resolve()) as tmp:
        current = exercise(ROOT, tmp, False)
        if args.legacy and exercise(args.legacy, tmp, True) != current:
            raise ValueError('legacy ADC conversion differs')
    print('PASS PM6150 SMB, charger and connector scalers, 196608 values and all prescalers')


if __name__ == '__main__':
    main()
