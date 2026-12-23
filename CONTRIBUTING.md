# Contributing

## Layout

- `src/core/` - geometry and data models (mapping, VJ mixer, MIDI), no OBS
  or Qt dependency (unit tested)
- `src/plugin/` - OBS module: dock, output windows, renderer, persistence
- `src/plugin/mixer/` - VJ Mixer: channel manager, dock, preview atlas
- `src/plugin/tempo/` - the tempo service and its inputs (Pro DJ Link)
- `src/plugin/midi/` - MIDI input (libremidi), routing to the mixer, the
  MIDI dialog, profiles and import from obs-midi-mg
- `src/plugin/clip/` - the Clip source: FFmpeg decoding (OBS's own
  libraries), the frame cache and clip analysis
- `data/effects/projection.effect` - slice mapping shader
- `data/midi-profiles/` - built-in controller profiles
- `tests/` - core tests, and save/load tests (layout, mixer, MIDI) against
  libobs
- `tools/` - `midi-probe` (lists MIDI ports and prints messages, no OBS
  needed), `prodj-probe` (prints the beats of Pro DJ Link players)
- `scripts/setup-obs-sdk.ps1`, `scripts/setup-obs-sdk.sh` - fetch and build the OBS SDK into `.deps` (Windows, macOS)
- `buildspec.json` - the OBS version the plugin builds against

Platform code is split by file: `monitors-windows.cpp` / `monitors-macos.cpp`
(display identity), and the `#ifdef`s in `output-window.cpp` with
`output-window-macos.mm` (window placement and level).

## Requirements

### macOS

- macOS 13 or newer, Xcode (OBS requires the Xcode generator) with its
  first-launch components installed, CMake 3.28 or newer, Git

```
scripts/setup-obs-sdk.sh
cmake --preset macos
cmake --build --preset macos
ctest --test-dir build_macos -C RelWithDebInfo --output-on-failure
cmake --install build_macos --config RelWithDebInfo --prefix ~/Library/Application\ Support/obs-studio/plugins
```

The build is ad-hoc signed so it loads locally. The SDK is built for the
host architecture (`--arch x86_64` for Intel).

### Windows

- Windows 10 or 11, x64
- Visual Studio 2026 with the "Desktop development with C++" workload and
  the Windows 11 SDK (10.0.26100)
- CMake 3.28 or newer
- Git

## Building

Fetch and build the OBS SDK once (about 10 minutes; it downloads roughly
1 GB into `.deps`):

```
powershell -ExecutionPolicy Bypass -File scripts\setup-obs-sdk.ps1
```

This builds only `libobs` and `obs-frontend-api` from the OBS release
pinned in `buildspec.json`, together with the prebuilt dependencies and Qt6
that the release uses. Rerunning it does nothing once it's up to date.

Then build the plugin and run the tests:

```
cmake --preset windows-x64
cmake --build --preset windows-x64
ctest --test-dir build_x64 -C RelWithDebInfo
```

The core library and its tests build without OBS:
`cmake --preset core-only`, `cmake --build --preset core-only`,
`ctest --test-dir build_core -C Debug`. The `ci-core` preset builds the
same with warnings as errors (`cmake --preset ci-core`,
`cmake --build --preset ci-core`, `ctest --preset ci-core`).

MIDI input (`PM_BUILD_MIDI`, on by default) fetches
[libremidi](https://github.com/celtera/libremidi), pinned by commit, at
configure time; it needs no OBS or Qt, so the core presets build it and
`midi-probe` too, on Windows, macOS and Linux (ALSA headers optional).

The plugin build also fetches [Ableton Link](https://github.com/Ableton/link)
(header-only, pinned by commit, with its asio submodule) and builds
`link-probe`, which joins the Link session and prints what the plugin sees.

## Running it

Install into an OBS that matches `buildspec.json` (or is newer). To test
against your installed OBS, configure with the release layout and install
into its plugin folder from an administrator prompt:

```
cmake --preset windows-x64 -DPM_PACKAGE_LAYOUT=ON
cmake --build --preset windows-x64
cmake --install build_x64 --config RelWithDebInfo --prefix C:\ProgramData\obs-studio\plugins\obs-vj
```

### Against an OBS source build

To debug into OBS itself, build OBS from source (see the OBS wiki "Build
Instructions For Windows") at the tag in `buildspec.json`, then install its
SDK into the build tree:

```
cmake --install <obs>/build_x64 --config RelWithDebInfo --component Development --prefix <obs>/build_x64/sdk
```

With CMake 4.x the OBS dependency step can fail with "Can't restore time"
while extracting the Qt6 or CEF zips. Verify the zip against the hash in
the OBS `CMakePresets.json`, extract it with `tar -xmf <zip> -C <dest>`, and
write that hash to `.deps/.dependency_<name>_x64.sha256`.

Then point the build at the checkout with `OBS_SOURCE_DIR` (it takes
precedence over `.deps`) and install into the OBS rundir:

```
set OBS_SOURCE_DIR=D:\Repositories\obs-studio
cmake --preset windows-x64
cmake --build --preset windows-x64
cmake --install build_x64 --config RelWithDebInfo --prefix %OBS_SOURCE_DIR%\build_x64\rundir\RelWithDebInfo
```

Run the development OBS with `obs64.exe --portable` from
`rundir\RelWithDebInfo\bin\64bit` to keep its config separate from an
installed OBS.

## Continuous integration

`.github/workflows/build.yml` runs on every pull request and every push to
`main`. A quick job builds and tests the core with the `ci-core` preset on
Windows and Linux. The main job builds the OBS SDK (cached until
`buildspec.json` or the setup script changes), builds the plugin with
warnings as errors, runs all the tests, and uploads the release zip as a
workflow artifact, so any PR build can be downloaded and tried.

A third job builds and tests the plugin against the newest OBS, pinned in
`ci/buildspec-obs33.json`. Releases are built against `buildspec.json`, the
oldest OBS we support, because OBS refuses a plugin built for a newer
libobs; the extra job catches APIs that newer OBS deprecates or removes
(deprecation warnings are errors there). Keep that file at the latest OBS
release.

## Releasing

1. Bump `VERSION` in the `project()` call in `CMakeLists.txt` and merge it
   to `main`.
2. Tag that commit and push the tag:

   ```
   git tag v0.2.0
   git push origin v0.2.0
   ```

The workflow checks that the tag matches the CMake version, builds, and
publishes a GitHub release with the plugin zip, a debug symbols zip, and
notes generated from the merged pull requests. A tag with a suffix, such as
`v0.2.0-beta.1`, is published as a prerelease.

## Updating OBS

Two files pin OBS: `buildspec.json`, the oldest OBS the plugin supports and
the one releases build against, and `ci/buildspec-obs33.json`, the newest,
which CI only checks against. Moving `buildspec.json` forward drops support
for older OBS, so do it deliberately and update the README's requirement.
Rename the CI file when its major version changes.

In either file, set `version` to the new OBS tag and `commit` to the
commit it points at: the `refs/tags/<version>^{}` line of
`git ls-remote https://github.com/obsproject/obs-studio.git "refs/tags/<version>*"`.
Build a spec other than `buildspec.json` with
`scripts/setup-obs-sdk.ps1 -Buildspec <file>` (or `--buildspec` on macOS).
The setup script refuses a tag that doesn't match the commit, and reads
the matching dependency versions and hashes from that release.
