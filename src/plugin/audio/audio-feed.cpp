#include "plugin/audio/audio-feed.hpp"
#include "plugin/audio/mic-permission.hpp"

#include <obs-module.h>
#include <util/platform.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <objbase.h>
#endif

#include <algorithm>
#include <chrono>
#include <utility>

namespace pm::audio {

namespace {

constexpr uint64_t kSecondNs = 1'000'000'000ull;
constexpr uint32_t kMaxBacklogSeconds = 2;
// Two seconds of raw audio at 96 kHz: room for the largest hold-back and
// a slow reader.
constexpr size_t kRawFrames = 192000;
constexpr const char *kLineInName = "Line in (Projection Mapping)";
constexpr const char *kDeviceIdKey = "device_id";

std::mutex &registryMutex()
{
	static std::mutex m;
	return m;
}

std::map<std::string, std::weak_ptr<Feed>> &registry()
{
	static std::map<std::string, std::weak_ptr<Feed>> r;
	return r;
}

// Set at exit: no feed attaches (or makes a capture source) any more.
std::atomic<bool> &shuttingDown()
{
	static std::atomic<bool> down{false};
	return down;
}

// The worker makes capture sources and lists devices: WASAPI wants COM on
// the calling thread (WASAPISource's constructor, the device enumerator).
struct ComScope {
#ifdef _WIN32
	HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	~ComScope()
	{
		if (SUCCEEDED(hr)) {
			CoUninitialize();
		}
	}
#endif
};

// --- Input settings (audio-inputs.json) ----------------------------------------
//
// { "inputs": [ { "key": "line:{0.0.1...}", "gain_db": 6, "offset_ms": 40,
//                 "channel_pair": 1, "mode": "mono" }, ... ] }

std::mutex &storeMutex()
{
	static std::mutex m;
	return m;
}

std::string storePath()
{
	char *path = obs_module_config_path("audio-inputs.json");
	std::string result = path ? path : "";
	bfree(path);
	return result;
}

InputConfig configFrom(obs_data_t *item)
{
	obs_data_set_default_int(item, "channel_pair", kAllChannels);
	InputConfig config;
	config.gainDb = obs_data_get_double(item, "gain_db");
	config.offsetMs = obs_data_get_double(item, "offset_ms");
	config.channelPair = (int)obs_data_get_int(item, "channel_pair");
	config.mode = channelModeFromKey(obs_data_get_string(item, "mode"));
	return clamped(config);
}

InputConfig loadConfig(const std::string &key)
{
	std::lock_guard lock(storeMutex());
	const std::string path = storePath();
	obs_data_t *data = path.empty() ? nullptr : obs_data_create_from_json_file_safe(path.c_str(), "bak");
	InputConfig config;
	if (!data) {
		return config;
	}
	obs_data_array_t *inputs = obs_data_get_array(data, "inputs");
	for (size_t i = 0, n = obs_data_array_count(inputs); i < n; ++i) {
		obs_data_t *item = obs_data_array_item(inputs, i);
		if (key == obs_data_get_string(item, "key")) {
			config = configFrom(item);
		}
		obs_data_release(item);
	}
	obs_data_array_release(inputs);
	obs_data_release(data);
	return config;
}

void saveConfig(const std::string &key, const InputConfig &config)
{
	std::lock_guard lock(storeMutex());
	const std::string path = storePath();
	if (path.empty()) {
		return;
	}
	obs_data_t *data = obs_data_create_from_json_file_safe(path.c_str(), "bak");
	if (!data) {
		data = obs_data_create();
	}
	obs_data_array_t *old = obs_data_get_array(data, "inputs");
	obs_data_array_t *inputs = obs_data_array_create();
	for (size_t i = 0, n = obs_data_array_count(old); i < n; ++i) {
		obs_data_t *item = obs_data_array_item(old, i);
		if (key != obs_data_get_string(item, "key")) {
			obs_data_array_push_back(inputs, item);
		}
		obs_data_release(item);
	}
	obs_data_array_release(old);
	// Defaults are not worth a line.
	if (!(config == InputConfig{})) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "key", key.c_str());
		obs_data_set_double(item, "gain_db", config.gainDb);
		obs_data_set_double(item, "offset_ms", config.offsetMs);
		obs_data_set_int(item, "channel_pair", config.channelPair);
		obs_data_set_string(item, "mode", channelModeKey(config.mode));
		obs_data_array_push_back(inputs, item);
		obs_data_release(item);
	}
	obs_data_set_array(data, "inputs", inputs);
	obs_data_array_release(inputs);

