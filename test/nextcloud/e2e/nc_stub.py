#!/usr/bin/env python3
"""A stand-in for the parts of a Nextcloud server that CTD OBS uses (test/nextcloud/e2e).

Login Flow v2, the OCS user and app password endpoints, WebDAV (MKCOL, PROPFIND, PUT, GET, MOVE, DELETE) under
/remote.php/dav/files/<user>/ and chunked upload v2 under /remote.php/dav/uploads/<user>/<id>/, with Nextcloud's rules
for chunks (Destination header on every request, chunks of at least 5 MB but the last, assembly in name order,
OC-Total-Length must match). Files live in memory.

Test controls (no auth): GET /test/state (JSON), POST /test/fail-chunk?n=<k> (the k-th chunk PUT from now is cut off
halfway), POST /test/corrupt?path=<files path> (flips one byte of a stored file), POST /test/evil-login (the next
login flow points its poll endpoint at another host), POST /test/evil-poll-server (the next granted poll names another
server), POST /test/slow-move?s=<seconds> (the next assembly is done at once, but answered only after that long),
POST /test/stall-chunk?n=<k>&s=<seconds> (the k-th chunk PUT from now reads nothing for that long; a client that hung
up meanwhile leaves no chunk), POST /test/app-password (a new app password, as a finished sign-in would get, with the
login name and user id: for tests that start signed in).

Usage: nc_stub.py <port>
"""

import base64
import hashlib
import json
import re
import secrets
import sys
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOGIN = "juan@example.com"
USER_ID = "juan-id"  # differs from the login name, as it can on a real server
CHUNK_MIN = 5 * 1024 * 1024

lock = threading.Lock()
state = {
    "files": {},  # "a/b/c.mkv" -> bytes
    "dirs": set([""]),
    "uploads": {},  # id -> {"dest": url, "chunks": {name: bytes}}
    "flows": {},  # token -> {"approved": bool}
    "passwords": set(),
    "requests": [],  # [method, path, had_auth]
    "chunk_puts": {},  # "id/name" -> count
    "fail_chunk_in": 0,
    "stall_chunk_in": 0,
    "stall_chunk_s": 0,
    "evil_login": False,
    "evil_poll_server": False,
    "slow_move_s": 0,
    "mtimes": {},
    "etags": {},  # files path -> etag
}


