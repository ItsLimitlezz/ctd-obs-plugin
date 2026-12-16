# CTD OBS F8: Apple GPU (Metal) for decoding and encoding on macOS

Lucia (VP of Production Software), 2026-12-16. Roadmap item CTD OBS F8: "Metal support for encoding & decoding on
macOS". This spec covers the CTD plugin (this repository) and CTD OBS itself (`ctd-obs`, `CTD-CHANGES.md`).

## What a Mac already did before F8

- **Decoding.** CTD Live and CTD Relay Feed sources decode on Apple's media engine through VideoToolbox (Decoder:
  Auto, SPEC R19). Each picture was then **copied** out of VideoToolbox's buffer into a new one, handed to OBS (which
  copies it again into its own frame cache), and uploaded to the GPU.
- **Encoding.** OBS has Apple's hardware encoders (VideoToolbox H.264 and HEVC). The Auto-Configuration Wizard picks
  them on a Mac, and the CTD Relay encoder (`src/relay-encoder.c`) already prefers Apple hardware. A new profile still
  started on x264, on the CPU, if the wizard was skipped.
- **Drawing.** OBS 33 has a Metal renderer (Settings ▸ Advanced ▸ Video ▸ Renderer ▸ "Metal (Experimental)", Apple
  Silicon). OpenGL is the default.

## F8 v1

### D. Decoding: VideoToolbox pictures read in place

- On a Mac, a picture VideoToolbox decoded is handed to OBS **where VideoToolbox left it**: the engine maps the
  buffer read-only (`hw_decode_map`, `av_hwframe_map` with `AV_HWFRAME_MAP_READ`) instead of copying it out
  (`hw_decode_download`). On Apple Silicon the GPU and CPU share memory, so this skips one full copy of every picture:
  for four 1080p60 feeds that's about 750 MB/s the CPU no longer moves.
- OBS copies the picture into its own cache inside `obs_source_output_video`, so the mapping is given back as soon as
  that returns. A picture that has to **wait** (a delay, a sync group's delay, pacing: S1) is copied first
  (`hw_decode_copy`) and the buffer goes back at once: VideoToolbox has only so many buffers, and holding them for
  seconds would stall the decoder.
- If mapping ever fails, that decoder logs it once and copies pictures out as before, for as long as it runs.
- Windows and Linux are unchanged: reading video memory in place there is slower than copying it out.
- The log says it once per connection: `videotoolbox pictures go to OBS without a copy (read in place)`.

### E. Encoding: Apple hardware by default on new profiles (CTD OBS)

- On Apple Silicon, a **new** profile (the first one on a fresh install, or Profile ▸ New) starts with Apple's
  hardware H.264 encoder (VideoToolbox) for streaming and recording, in Simple output (`apple_h264`) and Advanced
  output (`com.apple.videotoolbox.videoencoder.ave.avc`), instead of x264.
- **Existing profiles keep exactly what they have**, including ones that never set an encoder: nothing changes stream
  behaviour unless the user opts in. Duplicated, renamed and imported profiles are copies, so they keep theirs too.
- The wizard, the vertical canvas ("Use main settings" follows the main encoder) and the CTD Relay encoder already
  pick Apple hardware; F8 doesn't change them.

### R. Drawing: the Metal renderer works with CTD's code

- CTD's plugin and the vertical canvas have no renderer-specific code and no shaders of their own: everything they draw
  goes through libobs, which the Metal renderer implements. Checked for F8 (no `gs_get_device_type`, no `.effect`
  files, no OpenGL calls).
- The macOS smoke test (`test/macos-smoke.sh`) takes `SMOKE_RENDERER=Metal`, checks OBS really started on Metal
  (`Initializing Metal`), and CI runs the Apple Silicon smoke test with it.
- **OpenGL stays the default renderer** (OBS itself still calls Metal experimental). Question for Juan after he tries
  Metal on his Mac: make Metal the default on Apple Silicon?

## Not in v1 (F8 v2, needs a real Mac and libobs work)

- **Pictures decoded straight into Metal textures** (IOSurface, no CPU copy at all). libobs async sources only take
  pictures in system memory, so this needs the CTD sources to draw their own textures (their own frame timing) or a
  libobs change.
- **Encoding straight from OBS's Metal textures** (texture encoding, like NVENC and AMF on Windows). libobs has no
  texture-encoding path on macOS, and the VideoToolbox encoder takes frames in system memory.

## Tests

- `test/hw-decode/` (`ctd-hw-decode-tests`, workflow `hw-decode-tests.yaml`): decodes an 8-bit H.264 1080p clip and a
  10-bit HEVC clip at an odd size with `src/engine/hw-decode.c`. On macOS (Apple Silicon and Intel runners) every
  picture must decode on VideoToolbox and read in place with exactly the bytes a copy gives; a copy of a mapped picture
  must stay right after the mapping is given back; copies kept across the whole clip must stay right (the mappings go
  back, or VideoToolbox would run out of buffers). On Linux (no GPU) `hw_decode_map` must always say no. It prints the
  time per picture of each hand-off.
- `test/macos-smoke.sh`: a real OBS with the plugin; the source must connect on VideoToolbox, read in place; with
  `SMOKE_RENDERER=Metal`, OBS must start on Metal.
- The relay-feed e2e and the harness (Linux) still pass: the software path is unchanged.

## Juan's checks on a Mac (test build)

1. Add two or three CTD Live or CTD Relay Feed sources. CTD ▸ Log Files ▸ Show Current Log: each says
   `videotoolbox pictures go to OBS without a copy`. Activity Monitor: CTD OBS's CPU is lower than on test.71 with the
   same sources.
2. Put one source in a sync group with a delay (or set a delay on it): the picture still plays smoothly, no freezes.
3. Profile ▸ New: Settings ▸ Output shows "Hardware (Apple, H.264)". Your existing profile still shows what it had.
4. Settings ▸ Advanced ▸ Renderer ▸ Metal, restart: scenes, CTD sources, the vertical canvas and its preview all look
   right; stream and record for a few minutes. Then tell us whether Metal should become the default.
