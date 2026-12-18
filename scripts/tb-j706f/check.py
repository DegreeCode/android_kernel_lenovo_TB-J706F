#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify the build, not the Android userspace or physical hardware."""
import argparse
import gzip
from pathlib import Path
import re
import struct
import subprocess
import sys
import zlib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FRAGMENT = ROOT / "arch/arm64/configs/tb-j706f.fragment"
BOARD = "arch/arm64/boot/dts/qcom/sm7150-lenovo-tb-j706f.dtb"


def require(ok, message):
    if not ok:
        raise ValueError(message)


def configuration(data):
    lines = data.decode().splitlines()
    for line in FRAGMENT.read_text().splitlines():
        if line.startswith('CONFIG_'):
            require(lines.count(line) == 1, f'Configuration mismatch: {line}')
        elif line.startswith('# CONFIG_') and line.endswith(' is not set'):
            name = line[2:].split()[0]
            require(not any(s.startswith(name + '=') for s in lines), f'Unexpected {name}')
    required = """
        ARM64 ARM64_4K_PAGES ARCH_QCOM ARM64_PAN ARM64_SW_TTBR0_PAN
        UNMAP_KERNEL_AT_EL0 STACKPROTECTOR_STRONG CFI INIT_STACK_ALL_ZERO
        SLAB_FREELIST_RANDOM SLAB_FREELIST_HARDENED FORTIFY_SOURCE DEBUG_LIST
        RANDOMIZE_BASE HARDENED_USERCOPY STRICT_KERNEL_RWX STRICT_MODULE_RWX
        SECURITY_SELINUX SECCOMP_FILTER SECURITY_DMESG_RESTRICT
        BPF BPF_SYSCALL BPF_JIT_ALWAYS_ON BPF_LSM CGROUP_BPF DEBUG_INFO_BTF
        CGROUPS CPUSETS MEMCG PSI NET_CLS_BPF NET_ACT_BPF NETFILTER_XT_MATCH_BPF
        ANDROID_BINDER_IPC ANDROID_BINDERFS MEMFD_CREATE USERFAULTFD
        EXT4_FS F2FS_FS EROFS_FS FUSE_FS FS_ENCRYPTION FS_VERITY BLK_DEV_DM
        DM_CRYPT DM_VERITY BLK_INLINE_ENCRYPTION BOOT_CONFIG IKCONFIG_PROC
        SCSI_UFSHCD SCSI_UFS_CRYPTO SCSI_UFS_QCOM PHY_QCOM_QMP_UFS
        INTERCONNECT_QCOM_SM7150 SM_GCC_7150 PINCTRL_SM7150 QCOM_RPMHPD
        ARM_PSCI_FW ARM_QCOM_CPUFREQ_HW CPU_FREQ_DEFAULT_GOV_SCHEDUTIL
        CPU_THERMAL THERMAL_OF THERMAL_DEFAULT_GOV_STEP_WISE QCOM_TSENS
        QCOM_SPMI_TEMP_ALARM QCOM_SPMI_ADC5 POWER_RESET_QCOM_PON
        QCOM_GENI_SE QCOM_GPI_DMA ARM_SMMU ARM_SMMU_QCOM
        ARM_SMMU_DISABLE_BYPASS_BY_DEFAULT IOMMU_DEFAULT_DMA_STRICT
        POWER_SUPPLY I2C_QCOM_GENI BATTERY_BQ27XXX BATTERY_BQ27XXX_I2C
        USB_DWC3_QCOM USB_CONFIGFS_F_FS DRM_MSM_DPU DRM_MSM_DSI_10NM_PHY
        DRM_PANEL_RAYDIUM_RM69380 TOUCHSCREEN_GOODIX_GT7386
    """.split()
    missing = [n for n in required if 'CONFIG_' + n + '=y' not in lines]
    require(not missing, f'Missing built-ins: {missing}')
    require('CONFIG_ANDROID_BINDER_DEVICES="binder,hwbinder,vndbinder"' in lines,
            'Unexpected Binder device list')
    print(f'PASS {len(required)} built-ins and board fragment')


def image(out, config):
    boot = out / 'arch/arm64/boot'
    payload = (boot / 'Image.gz').read_bytes()
    raw = gzip.decompress(payload)
    require(raw == (boot / 'Image').read_bytes(), 'Image.gz mismatch')
    require(raw[56:60] == b'ARM\x64' and len(raw) > 4096, 'ARM64 Image header')
    release = (out / 'include/config/kernel.release').read_text().strip()
    require(re.fullmatch(r'6\.18\.\d+-tb-j706f', release), release)
    require(b'Linux version ' + release.encode() + b' ' in raw, 'Kernel version mismatch')
    needle = b'IKCFG_ST\x1f\x8b'
    require(raw.count(needle) == 1, 'Missing or duplicate IKCONFIG')
    dec = zlib.decompressobj(31)
    embedded = dec.decompress(raw[raw.index(needle) + 8:])
    require(dec.eof and dec.unused_data.startswith(b'IKCFG_ED') and embedded == config,
            'Embedded config mismatch')
    for token in (b'lenovo,j706f-edo-rm69380', b'goodix,gt7386', b'qcom,sm7150-tlmm',
                  b'qcom,sm7150-gcc', b'qcom,sm7150-qmp-ufs-phy', b'ti,bq27541'):
        require(token in raw, f'Missing driver: {token!r}')
    print(f'PASS {release} Image {len(raw)} bytes, gzip {len(payload)} bytes')
    modules = (out / 'modules.order').read_text().splitlines()
    require(modules and len(modules) == len(set(modules)), 'Invalid module list')
    for entry in modules:
        obj = Path(entry).with_suffix('.ko')
        require(not obj.is_absolute() and '..' not in obj.parts, 'Unsafe module path')
        data = (out / obj).read_bytes()
        require(data.startswith(b'\x7fELF\x02\x01') and struct.unpack_from('<H',data,18)[0] == 183,
                f'Not ARM64 ELF: {obj}')
        require(b'vermagic=' + release.encode() + b' ' in data, f'Module mismatch: {obj}')
    print(f'PASS {len(modules)} modules built from this source tree')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('out', type=Path)
    parser.add_argument('--config-only', action='store_true')
    parser.add_argument('--dtbs-only', action='store_true')
    args = parser.parse_args()
    output = args.out.resolve()
    config = (output / '.config').read_bytes()
    configuration(config)
    if not args.config_only:
        subprocess.run([sys.executable, '-B', HERE/'tests/board.py', output/BOARD], check=True)
        if not args.dtbs_only:
            image(output, config)
