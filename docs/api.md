# CTD OBS Plugin API

The plugin can be driven and read three ways:

| Way | For | How |
|---|---|---|
| **obs-websocket vendor `ctd`** | anything that already talks to OBS (CTD Live Studio, scripts, Stream Deck, an overlay) | `CallVendorRequest` with `vendorName: "ctd"`; events arrive as `VendorEvent` |
| **Webhook** | things that don't speak OBS WebSocket (a graphics server, a bot) | set a URL on a server profile (Feed servers…); events are POSTed as JSON |
| **CTD Relay** | CTD Live mobile, CTD Overlay and the rest of the CTD family | pair in Docks ▸ CTD Relay; events go to Relay's `/apps/{appId}/events` |

Every request answers with JSON. A request that can fail has `"ok": true|false`, and an `"error"` (or `"message"`) when it
did. `serverId` is a server profile id from `GetServers`; leave it out for the default profile.

## Calling a request

obs-websocket 5, from any client:

```json
{
  "op": 6,
  "d": {
    "requestType": "CallVendorRequest",
    "requestId": "1",
    "requestData": {
      "vendorName": "ctd",
      "requestType": "GetFeeds",
      "requestData": {}
    }
  }
}
```

The answer is in `d.responseData.responseData`. To receive the events, identify with the `Vendors` event subscription
(`eventSubscriptions` bit 9, value 512); they arrive as `VendorEvent` with `vendorName: "ctd"`, `eventType` and
`eventData`.

## Requests

### Servers and streams

**`GetServers`** — the server profiles. Secrets (passwords, tokens, the webhook URL) are never included.

```json
{"servers": [{"id": "srv-…", "name": "NAS (MediaMTX)", "host": "192.0.2.10", "srtPort": 8890,
  "apiUrl": "http://192.0.2.10:9997", "isDefault": true, "allowWrites": false}]}
```

**`GetStreams`** `{serverId?}` — the server's paths, from its poller (every 2 s). A poller that wasn't running yet (no
source uses the profile) starts, and its first look is waited for (up to 4 s).

```json
{"serverId": "srv-…", "status": "connected", "version": "v1.21.2", "latencyMs": 12,
 "streams": [{"name": "mob944", "live": true, "publisher": "srtConn", "remote": "10.0.0.7:51432",
   "tracks": "H264, MPEG-4 Audio", "bitrateKbps": 6120.5, "readers": 2, "rttMs": 38.2, "lossPercent": 0.1}]}
```

**`GetPublishUrl`** `{serverId?, path, protocol?}` — the URL a camera publishes `path` to. `protocol` is `srt` (default),
`rtmp` or `whip`; MediaMTX's default ports; no credentials added.

```json
{"ok": true, "url": "srt://192.0.2.10:8890?streamid=publish:mob944"}
```

**`KickPublisher`** `{serverId?, path}` — drops the camera publishing to `path` so it reconnects. Only on a profile with
"Allow CTD Relay · Feeds to change this MediaMTX".

```json
{"ok": true, "message": "Kicked the publisher of \"mob944\": the camera should reconnect."}
```

### Feeds (CTD Live sources)

**`GetFeeds`** — every CTD source, each as `GetFeed`'s `feed`. **`GetFeed`** `{sourceName}`:

```json
{"feed": {
  "sourceName": "mob944", "kind": "video", "serverId": "srv-…", "host": "192.0.2.10", "port": 8890, "path": "mob944",
  "state": "LIVE",
  "fps": 29.97, "width": 1920, "height": 1080, "videoCodec": "h264", "audioCodec": "aac", "sampleRate": 48000,
  "channels": 2, "decoder": "d3d12va", "decoderSetting": 0, "nominalFps": 29.97, "decodeMs": 1.8,
  "latenessMs": 24, "correctionPpm": -120, "latencyMs": 120, "reconnects": 0, "resyncs": 0, "autoFix": false,
  "peakDbLeft": -9.5, "peakDbRight": -9.8, "clippedPercent": 0.0, "frozenMs": 0,
  "audioChannels": 0, "fillGaps": true, "lockAudio": false, "rateOverride": 0, "videoOnly": false,
  "gapsFilled": 0, "gapMsFilled": 0, "audioLockPpm": 0,
  "videoDelayMs": 0, "audioDelayMs": 0, "videoDelaySetMs": 0, "audioDelaySetMs": 0, "videoDelayLimitMs": 4800,
  "delayMemoryMb": 0.0,
  "timecodeSource": 2, "timecodeLocked": true, "timecode": "10:12:44:07", "timecodeFps": 29.97, "timecodeDrop": true,
  "timecodeUserBits": 0, "timecodeLevelDb": -6.1, "timecodeErrors": 0.0, "timecodeDetectedChannel": 0,
  "syncGroup": "stage", "syncState": "locked", "syncOffsetMs": 182.4, "syncDelayMs": 182, "syncReference": false,
  "groupDelayMs": 182,
  "syncCheckState": "idle", "syncCheckOffsetMs": 0, "syncCheckPairs": 0}}
```

`state` is `CONNECTING`, `LIVE`, `STALLED`, `RECONNECTING`, `NO SIGNAL`, `DISCONNECTED` (not in an active scene, on
purpose) or `STOPPED`.

**`ReconnectFeed`** `{sourceName}` — drops the connection and dials again at once.

**`AddFeedToScene`** `{serverId?, path, sceneName?, sourceName?}` — a CTD Live Source for `path`, added to `sceneName`
(the current program scene by default) and fitted to the canvas.

```json
{"ok": true, "sourceName": "mob944 2"}
```

### Issues

