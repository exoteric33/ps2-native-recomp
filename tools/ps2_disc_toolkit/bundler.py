"""
Single-File Executable Bundler (PS2PACK1) for `ps2-native-recomp`.

Appends a 64-bit indexed `PS2PACK1` archive + 64-byte `Ps2BundleFooter` to the end
of a compiled Linux ELF (`ps2run`) or Windows PE (`ps2run.exe`) binary, and provides
multi-OS (`linux`, `windows`, `all`) build & bundling orchestration for any game.
"""

from __future__ import annotations

import collections
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from typing import Callable, Dict, List, Optional, Tuple

BUNDLE_MAGIC = b"PS2PACK1"     # every offset is a byte offset in the file (packs of before; written with store=True)
BUNDLE_MAGIC_V2 = b"PS2PACK2"  # the disc's files in compressed blocks; runners of before refuse it

KIND_ASSET = 0
KIND_DISC_SPAN = 1
KIND_BLOCK_INDEX = 2           # PS2PACK2: where the block index lies; its disk_offset is the packed stream's length
FLAG_PACKED = 1                # a TOC entry whose bundle_offset is an offset in the packed stream

# PS2PACK2: the disc's files form one stream, cut into blocks of BLOCK_SIZE bytes; each block is compressed on its own with raw
# deflate (zlib) at level 1, or stored as it is when that saves less than 3 % (films and sound that are compressed already).
# Measured on 16 discs: 17.5 % smaller over all, level 9 or zstd would add 0.5 to 4 % for many times the time.
# Two blocks with the same bytes share their stored bytes. The runtime (runtime/src/disc_bundle.cpp) inflates a block when a read
# touches it and keeps the last 16 in a cache.
BLOCK_SIZE = 128 * 1024
DEFLATE_LEVEL = 1
STORE_IF_SAVES_LESS = 3        # percent
CODEC_STORED = 0
CODEC_DEFLATE = 1
BLOCK_INDEX_HEADER = struct.Struct("<4sIII")  # "BLK1", block size, block count, 0 (Ps2BundleBlockIndexHeader)
BLOCK_ENTRY = struct.Struct("<QIB3x")         # offset, stored length, codec (Ps2BundleBlock)
assert BLOCK_INDEX_HEADER.size == 16 and BLOCK_ENTRY.size == 16

# Matches `struct Ps2BundleFooter` in `runtime/include/ps2/disc_bundle.hpp` (64 bytes)
FOOTER_STRUCT = struct.Struct("<8sQQQQII16s")
# Matches `struct Ps2BundleTocEntryHeader` in `runtime/include/ps2/disc_bundle.hpp` (32 bytes)
TOC_ENTRY_STRUCT = struct.Struct("<BBHIQQQ")

assert FOOTER_STRUCT.size == 64
assert TOC_ENTRY_STRUCT.size == 32

# Windows refuses to start a program file of 4 GiB or more ("This app can't run on your PC", ERROR_BAD_EXE_FORMAT), whatever is
# inside it: measured on Windows 11 (build 26200) with a small program padded to 4,294,967,295 bytes (starts) and 4,294,967,296
# bytes (refused). A Windows pack that would reach that size is split: the program keeps only the runner and ends with
# <data file name> <u32 name length> "PS2PACKS"; the payload goes into <name>.ps2pack beside it, with the same offsets (the
# runtime reads that file at offset - bundle_start). Issue #200 (PaRappa the Rapper 2, Rayman Revolution).
WINDOWS_PROGRAM_LIMIT = (1 << 32) - 1
SPLIT_MAGIC = b"PS2PACKS"
DATA_SUFFIX = ".ps2pack"

# Disc files are copied in pieces of this size; a piece that is all zero bytes is left out of the pack (the runtime reads zeros
# where no span lies). Many discs carry big dummy files of zeros that push the game's data outward on the DVD.
ZERO_PIECE = 1 << 20
_ZEROS = bytes(ZERO_PIECE)


def data_file_path(output_path: str) -> str:
    """The data file of a split Windows pack: <output without .exe>.ps2pack, beside it."""
    stem = output_path[:-4] if output_path.lower().endswith(".exe") else output_path
    return stem + DATA_SUFFIX


def part_file_path(output_path: str) -> str:
    """Where a pack is written before it is known whether it is one file or two: <name>.ps2pack.part, renamed at the end."""
    return data_file_path(output_path) + ".part"


def pack_threads() -> int:
    """Threads that compress blocks: PS2_JOBS when it is set (as for builds), else the cores, at most 8."""
    try:
        jobs = int(os.environ.get("PS2_JOBS", "") or 0)
    except ValueError:
        jobs = 0
    return max(1, jobs or min(8, os.cpu_count() or 1))


def _pack_block(raw: bytes, level: int) -> Tuple[bytes, int, bytes, int]:
    """One block: (fingerprint, codec, stored bytes, raw length). zlib and blake2b let go of Python's lock while they work, so
    blocks compress on several threads at once."""
    digest = hashlib.blake2b(raw, digest_size=16).digest()
    c = zlib.compressobj(level, zlib.DEFLATED, -15)
    packed = c.compress(raw) + c.flush()
    if len(packed) * 100 > len(raw) * (100 - STORE_IF_SAVES_LESS):
        return digest, CODEC_STORED, raw, len(raw)
    return digest, CODEC_DEFLATE, packed, len(raw)


