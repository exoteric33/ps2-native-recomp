#!/usr/bin/env python3
"""A branch in a branch's delay slot whose chain ends in a jr: the last delay slot lies where a register points.

WRC 4 (#127) has a clear routine that starts `blez rows, end` with `blez columns, end` in its delay slot, and `end` is its
`jr ra`. With both counts at zero, the rule ps2autotests recorded on a console ("beq: delay branch": the first branch has already sent the
fetch to its target, so the instruction there is the second branch's delay slot) gives: blez, blez, the jr ra at `end` as the second
blez's slot, the same jr ra again (the second blez goes to `end` too) with the caller's instruction after the call as its slot, and then
the caller goes on at that instruction: it runs twice. The translator and the interpreter used to stop there with
`unsupported delay slot`, since that last slot's address is only known at run time.

BOOT.ELF, written here instruction by instruction, runs four cases (both counts zero, the first, the second, neither) whose instruction after
the call counts up in s1, from its own code (translated by the build); then it copies the same code to 0x00300000 and calls it there (not
in the build: translated while the game runs). A second run sends everything through the interpreter (PS2_INTERP_RANGE=all). Expected in
every case and path: 2 when both counts are zero, else 1.

Tourist Trophy stopped the same way at 0x00500000, with ra 0x00500004: a call in the last word of a stretch of code the translator was given,
whose delay slot is the first word after it. BOOT.ELF ends the same way: its file's last word is `jal`, and it writes the slot
(`addiu s2, s2, 5`) and the code after it into memory before it gets there. Expected: the slot runs once, 5.

A second segment ends in the `bne` of a delay loop (`addiu t3, t3, -1`; bne back to it), whose slot (`addiu s3, s3, 1`) is written at run time too.
The translator does the turns of such a loop at once when the slot is a nop; an unread slot must not count as one. Expected: 4 turns, 4.
Two loops jump back through t4, first with a plain jr, then with the jr in a branch's delay slot. Frame 1 must end
inside the first loop and frame 30 inside the second. Both loops have a bound so a missed scheduling point fails the test
instead of hanging the runner.

Headless and silent, no game data. Run from the repository:
python tests/delay_branch.py
"""
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / 'build' / 'delay-branch-test'
NAME = 'delay-branch-test'

ZERO, T0, T1, T2, T3, T4, T5, S0, S1, S2, S3, T9, RA = 0, 8, 9, 10, 11, 12, 13, 16, 17, 18, 19, 25, 31
BASE, BLOCK, DATA = 0x00100000, 0x00300000, 0x00100400
LOOP = 0x00110000                                 # the second segment: the delay loop
F_OWN, F_BLOCK = BASE + 0x200, BLOCK + 0x100     # the clear routine's place in the program and in the copy
OUT = 0x001F0000                                  # results: program's four at +0, the copy's four at +0x10, a done marker at +0x20,
                                                  # the slot past the file's end at +0x24, the delay loop's slot at +0x28, turns left at +0x2C/+0x30
JR_TURNS = 1 << 21                                # four cycles per turn, longer than one frame at normal speed
CHAIN_TURNS = 1 << 26                             # longer than 30 frames


def i_type(op, rs, rt, imm): return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)
def lui(rt, imm): return i_type(0x0F, 0, rt, imm)
def ori(rt, rs, imm): return i_type(0x0D, rs, rt, imm)
def addiu(rt, rs, imm): return i_type(0x09, rs, rt, imm)
def sw(rt, off, rs): return i_type(0x2B, rs, rt, off)
def lw(rt, off, rs): return i_type(0x23, rs, rt, off)
def bne(rs, rt, off): return i_type(0x05, rs, rt, off)
def beq(rs, rt, off): return i_type(0x04, rs, rt, off)
def blez(rs, off): return i_type(0x06, rs, 0, off)
def jal(target): return (3 << 26) | ((target >> 2) & 0x03FFFFFF)
def jr(rs): return (rs << 21) | 8
def jalr(rs): return (rs << 21) | (RA << 11) | 9
def or_(rd, rs, rt): return (rs << 21) | (rt << 16) | (rd << 11) | 0x25
def li32(reg, value): return [lui(reg, value >> 16), ori(reg, reg, value & 0xFFFF)]


