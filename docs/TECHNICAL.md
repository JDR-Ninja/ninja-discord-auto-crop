# Ninja Discord Auto Crop — technical notes

Everything the [README](../README.md) leaves out: architecture, the OBS APIs involved, how detection,
stabilization and participant tracking work, and the test plan.

---

## 1. Folder structure

```
ninja-discord-auto-crop/
├── CMakeLists.txt                  plugin target definition
├── CMakePresets.json               windows-x64 / macos / ubuntu presets
├── buildspec.json                  plugin metadata + pinned dependency versions
├── cmake/                          obs-plugintemplate build modules (OBS 33 install layout)
├── .github/                        template CI workflows and build scripts
├── build-aux/                      clang-format / gersemi helpers
├── data/locale/en-US.ini           every user-visible string
├── docs/                           these notes and the README screenshots
├── tests/
│   ├── detector-test.cpp           synthetic grid layouts
│   ├── discord-frame-test.cpp      realistic Discord frame + parameter sweep
│   ├── participant-tracker-test.cpp
│   ├── layout-stabilizer-test.cpp
│   └── fake-discord/               live OBS harness (fake frames, websocket driver, analysis)
└── src/
    ├── plugin-main.cpp             module entry, frontend events, save/load hooks
    ├── plugin-support.h/.c.in      obs_log() helper from the template
    ├── plugin-types.hpp            shared value types, limits, enums
    ├── plugin-config.hpp/.cpp      JSON settings persistence + validation
    ├── obs-raii.hpp                RAII wrappers for graphics objects
    ├── source-renderer.hpp/.cpp    shared GPU compositing + crop draw call
    ├── frame-capture.hpp/.cpp      reduced-resolution GPU → CPU readback
    ├── tile-detector.hpp/.cpp      geometry based tile detection (XY-cut)
    ├── participant-tracker.hpp/.cpp visual fingerprints + stable slot assignment
    ├── layout-stabilizer.hpp/.cpp  confirmation counting + disappearance delay
    ├── discord-analysis-manager.hpp/.cpp   the shared analyser and state machine
    ├── participant-source.hpp/.cpp "Discord Participant" source type + registry
    └── plugin-dock.hpp/.cpp        native Qt dock
```
---

## 2. Technical architecture

### Data flow

```
   selected OBS source (e.g. "Discord Capture")
              │
              │  obs_source_video_render() into a texrender, once per video frame
              ▼
   ┌──────────────────────────┐        ┌────────────────────────────────────────┐
   │  SharedSourceTexture     │───────▶│  participant sources (GPU crop only)   │
   │  full resolution, cached │        │  gs_draw_sprite_subregion(tex, x,y,w,h)│
   │  per obs_get_video_      │        └────────────────────────────────────────┘
   │  frame_time()            │
   └──────────────────────────┘
              │
              │  only when an analysis is due
              ▼
   ┌──────────────────────────┐
   │  FrameCapture            │  frame N   : render scaled → gs_stage_texture()
   │  ~480x270 RGBA           │  frame N+1 : gs_stagesurface_map() + memcpy
   └──────────────────────────┘
              │  std::condition_variable hand-off
              ▼
   ┌──────────────────────────┐    ┌──────────────────────┐    ┌────────────────┐
   │  TileDetector            │───▶│  LayoutStabilizer    │───▶│  DetectionResult
   │  (worker thread)         │    │  (worker thread)     │    │  shared_ptr<const>
   └──────────────────────────┘    └──────────────────────┘    └────────────────┘
```

The two paths are deliberately independent: the render path runs at the OBS frame rate and never
touches the CPU pixel data, while the analysis path runs every few seconds and never touches the
GPU outside the graphics callback.

### Thread map

