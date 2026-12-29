#!/usr/bin/env python3
"""Two players behind a router each, who meet through the list of open games. Linux, as root, with ip and iptables:

    sudo python3 tests/lobby_routers.py BUILD_DIR/ps2netplaytest [--joins 10] [--logs FOLDER]

Everything happens in network namespaces with invented addresses (203.0.113.x, for documentation); none of them has a way to the real network.

    player a -- router a --+                   +-- router b -- player b
     10.1.0.2    203.0.113.11 -- "Internet" -- 203.0.113.12    10.2.0.2
                                203.0.113.1: the list and STUN (tests/lobby_standin.py)

A list on 203.0.113.1 would need https, and the game takes http only from 127.0.0.1: so each player has a small relay there, whose way to the list
goes through the router like curl's own would. With `home` player b sits behind router a too, and the two have only their local network (mDNS): that router
lets no packet out and in again. Ordinary routers keep the port for every destination; "symmetric" ones pick a new one (--random-fully).
"""
import argparse, concurrent.futures, os, pathlib, re, shutil, subprocess, sys, tempfile, time

HERE = pathlib.Path(__file__).resolve()
RELAY = """
import socket, threading
def pump(a, b):
    try:
        while (d := a.recv(65536)): b.sendall(d)
    except OSError: pass
    for s in (a, b):
        try: s.shutdown(socket.SHUT_RDWR)
        except OSError: pass
l = socket.create_server(("127.0.0.1", 8787))
while True:
    c, _ = l.accept()
    try: o = socket.create_connection(("203.0.113.1", 8787), 5)
    except OSError: c.close(); continue
    o.settimeout(None)
    for x, y in ((c, o), (o, c)): threading.Thread(target=pump, args=(x, y), daemon=True).start()
"""


def run(*command): subprocess.run(command, check=True, stdout=subprocess.DEVNULL)


class World:
    def __init__(self, number, symmetric, logs, lose, home):
        self.tag, self.logs, self.processes = "ls%d%d" % (os.getpid() % 10000, number), logs, []
        n = lambda part: "%s-%s" % (self.tag, part)
        self.names = [n(p) for p in ("net", "ra", "rb", "a", "b")]
        net = self.names[0]
        for name in self.names:
            run("ip", "netns", "add", name)
            run("ip", "-n", name, "link", "set", "lo", "up")
        run("ip", "-n", net, "link", "add", "name", "br0", "type", "bridge")
        run("ip", "-n", net, "addr", "add", "203.0.113.1/24", "dev", "br0")
        run("ip", "-n", net, "link", "set", "br0", "up")
        for i, (router, player) in enumerate((("ra", "a"), ("rb", "b")), 1):
            r, p = n(router), n(player)
            run("ip", "-n", r, "link", "add", "out", "type", "veth", "peer", "name", "to" + router, "netns", net)
            run("ip", "-n", net, "link", "set", "to" + router, "master", "br0", "up")
            run("ip", "-n", r, "addr", "add", "203.0.113.%d/24" % (10 + i), "dev", "out")
            run("ip", "-n", r, "link", "set", "out", "up")
            run("ip", "-n", r, "link", "add", "name", "in", "type", "bridge")
            run("ip", "-n", r, "addr", "add", "10.%d.0.1/24" % i, "dev", "in")
            run("ip", "-n", r, "link", "set", "in", "up")
            if home: i, r = 1, n("ra")
            run("ip", "-n", r, "link", "add", "to" + player, "type", "veth", "peer", "name", "eth", "netns", p)
            run("ip", "-n", r, "link", "set", "to" + player, "master", "in", "up")
            run("ip", "-n", p, "addr", "add", "10.%d.0.%d/24" % (i, 3 if home and player == "b" else 2), "dev", "eth")
            run("ip", "-n", p, "link", "set", "eth", "up")
            run("ip", "-n", p, "route", "add", "default", "via", "10.%d.0.1" % i)
            r = n(router)
            run("ip", "netns", "exec", r, "sysctl", "-qw", "net.ipv4.ip_forward=1")
            table = ["ip", "netns", "exec", r, "iptables", "-w"]
            run(*table, "-t", "nat", "-A", "POSTROUTING", "-o", "out", "-j", "MASQUERADE", *(["--random-fully"] if player == symmetric else []))
            run(*table, "-P", "FORWARD", "DROP")  # nothing comes in that nobody inside asked for, and the router itself does not answer either
            run(*table, "-A", "FORWARD", "-i", "in", "-j", "ACCEPT")
            run(*table, "-A", "FORWARD", "-m", "conntrack", "--ctstate", "ESTABLISHED,RELATED", "-j", "ACCEPT")
            run(*table, "-A", "INPUT", "-i", "out", "-m", "conntrack", "!", "--ctstate", "ESTABLISHED,RELATED", "-j", "DROP")
        self.start("net", "list", [sys.executable, "-u", str(HERE.with_name("lobby_standin.py")), "--ip", "203.0.113.1", *(["--lose-joiner"] if lose else [])])
        for player in "ab": self.start(player, "relay-" + player, [sys.executable, "-c", RELAY])
        self.wait(lambda: "ready" in self.read("list"))
        time.sleep(0.5)

    def read(self, name): return (self.logs / ("%s-%s.log" % (self.tag, name))).read_text(errors="replace")

    def start(self, where, name, command, **more):
        env = {k: v for k, v in os.environ.items() if not k.startswith("PS2_")}
        env.update(PS2_LOBBY_SERVER="http://127.0.0.1:8787", PS2_NETPLAY_STUN="203.0.113.1:3478", PS2_NETPLAY_DHT="0", PS2_NETPLAY_LAN="0")
        env.update(more)
        process = subprocess.Popen(["ip", "netns", "exec", "%s-%s" % (self.tag, where), *command], env=env, stderr=subprocess.STDOUT, stdout=open(self.logs / ("%s-%s.log" % (self.tag, name)), "wb"))
        self.processes.append(process)
        return process

    def wait(self, what, seconds=20):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            found = what()
            if found: return found
            time.sleep(0.1)

    def room(self):
        out = subprocess.run(["ip", "netns", "exec", self.names[0], "curl", "-s", "-H", "X-PS2-App: ps2-native-recomp-lobby-1", "http://203.0.113.1:8787/rooms"], capture_output=True, text=True).stdout
        found = re.search(r'"id": "(\w+)", "peer": "(\w+)"', out)
        return found and found.groups()

    def close(self):
        for process in self.processes:
            if process.poll() is None: process.kill()
        for name in self.names: subprocess.run(["ip", "netns", "del", name], stderr=subprocess.DEVNULL)


