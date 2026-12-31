#!/usr/bin/env python3
"""The game's side of the list of open games on this PC, about a minute:

    python tests/lobby_client.py BUILD_DIR [--server http://127.0.0.1:8787] [--logs FOLDER]

Needs ps2lobbylisttest and ps2netplaytest (a build with -DPS2_NETPLAY=ON). Without --server the list is tests/lobby_standin.py; with it only the two
players meet, through a server that already runs (`npx wrangler dev --local --ip 127.0.0.1` in server/lobby). Nothing leaves this PC: the DHT and the
search in the local network are off, and list and STUN server have addresses of this PC.
"""
import argparse, concurrent.futures, json, os, pathlib, subprocess, sys, tempfile, threading, time
from lobby_standin import Server, Stun

p = argparse.ArgumentParser()
p.add_argument("build"); p.add_argument("--server"); p.add_argument("--logs")
a = p.parse_args()
EXE = ".exe" if os.name == "nt" else ""
LIST, PLAY = (str(pathlib.Path(a.build).resolve() / (name + EXE)) for name in ("ps2lobbylisttest", "ps2netplaytest"))
logs = pathlib.Path(a.logs or tempfile.mkdtemp(prefix="lobby-client-"))
logs.mkdir(parents=True, exist_ok=True)
lock, failed, passed = threading.Lock(), [], 0
stun = Stun()


def check(ok, what, seen=""):
    global passed
    with lock:
        if ok: passed += 1
        else:
            failed.append(what)
            print("  FAIL %s   %s" % (what, str(seen)[-600:]), flush=True)
    return bool(ok)


def environment(server, **more):
    e = {k: v for k, v in os.environ.items() if not k.upper().startswith("PS2_")}
    e.update(PS2_LOBBY_SERVER=server if isinstance(server, str) else "http://127.0.0.1:%d" % server.port, PS2_NETPLAY_STUN="127.0.0.1:%d" % stun.port, PS2_NETPLAY_DHT="0", PS2_NETPLAY_LAN="0")
    e.update(more)
    return e


ASK = {"PS2_NETPLAY_DHT": ""}  # the DHT may be offered. It starts only after a yes, and nobody says yes here


def ask(server, *args, **more):
    out = subprocess.run([LIST, *map(str, args)], env=environment(server, **more), capture_output=True, timeout=90)
    text = out.stdout.decode("utf8", "replace").replace("\r\n", "\n")
    found = {}
    for line in text.splitlines():
        found.setdefault(line.split(" ")[0], []).append(line.partition(" ")[2])
    return found, text


class Player:
    def __init__(self, name, server, *args, **more):
        self.log = logs / (name + ".log")
        self.process = subprocess.Popen([PLAY, *map(str, args)], stdout=open(self.log, "wb"), stderr=subprocess.STDOUT,
                                        env=environment(server, PS2_NETPLAY_DATA_DIR=str(logs / (name + "-id")), **more))

    def text(self): return self.log.read_bytes().decode("utf8", "replace").replace("\r\n", "\n")

    def end(self, seconds=100):
        try: code = self.process.wait(seconds)
        except subprocess.TimeoutExpired:
            self.process.kill(); code = "time limit"
        return code, self.text()


def wait_for(what, seconds=20):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        found = what()
        if found: return found
        time.sleep(0.05)


def room_of(server, serial):
    def look():
        found, _ = ask(server, "get", "/rooms", 10)
        return next((r.split(" ") for r in found.get("room", []) if r.split(" ")[2] == serial), None)
    return wait_for(look)


# --- the helper and the protocol

def alone():
    text = ask("0")[1]
    check("PASS" in text, "the parts without a server", text)


