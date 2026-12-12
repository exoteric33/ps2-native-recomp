#!/usr/bin/env python3
"""Exercise setup's dependency installation without downloading packages or modifying the host."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class SetupTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='ps2-setup-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.bin = self.root / 'bin'
        self.bin.mkdir()
        (self.root / 'scripts').mkdir()
        shutil.copy(ROOT / 'scripts/setup.sh', self.root / 'scripts/setup.sh')
        (self.root / 'scripts/cxx.sh').write_text('cxx_flags=()\n')
        self.script(self.root / 'scripts/fetch_wgpu.sh',
                    'echo fetch-wgpu >> "$LOG"\nmkdir -p "$ROOT/third_party/wgpu-native/lib"\n'
                    'touch "$ROOT/third_party/wgpu-native/lib/libwgpu_native.a"\n')
        for name in ('sdl2', 'dxc'):
            self.script(self.root / ('scripts/fetch_' + name + '.sh'), 'echo fetch-' + name + ' >> "$LOG"\n')
        for name in ('dirname', 'mkdir', 'touch'):
            (self.bin / name).symlink_to(shutil.which(name))
        for name in ('git', 'curl', 'python3', 'cmake', 'ninja', 'unzip', 'sdl2-config'):
            self.command(name, 'echo "' + name + ' $*" >> "$LOG"\n')
        self.command('uname', 'echo "${TEST_OS:-Linux}"\n')
        self.command('id', 'echo 0\n')
        self.env = dict(os.environ, PATH=str(self.bin), LOG=str(self.root / 'log'), ROOT=str(self.root))
        self.env.pop('EMSDK', None)
        self.env.pop('CXX', None)

    def script(self, path, body):
        path.write_text('#!/bin/bash\nset -e\n' + body)
        path.chmod(0o755)

    def command(self, name, body):
        self.script(self.bin / name, body)

    def run_setup(self, *args, **env):
        return subprocess.run(['/bin/bash', str(self.root / 'scripts/setup.sh'), *args],
                              env=dict(self.env, **env), text=True, capture_output=True)

    def log(self):
        return (self.root / 'log').read_text() if (self.root / 'log').exists() else ''

    def test_apt_installs_missing_packages_and_rerun_is_idempotent(self):
        (self.bin / 'ninja').unlink()
        (self.bin / 'sdl2-config').unlink()
        self.command('apt-get', '''echo "apt-get $*" >> "$LOG"
if [ "$1" = install ]; then
  printf '#!/bin/bash\\necho "ninja $*" >> "$LOG"\\n' > "$ROOT/bin/ninja"
  chmod +x "$ROOT/bin/ninja"
  cp "$ROOT/bin/ninja" "$ROOT/bin/sdl2-config"
fi
''')
        for name in ('chmod', 'cp'):
            (self.bin / name).symlink_to(shutil.which(name))
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('apt-get install -y ninja-build libsdl2-dev', self.log())
        self.assertIn('fetch-wgpu', self.log())
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.log().count('apt-get update'), 1)
        self.assertEqual(self.log().count('fetch-wgpu'), 1)
        self.assertNotIn('git clone', self.log())

    def test_package_failure_stops_setup(self):
        (self.bin / 'sdl2-config').unlink()
        self.command('apt-get', 'echo "apt-get $*" >> "$LOG"\nexit 1\n')
        result = self.run_setup('--native-only')
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn('fetch-wgpu', self.log())

    def test_missing_working_compiler_installs_clang_and_libcxx(self):
        (self.root / 'scripts/cxx.sh').write_text('[ -f "$ROOT/compiler-ready" ] || exit 1\ncxx_flags=()\n')
        self.command('apt-get', '''echo "apt-get $*" >> "$LOG"
if [ "$1" = install ]; then touch "$ROOT/compiler-ready"; fi
''')
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('apt-get install -y clang libc++-dev libc++abi-dev', self.log())

    def test_unknown_package_manager_reports_missing_requirements(self):
        (self.bin / 'sdl2-config').unlink()
        result = self.run_setup('--native-only')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('sdl2', result.stderr)

    def test_macos_uses_homebrew(self):
        (self.bin / 'sdl2-config').unlink()
        self.command('brew', '''if [ "$1" = --prefix ]; then echo "$ROOT/llvm"; else echo "brew $*" >> "$LOG"; fi
''')
        result = self.run_setup('--native-only', TEST_OS='Darwin')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('brew install sdl2', self.log())

    def test_linux_package_names(self):
        for manager, package in (('pacman', 'sdl2'), ('dnf', 'SDL2-devel')):
            with self.subTest(manager=manager):
                (self.bin / 'sdl2-config').unlink()
                self.command(manager, 'echo "' + manager + ' $*" >> "$LOG"\n')
                result = self.run_setup('--native-only')
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(package, self.log())
                (self.bin / manager).unlink()
                self.command('sdl2-config', 'exit 0\n')

    def test_windows_fetches_portable_toolchain_when_missing(self):
        (self.bin / 'ninja').unlink()
        self.command('cygpath', 'echo "$2"\n')
        self.command('powershell.exe', '''echo "powershell $*" >> "$LOG"
printf '#!/bin/bash\\nexit 0\\n' > "$ROOT/bin/ninja"
chmod +x "$ROOT/bin/ninja"
''')
        (self.bin / 'chmod').symlink_to(shutil.which('chmod'))
        self.command('python', 'exit 0\n')
        result = self.run_setup('--native-only', TEST_OS='MINGW64_NT')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('scripts/portable.ps1', self.log())
        self.assertIn('fetch-sdl2', self.log())
        self.assertIn('fetch-dxc', self.log())


if __name__ == '__main__':
    unittest.main()
