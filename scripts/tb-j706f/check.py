#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify the build, not the Android userspace or physical hardware."""
import argparse
import gzip
from pathlib import Path
import runpy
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


def release_info(out, *, allow_legacy=True):
    """Check the board release independently of any KMI inferred by Android."""
    naming = runpy.run_path(str(HERE / 'revanta-version.py'))
    linux, ack, short = naming['versions']()
    suffix = ack + short
    release = (out / 'include/config/kernel.release').read_text().removesuffix('\n')
    # Old builds remain verifiable, but cannot substitute for new outputs.
    if allow_legacy:
        for historical in ('-tb-j706f', *naming['HISTORICAL']):
            if release == '6.18.68-android17-6' + historical:
                suffix = ack + historical
                break
    require(release == linux + suffix, f'Unexpected kernel release: {release}')
    config = (out / '.config').read_text().splitlines()
    require([s for s in config if s.startswith('CONFIG_LOCALVERSION=')] ==
            [f'CONFIG_LOCALVERSION="{suffix}"'], 'Kernel release and configuration differ')
    require((out / 'include/generated/utsrelease.h').read_text().splitlines() ==
            [f'#define UTS_RELEASE "{release}"'], 'Generated UTS release mismatch')
    return release, linux, linux.rsplit('.', 1)[0] + ack