	const size_t slash = path.find_last_of("/\\");
	if (slash != std::string::npos) {
		os_mkdirs(path.substr(0, slash).c_str());
	}
	if (!obs_data_save_json_pretty_safe(data, path.c_str(), "tmp", "bak")) {
		blog(LOG_WARNING, "[projection-mapping] audio inputs: could not save %s", path.c_str());
	}
	obs_data_release(data);
}

} // namespace

std::shared_ptr<Feed> Feed::acquire(const std::string &sourceKey)
{
	// One feed per input however it is named ("" and "mix:1").
	const FeedKey parsed = parseFeedKey(sourceKey);
	const std::string key = parsed.kind == KeyKind::Mix ? mixKey(parsed.mixIndex + 1) : sourceKey;
	std::lock_guard lock(registryMutex());
	auto &slot = registry()[key];
	if (auto feed = slot.lock()) {
		return feed;
	}
	// make_shared can't reach the private constructor.
	std::shared_ptr<Feed> feed(new Feed(key));
	slot = feed;
	return feed;
}

Feed::Feed(std::string key) : key_(std::move(key)), parsed_(parseFeedKey(key_)), raw_(kRawFrames)
{
	ring_.resize(kRing);
	config_ = loadConfig(key_);
	refreshFormat();
	worker_ = std::thread(&Feed::work, this);
}

Feed::~Feed()
{
	{
		std::lock_guard lock(registryMutex());
		auto it = registry().find(key_);
		// A new feed for the key may already have replaced this one.
		if (it != registry().end() && it->second.expired()) {
			registry().erase(it);
		}
	}
	stop();
}

void Feed::stop()
{
	{
		std::lock_guard lock(queueMutex_);
		stopping_ = true;
	}
	queueReady_.notify_all();
	detach();
	if (worker_.joinable()) {
		worker_.join();
	}
	// The worker may have attached again while we were stopping it.
	detach();
}

void Feed::shutdownAll()
{
	shuttingDown() = true;
	std::vector<std::shared_ptr<Feed>> live;
	{
		std::lock_guard lock(registryMutex());
		for (auto &[key, weak] : registry()) {
			if (auto feed = weak.lock()) {
				live.push_back(std::move(feed));
			}
		}
	}
	// Consumers may still hold them; they just go quiet.
	for (const auto &feed : live) {
		feed->stop();
	}
}

void Feed::refreshFormat()
{
	// OBS's audio format can change (settings, profile): follow it.
	// Capture callbacks deliver float planar in this format.
	obs_audio_info info = {};
	if (obs_get_audio_info(&info)) {
		sampleRate_ = info.samples_per_sec;
		channels_ = get_audio_channels(info.speakers);
	}
}

// --- The source ----------------------------------------------------------------

