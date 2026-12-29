#!/usr/bin/env python3
"""The lobby Worker (server/lobby) on this PC: every request, every limit, hosts that vanish, a restart. About a minute.

    python tests/lobby_server.py [--logs FOLDER]

Needs node and a wrangler that npx already has (nothing is downloaded, nobody is logged in, nothing goes to the internet: wrangler gets a proxy that
does not exist). Four local servers run at the same time; what differs from the real numbers stands in SERVERS. The callers are played with the header
CF-Connecting-IP, which the local server takes from anybody; Cloudflare's network sets it itself.
"""
import argparse, concurrent.futures, http.client, json, os, pathlib, re, shutil, signal, socket, subprocess, sys, tempfile, threading, time

ROOT = pathlib.Path(__file__).resolve().parent.parent
LOBBY = ROOT / "server" / "lobby"
SERVERS = {
    "real": {},                                                            # the real numbers, as deployed
    "crowd": {},                                                           # the same, with 300 rooms in it
    "short": {"hold": 2, "room": 4, "joiner": 2, "left": 2, "hour": 4, "window": 4},  # seconds, to see things end
    "day": {"daySlow": 10, "dayFull": 16},                                 # requests a day; later the restart
}
APP = {"X-PS2-App": "ps2-native-recomp-lobby-1"}
IPV4 = re.compile(r"\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}")

lock = threading.Lock()
failed, passed, answers = [], 0, []


def check(ok, what, seen=""):
    global passed
    with lock:
        if ok: passed += 1
        else:
            failed.append(what)
            print(f"  FAIL {what}   {str(seen)[:300]}", flush=True)
    return ok


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Server:
    def __init__(self, name, folder):
        self.name, self.folder, self.port = name, folder / name, free_port()
        self.folder.mkdir(parents=True)
        self.start()

    def start(self):
        dead = "http://127.0.0.1:9"
        tmp = self.folder / "tmp"
        (tmp / "update-check").mkdir(parents=True, exist_ok=True)
        (tmp / "update-check" / "wrangler-latest.json").write_text(json.dumps({"latest": None, "lastUpdate": int(time.time() * 1000)}))
        env = dict(os.environ, WRANGLER_SEND_METRICS="false", CLOUDFLARE_CF_FETCH_ENABLED="false", npm_config_offline="true", CI="1", TMP=str(tmp), TEMP=str(tmp), TMPDIR=str(tmp),
                   HTTPS_PROXY=dead, HTTP_PROXY=dead, https_proxy=dead, http_proxy=dead, NO_PROXY="127.0.0.1,localhost", no_proxy="127.0.0.1,localhost")
        command = [shutil.which("npx") or "npx", "--no-install", "wrangler", "dev", "--local", "--ip", "127.0.0.1", "--port", str(self.port),
                   "--inspector-port", str(free_port()), "--persist-to", str(self.folder / "state"), "--show-interactive-dev-session=false"]
        if SERVERS[self.name]: command += ["--var", "SETTINGS:" + json.dumps(SERVERS[self.name])]
        self.log = open(self.folder / "log.txt", "ab")
        self.process = subprocess.Popen(command, cwd=LOBBY, env=env, stdin=subprocess.DEVNULL, stdout=self.log, stderr=subprocess.STDOUT, start_new_session=os.name != "nt")
        end = time.time() + 60
        while time.time() < end and self.process.poll() is None:
            try:
                c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=30)
                c.request("GET", "/nothing-here")
                if c.getresponse().status == 404: return
            except OSError: pass
            time.sleep(0.2)
        self.stop()
        sys.exit(f"the server '{self.name}' did not start:\n" + (self.folder / "log.txt").read_text("utf-8", "replace")[-1500:])

    def stop(self):
        if self.process.poll() is None:
            if os.name == "nt": subprocess.run(["taskkill", "/T", "/F", "/PID", str(self.process.pid)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            else: os.killpg(self.process.pid, signal.SIGKILL)
        self.process.wait(20)
        self.log.close()

    def ask(self, method, path, body=None, ip="198.18.0.1", headers=None, timeout=60):
        """(status, answer). Every answer is kept for the search for addresses at the end."""
        h = dict(APP, **{"CF-Connecting-IP": ip})
        if body is not None: h["Content-Type"] = "application/json"
        for name, value in (headers or {}).items():
            if value is None: h.pop(name, None)
            else: h[name] = value
        data = body if body is None or isinstance(body, bytes) else json.dumps(body).encode()
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=timeout)
        try:
            c.request(method, path, data, h)
            r = c.getresponse()
            text = r.read().decode("utf-8")
            with lock: answers.append((path, r.status, text, str(r.getheaders())))
            try: return r.status, json.loads(text)
            except ValueError: return r.status, text
        except OSError as e: return 0, str(e)
        finally: c.close()

    def rooms(self, ip="198.18.0.2"):
        status, a = self.ask("GET", "/rooms", ip=ip)
        return a["rooms"] if status == 200 else check(False, f"{self.name}: a list", (status, a)) or []

    def later(self, method, path, body, ip):
        """The same in the background; .result() gives (status, answer, seconds)."""
        def run():
            t = time.time()
            return (*self.ask(method, path, body, ip), time.time() - t)
        return pool.submit(run)

    def vanish(self, body, ip):
        """A host's request whose program disappears: the line is cut without a word."""
        data = json.dumps(body).encode()
        s = socket.create_connection(("127.0.0.1", self.port), 10)
        s.sendall(f"POST /host HTTP/1.1\r\nHost: 127.0.0.1\r\nX-PS2-App: {APP['X-PS2-App']}\r\nCF-Connecting-IP: {ip}\r\nContent-Type: application/json\r\n"
                  f"Content-Length: {len(data)}\r\n\r\n".encode() + data)
        until(lambda: any(r["peer"] == body["peer"] for r in self.rooms(ip)), 10)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, b"\1\0\0\0" if os.name == "nt" else b"\1\0\0\0\0\0\0\0")
        s.close()


