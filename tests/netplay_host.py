#!/usr/bin/env python3
"""The way to "Host this game" as a player with only a controller takes it, on Linux, with nothing shown on the screen and nothing sent out.

  unshare -rn python3 tests/netplay_host.py <folder for the runs> [--driver x11|dummy] [--frames n] -- <ps2run or packed game> <its arguments...>

`unshare -rn` gives a network of its own; the test starts nothing when that network has a way out. A virtual controller opens the menu, goes to
the session list, chooses Host and answers the questions. The program must start itself again (same process), say that it waits for player 2,
and have one window. Then a second copy joins by address and both play. With --frames both end there and their memory must be the same;
without (a packed game, started by a double-click, has no arguments) the second player closes the game and the host must hear it.
Needs a runner built with -DPS2_NETPLAY=ON. The windows are never shown (PS2_WINDOW_HIDDEN=1); --driver dummy needs no display at all."""
import argparse, ctypes as C, fcntl, os, re, shutil, signal, socket, struct, subprocess, sys, time

cut = sys.argv.index("--") if "--" in sys.argv else len(sys.argv)
p = argparse.ArgumentParser()
p.add_argument("folder"); p.add_argument("--driver", default="dummy"); p.add_argument("--frames", type=int, default=0)
a = p.parse_args(sys.argv[1:cut])
cmd = sys.argv[cut + 1:]
if not cmd: p.error("no program after --")

s = socket.socket()
flags = struct.unpack("16sH14x", fcntl.ioctl(s, 0x8913, struct.pack("16sH14x", b"lo", 0)))[1]
cards = [line.split(":")[0].strip() for line in open("/proc/net/dev").readlines()[2:]]
if cards != ["lo"]: sys.exit("this network has more than lo (%s): run it with  unshare -rn" % ", ".join(cards))
fcntl.ioctl(s, 0x8914, struct.pack("16sH14x", b"lo", flags | 1))
for to in ("1.1.1.1", "8.8.8.8"):
    try: socket.create_connection((to, 53), 3)
    except OSError: continue
    sys.exit("this network has a way out: nothing started")

failed = 0
def check(ok, what):
    global failed
    failed += not ok
    print("  ok  " if ok else "  FAIL", what, flush=True)

def windows(pid):
    """the X11 windows whose _NET_WM_PID is this process"""
    x = C.CDLL("libX11.so.6"); x.XOpenDisplay.restype = C.c_void_p
    d = C.c_void_p(x.XOpenDisplay(None)); x.XDefaultRootWindow.restype = x.XInternAtom.restype = C.c_ulong
    ignore = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_void_p)(lambda *_: 0); x.XSetErrorHandler(ignore)
    pid_atom, found = C.c_ulong(x.XInternAtom(d, b"_NET_WM_PID", 0)), []
    def walk(w, depth):
        root, parent, kids, n = C.c_ulong(), C.c_ulong(), C.POINTER(C.c_ulong)(), C.c_uint()
        if not x.XQueryTree(d, C.c_ulong(w), C.byref(root), C.byref(parent), C.byref(kids), C.byref(n)): return
        for k in kids[:n.value]:
            kind, form, count, after, value = C.c_ulong(), C.c_int(), C.c_ulong(), C.c_ulong(), C.POINTER(C.c_ulong)()
            if x.XGetWindowProperty(d, C.c_ulong(k), pid_atom, C.c_long(0), C.c_long(1), 0, C.c_ulong(0), C.byref(kind), C.byref(form), C.byref(count),
                                    C.byref(after), C.byref(value)) == 0 and count.value and value[0] == pid: found.append(hex(k))
            if depth < 2: walk(k, depth + 1)
    walk(x.XDefaultRootWindow(d), 0)
    return found

root = os.path.abspath(a.folder)
running = []
def start(side, script, args):
    d = os.path.join(root, side); shutil.rmtree(d, ignore_errors=True); os.makedirs(d)
    with open(d + "/pad.txt", "w") as f: f.write(script)
    e = {k: v for k, v in os.environ.items() if not k.startswith("PS2_")}
    e.update(SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER=a.driver, PS2_WINDOW_HIDDEN="1", PS2_PAD_NO_HARDWARE="1", PS2_PAD_SCRIPT=d + "/pad.txt", PS2_NETPLAY_DATA_DIR=d + "/id")
    if a.frames:
        e["PS2_DUMP"] = d + "/ram.bin"
        c = cmd + ["--memcard", d + "/new.ps2", "--quick-dir", d + "/q", "--frames", str(a.frames)]
    else:  # a packed game keeps its saves beside itself: each side has the file in a folder of its own
        os.link(cmd[0], d + "/" + side)
        c = [d + "/" + side] + cmd[1:]
    q = subprocess.Popen(c + args, env=e, cwd=d, stdin=subprocess.DEVNULL, stdout=open(d + "/log.txt", "w"), stderr=subprocess.STDOUT)
    running.append(q)
    return q, d
