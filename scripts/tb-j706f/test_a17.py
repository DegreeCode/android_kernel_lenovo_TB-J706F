# SPDX-License-Identifier: GPL-2.0-only
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

if __package__:
    from . import a17, toolchain
else:
    import a17
    import toolchain


# Keep the compatibility floor independent of the verifier's feature lists.
NET = set("""
BPF_SYSCALL BPF_JIT BPF_JIT_ALWAYS_ON CGROUP_BPF NET_CLS_BPF NET_ACT_BPF
NET_CLS_MATCHALL NET_ACT_POLICE NET_SCH_TBF XFRM_MIGRATE NETFILTER_XT_MATCH_BPF
""".split())
NET_SYMBOLS = set("""
cls_mall_init bpf_init_module police_init_module tbf_module_init
__cgroup_bpf_query __cgroup_bpf_run_filter_sock_addr
__cgroup_bpf_run_filter_getsockopt __cgroup_bpf_run_filter_setsockopt
btf_new_fd btf_get_fd_by_id btf_get_info_by_fd bpf_prog_test_run_skb
bpf_ringbuf_reserve bpf_ringbuf_submit bpf_ringbuf_discard bpf_ringbuf_output
bpf_ringbuf_query bpf_sk_storage_clone bpf_sk_storage_free
""".split())

CORE = set("""
CGROUPS CGROUP_FREEZER MEMCG BLK_CGROUP CGROUP_SCHED PSI
DMA_SHARED_BUFFER CMA DMA_CMA ION DMABUF_HEAPS DMABUF_HEAPS_SYSTEM DMABUF_HEAPS_CMA
SECURITY_SELINUX ANDROID_BINDER_IPC ANDROID_BINDERFS
F2FS_FS F2FS_FS_ENCRYPTION FS_ENCRYPTION_INLINE_CRYPT BLK_INLINE_ENCRYPTION
F2FS_FS_COMPRESSION F2FS_FS_LZO F2FS_FS_LZ4 F2FS_FS_ZSTD UNICODE
FS_VERITY FS_VERITY_BUILTIN_SIGNATURES INCREMENTAL_FS
EROFS_FS EROFS_FS_XATTR EROFS_FS_POSIX_ACL EROFS_FS_SECURITY EROFS_FS_ZIP
EROFS_FS_ZIP_ZSTD ZSTD_COMPRESS ZSTD_DECOMPRESS
EROFS_FS_PCPU_KTHREAD EROFS_FS_PCPU_KTHREAD_HIPRI LIBCRC32C LZ4_DECOMPRESS
CRYPTO_LZ4 CRYPTO_ZSTD CRYPTO_CHACHA20POLY1305 RD_LZ4
HIDRAW HID_PLAYSTATION PLAYSTATION_FF HID_SONY SONY_FF TB_J706F_GPU_MEM TRACE_GPU_MEM
""".split())
CORE_SYMBOLS = set("""
cgroup_freeze cgroup_enter_frozen cgroup_leave_frozen cgroup_update_frozen
dma_heap_add dma_heap_init system_heap_create cma_heap_create
erofs_module_init policydb_read kgsl_trace_gpu_mem_global memory_reclaim_write
""".split())

FCM7 = set("""
CC_IS_CLANG AS_IS_LLVM LD_IS_LLD CFI_CLANG CFI CFI_CLANG_SHADOW LTO_CLANG
THINLTO SHADOW_CALL_STACK HAVE_MOVE_PMD HAVE_MOVE_PUD KFENCE USERFAULTFD
MEMCG_SWAP ARM64_4K_PAGES STRICT_MODULE_RWX MODULE_SIG MODULE_SIG_ALL VMAP_STACK USERFAULTFD_MOVE
MODULE_SIG_FORCE MODULE_SIG_SHA512 MODVERSIONS MODULE_UNLOAD IKCONFIG
REFCOUNT_FULL SECURITY_DMESG_RESTRICT SECURITY_PERF_EVENTS_RESTRICT
PSTORE PSTORE_RAM PSTORE_CONSOLE TB_J706F_RAMOOPS FUSE_FS FUSE_PASSTHROUGH WIREGUARD
""".split())
FCM7_SYMBOLS = set("""
__cfi_check __cfi_slowpath __kfence_alloc kfence_init kfence_handle_page_fault
SyS_close_range SyS_pidfd_getfd SyS_openat2 SyS_epoll_pwait2
""".split())


