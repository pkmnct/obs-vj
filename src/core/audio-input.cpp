#include "core/audio-input.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace pm::audio {

namespace {

constexpr const char *kMixPrefix = "mix:";
constexpr const char *kLinePrefix = "line:";
constexpr const char *kVisualizerSourcePrefix = "source:";

bool startsWith(const std::string &text, const char *prefix)
{
	return text.rfind(prefix, 0) == 0;
}

} // namespace

// --- Configuration ---------------------------------------------------------------

const char *channelModeKey(ChannelMode mode)
{
	switch (mode) {
	case ChannelMode::Mono:
		return "mono";
	case ChannelMode::Left:
		return "left";
	case ChannelMode::Right:
		return "right";
	case ChannelMode::Stereo:
		break;
	}
	return "stereo";
}

const char *channelModeLabel(ChannelMode mode)
{
	switch (mode) {
	case ChannelMode::Mono:
		return "Mono (sum both sides)";
	case ChannelMode::Left:
		return "Left input only";
	case ChannelMode::Right:
		return "Right input only";
	case ChannelMode::Stereo:
		break;
	}
	return "Stereo";
}

ChannelMode channelModeFromKey(const char *key)
{
	for (ChannelMode mode : {ChannelMode::Mono, ChannelMode::Left, ChannelMode::Right}) {
		if (key && std::strcmp(key, channelModeKey(mode)) == 0) {
			return mode;
		}
	}
	return ChannelMode::Stereo;
}

InputConfig clamped(InputConfig config)
{
	if (!std::isfinite(config.gainDb)) {
		config.gainDb = 0.0;
	}
	if (!std::isfinite(config.offsetMs)) {
		config.offsetMs = 0.0;
	}
	config.gainDb = std::clamp(config.gainDb, kMinGainDb, kMaxGainDb);
	config.offsetMs = std::clamp(config.offsetMs, kMinOffsetMs, kMaxOffsetMs);
	if (config.channelPair < 0 || config.channelPair >= kMaxChannelPairs) {
		config.channelPair = kAllChannels;
	}
	return config;
}

double dbToGain(double db)
{
	return std::pow(10.0, db / 20.0);
}

double gainToDb(double linear, double floorDb)
{
	if (!(linear > 0.0)) {
		return floorDb;
	}
	return std::max(floorDb, 20.0 * std::log10(linear));
}

// --- Channels -------------------------------------------------------------------

PairPick pickPair(size_t channels, int pair)
{
	PairPick pick;
	if (channels <= 1) {
		pick.available = pair <= 0;
		return pick; // 0, 0
	}
	if (pair < 0) {
		pick.all = true;
		pick.left = 0;
		pick.right = 1;
		return pick;
	}
	const size_t first = (size_t)pair * 2;
	if (first >= channels) {
		pick.available = false;
		pick.left = 0;
		pick.right = 1;
		return pick;
	}
	pick.left = (int)first;
	// An odd channel count leaves the last pair one channel short.
	pick.right = first + 1 < channels ? (int)first + 1 : (int)first;
	return pick;
}

std::string channelPairLabel(int pair)
{
	if (pair < 0) {
		return "All channels";
	}
	return std::to_string(pair * 2 + 1) + "/" + std::to_string(pair * 2 + 2);
}

