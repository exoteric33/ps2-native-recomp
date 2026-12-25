#!/usr/bin/env python3
"""Exercise setup's dependency installation without downloading packages or modifying the host."""
import os
import shlex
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
        shutil.copy(ROOT / 'scripts/configure.sh', self.root / 'scripts/configure.sh')
        (self.root / 'scripts/cxx.sh').write_text('cxx_flags=()\ncxx_bin=clang++\n')
        self.script(self.root / 'scripts/fetch_wgpu.sh',
                    'echo fetch-wgpu >> "$LOG"\nmkdir -p "$ROOT/third_party/wgpu-native/lib"\n'
                    'touch "$ROOT/third_party/wgpu-native/lib/libwgpu_native.a"\n')
        for name in ('sdl2', 'dxc'):
            self.script(self.root / ('scripts/fetch_' + name + '.sh'), 'echo fetch-' + name + ' >> "$LOG"\n')
        for name in ('dirname', 'mkdir', 'touch', 'mktemp', 'rm'):
            (self.bin / name).symlink_to(shutil.which(name))
        for name in ('git', 'curl', 'python3', 'cmake', 'ninja', 'unzip', 'sdl2-config'):
            self.command(name, 'echo "' + name + ' $*" >> "$LOG"\n')
        self.command('clang++', 'exit 0\n')
        self.command('sdl2-config', 'echo -lSDL2\n')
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

    def run_setup(self, *args, install=True, **env):
        # the tests below exercise the installer, which runs only when asked for with --install-deps
        if install:
            args = args + ('--install-deps',)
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
  printf '#!/bin/bash\\necho -lSDL2\\n' > "$ROOT/bin/sdl2-config"
  chmod +x "$ROOT/bin/sdl2-config"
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

    def test_nothing_is_installed_without_install_deps(self):
        (self.bin / 'ninja').unlink()
        (self.bin / 'sdl2-config').unlink()
        self.command('apt-get', 'echo "apt-get $*" >> "$LOG"\n')
        self.command('sudo', 'echo "sudo $*" >> "$LOG"\n')
        result = self.run_setup('--native-only', install=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Missing build requirements: ninja sdl2', result.stderr)
        self.assertIn('--install-deps', result.stderr)
        self.assertNotIn('apt-get', self.log())
        self.assertNotIn('sudo', self.log())
        self.assertNotIn('fetch-wgpu', self.log())

    def test_package_failure_stops_setup(self):
        (self.bin / 'sdl2-config').unlink()
        self.command('apt-get', 'echo "apt-get $*" >> "$LOG"\nexit 1\n')
        result = self.run_setup('--native-only')
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn('fetch-wgpu', self.log())

    def test_missing_working_compiler_installs_clang_and_libcxx(self):
        (self.root / 'scripts/cxx.sh').write_text('[ -f "$ROOT/compiler-ready" ] || exit 1\ncxx_flags=()\ncxx_bin=clang++\n')
        self.command('apt-get', '''echo "apt-get $*" >> "$LOG"
if [ "$1" = install ]; then touch "$ROOT/compiler-ready"; fi
''')
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('apt-get install -y clang libc++-dev libc++abi-dev', self.log())

    def test_apt_chooses_matching_recent_compiler_packages(self):
        (self.root / 'scripts/cxx.sh').write_text('[ -f "$ROOT/compiler-ready" ] || exit 1\ncxx_flags=()\ncxx_bin=clang++\n')
        self.command('apt-cache', '''case "$2" in
  clang-19|libc++-19-dev|libc++abi-19-dev) exit 0 ;;
  *) exit 1 ;;
esac
''')
        self.command('apt-get', '''echo "apt-get $*" >> "$LOG"
if [ "$1" = install ]; then touch "$ROOT/compiler-ready"; fi
''')
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('apt-get install -y clang-19 libc++-19-dev libc++abi-19-dev', self.log())

    def test_setup_stops_if_installed_compiler_is_still_unusable(self):
        (self.root / 'scripts/cxx.sh').write_text('echo "compiler still unusable" >&2\nexit 1\n')
        self.command('apt-get', 'echo "apt-get $*" >> "$LOG"\n')
        result = self.run_setup('--native-only')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('compiler still unusable', result.stderr)
        self.assertNotIn('fetch-wgpu', self.log())

    def test_missing_compiler_is_reported_when_sudo_is_unavailable(self):
        (self.root / 'scripts/cxx.sh').write_text('echo "linker failed" >&2\nexit 1\n')
        self.command('apt-get', 'exit 0\n')
        self.command('id', 'echo 1000\n')
        result = self.run_setup('--native-only')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('clang (sudo is not available)', result.stderr)
        self.assertIn('linker failed', result.stderr)

    def test_setup_forces_fresh_compiler_probe(self):
        (self.root / 'scripts/cxx.sh').write_text('''[ "${cxx_reprobe:-0}" = 1 ] || exit 1
cxx_flags=()
cxx_bin=clang++
''')
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_setup_rechecks_a_cached_compiler_after_library_disappears(self):
        shutil.copy(ROOT / 'scripts/cxx.sh', self.root / 'scripts/cxx.sh')
        for name in ('cat', 'grep', 'sort', 'uniq', 'stat', 'basename'):
            (self.bin / name).symlink_to(shutil.which(name))
        self.command('clang++', '[ -f "$ROOT/compiler-ready" ]\n')
        (self.root / 'compiler-ready').touch()
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)
        (self.root / 'compiler-ready').unlink()
        self.command('apt-get', '''echo "apt-get $*" >> "$LOG"
if [ "$1" = install ]; then touch "$ROOT/compiler-ready"; fi
''')
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('apt-get install -y clang libc++-dev libc++abi-dev', self.log())

    def test_compiler_discovery_finds_installed_platform_toolchains(self):
        shutil.copy(ROOT / 'scripts/cxx.sh', self.root / 'scripts/cxx.sh')
        (self.bin / 'clang++').unlink()
        for name in ('cat', 'grep', 'sort', 'uniq', 'stat', 'basename'):
            (self.bin / name).symlink_to(shutil.which(name))
        self.command('brew', 'echo "$ROOT/llvm"\n')
        for os_name, relative in (
                ('Darwin', 'llvm/bin/clang++'),
                ('MINGW64_NT', 'tools/portable/llvm-mingw/bin/clang++.exe')):
            with self.subTest(os=os_name):
                compiler = self.root / relative
                compiler.parent.mkdir(parents=True, exist_ok=True)
                self.script(compiler, 'exit 0\n')
                result = subprocess.run(['/bin/bash', '-c',
                                         'cxx_tools=1; cxx_reprobe=1; . "$ROOT/scripts/cxx.sh"; printf "%s" "$cxx_bin"'],
                                        env=dict(self.env, TEST_OS=os_name), text=True, capture_output=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, str(compiler))

    def test_compiler_probe_reports_the_actual_errors(self):
        shutil.copy(ROOT / 'scripts/cxx.sh', self.root / 'scripts/cxx.sh')
        (self.bin / 'clang++').unlink()
        for name in ('cat', 'grep', 'sort', 'uniq', 'stat', 'basename'):
            (self.bin / name).symlink_to(shutil.which(name))
        self.command('clang++-18', '''case "$*" in
  *-stdlib=libc++*) echo "linker: cannot find -lc++abi" ;;
  *) echo "fatal error: format not found" ;;
esac
exit 1
''')
        result = subprocess.run(['/bin/bash', '-c', 'cxx_tools=1; . "$ROOT/scripts/cxx.sh"'],
                                env=self.env, text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('clang++-18 -std=c++20 <default standard library>:', result.stderr)
        self.assertIn('fatal error: format not found', result.stderr)
        self.assertIn('clang++-18 -std=c++20 -stdlib=libc++:', result.stderr)
        self.assertIn('linker: cannot find -lc++abi', result.stderr)

    def test_compiler_probe_explains_silent_failure(self):
        shutil.copy(ROOT / 'scripts/cxx.sh', self.root / 'scripts/cxx.sh')
        (self.bin / 'clang++').unlink()
        for name in ('cat', 'grep', 'sort', 'uniq', 'stat', 'basename'):
            (self.bin / name).symlink_to(shutil.which(name))
        self.command('clang++-18', 'exit 1\n')
        result = subprocess.run(['/bin/bash', '-c', 'cxx_tools=1; . "$ROOT/scripts/cxx.sh"'],
                                env=self.env, text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('clang++-18 -std=c++20 <default standard library>:', result.stderr)
        self.assertIn('compiler exited with status 1 without diagnostics', result.stderr)

    def test_compiler_probe_hides_errors_when_fallback_succeeds(self):
        shutil.copy(ROOT / 'scripts/cxx.sh', self.root / 'scripts/cxx.sh')
        (self.bin / 'clang++').unlink()
        for name in ('cat', 'grep', 'sort', 'uniq', 'stat', 'basename'):
            (self.bin / name).symlink_to(shutil.which(name))
        self.command('clang++-18', '''case "$*" in
  *-stdlib=libc++*) exit 0 ;;
  *) echo "default library failed" >&2; exit 1 ;;
esac
''')
        result = subprocess.run(['/bin/bash', '-c',
                                 'cxx_tools=1; . "$ROOT/scripts/cxx.sh"; printf "%s" "$cxx_stdlib"'],
                                env=self.env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, '-stdlib=libc++')
        self.assertEqual(result.stderr, '')

    def test_unknown_package_manager_reports_missing_requirements(self):
        (self.bin / 'sdl2-config').unlink()
        result = self.run_setup('--native-only')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('sdl2', result.stderr)

    def test_macos_uses_homebrew(self):
        (self.bin / 'sdl2-config').unlink()
        (self.bin / 'chmod').symlink_to(shutil.which('chmod'))
        self.command('brew', '''if [ "$1" = --prefix ]; then echo "$ROOT/llvm"; else
  echo "brew $*" >> "$LOG"
  printf '#!/bin/bash\\necho -lSDL2\\n' > "$ROOT/bin/sdl2-config"
  chmod +x "$ROOT/bin/sdl2-config"
fi
''')
        result = self.run_setup('--native-only', TEST_OS='Darwin')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('brew install sdl2', self.log())

    def test_linux_package_names(self):
        for manager, package in (('pacman', 'sdl2'), ('dnf', 'SDL2-devel')):
            with self.subTest(manager=manager):
                (self.bin / 'sdl2-config').unlink()
                self.command(manager, '''echo "''' + manager + ''' $*" >> "$LOG"
printf '#!/bin/bash\\necho -lSDL2\\n' > "$ROOT/bin/sdl2-config"
chmod +x "$ROOT/bin/sdl2-config"
''')
                if not (self.bin / 'chmod').exists():
                    (self.bin / 'chmod').symlink_to(shutil.which('chmod'))
                result = self.run_setup('--native-only')
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(package, self.log())
                (self.bin / manager).unlink()
                self.command('sdl2-config', 'echo -lSDL2\n')

    def test_unusable_sdl_is_reinstalled(self):
        for manager, expected in (('apt-get', 'apt-get install -y --reinstall libsdl2-dev'),
                                  ('pacman', 'pacman -S sdl2'),
                                  ('dnf', 'dnf reinstall -y SDL2-devel')):
            with self.subTest(manager=manager):
                marker = self.root / 'sdl-ready'
                marker.unlink(missing_ok=True)
                self.command('clang++', '''case "$*" in
  *"-x c++"*) [ -f "$ROOT/sdl-ready" ] ;;
  *) exit 0 ;;
esac
''')
                self.command(manager, 'echo "' + manager + ' $*" >> "$LOG"\ntouch "$ROOT/sdl-ready"\n')
                result = self.run_setup('--native-only')
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(expected, self.log())
                (self.bin / manager).unlink()

    def test_setup_fails_if_sdl_reinstall_does_not_fix_it(self):
        self.command('clang++', 'exit 1\n')
        self.command('pacman', 'echo "pacman $*" >> "$LOG"\n')
        result = self.run_setup('--native-only')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('SDL2 is still unusable', result.stderr)
        self.assertNotIn('fetch-wgpu', self.log())

    def test_missing_x11_headers_are_installed_and_verified(self):
        for manager, expected in (('apt-get', 'apt-get install -y --reinstall libx11-dev'),
                                  ('pacman', 'pacman -S libx11'),
                                  ('dnf', 'dnf install -y libX11-devel')):
            with self.subTest(manager=manager):
                (self.root / 'x11-ready').unlink(missing_ok=True)
                self.command('clang++', '''case "$*" in
  *-fsyntax-only*) [ -f "$ROOT/x11-ready" ] ;;
  *) exit 0 ;;
esac
''')
                self.command(manager, 'echo "' + manager + ' $*" >> "$LOG"\ntouch "$ROOT/x11-ready"\n')
                result = self.run_setup('--native-only')
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(expected, self.log())
                result = self.run_setup('--native-only')
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(self.log().count(expected), 1)
                (self.bin / manager).unlink()

    def test_setup_stops_if_x11_headers_remain_unusable(self):
        self.command('clang++', '''case "$*" in
  *-fsyntax-only*) exit 1 ;;
  *) exit 0 ;;
esac
''')
        self.command('pacman', 'echo "pacman $*" >> "$LOG"\n')
        result = self.run_setup('--native-only')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("X11 headers are still unusable", result.stderr)
        self.assertNotIn('fetch-wgpu', self.log())

    @unittest.skipUnless(shutil.which('clang++'), 'needs clang++')
    def test_x11_probe_uses_sdl_driver_configuration(self):
        include = self.root / 'include'
        include.mkdir()
        header = include / 'SDL.h'
        header.write_text('#define SDL_VIDEO_DRIVER_X11 1\n')
        self.command('sdl2-config', 'case "$1" in\n'
                     '  --cflags) echo "-nostdinc -I$ROOT/include" ;;\n'
                     '  --libs) echo -lSDL2 ;;\n'
                     'esac\n')
        self.command('clang++', 'case "$*" in\n'
                     '  *-fsyntax-only*) exec ' + shlex.quote(shutil.which('clang++')) + ' "$@" ;;\n'
                     '  *) exit 0 ;;\n'
                     'esac\n')
        self.command('pacman', '''echo "pacman $*" >> "$LOG"
mkdir -p "$ROOT/include/X11"
touch "$ROOT/include/X11/Xlib.h"
''')
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('pacman -S libx11', self.log())
        (include / 'X11' / 'Xlib.h').unlink()
        header.write_text('/* SDL built without X11 */\n')
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.log().count('pacman -S libx11'), 1)

    def test_sdl_is_repaired_after_compiler_installation(self):
        (self.root / 'scripts/cxx.sh').write_text(
            '[ -f "$ROOT/compiler-ready" ] || exit 1\ncxx_flags=()\ncxx_bin=clang++\n')
        self.command('clang++', '[ -f "$ROOT/sdl-ready" ]\n')
        self.command('apt-get', '''echo "apt-get $*" >> "$LOG"
if [ "$1" = install ]; then touch "$ROOT/compiler-ready"; fi
if [ "${3:-}" = --reinstall ]; then touch "$ROOT/sdl-ready"; fi
''')
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('apt-get install -y --reinstall libsdl2-dev', self.log())

    @unittest.skipUnless(shutil.which('clang++') and shutil.which('ar'), 'needs clang++ and ar')
    def test_sdl_probe_accepts_a_static_library_path(self):
        compiler = shutil.which('clang++')
        (self.root / 'scripts/cxx.sh').write_text('cxx_flags=()\ncxx_bin=' + compiler + '\n')
        (self.root / 'SDL.h').write_text('int SDL_Init(unsigned int); void SDL_Quit();\n')
        source = self.root / 'sdl.cpp'
        source.write_text('int SDL_Init(unsigned int) { return 0; } void SDL_Quit() {}\n')
        obj = self.root / 'sdl.o'
        lib = self.root / 'libSDL2.a'
        subprocess.run([compiler, '-c', str(source), '-o', str(obj)], check=True)
        subprocess.run(['ar', 'rcs', str(lib), str(obj)], check=True)
        self.command('sdl2-config', 'case "$1" in\n'
                     '  --cflags) echo "-I$ROOT" ;;\n'
                     '  --libs) echo "$ROOT/libSDL2.a" ;;\n'
                     'esac\n')
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_port_runs_setup_for_missing_sdl_with_prebuilt_tools(self):
        shutil.copy(ROOT / 'scripts/port.sh', self.root / 'scripts/port.sh')
        self.script(self.root / 'scripts/setup.sh', 'echo "setup $*" >> "$LOG"\nexit 77\n')
        tools = self.root / 'build/tools'
        tools.mkdir(parents=True)
        for name in ('eerecomp', 'vurecomp'):
            self.script(tools / name, 'exit 0\n')
        (self.bin / 'sdl2-config').unlink()
        (self.root / 'disc.iso').touch()
        result = subprocess.run(['/bin/bash', str(self.root / 'scripts/port.sh'), 'game',
                                 str(self.root / 'disc.iso'), '--native-only'],
                                env=self.env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 77, result.stderr)
        self.assertIn('setup --native-only', self.log())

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

    def test_windows_finds_powershell_that_is_not_on_the_path(self):
        # The app's PATH holds System32 only, and its python crashed (a report from a player): "powershell.exe: command not found"
        self.command('python', '[ -f "$ROOT/repaired" ] || kill -ILL $$\n')
        folder = self.root / 'Windows/System32/WindowsPowerShell/v1.0'
        folder.mkdir(parents=True)
        self.script(folder / 'powershell.exe', 'echo "powershell $*" >> "$LOG"\ntouch "$ROOT/repaired"\n')
        result = self.run_setup('--native-only', TEST_OS='MINGW64_NT', SYSTEMROOT=str(self.root / 'Windows'))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('scripts/portable.ps1', self.log())
        self.assertIn('not there or not working: Python 3;', result.stdout)


if __name__ == '__main__':
    unittest.main()