NOP = 0
CASES = ((0, 0), (0, 1), (1, 0), (1, 1))
EXPECTED = [2, 1, 1, 1]


def clear_routine():
    # blez t4, end / blez t5, end (in its slot) / nop / end: jr ra / nop, the shape of WRC 4's routine at 0x002D8E20
    return [blez(T4, 2), blez(T5, 1), NOP, jr(RA), NOP]


def cases(routine, offset):
    code = []
    for n, (rows, columns) in enumerate(CASES):
        code += [addiu(T4, ZERO, rows), addiu(T5, ZERO, columns), addiu(S1, ZERO, 0), jal(routine), NOP,
                 addiu(S1, S1, 1),              # the instruction after the call: the last delay slot of the chain
                 sw(S1, offset + 4 * n, T0)]
    return code


def block():
    code = [or_(S0, RA, ZERO), *cases(F_BLOCK, 0x10), jr(S0), NOP]
    code += [NOP] * ((F_BLOCK - BLOCK) // 4 - len(code))
    return code + clear_routine()


def words(ws): return b''.join(struct.pack('<I', w) for w in ws)


def boot_elf():
    copy = block()
    last = DATA + 4 * len(copy)                   # the file's last word: jal; its slot and the code after it are written at run time
    after = [addiu(S2, S2, 5),                    # last + 4: the delay slot
             sw(S2, 0x24, T0), *li32(T1, 0x600D600D), sw(T1, 0x20, T0), *li32(T1, JR_TURNS), jr(T4), NOP]
    code = [lui(T0, OUT >> 16), *cases(F_OWN, 0),
            *li32(T1, DATA), *li32(T2, BLOCK), addiu(T3, ZERO, len(copy)),
            lw(T9, 0, T1), sw(T9, 0, T2), addiu(T1, T1, 4), addiu(T2, T2, 4), addiu(T3, T3, -1), bne(T3, ZERO, -6), NOP,
            *li32(T9, BLOCK), jalr(T9), NOP,
            *li32(T2, last + 4)]
    for n, w in enumerate(after):
        code += [*li32(T1, w), sw(T1, 4 * n, T2)]
    loop = [addiu(T3, ZERO, 4), addiu(T3, T3, -1), bne(T3, ZERO, -2)]   # its slot and the return are written at run time
    code += li32(T2, LOOP + 4 * len(loop))
    for n, w in enumerate([addiu(S3, S3, 1), jr(RA), NOP]):
        code += [*li32(T1, w), sw(T1, 4 * n, T2)]
    code += [addiu(S3, ZERO, 0), jal(LOOP), NOP, sw(S3, 0x28, T0)]
    # Each call saves its return PC in t4. In each loop only jr t4 can let the scheduler end a frame. If neither
    # jump does, both counters reach zero and the final direct branch lets the test finish anyway.
    code += [addiu(S2, ZERO, 0), *li32(T9, last), jalr(T9), or_(T4, RA, ZERO)]
    code += [beq(T1, ZERO, 3), sw(T1, 0x2C, T0), jr(T4), addiu(T1, T1, -1)]
    # The second jr is in a branch's slot. Its own slot is the addiu above, below the target of the jr.
    code += [*li32(T1, CHAIN_TURNS), jal(F_OWN + 12), or_(T4, RA, ZERO)]
    code += [beq(T1, ZERO, 3), sw(T1, 0x30, T0), beq(ZERO, ZERO, -8), jr(T4), beq(ZERO, ZERO, -1), NOP]
    assert BASE + 4 * len(code) <= F_OWN
    code += [NOP] * ((F_OWN - BASE) // 4 - len(code)) + clear_routine()
    assert BASE + 4 * len(code) <= DATA
    image = bytearray(words(code))
    image += bytes(DATA - BASE - len(image)) + words(copy) + words([jal(F_OWN + 12)])   # F_OWN + 12: its plain jr ra; nop
    header = bytearray(0x1000)
    header[:7] = b'\x7fELF\x01\x01\x01'
    struct.pack_into('<HHIIIIIHHHHHH', header, 16, 2, 8, 1, BASE, 52, 0, 0, 52, 32, 2, 40, 0, 0)
    struct.pack_into('<8I', header, 52, 1, 0x1000, BASE, BASE, len(image), len(image), 7, 0x1000)   # nothing past the file's end
    struct.pack_into('<8I', header, 84, 1, 0x1000 + len(image), LOOP, LOOP, 4 * len(loop), 4 * len(loop), 7, 4)
    return bytes(header + image) + words(loop)


failures = []


def check(what, ok, detail=''):
    print('%s %s%s' % ('PASS' if ok else 'FAIL', what, ('  (' + detail + ')') if detail and not ok else ''))
    if not ok:
        failures.append(what)


def run(env, frames):
    runner = ROOT / 'build' / ('native-' + NAME) / ('ps2run.exe' if os.name == 'nt' else 'ps2run')
    e = dict(os.environ, SDL_AUDIODRIVER='dummy', PS2_PEEK='1F0000,34', PS2_EE_SPEED='100')
    for k in ('PS2_EE_LIVE', 'PS2_EE_INTERP', 'PS2_INTERP_RANGE'):
        e.pop(k, None)
    e.update(env)
    p = subprocess.run([str(runner), str(ROOT / 'games' / NAME / 'disc' / 'BOOT.ELF'), '--disc', str(WORK / 'test.iso'), '--frames', str(frames)],
                       env=e, capture_output=True, text=True, errors='replace', timeout=600)
    text = p.stdout + p.stderr
    words = []
    for line in text.splitlines():
        m = re.match(r'\[peek\] ([0-9A-F]{8}):((?: [0-9A-F]{8})+)', line)
        if m:
            words += [int(w, 16) for w in m.group(2).split()]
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

    for what, env, live in (('the build and the live translation', {'PS2_EE_LIVE': str(WORK / 'ee-live')}, True),
                            ('the interpreter', {'PS2_INTERP_RANGE': 'all'}, False)):
        text, words = run(env, 30)
        detail = ' '.join('%08X' % w for w in words) + ' / ' + text[-500:]
        check('%s: no stop' % what, 'unsupported delay slot' not in text and len(words) >= 9 and words[8] == 0x600D600D, detail)
        if live:
            check('%s: the copy was translated while it ran' % what, 'switched in' in text and '[interp]' not in text, text[-500:])
        else:
            check('%s: it ran' % what, '[interp]' in text, text[-500:])
        check('%s: the program\'s own code gives 2 1 1 1' % what, words[0:4] == EXPECTED, detail)
        check('%s: the copy gives 2 1 1 1' % what, words[4:8] == EXPECTED, detail)
        check('%s: the slot past the file\'s end ran once' % what, len(words) >= 10 and words[9] == 5, detail)
        check('%s: the unread slot of a delay loop ran every turn' % what, len(words) >= 11 and words[10] == 4, detail)
        check('%s: frame 30 falls inside the loop with jr in a delay slot' % what,
              len(words) >= 13 and 0 < words[12] < CHAIN_TURNS and 'stopped after 30 frames' in text, detail)
        text, words = run(env, 1)
        check('%s: frame 1 falls inside the plain jr loop' % what,
              len(words) >= 12 and 0 < words[11] < JR_TURNS and 'stopped after 1 frame' in text, text[-500:])

    print('%d failed' % len(failures) if failures else 'all passed')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
