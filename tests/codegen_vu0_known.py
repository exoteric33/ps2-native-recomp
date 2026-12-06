#!/usr/bin/env python3
"""Operands of the first vector unit that are known to hold no denormal: the translator's proof, read back from its output.

The four-lane helpers (runtime/include/ps2/vu.hpp) flush denormal inputs to zero before the arithmetic. When an operand
is the result of the unit's own flag-setting arithmetic, which never leaves a denormal, that flush changes nothing, and
the translator says so with three more template arguments: `vu::add4<F, KS, KT, KA>` (KS: vf[fs], KT: vf[ft], KA: ACC).
This test feeds the translator made-up programs (no game data) and checks:

  * an operand is known when, on the straight line before it, flag-setting arithmetic last wrote every lane it reads
    (both operands, ACC, a broadcast lane, lanes written in two steps, vf0);
  * it is not known when a lane it reads was written by anything else (MAX, MOVE, LQC2, QMTC2) or not at all, or when
    the line is cut by a store, a branch or a label;
  * PS2_VU0_KNOWN=0 writes every call without the arguments, as before;
  * the programs compile (with clang++ on the PATH), also with PS2_VU4_CHECK_KNOWN, the build that checks every claim
    while the game runs.
"""
from pathlib import Path
import argparse
import os
import re
import shutil
import struct
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--recompiler', type=Path, default=root / 'build/tools/eerecomp')
args = parser.parse_args()
compiler = shutil.which('clang++')
BASE = 0x100000

NOP = 0
JR_RA = 0x03E00008
T0, A0 = 8, 4
def beq(rs, rt, off): return 0x10000000 | rs << 21 | rt << 16 | off & 0xFFFF
def sw(rt, base): return 0xAC000000 | base << 21 | rt << 16
def lqc2(ft, base): return 0xD8000000 | base << 21 | ft << 16
def qmtc2(rt, fs): return 0x48A00000 | rt << 16 | fs << 11
def special1(funct, dest=15, ft=1, fs=2, fd=3): return 0x4A000000 | dest << 21 | ft << 16 | fs << 11 | fd << 6 | funct
def special2(index, dest=15, ft=1, fs=2): return 0x4A000000 | dest << 21 | ft << 16 | fs << 11 | (index >> 2) << 6 | 0x3C | index & 3
def vadd(dest=15, ft=1, fs=2, fd=3): return special1(0x28, dest, ft, fs, fd)
VADD = vadd()
VMAX = special1(0x2B, fd=2)                   # vf2 = max(vf2, vf1)
VADDX = special1(0x00)                        # vf3 = vf2 + vf1.x
VMOVE = special2(0x30)                        # vf1 = vf2
VMULAX, VMADDAY = special2(0x18), special2(0x09)
VOPMULA, VOPMSUB = special2(0x2E), special1(0x2E)   # the outer product: ACC = vf2 x vf1, then vf3 = ACC - vf2 x vf1

def elf(words):
    data = bytearray(0x100 + 4 * len(words))
    data[:7] = b'\x7fELF\x01\x01\x01'
    struct.pack_into('<HHIIIIIHHHHHH', data, 16, 2, 8, 1, BASE, 52, 0, 0, 52, 32, 1, 40, 0, 0)
    struct.pack_into('<8I', data, 52, 1, 0x100, BASE, 0, 4 * len(words), 4 * len(words), 5, 4)
    struct.pack_into(f'<{len(words)}I', data, 0x100, *words)
    return bytes(data)

def translate(work, name, words, env=None):
    (work / f'{name}.elf').write_bytes(elf(words))
    out = work / f'{name}-out'
    result = subprocess.run([str(args.recompiler.resolve()), str(work / f'{name}.elf'), '--out', str(out)], capture_output=True, text=True,
                            env={**os.environ, **(env or {})})
    assert result.returncode == 0, result.stderr
    return out, '\n'.join(unit.read_text() for unit in sorted(out.glob('*unit*.cpp')))

def known(text):
    """The flag-setting four-lane calls in the order they are written: [(name, what is known)], e.g. ('add', 'fs ft'). OPMULA takes no ACC argument."""
    found = []
    for name, rest in re.findall(r'vu::(\w+?)4<([01](?:, \w+){0,3})>\(', text):
        parts = rest.split(', ')[1:]
        found.append((name, ' '.join(n for n, k in zip(('fs', 'ft', 'acc'), parts) if k == 'true')))
    return found

