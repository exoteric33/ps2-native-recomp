#!/usr/bin/env python3
"""A small stand-in for the lobby server and for a STUN server, for the tests of the game's side. Standard library only.

    python tests/lobby_standin.py [--ip 127.0.0.1] [--port 8787] [--stun 3478]      both, until it is ended

It knows the requests, not the limits; the real server's own tests are tests/lobby_server.py. `faults` breaks it on purpose.
"""
import argparse, hashlib, json, re, socket, struct, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LETTERS = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ"
NAMES = {"SLPM-65123": "真・三國無双 シャドウ ハーツ", "SCUS-97481": "God of War II", "SLUS-20312": "Final Fantasy X"}
FORMS = {"token": r"[0-9a-f]{32}", "peer": r"[0-9a-f]{64}", "serial": r"[A-Z]{4}-[0-9]{5}", "build": r"[0-9a-f]{10}", "id": "[%s]{12}" % LETTERS}


class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, ip="127.0.0.1", port=0, hold=25, again=10):
        super().__init__((ip, port), Handler)
        self.port, self.hold, self.again = self.server_address[1], hold, again
        self.change = threading.Condition()
        self.rooms, self.log, self.faults = {}, [], {}  # faults: path -> list of what happens to the next requests ("hang", "drop", "html", ...)
        threading.Thread(target=self.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True).start()

    def handle_error(self, request, client_address): pass  # callers that hang up are part of the tests

    def seen(self, path): return [entry for entry in list(self.log) if entry["path"] == path]

    def alive(self):
        now = time.monotonic()
        return [r for r in self.rooms.values() if now - r["asked"] < 40]


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args): pass

    def reply(self, status, body, kind="application/json"):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()  # json.dumps writes Japanese as \u....
        self.send_response(status)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self): self.work(None)

    def do_POST(self):
        self.work(self.rfile.read(int(self.headers.get("Content-Length") or 0)))

    def work(self, raw):
        server, caller = self.server, self.client_address[0]
        entry = {"path": self.path, "at": time.monotonic(), "body": raw, "headers": {k.lower(): v for k, v in self.headers.items()}, "method": self.command}
        server.log.append(entry)
        fault = (server.faults.get(self.path) or [None]).pop(0) if server.faults.get(self.path) else None
        if fault == "hang":
            time.sleep(60); return
        if fault == "drop": return self.close_line()
        if fault == "html": return self.reply(502, b"<html><body>Error 1027</body></html>", "text/html")
        if fault == "broken": return self.reply(200, b'{"rooms": [{"id": "2345')
        if fault == "cut":  # says more than it sends
            self.send_response(200); self.send_header("Content-Length", "5000"); self.end_headers(); self.wfile.write(b'{"rooms": ['); return self.close_line()
        if isinstance(fault, tuple): return self.reply(*fault)
        if self.headers.get("X-PS2-App") != "ps2-native-recomp-lobby-1": return self.reply(403, {"error": "This server is only for the game."})
        if self.path == "/rooms": return self.list_rooms()
        if self.headers.get("Content-Type") != "application/json": return self.reply(415, {"error": "The body has to be JSON."})
        try: body = json.loads(raw)
        except ValueError: return self.reply(400, {"error": "The body is not JSON."})
        needed = {"/host": ("token", "peer", "serial", "build"), "/join": ("id", "peer"), "/leave": ("token",)}.get(self.path)
        if needed is None: return self.reply(404, {"error": "There is nothing here."})
        if any(not re.fullmatch(FORMS[f], str(body.get(f))) for f in needed) or (self.path != "/leave" and not (type(body.get("port")) is int and 0 < body["port"] < 65536)):
            return self.reply(400, {"error": "A field is wrong."})
        address = "%s:%d" % (caller, body.get("port", 0))
        if self.path == "/leave":
            with server.change:
                room = server.rooms.pop(body["token"], None)
                if room: room["gone"] = True
                server.change.notify_all()
            return self.reply(200, {})
        if self.path == "/join":
            with server.change:
                room = next((r for r in server.alive() if r["id"] == body["id"]), None)
                if not room: return self.reply(404, {"error": "This game is no longer in the list."})
                room["joiners"][body["peer"]] = (address, time.monotonic())
                server.change.notify_all()
                return self.reply(200, {"peer": room["peer"], "address": room["address"]})
        digest = hashlib.sha256(body["token"].encode()).digest()
        with server.change:
            room = server.rooms.setdefault(body["token"], {"id": "".join(LETTERS[b & 31] for b in digest[:12]), "made": time.monotonic(), "joiners": {}, "turn": 0, "gone": False})
            room.update({k: body[k] for k in ("peer", "serial", "pal", "delay", "build")}, address=address, asked=time.monotonic(), turn=room["turn"] + 1)
            turn, end = room["turn"], time.monotonic() + server.hold
            server.change.notify_all()
            while not room["joiners"] and not room["gone"] and room["turn"] == turn and time.monotonic() < end: server.change.wait(end - time.monotonic())
            if room["gone"]: return self.reply(410, {"error": "This game was ended."})
            if room["turn"] != turn: return self.reply(409, {"error": "A newer request waits."})
            now = time.monotonic()
            joiners = [{"peer": p, "address": a} for p, (a, at) in room["joiners"].items() if now - at < 20]
            room["joiners"] = {}
        if joiners and server.faults.get("answer"):  # the line breaks while the request waits: the joiner is lost with it
            server.faults["answer"].pop(0)
            return self.close_line()
        self.reply(200, {"id": room["id"], "joiners": joiners, "again": 0})

    def close_line(self):
        try: self.connection.shutdown(socket.SHUT_RDWR)
        except OSError: pass
        self.close_connection = True

    def list_rooms(self):
        now = time.monotonic()
        rooms = sorted(self.server.alive(), key=lambda r: -r["made"])
        self.reply(200, {"rooms": [{"id": r["id"], "peer": r["peer"], "serial": r["serial"], "name": NAMES.get(r["serial"], r["serial"]), "pal": r["pal"], "delay": r["delay"],
                                    "build": r["build"], "age": int(now - r["made"])} for r in rooms], "again": self.server.again})


class Stun:
    """Tells everybody who asks where the question came from (RFC 8489, XOR-MAPPED-ADDRESS)."""
    def __init__(self, ip="127.0.0.1", port=0):
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.socket.bind((ip, port))
        self.port, self.asked = self.socket.getsockname()[1], []
        threading.Thread(target=self.run, daemon=True).start()

    def run(self):
        while True:
            try: data, source = self.socket.recvfrom(2048)
            except ConnectionResetError: continue  # Windows: an earlier answer was not wanted
            except OSError: return
            if len(data) < 20 or data[:2] != b"\x00\x01" or data[4:8] != b"\x21\x12\xa4\x42": continue
            self.asked.append(source)
            ip = struct.unpack("!I", socket.inet_aton(source[0]))[0] ^ 0x2112A442
            value = struct.pack("!BBHI", 0, 1, source[1] ^ 0x2112, ip)
            self.socket.sendto(b"\x01\x01" + struct.pack("!H", 12) + data[4:20] + struct.pack("!HH", 0x0020, 8) + value, source)


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("--ip", default="127.0.0.1"); p.add_argument("--port", type=int, default=8787); p.add_argument("--stun", type=int, default=3478)
    p.add_argument("--lose-joiner", action="store_true", help="the first answer with a joiner is lost")
    a = p.parse_args()
    server, stun = Server(a.ip, a.port), Stun(a.ip, a.stun)
    if a.lose_joiner: server.faults["answer"] = [1]
    print("ready", flush=True)
    while True: time.sleep(3600)
