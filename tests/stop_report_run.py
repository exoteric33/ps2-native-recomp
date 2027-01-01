#!/usr/bin/env python3
"""What the log says when a game jumps to an address without code, the real way: a tiny made-up program on a disc
image, built by port.sh and run by the runner, with no game disc.

The program copies a function to 0x00700000 (code loaded later, above the addresses of a small program), makes a few system calls and calls
one of its own functions, which calls the copied one with an object. That one calls the object's method, and the method is 0.

- With live translation (as a player has it) the copied function runs and stops at 0x00000000; the log names the load, the object and the
  callers through both pieces of code.
- Without (as port.sh explores) the program stops already at 0x00700000, an address where there is code but no translation.

Headless and silent. Run from the repository: python tests/stop_report_run.py
"""
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import exec_chain as ec
from exec_chain import A0, A1, NOP, ROOT, SYSCALL, T0, T1, T2, T3, V1, ZERO, addiu, bne, check, i_type, li32, lui, lw, port, run, sw

WORK = ROOT / 'build' / 'stop-report-test'
V0, S0, T9, SP, RA = 2, 16, 25, 29, 31
LOADED = 0x00700000


def sd(rt, off, rs): return i_type(0x3F, rs, rt, off)
def ld(rt, off, rs): return i_type(0x37, rs, rt, off)
def jal(to): return 3 << 26 | to >> 2
def jalr(rs): return rs << 21 | 31 << 11 | 9
def jr(rs): return rs << 21 | 8
def move(rd, rs): return rs << 21 | rd << 11 | 0x2D


def boot_elf():
    loaded = [addiu(SP, SP, -48), sd(RA, 32, SP), sd(S0, 16, SP), move(S0, A0), lw(V1, 4, S0), lw(V0, 12, V1), jalr(V0), move(A0, S0),
              ld(RA, 32, SP), ld(S0, 16, SP), jr(RA), addiu(SP, SP, 48)]
    inner = [addiu(SP, SP, -32), sd(RA, 16, SP), lui(T9, LOADED >> 16), jalr(T9), NOP, ld(RA, 16, SP), jr(RA), addiu(SP, SP, 32)]
    main = [lui(SP, 0x01F0), *li32(T0, 0x00100800), lui(T1, LOADED >> 16), addiu(T2, ZERO, len(loaded)),
            lw(T3, 0, T0), sw(T3, 0, T1), addiu(T0, T0, 4), addiu(T1, T1, 4), addiu(T2, T2, -1), bne(T2, ZERO, -6), NOP,
            addiu(A0, ZERO, 0), addiu(V1, ZERO, 0x64), SYSCALL, addiu(A0, ZERO, 2), addiu(V1, ZERO, 0x64), SYSCALL,
            addiu(V1, ZERO, 0x2F), SYSCALL, *li32(A0, 0x00100700), addiu(A1, ZERO, 0), jal(0x00100200), NOP,
            addiu(V1, ZERO, 4), SYSCALL, NOP, i_type(4, 0, 0, -1), NOP]
    pack = lambda words: b''.join(struct.pack('<I', w) for w in words)
    return ec.elf(main, {0x00100200: pack(inner), 0x00100700: pack([1, 0x00100740, 2, 3]), 0x00100740: pack([0x11, 0x22, 0x33, 0, 0x44]), 0x00100800: pack(loaded)})


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    shutil.rmtree(ROOT / 'games' / 'stop-report', ignore_errors=True)
    WORK.mkdir(parents=True)
    ec.WORK = WORK
    (WORK / 'BOOT.ELF').write_bytes(boot_elf())
    iso = WORK / 'stop.iso'
    subprocess.run([sys.executable, 'scripts/mkiso.py', str(iso), str(WORK / 'BOOT.ELF')], cwd=ROOT, check=True, capture_output=True)
    code, log = port('stop-report', iso, '--no-explore')
    check('port.sh builds the image', code == 0, log[-600:])
    if code:
        return 1

    text, _ = run('stop-report', 'BOOT.ELF', iso, '--frames', '60', '--game-dir', str(ROOT / 'games' / 'stop-report'), env={'PS2_EE_LIVE': str(WORK / 'ee-live')})
    (WORK / 'live.log').write_text(text)
    print('\n'.join(l for l in text.splitlines() if re.match(r'\[(ee|thread)\]', l)))
    check('live: the stop line is as it was', re.search(r'(?m)^\[ee\] no translated code at 0x00000000 \(ra 0x00700020\)$', text), text[-600:])
    check('live: the halted line is as it was', re.search(r'(?m)^\[ee\] halted: missing code at 0x00000000 \(ra 0x00700020\)$', text))
    check('live: the jump', '[ee] the jump: 0x00700018 jalr v0; ra is from this jump' in text)
    check('live: the load', 'v0 was set at 0x00700014 by lw v0, 12(v1), from 0x0010074C, where now stands 00000000, the address of the jump' in text)
    check('live: the object', 'v1 was set at 0x00700010 by lw v1, 4(s0), from 0x00100704, where now stands 00100740' in text)
    check('live: the object is the argument', 'in the caller a0 was not set between 0x0010020C and 0x00100200, the start of the function' in text)
    check('live: the callers', 'callers: 0x00700018 in 0x00700000 < 0x00100214 in 0x00100200 < ' in text)
    check('live: the system calls', re.search(r'last system calls .*FlushCache\(64\).*GetThreadId\(2F\)', text))
    check('live: the thread list has the address in the program', re.search(r'(?m)^\[thread\]   stack:.* 00100214', text))

    text, _ = run('stop-report', 'BOOT.ELF', iso, '--frames', '60', '--game-dir', str(ROOT / 'games' / 'stop-report'))
    (WORK / 'plain.log').write_text(text)
    check('plain: it stops at the copied function', '[ee] no translated code at 0x00700000 (ra 0x00100214)' in text, text[-600:])
    check('plain: the jump', '[ee] the jump: 0x0010020C jalr t9; ra is from this jump' in text)
    check('plain: the address is a constant', 't9 was set at 0x00100208 by lui t9, 0x70, a constant' in text)
    check('plain: there is something at the address', 'something stands there' in text)

    print('%d failed' % len(ec.failures) if ec.failures else 'all passed')
    return 1 if ec.failures else 0


if __name__ == '__main__':
    sys.exit(main())
