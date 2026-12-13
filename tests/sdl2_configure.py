#!/usr/bin/env python3
"""Verify that native runner configurations can require SDL2 without a game or GPU."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CXX = shutil.which('clang++')
CMAKE = shutil.which('cmake')
NINJA = shutil.which('ninja')


@unittest.skipUnless(CXX and CMAKE and NINJA, 'needs clang++, cmake and ninja')
class SDL2ConfigureTest(unittest.TestCase):
    def test_sdl2_is_required_and_existing_headless_cache_is_reconfigured(self):
        with tempfile.TemporaryDirectory(prefix='ps2-sdl2-') as temp:
            root = Path(temp)
            generated = root / 'generated'
            generated.mkdir()
            (generated / 'game.cpp').write_text('void placeholder() {}\n')
            build = root / 'build'
            base = [CMAKE, '-S', str(ROOT), '-B', str(build), '-G', 'Ninja',
                    '-DCMAKE_CXX_COMPILER=' + CXX, '-DPS2_GENERATED=' + str(generated)]

            def configure(*args):
                return subprocess.run(base + list(args), text=True, capture_output=True)

            headless = configure('-DCMAKE_DISABLE_FIND_PACKAGE_SDL2=ON')
            self.assertEqual(headless.returncode, 0, headless.stderr)
            missing = configure('-DPS2_REQUIRE_SDL2=ON')
            self.assertNotEqual(missing.returncode, 0)
            self.assertIn('SDL2 development files were not found', missing.stderr)

            sdl = root / 'sdl'
            sdl.mkdir()
            (sdl / 'SDL2Config.cmake').write_text(
                'add_library(SDL2::SDL2 INTERFACE IMPORTED)\nset(SDL2_FOUND TRUE)\n')
            found = configure('-DCMAKE_DISABLE_FIND_PACKAGE_SDL2=OFF', '-DSDL2_DIR=' + str(sdl))
            self.assertEqual(found.returncode, 0, found.stderr)
            commands = subprocess.run([NINJA, '-C', str(build), '-t', 'commands', 'ps2run'],
                                      text=True, capture_output=True, check=True).stdout
            self.assertIn('-DPS2_WINDOW', commands)
            self.assertIn('host/window.cpp', commands)


if __name__ == '__main__':
    unittest.main()
