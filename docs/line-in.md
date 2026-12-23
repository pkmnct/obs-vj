# Line-in from a DJ mixer

Plug the music straight in and let it drive the visuals: the beat clock, audio-reactive effects (Beat / Audio Modulate)
and visualizers all listen to the same input. You do not need to add anything in OBS first.

## Wire it up

1. Take the mixer's **booth out** or **rec out** (or a spare **master 2**) into a line input of an audio interface.
   Many DJ mixers are an audio interface themselves over USB: then the USB cable is enough.
2. Set the mixer's output so the peaks sit well below its own clip light. The plugin has its own gain, so it does not
   need to be loud.

Booth and rec outs usually do not follow the master fader. If the DJ turns the booth down, the visuals get quieter
too; fix that with the plugin's input gain, not by asking for more booth level.

## Pick the input

Wherever the plugin asks for an **Audio source**, the list ends with **Line in / audio device**: every input device
on the computer (Windows: the same list as OBS's *Audio Input Capture*; macOS: CoreAudio inputs).

- **Tempo**: **Tempo > Settings... > Audio > Audio source**, then choose *Line in: (your interface)*.
- **Beat / Audio Modulate**: in the filter, **Driven by: Audio**, **Audio source: Line in: (your interface)**.
- **MilkDrop** visualizers: in the source's properties, **Audio: Line in: (your interface)**.

Choosing a device makes one capture of it, shared by everything that uses it. The capture stops when nothing uses it.

**It is not in your stream or recording.** The line-in drives the visuals only: it is not added to OBS's mixer, the
stream, the recording or audio monitoring. If you also want the music in the stream, add it in OBS the usual way
(**Sources > + > Audio Input Capture**, same device). Windows and macOS let two programs listen to the same input, and
the visuals keep their own capture.

## Set the level

Next to the source (Tempo settings), or with **Input level, gain, channels and offset...** (in the filter), you get the
input's meter and settings. They belong to the input, so every effect listening to it shares them.

- **Level**: left and right. Green, yellow above -18 dBFS, red above -6. The box at the end lights up when the signal
  clips.
- **Input gain** (-24 to +24 dB): aim the peaks into the yellow. Too quiet and the beat detector hesitates and effects
  barely move; clipping does no harm to the sound (nobody hears this input) but squashes the kicks the detector
  looks for.
- **Stereo / mono**:
  - *Stereo* for a normal stereo out.
  - *Mono (sum both sides)* when one mono out feeds both inputs.
  - *Left input only* / *Right input only* when only one cable is plugged in. Then the empty input does not halve
    the level.

## Inputs 3/4 and other channel pairs

A DJ mixer's USB card often has more than two channels: the master on 1/2 and the booth or a deck on 3/4. Use
**Channels** to pick the pair.

- **macOS**: works directly. The plugin asks CoreAudio for that pair of the device's channels.
- **Windows**: Windows shared audio (WASAPI, what OBS uses) gives OBS all of the device's channels, and OBS converts
  them to its own channel layout (**Settings > Audio > Channels**, stereo by default). In stereo, inputs 3/4 are mixed
  into 1/2 before the plugin sees them, and the panel says so. Ways round it, best first:
  1. In the interface's own control panel or driver, send inputs 3/4 to the stereo pair Windows shows (many DJ
     mixers have a "USB output" or "PC send" setting), or choose a mixer output that already sends to 1/2.
  2. If the driver shows each pair as its own Windows device (some do: "Input 3/4 (mixer name)"), pick that device.
  3. Use an ASIO input plugin for OBS that can pick channels (for example *obs-asio*). Add its source in OBS, mute it
     or leave it out of your tracks, and choose that source in the plugin's list instead of a line-in.
  4. Set OBS's channels to match the interface (4.0 for a four-channel card). Then 3/4 reach the plugin and
     **Channels** works. This changes the layout of your stream and recordings too, so only do it on a machine that
     is only for visuals.

## Visual offset

Visuals reach the audience later than the music: OBS renders a frame, then the projector or LED processor adds its
own delay (often 30-100 ms). **Visual offset** moves the visuals against the audio:

- **Negative** (for example -60 ms) runs the beat clock earlier, so beat-locked clips, flashes and beat LFOs land on
  the kick in the room. Live levels (audio modulation, visualizers) cannot run ahead of the music, so they are not
  moved.
- **Positive** holds everything back: the clock, the levels and the visualizers. Use it when the room hears the
  music later than the input gets it: a big PA with delay towers, or visuals for a stream that delays the audio.

To set it, flash something on every beat (Beat Modulate, *Pulse*, every beat). Turn the offset until it lands with
the kick you hear where the audience stands.

Changing it takes effect at once. The beat clock just shifts. Above 0 ms, the live levels and visualizers are held
back too: raising a positive offset pauses them once, for the time added, and lowering it skips them ahead. So set a
positive offset before the set, or between tracks, not in the middle of a drop. A negative one can be nudged anytime.

## If it does not work

- **Meter does not move**: check the interface in the system's sound settings (Windows: **Settings > System > Sound
  > Input**; macOS: **System Settings > Sound > Input**) and the mixer's output level. On macOS, OBS needs microphone
  permission (**System Settings > Privacy & Security > Microphone**).
- **"(audio device not connected)"**: the interface was unplugged or renamed. Plug it back in, or pick it again from
  the list.
- **Beat detection does not lock**: give it 8 seconds of music with a kick, raise the gain until the peaks are
  yellow, and raise **Sensitivity** in the tempo's Audio settings.
- **Effects twitch on everything**: raise the filter's **Gate**, or use a narrower **Band**.

Settings for each input are kept per computer, in `plugin_config/obs-projection-mapping/audio-inputs.json`.