BlockLevels condition(const float *const *planes, size_t channels, size_t frames, const InputConfig &config,
		      float *left, float *right, float *mono)
{
	BlockLevels levels;
	if (frames == 0) {
		return levels;
	}
	const PairPick pick = pickPair(channels, config.channelPair);
	const auto gain = (float)dbToGain(config.gainDb);
	const float *lp = channels > 0 ? planes[pick.left] : nullptr;
	const float *rp = channels > 0 ? planes[pick.right] : nullptr;

	// All channels: even ones average into the left, odd into the right.
	size_t evens = 0, odds = 0;
	if (pick.all) {
		for (size_t c = 0; c < channels; ++c) {
			if (planes[c]) {
				(c % 2 == 0 ? evens : odds)++;
			}
		}
	}

	double sumL = 0.0, sumR = 0.0;
	for (size_t i = 0; i < frames; ++i) {
		float l = 0.0f, r = 0.0f;
		if (pick.all) {
			for (size_t c = 0; c < channels; ++c) {
				if (planes[c]) {
					(c % 2 == 0 ? l : r) += planes[c][i];
				}
			}
			l = evens ? l / (float)evens : 0.0f;
			r = odds ? r / (float)odds : l;
		} else {
			l = lp ? lp[i] : 0.0f;
			r = rp ? rp[i] : l;
		}
		switch (config.mode) {
		case ChannelMode::Mono:
			l = r = 0.5f * (l + r);
			break;
		case ChannelMode::Left:
			r = l;
			break;
		case ChannelMode::Right:
			l = r;
			break;
		case ChannelMode::Stereo:
			break;
		}
		l *= gain;
		r *= gain;
		if (left) {
			left[i] = l;
		}
		if (right) {
			right[i] = r;
		}
		if (mono) {
			mono[i] = 0.5f * (l + r);
		}
		levels.peakLeft = std::max(levels.peakLeft, std::abs(l));
		levels.peakRight = std::max(levels.peakRight, std::abs(r));
		sumL += (double)l * l;
		sumR += (double)r * r;
	}
	levels.rmsLeft = (float)std::sqrt(sumL / (double)frames);
	levels.rmsRight = (float)std::sqrt(sumR / (double)frames);
	return levels;
}

// --- Offset ---------------------------------------------------------------------

size_t holdBackItems(double offsetMs, double itemSeconds)
{
	if (!(offsetMs > 0.0) || !(itemSeconds > 0.0)) {
		return 0;
	}
	return (size_t)std::llround(offsetMs / 1000.0 / itemSeconds);
}

ReadWindow nextReadWindow(uint64_t &cursor, uint64_t newest, size_t holdBack, size_t ringSize, ReadState &state)
{
	const uint64_t visible = newest > holdBack ? newest - holdBack : 0;
	if (holdBack < state.lastHoldBack && visible > 1) {
		state.skipFloor = std::max(state.skipFloor, visible - 1);
	}
	state.lastHoldBack = holdBack;
	if (cursor > newest) {
		cursor = 0;
	}
	if (cursor != 0 && cursor < state.skipFloor) {
		cursor = state.skipFloor;
	}
	if (visible == 0 || cursor >= visible) {
		return {};
	}
	uint64_t first = cursor + 1;
	if (cursor == 0) {
		first = visible;
	} else if (ringSize > 0 && newest - cursor >= ringSize) {
		first = std::min(newest - ringSize + 1, visible);
	}
	cursor = visible;
	return {first, visible};
}

int64_t beatShiftNs(double offsetMs)
{
	if (!std::isfinite(offsetMs)) {
		return 0;
	}
	return (int64_t)std::llround(offsetMs * 1'000'000.0);
}

// --- Raw audio ------------------------------------------------------------------

StereoRing::StereoRing(size_t capacityFrames) : capacity_(std::max<size_t>(capacityFrames, 1))
{
	data_.assign(capacity_ * 2, 0.0f);
}

void StereoRing::write(const float *left, const float *right, size_t frames)
{
	std::lock_guard lock(mutex_);
	// Only the newest `capacity_` frames can be kept.
	size_t skip = frames > capacity_ ? frames - capacity_ : 0;
	for (size_t i = skip; i < frames; ++i) {
		const size_t at = (size_t)((written_ + i) % capacity_) * 2;
		const float l = left ? left[i] : 0.0f;
		data_[at] = l;
		data_[at + 1] = right ? right[i] : l;
	}
	written_ += frames;
}

size_t StereoRing::readSince(uint64_t &cursor, float *out, size_t maxFrames, size_t holdBack) const
{
	std::lock_guard lock(mutex_);
	holdBack = std::min(holdBack, capacity_ - 1);
	if (written_ <= holdBack) {
		return 0;
	}
	if (cursor > written_) {
		cursor = 0; // not a cursor of this ring's: start from the latest
	}
	const uint64_t head = written_ - holdBack;
	// A cursor past `head` (the hold-back just grew) waits for the audio
	// to catch up: a short pause rather than playing audio twice.
	if (cursor >= head) {
		return 0;
	}
	uint64_t start = cursor;
	// Not older than what the ring still holds.
	const uint64_t oldest = written_ > capacity_ ? written_ - capacity_ : 0;
	start = std::max(start, oldest);
	if (head - start > maxFrames) {
		start = head - maxFrames;
	}
	size_t copied = 0;
	for (uint64_t f = start; f < head; ++f, ++copied) {
		const size_t at = (size_t)(f % capacity_) * 2;
		out[copied * 2] = data_[at];
		out[copied * 2 + 1] = data_[at + 1];
	}
	cursor = head;
	return copied;
}

