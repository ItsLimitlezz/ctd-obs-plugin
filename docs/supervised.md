# Supervised mode (Relay Pro Max): the plugin's side

CTD OBS runs headless as a child process of Relay Pro, in the same container ("Relay Pro Max", hub
`team/plans/RELAY-PRO-MAX.md`, section "Build contract"). This page is the CTD OBS plugin's half of that contract:
what Relay Pro sets, what the plugin then does, and what Relay Pro must answer. Relay Pro's half (the supervisor, the
proxy, the internal link) is Lester's; the launcher and CTD OBS Web are in ctd-obs.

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
| `CTD_OBS_RELAY_URL` | the internal link's API base, e.g. `http://127.0.0.1:41234/api/v1` | The CTD Relay connection's address. Must be `http://` to a loopback host (`127.0.0.0/8`, `localhost`, `[::1]`) or `https://` to any host; no user info, query or fragment; a trailing `/` is dropped. Plain HTTP off this machine is refused (it would put the token on the network). |
| `CTD_OBS_RELAY_TOKEN_FILE` | absolute path of a file holding the API token Relay issued for this CTD OBS | Read at start, and again after every `401` (section 3). One token, surrounding whitespace and a trailing newline allowed. Mode `0600`: a looser mode is logged as a warning, not refused. |
| `CTD_OBS_RELAY_PROFILE` | optional profile id (`[A-Za-z0-9_-]{1,64}`) | The profile this server OBS runs. Unset: the token's only profile, else the first one `GET /profiles` lists. Set but not on the token: still used (logged once), so a typo never sends OBS's outputs into another profile. An id that isn't one is ignored (logged). |

`CTD_OBS_SUPERVISED=1` without a usable URL and token file: the connection is still managed (nothing can pair), but
it stays unconnected with "Supervised, but Relay Pro gave no address or token file", and the log says which
variable is wrong. A saved desktop pairing is never used in supervised mode.

## 2. The managed connection

