#include "core/clip.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace pm::clip {

namespace {

// Ended holds a hair before the loop end, so the last frame shows rather
// than the first one again.
constexpr double kEndEpsilon = 1e-6;

double posmod(double x, double m)
{
	const double r = std::fmod(x, m);
	return r < 0.0 ? r + m : r;
}

struct ModeInfo {
	Mode mode;
	const char *key;
	const char *label;
};

constexpr std::array<ModeInfo, kModeCount> kModes = {{
	{Mode::BeatLock, "beat_lock", "Beat lock"},
	{Mode::SpeedFollow, "speed_follow", "Speed follow"},
	{Mode::Free, "free", "Free"},
}};

struct QuantizeInfo {
	Quantize quantize;
	const char *key;
	const char *label;
};

constexpr std::array<QuantizeInfo, kQuantizeCount> kQuantizes = {{
	{Quantize::Off, "off", "Off"},
	{Quantize::Beat, "beat", "Next beat"},
	{Quantize::Bar, "bar", "Next bar"},
	{Quantize::Beats, "beats", "Every N beats"},
}};

} // namespace

const char *modeKey(Mode mode)
{
	return kModes[(size_t)mode].key;
}

const char *modeLabel(Mode mode)
{
	return kModes[(size_t)mode].label;
}

std::optional<Mode> modeFromKey(std::string_view key)
{
	for (const ModeInfo &info : kModes) {
		if (key == info.key) {
			return info.mode;
		}
	}
	return std::nullopt;
}

const char *quantizeKey(Quantize quantize)
{
	return kQuantizes[(size_t)quantize].key;
}

const char *quantizeLabel(Quantize quantize)
{
	return kQuantizes[(size_t)quantize].label;
}

std::optional<Quantize> quantizeFromKey(std::string_view key)
{
	for (const QuantizeInfo &info : kQuantizes) {
		if (key == info.key) {
			return info.quantize;
		}
	}
	return std::nullopt;
}

double quantizeBeats(Quantize quantize, int beats, int quantum)
{
	switch (quantize) {
	case Quantize::Off:
		return 0.0;
	case Quantize::Beat:
		return 1.0;
	case Quantize::Bar:
		return std::max(1, quantum);
	case Quantize::Beats:
		return std::max(1, beats);
	}
	return 0.0;
}

double effectiveBpm(const Settings &settings)
{
	const double bpm = settings.bpm * settings.multiplier;
	return std::isfinite(bpm) && bpm > 0.0 ? bpm : 0.0;
}

ShownTempo shownTempo(const ShownTempo &library, std::optional<double> sourceBpm, std::optional<double> sourceMultiplier)
{
	return {sourceBpm.value_or(library.bpm), sourceMultiplier.value_or(library.multiplier)};
}

bool loopRange(const Settings &settings, double duration, double &start, double &end)
{
	start = std::max(0.0, settings.loopStart);
	end = settings.loopEnd > start ? settings.loopEnd : duration;
	if (duration > 0.0) {
		start = std::min(start, duration);
		end = std::min(end, duration);
	}
	return end > start;
}

tempo::LoopSpec loopSpec(const Settings &settings, double duration)
{
	tempo::LoopSpec spec;
	spec.clipBpm = effectiveBpm(settings);
	spec.loopStart = settings.loopStart;
	spec.loopEnd = settings.loopEnd;
	spec.loopBeats = settings.loopBeats;
	spec.duration = duration;
	double start, end;
	const bool inside = loopRange(settings, duration, start, end) && settings.downbeat >= start &&
			    settings.downbeat < end;
	spec.downbeat = inside ? settings.downbeat : start;
	return spec;
}

double wrap(double time, double start, double end)
{
	if (!(end > start)) {
		return start;
	}
	return start + posmod(time - start, end - start);
}

int64_t frameAt(double time, double frameRate)
{
	if (frameRate <= 0.0 || !(time > 0.0)) {
		return 0;
	}
	// A hair of slack so times computed as n / frameRate land on frame n.
	return (int64_t)std::floor(time * frameRate + 1e-6);
}

// --- Playhead ----------------------------------------------------------------

void Playhead::configure(const Settings &settings, double duration)
{
	settings_ = settings;
	duration_ = std::max(0.0, duration);
	time_ = clampToLoop(time_);
}

Mode Playhead::mode() const
{
	if (settings_.mode != Mode::Free && tempo::loopBeats(loopSpec(settings_, duration_)) <= 0.0) {
		return Mode::Free;
	}
	return settings_.mode;
}