| Thread | What runs there | Owns |
|---|---|---|
| OBS graphics thread | `AnalysisManager::OnMainRender()` (registered with `obs_add_main_render_callback`), `AnalysisManager::WatchInputSize()` (registered with `obs_add_tick_callback`), `AcquireSharedInputTexture()`, participant `video_tick` / `video_render` | every `gs_*` object: `FrameCapture`, `SharedSourceTexture` |
| Analysis worker | `TileDetector::Detect()`, `LayoutStabilizer::Submit()` | detector and stabilizer state. Never calls a graphics API |
| Qt UI thread | dock widgets, settings edits, source selection, `EnsureParticipantSources()` | Qt objects, the participant source registry |
| Any | `AppliedResult()`, `Status()`, `Settings()` | atomics + short mutex sections |

Cross-thread communication:

* **settings** — `settingsMutex_`, plus atomic mirrors (`mode_`, `intervalSeconds_`,
  `analysisWidthSetting_`) so the per-frame render callback never takes a lock.
* **frames** — a single-slot mailbox (`job_` / `hasJob_`) with a condition variable. Not a queue,
  so a slow detector can never build a backlog.
* **results** — `std::shared_ptr<const DetectionResult>` swapped under a mutex held only for the
  pointer assignment. Readers copy the `shared_ptr` and then work from an immutable snapshot.
* **crop rectangles** — packed into a single `std::atomic<uint64_t>` (4 × 16 bits). This is what
  lets `get_width()` on the main thread and `video_render()` on the graphics thread read a
  rectangle that is always internally consistent, with no lock on the render path.

### Single flight

`analysisActive_` is a CAS-guarded flag; at most one analysis exists at a time. A request that
arrives during an analysis sets `pendingRequest_`, a single boolean. Hammering **Analyze Now**
costs exactly one extra pass.

### State machine

```
Idle ──select input──▶ Waiting ──timer/button──▶ Capturing ──▶ Analyzing
                          ▲                          │             │
                          │                          └── failure ──┴──▶ Error
                          │                                             │
                          └───────────── PendingConfirmation ◀──────────┘
                                                │
                                          N matches
                                                ▼
                                             Applied
```

---

## 3. OBS callbacks and APIs used

### Module level

| API | Use |
|---|---|
| `OBS_DECLARE_MODULE`, `OBS_MODULE_USE_DEFAULT_LOCALE` | module boilerplate; all macros are `extern "C"` under C++ so no wrapper is needed |
| `obs_register_source` | registers the `discord_participant_source` type |
| `obs_frontend_add_dock_by_id` / `obs_frontend_remove_dock` | native dock (OBS 30+ API; `obs_frontend_add_dock` is deprecated) |
| `obs_frontend_add_event_callback` | `FINISHED_LOADING`, `SCENE_COLLECTION_CHANGING/CHANGED`, `EXIT` |
| `obs_frontend_add_save_callback` | participant-source persistence inside the scene collection |
| `obs_module_config_path` + `obs_data_save_json_safe` | manager settings JSON |

### Source lifecycle and references

`obs_weak_source_t` via `OBSGetWeakRef()` / `obs_weak_source_get_source()` — the manager never
stores a raw `obs_source_t*`. Rename and remove are tracked with `signal_handler_connect()` on the
source's `"rename"` and `"remove"` signals, so a renamed Discord capture keeps working and the
persisted name stays current.

`obs_source_inc_showing()` is held on the selected input. This matters: OBS's Window Capture
returns early from its tick when `obs_source_showing()` is false, so without this the analyser
would only ever see frames while the capture happened to be visible in a scene.

### Rendering

| API | Use |
|---|---|
| `obs_add_main_render_callback` | the only guaranteed graphics-context hook that is not tied to a source |
| `obs_add_tick_callback` | watches the input size once per frame, before any source's `video_tick` (see §6, input resize) |
| `gs_matrix_push/translate3f/scale3f/pop` | Fixed output size: scales the crop into its fitted rectangle, still one draw call |
| `gs_texrender_create/reset/begin/end` | offscreen composition of the input |
| `obs_source_video_render` | draws the selected source into the texrender |
| `gs_ortho` + a smaller viewport | single-pass GPU downscale for the analysis image |
| `gs_stage_texture` / `gs_stagesurface_map` | asynchronous GPU → CPU readback, split across two frames |
| `gs_draw_sprite_subregion` | the actual crop: builds a `cx × cy` quad at the origin with UVs restricted to the sub-rectangle, so no scaling or extra pass is involved |
| `gs_effect_set_texture_srgb` + `gs_enable_framebuffer_srgb` | paired with `OBS_SOURCE_SRGB` on the source |
| `obs_get_video_frame_time` | cache key that guarantees the shared composite happens once per frame regardless of how many participant sources draw |

