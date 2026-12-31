"""The automatic start of PCSX2's renderer on a PC whose graphics chip has neither Direct3D 12 nor Vulkan. Windows only.

Such a PC is simulated with PS2_GPU_FALLBACK=1: wgpu then offers only Direct3D 12's software adapter (WARP, "Microsoft Basic Render Driver")
and no Vulkan adapter, the log lines of issues #150 and #151. PS2_D3D11_PROBE=warp makes Direct3D 11 look like software too.

    python tests/gs_auto.py [--frames 3000] [--warp-frames 120] [--out <folder>] <ps2run.exe> <its arguments: --disc <image> --game-dir ...>

The program must have PCSX2's renderer built in (port.sh does that on Windows). Every run is headless or in a hidden window, silent, and
presses no keys of the real keyboard. Checked:
  1. nothing set: the classic renderer on a real chip, no word of the automatic choice;
  2. simulated: the automatic line, PCSX2's renderer on Direct3D 11, the same cycles as 1;
  3. simulated, Direct3D 11 as software too: the classic renderer on the software adapter, as before this change;
  4. simulated with PS2_GS=classic: the classic renderer on the software adapter, no automatic choice;
  5. simulated in a hidden window, a game from before (a keys.ini without a renderer line): the title note, still no renderer line;
  6. the same with a quick save and a quick load, then the quick menu's change to the classic renderer: all three work.
     (A state loaded into the classic renderer on the software adapter took over 15 minutes for one frame here.)
  7. simulated in a hidden window, a new game: PCSX2's renderer by its own line in keys.ini, on an API that this PC has.
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile

AUTO = "the classic renderer has no real graphics chip on this PC"
FAILED = []


def check(ok, text):
    print(("ok    " if ok else "FAIL  ") + text)
    if not ok:
        FAILED.append(text)


def run(name, args, extra_env, out):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PS2_")}
    env.update({"SDL_AUDIODRIVER": "dummy", "PS2_WINDOW_HIDDEN": "1"})
    env.update(extra_env)
    log = os.path.join(out, name + ".log")
    with open(log, "w", encoding="utf-8", errors="replace") as f:
        code = subprocess.call(args, stdout=f, stderr=subprocess.STDOUT, env=env, timeout=3600)
    text = open(log, encoding="utf-8", errors="replace").read()
    m = re.search(r"\[ee\] stopped after (\d+) frames, (\d+) cycles", text)
    cycles = int(m.group(2)) if m else None
    print(f"--- {name}: exit {code}, {cycles} cycles ({log})")
    return code, text, cycles


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--frames", type=int, default=3000)
    ap.add_argument("--warp-frames", type=int, default=120, help="runs on the software adapter crawl: keep them short")
    ap.add_argument("--out", default=None)
    ap.add_argument("--only", default="", help="comma-separated case numbers")
    ap.add_argument("ps2run")
    ap.add_argument("game", nargs=argparse.REMAINDER, help="the game's arguments, without --memcard, --frames or --window")
    a = ap.parse_args()
    if sys.platform != "win32":
        print("skipped: Windows only")
        return 0
    out = a.out or tempfile.mkdtemp(prefix="gs_auto_")
    os.makedirs(out, exist_ok=True)
    only = {int(x) for x in a.only.split(",") if x}
    base = [a.ps2run] + a.game
    sim = {"PS2_GPU_FALLBACK": "1"}

    def card(name):
        folder = os.path.join(out, name)
        os.makedirs(folder, exist_ok=True)
        return ["--memcard", os.path.join(folder, "card.ps2")], folder

    cycles1 = None
    if not only or 1 in only:
        mc, _ = card("1")
        code, text, cycles1 = run("1-plain", base + mc + ["--frames", str(a.frames)], {}, out)
        check(code == 0, "1: ends with code 0")
        check(AUTO not in text and "drawing with pcsx2's renderer" not in text, "1: no automatic choice")
        check(re.search(r"\[gpu\] .* on (Direct3D 12|Vulkan)", text) and "Basic Render" not in text, "1: the classic renderer on a real chip")
    if not only or 2 in only:
        mc, _ = card("2")
        code, text, cycles2 = run("2-simulated", base + mc + ["--frames", str(a.frames)], sim, out)
        check(code == 0, "2: ends with code 0")
        check("has only a software adapter" in text, "2: the simulation gives Direct3D 12 only its software adapter")
        check(AUTO in text, "2: the automatic line")
        check("drawing with pcsx2's renderer (d3d11" in text, "2: PCSX2's renderer on Direct3D 11")
        if cycles1 is not None:
            check(cycles1 == cycles2, f"2: same cycles as 1 ({cycles1} / {cycles2})")
    if not only or 3 in only:
        mc, _ = card("3")
        code, text, _ = run("3-d3d11-warp", base + mc + ["--frames", str(a.warp_frames)], dict(sim, PS2_D3D11_PROBE="warp"), out)
        check(code == 0, "3: ends with code 0")
        check("Direct3D 11 has no real graphics chip either" in text and AUTO not in text, "3: no automatic choice when Direct3D 11 is software too")
        check("Basic Render Driver" in text and "drawing with pcsx2's renderer" not in text, "3: the classic renderer on the software adapter, as before")
    if not only or 4 in only:
        mc, _ = card("4")
        code, text, _ = run("4-classic-forced", base + mc + ["--frames", str(a.warp_frames)], dict(sim, PS2_GS="classic"), out)
        check(code == 0, "4: ends with code 0")
        check(AUTO not in text and "drawing with pcsx2's renderer" not in text, "4: PS2_GS=classic keeps the classic renderer")
        check("Basic Render Driver" in text, "4: the classic renderer on the software adapter")
    if not only or 5 in only:
        mc, folder = card("5")
        keys = os.path.join(folder, "keys.ini")
        with open(keys, "w") as f:
            f.write("cross = K\n")
        code, text, _ = run("5-window", base + mc + ["--window", "--frames", "300"], dict(sim, PS2_KEYS=keys), out)
        check(code == 0, "5: ends with code 0")
        check("presented by PCSX2's renderer" in text, "5: PCSX2's renderer has the window")
        written = open(keys, encoding="utf-8").read() if os.path.exists(keys) else ""
        check(written != "" and not re.search(r"(?m)^\s*renderer\s*=", written), "5: keys.ini has no renderer line")
    if not only or 6 in only:
        mc, folder = card("6")
        keys = os.path.join(folder, "keys.ini")
        with open(keys, "w") as f:
            f.write("cross = K\n")
        code, text, _ = run("6-state-and-change", base + mc + ["--window", "--frames", "330"],
                            dict(sim, PS2_KEYS=keys, PS2_TEST_KEYS="200:save,250:load,300:renderer"), out)
        check(code == 0, "6: ends with code 0")
        check("[state] quick save" in text, "6: quick save with PCSX2's renderer")
        check("[state] quick load " in text and "quick load failed" not in text, "6: quick load of that state, PCSX2's renderer still drawing")
        check("the painter draws from here on" in text, "6: the quick menu's change to the classic renderer (on the software adapter: slow)")
        written = open(keys, encoding="utf-8").read() if os.path.exists(keys) else ""
        check(re.search(r"(?m)^\s*renderer\s*=\s*classic", written) is not None, "6: the player's change is written to keys.ini, as always")
    if not only or 7 in only:
        mc, folder = card("7")
        keys = os.path.join(folder, "keys.ini")
        if os.path.exists(keys):
            os.remove(keys)
        code, text, _ = run("7-new-game", base + mc + ["--window", "--frames", "300"], dict(sim, PS2_KEYS=keys), out)
        check(code == 0, "7: ends with code 0")
        check("presented by PCSX2's renderer" in text and AUTO not in text, "7: PCSX2's renderer because keys.ini says so")
        check(re.search(r"(?m)^renderer = pcsx2", open(keys, encoding="utf-8").read()) is not None, "7: the new keys.ini has the line")
    print(f"{len(FAILED)} failed")
    return 1 if FAILED else 0


if __name__ == "__main__":
    sys.exit(main())
