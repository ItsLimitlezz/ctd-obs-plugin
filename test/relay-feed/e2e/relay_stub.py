#!/usr/bin/env python3
"""A stand-in for CTD Relay's live feed routes (docs/API.md §10, §18 in ctd-relay), for hls-e2e.sh.

Serves the HLS that ffmpeg writes into DIR the way Relay does: live.m3u8 opens a "viewer" and answers a multivariant
playlist whose URIs are relative (live/<file>?v=<viewer>); every request needs "Authorization: Bearer <TOKEN>", and
?access_token= is refused. Refusals are problem+json with Relay's codes. It counts requests that came without the
header (there must be none) and writes them to STATS on exit.

  relay_stub.py PORT DIR TOKEN STATS
Feeds: /api/v1/profiles/default/guest-feeds/q7m2x9k4tb (plays), .../guest-feeds/c4n8w1p6zd (offline),
/api/v1/profiles/default/feeds/landscape (HEVC: feed_codec), /api/v1/profiles/default/feeds/vertical (full).

Supervised mode (supervised-e2e.sh, docs/supervised.md): with STUB_ACCEPT_FILE set, it also answers the API calls
CTD OBS makes over Relay Pro's internal link: GET /api/v1/ (whoami), /profiles (show-a, show-b), /status,
/profiles/{id}/guest-feeds (q7m2x9k4tb with rtspReadUrl = STUB_RTSP_READ, c4n8w1p6zd without) and
/profiles/{id}/ingest (srtUrl = STUB_SRT_PUBLISH_<FEED>, null when empty: an input not fed by CTD OBS). Only the token in STUB_ACCEPT_FILE (read at every request,
as Relay Pro would hold a re-issued one) is accepted; any other gets 401, counted in "unauthorized".
"""
import json
import os
import re
import signal
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

PORT, DIR, TOKEN, STATS = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4]
stats = {"requests": 0, "no_auth": 0, "wrong_token": 0, "segments": 0, "viewers": 0, "query_token": 0,
         "unauthorized": 0, "api_ok": 0, "ingest": 0}
ACCEPT_FILE = os.environ.get("STUB_ACCEPT_FILE")
RTSP_READ = os.environ.get("STUB_RTSP_READ", "")
SRT_PUBLISH = {"landscape": os.environ.get("STUB_SRT_PUBLISH_LANDSCAPE", ""),
               "vertical": os.environ.get("STUB_SRT_PUBLISH_VERTICAL", "")}
