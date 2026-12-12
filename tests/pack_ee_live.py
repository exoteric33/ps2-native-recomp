#!/usr/bin/env python3
"""Check which Linux EE cache entries can be carried into a Windows pack."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from tools.ps2_disc_toolkit import bundler


class CrossCompileCacheTest(unittest.TestCase):
    def test_only_current_sources_and_complete_cache_markers_are_carried_over(self):
        for complete in (True, False):
            with self.subTest(complete=complete), tempfile.TemporaryDirectory() as directory:
                work = Path(directory)
                elf = work / 'boot.elf'
                elf.write_bytes(b'boot ELF bytes')
                linux_cache = work / 'linux'
                windows_cache = work / 'windows'
                linux_stamp = bundler.compute_ee_live_stamp(ROOT, elf, 'linux', sizeof_cpu=1456, fma=True)
                windows_stamp = bundler.compute_ee_live_stamp(ROOT, elf, sizeof_cpu=1456)
                stale_stamp = linux_stamp ^ (1 << 60)
                linux_prefix = f'{linux_stamp >> 32:08x}'
                windows_prefix = f'{windows_stamp >> 32:08x}'
                stale_prefix = f'{stale_stamp >> 32:08x}'
                for name, stamp in [('valid', linux_stamp), ('stale', stale_stamp), ('wrong-tail', linux_stamp ^ 1)]:
                    source = linux_cache / f'work-{name}' / 'src'
                    source.mkdir(parents=True)
                    (source / 'table.cpp').write_text(
                        f'uint64_t ps2_ee_live_stamp() {{ return 0x{stamp:016X}ull; }}\n', encoding='utf-8',
                    )
                    if name != 'wrong-tail':
                        (linux_cache / f'{stamp >> 32:08x}-{name}.so').touch()
                (linux_cache / f'{linux_prefix}-whole-current.mark').touch()
                (linux_cache / f'{stale_prefix}-whole-old.mark').touch()
                (linux_cache / 'include').mkdir()
                if not complete:
                    (linux_cache / f'{linux_prefix}-missing-source.so').touch()

                def compile_or_link(command, *, check):
                    output = Path(command[command.index('-o') + 1])
                    if '-c' in command:
                        table = Path(command[command.index('-c') + 1])
                        self.assertIn(f'0x{windows_stamp:016X}ull', table.read_text(encoding='utf-8'))
                        self.assertIn(f'-I{ROOT / "runtime" / "include"}', command)
                    output.touch()
                    return subprocess.CompletedProcess(command, 0)

                with (patch.object(bundler, '_windows_cross_cxx', return_value=sys.executable),
                      patch.object(bundler, '_ee_live_cpu_size', return_value=1456),
                      patch.object(bundler.subprocess, 'run', side_effect=compile_or_link) as compiler):
                    self.assertEqual(bundler.cross_compile_ee_live_for_windows(ROOT, elf, linux_cache, windows_cache), 1)
                    self.assertEqual(compiler.call_count, 2)

                expected = {f'{windows_prefix}-valid.dll'}
                if complete:
                    expected.add(f'{windows_prefix}-whole-current.mark')
                self.assertEqual({output.name for output in windows_cache.iterdir()}, expected)


if __name__ == '__main__':
    unittest.main()
