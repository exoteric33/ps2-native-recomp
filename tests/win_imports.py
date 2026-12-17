#!/usr/bin/env python
"""Guard: a Windows ps2run.exe may import only SDL2.dll and DLLs that are part of Windows.

Run from the repository root:  python tests/win_imports.py <ps2run.exe> [more .exe/.dll files]

Why: a player's PC has no compiler folder on its PATH. A DLL that lives only in llvm-mingw's folder
(libwinpthread-1.dll, libc++.dll, libunwind.dll, ...) makes Windows stop the program before main()
with 0xC0000135 and no log. The build PC always has that folder on its PATH, so the problem never
shows there. This test reads the PE import tables (normal and delay-load) with no tool needed.

Allowed: SDL2.dll, the api-ms-win-* / ext-ms-win-* API sets, and a named list of DLLs that ship in
System32 of every Windows 10 and 11 (below). Anything else fails. A function or an API set that came
with a later version of Windows 10 fails too (TOO_NEW below): Windows stops such a program the same way on
an older one, also when the function is never called. Look it up with GetProcAddress instead. Prints "win imports: N failed".
"""
import struct
import sys

# DLLs that exist in C:\Windows\System32 on every Windows 10/11 install (none of them comes from a compiler).
SYSTEM_DLLS = {
    "kernel32.dll", "kernelbase.dll", "ntdll.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "shell32.dll",
    "ole32.dll", "oleaut32.dll", "ws2_32.dll", "msvcrt.dll", "ucrtbase.dll", "bcrypt.dll", "userenv.dll",
    "imm32.dll", "winmm.dll", "setupapi.dll", "version.dll", "shlwapi.dll", "comdlg32.dll", "comctl32.dll",
    "crypt32.dll", "secur32.dll", "ncrypt.dll", "iphlpapi.dll", "cfgmgr32.dll", "bcryptprimitives.dll", "opengl32.dll", "synchronization.dll",
    "dwmapi.dll", "winspool.drv", "mswsock.dll", "rpcrt4.dll", "d3d11.dll", "d3d12.dll", "dxgi.dll", "d3dcompiler_47.dll",
    "hid.dll", "xinput1_4.dll", "dbghelp.dll", "psapi.dll", "wininet.dll", "dinput8.dll", "dsound.dll",
    "ole32.dll", "combase.dll", "uxtheme.dll", "shcore.dll", "powrprof.dll", "wldap32.dll", "normaliz.dll",
}
EXTRA_OK = {"sdl2.dll"}
SYSTEM_PREFIXES = ("api-ms-win-", "ext-ms-win-")

# Functions that the first Windows 10 (1507) does not have, with the version that brought them.
TOO_NEW = {
    "SetThreadDescription": "1607", "GetThreadDescription": "1607", "GetDpiForWindow": "1607", "GetDpiForSystem": "1607",
    "GetSystemMetricsForDpi": "1607", "AdjustWindowRectExForDpi": "1607", "SystemParametersInfoForDpi": "1607",
    "SetThreadDpiAwarenessContext": "1607", "GetThreadDpiAwarenessContext": "1607", "EnableNonClientDpiScaling": "1607",
    "GetWindowDpiAwarenessContext": "1607", "AreDpiAwarenessContextsEqual": "1607",
    "UnmapViewOfFile2": "1703", "MapViewOfFileNuma2": "1703", "SetProcessDpiAwarenessContext": "1703", "IsWow64Process2": "1709",
    "VirtualAlloc2": "1803", "VirtualAlloc2FromApp": "1803", "MapViewOfFile3": "1803", "MapViewOfFile3FromApp": "1803",
    "DXGIDeclareAdapterRemovalSupport": "1803", "CreatePseudoConsole": "1809", "ResizePseudoConsole": "1809", "ClosePseudoConsole": "1809",
    "CreateFileMapping2": "1809", "GetTempPath2A": "2004", "GetTempPath2W": "2004", "GetMachineTypeAttributes": "11", "TlsGetValue2": "11",
}
NEWEST_SET = {"api-ms-win-core-memory-l1-1-": 3}  # the last number of the API set that 1507 has


