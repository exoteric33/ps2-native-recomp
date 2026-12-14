#!/usr/bin/env python3
"""Regression: a patch whose added code jumps back into the delay slot of the jump that led to it.

A PCSX2 widescreen patch for Mercenaries puts `j <added code>; nop` into the game's code, and the added code ends with
`j` back to that nop, the jump's own delay slot. The game then goes on with the word after the slot, which nothing else
jumps to. The translator must translate it; before this fix it did not, and the game stopped with
`missing code at` that word. The fixture goes through the same path as a game: `pnach.py apply`, then `eerecomp`.
No game data is used.
"""
from pathlib import Path
import argparse
import re
import shutil
import struct
import subprocess
import sys
import tempfile


root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--recompiler', type=Path, default=root / 'build/tools/eerecomp')
args = parser.parse_args()

with tempfile.TemporaryDirectory(prefix='ps2-slot-return-test-') as temp:
    work = Path(temp)
    data = bytearray(0x118)
    data[:7] = b'\x7fELF\x01\x01\x01'
    struct.pack_into('<HHIIIIIHHHHHH', data, 16, 2, 8, 1, 0x100000, 52, 0, 0, 52, 32, 1, 40, 0, 0)
    struct.pack_into('<8I', data, 52, 1, 0x100, 0x100000, 0, 0x18, 0x18, 5, 4)
    # li v0,1; li v1,2; li a0,3; addiu v0,v0,7; jr ra; nop
    struct.pack_into('<6I', data, 0x100, 0x24020001, 0x24030002, 0x24040003, 0x24420007, 0x03e00008, 0)
    (work / 'input.elf').write_bytes(data)

    def check(cave):
        # 0x100004: j <cave> with a nop in its slot at 0x100008; the added code (outside the program, so it becomes a
        # segment of its own): li v1,9; j 0x100008 (back into the slot); nop. Next after the slot: 0x10000C.
        lines = [(0x100004, 0x08000000 | (cave >> 2)), (0x100008, 0), (cave, 0x24030009), (cave + 4, 0x08040002), (cave + 8, 0)]
        (work / 'test.pnach').write_text('[Jump back into the slot]\n' +
                                         ''.join(f'patch=0,EE,{a:08x},word,{w:08x}\n' for a, w in lines))
        subprocess.run([sys.executable, '-I', str(root / 'scripts/pnach.py'), 'apply', str(work / 'input.elf'),
                        str(work / 'patched.elf'), str(work / 'patches.txt'), '--section', 'Jump back into the slot',
                        str(work / 'test.pnach')], check=True, capture_output=True, text=True)
        generated = work / f'generated-{cave:x}'
        result = subprocess.run([str(args.recompiler.resolve()), str(work / 'patched.elf'), '--out', str(generated)],
                                check=True, capture_output=True, text=True)
        # li v0,1; j; nop (the slot); addiu v0,v0,7; jr ra; nop; and the 3 added words. Without the fix: 6, the last 3
        # words of the program missing.
        count = re.search(r'code (\d+) instructions', result.stdout)
        assert count and count.group(1) == '9', f'cave {cave:#x}: {result.stdout}'
        unit = ''.join(path.read_text() for path in generated.glob('unit_*.cpp'))
        # Without the fix the slot ended in `c.pc = 0x0010000Cu; ... dispatch(...)`, which finds no code there at run time.
        assert 'c.pc = 0x0010000Cu' not in unit and 'c.r[2].w[0] + 7u' in unit, unit
        compiler = shutil.which('clang++')
        if compiler:   # clang only, like scripts/cxx.sh: the runtime headers use clang builtins that GCC lacks
            subprocess.run([compiler, '-std=c++20', '-fsyntax-only', '-I' + str(root / 'runtime/include'),
                            '-I' + str(generated), *map(str, generated.glob('*.cpp'))], check=True)

    check(0x300000)   # above the program: the jump back goes backwards, so its target is an entry
    check(0x0F0000)   # below it: the jump back goes forwards, its target is only walked
print('Jump back into a delay slot regression passed')
