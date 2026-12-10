#!/usr/bin/env python3
"""scripts/vu1_elf.py (#183): VU1 programs from the overlay table of a boot ELF.

No game data: the ELFs are made up here. One has a .DVP.ovlytab with four rows, its .DVP.overlay.* sections all zeros (as in some
games) and the code in the loaded segment behind an MPG command each:
  A at VU 0x0000, 11 pairs: an IBNE to 0x18, an E bit at 0x18, a BAL at 0x30, an E bit at 0x48 (whose next block would be outside);
  B at VU 0x0100, its MPG says 0x0108: not taken;
  C at VU 0x0000 too, 2 pairs: an alternative to A that the game would swap in;
  D at VU 0x0800, 256 pairs (MPG NUM 0), a B back to its start at 0x7F0.
The checks:
  1. the entries: A at 0x00 (start, BAL target), 0x18 (branch target), 0x28 (after the E bit), 0x40 (where the BAL returns); C at
     0x00; D at 0x800 (start and branch target); nothing outside an overlay, nothing for B;
  2. the images: one per overlay; A and C each with D around it, D with A (the first of the alternatives A and C in the table), the
     code taken from the segment, not from the zero sections;
  3. a second run writes nothing and leaves the file times as they were; a file that is no candidate any more is deleted;
  4. an ELF without the table: one line that says so, no folder; given a folder of an earlier run, its candidates are removed;
  5. an ELF whose headers can't be read (cut off before its section headers; only the 4-byte magic): the same line, with the
     reason, and exit status 0 (port.sh runs with set -e).

Run from the repository root: python tests/vu1_elf.py
"""
from pathlib import Path
import os
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / 'scripts' / 'vu1_elf.py'
NOP_LO, NOP_HI, E_BIT = 0x8000033C, 0x000002FF, 0x40000000