- **No pairing, no code.** The plugin connects with the URL and the token from the file, as if paired.
- **Nothing secret is saved.** `multistream.json` (the desktop pairing) is neither read nor written. The only file
  supervised mode writes is `multistream-managed.json`, holding the app id this OBS registers under
  (`ctd-obs-server` by default: a container's host name changes at every start). The token is never logged, never
  in a URL, never in a setting or scene collection.
- **The profile is fixed** (section 1) and reported as locked.
- **It can't be changed from outside.** These obs-websocket vendor requests (vendor `ctd`, docs/api.md) answer
  `{"ok": false, "error": "managed by Relay Pro"}`: `SetRelayServer`, `StartRelayPairing`, `CancelRelayPairing`,
  `DisconnectRelay`, `SetRelayProfile`. The same calls from the dock do nothing. Sharing OBS's WebSocket with Relay
  (the uplink) is off: Relay Pro reaches the local OBS through its own internal link (contract).
- **Status.** `GetRelayStatus` carries `"managed": true` (and `profileLocked: true`). The CTD Relay dock (Qt; in the
  headless server's virtual screen) shows a read-only line "Managed by Relay Pro …", hides Connect/Disconnect and
  greys out the address, the profile and "Share OBS's WebSocket".
- **Registration.** The plugin registers on the hub as usual (`PUT /apps/{appId}`), named
  "CTD OBS plugin (server, Relay Pro)", kind `ctd-obs-plugin`.

## 3. A refused token (401)

Relay Pro may issue a new token (a deleted token file, a restored backup), as it does for Overlay. When any call
answers `401`, the plugin:

1. marks the token refused and stops calling Relay with it (the dock and `GetRelayStatus` say "Relay Pro refused the
   token: reading it again");
2. waits 1 s, then reads the file again. A new token is used at once (the connection starts over: whoami, profiles,
   event stream; sources reconnect). The same token is tried once more;
3. if that is refused too, or the file is missing or empty, it waits longer each time: 1, 2, 4, 8, 16 s, then every
   30 s, for as long as it runs. Any successful call resets the backoff.

Relay Pro should write the file atomically (temp file and rename, as `writeSecretFile` does for Overlay).

## 4. What Relay Pro must provide

### The token's scopes

From the routes the plugin calls (Relay Pro `relay/server/src/api/*`):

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

Any valid token: `GET /` (whoami: scopes and `apiRevision`), `GET /events` (the SSE stream). Not used in supervised
mode: pairing, `POST /pairing/upgrade` (a missing scope can still be asked for that way, but Relay Pro should issue
them up front), `PUT /apps/{appId}/obs-websocket` and the OBS uplink.

The token may be limited to the one profile or cover all; either works with section 1.

### Feed fields the plugin reads

| Route | Fields |
| --- | --- |
| `GET /profiles` | `items[].id`, `name`, `status`, `live`, `destinations` |
| `GET /profiles/{id}/guest-feeds` | `guestFeeds[].slot` (`[a-z0-9]{1,15}`), `name`, `online`, … and the optional **`rtspReadUrl`** |
| `GET /status?profile=` | `feeds[].feed` (`landscape`, `vertical`), and the optional **`rtspReadUrl`** (used only if a person plays the profile's own feed somewhere) |
| `GET /profiles/{id}/ingest` | `feeds[].feed`, **`feeds[].srtUrl`** (section 6, may be `null`); `streamKey`, `serverUrl` are not used in supervised mode |
| `guest.feed.status` events | the feed object, as in the listing; one without `rtspReadUrl` keeps the listing's until the next listing (every minute) |

### `rtspReadUrl` (optional; agreed with Lester, 2026-12-16)

On a feed object (extra feed or main feed), from Relay Pro's media lane, on the internal link with the built-in token
only: an RTSP address this CTD OBS can **read** the feed from:

```
rtsp://ctdobs:<password>@127.0.0.1:8554/<path>
```

- TCP only, read only, one password per path, MediaMTX's RTSP bound to 127.0.0.1. Omit it (or `null`) when it
  isn't available; the source then plays HLS exactly as before.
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
  "Waiting for a camera". When the profile's first extra feed appears, the plugin puts it into that source and
  removes the text (once; not if someone has removed the source or set a feed meanwhile).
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

## 6. Media out: Send stream over loopback SRT

The contract: OBS's landscape and vertical outputs go back into Relay over loopback SRT, into the profile's own
inputs; OBS never streams to platforms.

- In supervised mode Send stream reads `GET /profiles/{id}/ingest` and uses each feed's **`srtUrl` exactly as
  given**, with an empty stream key. **Never RTMP**, even though Relay is on loopback (a desktop on the LAN uses
  RTMP: docs/send-stream-srt.md).
- Relay Pro's shape: `srt://127.0.0.1:<port>?streamid=publish:<path>:key=<key>&latency=20000[&passphrase=…]`, the
  server OBS's own key. Only SRT on loopback is used.
- **Each output on its own.** `srtUrl` is `null` when that input isn't marked "fed by CTD OBS (server)" in Relay
  Pro, or while SRT is off. That output is then left as it is (unset), with the reason; the other one is still set.
  The same for a feed the profile doesn't have, or an `srtUrl` that isn't SRT on loopback. This is an outcome, not an
  error: nothing is retried.
- Landscape: OBS's main stream service (custom, server = the landscape `srtUrl`, remembered as Relay's in the profile
  so the pre-flight check knows it). Vertical: the vertical canvas's "CTD Relay" output (`ctd_vertical_set_output`
  with the vertical `srtUrl`, empty key).
- Refused while a stream is running. Starting the stream stays a person's action (CTD OBS Web, a Live app, or Relay
  Pro on someone's request); nothing here starts it.
- The codecs are not switched (the dock's Send stream does that after asking); a stream encoder that isn't H.264 +
  AAC is reported in `note`.
- **Automatically once**: on the first supervised run, after the scene collection step. Relay answering the ingest
  call ends it, whichever outputs had an address (marked in `supervised.json`). Only no answer (not connected, an
  HTTP error, OBS busy) is tried again: after 30 s, doubling up to 5 min, at most 10 times; then it waits for a
  person (the dock, `SendStreamToRelay`) or the next start.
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
- **Where the outcome shows**: `GetSupervisedState` `outputs.landscape` / `outputs.vertical` (`{set, reason}`, kept
  across restarts), and the CTD Relay dock's managed line ("Vertical output: not set (…)").

## 7. Vendor requests (vendor `ctd`)

| Request | Answer |
| --- | --- |
| `GetRelayStatus` | as before, plus `managed` |
| `SetRelayServer`, `StartRelayPairing`, `DisconnectRelay`, `SetRelayProfile` (and `CancelRelayPairing` once it exists) | `{"ok": false, "error": "managed by Relay Pro"}` in supervised mode |
| `SendStreamToRelay` | section 6 |
| `GetSupervisedState` | `supervised`; in supervised mode also `collection`, `sendStream` (the last outcome, or "pending"/"done"), `sendStreamDone`, `outputs` (`landscape` and `vertical`: `{set, reason}`), `waitingForCamera` |

## 8. Tests

- `test/supervised` (CI "Relay Feed Tests", unit job: Linux, Windows, macOS): the environment, the token file and its
  backoff, the managed refusals, the profile choice, Send stream's targets (loopback SRT only, never RTMP; one output present and one null), the
  default-collection plan (feeds → scenes; never the program feeds) and the grid.
- `test/relay-feed`: `rf_use_rtsp`, `rf_rtsp_check`.
- `test/relay-feed/e2e/supervised-e2e.sh` (CI job in "Relay Feed Tests"): the real `src/multistream.c` with Relay
  Pro's environment against a stand-in for the internal link: a 401, the token file rewritten, the re-read, the
  profile from the environment, refusals, nothing secret logged or saved, the rtspReadUrl check, the first-run plan,
  Send stream's targets with the vertical `srtUrl` null (landscape set, vertical unset with its reason); then the
  engine plays the feed over RTSP/TCP from MediaMTX with the path's read password (a wrong one plays nothing, no
  password in any log).
- Not covered without OBS: building the collection in a live CTD OBS, and the Send stream's OBS side; those land in
  Relay Pro Max's end-to-end test in CI (contract "Done").
