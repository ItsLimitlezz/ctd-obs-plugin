#!/usr/bin/env bash
# End-to-end check of supervised mode's CTD Relay link (Relay Pro Max, docs/supervised.md), on Linux, without OBS or
# Relay Pro:
#   - the real CTD Relay client (src/multistream.c) started with Relay Pro's environment: CTD_OBS_SUPERVISED=1, the
#     loopback API URL, a 0600 token file and CTD_OBS_RELAY_PROFILE;
#   - relay_stub.py as Relay Pro's internal link: it refuses the token first in the file (401), the script then
#     writes the one Relay "re-issued" into the file, and the client must read it again and connect;
#   - the profile comes from the environment, nothing can pair or disconnect, nothing secret is saved;
#   - the extra feed's rtspReadUrl (rtsp://ctdobs:<password>@127.0.0.1:<port>/<path>, as Relay Pro's media lane
#     gives it): checked, then played over RTSP/TCP from MediaMTX with that path's read password; a wrong password is
#     refused; the password never reaches a log;
#   - Send stream's targets from the profile's ingest: loopback SRT, never RTMP; the vertical input's srtUrl is null
#     (not "fed by CTD OBS (server)"), so that output stays unset with the reason.
# Needs what hls-e2e.sh needs, plus MediaMTX: $MEDIAMTX, or mediamtx on the PATH (CI downloads v1.9.3).
#   test/relay-feed/e2e/supervised-e2e.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
WORK="$(mktemp -d)"
PORT="${PORT:-18981}"
RTSP_PORT="${RTSP_PORT:-18982}"
MEDIAMTX="${MEDIAMTX:-$(command -v mediamtx || true)}"
[ -x "$MEDIAMTX" ] || { echo "FAIL MediaMTX not found: set MEDIAMTX or put mediamtx on the PATH"; exit 1; }
OLD_TOKEN="ctd_pat_e2eOLDtokenRELAYnoLONGERknows000000000"
NEW_TOKEN="ctd_pat_e2eNEWtokenRELAYproISSUED00000000000000"
HLS_TOKEN="ctd_pat_e2eHLSonly0000000000000000000000000000"
READ_PASS="e2eRTSPreadPASS"
PUB_PASS="e2ePUBLISHpass"
PASSPHRASE="e2e-srt-passphrase-1"
FEED_PATH="live/show-b/guest/q7m2x9k4tb"
trap 'kill ${FF:-} ${STUB:-} ${MTX:-} 2>/dev/null || true; wait 2>/dev/null || true; [ -n "${KEEP:-}" ] && cp "$WORK/client.log" "$KEEP"; rm -rf "$WORK"' EXIT

FF_LIBS="$(pkg-config --cflags --libs libavformat libavcodec libavutil libswresample)"
OBS="$(pkg-config --cflags libobs)"
E="$ROOT/src/engine"
gcc -std=gnu11 -O1 -Wall -Wextra -I"$HERE" -I"$ROOT/src" -I"$E" $OBS -o "$WORK/supervised-e2e" \
	"$HERE/supervised-e2e.c" "$HERE/ms-stubs.c" "$ROOT/src/multistream.c" "$ROOT/src/supervised-core.c" \
	"$ROOT/src/http-client.c" "$ROOT/src/show/json.c" "$ROOT/src/show/show-fs.c" "$ROOT/src/obs/relay-feed-core.c" "$ROOT/src/sync/relay-timing.c" \
	$(pkg-config --libs libobs libcurl) $FF_LIBS -lpthread -lm
gcc -std=gnu11 -O1 -Wall -Wextra -I"$E" -I"$ROOT/src/obs" -o "$WORK/hls-play" "$HERE/hls-play.c" "$E/engine.c" \
	"$E/audio-norm.c" "$E/hw-decode.c" "$E/delay-queue.c" "$E/ltc.c" "$E/sync-group.c" "$E/tc-text.c" \
	"$ROOT/src/obs/relay-feed-core.c" $FF_LIBS -lpthread -lm

