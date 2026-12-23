# The audio bus (for developers)

Everything audio-reactive listens through `pm::audio::Feed` (`src/plugin/audio/audio-feed.hpp`). Each input is
captured once. One OBS capture callback feeds:

| Consumer | API | Thread |
| --- | --- | --- |
| Band modulation (Beat / Audio Modulate) | `read(cursor, fn)`: a power spectrum every 10 ms | caller |
| Beat detection (tempo `AudioInput`) | `addBlockListener(fn(mono, count, rate, ns))` | the feed's worker |
| Visualizers (MilkDrop) | `readStereo(cursor, out, maxFrames)`: interleaved stereo | caller |

## Keys

| Key | Input |
| --- | --- |
| `""` or `"mix:1"` | the master mix (OBS output track 1); both name the same feed |
| `"mix:2"` .. `"mix:6"` | another output track |
| `"<uuid>"` | an OBS source with audio, by UUID |
| `"line:<device id>"` | an input device. The feed creates and owns a private `wasapi_input_capture` / `coreaudio_input_capture` / `pulse_input_capture` for it. |

`Feed::allChoices()` lists them for a picker. It shows the master mix, then sources, then a disabled heading, then
devices. `pm::audio::fillSourceCombo` fills a `QComboBox` with that list, and `InputPanel` shows an input's meter and
settings.

## Why a line-in never reaches the stream

The line-in's capture source is **private**. It is not in the scene collection, OBS's mixer or `obs_enum_sources`.
It is also in **no scene and no output channel**.

- Its capture callbacks still fire. `obs_source_output_audio` → `source_output_audio_data` →
  `source_signal_audio_data` runs for every source that outputs audio, whether it is private or active.
- It is never mixed. `audio_callback` (libobs `obs-audio.c`) only makes root nodes of sources under a view's
  channels. Every audio source is rendered, but only root nodes are mixed into the tracks, so this one reaches no
  stream, recording or monitor.
- To be safe anyway, its mixer tracks are set to 0 and its monitoring to none.

A public source would show in OBS 32's mixer only when pinned (`mixer_pinned` private setting). Its sync offset
does not apply to capture callbacks either, because they get the pre-offset data. So a public source gains nothing
and could be dragged into a scene by mistake. The plugin's panel gives the meter, gain and offset instead.

## Conditioning

`core/audio-input.hpp` holds the per-input settings, stored in `audio-inputs.json`. The feed applies them in the
capture callback, before any consumer sees the audio:

- **Channel pair**: all channels (even ones averaged into the left, odd ones into the right), or 1/2, 3/4, and so on.
  On macOS a line-in's pair is mapped by CoreAudio's per-device channel map (`enable_downmix` off,
  `output-<device>-<n>`), so it arrives as 1/2. On Windows the pair is picked from what OBS delivers, which is
  OBS's speaker layout. In stereo, the device's other channels are already mixed in (see `docs/line-in.md`).
- **Mode**: stereo, mono sum, left only or right only.
- **Gain**: -24 to +24 dB.
- **Visual offset**: -500 to +500 ms.
  - Positive: holds spectrum frames and raw audio back, and delays block times.
  - Negative: moves only block times, so the beat clock leads.

## MilkDrop

The MilkDrop source reads the feed like the rest (`projectm-renderer.cpp`). On Windows the renderer sends the audio on
to the helper process with each frame request; elsewhere the engine reads the feed itself, through `AudioStream`. Two
things are its own:

- **Saved keys.** It had a bus of its own first, and saved scenes keep that form: `""` is None (not the master mix,
  which is `"mix:1"`) and a source is `"source:<uuid>"`. `feedKeyFromVisualizer` and `visualizerKeyFromFeed`
  (`core/audio-input.hpp`) convert.
- **Mute.** The feed ignores mute, so that muting a monitor source does not stop the beat clock. MilkDrop asks
  `sourceMuted()` and goes quiet, as the audience hears it.