class _BlockStream:
    """The packed stream of a PS2PACK2 pack: written like a file (tell() is the position in the uncompressed stream), cut into
    blocks that a thread pool compresses; the stored bytes go to `out` in order, the index is kept in `blocks`."""

    def __init__(self, out, block_size: int = BLOCK_SIZE, threads: Optional[int] = None, level: int = DEFLATE_LEVEL) -> None:
        self.out = out
        self.block_size = block_size
        self.level = level
        self.pos = 0
        self.buf = bytearray()
        threads = threads or pack_threads()
        self.pool = concurrent.futures.ThreadPoolExecutor(max_workers=threads)
        self.pending: collections.deque = collections.deque()
        self.max_pending = threads * 4
        self.blocks: List[Tuple[int, int, int]] = []  # (offset, stored length, codec)
        self.seen: Dict[bytes, Tuple[int, int, int]] = {}
        self.stored_blocks = 0
        self.shared_blocks = 0
        self.stored_bytes = 0  # bytes written to the file

    def tell(self) -> int:
        return self.pos

    def write(self, data: bytes) -> int:
        self.buf += data
        self.pos += len(data)
        bs = self.block_size
        if len(self.buf) >= bs:
            view = memoryview(self.buf)
            whole = len(self.buf) // bs * bs
            for at in range(0, whole, bs):
                self._submit(bytes(view[at:at + bs]))
            view.release()
            del self.buf[:whole]
        return len(data)

    def _submit(self, raw: bytes) -> None:
        self.pending.append(self.pool.submit(_pack_block, raw, self.level))
        while len(self.pending) > self.max_pending:
            self._drain_one()

    def _drain_one(self) -> None:
        digest, codec, data, _raw_len = self.pending.popleft().result()
        entry = self.seen.get(digest)
        if entry is None:
            entry = (self.out.tell(), len(data), codec)
            self.out.write(data)
            self.seen[digest] = entry
            self.stored_bytes += len(data)
        else:
            self.shared_blocks += 1
        if codec == CODEC_STORED:
            self.stored_blocks += 1
        self.blocks.append(entry)

    def close(self) -> None:
        try:
            if self.buf:
                self._submit(bytes(self.buf))
                self.buf = bytearray()
            while self.pending:
                self._drain_one()
        finally:
            self.pool.shutdown(wait=True, cancel_futures=True)

    def index_bytes(self) -> bytes:
        head = BLOCK_INDEX_HEADER.pack(b"BLK1", self.block_size, len(self.blocks), 0)
        return head + b"".join(BLOCK_ENTRY.pack(off, n, codec) for off, n, codec in self.blocks)