def compile_errors(out, *defines):
    if not compiler:
        return []
    units = sorted(Path(out).glob('*.cpp'))
    result = subprocess.run([compiler, '-std=c++20', '-fsyntax-only', *defines, '-I' + str(root / 'runtime/include'), '-I' + str(out), *map(str, units)],
                            capture_output=True, text=True)
    return [line for line in result.stderr.splitlines() if 'error' in line] if result.returncode else []

END = [JR_RA, NOP]
SUM2 = vadd(fd=2)                             # vf2 = vf2 + vf1: every lane of vf2 is a result of the arithmetic
cases = [
    ('a sum feeds the next', [SUM2, VADD], [('add', ''), ('add', 'fs')]),
    ('both operands', [vadd(fd=1), SUM2, VADD], [('add', ''), ('add', 'ft'), ('add', 'fs ft')]),
    ('vf0', [vadd(ft=0)], [('add', 'ft')]),
    ('only some of the lanes read were written', [vadd(dest=0b1100, fd=2), VADD], [('add', ''), ('add', '')]),
    ('the lanes written in two steps', [vadd(dest=0b1100, fd=2), vadd(dest=0b0011, fd=2), VADD], [('add', ''), ('add', ''), ('add', 'fs')]),
    ('only the lanes written are read', [vadd(dest=0b1100, fd=2), vadd(dest=0b1100)], [('add', ''), ('add', 'fs')]),
    ('max writes it', [VMAX, VADD], [('add', '')]),
    ('a move writes the other one', [SUM2, VMOVE, VADD], [('add', ''), ('add', 'fs')]),
    ('lqc2 writes it', [SUM2, lqc2(2, A0), VADD], [('add', ''), ('add', '')]),
    ('qmtc2 writes it', [SUM2, qmtc2(T0, 2), VADD], [('add', ''), ('add', '')]),
    ('a store in between', [SUM2, sw(T0, A0), VADD], [('add', ''), ('add', '')]),
    ('a branch in between', [SUM2, beq(T0, 0, 1), NOP, VADD], [('add', ''), ('add', '')]),
    # the branch goes to the second vadd: the code can be entered there, with anything in vf2
    ('a label', [beq(T0, 0, 2), NOP, SUM2, VADD], [('add', ''), ('add', '')]),
    ('the accumulator', [VMULAX, VMADDAY], [('mulabc', ''), ('maddabc', 'acc')]),
    ('the lane of a broadcast', [vadd(dest=0b1000, fd=1), VADDX], [('add', ''), ('addbc', 'ft')]),
    ('the outer product', [SUM2, VOPMULA, VOPMSUB], [('add', ''), ('opmula', 'fs'), ('opmsub', 'fs acc')]),
    ('another lane of a broadcast', [vadd(dest=0b0100, fd=1), VADDX], [('add', ''), ('addbc', '')]),
]
# Every case starts with a NOP: the walk back needs the word in front of the writer, to know that it is no delay slot.
# Without it (the writer is the first instruction translated) nothing is known.
first = ('the writer is the first instruction', [SUM2, VADD], [('add', ''), ('add', '')])

with tempfile.TemporaryDirectory(prefix='ps2-vu0-known-test-') as temp:
    work = Path(temp)
    problems = []
    outs = []
    for number, (name, words, expected) in enumerate(cases):
        out, text = translate(work, f'case{number}', [NOP] + words + END)
        outs.append(out)
        if known(text) != expected:
            problems.append(f'{name}: written as {known(text)}, expected {expected}')

    out, text = translate(work, 'first', first[1] + END)
    if known(text) != first[2]:
        problems.append(f'{first[0]}: written as {known(text)}, expected {first[2]}')

    out, text = translate(work, 'off', [NOP, vadd(fd=1), SUM2, VADD] + END, env={'PS2_VU0_KNOWN': '0'})
    if re.search(r'4<[01],', text) or len(known(text)) != 3:
        problems.append(f'PS2_VU0_KNOWN=0: written as {known(text)}, expected three calls without the arguments')

    for out in outs:
        for defines in ((), ('-DPS2_VU4_CHECK_KNOWN',)):
            problems += [f'{out.name} {" ".join(defines)}: clang++: {e.split("error:")[-1].strip()}' for e in compile_errors(out, *defines)]

for problem in problems:
    print('FAIL', problem)
print('ok' if not problems else f'FAILED: {len(problems)}', '' if compiler else '(no clang++ on the PATH: the compile checks were skipped)')
raise SystemExit(1 if problems else 0)
