#!/usr/bin/env python3
"""A program that starts another one: LoadExecPS2 and ExecPS2, with no game disc.

Three tiny programs, written here instruction by instruction, go onto two disc images made with scripts/mkiso.py:

- BOOT.ELF writes a marker at 0x00180000 and calls LoadExecPS2("cdrom0:\\SECOND.ELF;1", 1, {"hello"}).
- SECOND.ELF lies at the same address as BOOT.ELF (0x00100000). It stores its argc, the first letters of argv[0] and argv[1], a magic word
  and the marker (LoadExecPS2 clears user memory, so 0) at 0x001F0000, then counts up at 0x001F0014 for ever.
- XBOOT.ELF copies a block of code from its data to 0x00300000 and calls ExecPS2(0x00300000, 0, 1, {"xarg"}); the block stores argc, the
  first letter of argv[0] and a magic word at 0x001F0000 and ends with Exit.

port.sh builds the first image with its exploring rounds: the first run starts SECOND.ELF, misses its code (the boot program's translation
is off then) and port.sh adds SECOND.ELF to the build as a module; the last build runs it translated. A save state taken in SECOND.ELF is
loaded in a new run, which must go on in SECOND.ELF. The second image is built without exploring and runs the copied block in the
interpreter (PS2_INTERP_RANGE=300000,310000). Headless and silent. Run from the repository: python tests/exec_chain.py
"""
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / 'build' / 'exec-chain-test'

ZERO, V1, A0, A1, A2, A3, T0, T1, T2, T3 = 0, 3, 4, 5, 6, 7, 8, 9, 10, 11


def i_type(op, rs, rt, imm):
    return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def lui(rt, imm): return i_type(0x0F, 0, rt, imm)
def ori(rt, rs, imm): return i_type(0x0D, rs, rt, imm)
def addiu(rt, rs, imm): return i_type(0x09, rs, rt, imm)
def sw(rt, off, rs): return i_type(0x2B, rs, rt, off)
def lw(rt, off, rs): return i_type(0x23, rs, rt, off)
def lbu(rt, off, rs): return i_type(0x24, rs, rt, off)
def bne(rs, rt, off): return i_type(0x05, rs, rt, off)
def beq(rs, rt, off): return i_type(0x04, rs, rt, off)


SYSCALL, NOP = 0x0000000C, 0


def li32(reg, value):
    return [lui(reg, value >> 16), ori(reg, reg, value & 0xFFFF)]


def elf(code, data, base=0x00100000):
    """One loadable, executable segment at `base`: the code words, then `data` ({address: bytes}) at their addresses."""
    image = bytearray(b''.join(struct.pack('<I', w) for w in code))
    for at, blob in data.items():
        off = at - base
        image.extend(bytes(max(0, off + len(blob) - len(image))))
        image[off:off + len(blob)] = blob
    header = bytearray(0x1000)
    header[:7] = b'\x7fELF\x01\x01\x01'
    struct.pack_into('<HHIIIIIHHHHHH', header, 16, 2, 8, 1, base, 52, 0, 0, 52, 32, 1, 40, 0, 0)
    struct.pack_into('<8I', header, 52, 1, 0x1000, base, base, len(image), len(image) + 0x100, 7, 0x1000)
    return bytes(header + image)


def failure_exit():
    # LoadExecPS2 or ExecPS2 came back: 0xDEADDEAD at 0x001F0018, Exit
    return [lui(T0, 0x001F), *li32(T1, 0xDEADDEAD), sw(T1, 0x18, T0), addiu(V1, ZERO, 4), SYSCALL, NOP, beq(ZERO, ZERO, -1), NOP]


def boot_elf():
    code = [lui(T0, 0x0018), *li32(T1, 0xB007B007), sw(T1, 0, T0),
            *li32(A0, 0x00100400), addiu(A1, ZERO, 1), *li32(A2, 0x00100440), addiu(V1, ZERO, 6), SYSCALL, NOP, *failure_exit()]
    return elf(code, {0x00100400: b'cdrom0:\\SECOND.ELF;1\0', 0x00100440: struct.pack('<II', 0x00100450, 0), 0x00100450: b'hello\0'})


