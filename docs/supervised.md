# Supervised mode (Relay Pro Max): the plugin's side

CTD OBS runs headless as a child process of Relay Pro, in the same container ("Relay Pro Max", hub
`team/plans/RELAY-PRO-MAX.md`, section "Build contract"). This page is the CTD OBS plugin's half of that contract:
what Relay Pro sets, what the plugin then does, and what Relay Pro answers. Relay Pro's half (the supervisor, the
proxy, the internal link) is Lester's; the launcher and CTD OBS Web are in ctd-obs.

**Relay's side as built** is relay-pro, branch `max`, `docs/relay-pro/MAX-INTEGRATION.md`, section "For Lucia: the
built-in connection as built" (with its reference client `relay/tools/ctd-obs-stub/lib/relay-link.mjs`). This page
matches it; where they differ, that document wins.

Code: `src/supervised-core.c` (the rules, pure C, tested in `test/supervised`), `src/multistream.c` (the managed
CTD Relay link), `src/obs/supervised.c` (first run, Send stream), `src/obs/ws-relay.c` (vendor requests),
`src/obs/relay-feed-source.c` (RTSP read path). End-to-end: `test/relay-feed/e2e/supervised-e2e.sh`.

## 1. The environment

The plugin reads four variables. The others Relay Pro sets (`CTD_OBS_DATA_DIR`, `CTD_OBS_WS_PORT`,
`CTD_OBS_WS_PASSWORD_FILE`, `CTD_OBS_WEB_PORT`, `CTD_OBS_WEB_BASE_PATH`, `CTD_OBS_IDENTITY_FILE`) belong to the
launcher and the web server.

| Variable | Value | The plugin |
| --- | --- | --- |
| `CTD_OBS_SUPERVISED` | `1` | Supervised mode on. Anything else (unset, `0`, `true`): a normal desktop CTD OBS, nothing on this page applies. |
| `CTD_OBS_RELAY_URL` | Relay's internal link, `http://127.0.0.1:<port>/api/v1` | The CTD Relay connection's address. The port is a free one and **changes between Relay starts**: it is read from the variable at every start and never saved. Must be `http://` to a loopback host (`127.0.0.0/8`, `localhost`, `[::1]`); no user info, query or fragment; a trailing `/` is dropped. Anything else is refused: the built-in token works only on this link (`403 internal_only` elsewhere), and plain HTTP off this machine would put it on the network. |
| `CTD_OBS_RELAY_TOKEN_FILE` | `<DATA_DIR>/obs-config/relay-internal.token`, an absolute path | Read at start, and again after every `401` (section 3). One line: the token (`ctd_pat_…`) and a newline; surrounding whitespace allowed. Relay writes it `0600` in a `0700` folder, atomically (temp file and rename), at every start of the child: a looser mode is logged as a warning, not refused. |
| `CTD_OBS_RELAY_PROFILE` | the profile id (`[A-Za-z0-9_-]{1,64}`), `default` unless an admin chose another | The profile this server OBS runs. Relay always gives it. Unset (an older Relay): the token's only profile, else the first one `GET /profiles` lists. Set but not listed: still used (logged once), so a typo never sends OBS's outputs into another profile. An id that isn't one is ignored (logged). |

Relay always gives all three. When it has no connection to give (its internal link did not start, the token file
could not be written), `CTD_OBS_RELAY_URL` and `CTD_OBS_RELAY_TOKEN_FILE` are **empty strings**, not unset; the plugin
treats empty as unset. `CTD_OBS_SUPERVISED=1` without a usable URL and token file: the connection is still managed
(nothing can pair), but it stays unconnected with "Supervised, but Relay Pro gave no address or token file", and the
log says which variable is wrong. A saved desktop pairing is never used in supervised mode.

## 2. The managed connection

- **No pairing, no code.** The plugin connects with the URL and the token from the file, as if paired.
- **Nothing is saved.** `multistream.json` (the desktop pairing) is neither read nor written, and supervised mode
  writes no connection settings at all: the address (its port changes at every Relay start), the token and the app
  id are all Relay Pro's. The token is never logged, never in a URL, never in a setting or scene collection.
