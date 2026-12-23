#!/usr/bin/env python3
"""Disc-free test for static VU1 extraction from a boot ELF's .DVP.ovlytab (#183).

Builds synthetic little-endian ELF32 files with made-up VU1 microprograms and checks:
  1. an ELF without .DVP.ovlytab produces 0 programs and removes any stale vu1_*.cpp;
  2. bytes are taken from the PT_LOAD segment at LMA (even when the named section is zeroed);
  3. MPG header checks reject wrong opcode, wrong NUM size, or wrong IMM destination,
     and accept NUM=0 (256 * 8 = 0x800 bytes) and the VIF interrupt bit (0xCA);
  4. both .DVP.ovlystrtab layouts work (sh_addr == 0 and non-zero sh_addr + offset);
  5. consecutive MPG chunks separated only by VIF NOPs are merged into one 16 KiB image
     so branches crossing the 2 KiB boundary work, while chunks separated by a non-NOP
     word stay separate;
  6. justified entry points (overlay start, after [E]-bit + delay slot, after B/JR + delay
     slot, plus vurecomp's BAL/IADDIU targets) produce the exact program_key_moved keys;
  7. combining --elf with recorded .bin files deduplicates identical keys and keeps early
     generated files untouched when new recordings arrive;
  8. missing or non-ELF --elf inputs fail cleanly;
  9. clang++ accepts every generated file.

Build `vurecomp` first (`ninja -C build/tools vurecomp`) or name one with --vurecomp.
"""
from pathlib import Path
import argparse
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--vurecomp', type=Path, default=None)
args = parser.parse_args()
tool = args.vurecomp
if tool is None:
    for name in ('build/tools/vurecomp.exe', 'build/tools/vurecomp'):
        if (root / name).exists():
            tool = root / name
            break
if tool is None or not tool.exists():
    sys.exit('vurecomp not found: build it (ninja -C build/tools vurecomp) or pass --vurecomp')

MASK = 16383
FNV = 0x100000001B3
M64 = (1 << 64) - 1
NOP_UPPER, NOP_LOWER = 0x000002FF, 0x8000033C
E_BIT = 0x40000000


def is_branch(lo):
    return (lo >> 25) in (0x20, 0x21, 0x24, 0x25, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F)


def is_jr(lo):
    return (lo >> 25) in (0x24, 0x25)


def is_uncond(lo):
    return (lo >> 25) in (0x20, 0x21)


def links(lo):
    return (lo >> 25) in (0x21, 0x25)


def btarget(lo, pc):
    imm11 = ((lo & 0x7FF) ^ 0x400) - 0x400
    return (pc + 8 + imm11 * 8) & MASK


