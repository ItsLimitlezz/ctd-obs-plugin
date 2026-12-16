#!/usr/bin/env bash
# End-to-end check of supervised mode's CTD Relay link (Relay Pro Max, docs/supervised.md), on Linux, without OBS or
# Relay Pro:
#   - the real CTD Relay client (src/multistream.c) started with Relay Pro's environment: CTD_OBS_SUPERVISED=1, the
#     loopback API URL, a 0600 token file and CTD_OBS_RELAY_PROFILE;
#   - relay_stub.py as Relay Pro Max's internal link, answering as it answers the built-in token (relay-pro, branch
#     max, docs/relay-pro/MAX-INTEGRATION.md, "For Lucia: the built-in connection as built"): it refuses the token
#     first in the file (401), the script then writes the one Relay "re-issued" into the file (temp file and rename),
#     and the client must read it again and connect; it registers ctd-obs-server (any other id: 409 app_owned);
#     events come over SSE (every WebSocket upgrade: 404, and none may be tried), with a guest.feeds.changed that
#     carries no address, after which the client asks again and keeps the feed's rtspReadUrl;
#   - the profile comes from the environment, nothing can pair or disconnect, nothing secret is saved (no settings
#     file at all: the URL's port changes between Relay starts);
#   - /status lists the profile's own landscape and vertical without rtspReadUrl: never read;
#   - the extra feed's rtspReadUrl (rtsp://ctdobs:<password>@127.0.0.1:<port>/<path>, as Relay Pro's media lane
#     gives it): checked, then played over RTSP/TCP from MediaMTX with that path's read password; a wrong password is
#     refused; the password never reaches a log;
#   - Send stream's targets from the profile's ingest: loopback SRT, never RTMP (serverUrl, streamKey and fullUrl are
#     empty strings, srtla null); the vertical input's srtUrl is null with srtUrlReason, which is the reason shown;
#   - a second start, with Relay on another port: the client uses the new URL, nothing of the old one is kept;
#   - the outputs feed Relay by themselves (supervised-outputs.c: the plugin's decisions, FFmpeg as OBS's two
#     outputs, a real MediaMTX over loopback SRT with the key and passphrase): both publish within seconds of the
#     start, come back after MediaMTX drops them (ingest asked again first), stay stopped after a person's stop, also
#     across a new process (the state file), and start again when a person starts them.
# Needs what hls-e2e.sh needs, plus MediaMTX: $MEDIAMTX, or mediamtx on the PATH (CI downloads v1.9.3).
#   test/relay-feed/e2e/supervised-e2e.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
WORK="$(mktemp -d)"
PORT="${PORT:-18981}"
PORT2="${PORT2:-18983}"
PORT3="${PORT3:-18984}"
SRT_PORT="${SRT_PORT:-18985}"
MTX_API_PORT="${MTX_API_PORT:-18986}"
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
trap 'kill ${FF:-} ${STUB:-} ${STUB2:-} ${STUB3:-} ${MTX:-} ${MTX2:-} 2>/dev/null || true; wait 2>/dev/null || true; [ -n "${KEEP:-}" ] && cp "$WORK/client.log" "$KEEP"; rm -rf "$WORK"' EXIT

FF_LIBS="$(pkg-config --cflags --libs libavformat libavcodec libavutil libswresample)"
OBS="$(pkg-config --cflags libobs)"
E="$ROOT/src/engine"
gcc -std=gnu11 -O1 -Wall -Wextra -I"$HERE" -I"$ROOT/src" -I"$E" $OBS -o "$WORK/supervised-e2e" \
	"$HERE/supervised-e2e.c" "$HERE/ms-stubs.c" "$ROOT/src/multistream.c" "$ROOT/src/supervised-core.c" \
	"$ROOT/src/http-client.c" "$ROOT/src/show/json.c" "$ROOT/src/show/show-fs.c" "$ROOT/src/obs/relay-feed-core.c" "$ROOT/src/sync/relay-timing.c" \
	$(pkg-config --libs libobs libcurl) $FF_LIBS -lpthread -lm
