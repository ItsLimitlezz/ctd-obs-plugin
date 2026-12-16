# Timecode sync: lining up every feed (CTD OBS F6)

CTD OBS lines up its feeds with one another, and with the local sources that have no timecode, so the same moment
is on screen and in the mix together. The producer sees how far apart each source is, can **Sync all** in one click,
and can nudge any local source by hand. Delays come from what OBS already has (a source's delay buffer, its audio
sync offset, a delay filter), never from re-encoding.

This builds on the plugin's **sync groups** (SPEC S9 to S15), which already align CTD Live sources by their timecode.
F6 adds three things to them:

1. more sources that can be measured: the **CTD Relay Feed** source joins groups, and SEI timecode is also read in the
   plain-text form CTD Relay reads (§19.4 of Relay's API);
2. **local members**: any other OBS source (an audio input, a capture device, a screen capture, a media or browser
   source) can be put in a group, and is delayed with it;
3. **hold while live**: nothing changes on its own while OBS is live unless the producer turns **Auto-sync** on
   (off by default). Changes wait until the producer presses **Sync all**.

It also shows CTD Relay's **feed timing** (API §19, v1.18), read-only, so the producer can see each Relay feed's
transit, jitter and whether it carries a timecode, and why a source can't be measured.

## What can be measured, and how

| Member | Measured by | Delayed with | Notes |
|---|---|---|---|
| **CTD Live source** (SRT from MediaMTX / Relay) | its timecode: LTC on an audio channel, or SEI | the engine's group delay (S14), ramped | as before (S9 to S13) |
| **CTD Relay Feed source** (HLS from Relay) | its timecode: SEI (fMP4 keeps the SEI) | the same engine's group delay | **new**. Setting: Timecode (None / SEI) and Sync group |
| **Local member** (any other source with video or audio) | can't be: no timecode | its audio sync offset + a delay filter CTD adds | **new**. Placed on the group's real-time line, plus a nudge (below) |

**SEI timecode** (Timecode input "SEI") now accepts either form, whichever a picture carries:

- SMPTE 12M picture timing / HEVC time code (as before, decoded by FFmpeg);
- **user data unregistered** (SEI payload type 5): a 16-byte UUID followed by ASCII `HH:MM:SS:FF` (`;` before the
  frames for drop frame, `.` read as `:`), the first one found in its first 256 bytes. This is exactly what CTD Relay
  reads (§19.4), and what FFmpeg's `h264_metadata=sei_user_data=…` writes.

Feeds without a timecode can't be measured from their pictures. CTD Relay can't measure them either: it only knows
when a frame reached it, not when the camera took it (§19.5). The plugin says so instead of guessing.

### Local members: the real-time line

A local source is live: what it shows happened now. A remote feed shows what happened some time ago. To line them up,
the local source is delayed by how far behind real time the group plays:

| Group mode | Local member's delay |
|---|---|
| **Fixed latency N** (every member shown at time of day − N) | `N + nudge` |
| **Align to slowest**, the reference's timecode is **time of day** (within 10 s of this computer's clock) | `how far the reference is behind the clock + nudge` |
| **Align to slowest**, timecode not time of day, or no timecode member locked | `nudge` only; the dock says "set by hand: the group's timecode isn't time of day" |

The real-time line is **steadied** like a CTD member's delay (S11): a median over 5 s, and it only moves after it has
been more than half a frame away for 2 s, because OBS's delay filters start their buffer over on every change.

The **nudge** is per source, −5000 to +5000 ms, in steps of one frame (from OBS's frame rate) or 10 ms for audio-only
sources; the result is held between 0 and the group's max delay. Fine-tune by eye or a clap and the nudge is kept.

How the delay is applied (never by re-encoding):

- **Sound:** the source's own **sync offset** (Advanced Audio Properties). CTD keeps the offset the user had as the
  base, adds the group delay to it, and puts the base back when the source leaves the group. The base is saved in
  `sync-groups.json`, so quitting OBS (or a crash) doesn't lose it: the offset and the filter are saved with the scene
  collection, and the next start carries on from them.
- **Picture:** a filter CTD adds and names **"CTD sync delay"**: OBS's *Video Delay (Async)* on a source with async
  video (capture devices, media, CTD sources), up to 20 000 ms; OBS's *Render Delay* on any other video source (screen
  capture, browser, images), which OBS limits to 500 ms. A delay past what the filter allows is held at its limit and
  the member shows "at max". The filter is removed when the source leaves the group.

## Hold while live, Auto-sync and Sync all

- **Live** = any OBS output is active: streaming, recording, the replay buffer, the virtual camera, the vertical
  canvas's outputs.
- Each group has **Auto-sync**, **off by default** and saved per group.
- A member's new delay (a first lock, a drift the controller corrects, a nudge, the group's real-time line moving) is
  applied **at once when nothing is live**, as before.
- **While live, with Auto-sync off**, it is **held**: the member keeps the delay it has, and the dock shows the new
  one as pending ("→ 380 ms"). **Sync all** applies every pending delay in the group once; CTD sources ramp to theirs
  (S11), local members move at once.
- **With Auto-sync on**, changes apply while live too: CTD sources ramp (S11, a first lock may jump), local members
  move at once.
- A nudge is the producer asking: it applies at once, live or not.
- Joining or leaving a group is also the producer asking: a source that leaves drops its group delay at once. A
  source that joins while live waits like any other change (Auto-sync off) until Sync all.
- Nothing here ever touches the timing of OBS's own stream or recording output, and CTD Relay is only read.

## CTD Relay feed timing (read-only)