bool Feed::attach()
{
	if (shuttingDown()) {
		return false;
	}
	refreshFormat();
	if (parsed_.kind == KeyKind::Mix) {
		std::lock_guard lock(sourceMutex_);
		if (!mixAttached_) {
			obs_add_raw_audio_callback((size_t)parsed_.mixIndex, nullptr, onMixAudio, this);
			mixAttached_ = true;
		}
		return true;
	}
	if (parsed_.kind == KeyKind::LineIn) {
		bool have;
		{
			std::lock_guard lock(sourceMutex_);
			have = owned_ != nullptr;
		}
		if (!have) {
			channelsTries_ = 0;
			nextChannelsCheckNs_ = 0;
			return createLineIn();
		}
#ifdef __APPLE__
		// A device that was still opening: its channels may be known now.
		// Every 2 s at first, backing off to every 30 s.
		const uint64_t now = os_gettime_ns();
		if (channelsKnown_) {
			channelsTries_ = 0;
		} else if (now >= nextChannelsCheckNs_) {
			++channelsTries_;
			const uint64_t waitSeconds = std::min<uint64_t>(2ull << std::min(channelsTries_ - 1, 4), 30);
			nextChannelsCheckNs_ = now + waitSeconds * kSecondNs;
			applyLineInChannels();
			if (!channelsKnown_ && channelsTries_ == 3) {
				blog(LOG_WARNING,
				     "[projection-mapping] audio: could not read the channels of '%s'; its inputs "
				     "1/2 are used until it opens",
				     key_.c_str());
			}
		}
#endif
		return true;
	}
	{
		std::lock_guard lock(sourceMutex_);
		if (weak_) {
			obs_source_t *source = obs_weak_source_get_source(weak_);
			const bool alive = source && !obs_source_removed(source);
			obs_source_release(source);
			if (alive) {
				return true;
			}
		}
	}
	// Deleted (or never found): let go and look again.
	detach();
	obs_source_t *source = obs_get_source_by_uuid(parsed_.id.c_str());
	if (!source) {
		return false;
	}
	if (obs_source_removed(source) || !(obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO)) {
		obs_source_release(source);
		return false;
	}
	obs_source_add_audio_capture_callback(source, onSourceAudio, this);
	{
		std::lock_guard lock(sourceMutex_);
		weak_ = obs_source_get_weak_source(source);
	}
	blog(LOG_INFO, "[projection-mapping] audio: listening to '%s'", obs_source_get_name(source));
	obs_source_release(source);
	return true;
}

// A line-in is a private Audio Input Capture source of our own. Private,
// so it is not in the scene collection or OBS's mixer, and in no scene or
// output channel, so libobs never mixes it (audio_render: only sources
// under a view's channels are root nodes): visuals only, never in the
// stream, recording or monitor. Its capture callbacks run all the same
// (source_output_audio_data -> source_signal_audio_data).
bool Feed::createLineIn()
{
	const uint64_t now = os_gettime_ns();
	{
		std::lock_guard lock(sourceMutex_);
		if (now < nextLineInTryNs_) {
			return false;
		}
		nextLineInTryNs_ = now + 5 * kSecondNs;
	}
	const char *kind = lineInSourceKind();
	std::string name = parsed_.id == "default" ? "Default input device" : std::string();
	for (const auto &[label, key] : inputDevices()) {
		if (key == key_) {
			name = label;
		}
	}

	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, kDeviceIdKey, parsed_.id.c_str());
	obs_source_t *source = obs_source_create_private(kind, kLineInName, settings);
	obs_data_release(settings);
	if (!source) {
		blog(LOG_WARNING, "[projection-mapping] audio: could not create a '%s' for line in", kind);
		return false;
	}
	// Belt and braces: no output track, should it ever be put where OBS
	// mixes. Monitoring is already off for a new source in OBS 32 and 33
	// (the call that sets it was renamed in 33 and the old one deprecated,
	// so it is left alone rather than called).
	obs_source_set_audio_mixers(source, 0);
	obs_source_add_audio_capture_callback(source, onSourceAudio, this);
	{
		std::lock_guard lock(sourceMutex_);
		owned_ = source;
		deviceName_ = name.empty() ? parsed_.id : name;
	}
	applyLineInChannels();
	blog(LOG_INFO, "[projection-mapping] audio: line in from '%s'", name.empty() ? parsed_.id.c_str() : name.c_str());
	return true;
}