def until(what, seconds, step=0.2):
    end = time.time() + seconds
    while time.time() < end:
        if what(): return True
        time.sleep(step)
    return False


def token(n): return f"{n:032x}"
def peer(n): return f"{n:064x}"
def room(n, **other): return {"token": token(n), "peer": peer(n), "serial": "SCES-54206", "pal": True, "delay": 0, "build": "0123456789", "port": 50000 + n % 1000, **other}
def joiner(id, n, port=40000): return {"id": id, "peer": peer(n), "port": port}
def is_error(a): return isinstance(a, dict) and isinstance(a.get("error"), str) and a["error"].endswith(".") and set(a) <= {"error", "again"}


def open_room(s, n, ip, **other):
    """Starts a host's waiting request; (the request, the room as the list shows it)"""
    h = s.later("POST", "/host", room(n, **other), ip)
    found = []
    until(lambda: found.extend(r for r in s.rooms(ip) if r["peer"] == peer(n)) or found or h.done(), 10)
    check(bool(found), f"{s.name}: room {n} is in the list", h.result() if h.done() else "")
    return h, found[0] if found else {"id": "222222222222"}


# ---- the parts: each has its own addresses, so they can run at the same time ----

def the_table(s):
    status, a = s.ask("GET", "/", headers={"X-PS2-App": None})
    check(status == 200 and isinstance(a, str) and a.count("\n") == 1, "GET / says in one line what it is", a)
    t = time.time()
    h, r = open_room(s, 1, "198.18.1.1")
    check(time.time() - t < 2, "a room is in the list within two seconds", time.time() - t)
    check(set(r) == {"id", "peer", "serial", "name", "pal", "delay", "build", "age"}, "a room's fields", r)
    check((r["serial"], r["name"], r["pal"], r["delay"], r["build"]) == ("SCES-54206", "God of War II", True, 0, "0123456789") and r["age"] in (0, 1, 2), "a room's values", r)
    status, a = s.ask("POST", "/join", dict(joiner(r["id"], 2, 40002), address="198.18.99.99", later=[1]), "198.18.1.2")
    check((status, a) == (200, {"peer": peer(1), "address": "198.18.1.1:50001"}), "/join gives the host's peer and address", (status, a))
    status, a, seconds = h.result()
    check((status, a) == (200, {"id": r["id"], "joiners": [{"peer": peer(2), "address": "198.18.1.2:40002"}], "again": 0}), "/host gives the joiner's; an address in the body is ignored", a)
    check(seconds < 5, "the host is answered at once", seconds)

    # between two requests: the joiner waits for the next one; the same peer again takes its own place
    s.ask("POST", "/join", joiner(r["id"], 3, 40003), "198.18.1.3")
    s.ask("POST", "/join", joiner(r["id"], 3, 40033), "198.18.1.3")
    status, a, seconds = s.later("POST", "/host", room(1, port=50111, delay=1), "198.18.1.1").result()
    check(status == 200 and a["joiners"] == [{"peer": peer(3), "address": "198.18.1.3:40033"}] and a["id"] == r["id"] and seconds < 3, "a joiner between two requests is not lost", (a, seconds))

    # two requests with one token: the older one is answered, the newer one gets the joiner, with the newest values
    old = s.later("POST", "/host", room(1), "198.18.1.1"); time.sleep(0.7)
    new = s.later("POST", "/host", room(1, port=50112, delay=1, serial="ZZZZ-00000"), "198.18.1.1")
    status, a, seconds = old.result()
    check(status == 409 and is_error(a) and seconds < 5, "the older request is answered at once with 409", (status, a, seconds))
    mine = [x for x in s.rooms("198.18.1.1") if x["peer"] == peer(1)]
    check(len(mine) == 1 and mine[0]["delay"] == 1 and mine[0]["name"] == "ZZZZ-00000", "one room, new values; an unknown disc is its number", mine)
    status, a = s.ask("POST", "/join", joiner(r["id"], 4), "198.18.1.4")
    check(a.get("address") == "198.18.1.1:50112", "the newest port", a)
    status, a, _ = new.result()
    check(status == 200 and [j["peer"] for j in a["joiners"]] == [peer(4)], "the newer request gets the joiner", a)

    # leave
    status, a = s.ask("POST", "/join", joiner(r["id"], 1), "198.18.1.5")
    check(status == 400 and is_error(a), "nobody joins his own game", a)
    h = s.later("POST", "/host", room(1), "198.18.1.1"); time.sleep(0.7)
    status, a = s.ask("POST", "/leave", {"token": token(99)}, "198.18.1.1")
    check((status, a) == (200, {}) and not h.done(), "/leave with another token ends nothing", a)
    status, a = s.ask("POST", "/leave", {"token": token(1)}, "198.18.1.1")
    check((status, a) == (200, {}), "/leave", a)
    status, a, _ = h.result()
    check(status == 410 and is_error(a), "the waiting request of a room that left is answered with 410", (status, a))
    check(not [x for x in s.rooms("198.18.1.1") if x["peer"] == peer(1)], "the room is gone at once")
    status, a = s.ask("POST", "/host", room(1), "198.18.1.1")
    check(status == 410, "a late request does not bring it back", (status, a))
    status, a = s.ask("POST", "/join", joiner(r["id"], 5), "198.18.1.5")
    check(status == 404 and is_error(a), "joining a game that is gone", (status, a))