class ProfileTest(unittest.TestCase):
    def test_stage_baselines(self):
        self.assertEqual(set(a17.NETWORK), NET)
        self.assertEqual(set(a17.NET_SYMBOLS), NET_SYMBOLS)
        self.assertEqual(set(a17.CORE), CORE)
        self.assertEqual(set(a17.CORE_SYMBOLS), CORE_SYMBOLS)
        self.assertEqual(set(a17.FCM7), FCM7)
        self.assertEqual(set(a17.FCM7_SYMBOLS), FCM7_SYMBOLS)

    def test_no_implicit_promotion(self):
        a17.verify(None, b'', 'row', True)
        with self.assertRaises(ValueError):
            a17.verify(None, b'', 'unknown', False)

    def exercise(self, stage, keys, symbols):
        config = [f'CONFIG_{k}=y'.encode() for k in keys]
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            table = out / 'System.map'
            lines = [f'ff00 t {s}\n' for s in symbols]
            extra = 'ff00 D __tracepoint_gpu_mem_total\n' if stage == 'core' else ''
            table.write_text(''.join(lines) + extra)
            data = b'\n'.join(config)
            a17.verify(out, data, stage, True)
            for entry in config:
                with self.assertRaises(ValueError):
                    a17.verify(out, data.replace(entry, entry[:-1] + b'm'), stage, False)
            for line in lines:
                table.write_text(''.join(lines).replace(line, line.replace(' t ', ' U ')) + extra)
                with self.assertRaises(ValueError):
                    a17.verify(out, data, stage, True)

    def test_net(self):
        self.exercise('net', NET, NET_SYMBOLS)

    def test_core(self):
        self.exercise('core', NET | CORE, NET_SYMBOLS | CORE_SYMBOLS)

    def test_psi_default(self):
        data = ''.join(f'CONFIG_{k}=y\n' for k in NET | CORE)
        with self.assertRaisesRegex(ValueError, 'PSI'):
            a17.verify(None, (data + 'CONFIG_PSI_DEFAULT_DISABLED=y\n').encode(), 'core', False)

    def test_gpu_data_symbol(self):
        data = ''.join(f'CONFIG_{k}=y\n' for k in NET | CORE).encode()
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            (out / 'System.map').write_text('ff00 U __tracepoint_gpu_mem_total\n')
            with self.assertRaisesRegex(ValueError, 'tracepoint'):
                a17.verify(out, data, 'core', True)

    def test_fcm7_features(self):
        active = {f'CONFIG_{key}=y' for key in NET | CORE | FCM7}
        active.update(('CONFIG_KFENCE_SAMPLE_INTERVAL=100', 'CONFIG_KFENCE_NUM_OBJECTS=255',
                       'CONFIG_CC_OPTIMIZE_FOR_SIZE=y', '# CONFIG_BPF_UNPRIV_DEFAULT_OFF is not set'))
        data = '\n'.join(active).encode()
        a17.verify(None, data, 'fcm7', False)
        modular = data.replace(b'CC_OPTIMIZE_FOR_SIZE', b'CC_OPTIMIZE_FOR_PERFORMANCE')
        modular += b'\nCONFIG_QCA_CLD_WLAN=m'
        a17.verify(None, modular, 'fcm7', False)
        audit = b'\nCONFIG_TB_J706F_RAM_AUDIT=y'
        builtin = data + b'\nCONFIG_QCA_CLD_WLAN=y'
        default = b'# CONFIG_BPF_UNPRIV_DEFAULT_OFF is not set'
        for profile in (builtin, modular, builtin + audit, modular + audit):
            a17.verify(None, profile, 'fcm7', False)
            with self.assertRaisesRegex(ValueError, 'TB_J706F_RAMOOPS'):
                a17.verify(None, profile.replace(b'CONFIG_TB_J706F_RAMOOPS=y', b''), 'fcm7', False)
            for value in (b'', b'CONFIG_BPF_UNPRIV_DEFAULT_OFF=y'):
                with self.assertRaisesRegex(ValueError, 'BPF_UNPRIV_DEFAULT_OFF'):
                    a17.verify(None, profile.replace(default, value), 'fcm7', False)
        for bad in (data + b'\nCONFIG_QCA_CLD_WLAN=m', modular + b'\nCONFIG_CC_OPTIMIZE_FOR_SIZE=y'):
            with self.assertRaisesRegex(ValueError, 'CC_OPTIMIZE'):
                a17.verify(None, bad, 'fcm7', False)
        diagnostic = data + b'\nCONFIG_CFI_PERMISSIVE=y'
        a17.verify(None, diagnostic, 'fcm7', False, cfi_permissive=True)
        for bad in (data, data + b'\nCONFIG_CFI_PERMISSIVE=m',
                    diagnostic + b'\nCONFIG_ANDROID_LOW_MEMORY_KILLER=y'):
            with self.assertRaises(ValueError):
                a17.verify(None, bad, 'fcm7', False, cfi_permissive=True)
        for stage in ('row', 'net', 'core'):
            with self.assertRaisesRegex(ValueError, 'CFI_PERMISSIVE'):
                a17.verify(None, diagnostic, stage, False)
            with self.assertRaisesRegex(ValueError, 'fcm7'):
                a17.verify(None, diagnostic, stage, False, cfi_permissive=True)
        for item in sorted(active):
            with self.subTest(item=item), self.assertRaises(ValueError):
                a17.verify(None, '\n'.join(active - {item}).encode(), 'fcm7', False)
        for key in ('CFI_PERMISSIVE', 'ANDROID_LOW_MEMORY_KILLER'):
            for mode in ('y', 'm'):
                with self.subTest(key=key, mode=mode), self.assertRaises(ValueError):
                    a17.verify(None, data + f'\nCONFIG_{key}={mode}'.encode(), 'fcm7', False)
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            table = out / 'System.map'
            lines = [f'ff00 t {s}.cfi.llvm.1234\n'
                     for s in NET_SYMBOLS | CORE_SYMBOLS | FCM7_SYMBOLS]
            lines.append('ff00 D __tracepoint_gpu_mem_total\n')
            lines.append('ff20 d sysctl_memfd_noexec.llvm.3456\n')
            table.write_text(''.join(lines))
            a17.verify(out, data, 'fcm7', True)
            for sym in FCM7_SYMBOLS:
                table.write_text(''.join(lines).replace(f' {sym}.', f' {sym}_decoy.'))
                with self.subTest(sym=sym), self.assertRaises(ValueError):
                    a17.verify(out, data, 'fcm7', True)
            table.write_text(''.join(lines).replace(' SyS_', ' sys_'))
            a17.verify(out, data, 'fcm7', True)
            for wrong in ('U sysctl_memfd_noexec', 't sysctl_memfd_noexec', 'D sysctl_memfd_noexec2'):
                table.write_text(''.join(lines).replace('d sysctl_memfd_noexec', wrong))
                with self.assertRaisesRegex(ValueError, 'sysctl_memfd_noexec'):
                    a17.verify(out, data, 'fcm7', True)