// macOS's CoreAudio input can route any two of the device's channels to
// OBS's left and right: inputs 3/4 of a DJ mixer's card come in as 1/2.
// Windows' WASAPI input has no such map (see the guide); there a pair past
// 1/2 is picked from what OBS delivers.
//
// Runs on the worker (after creating the source, and to re-check a device
// whose channels were not known yet) and on the UI thread (a new pair):
// channelsMutex_ keeps the two from updating the source at once, since
// each update restarts CoreAudio's capture.
void Feed::applyLineInChannels()
{
#ifdef __APPLE__
	std::lock_guard channels(channelsMutex_);
	obs_source_t *source = nullptr;
	{
		std::lock_guard lock(sourceMutex_);
		source = owned_ ? obs_source_get_ref(owned_) : nullptr;
	}
	if (!source) {
		return;
	}
	const InputConfig config = this->config();
	const int first = config.channelPair * 2 + 1; // 1-based device channel

	// The device's channels, as the source lists them for each output
	// (filled once its audio unit is up, with or without the map).
	int deviceChannels = 0;
	if (obs_properties_t *props = obs_source_properties(source)) {
		const std::string name = coreAudioChannelSetting(parsed_.id, 1);
		if (obs_property_t *list = obs_properties_get(props, name.c_str())) {
			for (size_t i = 0, n = obs_property_list_item_count(list); i < n; ++i) {
				if (obs_property_list_item_int(list, i) > 0) {
					++deviceChannels;
				}
			}
		}
		obs_properties_destroy(props);
	}

	const bool wantMap = config.channelPair >= 0 && parsed_.id != "default";
	// A channel past the device's last is muted by CoreAudio: map only a
	// pair the device has. Unknown yet: stay on 1/2 (audible) and look
	// again later.
	const bool map = wantMap && deviceChannels > 0 && first <= deviceChannels;
	const int right = map && first + 1 > deviceChannels ? first : first + 1; // an odd last channel on both sides
	channelsKnown_ = !wantMap || deviceChannels > 0;

	// Only when it changes: each update restarts the capture.
	const bool fresh = appliedTo_ != source;
	if (fresh || map != appliedMap_ || (map && (first != appliedFirst_ || right != appliedRight_))) {
		if (!(fresh && !map)) { // a new source starts downmixed already
			obs_data_t *settings = obs_data_create();
			obs_data_set_string(settings, kDeviceIdKey, parsed_.id.c_str());
			obs_data_set_bool(settings, "enable_downmix", !map);
			if (map) {
				obs_data_set_int(settings, coreAudioChannelSetting(parsed_.id, 1).c_str(), first);
				obs_data_set_int(settings, coreAudioChannelSetting(parsed_.id, 2).c_str(), right);
			}
			obs_source_update(source, settings);
			obs_data_release(settings);
		}
		appliedTo_ = source;
		appliedMap_ = map;
		appliedFirst_ = first;
		appliedRight_ = right;
	}
	obs_source_release(source);
	std::lock_guard lock(configMutex_);
	devicePair_ = map;
#endif
}

void Feed::detach()
{
	obs_weak_source_t *weak = nullptr;
	obs_source_t *owned = nullptr;
	bool mix = false;
	{
		std::lock_guard lock(sourceMutex_);
		std::swap(weak, weak_);
		std::swap(owned, owned_);
		std::swap(mix, mixAttached_);
		nextLineInTryNs_ = 0;
	}
	if (mix) {
		obs_remove_raw_audio_callback((size_t)parsed_.mixIndex, onMixAudio, this);
	}
	if (weak) {
		// A destroyed source took its callbacks with it.
		if (obs_source_t *source = obs_weak_source_get_source(weak)) {
			obs_source_remove_audio_capture_callback(source, onSourceAudio, this);
			obs_source_release(source);
		}
		obs_weak_source_release(weak);
	}
	if (owned) {
		{
			// A new source (another address, or the same one reused)
			// starts from scratch.
			std::lock_guard channels(channelsMutex_);
			appliedTo_ = nullptr;
		}
		channelsKnown_ = true; // nothing to check without a source
		// Once removed, no callback is running or will run.
		obs_source_remove_audio_capture_callback(owned, onSourceAudio, this);
		obs_source_release(owned);
	}
}