def strangers(s):
    """Everything wrong is refused with a sentence, and changes nothing."""
    ip = "198.18.2.1"
    good, good_join = room(20), joiner("222222222222", 21)
    cases = [("POST", p, b, None, 400) for p in ("/host", "/join", "/leave") for b in (b"", b"{", b"[]", b"null", b"7", b'"x"', b'{"token":"\xff\xfe"}', b"\xef\xbb", b"{}", b"[" * 1000)]
    wrong = {"token": ["", token(1)[1:], token(1) + "0", "G" * 32, token(0xabc).upper(), 5, None, [token(1)], {}, token(1) + "\n"],
             "peer": ["", "0" * 63, "0" * 65, "x" * 64, 0, True, "0" * 63 + "\u0660"], "build": ["", "012345678", "01234567890", "012345678g", 123456789],
             "serial": ["", "SLUS_20123", "slus-20123", "SLUS-2012", "SLUS-201234", "SLUS-20123\n", "<b>x</b>", 5, None, "SLUS-٢٠١٢٣"],
             "pal": [0, 1, "true", None], "delay": [2, -1, 0.5, "0", None, True, 1e300], "port": [0, -1, 65536, 1.5, "80", None, True, 1e300, 10 ** 400, [80]]}
    for name, values in wrong.items(): cases += [("POST", "/host", {**good, name: v}, None, 400) for v in values]
    for name in good: cases.append(("POST", "/host", {k: v for k, v in good.items() if k != name}, None, 400))
    for name in good_join: cases.append(("POST", "/join", {k: v for k, v in good_join.items() if k != name}, None, 400))
    cases += [("POST", "/join", {**good_join, "id": v}, None, 400) for v in ("", "2" * 11, "2" * 13, "1" * 12, "__proto__222", 5, None)]
    cases += [
        ("POST", "/host", {**good, "x": "a" * 1024}, None, 413), ("POST", "/leave", b" " * 1025, None, 413),
        ("POST", "/host", good, {"X-PS2-App": None}, 403), ("POST", "/host", good, {"X-PS2-App": "x"}, 403), ("GET", "/rooms", None, {"X-PS2-App": None}, 403),
        ("POST", "/host", good, {"Content-Type": None}, 415), ("POST", "/host", good, {"Content-Type": "text/plain"}, 415), ("POST", "/host", good, {"Content-Type": "application/jsonx"}, 415),
        ("GET", "/host", None, None, 405), ("POST", "/rooms", good, None, 405), ("DELETE", "/leave", None, None, 405), ("GET", "/__proto__", None, None, 404), ("GET", "/rooms/", None, None, 404),
        ("POST", "/", b"", None, 404), ("POST", "/host", good, {"CF-Connecting-IP": "2001:db8::7"}, 400), ("GET", "/rooms", None, {"CF-Connecting-IP": "2001:db8::7"}, 400),
        ("POST", "/host", good, {"CF-Connecting-IP": "198.18.2.256"}, 400),
    ]
    def one(case):
        method, path, body, headers, want = case
        status, a = s.ask(method, path, body, ip, headers)
        check(status == want and is_error(a), f"refused with {want}: {method} {path} {str(body)[:90]} {headers or ''}", (status, a))
    list(few.map(one, cases))
    # a big body in pieces, without a length, that never ends: the answer comes before the end
    k = socket.create_connection(("127.0.0.1", s.port), 10)
    k.sendall(f"POST /host HTTP/1.1\r\nHost: x\r\nX-PS2-App: {APP['X-PS2-App']}\r\nCF-Connecting-IP: {ip}\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n".encode())
    k.sendall(b"400\r\n" + b" " * 1024 + b"\r\n"); k.sendall(b"400\r\n" + b" " * 1024 + b"\r\n")
    try: first = k.recv(200)
    except OSError as e: first = repr(e).encode()
    k.close()
    check(b" 413 " in first, "a big body without a length is refused before its end", first)
    check(not [r for r in s.rooms(ip) if r["peer"] == peer(20)], "refused requests made no room")
    exact = json.dumps({"token": token(20)}).encode().ljust(1024)
    check(s.ask("POST", "/leave", exact, ip) == (200, {}), "exactly 1 KB is taken")


