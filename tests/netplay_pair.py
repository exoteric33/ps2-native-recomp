#!/usr/bin/env python3
"""Two copies of a runner on this PC join by 127.0.0.1 and play: do they stay the same, and does a wrong pair hear the right reason?

  python tests/netplay_pair.py <folder for the runs> [--frames 3000] [--only same,slow,...] -- <ps2run> <program> --disc <image>

Needs a runner built with -DPS2_NETPLAY=ON; any program does, also a free one. No window is shown, no sound.
On Linux run it as `unshare -rn sh -c "ip link set lo up; python3 tests/netplay_pair.py ..."`: librats listens on every network there is.

  same      both logs have the same start list, nothing differs, and the memory after the last frame is the same on both sides
  slow      the same with player 2 on one processor core at the lowest priority
  thread    the same with player 2 in one thread (PS2_ONE_THREAD=1)
  rollback  the same with --netplay-rollback 4, a tenth of the frames
  scale     player 2 at 2x: let in, and both logs name the scale (and the picture memory, which is finer there)
  build     player 2 with another build of the same program (--other): let in, nothing differs
  code      player 2 with a build that found other code (--other-code): let in, and both logs name the code
  stall1    player 2 with PS2_DMA_STALL=1, which means the same as leaving it out: let in
  wide, switches   player 2 with --widescreen, PS2_DMA_STALL=0: refused with the sentence for it

The host's memory card counts for both. In these the card changes in the middle, as if the game had saved (not with rollback, which writes no card
before the end of the run); the host's file must have it afterwards, and player 2's folder the same files with the same bytes and dates as before:
  card          two different cards
  nocard        player 2 has none
  cardrollback  two different cards with --netplay-rollback 4, a tenth of the frames
  cardkill      player 2's program is ended hard after the change
  cardcrash     player 2's program crashes right after the change
  cardlost      the host's program is ended hard: the connection is lost

One player's graphics device is lost on purpose (PS2_GPU_LOSE, PS2_GS_LOSE), a moment after the card changed and before it would be written by
itself. Both programs say why and end, and the host's file has the change:
  lost1, lost2        player 1's or player 2's, both with the classic renderer
  lostnew1, lostnew2  the same with the new one (PS2_GS=pcsx2)
  lostboth            both players' at once: both end with one of the two sentences
  lostrollback        player 2's with --netplay-rollback 4, a tenth of the frames: the processor draws there, so there is no device to lose and the
                      games go on to their end
"""
import argparse, hashlib, os, random, re, shutil, subprocess, sys, time

cut = sys.argv.index("--") if "--" in sys.argv else len(sys.argv)
p = argparse.ArgumentParser()
p.add_argument("folder"); p.add_argument("--frames", type=int, default=3000); p.add_argument("--only", default=""); p.add_argument("--limit", type=int, default=900); p.add_argument("--port", type=int, default=29000)
p.add_argument("--other"); p.add_argument("--other-code")
a = p.parse_args(sys.argv[1:cut])
cmd = sys.argv[cut + 1:]
if not cmd: p.error("no program after --")
cmd = [os.path.abspath(c) if os.path.exists(c) else c for c in cmd]
root, here = os.path.abspath(a.folder), os.path.dirname(os.path.abspath(__file__))
failed, port = 0, a.port  # (two runs of this script at once need ports that are apart)


def check(ok, what, seen=""):
    global failed
    failed += not ok
    print(("  ok   " if ok else "  FAIL ") + what + ("" if ok or not seen else "\n" + seen), flush=True)
    return ok


def buttons(path, seed, frames):
    r = random.Random(seed)
    names = "a b x y dpup dpdown dpleft dpright leftshoulder rightshoulder".split()
    with open(path, "w") as f:
        f.write("0 plug 0\n")
        for n in range(20, frames, 12):
            if r.random() < .7: f.write("%d button 0 %s %d\n" % (n + r.randrange(10), r.choice(names), r.randrange(2, 9)))
            if r.random() < .5: f.write("%d axis 0 %s %d %d\n" % (n + r.randrange(10), r.choice(["leftx", "lefty", "rightx"]), r.randrange(-32768, 32767), r.randrange(5, 25)))


