#!/usr/bin/env python3
"""Building a game again after an update (issue #317): port.sh must not compile C++ that an older version of the tools left behind.

The first exploring build of port.sh compiled the vu1_*.cpp of the last build; only the step after exploring wrote them again. When an
update changed the runtime functions those files call, the build stopped with "use of undeclared identifier" and never got further.

No game data: a program of a few instructions that only loops, on a disc image made with scripts/mkiso.py, and one made-up vector program
as its recording. The folder generated/port-stale gets files that no compiler accepts, in the places an older build would have left them:
the file of a recorded vector program, the file of one that is gone, the table, units of the main program and of modules that are gone.
port.sh with its exploring step has to build and run the program all the same, and to leave none of them there. Headless and silent; needs
what port.sh needs. Run: python tests/port_stale.py
"""
import os
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NAME = 'port-stale'
WORK = ROOT / 'build' / 'port-stale-test'
GAME, GENERATED, NATIVE = ROOT / 'games' / NAME, ROOT / 'generated' / NAME, ROOT / 'build' / ('native-' + NAME)
STALE = '#error left behind by an older version\n'


def loop_elf():
    """beq zero, zero, -1; nop at 0x00100000, one executable segment."""
    base, code = 0x00100000, struct.pack('<4I', 0x1000FFFF, 0, 0, 0)
    header = bytearray(0x1000)
    header[:7] = b'\x7fELF\x01\x01\x01'
    struct.pack_into('<HHIIIIIHHHHHH', header, 16, 2, 8, 1, base, 52, 0, 0, 52, 32, 1, 40, 0, 0)
    struct.pack_into('<8I', header, 52, 1, 0x1000, base, base, len(code), len(code) + 0x100, 7, 0x1000)
    return bytes(header) + code


def vector_program():
    """IADDIU vi02, vi00, 5 (a constant vurecomp takes for a possible jump target, so it makes two programs), then the end (E bit) and its delay slot, in 16 KiB of code memory."""
    nop_upper, nop_lower = 0x000002FF, 0x8000033C
    image = bytearray(16384)
    struct.pack_into('<6I', image, 0, (0x08 << 25) | (2 << 16) | 5, nop_upper, nop_lower, nop_upper | 0x40000000, nop_lower, nop_upper)
    return bytes(image)


def main():
    for folder in (WORK, GAME, GENERATED, NATIVE):
        shutil.rmtree(folder, ignore_errors=True)
    for folder in (WORK, GAME / 'vu1', GENERATED):
        folder.mkdir(parents=True)
    (WORK / 'BOOT.ELF').write_bytes(loop_elf())
    subprocess.run([sys.executable, 'scripts/mkiso.py', str(WORK / 'test.iso'), str(WORK / 'BOOT.ELF')], cwd=ROOT, check=True, capture_output=True)
    (GAME / 'vu1' / '0000000000000001_0000.bin').write_bytes(vector_program())  # vurecomp works the key out itself
    planted = ['vu1_000.cpp', 'vu1_057.cpp', 'vu1_table.cpp', 'unit_0777.cpp', 'm_prog_GONE_ELF_unit_0000.cpp', 'table.cpp', 'units.hpp']
    for name in planted:
        (GENERATED / name).write_text(STALE)

    log = WORK / 'port.log'
    began = time.monotonic()
    with open(log, 'w') as out:
        code = subprocess.run([shutil.which('bash') or 'bash', 'scripts/port.sh', NAME, str(WORK / 'test.iso'), '--native-only', '--frames', '10', '--rounds', '1'],
                              cwd=ROOT, stdout=out, stderr=subprocess.STDOUT, env=dict(os.environ, SDL_AUDIODRIVER='dummy')).returncode
    text = log.read_text(errors='replace')
    left = [n for n in planted if (GENERATED / n).exists() and (GENERATED / n).read_text(errors='replace') == STALE]
    checks = [
        ('port.sh gets through its exploring step and builds', code == 0),
        ('the exploring run ran the program', 'round 1: frame limit reached' in text),
        ('the recorded vector program is in the build', '2 VU programs, 1 of them jump targets' in text),
        ('no file of the older version is left', not left),
    ]
    for what, ok in checks:
        print('%s  %s' % ('PASS' if ok else 'FAIL', what))
    print('%.0f s' % (time.monotonic() - began))
    if all(ok for _, ok in checks):
        return 0
    if left:
        print('left: ' + ', '.join(left))
    print('\n'.join(line[:200] for line in text.splitlines()[-25:]))
    return 1


if __name__ == '__main__':
    sys.exit(main())