def the_limits(s):
    # 2 rooms for one address
    a1, r1 = open_room(s, 30, "198.18.3.1"); a2, _ = open_room(s, 31, "198.18.3.1")
    status, a = s.ask("POST", "/host", room(32), "198.18.3.1")
    check(status == 429 and is_error(a) and a["again"] == 40, "a third room of one address", (status, a))
    status, a = s.ask("POST", "/host", room(33), "198.18.3.1", {"X-Forwarded-For": "198.18.3.9", "X-Real-IP": "198.18.3.9", "True-Client-IP": "198.18.3.9"})
    check(status == 429, "other headers do not change the address", (status, a))
    s.ask("POST", "/leave", {"token": token(31)}, "198.18.3.1"); a2.result()
    a2, _ = open_room(s, 34, "198.18.3.1")
    # 4 joiners at once; the host's first answer takes one, the others wait for its next requests
    got = list(few.map(lambda n: s.ask("POST", "/join", joiner(r1["id"], 300 + n), f"198.18.3.{100 + n}"), range(7)))
    check(sorted(g[0] for g in got) == [200] * 4 + [429] * 3, "seven at once: four may join", got)
    check(all(is_error(g[1]) and 1 <= g[1]["again"] <= 20 for g in got if g[0] == 429), "the others are told when to try again", got)
    peers = [j["peer"] for j in a1.result()[1]["joiners"]]
    if len(peers) < 4: peers += [j["peer"] for j in s.ask("POST", "/host", room(30), "198.18.3.1")[1]["joiners"]]
    check(sorted(peers) == sorted(peer(300 + n) for n in range(7) if got[n][0] == 200), "the host gets exactly those four, each once", peers)
    # 30 joins an hour for one address: the same joiner, again and again
    r = open_room(s, 35, "198.18.3.2")[1]
    got = [s.ask("POST", "/join", joiner(r["id"], 350), "198.18.3.3") for _ in range(31)]
    check([g[0] for g in got] == [200] * 30 + [429] and 3500 < got[-1][1]["again"] <= 3600, "30 joins an hour for one address", got[-1])
    check(s.ask("POST", "/join", joiner(r["id"], 350), "198.18.3.4")[0] == 200, "another address still may")
    # 60 lists in 10 minutes
    got = list(few.map(lambda _: s.ask("GET", "/rooms", ip="198.18.3.5"), range(63)))
    check(sorted(g[0] for g in got) == [200] * 60 + [429] * 3, "60 lists in 10 minutes for one address", [g[0] for g in got])
    check(all(g[1]["again"] == 10 for g in got if g[0] == 200) and all(500 < g[1]["again"] <= 600 for g in got if g[0] == 429), "both say when to ask again")