- **The profile is fixed** (section 1) and reported as locked.
- **It can't be changed from outside.** These obs-websocket vendor requests (vendor `ctd`, docs/api.md) answer
  `{"ok": false, "error": "managed by Relay Pro"}`: `SetRelayServer`, `StartRelayPairing`, `CancelRelayPairing`,
  `DisconnectRelay`, `SetRelayProfile`. The same calls from the dock do nothing.
- **No uplink, no WebSocket.** Relay Pro dials this OBS's obs-websocket itself, on loopback; the built-in token
  can't hold an uplink (`GET /apps/ctd-obs-server/obs/uplink` → `409 app_owned`). So in supervised mode the OBS
  uplink (§12.3 dial-out) is never started and OBS's WebSocket settings are never sent (`PUT
  /apps/{id}/obs-websocket`, which Relay answers `400` for this token). The internal link refuses every WebSocket
  upgrade with `404`; the plugin uses none there: events come from `GET /events` (Server-Sent Events).
- **Status.** `GetRelayStatus` carries `"managed": true` (and `profileLocked: true`). The CTD Relay dock (Qt; in the
  headless server's virtual screen) shows a read-only line "Managed by Relay Pro …", hides Connect/Disconnect and
  greys out the address, the profile and "Share OBS's WebSocket".
- **Registration.** The plugin registers on the hub as usual (`PUT /apps/{appId}`), named
  "CTD OBS plugin (server, Relay Pro)", kind `ctd-obs-plugin`, always as **`ctd-obs-server`**: the built-in token
  registers that id and no other (any other: `409 app_owned`), so the id is fixed and never renewed. It is in
  `GET /apps` while CTD OBS runs.

## 3. A refused token (401)

Relay Pro replaces the token file at every start of the child when it no longer matches (deleted, a restored
backup), removes the token when CTD OBS is switched off and issues a new one at the next switch-on. When any call
answers `401`, the plugin:

1. marks the token refused and stops calling Relay with it (the dock and `GetRelayStatus` say "Relay Pro refused the
   token: reading it again");
2. waits 1 s, then reads the file again. A new token is used at once (the connection starts over: whoami, profiles,
   event stream; sources reconnect). The same token is tried once more;
3. if that is refused too, or the file is missing or empty, it waits longer each time: 1, 2, 4, 8, 16 s, then every
   30 s, for as long as it runs. Any successful call resets the backoff.

Relay Pro writes the file atomically (temp file and rename), so a read sees the old file or the new one.

## 4. What Relay Pro provides

### The token's scopes

The built-in token ("Relay Pro Max OBS (built in)", every profile) has exactly `status:read` `chat:read`
`ingest:read` `apps:read` `apps:write` `obs:write` `show:read` `show:write` `show:secrets` `feeds:watch`: what pairing
gives a CTD OBS plugin, with `feeds:watch`. What the plugin uses them for:

| Scope | Routes | Needed for |
| --- | --- | --- |
| `status:read` | `GET /profiles`, `GET /status`, `GET /profiles/{id}/guest-feeds`, `GET /clock`, `GET /profiles/{id}/timing` | **required**: the profile, its extra feeds (the first-run scenes, the RTSP read path), the shared clock, feed timing |
| `feeds:watch` | `GET /profiles/{id}/feeds/{feed}/live.m3u8`, `GET /profiles/{id}/guest-feeds/{slot}/live.m3u8` (and their segments) | **required**: the CTD Relay Feed source over HLS (the fallback, and the only path while no `rtspReadUrl` is offered) |
| `ingest:read` | `GET /profiles/{id}/ingest` | **required**: Send stream (section 6) |
| `apps:write` | `PUT /apps/{appId}`, `POST /messages` | recommended: registration on the hub (heartbeat), overlay requests to CTD Overlay |
| `apps:read` | `GET /apps`, `GET /profiles/{id}/overlays`, `GET /profiles/{id}/overlay-summary` | recommended: CTD Overlay's overlays in the dock |
| `obs:write` | `POST /apps/{appId}/events` | recommended: OBS's events (scenes, outputs, feeds) to the hub, for CTD Live mobile and the dashboard |
| `chat:read` | `GET /chat`, `chat.*` events | optional: the CTD Producer dock's chat |
| `show:read` (+ `show:write`, `show:secrets`) | `GET /library`, `/profiles/{id}/show…`, `/blobs…` | optional: the LUT library mirror and Show Profiles sync |

Any valid token: `GET /` (whoami: scopes and `apiRevision`), `GET /events` (the SSE stream; `GET /events/poll`
also exists). Not used in supervised mode: pairing, `POST /pairing/upgrade`, `PUT /apps/{appId}/obs-websocket`, the
OBS uplink, and any WebSocket.

### Feed fields the plugin reads

| Route | Fields |
| --- | --- |
| `GET /profiles` | `items[].id`, `name`, `status`, `live`, `destinations` |
| `GET /profiles/{id}/guest-feeds` | `guestFeeds[].slot` (`[a-z0-9]{1,15}`), `name`, `online`, … and **`rtspReadUrl`**. The input feeds (the cameras) come from here |
| `GET /status?profile=` | `feeds[]`: `rtspReadUrl` on a feed this OBS may read. The profile's own `landscape` and `vertical` are listed (shown online) **without** it: they are this OBS's outputs, Relay refuses reading them, and no scene is ever built from them |
| `GET /profiles/{id}/ingest` | `feeds[].feed`, **`feeds[].srtUrl`** and **`feeds[].srtUrlReason`** (section 6). For this token `serverUrl`, `streamKey` and `fullUrl` are empty strings and `srtla` is `null`: never used, never a fallback |
| `guest.feed.status` events | the feed object, as in the listing; events carry no address, so it keeps the listing's `rtspReadUrl` until the next listing (every minute) |
| `guest.feeds.changed`, `system.reset` events, a new event stream | ask both `GET`s again (guest-feeds and ingest): the list is fetched, not taken from the event |

### `rtspReadUrl` (as built)

On a feed object, from Relay Pro's media lane, on the internal link with the built-in token only: an RTSP address
this CTD OBS can **read** the feed from:

```
rtsp://ctdobs:<password>@127.0.0.1:<rtsp port>/guest/<slot>        (extra feeds, GET /profiles/{id}/guest-feeds)
rtsp://ctdobs:<password>@127.0.0.1:<rtsp port>/live/<feed>         (GET /status; …/live/<slug>/<feed> off the default profile)
```

- TCP only, read only, Basic auth from the URL, one URL-safe password per path, MediaMTX's RTSP bound to 127.0.0.1.
  The key is **absent** (not `null`) while the RTSP listener is off; the source then plays HLS exactly as before.
  There is no `srtReadUrl`.
- The plugin accepts only the `rtsp` scheme and the hosts `127.0.0.1` and `[::1]`; anything else is ignored (HLS).
  It reads with `rtsp_transport=tcp`.
- Why RTSP and not SRT: srtla_rec makes remote SRT senders look like 127.0.0.1, so an SRT address on "loopback"
  proves nothing about who is reading.
- The plugin treats it as a secret: the user info is stripped from anything logged; never shown or saved.
- Details of how the source uses it: docs/relay-feed.md, "RTSP when Relay offers it".

## 5. First run: the default scene collection

Once, the first time CTD OBS runs supervised with a given data folder, after OBS has loaded and the link has the
profile (and its extra feeds, or 20 s have passed):

- **Only if the collection is OBS's fresh one**: one scene, nothing in it, and no other source than the global audio
  devices (Desktop Audio, Mic/Aux). Anything else, and nothing is touched (logged with what was found).
- **Landscape**: "Camera 1" … "Camera N", one per extra feed of the profile (in Relay's order, at most 8), each a CTD
  Relay Feed source on that feed (`guest/<slot>`) fitted to the canvas (letterboxed). OBS's empty "Scene" becomes
  "Camera 1". With more than one camera, a "Wide" scene shows them all in a grid. Source names: "<feed name> (Relay)".
  One source per feed, shared by every scene that shows it (every source is a player on Relay).
- **No extra feed yet**: one "Camera 1" with a CTD Relay Feed source (profile set, no feed) and a text source
  "Waiting for a camera". The feed source is hidden while it waits, so only the text is drawn and sent (not the
  source's own "CHOOSE A FEED" card under it). When the profile's first extra feed appears, the plugin puts it into
  that source, shows it, and removes the text (once; not if someone has removed the source or set a feed meanwhile).
- **Vertical** (the vertical canvas built into CTD OBS, 1080×1920): only if it is untouched too (at most its own empty
  "Vertical Scene"). A matching "Camera N" for each landscape one, with the same source covering the 9:16 frame
  (scaled to fill, cropped at the sides), and a vertical "Wide" (pictures stacked). Each landscape scene is linked to
  its vertical twin (the canvas's own link, the scene's `canvas` setting), so the vertical follows the landscape
  program, as Juan asked (no separate vertical switching).
- **Never** the profile's own Landscape or Vertical feed: those are OBS's output, a feedback loop.
- Marked done in `supervised.json` (the plugin's settings folder) whether built or skipped; it never runs again.

How the vertical scenes are made: through libobs's canvas API (`obs_canvas_scene_create` on the vertical canvas,
found as the non-main canvas taller than wide), on OBS's UI thread after the canvas has loaded its scenes, reusing
its empty default scene for Camera 1. The vertical canvas has no proc for adding scenes (only for its output, the
encoder and switching), and its scenes live in the scene collection, not in a config file that could be written before
start.

**They are on air at once, no restart** (checked in ctd-vertical-canvas `CanvasDock::SwitchScene` and
`MainSceneChanged`): the canvas finds a scene by name in the canvas itself (`obs_canvas_get_scene_by_name`) and puts
it on its output channel, which is what its program and its "CTD Relay" stream render. So:

- right after the build the plugin puts the canvas on its Camera 1 (`aitum_vertical_switch_scene`, the canvas's own
  proc, which calls `SwitchScene`);
- from then on every landscape switch moves the vertical through the link to the matching new scene;
- `GetProgramScenes`, screenshots and CTD OBS Web's vertical preview list and show the new scenes at once (they read
  the canvas, not its dock).

What waits for the canvas's next load of a collection: its own Scenes list widget, its `aitum-vertical-canvas`
vendor `get_scenes` answer and its per-scene hotkeys (it fills those in `LoadScenes`). Reloading the collection
from the plugin isn't possible: OBS ignores selecting the active collection again (`ChangeSceneCollection` returns
early for the same name), and switching to another collection and back would create one. The plugin therefore also
calls `ctd_vertical_reload_scenes` when the canvas offers it (proposed for ctd-vertical-canvas: run `LoadScenes`);
until then it logs that the list catches up at the next start. All of this happens only in the one first-run build.

`GetSupervisedState` (vendor `ctd`) says what happened: `collection` ("pending", "built: …", "skipped: …").

## 5a. Output sizes of a fresh profile

Relay Pro Max runs on CPU-bound servers (and Relay's harness expects these sizes). So **once**, on the first
supervised run, and **only when the OBS profile was just created by it**, before any output starts:

| | Landscape (OBS's profile) | Vertical (the vertical canvas) |
| --- | --- | --- |
| Size | base and output 1280×720 (drawn at the size sent: no downscale every frame) | canvas 720×1280 |
| Frame rate | 30 fps | 30 fps |
| Video bitrate | 4500 kb/s | 3500 kb/s |
| Encoder | x264 `veryfast` (Simple output), unless the profile already uses a hardware H.264 encoder | the canvas's |
| Keyframes | every 2 s (Simple output's own) | every 2 s |

A lighter (or heavier) set can come from the container's environment: Relay Pro Max passes any `CTD_OBS_*` set on
its container to CTD OBS. Each is optional; an invalid value keeps the default above; they apply only where the
defaults would (a profile just created), never to an existing profile:

| Variable | Value | Default |
| --- | --- | --- |
| `CTD_OBS_FRESH_LANDSCAPE` | landscape base and output size `WxH`, 64–8192 | `1280x720` |
| `CTD_OBS_FRESH_VERTICAL` | vertical canvas size `WxH`, 64–8192 | `720x1280` |
| `CTD_OBS_FRESH_VERTICAL_CANVAS` | `on`, `off` or `auto` | `auto`: off when OBS renders in software (no GPU), else on |
| `CTD_OBS_FRESH_FPS` | whole frames per second, 10–60 (both canvases: the vertical canvas runs at OBS's rate) | `30` |
| `CTD_OBS_FRESH_LANDSCAPE_KBPS` | 500–50000 | `4500` |
| `CTD_OBS_FRESH_VERTICAL_KBPS` | 500–50000 (the vertical stream to CTD Relay follows the profile's encoder) | `3500` |
| `CTD_OBS_FRESH_X264_PRESET` | `ultrafast`, `superfast`, `veryfast`, `faster`, `fast`, `medium` (x264 only) | `veryfast` |

For example, a 2-core box or CI runner: `CTD_OBS_FRESH_LANDSCAPE=960x540`, `CTD_OBS_FRESH_VERTICAL=540x960`,
`CTD_OBS_FRESH_X264_PRESET=superfast`. The log line `[CTD] supervised: output sizes set (CTD_OBS_FRESH_*): …` says
what was applied, and why the vertical size wasn't when the canvas refused it.

"Just created" (`sv_profile_is_fresh`): no `supervised.json` yet (the first supervised run in this data folder),
OBS's fresh scene collection, Simple output mode with the video bitrate left at OBS's own default (6000 kb/s in OBS 33), and no CTD Relay stream server saved in
the profile. Anything else: an existing profile, never changed. The vertical canvas's size and bitrate are set through
its proc `ctd_vertical_set_video(in int width, in int height, in int fps, in int bitrate, in int keyint_sec, out bool
success)` when it offers it (proposed for ctd-vertical-canvas); until then the vertical canvas keeps its own settings
(1080×1920) and the outcome says so. Marked in `supervised.json` (`profile`: `set: …` or `kept: …`), never done again.

## 6. Media out: Send stream over loopback SRT

The contract: OBS's landscape and vertical outputs go back into Relay over loopback SRT, into the profile's own
inputs; OBS never streams to platforms.

- In supervised mode Send stream reads `GET /profiles/{id}/ingest` and uses each feed's **`srtUrl` exactly as
  given**, with an empty stream key. **Never RTMP**, even though Relay is on loopback (a desktop on the LAN uses
  RTMP: docs/send-stream-srt.md).
- Relay Pro's shape: `srt://127.0.0.1:<port>?streamid=publish:<path>:key=<key>&latency=20000[&passphrase=…]`, the
  server OBS's own key (the passphrase while SRT encryption is on, the default). Only SRT on loopback is used.
  `serverUrl`, `streamKey` and `fullUrl` are empty strings for this token and `srtla` is `null`: never a fallback.
