#pragma once

// Input conditioning for the shared audio feed (plugin/audio/audio-feed.*):
// what happens to an audio input's samples before anything audio-reactive
// sees them, and the small pieces of bookkeeping around it. No OBS or Qt
// dependency.
//
//   InputConfig     per input: gain, the visuals' offset against the audio,
//                   which channel pair of a multichannel interface to use,
//                   and stereo / mono / one side only.
//   condition()     planar float in -> conditioned left, right and mono,
//                   with the block's peak and RMS for a level meter.
//   StereoRing      the raw (conditioned) audio for visualizers, read with
//                   a cursor and optionally held back by the visual offset.
//   MeterBallistics a level meter's fall-off and peak hold.
//   Keys            how a feed is named: "" (master mix), "mix:<1..6>",
//                   "line:<device id>" (an input device the feed captures
//                   itself) or an OBS source UUID.

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace pm::audio {

// --- Configuration ---------------------------------------------------------------

enum class ChannelMode {
	Stereo, // left and right as they come
	Mono,   // both sides summed (a mono booth out on two inputs)
	Left,   // the left input only, on both sides (one cable in input 1)
	Right,  // the right input only
};

const char *channelModeKey(ChannelMode mode);
const char *channelModeLabel(ChannelMode mode);
ChannelMode channelModeFromKey(const char *key); // unknown -> Stereo

constexpr int kAllChannels = -1;

struct InputConfig {
	double gainDb = 0.0; // kMinGainDb..kMaxGainDb
	// The visuals against the audio, ms. Positive holds analysis and raw
	// audio back (the audience hears the audio later than it is captured);
	// negative can only move the beat clock earlier (beats are predicted),
	// since live levels cannot run ahead of the audio.
	double offsetMs = 0.0;
	// Which pair of the input's channels: 0 = 1/2, 1 = 3/4, ...;
	// kAllChannels mixes every channel down (even ones left, odd right).
	int channelPair = kAllChannels;
	ChannelMode mode = ChannelMode::Stereo;

	bool operator==(const InputConfig &) const = default;
};

constexpr double kMinGainDb = -24.0;
constexpr double kMaxGainDb = 24.0;
constexpr double kMinOffsetMs = -500.0;
constexpr double kMaxOffsetMs = 500.0;
constexpr int kMaxChannelPairs = 4; // 1/2 .. 7/8

InputConfig clamped(InputConfig config);
double dbToGain(double db);
// Linear level to dBFS, floored at `floorDb` (silence and below).
double gainToDb(double linear, double floorDb = -60.0);

// --- Channels -------------------------------------------------------------------

// The planes of a pair, or of all channels.
struct PairPick {
	int left = 0;
	int right = 0;
	bool all = false;       // mix every channel down
	bool available = true;  // false: the pair is past the input's channels;
				// then 1/2 (or the only channel) is used
};
PairPick pickPair(size_t channels, int pair);
// "1/2", "3/4", "All channels".
std::string channelPairLabel(int pair);

struct BlockLevels {
	float peakLeft = 0.0f, peakRight = 0.0f; // linear, after gain
	float rmsLeft = 0.0f, rmsRight = 0.0f;
};

// Conditions `frames` frames of planar float audio (`channels` planes; a
// null plane is silence) into `left`, `right` and `mono` (each `frames`
// long; any may be null). Applies the pair, the mode and the gain.
BlockLevels condition(const float *const *planes, size_t channels, size_t frames, const InputConfig &config,
		      float *left, float *right, float *mono);

// --- Offset ---------------------------------------------------------------------

// How many items of `itemSeconds` each the visual offset holds back
// (negative offsets hold nothing back).
size_t holdBackItems(double offsetMs, double itemSeconds);
// How much to move a beat's time (ns): later for positive offsets,
// earlier for negative ones.
int64_t beatShiftNs(double offsetMs);

// --- Raw audio ------------------------------------------------------------------

// Interleaved stereo float frames. One writer, any number of readers,
// each with its own cursor. Thread safe.
// Which numbered frames (1, 2, ...) of a ring a reader gets next, given
// the newest frame and the hold-back (the visual offset in frames):
// - a new reader (cursor 0) gets the latest visible frame only;
// - a reader that fell more than `ringSize` behind gets what is still kept;
// - a cursor past what is visible (the hold-back just grew) waits: a pause,
//   not a replay;
// - once the hold-back drops, a reader behind the new latest skips to it,
//   rather than taking all the held-back frames at once;
// - a cursor past the newest frame (from another ring) starts again.
// `state` belongs to the ring, shared by its readers. Moves `cursor` to the
// last frame returned; the window is empty when first > last.
struct ReadWindow {
	uint64_t first = 1, last = 0;
	bool empty() const { return first > last; }
};
struct ReadState {
	size_t lastHoldBack = 0;
	uint64_t skipFloor = 0;
};
ReadWindow nextReadWindow(uint64_t &cursor, uint64_t newest, size_t holdBack, size_t ringSize, ReadState &state);

class StereoRing {
public:
	explicit StereoRing(size_t capacityFrames = 96000);

	void write(const float *left, const float *right, size_t frames);
	// Copies the frames written since `cursor` into `out` (interleaved
	// L R), leaving the newest `holdBack` frames for later, and moves
	// `cursor` past them. If more than `maxFrames` are waiting only the
	// newest `maxFrames` are copied (a reader that fell behind skips
	// ahead), so a new reader (cursor 0) starts with the latest audio. A
	// cursor past what may be read (the hold-back just grew) waits until
	// the audio catches up: a pause, not a replay. A cursor past
	// everything written (from another ring) starts again from the
	// latest. Returns the frames copied.
	size_t readSince(uint64_t &cursor, float *out, size_t maxFrames, size_t holdBack = 0) const;
	uint64_t written() const;
	size_t capacity() const { return capacity_; }

private:
	const size_t capacity_;
	mutable std::mutex mutex_;
	std::vector<float> data_;
	uint64_t written_ = 0;
};

// --- Level meter ----------------------------------------------------------------

class MeterBallistics {
public:
	// One display update: the loudest sample (linear) and the RMS since
	// the last update, `dtSeconds` after it.
	void update(double peak, double rms, double dtSeconds);
	double peakDb() const { return peakDb_; }
	double rmsDb() const { return rmsDb_; }
	double holdDb() const { return holdDb_; }
	// Clipped (at or over 0 dBFS after gain) within the hold time.
	bool clipped() const { return clipAge_ < kHoldSeconds; }

	static constexpr double kFloorDb = -60.0;
	static constexpr double kFallDbPerSecond = 24.0;
	static constexpr double kHoldSeconds = 1.5;

private:
	double peakDb_ = kFloorDb;
	double rmsDb_ = kFloorDb;
	double holdDb_ = kFloorDb;
	double holdAge_ = 0.0;
	double clipAge_ = kHoldSeconds;
};

// --- Keys -----------------------------------------------------------------------

enum class KeyKind { Mix, LineIn, Source };

struct FeedKey {
	KeyKind kind = KeyKind::Mix;
	int mixIndex = 0;     // Mix: 0..5 (track 1..6)
	std::string id;       // LineIn: the device id; Source: the UUID
};

constexpr int kMaxMixTracks = 6;
FeedKey parseFeedKey(const std::string &key);
std::string mixKey(int track);               // track 1..6; 1 -> ""
std::string lineInKey(const std::string &deviceId);

// How a MilkDrop source saves its audio choice. It differs from a feed key in
// two ways, both kept so that saved scenes load unchanged: "" is None (not
// the master mix, which is "mix:1"), and an OBS source is "source:<uuid>".
// Nothing for None.
std::optional<std::string> feedKeyFromVisualizer(const std::string &saved);
std::string visualizerKeyFromFeed(const std::string &feedKey);

// The setting name OBS's CoreAudio input uses to map output channel
// `outChannel` (1-based) of the device `deviceUid` (mac-audio.c,
// sanitize_device_name: the last 64 characters, letters and digits kept,
// "-", " ", "_" and ":" turned into "_", anything else dropped).
std::string coreAudioChannelSetting(const std::string &deviceUid, int outChannel);

} // namespace pm::audio