def two_at_once(s):
    h, r = open_room(s, 40, "198.18.4.1")
    both = [s.later("POST", "/join", joiner(r["id"], 400 + n, 41000 + n), f"198.18.4.{10 + n}") for n in range(2)]
    check(all(b.result()[1] == {"peer": peer(40), "address": "198.18.4.1:50040"} for b in both), "two joiners at once both get the host")
    got = h.result()[1]["joiners"]
    if len(got) < 2: got += s.ask("POST", "/host", room(40), "198.18.4.1")[1]["joiners"]
    check(sorted((j["peer"], j["address"]) for j in got) == [(peer(400 + n), f"198.18.4.{10 + n}:{41000 + n}") for n in range(2)], "and the host gets both", got)


def real_times(s):
    """The real 25 s and 40 s, once."""
    t = time.time()
    h, _ = open_room(s, 50, "198.18.5.1")
    s.vanish(room(51), "198.18.5.2"); cut = time.time()
    status, a, seconds = h.result()
    check(status == 200 and a["joiners"] == [] and a["again"] == 0 and 24.5 < seconds < 27, "nobody comes: answered after 25 s", (a, seconds))
    print(f"  the waiting request took {seconds:.1f} s", flush=True)
    there = lambda n: any(r["peer"] == peer(n) for r in s.rooms("198.18.5.3"))
    while time.time() < t + 35: there(50); time.sleep(2)  # an object that nobody asks for 10 s is put away with all it knows (the document says why that is right)
    time.sleep(max(0, t + 37 - time.time()))
    check(there(50) and there(51), "both rooms are still there after 37 s")
    gone = until(lambda: not there(50) and not there(51), 8, 0.5)
    check(gone and time.time() - cut < 42.5, "a host that is gone leaves the list after 40 s", time.time() - cut)
    print(f"  the vanished host's room was gone after {time.time() - cut:.1f} s", flush=True)


