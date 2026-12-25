#!/usr/bin/env python3
"""A `break` in the program's own code that the game has written over in memory (issue #314, Mana Khemia 2).

Sony's ERX loader keeps its import stubs in the program's text as `break 1; addiu $0, $0, <index>` and turns each into `j <target>;
addiu $v1, $0, <index>` at run time. The build's translation of the stub does not see that: it reported the break and fell through the whole
table into the function behind it.

BOOT.ELF, written here instruction by instruction, calls such a stub before and after it is patched, then runs a break in the middle of
plain code that was turned into an addiu, an unchanged one, and one in the delay slot of a branch (where compilers put their check for a
division by zero). It notes the results and what the cycle counter says about each part. Once from the build, once through the
interpreter: the same results, and the same cycles. Headless and silent, no game data. Run from the repository:
python tests/break_patched.py
"""
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / 'build' / 'break-patched-test'
NAME = 'break-patched-test'

ZERO, V1, A0, T0, T1, T2, S1, S2, S3, S4, RA = 0, 3, 4, 8, 9, 10, 17, 18, 19, 20, 31
BASE, STUBS, TARGET, OUT = 0x00100000, 0x00100400, 0x00104800, 0x001F0000   # the target lies in another 16 KiB unit


def i_type(op, rs, rt, imm): return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)
def ori(rt, rs, imm): return i_type(0x0D, rs, rt, imm)
def addiu(rt, rs, imm): return i_type(0x09, rs, rt, imm)
def sw(rt, off, rs): return i_type(0x2B, rs, rt, off)
def beq(rs, rt, off): return i_type(0x04, rs, rt, off)
def bne(rs, rt, off): return i_type(0x05, rs, rt, off)
def lui(rt, imm): return i_type(0x0F, 0, rt, imm)
def j(target): return (2 << 26) | ((target >> 2) & 0x03FFFFFF)
def jal(target): return (3 << 26) | ((target >> 2) & 0x03FFFFFF)
def subu(rd, rs, rt): return (rs << 21) | (rt << 16) | (rd << 11) | 0x23
def brk(code): return (code << 6) | 0x0D
def count(rt): return 0x40004800 | rt << 16                                 # mfc0 rt, Count
def li32(reg, value): return [lui(reg, value >> 16), ori(reg, reg, value & 0xFFFF)]
def poke(address, value): return [*li32(T1, address), *li32(T2, value), sw(T2, 0, T1)]


NOP, JR_RA, SYSCALL = 0, 0x03E00008, 0x0000000C
FLUSH = [addiu(V1, ZERO, 0x64), addiu(A0, ZERO, 0), SYSCALL, addiu(A0, ZERO, 2), addiu(V1, ZERO, 0x64), SYSCALL]
MARK = 0x600D600D
RESULTS = ('before: fell through the table (3 breaks)', 'patched: the target ran, not the table', 'patched: with its index from the slot',
           'patched: five calls in a loop', 'an addiu in place of a break in plain code', 'an unchanged break does nothing',
           'a break in a delay slot: the branch is still taken')
EXPECTED = [0x100, 1, 2, 5, 14, 3, 6]


def timed(slot, code):
    """The code, and the cycles it took at OUT + 0x40 + 4 * slot. A branch first and last: instructions are charged by the block, and after a
    system call the build and the interpreter begin the block at different places."""
    code = [*code, beq(ZERO, ZERO, 1), NOP]
    return [beq(ZERO, ZERO, 1), NOP, count(S3), *code, count(S4), subu(S4, S4, S3), sw(S4, 0x40 + 4 * slot, T0)]


