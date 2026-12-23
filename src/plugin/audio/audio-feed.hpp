#pragma once

// The audio bus: one Feed per audio input, however many consumers use it.
// Each input is captured once and feeds everything audio-reactive.
//
// A feed is named by a key (core/audio-input.hpp, parseFeedKey):
//   ""                 the master mix (OBS's output, track 1)
//   "mix:<2..6>"       another output track
//   "<uuid>"           an OBS source with audio (by UUID, so renaming keeps
//                      it; one that is missing, since scene collections load
//                      after the plugin, is picked up when it appears)
//   "line:<device id>" an input device (a DJ mixer's booth out on an audio
//                      interface, a microphone): the feed makes and owns a
//                      private Audio Input Capture source for it
//                      (wasapi_input_capture / coreaudio_input_capture /
//                      pulse_input_capture). Private sources still deliver
//                      capture callbacks, and since the source is in no scene
//                      and no output channel it is never mixed: it drives
//                      visuals only and is never in the stream, the
//                      recording or the monitor.
//
// Every block is conditioned first (core/audio-input.hpp: channel pair,
// mono/stereo, gain; settings per key, kept in audio-inputs.json in the
// plugin's config folder) and then goes three ways:
//   analysis  a power spectrum every 10 ms in a short ring; consumers keep
//             a cursor (read()). Beat Modulate filters.
//   blocks    mono samples with their time, on the feed's worker thread, in
//             order (addBlockListener). The tempo audio input's beat
//             detector.
//   raw       conditioned stereo at the output rate in a StereoRing
//             (readStereo). Visualizers (MilkDrop).
// The visual offset holds analysis and raw audio back (positive), and moves
// block times (positive or negative), so beats can lead.
//
// acquire() returns the feed already running for a key or starts one; it
// stops (and a line-in's capture source goes) with its last consumer.

#include "core/audio-analysis.hpp"
#include "core/audio-input.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct obs_source;
typedef struct obs_source obs_source_t;
struct obs_weak_source;
typedef struct obs_weak_source obs_weak_source_t;
struct audio_data;

namespace pm::audio {

class Feed {
public:
	// The feed for `key` (see above; "mix:1" is the same feed as ""). Any
	// thread.
	static std::shared_ptr<Feed> acquire(const std::string &key);
	~Feed();
	// At exit, before libobs frees its sources: stops every feed and lets
	// go of the capture sources line-ins own. Feeds acquired afterwards
	// stay silent. UI thread.
	static void shutdownAll();
	Feed(const Feed &) = delete;
	Feed &operator=(const Feed &) = delete;

	const std::string &key() const { return key_; }
	double frameSeconds() const { return frameSeconds_.load(); }
	uint32_t sampleRate() const { return sampleRate_.load(); }

	// --- Analysis
	// Calls `fn` for each frame since `cursor`, oldest first, and moves
	// the cursor to the newest. A cursor of 0 (new consumer) starts at the
	// newest frame; one that fell more than the ring behind skips ahead.
	// Frames held back by the visual offset come later. Returns the frames
	// delivered. `fn` runs under the feed's lock: keep it short.
	size_t read(uint64_t &cursor, const std::function<void(const SpectrumFrame &)> &fn) const;

	// --- Blocks
	// `count` mono samples at `rate`; `ns` is when the first one is heard
	// (os_gettime_ns clock, visual offset applied).
	using BlockListener = std::function<void(const float *mono, size_t count, uint32_t rate, uint64_t ns)>;
	// Calls `fn` on the feed's worker thread for each block from now on.
	// Returns an id for removeBlockListener.
	uint64_t addBlockListener(BlockListener fn);
	// Once it returns the listener is not running and will not run again.
	// Not from inside a listener.
	void removeBlockListener(uint64_t id);

	// --- Raw audio
	// Conditioned stereo, interleaved, at sampleRate(): see
	// StereoRing::readSince. Held back by the visual offset. Any thread.
	size_t readStereo(uint64_t &cursor, float *out, size_t maxFrames) const;
	// Frames written so far: a cursor that starts from now.
	uint64_t stereoWritten() const { return raw_.written(); }