mkdir -p "$WORK/hls" "$WORK/data"
chmod 700 "$WORK/data"
# Relay Pro's side: the token it accepts now, and the token file it gave CTD OBS (still the old one)
printf '%s\n' "$NEW_TOKEN" >"$WORK/accepted.token"
(umask 077 && printf '%s\n' "$OLD_TOKEN" >"$WORK/data/relay.token")
# what the stub offers: the extra feed over RTSP (its read password in the URL, as Relay Pro's media lane gives it),
# and the profile's inputs for Send stream: landscape on loopback SRT, vertical null (not fed by CTD OBS (server))
RTSP_READ="rtsp://ctdobs:$READ_PASS@127.0.0.1:$RTSP_PORT/$FEED_PATH"
export STUB_ACCEPT_FILE="$WORK/accepted.token" STUB_RTSP_READ="$RTSP_READ"
export STUB_SRT_PUBLISH_LANDSCAPE="srt://127.0.0.1:8890?streamid=publish:live/show-b/landscape:key=StubKeyL&latency=20000&passphrase=$PASSPHRASE"
export STUB_SRT_PUBLISH_VERTICAL=""
python3 "$HERE/relay_stub.py" "$PORT" "$WORK/hls" "$HLS_TOKEN" "$WORK/stats.json" &
STUB=$!
sleep 0.5

fail=0
check() { # name, expected substring, actual
	if [[ "$3" == *"$2"* ]]; then echo "ok   $1"; else echo "FAIL $1: expected '$2' in: $3"; fail=1; fi
}

# Relay Pro "re-issues" the token a moment after CTD OBS starts with the old one
(sleep 0.6 && (umask 077 && printf '%s\n' "$NEW_TOKEN" >"$WORK/data/relay.token.tmp") && mv "$WORK/data/relay.token.tmp" "$WORK/data/relay.token") &
out="$(SV_E2E_DIR="$WORK/data" CTD_OBS_SUPERVISED=1 CTD_OBS_RELAY_URL="http://127.0.0.1:$PORT/api/v1/" \
	CTD_OBS_RELAY_TOKEN_FILE="$WORK/data/relay.token" CTD_OBS_RELAY_PROFILE=show-b \
	"$WORK/supervised-e2e" show-b "$NEW_TOKEN" 20 2>"$WORK/client.err")" || true
# libobs logs to stdout without OBS: the client's log lines are the ones that aren't key=value results
grep -v '^[a-z_]*=' <<<"$out" >"$WORK/client.log" || true
cat "$WORK/client.err" >>"$WORK/client.log"
out="$(grep '^[a-z_]*=' <<<"$out" || true)"
echo "$out" | sed 's/^/     /'
check "managed by Relay Pro" "managed=yes" "$out"
check "connected after a 401 and a re-read of the token file" "link=connected after_refusal=yes" "$out"
check "profile from CTD_OBS_RELAY_PROFILE, locked" "profile=show-b locked=yes snapshot_managed=yes" "$out"
check "pairing, a new address, disconnect and another profile are refused" "refused=yes" "$out"
check "the re-issued token is the one in use" "token_matches=yes" "$out"
check "rtspReadUrl accepted, shown without its password" "rtsp_read=yes shown=rtsp://127.0.0.1:$RTSP_PORT/$FEED_PATH" "$out"
check "a feed without rtspReadUrl stays on HLS" "rtsp_read_absent=yes" "$out"
check "first-run plan: one camera per extra feed, Wide" "plan=Camera 1=guest/q7m2x9k4tb,Camera 2=guest/c4n8w1p6zd wide=yes" "$out"
check "Send stream: landscape to loopback SRT, vertical unset (null srtUrl)" "stream=ok landscape=srt://127.0.0.1:8890 vertical=unset" "$out"
check "the vertical output's reason" 'reasons=landscape:-|vertical:Relay gave no srtUrl: the input isn'"'"'t marked "fed by CTD OBS (server)"' "$out"

# the log and the saved settings: never a token
if grep -q -e "$OLD_TOKEN" -e "$NEW_TOKEN" -e "$READ_PASS" -e "$PASSPHRASE" -e StubKeyL "$WORK/client.log"; then
	echo "FAIL a secret reached the log"; fail=1
else
	echo "ok   no token, read credentials or passphrase in the log"