def second_elf():
    code = [lui(T0, 0x001F), sw(A0, 0, T0), lw(T1, 0, A1), lbu(T2, 0, T1), sw(T2, 4, T0), lw(T1, 4, A1), lbu(T2, 0, T1), sw(T2, 8, T0),
            *li32(T1, 0x5EC0D0E1), sw(T1, 12, T0), lui(T3, 0x0018), lw(T2, 0, T3), sw(T2, 16, T0),
            # count for ever at 0x001F0014
            lw(T2, 20, T0), addiu(T2, T2, 1), sw(T2, 20, T0), beq(ZERO, ZERO, -4), NOP]
    return elf(code, {})


def xboot_elf():
    block = [lui(T0, 0x001F), sw(A0, 0, T0), lw(T1, 0, A1), lbu(T2, 0, T1), sw(T2, 4, T0), *li32(T1, 0xE7EC0007), sw(T1, 12, T0),
             addiu(V1, ZERO, 4), SYSCALL, NOP, beq(ZERO, ZERO, -1), NOP]
    code = [*li32(T0, 0x00100800), lui(T1, 0x0030), addiu(T2, ZERO, len(block)),
            lw(T3, 0, T0), sw(T3, 0, T1), addiu(T0, T0, 4), addiu(T1, T1, 4), addiu(T2, T2, -1), bne(T2, ZERO, -6), NOP,
            lui(A0, 0x0030), addiu(A1, ZERO, 0), addiu(A2, ZERO, 1), *li32(A3, 0x00100440), addiu(V1, ZERO, 7), SYSCALL, NOP, *failure_exit()]
    return elf(code, {0x00100440: struct.pack('<II', 0x00100450, 0), 0x00100450: b'xarg\0',
                      0x00100800: b''.join(struct.pack('<I', w) for w in block)})


failures = []


def check(what, ok, detail=''):
    print('%s %s%s' % ('PASS' if ok else 'FAIL', what, ('  (' + detail + ')') if detail and not ok else ''))
    if not ok:
        failures.append(what)


def bash():
    return shutil.which('bash') or 'bash'


def port(name, iso, *extra):
    log = WORK / ('port-%s.log' % name)
    with open(log, 'w') as out:
        code = subprocess.run([bash(), 'scripts/port.sh', name, str(iso), '--native-only', *extra], cwd=ROOT, stdout=out, stderr=subprocess.STDOUT).returncode
    return code, log.read_text(errors='replace')


