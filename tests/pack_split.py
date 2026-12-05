#!/usr/bin/env python3
"""The bundler's size rule for Windows packs, with no disc and no game (issue #200).

Windows refuses a program file of 4 GiB or more. The bundler keeps a Windows pack in one file below that size, splits it into the
program plus <name>.ps2pack above it, and leaves out pieces of zeros. The limit is lowered here so a fake disc of a few MiB crosses
it. Every case reads the disc back from the pack the way runtime/src/disc_bundle.cpp does (footer, TOC, spans, zeros between them)
and compares it with the fake disc's files.

    python tests/pack_split.py
"""

import os
import shutil
import struct
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))

from ps2_disc_toolkit import bundler  # noqa: E402

S = 2048
failed = 0
checks = 0


def check(ok, what):
    global failed, checks
    checks += 1
    if not ok:
        failed += 1
    print(("ok   " if ok else "FAIL ") + what)


def make_disc(d, files):
    """A fake extracted disc: disc_meta.bin for sectors 16..20, the files from sector 32 on."""
    os.makedirs(os.path.join(d, "layer0"))
    rows = []
    sec = 32
    for name, data in files:
        with open(os.path.join(d, "layer0", name), "wb") as f:
            f.write(data)
        rows.append((sec, name, data))
        sec += (len(data) + S - 1) // S
    with open(os.path.join(d, "disc_meta.bin"), "wb") as f:
        f.write(b"\x01" * (5 * S))
    with open(os.path.join(d, "disc_manifest.tsv"), "w", encoding="utf-8") as mf:
        mf.write("# ps2-disc-manifest v1\nTOTAL_SECTORS\t%d\tLAYER1_START\t0\nMETA\t16\t5\t0\n" % sec)
        for s, name, data in rows:
            mf.write("FILE\t0\t%d\t%d\t%s\tlayer0/%s\n" % (s, len(data), name, name))
    with open(os.path.join(d, "disc_info.json"), "w", encoding="utf-8") as jf:
        jf.write('{"boot_elf": "SLUS_000.00", "boot_raw": "cdrom0:\\\\SLUS_000.00;1", "disc_id": "test"}')
    return rows, sec


def read_pack(program):
    """The runtime's view: the footer at the end of the program, or of the data file its tail names. Returns (disc bytes, data file)."""
    with open(program, "rb") as f:
        blob = f.read()
    base = 0
    data_file = None
    if blob[-64:-56] != bundler.BUNDLE_MAGIC:
        assert blob[-8:] == bundler.SPLIT_MAGIC, "neither a pack nor a split pack"
        (n,) = struct.unpack("<I", blob[-12:-8])
        data_file = os.path.join(os.path.dirname(program), blob[-12 - n:-12].decode("utf-8"))
        with open(data_file, "rb") as f:
            blob = f.read()
    magic, bundle_start, toc_offset, toc_size, total_sectors, _l1, count, _gid = bundler.FOOTER_STRUCT.unpack(blob[-64:])
    assert magic == bundler.BUNDLE_MAGIC
    if toc_offset - bundle_start + toc_size + 64 == len(blob) and data_file:
        base = bundle_start
    disc = bytearray(total_sectors * S)
    pos = toc_offset - base
    for _ in range(count):
        kind, _fl, _r, plen, disk_off, b_off, length = bundler.TOC_ENTRY_STRUCT.unpack(blob[pos:pos + 32])
        pos += 32 + plen
        if kind == bundler.KIND_DISC_SPAN:
            disc[disk_off:disk_off + length] = blob[b_off - base:b_off - base + length]
    return bytes(disc), data_file


def run_case(label, files, limit, expect_split, expect_max_size=None):
    tmp = tempfile.mkdtemp(prefix="ps2-pack-split-")
    try:
        disc_dir = os.path.join(tmp, "disc_files")
        rows, _ = make_disc(disc_dir, files)
        with open(os.path.join(disc_dir, "layer0", "SLUS_000.00"), "wb") as f:
            f.write(b"\x7fELF" + b"\x00" * 60)
        runner = os.path.join(tmp, "runner.exe")
        with open(runner, "wb") as f:
            f.write(b"MZ" + b"\x90" * 5000)  # a fake program, 5002 bytes
        out = os.path.join(tmp, "out", "Game.exe")
        os.makedirs(os.path.dirname(out))
        stale = bundler.data_file_path(out)
        with open(stale, "wb") as f:
            f.write(b"old")  # a data file of an earlier pack of the same name
        saved = bundler.WINDOWS_PROGRAM_LIMIT
        bundler.WINDOWS_PROGRAM_LIMIT = limit
        try:
            info = bundler.build_single_file_bundle(runner, disc_dir, out)
        finally:
            bundler.WINDOWS_PROGRAM_LIMIT = saved
        split = info["data_path"] is not None
        check(split == expect_split, "%s: %s" % (label, "split into program + data file" if expect_split else "one file"))
        check(os.path.getsize(out) <= limit, "%s: the program file stays under the limit (%d <= %d)" % (label, os.path.getsize(out), limit))
        if not expect_split:
            check(not os.path.exists(stale), "%s: an old data file of the same name is removed" % label)
        else:
            check(os.path.basename(info["data_path"]) == "Game.ps2pack", "%s: the data file is Game.ps2pack beside Game.exe" % label)
            with open(out, "rb") as f:
                check(f.read(5002) == open(runner, "rb").read(), "%s: the program is the runner plus its tail" % label)
        if expect_max_size is not None:
            total = info["program_size_bytes"] + info["data_size_bytes"]
            check(total <= expect_max_size, "%s: zeros left out (%d bytes <= %d)" % (label, total, expect_max_size))
        disc, data_file = read_pack(out)
        check((data_file is not None) == expect_split, "%s: the runtime's view finds the payload where it is" % label)
        same = disc[16 * S:21 * S] == b"\x01" * (5 * S)
        for sec, name, data in rows:
            same = same and disc[sec * S:sec * S + len(data)] == data
        check(same, "%s: every disc file reads back byte for byte" % label)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    mib = 1 << 20
    noise = bytes((i * 131 + 7) & 0xFF for i in range(3 * mib + 1000))
    mixed = noise[:mib] + bytes(2 * mib) + noise[:mib + 300]  # data, 2 MiB of zeros, data
    files = [("SYSTEM.CNF", b"BOOT2 = cdrom0:\\SLUS_000.00;1\r\n"), ("DATA.BIN", noise), ("MIX.BIN", mixed), ("DUMMY.BIN", bytes(4 * mib))]
    big = 64 * mib
    # well under the limit: one file as before, the 6 MiB of zeros left out
    run_case("small game", files, big, False, expect_max_size=6 * mib)
    # over the limit even without the zeros: program + Game.ps2pack
    run_case("big game", files, 4 * mib, True)
    # over the limit counting the zeros, under it without them: written as data file first, then made one file again
    run_case("big only by its zeros", files, 7 * mib, False)
    print("pack split: %d failed of %d checks" % (failed, checks))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