class _Progress:
    """Prints how much of the disc's data is in the pack, about every 2 %, for the app's bar ("[ps2-bundler] packing ...")."""

    def __init__(self, total: int) -> None:
        self.total = max(1, total)
        self.done = 0
        self.shown = -1

    def __call__(self, n: int) -> None:
        self.done += n
        pct = min(100, self.done * 100 // self.total)
        if pct >= self.shown + 2 or (pct == 100 and self.shown != 100):
            self.shown = pct
            print(f"[ps2-bundler] packing the disc data: {pct} % ({self.done >> 20} of {self.total >> 20} MiB)", flush=True)


class _OffsetWriter:
    """A file whose tell() counts from `base`: the payload of a split pack keeps the offsets it would have after the runner."""

    def __init__(self, f, base: int) -> None:
        self.f = f
        self.base = base

    def tell(self) -> int:
        return self.base + self.f.tell()

    def write(self, data: bytes) -> int:
        return self.f.write(data)


def _copy_disc_file_into_bundle(src_path: str, dst_file, progress: Optional[Callable[[int], None]] = None) -> List[Tuple[int, int, int]]:
    """Copies one disc file, 2048-aligned, leaving out pieces of zeros. Returns its spans: (offset in the file, bundle offset, length)."""
    _align_up_file(dst_file, 2048)
    spans: List[Tuple[int, int, int]] = []
    file_off = 0
    run: Optional[List[int]] = None  # [file offset, bundle offset, length] of the span being written
    with open(src_path, "rb") as sf:
        while True:
            chunk = sf.read(ZERO_PIECE)
            if not chunk:
                break
            if progress:
                progress(len(chunk))
            if chunk == _ZEROS[: len(chunk)]:
                if run:
                    spans.append((run[0], run[1], run[2]))
                    run = None
            else:
                if run is None:
                    run = [file_off, dst_file.tell(), 0]
                dst_file.write(chunk)
                run[2] += len(chunk)
            file_off += len(chunk)
    if run:
        spans.append((run[0], run[1], run[2]))
    return spans


def _append_file(src_path: str, dst) -> None:
    with open(src_path, "rb") as sf:
        while True:
            chunk = sf.read(4 * 1024 * 1024)
            if not chunk:
                break
            dst.write(chunk)


def _detect_binary_os(binary_path: str) -> str:
    """Detect target OS ('windows', 'linux', or 'macos') from executable header or extension."""
    try:
        with open(binary_path, "rb") as f:
            magic = f.read(4)
        if magic.startswith(b"MZ"):
            return "windows"
        if magic == b"\x7fELF":
            return "linux"
        if magic in (
            b"\xfe\xed\xfa\xce",
            b"\xfe\xed\xfa\xcf",
            b"\xce\xfa\xed\xfe",
            b"\xcf\xfa\xed\xfe",
        ):
            return "macos"
    except OSError:
        pass
    if binary_path.lower().endswith(".exe"):
        return "windows"
    return "linux"


def _align_up_file(f, align: int) -> int:
    pos = f.tell()
    rem = pos % align
    if rem != 0:
        pad = align - rem
        f.write(b"\x00" * pad)
        pos += pad
    return pos


def _texture_pack_files(tex_pack_dir: str):
    """Return the usable (path, relative-name) replacements, with runtime duplicate and safety rules."""
    pack_root = os.path.realpath(tex_pack_dir)
    candidates = {}
    for root_dir, dirnames, filenames in os.walk(pack_root, followlinks=False):
        dirnames[:] = sorted(d for d in dirnames if not os.path.islink(os.path.join(root_dir, d)))
        for fname in sorted(filenames):
            low = fname.lower()
            if not (low.endswith(".png") or low.endswith(".dds")):
                continue
            fpath = os.path.join(root_dir, fname)
            if os.path.islink(fpath) or not os.path.isfile(fpath):
                continue
            real = os.path.realpath(fpath)
            try:
                if os.path.commonpath((pack_root, real)) != pack_root:
                    continue
            except ValueError:
                continue
            if os.path.getsize(fpath) > 64 * 1024 * 1024:
                print(f"[bundle] skipped over-64-MiB texture: {fpath}")
                continue
            rel = os.path.relpath(fpath, pack_root).replace("\\", "/")
            if rel.startswith("..") or "/../" in rel or rel.startswith("/"):
                continue
            key = os.path.splitext(os.path.basename(rel))[0]
            old = candidates.get(key)
            # Match the runtime: DDS beats PNG; equal extensions use the lexicographically first path.
            if (old is None or (low.endswith(".dds") and old[1].lower().endswith(".png"))
                    or (os.path.splitext(old[1])[1].lower() == os.path.splitext(rel)[1].lower() and rel < old[1])):
                candidates[key] = (fpath, rel)
    if len(candidates) > 65536:
        raise ValueError("texture pack exceeds 65536 usable replacements")
    path_bytes = 0
    result = []
    for fpath, rel in sorted(candidates.values(), key=lambda item: item[1]):
        path_bytes += len(rel.encode("utf-8"))
        if path_bytes > 16 * 1024 * 1024:
            raise ValueError("texture pack path data exceeds 16 MiB")
        result.append((fpath, rel))
    return result


def _trophy_asset_files(trophy_assets_dir: str):
    """Return usable (path, relative-name) trophy assets (.png/.json), skipping symlinks and unsafe paths."""
    root = os.path.realpath(trophy_assets_dir)
    result = []
    for root_dir, dirnames, filenames in os.walk(root, followlinks=False):
        dirnames[:] = sorted(d for d in dirnames if not os.path.islink(os.path.join(root_dir, d)))
        for fname in sorted(filenames):
            low = fname.lower()
            if not (low.endswith(".png") or low.endswith(".json")):
                continue
            fpath = os.path.join(root_dir, fname)
            if os.path.islink(fpath) or not os.path.isfile(fpath):
                continue
            real = os.path.realpath(fpath)
            try:
                if os.path.commonpath((root, real)) != root:
                    continue
            except ValueError:
                continue
            rel = os.path.relpath(fpath, root).replace("\\", "/")
            if os.path.isabs(rel) or rel == ".." or rel.startswith("../") or "/../" in rel or rel.startswith("/"):
                continue
            result.append((fpath, rel))
    result.sort(key=lambda item: item[1])
    return result


def _copy_file_into_bundle(src_path: str, dst_file, align: int = 64) -> Tuple[int, int]:
    offset = _align_up_file(dst_file, align)
    size = 0
    with open(src_path, "rb") as sf:
        while True:
            chunk = sf.read(4 * 1024 * 1024)
            if not chunk:
                break
            dst_file.write(chunk)
            size += len(chunk)
    return offset, size


def _write_bytes_into_bundle(payload: bytes, dst_file, align: int = 64) -> Tuple[int, int]:
    offset = _align_up_file(dst_file, align)
    dst_file.write(payload)
    return offset, len(payload)


def _patch_iso9660_dir_record_in_meta(
    meta_buf: bytearray,
    iso_path: str,
    old_sec: int,
    old_size: int,
    new_sec: int,
    new_size: int,
) -> bool:
    """
    Locate and patch an ISO-9660 directory record inside `disc_meta.bin` (`meta_buf`)
    when an extracted file in `disc_files/layer0/` has been modified in size/LBA.
    """
    base_name = os.path.basename(iso_path).upper()
    needle = struct.pack("<I", old_sec) + struct.pack(">I", old_sec) + struct.pack(
        "<I", old_size
    ) + struct.pack(">I", old_size)
    replacement = struct.pack("<I", new_sec) + struct.pack(">I", new_sec) + struct.pack(
        "<I", new_size
    ) + struct.pack(">I", new_size)

    patched = False
    search_pos = 0
    while True:
        idx = meta_buf.find(needle, search_pos)
        if idx == -1:
            break
        rec_start = idx - 2
        if rec_start >= 0 and rec_start + 34 <= len(meta_buf):
            rec_len = meta_buf[rec_start]
            name_len = meta_buf[rec_start + 32]
            if rec_len >= 33 + name_len and rec_start + rec_len <= len(meta_buf):
                raw_name = bytes(
                    meta_buf[rec_start + 33 : rec_start + 33 + name_len]
                ).decode("latin1", errors="ignore").upper()
                clean_name = raw_name.split(";")[0]
                if clean_name == base_name:
                    meta_buf[idx : idx + 16] = replacement
                    patched = True
        search_pos = idx + 1
    return patched


def _fnv1a64(h: int, data: bytes) -> int:
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def _windows_cross_cxx(repo_root: str) -> str:
    return os.path.join(repo_root, "third_party", "llvm-mingw", "bin", "x86_64-w64-mingw32-clang++")


def _ee_live_cpu_size(repo_root: str, cxx: str) -> int:
    # Read the target ABI's constant from Clang IR without running a target executable.
    source = (
        '#include "ps2/cpu.hpp"\n'
        'extern "C" const unsigned long long ps2_pack_cpu_size = sizeof(ps2::Cpu);\n'
    )
    includes = os.path.join(repo_root, "runtime", "include")
    ir = subprocess.run(
        [cxx, "-std=c++20", f"-I{includes}", "-x", "c++", "-S", "-emit-llvm", "-o", "-", "-"],
        input=source, text=True, stdout=subprocess.PIPE, check=True,
    ).stdout
    match = re.search(r"^@ps2_pack_cpu_size = .*\bconstant i64 (\d+),", ir, re.MULTILINE)
    if not match:
        raise ValueError(f"Could not determine EE live CPU layout from {cxx}")
    return int(match[1])


def _ee_live_flags(target_os: str, avx2: bool, fma: bool) -> list[str]:
    # The stamp excludes optimization levels from live_build.cpp's compile_flags().
    flags = ["-std=c++20", "-DNDEBUG", "-ffp-contract=off", "-w"]
    if avx2:
        flags.append("-mavx2")
    if fma:
        flags.append("-mfma")
    if target_os != "windows":
        flags.extend(["-fPIC", "-fvisibility=hidden"])
    return flags


def compute_ee_live_stamp(
    repo_root: str,
    elf_path: str,
    target_os: str = "windows",
    avx2: bool = True,
    sizeof_cpu: Optional[int] = None,
    fma: bool = False,
) -> int:
    """
    Compute the 64-bit FNV-1a `ee-live` stamp matching `runtime/src/ee_live.cpp`.
    """
    source = os.path.join(repo_root, "runtime", "src", "ee_live.cpp")
    with open(source, "rb") as sf:
        version = re.search(
            rb'^constexpr const char \*kGeneratorVersion\s*=\s*"([^"\r\n]+)";', sf.read(), re.MULTILINE,
        )
    if not version:
        raise ValueError(f"Could not read the EE live generator version from {source}")
    h = _fnv1a64(0xCBF29CE484222325, version[1])
    for hdr_name in ("cpu", "fpu", "vu", "memory", "mmi", "generated", "ee_live_abi"):
        hdr_path = os.path.join(repo_root, "runtime", "include", "ps2", f"{hdr_name}.hpp")
        with open(hdr_path, "rb") as hf:
            # CMake's embedded raw string has LF even when Git checks out CRLF.
            h = _fnv1a64(h, hf.read().replace(b"\r\n", b"\n"))
    for f in _ee_live_flags(target_os, avx2, fma):
        h = _fnv1a64(h, f.encode("utf-8") + b"\x00")
    with open(elf_path, "rb") as ef:
        h = _fnv1a64(h, ef.read())
    if sizeof_cpu is None:
        cxx = _windows_cross_cxx(repo_root) if target_os == "windows" else "clang++"
        sizeof_cpu = _ee_live_cpu_size(repo_root, cxx)
    h = _fnv1a64(h, struct.pack("<Q", sizeof_cpu))
    return h


def cross_compile_ee_live_for_windows(
    repo_root: str,
    elf_path: str,
    linux_ee_live_dir: str,
    win_ee_live_dir: str,
) -> int:
    """
    Cross-compile preserved `work-<id>/src/*.cpp` directories from `linux_ee_live_dir`
    into self-contained Windows x86_64 `.dll`s in `win_ee_live_dir`.
    """
    if not os.path.isdir(linux_ee_live_dir):
        return 0
    cxx = _windows_cross_cxx(repo_root)
    if not os.path.isfile(cxx):
        return 0

    # ensure_windows_binary configures the pack runner for AVX2 without FMA.
    win_stamp = compute_ee_live_stamp(repo_root, elf_path)
    win_prefix = f"{win_stamp >> 32:08x}"
    linux_cpu_size = _ee_live_cpu_size(repo_root, "clang++")
    linux_stamps = {
        compute_ee_live_stamp(repo_root, elf_path, "linux", avx2, sizeof_cpu=linux_cpu_size, fma=fma)
        for avx2 in (False, True) for fma in (False, True)
    }

    os.makedirs(win_ee_live_dir, exist_ok=True)
    inc_dir = os.path.join(repo_root, "runtime", "include")
    cache_files = sorted(os.listdir(linux_ee_live_dir))
    converted = set()
    for fname in cache_files:
        if not fname.startswith("work-"):
            continue
        lib_id = fname[5:]
        src_dir = os.path.join(linux_ee_live_dir, fname, "src")
        table_cpp = os.path.join(src_dir, "table.cpp")
        if not os.path.isfile(table_cpp):
            continue
        with open(table_cpp, "r", encoding="utf-8") as tf:
            txt = tf.read()
        stamp = re.search(r"ps2_ee_live_stamp\(\)\s*\{\s*return\s+0x([0-9A-Fa-f]{1,16})ull;\s*\}", txt)
        if not stamp or int(stamp[1], 16) not in linux_stamps:
            continue
        source_prefix = f"{int(stamp[1], 16) >> 32:08x}"
        dll_path = os.path.join(win_ee_live_dir, f"{win_prefix}-{lib_id}.dll")
        if os.path.isfile(dll_path):
            converted.add(f"{source_prefix}-{lib_id}.so")
            continue

        with tempfile.TemporaryDirectory(prefix=".tmp-work-", dir=win_ee_live_dir) as tmp_work:
            shutil.copytree(src_dir, tmp_work, dirs_exist_ok=True)

            with open(os.path.join(tmp_work, "table.cpp"), "w", encoding="utf-8") as tf:
                tf.write(txt[:stamp.start(1)] + f"{win_stamp:016X}" + txt[stamp.end(1):])

            opt = "-O0" if lib_id.endswith("q") else "-O1"
            cpp_files = sorted(
                [
                    os.path.join(tmp_work, f)
                    for f in os.listdir(tmp_work)
                    if f.endswith(".cpp")
                ],
                key=lambda p: os.path.getsize(p),
                reverse=True,
            )
            flags = [*_ee_live_flags("windows", avx2=True, fma=False), opt, f"-I{inc_dir}"]

            def _compile_unit(cpp_path: str) -> str:
                obj_path = cpp_path[:-4] + ".obj"
                subprocess.run(
                    [cxx, *flags, "-c", cpp_path, "-o", obj_path],
                    check=True,
                )
                return obj_path

            with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
                objs = list(ex.map(_compile_unit, cpp_files))

            subprocess.run(
                [
                    cxx,
                    "-shared",
                    "-DNDEBUG",
                    "-ffp-contract=off",
                    "-w",
                    "-mavx2",
                    "-static",
                    "-static-libgcc",
                    "-static-libstdc++",
                    *objs,
                    "-o",
                    os.path.join(tmp_work, "library.dll"),
                ],
                check=True,
            )
            os.replace(os.path.join(tmp_work, "library.dll"), dll_path)
        print(
            f"[ps2-bundler] Cross-compiled Windows ee-live DLL: {os.path.basename(dll_path)} "
            f"({os.path.getsize(dll_path):,} bytes)"
        )
        converted.add(f"{source_prefix}-{lib_id}.so")

    # A marker describes a whole image, not an individual library. Carry it over only for
    # a current Linux cache whose libraries all made it to Windows.
    linux_libraries = {name for name in cache_files if name.endswith(".so")}
    complete = {name.partition("-")[0] for name in linux_libraries & converted}
    complete.difference_update(name.partition("-")[0] for name in linux_libraries - converted)
    for fname in cache_files:
        prefix, sep, image = fname.partition("-whole-")
        if sep and prefix in complete and image.endswith(".mark"):
            dst_mark = os.path.join(win_ee_live_dir, f"{win_prefix}-whole-{image}")
            if not os.path.isfile(dst_mark):
                shutil.copy2(os.path.join(linux_ee_live_dir, fname), dst_mark)
    return len(converted)


def ensure_windows_binary(repo_root: str, game_name: str) -> str:
    """
    Ensure `build/win-<game_name>/ps2run.exe` is compiled using `cmake/win-x86_64-mingw.cmake`.
    """
    win_build_dir = os.path.join(repo_root, "build", f"win-{game_name}")
    exe_path = os.path.join(win_build_dir, "ps2run.exe")
    toolchain_file = os.path.join(repo_root, "cmake", "win-x86_64-mingw.cmake")
    generated_dir = os.path.join(repo_root, "generated", game_name)
    cxx = _windows_cross_cxx(repo_root)
    if not os.path.isfile(cxx):
        fetch_script = os.path.join(repo_root, "scripts", "fetch_win_cross.sh")
        if os.path.isfile(fetch_script):
            print("[ps2-bundler] Fetching Windows cross-compilation toolchain...")
            subprocess.run(["sh", fetch_script], cwd=repo_root, check=True)
    if not os.path.isfile( os.path.join(win_build_dir, "build.ninja")):
        print(f"[ps2-bundler] Configuring Windows x86_64 build in {win_build_dir}...")
        subprocess.run(
            [
                "cmake",
                "-B",
                win_build_dir,
                "-G",
                "Ninja",
                "-DCMAKE_BUILD_TYPE=Release",
                f"-DCMAKE_TOOLCHAIN_FILE={toolchain_file}",
                "-DCMAKE_CXX_FLAGS=-mavx2 -ffp-contract=off",
                f"-DPS2_GENERATED={generated_dir}",
            ],
            cwd=repo_root,
            check=True,
        )
    print(f"[ps2-bundler] Building Windows executable {exe_path}...")
    subprocess.run(["ninja", "-C", win_build_dir, "ps2run"], cwd=repo_root, check=True)
    if not os.path.isfile(exe_path):
        raise FileNotFoundError(f"Failed to produce Windows binary: {exe_path}")
    return exe_path


def build_single_file_bundle(
    binary_path: str,
    disc_dir: str,
    output_path: str,
    elf_path: Optional[str] = None,
    translations_dir: Optional[str] = None,
    ee_live_dir: Optional[str] = None,
    vu1_live_dir: Optional[str] = None,
    tex_pack_dir: Optional[str] = None,
    patches_path: Optional[str] = None,
    patched_elf_path: Optional[str] = None,
    widescreen: bool = False,
    trophy_assets_dir: Optional[str] = None,
    include_dxc: bool = True,
    game_id: Optional[str] = None,
    store: bool = False,
    threads: Optional[int] = None,
    block_size: int = BLOCK_SIZE,
) -> Dict[str, object]:
    """
    Create a self-contained single-file executable (`output_path`) by concatenating
    `binary_path` with a `PS2PACK2` payload (`PS2PACK1` with store=True) containing:
      - `boot.elf` and `boot_name.txt`
      - `translations/*.json` (optional)
      - `ee-live/*` and `vu1-live/*` pre-compiled cache libraries matching the binary's OS
      - `disc_meta.bin` and all virtual disc files from `disc_dir` (with automatic
        ISO-9660 size/LBA patching if any extracted file was modified on disk); in a
        PS2PACK2 pack the disc files are compressed in blocks (see BLOCK_SIZE)
    A Windows pack that comes out at 4 GiB or more is two files: `output_path` (the runner and the
    name of its data file) and `<name>.ps2pack`, which holds the whole pack.
    """
    t0 = time.time()
    if not os.path.isfile(binary_path):
        raise FileNotFoundError(f"Runner binary not found: {binary_path}")
    target_os = _detect_binary_os(binary_path)
    allowed_lib_exts = (
        (".dll", ".mark")
        if target_os == "windows"
        else ((".dylib", ".mark") if target_os == "macos" else (".so", ".mark"))
    )

    manifest_path = os.path.join(disc_dir, "disc_manifest.tsv")
    meta_path = os.path.join(disc_dir, "disc_meta.bin")
    info_path = os.path.join(disc_dir, "disc_info.json")
    if not os.path.isfile(manifest_path) or not os.path.isfile(meta_path):
        raise FileNotFoundError(
            f"Virtual disc folder is missing disc_manifest.tsv or disc_meta.bin: {disc_dir}"
        )

    disc_info: Dict[str, object] = {}
    if os.path.isfile(info_path):
        with open(info_path, "r", encoding="utf-8") as jf:
            disc_info = json.load(jf)

    boot_elf_rel = str(disc_info.get("boot_elf") or "")
    boot_raw = str(disc_info.get("boot_raw") or "")
    detected_game_id = str(game_id or disc_info.get("disc_id") or "ps2game")

    if not elf_path:
        if boot_elf_rel:
            candidate = os.path.join(disc_dir, "layer0", boot_elf_rel)
            if os.path.isfile(candidate):
                elf_path = candidate
    if not elf_path or not os.path.isfile(elf_path):
        raise FileNotFoundError(
            f"Could not locate guest boot ELF (pass --elf explicitly or ensure layer0/{boot_elf_rel} exists)"
        )
    if not boot_raw:
        boot_name = boot_elf_rel or os.path.basename(elf_path)
        boot_raw = f"cdrom0:\\{boot_name};1"

    os.makedirs(os.path.dirname(os.path.abspath(output_path)) or ".", exist_ok=True)

    # Tuple layout: (kind, disk_offset, bundle_offset, byte_length, vpath)
    toc_entries: List[Tuple[int, int, int, int, str]] = []

    total_sectors = 0
    layer1_start = 0
    meta_spans: List[Tuple[int, int, int]] = []
    file_rows: List[Tuple[int, int, int, str, str]] = []

    with open(manifest_path, "r", encoding="utf-8") as mf:
        for raw_line in mf:
            line = raw_line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split("\t")
            if parts[0] == "TOTAL_SECTORS":
                total_sectors = int(parts[1])
                if len(parts) >= 4:
                    layer1_start = int(parts[3])
            elif parts[0] == "META":
                meta_spans.append((int(parts[1]), int(parts[2]), int(parts[3])))
            elif parts[0] == "FILE":
                file_rows.append(
                    (int(parts[1]), int(parts[2]), int(parts[3]), parts[4], parts[5])
                )

    with open(meta_path, "rb") as mf_bin:
        meta_buf = bytearray(mf_bin.read())

    # Check if any extracted file in disc_dir was modified in size by the user (modding)
    resolved_file_rows: List[Tuple[int, int, int, str, str]] = []
    modified_files_count = 0
    for layer_idx, sec, manifest_size, iso_path, local_rel in file_rows:
        src_file = os.path.join(disc_dir, local_rel)
        if not os.path.isfile(src_file):
            if manifest_size == 0:
                continue
            raise FileNotFoundError(
                f"Missing virtual disc file referenced by manifest: {src_file}"
            )
        actual_size = os.path.getsize(src_file)
        new_sec = sec
        if actual_size != manifest_size:
            modified_files_count += 1
            old_sectors = (manifest_size + 2047) // 2048
            new_sectors = (actual_size + 2047) // 2048
            if new_sectors > old_sectors:
                new_sec = total_sectors
                total_sectors += new_sectors
            _patch_iso9660_dir_record_in_meta(
                meta_buf, iso_path, sec, manifest_size, new_sec, actual_size
            )
        resolved_file_rows.append((layer_idx, new_sec, actual_size, iso_path, local_rel))

    exe_size = os.path.getsize(binary_path)
    bundle_start = (exe_size + 4095) // 4096 * 4096
    limit = WINDOWS_PROGRAM_LIMIT if target_os == "windows" else None
    data_path = data_file_path(output_path)
    part_path = part_file_path(output_path)

    # The pack is written as the runner with the payload appended, under a temporary name. At the end it is renamed: to the program
    # when it is small enough for one file (always on Linux), else to the data file <name>.ps2pack, and the program becomes the
    # runner plus the name of that file. So nothing is copied twice whichever way it ends; the data file of a two-file pack holds
    # the runner too (about 60 MB), which the runtime reads like a one-file pack.
    shutil.copyfile(binary_path, part_path)
    stream: Optional[_BlockStream] = None
    try:
        with open(part_path, "ab") as out_raw:
            out = _OffsetWriter(out_raw, 0)
            _align_up_file(out, 4096)
            assert out.tell() == bundle_start

            # 1. Embed boot.elf (or patched_boot.elf if provided) & boot_name.txt
            if patched_elf_path and os.path.isfile(patched_elf_path):
                pboot_off, pboot_sz = _copy_file_into_bundle(patched_elf_path, out, align=64)
                toc_entries.append((KIND_ASSET, 0, pboot_off, pboot_sz, "patched_boot.elf"))
            else:
                boot_off, boot_sz = _copy_file_into_bundle(elf_path, out, align=64)
                toc_entries.append((KIND_ASSET, 0, boot_off, boot_sz, "boot.elf"))

            boot_arg_off, boot_arg_sz = _write_bytes_into_bundle(
                boot_raw.encode("utf-8"), out, align=16
            )
            toc_entries.append((KIND_ASSET, 0, boot_arg_off, boot_arg_sz, "boot_name.txt"))

            # 1b. Embed optional patches.txt and widescreen.txt
            patches_bundled = False
            if patches_path and os.path.isfile(patches_path):
                poff, psz = _copy_file_into_bundle(patches_path, out, align=16)
                toc_entries.append((KIND_ASSET, 0, poff, psz, "patches.txt"))
                patches_bundled = True

            if widescreen:
                woff, wsz = _write_bytes_into_bundle(b"1", out, align=16)
                toc_entries.append((KIND_ASSET, 0, woff, wsz, "widescreen.txt"))

            # 2. Embed translation JSON dictionaries if provided
            trans_count = 0
            if translations_dir and os.path.isdir(translations_dir):
                for fname in sorted(os.listdir(translations_dir)):
                    if not fname.endswith(".json"):
                        continue
                    fpath = os.path.join(translations_dir, fname)
                    if not os.path.isfile(fpath):
                        continue
                    toff, tsz = _copy_file_into_bundle(fpath, out, align=16)
                    toc_entries.append(
                        (KIND_ASSET, 0, toff, tsz, f"translations/{fname}")
                    )
                    trans_count += 1

            # 3. Embed pre-compiled ee-live and vu1-live cache files matching the binary's target OS
            ee_live_count = 0
            if ee_live_dir and os.path.isdir(ee_live_dir):
                for fname in sorted(os.listdir(ee_live_dir)):
                    if not fname.endswith(allowed_lib_exts):
                        continue
                    fpath = os.path.join(ee_live_dir, fname)
                    if not os.path.isfile(fpath):
                        continue
                    loff, lsz = _copy_file_into_bundle(fpath, out, align=64)
                    toc_entries.append((KIND_ASSET, 0, loff, lsz, f"ee-live/{fname}"))
                    ee_live_count += 1

            vu1_live_count = 0
            if vu1_live_dir and os.path.isdir(vu1_live_dir):
                for fname in sorted(os.listdir(vu1_live_dir)):
                    if not fname.endswith(allowed_lib_exts[0]):
                        continue
                    fpath = os.path.join(vu1_live_dir, fname)
                    if not os.path.isfile(fpath):
                        continue
                    voff, vsz = _copy_file_into_bundle(fpath, out, align=64)
                    toc_entries.append((KIND_ASSET, 0, voff, vsz, f"vu1-live/{fname}"))
                    vu1_live_count += 1

            # 3b. Embed DXC shader compiler DLLs for Windows bundles so Direct3D 12 uses DXC instead of slow FXC
            dxc_count = 0
            if target_os == "windows" and include_dxc:
                repo_dxc = os.path.join(
                    os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))),
                    "third_party",
                    "dxc",
                )
                for cand_dir in (os.path.dirname(os.path.abspath(binary_path)), repo_dxc):
                    c_dll = os.path.join(cand_dir, "dxcompiler.dll")
                    i_dll = os.path.join(cand_dir, "dxil.dll")
                    if (os.path.isfile(c_dll) and os.path.isfile(i_dll)
                            and not os.path.islink(c_dll) and not os.path.islink(i_dll)):
                        for dll_name, dll_path in (("dxcompiler.dll", c_dll), ("dxil.dll", i_dll)):
                            doff, dsz = _copy_file_into_bundle(dll_path, out, align=64)
                            toc_entries.append((KIND_ASSET, 0, doff, dsz, f"dxc/{dll_name}"))
                            dxc_count += 1
                        break

            # 3c. Embed optional PCSX2 replacement textures (.png / .dds)
            tex_pack_count = 0
            if tex_pack_dir and os.path.isdir(tex_pack_dir):
                for fpath, rel in _texture_pack_files(tex_pack_dir):
                    toff, tsz = _copy_file_into_bundle(fpath, out, align=64)
                    toc_entries.append((KIND_ASSET, 0, toff, tsz, f"tex-pack/{rel}"))
                    tex_pack_count += 1

            # 3d. Embed optional trophy assets (.png / .json)
            trophy_asset_count = 0
            if trophy_assets_dir and os.path.isdir(trophy_assets_dir):
                for fpath, rel in _trophy_asset_files(trophy_assets_dir):
                    aoff, asz = _copy_file_into_bundle(fpath, out, align=64)
                    toc_entries.append((KIND_ASSET, 0, aoff, asz, f"trophy-assets/{rel}"))
                    trophy_asset_count += 1

            # 4. Embed disc_meta.bin (aligned to 2048-byte sector boundary, with any modded file patches)
            meta_bundle_off, _ = _write_bytes_into_bundle(bytes(meta_buf), out, align=2048)
            for sec, cnt, m_off in meta_spans:
                toc_entries.append(
                    (
                        KIND_DISC_SPAN,
                        sec * 2048,
                        meta_bundle_off + m_off,
                        cnt * 2048,
                        "__META__",
                    )
                )

            # 5. Embed all virtual disc files (sector-aligned to 2048 bytes; pieces of zeros left out): into the packed stream of
            #    compressed blocks, or (store=True) straight into the file as before
            unique_sizes: Dict[str, int] = {}
            for _layer, _sec, size_b, _iso, local_rel in resolved_file_rows:
                if size_b > 0:
                    unique_sizes[local_rel] = size_b
            progress = _Progress(sum(unique_sizes.values()))
            span_flags = 0
            dst = out
            if not store:
                _align_up_file(out, 64)
                stream = _BlockStream(out, block_size=block_size, threads=threads)
                dst = stream
                span_flags = FLAG_PACKED
            written_files: Dict[str, List[Tuple[int, int, int]]] = {}
            disc_file_count = 0
            zero_bytes_left_out = 0
            for layer_idx, sec, size_b, iso_path, local_rel in resolved_file_rows:
                if size_b <= 0:
                    continue
                if local_rel in written_files:
                    spans = written_files[local_rel]
                else:
                    src_file = os.path.join(disc_dir, local_rel)
                    spans = _copy_disc_file_into_bundle(src_file, dst, progress)
                    written_files[local_rel] = spans
                    zero_bytes_left_out += size_b - sum(sp[2] for sp in spans)
                for file_off, b_off, length in spans:
                    length = min(length, size_b - file_off)
                    if length > 0:
                        toc_entries.append(
                            (KIND_DISC_SPAN, sec * 2048 + file_off, b_off, length, iso_path, span_flags)
                        )
                disc_file_count += 1
            progress(0)

            stream_size = 0
            if stream is not None:
                stream_size = stream.tell()
                stream.close()
                index = stream.index_bytes()
                index_off, _ = _write_bytes_into_bundle(index, out, align=64)
                toc_entries.append((KIND_BLOCK_INDEX, stream_size, index_off, len(index), "__BLOCKS__"))

            # 6. Serialize TOC
            toc_offset = _align_up_file(out, 64)
            toc_chunks: List[bytes] = []
            for entry in toc_entries:
                kind, disk_off, b_off, byte_len, vpath = entry[:5]
                flags = entry[5] if len(entry) > 5 else 0
                vpath_bytes = vpath.encode("utf-8")
                hdr = TOC_ENTRY_STRUCT.pack(
                    kind,
                    flags,
                    0,
                    len(vpath_bytes),
                    disk_off,
                    b_off,
                    byte_len,
                )
                toc_chunks.append(hdr + vpath_bytes)
            toc_blob = b"".join(toc_chunks)
            out.write(toc_blob)
            toc_size = len(toc_blob)

            # 7. Write 64-byte Ps2BundleFooter
            game_id_bytes = detected_game_id.encode("ascii", errors="ignore")[:15].ljust(
                16, b"\x00"
            )
            footer = FOOTER_STRUCT.pack(
                BUNDLE_MAGIC if store else BUNDLE_MAGIC_V2,
                bundle_start,
                toc_offset,
                toc_size,
                total_sectors,
                layer1_start,
                len(toc_entries),
                game_id_bytes,
            )
            out.write(footer)
            final_size = out.tell()
    except BaseException:
        if stream is not None:
            stream.pool.shutdown(wait=False, cancel_futures=True)
        try:
            os.remove(part_path)
        except OSError:
            pass
        raise

    # One file or two, from the real size of the pack.
    split = limit is not None and final_size > limit
    if split:
        print("[ps2-bundler] the pack is 4 GiB or more, too big for one Windows program: writing it as two files", flush=True)
        os.replace(part_path, data_path)
        name_bytes = os.path.basename(data_path).encode("utf-8")
        shutil.copyfile(binary_path, output_path)
        with open(output_path, "ab") as prog:
            prog.write(name_bytes + struct.pack("<I", len(name_bytes)) + SPLIT_MAGIC)
    else:
        os.replace(part_path, output_path)
        if os.path.exists(data_path):
            os.remove(data_path)  # a data file of an earlier, bigger pack of the same name: this program does not use it
    program_size = os.path.getsize(output_path)
    data_size = os.path.getsize(data_path) if split else 0

    # Ensure executable permission bit is set on POSIX
    st = os.stat(output_path)
    os.chmod(output_path, st.st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    elapsed = time.time() - t0
    disc_bytes = sum(unique_sizes.values())
    summary = {
        "output_path": output_path,
        "target_os": target_os,
        "format": 1 if store else 2,
        "exe_size_bytes": exe_size,
        "final_size_bytes": final_size,
        "program_size_bytes": program_size,
        "data_path": data_path if split else None,
        "data_size_bytes": data_size,
        "zero_bytes_left_out": zero_bytes_left_out,
        "disc_bytes": disc_bytes,
        "stream_bytes": stream_size,
        "packed_bytes": stream.stored_bytes if stream else 0,
        "blocks": len(stream.blocks) if stream else 0,
        "stored_blocks": stream.stored_blocks if stream else 0,
        "shared_blocks": stream.shared_blocks if stream else 0,
        "game_id": detected_game_id,
        "boot_raw": boot_raw,
        "total_sectors": total_sectors,
        "toc_count": len(toc_entries),
        "disc_files": disc_file_count,
        "modified_disc_files": modified_files_count,
        "translation_files": trans_count,
        "ee_live_files": ee_live_count,
        "vu1_live_files": vu1_live_count,
        "dxc_files": dxc_count,
        "tex_pack_files": tex_pack_count,
        "trophy_asset_files": trophy_asset_count,
        "patches_bundled": patches_bundled,
        "widescreen_bundled": bool(widescreen),
        "elapsed_sec": elapsed,
    }
    mod_note = f" ({modified_files_count} modded size/LBA patched)" if modified_files_count else ""
    split_note = (
        f"  - Split       : too big for one Windows program file (4 GiB and more are refused), so the game is in\n"
        f"                  {data_path} ({data_size:,} bytes); keep it in the same folder as the program\n"
        if split else ""
    )
    pack_note = (
        f"  - Compressed  : disc files {stream_size / (1 << 20):,.0f} MiB -> {stream.stored_bytes / (1 << 20):,.0f} MiB "
        f"({100.0 * stream.stored_bytes / max(1, stream_size):.1f} %), {len(stream.blocks):,} blocks of {block_size >> 10} KiB, "
        f"{stream.stored_blocks:,} kept as they are, {stream.shared_blocks:,} repeats shared\n"
        if stream else "  - Compressed  : no (PS2PACK1)\n"
    )
    print(
        f"[ps2-bundler] Built single-file executable ({target_os}): {output_path}\n"
        f"  - Base runner : {exe_size / (1 << 20):.2f} MiB\n"
        f"  - Total size  : {(program_size + data_size) / (1 << 30):.2f} GiB ({program_size + data_size:,} bytes; "
        f"{zero_bytes_left_out / (1 << 20):.0f} MiB of zeros left out)\n"
        f"{pack_note}"
        f"{split_note}"
        f"  - Game ID     : {detected_game_id} ({boot_raw}, {total_sectors} sectors)\n"
        f"  - Embedded    : {disc_file_count} disc files{mod_note}, {trans_count} translation JSONs, "
        f"{ee_live_count} ee-live files, {vu1_live_count} vu1-live files"
        f"{f', {dxc_count} DXC DLLs' if dxc_count else ''}"
        f"{f', {tex_pack_count} replacement textures' if tex_pack_count else ''}\n"
        f"  - Completed in {elapsed:.1f}s",
        flush=True,
    )
    return summary


def bundle_game_targets(
    repo_root: str,
    game_name: Optional[str] = None,
    target_os: str = "auto",
    binary_path: Optional[str] = None,
    disc_dir: Optional[str] = None,
    output_path: Optional[str] = None,
    elf_path: Optional[str] = None,
    translations_dir: Optional[str] = None,
    ee_live_dir: Optional[str] = None,
    vu1_live_dir: Optional[str] = None,
    tex_pack_dir: Optional[str] = None,
    patches_path: Optional[str] = None,
    patched_elf_path: Optional[str] = None,
    widescreen: bool = False,
    trophy_assets_dir: Optional[str] = None,
    game_id: Optional[str] = None,
    store: bool = False,
) -> List[Dict[str, object]]:
    """
    High-level multi-OS bundler:
      - If `--binary` is explicitly provided (and `--os` is `auto`), bundles that single binary into `--out`.
      - If `--game <name>` is provided (with `--os linux|windows|all`), resolves the game's extracted
        `disc_files/`, optional `extensions/<name>/translations/`, and per-OS binaries & `ee-live` caches,
        automatically cross-compiling the Windows runner and `ee-live` DLLs if needed.
    """
    if binary_path and target_os == "auto":
        if not disc_dir and game_name:
            disc_dir = os.path.join(repo_root, "games", game_name, "disc_files")
        if not disc_dir or not output_path:
            raise ValueError("--disc and --out are required when bundling an explicit --binary")
        return [
            build_single_file_bundle(
                binary_path=binary_path,
                disc_dir=disc_dir,
                output_path=output_path,
                elf_path=elf_path,
                translations_dir=translations_dir,
                ee_live_dir=ee_live_dir,
                vu1_live_dir=vu1_live_dir,
                tex_pack_dir=tex_pack_dir,
                patches_path=patches_path,
                patched_elf_path=patched_elf_path,
                widescreen=widescreen,
                trophy_assets_dir=trophy_assets_dir,
                game_id=game_id or game_name,
                store=store,
            )
        ]

    if not game_name:
        raise ValueError("Provide either --game <name> [--os linux|windows|all] or explicit --binary/--disc/--out")

    resolved_disc = disc_dir or os.path.join(repo_root, "games", game_name, "disc_files")
    resolved_trans = translations_dir
    if resolved_trans is None:
        cand_trans = os.path.join(repo_root, "extensions", game_name, "translations")
        if os.path.isdir(cand_trans):
            resolved_trans = cand_trans

    info_path = os.path.join(resolved_disc, "disc_info.json")
    boot_elf_rel = ""
    if os.path.isfile(info_path):
        with open(info_path, "r", encoding="utf-8") as jf:
            boot_elf_rel = str(json.load(jf).get("boot_elf") or "")
    resolved_elf = elf_path or (
        os.path.join(resolved_disc, "layer0", boot_elf_rel) if boot_elf_rel else None
    )

    os_list = ["linux", "windows"] if target_os in ("all", "auto") else [target_os.lower()]
    base_prefix = output_path or os.path.join(repo_root, "dist", game_name)
    # Strip trailing OS suffix if user passed e.g. dist/MonsterHunter2-Windows-x86_64.exe
    for suffix in ("-Linux-x86_64", "-Windows-x86_64.exe", ".exe"):
        if len(os_list) > 1 and base_prefix.endswith(suffix):
            base_prefix = base_prefix[: -len(suffix)]
            break

    results: List[Dict[str, object]] = []
    for os_target in os_list:
        if os_target == "linux":
            bin_p = binary_path or os.path.join(repo_root, "build", f"native-{game_name}", "ps2run")
            ee_dir = ee_live_dir or os.path.join(repo_root, "games", game_name, "ee-live")
            vu1_dir = vu1_live_dir or os.path.join(repo_root, "games", game_name, "vu1-live")
            if len(os_list) == 1 and output_path and not os.path.isdir(output_path):
                out_p = output_path
            else:
                out_p = f"{base_prefix}-Linux-x86_64"
        elif os_target == "windows":
            bin_p = binary_path or ensure_windows_binary(repo_root, game_name)
            linux_ee = os.path.join(repo_root, "games", game_name, "ee-live")
            win_ee = ee_live_dir or os.path.join(repo_root, "games", game_name, "ee-live-win")
            if resolved_elf and os.path.isfile(resolved_elf) and os.path.isdir(linux_ee):
                cross_compile_ee_live_for_windows(repo_root, resolved_elf, linux_ee, win_ee)
            ee_dir = win_ee
            vu1_dir = vu1_live_dir or os.path.join(repo_root, "games", game_name, "vu1-live-win")
            if len(os_list) == 1 and output_path and not os.path.isdir(output_path):
                out_p = output_path if output_path.lower().endswith(".exe") else f"{output_path}.exe"
            else:
                out_p = f"{base_prefix}-Windows-x86_64.exe"
        else:
            raise ValueError(f"Unsupported --os target: {os_target!r} (expected linux, windows, or all)")

        results.append(
            build_single_file_bundle(
                binary_path=bin_p,
                disc_dir=resolved_disc,
                output_path=out_p,
                elf_path=resolved_elf,
                translations_dir=resolved_trans,
                ee_live_dir=ee_dir,
                vu1_live_dir=vu1_dir,
                tex_pack_dir=tex_pack_dir,
                patches_path=patches_path,
                patched_elf_path=patched_elf_path,
                widescreen=widescreen,
                trophy_assets_dir=trophy_assets_dir,
                game_id=game_id or game_name,
                store=store,
            )
        )
    return results
