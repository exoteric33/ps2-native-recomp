#!/usr/bin/env python3
"""The bundler's pack formats and its size rule for Windows packs, with no disc and no game (issue #200).

Windows refuses a program file of 4 GiB or more. The bundler keeps a Windows pack in one file below that size and splits it into the
program plus <name>.ps2pack above it, deciding from the real size of the pack: since PS2PACK2 the disc's files are compressed in
blocks (deflate, or stored as they are when that saves less than 3 %), so a game whose disc is over the line may fit after all. The
limit is lowered here so a fake disc of a few MiB crosses it.

Every pack is read back twice: by read_pack below, which follows runtime/src/disc_bundle.cpp (footer, TOC, spans, block index,
zeros between spans), and by the runtime itself (`ps2discinputtest --read-pack`, found in build/tests or named with --reader; without
it those checks are skipped and say so). Both are compared with the fake disc byte for byte.

    python tests/pack_split.py [--reader PATH]
"""

import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))

from ps2_disc_toolkit import bundler  # noqa: E402

S = 2048
MIB = 1 << 20
failed = 0
checks = 0
READER = None  # ps2discinputtest, the runtime's reader


def check(ok, what):
    global failed, checks
    checks += 1
    if not ok:
        failed += 1
    print(("ok   " if ok else "FAIL ") + what)


def make_disc(d, files):
    """A fake extracted disc: disc_meta.bin for sectors 16..20, the files from sector 32 on. Returns (rows, the whole disc)."""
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
    with open(os.path.join(d, "layer0", "SLUS_000.00"), "wb") as f:
        f.write(b"\x7fELF" + b"\x00" * 60)
    disc = bytearray(sec * S)
    disc[16 * S:21 * S] = b"\x01" * (5 * S)
    for s, _name, data in rows:
        disc[s * S:s * S + len(data)] = data
    return rows, bytes(disc)


class Pack:
    """The runtime's view of a pack: the footer at the end of the program, or of the data file its tail names."""

    def __init__(self, program):
        with open(program, "rb") as f:
            blob = f.read()
        self.data_file = None
        if blob[-64:-56] not in (bundler.BUNDLE_MAGIC, bundler.BUNDLE_MAGIC_V2):
            assert blob[-8:] == bundler.SPLIT_MAGIC, "neither a pack nor a split pack"
            (n,) = struct.unpack("<I", blob[-12:-8])
            self.data_file = os.path.join(os.path.dirname(program), blob[-12 - n:-12].decode("utf-8"))
            with open(self.data_file, "rb") as f:
                blob = f.read()
        self.blob = blob
        magic, bundle_start, toc_offset, toc_size, self.total_sectors, _l1, count, _gid = bundler.FOOTER_STRUCT.unpack(blob[-64:])
        self.version = 2 if magic == bundler.BUNDLE_MAGIC_V2 else 1
        # a data file that holds only the payload (packs of before) is read at offset - bundle_start; one that holds the whole pack
        # (since PS2PACK2's bundler) at the offsets as they are
        self.base = bundle_start if toc_offset - bundle_start + toc_size + 64 == len(blob) else 0
        self.entries = []
        pos = toc_offset - self.base
        for _ in range(count):
            kind, flags, _r, plen, disk_off, b_off, length = bundler.TOC_ENTRY_STRUCT.unpack(blob[pos:pos + 32])
            self.entries.append((kind, flags, disk_off, b_off, length, blob[pos + 32:pos + 32 + plen].decode("utf-8")))
            pos += 32 + plen
        self.blocks = []
        self.block_size = 0
        self.stream_size = 0
        if self.version == 2:
            (index,) = [e for e in self.entries if e[0] == bundler.KIND_BLOCK_INDEX]
            self.stream_size = index[2]
            at = index[3] - self.base
            tag, self.block_size, n, _z = bundler.BLOCK_INDEX_HEADER.unpack(blob[at:at + 16])
            assert tag == b"BLK1" and n == (self.stream_size + self.block_size - 1) // self.block_size
            for i in range(n):
                self.blocks.append(bundler.BLOCK_ENTRY.unpack(blob[at + 16 + 16 * i:at + 32 + 16 * i]))

    def block(self, i):
        off, stored, codec = self.blocks[i]
        raw = self.blob[off - self.base:off - self.base + stored]
        want = min(self.block_size, self.stream_size - i * self.block_size)
        out = raw if codec == bundler.CODEC_STORED else zlib.decompress(raw, -15)
        assert len(out) == want, "block %d came out with %d bytes, not %d" % (i, len(out), want)
        return out

    def stream_read(self, pos, n):
        out = bytearray()
        while n > 0:
            i = pos // self.block_size
            within = pos - i * self.block_size
            take = min(n, self.block_size - within)
            out += self.block(i)[within:within + take]
            pos += take
            n -= take
        return bytes(out)

    def disc(self):
        disc = bytearray(self.total_sectors * S)
        for kind, flags, disk_off, b_off, length, _path in self.entries:
            if kind != bundler.KIND_DISC_SPAN:
                continue
            if flags & bundler.FLAG_PACKED:
                disc[disk_off:disk_off + length] = self.stream_read(b_off, length)
            else:
                disc[disk_off:disk_off + length] = self.blob[b_off - self.base:b_off - self.base + length]
        return bytes(disc)