gcc -std=gnu11 -O1 -Wall -Wextra -I"$ROOT/src" $OBS -o "$WORK/supervised-outputs" "$HERE/supervised-outputs.c" \
	"$ROOT/src/supervised-core.c" "$ROOT/src/http-client.c" $(pkg-config --libs libobs libcurl) $FF_LIBS -lpthread -lm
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
check "a feed without rtspReadUrl (absent, not null) stays on HLS" "rtsp_read_absent=yes" "$out"
check "the profile's own inputs are listed without rtspReadUrl" "own_rtsp_absent=yes own_listed=2" "$out"
check "guest.feeds.changed over SSE asks again; the feed keeps its rtspReadUrl" "reask=yes rtsp_after_event=yes" "$out"
check "the URL as Relay gave it at this start" "server=http://127.0.0.1:$PORT/api/v1" "$out"
check "first-run plan: one camera per extra feed, Wide" "plan=Camera 1=guest/q7m2x9k4tb,Camera 2=guest/c4n8w1p6zd wide=yes" "$out"
check "Send stream: landscape to loopback SRT, vertical unset (null srtUrl)" "stream=ok landscape=srt://127.0.0.1:8890 vertical=unset" "$out"
check "the vertical output's reason is Relay's srtUrlReason" 'reasons=landscape:-|vertical:This input is not marked as fed by CTD OBS (server).' "$out"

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
if [ -e "$WORK/data/multistream-managed.json" ]; then
	echo "FAIL a managed settings file was written (the URL, token and app id are Relay Pro's)"; fail=1
else
	echo "ok   nothing saved: no token, no address, no app id"
fi