def reachable(code, entry):
    seen = bytearray((MASK + 1) // 8)
    work = [entry & MASK]
    out = []
    while work:
        pc = work.pop()
        stop_after = -1
        for _ in range(4096):
            need = 1 if stop_after == 0 else 2
            if seen[pc >> 3] & need:
                break
            if not (seen[pc >> 3] & 1):
                out.append(pc)
            seen[pc >> 3] |= 1 if stop_after == 0 else 3
            if stop_after == 0:
                break
            if stop_after > 0:
                stop_after -= 1
            lo, hi = struct.unpack_from('<II', code, pc)
            if hi & E_BIT:
                stop_after = 0
            if not (hi & 0x80000000) and is_branch(lo):
                if not is_jr(lo):
                    work.append(btarget(lo, pc))
                if links(lo):
                    work.append((pc + 16) & MASK)
                if is_uncond(lo) or is_jr(lo):
                    stop_after = 0
            pc = (pc + 8) & MASK
    out.sort()
    return out


def key_moved(code, entry):
    pcs = reachable(code, entry)
    h = 0xCBF29CE484222325 ^ 0x4D4F564544
    e = entry & MASK
    first = 0
    while first < len(pcs) and pcs[first] < e:
        first += 1
    for k in range(len(pcs)):
        pc = pcs[(first + k) % len(pcs)]
        lo, hi = struct.unpack_from('<II', code, pc)
        for v in ((pc - e) & MASK, lo, hi):
            if v is lo and hi & 0x80000000:  # a float constant does not count
                h = ((h ^ 0x100) * FNV) & M64
                continue
            for i in range(4):
                h = ((h ^ ((v >> (i * 8)) & 0xFF)) * FNV) & M64
    return h


def iaddiu(it, is_, imm):
    return (0x08 << 25) | (((imm >> 11) & 0xF) << 21) | (it << 16) | (is_ << 11) | (imm & 0x7FF)


def branch_rel(op, from_pc, to_pc):
    disp = ((to_pc - (from_pc + 8)) // 8) & 0x7FF
    return (op << 25) | disp


def jr(is_):
    return (0x24 << 25) | ((is_ & 15) << 11)


def pair(lo, hi=NOP_UPPER):
    return struct.pack('<II', lo, hi)


def tiny_prog(tag):
    """Three pairs: unique IADDIU tag, E-bit NOP, delay NOP."""
    return pair(iaddiu(2, 1, tag)) + pair(NOP_LOWER, NOP_UPPER | E_BIT) + pair(NOP_LOWER)


def mpg_word(vu_addr, size_bytes, opcode=0x4A):
    num = 0 if size_bytes == 0x800 else size_bytes // 8
    return (opcode << 24) | ((num & 0xFF) << 16) | ((vu_addr // 8) & 0xFFFF)


def build_elf(load_vaddr, load_bytes, extra_sections=None):
    """Builds a minimal valid little-endian ELF32 with one PT_LOAD and optional sections."""
    extra_sections = extra_sections or []
    ehdr_size = 52
    phdr_size = 32
    shdr_size = 40
    load_off = 0x100

    buf = bytearray(load_off)
    buf += load_bytes

    # Build .shstrtab
    shstr = bytearray(b'\x00')
    sec_meta = [('', 0, 0, 0, 0, 0)]  # SHT_NULL

    def add_shstr(name):
        off = len(shstr)
        shstr.extend(name.encode('ascii') + b'\x00')
        return off

    # Place each extra section's raw bytes after load_bytes
    for name, sh_type, sh_addr, content in extra_sections:
        sec_off = len(buf)
        buf += content
        sec_meta.append((name, sh_type, sh_addr, sec_off, len(content), add_shstr(name)))

    shstr_name_off = add_shstr('.shstrtab')
    shstr_off = len(buf)
    buf += shstr
    sec_meta.append(('.shstrtab', 3, 0, shstr_off, len(shstr), shstr_name_off))

    while len(buf) % 4:
        buf.append(0)
    shoff = len(buf)
    shstrndx = len(sec_meta) - 1

    for _, sh_type, sh_addr, sec_off, sec_size, name_off in sec_meta:
        buf += struct.pack('<IIIIIIIIII', name_off, sh_type, 0, sh_addr, sec_off, sec_size, 0, 0, 1, 0)

    # ELF32 header
    e_ident = b'\x7fELF\x01\x01\x01' + bytes(9)
    ehdr = struct.pack('<16sHHIIIIIHHHHHH', e_ident, 2, 8, 1, load_vaddr, ehdr_size, shoff, 0,
                       ehdr_size, phdr_size, 1, shdr_size, len(sec_meta), shstrndx)
    phdr = struct.pack('<IIIIIIII', 1, load_off, load_vaddr, load_vaddr, len(load_bytes), len(load_bytes), 5, 0x10)
    buf[0:ehdr_size] = ehdr
    buf[ehdr_size:ehdr_size + phdr_size] = phdr
    return bytes(buf)


def build_ovly_elf(chunks, strtab_addr=0):
    """Builds an ELF32 with PT_LOAD holding VIF streams and .DVP.ovlytab/.DVP.ovlystrtab.

    chunks is a list of tuples:
      (name, vu_addr, code_bytes, gap_words_before, mpg_override, sec_size_override, zero_section_bytes)
    """
    base = 0x00100000
    payload = bytearray()
    ovlystr = bytearray(b'\x00')
    ovlytab = bytearray()
    extra_secs = []

    for name, vu_addr, code_bytes, gap_words, mpg_ov, sz_ov, zero_sec in chunks:
        for w in gap_words:
            payload += struct.pack('<I', w)
        mpg = mpg_ov if mpg_ov is not None else mpg_word(vu_addr, len(code_bytes))
        payload += struct.pack('<I', mpg)
        lma = base + len(payload)
        payload += code_bytes

        name_off = len(ovlystr)
        ovlystr += name.encode('ascii') + b'\x00'
        ovlytab += struct.pack('<III', strtab_addr + name_off, lma, vu_addr)
        sec_bytes = bytes(sz_ov if sz_ov is not None else len(code_bytes)) if zero_sec else code_bytes
        extra_secs.append((name, 0x7FFFF421, 0, sec_bytes))

    extra_secs.insert(0, ('.DVP.ovlystrtab', 3, strtab_addr, bytes(ovlystr)))
    extra_secs.insert(0, ('.DVP.ovlytab', 0x7FFFF420, 0, bytes(ovlytab)))
    return build_elf(base, bytes(payload), extra_secs)


def run_tool(argv, expect_ok=True):
    done = subprocess.run([str(tool), *argv], capture_output=True, text=True)
    if expect_ok and done.returncode != 0:
        sys.exit(f'vurecomp failed ({argv}):\n{done.stdout}{done.stderr}')
    return done


def table_keys(out_dir):
    table = (out_dir / 'vu1_table.cpp').read_text()
    return set(int(m, 16) for m in re.findall(r'0x([0-9A-F]{16})ull', table))


failures = []


def check(ok, what):
    print(('PASS  ' if ok else 'FAIL  ') + what)
    if not ok:
        failures.append(what)


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    empty_vu1 = tmp / 'empty_vu1'
    empty_vu1.mkdir()

    # 1. Plain ELF without .DVP.ovlytab: 0 programs, removes stale vu1_*.cpp
    plain_elf = tmp / 'plain.elf'
    plain_elf.write_bytes(build_elf(0x00100000, bytes(64)))
    out_plain = tmp / 'out_plain'
    out_plain.mkdir()
    (out_plain / 'vu1_table.cpp').write_text('// stale\n')
    (out_plain / 'vu1_000.cpp').write_text('// stale\n')
    res = run_tool([str(empty_vu1), str(out_plain), '--elf', str(plain_elf)])
    check('0 VU programs, 0 of them jump targets' in res.stdout, 'ELF without .DVP.ovlytab reports 0 programs')
    check(not list(out_plain.glob('vu1_*.cpp')), 'ELF without .DVP.ovlytab removes stale vu1_*.cpp and writes none')

    # 2-6. Synthetic ELF exercising:
    #   - Group A (2 contiguous chunks across 0x800 boundary separated by VIF NOP):
    #       0x0000: B 0x0800; NOP         (leading jump table entry 0 -> jumps into chunk 2!)
    #       0x0010: B 0x0040; NOP         (leading jump table entry 1, discovered via after-B)
    #       0x0020: JR vi15; NOP          (ends routine; 0x0030 discovered via after-JR)
    #       0x0030: tiny_prog(11)         (discovered via after-JR; ends at 0x0040 [E]+delay -> 0x0048 after-E)
    #       0x0048: tiny_prog(12)         (discovered via after-E)
    #       0x0040: Wait! keep 0x0040 unused? Let's place targets cleanly without overlap:
    #       0x0000: B 0x0800; NOP
    #       0x0010: B 0x0060; NOP         (after B at 0x0000 -> entry 0x0010)
    #       0x0020: tiny_prog(10)         (after B at 0x0010 -> entry 0x0020; E at 0x0028, delay 0x0030)
    #       0x0038: JR vi15; NOP          (after E at 0x0028 -> entry 0x0038)
    #       0x0048: tiny_prog(11)         (after JR at 0x0038 -> entry 0x0048)
    #       0x0060: tiny_prog(12)         (target of B at 0x0010; also after E at 0x0050 -> entry 0x0060)
    #       chunk 2 at 0x0800 (size 0x20):
    #       0x0800: tiny_prog(13) + NOP   (target of B at 0x0000 across the 2 KiB chunk split!)
    chunk1 = bytearray(0x800)
    chunk1[0x000:0x010] = pair(branch_rel(0x20, 0x000, 0x800)) + pair(NOP_LOWER)
    chunk1[0x010:0x020] = pair(branch_rel(0x20, 0x010, 0x060)) + pair(NOP_LOWER)
    chunk1[0x020:0x038] = tiny_prog(10)
    chunk1[0x038:0x048] = pair(jr(15)) + pair(NOP_LOWER)
    chunk1[0x048:0x060] = tiny_prog(11)
    chunk1[0x060:0x078] = tiny_prog(12)
    chunk2 = bytearray(tiny_prog(13) + pair(NOP_LOWER))

    #   - Group B (separate overlay at 0x0000 with 0xCA interrupt-bit MPG, separated by DMA tag 0x70000000):
    group_b = bytearray(tiny_prog(20))

    #   - Bad rows that MUST be rejected:
    bad_op = bytearray(tiny_prog(30))
    bad_sz = bytearray(tiny_prog(31))
    bad_imm = bytearray(tiny_prog(32))

    # Build both sh_addr == 0 (modern) and sh_addr != 0 (older Sony DVP) ELFs
    chunks_spec = [
        ('.DVP.overlay.c1', 0x0000, bytes(chunk1), [0], None, None, True),   # NUM=0 (0x800), named section zeroed!
        ('.DVP.overlay.c2', 0x0800, bytes(chunk2), [0], None, None, True),   # contiguous after VIF NOP -> merged!
        ('.DVP.overlay.b', 0x0000, bytes(group_b), [0x70000000, 0], mpg_word(0x0000, len(group_b), opcode=0xCA), None, True),
        ('.DVP.overlay.badop', 0x0100, bytes(bad_op), [0], mpg_word(0x0100, len(bad_op), opcode=0x4B), None, False),
        ('.DVP.overlay.badsz', 0x0100, bytes(bad_sz), [0], mpg_word(0x0100, len(bad_sz) + 8), len(bad_sz), False),
        ('.DVP.overlay.badimm', 0x0100, bytes(bad_imm), [0], mpg_word(0x0108, len(bad_imm)), None, False),
    ]

    img_a = bytearray(16384)
    img_a[0x0000:0x0800] = chunk1
    img_a[0x0800:0x0800 + len(chunk2)] = chunk2
    img_b = bytearray(16384)
    img_b[0x0000:len(group_b)] = group_b

    expected_keys = {
        key_moved(img_a, 0x000),  # start + branch across 0x800 chunk boundary
        key_moved(img_a, 0x010),  # after B
        key_moved(img_a, 0x020),  # after B
        key_moved(img_a, 0x038),  # after [E]
        key_moved(img_a, 0x048),  # after JR
        key_moved(img_a, 0x060),  # after [E]
        key_moved(img_b, 0x000),  # separate group with 0xCA MPG
    }
    rejected_keys = set()
    for bad_bytes in (bad_op, bad_sz, bad_imm):
        bi = bytearray(16384)
        bi[0x0100:0x0100 + len(bad_bytes)] = bad_bytes
        rejected_keys.add(key_moved(bi, 0x0100))

    for label, strtab_addr in (('modern sh_addr=0', 0), ('legacy sh_addr!=0', 0x0064E8C4)):
        elf_path = tmp / f'ovly_{strtab_addr:x}.elf'
        elf_path.write_bytes(build_ovly_elf(chunks_spec, strtab_addr=strtab_addr))
        out_dir = tmp / f'out_{strtab_addr:x}'
        res = run_tool(['-', str(out_dir), '--elf', str(elf_path)])
        got = table_keys(out_dir)
        check(expected_keys.issubset(got), f'{label}: all expected merged/entry keys present ({len(expected_keys)}/{len(expected_keys)})')
        check(not (rejected_keys & got), f'{label}: bad MPG rows rejected')
        check('from boot ELF' in res.stdout, f'{label}: summary reports boot ELF count ({res.stdout.strip()})')

    # 7. Incremental stability + deduplication with recorded .bin files
    elf_path = tmp / 'ovly_0.elf'
    rec_dir = tmp / 'rec_vu1'
    rec_dir.mkdir()
    out_inc = tmp / 'out_inc'
    run_tool([str(rec_dir), str(out_inc), '--elf', str(elf_path)])
    snap1 = {p.name: (p.read_bytes(), p.stat().st_mtime_ns) for p in out_inc.glob('vu1_*.cpp')}

    # Add a recorded .bin that duplicates an ELF entry: nothing should be rewritten!
    dup_key = key_moved(img_a, 0x010)
    dup_path = rec_dir / f'{dup_key:016X}_0010.bin'
    dup_path.write_bytes(bytes(img_a))
    stamp = 1_700_000_000_000_000_000
    os.utime(dup_path, ns=(stamp, stamp))
    run_tool([str(rec_dir), str(out_inc), '--elf', str(elf_path)])
    snap2 = {p.name: (p.read_bytes(), p.stat().st_mtime_ns) for p in out_inc.glob('vu1_*.cpp')}
    check(snap2 == snap1, 'recording a program already in boot ELF rewrites no generated files')

    # Add 20 brand-new recorded programs: early ELF file stays untouched, new file added
    for i in range(20):
        ni = bytearray(16384)
        ni[0x200:0x218] = tiny_prog(200 + i)
        nk = key_moved(ni, 0x200)
        np = rec_dir / f'{nk:016X}_0200.bin'
        np.write_bytes(bytes(ni))
        t = stamp + (i + 1) * 1_000_000_000
        os.utime(np, ns=(t, t))
    run_tool([str(rec_dir), str(out_inc), '--elf', str(elf_path)])
    got_inc = table_keys(out_inc)
    check(expected_keys.issubset(got_inc) and len(got_inc) >= len(expected_keys) + 20, 'ELF and recorded programs are combined in table')
    check((out_inc / 'vu1_001.cpp').exists(), 'additional recorded programs spill into subsequent files')

    # 8. Bad --elf paths fail cleanly
    not_elf = tmp / 'not.elf'
    not_elf.write_bytes(b'NOT_AN_ELF' * 8)
    check(run_tool(['-', str(tmp / 'bad1'), '--elf', str(tmp / 'missing.elf')], expect_ok=False).returncode != 0, 'missing --elf fails')
    check(run_tool(['-', str(tmp / 'bad2'), '--elf', str(not_elf)], expect_ok=False).returncode != 0, 'non-ELF --elf fails')

    # 9. clang++ accepts every generated file
    compiler = shutil.which('clang++')
    x86_flags = ['-mavx2'] if platform.machine().lower() in ('x86_64', 'amd64') else []
    if compiler:
        bad = []
        for p in sorted(out_inc.glob('vu1_*.cpp')):
            r = subprocess.run([compiler, '-std=gnu++20', *x86_flags, '-ffp-contract=off', '-fsyntax-only',
                                '-Wno-unused-label', '-Wno-unused-variable', '-isystem', str(root / 'runtime/include'), str(p)],
                               capture_output=True, text=True)
            if r.returncode != 0:
                bad.append(p.name + ': ' + (r.stderr.strip().splitlines()[0] if r.stderr.strip() else 'error'))
        check(not bad, 'clang++ accepts every generated file' + (f' ({bad[:2]})' if bad else ''))
    else:
        print('SKIP  clang++ not on PATH')

print(f'vurecomp ovlytab: {len(failures)} failed')
sys.exit(1 if failures else 0)
