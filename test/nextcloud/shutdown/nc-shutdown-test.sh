#!/usr/bin/env bash
# Quitting while recording and uploading (CI job "Nextcloud uploads, quitting"): builds ctd-nextcloud-shutdown-test
# (the real uploader in a real libobs), starts nc_stub.py (a stand-in for a Nextcloud server) and runs it twice: quit in
# the middle of an upload while a recording runs (nextcloud_shutdown must return within 3 s and keep the file queued),
# then start again (the upload resumes, sending only the chunk that was cut off). Linux only. Needs cmake, a C compiler,
# libobs and libcurl (dev), xvfb-run and python3. Run from anywhere.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
work="$(mktemp -d)"
stub_pid=""
trap 'if [ -n "$stub_pid" ]; then kill "$stub_pid" 2>/dev/null || true; fi; rm -rf "$work"' EXIT

cmake -S "$here/.." -B "$work/build" -DCMAKE_BUILD_TYPE=Debug >/dev/null
cmake --build "$work/build" --target ctd-nextcloud-shutdown-test >"$work/build.log" 2>&1 ||
  { cat "$work/build.log"; exit 1; }

# two chunks of 32 MB (the last one short)
mkdir -p "$work/settings"
head -c $((32 * 1024 * 1024 + 3 * 1024 * 1024)) /dev/urandom >"$work/take.mkv"

port=$((20000 + RANDOM % 20000))
python3 -I "$here/../e2e/nc_stub.py" "$port" >"$work/stub.log" 2>&1 &
stub_pid=$!
for _ in $(seq 1 50); do
  if curl -fsS "http://127.0.0.1:$port/test/state" >/dev/null 2>&1; then break; fi
  sleep 0.1
done
stub="http://127.0.0.1:$port"

account="$(curl -fsS -X POST "$stub/test/app-password")"
field() { python3 -I -c 'import json,sys; print(json.loads(sys.argv[1])[sys.argv[2]])' "$account" "$1"; }
export NC_TEST_SERVER="$stub" NC_TEST_LOGIN="$(field login)" NC_TEST_USER="$(field user)"
NC_TEST_PASSWORD="$(field password)"
export NC_TEST_PASSWORD

# the second chunk crawls: the person quits during it
curl -fsS -X POST "$stub/test/stall-chunk?n=2&s=30" >/dev/null
run() { xvfb-run -a "$work/build/ctd-nextcloud-shutdown-test" "$@" 2>"$work/obs-$1.log" | tee "$work/out-$1.log"; }
run quit "$work/settings" "$work/take.mkv" || { tail -n 40 "$work/obs-quit.log"; exit 1; }
curl -fsS -X POST "$stub/test/stall-chunk?n=0&s=0" >/dev/null

run resume "$work/settings" "$work/take.mkv" || { tail -n 40 "$work/obs-resume.log"; exit 1; }

# on Nextcloud: the same bytes, and the first chunk was sent once (the restart sent only what was missing)
curl -fsS "$stub/test/state" >"$work/state.json"
python3 -I - "$work/state.json" "$work/take.mkv" <<'PY'
import hashlib, json, sys
state = json.load(open(sys.argv[1]))
local = hashlib.sha256(open(sys.argv[2], "rb").read()).hexdigest()
files = [f for f in state["files"].values() if f["sha256"] == local]
assert len(files) == 1, "the file isn't on Nextcloud: %s" % list(state["files"])
puts = state["chunk_puts"]
first = [k for k in puts if k.endswith("/00001")]
assert first and all(puts[k] == 1 for k in first), "the first chunk was sent again: %s" % puts
print("ok: on Nextcloud with the same SHA-256; the first chunk was sent once (%s)" % puts)
PY
echo "Nextcloud quitting test: PASS"
