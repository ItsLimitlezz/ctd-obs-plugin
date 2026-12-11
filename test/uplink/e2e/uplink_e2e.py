#!/usr/bin/env python3
"""End-to-end test of the OBS uplink (CTD Relay API §12.3) with the real engine (ctd-uplink-e2e).

This script is both sides the plugin talks to:
- a stand-in CTD Relay: GET /api/v1/apps/{appId}/obs/uplink, subprotocol ctd-obs-uplink.1, the "<channel> <payload>"
  framing, welcome/open/close/ping, the refusals and close codes of §12.3, playing the phone's part on each channel;
- a stand-in OBS (obs-websocket 5): Hello with an auth challenge, Identify checked against the password, requests
  answered, a 3 MB answer, closing a session with 4009.

Python's standard library only. Run: uplink_e2e.py <path to ctd-uplink-e2e>
"""

import base64
import hashlib
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

OBS_PASSWORD = "obs-secret-p4ss"
SCALE = "0.1"  # timeouts and backoffs, so the drop and silence scenarios run in seconds
GUID = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

failures = []


def check(cond, what):
    if cond:
        print("  ok   " + what)
    else:
        print("  FAIL " + what)
        failures.append(what)


# ---------------------------------------------------------------- WebSocket server side


class Ws:
    """One server-side WebSocket connection (frames from the client are masked)."""

    def __init__(self, sock):
        self.sock = sock
        self.buf = b""
        self.lock = threading.Lock()
        self.closed = False

    def _read(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("eof")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv(self, timeout=10):
        """(opcode, payload) of the next whole message; pings are answered here."""
        self.sock.settimeout(timeout)
        message, mop = b"", None
        while True:
            b0, b1 = self._read(2)
            op, fin, masked, n = b0 & 0x0F, b0 & 0x80, b1 & 0x80, b1 & 0x7F
            assert masked, "client frames must be masked"
            if n == 126:
                n = struct.unpack(">H", self._read(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self._read(8))[0]
            mask = self._read(4)
            data = bytearray(self._read(n))
            for i in range(n):
                data[i] ^= mask[i & 3]
            data = bytes(data)
            if op == 9:
                self.send(data, 10)
                continue
            if op == 10:
                return (10, data)
            if op == 8:
                return (8, data)
            if op != 0:
                mop = op
            message += data
            if fin:
                return (mop, message)

    def send(self, payload, op=1):
        if isinstance(payload, str):
            payload = payload.encode()
        n = len(payload)
        head = bytes([0x80 | op])
        if n < 126:
            head += bytes([n])
        elif n < 65536:
            head += bytes([126]) + struct.pack(">H", n)
        else:
            head += bytes([127]) + struct.pack(">Q", n)
        with self.lock:
            self.sock.sendall(head + payload)

    def close(self, code=1000, reason=""):
        try:
            self.send(struct.pack(">H", code) + reason.encode(), 8)
        except OSError:
            pass
        self.closed = True
        try:
            self.sock.close()
        except OSError:
            pass


def read_request(sock):
    sock.settimeout(10)
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = sock.recv(4096)
        if not chunk:
            raise ConnectionError("eof before the request")
        data += chunk
    head = data.split(b"\r\n\r\n", 1)[0].decode()
    lines = head.split("\r\n")
    method, path, _ = lines[0].split(" ", 2)
    headers = {}
    for line in lines[1:]:
        k, v = line.split(":", 1)
        headers[k.strip().lower()] = v.strip()
    return method, path, headers


def accept(sock, headers, protocol):
    key = headers["sec-websocket-key"]
    acc = base64.b64encode(hashlib.sha1(key.encode() + GUID).digest()).decode()
    sock.sendall(
        (
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            f"Sec-WebSocket-Accept: {acc}\r\n" + (f"Sec-WebSocket-Protocol: {protocol}\r\n" if protocol else "") + "\r\n"
        ).encode()
    )
    return Ws(sock)


def refuse(sock, status, code, retry_after=None):
    body = json.dumps({"type": "about:blank", "title": "refused", "status": status, "code": code}).encode()
    extra = f"Retry-After: {retry_after}\r\n" if retry_after else ""
    sock.sendall(
        (
            f"HTTP/1.1 {status} Refused\r\nContent-Type: application/problem+json\r\n{extra}"
            f"Content-Length: {len(body)}\r\nConnection: close\r\n\r\n"
        ).encode()
        + body
    )
    sock.close()


def listener():
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", 0))
    s.listen(16)
    return s


# ---------------------------------------------------------------- the stand-in OBS


class FakeObs:
    def __init__(self):
        self.sock = listener()
        self.port = self.sock.getsockname()[1]
        self.sessions = []  # Ws of each session
        self.identified = 0
        self.bad_auth = 0
        self.secrets = []  # each session's derived secret, b64(sha256(password + salt)): never to reach Relay
        self.lock = threading.Lock()
        threading.Thread(target=self._serve, daemon=True).start()

    def _serve(self):
        while True:
            c, _ = self.sock.accept()
            threading.Thread(target=self._session, args=(c,), daemon=True).start()

    def _session(self, c):
        try:  # noqa: SIM105 (the plugin may close first; that's for the scenarios to judge)
            _, _, headers = read_request(c)
            assert headers.get("sec-websocket-protocol") == "obswebsocket.json"
            ws = accept(c, headers, "obswebsocket.json")
            with self.lock:
                self.sessions.append(ws)
            challenge = base64.b64encode(os.urandom(32)).decode()
            salt = base64.b64encode(os.urandom(32)).decode()
            ws.send(json.dumps({"op": 0, "d": {"obsWebSocketVersion": "5.6.2", "rpcVersion": 1,
                                               "authentication": {"challenge": challenge, "salt": salt}}}))
            op, msg = ws.recv()
            ident = json.loads(msg)
            secret = base64.b64encode(hashlib.sha256((OBS_PASSWORD + salt).encode()).digest()).decode()
            with self.lock:
                self.secrets.append(secret)
            want = base64.b64encode(hashlib.sha256((secret + challenge).encode()).digest()).decode()
            if ident.get("op") != 1 or ident["d"].get("authentication") != want:
                with self.lock:
                    self.bad_auth += 1
                ws.close(4009, "Authentication failed.")
                return
            with self.lock:
                self.identified += 1
            ws.send(json.dumps({"op": 2, "d": {"negotiatedRpcVersion": ident["d"].get("rpcVersion", 1)}}))
            while True:
                op, msg = ws.recv(timeout=120)
                if op == 8:
                    ws.closed = True
                    return
                req = json.loads(msg)
                d = req.get("d", {})
                if d.get("requestType") == "GetBig":
                    data = {"imageData": "A" * (3 * 1024 * 1024)}
                elif d.get("requestType") == "CloseMe":
                    ws.close(4009, "closed by the test")
                    return
                else:
                    data = {"echo": d.get("requestData", {})}
                ws.send(json.dumps({"op": 7, "d": {"requestType": d.get("requestType"),
                                                   "requestId": d.get("requestId"),
                                                   "requestStatus": {"result": True, "code": 100},
                                                   "responseData": data}}))
        except (ConnectionError, OSError, socket.timeout, AssertionError, ValueError, KeyError):
            return


# ---------------------------------------------------------------- the stand-in CTD Relay


class Uplink:
    """The plugin's uplink, from Relay's side."""

    def __init__(self, ws):
        self.ws = ws
        self.frames = []  # every frame from the plugin, raw
        self.channel_msgs = {}  # channel -> [payload]
        self.controls = []
        self.cv = threading.Condition()
        self.dead = False
        self.silent = False  # True: no pings (the silence scenario)
        threading.Thread(target=self._reader, daemon=True).start()
        threading.Thread(target=self._pinger, daemon=True).start()

    def _pinger(self):
        """Relay pings every 10 s; with the plugin's timeouts scaled to 0.1 here, every second."""
        while not self.dead and not self.ws.closed:
            time.sleep(1)
            if not self.silent:
                try:
                    self.send(0, {"op": "ping", "t": int(time.time() * 1000)})
                except OSError:
                    return

    def _reader(self):
        try:
            while True:
                op, data = self.ws.recv(timeout=300)
                if op == 8:
                    break
                if op == 10:
                    continue
                text = data.decode()
                ch, payload = text.split(" ", 1)
                assert str(int(ch)) == ch
                with self.cv:
                    self.frames.append(text)
                    if ch == "0":
                        self.controls.append(json.loads(payload))
                    else:
                        self.channel_msgs.setdefault(int(ch), []).append(payload)
                    self.cv.notify_all()
        except (ConnectionError, OSError, socket.timeout, ValueError, AssertionError):
            pass
        with self.cv:
            self.dead = True
            self.cv.notify_all()

    def wait(self, pred, timeout=10):
        end = time.time() + timeout
        with self.cv:
            while not pred():
                left = end - time.time()
                if left <= 0:
                    return False
                self.cv.wait(left)
            return True

    def control(self, op, timeout=10, after=0):
        found = []

        def pred():
            found[:] = [c for c in self.controls[after:] if c.get("op") == op]
            return bool(found)

        return found[0] if self.wait(pred, timeout) else None

    def on(self, ch, timeout=10, count=1):
        ok = self.wait(lambda: len(self.channel_msgs.get(ch, [])) >= count, timeout)
        return [json.loads(m) for m in self.channel_msgs.get(ch, [])] if ok else None

    def send(self, ch, obj):
        self.ws.send(f"{ch} " + (obj if isinstance(obj, str) else json.dumps(obj)))


class FakeRelay:
    def __init__(self):
        self.sock = listener()
        self.port = self.sock.getsockname()[1]
        self.base = f"http://127.0.0.1:{self.port}/api/v1"
        self.uplinks = []
        self.requests = []
        self.mode = {}  # token -> list of refusals to give before accepting
        self.welcome = {"op": "welcome", "v": 1, "pingIntervalMs": 10000, "timeoutMs": 30000, "maxChannels": 32}
        self.cv = threading.Condition()
        threading.Thread(target=self._serve, daemon=True).start()

    def _serve(self):
        while True:
            c, _ = self.sock.accept()
            threading.Thread(target=self._conn, args=(c,), daemon=True).start()

    def _conn(self, c):
        """One connection from the plugin. A socket the plugin already closed ends it quietly: the checks are made
        by the scenarios, not here."""
        try:
            self._conn_inner(c)
        except (ConnectionError, OSError, ValueError, socket.timeout, json.JSONDecodeError):
            pass

    def _conn_inner(self, c):
        try:
            method, path, headers = read_request(c)
        except (ConnectionError, OSError, ValueError):
            return
        with self.cv:
            self.requests.append((method, path, headers))
        token = headers.get("authorization", "").removeprefix("Bearer ")
        parts = path.split("/")
        if method != "GET" or len(parts) != 7 or parts[1:4] != ["api", "v1", "apps"] or parts[5:] != ["obs", "uplink"]:
            return refuse(c, 404, "not_found")
        if "ctd-obs-uplink.1" not in headers.get("sec-websocket-protocol", ""):
            return refuse(c, 400, "invalid")
        plan = self.mode.get(token)
        if token == "revoked":
            return refuse(c, 401, "unauthenticated")
        if token == "noscope":
            return refuse(c, 403, "missing_scope")
        if parts[4] == "owned-app":
            return refuse(c, 409, "app_owned")
        if plan:
            status, code = plan.pop(0)
            return refuse(c, status, code, retry_after=1 if status == 429 else None)
        ws = accept(c, headers, "ctd-obs-uplink.1")
        # hello within 10 s
        op, data = ws.recv()
        ch, payload = data.decode().split(" ", 1)
        hello = json.loads(payload)
        u = None
        if ch == "0" and hello.get("op") == "hello":
            ws.send("0 " + json.dumps(self.welcome))
            u = Uplink(ws)
            u.hello = hello
            u.headers = headers
        else:
            ws.close(4302, "Send hello first")
        with self.cv:
            if u:
                self.uplinks.append(u)
            self.cv.notify_all()

    def next_uplink(self, index, timeout=15):
        with self.cv:
            end = time.time() + timeout
            while len(self.uplinks) <= index:
                left = end - time.time()
                if left <= 0:
                    return None
                self.cv.wait(left)
            return self.uplinks[index]


# ---------------------------------------------------------------- the driver


class Driver:
    def __init__(self, exe, base, token, app, port_file, seconds, scale=SCALE):
        env = {k: v for k, v in os.environ.items() if "proxy" not in k.lower()}  # straight to 127.0.0.1
        self.proc = subprocess.Popen([exe, base, token, app, port_file, OBS_PASSWORD, str(seconds), scale],
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
        self.lines = []
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.proc.stdout:
            self.lines.append(line.rstrip("\n"))

    def finish(self, timeout=30):
        try:
            self.proc.wait(timeout)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        time.sleep(0.1)
        return self.proc.returncode

    def saw(self, text):
        return any(text in line for line in self.lines)


def scenario_main(exe, relay, obs, port_file):
    print("main: sessions through the uplink")
    d = Driver(exe, relay.base, "good", "ctd-obs-plugin-studio", port_file, 60)
    u = relay.next_uplink(len(relay.uplinks))
    check(u is not None, "the plugin opened the uplink")
    if not u:
        d.finish(1)
        return
    check(u.headers.get("authorization") == "Bearer good", "the token goes in the Authorization header")
    check(u.hello.get("v") == 1 and u.hello.get("plugin") == "0.10.0-test", "hello carries v and the plugin version")

    # session 1: Hello without authentication, Identify answered by the plugin, a request
    u.send(0, {"op": "open", "ch": 1})
    msgs = u.on(1)
    check(msgs and msgs[0]["op"] == 0, "OBS's Hello arrives on channel 1")
    check(msgs and "authentication" not in msgs[0]["d"], "the Hello reaches Relay without its challenge")
    u.send(1, {"op": 1, "d": {"rpcVersion": 1, "eventSubscriptions": 33}})
    msgs = u.on(1, count=2)
    check(msgs and msgs[1]["op"] == 2, "OBS identified the session (the plugin answered the challenge)")
    u.send(1, {"op": 6, "d": {"requestType": "GetSceneList", "requestId": "a1", "requestData": {"x": 1}}})
    msgs = u.on(1, count=3)
    check(msgs and msgs[2]["op"] == 7 and msgs[2]["d"]["requestId"] == "a1", "a request and its answer pass through")

    # session 2 at the same time, and a 3 MB answer on it
    u.send(0, {"op": "open", "ch": 2})
    check(u.on(2) is not None, "a second session opens alongside")
    u.send(2, {"op": 1, "d": {"rpcVersion": 1}})
    check(u.on(2, count=2) is not None, "the second session identifies")
    u.send(2, {"op": 6, "d": {"requestType": "GetBig", "requestId": "big"}})
    msgs = u.on(2, count=3, timeout=20)
    check(msgs and len(msgs[2]["d"]["responseData"]["imageData"]) == 3 * 1024 * 1024, "a 3 MB answer arrives whole")

    # ping/pong on the control channel
    n = len(u.controls)
    u.send(0, {"op": "ping", "t": 1796950000000})
    pong = None
    for _ in range(20):
        pong = u.control("pong", after=n)
        if not pong or pong.get("t") == 1796950000000:
            break
        n = u.controls.index(pong) + 1
    check(pong and pong.get("t") == 1796950000000, "pong echoes the ping's t")

    # OBS closes session 2 with its own code
    u.send(2, {"op": 6, "d": {"requestType": "CloseMe", "requestId": "c"}})
    close = u.control("close")
    check(close and close.get("ch") == 2 and close.get("code") == 4009, "OBS's close code reaches Relay (4009)")

    # Relay closes session 1: the plugin closes its socket to OBS
    before = sum(1 for s in obs.sessions if s.closed)
    u.send(0, {"op": "close", "ch": 1, "code": 1000, "reason": ""})
    time.sleep(1.0)
    check(sum(1 for s in obs.sessions if s.closed) > before, "closing a channel closes the plugin's socket to OBS")

    # OBS unreachable: close 4101
    with open(port_file, "w") as f:
        f.write("1")  # nothing listens on port 1
    n = len(u.controls)
    u.send(0, {"op": "open", "ch": 3})
    close = u.control("close", after=n)
    check(close and close.get("ch") == 3 and close.get("code") == 4101, "OBS unreachable: close 4101")
    with open(port_file, "w") as f:
        f.write("0")  # "OBS's WebSocket server is off"
    n = len(u.controls)
    u.send(0, {"op": "open", "ch": 4})
    close = u.control("close", after=n)
    check(close and close.get("ch") == 4 and close.get("code") == 4101, "OBS's server off: close 4101")
    with open(port_file, "w") as f:
        f.write(str(obs.port))

    # the password never travels
    with obs.lock:
        secrets = list(obs.secrets)
    check(secrets and not any(OBS_PASSWORD in fr or any(x in fr for x in secrets) for fr in u.frames),
          "OBS's password (and the secret derived from it) never reaches Relay")
    check(not any('"authentication"' in fr for fr in u.frames), "no authentication field ever reaches Relay")

    # another connection takes over: the plugin stops and says why
    u.ws.close(4300, "Another connection took over")
    code = d.finish(20)
    check(code == 4 and d.saw("stop=duplicate"), "close 4300 stops the plugin (a second copy uses this id)")
    if code != 4:
        print("\n".join("    | " + line for line in d.lines[-40:]))


def scenario_refusals(exe, relay, port_file):
    print("refusals before the upgrade")
    for token, app, want, name in [("revoked", "a", 1, "revoked"), ("noscope", "a", 2, "no_scope"),
                                   ("good", "owned-app", 3, "app_owned")]:
        d = Driver(exe, relay.base, token, app, port_file, 15)
        code = d.finish(20)
        check(code == want and d.saw("stop=" + name), f"{name}: the plugin stops and doesn't retry")
    # 404: register the app, then retry; 429: wait, then retry
    relay.mode["retry"] = [(404, "not_found"), (429, "rate_limited")]
    start = len(relay.uplinks)
    d = Driver(exe, relay.base, "retry", "ctd-obs-plugin-x", port_file, 30)
    u = relay.next_uplink(start, timeout=25)
    check(u is not None, "after 404 and 429 the plugin retries and connects")
    check(d.saw("register=1"), "404 asks the plugin to register the app")
    if u:
        u.ws.close(4300, "done")
    d.finish(20)


def scenario_drop_and_silence(exe, relay, port_file):
    print("reconnecting")
    start = len(relay.uplinks)
    relay.welcome = dict(relay.welcome, timeoutMs=20000)  # x0.1 = 2 s of silence (pings come every 1 s)
    d = Driver(exe, relay.base, "good", "ctd-obs-plugin-drop", port_file, 60)
    u = relay.next_uplink(start)
    check(u is not None, "connected")
    if u:
        u.ws.sock.close()  # the network drops
    u2 = relay.next_uplink(start + 1, timeout=10)
    check(u2 is not None, "after a drop the plugin reconnects with backoff")
    if u2:
        u2.silent = True
    # silence: Relay sends nothing (no pings): the plugin gives up on it and reconnects
    u3 = relay.next_uplink(start + 2, timeout=15)
    check(u3 is not None, "after 30 s (scaled) without a frame the plugin reconnects")
    if u3:
        u3.ws.close(4300, "done")
    d.finish(20)
    relay.welcome = dict(relay.welcome, timeoutMs=30000)


def main():
    exe = sys.argv[1]
    obs = FakeObs()
    relay = FakeRelay()
    with tempfile.TemporaryDirectory() as tmp:
        port_file = os.path.join(tmp, "obs-port")
        with open(port_file, "w") as f:
            f.write(str(obs.port))
        scenario_main(exe, relay, obs, port_file)
        scenario_refusals(exe, relay, port_file)
        scenario_drop_and_silence(exe, relay, port_file)
    print(f"{len(failures)} failed" if failures else "all passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
