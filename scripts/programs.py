#!/usr/bin/env python3
"""Programs a game starts with LoadExecPS2, for port.sh's exploring rounds.

  programs.py fetch <image> <game dir> <explore.log> [<misses.txt>]

The runner logs "[exec] started cdrom0:\\MAIN.ELF;1 as program prog_MAIN_ELF ..." when the program it runs starts another one from the
disc. For each such program this extracts the file into <game dir>/programs/ (named by its file name; eerecomp --programs translates
everything there as a module at its own base) and prints "new program <name>" for one that was not there yet. A miss the run recorded as a
plain address inside a started program's code (no module of it served yet, so the runner could not name it) is rewritten in misses.txt as
<module>:<offset>, the entry point form eerecomp reads for that module; an exploring run stops at its first miss, so a run that started
a program and then missed, missed in that program.
"""

import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import disc  # noqa: E402  (scripts/disc.py, beside this file)

STARTED = re.compile(r'^\[exec\] started (\S+) as program (prog_[A-Za-z0-9_]+) ')


def module_name(path):
    """The runner's name for a program on the disc (runtime/src/system.cpp, program_module_name)."""
    name = re.split(r'[:\\/]', path)[-1].split(';')[0].upper()
    return 'prog_' + ''.join(ch if ch.isalnum() and ch.isascii() else '_' for ch in name)


def disc_path(path):
    """cdrom0:\\DATA\\MAIN.ELF;1 -> DATA/MAIN.ELF, the form disc.py lists; None for a name that is not a plain disc path."""
    device, colon, rest = path.partition(':')
    if not colon or device.upper() not in ('CDROM0', 'CDROM'):
        return None
    rest = rest.split(';')[0].replace('\\', '/').lstrip('/')
    if not rest or any(ch in rest for ch in '*?[]') or '..' in rest.split('/'):
        return None
    return rest.upper()


def code_range(elf):
    """[base, end) of the executable segments with code in the file, as eerecomp's analysis takes them (recomp/elf.cpp, analysis.cpp)."""
    if len(elf) < 52 or elf[:4] != b'\x7fELF':
        return None
    phoff, = struct.unpack_from('<I', elf, 28)
    phentsize, phnum = struct.unpack_from('<HH', elf, 42)
    base, end = None, None
    for i in range(phnum):
        ph = phoff + i * phentsize
        if ph + 32 > len(elf):
            break
        kind, offset, vaddr, _, filesz, memsz, flags = struct.unpack_from('<7I', elf, ph)
        if kind != 1 or not flags & 1 or vaddr >= 0x02000000 or not filesz or not any(elf[offset:offset + filesz]):
            continue
        base = vaddr & ~3 if base is None else min(base, vaddr & ~3)
        end = vaddr + memsz if end is None else max(end, vaddr + memsz)
    return None if base is None else (base, end & ~3)


def fetch(image_path, game, log, misses):
    started = []
    with open(log, encoding='utf-8', errors='replace') as f:
        for line in f:
            m = STARTED.match(line)
            if m and m.group(2) not in [s[1] for s in started]:
                started.append((m.group(1), m.group(2)))
    if not started:
        return
    folder = os.path.join(game, 'programs')
    os.makedirs(folder, exist_ok=True)
    image = disc.Image(image_path)
    files = {path.upper(): entry for entry in image.files() for path in [entry[0]]}
    ranges = {}
    for path, name in started:
        inside = disc_path(path)
        entry = files.get(inside) if inside else None
        if entry is None:
            print('program %s: %s is not on the disc' % (name, path))
            continue
        target = os.path.join(folder, inside.split('/')[-1])
        if not os.path.exists(target):
            image.copy(entry, target)
            print('new program %s (%s, %d bytes)' % (name, path, os.path.getsize(target)))
        with open(target, 'rb') as f:
            found = code_range(f.read())
        if found:
            ranges[name] = found
    if not misses or not os.path.exists(misses):
        return
    tokens = open(misses).read().split()
    out = []
    for token in tokens:
        if ':' not in token:
            at = int(token, 16)
            for name, (base, end) in ranges.items():
                if base <= at < end:
                    token = '%s:%x' % (name, at - base)
                    print('miss 0x%08X is in program %s' % (at, name))
                    break
        out.append(token)
    with open(misses, 'w', newline='\n') as f:
        f.write(''.join(t + '\n' for t in out))


def main():
    if len(sys.argv) < 5 or sys.argv[1] != 'fetch':
        sys.exit(__doc__)
    fetch(sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5] if len(sys.argv) > 5 else None)


if __name__ == '__main__':
    sys.stdout.reconfigure(newline='\n')
    main()
