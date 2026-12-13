#!/usr/bin/env python3
"""Verify that native runner configurations can require SDL2 without a game or GPU."""
import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CXX = shutil.which('clang++')
CMAKE = shutil.which('cmake')
NINJA = shutil.which('ninja')


# The stand-in SDL2 package below has no library file, and the Windows build copies SDL2.dll next to ps2run.exe, so this runs on Unix only.
@unittest.skipUnless(CXX and CMAKE and NINJA and os.name == 'posix', 'needs clang++, cmake, ninja and a Unix system')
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
            self.assertIn('SDL2 development files were not found or are unusable', missing.stderr)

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

    @unittest.skipUnless(os.name == 'posix' and shutil.which('ar'), 'needs a Unix shell and ar')
    def test_sdl2_config_fallback_checks_and_links_development_files(self):
        with tempfile.TemporaryDirectory(prefix='ps2-sdl2-') as temp:
            root = Path(temp)
            include = root / 'include'
            include.mkdir()
            (include / 'SDL.h').write_text('int SDL_Init(unsigned int); void SDL_Quit();\n')
            source = root / 'sdl.cpp'
            source.write_text('int SDL_Init(unsigned int) { return 0; } void SDL_Quit() {}\n')
            obj = root / 'sdl.o'
            lib = root / 'libSDL2.a'
            subprocess.run([CXX, '-c', str(source), '-o', str(obj)], check=True)
            subprocess.run(['ar', 'rcs', str(lib), str(obj)], check=True)
            config = root / 'sdl2-config'
            config.write_text('#!/bin/sh\ncase "$1" in\n'
                              '  --cflags) echo "-I' + str(include) + '" ;;\n'
                              '  --libs) echo ' + shlex.quote(str(lib)) + ' ;;\n'
                              'esac\n')
            config.chmod(0o755)
            generated = root / 'generated'
            generated.mkdir()
            (generated / 'game.cpp').write_text('void placeholder() {}\n')
            build = root / 'build'
            command = [CMAKE, '-S', str(ROOT), '-B', str(build), '-G', 'Ninja',
                       '-DCMAKE_CXX_COMPILER=' + CXX, '-DPS2_GENERATED=' + str(generated),
                       '-DPS2_REQUIRE_SDL2=ON', '-DSDL2_CONFIG_EXECUTABLE=' + str(config),
                       '-DCMAKE_FIND_ROOT_PATH=' + str(root / 'empty'),
                       '-DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY']

            def configure():
                return subprocess.run(command, text=True, capture_output=True)

            found = configure()
            self.assertEqual(found.returncode, 0, found.stdout + found.stderr)
            commands = subprocess.run([NINJA, '-C', str(build), '-t', 'commands', 'ps2run'],
                                      text=True, capture_output=True, check=True).stdout
            self.assertIn('-DPS2_WINDOW', commands)
            self.assertIn(str(lib), commands)
            lib.unlink()
            missing = configure()
            self.assertNotEqual(missing.returncode, 0)
            self.assertIn('SDL2 development files were not found or are unusable', missing.stderr)


if __name__ == '__main__':
    unittest.main()