### Participant source callbacks

`get_name`, `create`, `destroy`, `update`, `get_defaults`, `get_properties`, `video_tick`,
`video_render`, `get_width`, `get_height`. Output flags are
`OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB`.

All resolution work happens in `video_tick`; `video_render` issues one draw call.

---

---

## 4. Settings persistence

Two independent stores, matching the two lifetimes involved.

**Manager settings** — `%APPDATA%\obs-studio\plugin_config\ninja-discord-auto-crop\config.json`:

```json
{
  "analysisMode": "automatic",
  "intervalSeconds": 5,
  "confirmationsRequired": 2,
  "disappearanceDelaySeconds": 10,
  "maximumParticipantSources": 8,
  "minimumConfidence": 0.75,
  "analysisWidth": 480,
  "debugEnabled": false,
  "inputSourceName": "Discord Capture",
  "detector": { "...": "tuning parameters" },
  "participantTracking": { "profiles": ["labels and compact fingerprint strings"] }
}
```

Written with `obs_data_save_json_safe` (temp + backup), read back through `LoadPluginConfig`,
and every field passes `AnalyzerSettings::Validate()` or `ParticipantTrackingConfig::Validate()`
before it is used.

**Participant sources** — per-source settings live in the normal OBS source settings, and the list
of sources is mirrored into the scene collection under the `discord_auto_crop` key by the frontend
save callback.

That mirror is not redundant. `obs_load_sources()` releases every source it creates, so a source
that no scene item references is destroyed immediately after loading. The plugin therefore also
holds a strong `OBSSource` reference to each participant source it owns, and recreates any that
went missing during load. This is what makes "create the sources now, place them in scenes later"
survive a restart.

---

## 5. Tile detection

Pure image geometry. The detector works on a binary content mask and runs a recursive **XY-cut**,
the classic projection-profile layout segmentation:

1. **Per-rectangle separator test.** For every candidate line (row or column) the detector takes
   its mean luma and its variance, both O(1) from summed-area tables of luma and luma². A line
   separates only if it is **both**:
   * *dark* — its mean sits within `gapRelativeThreshold` of the way from the darkest line of that
     rectangle to its 75th-percentile line, and
   * *flat* — its variance is under `gapMaxDeviation`.

   Neither condition works alone, and this was learned the hard way. Darkness alone slices a dark
   webcam into ribbons, because the unlit side of a room is as dark as a gap on average. Flatness
   alone dissolves a camera-off tile, which is a single flat colour. Together they are specific to
   an actual gap: one solid colour running the whole length of the line.

   Below the root there is a third condition, an inherited **luma ceiling**. Both tests above are
   relative to the rectangle, so they break when most of it is one bright object. In a camera-off
   tile whose avatar covers more than a quarter of the rows, the 75th-percentile line is an avatar
   line, and the tile's own flat background then passes as "dark and flat". A real gap inside a
   rectangle that was cut out by separators has the same luma as those separators (the call area),
   so each child rectangle may only cut or trim at lines no brighter than its parent's split
   separators plus `separatorLumaTolerance` (0.04 × 255). The root has no ceiling, because the
   letterbox and the call area are not known there yet.

   The ceiling never drops below `separatorNearBlack` (0.14 × 255, luma ≈ 36). A cut can be darker
   than the gaps beneath it: a pure-black letterbox band between the call area and a control panel,
   with a lighter call area below. A ceiling taken from that band alone (0 + 10) hides every
   inter-tile gap at luma 14 or 22, and the whole grid merges into one tile with confidence 1.00.
   The floor only stops near-black lines from being excluded; they still have to pass the dark and
   flat tests, so it is not a background threshold.

   Measuring both ends *inside the rectangle* is what makes this survive a real Discord window,
   which contains two different blacks — the pure black letterbox around the window content and
   the slightly lighter call area between tiles. A single global background estimate locks onto the
   letterbox and then reads every inter-tile gap as content, collapsing the whole grid into one
   tile.
