"""Which renderer a game starts with, and what the player gets when PCSX2's renderer cannot start.

    python tests/first_renderer.py [--frames 120] [--out <folder>] [--only name,name] <ps2run> <its arguments: the program, --disc <image> ...>

The program must have PCSX2's renderer built in; any game does, also a free test program. The windows are hidden and silent. Checked:
  new         no keys.ini: PCSX2's renderer, and the new file says so; a second start is the same
  has-games   a keys.ini without a renderer line, a game from before: the classic one, the file is not touched
  picked      renderer = classic: the classic one
  forced      PS2_GS=classic at the first start: the classic one for this run
  headless    no window: the classic one, no keys.ini
  no-open     PCSX2's renderer refuses to open (an API it does not know): the classic one draws, the sentence comes, keys.ini keeps the choice
  no-device   the same through the real way: Vulkan without any driver
  no-open-8x  the same at 8 times the resolution, more than the classic one takes
  no-sse41    a processor without SSE4.1: the classic one, the sentence at the first start only
  no-shaderc  Linux, --no-shaderc only: run it where the shader compiler library is not installed
"""

import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

PCSX2 = "presented by PCSX2's renderer"
CLASSIC = re.compile("presenting through (WebGPU|SDL)")  # SDL: the drawing in plain C++, on a PC where WebGPU finds no driver either
FAILED_START = "The new renderer could not start on this PC. The classic renderer draws."
lines, failed = [], 0


def check(name, ok, text):
    global failed
    lines.append(("ok    " if ok else "FAIL  ") + name + ": " + text)
    failed += 0 if ok else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--frames", type=int, default=120)
    ap.add_argument("--out")
    ap.add_argument("--only", default="")
    ap.add_argument("--no-shaderc", action="store_true")
    ap.add_argument("ps2run")
    ap.add_argument("game", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    out = os.path.abspath(a.out or tempfile.mkdtemp(prefix="first_renderer_"))

    def run(name, env=None, keys=None, window=True, again=False):
        folder = os.path.join(out, name)
        os.makedirs(folder, exist_ok=True)
        path = os.path.join(folder, "keys.ini")
        if not again and os.path.exists(path):
            os.remove(path)
        if keys is not None:
            with open(path, "w", newline="") as f:
                f.write(keys)
        e = {k: v for k, v in os.environ.items() if not k.startswith("PS2_")}
        e.update(SDL_AUDIODRIVER="dummy", PS2_WINDOW_HIDDEN="1", PS2_PAD_NO_HARDWARE="1", PS2_KEYS=path, **(env or {}))
        log = os.path.join(folder, "again.log" if again else "run.log")
        with open(log, "w") as f:
            try:
                code = subprocess.call([a.ps2run, *a.game, "--quick-dir", folder, *(["--window"] if window else []), "--frames", str(a.frames)], stdout=f, stderr=subprocess.STDOUT, env=e, timeout=200)
            except subprocess.TimeoutExpired:
                code = "timeout"
        text = open(log, encoding="utf-8", errors="replace").read()
        written = open(path, encoding="utf-8").read() if os.path.exists(path) else None
        line = re.search(r"(?m)^renderer = (\w+)", written or "")
        check(name, code == 0, f"ends with code 0 ({code})")
        return text, written, line and line.group(1)

    def new():
        text, _, line = run("new")
        check("new", PCSX2 in text and line == "pcsx2", f"PCSX2's renderer, written down ({line})")
        text, _, line = run("new", again=True)
        check("new", PCSX2 in text and line == "pcsx2", "the second start is the same")

    def has_games():
        text, written, _ = run("has-games", keys="cross = K\n")
        check("has-games", CLASSIC.search(text) and written == "cross = K\n", "the classic one, the file is not touched")

    def picked():
        text, _, line = run("picked", keys="renderer = classic\n")
        check("picked", CLASSIC.search(text) and line == "classic", "the classic one stays")

    def forced():
        text, _, _ = run("forced", {"PS2_GS": "classic"})
        check("forced", CLASSIC.search(text), "PS2_GS wins")

    def headless():
        text, written, _ = run("headless", window=False)
        check("headless", "pcsx2's renderer" not in text and written is None, "the classic one, no keys.ini")

    def no_open(name="no-open", env=None):
        text, _, line = run(name, env or {"PS2_GS_API": "none-such"})
        check(name, "could not start, the painter draws" in text and CLASSIC.search(text), "the classic one draws in the window")
        check(name, text.count(FAILED_START) == 1, "the sentence, once")
        check(name, line == "pcsx2", "the choice stays for the day it can start")

    def no_sse41():
        env = {"PS2_TEST_NO_SSE41": "1"}
        text, _, line = run("no-sse41", env)
        check("no-sse41", CLASSIC.search(text) and "SSE4.1" in text and line is None, "the classic one, the sentence, no line")
        text, _, _ = run("no-sse41", env, again=True)
        check("no-sse41", CLASSIC.search(text) and "SSE4.1" not in text, "no sentence at the next start")

    def no_shaderc():
        text, _, _ = run("no-shaderc")
        check("no-shaderc", CLASSIC.search(text) and "The new renderer needs the package shaderc" in text, "the classic one draws, the sentence names the package")

    cases = {"new": new, "has-games": has_games, "picked": picked, "forced": forced, "headless": headless, "no-open": no_open, "no-sse41": no_sse41,
             "no-device": lambda: no_open("no-device", {"PS2_GS_API": "vulkan", "VK_DRIVER_FILES": out, "VK_ICD_FILENAMES": out}),
             "no-open-8x": lambda: no_open("no-open-8x", {"PS2_GS_API": "none-such", "PS2_SCALE": "8"})}
    if a.no_shaderc:
        cases = {"no-shaderc": no_shaderc}
    wanted = [n for n in cases if not a.only or n in a.only.split(",")]
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        for job in [pool.submit(cases[n]) for n in wanted]:
            job.result()
    print("\n".join(sorted(lines, key=lambda s: s[6:])))
    print(f"{failed} failed ({out})")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
