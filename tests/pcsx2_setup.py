#!/usr/bin/env python3
"""scripts/setup.sh and the shaderc library PCSX2's renderer needs on Linux: installed only when asked, never a reason to stop.
Nothing is downloaded or installed. python tests/pcsx2_setup.py"""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import setup as base  # tests/setup.py: the stand-in folder and commands


class ShadercTest(unittest.TestCase):
    command, script, run_setup, log = base.SetupTest.command, base.SetupTest.script, base.SetupTest.run_setup, base.SetupTest.log

    def setUp(self):
        base.SetupTest.setUp(self)
        (self.root / 'pcsx2-gs').mkdir()
        (self.root / 'pcsx2-gs/VERSION.txt').write_text('')
        self.command('uname', 'if [ "$1" = -m ]; then echo x86_64; else echo Linux; fi\n')
        self.command('python3', '[ "$1" != - ] || [ -e "$ROOT/shaderc" ]\n')  # "-": the question for the library
        self.command('pacman', 'echo "pacman $*" >> "$LOG"\n[ -n "$NO_PACKAGE" ] && exit 1\ntouch "$ROOT/shaderc"\n')

    def test_only_a_note_without_being_asked(self):
        result = self.run_setup('--native-only', install=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('package shaderc', result.stdout)
        self.assertNotIn('pacman', self.log())

    def test_installed_when_asked_and_then_quiet(self):
        result = self.run_setup('--native-only')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('pacman -S --needed shaderc', self.log())
        self.assertNotIn('new graphics need', result.stdout)
        self.run_setup('--native-only')
        self.assertEqual(self.log().count('pacman'), 1)

    def test_a_failed_install_does_not_stop_setup(self):
        result = self.run_setup('--native-only', NO_PACKAGE='1')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('the classic graphics draw', result.stdout)
        self.assertIn('fetch-wgpu', self.log())

    def test_debian_name(self):
        (self.bin / 'pacman').unlink()
        self.command('apt-get', 'echo "apt-get $*" >> "$LOG"\ntouch "$ROOT/shaderc"\n')
        self.run_setup('--native-only')
        self.assertIn('apt-get install -y libshaderc1', self.log())

    def test_nothing_without_the_renderer(self):
        result = self.run_setup('--native-only', PS2_GS_PCSX2='0')
        self.assertNotIn('shaderc', result.stdout + self.log())


if __name__ == '__main__':
    unittest.main()