2. **Uniformity guard** — if every line in a rectangle has essentially the same brightness
   (spread below `gapUniformityDelta`) there is nothing to separate, so the rectangle becomes a
   leaf. This is what stops a flat camera-off tile from dissolving into "all separator".
3. **Chrome stripping** — at every level of the recursion, thin content bands sitting against an
   edge are peeled off. This is load-bearing rather than cosmetic: a five pixel channel header
   spanning the full width adds five content pixels to *every* column, which lifts each column
   above the empty-line threshold and hides every inter-tile gap behind it. Only bands too short or
   too narrow to be a tile (90 % of the configured minimum) are removed, so a real tile is never
   touched.
4. **Recursive cut** — trim the rectangle onto its content, then split at the longest run of empty
   rows or columns, whichever is more convincing, and recurse. Splitting rows first and then
   looking for columns *inside each row band* falls out of the recursion, which is what makes
   centred rows with different tile counts (3 above, 2 below) work.
5. **Guard against over-splitting** — a cut is only taken when every resulting segment is still at
   least `minimumTileWidth/Height` long. Without it, a dark webcam feed would be sliced into
   ribbons.
6. **Filtering** — minimum size, aspect ratio window, and minimum fill ratio. A Discord sidebar has
   an aspect around 0.25 and a title bar around 40, so both fall outside the default
   `[0.55, 3.20]` window without any special-casing.
7. **Ordering** — tiles are grouped into rows by vertical overlap (more than half their height
   shared puts them on the same row), then sorted left to right within each row.

Confidence is a weighted blend of fill ratio (0.30), aspect consistency (0.25), area consistency
(0.20), row alignment (0.15) and region coverage (0.10).

Output rectangles are normalized 0..1 against the full frame, and each result records the input
size it was measured at. Normalized rectangles do **not** survive a Discord window resize: Discord
reflows its grid with fixed-pixel bars, padding and gaps, so the old proportions land on the wrong
pixels. A resize therefore triggers an immediate re-analysis (§6).

### Tunable parameters

Exposed in the dock: interval, confirmations, disappearance delay, slot count, minimum confidence,
analysis width, debug mode. Exposed in `config.json` under `detector`: minimum tile width/height,
minimum/maximum aspect ratio, minimum/maximum gap fraction, background tolerance, empty-line ratio,
minimum fill ratio, maximum cut depth, and the region of interest (`roiX/Y/Width/Height`).

`gapMaxDeviation` is the sensitive one. Its measured working range is 0.016 to 0.026, and the
default 0.020 sits in the middle. Raise it if a heavily compressed capture makes the gaps noisy
enough to stop looking flat (symptom: tiles merge together); lower it if something inside a tile is
flat enough to be mistaken for a gap (symptom: one tile splits into several).
`gapRelativeThreshold` is far more forgiving: anything from 0.06 to 0.14 scored identically.
`separatorLumaTolerance` (default 0.04) scores fully from 0.02 to 0.08; 0 breaks noisy captures and
0.12 starts to let large-avatar backgrounds through again. `separatorNearBlack` (default 0.14)
scores fully from 0.10 to 0.22 at every tolerance; below 0.10 a call area at luma 22 plus noise
falls under it, and above 0.22 it reaches the brown camera-off background (luma 64).

---

## 6. Layout stabilization

Three independent brakes:

* **Confidence gate** — anything below `minimumConfidence` is discarded before it can influence
  state.
* **Confirmations** — a new layout must be detected `confirmationsRequired` times in a row, with
  every edge within 2 % of the frame, before it is applied. Detection 1: 4 tiles, detection 2:
  5 tiles, detection 3: 5 tiles → the 5-tile layout applies on detection 3 with the default of 2.
* **Shrink delay** — a layout with *fewer* tiles than the live one is only applied once no
  detection has reported the full count for `disappearanceDelaySeconds`. Growing is not delayed, so
  a participant enabling their camera appears promptly while a tile flickering out during a Discord
  transition cannot tear the scene apart.

