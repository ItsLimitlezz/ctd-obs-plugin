# CTD Relay Feed source (CTD OBS F1)

A source that plays one feed of a CTD Relay profile in OBS, with its sound:

- the profile's own **Landscape** or **Vertical** feed (what an OBS sends to that profile), or
- one of its **extra feeds** ("guest feeds" in the API): a remote camera, a guest's laptop, a phone running Larix.

Add it from **Sources → + → CTD Relay Feed**, or with **Add as source** next to a feed in the **CTD Relay · Feeds**
dock. Pick the profile and the feed. It plays about 3 seconds behind the sender.

## How it works

| | |
|---|---|
| Contract | ctd-relay `docs/API.md` §10 (`/profiles/{id}/feeds/{feed}/live.m3u8`), §18 (`/profiles/{id}/guest-feeds/{slot}/live.m3u8`), §9.3.1 (scope upgrade) |
| Transport | HLS (fMP4, 1 s segments) from CTD Relay, read by FFmpeg's `hls` demuxer through the CTD Live engine (`src/engine`, its `open_url` mode). The engine is the same one that plays SRT feeds in the CTD Live source, so the decoders (graphics card first), the audio repair (48 kHz stereo) and the loss card behave the same way. |
| Token | CTD OBS's own connection to CTD Relay (the CTD Relay dock). It is read when the player starts, sent as `Authorization: Bearer` on the playlist **and every segment request**, and never put in a URL, a setting, a scene collection or the log. |
| Settings saved with the scene | `profile` (the Relay profile id), `feed` (`landscape`, `vertical` or `guest/<slot>`) and `feed_label` (the feed's name, for the card). Nothing secret. |
| When it plays | Only while OBS shows it (program, preview, a projector, its properties). Hidden, its player stops, and no player is held open on Relay, which allows 4 players per main feed and 2 per extra feed. |
| Pacing | An HLS segment decodes in a burst. OBS's async video queue holds at most 30 frames and drops them all past that, so pictures and sound go through the engine's delay queue (`pace`), which hands each one out at most 150 ms before its time. The queue is capped at 256 MB. |
| Threads | One worker thread per source for its whole life. `show` and `hide` come on OBS's graphics thread and only set a flag and wake or stop the player; nothing there waits for a thread. Properties and the dock run on the UI thread and never call the network. |

## SRT when Relay offers it

Relay may offer a feed over SRT as well: an optional **`srtReadUrl`** on the feed object of its listing
(`GET /profiles/{id}/guest-feeds` for extra feeds, `GET /status` `feeds[]` for the profile's own). Relay Pro Max
offers it on its internal link, so a supervised CTD OBS reads cameras from MediaMTX over loopback SRT, about a second
sooner than HLS (docs/supervised.md). Field name agreed with Relay Pro (Lester); a Relay that doesn't send it changes
nothing.

| | |
| --- | --- |
| Form | `srt://<host>:<port>?streamid=read:<path>[:<user>:<pass>][&passphrase=<passphrase>][&latency=<µs>]`, as MediaMTX takes it. `streamid` required. |
| How it plays | Through the same engine, in its SRT mode: `streamid` and `passphrase` are percent-decoded and handed to FFmpeg's SRT protocol as options (`rf_srt_split`, then the engine's open_url contract); the URL that can reach the log carries only host, port and harmless parameters such as `latency`. Pacing, decoders, audio repair, the card and sync groups are the same as for HLS. |
| When | Each attempt (`rf_use_srt`): SRT for the first 3 attempts in a row; after that HLS and SRT take turns, so an HLS attempt (with its probe) can still say why a feed doesn't play (offline, no permission). A session that played starts again with SRT. |
| Fallback | HLS, exactly as above, whenever there is no `srtReadUrl`, it can't be parsed, or it's HLS's turn. |
| Secrets | The address carries read credentials: never logged, shown, saved in the source's settings or put in a scene collection. Read from the client's listing at every attempt. |
| Events | A `guest.feed.status` event without `srtReadUrl` keeps the listing's until the next listing (every minute). |

The log says which transport a source plays over ("playing over SRT (Relay's srtReadUrl)" / "playing over HLS").

## When it can't play

The picture shows a card (the CTD brand, like the CTD Live source's) with what is wrong, over the feed's name. The
source's properties explain it in a sentence. After a failed attempt the source asks Relay once itself (libcurl,
`http_probe_get`), because FFmpeg keeps only the HTTP status of Relay's answer and the person needs to know which
404 it was.

| Relay's answer | Card | It tries again |
|---|---|---|
| `403 missing_scope` | ALLOW VIDEO IN CTD RELAY | every 30 s, and at once when the permission is approved |
| `404 feed_offline` | FEED OFFLINE * WAITING | after 2, 4, 8, then every 10 s |
| `409 feed_codec` (HEVC/AV1) | HEVC/AV1 * SEND H.264 TO PLAY (Relay's message in the properties) | every 30 s |
| `429 viewer_cap` | TOO MANY VIEWERS * RETRYING | after 5 s or `Retry-After`, whichever is longer |
| `503 live_off` | WATCHING FEEDS IS OFF ON CTD RELAY | every 30 s |
| `404 unknown_guest_feed` / `unknown_profile` | FEED NOT FOUND ON CTD RELAY | every 30 s |
| `403 profile_forbidden` | NOT ALLOWED FOR THIS PROFILE | every 30 s |
| `401` | CTD RELAY REFUSED THIS OBS | every 30 s |
| `404 not_found` (Relay before 0.2.80/0.2.90) | UPDATE CTD RELAY TO PLAY FEEDS | every 30 s |
| no answer, 5xx | CANNOT REACH CTD RELAY * RETRYING | 1, 2, 4 … up to 30 s |
| CTD OBS not connected to Relay | CONNECT CTD OBS TO CTD RELAY | every 2 s (no request is made) |

Every wait is bounded (0.5 to 60 s) and respects `Retry-After`. The rules live in `src/obs/relay-feed-core.c` and are
tested in `test/relay-feed`.

### "Allow video" instead of "pair again"

Live video needs the `feeds:watch` scope. A connection paired before this source existed doesn't have it. The
source's properties (and the Feeds dock) show **Allow video (ask CTD Relay)**: CTD OBS asks Relay to add `feeds:watch`
to the token it already holds (`POST /api/v1/pairing/upgrade`, API v1.18). The person approves it in CTD Relay →
Settings → API, using the link shown, and the same token then plays. Nothing is stored again and no new code is
needed. The event stream reconnects (resuming from `Last-Event-ID`) to receive what the new scope adds. New pairings
ask for `feeds:watch` from the start; whoever approves can still untick it.

## The feedback loop

A profile's Landscape feed is what this OBS sends to that profile. Playing it in a scene this OBS streams puts the
program inside itself, a few seconds late, over and over. The source's properties warn when it plays the feed this OBS
sends (Landscape or Vertical). The Feeds dock asks before it adds this OBS's own Landscape feed to a scene. Extra feeds
never loop.

## Limits (v1)

- Over HLS, about 3 s behind, not the ~2 s an LL-HLS player gets: FFmpeg's `hls` demuxer reads whole segments, not
  LL-HLS parts. The lower-latency path is SRT, where Relay offers `srtReadUrl` (above).
- One source per feed: every source is a player on Relay. "Add as source" reuses an existing source for the same feed.
  Add the same source to several scenes, don't make a second one.
- An extra feed of a profile other than the one this OBS sends to is listed from a refresh every minute (that
  profile's events aren't followed), so a feed that just came online can take up to a minute to say so in the list.
  The source itself plays as soon as the feed starts.

## Checking it without OBS

`test/relay-feed/e2e/supervised-e2e.sh` checks the SRT path: the `srtReadUrl` from a Relay stand-in's listing, split,
then played by the engine from an ffmpeg SRT listener with a passphrase (pictures, sound, no secret in the log).


`test/relay-feed/e2e/hls-e2e.sh` (Linux, CI job "Relay feed player, end to end") makes live fMP4 HLS with ffmpeg,
serves it through a stand-in for Relay's routes that refuses any request without the token, and checks:
- the probe's reading of every refusal above;
- 12 s of play: pictures, sound, the token on every request and never in a URL;
- pacing: pictures are handed out at most about 150 ms early. Without `pace` it was 810 ms at 30 fps, which at
  60 fps would overflow OBS's 30-frame queue.