def start(case, side, seed, frames, args, env, before=(), exe=None, card="new"):  # card: a file to copy, "new", or None
    d = os.path.join(root, case, side)
    shutil.rmtree(d, ignore_errors=True); os.makedirs(d)
    buttons(d + "/pad.txt", seed, frames)
    e = {k: v for k, v in os.environ.items() if not k.upper().startswith("PS2_")}
    e.update(SDL_AUDIODRIVER="dummy", PS2_WINDOW_HIDDEN="1", PS2_PAD_NO_HARDWARE="1", PS2_PAD_SCRIPT=d + "/pad.txt", PS2_KEYS=d + "/keys.ini",
             PS2_DUMP=d + "/ram.bin", PS2_NETPLAY_DATA_DIR=d + "/id")
    if os.name != "nt": e["SDL_VIDEODRIVER"] = "dummy"
    e.update(env)
    os.makedirs(d + "/cards")
    if card and card != "new":
        shutil.copyfile(card, d + "/cards/card.ps2")
        os.utime(d + "/cards/card.ps2", (1600000000, 1600000000))
    full = [*before, exe or cmd[0], *cmd[1:], "--window", "--quick-dir", d + "/q", *(["--memcard", d + "/cards/card.ps2"] if card else []), "--frames", str(frames), *args]
    return d, subprocess.Popen(full, env=e, cwd=d, stdin=subprocess.DEVNULL, stdout=open(d + "/log.txt", "w"), stderr=subprocess.STDOUT)


def text(d): return open(d + "/log.txt", errors="replace").read()
def tail(d): return "\n".join("         | " + line[:220] for line in text(d).splitlines()[-25:])
def parts(d): return dict(re.findall(r"^\[netplay\] start (\S+) +([0-9a-f]{16})", text(d), re.M))


def files(d):  # what lies in the folder of a player's card: names, dates, bytes
    out = {}
    for folder, _, names in os.walk(d + "/cards"):
        for n in names:
            f = os.path.join(folder, n)
            with open(f, "rb") as data: out[os.path.relpath(f, d)] = (os.stat(f).st_mtime_ns, hashlib.sha256(data.read()).hexdigest())
    return out


GRAPHICS = "The graphics driver stopped, so the session has to end."
OTHER_GRAPHICS = "The other player's graphics driver stopped, so the session has to end."


def lost(case, sides, new=False):
    global port
    port += 2
    print("== " + case, flush=True)
    began, saves, at = time.time(), 300, 320  # (an unwritten change goes to the file 50 frames after it)
    lose = {"PS2_GS_LOSE": "%d:report" % at} if new else {"PS2_GPU_LOSE": "%d:removed" % at}
    env = [{"PS2_TEST_CARD_DIRTY": str(saves), "PS2_GS": "pcsx2" if new else "classic", **(lose if n in sides else {})} for n in (1, 2)]
    hd, host = start(case, "host", 1, 60000, ["--netplay-host", "--netplay-port", str(port)], env[0], card=card)
    guest = None
    try:
        while time.time() < began + 120 and "Waiting for player 2" not in text(hd) and host.poll() is None: time.sleep(.2)
        time.sleep(2)
        gd, guest = start(case, "guest", 2, 60000, ["--netplay-connect", "127.0.0.1", "--netplay-port", str(port)], env[1], card=blank)
        own = files(gd)
        runs = ((1, hd, host), (2, gd, guest))
        while time.time() < began + 240 and not any("the device is lost" in text(d) for _, d, _ in runs) and None in (host.poll(), guest.poll()): time.sleep(.05)
        since, said, ended = time.time(), {}, {}
        while time.time() < since + 90 and len(ended) < 2:
            for n, d, q in runs:
                if n not in said:
                    found = re.search(r"^\[netplay\] (%s|%s)" % (re.escape(GRAPHICS), re.escape(OTHER_GRAPHICS)), text(d), re.M)
                    if found: said[n] = (found[1], time.time() - since)
                if n not in ended and q.poll() is not None: ended[n] = time.time() - since
            time.sleep(.05)
        for n, d, q in runs:
            check("the device is lost" in text(d) if n in sides else "the device is lost" not in text(d), "player %d's device is %s" % (n, "lost" if n in sides else "there"), tail(d))
            right = (GRAPHICS, OTHER_GRAPHICS) if len(sides) == 2 else (GRAPHICS,) if n in sides else (OTHER_GRAPHICS,)
            check(n in said and said[n][0] in right and said[n][1] < 10, "player %d reads, after %.1f s: %s" % ((n, said[n][1], said[n][0]) if n in said else (n, 60, "nothing")), tail(d))
            # (the player whose picture still works has 30 s to read it in the window, and a program that lost its device took up to 38 s to
            # be gone after its last line when several games and builds ran on the laptop: only the time of the sentence says that nobody waits)
            check(q.returncode == 0 and ended[n] < 60, "player %d's program ends by itself (%s), after %.1f s" % (n, q.returncode, ended.get(n, 60)), tail(d))
        with open(hd + "/cards/card.ps2", "rb") as f: check(b"card flush test, frame %d" % saves in f.read(), "the host's file has the last change")
        check(files(gd) == own, "player 2's card folder is as it was: %d files" % len(own), str(files(gd)))
        for n, d, _ in runs: print("         player %d: %s" % (n, "; ".join(re.findall(r"^\[ee\] stopped after \d+ frames", text(d), re.M)) or "did not stop"))
    finally:
        for q in (host, guest):
            if q and q.poll() is None: q.kill(); q.wait()


