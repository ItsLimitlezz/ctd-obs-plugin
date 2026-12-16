#!/bin/sh
# The harness publisher (SPEC 10.4): H.264 with B-frames and AAC over SRT, carrying the test signal, a white flash and
# a 1 kHz beep at the top of every second, on the same timestamp. Runs until killed or the server drops it.
#   PUBLISH_URL   srt://mediamtx:8890?streamid=publish:cam1&pkt_size=1316
#   PUBLISH_SIZE  1280x720 (the spec's 1080p needs a runner fast enough to encode it in real time)
#   PUBLISH_FPS   30
#   PUBLISH_AUDIO_BSF  an audio bitstream filter, to damage the audio on purpose (T15 drops every 20th AAC packet)
#   PUBLISH_LTC   ltc-gen's options (e.g. "--fps 29.97 --drop"): LTC on the right channel, the beep on the left (T17)
#   PUBLISH_SEI_TC  sei-tc's options (e.g. "--fps 25 --time-of-day --offset-ms 180"): every picture carries its
#                 timecode as text in an SEI user data unregistered message (F6, T22, T23). No B-frames (sei-tc counts
#                 pictures in the order they come), and the frame rate is sei-tc's --fps
#   PUBLISH_SEI_GOP  the SEI feeds' keyframe interval in frames (default 0.4 s; see below)
#   PUBLISH_AUDIO_KBPS  the AAC bitrate (default 128)
#   PUBLISH_AUDIO_OFFSET  seconds the beep comes after the flash (T21 uses 0.2)
#   PUBLISH_FORMAT  the output format (default mpegts; rtsp for an FFmpeg built without SRT)
set -eu
size="${PUBLISH_SIZE:-1280x720}"
fps="${PUBLISH_FPS:-30}"
url="${PUBLISH_URL:-srt://mediamtx:8890?streamid=publish:cam1&pkt_size=1316}"
kbps="${PUBLISH_AUDIO_KBPS:-128}"
video="testsrc2=size=${size}:rate=${fps},drawbox=c=white:t=fill:enable='lt(mod(t\,1)\,1/${fps})'"
if [ -n "${PUBLISH_LTC:-}" ]; then
  # shellcheck disable=SC2086 # the options are meant to split
  ltc-gen $PUBLISH_LTC | exec ffmpeg -hide_banner -loglevel warning \
    -re -f lavfi -i "$video" \
    -re -f s16le -ar 48000 -ac 2 -i pipe:0 \
    -map 0:v -map 1:a \
    -c:v libx264 -preset veryfast -bf 2 -g "$((fps * 2))" -b:v 3M -pix_fmt yuv420p \
    -c:a aac -b:a "${kbps}k" \
    -f mpegts "$url"
  exit
fi
beep="aevalsrc='if(lt(mod(t\,1)\,0.05)\,sin(2*PI*1000*t)\,0)':s=48000:c=stereo"
if [ -n "${PUBLISH_SEI_TC:-}" ]; then
  # H.264 out as Annex-B, the SEI put in front of each picture, then muxed (copied) with the beep and published. The
  # second ffmpeg probes as little as it can, so it starts as soon as the first picture is there.
  # A keyframe (with its SPS) every 0.4 s: the engine reads the SEI timecode's frame rate from the stream's, which
  # FFmpeg only finds when an SPS comes within the engine's first 0.5 s of probing. With 1 or 2 s between keyframes a
  # reader that joins just after one gets 0 (or twice the rate) about half the time.
  sei_fps=$(echo " $PUBLISH_SEI_TC " | sed -n 's/.* --fps \([0-9.]*\) .*/\1/p')
  sei_fps="${sei_fps:-30}"
  video="testsrc2=size=${size}:rate=${sei_fps},drawbox=c=white:t=fill:enable='lt(mod(t\,1)\,1/${sei_fps})'"
  gop="${PUBLISH_SEI_GOP:-$(awk "BEGIN { print int($sei_fps * 0.4 + 0.5) }")}"
  # shellcheck disable=SC2086 # the options are meant to split
  ffmpeg -hide_banner -loglevel warning -re -f lavfi -i "$video" \
    -c:v libx264 -preset veryfast -bf 0 -g "$gop" -b:v 3M -pix_fmt yuv420p -f h264 pipe:1 |
    sei-tc $PUBLISH_SEI_TC |
    exec ffmpeg -hide_banner -loglevel warning \
      -fflags nobuffer+genpts -probesize 32768 -analyzeduration 0 -f h264 -framerate "$sei_fps" -i pipe:0 \
      -re -f lavfi -i "$beep" \
      -map 0:v -map 1:a -c:v copy -c:a aac -b:a "${kbps}k" \
      -f mpegts "$url"
  exit
fi
exec ffmpeg -hide_banner -loglevel warning -re \
  -f lavfi -i "$video" \
  -itsoffset "${PUBLISH_AUDIO_OFFSET:-0}" -f lavfi -i "$beep" \
  -c:v libx264 -preset veryfast -bf 2 -g "$((fps * 2))" -b:v 3M -pix_fmt yuv420p \
  -c:a aac -b:a "${kbps}k" ${PUBLISH_AUDIO_BSF:+-bsf:a "$PUBLISH_AUDIO_BSF"} \
  -f "${PUBLISH_FORMAT:-mpegts}" "$url"