def boot_elf():
    stub = STUBS + 8
    code = [lui(T0, OUT >> 16),
            addiu(S1, ZERO, 0), jal(STUBS), NOP, sw(S1, 0, T0),
            *poke(stub, j(TARGET)), *poke(stub + 4, addiu(V1, ZERO, 2)), *FLUSH,
            addiu(S1, ZERO, 0), addiu(V1, ZERO, 0), *timed(0, [jal(stub), NOP]), sw(S1, 4, T0), sw(V1, 8, T0),
            addiu(S1, ZERO, 0), addiu(S2, ZERO, 5), *timed(1, [jal(stub), addiu(S2, S2, -1), bne(S2, ZERO, -3), NOP]), sw(S1, 12, T0)]
    plain = [addiu(S2, ZERO, 1), addiu(S2, S2, 1), brk(1), addiu(S2, S2, 8)]
    patch = [*poke(0, addiu(S2, S2, 4)), *FLUSH]
    where = BASE + 4 * (len(code) + len(patch) + 3 + 2)                     # the break inside timed(2, plain)
    code += [*poke(where, addiu(S2, S2, 4)), *FLUSH, *timed(2, plain), sw(S2, 16, T0)]
    assert code[(where - BASE) // 4] == brk(1)
    code += [*timed(3, [addiu(S2, ZERO, 1), brk(2), addiu(S2, S2, 2)]), sw(S2, 20, T0),
             *timed(4, [addiu(S2, ZERO, 6), beq(ZERO, ZERO, 2), brk(7), addiu(S2, S2, 1)]), sw(S2, 24, T0),
             *li32(T1, MARK), sw(T1, 28, T0), beq(ZERO, ZERO, -1), NOP]
    assert BASE + 4 * len(code) <= STUBS
    code += [NOP] * ((STUBS - BASE) // 4 - len(code))
    for index in range(1, 4):
        code += [brk(1), addiu(ZERO, ZERO, index)]
    code += [addiu(S1, S1, 0x100), JR_RA, NOP]                              # the function behind the table
    code += [NOP] * ((TARGET - BASE) // 4 - len(code))
    code += [addiu(S1, S1, 1), JR_RA, NOP]
    image = struct.pack('<%dI' % len(code), *code)
    header = bytearray(0x1000)
    header[:7] = b'\x7fELF\x01\x01\x01'
    struct.pack_into('<HHIIIIIHHHHHH', header, 16, 2, 8, 1, BASE, 52, 0, 0, 52, 32, 1, 40, 0, 0)
    struct.pack_into('<8I', header, 52, 1, 0x1000, BASE, BASE, len(image), len(image), 7, 0x1000)
    return bytes(header) + image


failures = []


def check(what, ok, detail=''):
    print('%s %s%s' % ('PASS' if ok else 'FAIL', what, ('  (' + detail + ')') if detail and not ok else ''))
    if not ok:
        failures.append(what)


def run(env):
    runner = ROOT / 'build' / ('native-' + NAME) / ('ps2run.exe' if os.name == 'nt' else 'ps2run')
    e = {k: v for k, v in os.environ.items() if not k.startswith('PS2_')}
    e.update(env, SDL_AUDIODRIVER='dummy', PS2_PEEK='1F0000,54')
    p = subprocess.run([str(runner), str(ROOT / 'games' / NAME / 'disc' / 'BOOT.ELF'), '--disc', str(WORK / 'test.iso'), '--frames', '30'],
                       env=e, capture_output=True, text=True, errors='replace', timeout=600)
    text, words = p.stdout + p.stderr, []
    for m in re.finditer(r'\[peek\] [0-9A-F]{8}:((?: [0-9A-F]{8})+)', text):
        words += [int(w, 16) for w in m.group(1).split()]
    return text, words


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    WORK.mkdir(parents=True)
    (WORK / 'BOOT.ELF').write_bytes(boot_elf())
    subprocess.run([sys.executable, 'scripts/mkiso.py', str(WORK / 'test.iso'), str(WORK / 'BOOT.ELF')], cwd=ROOT, check=True, capture_output=True)
    shutil.rmtree(ROOT / 'games' / NAME, ignore_errors=True)
    with open(WORK / 'port.log', 'w') as out:
        code = subprocess.run([shutil.which('bash') or 'bash', 'scripts/port.sh', NAME, str(WORK / 'test.iso'), '--native-only', '--no-explore'],
                              cwd=ROOT, stdout=out, stderr=subprocess.STDOUT).returncode
    check('port.sh builds the program', code == 0, (WORK / 'port.log').read_text(errors='replace')[-400:])

    cycles = []
    for what, env in (('the build', {}), ('the interpreter', {'PS2_INTERP_RANGE': 'all'})):
        text, words = run(env)
        detail = ' '.join('%08X' % w for w in words) + ' / ' + text[-500:]
        check('%s: the program came to its end' % what, len(words) >= 21 and words[7] == MARK, detail)
        for name, got, want in zip(RESULTS, words, EXPECTED):
            check('%s: %s' % (what, name), got == want, 'got %X, want %X' % (got, want))
        check('%s: the breaks that are still there are reported, no other' % what, text.count('[ee] break at') == 5, '%d reported' % text.count('[ee] break at'))
        cycles.append(words[16:21])
        print('     cycles of the five parts: %s' % cycles[-1])
    check('the same cycles both ways', cycles[0] == cycles[1])

    print('%d failed' % len(failures) if failures else 'all passed')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