class BuildTest(unittest.TestCase):
    kit = Path(__file__).resolve().parent

    def test_zui12_separate_build(self):
        log = self.build('dtbs', A17_STAGE='fcm7', DT_PROFILE='zui12', WLAN_MODE='m')
        self.assertIn('--dt-profile zui12', log)
        self.assertIn('LOCALVERSION=.revanta.2026.12.18-zui12', log)
        out = self.work / 'out-wlan-module-zui12'
        self.assertIn('CONFIG_TB_J706F_ZUI12=y', (out / '.config').read_text().splitlines())
        self.assertFalse((self.work / 'out-wlan-module').exists())

    def test_reject_mixed_dt_profile(self):
        for env in ({'DT_PROFILE': 'zui12'}, {'DT_PROFILE': 'zui'},
                    {'DT_PROFILE': 'zui12', 'stock': True}):
            with self.assertRaises(subprocess.CalledProcessError):
                self.build('dtbs', **env)

    def test_toolchain_profiles(self):
        for profile, revisions in [('a17', {'clang-r416183b'}), ('row', {'clang-r377782d'}),
                                   ('all', {'clang-r416183b', 'clang-r377782d'})]:
            with tempfile.TemporaryDirectory() as tmp, patch.object(toolchain, 'extract') as fetch:
                fetch.side_effect = lambda cache, name, url, dest, expected: dest.mkdir()
                toolchain.prepare(Path(tmp), profile)
                self.assertEqual({call.args[1] for call in fetch.call_args_list},
                                 revisions | {'aarch64-linux-android-4.9', 'arm-linux-androideabi-4.9'})

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.env = dict(PATH=f'{self.work}:/usr/bin:/bin', RUN_LOG=f'{self.work}/log',
                        REVANTA_YEAR='2026', REVANTA_MONTH='12', REVANTA_BUILD='18')
        # Record commands and copy raw defconfigs. Only scripts/config and
        # merge_config.sh run for real. Never invoke Kbuild or download tools.
        for revision in ('clang-r416183b', 'clang-r377782d'):
            directory = self.work / 'tools' / revision / 'bin'
            directory.mkdir(parents=True)
            (directory / 'clang.real').symlink_to('/bin/false')
        for name in ('aarch64-linux-android-ld', 'aarch64-linux-android-as',
                     'aarch64-linux-android-elfedit', 'flex', 'bison', 'bc', 'm4', 'dtc', 'cpio',
                     'xz', 'gzip', 'perl', 'gcc', 'ld.lld', 'llvm-ar', 'llvm-nm'):
            (self.work / name).symlink_to('/bin/false')
        for name in ('make', 'python3'):
            path = self.work / name
            path.write_text("""#!/bin/sh
set -eu
echo "$(command -v clang.real) $*" >>"$RUN_LOG"
case "$*" in
    *vendor/*_defconfig)
        out=$3
        for last do :; done
        cp "$CONFIGS/$last" "$out/.config" ;;
esac
""")
            path.chmod(0o755)
        self.env['CONFIGS'] = str(self.kit.parents[1] / 'arch/arm64/configs')

    def build(self, *args, stock=False, **env):
        cmd = [self.kit / 'build.sh', *([] if stock else ['--a17']), self.work, *args]
        log = self.work / 'log'
        log.write_text('')
        subprocess.run(cmd, env=self.env | env, capture_output=True, text=True, check=True)
        return log.read_text()

    def test_lockdep_isolation(self):
        cfg = dict(A17_STAGE='fcm7', BOOT_AUDIT='y', LOCKDEP_TEST='y')
        for override in ({'WLAN_MODE': 'm'}, {'AUDIO_MODE': 'n'},
                         {'A17_STAGE': 'core'}, {'BOOT_AUDIT': 'n'},
                         {'DT_PROFILE': 'zui12'}, {'CFI_PERMISSIVE': 'y'},
                         {'AUDIO_DIAG': 'y'}, {'LOCKDEP_TEST': 'yes'}):
            with self.assertRaises(subprocess.CalledProcessError) as rejected:
                self.build('verify', **(cfg | override))
            self.assertEqual(rejected.exception.returncode, 2)

        # Emulate Kconfig's hidden selections for the verify-only path.
        output = self.work / 'out-lockdep'
        output.mkdir()
        config = output / '.config'
        entries = ['CONFIG_' + name + '=y' for name in (
            'TB_J706F_RAM_AUDIT', 'LOCKDEP', 'PROVE_LOCKING', 'TRACE_IRQFLAGS',
            'DEBUG_ATOMIC_SLEEP', 'DEBUG_LOCK_ALLOC')]
        config.write_text('\n'.join(entries) + '\n')
        self.assertIn('out-lockdep', self.build('verify', **cfg))
        for entry in entries:
            config.write_text('\n'.join(e for e in entries if e != entry) + '\n')
            with self.assertRaises(subprocess.CalledProcessError):
                self.build('verify', **cfg)

    def test_fcm7_fragments_and_rollback(self):
        log = self.build(A17_STAGE='fcm7', BOOT_AUDIT='y', CFI_PERMISSIVE='y', RELEASE_SEP='-')
        self.assertIn(f'CC={self.work}/tools/clang-r416183b/bin/clang.real', log)
        self.assertIn('LOCALVERSION=-revanta.2026.12.18', log)
        self.assertIn('--cfi-permissive', log)
        self.assertIn('out-wlan-builtin/modinst INSTALL_MOD_STRIP=1 modules_install', log)
        config = self.work / 'out-wlan-builtin/.config'
        values = config.read_text().splitlines()
        self.assertIn('# CONFIG_BPF_UNPRIV_DEFAULT_OFF is not set', values)
        for name in ('builtin', 'audit', 'cfi-permissive'):
            fragment = Path(self.env['CONFIGS']) / f'vendor/pearl/{name}.fragment'
            for entry in fragment.read_text().splitlines():
                self.assertEqual(values.count(entry), 1, entry)
        log = self.build(A17_STAGE='fcm7', AMP_MODE='n')
        self.assertIn('# CONFIG_BPF_UNPRIV_DEFAULT_OFF is not set', config.read_text().splitlines())
        self.assertNotIn('--cfi-permissive', log)
        self.assertIn('LOCALVERSION=.revanta.2026.12.18', log)
        for key in ('TB_J706F_RAM_AUDIT', 'CFI_PERMISSIVE', 'SND_SOC_CS35L41'):
            self.assertNotIn(f'CONFIG_{key}=y', config.read_text())
        self.build('dtbs', A17_STAGE='fcm7', WLAN_MODE='m')
        values = (self.work / 'out-wlan-module/.config').read_text().splitlines()
        base = Path(self.env['CONFIGS']) / 'vendor/pearl_a17_wifi-perf_defconfig'
        self.assertEqual(values, base.read_text().splitlines())
        self.assertIn('CONFIG_TB_J706F_RAMOOPS=y', values)
        self.assertNotIn('CONFIG_TB_J706F_RAM_AUDIT=y', values)
        for key in ('QCA_CLD_WLAN', 'TB_J706F_AUDIO', 'SND_SOC_CS35L41'):
            self.assertIn(f'CONFIG_{key}=m', values)
        self.assertIn('# CONFIG_BPF_UNPRIV_DEFAULT_OFF is not set', values)
        for key in ('CC_OPTIMIZE_FOR_PERFORMANCE', 'USERFAULTFD_MOVE', 'CFI_CLANG',
                    'SHADOW_CALL_STACK', 'KFENCE', 'USERFAULTFD', 'MODULE_SIG_ALL'):
            self.assertIn(f'CONFIG_{key}=y', values)
        self.assertIn('# CONFIG_ANDROID_LOW_MEMORY_KILLER is not set', values)
        self.build('dtbs', A17_STAGE='fcm7', WLAN_MODE='m', BOOT_AUDIT='y')
        values = (self.work / 'out-wlan-module/.config').read_text().splitlines()
        self.assertIn('# CONFIG_BPF_UNPRIV_DEFAULT_OFF is not set', values)
        self.assertIn('CONFIG_TB_J706F_RAMOOPS=y', values)
        self.assertIn('CONFIG_TB_J706F_RAM_AUDIT=y', values)

    def test_legacy_stages_and_compiler_overrides(self):
        for stage in ('core', 'net', 'row'):
            log = self.build('dtbs', A17_STAGE=stage, WLAN_MODE='n')
            self.assertIn('clang-r416183b/bin/clang.real', log)
            self.assertIn('vendor/pearl_row_wifi-perf_defconfig', log)
            self.assertNotIn('modules_install', log)
            values = (self.work / 'out-row/.config').read_text().splitlines()
            self.assertEqual('CONFIG_NET_ACT_BPF=y' in values, stage != 'row')
            self.assertEqual('CONFIG_EROFS_FS=y' in values, stage == 'core')
            self.assertIn('CONFIG_ANDROID_LOW_MEMORY_KILLER=y', values)
        old = 'clang-r377782d'
        for log in (self.build('dtbs', stock=True), self.build('dtbs', CLANG_TOOLCHAIN=old),
                    self.build('dtbs', CLANG_DIR=str(self.work / 'tools' / old))):
            self.assertIn(old + '/bin/clang.real', log)

    def test_flag_validation(self):
        for env in ({'RELEASE_SEP': '_'}, {'CFI_PERMISSIVE': 'yes'}, {'CFI_PERMISSIVE': 'y'}):
            with self.assertRaises(subprocess.CalledProcessError) as rejected:
                self.build('verify', **env)
            self.assertEqual(rejected.exception.returncode, 2)
