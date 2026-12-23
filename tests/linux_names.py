"""Two faults that show only on Linux, looked for on any PC, in seconds, without a disc:
1. SDL_syswm.h brings in X11's headers there, and those turn everyday words (None, Always, Success, ...) into numbers. host/window.cpp is
   compiled (syntax only) with these words defined where Linux defines them, so a name of ours that meets one of them fails here too.
2. libps2pcsx2gs.a (PCSX2's graphics part) is also linked into programs without our runtime: what it asks
   of our runtime has to be in tests/pcsx2_alone.cpp, which stands in for the runtime there.

    python tests/linux_names.py [libps2pcsx2gs.a]     (default: the newest one below build/; without one, part 2 is left out)
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORDS = """None Always Success Status Bool True False Above Below Complex Convex Nonconvex Expose NoExpose Opposite Unsorted ZPixmap
KeyPress KeyRelease ButtonPress ButtonRelease Button1 Button2 Button3 Button4 Button5 AnyKey AnyButton MotionNotify FocusIn FocusOut
EnterNotify LeaveNotify MapNotify ClientMessage GenericEvent InputOnly InputOutput InputFocus GrayScale StaticColor TrueColor DirectColor
CurrentTime CursorShape ControlMask ShiftMask LockMask NoSymbol NormalState InactiveState WhenMapped DoRed DoGreen DoBlue""".split()


def window(cxx):
    sdl = [Path(p) for p in (ROOT / 'third_party/sdl2/include/SDL2', '/usr/include/SDL2', '/opt/homebrew/include/SDL2') if Path(p).exists()]
    if not sdl:
        sys.exit('no SDL2 headers: bash scripts/setup.sh --native-only')
    with tempfile.TemporaryDirectory() as tmp:
        lines = ''.join(f'#undef {w}\n#define {w} 0\n' for w in WORDS)
        Path(tmp, 'SDL_syswm.h').write_text('#pragma once\n#include_next <SDL_syswm.h>\n' + lines)
        out = subprocess.run([cxx, '-std=c++20', '-fsyntax-only', '-w', '-DPS2_WINDOW', '-DPS2_GPU', f'-I{tmp}', f'-I{sdl[0]}', f'-I{ROOT / "runtime/include"}',
                              str(ROOT / 'host/window.cpp')], capture_output=True, text=True)
    print('\n'.join(l for l in out.stderr.splitlines() if 'error:' in l))
    return out.returncode == 0


def library(cxx, nm, lib):
    with tempfile.TemporaryDirectory() as tmp:
        alone = str(Path(tmp, 'alone.o'))
        subprocess.run([cxx, '-std=c++20', '-c', f'-I{ROOT / "runtime/src"}', f'-I{ROOT / "runtime/include"}', str(ROOT / 'tests/pcsx2_alone.cpp'), '-o', alone], check=True)
        out = subprocess.run([nm, '-C', str(lib), alone], capture_output=True, text=True, check=True).stdout
    names = re.findall(r'^[0-9a-fA-F ]*\s([A-Za-z]) (ps2::.*)$', out, re.M)
    missing = {n for kind, n in names if kind == 'U'} - {n for kind, n in names if kind != 'U'}
    print('\n'.join(f'missing in tests/pcsx2_alone.cpp: {n}' for n in sorted(missing)))
    return bool(names) and not missing


cxx = os.environ.get('CXX') or shutil.which('clang++') or sys.exit('no clang++')
good = window(cxx)
print('window.cpp with the words of X11:', 'ok' if good else 'FAILED')
libs = [Path(a) for a in sys.argv[1:]] or sorted((ROOT / 'build').glob('**/libps2pcsx2gs.a'), key=os.path.getmtime)[-1:]
nm = shutil.which('llvm-nm') or shutil.which('nm')
for lib in libs:
    alone = library(cxx, nm, lib)
    print(f'{lib} without the runtime:', 'ok' if alone else 'FAILED')
    good = good and alone
if not libs:
    print('no libps2pcsx2gs.a built here: part 2 left out')
sys.exit(not good)
