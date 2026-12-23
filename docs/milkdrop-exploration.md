# MilkDrop visualizers inside OBS: exploration and prototype

Branch `milkdrop-source` (from `feature/tempo`). This note covers:

- what MilkDrop rendering is built on;
- how its output gets into OBS;
- how visualizers get audio and the beat clock;
- what the prototype does;
- what it would take to ship.

Today the user window-captures a separate MilkDrop app into a "Milkdrop" mixer channel. The goal is a native OBS source instead.

## Summary

- **Renderer:** libprojectM 4.1.8 (LGPL-2.1, C API), linked statically: on Windows into the helper process `pm-milkdrop-helper.exe` (see section 7, item 8), on macOS into the plugin. It is built once at configure time by `cmake/projectm.cmake`.
- **Prototype:** `pm_milkdrop_source` ("MilkDrop Visualizer") renders presets from a folder in the development OBS (Windows, Direct3D 11). It reacts to any OBS audio source or to the output mix. Presets change by hand, every few seconds, or every N bars of the Tempo clock.
- **Bad presets:** crashes, hangs and presets projectM rejects are contained, blocked and skipped. That is the failure the user hit live with OpenDrop VJ.
- **OpenDrop VJ's work is reused** rather than recomputed:
  - its preset thumbnails and animated previews;
  - its library scan (presets that failed, render black or don't move).

  The plugin can render the missing ones itself, in the same format.
- **How frames reach OBS:**
  - **Prototype:** projectM renders on a thread of its own, with its own OpenGL context, and frames reach OBS by asynchronous pixel-buffer readback.
  - **Chosen for shipping:** zero-copy texture sharing, with readback kept as the fallback:
    - `WGL_NV_DX_interop2` into a shared D3D11 texture on Windows;
    - IOSurface on macOS.

## 1. What OpenDrop VJ renders with

Sources: https://github.com/kushiemoon-dev/OpenDrop-VJ at `b5b607d` (v0.2.3, 2026-11-20), and the user's local checkout at `C:\Users\Voltzy\Repositories\OpenDrop-VJ` (branch `pad-mode`, v0.2.0 plus local work).

- **Renderer: libprojectM, not a renderer of its own.**
  - `engine/build.rs` runs bindgen over `<projectM-4/projectM.h>`.
  - `engine/src/deck.rs` calls the C API: `projectm_create`, `projectm_pcm_add_float`, `projectm_opengl_render_frame`, `projectm_load_preset_file`, the preset-switch-failed callback.
  - It pins projectM **4.1.6** through a vcpkg overlay port (`packaging/windows/overlay-ports/projectm`, commit `88f23c7`, built with `ENABLE_GLES=ON`).
- **Rendering on Windows:** its log on this machine shows projectM running on **ANGLE (GLES 3.1 over Direct3D 11)** after WGL ES context creation failed. Each deck has a GL context that shares textures with the main one.
  - It reads frames back with a double-buffered PBO and fences (`engine/src/readback.rs`) for NDI and Spout output.
- **License: MIT** (`LICENSE`, "Copyright (c) 2026 kushiemoon-dev"). MIT code can be used in this GPL-3.0 plugin with its notice kept. Nothing was copied here: the prototype is written against projectM's C API directly. OpenDrop VJ served as a reference for:
  - 4 decks with a crossfader;
  - per-deck playlists;
  - beat detection with gain control;
  - q-var/time injection into running presets (it hijacks `projectm_set_fps` as a side channel);
  - the preset scan and its thumbnail and preview cache (below).
- **Bad presets:** OpenDrop VJ never renders an unknown preset in its own process.
  - A thumbnail is rendered in a `--render-thumbnail` child process (`app/src/thumbnail_child.rs`).
  - An animated preview is rendered in a `--render-preview` child process.
  - A pre-flight check runs before a live load (`app/src/preflight.rs`).
  - Its library scan runs presets in child processes (`app/src/preset_scan.rs`), each killed after 20 s.

  Even so, the user saw the output freeze live on a bad preset: the live deck itself renders in-process.
- **Preset pack** `kushiemoon-dev/opendrop-presets-ansorre`: about 15,000 presets converted back to `.milk` from Ansorre's Butterchurn JSON pack.
  - The conversion is lossy: `atan2`, `round`, `log10` and `hypot` are approximated.
  - Each preset was checked against projectM 4.1.6.
  - **No license.** Upstream (ansorre) has none, and the presets are derivatives of many authors' work. Don't redistribute it; let users point the source at their own folder.
  - projectM's `presets-cream-of-the-crop` states that presets were generally released without a license and are treated as public domain, with removal on request. That is the safer pack to suggest or download on first run.

### OpenDrop VJ's cache, reused

Found on this machine under `%LOCALAPPDATA%\opendrop-native\cache` (macOS: `~/Library/Caches/opendrop-native`). Its preset folder is `preset_dir` in `%APPDATA%\opendrop-native\config\ui.json`.

| File | Format |
|---|---|
| `thumbnails/<key>.rgba` | 192×108 RGBA8, rows top first, no header (82,944 bytes) |
| `thumbnails/<key>.strip` | animated preview: 12 frames of 256×144 RGBA8, 5 rendered frames apart (1,769,472 bytes) |
| `preset-scan.json` | `{ "<name>": [mean_luma 0..255, motion] \| null }`. `null` means the render failed, crashed or hung. |

- **Key:** 16 hex digits of 64-bit FNV-1a over `"v2\0" + name`. The name is the preset's path relative to the preset folder, without `.milk`, with native separators (`app/src/thumbnails.rs`, `paths.rs::preset_display_name`). Released v0.2.3 still uses Rust's `DefaultHasher`, which isn't stable across Rust releases, so only the newer scheme is read.
- **Verification:** all 1,172 cached files on this machine match a preset under `D:\projectM\presets`.
- **Rendering conditions:** thumbnails are rendered after 31 warm-up frames, each fed the same deterministic noise (`synthetic_pcm`: xorshift64, 480 stereo frames).
- **Verdicts:** OpenDrop flags a preset as black below a mean brightness of 3, and frozen below a motion of 0.6.
- **On this machine:** of 9,743 scanned presets, 807 are failed, black or frozen.

`src/core/visualizer.*` implements:
- the key;
- the formats;
- the noise (bit-identical);
- the verdicts.

All are tested in `tests/visualizer-tests.cpp`, including a key taken from the real cache. The plugin reads OpenDrop's files first and writes its own renders to `plugin_config/obs-projection-mapping/milkdrop-cache/<folder key>/` in the same format.
- Verified in OBS: "1167 of 10269 presets have a thumbnail (1167 from OpenDrop VJ's cache)".
- Our render of "LuxXx - disconuggets bleeding color" matches OpenDrop's cached thumbnail for it.

## 2. Getting projectM's OpenGL output into OBS

projectM renders only with OpenGL 3.3 core / GLES 3.2.

| | Windows | macOS |
|---|---|---|
| OBS's renderer | **Direct3D 11** (default). OpenGL only with `--allow-opengl` (`frontend/obs-main.cpp:1016`). | **OpenGL** (default); **Metal** is an experimental choice (`libobs-metal`). |

Options compared:

1. **Our own GL context plus a shared texture (chosen).**
   - **Windows:** `WGL_NV_DX_interop2`.
     - **Precedent:** OBS's own game-capture GL hook does exactly this (`plugins/win-capture/graphics-hook/gl-capture.c`: `wglDXOpenDeviceNV`, `wglDXRegisterObjectNV`, `wglDXLockObjectsNV`, the "shtex" path), with a CPU fallback ("shmem").
     - **OBS side:** OBS opens shared textures with `gs_texture_open_shared` or `gs_texture_open_nt_shared`, synchronised with `gs_texture_acquire_sync` / `gs_texture_release_sync` (`libobs/graphics/graphics.h:862-882`). obs-browser does the same for Chromium (`plugins/obs-browser/browser-client.cpp:437-449`).
     - **Drivers:** NVIDIA, AMD and Intel expose the interop extension; Spout depends on it.
   - **macOS:** render into an IOSurface-backed texture (`CGLTexImageIOSurface2D`) and give it to OBS with `gs_texture_create_from_iosurface` / `gs_texture_rebind_iosurface` (`graphics.h:823-824`), as `plugins/mac-syphon/syphon.m` and obs-browser do. This works under OBS's OpenGL and Metal renderers (`libobs-metal` implements IOSurface textures).
   - **Cost:** no copy through system memory. Shown in OBS a frame after it renders.
2. **GPU readback (the prototype, and the fallback).**
   - **How:** `glReadPixels` into three PBOs with fences, mapped once done, then `gs_texture_set_image` on a dynamic texture.
   - **Pros:** works with any OBS renderer and any driver.
   - **Cost:** about 3.7 MB a frame at 720p, 500 MB/s at 1080p60 (through system memory, twice). Measured here: 3 to 5 ms of render-thread time a frame. Fine for one or two sources, not for four decks at 1080p.
3. **Running OBS under OpenGL.**
   - **Windows:** a hidden opt-in that users don't use, and OBS's GL backend is the less tested one. Even under GL, projectM would need its own context (it changes GL state freely and binds framebuffer 0).
   - **macOS:** OBS is moving to Metal. Rejected.
4. **A projectM backend that isn't OpenGL.**
   - **No native backend:** there is no Vulkan, Metal or D3D backend. projectM#683 ("Add Vulkan/Metal rendering support", open since 2023) is still a request; the `renderer-backend` branch is a refactor in progress, 26 commits ahead of master.
   - **ANGLE (GLES over D3D11), as OpenDrop VJ uses:**
     - **Version gate:** ANGLE's D3D11 backend gives GLES 3.0/3.1, and projectM 4.1.x requires 3.2 (projectM#998, May 2026, Kodi's attempt).
     - **Fixes so far:** for ES 3.0/3.1 contexts, merged November 2026 (#1067, #1081). OpenDrop VJ runs a GLES build on ANGLE over D3D11 at ES 3.1.
     - **Cost:** building projectM for GLES on Windows needs a patched build (4.1.8's CMake allows ES only on Linux) and ships ANGLE (~10 MB).
     - **Gain:** it would remove the dependence on the interop extension, and ANGLE can render straight into OBS's D3D11 device.

     Keep it as a plan B if interop proves unreliable.

Whatever the transfer, projectM runs **off OBS's graphics thread**, on a thread per source with its own GL context (`src/plugin/visualizer/gl-context-*.cpp`):
- a slow preset or a shader compile (up to ~100 ms here) never stalls OBS's frame;
- projectM's GL state changes can't leak into OBS when OBS itself uses OpenGL.

The renderer renders one frame per OBS frame: `video_tick` requests it, so it follows OBS's frame rate without timers. Frames reach OBS one frame later.

projectM 4.1.8 always draws its final image into framebuffer 0. `cmake/patch-projectm.cmake` makes it draw into whatever framebuffer was bound on entry. Upstream master has `projectm_opengl_render_frame_fbo` for this; drop the patch when a release has it.

## 3. Audio routing

Visualizers read the plugin's shared audio feed (`src/plugin/audio/audio-feed.*`), like beat detection and audio modulation: each input is captured once, however many use it. See [audio-bus.md](audio-bus.md). (The prototype had a bus of its own, without input devices.)

- **Choosing an input:** the master mix, another output track, an OBS source (by UUID, so renaming keeps it; one that is not loaded yet is picked up when it appears) or an input device (a line-in).
- **Delivery:** each visualizer reads only the newest audio since its last frame, at its own pace, and passes it to `projectm_pcm_add_float`. On Windows it goes to the helper process with the frame request.
- **Muting:** a muted source feeds nothing, as it feeds the audience nothing.
- **Default:** the master mix, so a new source reacts to whatever the show is playing.

### The beat clock

- **Preset changes:** a visualizer listens to the `pm_tempo_bar` signal on OBS's global signal handler (`signal_handler_connect(obs_get_signal_handler(), "pm_tempo_bar", ...)`). The MilkDrop source counts bars and changes preset every N (default 8), so preset changes land on phrase boundaries whatever drives the clock (Pro DJ Link, Link, MIDI clock, audio, tap).
- **Other inputs:**
  - `pm_tempo_beat` gives beats;
  - `pm_tempo_get` gives tempo and phase at any time;
  - inside the plugin, `pm::tempo::Service::addTickListener` gives previous and current snapshots every frame.

  Natural next uses:
  - launch-quantised preset changes (`Service::msUntilLaunch`), so a hand change lands on the next beat or bar;
  - beat-locked transition lengths (soft cut = one bar at the current BPM);
  - pushing phase into presets. OpenDrop VJ's q-var injection shows how to do this with projectM 4.1, and projectM master's expression API (`add-expression-debug-api` branch) may make it clean.
- **projectM's own beat detection** (its `beat_sensitivity`) still drives the presets' own `bass/mid/treb` reactions; that is in-preset behaviour.

## 4. Bad presets: not crashing, not freezing

User requirement: a bad preset must not freeze or crash the show, as it did live with OpenDrop VJ. Approach, in-process, with no helper processes:

| Failure | What happens | Prototype |
|---|---|---|
| projectM rejects the preset (parse error, unreadable file) | its switch-failed callback fires; the preset is blocked and the next one loads | done, verified (a corrupt `.milk` is "rejected: Unknown exception", blocked, skipped) |
| A crash inside projectM (access violation, C++ exception escaping its C API) | Windows: the load/render call runs under SEH (`__try/__except`) on the render thread. The instance is abandoned (never touched again), a new one is made, and the preset is blocked. | Windows only. Triggered once (see below): caught, but the process was left damaged |
| A hang (endless expression loop, pathological shader compile) | the render thread's heartbeat stops. After 5 s without a frame (20 s while a preset loads, 30 s before a new renderer's first frame; no limit while the driver is still making the OpenGL context, see section 7) the source blocks the preset, abandons the thread (it keeps its own state; nothing waits on it) and starts a new renderer. OBS keeps running, showing the last frame meanwhile. Stopping a renderer (settings change, source removed, OBS exit) waits at most 3 s for its thread, then leaves it behind, and never while holding the lock OBS's graphics thread takes. | done, not yet triggered by a real hang |
| A crash the guard can't catch (heap corruption found later, a stack overflow, macOS) | **crash journal:** before each load the render thread writes the preset's path to `milkdrop-presets.json` under `loading` (`QSaveFile`, committed to disk; off OBS's graphics thread). It is removed once the preset has rendered 90 frames, or was left cleanly. A preset still listed at startup is blocked. | done, verified (a planted entry is blocked at startup; after a long run the journal is empty) |
| OpenDrop VJ's scan says failed/black/frozen | skipped (setting "Skip presets OpenDrop VJ's library scan found broken, black or frozen", on by default) | done, verified (807 skipped) |
| A shader that fails to compile | projectM 4.1 falls back silently: no callback. The preset shows up black or frozen. | **not detected**; see the plan |

The source's properties have "Unblock presets that crashed or failed (N)".

**A real crash, seen once (2026-12-14):** `presets-cream-of-the-crop/Supernova/Radiate/173.milk` caused an access violation while rendering on the RX 580.
- **What worked:** the guard caught it. OBS kept running and the preset was blocked. OBS shut down cleanly afterwards.
- **What didn't:**
  - The new projectM instance's next preset hung for 20 s and was wrongly blocked as the cause. A stack dump showed the thread spinning inside the Windows heap allocator: the crash had corrupted the heap.
  - A fresh renderer then failed to create an OpenGL context, so the source stayed on its last frame.
- **Conclusion:** in-process recovery keeps the show from dying on the spot, but after a real crash the process is damaged, and only a restart of OBS (or rendering in another process) truly recovers.
- **Debugging it (same day):** `173` is probably not the cause.
  - It never crashed again: not alone, not after its predecessor in a soft cut (both builds), not replaying the session's exact 19-preset sequence in real time with the same audio, and not under AddressSanitizer (that sequence, then 100 alternations: no bad memory access in projectM's code).
  - 155 loads of it inside OBS ran without a crash.
  - Remaining explanations: a fault in the AMD driver, something random (presets use `rand()`), or an OBS-only condition. The guard didn't record where the crash happened, so this can't be settled from that crash.
- **Evidence capture added:** a caught crash now logs the faulting module and offset (`atio6axx.dll+…` would point at the AMD driver, `obs-projection-mapping.dll+…` at projectM) and, for an access violation, the address read or written. It also writes a minidump to `plugin_config/obs-projection-mapping/milkdrop-crashes/`, which opens in WinDbg with a full symbolic stack (checked with a deliberate crash). The next real crash will say where it happened.
- **Known projectM bugs:**
  - projectM#1053 (open, affects 4.1.8) is an out-of-bounds write in the shader tokenizer, triggered by an identifier over 255 characters. That is the kind of bug that corrupts memory silently. None of the 10,269 presets here have one; the source now refuses such presets before projectM sees them (`knownProjectMBug`, tested).
  - projectM#1028 (out-of-bounds read in custom waves) is fixed in 4.1.8.
  - projectM#993 (shader preprocessor crash) is closed.
- **Upstream:** not enough evidence to file a bug for this crash yet. A dump that lands in projectM's code would be. A standalone repro program (renders a preset or a playlist offscreen with projectM, no OBS) is in the session scratchpad.

Limits:
- The SEH guard is best effort. Memory projectM corrupted stays corrupted, which is why the journal exists.
- A GPU hang (TDR) resets the device for every application, OBS included; nothing in-process prevents it.
- Truly isolating untrusted presets needs a helper process, as OpenDrop VJ does for scanning. That conflicts with "no separate processes". Proposal: never for live rendering, but optionally for a background library scan. The journal plus SEH covers the live path.

### Previews

`PreviewRenderer` renders missing thumbnails and animated previews on a background thread with its own context, using the same guard and journal. Only a preset projectM rejects or crashes on is blocked; disk or OpenGL trouble is logged instead. It is started from the source's "Render missing thumbnails and previews" button.
- **Verified:** in the test, 3 good presets rendered, and the corrupt preset was blocked.
- **Not done:** nothing shows the images yet. They're for the VJ Library dock, a preset browser and the mixer's previews.

## 5. Prototype as built

Files:
- `cmake/projectm.cmake`: GLEW 2.3.1 (glew-cmake, Windows only) and projectM 4.1.8, both pinned by commit, built at configure time into `build_x64/projectm` (~5 min the first time, then cached by a stamp). Defines the `pm-projectm` target.
- `cmake/patch-projectm.cmake`: the framebuffer patch.
- `src/core/visualizer.*` + `tests/visualizer-tests.cpp`:
  - `AudioRing`;
  - `PresetPicker` (in order or shuffled, skipping blocked presets);
  - OpenDrop VJ cache keys, formats, noise and verdicts.
- `src/plugin/visualizer/`:
  - `gl-context-windows.cpp`: WGL 3.3 core on a hidden window, GLEW. The render threads handle its window messages every frame and while idle, so it never blocks window broadcasts (a message-only window would avoid that, but hung context creation on this AMD driver).
  - `gl-context-macos.cpp`: CGL core profile. **Written, not built or run.**
  - `projectm-renderer.*`:
    - `ProjectMRenderer`: thread, context, framebuffer, PBO readback, guards, heartbeat;
    - `PreviewRenderer`.
  - `preset-library.*`:
    - folder scan;
    - blocked list and crash journal;
    - OpenDrop VJ scan and cache lookup.
  - `milkdrop-source.*`: the source itself (`pm_milkdrop_source`).
  - `preset-browser-dock.*`: the MilkDrop Presets dock (below).

### Source settings

| Setting | Values |
|---|---|
| Preset folder | defaults to OpenDrop VJ's folder if found |
| Audio | none, output mix tracks 1-6, any audio source |
| Change preset | by hand, every N bars, every N seconds |
| Order | in order or shuffled |
| Blend | on/off, with blend seconds (projectM soft cut) |
| Skip scanned-bad presets | on/off |
| Size | width × height |

Buttons: Next, Previous, Render missing thumbnails and previews, Unblock. The last preset is saved with the scene collection.

### Preset browser dock

**MilkDrop Presets** (Docks menu) browses the folder of one MilkDrop source, picked from a list at the top when there are several. It works like OpenDrop VJ's preset browser:

- **Grid:** the presets as thumbnails with names, read when scrolled into view. Thumbnails come from our cache or OpenDrop VJ's. Presets without one show "no preview" until *Render missing thumbnails and previews* has run. A slider sets the size.
- **Finding presets:** a search box (every word must appear in the preset's path) and a subfolder list, which includes every level.
- **Hover:** the preset's animated preview strip plays, when one is cached.
- **Playing:** double-click or Enter plays a preset on the chosen source. The previous/next buttons step it. The playing preset has a green frame.
- **Blocked presets:** they get a red BLOCKED overlay, and presets with a crash strike get an amber badge. The tooltip says why. The context menu unblocks one (`PresetLibrary::unblock`). Playing a blocked preset asks first.
- **Favourites:** F or the context menu marks one with ★, and the ★ button shows only favourites. "Hide blocked" hides blocked presets. Favourites, labels, the chosen source and the size are kept in `milkdrop-favourites.json`.
- **Labels:** presets can carry labels. It starts with Classic MilkDrop, Gimmick, Inappropriate and Strobe; the Labels button adds, renames and deletes them. Right-click > Labels, or the keys 1-9, toggle one on the selected presets (Ctrl- or Shift-click selects several). Coloured chips mark them on the tiles. The Labels button also filters: hide presets with a label, or show only some labels. Labels are kept by `presetPathKey` (the absolute path with '/' separators, upper-cased on Windows for every letter, as NTFS compares names; each source makes its keys when it scans, not on the graphics thread), so sources that spell the folder differently share them. Labels of presets missing from the shown folder are kept until "Forget labels of missing presets" in the Labels menu: a scan that misses a subfolder for a moment must not lose them. The first edit is saved at once and a burst after it every half second; the sources are told once edits rest. Presets with a hidden label are also skipped by the sources' own switching (timer, beat, Next/Previous), like blocked presets: the dock hands their keys to `PresetLibrary::setSkipped` and asks every source to refresh; the log line counts those kept out only by a label ("N by hidden labels"). They can still be played from the dock, and "Render missing previews" still renders them. The label filter rule (`labelsPass`) and the path key are in the core, with tests.

The dock talks to the source only through procedures on its proc handler: `load_preset(in string path)`, `step(in int direction)`, `refresh_blocked()` and `current_preset(out string path, out string folder, out bool showing)`. They use a small mutex of their own, never the one OBS's graphics thread holds through a tick, so the dock never waits on rendering. `current_preset` reports the state as of the last tick.

- **Playing:** the source plays a requested preset on its next tick. A preset picked (or stepped to with the previous/next buttons) while the source is hidden is cued: it becomes the current preset (green frame, "cued" in the status line) and plays when the source is shown.
- **Background work:** the dock polls `current_preset` twice a second. It scans folders and reads thumbnails and preview strips on worker threads.
- **Folder changes:** when the chosen source's folder changes, the grid empties until the new scan is done. A path outside the source's folder is logged and ignored.

### Verified in the development OBS

Windows 11, OBS 32.2.2, Direct3D 11, Radeon RX 580, AMD driver 27.20.1034.6 (2020).
- **Context:** "rendering 1280x720 at 60.00 fps with ATI Technologies Inc. / Radeon RX 580 Series / 3.3.13596 Core Profile".
- **Correct output:** frames grabbed from what OBS uploads show correct, upright MilkDrop output.
- **Audio:** presets react to a Media Source playing a 124 BPM test loop.
- **Long run:** about an hour of shuffling 10,269 presets every 6 s. OBS shut down cleanly with "Number of memory leaks: 0".
- **Performance:**

  | Source | Frame rate | projectM | Slowest projectM frame | Readback |
  |---|---|---|---|---|
  | 640×360 | 48-54 fps | 10-14 ms a frame | 42 ms | 3-5 ms |
  | 1280×720 | 37-47 fps | 15-22 ms a frame | 95 ms | 3-5 ms |

  Conditions: both sources running together, presets switching every 3-6 s, and a second OBS instance using the same GPU.
  - OBS's own frame timing is unaffected: rendering is off its thread.
  - projectM at 10+ ms at 640×360 is far slower than this GPU should be. Suspects:
    - the five-year-old AMD OpenGL driver (AMD's Windows GL is the weak spot; OpenDrop VJ avoids it with ANGLE on this machine);
    - contention between two GL contexts;
    - shader compiles at each switch.

  **Second measurement: one 720p source, presets changing every 60 s.** Same machine, over Remote Desktop:

  | Frame rate | projectM | Slowest projectM frame | Readback |
  |---|---|---|---|
  | 60.0 fps (58.2 in the first 30 s, which includes startup) | 4.2-5.0 ms a frame | 9-11 ms | 1.4 ms |

  So the GPU renders projectM fine over RDP, and Remote Desktop isn't the main cost (our GL context reports the RX 580, not a software renderer). The drops above come from two things:
  - two GL contexts rendering at once (AMD's driver serialises them);
  - frequent preset changes, whose shader compiles cost 40-95 ms frames.

  Fixes, in plan step 3:
  - one shared render thread and context;
  - warming up the next preset on a second instance before cutting to it;
  - current drivers.

  Also: this machine has **two** RX 580s and OBS uses adapter 0, so the interop path must make sure the GL context is on that adapter.

### Not done in the prototype

- **Untested paths:**
  - zero-copy texture sharing;
  - the macOS build;
  - a preset that really crashes or hangs projectM: there is no known reproducible one in this pack. The watchdog, the SEH guard and the helper's recovery were tested with injected faults, and against the real driver crashes of a Remote Desktop disconnect.
- **Missing features:**
  - a UI for thumbnails;
  - several decks with crossfades;
  - tap mono/timestamp view for the tempo input;
  - beat-quantised manual changes;
  - preset injection of phase.
- **Unicode paths:** non-ASCII preset paths load, because the plugin reads the file itself and passes the text (`projectm_load_preset_data`); textures still resolve through projectM's own (ANSI) file opening.

## 6. License notes

- **The plugin** is GPL-3.0.
- **libprojectM** is LGPL-2.1. Linking it statically is fine in a GPL-3.0 work: LGPL-2.1 section 3 lets it be used under the GPL v2 or later, which GPL-3.0 satisfies.
- **GLEW** (modified BSD / MIT) and **glm** (MIT, vendored by projectM) are compatible.
- **projectm-eval** (projectM's expression engine, vendored, MIT/LGPL per its headers) is compatible.
- **What a release must do:** carry the notices of these, and say where projectM's source is (pinned commit `4967dc0` plus `cmake/patch-projectm.cmake`).
- **OpenDrop VJ** is MIT. Only file formats and behaviour were followed; no code was copied. Formats aren't copyrightable, but credit it in the docs anyway.
- **Presets:**
  - Ship none, or only `presets-cream-of-the-crop` (projectM's stated public-domain stance, with removal on request).
  - Don't ship `opendrop-presets-ansorre`: it has no license and is a derivative of Ansorre's unlicensed pack.

## 7. Cross-platform risks

1. **Interop extension:** `WGL_NV_DX_interop2` coverage. It is broad on desktop GPUs, but some drivers (older Intel, remote sessions, Parsec/virtual GPUs) lack it or are buggy. Hence the readback fallback, chosen at runtime, with the source's status saying which path is active.
2. **GPU and adapter:** the GL context must be on the same adapter as OBS's D3D11 device for interop.
   - **Laptops:** on hybrid-GPU laptops WGL may pick the other GPU. Check the adapter LUID (`WGL_NV_gpu_affinity` / `NvOptimusEnablement` exports) and fall back to readback when they differ.
   - **Multiple contexts:** one GL context per source multiplies driver overhead. Consider one shared render thread and context for every MilkDrop source.
3. **macOS:**
   - OpenGL is deprecated, but still shipped on Apple Silicon (4.1 core is enough for projectM).
   - Metal OBS needs the IOSurface path; readback works meanwhile.
   - `gl-context-macos.cpp` and the macOS projectM build (Xcode generator through `execute_process`) have **not been built**. Expect fixes on the first macOS CI run.
   - Signing: projectM is static, so nothing new to sign.
4. **projectM 4.1 vs master:**
   - The framebuffer patch and GLEW go away with the next release (GLAD-based loader, `render_frame_fbo`).
   - GLES/ANGLE support is still moving.
   - Pin and re-test each update against a preset set.
5. **Build time:** the first configure builds projectM (~2 min here, ~5 min with GLEW), and with a multi-config MSVC generator a Debug copy too, for Debug builds of the plugin (`PM_PROJECTM_DEBUG`, on by default there). CI caches `build_x64/projectm` or uses a prebuilt artefact.
6. **AMD's Windows OpenGL performance** (measured above) may make ANGLE (D3D11) the better path on AMD even with interop available. Measure on current drivers first.
7. **Preset safety:** on Windows, projectM runs in a helper process that can crash or be killed without OBS (item 8). On macOS it is in-process and best effort (section 4).
8. **No display, no OpenGL:** on this machine, while the Remote Desktop session is *disconnected*, AMD's driver blocks inside `wglCreateContext` until a display is back (seen in a stack dump). OBS (Direct3D 11) keeps running. The source logs a warning, blames no preset, and starts rendering once the driver answers. Readback and interop both need the context, so only ANGLE or a D3D backend would avoid this. Worth knowing for headless or remote streaming machines.
   - A disconnect *while rendering* behaves differently: the frame in progress stalls, and a new context can then fail outright (`wglCreateContext failed`). A 2 h 40 min soak test hit this. The watchdog blamed and blocked the preset on screen, and the source gave up and stayed frozen after the session reconnected.
   - Fixed. A renderer that can't start is retried, after 5 s and then backing off to every 60 s, and picks up where it was. A preset the renderer hung on is blocked only once its replacement renders. If the replacement can't start either, the driver stopped, not the preset, and nothing is blocked. Both cases were checked in the dev OBS with a simulated driver stall.
   - **But a real disconnect mid-render can't be recovered in-process.** In a second soak test (three sources, 4,789 loads in 26 min, no crash) the session disconnected. All three sources correctly blocked nothing. After reconnecting, though, every retry in that OBS process still failed: the abandoned render threads stay stuck inside `atio6axx.dll` (mid-draw, waiting on the driver forever), and the driver refuses new contexts in that process. A fresh process on the same desktop got an AMD context at once. So recovery from this needs a restart of OBS, or rendering in a helper process that can be restarted.
   - **Done: projectM now runs in a helper process on Windows.** `pm-milkdrop-helper.exe` sits next to the plugin. The plugin starts one helper per MilkDrop source, plus one for thumbnails and previews.
     - **How it talks to the plugin:** control messages, log lines and status go over two named pipes (`helper-protocol.hpp`). Frames come back through shared memory: three slots, swapped without locks.
     - **Nothing is inherited.** The pipes have random names, made first-instance-only; the plugin checks that the process that opened them is its helper. The frame memory has no name: its handle is duplicated into the helper. An inherited handle could leak into any other process OBS starts at that moment (a recording's muxer, say), and would keep a dead helper's pipe open, so its death would go unnoticed.
     - **What runs inside it:** the renderer code is unchanged, as `projectm-engine.*`. The plugin side (`projectm-renderer.*`) keeps the old interface, so the source barely changed.
     - **Recovery:**
       - A crash caught in projectM is reported, and the helper then exits, since its memory can't be trusted afterwards.
       - A crash the guard misses ends the helper; the preset it was on is blocked.
       - A hang or a wedged driver: the watchdog kills the helper.
       - In each case a new helper takes over after 1 s, backing off up to 60 s if it can't start.
     - **Containment:** helpers sit in a job object, so they die with OBS. The helper links no libobs or Qt.
     - **Teardown off the graphics thread:** stopping a helper waits for it (up to 3 s to quit, then it is killed). Renderers being replaced are handed to a reaper thread, so OBS's graphics thread never waits on one; the module waits for them at unload.
     - **Which preset to blame for a helper that dies:** the one it said it was loading (sent before projectM sees it), or else the one it was rendering. A crash excused by a disconnect also clears the preset from the crash journal, so it gets no strike at the next start either.
     - **Checked in the dev OBS** with fake faults: a caught crash, an uncaught one, a preset hang and a driver stall each recovered as intended, with the right presets blocked. Frames animate in OBS at 60 fps.
     - **Cost:** the extra copy into shared memory is about 1 ms a frame (readback 2.6 ms, up from 1.2–1.5).
     - **Not yet tested:** a real Remote Desktop disconnect.
     - macOS still renders in OBS's process.
   - **A real disconnect, tested twice** (three sources, away for 40 s and then for 10 min): rendering resumed in every source the moment the session reconnected, with no OBS restart.
     - **The driver crashes on a disconnect.** At the moment of the disconnect, AMD's driver crashed in all three helpers at once, at the same instruction: an access violation at `atio6axx.dll+0x162432f`, reading `0xa8`, inside projectM's warp draw (`PerPixelMesh::WarpedBlit`, seen in the minidumps).
     - **So the original "crash on 173" was almost certainly this.** It had the same sequence: an access violation, then a 20 s hang, then `wglCreateContext failed`, and it happened over Remote Desktop.
     - **Such a crash no longer blames the preset.** When a crash is reported, the plugin checks for up to 1.5 s whether the Windows session is disconnecting. If it is, it logs that and blocks nothing. In the second test all three crashes were let off.
   - **Crashes and hangs are strikes now, not blocks** (`PresetLibrary::strike`). A preset is blocked on its second crash or hang. After the first it stays in play, and the source just moves on to another preset.
     - Strikes are kept in `milkdrop-presets.json`. A preset that was loading when OBS died also gets a strike, not a block.
     - Failures that are certain are still blocked at once: projectM rejecting a preset, or a preset that would trip projectM#1053.

## 8. Plan to a shippable feature

1. **Transfer:** `WGL_NV_DX_interop2` path on Windows (shared keyed-mutex D3D11 texture on OBS's adapter, `gs_texture_open_nt_shared`), with readback fallback and a status line.
2. **macOS:**
   - IOSurface path;
   - build and run on macOS (CGL context, projectM via Xcode);
   - fix CI.
3. **Performance:**
   - one render thread and context for all MilkDrop sources (two contexts cost ~25% here);
   - load the next preset into a warm second instance and cut or crossfade to it once it has rendered, so shader compiles never land on a live frame. projectM#1012 (preset preload with background shader compile, targeting 4.3) would make this cheaper;
   - profile on current NVIDIA, AMD and Intel drivers (and current AMD drivers here);
   - mesh size and resolution settings;
   - check frame pacing at 30/60/120 fps.
4. **Black/frozen detection** on our own renders (the luma and motion measure OpenDrop VJ uses, run on preview frames). Covers silent shader failures; feeds the same blocklist and skip setting.
5. **Bad-preset tests:**
   - a test preset set with known crashers and hangers (synthetic: a `while(1)` in an expression, a huge shader);
   - exercise SEH, watchdog and journal in a test harness.
6. **Audio:**
   - move the tempo audio input onto the bus;
   - a gain/AGC setting per source (OpenDrop VJ has one; quiet line inputs need it).
7. **Beat clock:**
   - launch-quantised manual changes;
   - soft cut in bars;
   - an optional phase/BPM injection into presets.
8. **Library:**
   - a preset browser with thumbnails and animated previews (VJ Library dock);
   - favourites and playlists;
   - a background scan (optionally in a helper process);
   - first-run download of `presets-cream-of-the-crop`.
9. **VJ workflow:** decks as mixer channels. Several MilkDrop sources (one per channel) already crossfade through the existing VJ Mixer; check the cost of 4 sources and the shared-context work from step 3.
10. **Packaging:**
    - license notices;
    - projectM source offer;
    - build caching in CI;
    - docs.
