# OBS Projection Mapping

An OBS Studio plugin that maps regions of the OBS canvas onto physical
displays and projectors. Compose content in ordinary OBS scenes; the plugin
renders slices of the program canvas into its own fullscreen output windows.

Runs on Windows and macOS, in OBS 32.2 and newer (checked against OBS 33).

## Install

Requires OBS Studio 32.2 or newer on 64-bit Windows 10 or 11, or macOS 13
or newer on Apple Silicon.

### Windows

1. Download `obs-projection-mapping-<version>-windows-x64.zip` from the
   [latest release](https://github.com/pkmnct/obs-projection-mapping/releases/latest).
   (The `-pdb.zip` next to it holds debug symbols; you don't need it.)
2. Close OBS.
3. Extract the zip into `C:\ProgramData\obs-studio\plugins\`, so you end up
   with `C:\ProgramData\obs-studio\plugins\obs-projection-mapping\bin\64bit\obs-projection-mapping.dll`.
   Windows will ask for administrator permission.
4. Start OBS. **Tools > Projection Mapping Editor** should now be there.

To update, close OBS and replace that folder with the new release. To
uninstall, delete it.

### macOS

1. Download `obs-projection-mapping-<version>-macos-arm64.zip` from the
   latest release and close OBS.
2. Unzip it into `~/Library/Application Support/obs-studio/plugins/`, so you
   end up with `.../plugins/obs-projection-mapping.plugin`.
3. The build is not notarized, so clear the download quarantine flag:
   `xattr -dr com.apple.quarantine ~/Library/Application\ Support/obs-studio/plugins/obs-projection-mapping.plugin`
4. Start OBS. **Tools > Projection Mapping Editor** should now be there.

Update or uninstall by replacing or deleting the `.plugin` folder.

Limits: the plugin finds OBS's libraries in `/Applications/OBS.app` (or, if
it is inside the app bundle, the bundle it is in), so OBS installed
anywhere else, such as `~/Applications` or a renamed beta copy, needs the
plugin placed inside that app's `Contents/PlugIns` instead. Only Apple
Silicon is built and supported; the build scripts accept Intel
(`--arch x86_64`), but it is untested and not released.

If the plugin doesn't appear, check **Help > Log Files > View Current Log**
for a line starting with `[projection-mapping]`.

## Model

```
Surface (the OBS canvas)
 +- Output: one fullscreen window on one monitor
     +- Slice: input quad on the surface -> output quad in the window
```

- One CRT per monitor = one output with one slice.
- A 2x2 video-wall controller = one output with four slices.
- A **preview** output shows the whole surface with every slice outlined.
- Monitors are identified by their connector device path (Windows) or display
  UUID (macOS), so outputs
  stay on the right display across reboots even when monitors share a name.
- The layout is saved inside the OBS scene collection.

Slices are full quads with a projective (homography) mapping in the shader,
so corner-pin keystone needs only an editor. The arrangement view moves
and resizes slices; corner-pin editing is not built yet.

## Usage

1. Open **Tools > Projection Mapping Editor** (or **Open editor** in the
   **Docks > Projection Mapping** control dock).
2. Click **Set up displays**. Every connected display except the one OBS is
   on gets an output, laid out on the canvas at its native size.
3. Click **Identify** to flash each output's name on its physical display.
4. In the arrangement view, drag each box to the part of the canvas that
   display should show. Drag corners to resize (aspect locked; hold Shift to
   free it), hold Alt to disable snapping, and nudge with the arrow keys.
   The canvas thumbnail behind the boxes is live.
5. Optionally size the canvas to the screens: **Fit to boxes** sets the OBS
   base resolution to wrap the arranged boxes with every display at native
   resolution (e.g. three 1024x768 CRTs in an L become 2048x1536), or type a
   size and click **Apply**. Existing scene sources are not moved or scaled.
6. Tick **Outputs live**. **Test pattern** draws an alignment grid instead
   of content.

Precise values, extra slices (for video-wall splitters) and a fullscreen
**preview** output are in the details panel beside the arrangement view. The control dock
keeps **Outputs live**, **Test pattern** and **Identify** at hand during a show.

### Safety

Output windows are borderless, always on top and hide the cursor. To get
out of them at any time, use the "Projection Mapping: Turn outputs off"
hotkey (default **Ctrl+Shift+F12**; rebind it, or bind "Toggle outputs
live" and "Toggle test pattern", in **Settings > Hotkeys**). Projection
outputs never default to the monitor OBS is on, choosing it asks for
confirmation, and outputs are not turned back on at startup while one would
cover OBS.

### Frame rate

OBS draws the outputs once per canvas frame. Set **Settings > Video >
Common FPS Values** to match the displays' refresh rate (usually 60);
at 30 FPS motion judders on 60 Hz displays and projectors.

### HDR

Outputs are drawn as SDR. With an HDR canvas color space (Rec. 2100 PQ or
HLG) highlights clip; the plugin logs a warning when going live.

## VJ Mixer

A second dock, **VJ Mixer**, mixes visuals on stable **channels** instead
of binding hardware to individual sources. Load any source into a channel
from a library and the faders and knobs keep working, with no MIDI remap.

### Model

```
Mix scene (default "VJ Mix"; master effects stay on it)
 +- CH 1 .. CH n   nested scene items, CH 1 at the bottom; filter: Opacity
     +- CH n FX    filters: Chroma Key, Color Correction, Grid, Distort;
                   holds the source
VJ Library         holds every library source so none is destroyed
```

- **Channel effects** are filters on the channel scenes and stay put when
  the source changes. Their order is fixed: key, hue, grid, distort on
  `CH n FX`, and opacity alone on `CH n`, applied after everything else.
  The key comes first so it keys the source's own colours, before the hue
  shift changes them; it is off until turned on.
- **Source effects** (crops, or a key that belongs to one clip) stay on the
  source and travel with it.
- Opacity sits on its own scene so lane previews can show each channel
  *pre-fader*: they render `CH n FX`. Rendering a filter directly does not
  work, because outside the main render libobs re-runs the parent's whole
  filter chain, opacity included.
- Sources are referenced by UUID, so renaming them breaks nothing. Each
  source's placement is remembered when it leaves a channel, stored in
  libobs's own canvas-relative units, so it survives profile switches
  between canvas sizes. Fit, Fill and Stretch are re-applied when the
  canvas changes.
- **Blend modes**: the basic ones (add, subtract, screen, multiply, lighten,
  darken) are OBS's own. Overlay, soft/hard/vivid/linear/pin light, hard
  mix, difference, exclusion, dodge, burn, divide, hue, saturation, colour,
  luminosity, luma keys, stencil, silhouette and luma mask are drawn by a
  *Blend* filter on the mix scene (see [docs/layer-stacks.md](docs/layer-stacks.md)).
  It costs nothing until a channel uses one; without the plugin those
  channels show as Normal.
- The channel scenes are ordinary scenes: the collection still opens
  without the plugin, and MIDI and obs-websocket can target them by name.
- Grid and distort need the obs-shaderfilter plugin (the Windows installer
  offers it). Grid uses the plugin's own `shaders/repeat-grid.shader`;
  distort uses obs-shaderfilter's own `VHS.shader`, with the amount scaling
  its strength. Another shader file can be set for either in the mixer
  settings. Without obs-shaderfilter the mixer still works; those controls
  are greyed out.

### Setting up

1. **Docks > VJ Mixer**, then **Set up...**. It adds the mix scene
   (default `VJ Mix`) with empty channels and a `VJ Library` scene. It
   never switches the program, which may be going out to a projector; in
   studio mode the mix scene goes to the preview. Switch to it when ready.
   If the mix scene already is the program scene, its new channels are
   empty, so the output does not change.
   Nothing already in the collection is changed or removed. Setup stops if
   `VJ Library`, `CH n` or `CH n FX` already exist, or if the mix scene
   exists and has sources in it: rename them, choose another mix scene in
   Settings, or set up in a new scene collection. The mix scene cannot be
   named like one of the mixer's own scenes.

   The default mix scene changed from `Main Scene` to `VJ Mix`. Collections
   already set up keep the name they saved; one not set up yet keeps
   `Main Scene` only while that scene is empty or missing.
2. Connect a controller (see MIDI controllers below). Coming from
   obs-midi-mg, open **MIDI... > Mappings > Import from obs-midi-mg...**,
   then disable those bindings in obs-midi-mg so nothing acts twice.

### Docks and layout

The mixer is three docks, so each can be placed, tabbed or floated on its
own: **VJ Mixer** (snapshots, lanes, MIDI), **VJ Library** (the source
tiles) and **VJ Master** (master fader and blackout). **Reset layout** in
the VJ Mixer dock, or **Tools > Dock Layouts > Reset VJ Layout**, puts them
in a default arrangement and leaves OBS's own docks alone; **Restore
Previous Layout** undoes it, back to the layout from before the first reset
since the last restore or saved layout applied. Setup does the same if you tick "Arrange the
plugin's docks"; otherwise it just opens VJ Library and VJ Master next to
VJ Mixer. **Save Current Layout...** keeps a named arrangement to
switch back to later.

Upgrading from a build where the library and master were inside VJ Mixer:
on the first start, if VJ Mixer is open, VJ Library and VJ Master open next
to it. Otherwise find them under **Docks**.

### The dock

- **Lanes**, one per channel, in the mix scene's order: a pre-fader live
  preview, the source picker (or drag a library tile onto the lane),
  **Reset** (clear the source's transform and crop and size it to the full
  output) and Fit / Fill / Stretch, media transport (play/pause, restart, previous,
  next; speed for media sources), the opacity fader and hue dial (both
  follow MIDI live; a channel faded to zero stops rendering), mute, grid on/off with tile counts, distort, the
  chroma key, blend mode, the crossfade time, and **Channel FX...** /
  **Source FX...** for the full filter dialogs.
- **Chroma key**: **Key** turns it on; the swatch picks green, blue,
  magenta or a custom colour, and **Pick** takes the colour from the
  preview: the lane shows the loaded source unkeyed (the program is not
  affected) until you click the colour to key out (right-click cancels).
  While the key is on, similarity, smoothness and spill reduction sliders
  show under it. Snapshots save the key with the other channel effects.
- **Crossfade on swap**: with a crossfade time set, loading a source fades
  it in over the old one using scene item show/hide transitions.
- **Library** (its own dock): live tiles of the sources and scenes you have
  added, in collapsible groups: **Clips** (your clip folders, see
  [Browsing clips](#browsing-clips), and clip and media sources),
  **Generative & visualizers**, **Cameras & captures**, **Scenes** and
  **Other**. The filter searches every group. **+** creates a new source of
  any type, adds an existing source or scene, or adds a clip folder; the
  trash can removes the selected one
  (a source used in no other scene is deleted, after asking; one loaded in a
  channel must be unloaded first); the gear and filter buttons open its
  properties and filters. Right-click a tile to load it into a channel or
  rename it. Drag a tile onto a lane, or select a lane and double-click the
  tile. Loads wait for the Tempo dock's **Launch** setting (next beat, next
  bar...): the tile shows an amber "next CH n" badge until then. A blue
  badge shows the channels a source is loaded in. Turn off **Live
  library previews** to save GPU; tiles then refresh about once a second.
- **Master**: a master fader (the `Master` filter, always last on the mix
  scene) and **Blackout**, which fades to black over the blackout time
  (0 = cut) and back again. Each other filter on the mix scene gets an
  on/off toggle and its main parameter.
- **Snapshots**: save every channel's source, effects and blend mode;
  click to recall them all at once (with crossfades), right-click to save
  over, rename or delete. Opacity and mute are left out unless enabled in
  the settings, so a recall never fights the physical faders.
- **Settings**: mix scene, shader paths, channel count (raising it stops
  if the new `CH n` or `CH n FX` scenes already exist; lowering it keeps
  the extra scenes and takes them off air), how new and reset sources fill
  the output (stretch, fill or fit; sources added to the library start this
  way), default crossfade, blackout time, preview rate.

Hotkeys (Settings > Hotkeys, unbound by default): **VJ Mixer: Blackout**
and **VJ Mixer: Recall snapshot 1-8**.

Previews are rendered only while the dock is visible: one texture for all
of them, read back without stalling the GPU.

### MIDI controllers

The mixer reads MIDI itself (through
[libremidi](https://github.com/celtera/libremidi): WinMM on Windows,
CoreMIDI on macOS, ALSA on Linux). Controls bind to mixer controls such as
"CH 3 opacity", "Blackout" or "Snapshot 2", never to OBS sources or filters
by name, so renaming or swapping sources never breaks a mapping.

- **Profiles** describe a controller: its controls (what each sends) and
  its **strips**, groups of controls with a role each (fader = opacity,
  knob = hue) that drive whichever channel the strip is linked to. Strip
  *n* drives CH *n* until relinked from the picker in a lane's header.
  **Banks** shift every strip by the bank size (the stepper in the dock's
  top bar), so six strips reach CH 7-12. On first start a built-in
  profile for a connected controller is picked; **Akai MPD24** and
  **Generic** ship with the plugin.
- **MIDI learn**: right-click any lane control, master control or snapshot
  button and choose **Learn MIDI...**, then move a control. A dot marks
  controls that MIDI drives; the tooltip says by what. **Forget MIDI**
  removes it. Learned mappings override a strip's role on the same control.
- **Pads that load**: right-click a library tile or clip and choose **MIDI
  pad: load into** to make a pad load it into a lane, on the Tempo dock's
  **Launch** boundary. In the MilkDrop Presets dock, **MIDI pad: play on**
  makes a pad play that preset on a chosen MilkDrop source.
- **Soft takeover**: after a value changes from elsewhere (the dock, a
  snapshot, a bank switch) a fader or knob does nothing until it reaches
  that value. The lane shows "Pick up: fader at 40%" meanwhile.
- **MIDI...** (top bar) opens the settings: the profile and input ports
  (with activity lights), strips and bank size, the mapping table (button
  mode toggle / momentary / trigger, invert, pick up), import from
  obs-midi-mg, and a live monitor of every message and what it did.

Settings are per machine (`plugin_config/obs-projection-mapping/midi.json`),
since the controller belongs to the computer, and mappings name mixer
controls that every collection has. With Windows MIDI Services installed
(Windows 11) ports are shared, so obs-midi-mg and other apps can keep the
controller open too.

A profile is a JSON file; **Save profile...** writes the current one to
share, and **Load profile...** adds one:

```json
{
  "name": "My Controller",
  "port_match": "MyCtl",
  "bank_size": 8,
  "controls": [
    {"id": "F1", "label": "Fader 1", "type": "cc", "channel": 1, "number": 1, "kind": "absolute"},
    {"id": "E1", "label": "Encoder 1", "type": "cc", "channel": 1, "number": 16,
     "kind": "relative", "relative": "twos_complement"},
    {"id": "P1", "label": "Pad 1", "type": "note", "channel": 10, "number": 36, "kind": "button"}
  ],
  "strips": [
    {"name": "Strip 1", "controls": [{"control": "F1", "role": "opacity"}, {"control": "E1", "role": "hue"}]}
  ]
}
```

- `port_match`: ports whose name contains it (any case) are opened.
- `type`: `cc`, `note`, `pitch_bend` or `program`. `kind`: `absolute`
  (faders, knobs), `relative` (encoders: `twos_complement`,
  `binary_offset` or `sign_magnitude`) or `button`.
- Strip roles: `opacity`, `hue`, `mute`, `grid`, `grid_width`,
  `grid_height`, `distort`, `distort_amount`, `key`, `key_similarity`,
  `key_smoothness`, `key_spill`, `crossfade_ms`,
  `next_source`, `previous_source`, `cycle_fit`, `media_play_pause`,
  `media_restart`, `media_next`, `media_previous`, `select_lane`.

To find out what a controller sends, use the monitor, or run
`midi-probe` (built with the plugin; no OBS needed): with no arguments it
lists ports, and `midi-probe mpd24` prints every message from matching
ports.

### Ableton Link

The tempo clock joins the [Ableton Link](https://www.ableton.com/link/)
session on the local network (on by default; tempo settings). While any
other Link app is in the session (Ableton Live, Traktor, Rekordbox, Serato,
phone apps) the clock follows its tempo and beat exactly, with bars at the
plugin's beats per bar. Alone in the session it reports nothing, so the
clock falls back to the next input or the internal tempo.

- **Start/stop sync** (off by default) follows the session's play state;
  the other apps need it on too.
- **Send tempo changes to the session** (on by default): when the internal
  tempo drives the clock (no peers, or the clock set to Internal), a tempo
  typed, tapped or set here is sent to the session, so the plugin can lead.
  A tempo heard from an input is never sent back.

`link-probe` (built with the plugin; no OBS needed) joins the session and
prints the peers, tempo and beat as the plugin sees them;
`link-probe --tempo 128` is a peer that sets the session to 128 BPM.

### MIDI clock

The tempo clock follows MIDI clock (24 pulses per beat) from one input
port, chosen in the tempo settings: a DJ mixer, CDJ, drum machine or DAW.
The tempo is fitted over the last four beats, so a jittery clock still
reads steady, and a tempo change is followed within a beat. **Start** makes
the next pulse beat 1 of a bar and **song position** sets the position;
**stop** pauses beats, and a clock that keeps running while stopped still
gives the tempo. Without either, beats are counted from the first pulse.

The clock port is opened apart from the mixer's controllers. On macOS,
and on Windows with Windows MIDI Services (Windows 11), one port can serve
both; with plain WinMM a port usually opens only once, so a clock port
can't also be a controller.

### Pro DJ Link

The tempo clock can follow Pioneer CDJ and XDJ players on a Pro DJ Link
network. Turn it on in the tempo settings (it is off by default, because
listening opens UDP ports and the Windows firewall asks about them). Each
beat a player sends sets the tempo (the track's BPM times the pitch) and
the position in the bar. Players send beats only while they play tracks
analysed by rekordbox.

- **Follow**: **Auto** follows the tempo master, else the on-air deck, else
  any playing deck, and stays with a deck while it keeps its place in that
  order. Or pick player 1-6 to always follow it.
- **Network**: the interface the players are on, or **Any**.
- **Join as virtual player 7**: by default the plugin only listens to
  broadcasts (keep-alives on port 50000, beats and the mixer's on-air
  channels on 50001), which needs nothing from the network. Players report
  which deck is master only in status packets sent to devices that join
  the network, so following the master needs this. Without it, the on-air
  deck (with a DJM connected) or a playing deck is followed.

Running on the same computer as rekordbox: rekordbox (and Pioneer's PRO
DJ LINK service, which comes with its drivers) opens the Pro DJ Link ports
without sharing them, so the plugin can't listen there; the status line
names the program holding the port. Use Ableton Link instead: turn on
**LINK** in rekordbox and the clock follows it. Pro DJ Link is for when OBS
runs on its own computer on the players' network. If only the keep-alive
port (50000) is taken, the plugin still follows beats, without device
names.

`prodj-probe` (built with the plugin; no OBS needed) lists interfaces and
prints the beats of the player it would follow, with the same options.

### Audio

The tempo clock can follow the beat of any OBS audio source: a DJ mixer's
line in, a microphone in the room, desktop audio, a media source. Choose
it in the tempo settings under **Audio** (none by default, which is off).
An input device can be chosen straight from the same list (**Line in /
audio device**), with no OBS source needed: see
[Line-in from a DJ mixer](docs/line-in.md).

- The detector looks for onsets (weighted toward kicks and bass), finds
  the tempo between 70 and 180 BPM and tracks the beat's phase. It needs
  about 8 seconds of music to lock on, and follows tempo changes within a
  few seconds.
- The beat drives the clock only while the detector is sure of it, so a
  quiet room, noise or a breakdown don't: the clock carries on at the last
  tempo. **Sensitivity** sets how sure it must be; raise it for quiet or
  busy music, lower it if noise moves the clock.
- The status shows the source, the tempo and the confidence. Other inputs
  (Pro DJ Link, Ableton Link, MIDI clock) win over audio when present.
- The source is kept by its ID, so renaming it is fine; if it is deleted
  the input waits for it. It is analyzed whether or not it is muted in
  OBS.
- The input's level meter, gain, channel pair, stereo/mono and visual
  offset are under the source list. A negative offset makes the beat clock
  lead, to make up for projector lag.

### Roadmap

1. MIDI feedback: LEDs and motor faders following the mixer, and pad lights
   for loaded channels and the active snapshot.
2. Built-in effect filters (grid, VHS, mirror, kaleidoscope, feedback)
   instead of external shader files.
3. An Arena-style clip grid per channel, decks, per-clip presets and media
   cue points.
4. More tempo: modulators on mixer controls (see docs/mixer-modulation.md;
   the filter itself is in, see Audio modulation), tempo-synced
   crossfades and autopilot. (The clock, its inputs and Beat Modulate are
   in; see Tempo.)
5. An A/B crossfader and channel groups (designed in
   [docs/layer-stacks.md](docs/layer-stacks.md)).
6. Solo and a cue output: any lane's pre-fader preview on the console
   display through projection mapping.
7. Native OSC. obs-websocket already works, since channels are ordinary
   scenes and filters.
8. Routing channels to projection-mapping slices and outputs.

## Tempo

One beat clock runs inside OBS for the whole plugin. It follows your DJ
gear or software when it can, and keeps time on its own when it can't.
Clips, the Beat Modulate filter and quantized snapshot recalls all read it,
and so can other plugins and scripts.

### The Tempo dock

**Docks > Tempo** shows the BPM, the input driving the clock and the beat
in the bar (beat 1 is marked). From there:

- **Tap**: tap the beat. The first tap of a series is beat 1 of the bar.
  While an external input drives the clock, a tap only marks beat 1.
- **Resync**: now is beat 1. **<** and **>** nudge the beat.
- **Follow**: **Auto** follows the first live input, in this order: Pro DJ
  Link, Ableton Link, MIDI clock, audio. Or pick one input. When nothing
  is live, the internal tempo carries on at the last tempo heard.
- **Internal**: the tempo and beats per bar used when no input drives.
- **Launch**: snapshot recalls wait for the next beat or bar, so changes
  land on the beat (Immediately turns it off).
- **Inputs**: each input's status; green drives the clock, amber is live.
  **Settings...** sets them up.

Tap, resync and nudge are hotkeys (**Settings > Hotkeys**, "Tempo: ...")
and MIDI targets (**MIDI... > Mappings**). A tap sent by MIDI is timed
from when the message arrived.

The tempo also shows in OBS's **status bar**, at the bottom of the
window: the beat boxes and the BPM, so it stays visible with the dock
closed. Click it to open the Tempo dock. To hide it, right-click it, or
untick **Show the tempo in OBS's status bar** under **Settings... >
Display**.

Tempo settings are per machine
(`plugin_config/obs-projection-mapping/tempo.json`).

### Beat Modulate filter

Add **Beat Modulate** to any source (camera, image, browser, scene) to
move something on the beat. An LFO sweeps between **Low** and **High**
every chosen length (1/16 beat to 64 beats), shaped as sine, triangle,
saw, square, pulse (a flash that decays) or random. It modulates:

- **Opacity**, **Brightness** or **Zoom in**, in percent, drawn by the
  filter itself, or
- **a setting** of the source or of another filter on it: any number, such
  as a colour correction's hue, a shader parameter or a crop. Low and High
  are then in that setting's own units.

Stack several to combine them. Phase offsets let two filters alternate.

### Audio modulation

The same filter (now **Beat / Audio Modulate**) can be driven by the music
instead of the beat: set **Driven by** to **Audio** and everything it can
move (opacity, brightness, zoom, or any numeric setting of the source or a
sibling filter) follows a band of the sound. Kick to zoom, mids to a hue,
highs to a shader's glitch amount: one filter each, all reading the same
analysis.

- **Audio source**: any OBS audio source, the **Master mix** (everything
  OBS outputs), or an input device (**Line in: ...**, see
  [Line-in from a DJ mixer](docs/line-in.md)): a capture of its own that
  drives visuals only and is never in the stream or recording. A source is
  kept by its ID, analyzed whether or not it is muted, and picked up again
  if it appears later. Each input is captured and analyzed once, no matter
  how many filters, beat detectors and visualizers use it.
- **Input level, gain, channels and offset...**: the input's meter and its
  shared settings (input gain, channel pair, stereo/mono, visual offset).
  The filter's own **Gain** below is for this filter only.
- **Band**: **Lows** (kick, bass), **Mids**, **Highs** (hats, cymbals),
  **Everything**, or a **Custom** frequency range. The crossovers (lows end
  at 200 Hz, highs start at 2 kHz by default) are set per filter, so one
  filter can listen to 40-90 Hz for a kick and another to 3-8 kHz.
- **Follow**: the **level** (an envelope with **Attack** and **Release**)
  or **peaks**: a hit fires 100% and fades over the release time, with a
  **Peak sensitivity**.
- **Gain** (dB) and **Gate / threshold** (%): the level scale is -60 dBFS
  to 0, so quiet music wants some gain, and a gate keeps the noise floor
  and the other instruments from moving the effect. Levels under the gate
  are 0; the rest is stretched to fill 0-100%.
- **Amount** (0-200%), **Curve** (positive keeps small values small,
  negative lifts them) and **Smoothing** (ms) shape the result, for the
  beat LFO too. **Low** and **High** are the values at no and full
  modulation; swap them to invert.

Filters saved as Beat Modulate before this keep working unchanged: they
have no modulator setting and stay on the beat, with amount 100%, curve 0
and no smoothing.

For code: the analysis is `core/audio-analysis.hpp` (no OBS: spectrum,
envelope, onsets, shaping, with tests), input conditioning is
`core/audio-input.hpp` (channel pair, mono, gain, offset, the raw stereo
ring, meter; tested), and the bus is `plugin/audio/audio-feed.hpp`:
`Feed::acquire(key)` with a source UUID, `""` for the master mix,
`"mix:<n>"` for another track or `"line:<device id>"` for an input device,
then `read(cursor, fn)` for spectrum frames, `addBlockListener` for mono
blocks with their time, or `readStereo(cursor, out, max)` for raw audio.
`Feed::allChoices()` is the one source picker. The mixer's design for modulating its
controls is in `docs/mixer-modulation.md`.

### For other plugins and scripts

The clock is on libobs's global proc and signal handlers:

```
proc   void pm_tempo_get(out float bpm, out float beat, out int quantum,
                         out string source, out bool playing)
proc   void pm_tempo_tap()
proc   void pm_tempo_resync()
proc   void pm_tempo_set_bpm(in float bpm)
proc   void pm_tempo_nudge(in float beats)
signal void pm_tempo_beat(int beat, int beat_in_bar, int bar, float bpm)
signal void pm_tempo_bar(int bar, float bpm)
```

`beat` counts beats on a continuous timeline, and bars start on multiples
of `quantum`. The signals fire on the graphics thread.

## Clips

**Add Source > Clip** plays a video file in time with the plugin's tempo
clock (tap, MIDI clock, Ableton Link and the other tempo inputs). It is an
ordinary OBS media source, so it works in any scene and in VJ Mixer
channels, whose transport buttons drive it.

### Modes

- **Beat lock** (the default): every frame the clip shows the media time
  that puts its downbeat on the launch beat and on every loop after it.
  It follows tempo changes and nudges at once and never drifts, however
  long it runs.
- **Speed follow**: plays from where it is at the clock's tempo divided by
  the clip's (speed changes are eased in and never restart it). Phase can
  wander, as with the old mpv prototype; use it for clips without a clear
  loop.
- **Free**: plays at normal speed.

Beat lock and speed follow need the clip's BPM; without one the clip
plays free (the properties say so).

The clip plays as **Clip BPM x BPM multiplier**, so a clip whose visual
rhythm is 43.1 BPM with a multiplier of 3 plays as 129.3 BPM. **Loop
start** and **Loop end** (0 = the end of the file) set the loop; the
**Downbeat** is where beat 1 of a bar is, and every launch starts there.
**Beats per loop** (0 = auto) is the loop length at the clip's tempo,
rounded to whole beats. With **Loop** off the clip plays one pass and
holds its last frame.

### Launching

**Launch quantize** (off, next beat, next bar, every N beats) decides when
the clip starts: when it goes on air, on **Restart**, and on **Play**
after **Stop**. Until then it holds the downbeat frame. **Pause** freezes
the picture; in beat lock, playing again re-locks to the clock. **Next**
and **Previous** move one bar; seeking (the media slider) moves the lock's
phase.

Audio is not played: VJ clips are usually silent.

### Browsing clips

The VJ Library's **Clips** group browses folders of video files: right-click
**Clips** (or **+ > Clip folder...**) to add one. Each folder lists its
clips, with its subfolders nested below, as thumbnails (the downbeat frame,
cached in `plugin_config/obs-projection-mapping/clip-thumbnails`) with
their tempo (BPM x multiplier) from the sidecar. The folders are kept per
computer, in `clip-library.json`, and rescanned when they change.

Drag a clip onto a lane, double-click it to load it into the selected lane,
or right-click it for **Load into**. The first load makes a Clip source for
it in the library (named after the file); later loads reuse it, so its
settings stay with the clip. The load waits for the Tempo dock's
**Launch** boundary: the clip starts decoding at once, holds its downbeat
frame, and drops into the channel with its downbeat on that beat or bar.

Clips showing **? BPM** have no tempo yet. Right-click **Clips** or a
folder and choose **Analyse clips without a tempo** to analyse them in the
background (the bar under the tiles shows progress and can cancel); the
results are written to each clip's sidecar, so the Python player sees them
too. **Analyse tempo** on a clip analyses one again. Analysing also converts
the clip to [HAP](#hap-the-vj-codec) beside the original, so it plays from
the GPU. A clip with a converted file is listed once, under its own name.

Right-click a clip for more:

- **Re-label...** gives it a label to show instead of its file name. Clips
  sort by label within their folder, so "01 Intro", "02 Drop" put them in
  your own order. The file is not renamed, and labels are kept per computer.
- **Filters...** opens the filters of its Clip source, made first if it has
  none. They apply whenever the clip plays, in any lane.
- **MIDI pad: load into** learns a pad that loads the clip into a lane.

### Codecs and memory

Beat lock needs any frame at any moment. If the loop's decoded frames fit
the **Frame cache limit** (default 1024 MB per clip, and 4 GB for all
clips together), the whole loop is decoded once into memory, nearest the
playhead first, and kept while the source is shown. Larger loops stream:
the clip decodes half a second ahead of the playhead and keeps the first
half second of the loop and of the downbeat ready, so wrapping round and
relaunching do not wait. The status line in the properties says which.
Frames are freed when the source is no longer shown.

Rough sizes per decoded frame: 1080p 4:2:0 8-bit (H.264, MJPEG) 3 MB, so
10 seconds at 30 fps is 0.9 GB; 4:2:2 10-bit (ProRes 422, DNxHR HQX) 8 MB;
HAP kept compressed 1 MB (Hap) or 2 MB (Hap Alpha, Hap Q).

Best for beat lock are intra-only codecs, where every frame decodes on its
own, so streaming jumps anywhere at once:

- **HAP**, the plugin's VJ codec (below)
- **ProRes** (`-c:v prores_ks -profile:v 1`), **DNxHR**
  (`-c:v dnxhd -profile:v dnxhr_sq`) or **MJPEG** (`-c:v mjpeg -q:v 3`)

Long-GOP H.264 and HEVC work, best when the loop fits the cache. When
they stream, a jump (wrapping round past the pinned start, a relaunch, a
seek) decodes on from the keyframe before it, which can show the previous
frame for a moment; encode them with short keyframe intervals (`-g 15`).

### HAP: the VJ codec

A HAP frame is a GPU texture (DXT/BC blocks, Snappy-packed), so the Clip
source unpacks it and uploads the blocks as they are: no decoding, and the
frame cache holds the compressed frames, 1/8 (Hap) or 1/4 (Hap Alpha,
Hap Q) of the memory of RGBA. A 16 second 1080p30 loop is 0.5 GB as Hap,
where RGBA is 4 GB and would only stream. The status line says "GPU".

| Format | Texture | Good for |
| --- | --- | --- |
| Hap | DXT1, RGB | most clips; smallest |
| Hap Alpha | DXT5, RGBA | clips with transparency |
| Hap Q | scaled YCoCg in DXT5, converted by a shader | gradients and fine colour; twice Hap's size |

Hap clips (`Hap1`, `Hap5`, `HapY` in a `.mov`) from any encoder play this
way, including Resolume's Alley and ffmpeg's `-c:v hap` (`-format hap_q`,
`hap_alpha`). Other HAP variants (Hap R, Hap Alpha-only, Hap Q Alpha) and
HAP in a GPU that cannot map a compressed texture fall back to FFmpeg's
decoder on the CPU, as every other codec does. `PM_CLIP_CPU=1` in the
environment forces that, for comparing.

**Resolume DXV** clips: OBS's FFmpeg includes the DXV decoder (it is
registered; the variants FFmpeg handles are not all of Resolume's, and none
was available here to try), so they open like any other clip, decoded on the
CPU. Convert
them to HAP for the GPU path.

#### Convert for VJ

The Clip source's properties end with **Convert for VJ to**: choose Hap,
Hap Alpha or Hap Q, then **Convert this clip** (the source switches to the
result) or pick a **Folder to convert** (with **Include subfolders**) and
**Convert folder**. The converted file is `name.hap.mov` (`.hapa.mov`,
`.hapq.mov`) beside the original, which is kept; audio is not. The
`.vj.json` sidecar (BPM, loop, downbeat) is copied to it, or written from
the source's settings if the original had none, since a transcode keeps the
clip's time line. Converted files are skipped on the next run. A Clip source
set to the original plays the converted file when there is one. A 1080p30
clip converts at roughly twice real time.

OBS's FFmpeg has no HAP encoder (it needs libsnappy), so the plugin
encodes HAP itself: FFmpeg decodes the clip, [stb_dxt](https://github.com/nothings/stb)
compresses each frame to DXT, [Snappy](https://github.com/google/snappy)
packs it, and FFmpeg's MOV muxer writes the file. That needs no extra
installs on Windows or macOS, and any codec OBS's FFmpeg decodes can be a
source. For scripts and the clip library dock the same is
`pm::clip::convertToHap` and `convertFolder` in
`src/plugin/clip/clip-convert.hpp`, which block until done and report
progress and cancel through a callback (call them from a thread of your
own). The `hap-convert` tool does it from a command line:
`hap-convert hap_q clip.mp4 folder`, with the OBS FFmpeg DLLs on `PATH`.

### Sidecar files

If `<file>.vj.json` (for example `flower.mp4.vj.json`, or `flower.vj.json`)
sits next to the media, its values are the clip's defaults: anything set
in the properties wins, and clearing a field brings the sidecar's value
back. The fields are the old prototype's `video_mapping.json` ones:

```json
{
  "bpm": 43.1,
  "bpm_multiplier": 3.0,
  "loop_start": 0.0,
  "loop_end": 19.15,
  "downbeat_start": 3.997
}
```

`loop_beats` may be added too. **Save to sidecar** writes the current
values.

### Analysis

**Analyze** (in the properties) decodes the first two minutes of the clip
on a background thread, small, and fills in the fields:

- **Clip BPM** from the visual rhythm: how much each frame differs from
  the one before (brightness, hue and saturation histograms, edges,
  contrast), autocorrelated; the multiplier is set to bring it into 80-160
  BPM
- **Loop end**: the frame after which the clip carries on best from its
  start, matched over several frames; the whole clip if none is seamless
- **Downbeat**: the beat phase where the changes (flashes weighted up)
  line up, then the beat of the bar with the strongest accent

Check the result by eye: a clip without a clear visual pulse gives no or
a meaningless tempo. Run OBS with `--verbose` to log, for each clip, the
beat, the media time and the frame shown on every beat.

## Building from source

See [CONTRIBUTING.md](CONTRIBUTING.md).

## License

GPL-3.0, see [LICENSE](LICENSE). Bundles
[Ableton Link](https://github.com/Ableton/link) (GPL-2.0-or-later, used
under GPL-3.0) and [libremidi](https://github.com/celtera/libremidi).