- `GET /api/v1/profiles/{id}/timing` (`status:read`, already in the plugin's scopes), every 2 s, only **while there is
  interest**: the Feeds dock's sync panel is shown, or a group member plays a feed from this profile. Calling it is
  what makes Relay measure (§19.1); with no interest the plugin asks nothing, and Relay's readers stop after 30 s.
- Shown per Relay feed: online, measuring, transit, jitter, fps, the source timecode Relay sees.
- A member is matched to a Relay feed by what it plays: a CTD Relay Feed source by its `feed` setting; a CTD Live
  source by its MediaMTX path (`guest/<slot>` for an extra feed; a last path segment of `landscape` or `vertical` for
  the profile's own feeds).
- Used for the **reason** a member can't be measured: "Relay sees no timecode in this feed either", or "Relay sees
  timecode 18:33:19:21 in this feed: set this source's Timecode to SEI".
- **Degrades cleanly:** not paired: nothing is asked and the panel says "Connect to CTD Relay to see feed timing";
  a Relay before 1.18 (404, unless its problem code is `unknown_profile`: that profile went away, and shows as a
  failed read): "This CTD Relay doesn't report feed timing (needs API 1.18)"; `enabled: false`: "Feed
  timing is off on this CTD Relay"; `403 missing_scope`: "This connection may not read CTD Relay's status
  (status:read)" (pair again, or ask for it from the CTD Relay dock). Works the same with
  CTD Relay and Relay Pro (same API).

## The dock

The **CTD Relay · Feeds** dock's sync panel (S15), extended:

- Each group: state, mode, max delay, **Auto-sync** (a checkbox), **Sync all** (with the number pending; enabled
  only when something is pending), **Add source…** (a menu of the scene collection's other sources with video or
  audio), **Remove** (the selected local member).
- Each member: name and kind (timecode / local), state, or the reason it can't be measured; its timecode; its
  offset to the reference; the delay applied, and "→ N ms" while one is pending. A selected local member shows
  **−** and **+** (one frame, or 10 ms) and its nudge.
- Below, **Feed timing from CTD Relay** for the dock's profile: one row per feed (online, transit, jitter, fps,
  timecode), or the reason it isn't shown.

## obs-websocket (vendor `ctd-live-source`)

| Request | What |
|---|---|
| `GetSyncGroups` | as before, plus per group `autoSync` and `live`; per member `kind` (`timecode`/`local`), `pendingDelayMs` (or null), `nudgeMs`, `reason` |
| `SetSyncGroup` | as before, plus `autoSync` (bool) |
| `SyncGroupNow {group}` | Sync all: applies the group's pending delays |
| `AddSyncSource {group, sourceName}` | a local member (not a CTD source: those join with their own Sync group setting) |
| `RemoveSyncSource {sourceName}` | takes a local member out (puts its sync offset back, removes the filter) |
| `NudgeSyncSource {sourceName, nudgeMs}` | a local member's nudge, absolute |
| `GetFeedTiming` | the last feed timing read from CTD Relay, or why there is none |

`SyncStatusChanged` gains `pendingDelayMs` (present only while a new delay waits).

## Limits

- A group holds 16 CTD members and 16 local members, and there are at most 16 groups; adding past that is refused
  with the reason. The max delay is 5000 ms (S12); a Render Delay filter is limited to 500 ms by OBS.
- A CTD Relay Feed source in a group gets a 1 GB pacing queue (256 MB otherwise) so the group delay fits: about 5 s of
  1080p30. Past what fits, the engine holds the picture at the limit.
- While a source is a local member, CTD owns its sync offset: a change made by hand in Advanced Audio Properties is
  overwritten, and when it leaves, the offset it had before joining comes back. Use the nudge instead.
- Timecode members are CTD sources (they read the timecode themselves). Local members are never measured.
- Feeds without a timecode can't be lined up automatically: Relay knows when they arrived, not when they were
  taken. A group-wide clap (S16's sync clip shown to every camera and microphone at once) is the way to measure them,
  and is not in this version.
- Delays are added, never taken away: the earliest source can't be shown sooner.

## Code

| File | What |
|---|---|
| `src/sync/sync-plan.{c,h}` | Pure C: hold/apply decisions, a local member's delay, the time-of-day test, the delay filter's limits, Relay timing parsing and feed matching |
| `src/engine/tc-text.{c,h}` | Pure C: the plain-text SEI timecode |
| `src/engine/engine.c` | SEI input also reads user data unregistered |
| `src/obs/sync-groups.c` | Hold while live, Auto-sync, Sync all, local members (filters, sync offset), timing interest |
| `src/obs/relay-feed-source.c` | Timecode and Sync group settings; `get_sync` / `set_sync` |
| `src/multistream.c` | The timing poll |
| `src/obs/ws-vendor.c`, `src/ui/feeds-dock.cpp` | The requests and the dock |

## Tests

- **Unit** (`test/sync`, Windows, macOS, Linux): the text timecode parser; hold/apply in every case (live or not,
  Auto-sync on or off, Sync all, nudges, joins and leaves); the local delay in each mode; the time-of-day test
  across midnight; filter limits; Relay timing parsing (every field, nulls, `enabled: false`) and feed matching.
- **End to end** (`test/scenarios.sh`, Docker, MediaMTX, the real engine through `ctd-live-probe --group`):
  - **T22**: three feeds whose H.264 carries a **plain-text SEI** time-of-day timecode, arriving 0, 180 and 420 ms
    apart, lock within 10 s and stay within one frame;
  - **T23**: hold while live: a group locks, goes live, one feed's delay changes, and nothing is applied until Sync
    all; then it settles within a frame;
  - T18 and T19 (LTC) run in CI as well.
- **On a real machine:** the checklist in the hub (`team/tasks/lucia.md`, 2026-12-16).
