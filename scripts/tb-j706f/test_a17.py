# SPDX-License-Identifier: GPL-2.0-only
from pathlib import Path
import tempfile
import unittest
if __package__:
    from . import a17
else:
    import a17


class ProfileTest(unittest.TestCase):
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
        self.exercise('net', a17.NETWORK, a17.NET_SYMBOLS)

    def test_core(self):
        self.exercise('core', a17.NETWORK + a17.CORE, a17.NET_SYMBOLS + a17.CORE_SYMBOLS)

    def test_psi_default(self):
        data = ''.join(f'CONFIG_{k}=y\n' for k in a17.NETWORK + a17.CORE)
        with self.assertRaisesRegex(ValueError, 'PSI'):
            a17.verify(None, (data + 'CONFIG_PSI_DEFAULT_DISABLED=y\n').encode(), 'core', False)

    def test_gpu_data_symbol(self):
        data = ''.join(f'CONFIG_{k}=y\n' for k in a17.NETWORK + a17.CORE).encode()
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            (out / 'System.map').write_text('ff00 U __tracepoint_gpu_mem_total\n')
            with self.assertRaisesRegex(ValueError, 'tracepoint'):
                a17.verify(out, data, 'core', True)

    def test_fcm7_features(self):
        active = {f'CONFIG_{key}=y' for key in a17.NETWORK + a17.CORE + a17.FCM7}
        active.update(('CONFIG_KFENCE_SAMPLE_INTERVAL=100', 'CONFIG_KFENCE_NUM_OBJECTS=255'))
        data = '\n'.join(active).encode()
        a17.verify(None, data, 'fcm7', False)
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
                     for s in a17.NET_SYMBOLS + a17.CORE_SYMBOLS + a17.FCM7_SYMBOLS]
            lines.append('ff00 D __tracepoint_gpu_mem_total\n')
            lines.append('ff20 d sysctl_memfd_noexec.llvm.3456\n')
            table.write_text(''.join(lines))
            a17.verify(out, data, 'fcm7', True)
            for sym in a17.FCM7_SYMBOLS:
                table.write_text(''.join(lines).replace(f' {sym}.', f' {sym}_decoy.'))
                with self.subTest(sym=sym), self.assertRaises(ValueError):
                    a17.verify(out, data, 'fcm7', True)