fi
check "the refusal and the re-read are logged" "reading its file again" "$(cat "$WORK/client.log")"
if [ -e "$WORK/data/multistream.json" ]; then
	echo "FAIL multistream.json was written (the desktop pairing file)"; fail=1
else
	echo "ok   multistream.json untouched"
fi
if [ -e "$WORK/data/multistream-managed.json" ] && grep -q -e "$NEW_TOKEN" -e "$OLD_TOKEN" -e 127.0.0.1 "$WORK/data/multistream-managed.json"; then
	echo "FAIL the managed settings hold the token or the address"; fail=1
else
	echo "ok   nothing secret saved"
fi

kill -TERM "$STUB"; wait "$STUB" 2>/dev/null || true; STUB=
stats="$(cat "$WORK/stats.json")"
echo "     relay stub: $stats"
check "the stub refused the old token" '"unauthorized": ' "$stats"
[[ "$stats" =~ \"unauthorized\":\ ([0-9]+) ]] && [ "${BASH_REMATCH[1]}" -ge 1 ] || { echo "FAIL no 401 was answered"; fail=1; }

# the extra feed over RTSP/TCP from MediaMTX (as Relay Pro's media lane: TCP only, read password per path, loopback)
cat >"$WORK/mediamtx.yml" <<YML
logLevel: warn
logDestinations: [stdout]
api: false
metrics: false
pprof: false
playback: false
rtmp: false
hls: false
webrtc: false
srt: false
rtsp: true
rtspAddress: 127.0.0.1:$RTSP_PORT
protocols: [tcp]
encryption: "no"
authInternalUsers:
  - user: publisher
    pass: $PUB_PASS
    ips: ['127.0.0.1']
    permissions:
      - action: publish
  - user: ctdobs
    pass: $READ_PASS
    ips: ['127.0.0.1']
    permissions:
      - action: read
        path: $FEED_PATH
paths:
  all_others:
YML
"$MEDIAMTX" "$WORK/mediamtx.yml" >"$WORK/mediamtx.log" 2>&1 &
MTX=$!
sleep 1
ffmpeg -loglevel error -re -f lavfi -i "testsrc2=size=1280x720:rate=30" -f lavfi -i "sine=frequency=440:sample_rate=48000" \
	-c:v libx264 -preset veryfast -tune zerolatency -g 30 -pix_fmt yuv420p -c:a aac -b:a 128k -t 40 -f rtsp \
	-rtsp_transport tcp "rtsp://publisher:$PUB_PASS@127.0.0.1:$RTSP_PORT/$FEED_PATH" 2>"$WORK/ffmpeg.log" &
FF=$!
sleep 2
play="$("$WORK/hls-play" "$RTSP_READ" unused 8 2>"$WORK/play.log")" || true
echo "     RTSP player: $play"
video=$(sed -n 's/.*video=\([0-9]*\).*/\1/p' <<<"$play")
audio=$(sed -n 's/.*audio=\([0-9]*\).*/\1/p' <<<"$play")
check "RTSP player size" "size=1280x720" "$play"
[ "${video:-0}" -ge 100 ] && echo "ok   RTSP pictures: $video" || { echo "FAIL RTSP pictures: ${video:-0}"; fail=1; }
[ "${audio:-0}" -ge 150000 ] && echo "ok   RTSP sound: $audio samples" || { echo "FAIL RTSP sound: ${audio:-0}"; fail=1; }
# a wrong password plays nothing (MediaMTX refuses it); neither password reaches the engine's log
wrong="$("$WORK/hls-play" "rtsp://ctdobs:wrongPASS@127.0.0.1:$RTSP_PORT/$FEED_PATH" unused 3 2>>"$WORK/play.log")" || true
check "a wrong read password plays nothing" "video=0 audio=0" "$wrong"
if grep -q -e "$READ_PASS" -e wrongPASS "$WORK/play.log"; then
	echo "FAIL a read password reached the engine's log"; fail=1
else
	echo "ok   the engine logged no read password (user info stripped)"
fi
check "the engine logged the address without its user info" "rtsp://127.0.0.1:$RTSP_PORT/$FEED_PATH" "$(cat "$WORK/play.log")"
kill "$FF" "$MTX" 2>/dev/null || true; wait "$FF" "$MTX" 2>/dev/null || true; FF= MTX=
exit $fail