def dav_path(path, prefix):
    rest = path[len(prefix):]
    return urllib.parse.unquote(rest).strip("/")


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    # ---- helpers -----------------------------------------------------------------------------------------------
    def body(self):
        n = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(n) if n else b""

    def send(self, code, data=b"", ctype="application/octet-stream", headers=None):
        if isinstance(data, str):
            data = data.encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)

    def authed(self):
        h = self.headers.get("Authorization", "")
        if not h.startswith("Basic "):
            return False
        try:
            user, _, pw = base64.b64decode(h[6:]).decode().partition(":")
        except Exception:
            return False
        return user == LOGIN and pw in state["passwords"]

    def note(self):
        with lock:
            state["requests"].append([self.command, self.path, self.headers.get("Authorization") is not None])

    def origin(self):
        return "http://" + self.headers.get("Host")

    # ---- dispatch ----------------------------------------------------------------------------------------------
    def route(self):
        self.note()
        path = urllib.parse.urlsplit(self.path).path
        if path.startswith("/test/"):
            return self.test_control(path)
        if path == "/index.php/login/v2" and self.command == "POST":
            return self.login_start()
        if path.startswith("/login/v2/flow/") and self.command == "GET":
            return self.login_approve(path)
        if path == "/login/v2/poll" and self.command == "POST":
            return self.login_poll()
        if path.startswith("/ocs/"):
            if self.headers.get("OCS-APIRequest") != "true":
                return self.send(400, "OCS-APIRequest header missing")
            if not self.authed():
                return self.send(401)
            if path == "/ocs/v2.php/cloud/user" and self.command == "GET":
                return self.send(200, json.dumps({"ocs": {"meta": {"status": "ok"},
                                                          "data": {"id": USER_ID, "display-name": "Juan"}}}),
                                 "application/json")
            if path == "/ocs/v2.php/core/apppassword" and self.command == "DELETE":
                pw = base64.b64decode(self.headers["Authorization"][6:]).decode().partition(":")[2]
                with lock:
                    state["passwords"].discard(pw)
                return self.send(200, json.dumps({"ocs": {"data": []}}), "application/json")
            return self.send(404)
        files_prefix = "/remote.php/dav/files/%s/" % USER_ID
        uploads_prefix = "/remote.php/dav/uploads/%s/" % USER_ID
        if path.startswith("/remote.php/dav/"):
            if not self.authed():
                self.body()
                return self.send(401)
            if path.startswith(files_prefix) or path == files_prefix[:-1]:
                return self.files(dav_path(path, files_prefix))
            if path.startswith(uploads_prefix):
                return self.uploads(dav_path(path, uploads_prefix))
            self.body()
            return self.send(403, "wrong user in path")
        self.body()
        return self.send(404)

    do_GET = do_POST = do_PUT = do_DELETE = do_MKCOL = do_PROPFIND = do_MOVE = route

    # ---- test controls -----------------------------------------------------------------------------------------
    def test_control(self, path):
        self.body()
        q = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query)
        with lock:
            if path == "/test/state":
                files = {k: {"size": len(v), "sha256": hashlib.sha256(v).hexdigest(), "etag": state["etags"].get(k)}
                         for k, v in state["files"].items()}
                out = {"files": files, "dirs": sorted(state["dirs"]), "uploads": list(state["uploads"].keys()),
                       "requests": state["requests"], "chunk_puts": state["chunk_puts"],
                       "passwords": len(state["passwords"]), "mtimes": state["mtimes"]}
                return self.send(200, json.dumps(out), "application/json")
            if path == "/test/fail-chunk":
                state["fail_chunk_in"] = int(q["n"][0])
                return self.send(200)
            if path == "/test/corrupt":
                p = q["path"][0]
                data = bytearray(state["files"][p])
                data[len(data) // 2] ^= 0xFF
                state["files"][p] = bytes(data)
                state["etags"][p] = secrets.token_hex(8)
                return self.send(200)
            if path == "/test/evil-login":
                state["evil_login"] = True
                return self.send(200)
            if path == "/test/evil-poll-server":
                state["evil_poll_server"] = True
                return self.send(200)
            if path == "/test/slow-move":
                state["slow_move_s"] = float(q["s"][0])
                return self.send(200)
            if path == "/test/stall-chunk":
                state["stall_chunk_in"] = int(q["n"][0])
                state["stall_chunk_s"] = float(q["s"][0])
                return self.send(200)
            if path == "/test/app-password":
                pw = secrets.token_urlsafe(48)
                state["passwords"].add(pw)
                return self.send(200, json.dumps({"login": LOGIN, "user": USER_ID, "password": pw}),
                                 "application/json")
        return self.send(404)

    # ---- login flow v2 -----------------------------------------------------------------------------------------
    def login_start(self):
        self.body()
        if "CTD OBS" not in self.headers.get("User-Agent", ""):
            return self.send(400, "no user agent")
        token = secrets.token_hex(32)
        flow = secrets.token_hex(8)
        with lock:
            state["flows"][token] = {"approved": False, "flow": flow}
            evil = state["evil_login"]
            state["evil_login"] = False
        poll = ("http://evil.invalid" if evil else self.origin()) + "/login/v2/poll"
        return self.send(200, json.dumps({"poll": {"token": token, "endpoint": poll},
                                          "login": self.origin() + "/login/v2/flow/" + flow}), "application/json")

    def login_approve(self, path):
        flow = path.rsplit("/", 1)[1]
        with lock:
            for f in state["flows"].values():
                if f["flow"] == flow:
                    f["approved"] = True
                    return self.send(200, "<html>CTD OBS may now upload</html>", "text/html")
        return self.send(404)

    def login_poll(self):
        form = urllib.parse.parse_qs(self.body().decode())
        token = (form.get("token") or [""])[0]
        with lock:
            f = state["flows"].get(token)
            if not f or not f["approved"]:
                return self.send(404, "[]", "application/json")
            del state["flows"][token]
            pw = secrets.token_urlsafe(48)
            state["passwords"].add(pw)
            evil = state["evil_poll_server"]
            state["evil_poll_server"] = False
        srv = "http://evil.invalid" if evil else self.origin()
        return self.send(200, json.dumps({"server": srv, "loginName": LOGIN, "appPassword": pw}),
                         "application/json")

    # ---- WebDAV ------------------------------------------------------------------------------------------------
    def multistatus(self, items):
        parts = ['<?xml version="1.0"?><d:multistatus xmlns:d="DAV:" xmlns:oc="http://owncloud.org/ns">']
        for item in items:
            href, is_dir, size = item[:3]
            etag = item[3] if len(item) > 3 else secrets.token_hex(4)
            props = "<d:resourcetype><d:collection/></d:resourcetype>" if is_dir else \
                "<d:resourcetype/><d:getcontentlength>%d</d:getcontentlength><oc:size>%d</oc:size>" % (size, size)
            parts.append("<d:response><d:href>%s</d:href><d:propstat><d:prop>%s<d:getetag>&quot;%s&quot;"
                         "</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                         % (urllib.parse.quote(href), props, etag))
        parts.append("</d:multistatus>")
        return self.send(207, "".join(parts), "application/xml; charset=utf-8")

    def files(self, p):
        cmd = self.command
        parent = p.rsplit("/", 1)[0] if "/" in p else ""
        base = "/remote.php/dav/files/%s/" % USER_ID
        with lock:
            if cmd == "MKCOL":
                self.body()
                if p in state["dirs"] or p in state["files"]:
                    return self.send(405)
                if parent not in state["dirs"]:
                    return self.send(409)
                state["dirs"].add(p)
                return self.send(201)
            if cmd == "PROPFIND":
                self.body()
                if p in state["files"]:
                    return self.multistatus([(base + p, False, len(state["files"][p]), state["etags"][p])])
                if p in state["dirs"]:
                    items = [(base + p + "/", True, 0)]
                    if self.headers.get("Depth") == "1":
                        pre = p + "/" if p else ""
                        items += [(base + k, False, len(v)) for k, v in state["files"].items()
                                  if k.startswith(pre) and "/" not in k[len(pre):]]
                    return self.multistatus(items)
                return self.send(404)
            if cmd == "GET":
                if p not in state["files"]:
                    return self.send(404)
                data = state["files"][p]
            elif cmd == "PUT":
                pass
            elif cmd == "DELETE":
                if p not in state["files"]:
                    return self.send(404)
                want = self.headers.get("If-Match")
                if want is not None and want.strip('"') != state["etags"][p]:
                    return self.send(412)
                state["files"].pop(p, None)
                state["etags"].pop(p, None)
                return self.send(204)
            else:
                self.body()
                return self.send(405)
        if cmd == "GET":
            return self.send(200, data)
        data = self.body()
        total = self.headers.get("OC-Total-Length")
        with lock:
            if parent not in state["dirs"]:
                return self.send(409)
            if total is not None and int(total) != len(data):
                return self.send(400, "OC-Total-Length")
            existed = p in state["files"]
            if existed and self.headers.get("If-None-Match") == "*":
                return self.send(412)
            state["files"][p] = data
            state["mtimes"][p] = self.headers.get("X-OC-Mtime")
            etag = state["etags"][p] = secrets.token_hex(8)
        return self.send(204 if existed else 201, headers={"ETag": '"%s"' % etag, "OC-ETag": '"%s"' % etag})

    def store_chunk(self, upload_id, name, dest, data):
        with lock:
            up = state["uploads"].get(upload_id)
            if not up:
                return self.send(404)
            return self.store_chunk_locked(up, upload_id, name, dest, data)

    def store_chunk_locked(self, up, upload_id, name, dest, data):
        if dest != up["dest"]:
            return self.send(400, "Destination differs")
        if not re.fullmatch(r"\d{1,5}", name) or not 1 <= int(name) <= 10000:
            return self.send(400, "bad chunk name")
        up["chunks"][name] = data
        key = upload_id + "/" + name
        state["chunk_puts"][key] = state["chunk_puts"].get(key, 0) + 1
        return self.send(201)

    def uploads(self, p):
        cmd = self.command
        upload_id, _, name = p.partition("/")
        dest = self.headers.get("Destination")
        if cmd == "PUT" and name:
            with lock:
                fail = False
                if state["fail_chunk_in"] > 0:
                    state["fail_chunk_in"] -= 1
                    fail = state["fail_chunk_in"] == 0
            if fail:
                n = int(self.headers.get("Content-Length") or 0)
                self.rfile.read(n // 2)
                self.close_connection = True
                self.connection.shutdown(2)  # the network went away halfway through the chunk
                return
            with lock:
                stall = 0
                if state["stall_chunk_in"] > 0:
                    state["stall_chunk_in"] -= 1
                    if state["stall_chunk_in"] == 0:
                        stall = state["stall_chunk_s"]
            if stall:
                time.sleep(stall)  # a very slow link: the client is in the middle of sending this chunk
                n = int(self.headers.get("Content-Length") or 0)
                try:
                    data = self.rfile.read(n)
                except OSError:
                    data = b""
                if len(data) != n:
                    self.close_connection = True  # the client hung up: like Nextcloud, keep no partial chunk
                    return
                return self.store_chunk(upload_id, name, dest, data)
        data = self.body()
        with lock:
            up = state["uploads"].get(upload_id)
            if cmd == "MKCOL" and not name:
                if not dest:
                    return self.send(400, "Destination header missing")
                if up:
                    return self.send(405)
                state["uploads"][upload_id] = {"dest": dest, "chunks": {}}
                return self.send(201)
            if not up:
                return self.send(404)
            if cmd == "PROPFIND" and not name:
                base = "/remote.php/dav/uploads/%s/%s/" % (USER_ID, upload_id)
                items = [(base, True, 0)]
                if self.headers.get("Depth") == "1":
                    items += [(base + k, False, len(v)) for k, v in sorted(up["chunks"].items())]
                return self.multistatus(items)
            if cmd == "PUT" and name:
                return self.store_chunk_locked(up, upload_id, name, dest, data)
            if cmd == "MOVE" and name == ".file":
                if dest != up["dest"]:
                    return self.send(400, "Destination differs")
                names = sorted(up["chunks"], key=int)
                for n in names[:-1]:
                    if len(up["chunks"][n]) < CHUNK_MIN:
                        return self.send(400, "chunk %s is smaller than 5 MB" % n)
                assembled = b"".join(up["chunks"][n] for n in names)
                if int(self.headers.get("OC-Total-Length") or -1) != len(assembled):
                    return self.send(400, "OC-Total-Length")
                files_prefix = "/remote.php/dav/files/%s/" % USER_ID
                target = dav_path(urllib.parse.urlsplit(dest).path, files_prefix)
                parent = target.rsplit("/", 1)[0] if "/" in target else ""
                if parent not in state["dirs"]:
                    return self.send(409)
                existed = target in state["files"]
                if existed and self.headers.get("Overwrite") == "F":
                    return self.send(412)
                state["files"][target] = assembled
                state["mtimes"][target] = self.headers.get("X-OC-Mtime")
                etag = state["etags"][target] = secrets.token_hex(8)
                del state["uploads"][upload_id]
                slow = state["slow_move_s"]
                state["slow_move_s"] = 0
                moved = (204 if existed else 201, etag)
            elif cmd == "DELETE" and not name:
                del state["uploads"][upload_id]
                return self.send(204)
            else:
                return self.send(405)
        if slow:
            time.sleep(slow)  # a big file: the server assembles it for a while before it answers
        try:
            return self.send(moved[0], headers={"ETag": '"%s"' % moved[1], "OC-ETag": '"%s"' % moved[1]})
        except OSError:
            return  # the client hung up meanwhile; the file is assembled all the same


def main():
    port = int(sys.argv[1])
    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    server.daemon_threads = True
    print("nc_stub listening on", port, flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
