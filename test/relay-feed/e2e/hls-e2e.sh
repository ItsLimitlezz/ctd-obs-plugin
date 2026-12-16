#!/usr/bin/env bash
# End-to-end check of the CTD Relay Feed source's player, on Linux, without OBS or CTD Relay:
#   ffmpeg → live fMP4 HLS (1 s segments, like Relay's) → relay_stub.py (Relay's routes, auth and refusals) →
#   the engine's open_url mode (hls-play) and the source's probe (probe: http_probe_get + rf_classify).
# Needs: gcc, pkg-config, ffmpeg, python3, libavformat/libavcodec/libswresample, libcurl and libobs dev packages
# (Ubuntu: ffmpeg libavformat-dev libavcodec-dev libswresample-dev libcurl4-openssl-dev libobs-dev).
#   test/relay-feed/e2e/hls-e2e.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
WORK="$(mktemp -d)"
PORT="${PORT:-18980}"
TOKEN="ctd_pat_e2eTESTtokenONLYforTHISscript0000000000"
trap 'kill ${FF:-} ${STUB:-} 2>/dev/null || true; wait 2>/dev/null || true; rm -rf "$WORK"' EXIT

FF_LIBS="$(pkg-config --cflags --libs libavformat libavcodec libavutil libswresample)"
E="$ROOT/src/engine"
gcc -std=gnu11 -O1 -Wall -Wextra -I"$E" -I"$ROOT/src/obs" -o "$WORK/hls-play" "$HERE/hls-play.c" "$E/engine.c" \
	"$E/audio-norm.c" "$E/hw-decode.c" "$E/delay-queue.c" "$E/ltc.c" "$E/sync-group.c" "$E/tc-text.c" \
	"$ROOT/src/obs/relay-feed-core.c" $FF_LIBS -lpthread -lm
gcc -std=gnu11 -O1 -Wall -Wextra -I"$ROOT/src" $(pkg-config --cflags libobs) -o "$WORK/probe" "$HERE/probe.c" \
	"$ROOT/src/http-client.c" "$ROOT/src/obs/relay-feed-core.c" $(pkg-config --libs libobs libcurl) $FF_LIBS

mkdir -p "$WORK/hls"
ffmpeg -loglevel error -re -f lavfi -i "testsrc2=size=1280x720:rate=30" -f lavfi -i "sine=frequency=440:sample_rate=48000" \
	-c:v libx264 -preset veryfast -tune zerolatency -g 30 -keyint_min 30 -pix_fmt yuv420p -c:a aac -b:a 128k \
	-f hls -hls_time 1 -hls_list_size 6 -hls_flags delete_segments+independent_segments+omit_endlist \
	-hls_segment_type fmp4 -hls_fmp4_init_filename init.mp4 -hls_segment_filename "$WORK/hls/part%d.m4s" \
	"$WORK/hls/stream.m3u8" &
FF=$!
python3 "$HERE/relay_stub.py" "$PORT" "$WORK/hls" "$TOKEN" "$WORK/stats.json" &
STUB=$!
for _ in $(seq 50); do [ -f "$WORK/hls/stream.m3u8" ] && break; sleep 0.2; done
sleep 3 # a few segments

BASE="http://127.0.0.1:$PORT/api/v1/profiles/default"
fail=0
check() { # name, expected substring, actual
	if [[ "$3" == *"$2"* ]]; then echo "ok   $1: $3"; else echo "FAIL $1: expected '$2' in: $3"; fail=1; fi
}

check "probe plays" "http=200 code= retry_after=0 state=connecting" "$("$WORK/probe" "$BASE/guest-feeds/q7m2x9k4tb/live.m3u8" "$TOKEN")"
check "probe offline" "http=404 code=feed_offline retry_after=0 state=offline" "$("$WORK/probe" "$BASE/guest-feeds/c4n8w1p6zd/live.m3u8" "$TOKEN")"
check "probe unknown" "state=unknown-feed" "$("$WORK/probe" "$BASE/guest-feeds/zzzzzzzzzz/live.m3u8" "$TOKEN")"
check "probe codec" 'http=409 code=feed_codec retry_after=0 state=codec detail=Feed "landscape" is HEVC. Send H.264.' "$("$WORK/probe" "$BASE/feeds/landscape/live.m3u8" "$TOKEN")"
check "probe full" "http=429 code=viewer_cap retry_after=7 state=viewer-cap" "$("$WORK/probe" "$BASE/feeds/vertical/live.m3u8" "$TOKEN")"
check "probe no scope" "http=403 code=missing_scope retry_after=0 state=need-video" "$("$WORK/probe" "$BASE/guest-feeds/q7m2x9k4tb/live.m3u8" "ctd_pat_other")"
check "probe unreachable" "http=0 code= retry_after=0 state=unreachable" "$("$WORK/probe" "http://127.0.0.1:9/api/v1/profiles/default/feeds/landscape/live.m3u8" "$TOKEN")"

# the player: 12 s of the extra feed, token in the header only, paced
out="$("$WORK/hls-play" "$BASE/guest-feeds/q7m2x9k4tb/live.m3u8" "$TOKEN" 12)" || true
echo "     player: $out"
kill -TERM "$STUB"; wait "$STUB" 2>/dev/null || true; STUB=
stats="$(cat "$WORK/stats.json")"
echo "     relay stub: $stats"
video=$(sed -n 's/.*video=\([0-9]*\).*/\1/p' <<<"$out")
audio=$(sed -n 's/.*audio=\([0-9]*\).*/\1/p' <<<"$out")
early=$(sed -n 's/.*early_max_ms=\([0-9-]*\).*/\1/p' <<<"$out")
check "player size" "size=1280x720" "$out"
[ "${video:-0}" -ge 150 ] && echo "ok   player pictures: $video (30 fps, about 8 s after the start)" || { echo "FAIL player pictures: ${video:-0}"; fail=1; }
[ "${audio:-0}" -ge 240000 ] && echo "ok   player sound: $audio samples" || { echo "FAIL player sound: ${audio:-0}"; fail=1; }
# paced: OBS's async queue holds 30 frames; handed out at most ~150 ms (DELAY_LEAD_NS) plus a frame ahead of time
[ "${early:-9999}" -le 250 ] && echo "ok   player paced: at most $early ms ahead" || { echo "FAIL player paced: $early ms ahead"; fail=1; }
# every playlist and segment request carried the header; none put the token in the URL
check "token on every request" '"no_auth": 0' "$stats"
check "never in the URL" '"query_token": 0' "$stats"
exit $fail