def join(number, program, symmetric, logs, lose=False, home=False):
    world = None
    try:
        world = World(number, symmetric, logs, lose, home)
        lan = {"PS2_NETPLAY_LAN": "1"} if home else {}
        host = world.start("a", "host", [program, "--list-host", "SLUS-20312", "7", "60"], PS2_NETPLAY_DATA_DIR=str(logs / ("%s-ida" % world.tag)), **lan)
        found = world.wait(world.room)
        if not found: return False, "the room never came into the list: " + world.read("host")[-300:]
        client = world.start("b", "client", [program, "--list-join", found[1], found[0], "SLUS-20312", "7"], PS2_NETPLAY_DATA_DIR=str(logs / ("%s-idb" % world.tag)), **lan)
        try: code = client.wait(60)
        except subprocess.TimeoutExpired: code = "time limit"
        text = world.read("client")
        if symmetric:
            ended = re.search(r"ended after ([\d.]+) s", text)
            return code == 1 and "one of your two routers" in text and ended and 19.5 < float(ended[1]) < 23, text[-400:]
        try: hosted = host.wait(20)
        except subprocess.TimeoutExpired: hosted = "time limit"
        if lose: hosted = hosted or not re.search(r"connected after (8|9|1\d)\.", text)  # only the second /join brings them together
        return code == 0 and hosted == 0, "".join(re.findall(r"connected after.*", text)) or text[-400:]
    except Exception as error:
        return False, repr(error)
    finally:
        if world: world.close()


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("program"); p.add_argument("--joins", type=int, default=10); p.add_argument("--logs")
    a = p.parse_args()
    if os.geteuid() != 0 or not shutil.which("iptables"): sys.exit("needs root and iptables")
    logs = pathlib.Path(a.logs or tempfile.mkdtemp(prefix="lobby-routers-")); logs.mkdir(parents=True, exist_ok=True)
    program = str(pathlib.Path(a.program).resolve())
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        plain = [pool.submit(join, i, program, None, logs) for i in range(a.joins)]
        strict = [pool.submit(join, a.joins + i, program, side, logs) for i, side in enumerate("ab")]
        lost = pool.submit(join, a.joins + 2, program, None, logs, True)
        home = pool.submit(join, a.joins + 3, program, None, logs, False, True)
        plain, strict, lost, home = [j.result() for j in plain], [j.result() for j in strict], lost.result(), home.result()
    for ok, seen in plain + strict + [lost, home]: print("ok  " if ok else "FAIL", " | ".join(seen.strip().splitlines()[-3:]))
    good = sum(bool(ok) for ok, _ in plain), sum(bool(ok) for ok, _ in strict), bool(lost[0]), bool(home[0])
    print("%s: ordinary routers %d of %d joins; one that picks a new port for each destination: the right sentence %d of %d; a lost answer: %s; two players in one home: %s (logs in %s)" %
          ("PASS" if good == (a.joins, 2, True, True) else "FAIL", good[0], a.joins, good[1], 2, "the second request repairs it" if good[2] else "no", "they play" if good[3] else "no", logs))
    sys.exit(good != (a.joins, 2, True, True))