def runtime_disc(program, tmp):
    """The disc as the runtime reads it, or None without the reader. Returns (disc bytes, its log)."""
    if not READER:
        return None, ""
    out = os.path.join(tmp, "runtime-disc.bin")
    r = subprocess.run([READER, "--read-pack", program, out], capture_output=True, text=True, errors="replace")
    if r.returncode != 0 or not os.path.exists(out):
        return b"", r.stdout + r.stderr
    with open(out, "rb") as f:
        data = f.read()
    os.remove(out)
    return data, r.stdout + r.stderr


def build(tmp, files, limit, label, **kw):
    """Packs the fake disc into <tmp>/out/Game.exe with the Windows limit lowered; a stale Game.ps2pack is there beforehand."""
    disc_dir = os.path.join(tmp, "disc_files")
    rows, disc = make_disc(disc_dir, files)
    runner = os.path.join(tmp, "runner.exe")
    with open(runner, "wb") as f:
        f.write(b"MZ" + b"\x90" * 5000)  # a fake program, 5002 bytes
    out = os.path.join(tmp, "out", "Game.exe")
    os.makedirs(os.path.dirname(out))
    with open(bundler.data_file_path(out), "wb") as f:
        f.write(b"old")  # a data file of an earlier pack of the same name
    saved = bundler.WINDOWS_PROGRAM_LIMIT
    bundler.WINDOWS_PROGRAM_LIMIT = limit
    try:
        kw.setdefault("include_dxc", False)  # keep the size-threshold fixtures independent of host DLL availability
        info = bundler.build_single_file_bundle(runner, disc_dir, out, **kw)
    finally:
        bundler.WINDOWS_PROGRAM_LIMIT = saved
    check(not os.path.exists(bundler.part_file_path(out)), "%s: no temporary file is left" % label)
    return info, out, runner, disc


def compare(label, program, disc, tmp):
    pack = Pack(program)
    check(pack.disc() == disc, "%s: every disc file reads back byte for byte (the runtime's rules, in Python)" % label)
    got, log = runtime_disc(program, tmp)
    if got is None:
        print("skip %s: the runtime's own read (no ps2discinputtest; build it with ninja ps2discinputtest)" % label)
    else:
        check(got == disc, "%s: the runtime reads the same disc (ps2discinputtest --read-pack)" % label)
    return pack