Plus a plausibility check that rejects out-of-frame rectangles, overlapping rectangles, and layouts
with more tiles than the plugin supports.

**Analyze Now bypasses the confirmation count and the shrink delay.** Both brakes exist to filter
the noise of unattended polling; someone watching the screen and pressing a button has already done
that filtering. Without this, a manual analysis with the default of 2 confirmations needs two
presses before anything happens, which simply reads as a broken button. The validity and confidence
gates still apply, so this never publishes a layout the detector is not confident about. Automatic
analyses are unaffected and still require the full confirmation count.

### Input resize (Automatic mode)

`WatchInputSize()` runs as an `obs_add_tick_callback` on the graphics thread and compares the input
size every frame. Once a new size has been stable for **300 ms** (a window being drag-resized
changes size on many consecutive frames), it starts an analysis that takes the Analyze Now path:
no repeat confirmations, no shrink delay, because the old layout is known to be wrong. A pending
confirmation never carries across input sizes, and an identical normalized layout at a new size is
still published so it carries the new size.

Until that layout arrives (at most 3 s after the size settles), a participant source whose live
layout was measured at another size **draws nothing and keeps its current size**, instead of
showing the old proportions on the wrong pixels and jumping size twice. If no layout arrives in
time (detection rejected), it falls back to the old proportions. The input may resize itself during
its own `video_tick`, after the tick callback ran, so `ResizeHoldActive(width, height)` also treats
a size the watcher has not seen yet as held. Measured with the fake Discord harness on OBS 33.0.3:
participants settle 0.5 s after a resize with a single size change, where they previously took
8 to 10 s and passed through a wrong intermediate size. Manual mode keeps the old behaviour.

### Participant source size

**Source size** on each participant source:

* **Follow the tile size** (default) — the source is exactly as large as the crop, so its scene item
  changes size whenever Discord's layout does.
* **Fixed size (tile scaled to fit)** — the source keeps **Output width × Output height** (default
  1280 × 720) and the crop is scaled to fit inside it, centred, with the background setting filling
  the bars. Use this to keep scene layouts stable. Combine it with **Crop to a fixed ratio** of the
  same aspect to fill the box with no bars.

---

## 7. Assignment

Before references exist, assignment remains strictly visual: top to bottom, then left to right within
each row. Tile *n* goes to `Discord Participant n+1`, preserving the original zero-configuration
behaviour.

**Capture All Current Participants** adds a persistent, non-reversible visual fingerprint for each
tile in that current order. Future analyses compare the newly detected tiles with both those saved
references and the most recent confident observation. Each rectangle is then tagged with its stable
logical slot before the stabilizer publishes it. If slot 3 leaves, slots 1, 2 and 4 therefore keep
their OBS sources while slot 3 becomes unassigned.

The slot list supports optional labels, multiple global snapshots and manual correction. Enable the
debug preview, select a logical slot, enter the numbered detected tile shown in the preview and use
**Assign to Selected Slot** to replace that slot's reference. **Clear Selected Slot References**
removes only its fingerprints. Signatures live in `config.json`; no screenshots or tile pixels are
written to disk. Ambiguous or unknown tiles are deliberately left unmatched instead of risking a
silent participant swap. Facial recognition is explicitly out of scope.

Camera-off tiles receive a specialized comparison: the plugin detects their nearly uniform outer
background, records its colour, and gives extra weight to a higher-resolution descriptor of the
round avatar in the centre. This keeps two avatars distinguishable even when they share the same
Discord background colour. Camera-on and camera-off appearances are intentionally treated as
different references; capture both states when a participant commonly switches between them.

---

## 8. Test plan

### Automated: the tile detector

`TileDetector::Detect()` is a pure function of an `AnalysisFrame` and touches no OBS API, so it can
be tested on its own. `tests/detector-test.cpp` builds synthetic Discord-like frames — dark call
area, a channel sidebar, optionally a header and a hover control bar — and checks the tile count,
the reading order, the rectangle geometry and the confidence.