// --- Audio ---------------------------------------------------------------------

void Feed::onSourceAudio(void *param, obs_source_t *, const audio_data *audio, bool)
{
	static_cast<Feed *>(param)->onAudio(audio);
}

void Feed::onMixAudio(void *param, size_t, audio_data *audio)
{
	static_cast<Feed *>(param)->onAudio(audio);
}

// OBS's audio thread (or the source's): condition, keep the raw audio,
// hand mono over to the worker.
void Feed::onAudio(const audio_data *audio)
{
	if (!audio || audio->frames == 0) {
		return;
	}
	const uint32_t rate = std::max<uint32_t>(1, sampleRate_.load());
	const size_t channels = std::clamp<size_t>(channels_.load(), 1, MAX_AV_PLANES);
	const size_t frames = audio->frames;

	// Most captures stamp audio with system time; anything else (media
	// files) is timed by when it arrived.
	const uint64_t now = os_gettime_ns();
	const uint64_t duration = (uint64_t)frames * kSecondNs / rate;
	uint64_t ns = audio->timestamp;
	if (ns + kSecondNs < now || ns > now + kSecondNs) {
		ns = now > duration ? now - duration : 0;
	}
	lastAudioNs_ = now;
	if (!heard_.exchange(true)) {
		// Tells "the device delivers" from "the music is quiet".
		blog(LOG_INFO, "[projection-mapping] audio: first audio from '%s' (%zu channels, %u Hz)",
		     key_.empty() ? "master mix" : key_.c_str(), channels, rate);
	}

	InputConfig config;
	{
		std::lock_guard lock(configMutex_);
		config = config_;
		if (devicePair_) {
			config.channelPair = 0; // the device already put the pair on 1/2
		}
	}
	const float *planes[MAX_AV_PLANES] = {};
	for (size_t c = 0; c < channels; ++c) {
		planes[c] = reinterpret_cast<const float *>(audio->data[c]);
	}
	left_.resize(frames);
	right_.resize(frames);
	mono_.resize(frames);
	const BlockLevels levels =
		condition(planes, channels, frames, config, left_.data(), right_.data(), mono_.data());
	pairAvailable_ = pickPair(channels, config.channelPair).available;
	raw_.write(left_.data(), right_.data(), frames);
	{
		std::lock_guard lock(levelsMutex_);
		for (auto &[id, meter] : meters_) {
			meter.peakLeft = std::max(meter.peakLeft, levels.peakLeft);
			meter.peakRight = std::max(meter.peakRight, levels.peakRight);
			meter.rmsLeft = std::max(meter.rmsLeft, levels.rmsLeft);
			meter.rmsRight = std::max(meter.rmsRight, levels.rmsRight);
		}
	}
	{
		std::lock_guard lock(queueMutex_);
		if (samples_.size() > (size_t)rate * kMaxBacklogSeconds) {
			samples_.clear();
			marks_.clear();
		}
		const size_t offset = samples_.size();
		samples_.insert(samples_.end(), mono_.begin(), mono_.end());
		marks_.push_back({offset, ns});
	}
	queueReady_.notify_one();
}