def run(name, *args, env=None):
    runner = ROOT / 'build' / ('native-' + name) / ('ps2run.exe' if os.name == 'nt' else 'ps2run')
    e = dict(os.environ, SDL_AUDIODRIVER='dummy', PS2_PEEK='1F0000,20')
    e.pop('PS2_EE_LIVE', None)
    e.update(env or {})
    p = subprocess.run([str(runner), str(ROOT / 'games' / name / 'disc' / args[0]), '--disc', str(args[1]), *args[2:]], env=e,
                       capture_output=True, text=True, errors='replace', timeout=600)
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
    for name, blob in (('BOOT.ELF', boot_elf()), ('SECOND.ELF', second_elf()), ('XBOOT.ELF', xboot_elf())):
        (WORK / name).write_bytes(blob)
    py = sys.executable
    subprocess.run([py, 'scripts/mkiso.py', str(WORK / 'load.iso'), str(WORK / 'BOOT.ELF'), str(WORK / 'SECOND.ELF')], cwd=ROOT, check=True, capture_output=True)
    subprocess.run([py, 'scripts/mkiso.py', str(WORK / 'entry.iso'), str(WORK / 'XBOOT.ELF')], cwd=ROOT, check=True, capture_output=True)
    for name in ('exec-chain-load', 'exec-chain-live', 'exec-chain-entry'):
        shutil.rmtree(ROOT / 'games' / name, ignore_errors=True)

    # LoadExecPS2, through port.sh's exploring rounds
    code, log = port('exec-chain-load', WORK / 'load.iso', '--frames', '60', '--rounds', '4')
    check('port.sh builds the LoadExecPS2 image', code == 0, log[-400:])
    check('an exploring round saw the program started and took it in', '1 new programs it started' in log and (ROOT / 'games' / 'exec-chain-load' / 'programs' / 'SECOND.ELF').exists(), log[-600:])
    check('the miss in it became an entry of its module', 'miss 0x00100000 is in program prog_SECOND_ELF' in log)
    entries = (ROOT / 'games' / 'exec-chain-load' / 'entries.txt').read_text()
    check('entries.txt names no address of the started program as the boot program\'s', '100000' not in entries.split(), entries)
    state = WORK / 'second.state'
    text, words = run('exec-chain-load', 'BOOT.ELF', WORK / 'load.iso', '--frames', '60', '--save-state', '30:%s' % state)
    check('the runner starts SECOND.ELF', '[exec] started cdrom0:\\SECOND.ELF;1 as program prog_SECOND_ELF' in text, text[-600:])
    check('SECOND.ELF runs from the build (no missed code, no interpreter)', 'no translated code' not in text and '[interp]' not in text, text[-600:])
    ok = len(words) >= 6 and words[0] == 2 and words[1] == ord('c') and words[2] == ord('h') and words[3] == 0x5EC0D0E1 and words[4] == 0 and words[5] > 0
    check('SECOND.ELF got argc 2, argv "cdrom0:..." and "hello", cleared memory, and keeps running', ok, ' '.join('%08X' % w for w in words))
    check('the boot program did not run again', text.count('[exec] started') == 1)
    check('the save state was written', state.exists())
    if state.exists():
        text2, words2 = run('exec-chain-load', 'BOOT.ELF', WORK / 'load.iso', '--load-state', str(state), '--frames', '90')
        check('a state saved in SECOND.ELF loads back into SECOND.ELF', 'the state was saved in a program the boot program started' in text2 and '[exec] started' not in text2, text2[-600:])
        check('it goes on counting there', len(words2) >= 6 and len(words) >= 6 and words2[3] == 0x5EC0D0E1 and words2[5] > words[5], ' '.join('%08X' % w for w in words2))

    # The same image built without exploring: SECOND.ELF is not in the build, and the live translation (a C++ compiler on the PATH) makes
    # it in the background. Finish the cache write after the run. Its entry goes to entries.txt under its module name, a copy of it to programs\.
    code, log = port('exec-chain-live', WORK / 'load.iso', '--no-explore')
    check('port.sh builds the image without exploring', code == 0, log[-400:])
    game = ROOT / 'games' / 'exec-chain-live'
    text, words = run('exec-chain-live', 'BOOT.ELF', WORK / 'load.iso', '--frames', '60', '--game-dir', str(game), env={'PS2_EE_LIVE': str(WORK / 'ee-live'), 'PS2_EE_LIVE_DRAIN': '1'})
    ok = len(words) >= 6 and words[0] == 2 and words[3] == 0x5EC0D0E1 and words[4] == 0 and words[5] > 0
    check('SECOND.ELF runs from a live translation', ok and 'switched in' in text, ' '.join('%08X' % w for w in words) + ' / ' + text[-600:])
    entries = (game / 'entries.txt').read_text().split()
    check('the live translation names its entry under the module', 'prog_SECOND_ELF:0' in entries and '100000' not in entries, ' '.join(entries))
    check('the runner kept a copy of SECOND.ELF for the next build', (game / 'programs' / 'SECOND.ELF').exists())

    # ExecPS2 of code the program copied into memory: not in the build, so the interpreter runs it (PS2_INTERP_RANGE)
    code, log = port('exec-chain-entry', WORK / 'entry.iso', '--no-explore')
    check('port.sh builds the ExecPS2 image', code == 0, log[-400:])
    text, words = run('exec-chain-entry', 'XBOOT.ELF', WORK / 'entry.iso', '--frames', '60', env={'PS2_INTERP_RANGE': '300000,310000'})
    check('ExecPS2 starts the copied code', '[exec] ExecPS2 starts the code at 0x00300000' in text, text[-600:])
    ok = len(words) >= 4 and words[0] == 1 and words[1] == ord('x') and words[3] == 0xE7EC0007 and 'stopped after' in text and ': Exit' in text
    check('it got argc 1 and argv "xarg" and ended with Exit', ok, ' '.join('%08X' % w for w in words) + ' / ' + text[-300:])

    print('%d failed' % len(failures) if failures else 'all passed')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