def branch(op, frm, to):
    return (op << 25) | (((to - frm - 8) // 8) & 0x7FF)


def code(pairs):
    return b''.join(struct.pack('<II', lo, hi) for lo, hi in pairs)


A = code([(NOP_LO, NOP_HI), ((0x29 << 25) | branch(0, 0x08, 0x18), NOP_HI), (NOP_LO, NOP_HI), (NOP_LO, NOP_HI | E_BIT), (NOP_LO, NOP_HI),
          (NOP_LO, NOP_HI), ((0x21 << 25) | branch(0, 0x30, 0x00), NOP_HI), (NOP_LO, NOP_HI), (NOP_LO, NOP_HI), (NOP_LO, NOP_HI | E_BIT),
          (NOP_LO, NOP_HI)])
B = code([(NOP_LO, NOP_HI | E_BIT), (NOP_LO, NOP_HI)])
C = code([((0x40 << 25) | 0x30, NOP_HI | E_BIT), (NOP_LO, NOP_HI)])  # IADD vi0, vi0, vi0
D = code([(NOP_LO, NOP_HI)] * 254 + [((0x20 << 25) | branch(0, 0x800 + 0x7F0, 0x800), NOP_HI), (NOP_LO, NOP_HI)])


def mpg(num, vu):
    return struct.pack('<I', (0x4A << 24) | ((num & 0xFF) << 16) | (vu // 8))


def elf(rows):
    """rows: (name, VU address, code, MPG word). The code sits in one loaded segment at 0x100000, each behind its MPG word."""
    base, segment, table, strings = 0x100000, b'', b'', b'\0'
    sections = [('.shstrtab', b'')]
    for name, vu, body, command in rows:
        segment += command
        source = base + len(segment)
        segment += body
        table += struct.pack('<III', len(strings), source, vu)
        strings += name.encode() + b'\0'
        sections.append((name, bytes(len(body))))  # the named section is all zeros
    if rows:
        sections += [('.DVP.ovlytab', table), ('.DVP.ovlystrtab', strings)]
    names = b'\0' + b''.join(n.encode() + b'\0' for n, _ in sections)
    sections[0] = ('.shstrtab', names)
    blob, offsets = bytearray(52 + 32), []
    seg_offset = len(blob)
    blob += segment
    for _, data in sections:
        offsets.append(len(blob))
        blob += data
    shoff = len(blob)
    blob += bytes(40)  # the null section
    at = 1
    for (n, data), offset in zip(sections, offsets):
        blob += struct.pack('<10I', names.index(n.encode() + b'\0'), 3 if n == '.shstrtab' else 1, 0, 0, offset, len(data), 0, 0, 1, 0)
    struct.pack_into('<4s5B7x', blob, 0, b'\x7fELF', 1, 1, 1, 0, 0)
    struct.pack_into('<HHIIIIIHHHHHH', blob, 16, 2, 8, 1, base, 52, shoff, 0, 52, 32, 1, 40, len(sections) + 1, 1)
    struct.pack_into('<8I', blob, 52, 1, seg_offset, base, base, len(segment), len(segment), 7, 16)
    return bytes(blob)


def run(path, folder):
    return subprocess.run([sys.executable, str(SCRIPT), str(path), str(folder)], capture_output=True, text=True, check=True).stdout.strip()


failures = 0


def check(ok, what):
    global failures
    print(('ok   ' if ok else 'FAIL ') + what)
    failures += not ok


with tempfile.TemporaryDirectory(prefix='vu1-elf-') as tmp:
    tmp = Path(tmp)
    rows = [('.DVP.overlay.a', 0x0000, A, mpg(len(A) // 8, 0x0000)), ('.DVP.overlay.b', 0x0100, B, mpg(len(B) // 8, 0x0108)),
            ('.DVP.overlay.c', 0x0000, C, mpg(len(C) // 8, 0x0000)), ('.DVP.overlay.d', 0x0800, D, mpg(0, 0x0800))]
    (tmp / 'game.elf').write_bytes(elf(rows))
    folder = tmp / 'vu1-elf'
    said = run(tmp / 'game.elf', folder)
    files = sorted(folder.iterdir())
    got = {}
    for f in files:
        entry = int(f.stem.split('_')[1], 16)
        got.setdefault(entry, []).append(f.read_bytes())
    check(said == '3 VU1 overlays in the boot ELF, 6 candidate programs (6 written, 0 as before)', f'one line: {said!r}')
    check(sorted(got) == [0x00, 0x18, 0x28, 0x40, 0x800], f'entries {sorted(hex(e) for e in got)}')
    check(len(got[0x18]) == len(got[0x28]) == len(got[0x40]) == 1 and len(got[0x00]) == 2 and len(got[0x800]) == 1, 'one image per overlay')
    image = got[0x18][0]
    check(image[:len(A)] == A and image[0x800:0x1000] == D and len(image) == 16384, 'A with D around it, from the segment')
    check(sorted(i[:len(C)] == C for i in got[0x00]) == [False, True] and all(i[0x800:0x1000] == D for i in got[0x00]),
          'one image at 0x0000 is C, both with D')
    check(got[0x800][0][:len(A)] == A and got[0x800][0][0x800:0x1000] == D, 'D with A, not C, at 0x0000')
    check(not any(i[0x100:0x110] == B for imgs in got.values() for i in imgs), 'B (wrong MPG address) not placed')
    times = {f.name: f.stat().st_mtime_ns for f in files}
    time.sleep(0.05)
    (folder / '00000000000000FF_0100.bin').write_bytes(bytes(16384))
    said = run(tmp / 'game.elf', folder)
    check(said.endswith('(0 written, 6 as before)'), f'second run: {said!r}')
    check({f.name: f.stat().st_mtime_ns for f in folder.iterdir()} == times, 'the same files with the same times, the stale one gone')

    (tmp / 'plain.elf').write_bytes(elf([]))
    plain = tmp / 'plain'
    said = run(tmp / 'plain.elf', plain)
    check(said == 'no VU1 overlay table in the boot ELF' and not plain.exists(), f'an ELF without the table: {said!r}, no folder')
    said = run(tmp / 'plain.elf', folder)
    check(said == 'no VU1 overlay table in the boot ELF' and not any(folder.iterdir()), 'the candidates of an earlier run are removed')

    good = elf(rows)
    for name, data in (('cut.elf', good[:struct.unpack_from('<I', good, 0x20)[0] + 8]), ('magic.elf', b'\x7fELF')):
        (tmp / name).write_bytes(data)
        broken = tmp / ('out-' + name)
        said = run(tmp / name, broken)
        check(said == 'no VU1 overlay table in the boot ELF (its headers could not be read)' and not broken.exists(),
              f'{name}: {said!r}, no folder, exit status 0')

print('all passed' if not failures else f'{failures} failed')
sys.exit(1 if failures else 0)
