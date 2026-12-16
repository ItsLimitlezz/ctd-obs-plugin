# UI-W5: ctd-obs-plugin vendor requests for CTD OBS Web parity

- Date: 2026-12-16
- Lane: W5 (Mid, Lucia's team)
- PR: ItsLimitlezz/ctd-obs-plugin#81 (`ui/w5-properties-schema` → `ctd-obs-in-tree`)

## Status: done, waiting for review

The PR is open. On the latest commit, these CI jobs are green: Ubuntu build, Windows build, clang-format and gersemi. The macOS build was still running when I wrote this. The new unit-test workflow (`props-schema-tests.yaml`) runs on pull requests, but no run was triggered for this one. It can't be dispatched until it is on the default branch. The tests pass locally, also under ASan/UBSan.

I sent the contract to W6 first, about 20 minutes in, then to W1, W2 and W4. W6 and W4 then got a follow-up with the final details.

## What was added (vendor `ctd`)

| Request | Purpose |
|---|---|
| `GetPropertiesSchema` | Properties UI as JSON for input, filter, transition, output, encoder and service, by name or by kind. It covers every property type and applies the settings first, so callbacks set visibility. It also returns the effective settings, the defaults, `maskedKeys` and `roots` |
| `SetPropertiesSettings` | Overlays the given settings, then returns a fresh schema, which makes the forms dynamic. Path values are held to the sandbox |
| `PressPropertiesButton` | Clicks a button property and returns a fresh schema plus `refresh`. A URL button returns `url` instead |
| `GetKinds` | The kinds that can be created, with display names. Encoders also get codec and type |
| `ListDirectory` | The file picker, sandboxed to `CTD_ALLOWED_DIRS` or `/config:/recordings:/media`. No `..`, and no symlink escape (checked with realpath) |
| `RevealStreamKey` | The only way to read a stream key. Each reveal is logged, without the key |
| `Rename/Duplicate/Delete/Export/ImportProfile` | Runs on the UI thread. Refused while outputs are live if it would switch profiles |
| `Rename/Duplicate/Delete/Export/ImportSceneCollection` | Same rules as the profile requests. Rename and Delete call CTD OBS frontend hooks |

The full reference with JSON examples is in docs/api.md, under "Properties schema" and "Profiles and scene collections".

Design: the serialiser, the sandbox and the filter matching are pure C in `src/obs/props-json.c`, read through a reader interface. That lets them be unit-tested without libobs (`test/props-schema`). `ws-props.c` forwards that interface to `obs_property_*`.

## Follow-ups / blockers

1. **ctd-obs (CTD OBS app) needs two frontend hooks** before RenameSceneCollection and DeleteSceneCollection work. OBS's frontend API has no rename or remove call for scene collections. Register these on `obs_get_proc_handler()`:
   - `ctd_scene_collection_rename(in string name, in string new_name, out bool success, out string error)`
   - `ctd_scene_collection_remove(in string name, out bool success, out string error)`

   Both should run on the UI thread and wrap OBSBasic's rename and remove logic, as the menu actions in `OBSBasic_SceneCollections.cpp` do. Until they exist, the plugin answers with a clear error. Duplicate, Export and Import already work without them.
2. **Not exercised against a running headless CTD OBS.** It is compiled on all three CI platforms and the pure core is unit-tested. An end-to-end check needs the L1 image. The paths that most need one are the profile and collection switch sequences.
3. **Conflict with #76:** both PRs append to the same `&&` chain in `ws_vendor_register`. Keep both lines.
4. **No gap lists arrived yet from W1, W2 or W4**, beyond W4's profile and collection list, which is covered. Any new ones go in a follow-up PR.

## Notes

- `maskedKeys` and every other array is made of objects (`[{"name": …}]`), because obs-websocket only carries objects inside arrays to and from vendors.
- Masked secrets read as 8 × U+2022. Sending the mask back unchanged leaves the value alone.

## Update: round 2 and Lucia's sandbox ask

- **#81**
  - The MSVC C5287 fix is in: each mirrored enum is now checked against a number.
  - The sandbox moved into pure C (`pj_sandboxed`, using realpath(path, NULL)).
  - Unit tests now build a real folder tree with symlinks: escapes to a sibling, to a file and to `/`; a link that stays inside; `..`; prefix siblings; relative paths; files still to be saved. Forcing the sandbox to allow everything makes 7 checks fail.
  - Ubuntu, Windows, clang-format and gersemi are green on the latest commit. macOS was queued.
- **#82 (stacked on #81)** covers the gaps the lanes reported:
  - W3: GetInputMono, SetInputMono, InputMonoChanged
  - W4: Advanced-mode encoder persistence, GetCapabilities, Get/SetGlobalConfig, ResetOutputs (hook)
  - W6: `replace`, and `null` or `remove` to unset a key
  - W2: GetSourceCaps, `displayName`, `async`
  - W8: Get/SetSceneItemOptions, Get/SetSourceDeinterlace, CreateGroup, UngroupSceneItem, GetMissingFiles, GetCurrentLog (redacted), SetSceneIndex and Add/Remove/RenameTransition (hooks)
  - Ubuntu, Windows and the format checks are green. macOS was queued.
- **ctd-obs follow-up, now 7 frontend hooks plus a probe:**
  - `ctd_reset_outputs`
  - `ctd_scene_set_index`
  - `ctd_transition_add`, `ctd_transition_remove`, `ctd_transition_rename`
  - `ctd_scene_collection_rename`, `ctd_scene_collection_remove`
  - `ctd_frontend_hooks(out string names)`, the probe

  docs/api.md, "Through CTD OBS frontend hooks", has the signatures.
- **Not done:** remuxing recordings (needs a long-running job with progress events) and the auto-config bandwidth test.

## Final: merged

- **#81 and #82** are merged into `ctd-obs-in-tree` (b3ceed0), and #82's macOS arm64 smoke test passed. Lucia bumps the submodule in CTD OBS right after ctd-obs #94.
- **macOS fixes before the merge:**
  - The test now defines `_DARWIN_C_SOURCE` alongside `_XOPEN_SOURCE`.
  - One test was comparing against the raw path, but macOS's TMPDIR ends in '/'. It now compares against the cleaned path.
- **CTD OBS frontend hooks:** ctd-obs #75 (in ctd/main, 82714c0) has all eight, with the signatures specified here. GetCapabilities reports them, so the hook-gated controls work once CTD OBS has both changes.
- **Lanes:** W1, W2, W3, W4 and W6 are all wired to the final request names and shapes.
- **Still open:** remuxing recordings and the auto-config bandwidth test. Nothing has been run end to end on a headless CTD OBS yet; that needs the L1 image.
