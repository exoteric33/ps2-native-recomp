#!/usr/bin/env python3
"""VU1 programs from the boot ELF, for vurecomp to compile before the game first runs them (#183).

Many boot ELFs carry the linker's overlay table: .DVP.ovlytab, 12-byte rows (name in .DVP.ovlystrtab, EE source address, VU
address), the named .DVP.overlay.* section giving the length. Some rows are VU1 microprograms that the game uploads with an MPG
command later. The bytes are taken from the loaded segment at the EE source address, not from the named section (in some games the
section is all zeros), and a row is kept only when the MPG command in front of them matches: opcode 0x4A, a size of (NUM, or 256
for 0) x 8 bytes equal to the section's, and IMM x 8 equal to the VU address.

Each kept overlay goes into a 16 KiB image of VU1 code memory at its address, with the overlays that do not overlap it around it: a
program often runs on into the next overlay, and its key (program_key_moved) covers all the code it can reach. Overlays that overlap
each other are alternatives the game swaps in; each one is placed in turn (at most kImages images per overlay).

The entries are only those the code itself gives a reason for:
  - the first pair of the overlay;
  - the pair after the delay slot of an E bit, of a B and of a JR (where the next block starts);
  - the return address of a BAL or JALR (the runner records the target of a JR as a program);
  - the targets of branches inside the overlay.
A candidate the game never runs costs only build time: the runner uses a compiled program only when the code reachable from where
it starts gives the same key.

The candidates are written as the runner writes its recordings (<key>_<entry>.bin, the 16 KiB image), into their own folder that
port.sh hands to vurecomp with --vu1-dir. vurecomp works the key out from the code, so the name holds a counter in its place. A file
that is already there with the same bytes is left alone, because vurecomp orders programs by the time of their file and a build
compiles again only the files whose text changed (#112). Files of an earlier run that are not candidates any more are deleted.

Usage: python3 scripts/vu1_elf.py <ELF> <folder>    (prints one line; an ELF without the table makes no folder)
"""
import os
import struct
import sys

kImages = 16  # at most this many images (choices of alternatives around it) per overlay
kBranches = (0x20, 0x21, 0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F)  # B, BAL, IBEQ, IBNE, IBLTZ, IBGTZ, IBLEZ, IBGEZ


def overlays(data):
    """The rows of .DVP.ovlytab whose MPG command matches: (VU address, code)."""
    if data[:4] != b'\x7fELF' or data[4] != 1 or data[5] != 1:
        return []
    shoff, = struct.unpack_from('<I', data, 0x20)
    phoff, = struct.unpack_from('<I', data, 0x1C)
    phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from('<HHHHH', data, 0x2A)
    if not shoff or shstrndx >= shnum:
        return []
    sections = [struct.unpack_from('<10I', data, shoff + i * shentsize) for i in range(shnum)]
    text = lambda at: data[at: data.index(b'\0', at)].decode('latin-1') if at < len(data) else ''
    by_name = {text(sections[shstrndx][4] + s[0]): s for s in sections}
    table, strings = by_name.get('.DVP.ovlytab'), by_name.get('.DVP.ovlystrtab')
    if not table or not strings:
        return []
    segments = [struct.unpack_from('<8I', data, phoff + i * phentsize) for i in range(phnum)]

    def loaded(address, size):
        for kind, offset, vaddr, _, filesz, _, _, _ in segments:
            if kind == 1 and vaddr <= address and address + size <= vaddr + filesz:
                return data[offset + address - vaddr: offset + address - vaddr + size]
        return None

    out = []
    for row in range(table[5] // 12):
        name_at, source, vu = struct.unpack_from('<III', data, table[4] + row * 12)
        section = by_name.get(text(strings[4] + name_at))
        if not section or not section[5] or section[5] % 8 or vu % 8 or vu + section[5] > 16384:
            continue
        size = section[5]
        mpg, code = loaded(source - 4, 4), loaded(source, size)
        if not mpg or not code:
            continue
        command, = struct.unpack('<I', mpg)
        if (command >> 24) & 0x7F == 0x4A and ((command >> 16) & 0xFF or 256) * 8 == size and (command & 0xFFFF) * 8 == vu:
            out.append((vu, code))
    return out


def entries(vu, code):
    found = {vu}
    for at in range(0, len(code), 8):
        lower, upper = struct.unpack_from('<II', code, at)
        pc = vu + at
        if upper & 0x40000000:
            found.add(pc + 16)
        if upper & 0x80000000:  # LOI: the lower word is the I value
            continue
        op = lower >> 25
        if op in (0x20, 0x24, 0x21, 0x25):  # B, JR: the next block; BAL, JALR: where the call returns to
            found.add(pc + 16)
        if op in kBranches:
            found.add((pc + 8 + (((lower & 0x7FF) ^ 0x400) - 0x400) * 8) & 0x3FFF)
    return sorted(e for e in found if vu <= e < vu + len(code))


def images(rows, i):
    """The images for overlay i: it, and the overlays that do not overlap it, one of each group of overlapping ones."""
    vu, code = rows[i]
    overlaps = lambda a, b: a[0] < b[0] + len(b[1]) and b[0] < a[0] + len(a[1])
    groups = []
    for j, other in enumerate(rows):
        if j == i or overlaps(other, rows[i]):
            continue
        for group in groups:
            if any(overlaps(other, member) for member in group):
                group.append(other)
                break
        else:
            groups.append([other])
    choices = [[]]
    for group in groups:
        grown = [chosen + [member] for chosen in choices for member in group]
        choices = grown if len(grown) <= kImages else [chosen + [group[0]] for chosen in choices]
    for chosen in choices:
        image = bytearray(16384)
        for other_vu, other_code in chosen + [rows[i]]:
            image[other_vu:other_vu + len(other_code)] = other_code
        yield bytes(image)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__.strip().splitlines()[-1])
    elf, folder = sys.argv[1], sys.argv[2]
    with open(elf, 'rb') as f:
        rows = overlays(f.read())
    wanted = {}
    for i, (vu, code) in enumerate(rows):
        for image in images(rows, i):
            for entry in entries(vu, code):
                wanted[f'{len(wanted):016X}_{entry:04X}.bin'] = image
    if wanted:
        os.makedirs(folder, exist_ok=True)
    kept = written = 0
    for name in os.listdir(folder) if os.path.isdir(folder) else []:
        if name.endswith('.bin') and name not in wanted:
            os.remove(os.path.join(folder, name))
    for name, image in wanted.items():
        path = os.path.join(folder, name)
        try:
            with open(path, 'rb') as f:
                if f.read() == image:
                    kept += 1
                    continue
        except OSError:
            pass
        with open(path, 'wb') as f:
            f.write(image)
        written += 1
    if not rows:
        print('no VU1 overlay table in the boot ELF')
    else:
        print(f'{len(rows)} VU1 overlays in the boot ELF, {len(wanted)} candidate programs ({written} written, {kept} as before)')


if __name__ == '__main__':
    main()
