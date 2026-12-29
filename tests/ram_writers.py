#!/usr/bin/env python3
"""Nobody but this process's own instructions may write the PS2's main memory: pages of it are write-protected while a game runs
(runtime/src/code_watch.cpp, snapshot_pages.cpp, the depth round trip in gs/gs.cpp). An ordinary store into such a page faults and is let
through; a write the system makes for us (fread, ReadFile, recv, a file mapped over it) fails, and the game goes on with old bytes.

This looks through the sources for such calls and for new places that change the protection of memory. It is a search for names, not a proof:
a pointer that is handed on under another name is not seen. If it stops at your line: read into a buffer and copy, or, when the call has
nothing to do with main memory, add the line's file below and say why.

    python3 tests/ram_writers.py            # the sources beside this file
    python3 tests/ram_writers.py --self-test
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
# Calls that let the system write to memory we name.
SYSTEM = re.compile(r"\b(?:std::)?(?:fread|ReadFile|ReadFileEx|ReadFileScatter|recv|recvfrom|recvmsg|WSARecv|WSARecvFrom|read|pread|preadv|readv|getdelim|fgets|ReadProcessMemory|"
                    r"process_vm_readv|SDL_RWread|SDL_DequeueAudio|SDL_AudioStreamGet|aio_read)\s*\(")
# The names under which main memory is known.
RAM = re.compile(r"(?<!iop::)\bg_ram\b|\bPS2_RAM\b|\bee_ptr\s*\(|\bram_mirror\s*\(")
# Places that change protection or map memory at a fixed place. Each knows the others, or has memory of its own.
PROTECT = re.compile(r"\b(?:VirtualProtect|VirtualProtectEx|mprotect|MapViewOfFileEx|MapViewOfFile3|VirtualAlloc2|MAP_FIXED|madvise|DiscardVirtualMemory|VirtualUnlock|WriteProcessMemory|"
                     r"OpenExistingHeapFromAddress)\b")
KNOWN = {
    "runtime/src/code_watch.cpp": "the watch",
    "runtime/src/snapshot_pages.cpp": "save points: tells the watch first",
    "runtime/src/gs/queue.cpp": "the depth round trip: borrows its pages from the watch",
    "runtime/src/ee_tier1.cpp": "memory of its own, for code",
    "runtime/src/gs/pcsx2/wire.cpp": "memory of its own, a page that catches reads past the end",
    "runtime/src/gs/pcsx2/include/placeholder_memory.h": "names of the system's functions for PCSX2's own memory",
}


def arguments(text, at):
    """The text between the bracket at `at` and the one that closes it."""
    depth = 0
    for k in range(at, min(len(text), at + 2000)):
        depth += {"(": 1, ")": -1}.get(text[k], 0)
        if not depth:
            return text[at + 1:k]
    return text[at + 1:at + 2000]


def look(name, text):
    """What is wrong in one file: (line, why)."""
    # Comments go, their line breaks stay. A string that holds // loses its end, which does no harm here.
    text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m[0].count("\n"), text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    iop = name.startswith("runtime/src/iop/")   # there g_ram alone is the sound side's memory, ps2::g_ram the main one
    found = []
    for m in SYSTEM.finditer(text):
        given = arguments(text, m.end() - 1)
        hit = RAM.search(re.sub(r"\bg_ram\b", "", re.sub(r"\bps2::g_ram\b", "PS2_RAM", given)) if iop else given)
        if hit:
            found.append((text.count("\n", 0, m.start()) + 1, "the system writes into main memory: " + " ".join(text[m.start():m.end() + 80].split())))
    if name not in KNOWN:
        for m in PROTECT.finditer(text):
            found.append((text.count("\n", 0, m.start()) + 1, m[0] + " in a file that is not known to change the protection of memory"))
    return found


def self_test():
    bad = {
        "runtime/src/a.cpp": "int f() { return std::fread(g_ram + at,\n 1, n, file); }",
        "host/b.cpp": "ReadFile(h, ps2::g_ram + (a & 1), n, &got, nullptr);",
        "host/c.cpp": "in.read(reinterpret_cast<char *>(PS2_RAM + a), n);",
        "runtime/src/iop/d.cpp": "recv(s, ee_ptr(a), n, 0); fread(ps2::g_ram, 1, 2, f);",
        "runtime/src/e.cpp": "VirtualProtect(p, 4096, PAGE_READONLY, &old);",
    }
    good = {
        "runtime/src/a.cpp": "std::fread(buffer.data(), 1, n, f); std::memcpy(g_ram + a, buffer.data(), n); // fread(g_ram)",
        "runtime/src/iop/b.cpp": "fread(iop::g_ram + a, 1, n, f); fread(g_ram, 1, n, f);",
        "runtime/src/code_watch.cpp": "mprotect(p, 4096, PROT_READ);",
        "runtime/src/c.cpp": "std::fwrite(g_ram, 1, kRamSize, f);",
    }
    wrong = [n for n, t in bad.items() if not look(n, t)] + [n for n, t in good.items() if look(n, t)]
    if len(look("runtime/src/iop/d.cpp", bad["runtime/src/iop/d.cpp"])) != 2:
        wrong.append("both calls of iop/d.cpp")
    print("ram writers, self test: " + ("FAILED at " + ", ".join(wrong) if wrong else "PASS"))
    return bool(wrong)


def main():
    if self_test():
        return 1
    if "--self-test" in sys.argv:
        return 0
    files = [p for top in ("runtime", "host") for p in sorted((ROOT / top).rglob("*")) if p.suffix in (".cpp", ".hpp", ".h", ".mm", ".inc")]
    count = 0
    for p in files:
        name = p.relative_to(ROOT).as_posix()
        for line, why in look(name, p.read_text(encoding="utf-8", errors="replace")):
            print(f"{name}:{line}: {why}")
            count += 1
    print(f"ram writers: {len(files)} files, " + (f"FAILED, {count} places" if count else "PASS"))
    return 1 if count or len(files) < 50 else 0


if __name__ == "__main__":
    sys.exit(main())