def endings(s):
    """Shortened: hold 2 s, room 4 s, joiner 2 s, left 2 s, hour and window 4 s."""
    there = lambda n: any(r["peer"] == peer(n) for r in s.rooms(f"198.18.6.{100 + n}"))
    # a host that goes on asking stays, much longer than one room life, with one id
    ids, t = set(), time.time()
    while time.time() - t < 9:
        status, a = s.ask("POST", "/host", room(60), "198.18.6.1")
        if not check(status == 200 and a["joiners"] == [], "a host that goes on asking", (status, a)): break
        ids.add(a["id"])
    check(len(ids) == 1 and there(60), "its room stays, with the same id", ids)
    # the caller is gone in the middle of the wait: the room ends 4 s after the request, not later
    s.vanish(room(61), "198.18.6.2"); t = time.time()
    id61 = [r for r in s.rooms("198.18.6.161") if r["peer"] == peer(61)][0]["id"]
    time.sleep(2.5)
    check(there(61), "still there after its request ran out")
    check(until(lambda: not there(61), 4, 0.25) and time.time() - t < 5.5, "a vanished host's room ends", time.time() - t)
    check(s.ask("POST", "/join", joiner(id61, 610), "198.18.6.3")[0] == 404, "and nobody can join it")
    # a joiner waits 2 s for the host's next request, then it is dropped
    a, r = open_room(s, 62, "198.18.6.4"); a.result()
    s.ask("POST", "/join", joiner(r["id"], 620), "198.18.6.5"); time.sleep(2.4)
    status, a, seconds = s.later("POST", "/host", room(62), "198.18.6.4").result()
    check(status == 200 and a["joiners"] == [] and seconds > 1.5, "a joiner that waited too long is dropped", (a, seconds))
    # the counts of an address end
    a, r = open_room(s, 63, "198.18.6.6")
    got = [s.ask("POST", "/join", joiner(r["id"], 630), "198.18.6.7")[0] for _ in range(31)]
    lists = [g[0] for g in few.map(lambda _: s.ask("GET", "/rooms", ip="198.18.6.8"), range(61))]
    full = got[-1] == 429 and lists.count(429) == 1
    check(full, "both limits reached", (got[-1], lists.count(429)))
    s.ask("POST", "/leave", {"token": token(63)}, "198.18.6.6")
    time.sleep(4.2)
    h, r = open_room(s, 63, "198.18.6.6")
    check(s.ask("POST", "/join", joiner(r["id"], 630), "198.18.6.7")[0] == 200 and s.ask("GET", "/rooms", ip="198.18.6.8")[0] == 200, "after their time both may go on")


def crowd(s):
    """300 rooms, all waiting; 100 of them in one answer."""
    t = time.time()
    body = lambda n: room(n, serial=["SCES-53133", "SLUS-99999"][n % 2])
    hosts = [s.later("POST", "/host", body(1000 + n), f"198.18.{20 + n // 200}.{n % 200}") for n in range(300)]
    check(until(lambda: len(s.rooms("198.18.30.1")) == 100, 15), "100 rooms in one answer")
    time.sleep(max(0, 6 - (time.time() - t)))
    status, a = s.ask("POST", "/host", room(9999), "198.18.30.2")
    check(status == 503 and is_error(a) and a["again"] == 60, "the 301st room", (status, a))
    rooms = s.rooms("198.18.30.1")
    check(len({r["id"] for r in rooms}) == 100 and [r["age"] for r in rooms] == sorted(r["age"] for r in rooms), "the 100 newest, each once")
    size = len(json.dumps(rooms))
    times = []
    for _ in range(20):
        t1 = time.time(); s.rooms("198.18.30.3"); times.append(time.time() - t1)
    print(f"  300 rooms: a list is {size // 1024} KB and takes {sorted(times)[10] * 1000:.0f} ms", flush=True)
    # a joiner reaches the right one among them
    r = rooms[50]; n = int(r["peer"], 16)
    s.ask("POST", "/join", joiner(r["id"], 5), "198.18.30.4")
    status, a, _ = hosts[n - 1000].result()
    check(status == 200 and a["joiners"][0]["peer"] == peer(5), "a joiner reaches the right host", a)
    check(sum(h.done() for h in hosts) == 1, "and only that one", sum(h.done() for h in hosts))
    s.ask("POST", "/leave", {"token": token(n)}, "198.18.30.4")
    h = s.later("POST", "/host", room(9999), "198.18.30.2")
    check(until(lambda: s.rooms("198.18.30.5")[0]["peer"] == peer(9999), 5), "one leaves, the next one fits")
    got = [h.result() for h in hosts]
    check(sum(g[0] == 200 for g in got) == 300, "all 300 were answered", [g for g in got if g[0] != 200][:3])