double Playhead::startTime() const
{
	return loopSpec(settings_, duration_).downbeat;
}

double Playhead::clampToLoop(double time) const
{
	double start, end;
	if (!loopRange(settings_, duration_, start, end)) {
		return std::max(0.0, time);
	}
	return std::clamp(time, start, end - kEndEpsilon);
}

double Playhead::lockedTime(double beat) const
{
	return tempo::lockedPosition(loopSpec(settings_, duration_), beat, launchBeat_).value_or(startTime());
}

void Playhead::launch(double beat, double launchBeat)
{
	launchBeat_ = launchBeat;
	time_ = startTime();
	speed_ = 0.0;
	followSpeed_ = 0.0;
	state_ = beat >= launchBeat ? State::Playing : State::Waiting;
}

void Playhead::stop()
{
	state_ = State::Stopped;
	time_ = startTime();
	speed_ = 0.0;
}

void Playhead::setPaused(bool paused)
{
	if (paused && (state_ == State::Playing || state_ == State::Waiting)) {
		state_ = State::Paused;
		speed_ = 0.0;
	} else if (!paused && state_ == State::Paused) {
		state_ = State::Playing;
	}
}

void Playhead::jump(double beats, double beat)
{
	if (mode() == Mode::BeatLock) {
		launchBeat_ -= beats;
		return;
	}
	const double bpm = effectiveBpm(settings_);
	seek(time_ + beats * (bpm > 0.0 ? 60.0 / bpm : 1.0), beat);
}

void Playhead::seek(double time, double beat)
{
	double start, end;
	const bool range = loopRange(settings_, duration_, start, end);
	if (settings_.loop && range) {
		time = wrap(time, start, end);
	}
	time_ = clampToLoop(time);
	if (mode() == Mode::BeatLock && range) {
		// Solve lockedPosition(spec, beat, launch) == time for launch.
		const tempo::LoopSpec spec = loopSpec(settings_, duration_);
		const double length = end - start;
		const double downbeat = (spec.downbeat - start) / length;
		const double progress = posmod((time_ - start) / length - downbeat, 1.0);
		launchBeat_ = beat - progress * tempo::loopBeats(spec);
	}
	if (state_ == State::Stopped || state_ == State::Ended || state_ == State::Waiting) {
		state_ = State::Playing;
	}
}

double Playhead::update(const tempo::Snapshot &now, double seconds)
{
	speed_ = 0.0;
	if (state_ == State::Stopped || state_ == State::Paused || state_ == State::Ended) {
		return time_;
	}

	const double beat = now.beat;
	const double clockBpm = now.bpm > 0.0 ? now.bpm : tempo::kDefaultBpm;
	if (state_ == State::Waiting) {
		if (beat < launchBeat_) {
			time_ = startTime();
			return time_;
		}
		state_ = State::Playing;
		// Only the time since the launch beat counts.
		seconds = std::min(seconds, (beat - launchBeat_) * 60.0 / clockBpm);
		time_ = startTime();
	}

	double start, end;
	const bool range = loopRange(settings_, duration_, start, end);
	const Mode m = mode();

	if (m == Mode::BeatLock) {
		const tempo::LoopSpec spec = loopSpec(settings_, duration_);
		const double beats = tempo::loopBeats(spec);
		if (!settings_.loop && beat - launchBeat_ >= beats) {
			state_ = State::Ended;
			time_ = lockedTime(launchBeat_ + beats - kEndEpsilon);
			return time_;
		}
		time_ = lockedTime(beat);
		speed_ = (end - start) / beats * clockBpm / 60.0;
		return time_;
	}

	double rate = 1.0;
	if (m == Mode::SpeedFollow) {
		const double target = tempo::speedRatio(clockBpm, effectiveBpm(settings_));
		if (followSpeed_ <= 0.0) {
			followSpeed_ = target;
		} else {
			const double k = 1.0 - std::exp(-std::max(0.0, seconds) / kSpeedSmoothing);
			followSpeed_ += (target - followSpeed_) * k;
		}
		rate = followSpeed_;
	}
	speed_ = rate;
	double time = time_ + std::max(0.0, seconds) * rate;
	if (range && time >= end) {
		if (settings_.loop) {
			time = wrap(time, start, end);
		} else {
			state_ = State::Ended;
			speed_ = 0.0;
			time = end - kEndEpsilon;
		}
	}
	time_ = time;
	return time_;
}

} // namespace pm::clip