- **Each output on its own.** `srtUrl` is `null` when that input isn't marked "fed by CTD OBS (server)" in Relay
  Pro, while SRT is off, or (both) while the profile is live at switch-on, until its show ends. Relay then gives
  **`srtUrlReason`**, a sentence, and that is the reason shown. The output is left as it is (unset); the other one is
  still set. The same for a feed the profile doesn't have, or an `srtUrl` that isn't SRT on loopback (with the
  plugin's own reason).
- Landscape: OBS's main stream service (custom, server = the landscape `srtUrl`, remembered as Relay's in the profile
  so the pre-flight check knows it). Vertical: the vertical canvas's "CTD Relay" output (`ctd_vertical_set_output`
  with the vertical `srtUrl`, empty key).
- Asked by a person (the dock, `SendStreamToRelay`): refused while a stream is running. Done by the plugin itself
  (below): an output that runs is left alone, or stopped to start again when Relay gives it a new address.
- The outputs then start by themselves: section 6a.
- The codecs are not switched (the dock's Send stream does that after asking); a stream encoder that isn't H.264 +
  AAC is reported in `note`.
- **At every start, at once.** The addresses can change between starts (an input marked or unmarked, SRT encryption
  switched or its passphrase regenerated, the profile changed), so the plugin asks as soon as OBS has loaded and the
  link is up, before and without waiting for the first-run scene collection: a CTD OBS that crashed and is back within
  Relay's disconnect grace (15 s) keeps the show going (Relay measured 1.6 s to running, 3.0 s to both inputs fed).
  No answer (not connected, an HTTP error, OBS busy) is tried again after 1 s, doubling up to 30 s, for as long as
  it runs.
- **Again whenever the addresses may have changed** (events carry none): `guest.feeds.changed`, `system.reset`, a new
  event stream, a `profile.status` of this profile (a show that ended), a stopped stream (Relay disconnects a publish
  whose key no longer counts and refuses its reconnect), and every 30 s while an output has no address. An output
  already on the address Relay gives is not touched. While a stream runs nothing is changed (its stop asks again).
- **On request**: vendor request `SendStreamToRelay` (no fields), for Relay Pro or CTD OBS Web, and the dock's Send
  stream button in supervised mode. Answer:

  ```json
  {"ok": true, "note": "",
   "landscape": {"set": true, "server": "srt://127.0.0.1:8890", "reason": ""},
   "vertical": {"set": false, "server": "",
                "reason": "Relay gave no srtUrl: the input isn't marked \"fed by CTD OBS (server)\", or SRT is off"}}
  ```

  `server` is host and port only (the query holds the key and passphrase). `{"ok": false, "error": "…"}` only when
  Relay or OBS didn't answer, or a stream is running. It waits for both (a few seconds at most).
- **Where the outcome shows**: `GetSupervisedState` `outputs.landscape` / `outputs.vertical` (`{set, reason}`, the
  reason being Relay's `srtUrlReason` when it gave one; the last answer is kept in `supervised.json` and shown until
  this start's), and the CTD Relay dock's managed line ("Vertical output: not set (…)").

## 6a. The outputs feed Relay by themselves

In supervised mode only, CTD OBS feeds Relay's own inputs by itself, like a camera that is always plugged in. Relay's
go-live rule still decides whether anything reaches a platform (auto go-live is off for the profile CTD OBS feeds
unless an admin turned it on). A desktop CTD OBS (no `CTD_OBS_SUPERVISED=1`) is unchanged: nothing starts by itself.

- **Started once set.** When Send stream has set an output (Relay gave its `srtUrl`), the plugin starts it: OBS's main
  stream for landscape (`obs_frontend_streaming_start`), the vertical canvas's "CTD Relay" output for vertical
  (`aitum_vertical_start_stream_output`), on OBS's UI thread.
- **Started again after a drop.** An output that stops without a person (a disconnect, a key that no longer counts,
  Relay restarting, OBS giving up its reconnects) is started again 1 s later, then with a backoff doubling to 15 s
  (never sooner than 4 s after the last try, which needs that long to fail), so a show survives inside Relay's 15 s
  disconnect grace. **Before every retry** the plugin asks `GET /profiles/{id}/ingest` again. While OBS reconnects
  an output itself, the ingest is asked again too, and an output whose address changed or went is stopped, to start
  again with the new one.
- **No `srtUrl`: unset.** When Relay gives `srtUrl: null` (the input was unmarked; CTD OBS was switched on mid-show;
  SRT is off), the output stays unset with `srtUrlReason`, is never started, and Relay's ingest is asked again every
  5 s while it is (`SV_UNSET_ASK_MS`; also at once after `guest.feeds.changed`, `system.reset`, a new event stream, a
  `profile.status` of the profile, and at the next start), so an input linked again in Relay is sent to within
  seconds. The same goes for `error` (Relay couldn't be asked, or setting it failed). A person's stop is never asked
  about.
- **A person's stop is kept.** A person stopping an output (the page's "Stop sending", obs-websocket `StopStream`,
  OBS's Stop Streaming, the vertical canvas's own stop: the output's `stopping` signal, not asked for by the plugin)
  is kept in `<CTD_OBS_DATA_DIR>/ctd-obs/supervised-state.json` (written atomically: a temp file and a rename;
  without `CTD_OBS_DATA_DIR`, `supervised-state.json` in the plugin's settings folder):

  ```json
  { "landscape": { "pausedByUser": true }, "vertical": { "pausedByUser": false } }
  ```

  It survives a restart of the whole CTD OBS process, and clears only when a person starts sending again: the output
  started by someone (obs-websocket `StartStream`, the page, the vertical canvas), or `SendStreamToRelay` with
  `"start": true`. A stop is written to the file once CTD OBS is still running 5 s later, so the stop CTD OBS makes when
  it quits (SIGTERM) never counts; the launcher can also say so first with the proc `ctd_supervised_quitting()`.
- **`GetSupervisedState`** `outputs.landscape` / `outputs.vertical`: `set`, `reason` (as before), and

  | Field | Value |
  | --- | --- |
  | `state` | exactly one of `live` (sending), `reconnecting` (retrying after a drop, or OBS reconnecting it), `starting` (set up, not publishing yet), `stopped` (stopped by a person; persisted), `unset` (no `srtUrl`; `reason` is Relay's `srtUrlReason`), `error` (anything else; `reason` says what) |
  | `paused_by_user` | `true` exactly when `state` is `stopped` |
  | `sending` | `true` exactly when `state` is `live` |

- **The vertical canvas's switch** (ctd-vertical-canvas `ctd_vertical_get_enabled` / `ctd_vertical_set_enabled`):
  `GetSupervisedState` `verticalCanvas` (`true` / `false`), and `outputs.vertical.state` is `"off"` while it is off
  (a seventh state; `/healthz` passes both on). Off: the plugin never sets, starts or publishes to the vertical input
  (it still asks `/ingest` once for both, and ignores the vertical `srtUrl`), so Relay can make the vertical from the
  landscape; the canvas stopping its output is no person's stop. On again: set from the next `/ingest` answer and
  started, retrying with the backoff while Relay's own vertical still holds the input. A fresh profile starts with
  it off when OBS renders in software (no GPU) and on with a GPU; `CTD_OBS_FRESH_VERTICAL_CANVAS` = `on` / `off` /
  `auto` overrides that. An existing profile keeps what it has. A canvas without the switch (older) counts as on.
- **`GetSupervisedState`** `renderer` / `rendererName` (once CTD OBS has loaded): what OBS draws with. `renderer` is
  `"software"` when OpenGL's renderer is a software one (Mesa llvmpipe / softpipe, lavapipe, swrast, OpenSWR,
  Microsoft Basic Render Driver: a server without a GPU), else `"gpu"`; `rendererName` is the renderer's name, printable
  ASCII, at most 120 characters. CTD OBS Web's `/healthz` passes both on, and Relay Pro's card shows "Software rendering
  (no GPU)". The log says it once at start: `[CTD] supervised: rendering with llvmpipe (…): software rendering (no GPU),
  every frame is drawn by the CPU`.

  CTD OBS Web's server reads these for `/healthz`: the names are fixed.
- **Empty or minimal collection.** The outputs don't wait for the first-run scenes: with no extra feed yet (one
  "Camera 1" waiting for a camera) or an empty canvas, they start all the same and send what the canvas shows.
- **Reasons in Relay's log.** Each change of an output's state (with its reason) and each Send stream outcome is also
  one short line on stderr, which Relay passes into its log, e.g. `[CTD] supervised: landscape live`,
  `[CTD] supervised: vertical unset (This input is not marked as fed by CTD OBS (server). …)`,
  `[CTD] supervised: Send stream done: landscape to srt://127.0.0.1:8890, vertical …`. Plain text, at most 12 lines a
  minute (the rest counted), never a key, password or credentialed URL (an SRT address as `srt://host:port` at most).
  OBS's own log is unchanged.

## 7. Vendor requests (vendor `ctd`)

| Request | Answer |
| --- | --- |
| `GetRelayStatus` | as before, plus `managed` |
| `SetRelayServer`, `StartRelayPairing`, `DisconnectRelay`, `SetRelayProfile` (and `CancelRelayPairing` once it exists) | `{"ok": false, "error": "managed by Relay Pro"}` in supervised mode |
| `SendStreamToRelay` | section 6; `{"start": true}` is a person starting to send: their stop is forgotten and the outputs start (section 6a) |
| `GetSupervisedState` | `supervised`; in supervised mode also `collection`, `sendStream` (the last outcome, or "pending"/"done"), `sendStreamDone` (Relay has answered the outputs' `GET` since this start), `outputs` (`landscape` and `vertical`: `{set, reason, state, paused_by_user, sending}`, section 6a), `waitingForCamera` |

## 8. Tests

- `test/supervised` (CI "Relay Feed Tests", unit job: Linux, Windows, macOS): the environment (empty URL and token
  file count as unset; plain `http://` to loopback only), the token file and its backoff, the managed refusals, the
  fixed app id, the events that ask for the addresses again, the profile choice, Send stream's targets (loopback SRT
  only, never RTMP; one output present and one null; Relay's `srtUrlReason` as the reason), the default-collection
  plan (feeds → scenes; never the program feeds) and the grid.
- `test/relay-feed`: `rf_use_rtsp`, `rf_rtsp_check`.
- `test/relay-feed/e2e/supervised-e2e.sh` (CI job in "Relay Feed Tests"): the real `src/multistream.c` with Relay
  Pro's environment against `relay_stub.py`, which answers as Relay Pro Max answers the built-in token: a 401, the
  token file replaced (temp file and rename), the re-read; registration as `ctd-obs-server` only (any other id 409);
  events over SSE with a `guest.feeds.changed` that carries no address (the list is asked for again and keeps its
  `rtspReadUrl`); no WebSocket upgrade tried (the stub answers 404) and OBS's WebSocket settings never sent; `/status`
  listing the profile's own feeds without `rtspReadUrl`; a feed with `rtspReadUrl` absent; the ingest with empty
  `serverUrl`/`streamKey`/`fullUrl`, `srtla` null, and the vertical `srtUrl` null with its `srtUrlReason` (landscape
  set, vertical unset with Relay's sentence); a second start with Relay on another port (the new URL is used, nothing
  of the old one kept); empty URL and token file (managed, unconnected); nothing secret logged or saved; then the
  engine plays the feed over RTSP/TCP from MediaMTX with the path's read password (a wrong one plays nothing, no
  password in any log).
- The outputs step of `supervised-e2e.sh` (`supervised-outputs.c`): the plugin's own decisions (`sv_output_*`,
  `sv_stream_targets`, `sv_state_*`) with FFmpeg standing in for OBS's two outputs, publishing to the stand-in's
  `srtUrl`s into a real MediaMTX over loopback SRT (key in the stream id, passphrase): both publish within seconds of
  the start; MediaMTX drops both, the ingest is asked again and both are back; a person's stop holds (nothing starts
  for 6 s), also in a new process (the state file); a person's start brings both back.
- Checked once by hand against a real Relay Pro Max (relay-pro `max` at 1132e7a: `createServices`, the internal link,
  the built-in token, real MediaMTX): the same client re-read the token after Relay replaced the file, connected,
  registered `ctd-obs-server`, opened the SSE stream, got both loopback `srtUrl`s, and an unmarked input's
  `srtUrlReason`; Relay answered no request with an error but the expected 401.
- Not covered without OBS: building the collection in a live CTD OBS, the Send stream's OBS side, and OBS's own
  start, stop and signals for the outputs; those land in Relay Pro Max's end-to-end test on the real image.