kill -TERM "$STUB"; wait "$STUB" 2>/dev/null || true; STUB=
stats="$(cat "$WORK/stats.json")"
echo "     relay stub: $stats"
check "the stub refused the old token" '"unauthorized": ' "$stats"
[[ "$stats" =~ \"unauthorized\":\ ([0-9]+) ]] && [ "${BASH_REMATCH[1]}" -ge 1 ] || { echo "FAIL no 401 was answered"; fail=1; }
stat() { [[ "$stats" =~ \"$1\":\ ([0-9]+) ]] && echo "${BASH_REMATCH[1]}" || echo 0; }
[ "$(stat upgrades)" -eq 0 ] && echo "ok   no WebSocket upgrade tried on the internal link" || { echo "FAIL $(stat upgrades) WebSocket upgrade(s)"; fail=1; }
[ "$(stat obs_websocket)" -eq 0 ] && echo "ok   OBS's WebSocket settings never sent (Relay dials it itself)" || { echo "FAIL $(stat obs_websocket) obs-websocket share(s)"; fail=1; }
[ "$(stat registered)" -ge 1 ] && [ "$(stat app_owned)" -eq 0 ] && echo "ok   registered as ctd-obs-server only" || { echo "FAIL registration: $(stat registered) ok, $(stat app_owned) refused"; fail=1; }
[ "$(stat sse_opens)" -ge 1 ] && [ "$(stat events_sent)" -ge 1 ] && echo "ok   events over SSE" || { echo "FAIL no SSE stream"; fail=1; }
[ "$(stat guest_feeds)" -ge 2 ] && echo "ok   the feed list asked again after guest.feeds.changed" || { echo "FAIL guest-feeds asked $(stat guest_feeds) time(s)"; fail=1; }

# a second start: Relay restarted on another port (a free one each time); the token file is the re-issued one
python3 "$HERE/relay_stub.py" "$PORT2" "$WORK/hls" "$HLS_TOKEN" "$WORK/stats2.json" &
STUB2=$!
sleep 0.5
out2="$(SV_E2E_DIR="$WORK/data" CTD_OBS_SUPERVISED=1 CTD_OBS_RELAY_URL="http://127.0.0.1:$PORT2/api/v1" \
	CTD_OBS_RELAY_TOKEN_FILE="$WORK/data/relay.token" CTD_OBS_RELAY_PROFILE=show-b \
	"$WORK/supervised-e2e" show-b "$NEW_TOKEN" 15 2>>"$WORK/client.err")" || true
grep -v '^[a-z_]*=' <<<"$out2" >>"$WORK/client.log" || true
out2="$(grep '^[a-z_]*=' <<<"$out2" || true)"
check "second start: connected on the new port" "server=http://127.0.0.1:$PORT2/api/v1" "$out2"
check "second start: connected" "link=connected" "$out2"
check "second start: the outputs from the new Relay" "stream=ok landscape=srt://127.0.0.1:8890 vertical=unset" "$out2"
kill -TERM "$STUB2"; wait "$STUB2" 2>/dev/null || true; STUB2=
if grep -rqs -e ":$PORT/" -e "$NEW_TOKEN" "$WORK/data" --exclude=relay.token; then
	echo "FAIL the first start's address or the token was saved in the data folder"; fail=1
else
	echo "ok   nothing of the first start's address kept"
fi
if grep -q -e "$OLD_TOKEN" -e "$NEW_TOKEN" -e StubKeyL "$WORK/client.log"; then
	echo "FAIL a secret reached the second start's log"; fail=1
fi
# Relay Pro with no connection to give: both variables present but EMPTY (not unset): managed, unconnected, no call
out3="$(SV_E2E_DIR="$WORK/data" CTD_OBS_SUPERVISED=1 CTD_OBS_RELAY_URL="" CTD_OBS_RELAY_TOKEN_FILE="" \
	CTD_OBS_RELAY_PROFILE=show-b "$WORK/supervised-e2e" show-b "$NEW_TOKEN" 1 2>/dev/null)" || true
check "empty URL and token file count as not set: managed, not connected" "managed=yes" "$out3"
check "empty URL and token file: no connection" "link=error" "$out3"

# the outputs feed Relay by themselves: a real MediaMTX takes SRT on loopback (the key in the stream id, the
# passphrase), the stand-in Relay gives both srtUrls into it
cat >"$WORK/mediamtx-srt.yml" <<YML
logLevel: warn
logDestinations: [stdout]
api: true
apiAddress: 127.0.0.1:$MTX_API_PORT
metrics: false
pprof: false
playback: false
rtmp: false
hls: false
webrtc: false
rtsp: false
srt: true
srtAddress: 127.0.0.1:$SRT_PORT
authInternalUsers:
  - user: any
    ips: ['127.0.0.1']
    permissions:
      - action: publish
      - action: api
paths:
  all_others:
    srtPublishPassphrase: $PASSPHRASE
YML
"$MEDIAMTX" "$WORK/mediamtx-srt.yml" >"$WORK/mediamtx-srt.log" 2>&1 &
MTX2=$!
STUB_SRT_PUBLISH_LANDSCAPE="srt://127.0.0.1:$SRT_PORT?streamid=publish:live/show-b/landscape:key=StubKeyL&latency=20000&passphrase=$PASSPHRASE" \
STUB_SRT_PUBLISH_VERTICAL="srt://127.0.0.1:$SRT_PORT?streamid=publish:live/show-b/vertical:key=StubKeyV&latency=20000&passphrase=$PASSPHRASE" \
	python3 "$HERE/relay_stub.py" "$PORT3" "$WORK/hls" "$HLS_TOKEN" "$WORK/stats3.json" &
STUB3=$!
sleep 1
mkdir -p "$WORK/data/ctd-obs"
STATE="$WORK/data/ctd-obs/supervised-state.json"
o1="$("$WORK/supervised-outputs" run "http://127.0.0.1:$PORT3/api/v1" "$WORK/data/relay.token" show-b "$MTX_API_PORT" "$STATE" 2>>"$WORK/client.log")" || true
echo "$o1" | sed 's/^/     /'
cp "$STATE" "$WORK/state-after-stop" 2>/dev/null || true
o2="$("$WORK/supervised-outputs" restart "http://127.0.0.1:$PORT3/api/v1" "$WORK/data/relay.token" show-b "$MTX_API_PORT" "$STATE" 2>>"$WORK/client.log")" || true
echo "$o2" | sed 's/^/     /'
num() { sed -n "s/.*$1=\([-0-9.]*\).*/\1/p" <<<"$2" | head -1; }
within() { awk -v v="$1" -v m="$2" 'BEGIN { exit !(v >= 0 && v <= m) }'; }
within "$(num live_s "$o1")" 5 && echo "ok   both outputs publishing $(num live_s "$o1") s after the start" || { echo "FAIL the outputs didn't publish within 5 s"; fail=1; }
check "both outputs live" "states=live,live" "$o1"
check "MediaMTX dropped both: reconnecting" "dropped=2 states_after_drop=reconnecting,reconnecting" "$o1"
within "$(num back_s "$o1")" 8 && echo "ok   both back $(num back_s "$o1") s after the drop" || { echo "FAIL the outputs didn't come back within 8 s"; fail=1; }
[ "$(num reasks "$o1")" -ge 1 ] 2>/dev/null && echo "ok   ingest asked again before the retries" || { echo "FAIL ingest not asked again"; fail=1; }
check "a person's stop holds" "stopped=yes states_stopped=stopped,stopped" "$o1"
check "the person's stop is in the state file" '"landscape": { "pausedByUser": true }' "$(cat "$WORK/state-after-stop" 2>/dev/null)"
check "the stop holds across a new process" "stopped_after_restart=yes states=stopped,stopped" "$o2"
within "$(num started_s "$o2")" 6 && echo "ok   a person's start: both publishing again" || { echo "FAIL the outputs didn't start after a person's start"; fail=1; }
check "the state file says a person's start" '"pausedByUser": false' "$(cat "$STATE" 2>/dev/null)"
kill -TERM "$STUB3" "$MTX2" 2>/dev/null; wait "$STUB3" "$MTX2" 2>/dev/null || true; STUB3= MTX2=
if grep -q -e StubKeyV -e StubKeyL -e "$PASSPHRASE" "$WORK/client.log"; then
	echo "FAIL a key or the passphrase reached a log"; fail=1
fi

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
