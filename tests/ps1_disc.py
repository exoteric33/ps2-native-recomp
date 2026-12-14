"""No game data: a PlayStation 1 disc must stop scripts/port.sh with a plain message, a PS2 disc must still pass.

Writes made-up discs with scripts/mkiso.py and runs scripts/port.sh up to its disc step (PS2_PORT_STOP=disc):
- SYSTEM.CNF with "BOOT = cdrom:\\X;1" and no BOOT2 line (how PS1 discs say it, any case, tabs, a byte order mark),
- no SYSTEM.CNF but a PSX.EXE (the oldest PS1 discs),
- no SYSTEM.CNF and no PSX.EXE (not a game disc), no BOOT line at all, and a normal PS2 SYSTEM.CNF.
Run from the repository root: python tests/ps1_disc.py (prints "ps1 disc: 0 failed").
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
PS1 = 'This is a PlayStation 1 disc. Only PlayStation 2 games can be built.'
NO_BOOT2 = 'SYSTEM.CNF names no BOOT2 program'
NO_CNF = 'the disc has no SYSTEM.CNF'
BOM = b'\xef\xbb\xbf'
# (label, file name of the program on the disc, SYSTEM.CNF bytes or None for no SYSTEM.CNF, expected last stderr line or
# None when port.sh must get through the disc step)
CASES = [
    ('PS2 disc', 'TEST.ELF', b'BOOT2 = cdrom0:\\%s;1\r\nVER = 1.00\r\nVMODE = NTSC\r\n', None),
    ('PS1 disc', 'SLUS_007', b'BOOT = cdrom:\\%s;1\r\nTCB = 4\r\nEVENT = 10\r\nSTACK = 801FFFF0\r\n', PS1),
    ('PS1, lower case, tabs', 'SCES_021', b'boot\t=\tcdrom:\\%s;1\n', PS1),
    ('PS1, byte order mark, no spaces', 'SLES_123', BOM + b'BOOT=cdrom:%s;1\r\n', PS1),
    ('PS1, CR alone', 'SLPS_001', b'TCB = 4\rBOOT = cdrom:\\%s;1\r', PS1),
    ('PS1 without SYSTEM.CNF', 'PSX.EXE', None, PS1),
    ('no SYSTEM.CNF, no PSX.EXE', 'TEST.ELF', None, NO_CNF),
    ('no BOOT or BOOT2 line', 'TEST.ELF', b'VER = 1.00\r\nBOOTX = 1\r\n', NO_BOOT2),
    ('empty BOOT2 only', 'TEST.ELF', b'BOOT2 =\r\n', NO_BOOT2),
]
failed = 0


def check(ok, message):
    global failed
    if not ok:
        failed += 1
        print('FAIL: ' + message, file=sys.stderr)


def main():
    sys.path.insert(0, os.path.join(ROOT, 'scripts'))
    import mkiso
    work = tempfile.mkdtemp(prefix='ps1-disc-')
    source = os.path.join(ROOT, 'isos', 'autotests', 'cpu-ee-alu', 'TEST.ELF')
    program = b'\x7fELF' + bytes(60)
    if os.path.isfile(source):
        with open(source, 'rb') as f:
            program = f.read()
    env = dict(os.environ, PS2_PORT_STOP='disc')
    game = 'ps1-disc-case'
    try:
        for label, name, cnf, expect in CASES:
            elf = os.path.join(work, name)
            with open(elf, 'wb') as f:
                f.write(program)
            image = mkiso.build(elf, [], cnf if cnf is not None else b'')
            os.remove(elf)
            if cnf is None:  # mkiso always writes a SYSTEM.CNF: give its directory entry another name of the same length
                at = image.find(b'SYSTEM.CNF;1')
                image[at:at + 12] = b'SYSTEM.TXT;1'
            iso = os.path.join(work, 'case.iso')
            with open(iso, 'wb') as f:
                f.write(image)
            shutil.rmtree(os.path.join(ROOT, 'games', game), ignore_errors=True)
            run = subprocess.run(['bash', os.path.join(ROOT, 'scripts', 'port.sh'), game, iso, '--native-only'],
                                 capture_output=True, text=True, env=env)
            last = (run.stderr.strip().splitlines() or [''])[-1]
            if expect is None:
                check(run.returncode == 0 and any(l.startswith('boots ') for l in run.stdout.splitlines()),
                      '%s: port.sh stopped (%s)' % (label, last[:100]))
            else:
                check(run.returncode != 0 and last.startswith(expect), '%s: expected "%s", got "%s" (exit %d)' % (
                    label, expect, last[:100], run.returncode))
    finally:
        shutil.rmtree(os.path.join(ROOT, 'games', game), ignore_errors=True)
        shutil.rmtree(os.path.join(ROOT, 'generated', game), ignore_errors=True)
        shutil.rmtree(work, ignore_errors=True)
    print('ps1 disc: %d failed (%d cases)' % (failed, len(CASES)))
    sys.exit(1 if failed else 0)


main()