def text(d): return open(d + "/log.txt", errors="replace").read()
def wait(q, d, what, seconds):
    end = time.time() + seconds
    while time.time() < end and what not in text(d) and q.poll() is None: time.sleep(.2)
    return what in text(d)

# Select and Start open the menu; five times up from Resume is the session list, which opens without a question; its first row is Host.
# Hosting is the one thing asked: "Back" is highlighted, so left, then Cross.
steps, frame = ["0 plug 0", "60 button 0 back 20", "66 button 0 start 10"], 130
# (long pauses: when the search starts the window can stand still for seconds, and two steps in one go would arrive in the wrong order)
for button, pause in [("dpup", 40)] * 5 + [("a", 180), ("a", 180), ("dpleft", 90), ("a", 25)]:
    steps.append("%d button 0 %s 6" % (frame, button)); frame += pause
def play(names): return "".join("%d button 0 %s 5\n" % (n, names[n // 15 % len(names)]) for n in range(1800, 7000, 15))

try:
    host, hd = start("host", "\n".join(steps) + "\n" + play(["a", "b", "x", "dpleft", "dpright"]), [])
    if not wait(host, hd, "starts again as the host", 240): sys.exit("FAIL: the menu did not get to Host\n" + text(hd)[-2000:])
    check(wait(host, hd, "[netplay] Waiting for player 2", 240), "the second start waits for player 2")
    time.sleep(5)
    check(host.poll() is None, "it is still the same process, %d" % host.pid)
    if host.poll() is not None: sys.exit(text(hd)[-2000:])
    check("--netplay-host" in open("/proc/%d/cmdline" % host.pid).read().split("\0"), "with the arguments of a host")
    if a.driver == "x11": check(len(windows(host.pid)) == 1, "and has one window")
    # The list of games cannot be reached from here, so the public network is offered. The question gives no reason that may be wrong (a disc without
    # a number never asked the list); the line in the window after it says the real one. The script's buttons answer
    # it, with yes or no: this network has no way out.
    check(wait(host, hd, "asked in the window: This game cannot be put into the list of games", 120), "the question before the public network is true for every reason")
    check("asked in the window: The list of games does not answer" not in text(hd), "and does not blame the list")
    end = time.time() + 240
    while time.time() < end and text(hd).count("[netplay] the answer: ") < 2 and host.poll() is None: time.sleep(.2)
    check(text(hd).count("[netplay] the answer: ") == 2, "and the game goes on after the answer")
    guest, gd = start("guest", "0 plug 0\n" + play(["y", "dpup", "b", "dpdown"]), ["--netplay-connect", "127.0.0.1"])
    check(wait(guest, gd, "you are player 2", 240) and wait(host, hd, "you are player 1", 60), "a second copy joins by address")
    if not a.frames:
        time.sleep(30)
        check(host.poll() is None and guest.poll() is None, "both still play after 30 s")
        guest.send_signal(signal.SIGTERM)  # like closing the window
        check(wait(host, hd, "has left the game", 10), "the host hears at once that player 2 has left")
    guest.wait(1500); host.wait(120)
    check(host.returncode == 0 and guest.returncode == 0, "both end well")
    if a.frames:
        one, two = (open(d + "/ram.bin", "rb").read() for d in (hd, gd))
        check(one == two and len(one) > 0, "the same memory on both sides after %d frames" % a.frames)
        # The lists of the start in both logs: the same names and hashes, and no difference found
        starts = [re.findall(r"^\[netplay\] start (\w+) +([0-9a-f]{16})$", text(d), re.M) for d in (hd, gd)]
        names = [name for name, _ in starts[0]]
        check(starts[0] == starts[1] and {"build", "game", "renderer", "card", "memory", "gs", "sif"} <= set(names), "both logs have the same list of the start, %d parts" % len(names))
        check("[netplay] different:" not in text(hd) + text(gd), "nothing differs at the start")
        check("is different on the other PC" not in text(hd) + text(gd), "and nothing the game cannot see differs while it runs")
finally:
    for q in running:
        if q.poll() is None: q.kill()
print("netplay host:", "FAIL" if failed else "PASS")
sys.exit(failed != 0)