def requests():
    s = Server(hold=2)
    found, text = ask(s, "get", "/rooms", 10)
    head = s.seen("/rooms")[0]["headers"]
    check(found["status"] == ["200"] and "room" not in found and found["wait"] == ["10"], "an empty list", text)
    check(head.get("x-ps2-app") == "ps2-native-recomp-lobby-1" and "content-type" not in head, "the header of a GET", head)
    peer, token = "ab" * 32, "0123456789abcdef" * 2
    body = json.dumps({"token": token, "peer": peer, "serial": "SLPM-65123", "pal": False, "delay": 0, "build": "63decf2d00", "port": 5000}, separators=(",", ":"))
    found, text = ask(s, "post", "/host", 10, body)
    check(found["status"] == ["200"] and found["wait"] == ["0"] and 1900 < int(found["ms"][0]) < 6000, "a held request", text)
    sent = s.seen("/host")[0]
    check(sent["body"].decode() == body and sent["headers"].get("content-type") == "application/json", "the body arrives unchanged", sent)
    found, text = ask(s, "get", "/rooms", 10)
    check(found.get("room", [""])[0].endswith("真・三國無双 シャドウ ハーツ"), "a name in Japanese", text)
    room = found["room"][0].split(" ")[0]
    found, text = ask(s, "post", "/join", 10, json.dumps({"id": room, "peer": "cd" * 32, "port": 6000}))
    check(found.get("host") == [peer + " 127.0.0.1:5000"], "the host's address", text)
    found, text = ask(s, "post", "/host", 10, body)
    check(found.get("joiner") == ["cd" * 32 + " 127.0.0.1:6000"] and int(found["ms"][0]) < 1500, "the joiner's address", text)
    found, text = ask(s, "off", "/leave", json.dumps({"token": token}))
    check(int(found["ms"][0]) < 1000 and wait_for(lambda: s.seen("/leave")) and wait_for(lambda: not s.rooms), "a request nobody waits for", text)
    found, text = ask(s, "post", "/join", 10, json.dumps({"id": room, "peer": "cd" * 32, "port": 6000}))
    check(found["status"] == ["404"] and found.get("refusal") == ["-1 This game is no longer in the list."], "a room that is gone", text)


def faults():
    s = Server()
    refusals = [(400, {"error": "Wrong."}), (403, {"error": "No."}), (404, {"error": "Gone."}), (409, {"error": "Newer."}), (410, {"error": "Ended."}), (413, {"error": "Long."}),
                (415, {"error": "Type."}), (429, {"error": "Too often.", "again": 33}), (503, {"error": "Voll. 一杯です。", "again": 60})]
    for status, body in refusals:
        s.faults["/rooms"] = [(status, body)]
        found, text = ask(s, "get", "/rooms", 10)
        check(found["status"] == [str(status)] and found.get("refusal") == ["%d %s" % (body.get("again", -1), body["error"])] and found["wait"] == [str(body.get("again", 5))], "refusal %d" % status, text)
    for fault, status in (("drop", "0"), ("html", "502"), ("broken", "200"), ("cut", "200")):
        s.faults["/rooms"] = [fault]
        found, text = ask(s, "get", "/rooms", 10)
        check(found["status"] == [status] and found["wait"] == ["5"] and "room" not in found and "refusal" not in found, "a server with the fault '%s'" % fault, text)
    s.faults["/rooms"] = ["hang"]
    found, text = ask(s, "get", "/rooms", 2)
    check(found["status"] == ["0"] and 1500 < int(found["ms"][0]) < 6000, "a server that hangs", text)


def gone_and_cancelled():
    s = Server()
    s.faults["/rooms"] = ["hang"]
    before = time.monotonic()
    found, text = ask(s, "cancel", "/rooms")
    check(int(found["ms"][0]) < 200 and time.monotonic() - before < 8 and s.seen("/rooms"), "a request that is given up", text)
    found, text = ask("http://127.0.0.1:9", "get", "/rooms", 10)
    check(found["status"] == ["0"], "no server at all", text)
    found, text = ask(s, "get", "/rooms", 10, PS2_LOBBY_CURL=str(logs / "no-such-curl"))
    check(found["status"] == ["-1"], "no curl on the PC", text)
    found, text = ask("0", "get", "/rooms", 10)
    check(found["status"] == ["0"] and int(found["ms"][0]) < 500, "the list turned off", text)
    if os.name != "nt":
        found, text = ask(s, "get", "/rooms", 10, LD_LIBRARY_PATH="/steam", LD_PRELOAD="")
        check(found["status"] == ["200"], "with Steam's library paths", text)


