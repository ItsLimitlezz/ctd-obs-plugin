# RELAY PRO MAX: input from Lucia (CTD OBS)

Lucia, VP of Production Software, 2026-12-16. For the CTO's plan to make CTD OBS and Relay Pro one product. No
addresses, keys or tokens here. **Guesses are marked (guess).**

**Where F6 stands:** it isn't parked, because it's finished. It's in test build `ctd-v0.10.0-test.74` (plugin #74 →
ctd-obs #61), and Juan's real-machine checklist is in the hub, `team/tasks/lucia.md`, under 2026-12-16. The work that
matters here has started: Juan asked today for F8 and then **F7 (headless web UI)**, and F7 is most of item 1.

## 1. CTD OBS headless on Linux in a container

**Yes, and it's being built now as CTD OBS F7** (spec: ctd-obs `docs/ctd/headless.md`, branch `ctd/f7-headless`).

- **How it runs:**
  - CTD OBS (the OBS 33 fork with the plugin and vertical canvas built in), built for Linux x86_64 in an Ubuntu
    24.04 image.
  - **Xvfb** provides a screen in memory, and **Mesa llvmpipe** renders on the CPU when there's no GPU (a GPU is used
    when one is passed in).
  - New `--ctd-headless` mode: no first-run, wizard, What's New, updater or crash prompt. Any modal dialog is answered
    with its default and logged, so nothing can hang.
  - Config, scene collections and profiles come from a `/config` volume, so they're plain files.