uint64_t StereoRing::written() const
{
	std::lock_guard lock(mutex_);
	return written_;
}

// --- Level meter ----------------------------------------------------------------

void MeterBallistics::update(double peak, double rms, double dtSeconds)
{
	dtSeconds = std::max(0.0, dtSeconds);
	const double fall = kFallDbPerSecond * dtSeconds;
	const double peakIn = gainToDb(peak, kFloorDb);
	const double rmsIn = gainToDb(rms, kFloorDb);
	// Up at once, down slowly.
	peakDb_ = std::max(peakIn, std::max(kFloorDb, peakDb_ - fall));
	rmsDb_ = std::max(rmsIn, std::max(kFloorDb, rmsDb_ - fall));
	holdAge_ += dtSeconds;
	if (peakIn >= holdDb_ || holdAge_ >= kHoldSeconds) {
		holdDb_ = peakIn >= holdDb_ ? peakIn : peakDb_;
		holdAge_ = 0.0;
	}
	clipAge_ = peak >= 1.0 ? 0.0 : clipAge_ + dtSeconds;
}

// --- Keys -----------------------------------------------------------------------

FeedKey parseFeedKey(const std::string &key)
{
	FeedKey parsed;
	if (key.empty()) {
		return parsed; // the master mix, track 1
	}
	if (startsWith(key, kMixPrefix)) {
		const int track = std::atoi(key.c_str() + std::strlen(kMixPrefix));
		parsed.mixIndex = std::clamp(track, 1, kMaxMixTracks) - 1;
		return parsed;
	}
	if (startsWith(key, kLinePrefix)) {
		parsed.kind = KeyKind::LineIn;
		parsed.id = key.substr(std::strlen(kLinePrefix));
		if (parsed.id.empty()) {
			parsed.id = "default";
		}
		return parsed;
	}
	parsed.kind = KeyKind::Source;
	parsed.id = key;
	return parsed;
}

std::string mixKey(int track)
{
	track = std::clamp(track, 1, kMaxMixTracks);
	return track == 1 ? std::string() : std::string(kMixPrefix) + std::to_string(track);
}

std::string lineInKey(const std::string &deviceId)
{
	return std::string(kLinePrefix) + (deviceId.empty() ? std::string("default") : deviceId);
}

std::optional<std::string> feedKeyFromVisualizer(const std::string &saved)
{
	if (saved.empty()) {
		return std::nullopt;
	}
	if (startsWith(saved, kVisualizerSourcePrefix)) {
		const std::string uuid = saved.substr(std::strlen(kVisualizerSourcePrefix));
		return uuid.empty() ? std::nullopt : std::optional<std::string>(uuid);
	}
	const FeedKey parsed = parseFeedKey(saved);
	return parsed.kind == KeyKind::Mix ? mixKey(parsed.mixIndex + 1) : saved;
}

std::string visualizerKeyFromFeed(const std::string &feedKey)
{
	const FeedKey parsed = parseFeedKey(feedKey);
	switch (parsed.kind) {
	case KeyKind::Mix:
		return std::string(kMixPrefix) + std::to_string(parsed.mixIndex + 1);
	case KeyKind::Source:
		return std::string(kVisualizerSourcePrefix) + parsed.id;
	case KeyKind::LineIn:
		break;
	}
	return lineInKey(parsed.id);
}

std::string coreAudioChannelSetting(const std::string &deviceUid, int outChannel)
{
	constexpr size_t kMaxLen = 64;
	std::string name;
	const size_t begin = deviceUid.size() > kMaxLen ? deviceUid.size() - kMaxLen : 0;
	for (size_t i = begin; i < deviceUid.size(); ++i) {
		const auto c = (unsigned char)deviceUid[i];
		if (std::isalnum(c)) {
			name += (char)c;
		}
		if (c == '-' || c == ' ' || c == '_' || c == ':') {
			name += '_';
		}
	}
	return "output-" + name + "-" + std::to_string(outChannel);
}

} // namespace pm::audio