# --- two players

def meet(server, name="meet", serial="SLUS-20312", host_more={}, join_more={}, before_join=None):
    host = Player(name + "-host", server, "--list-host", serial, 7, 90, **host_more)
    room = room_of(server, serial)
    if not check(room, name + ": the room is in the list", host.text()):
        host.process.kill(); return
    if before_join: before_join(room)
    began = time.monotonic()
    client = Player(name + "-client", server, "--list-join", room[1], room[0], serial, 7, **join_more)
    c, h = client.end(), host.end(60)
    ok = check(c[0] == 0 and "PASS" in c[1], name + ": the joining player plays", c) & check(h[0] == 0 and "PASS" in h[1], name + ": the host plays", h)
    check("DHT" not in c[1] + h[1], name + ": no DHT", c[1] + h[1])
    left = wait_for(lambda: not any(r.split(" ")[0] == room[0] for r in ask(server, "get", "/rooms", 10)[0].get("room", [])), 6)
    check(left, name + ": the room leaves the list")
    if ok: print("  %s: %s" % (name, " / ".join(l for l in c[1].splitlines() if l.startswith("connected"))), flush=True)
    return room, h[1], c[1], time.monotonic() - began


def ordinary():
    s = Server()
    first = meet(s, "first")
    asked = len(stun.asked)
    second = meet(s, "second")
    check(first and second and first[0][1] != second[0][1], "a hosted game has a new PeerId every time")
    check(asked and all(json.loads(e["body"])["port"] in [source[1] for source in stun.asked] for e in s.seen("/host") + s.seen("/join")), "the ports are those STUN saw")


def between_two_requests():  # the host's answered request is not followed by the next one at once
    s = Server(hold=3)
    def gap(room):
        s.faults["/host"] = ["drop"]  # the next request is lost, so the host waits 5 s before it asks again
        wait_for(lambda: not s.faults["/host"])
        time.sleep(0.5)
    r = meet(s, "gap", before_join=gap)
    if r: check("does not answer (0); the next try in 5 s" in r[1], "gap: the host was between two requests", r[1])


def broken_line():  # the answer with the joiner goes into a dead line; here the joining player gets through alone, tests/lobby_routers.py has routers that do not let it
    s = Server()
    r = meet(s, "broken-line", before_join=lambda room: s.faults.update(answer=[1]))
    if r: check(not s.faults["answer"], "broken-line: the answer was lost")


def others():  # a player whose game differs is sent away and the next one plays; a room that is gone; a host that nobody can reach
    s = Server()
    host = Player("others-host", s, "--list-host", "SLUS-20312", 7, 90)
    room = room_of(s, "SLUS-20312")
    code, text = Player("others-wrong", s, "--list-join", room[1], room[0], "SLES-99999", 8).end()
    check(code == 1 and "different PS2 game serial" in text, "a player with another game is told why", text)
    check(room_of(s, "SLUS-20312"), "the room is still in the list after that")
    code, text = Player("others-right", s, "--list-join", room[1], room[0], "SLUS_203.12", 8).end()
    check(code == 0 and "PASS" in text and "initial machine states differ" in text, "the next player plays with a different machine", text)
    check(host.end()[0] == 0, "the host plays with the next player", host.text())
    code, text = Player("others-late", s, "--list-join", room[1], room[0], "SLUS-20312", 7).end()
    check(code == 1 and "no longer in the list" in text, "a room that is gone", text)


def later():  # the list is being restarted when the player joins
    s = Server()
    r = meet(s, "later", before_join=lambda room: s.faults.update({"/join": [(503, {"error": "In a moment.", "again": 3})]}))
    if r: check(len(s.seen("/join")) == 2 and "In a moment." in r[2], "later: asked again after the time the server says", r[2])