void Feed::work()
{
	[[maybe_unused]] const ComScope com;
	SpectrumAnalyzer analyzer((double)sampleRate_.load());
	frameSeconds_ = analyzer.frameSeconds();
	std::vector<float> samples;
	std::vector<Mark> marks;
	auto sink = [this](const SpectrumFrame &frame) {
		std::lock_guard lock(ringMutex_);
		const uint64_t seq = newest_ + 1;
		SpectrumFrame &slot = ring_[seq % kRing];
		slot = frame;
		slot.index = seq;
		newest_ = seq;
	};
	for (;;) {
		attach();
		{
			std::unique_lock lock(queueMutex_);
			queueReady_.wait_for(lock, std::chrono::milliseconds(500),
					     [this]() { return stopping_ || !marks_.empty(); });
			if (stopping_) {
				return;
			}
			samples.swap(samples_);
			marks.swap(marks_);
		}
		if (marks.empty()) {
			samples.clear();
			continue;
		}
		const auto rate = (double)sampleRate_.load();
		if (rate != analyzer.sampleRate()) {
			analyzer.reset(rate);
			frameSeconds_ = analyzer.frameSeconds();
		}
		const int64_t shift = beatShiftNs(config().offsetMs);
		for (size_t i = 0; i < marks.size(); ++i) {
			const size_t end = i + 1 < marks.size() ? marks[i + 1].offset : samples.size();
			const float *block = samples.data() + marks[i].offset;
			const size_t count = end - marks[i].offset;
			analyzer.process(block, count, sink);
			// Locked per block, so removeBlockListener waits for one
			// block at most, not a whole backlog.
			std::lock_guard listeners(listenersMutex_);
			if (listeners_.empty()) {
				continue;
			}
			const int64_t shifted = (int64_t)marks[i].ns + shift;
			const uint64_t ns = shifted > 0 ? (uint64_t)shifted : 0;
			for (auto &[id, fn] : listeners_) {
				fn(block, count, (uint32_t)rate, ns);
			}
		}
		samples.clear();
		marks.clear();
	}
}

// --- Consumers -------------------------------------------------------------------

size_t Feed::read(uint64_t &cursor, const std::function<void(const SpectrumFrame &)> &fn) const
{
	const size_t holdBack = holdBackItems(config().offsetMs, frameSeconds());
	std::lock_guard lock(ringMutex_);
	const ReadWindow window = nextReadWindow(cursor, newest_, holdBack, kRing, readState_);
	size_t delivered = 0;
	for (uint64_t i = window.first; i <= window.last; ++i, ++delivered) {
		fn(ring_[i % kRing]);
	}
	return delivered;
}

uint64_t Feed::addBlockListener(BlockListener fn)
{
	std::lock_guard lock(listenersMutex_);
	const uint64_t id = nextListener_++;
	listeners_.emplace(id, std::move(fn));
	return id;
}

void Feed::removeBlockListener(uint64_t id)
{
	std::lock_guard lock(listenersMutex_);
	listeners_.erase(id);
}

size_t Feed::readStereo(uint64_t &cursor, float *out, size_t maxFrames) const
{
	const double rate = std::max<double>(1.0, (double)sampleRate_.load());
	return raw_.readSince(cursor, out, maxFrames, holdBackItems(config().offsetMs, 1.0 / rate));
}

void Feed::save()
{
	saveConfig(key_, config());
}

InputConfig Feed::config() const
{
	std::lock_guard lock(configMutex_);
	return config_;
}

void Feed::setConfig(const InputConfig &config, bool persist)
{
	const InputConfig next = clamped(config);
	bool pairChanged;
	{
		std::lock_guard lock(configMutex_);
		if (next == config_) {
			return;
		}
		pairChanged = next.channelPair != config_.channelPair;
		config_ = next;
	}
	if (persist) {
		saveConfig(key_, next);
	}
	if (pairChanged && parsed_.kind == KeyKind::LineIn) {
		applyLineInChannels();
	}
}

uint64_t Feed::openMeter()
{
	std::lock_guard lock(levelsMutex_);
	const uint64_t id = nextMeter_++;
	meters_.emplace(id, BlockLevels{});
	return id;
}

BlockLevels Feed::takeLevels(uint64_t meter)
{
	std::lock_guard lock(levelsMutex_);
	auto it = meters_.find(meter);
	return it == meters_.end() ? BlockLevels{} : std::exchange(it->second, BlockLevels{});
}

void Feed::closeMeter(uint64_t meter)
{
	std::lock_guard lock(levelsMutex_);
	meters_.erase(meter);
}

bool Feed::hasAudio() const
{
	const uint64_t last = lastAudioNs_.load();
	return last && os_gettime_ns() - last < kSecondNs;
}

