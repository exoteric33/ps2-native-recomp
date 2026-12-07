#!/usr/bin/env python
"""Guard: the build scripts work in a folder whose name holds an apostrophe, & ( ) $ a backtick, a comma, a space and a non-ASCII letter.

Run from the repository root (Windows only; it uses the app's portable tools):
    python tests/odd_path.py

Why: a player's app folder was "D:\\Sam's Games\\...". Git Bash hands a path with an apostrophe to a Windows program (BusyBox's
sha256sum and stat, CMake, Ninja, clang) unconverted, so the first build step stopped with "wrong SHA-256".
No disc is needed. The test makes the odd folder under %TEMP%, runs the pieces of scripts/setup.sh and scripts/port.sh that handle
paths (the hash check, the compiler probe, a CMake configure and build with a custom command) with the same PATH as the app
(only the portable tools plus System32), and removes the folder again. It prints "odd path: N failed" and exits 1 on a failure.
It skips (exit 0) when tools\\portable is not there or this is not Windows.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ODD = "it's here & (test), a $d `e \u00e9"
failed = 0


def check(label, ok, detail=""):
    global failed
    print(("ok    " if ok else "FAIL  ") + label + ("" if ok else "  " + detail))
    if not ok:
        failed += 1


def main():
    if os.name != "nt":
        print("odd path: skipped (Windows only)")
        return 0
    tools = os.path.join(ROOT, "tools", "portable")
    if not os.path.isfile(os.path.join(tools, "mingit", "usr", "bin", "bash.exe")):
        print("odd path: skipped (run scripts\\portable.ps1 first)")
        return 0
    # the app's PATH: only the portable tools and Windows (tools\portable\env.ps1). The tools are reached through a junction inside the
    # odd folder, as in the app, where they live in the app's folder: so the compiler's path holds the apostrophe too.
    sysroot = os.environ.get("SystemRoot", r"C:\Windows")
    env = {k: v for k, v in os.environ.items() if k in ("SystemRoot", "SystemDrive", "windir", "ComSpec", "PATHEXT", "TEMP", "TMP", "USERPROFILE", "APPDATA", "LOCALAPPDATA")}

    base = tempfile.mkdtemp(prefix="oddpath-")
    root = os.path.join(base, ODD, "PS2Native")
    link = os.path.join(root, "tools", "portable")
    os.makedirs(os.path.join(root, "tools"))
    if subprocess.run(["cmd", "/c", "mklink", "/J", link, tools], capture_output=True).returncode != 0:
        shutil.rmtree(base, ignore_errors=True)
        print("odd path: skipped (cannot make a junction)")
        return 0
    env["PATH"] = ";".join(os.path.join(link, p) for p in
                           ["llvm-mingw\\bin", "cmake\\bin", "ninja", "python", "mingit\\cmd", "mingit\\usr\\bin", "busybox"]) + ";" + os.path.join(sysroot, "System32")
    bash = os.path.join(link, "mingit", "usr", "bin", "bash.exe")
    try:
        os.makedirs(os.path.join(root, "scripts"))
        os.makedirs(os.path.join(root, "src"))
        for f in ("fetch_lib.sh", "cxx.sh", "setup.sh", "port.sh", "pack_runner.sh"):
            shutil.copy(os.path.join(ROOT, "scripts", f), os.path.join(root, "scripts", f))
        with open(os.path.join(root, "third.bin"), "wb") as f:
            f.write(b"hello odd path\n")
        with open(os.path.join(root, "src", "main.cpp"), "w") as f:
            f.write("int main() { return 0; }\n")
        with open(os.path.join(root, "gen.cmake"), "w") as f:
            f.write('file(WRITE "${OUT}" "int generated() { return 1; }\\n")\n')
        with open(os.path.join(root, "CMakeLists.txt"), "w") as f:
            f.write(
                "cmake_minimum_required(VERSION 3.20)\nproject(odd CXX)\n"
                'if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")\n  message(FATAL_ERROR "compiler id [${CMAKE_CXX_COMPILER_ID}]")\nendif()\n'
                'add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/gen.cpp"\n'
                "  COMMAND ${CMAKE_COMMAND} -DOUT=${CMAKE_BINARY_DIR}/gen.cpp -P ${CMAKE_SOURCE_DIR}/gen.cmake\n"
                "  DEPENDS gen.cmake VERBATIM)\n"
                'add_executable(odd src/main.cpp "${CMAKE_BINARY_DIR}/gen.cpp")\n')
        # the same ROOT line as port.sh, taken from the script itself so that a change there is tested
        with open(os.path.join(ROOT, "scripts", "port.sh"), encoding="utf-8") as f:
            snippet = [l for l in f.read().splitlines() if l.startswith('case "$ROOT" in *"\'"*)')]
        check("port.sh converts an apostrophe path", len(snippet) == 1)
        for s in ("setup.sh", "pack_runner.sh"):
            with open(os.path.join(ROOT, "scripts", s), encoding="utf-8") as f:
                check(s + " has the same line", snippet and snippet[0] in f.read().splitlines())
        script = "\n".join([
            "set -euo pipefail",
            'ROOT="$(cd "$(dirname "$0")/.." && pwd)"',
            snippet[0] if snippet else "",
            'echo "ROOT=$ROOT"',
            '. "$ROOT/scripts/fetch_lib.sh"',
            'echo "SHA=$(fetch_sha256 "$ROOT/third.bin")"',
            "cxx_tools=1",
            '. "$ROOT/scripts/cxx.sh"',
            'echo "CXX=${cxx_flags[0]}"',
            'echo "STAMP=$cxx_stamp"',
            'cmake -S "$ROOT" -B "$ROOT/build/t" -G Ninja -DCMAKE_BUILD_TYPE=Release "${cxx_flags[@]}" > /dev/null',
            'ninja -C "$ROOT/build/t" > /dev/null',
            'echo "BUILT=$(ls "$ROOT/build/t/odd.exe")"',
        ])
        script_path = os.path.join(root, "scripts", "odd_run.sh")
        with open(script_path, "w", newline="\n") as f:
            f.write(script + "\n")
        r = subprocess.run([bash, script_path.replace("\\", "/")], env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", cwd=root)
        out = dict(l.split("=", 1) for l in r.stdout.splitlines() if "=" in l and l.split("=", 1)[0] in ("ROOT", "SHA", "CXX", "STAMP", "BUILT"))
        check("script ran to the end", r.returncode == 0, (r.stderr or r.stdout)[-300:])
        import hashlib
        want = hashlib.sha256(b"hello odd path\n").hexdigest()
        check("SHA-256 of a file in the odd folder", out.get("SHA") == want, repr(out.get("SHA")))
        check("ROOT is a Windows path", out.get("ROOT", "")[1:3] == ":/", repr(out.get("ROOT")))
        check("compiler stamp read", len(out.get("STAMP", "").split()) == 2, repr(out.get("STAMP")))
        check("compiler path for CMake is a Windows path", out.get("CXX", "").startswith("-DCMAKE_CXX_COMPILER=") and out.get("CXX", "")[len("-DCMAKE_CXX_COMPILER="):][1:3] == ":/", repr(out.get("CXX")))
        check("CMake built a program with a custom command", "odd.exe" in out.get("BUILT", ""), (r.stderr or "")[-300:])
    finally:
        try:
            os.rmdir(link)  # a junction: removes the link, not the tools
        except OSError:
            pass
        shutil.rmtree(base, ignore_errors=True)
    print("odd path: %d failed" % failed)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