From a Developer Command Prompt at the repository root:

```bash
cl /std:c++20 /EHsc /W4 /Isrc /Fe:detector-test.exe tests\detector-test.cpp src\tile-detector.cpp
```

Current status: 10 cases, all passing — 1/2/3/4/5/6 participants with a sidebar, 4 without,
6 with sidebar + header + control bar, an empty call area, and a malformed frame.

Those tiles are uniform and generously spaced, which turned out to be far too easy. The second
test is the one that matters:

```bash
cl /std:c++20 /EHsc /W4 /Isrc /Fe:discord-frame-test.exe tests\discord-frame-test.cpp src\tile-detector.cpp
```

`tests/discord-frame-test.cpp` reproduces a real 1920x1040 Discord window — 3 x 2 grid, a dark
webcam tile next to a mid-brown and a bright beige camera-off tile, plus the title bar — and
reduces it with a faithful **bilinear** simulation rather than a box filter, because that is what
OBS actually does when it renders into a smaller viewport. It sweeps 144 scenarios: gap widths of
6/8/12/16 source pixels, sensor noise of 0/4/8 levels, call
backgrounds of 0/8/14/22 (the two-blacks case), and analysis widths of 480/600/960. It runs that
set three times: with a small avatar (radius 1/8 of the tile), with a large one (radius 1/4), which
is what Discord draws in small tiles, and with a large avatar plus a control panel below the call
area behind a pure-black band that the root cuts at.

The shipping defaults score 432/432 (144/144 per set). The test fails the build if they ever
stop doing so, and it also prints a parameter sweep so the remaining margin is visible.

Note that a test can be wrong too: an early version of this generator derived the webcam brightness
from the horizontal coordinate alone, which made every column mathematically flat and wrongly
condemned the variance test. Real footage always has a floor line, vignetting and grain.

Neither detector suite calibrates the *confidence weights* against real video — they check segmentation,
rejection, ordering and crop accuracy. That still needs the manual passes below.

### Automated: persistent participant tracking

`ParticipantTracker` is also standalone and is tested against grid reflow, a middle-slot departure,
returning participants, unknown/ambiguous tiles, manual correction, fingerprint serialization, and
uniform camera-off tiles with small central avatars. A regression case also covers two nearly
identical frozen screen shares showing the same central Discord overlay.

```bash
cl /std:c++20 /EHsc /W4 /Isrc /Fe:participant-tracker-test.exe tests\participant-tracker-test.cpp src\participant-tracker.cpp
```

The stabilizer suite verifies that ordinary positional layouts keep their configured shrink delay,
while identity-tracked layouts do not retain stale rectangles that could show the wrong person:

```bash
cl /std:c++20 /EHsc /W4 /Isrc /Fe:layout-stabilizer-test.exe tests\layout-stabilizer-test.cpp src\layout-stabilizer.cpp
```

It also covers input resizes (pending confirmations do not carry across sizes, an identical
layout at a new size is republished) and `FitInside()` for the fixed output size.

### Live: fake Discord in a test OBS

`tests/fake-discord/` exercises the real plugin inside OBS without a Discord call. Use a
**portable, test-only OBS**, never your own: the harness enables obs-websocket in it, which the
plugin itself never uses.

* `make_frames.py <dir>` writes Discord-like call windows (title bar, control bar, 16:9 tiles,
  8 px gaps, speaker ring, webcam and camera-off tiles) plus `truth.json` with every tile's exact
  position. `FAKE_AVATAR_RATIO` sets the camera-off avatar radius (default 0.18 of the tile).
* `run-test.ps1 -ObsRoot <portable obs> -OutDir <dir>` launches OBS (`--portable --multi`; `--multi`
  stops OBS 33 from showing its unclean-shutdown dialog), runs `drive_obs.mjs`, then closes OBS
  gracefully. The driver shows each frame in an Image source named `Fake Discord` (a new frame size
  behaves like a window resize), samples every participant's size every 250 ms, and screenshots
  each participant. The plugin's `config.json` in that OBS must have `inputSourceName` set to
  `Fake Discord`, and obs-websocket must be enabled with a password.
