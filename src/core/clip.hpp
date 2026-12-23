#pragma once

// Clips: a looping piece of media played against the shared beat clock
// (core/tempo.hpp). The playhead decides which media time to show each
// frame; the plugin's Clip source decodes and shows it.
//
//   Beat lock     time = lockedPosition(spec, beat, launchBeat): the
//                 clip's downbeat lands on the launch beat and on every
//                 loop after it, so it never drifts
//   Speed follow  plays from a running position at speedRatio(bpm,
//                 tempo); speed changes are smoothed and never restart
//   Free          plays at 1x
//
// A clip's tempo is its BPM times the BPM multiplier, as in the
// prototype's video_mapping.json: a clip analysed at 43.1 BPM with a
// multiplier of 3 plays as 129.3 BPM.
//
// No OBS or Qt dependency.

#include "core/tempo.hpp"

#include <cstdint>
#include <optional>
#include <string_view>

namespace pm::clip {

enum class Mode {
	BeatLock,
	SpeedFollow,
	Free,
};
constexpr int kModeCount = 3;

const char *modeKey(Mode mode); // stable, for saved settings
const char *modeLabel(Mode mode);
std::optional<Mode> modeFromKey(std::string_view key);

// When a (re)launched clip starts.
enum class Quantize {
	Off,   // at once
	Beat,  // the next beat
	Bar,   // the next bar (the clock's quantum)
	Beats, // the next multiple of N beats
};
constexpr int kQuantizeCount = 4;

const char *quantizeKey(Quantize quantize);
const char *quantizeLabel(Quantize quantize);
std::optional<Quantize> quantizeFromKey(std::string_view key);

// The launch boundary length in beats; 0 = at once.
double quantizeBeats(Quantize quantize, int beats, int quantum);

struct Settings {
	Mode mode = Mode::BeatLock;
	double bpm = 0.0;        // the clip's tempo as analysed; 0 = unknown
	double multiplier = 1.0; // tempo correction: plays as bpm * multiplier
	double loopStart = 0.0;
	double loopEnd = 0.0;    // 0 = the end of the media
	double downbeat = 0.0;   // media time of beat 1; outside the loop = its start
	double loopBeats = 0.0;  // 0 = from the loop length and tempo
	bool loop = true;
};

// The clip's tempo with the multiplier applied; 0 if unknown.
double effectiveBpm(const Settings &settings);

// The tempo a library tile shows: values set on the clip's source win over
// the library's (the sidecar). Pass only values set there, not the source's
// defaults: those come from the sidecar too, but a frame late, so right after
// an analysis they are the old ones.
struct ShownTempo {
	double bpm = 0.0;
	double multiplier = 1.0;
	double effective() const { return bpm * multiplier; }
};
ShownTempo shownTempo(const ShownTempo &library, std::optional<double> sourceBpm,
		      std::optional<double> sourceMultiplier);

// The tempo core's view of the clip once the media length is known. The
// downbeat is moved to the loop start when it lies outside the loop.
tempo::LoopSpec loopSpec(const Settings &settings, double duration);

// The loop as [start, end) in media seconds; false if it has no length.
bool loopRange(const Settings &settings, double duration, double &start, double &end);

// `time` wrapped into [start, end).
double wrap(double time, double start, double end);

// The frame showing at media `time` in a clip of constant `frameRate`
// starting at 0: frame n shows during [n, n + 1) / frameRate.
int64_t frameAt(double time, double frameRate);

enum class State {
	Stopped, // nothing launched (or stopped); shows the start frame
	Waiting, // launched, holding the start frame until the launch beat
	Playing,
	Paused,
	Ended, // loop off and played through; holds the last frame
};

class Playhead {
public:
	// Speed follow eases to a new speed with this time constant.
	static constexpr double kSpeedSmoothing = 0.15;

	// New settings or media length. Keeps playing; beat lock re-locks.
	void configure(const Settings &settings, double duration);
	const Settings &settings() const { return settings_; }
	double duration() const { return duration_; }

	// The mode in effect: beat lock and speed follow need a clip tempo and
	// play free without one.
	Mode mode() const;

	// Starts from the start position (the downbeat) at `launchBeat`;
	// before then it waits on the start frame. `beat` is the clock now.
	void launch(double beat, double launchBeat);
	void stop();
	// Pausing freezes the frame. Beat lock re-locks to the clock on
	// resume; the other modes carry on from the frozen frame.
	void setPaused(bool paused);

	// Moves by `beats` of the clip's tempo (1 s per beat without one).
	void jump(double beats, double beat);
	// Shows `time` now and plays on from there; beat lock moves its launch
	// beat so the lock carries on from that phase.
	void seek(double time, double beat);

	// Advances by `seconds` to the clock `now`; returns the media time to
	// show.
	double update(const tempo::Snapshot &now, double seconds);

	State state() const { return state_; }
	double time() const { return time_; }
	// Media seconds per second as of the last update (0 when not moving).
	double speed() const { return speed_; }
	double launchBeat() const { return launchBeat_; }
	// The media time a launch starts from.
	double startTime() const;

private:
	double lockedTime(double beat) const;
	double clampToLoop(double time) const;

	Settings settings_;
	double duration_ = 0.0;
	State state_ = State::Stopped;
	double time_ = 0.0;
	double speed_ = 0.0;
	double followSpeed_ = 0.0; // smoothed speed follow rate; 0 = not set
	double launchBeat_ = 0.0;
};

} // namespace pm::clip