bool Feed::sourceMuted() const
{
	if (parsed_.kind != KeyKind::Source) {
		return false;
	}
	obs_source_t *source = nullptr;
	{
		std::lock_guard lock(sourceMutex_);
		source = weak_ ? obs_weak_source_get_source(weak_) : nullptr;
	}
	const bool muted = source && obs_source_muted(source);
	obs_source_release(source);
	return muted;
}

std::string Feed::displayName() const
{
	switch (parsed_.kind) {
	case KeyKind::Mix:
		return parsed_.mixIndex == 0 ? "Master mix" : "Output track " + std::to_string(parsed_.mixIndex + 1);
	case KeyKind::LineIn: {
		std::lock_guard lock(sourceMutex_);
		return "Line in: " + (deviceName_.empty() ? parsed_.id : deviceName_);
	}
	case KeyKind::Source:
		break;
	}
	obs_source_t *source = obs_get_source_by_uuid(parsed_.id.c_str());
	if (!source) {
		return std::string();
	}
	const char *n = obs_source_get_name(source);
	std::string name = n ? n : "";
	obs_source_release(source);
	return name;
}

std::string Feed::statusText() const
{
	const std::string name = displayName();
	if (parsed_.kind == KeyKind::Source && name.empty()) {
		return "Waiting for its audio source (not found)";
	}
	if (parsed_.kind == KeyKind::LineIn) {
		std::lock_guard lock(sourceMutex_);
		if (!owned_) {
			return name + ": could not open the device (retrying)";
		}
		if (microphoneDenied()) {
			return name + ": no microphone access. Allow OBS in System Settings > Privacy & Security > "
				      "Microphone, then pick the input again";
		}
	}
	return name + (hasAudio() ? ": listening" : ": no audio");
}

// --- Choices -----------------------------------------------------------------------

std::vector<std::pair<std::string, std::string>> Feed::sourceChoices()
{
	// Public sources only: a line-in's private capture source isn't here.
	std::vector<std::pair<std::string, std::string>> items;
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			if (obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO) {
				static_cast<std::vector<std::pair<std::string, std::string>> *>(param)->emplace_back(
					obs_source_get_name(source), obs_source_get_uuid(source));
			}
			return true;
		},
		&items);
	std::sort(items.begin(), items.end());
	return items;
}

const char *Feed::lineInSourceKind()
{
#if defined(_WIN32)
	return "wasapi_input_capture";
#elif defined(__APPLE__)
	return "coreaudio_input_capture";
#else
	return "pulse_input_capture";
#endif
}

std::vector<std::pair<std::string, std::string>> Feed::inputDevices()
{
	std::vector<std::pair<std::string, std::string>> devices;
	// The capture source's own device list: the same names OBS shows.
	obs_properties_t *props = obs_get_source_properties(lineInSourceKind());
	if (!props) {
		return devices;
	}
	if (obs_property_t *list = obs_properties_get(props, kDeviceIdKey)) {
		for (size_t i = 0, n = obs_property_list_item_count(list); i < n; ++i) {
			const char *id = obs_property_list_item_string(list, i);
			const char *name = obs_property_list_item_name(list, i);
			if (!id || !*id) {
				continue;
			}
			std::string label = std::string(id) == "default" ? "Default input device" : (name ? name : id);
			devices.emplace_back(std::move(label), lineInKey(id));
		}
	}
	obs_properties_destroy(props);
	return devices;
}

std::vector<Feed::Choice> Feed::allChoices(bool withDevices)
{
	std::vector<Choice> choices;
	choices.push_back({"Master mix (everything OBS outputs)", "", false});
	for (const auto &[name, uuid] : sourceChoices()) {
		choices.push_back({name, uuid, false});
	}
	if (withDevices) {
		const auto devices = inputDevices();
		if (!devices.empty()) {
			choices.push_back({"Line in / audio device (visuals only, not streamed):", "", true});
			for (const auto &[name, key] : devices) {
				choices.push_back({"Line in: " + name, key, false});
			}
		}
	}
	return choices;
}

} // namespace pm::audio