**`GetIssues`** — the raised issues, newest first.

```json
{"issues": [{"id": "frozen-picture|mob944", "rule": "frozen-picture", "severity": "warning", "source": "mob944",
  "serverId": "srv-…", "path": "mob944", "title": "Frozen picture on mob944",
  "cause": "Frames keep arriving but the picture hasn't changed for 7 s: …", "firstSeen": 1761043200000,
  "lastSeen": 1761043207000, "appliedFix": false,
  "actions": [{"id": "kick", "label": "Kick the publisher so the camera reconnects"}]}]}
```

**`ApplyFix`** `{issueId, actionId}` — one of an issue's `actions`, or `undo` on an applied fix (those show with
`appliedFix: true`). `copy-url` answers with the `url` instead of copying it.

```json
{"ok": true, "message": "Raised mob944's SRT latency to 400 ms (was 120)"}
```

### Audio, delays and timecode

**`SetAudioRepair`** `{sourceName, channels?, fillGaps?, lockAudio?, rateOverride?, videoOnly?}` — only the fields
given change. `channels`: 0 stereo, 1 left on both, 2 right on both, 3 mono, 4 swap, 5 invert right. `rateOverride`: 0,
44100 or 48000. `videoOnly` reconnects the feed.

**`ResetAudio`** `{sourceName}` — rebuilds the audio decoder, video untouched.

**`SetDelays`** `{sourceName, videoMs?, audioMs?}` — 0 to 2000 each; applied smoothly, never as a jump on air.
(`SetDelay` is the same request.)

**`SetTimecodeInput`** `{sourceName, input}` — 0 none, 1 to 8 LTC on that audio channel (1 left, 2 right), 9 SEI
timecode in the video.

**`StartSyncCheck`** `{sourceName}` — a 10 s sync check while the sync clip plays in front of the camera; the answer
shows in `GetFeed` (`syncCheckState` `running` → `done` or `failed`, `syncCheckOffsetMs`: positive when the sound comes
after the picture). **`ApplySyncCheck`** `{sourceName}` sets the delays that undo it.

### Sync groups

**`GetSyncGroups`**:

```json
{"groups": [{"name": "stage", "mode": "align", "maxDelayMs": 1000, "fixedLatencyMs": 0,
  "members": [
    {"sourceName": "cam A", "state": "locked", "lost": false, "timecode": "10:12:44:07", "offsetMs": 0, "delayMs": 0,
     "reference": true},
    {"sourceName": "cam B", "state": "locked", "lost": false, "timecode": "10:12:44:12", "offsetMs": 182.4,
     "delayMs": 182, "reference": false}]}]}
```

A member's `state`: `no-timecode`, `measuring`, `locked`, `adjusting`, `freewheel` (lost its timecode) or `at-max`
(needs more than `maxDelayMs`); the last two are `lost`.

**`SetSyncGroup`** — `{sourceName, group}` puts a source in a group (`""` for none); `{group, mode?, maxDelayMs?,
fixedLatencyMs?, autoSync?}` changes a group's settings (`mode`: `align` or `fixed`; `maxDelayMs` up to 5000;
`autoSync` F6, off by default). Both can be in one request. A CTD Live or CTD Relay Feed source joins this way; any
other source with `AddSyncSource`.

**Timecode sync (CTD OBS F6, `docs/timecode-sync.md`)**. `GetSyncGroups` also gives, per group, `autoSync`, `live`
(an OBS output is active) and `pending` (members waiting for Sync all); per member `kind` (`timecode` or `local`),
`pendingDelayMs` (only while a new delay waits), `reason` (why it isn't measured: `local`, `by-hand`, `timecode-off`,
`no-timecode`, `relay-sees-none`, `relay-sees-sei`, `feed-offline`, or empty), and for a local member `nudgeMs` and
`atLimit`.

| Request | Fields | What |
|---|---|---|
| `SyncGroupNow` | `group` | Sync all: applies the group's waiting delays |
| `AddSyncSource` | `group`, `sourceName` | a local member: any source with a picture or sound that isn't a CTD source |
| `RemoveSyncSource` | `sourceName` | takes a local member out (its sync offset back, its "CTD sync delay" filter removed) |
| `NudgeSyncSource` | `sourceName`, `nudgeMs` | a local member's nudge, absolute, −5000 to 5000; applied at once |
| `GetFeedTiming` | | the last CTD Relay feed timing read: `status` (`idle`, `ok`, `not-connected`, `old-relay` (404 from a Relay before API 1.18), `no-scope` (403 `missing_scope`), `failed` (anything else, also 404 `unknown_profile`)), `profileId`, `enabled`, `feeds[]` (`id`, `name`, `online`, `measuring`, `transitMs`, `jitterMs`, `fps`, `sourceTimecode`) |

Each answers `{"ok": true}` or `{"ok": false, "error": "…"}` (`GetFeedTiming` answers its data).

### Scenes

**`GetProgramScenes`** — each canvas's program scene. `canvas` is `landscape` for OBS's main canvas, `vertical` for Aitum
Vertical's (a canvas taller than wide), otherwise the canvas's name.

```json
{"scenes": [{"canvas": "landscape", "scene": "Camera 1", "sceneUuid": "4b0c…",
             "scenes": [{"name": "Camera 1", "uuid": "4b0c…"}, {"name": "Camera 2", "uuid": "77aa…"}],
             "streaming": true, "outputs": [{"output": "main", "state": "live", "kind": "stream"},
                                            {"output": "record", "state": "stopped", "kind": "record"}]},
            {"canvas": "vertical", "scene": "Vertical Cam", "sceneUuid": "9e21…",
             "scenes": [{"name": "Vertical Cam", "uuid": "9e21…"}],
             "streaming": false, "outputs": [{"output": "vertical_canvas_stream", "state": "stopped", "kind": "stream"}]}]}
```