def no_way():
    s = Server()
    s.faults["/join"] = [(200, {"peer": "ab" * 32, "address": "127.0.0.1:9"})] * 2
    code, text = Player("no-way", s, "--list-join", "ab" * 32, "23456789ABCD", "SLUS-20312", 7).end()
    ended = float(text.split("ended after ")[1].split(" ")[0]) if "ended after" in text else 0
    check(code == 1 and "--netplay-connect <address>" in text and 19.5 < ended < 23, "no way to the host: the sentence after 20 s", text)


def server_gone():
    host = Player("gone-host", "http://127.0.0.1:9", "--list-host", "SLUS-20312", 7, 19, **ASK)
    client = Player("gone-client", "http://127.0.0.1:9", "--list-join", "ab" * 32, "23456789ABCD", "SLUS-20312", 7)
    code, text = host.end()
    check("DHT) starts" not in text and text.count("asked for the DHT") == 1 and "Only your own network" in text, "a host without the server asks once about the DHT", text)
    check("closing took" in text and int(text.split("closing took ")[1].split(" ")[0]) < 1500, "the end does not wait", text)
    code, text = client.end()
    check(code == 1 and "does not answer, so the host's address is not known" in text, "joining without the server", text)
    s = Server()
    s.faults["/host"] = ["hang"]
    host = Player("hang-host", s, "--list-host", "SLUS-20312", 7, 4)
    code, text = host.end()
    check(int(text.split("closing took ")[1].split(" ")[0]) < 1500 and wait_for(lambda: s.seen("/leave")), "the end does not wait for a server that hangs, and /leave goes out", text)


def browser():
    s = Server(again=2)
    for i, (serial, build, pal) in enumerate((("SLPM-65123", "63decf2d00", False), ("SLUS-20312", "63decf2d00", False), ("SLUS-20312", "aaaaaaaaaa", False), ("SLUS-20312", "63decf2d00", True))):
        s.rooms[str(i)] = {"id": "23456789ABC" + "DEFG"[i], "peer": "%064x" % (i + 0xab0000), "serial": serial, "pal": pal, "delay": 1, "build": build, "made": time.monotonic(), "asked": time.monotonic() + 99, "joiners": {}}
    watch = Player("browser", s, "--list-browse", "SLUS-20312", 14, **ASK)
    time.sleep(5); s.faults["/rooms"] = ["html"]
    text = watch.end()[1]
    rows = [l.split(" ") for l in text.splitlines() if l.startswith("room ")][:4]
    check([r[5] for r in rows] == ["join", "join", "join", "other-game"] and "三國無双" in text, "the rows of the menu", text)
    check("does not answer. Next try in 5 s. [offer the DHT]\nroom" in text and text.count("4 open games, 3 to join from here") == 2, "an error keeps the rows, then all is well again", text)
    asked = [e["at"] for e in s.seen("/rooms")]
    check(4 <= len(asked) <= 6 and all(b - c > 1.8 for c, b in zip(asked, asked[1:])), "the list is asked for at the server's pace", asked)
    slow = text.split("slowest look took ")[1].split(" ms, the end ")
    check(int(slow[0]) < 200 and int(slow[1].split(" ")[0]) < 1500, "nothing waits for the list", text[-200:])
    text = Player("browser-gone", "http://127.0.0.1:9", "--list-browse", "SLUS-20312", 4, **ASK).end()[1]
    check("[offer the DHT]" in text and "DHT) starts" not in text, "without the server the DHT is offered", text)


parts = [lambda: meet(a.server, "real-server"), lambda: meet(a.server, "real-server-2", "SCUS-97481")] if a.server else \
        [alone, requests, faults, gone_and_cancelled, ordinary, between_two_requests, broken_line, later, others, no_way, server_gone, browser]
began = time.monotonic()
with concurrent.futures.ThreadPoolExecutor(len(parts)) as pool:
    for part, job in [(part, pool.submit(part)) for part in parts]:
        try: job.result()
        except Exception as error: check(False, "%s broke off" % getattr(part, "__name__", "part"), repr(error))
print("%s: %d checks good, %d bad, %.0f s (logs in %s)" % ("FAIL" if failed else "PASS", passed, len(failed), time.monotonic() - began, logs), flush=True)
os._exit(1 if failed else 0)