def pair(case, frames, args=(), env=None, before=(), both=(), refused=None, may=(), exe=None, cards=("new", "new"), saves=0, ends=None):
    global port
    port += 2
    print("== " + case, flush=True)
    began, env = time.time(), env or {}
    hd, host = start(case, "host", 1, frames, ["--netplay-host", "--netplay-port", str(port), *both], {"PS2_TEST_CARD_DIRTY": str(saves)} if saves else {}, card=cards[0])
    guest = None
    try:
        while time.time() < began + 120 and "Waiting for player 2" not in text(hd) and host.poll() is None: time.sleep(.2)
        time.sleep(2)
        if saves: env = {"PS2_TEST_CARD_DIRTY": str(saves) + (",crash" if ends == "crash" else ""), **env}
        gd, guest = start(case, "guest", 2, frames, ["--netplay-connect", "127.0.0.1", "--netplay-port", str(port), *both, *args], env, before, exe, cards[1])
        # (the program has not opened anything yet, or it must not have changed it: a card copied in has its old date)
        own = {} if cards[1] in ("new", None) else {os.path.join("cards", "card.ps2"): (1600000000 * 10 ** 9, hashlib.sha256(open(cards[1], "rb").read()).hexdigest())}
        def player_2_files(): check(files(gd) == own, "player 2's card folder is as it was: %d files" % len(own), str(files(gd)))
        marked = "[mc] test: card marked as changed"
        if ends:
            victim, other, od = (host, guest, gd) if ends == "lost" else (guest, host, hd)
            while time.time() < began + a.limit and not (marked in text(gd) and marked in text(hd)) and guest.poll() is None and host.poll() is None: time.sleep(.05)
            check(marked in text(gd), "the card changed in player 2's game", tail(gd))
            if ends != "crash": time.sleep(2); victim.kill()
            victim.wait(60)
            try: other.wait(90)
            except subprocess.TimeoutExpired: pass
            check(other.poll() is not None, "the other game ends by itself", tail(od))
            check(re.search("The connection to the other player is lost|The other player has left|No answer from the other player", text(od)) is not None, "and says why", tail(od))
            if ends == "crash": check(victim.returncode != 0 and "crash" in text(gd).lower(), "player 2's program crashed", tail(gd))
            player_2_files()
            return
        if refused:
            part, sentence = refused
            while time.time() < began + 240 and sentence not in text(gd) and guest.poll() is None: time.sleep(.2)
            time.sleep(1)
            check(sentence in text(gd), "player 2 is refused: " + sentence, tail(gd))
            check(re.search(r"^\[netplay\] different: %s " % part, text(gd) + text(hd), re.M) is not None, "a log names " + part, tail(hd))
            others = [n for n in parts(gd) if parts(gd)[n] != parts(hd).get(n)]
            # (the console keeps the shape of the picture among its own settings, in the kernel's part)
            check(others == ([part, "eekern"] if part == "wide" else [part]), "and only that differs", str(others))
            check("you are player" not in text(hd) + text(gd), "nobody plays")
            check(host.poll() is None, "the host goes on waiting", tail(hd))
            return
        for q in (guest, host):
            try: q.wait(max(1, began + a.limit - time.time()))
            except subprocess.TimeoutExpired: pass
        took = time.time() - began
        check(host.returncode == 0 and guest.returncode == 0, "both end well (%s, %s) after %.0f s" % (host.returncode, guest.returncode, took), tail(hd) + "\n\n" + tail(gd))
        one, two = parts(hd), parts(gd)
        differ = [n for n in {**one, **two} if one.get(n) != two.get(n)]
        check(len(one) > 20 and differ[:1] == list(may[:1]) and set(differ) <= set(may), "the start lists: %d parts, different: %s" % (len(one), ", ".join(differ) or "none"),
              "\n".join("         %-8s %s %s" % (n, one.get(n), two.get(n)) for n in differ))
        said = [line for line in (text(hd) + text(gd)).splitlines() if "[netplay] different:" in line]
        check(len(said) == 2 * len(differ), "the logs say what differs: %d lines" % len(said), "\n".join(said))
        # (the graphics memory at another scale may differ, and the log may say so once)
        check("no longer the same" not in text(hd) + text(gd), "the games stay the same")
        news = re.findall(r"^\[netplay\] frame \d+: .* is different on the other PC.*", text(hd) + text(gd), re.M)
        check(not news, "and nothing the game cannot see differs", "\n".join(news))
        ram = [open(d + "/ram.bin", "rb").read() if os.path.exists(d + "/ram.bin") else b"" for d in (hd, gd)]
        where = next((i for i, (x, y) in enumerate(zip(*ram)) if x != y), None) if ram[0] != ram[1] else None
        if own or cards[1] is None: player_2_files()
        if saves:
            check(marked in text(gd) and marked in text(hd), "the card changed in both games")
            with open(hd + "/cards/card.ps2", "rb") as f: check(b"card flush test, frame %d" % saves in f.read(), "the host's file has the change")
            check(not re.search(r"^\[mc\] (card file written|backup|warning)", text(gd), re.M), "player 2's log has no word of a written card", tail(gd))
        check(ram[0] == ram[1] and len(ram[0]) > 1 << 20, "the same memory after %d frames, %d bytes" % (frames, len(ram[0])), "first difference at %s" % where)
    finally:
        for q in (host, guest):
            if q and q.poll() is None: q.kill(); q.wait()