def too_new(dll, functions):
    """What this import needs that Windows 10 1507 does not have."""
    found = ["%s (Windows 10 %s)" % (f, TOO_NEW[f]) for f in functions if f in TOO_NEW]
    for prefix, last in NEWEST_SET.items():
        if dll.lower().startswith(prefix) and int(dll[len(prefix):].split(".")[0]) > last:
            found.append("the API set itself")
    return found


def allowed(name):
    n = name.lower()
    return n in EXTRA_OK or n in SYSTEM_DLLS or n.startswith(SYSTEM_PREFIXES)


def cstr(data, off):
    end = data.index(b"\0", off)
    return data[off:end].decode("ascii", "replace")


def imports(path):
    """[(DLL, [function names])] of the import and the delay-load table."""
    data = open(path, "rb").read()
    if data[:2] != b"MZ":
        raise ValueError("not a PE file")
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        raise ValueError("no PE header")
    nsec, = struct.unpack_from("<H", data, pe + 6)
    optsize, = struct.unpack_from("<H", data, pe + 20)
    opt = pe + 24
    magic, = struct.unpack_from("<H", data, opt)
    dd = opt + (112 if magic == 0x20B else 96)  # data directories
    sec = opt + optsize
    sections = []
    for i in range(nsec):
        vsize, va, rawsize, raw = struct.unpack_from("<IIII", data, sec + 40 * i + 8)
        sections.append((va, max(vsize, rawsize), raw))

    def rva(r):
        for va, size, raw in sections:
            if va <= r < va + size:
                return r - va + raw
        raise ValueError("bad RVA %#x" % r)

    wide = magic == 0x20B

    def functions(table_rva):
        out, off = [], rva(table_rva)
        while True:
            value, = struct.unpack_from("<Q" if wide else "<I", data, off)
            if not value:
                return out
            if not value >> (63 if wide else 31):  # else imported by number
                out.append(cstr(data, rva(value) + 2))
            off += 8 if wide else 4

    found = []
    # names of the functions: import table +0 (or +16 when that is empty), delay-load table +16
    # 1 = import table (20-byte entries, name RVA at +12); 13 = delay-load table (32-byte entries, name RVA at +4)
    for index, esize, name_at in ((1, 20, 12), (13, 32, 4)):
        table, size = struct.unpack_from("<II", data, dd + 8 * index)
        if not table:
            continue
        off = rva(table)
        while True:
            entry = data[off:off + esize]
            if len(entry) < esize or not any(entry):
                break
            name_rva, = struct.unpack_from("<I", entry, name_at)
            if name_rva:
                thunks, = struct.unpack_from("<I", entry, 0 if index == 1 else 16)
                if index == 1 and not thunks:
                    thunks, = struct.unpack_from("<I", entry, 16)
                found.append((cstr(data, rva(name_rva)), functions(thunks) if thunks else []))
            off += esize
    return found


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    failed = 0
    for path in argv[1:]:
        try:
            table = imports(path)
        except (OSError, ValueError) as e:
            print("FAIL %s: %s" % (path, e))
            failed += 1
            continue
        dlls = [d for d, _ in table]
        late = [(d, f) for d, functions in table for f in too_new(d, functions)]
        for d, f in late:
            print("FAIL %s imports from %s: %s (an older Windows 10 would not start the program)" % (path, d, f))
        failed += len(late)
        bad = sorted({d for d in dlls if not allowed(d)}, key=str.lower)
        for d in bad:
            print("FAIL %s imports %s (not SDL2.dll and not part of Windows: a player's PC may not have it)" % (path, d))
        failed += len(bad)
        print("%s: %d DLLs imported, %d not allowed, %d needs a newer Windows 10" % (path, len(set(d.lower() for d in dlls)), len(bad), len(late)))
    print("win imports: %d failed" % failed)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