* `analyze_run.py <frames dir> <out dir>` compares each screenshot with the truth tile, and reports
  undetected tiles, size changes per scenario and settle times.
* `detect-ppm.cpp` runs the detector offline on one frame (convert the PNG with
  `ffmpeg -i frame.png frame.ppm`) and prints accepted and rejected leaves.

### A. Load and unload

1. Start OBS with the plugin installed. Log shows `plugin loaded successfully`, no errors.
2. `Docks → Discord Video Splitter` is present and opens.
3. Close OBS. Log shows `Analysis manager stopped` then `plugin unloaded`, no crash, no
   `Freeing OBS context data` warnings about leaked sources.

### B. Manual crop (milestone 1 — works without any detection)

1. Select any video source as the input.
2. Create the participant sources.
3. Add `Discord Participant 1` to a scene; set **When no tile is assigned** to *Show the whole
   input*. The full input should render.
4. Switch it back to *Render transparent*. The source should become fully transparent while
   keeping its size.

### C. Detection

1. Select the Discord window capture with 1, 2, 3, 4, 5, 6 participants in turn.
2. Enable **Debug mode** and check the preview: one green rectangle per tile, row/column indices
   sensible, sidebars and control bars outlined in red (rejected).
3. Confirm the tile count in the dock matches reality.

### D. Automatic mode timing

1. Set the interval to 5 s. The countdown decreases and resets after each pass.
2. `Last analysis duration` should stay in single-digit milliseconds at 480 px.
3. Verify no analysis runs while another is in flight (the state never leaves `Analyzing`
   for two passes at once).

### E. Manual mode

1. Switch to Manual. The interval field greys out and the countdown reads *manual mode*.
2. Change the participant count in Discord. The crops must **not** move.
3. Press **Analyze Now**. The crops update.

### F. Stabilization

1. Set confirmations to 3 and the disappearance delay to 15 s.
2. Have one participant leave. The layout must hold the old tile count for 15 s.
3. Have one participant join. The new layout applies after 3 confirmations, without waiting.
4. Hover the Discord window so the control bar appears. The layout must not change.

### G. Source lifecycle

1. Rename the Discord capture. The dock keeps working; the log reports the rename.
2. Delete the capture. The dock reports the error state; participant sources go transparent; OBS
   does not crash.
3. Recreate a source with the original name. It is picked up again on the next analysis.
4. Switch scene collections and back. Participant sources still exist with their settings.
5. Restart OBS. Participant sources and all dock settings are restored.

### H. Performance

1. With 8 participant sources visible in the current scene at 1080p60, compare OBS's
   `Average time to render frame` against the same scene with the participant sources hidden.
   The delta should be small and, critically, should **not** scale with the number of participant
   sources — that is the point of the shared texture.
2. Confirm no frame-time spike every `intervalSeconds` (the readback is deferred by one frame
   specifically to avoid this).

### I. Error handling

Each of these must leave OBS running and show a useful dock status: no input selected, input with
zero dimensions, input hidden/inactive, analysis returning no tiles, confidence below threshold,
scene collection switched mid-analysis, OBS closed during an analysis.


---

## 9. Follow-up improvements

1. **Region-of-interest picker** — drag a rectangle over the debug preview instead of editing JSON.
2. **Light-theme support** — two-sided content test around the estimated background.
3. **Crop interpolation** — ease between the old and new rectangle over a few frames instead of
   snapping.
4. **Speaking-participant detection** — Discord draws a green ring around the active speaker; that
   is a cheap colour test and would enable an "active speaker" source.
5. **Per-slot manual override** — pin a slot to a fixed rectangle.
6. **Auto-create on first detection** — optionally create exactly as many sources as tiles found.
7. **macOS and Linux CI** — the workflows are already in the tree; they just need to be enabled.
8. **Wire the detector test into CMake and CI** — it exists and passes, but it is currently built
   by hand rather than by the build system.
9. **Golden-image tests from real captures** — feed saved Discord screenshots through the detector
   to calibrate the confidence weights against something other than synthetic tiles.