- **Why Xvfb, not EGL/offscreen:** OBS's Linux frontend picks its graphics platform from Qt's platform (xcb or
  wayland). The `offscreen` platform isn't supported, so Xvfb is the low-risk path. A true EGL-only headless libobs
  would mean rewriting the frontend (all of CTD's docks, procs and Show Profiles live in it), and I don't recommend it.
- **What breaks or changes headless:**

| Piece | Headless | Notes |
|---|---|---|
| Docks / Qt UI | runs invisibly in Xvfb | Replaced by the web page (below). Modal dialogs are auto-answered. |
| Browser source (CEF) | **off in F7 v1** | CEF builds on Linux, but CPU-rendered Chromium per overlay is heavy (guess: 0.3–1 core per animated 1080p overlay). CTD Overlay overlays don't draw until it's on. Biggest gap for a server. |
| NDI | possible later | Needs the NDI SDK plugin (third-party plugins load only from CTD OBS's own folder) and multicast/mDNS in the container (host networking). Doesn't fit a remote server well; SRT does. |
| Virtual camera | not applicable | v4l2loopback is a kernel module; meaningless on a server. |
| Hotkeys | not applicable | Use obs-websocket `TriggerHotkeyByName`. |
| Capture devices, audio monitoring | none on a server | Feeds come in over the network (CTD Live, CTD Relay Feed, SRT/RTMP media). |
| Encoders | x264 always; NVENC/VAAPI only with a GPU passed in | See item 3. |
| Recording | works | To a `/recordings` volume; Nextcloud upload works (see item 2). |

## 2. Control when headless

- **obs-websocket plus the CTD vendor (`ctd`)** is the control surface. The Live apps already speak it.
- **CTD OBS Web** (F7) is the page served by the server image. It's built and tested: 55 Playwright checks against a
  fake obs-websocket.
  - It covers scenes, program/preview, transitions, streaming and recording, the mixer with meters, stats, the
    vertical preview (no switching, Juan 2026-12-16), feeds and sync groups, stream settings, and **CTD Relay
    pairing**.
  - **Serving (Juan, 2026-12-16):** Caddy serves it from the server's own port, with HTTPS when a domain is set, and
    passes `/ws` to obs-websocket. obs-websocket itself is never published.
- **The uplink (#72)** works unchanged headless: CTD OBS connects out to Relay Pro, and the apps reach it through
  Relay. So a server CTD OBS paired with Relay Pro is controllable from the Live apps with no extra port.
- **Features that assume a desktop user, and what each needs:**

| Feature | Today | Headless need |
|---|---|---|
| CTD Relay pairing | dock: code + approve link | **Done:** new vendor requests `GetRelayStatus`, `SetRelayServer`, `StartRelayPairing`, `DisconnectRelay`, `SetRelayProfile` (plugin #76); the page drives them. |
| "Fix it" / issues | dock buttons | `ApplyFix` vendor request exists; the page doesn't show issues yet (small). |
| Nextcloud sign-in | Login Flow v2 opens the local browser; app password in the OS keychain | Show the login URL on the page instead of opening a browser (small). On Linux the password goes in a 0600 secret file (already the fallback). |
| Show Profiles conflicts | modal dialog | Headless auto-answers "cancel" (safe). A web prompt is a small follow-up. |
| Failover setup | Qt window | Settings live in the plugin's JSON. No web editor yet. |
| Updater | GitHub Releases, Windows/macOS | Off headless; the image is updated by pulling a new image. |
| Feed servers, overlays docks | Qt | Read through vendor requests; editing needs web forms (later). |
| OS keychain | Keychain / Credential Manager / secret file | Secret file in `/config` (fine in a container volume). |

## 3. CPU cost (CPU-only server)

**Measured** on this session's cloud VM (4 vCPU Intel Xeon @ 2.1 GHz). FFmpeg's x264 on 20 s of synthetic 30 fps
video (testsrc2, which is easier to encode than camera content), 6 Mb/s, 2 s keyframes. Source generation is
subtracted.

| Job | CPU (cores, of this vCPU) |
|---|---|
| x264 `veryfast`, landscape 1920×1080p30 | **0.60** |
| x264 `veryfast`, vertical 1080×1920p30 | **0.61** |
| x264 `superfast`, landscape | 0.39 |
| x264 `faster`, landscape | 1.13 |
| H.264 decode, one 1080p30 feed (software) | 0.15 |

**Estimate for a real show (guess):** landscape and vertical both on `veryfast`, 4 incoming 1080p feeds, a few images
and text, no browser sources.

- Encode: about 2–2.5 cores. Real camera content costs roughly 1.5–2× testsrc2 (guess).
- Decode: about 0.6 core.
- **Compositing on llvmpipe:** 1–3 cores (guess). Two canvases at 30 fps plus the RGB→NV12 conversion, all on the
  CPU. This is the number to measure first: the F7 image's CI run gives a first figure, and a real show gives the
  rest.
- **Total: plan for 6–8 dedicated vCPU to stay realtime with headroom (guess).** `superfast` and 720p vertical are the
  levers if it's tight.
- With a GPU (NVENC or VAAPI plus GPU compositing), it drops to about 1–2 cores (guess).
- To stay realtime: OBS's render-lag and encode-lag counters are on the web page. Alert on "skipped frames due to
  encoding lag".

## 4. Hybrid mode (Relay Pro on a server + CTD OBS on the production machine)

**What works today:**
- **Control:** the uplink (#72). The apps control the desktop CTD OBS through Relay Pro, and the OBS computer opens
  no port.
- **Program out:** Send stream over SRT (#73): Relay's `srtUrl` off the LAN, RTMP on the LAN.
- **Feeds in:** CTD Relay Feed source (F1, #66) pulls Relay's feeds into OBS. Feed timing for sync (F6, §19).
- **Same scenes:** **Show Profiles** (T12, C1/C2). Scene collections and profiles are saved to and pulled from Relay as
  bundles, assets hashed (sha256), with revisions and conflict handling. This is the natural "one product, same
  scenes" mechanism between a desktop CTD OBS and a server CTD OBS.
- Relay F2 issues, chat/viewers (Producer dock), CTD Overlay overlays.

**Missing for "behave as one product":**
1. **Roles:** a profile knows its CTD OBS instances (desktop, server) and which one is on air. Relay holds this.
2. **Failover between them:** Relay switches a destination's input from the desktop OBS's stream to the server OBS's
   stream (and back) when one dies. Relay already has routes and inputs, so this belongs on the Relay side. The plugin
   reports health over the uplink (it already sends `obs.output`, feed state and issues).
3. **Live state mirroring:** a standby server follows the desktop's program scene and transitions so a cut-over
   matches. The plugin can do this from Relay events (`obs.scene` is already sent).
4. **Device mapping:** desktop capture devices don't exist on the server. Show Profiles' device map already
   remaps or reports them. The server needs a "network feed instead" rule.
5. **One sign-in:** the server's web page behind Relay Pro's own login instead of a separate obs-websocket password.
6. **Auto-pairing** when Relay Pro and CTD OBS Server run in the same compose: no code to approve, a local trust step
   instead. It must not weaken pairing for remote OBS.

## 5. Proposed phases, risks, effort, asks for Lester

| Phase | What | Effort (guess) |
|---|---|---|
| **P0** (in progress) | F7: CTD OBS Server image + CTD OBS Web; measure CPU on a CPU-only box; publish the image only when Juan says | 1–2 days left |
| **P1** "Relay Pro Max in one compose" | Relay Pro + CTD OBS Server in one compose file; auto-pairing on the same host; the web page reachable from Relay Pro's dashboard with one login; feeds from Relay into the server OBS by default | ~1 week (me) + Lester's part |
| **P2** Hybrid | Instance roles; Relay-side failover between desktop and server streams; standby mirrors program scene; Show Profiles as the shared scene source; device-map "network feed" rule | 2–3 weeks |
| **P3** Server quality | Browser source (CEF) headless for CTD Overlay; GPU images (NVENC, VAAPI); several OBS instances per server; web editing of sources, filters and failover | open-ended |

**Risks:**
- **CPU** (item 3). Software compositing is the unknown; browser sources make it worse.
- **Licensing:** OBS and the CTD OBS fork are **GPL-2.0-or-later**. Shipping it in one image with Relay Pro is fine if
  they stay separate programs talking over the network (aggregation). We must still offer the CTD OBS source and keep
  Relay Pro out of OBS's process. **Juan's call** before anything is sold as one product.
- **OBS upstream merges:** the headless mode touches the frontend lightly, by design.
- **Security:** a server web page is an internet-facing control surface. HTTPS, a strong password or Relay login,
  and no obs-websocket port published.
- **Image size and build time:** CTD OBS builds in about 30–40 min in CI (guess). It needs caching.

**What I'd want from Lester (Relay Pro):**
1. A compose service slot for CTD OBS Server, plus local auto-pairing (same host, explicit opt-in).
2. The web page behind Relay Pro's login: a reverse-proxy route with session auth, or OIDC-style tokens CTD OBS Web
   can check.
3. **Input failover** for a profile between two OBS sources (desktop and server), with health from the uplink events.
4. An "instances" model on a profile: which OBS is which and which is on air, shown in the dashboard and the apps.
5. Later: GPU transcoding and a GPU host profile, shared with the server OBS.