Each canvas carries `scenes`, its whole scene list (groups left out), so an app can offer every scene before OBS ever
switches to it. Past 80 scenes the list stops there and `scenesTruncated` is `true` (CTD Relay takes at most 8 KB per
event).

`outputs` are the canvas's streaming outputs, plus OBS's own recording (`record`), that have run since OBS started (an
output that has never run isn't listed: OBS keeps several idle ones). `state` is `live`, `reconnecting` or `stopped`;
`kind` is `stream` or `record`. `streaming` is `true` while any of its streams is `live` or `reconnecting`. Outputs are
read once a second; `OutputStateChanged` says when one changes, and an output removed while live (Aitum Vertical drops
a stream destination that way) is reported `stopped`. A multitrack stream (Twitch Enhanced Broadcasting) that also
carries the vertical canvas counts for the landscape canvas only.

### Vertical canvas (9:16) preview

For an app that previews the vertical canvas (Aitum Vertical, built into CTD OBS) next to the landscape multiview.
Everything here is read-only, and nothing renders until an app asks for a screenshot or a live scene.

| The app needs | Use |
|---|---|
| The vertical scene list and the scene on vertical program | `GetProgramScenes`: the entry with `"canvas": "vertical"` (`scene`, `sceneUuid`, `scenes`). No entry: CTD OBS has no vertical canvas (stock OBS without Aitum Vertical, or its canvas isn't set up), so hide the vertical tile. |
| To hear about a switch or a scene added, renamed or removed | `ProgramSceneChanged` with `canvas: "vertical"`. With `previous` it is a switch (a transition counts from its start); without, the canvas's scene list changed (a scene added, renamed or removed): take it as the new state, not as a cut. (CTD Relay's `obs.scene` also gets a periodic resend without `previous`.) |
| A picture of the vertical program, or of one vertical scene | obs-websocket's own **`GetSourceScreenshot`** with **`sourceUuid`** (the scene's `uuid`, or the program's `sceneUuid`) and the same `imageFormat` / `imageWidth` / `imageHeight` as the landscape tiles. The picture is the canvas's own shape (1080×1920 for a 1080×1920 canvas); ask for `imageHeight` only, or both sides at 9:16, so it isn't squashed. |
| Vertical scenes that keep running between screenshots | `KeepScenesLive` with `{"sceneUuid": …}` entries, in the same call (and the same `clientId`) as the landscape scenes. The limits are shared: 16 per client, **12 kept live at once over all clients and both canvases**. |
| Whether the vertical canvas is on air | `GetProgramScenes`: the vertical entry's `streaming` and `outputs`; then `OutputStateChanged` with `canvas: "vertical"`. |

Use **UUIDs, never names**, for vertical scenes: each canvas has its own names, so a vertical scene can share its name
with a landscape one, and obs-websocket's `sourceName` and `KeepScenesLive`'s `sceneName` only look in the landscape
canvas (a vertical name either isn't found or finds the landscape scene of that name). A UUID is unique across both,
and stays the same when a scene is renamed.

Apps don't switch vertical scenes: the vertical canvas is linked to the landscape one (Juan, 2026-12-16). Aitum
Vertical's own vendor (`aitum-vertical-canvas`) answers its `switch_scene` with an error in CTD OBS.

### CTD Relay connection (CTD OBS Web, F7)

The same steps as the CTD Relay dock, for CTD OBS Web on a headless CTD OBS Server (ctd-obs `docs/ctd/headless.md`).
No token ever leaves the plugin.

| Request | Fields | What |
|---|---|---|
| `GetRelayStatus` | | `link` (`disconnected`, `pairing`, `connected`, `error`), `message` (the dock's line), `server` (as typed), `pairingPending`, `pairingCode`, `approveUrl` (while pairing; only an `http(s)` link), `profileId`, `profileLocked`, `managed` (supervised by Relay Pro), `eventsLive`, `profiles[]` (`id`, `name`, `status`, `live`, `destinations`) |
| `SetRelayServer` | `server` | CTD Relay's address (`host:port`, a URL, or a full `…/api/v1` URL); changing it disconnects |
| `StartRelayPairing` | | asks CTD Relay for a pairing code; approve it in CTD Relay (`approveUrl`). Needs an address first |
| `DisconnectRelay` | | forgets the token |
| `SetRelayProfile` | `profileId` | this OBS's profile (connected, one of `profiles`, and not a pairing limited to one profile) |

Each changing request answers `{"ok": true}` or `{"ok": false, "error": "…"}`. Ask `GetRelayStatus` again (every 2 s
or so) to follow a pairing.

**Supervised by Relay Pro** (`CTD_OBS_SUPERVISED=1`, docs/supervised.md): the connection is Relay Pro's.
`GetRelayStatus` says `"managed": true`; `SetRelayServer`, `StartRelayPairing`, `DisconnectRelay` and
`SetRelayProfile` answer `{"ok": false, "error": "managed by Relay Pro"}`. Two more requests:

| Request | Fields | What |
|---|---|---|
| `SendStreamToRelay` | `start` (bool, optional) | OBS's main stream and the vertical canvas's "CTD Relay" output to the profile's own inputs over loopback SRT (Relay's `srtUrl`, never RTMP). Answers `ok`, `landscape` and `vertical` (`{set, server, reason}`: `server` is `srt://host:port` only; an output whose `srtUrl` Relay gives as null stays unset, with Relay's `srtUrlReason`), `note`, or `error` (Relay or OBS didn't answer). Without `start`: refused while streaming. `"start": true` is a person starting to send: a stop they made is forgotten and the outputs start by themselves again (an output already running is left as it is). docs/supervised.md, 6a. |
| `GetSupervisedState` | | `supervised`; when supervised, `collection` (the first-run scene collection: `pending`, `built: …`, `skipped: …`), `sendStream`, `sendStreamDone`, `outputs` (`landscape`, `vertical`: `{set, reason, state, paused_by_user, sending}`; `state` is `live`, `reconnecting`, `starting`, `stopped`, `unset` or `error`), `waitingForCamera` |

### Keeping multiview scenes live

OBS only runs a scene's sources while something shows it: Program, studio-mode Preview, OBS's Multiview or a projector.
A screenshot (`GetSourceScreenshot`) shows a scene for one frame only, so in an app's multiview the other scenes'
browser, game/window/display capture and "deactivate when not showing" camera sources hold their last frame. While an app
renews a lease, the plugin keeps the scenes it names showing, the way OBS's own Multiview does.

**`KeepScenesLive`** `{clientId, scenes, leaseSeconds?}` — keeps these scenes live for this client until the lease
ends. Renew it well inside the lease (CTD Live Studio: every 5 s with a 10 s lease); each call **replaces** the client's
set, so a scene left out is let go at once, and an empty `scenes` releases everything.

| Field | |
|---|---|
| `clientId` | the app's own id, 1 to 63 characters, the same on every renewal (e.g. a UUID made at launch) |
| `scenes` | `[{"sceneName": "Camera 2"}, {"sceneUuid": "77aa…"}, …]`: each an **object** (obs-websocket drops plain strings inside arrays on the way to a vendor). `sceneUuid` wins when both are given. Groups and sources other than scenes are refused |
| `leaseSeconds` | default 10, clamped to 3–30 |

```json
{"ok": true, "enabled": true, "clientId": "live-studio-3f1c…", "leaseSeconds": 10, "maxScenes": 16,
 "held": [{"sceneName": "Camera 2", "sceneUuid": "77aa…"}], "missing": [{"sceneName": "Old scene"}], "capped": 0}
```

At most `maxScenes` (16) scenes per client are kept; the rest are counted in `capped`. Scenes that don't exist are in
`missing`. With Settings ▸ CTD ▸ **Let CTD apps keep multiview scenes live** turned off (stock OBS: in the Tools menu) the answer is
`{"ok": false, "enabled": false, "error": "…"}`: show the tile as paused. Without the plugin, obs-websocket answers
`CallVendorRequest` with a failed request status (no vendor `ctd`, or no such request on an older plugin): same
fallback.

A client's scenes are let go when its lease runs out without a renewal (obs-websocket doesn't tell vendors that a
client disconnected, so this is how a vanished app is noticed), on `ReleaseScenesLive`, when a scene is removed or
renamed (it drops out of every lease; the next renewal by name picks the new one up), when the scene collection
changes, when the setting is turned off and when OBS closes. A scene several clients want is shown once.

Live scenes cost what they would on Program: more CPU and GPU, and their cameras stay active.

**`ReleaseScenesLive`** `{clientId}` — lets this client's scenes go now (call it when the multiview is hidden and on
disconnect).