API = re.compile(r"/api/v1/(|profiles|status|profiles/([A-Za-z0-9_-]+)/(guest-feeds|ingest))")
lock = threading.Lock()
PLAYING = "/api/v1/profiles/default/guest-feeds/q7m2x9k4tb/"


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def problem(self, status, code, detail, retry_after=None):
        body = json.dumps({"type": "about:blank", "title": code, "status": status, "detail": detail,
                           "code": code}).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/problem+json")
        self.send_header("Content-Length", str(len(body)))
        if retry_after:
            self.send_header("Retry-After", str(retry_after))
        self.end_headers()
        self.wfile.write(body)

    def accepted(self):
        try:
            with open(ACCEPT_FILE) as f:
                return f.read().strip()
        except OSError:
            return None

    def api(self, url):
        """The internal link's API routes (supervised mode); False when the path isn't one of them."""
        m = API.fullmatch(url.path)
        if not ACCEPT_FILE or not m:
            return False
        want = self.accepted()
        if not want or self.headers.get("Authorization") != "Bearer " + want:
            with lock:
                stats["unauthorized"] += 1
            self.problem(401, "unauthenticated", "Unknown token")
            return True
        with lock:
            stats["api_ok"] += 1
        route = m.group(1)
        if route == "":
            body = {"token": {"name": "CTD OBS (built in)", "scopes": ["status:read", "chat:read", "ingest:read",
                    "apps:read", "apps:write", "obs:write", "feeds:watch"]}, "apiRevision": "1.22"}
        elif route == "profiles":
            body = {"items": [{"id": "show-a", "name": "Show A"}, {"id": "show-b", "name": "Show B"}]}
        elif route == "status":
            body = {"feeds": [{"feed": "landscape", "online": False}, {"feed": "vertical", "online": False}]}
        elif m.group(3) == "guest-feeds":
            cam1 = {"slot": "q7m2x9k4tb", "name": "Remote cam 1", "online": True}
            if RTSP_READ:
                cam1["rtspReadUrl"] = RTSP_READ
            body = {"maxSlots": 4, "maxViewers": 2,
                    "guestFeeds": [cam1, {"slot": "c4n8w1p6zd", "name": "Remote cam 2", "online": False}]}
        else:
            with lock:
                stats["ingest"] += 1
            body = {"serverUrl": "rtmp://127.0.0.1:1935/live",
                    "feeds": [{"feed": f, "streamKey": "%s?key=StubKey" % f, "srtUrl": SRT_PUBLISH[f] or None}
                              for f in ("landscape", "vertical")]}
        self.send(json.dumps(body).encode(), "application/json")
        return True

    def do_PUT(self):
        self.problem(404, "not_found", "Not in this stub")

    def do_POST(self):
        self.problem(404, "not_found", "Not in this stub")

    def do_GET(self):
        url = urlparse(self.path)
        query = parse_qs(url.query)
        with lock:
            stats["requests"] += 1
            if "access_token" in query:
                stats["query_token"] += 1
        if "access_token" in query:
            return self.problem(400, "invalid", "?access_token= is refused here")
        if self.api(url):
            return
        if self.headers.get("Authorization") != "Bearer " + TOKEN:
            wrong = self.headers.get("Authorization", "").startswith("Bearer ")
            with lock:
                stats["wrong_token" if wrong else "no_auth"] += 1
            if wrong:  # this stub's stand-in for a token without feeds:watch
                return self.problem(403, "missing_scope", "This token needs the feeds:watch scope.")
            return self.problem(401, "unauthenticated", "No token")
        path = url.path
        if path.endswith("/guest-feeds/c4n8w1p6zd/live.m3u8"):
            return self.problem(404, "feed_offline", "The guest isn't sending")
        if path.endswith("/feeds/landscape/live.m3u8"):
            return self.problem(409, "feed_codec", "Feed \"landscape\" is HEVC. Send H.264.")
        if path.endswith("/feeds/vertical/live.m3u8"):
            return self.problem(429, "viewer_cap", "This feed has 4 players", retry_after=7)
        if not path.startswith(PLAYING):
            return self.problem(404, "unknown_guest_feed", "No such slot")
        rest = path[len(PLAYING):]
        if rest == "live.m3u8":
            with lock:
                stats["viewers"] += 1
                viewer = "v%d" % stats["viewers"]
            body = ("#EXTM3U\n#EXT-X-VERSION:7\n"
                    "#EXT-X-STREAM-INF:BANDWIDTH=3000000,CODECS=\"avc1.64001f,mp4a.40.2\"\n"
                    "live/stream.m3u8?v=%s\n" % viewer).encode()
            return self.send(body, "application/vnd.apple.mpegurl")
        m = re.fullmatch(r"live/([A-Za-z0-9_-]{1,128}\.(m3u8|mp4|m4s))", rest)
        if not m or not query.get("v"):
            return self.problem(404, "not_found", "No such file")
        file = os.path.join(DIR, m.group(1))
        try:
            with open(file, "rb") as f:
                data = f.read()
        except OSError:
            return self.problem(404, "not_found", "No such part")
        if m.group(2) == "m3u8":
            # media playlist URIs relative, carrying the viewer like Relay's
            v = query["v"][0]
            lines = []
            for line in data.decode().splitlines():
                if line and not line.startswith("#"):
                    line = "%s?v=%s" % (line, v)
                line = re.sub(r'URI="([^"?]+)"', lambda mm: 'URI="%s?v=%s"' % (mm.group(1), v), line)
                lines.append(line)
            return self.send(("\n".join(lines) + "\n").encode(), "application/vnd.apple.mpegurl")
        with lock:
            stats["segments"] += 1
        return self.send(data, "video/mp4")

    def send(self, body, ctype):
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def finish(*_):
    with open(STATS, "w") as f:
        json.dump(stats, f)
    os._exit(0)


signal.signal(signal.SIGTERM, finish)
signal.signal(signal.SIGINT, finish)
ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