	// --- Settings and state
	InputConfig config() const;
	// Applies at once and, with `persist`, is saved. Any thread.
	void setConfig(const InputConfig &config, bool persist = true);
	// Saves the current config (after setConfig(..., false)).
	void save();
	// A level meter: each reads the loudest sample and RMS (after gain)
	// since its own last read, so several meters can watch one input.
	uint64_t openMeter();
	BlockLevels takeLevels(uint64_t meter);
	void closeMeter(uint64_t meter);
	// Whether the chosen channel pair exists on this input. False when the
	// input has fewer channels (then 1/2 is used).
	bool pairAvailable() const { return pairAvailable_.load(); }
	// macOS: the device's channels are not known yet, so a pair past 1/2
	// is not mapped yet (and pairAvailable() says nothing about it).
	bool channelsPending() const { return !channelsKnown_.load(); }
	// Channels the callbacks deliver (OBS's output layout, or 2 for a
	// line-in whose pair is mapped by the device on macOS).
	size_t channels() const { return channels_.load(); }

	// Audio has arrived in the last second.
	bool hasAudio() const;
	// Whether the OBS source it listens to is muted. The feed itself
	// ignores mute (muting a monitor source must not stop the beat clock);
	// a consumer that should go quiet asks. False for mixes and line-ins.
	bool sourceMuted() const;
	// "Master mix", "Line in: Focusrite USB", a source's name; empty while
	// a source is missing.
	std::string displayName() const;
	// "Master mix: listening", "Waiting for its audio source (not found)".
	std::string statusText() const;

	// --- Choices for a source picker
	struct Choice {
		std::string label;
		std::string key;
		bool header = false; // a heading, not selectable
	};
	// Every OBS source with audio, sorted by name: (name, uuid).
	static std::vector<std::pair<std::string, std::string>> sourceChoices();
	// Input devices (the platform's Audio Input Capture device list,
	// "Default" first), as line-in keys: (name, key). Takes a moment.
	static std::vector<std::pair<std::string, std::string>> inputDevices();
	// The whole picker: master mix, sources, then a "Line in / audio
	// device" heading and the devices.
	static std::vector<Choice> allChoices(bool withDevices = true);
	// The capture source kind line-in uses here ("wasapi_input_capture").
	static const char *lineInSourceKind();

private:
	explicit Feed(std::string key);
	void work();
	void stop();
	bool attach();
	void detach();
	bool createLineIn();
	void applyLineInChannels();
	static void onSourceAudio(void *param, obs_source_t *source, const audio_data *audio, bool muted);
	static void onMixAudio(void *param, size_t mixIdx, audio_data *audio);
	void onAudio(const audio_data *audio);
	void refreshFormat();

	const std::string key_;
	const FeedKey parsed_;
	std::atomic<double> frameSeconds_{0.01};
	std::atomic<uint32_t> sampleRate_{48000};
	std::atomic<size_t> channels_{2};
	std::atomic<uint64_t> lastAudioNs_{0};
	std::atomic<bool> pairAvailable_{true};
	std::atomic<bool> heard_{false}; // first audio logged

	mutable std::mutex configMutex_;
	InputConfig config_;
	bool devicePair_ = false; // macOS: the device maps the pair to 1/2

	mutable std::mutex sourceMutex_;
	obs_weak_source_t *weak_ = nullptr;
	obs_source_t *owned_ = nullptr; // line-in: the capture source
	std::string deviceName_;
	bool mixAttached_ = false;
	uint64_t nextLineInTryNs_ = 0;

	// macOS channel map of a line-in (applyLineInChannels).
	std::mutex channelsMutex_;
	const obs_source_t *appliedTo_ = nullptr; // the source the map below was applied to
	bool appliedMap_ = false;
	int appliedFirst_ = 0, appliedRight_ = 0;
	std::atomic<bool> channelsKnown_{true};
	uint64_t nextChannelsCheckNs_ = 0; // worker only
	int channelsTries_ = 0;            // worker only

	// Audio thread: scratch for conditioning.
	std::vector<float> left_, right_, mono_;

	struct Mark {
		size_t offset;
		uint64_t ns;
	};
	std::mutex queueMutex_;
	std::condition_variable queueReady_;
	std::vector<float> samples_;
	std::vector<Mark> marks_;
	bool stopping_ = false;
	std::thread worker_;

	std::mutex levelsMutex_;
	std::map<uint64_t, BlockLevels> meters_;
	uint64_t nextMeter_ = 1;

	std::mutex listenersMutex_;
	std::map<uint64_t, BlockListener> listeners_;
	uint64_t nextListener_ = 1;

	StereoRing raw_;

	static constexpr size_t kRing = 128; // > the largest hold-back (500 ms)
	mutable std::mutex ringMutex_;
	mutable ReadState readState_; // under ringMutex_ (nextReadWindow)
	std::vector<SpectrumFrame> ring_;
	uint64_t newest_ = 0; // sequence number of the newest frame, 0 = none yet; unlike
			      // the analyzer's index it survives a sample rate change
};

} // namespace pm::audio