```json
{"ok": true, "released": true}
```

**`GetKeepScenesLive`** — the setting, the limits and the leases.

```json
{"ok": true, "enabled": true, "maxScenes": 16, "leaseMinSeconds": 3, "leaseMaxSeconds": 30, "leaseDefaultSeconds": 10,
 "clients": [{"clientId": "live-studio-3f1c…", "expiresInSeconds": 7.4,
   "scenes": [{"sceneName": "Camera 2", "sceneUuid": "77aa…"}]}]}
```

### Properties schema (CTD OBS Web)

obs-websocket 5 hands out an object's settings, but not the Properties UI that describes them. Without that, a web page
can't build OBS's Properties windows. These requests give CTD OBS Web what OBS's own Properties windows use, for
inputs, filters, transitions, outputs, encoders and stream services. They run on obs-websocket's thread, as its own
`PressInputPropertiesButton` does.

**Selector.** Every request below names its object with `target` and one of these:

| `target` | an existing object | a new one (schema and defaults only) |
|---|---|---|
| `input` | `sourceName` | `kind` |
| `filter` | `sourceName` + `filterName` | `kind` |
| `transition` | `name` (one of the frontend's transitions) | `kind` |
| `output` | `name` | `kind` |
| `encoder` | `name`, or `outputName` (its video encoder; with `audioTrack` 0–5, that audio encoder) | `kind` |
| `service` | `name`; leave it out (and `kind`) for the current stream service | `kind` |

**`GetPropertiesSchema`** `{selector…, settings?}`. This builds the properties, applies the settings to them (modified
callbacks set visibility, enabled state and list items, as in OBS's window), then describes them. For a new object
(`kind`), `settings` is laid over the defaults first, so an Add Source dialog stays dynamic too.

```json
{"ok": true, "target": "input", "kind": "ffmpeg_source", "name": "Clip", "deferUpdate": false,
 "properties": [
   {"name": "is_local_file", "type": "bool", "description": "Local File", "longDescription": "", "visible": true, "enabled": true},
   {"name": "local_file", "type": "path", "description": "Local File", "longDescription": "", "visible": true, "enabled": true,
    "pathType": "file", "filter": "Media Files (*.mp4 *.ts *.mov);;All Files (*.*)", "defaultPath": ""},
   {"name": "buffering_mb", "type": "int", "description": "Network Buffering", "longDescription": "", "visible": false, "enabled": true,
    "min": 0, "max": 16, "step": 1, "suffix": " MB", "numberType": "slider"},
   {"name": "color_range", "type": "list", "description": "YUV Color Range", "longDescription": "", "visible": true, "enabled": true,
    "listType": "combo", "format": "int", "items": [{"name": "Auto", "value": 0, "enabled": true}, {"name": "Partial", "value": 1, "enabled": true}]}
 ],
 "settings": {"is_local_file": true, "local_file": "/media/clip.mp4", "buffering_mb": 2, "color_range": 0},
 "defaults": {"is_local_file": true, "buffering_mb": 2, "color_range": 0},
 "maskedKeys": [],
 "roots": [{"name": "config", "path": "/config"}, {"name": "media", "path": "/media"}]}
```

- `settings` is what the form shows: the defaults with the object's own values over them. `defaults` is what OBS's
  "Defaults" button restores.
- `deferUpdate` true: send changes on OK/Apply, not on every keystroke (OBS does the same).
- `roots`: the folders a path picker may open (see `ListDirectory`).
- **Secrets**: password text properties, and settings called `key`, `stream_key`, `password`, `passwd`, `passphrase`,
  `bearer_token`, `token` or `secret`, read as `"••••••••"` (8 × U+2022), or `""` when they are empty. They are listed
  in `maskedKeys` as `[{"name": "key"}]` (obs-websocket carries only objects inside arrays). Send the mask back unchanged
  and it means "leave as it is", so posting a whole form is safe. Only a stream key can be read, through
  `RevealStreamKey`.

**Property.** Every property has `name, type, description, longDescription` (the tooltip; may be `""`), `visible` and
`enabled`. Then, by `type`:

| `type` | more fields | value in `settings` |
|---|---|---|
| `bool` | | bool |
| `int` | `min, max, step, suffix, numberType`: `"scroller"` or `"slider"` | integer |
| `float` | the same as `int` (numbers may be fractional) | number |
| `text` | `textType`: `"default"`, `"password"`, `"multiline"` or `"info"`; `monospace`; for info, also `infoType` (`"normal"`, `"warning"`, `"error"`) and `wordWrap` | string. An info's text is its `description` |
| `path` | `pathType`: `"file"`, `"save"` or `"directory"`; `filter` (Qt style, `"Name (*.a *.b);;…"`); `defaultPath` | string |
| `list` | `listType`: `"combo"`, `"editable"` (combo you can type in) or `"radio"`; `format`: `"int"`, `"float"`, `"string"` or `"bool"`; `items: [{name, value, enabled}]` | the item's `value` |
| `color`, `color_alpha` | | integer `0xAABBGGRR` (OBS's order; `color` ignores alpha) |
| `button` | `buttonType`: `"default"` or `"url"`; `url` | none: see `PressPropertiesButton` |
| `font` | | `{face, style, size, flags}` (flags: 1 bold, 2 italic, 4 underline, 8 strikeout) |
| `editable_list` | `listType`: `"strings"`, `"files"` or `"files_and_urls"`; `filter`; `defaultPath` | `[{value, selected, hidden}]` |
| `frame_rate` | `options: [{name, description}]`, `ranges: [{min: {num, den}, max: {num, den}}]` | OBS's frame rate object |
| `group` | `groupType`: `"normal"` or `"checkable"`; `properties: [...]` (nested, same shape) | for a checkable group, a bool under the group's `name` |
| `invalid` | | skip it |

**`SetPropertiesSettings`** `{selector… (not kind), settings}`. This lays `settings` over the object's own
(`obs_source_update`, `obs_output_update`, `obs_encoder_update` or `obs_service_update`; the stream service is saved
too). It answers with the same fields as `GetPropertiesSchema`, read again after the update. Re-render the form from
the answer every time, because a change can show, hide or refill other properties. A `path` property's new value must
be inside the server's folders, when it has any (below):

```json
{"ok": false, "error": "local_file is outside the server's folders"}
```

**`PressPropertiesButton`** `{selector… (not kind), property}`. This clicks a button property (a "Refresh devices"
button, say). The answer has the same fields as `GetPropertiesSchema` read afresh, plus `refresh` (the button asked for
the form to be rebuilt). For a `url` button, nothing is clicked: the answer is `{"ok": true, "url": "…"}`, and the page
opens it, as OBS opens it in a browser.

**`GetKinds`** `{target, includeDeprecated?}`. These are the kinds that can be created, with OBS's display names. It
leaves out disabled source kinds and internal encoders, and deprecated ones unless asked for. Sources also have
`video` and `audio`; encoders have `codec` and `type` (`"video"` or `"audio"`).

```json
{"ok": true, "kinds": [{"kind": "obs_x264", "displayName": "x264", "deprecated": false, "codec": "h264", "type": "video"}]}
```

**`ListDirectory`** `{path?, filter?, dirsOnly?}`. This lists a folder for the page's file picker. Hidden files are
left out, folders come first, at most 2000 entries (`truncated` says when there were more). `filter` takes a path
property's filter (`"Media (*.mp4 *.ts);;All Files (*.*)"`) or bare patterns (`"*.png *.jpg"`); folders always show.
With no `path`, `entries` are the roots.

```json
{"ok": true, "path": "/media/clips", "parent": "/media",
 "roots": [{"name": "config", "path": "/config"}, {"name": "recordings", "path": "/recordings"}, {"name": "media", "path": "/media"}],
 "entries": [{"name": "intros", "path": "/media/clips/intros", "dir": true, "size": 0, "mtime": 1765862400},
             {"name": "a.mp4", "path": "/media/clips/a.mp4", "dir": false, "size": 1048576, "mtime": 1765862400}],
 "truncated": false}
```

`parent` is missing at a root. **The sandbox**: the roots are `CTD_ALLOWED_DIRS` (colon or semicolon separated) or
`/config:/recordings:/media`, and only those that exist count. A path must be absolute. Any `..` part is refused, and
so is a path that leaves the roots once symlinks resolve; entries that are symlinks out of the roots are not listed.
A path that doesn't exist yet (a file to save) is judged by its folder. Refused:
`{"ok": false, "error": "that folder is outside the server's folders"}`.

**`RevealStreamKey`** `{name?}`. This reads a stream service's key: `name`, or the current stream service. It is the
only way to read one (a WHIP service's bearer token counts). Each reveal is logged, without the key.

```json
{"ok": true, "key": "live_…"}
```

### Profiles and scene collections (CTD OBS Web)

obs-websocket 5 lists, creates, switches and removes profiles, and lists, creates and switches scene collections. These
fill in the rest of OBS's Profile and Scene Collection menus. They run on OBS's UI thread. A request that has to switch
profile or collection, even for a moment, is refused while OBS is streaming, recording, or running the replay buffer or
virtual camera: `{"ok": false, "error": "stop streaming, recording, the replay buffer and the virtual camera first"}`.
Names must be 1–255 bytes with no control characters. A new name that is taken is refused.

| Request | Fields | Notes |
|---|---|---|
| `RenameProfile` | `profileName, newProfileName` | As OBS does it: copied under the new name, then the old one is removed. Whichever profile was current stays current |
| `DuplicateProfile` | `profileName?` (default: the current one), `newProfileName`, `switchTo?` | The current profile stays current unless `switchTo` |
| `DeleteProfile` | `profileName` | Not the current profile |
| `ExportProfile` | `profileName, includeStreamKey?` | `{"files": {"basic.ini": "…", "service.json": "…", "streamEncoder.json": "…", "recordEncoder.json": "…"}}` (the files that exist). The stream key reads as the mask unless `includeStreamKey` (logged) |
| `ImportProfile` | `profileName, files` | `files` as `ExportProfile` gives them; `basic.ini` is required, and nothing else is written. A masked key is left empty |
| `RenameSceneCollection` | `sceneCollectionName, newSceneCollectionName` | Needs CTD OBS's frontend hook (below) |
| `DuplicateSceneCollection` | `sceneCollectionName, newSceneCollectionName` | The current collection stays current |
| `DeleteSceneCollection` | `sceneCollectionName` | Not the current one. Needs CTD OBS's frontend hook (below) |
| `ExportSceneCollection` | `sceneCollectionName` | `{"json": "…"}`: the collection file, as OBS's Export writes it |
| `ImportSceneCollection` | `sceneCollectionName, json` | `json` as `ExportSceneCollection` gives it (up to 64 MB). The current collection stays current |

They answer `{"ok": true, "profileName": "…"}` or `{"ok": true, "sceneCollectionName": "…"}`. obs-websocket's own
`CurrentProfileChanged`, `ProfileListChanged` and the scene collection events follow, as when OBS's menus are used.

OBS's frontend API can't rename or remove a scene collection. CTD OBS provides it on libobs's global proc handler:
`ctd_scene_collection_rename(in string name, in string new_name, out bool success, out string error)` and
`ctd_scene_collection_remove(in string name, out bool success, out string error)`. On a CTD OBS without them, these
two answer `{"ok": false, "error": "this CTD OBS can't do that yet (it needs CTD OBS's scene collection hooks)"}`.

### More of OBS (CTD OBS Web)

These cover the rest of what OBS's windows can do and obs-websocket 5 can't. Every one checks its input before it
changes anything, and answers `{"ok": false, "error": "…"}` when it refuses.

**`GetCapabilities`** lists the `ctd` requests this plugin registered and the CTD OBS frontend hooks this OBS has (see
the end of this section). A page can show an action only when it will work:

```json
{"ok": true, "requests": [{"name": "GetServers"}, {"name": "GetPropertiesSchema"}],
 "hooks": {"sceneCollectionRename": false, "sceneCollectionRemove": false, "resetOutputs": false, "sceneReorder": false,
           "transitionAdd": false, "transitionRemove": false, "transitionRename": false}}
```

**`GetInputMono`** `{inputName}` → `{"ok": true, "mono": false}`. **`SetInputMono`** `{inputName, mono}` sets OBS's
"Mono" flag (Advanced Audio Properties). When the flag changes, it emits the event `InputMonoChanged`
`{inputName, mono}`. Only inputs that have audio qualify.

**`GetSourceCaps`** `{sourceName}` describes a source from its output flags:

```json
{"ok": true, "kind": "ffmpeg_source", "displayName": "Media Source", "type": "input", "video": true, "audio": true,
 "async": true, "composite": false, "interactive": false, "deprecated": false, "hasProperties": true, "mono": false}
```

`type` is `input`, `filter`, `transition` or `scene`.

**`GetSceneItemOptions`** `{sceneName, sceneItemId}` returns a scene item's settings that obs-websocket 5 lacks.
`sceneName` may also be a group.

```json
{"ok": true,
 "showTransition": {"kind": "fade_transition", "duration": 300, "settings": {}},
 "hideTransition": {"kind": "", "duration": 300},
 "scaleFilter": "disable", "blendingMethod": "default",
 "colorTag": {"preset": 0, "color": ""}}
```

**`GetSceneItemOptionsList`** `{sceneName}` returns the same fields for every item of a scene or group, in one call:
`{"ok": true, "items": [{"sceneItemId": 3, "sourceName": "Camera", "showTransition": {…}, …}]}`.

**`SetSceneItemOptions`** `{sceneName, sceneItemId, showTransition?, hideTransition?, scaleFilter?, blendingMethod?,
colorTag?}` changes only the fields given. Every field is checked before any is applied. It answers like
`GetSceneItemOptions`.

- `showTransition` / `hideTransition`: `{kind?, duration?, settings?}`.
  - `kind` is a transition kind from `GetKinds {target: "transition"}`; `""` removes the transition.
  - `duration` is 0–60000 ms.
  - `settings` without `kind` updates the existing transition. Get the form with
    `GetPropertiesSchema {target: "transition", kind}`.
- `scaleFilter`: `disable`, `point`, `bicubic`, `bilinear`, `lanczos` or `area`.
- `blendingMethod`: `default` or `srgb_off`. The blend mode itself is obs-websocket's `SetSceneItemBlendMode`.
- `colorTag`: `{preset, color?}`. `preset` is 0 (none), 1 (a custom `color`, given as `"#rrggbb"`) or 2–9 (OBS's eight
  colours). These are the colours OBS's source list shows.

**`GetSourceDeinterlace`** `{sourceName}` → `{"ok": true, "mode": "disable", "fieldOrder": "top"}`.
**`SetSourceDeinterlace`** `{sourceName, mode?, fieldOrder?}` sets them.
- `mode`: `disable`, `discard`, `retro`, `blend`, `blend_2x`, `linear`, `linear_2x`, `yadif` or `yadif_2x`.
- `fieldOrder`: `top` or `bottom`.
- Only media and capture-device sources qualify (async video).

**`CreateGroup`** `{sceneName, groupName, sceneItemIds?: [{sceneItemId}]}` moves up to 256 items of a scene into a new
group, in place, and returns `{"ok": true, "sceneItemId": 12}`. With no items it makes an empty group. `sceneItemIds`
holds objects, because obs-websocket drops plain numbers inside arrays on the way to a vendor. These are refused:
- an item that is already a group (OBS can't nest groups);
- an item listed twice;
- a name that is already taken.

**`UngroupSceneItem`** `{sceneName, sceneItemId}` puts a group's items back into the scene and removes the group.

**`GetMissingFiles`** lists the files the scene collection's sources point at that aren't there (OBS's Missing Files):
`{"ok": true, "files": [{"sourceName": "Intro", "kind": "ffmpeg_source", "path": "/media/intro.mp4"}]}`. Fix one with
`SetPropertiesSettings` on that source.

**`GetCurrentLog`** `{maxBytes?}` returns the end of the newest log file, starting on a whole line. `maxBytes` is
1024–1048576; the default is 262144.
```json
{"ok": true, "fileName": "2026-12-16 05-30-00.txt", "text": "…", "truncated": true}
```
Every occurrence of these values is replaced with `[redacted]`: the stream service's key, password, bearer token and
SRT passphrase, and obs-websocket's password.

**`GetGlobalConfig`** `{items?: [{section, name}]}` and **`SetGlobalConfig`** `{items: [{section, name, value}]}` read
and write values from OBS's user settings (Settings ▸ General). They are limited to this allowlist in section
`BasicWindow`:
- `WarnBeforeStartingStream`, `WarnBeforeStoppingStream`, `WarnBeforeStoppingRecord`
- `RecordWhenStreaming`, `KeepRecordingWhenStreamStops`
- `TransitionOnDoubleClick`, `SwapScenesMode`, `SceneDuplicationMode`, `EditPropertiesMode`, `StudioPortraitLayout`
- `SnappingEnabled`, `ScreenSnapping`, `SourceSnapping`, `CenterSnapping`, `SnapDistance` (a number, 1–100)
- `OverflowHidden`

All are booleans except `SnapDistance`. Without `items`, `GetGlobalConfig` returns all of them. Both answer
`{"ok": true, "items": [{section, name, value, restartNeeded}]}`. `restartNeeded` marks the ones OBS reads only when it
starts or when its own Settings window applies.

**Encoders in Advanced output mode.** `SetPropertiesSettings` on the encoder of `adv_stream` or `adv_file_output`
(`{target: "encoder", outputName: "adv_stream"}`) also writes the profile's `streamEncoder.json` or
`recordEncoder.json`, as OBS's Settings window does. The answer then has `"persisted": "streamEncoder.json"`.

**`SetPropertiesSettings` extras.**
- `replace: true` first clears the object's own settings. This is OBS's Defaults button, or reverting on Cancel.
  Secrets sent back masked are kept.
- A key whose value is `null`, or that is named in `remove: [{name}]`, goes back to its default.
- **Cancel, exactly.** Open the dialog with `GetPropertiesSchema {…, beginEdit: true}`. The answer then has `editId`, and
  the server keeps the object's settings as they were, secrets included. On Cancel, send `SetPropertiesSettings {…,
  revertEdit: "<editId>"}` (no `settings` needed): the object goes back to that snapshot and the answer has
  `"reverted": true`. On OK, send `endEdit: "<editId>"` with the last change, or on its own with `settings: {}`, to let
  the snapshot go. A snapshot reverts only the object it was taken from. Unused snapshots expire after 30 minutes;
  at most 32 are kept, and the oldest goes first.
- Kind mode (`kind` plus `settings`, nothing applied) works for every target. Use it to refresh a `deferUpdate` form
  while it is being edited. Every schema answer has `kind`.
- `frame_rate` values are OBS's objects: `{"option": "<name>"}` for a preset or `{"numerator": n, "denominator": d}`.

Schema answers also carry `displayName`, the kind's name in OBS. `GetKinds` gives sources `async` too.

**Through CTD OBS frontend hooks.** OBS's frontend API has no call for these, so CTD OBS provides them as procs on
libobs's global proc handler. They run on OBS's UI thread. Until CTD OBS has them, each answers
`{"ok": false, "error": "this CTD OBS can't do that yet (it needs a CTD OBS frontend hook)"}`, and `GetCapabilities`
shows them as false.

| Request | Fields | CTD OBS proc |
|---|---|---|
| `ResetOutputs` | (refused while streaming, recording, or running the replay buffer or virtual camera) | `ctd_reset_outputs(out bool success, out string error)` |
| `SetSceneIndex` | `sceneName, index` (0 is the top) | `ctd_scene_set_index(in string name, in int index, out bool success, out string error)` |
| `AddTransition` | `kind, name, settings?` | `ctd_transition_add(in string kind, in string name, in string settings /* JSON */, out bool success, out string error)` |
| `RemoveTransition` | `name` | `ctd_transition_remove(in string name, out bool success, out string error)` |
| `RenameTransition` | `name, newName` | `ctd_transition_rename(in string name, in string new_name, out bool success, out string error)` |
| `RenameSceneCollection` | see above | `ctd_scene_collection_rename(…)` |
| `DeleteSceneCollection` | see above | `ctd_scene_collection_remove(…)` |

CTD OBS also registers `ctd_frontend_hooks(out string names)`. `names` lists the hooks it has, comma separated
(`"ctd_reset_outputs,ctd_scene_set_index"`); `GetCapabilities` reads it.

## Events

| Event | When | Data |
|---|---|---|
| `FeedStateChanged` | a CTD source's state changes | `sourceName`, `path`, `serverId`, `state`, `previous` |
| `IssueRaised`, `IssueCleared` | an issue is raised, or has been gone for 10 s | `GetIssues`'s fields, plus, for an issue about one source, `onProgram` (it is visible on the program scene) and `scene` (that scene) |
| `FailoverTriggered` | the plugin switched program away from a dead feed, or back ([failover.md](failover.md)) | `canvas` (`landscape`), `from`, `to`, `source`, `reason` (`signal-lost`, `color-bars`, `image-match`, `frozen-picture`; empty for a return), `mode` (`target`, `list`, `return`), `title` |
| `SyncStatusChanged` | a sync group member's state changes | `group`, `sourceName`, `state`, `previous`, `lost`, `offsetMs`, `delayMs`, `pendingDelayMs` (only while a new delay waits for Sync all) |
| `ProgramSceneChanged` | a canvas's program scene changes (within 100 ms; a transition counts from its start), or its scene list changes (no `previous`) | `canvas`, `scene`, `sceneUuid`, `previous`, `atMs`, `scenes` (the canvas's whole list) |
| `OutputStateChanged` | a stream or OBS's recording goes live, reconnects or stops (within 1 s) | `output` (`main`, `record`, or the output's name, e.g. `vertical_canvas_stream` for Aitum Vertical's), `canvas` (`landscape`, `vertical`, …; missing if none matched), `state` (`live`, `reconnecting`, `stopped`), `previous`, `error` (why it stopped, when OBS says) |
| `InputMonoChanged` | `SetInputMono` changed an input's Mono flag | `inputName`, `mono` |

```json
{"eventType": "FeedStateChanged",
 "eventData": {"sourceName": "mob944", "path": "mob944", "serverId": "srv-…", "state": "STALLED", "previous": "LIVE"}}
```

## Webhook

Set **Webhook URL** on a server profile. The events above are POSTed to it as:

```json
{"source": "ctd-obs-plugin", "type": "FeedStateChanged", "timeMs": 1761043200000,
 "data": {"sourceName": "mob944", "path": "mob944", "serverId": "srv-…", "state": "STALLED", "previous": "LIVE"}}
```

An event with a `serverId` goes to that profile's webhook only; the others (scene changes, sync groups) go to every
profile's. One background thread sends them in order with a 1 s timeout each. Fire and forget: nothing is retried, a
failing webhook is logged once a minute (never its URL, which may carry a token), past 200 waiting the oldest are
dropped, and playback is never affected.

## CTD Relay events (API v1.4)

With the CTD Relay dock paired (and "Send OBS events" granted), the plugin also posts to CTD Relay, which passes them
on to its other apps:

| Event | When | Data |
|---|---|---|
| `obs.feed.state` | a CTD source's state changes | `source` {`name`, `path`, `server`}, `state`, `previous`, `gapMs` (back live after a gap) |
| `obs.feed.stats` | every 5 s while LIVE | `source`, `fps`, `width`, `height`, `latenessMs`, `resyncs`, `reconnects`, `decoder` |
| `obs.output` | the main stream, the recording or another streaming output (Aitum Vertical's) changes | `output`, `canvas`, `state` (`live`, `reconnecting`, `stopped`), `error` |
| `obs.scene` | a canvas's program scene changes; its scene list changes; everything again every minute | `canvas`, `scene`, `sceneUuid`, `previous` (on a change of scene only), `atMs`, `scenes` [{`name`, `uuid`}] |
| `obs.issue.raised`, `obs.issue.cleared` | as `IssueRaised`, `IssueCleared` | the same (`onProgram` / `scene`: Relay API 1.12) |
| `obs.failover` | as `FailoverTriggered` (Relay API 1.12; sent at once) | the same |
| `obs.sync.status` | as `SyncStatusChanged` | the same |

Events wait in a small queue while CTD Relay is away and never affect playback.
