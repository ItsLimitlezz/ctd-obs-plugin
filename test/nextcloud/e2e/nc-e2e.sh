#!/usr/bin/env bash
# Nextcloud uploads, end to end (CI job "Nextcloud uploads, end to end"): builds ctd-nextcloud-e2e, starts
# nc_stub.py (a stand-in for a Nextcloud server) and runs the client against it. Needs cmake, a C compiler, libcurl
# (dev) and python3. Run from anywhere.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
work="$(mktemp -d)"
stub_pid=""
trap 'if [ -n "$stub_pid" ]; then kill "$stub_pid" 2>/dev/null || true; fi; rm -rf "$work"' EXIT

cmake -S "$here/.." -B "$work/build" -DCMAKE_BUILD_TYPE=Debug >/dev/null
cmake --build "$work/build" --target ctd-nextcloud-e2e >"$work/build.log" 2>&1 || { cat "$work/build.log"; exit 1; }

# a small file (one PUT) and a big one (3 chunks of 32 MB; the last one short)
head -c 1048576 /dev/urandom >"$work/small take.mkv"
head -c $((32 * 1024 * 1024 * 2 + 1234567)) /dev/urandom >"$work/big take.mp4"

port=$((20000 + RANDOM % 20000))
python3 -I "$here/nc_stub.py" "$port" >"$work/stub.log" 2>&1 &
stub_pid=$!
for _ in $(seq 1 50); do
  if curl -fsS "http://127.0.0.1:$port/test/state" >/dev/null 2>&1; then break; fi
  sleep 0.1
done

"$work/build/ctd-nextcloud-e2e" "http://127.0.0.1:$port" "$work/small take.mkv" "$work/big take.mp4"