os.makedirs(root, exist_ok=True)
card = root + "/formatted.ps2"
subprocess.run([sys.executable, os.path.join(here, "..", "scripts", "mcformat.py"), card, "--force"], check=True, stdout=subprocess.DEVNULL)
blank = root + "/blank.ps2"
with open(blank, "wb") as f: f.write(b"\xff" * 8650752)
other = {"cards": (card, blank)}
half = max(60, min(600, a.frames // 2))
slow = ["taskset", "-c", "0", "nice", "-n", "19"] if os.name != "nt" else []
cases = {
    "same": lambda: pair("same", a.frames),
    "slow": lambda: pair("slow", a.frames, before=slow),
    "thread": lambda: pair("thread", a.frames, env={"PS2_ONE_THREAD": "1"}),
    "rollback": lambda: pair("rollback", max(120, a.frames // 10), both=["--netplay-rollback", "4"]),
    "scale": lambda: pair("scale", max(120, a.frames // 10), env={"PS2_SCALE": "2"}, may=("scale", "picture")),
    "stall1": lambda: pair("stall1", max(120, a.frames // 10), env={"PS2_DMA_STALL": "1"}),
    "card": lambda: pair("card", a.frames, saves=half, **other),
    "nocard": lambda: pair("nocard", a.frames, saves=half, cards=(card, None)),
    "cardrollback": lambda: pair("cardrollback", max(120, a.frames // 10), both=["--netplay-rollback", "4"], **other),
    "cardkill": lambda: pair("cardkill", 20 * a.frames, saves=half, ends="kill", **other),
    "cardcrash": lambda: pair("cardcrash", 20 * a.frames, saves=half, ends="crash", **other),
    "cardlost": lambda: pair("cardlost", 20 * a.frames, saves=half, ends="lost", **other),
    "lost1": lambda: lost("lost1", (1,)),
    "lost2": lambda: lost("lost2", (2,)),
    "lostnew1": lambda: lost("lostnew1", (1,), new=True),
    "lostnew2": lambda: lost("lostnew2", (2,), new=True),
    "lostboth": lambda: lost("lostboth", (1, 2)),
    "lostrollback": lambda: pair("lostrollback", max(120, a.frames // 10), both=["--netplay-rollback", "4"], env={"PS2_GPU_LOSE": "60:removed"}),
    "wide": lambda: pair("wide", 300, ["--widescreen"], refused=("wide", "One game is set to widescreen and the other is not: choose the same on both PCs.")),
    "switches": lambda: pair("switches", 300, env={"PS2_DMA_STALL": "0"}, refused=("switches", "A switch that changes the console's timing is set in one game only (switches.txt")),
}
if a.other: cases["build"] = lambda: pair("build", max(120, a.frames // 10), exe=os.path.abspath(a.other))
if a.other_code: cases["code"] = lambda: pair("code", a.frames, may=("code",), exe=os.path.abspath(a.other_code))
for name in a.only.split(",") if a.only else cases: cases[name]()
print("netplay pair: %d failed" % failed)
sys.exit(failed != 0)
