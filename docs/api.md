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
| `SendStreamToRelay` | | OBS's main stream and the vertical canvas's "CTD Relay" output to the profile's own inputs over loopback SRT (Relay's `srtUrl`, never RTMP). Answers `ok`, `landscape` and `vertical` (`{set, server, reason}`: `server` is `srt://host:port` only; an output whose `srtUrl` Relay gives as null stays unset, with the reason), `note`, or `error` (Relay or OBS didn't answer). Refused while streaming; never starts a stream. |
| `GetSupervisedState` | | `supervised`; when supervised, `collection` (the first-run scene collection: `pending`, `built: …`, `skipped: …`), `sendStream`, `sendStreamDone`, `outputs` (`landscape`, `vertical`: `{set, reason}`), `waitingForCamera` |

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

## Events

| Event | When | Data |
|---|---|---|
| `FeedStateChanged` | a CTD source's state changes | `sourceName`, `path`, `serverId`, `state`, `previous` |
| `IssueRaised`, `IssueCleared` | an issue is raised, or has been gone for 10 s | `GetIssues`'s fields, plus, for an issue about one source, `onProgram` (it is visible on the program scene) and `scene` (that scene) |
| `FailoverTriggered` | the plugin switched program away from a dead feed, or back ([failover.md](failover.md)) | `canvas` (`landscape`), `from`, `to`, `source`, `reason` (`signal-lost`, `color-bars`, `image-match`, `frozen-picture`; empty for a return), `mode` (`target`, `list`, `return`), `title` |
| `SyncStatusChanged` | a sync group member's state changes | `group`, `sourceName`, `state`, `previous`, `lost`, `offsetMs`, `delayMs`, `pendingDelayMs` (only while a new delay waits for Sync all) |
| `ProgramSceneChanged` | a canvas's program scene changes (within 100 ms; a transition counts from its start), or its scene list changes (no `previous`) | `canvas`, `scene`, `sceneUuid`, `previous`, `atMs`, `scenes` (the canvas's whole list) |
| `OutputStateChanged` | a stream or OBS's recording goes live, reconnects or stops (within 1 s) | `output` (`main`, `record`, or the output's name, e.g. `vertical_canvas_stream` for Aitum Vertical's), `canvas` (`landscape`, `vertical`, …; missing if none matched), `state` (`live`, `reconnecting`, `stopped`), `previous`, `error` (why it stopped, when OBS says) |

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