def configuration(data):
    lines = data.decode().splitlines()
    for line in FRAGMENT.read_text().splitlines():
        if line.startswith('CONFIG_LOCALVERSION='):
            continue  # release_info verifies this against both generated files.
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
        SYSTEM_TRUSTED_KEYRING MODULE_SIG MODULE_SIG_ALL MODULE_SIG_FORCE MODULE_SIG_SHA512
        MODVERSIONS BASIC_MODVERSIONS GENDWARFKSYMS
        TB_J706F_ROW_HANDOFF NVMEM_QCOM_QFPROM QCOM_SCM QCOM_Q6V5_PAS
        QCOM_SYSMON QCOM_MDT_LOADER QCOM_SMEM QCOM_SMP2P QCOM_AOSS_QMP
        BPF BPF_SYSCALL BPF_JIT_ALWAYS_ON BPF_LSM CGROUP_BPF DEBUG_INFO_BTF
        CGROUPS CPUSETS MEMCG PSI NET_CLS_BPF NET_ACT_BPF NETFILTER_XT_MATCH_BPF
        ANDROID_BINDER_IPC ANDROID_BINDERFS MEMFD_CREATE USERFAULTFD
        EXT4_FS F2FS_FS EROFS_FS FUSE_FS FS_ENCRYPTION FS_VERITY BLK_DEV_DM
        DM_CRYPT DM_VERITY DM_VERITY_FEC DM_DEFAULT_KEY BLK_INLINE_ENCRYPTION
        BLK_INLINE_ENCRYPTION_FALLBACK FS_ENCRYPTION_INLINE_CRYPT BOOT_CONFIG IKCONFIG_PROC
        SCSI_UFSHCD SCSI_UFSHCD_PCI SCSI_UFS_CRYPTO SCSI_UFS_QCOM PHY_QCOM_QMP_UFS
        QCOM_INLINE_CRYPTO_ENGINE
        INTERCONNECT_QCOM_SM7150 SM_GCC_7150 PINCTRL_SM7150 QCOM_RPMHPD
        ARM_PSCI_FW ARM_QCOM_CPUFREQ_HW CPU_FREQ_DEFAULT_GOV_SCHEDUTIL
        CPU_THERMAL THERMAL_OF THERMAL_DEFAULT_GOV_STEP_WISE QCOM_TSENS
        QCOM_SPMI_TEMP_ALARM QCOM_SPMI_ADC5 POWER_RESET_QCOM_PON
        QCOM_GENI_SE QCOM_GPI_DMA ARM_SMMU ARM_SMMU_QCOM
        ARM_SMMU_DISABLE_BYPASS_BY_DEFAULT IOMMU_DEFAULT_DMA_STRICT
        SPMI_MSM_PMIC_ARB MFD_SPMI_PMIC QCOM_PM6150_USBIN SENSORS_IIO_HWMON
        RESET_GPIO GPIO_PL061 REGULATOR_FIXED_VOLTAGE SND_PCM SND_SOC
        POWER_SUPPLY I2C_QCOM_GENI BATTERY_BQ27XXX BATTERY_BQ27XXX_I2C
        TYPEC_MUX_NB7VPQ904M TYPEC_QCOM_PM6150_CC
        PHY_QCOM_QUSB2 PHY_QCOM_QMP_COMBO USB_DWC3_QCOM USB_CONFIGFS_F_FS USB_CONFIGFS_RNDIS
        USB_CONFIGFS_NCM USB_CONFIGFS_F_HID USB_CONFIGFS_MASS_STORAGE DRM_MSM_DPU DRM_MSM_DSI_10NM_PHY
        DRM_PANEL_RAYDIUM_RM69380 TOUCHSCREEN_GOODIX_GT7386
        HID_GENERIC HID_MULTITOUCH HID_LENOVO_J706F I2C_HID_OF I2C_HID_CORE INPUT_EVDEV
        SERIAL_QCOM_GENI SERIAL_DEV_BUS SERIAL_DEV_CTRL_TTYPORT BT_HCIUART_SERDEV
        BT_HCIUART_QCA ATH10K_CE QCOM_QMI_HELPERS CFG80211_REQUIRE_SIGNED_REGDB
        CFG80211_USE_KERNEL_REGDB_KEYS
    """.split()
    missing = [n for n in required if 'CONFIG_' + n + '=y' not in lines]
    require(not missing, f'Missing built-ins: {missing}')
    require('CONFIG_ANDROID_BINDER_DEVICES="binder,hwbinder,vndbinder"' in lines,
            'Unexpected Binder device list')
    require({line for line in lines if 'KUNIT' in line and line.endswith(('=y', '=m'))} ==
            {'CONFIG_KUNIT=m'}, 'Unexpected KUnit suite or automatic execution')
    require(not any(line.startswith('CONFIG_OF_DYNAMIC=') for line in lines),
            'The static board must not change device tree ABI')
    print(f'PASS {len(required)} built-ins and board fragment')


def certificates(out, raw):
    names = {'_text', 'system_certificate_list', 'system_certificate_list_size',
             'module_cert_size'}
    symbols = {}
    with (out / 'System.map').open() as table:
        for line in table:
            fields = line.split()
            if len(fields) >= 3 and fields[2] in names:
                symbols[fields[2]] = int(fields[0], 16)
    require(set(symbols) == names, 'missing certificate table symbols')

    def offset(symbol):
        pos = symbols[symbol] - symbols['_text']
        require(0 <= pos <= len(raw) - 8, 'certificate symbol outside Image')
        return pos

    start = offset('system_certificate_list')
    size, = struct.unpack_from('<Q', raw, offset('system_certificate_list_size'))
    module_size, = struct.unpack_from('<Q', raw, offset('module_cert_size'))
    module = (out / 'certs/signing_key.x509').read_bytes()
    trusted = (out / 'certs/x509_certificate_list').read_bytes()
    require(module_size == len(module) > 0 and size == module_size + len(trusted),
            'certificate lengths differ from DER inputs')
    require(raw[start:start + size] == module + trusted, 'non-contiguous certificate list')
    # Mirror the outer sequence length expected by x509_load_certificate_list().
    cursor = start
    count = 0
    while cursor < start + size:
        require(cursor + 4 <= start + size and raw[cursor:cursor + 2] == b'\x30\x82',
                'unexpected data between DER certificates')
        length = 4 + int.from_bytes(raw[cursor + 2:cursor + 4], 'big')
        require(length > 4 and cursor + length <= start + size, 'invalid DER length')
        cursor += length
        count += 1
    print(f'PASS {count} embedded X.509 certificate(s), {size} bytes with no internal padding')


def image(out, config, release):
    boot = out / 'arch/arm64/boot'
    payload = (boot / 'Image.gz').read_bytes()
    raw = gzip.decompress(payload)
    require(raw == (boot / 'Image').read_bytes(), 'Image.gz mismatch')
    require(raw[56:60] == b'ARM\x64' and len(raw) > 4096, 'ARM64 Image header')
    require(b'Linux version ' + release.encode() + b' ' in raw, 'Kernel version mismatch')
    needle = b'IKCFG_ST\x1f\x8b'
    require(raw.count(needle) == 1, 'Missing or duplicate IKCONFIG')
    dec = zlib.decompressobj(31)
    embedded = dec.decompress(raw[raw.index(needle) + 8:])
    require(dec.eof and dec.unused_data.startswith(b'IKCFG_ED') and embedded == config,
            'Embedded config mismatch')
    require(b'icc-debugfs-client\0' not in raw, 'Writable interconnect test client enabled')
    if b'CONFIG_DEBUG_FS=y' in config.splitlines():
        require(b'interconnect_summary\0' in raw and b'interconnect_graph\0' in raw,
                'Missing interconnect status files')
    for token in (b'lenovo,j706f-edo-rm69380', b'goodix,gt7386', b'qcom,sm7150-tlmm',
                  b'qcom,sm7150-gcc', b'qcom,sm7150-qmp-ufs-phy', b'ti,bq27541',
                  b'qcom,sm7150-qmp-usb3-dp-phy', b'qcom,pm6150-usbin'):
        require(token in raw, f'Missing driver: {token!r}')
    print(f'PASS {release} Image {len(raw)} bytes, gzip {len(payload)} bytes')
    certificates(out, raw)
    tree = (out / BOARD).read_bytes()
    require((out / 'arch/arm64/kernel/j706f-native.dtb').read_bytes() == tree and
            raw.count(tree) == 1, 'ROW handoff tree differs from the standalone DTB')
    offset, span = struct.unpack_from('<QQ', raw, 8)
    require(offset == 0 and len(raw) <= span <= 78 * 1024 * 1024,
            'kernel exceeds ROW low RAM budget')
    require(b'TB-J706F: accepted ROW handoff' in raw, 'ROW translation not linked')
    print(f'PASS native handoff tree {len(tree)} bytes, kernel memory span {span} bytes')
    modules = (out / 'modules.order').read_text().splitlines()
    require(modules and len(modules) == len(set(modules)), 'Invalid module list')
    radio = {'hci_uart': b'qcom,wcn3990-bt', 'ath10k_snoc': b'qcom,wcn3990-wifi'}
    names = {Path(name).stem for name in modules}
    require({'rfkill', 'bluetooth', 'btqca', 'cfg80211', 'mac80211',
             'ath10k_core', *radio.keys()} <= names, 'Missing wireless modules')
    audio = {'snd-soc-j706f-ac108': b'lenovo,tb-j706f-ac108',
             'snd-soc-cs35l41-i2c': b'cirrus,cs35l41'}
    require({'apr', 'q6core', 'q6afe', 'q6afe-dai', 'q6afe-clocks', 'q6adm', 'q6routing',
             'q6asm', 'q6asm-dai', 'snd-soc-wm-adsp', 'cs_dsp', 'snd-soc-cs35l41',
             'snd-soc-cs35l41-lib', *audio.keys()} <= names, 'Missing audio modules')
    media = {
        'venus-core': [b'qcom,sm7150-venus'],
        'venus-dec': [b'venus-decoder'],
        'venus-enc': [b'venus-encoder'],
        'tb-j706f-csi': [b'lenovo,tb-j706f-csi-switch'],
        'tb-j706f-camera': [b'lenovo,tb-j706f-' + part for part in
                            (b'ofilm-ov13b10', b'kingcome-gc5035',
                             b'lce-s5k4h7', b'kingcome-s5k4h7ir')],
        'video-mux': [b'video-mux'],
        'i2c-qcom-cci': [b'qcom,msm8996-cci'],
    }
    require({'mux-core', 'qcom-camss', *media} <= names, 'Missing media modules')
    for entry in modules:
        obj = Path(entry).with_suffix('.ko')
        require(not obj.is_absolute() and '..' not in obj.parts, 'Unsafe module path')
        data = (out / obj).read_bytes()
        require(data.startswith(b'\x7fELF\x02\x01') and struct.unpack_from('<H',data,18)[0] == 183,
                f'Not ARM64 ELF: {obj}')
        require(b'vermagic=' + release.encode() + b' ' in data, f'Module mismatch: {obj}')
        for compatible in media.get(obj.stem, ()):
            require(b'alias=of:N*T*C' + compatible + b'\0' in data,
                    f'Missing media OF alias in {obj}')
        if obj.stem in audio:
            require(b'alias=of:N*T*C' + audio[obj.stem] + b'\0' in data,
                    f'Missing audio OF alias in {obj}')
        if obj.stem in radio:
            require(b'alias=of:N*T*C' + radio[obj.stem] + b'\0' in data,
                    f'Missing WCN3990 OF alias in {obj}')
    print(f'PASS {len(modules)} modules built from this source tree')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('out', type=Path)
    parser.add_argument('--config-only', action='store_true')
    parser.add_argument('--dtbs-only', action='store_true')
    args = parser.parse_args()
    output = args.out.resolve()
    release, _, _ = release_info(output, allow_legacy=not (args.config_only or args.dtbs_only))
    config = (output / '.config').read_bytes()
    configuration(config)
    if not args.config_only:
        subprocess.run([sys.executable, '-B', HERE/'tests/board.py', output/BOARD], check=True)
        if not args.dtbs_only:
            image(output, config, release)