def run_case(label, files, limit, expect_split, expect_max_size=None, **kw):
    tmp = tempfile.mkdtemp(prefix="ps2-pack-split-")
    try:
        info, out, runner, disc = build(tmp, files, limit, label, **kw)
        split = info["data_path"] is not None
        check(split == expect_split, "%s: %s" % (label, "split into program + data file" if expect_split else "one file"))
        check(os.path.getsize(out) <= limit, "%s: the program file stays under the limit (%d <= %d)" % (label, os.path.getsize(out), limit))
        stale = bundler.data_file_path(out)
        if not expect_split:
            check(not os.path.exists(stale), "%s: an old data file of the same name is removed" % label)
        else:
            check(os.path.basename(info["data_path"]) == "Game.ps2pack", "%s: the data file is Game.ps2pack beside Game.exe" % label)
            with open(out, "rb") as f:
                check(f.read(5002) == open(runner, "rb").read(), "%s: the program is the runner plus its tail" % label)
        if expect_max_size is not None:
            total = info["program_size_bytes"] + info["data_size_bytes"]
            check(total <= expect_max_size, "%s: zeros left out (%d bytes <= %d)" % (label, total, expect_max_size))
        pack = compare(label, out, disc, tmp)
        check((pack.data_file is not None) == expect_split, "%s: the runtime's view finds the payload where it is" % label)
        check(pack.version == (1 if kw.get("store") else 2), "%s: footer says PS2PACK%d" % (label, 1 if kw.get("store") else 2))
        return info
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def format_cases(noise, text):
    """The block format itself, with blocks of 3000 bytes so that sectors and files cross block edges everywhere."""
    tmp = tempfile.mkdtemp(prefix="ps2-pack-zip-")
    try:
        # noise (stored blocks), text (deflated), one byte over and over (whole blocks alike: shared), a file that ends 7 bytes into
        # its last sector
        files = [("SYSTEM.CNF", b"BOOT2 = cdrom0:\\SLUS_000.00;1\r\n"), ("NOISE.BIN", noise[:200000]), ("TEXT.BIN", text[:300000]),
                 ("FILL.BIN", b"\x05" * 40000), ("TAIL.BIN", noise[:3 * S + 7])]
        info, out, _runner, disc = build(tmp, files, 1 << 40, "format", block_size=3000)
        pack = compare("format", out, disc, tmp)
        codecs = [b[2] for b in pack.blocks]
        check(bundler.CODEC_STORED in codecs and bundler.CODEC_DEFLATE in codecs,
              "format: noise is stored as it is, text is deflated (%d stored, %d deflated)" % (codecs.count(0), codecs.count(1)))
        check(info["shared_blocks"] > 0 and len({b[0] for b in pack.blocks}) < len(pack.blocks),
              "format: repeated blocks share their stored bytes (%d shared)" % info["shared_blocks"])
        check(pack.stream_size % 3000 != 0 and pack.stream_size == info["stream_bytes"], "format: the last block is shorter than the others")
        rng = random.Random(7)
        stream = pack.stream_read(0, pack.stream_size)
        ok = True
        for _ in range(300):  # reads across block edges, of every length
            pos = rng.randrange(pack.stream_size)
            n = rng.randrange(1, min(9000, pack.stream_size - pos) + 1)
            ok = ok and pack.stream_read(pos, n) == stream[pos:pos + n]
        for pos, n in ((2999, 2), (5999, 3001), (pack.stream_size - 1, 1), (pack.stream_size - 3000, 3000), (0, pack.stream_size)):
            ok = ok and pack.stream_read(pos, n) == stream[pos:pos + n]
        check(ok, "format: 300 random reads across block edges and reads at the very end give the same bytes")
        packed_total = info["program_size_bytes"]
        tmp2 = os.path.join(tmp, "store")
        os.makedirs(tmp2)
        info1, out1, _r, disc1 = build(tmp2, files, 1 << 40, "format, uncompressed", block_size=3000, store=True)
        compare("format, uncompressed (PS2PACK1)", out1, disc1, tmp2)
        check(packed_total < info1["program_size_bytes"], "format: the compressed pack is smaller (%d < %d bytes)" % (packed_total, info1["program_size_bytes"]))

        # a damaged block: the Python reader refuses it, the runtime says so in its log and reads the other blocks right
        p = Pack(out)
        bad = next(i for i, b in enumerate(p.blocks) if b[2] == bundler.CODEC_DEFLATE)
        off = p.blocks[bad][0]
        damaged = os.path.join(tmp, "out", "Damaged.exe")
        blob = bytearray(p.blob)
        blob[off] = 0x07  # BTYPE 11: no such deflate block
        with open(damaged, "wb") as f:
            f.write(blob)
        try:
            Pack(damaged).block(bad)
            refused = False
        except zlib.error:
            refused = True
        check(refused, "format: a damaged block does not inflate")
        got, log = runtime_disc(damaged, tmp)
        if got is None:
            print("skip format: the runtime and a damaged block (no ps2discinputtest)")
        else:
            span_ok = len(got) == len(disc)
            # every sector outside the damaged block's stream range reads right
            lo, hi = bad * 3000, min(pack.stream_size, (bad + 1) * 3000)
            hit = set()
            for kind, flags, disk_off, b_off, length, _path in p.entries:
                if kind == bundler.KIND_DISC_SPAN and flags & bundler.FLAG_PACKED and b_off < hi and b_off + length > lo:
                    a, b = max(lo, b_off), min(hi, b_off + length)
                    hit.update(range((disk_off + a - b_off) // S, (disk_off + b - b_off - 1) // S + 1))
            for sec in range(len(disc) // S):
                if sec not in hit:
                    span_ok = span_ok and got[sec * S:(sec + 1) * S] == disc[sec * S:(sec + 1) * S]
            check(span_ok and "is damaged at block %d" % bad in log,
                  "format: the runtime reads a pack with a damaged block without crashing, says which block, the rest reads right")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def old_split_case(files):
    """A two-file pack as the bundler wrote it before PS2PACK2: the data file holds only the payload, read at offset - bundle_start."""
    tmp = tempfile.mkdtemp(prefix="ps2-pack-old-")
    try:
        info, out, runner, disc = build(tmp, files, 1 << 40, "old split layout", store=True)
        blob = open(out, "rb").read()
        bundle_start = (os.path.getsize(runner) + 4095) // 4096 * 4096
        with open(bundler.data_file_path(out), "wb") as f:
            f.write(blob[bundle_start:])
        name = b"Game.ps2pack"
        with open(out, "wb") as f:
            f.write(open(runner, "rb").read() + name + struct.pack("<I", len(name)) + bundler.SPLIT_MAGIC)
        pack = compare("old split layout (PS2PACK1, payload-only data file)", out, disc, tmp)
        check(pack.base == bundle_start and pack.version == 1, "old split layout: the data file is read at offset - bundle_start")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def texture_pack_filter_case():
    tmp = tempfile.mkdtemp(prefix="ps2-pack-textures-")
    try:
        pack = os.path.join(tmp, "pack")
        os.makedirs(os.path.join(pack, "sub"))
        for rel in ("only.png", "only.dds", "same.dds", "sub/same.dds"):
            with open(os.path.join(pack, rel), "wb") as f:
                f.write(rel.encode())
        outside = os.path.join(tmp, "outside.dds")
        with open(outside, "wb") as f:
            f.write(b"must not be bundled")
        linked = os.path.join(pack, "linked.dds")
        if hasattr(os, "symlink"):
            try:
                os.symlink(outside, linked)
            except OSError:
                linked = None
        with open(os.path.join(pack, "huge.dds"), "wb") as f:
            f.truncate(64 * MIB + 1)
        selected = bundler._texture_pack_files(pack)
        names = [rel for _path, rel in selected]
        check("only.dds" in names and "only.png" not in names, "texture filter: DDS shadows PNG")
        check("same.dds" in names and "sub/same.dds" not in names, "texture filter: lexicographic duplicate winner")
        check("huge.dds" not in names, "texture filter: over-64-MiB file excluded")
        if linked:
            check("linked.dds" not in names, "texture filter: outside symlink excluded")
        check(all(os.path.realpath(path).startswith(os.path.realpath(pack) + os.sep) for path, _rel in selected),
              "texture filter: every selected file remains under pack root")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    global READER
    args = sys.argv[1:]
    if len(args) == 2 and args[0] == "--reader":
        READER = args[1]
    else:
        for cand in ("ps2discinputtest.exe", "ps2discinputtest"):
            p = os.path.join(ROOT, "build", "tests", cand)
            if os.path.isfile(p):
                READER = p
                break
    rng = random.Random(1)
    noise = rng.randbytes(3 * MIB + 1000)  # does not compress: stored blocks
    words = [b"sector", b"model", b"texture", b"sound", b"level", b"enemy", b"camera", b"\x00\x00\x00\x01", b"\xff\xfe"]
    text = b"".join(rng.choice(words) for _ in range(800000))[:3 * MIB]  # compresses to about a third
    mixed = noise[:MIB] + bytes(2 * MIB) + noise[:MIB + 300]  # data, 2 MiB of zeros, data
    files = [("SYSTEM.CNF", b"BOOT2 = cdrom0:\\SLUS_000.00;1\r\n"), ("DATA.BIN", noise), ("MIX.BIN", mixed), ("DUMMY.BIN", bytes(4 * MIB))]
    big = 64 * MIB
    for store in (True, False):
        tag = "PS2PACK1" if store else "PS2PACK2"
        # well under the limit: one file as before, the 6 MiB of zeros left out
        run_case("%s small game" % tag, files, big, False, expect_max_size=6 * MIB, store=store)
        # over the limit even without the zeros: program + Game.ps2pack
        run_case("%s big game" % tag, files, 4 * MIB, True, store=store)
        # over the limit counting the zeros, under it without them: one file
        run_case("%s big only by its zeros" % tag, files, 7 * MIB, False, store=store)
    # a disc of 6 MiB of data that compresses: two files uncompressed, one file compressed (the real size decides)
    squeeze = [("SYSTEM.CNF", b"BOOT2 = cdrom0:\\SLUS_000.00;1\r\n"), ("TEXT.BIN", text), ("MORE.BIN", text[::-1])]
    run_case("PS2PACK1 compressible game over the limit", squeeze, 5 * MIB, True, store=True)
    info = run_case("PS2PACK2 compressible game over the limit", squeeze, 5 * MIB, False)
    check(info["final_size_bytes"] < 5 * MIB, "PS2PACK2 compressible game: under the limit only because it is compressed (%d bytes)" % info["final_size_bytes"])
    format_cases(noise, text)
    old_split_case(files)
    texture_pack_filter_case()
    print("pack split: %d failed of %d checks" % (failed, checks))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