def day_and_restart(s):
    """10 requests: again grows; 16: full. Then the server ends in the middle of a wait and starts anew."""
    h = s.later("POST", "/host", room(70), "198.18.7.1")                                  # 1
    time.sleep(1.5)
    seen = [s.ask("GET", "/rooms", ip="198.18.7.2") for _ in range(4)]                    # 2 to 5
    s.ask("GET", "/"); s.ask("GET", "/x"); s.ask("POST", "/host", {}, "198.18.7.1")       # 6 to 8, the refused ones count too (and the start's question)
    seen += [s.ask("GET", "/rooms", ip="198.18.7.2") for _ in range(12)]
    agains = [a.get("again") for status, a in seen if status == 200]
    full = [a for status, a in seen if status == 503]
    check(agains == sorted(agains) and set(agains) == {10, 60} and agains.count(60) == 6, "over the first mark the list asks for a minute", agains)
    check(full and all(is_error(a) and "full for today" in a["error"] and 1 <= a["again"] <= 3600 for a in full) and seen[-1][0] == 503, "over the second it is full for today", full[:1])
    check(s.ask("POST", "/host", room(71), "198.18.7.3")[0] == 503 and s.ask("POST", "/join", joiner(seen[0][1]["rooms"][0]["id"], 72), "198.18.7.4")[0] == 503, "for hosting and joining too")
    check(not h.done(), "who waits already goes on waiting")
    id = seen[0][1]["rooms"][0]["id"]
    s.stop()
    status, a, _ = h.result()
    check(status == 0 or status >= 500, "the server ends: the waiting request ends too", (status, a))
    s.start()
    check(s.rooms("198.18.7.2") == [], "nothing was stored")
    h, r = open_room(s, 70, "198.18.7.1")
    check(r["id"] == id, "the host's next request brings the room back with the same id", (r["id"], id))
    check(s.ask("POST", "/join", joiner(id, 73), "198.18.7.5")[0] == 200 and h.result()[1]["joiners"][0]["address"] == "198.18.7.5:40000", "and a joiner with the old list gets in")
    check(s.ask("POST", "/leave", {"token": token(70)}, "198.18.7.1")[0] == 200, "leave")


def no_address_anywhere(folder):
    """Every answer of the whole run: an address stands only where the two who meet get it."""
    found, given = [], 0
    for path, status, text, headers in answers:
        if status == 200 and path in ("/join", "/host"):
            a = json.loads(text)
            for x in [a] if path == "/join" else a["joiners"]:
                given += 1
                if not re.fullmatch(IPV4.pattern + r":\d{1,5}", x.pop("address")): found.append(text)
            text = json.dumps(a)
        if IPV4.search(text + headers) or "2001:db8" in text + headers: found.append((path, status, text[:200], headers))
    check(not found, "an address where none belongs", found[:3])
    check(given > 40 and len(answers) > 700, "the search looked at real answers", (given, len(answers)))
    logs = "".join(f.read_text("utf-8", "replace") for f in folder.glob("*/log.txt"))
    check("198.18." not in logs and len(logs) > 1000, "an address in the server's output")
    source = (LOBBY / "src" / "index.js").read_text("utf-8")
    config = re.sub(r"//.*", "", (LOBBY / "wrangler.jsonc").read_text("utf-8"))
    check("console." not in source and ".storage" not in source and '"observability": { "enabled": false }' in config and '"vars"' not in config, "no log, no storage, no test setting in the deployed Worker")
    print(f"  {len(answers)} answers searched for addresses, {given} given to the two who meet", flush=True)


args = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
args.add_argument("--logs", help="an empty folder for the servers' logs (else a temporary one)")
args = args.parse_args()
began = time.time()
folder = pathlib.Path(args.logs or tempfile.mkdtemp(prefix="lobby-")).resolve()
pool = concurrent.futures.ThreadPoolExecutor(400)
few = concurrent.futures.ThreadPoolExecutor(12)
servers = {}
try:
    with concurrent.futures.ThreadPoolExecutor(4) as start:
        for name, server in zip(SERVERS, start.map(lambda n: Server(n, folder), SERVERS)): servers[name] = server
    print(f"four servers after {time.time() - began:.0f} s", flush=True)
    parts = [(the_table, "real"), (strangers, "real"), (the_limits, "real"), (two_at_once, "real"), (real_times, "real"), (endings, "short"), (crowd, "crowd"), (day_and_restart, "day")]
    with concurrent.futures.ThreadPoolExecutor(len(parts)) as run:
        work = {part.__name__: run.submit(part, servers[name]) for part, name in parts}
        for name, w in work.items():
            try: w.result(150)
            except Exception as e: check(False, f"{name} broke off: {e!r}")
finally:
    for server in servers.values(): server.stop()
no_address_anywhere(folder)
if not args.logs: shutil.rmtree(folder, ignore_errors=True)
print(f"lobby server: {passed} checks good, {len(failed)} failed, {time.time() - began:.0f} s", flush=True)
os._exit(1 if failed else 0)
