#include "plugin/visualizer/milkdrop-source.hpp"

#include "core/audio-input.hpp"
#include "core/visualizer.hpp"
#include "plugin/audio/audio-feed.hpp"
#include "plugin/audio/audio-input-panel.hpp"
#include "plugin/module-paths.hpp"
#include "plugin/visualizer/preset-library.hpp"
#include "plugin/visualizer/projectm-renderer.hpp"

#include <QFileInfo>
#include <QWidget>
#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>
#include <util/threading.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace pm::viz {

namespace {

constexpr const char *kId = "pm_milkdrop_source";
constexpr const char *kLog = "[projection-mapping] milkdrop:";
constexpr uint64_t kSecondNs = 1'000'000'000ull;
// A render thread silent this long (while it should be rendering) is stuck.
constexpr uint64_t kHangNs = 5 * kSecondNs;
// Allowances for slow but healthy work: a preset load (shader compiles) and
// a renderer's first frame (projectM, first preset on a cold driver).
constexpr uint64_t kLoadHangNs = 20 * kSecondNs;
constexpr uint64_t kStartHangNs = 30 * kSecondNs;
// A renderer that could not start or stopped (no OpenGL context, its
// helper crashed) is tried again after this, doubling up to kRetryMaxNs:
// the driver may come back (a Remote Desktop session reconnects, a driver
// reset ends).
constexpr uint64_t kRetryNs = 1 * kSecondNs;
constexpr uint64_t kRetryMaxNs = 60 * kSecondNs;

const char *kFolder = "preset_folder";
const char *kAudio = "audio";
const char *kSwitch = "switch";
const char *kSwitchBars = "switch_bars";
const char *kSwitchSeconds = "switch_seconds";
const char *kOrder = "order";
const char *kSmooth = "smooth";
const char *kSoftCut = "soft_cut_seconds";
const char *kSkipScanned = "skip_scanned";
const char *kWidth = "width";
const char *kHeight = "height";
const char *kLastPreset = "last_preset";
// The value of a heading in the audio list, which can't be chosen.
const char *kHeaderValue = "\x01";

enum class Switch { Off = 0, Bars = 1, Seconds = 2 };

// What the render thread tells the source; shared so that an abandoned
// renderer's thread can still write to it after the source is gone.
struct Flags {
	std::atomic<bool> advance{false}; // the current preset failed: move on
	std::atomic<bool> reblock{false}; // presets were blocked
};

std::unique_ptr<PreviewRenderer> previews;

// Renderers being let go are destroyed on a thread of their own: stopping
// one waits on its helper process (up to 3 s to quit, longer if it has to
// be killed), and that must not hold OBS's graphics thread or the source.
class Reaper {
public:
	void retire(std::unique_ptr<ProjectMRenderer> renderer)
	{
		if (!renderer) {
			return;
		}
		{
			std::lock_guard lock(mutex_);
			if (!stopped_) {
				if (!thread_.joinable()) {
					thread_ = std::thread([this] { run(); });
				}
				queue_.push_back(std::move(renderer));
			}
		}
		wake_.notify_all();
		renderer.reset(); // only after stop(): nothing left to wait for
	}

	// At module unload: waits for those still stopping.
	void stop()
	{
		{
			std::lock_guard lock(mutex_);
			stopped_ = true;
		}
		wake_.notify_all();
		if (thread_.joinable()) {
			thread_.join();
		}
	}

private:
	void run()
	{
		os_set_thread_name("milkdrop-reaper");
		std::unique_lock lock(mutex_);
		for (;;) {
			wake_.wait(lock, [&] { return stopped_ || !queue_.empty(); });
			if (queue_.empty()) {
				return;
			}
			std::unique_ptr<ProjectMRenderer> renderer = std::move(queue_.front());
			queue_.pop_front();
			lock.unlock();
			renderer.reset();
			lock.lock();
		}
	}

	std::mutex mutex_;
	std::condition_variable wake_;
	std::deque<std::unique_ptr<ProjectMRenderer>> queue_;
	std::thread thread_;
	bool stopped_ = false;

public:
	~Reaper()
	{
		if (thread_.joinable()) { // stop() never ran: don't terminate
			thread_.detach();
		}
	}
};

Reaper reaper;

void retire(std::unique_ptr<ProjectMRenderer> renderer)
{
	reaper.retire(std::move(renderer));
}

struct Milkdrop {
	obs_source_t *source = nullptr;
	// Settings and state: update and the properties run on the UI thread,
	// tick and render on the graphics thread.
	std::recursive_mutex mutex;
	std::shared_ptr<Flags> flags = std::make_shared<Flags>();

	// Settings.
	std::string folderSetting; // as typed, to rescan only when it changes
	bool scanned = false;
	PresetFolder folder;
	PresetPicker picker;
	std::string audioKey;
	Switch switchMode = Switch::Bars;
	int switchBars = 8;
	double switchSeconds = 20.0;
	bool smooth = true;
	double softCut = 2.0;
	bool skipScanned = true;
	uint32_t width = 1280;
	uint32_t height = 720;

	// State (graphics thread, apart from setup on create/update).
	int current = -1;
	std::shared_ptr<pm::audio::Feed> feed; // null: None
	bool muted = false;                    // the feed's OBS source is muted: no reaction
	std::unique_ptr<ProjectMRenderer> renderer;
	// A replaced renderer still waiting on the driver for its context: no
	// new one is made until it gets one (it would only wait as well).
	std::unique_ptr<ProjectMRenderer> waiting;
	bool showing = false;
	uint64_t activeSinceNs = 0;
	bool warnedNoContext = false;
	// Retrying a renderer that could not start (see kRetryNs); 0 when not.
	uint64_t retryAtNs = 0;
	uint64_t retryDelayNs = 0;
	// The preset a renderer hung on. Blocked only once its replacement
	// renders: when the driver itself stopped (a Remote Desktop session
	// disconnecting stalls AMD's), the replacement can't start either, and
	// the preset is not to blame.
	std::string suspect;
	double sinceSwitch = 0.0;
	int barsSinceSwitch = 0;
	std::atomic<int> bars{0}; // from pm_tempo_bar
	std::atomic<int> manual{0}; // +1 next, -1 previous (properties buttons)
	bool cued = false;          // current was picked while hidden: load it when shown
	// The preset browser's procedures (see procLoadPreset) use dockMutex,
	// never `mutex`, which the graphics thread holds through a tick.
	struct Published {
		std::string path, folder;
		bool showing = false;
	};
	std::mutex dockMutex;
	std::string requested; // under dockMutex: a preset asked for by path
	Published published;   // under dockMutex: copied out at the end of each tick
	void publish();
	int takeRequested();
	// What publish() last saw (graphics thread): it copies only on a change.
	uint64_t folderGeneration = 0; // bumped when `folder` is replaced
	int publishedCurrent = -2;
	uint64_t publishedGeneration = UINT64_MAX;
	bool publishedShowing = false; // the index of `requested`, or -1; clears it

	RendererFrame frame;
	gs_texture_t *texture = nullptr;

	void applyBlocked();
	std::set<std::string> hiddenByLabel; // names kept out only because a label is hidden
	std::vector<std::string> folderKeys; // presetPathKey of each folder.paths, made with the folder
	void makeRenderer();
	void step(int direction);
	void load(int index);
	void tick(float seconds);
	void render();
};

// --- Presets -----------------------------------------------------------------------

void Milkdrop::applyBlocked()
{
	std::set<std::string> blocked;
	PresetLibrary &library = PresetLibrary::instance();
	const std::set<std::string> paths = library.blockedPaths();
	size_t failed = 0;
	for (size_t i = 0; i < folder.paths.size(); ++i) {
		if (paths.count(folder.paths[i])) {
			blocked.insert(folder.names[i]);
			++failed;
		}
	}
	size_t skipped = 0;
	if (skipScanned) {
		for (const auto &[index, verdict] : library.openDropVerdicts(folder)) {
			if (verdict != cache::ScanVerdict::Good) {
				blocked.insert(folder.names[index]);
				++skipped;
			}
		}
	}
	// Hidden by the user's labels: never picked either. Last, so hiddenByLabel
	// holds only presets that nothing else keeps out.
	hiddenByLabel.clear();
	const std::set<std::string> skippedKeys = library.skippedPaths();
	for (size_t i = 0; i < folder.paths.size() && !skippedKeys.empty(); ++i) {
		if (skippedKeys.count(folderKeys[i]) && blocked.insert(folder.names[i]).second) {
			hiddenByLabel.insert(folder.names[i]);
		}
	}
	const size_t hidden = hiddenByLabel.size();
	picker.setBlocked(std::move(blocked));
	blog(LOG_INFO,
	     "%s '%s': %zu presets, %zu blocked after crashing or failing, %zu skipped by OpenDrop VJ's scan, %zu by hidden labels",
	     kLog, obs_source_get_name(source), folder.names.size(), failed, skipped, hidden);
}

void Milkdrop::makeRenderer()
{
	RendererConfig config;
	config.width = width;
	config.height = height;
	obs_video_info video = {};
	if (obs_get_video_info(&video) && video.fps_den) {
		config.fps = (double)video.fps_num / (double)video.fps_den;
	}
	config.softCutSeconds = softCut;
	if (!folder.root.empty()) {
		config.texturePaths.push_back(folder.root);
	}

	ProjectMRenderer::Events events;
	std::shared_ptr<Flags> f = flags;
	events.presetFailed = [f](const std::string &path, const std::string &message) {
		PresetLibrary::instance().block(path, "projectM rejected it: " + message);
		f->reblock = true;
		f->advance = true;
	};
	events.presetRefused = [f](const std::string &path, const std::string &why) {
		PresetLibrary::instance().block(path, "not loaded: it has " + why);
		f->reblock = true;
		f->advance = true;
	};
	// A crash is a strike, not a block (see PresetLibrary::strike). Either
	// way the source moves on to another preset.
	events.presetCrashed = [f](const std::string &path, const std::string &what) {
		PresetLibrary::instance().strike(path, what);
		f->reblock = true;
		f->advance = true;
	};
	// Journal writes happen on the render thread, not OBS's graphics thread.
	events.presetLoading = [](const std::string &path) { PresetLibrary::instance().beginLoad(path); };
	events.presetSettled = [](const std::string &path) { PresetLibrary::instance().endLoad(path); };
	events.presetExcused = [](const std::string &path) { PresetLibrary::instance().endLoad(path); };

	renderer = std::make_unique<ProjectMRenderer>(config, std::move(events));
	warnedNoContext = false;
	renderer->setAudio(muted ? nullptr : feed);
	renderer->setActive(showing);
	activeSinceNs = os_gettime_ns();
	if (current >= 0) {
		load(current);
	}
}

void Milkdrop::load(int index)
{
	if (index < 0 || index >= (int)folder.paths.size() || !renderer) {
		return;
	}
	cued = false; // whatever loads now replaces a cued preset
	current = index;
	sinceSwitch = 0.0;
	barsSinceSwitch = 0;
	// The renderer journals it (presetLoading) before projectM sees it: if
	// it takes OBS down, it is blocked at the next start.
	renderer->loadPreset(folder.paths[(size_t)index], smooth);
	blog(LOG_INFO, "%s '%s' -> %s", kLog, obs_source_get_name(source), folder.names[(size_t)index].c_str());
}

void Milkdrop::step(int direction)
{
	const int index = direction < 0 ? picker.previous(current) : picker.next(current);
	if (index < 0) {
		return;
	}
	load(index);
}

// --- Graphics thread ---------------------------------------------------------------

void Milkdrop::publish()
{
	if (current == publishedCurrent && folderGeneration == publishedGeneration && showing == publishedShowing) {
		return;
	}
	publishedCurrent = current;
	publishedGeneration = folderGeneration;
	publishedShowing = showing;
	Published now;
	if (current >= 0 && current < (int)folder.paths.size()) {
		now.path = folder.paths[(size_t)current];
	}
	now.folder = folder.root;
	now.showing = showing;
	std::lock_guard lock(dockMutex);
	published = std::move(now);
}

int Milkdrop::takeRequested()
{
	std::string path;
	{
		std::lock_guard lock(dockMutex);
		path.swap(requested);
	}
	if (path.empty()) {
		return -1;
	}
	const auto it = std::find(folder.paths.begin(), folder.paths.end(), path);
	if (it == folder.paths.end()) {
		blog(LOG_WARNING, "%s '%s': not playing '%s': it is not in the source's preset folder", kLog,
		     obs_source_get_name(source), path.c_str());
		return -1;
	}
	return (int)(it - folder.paths.begin());
}

void Milkdrop::tick(float seconds)
{
	std::lock_guard lock(mutex);
	struct PublishOnExit {
		Milkdrop *m;
		~PublishOnExit() { m->publish(); }
	} publishOnExit{this};
	if (folder.paths.empty()) {
		takeRequested(); // logged and dropped
		return;
	}
	// Muted: silent to visualizers too, as to the audience.
	if (const bool now = feed && feed->sourceMuted(); now != muted) {
		muted = now;
		if (renderer) {
			renderer->setAudio(muted ? nullptr : feed);
		}
	}
	// Hidden: no rendering, and no preset changes (each one is a load and a
	// journal write); it carries on where it was when shown again.
	if (!showing) {
		// A preset picked (or stepped to) while hidden is cued: it becomes
		// the current one now, and is loaded once the source is shown.
		if (flags->reblock.exchange(false)) {
			applyBlocked(); // so a step while hidden skips what it should
		}
		int index = takeRequested();
		if (const int m = manual.exchange(0)) {
			const int from = index >= 0 ? index : current;
			index = m < 0 ? picker.previous(from) : picker.next(from);
		}
		if (index >= 0) {
			current = index;
			cued = true;
		}
		return;
	}
	if (waiting) {
		if (waiting->startedNs() == 0 && waiting->error().empty()) {
			return;
		}
		waiting->release(); // the driver answers again
		retire(std::move(waiting));
	}
	if (!renderer) {
		makeRenderer();
		if (current < 0) {
			step(1);
		}
	}

	// One that could not start: try again later, with what it was showing.
	if (!renderer->error().empty()) {
		const uint64_t now = os_gettime_ns();
		if (!suspect.empty()) {
			blog(LOG_WARNING, "%s '%s': not blocking '%s': the renderer after it could not start either, so the driver had stopped, not the preset",
			     kLog, obs_source_get_name(source), suspect.c_str());
			PresetLibrary::instance().endLoad(suspect);
			suspect.clear();
		}
		if (retryAtNs == 0) {
			retryDelayNs = retryDelayNs ? std::min(retryDelayNs * 2, kRetryMaxNs) : kRetryNs;
			retryAtNs = now + retryDelayNs;
			blog(LOG_WARNING, "%s '%s': trying again in %llu s", kLog, obs_source_get_name(source),
			     (unsigned long long)(retryDelayNs / kSecondNs));
		} else if (now >= retryAtNs) {
			retryAtNs = 0;
			retire(std::move(renderer));
			// Not again with a preset that just crashed it.
			if (flags->reblock.exchange(false)) {
				applyBlocked();
			}
			if (flags->advance.exchange(false)) {
				current = picker.next(current);
			}
			makeRenderer();
		}
		return;
	}

	renderer->requestFrame();

	// A render thread that stopped answering: leave it behind, block what
	// it was loading or rendering, and start over.
	const uint64_t now = os_gettime_ns();
	// loadingSince before heartbeat (see ProjectMRenderer::loadingSinceNs).
	const uint64_t started = renderer->startedNs();
	const uint64_t loadingSince = renderer->loadingSinceNs();
	const uint64_t heartbeat = renderer->heartbeatNs();
	uint64_t deadline = UINT64_MAX;
	if (started == 0) {
		// Still making its OpenGL context: no preset has run, and a new
		// renderer would block in the driver the same way. Wait for it.
		if (!warnedNoContext && renderer->error().empty() && now > activeSinceNs + kStartHangNs) {
			warnedNoContext = true;
			blog(LOG_WARNING,
			     "%s '%s': the graphics driver has not made an OpenGL context yet (is the Remote "
			     "Desktop session disconnected?); still waiting",
			     kLog, obs_source_get_name(source));
		}
	} else if (heartbeat == 0) {
		deadline = std::max(started, activeSinceNs) + kStartHangNs;
	} else if (loadingSince != 0) {
		deadline = std::max(loadingSince, activeSinceNs) + kLoadHangNs;
	} else {
		deadline = std::max(heartbeat, activeSinceNs) + kHangNs;
	}
	if (renderer->error().empty() && now > deadline) {
		// What the renderer is stuck on, not what was asked for since.
		std::string path = renderer->activePreset();
		if (path.empty() && current >= 0) {
			path = folder.paths[(size_t)current];
		}
		blog(LOG_ERROR, "%s '%s': the renderer stopped responding on '%s'; starting a new one", kLog,
		     obs_source_get_name(source), path.c_str());
		renderer->abandon();
		retire(std::move(renderer));
		suspect = path; // blocked once the new one renders (see suspect)
		const int next = picker.next(current);
		current = -1;
		makeRenderer();
		load(next);
		return;
	}

	if (heartbeat != 0) {
		retryDelayNs = 0; // rendering again
		if (!suspect.empty()) {
			PresetLibrary::instance().strike(suspect, "projectM hung on it");
			suspect.clear();
			flags->reblock = true;
		}
	}
	if (flags->reblock.exchange(false)) {
		applyBlocked();
	}
	// No new presets for a renderer that is behind (a long load, maybe a
	// hang): they would only queue up, and blur what the watchdog blames.
	if (started == 0 || (heartbeat != 0 && now > heartbeat + kSecondNs)) {
		return;
	}
	if (flags->advance.exchange(false)) {
		step(1);
		return;
	}
	if (const int m = manual.exchange(0)) {
		step(m);
		return;
	}
	if (const int index = takeRequested(); index >= 0) {
		load(index);
		return;
	}
	if (cued) {
		load(current);
		return;
	}

	sinceSwitch += seconds;
	barsSinceSwitch += bars.exchange(0);
	if ((switchMode == Switch::Bars && barsSinceSwitch >= switchBars) ||
	    (switchMode == Switch::Seconds && sinceSwitch >= switchSeconds)) {
		step(1);
	}
}

void Milkdrop::render()
{
	std::lock_guard lock(mutex);
	if (renderer && renderer->takeFrame(frame)) {
		if (texture && (gs_texture_get_width(texture) != frame.width ||
				gs_texture_get_height(texture) != frame.height)) {
			gs_texture_destroy(texture);
			texture = nullptr;
		}
		if (!texture) {
			texture = gs_texture_create(frame.width, frame.height, GS_RGBA, 1, nullptr, GS_DYNAMIC);
		}
		if (texture) {
			gs_texture_set_image(texture, frame.pixels.data(), frame.width * 4, false);
		}
	}
	if (!texture) {
		return;
	}
	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_OPAQUE);
	gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), texture);
	while (gs_effect_loop(effect, "Draw")) {
		// Rows arrive bottom first (OpenGL).
		gs_draw_sprite(texture, GS_FLIP_V, width, height);
	}
}

// --- OBS callbacks -----------------------------------------------------------------

void onBar(void *data, calldata_t *)
{
	static_cast<Milkdrop *>(data)->bars.fetch_add(1);
}

const char *getName(void *)
{
	return "MilkDrop Visualizer";
}

void getDefaults(obs_data_t *settings)
{
	obs_video_info video = {};
	if (obs_get_video_info(&video)) {
		obs_data_set_default_int(settings, kWidth, video.base_width);
		obs_data_set_default_int(settings, kHeight, video.base_height);
	} else {
		obs_data_set_default_int(settings, kWidth, 1280);
		obs_data_set_default_int(settings, kHeight, 720);
	}
	obs_data_set_default_string(settings, kFolder, PresetLibrary::openDropPresetDir().c_str());
	obs_data_set_default_string(settings, kAudio, pm::audio::visualizerKeyFromFeed("").c_str());
	obs_data_set_default_int(settings, kSwitch, (int)Switch::Bars);
	obs_data_set_default_int(settings, kSwitchBars, 8);
	obs_data_set_default_int(settings, kSwitchSeconds, 20);
	obs_data_set_default_int(settings, kOrder, (int)PresetPicker::Order::Shuffle);
	obs_data_set_default_bool(settings, kSmooth, true);
	obs_data_set_default_double(settings, kSoftCut, 2.0);
	obs_data_set_default_bool(settings, kSkipScanned, true);
}

void update(void *data, obs_data_t *settings)
{
	auto *m = static_cast<Milkdrop *>(data);
	const uint32_t width = (uint32_t)std::clamp<long long>(obs_data_get_int(settings, kWidth), 16, 7680);
	const uint32_t height = (uint32_t)std::clamp<long long>(obs_data_get_int(settings, kHeight), 16, 4320);
	const double softCut = std::clamp(obs_data_get_double(settings, kSoftCut), 0.0, 30.0);
	const std::string root = obs_data_get_string(settings, kFolder);
	const bool skipScanned = obs_data_get_bool(settings, kSkipScanned);

	// Scanning a big folder (and counting its thumbnails) takes a while:
	// done without the lock, which OBS's graphics thread takes every frame.
	bool rescan;
	{
		std::lock_guard lock(m->mutex);
		// An empty result is retried: the folder may be on a drive that
		// wasn't there yet.
		rescan = !m->scanned || root != m->folderSetting || skipScanned != m->skipScanned ||
			 m->folder.names.empty();
	}
	std::optional<PresetFolder> scannedFolder;
	std::vector<std::string> scannedKeys; // presetPathKey of each path, made outside the lock
	if (rescan) {
		scannedFolder = PresetLibrary::scanFolder(root);
		scannedKeys.reserve(scannedFolder->paths.size());
		for (const std::string &path : scannedFolder->paths) {
			scannedKeys.push_back(presetPathKey(path));
		}
		size_t thumbs = 0, fromOpenDrop = 0;
		PresetLibrary &library = PresetLibrary::instance();
		for (const std::string &name : scannedFolder->names) {
			const std::string file = library.thumbnailFile(scannedFolder->root, name);
			if (!file.empty()) {
				++thumbs;
				fromOpenDrop += file != library.ownThumbnailFile(scannedFolder->root, name);
			}
		}
		blog(LOG_INFO, "%s %zu of %zu presets in '%s' have a thumbnail (%zu from OpenDrop VJ's cache)", kLog,
		     thumbs, scannedFolder->names.size(), scannedFolder->root.c_str(), fromOpenDrop);
	}

	// Starting and stopping a feed (a capture device, maybe) takes a moment:
	// not under the lock either. `feed` ends up holding the old one.
	const std::string audioKey = obs_data_get_string(settings, kAudio);
	std::shared_ptr<pm::audio::Feed> feed;
	bool audioChanged;
	{
		std::lock_guard lock(m->mutex);
		audioChanged = audioKey != m->audioKey;
	}
	if (audioChanged) {
		if (const auto key = pm::audio::feedKeyFromVisualizer(audioKey)) {
			feed = pm::audio::Feed::acquire(*key);
		}
	}

	std::lock_guard lock(m->mutex);
	m->switchMode = (Switch)std::clamp<long long>(obs_data_get_int(settings, kSwitch), 0, 2);
	m->switchBars = (int)std::clamp<long long>(obs_data_get_int(settings, kSwitchBars), 1, 256);
	m->switchSeconds = (double)std::clamp<long long>(obs_data_get_int(settings, kSwitchSeconds), 1, 3600);
	m->picker.setOrder((PresetPicker::Order)std::clamp<long long>(obs_data_get_int(settings, kOrder), 0, 1));
	m->picker.setSeed(os_gettime_ns());
	m->smooth = obs_data_get_bool(settings, kSmooth);

	bool rebuild = width != m->width || height != m->height || softCut != m->softCut;
	m->width = width;
	m->height = height;
	m->softCut = softCut;

	if (scannedFolder) {
		m->scanned = true;
		m->folderSetting = root;
		m->skipScanned = skipScanned;
		std::string last = obs_data_get_string(settings, kLastPreset);
		if (m->current >= 0 && m->current < (int)m->folder.names.size()) {
			last = m->folder.names[(size_t)m->current];
		}
		m->folder = std::move(*scannedFolder);
		++m->folderGeneration;
		m->folderKeys = std::move(scannedKeys); // not made in applyBlocked: that runs on the graphics thread
		m->picker.setPresets(m->folder.names);
		m->applyBlocked();
		m->current = m->picker.indexOf(last);
		if (m->current >= 0 && m->picker.blocked(last)) {
			m->current = -1;
		}
		rebuild = true;
	}

	if (audioChanged) {
		m->audioKey = audioKey;
		m->feed.swap(feed);
		m->muted = m->feed && m->feed->sourceMuted();
		if (m->renderer) {
			m->renderer->setAudio(m->muted ? nullptr : m->feed);
		}
	}
	if (rebuild && m->renderer) {
		// Made again on the next tick. One still waiting on the driver for
		// its context is let go without waiting, and kept as the one to
		// watch (see tick) so that no more pile up behind it.
		if (m->renderer->startedNs() == 0 && m->renderer->error().empty()) {
			if (m->waiting) {
				m->renderer->release();
				retire(std::move(m->renderer));
			} else {
				m->waiting = std::move(m->renderer);
			}
		} else {
			retire(std::move(m->renderer));
		}
	}
}

// Procedures for the preset browser dock (preset-browser-dock.cpp), on the
// source's proc handler. Any thread.
//   load_preset(in string path)   plays that preset next (a path from the
//                                 source's folder, as scanFolder gives it);
//                                 while hidden, cues it for when shown
//   step(in int direction)        next (+1) or previous (-1) preset
//   refresh_blocked()             re-reads the blocked presets
//   current_preset(out string path, out string folder, out bool showing)
//                                 as of the last tick; never waits on the
//                                 graphics thread
void procLoadPreset(void *data, calldata_t *cd)
{
	auto *m = static_cast<Milkdrop *>(data);
	const char *path = calldata_string(cd, "path");
	std::lock_guard lock(m->dockMutex);
	m->requested = path ? path : "";
}

void procStep(void *data, calldata_t *cd)
{
	static_cast<Milkdrop *>(data)->manual = calldata_int(cd, "direction") < 0 ? -1 : 1;
}

void procRefreshBlocked(void *data, calldata_t *)
{
	static_cast<Milkdrop *>(data)->flags->reblock = true;
}

void procCurrentPreset(void *data, calldata_t *cd)
{
	auto *m = static_cast<Milkdrop *>(data);
	std::lock_guard lock(m->dockMutex);
	calldata_set_string(cd, "path", m->published.path.c_str());
	calldata_set_string(cd, "folder", m->published.folder.c_str());
	calldata_set_bool(cd, "showing", m->published.showing);
}

void *create(obs_data_t *settings, obs_source_t *source)
{
	auto *m = new Milkdrop();
	m->source = source;
	update(m, settings);
	proc_handler_t *procs = obs_source_get_proc_handler(source);
	proc_handler_add(procs, "void load_preset(in string path)", procLoadPreset, m);
	proc_handler_add(procs, "void step(in int direction)", procStep, m);
	proc_handler_add(procs, "void refresh_blocked()", procRefreshBlocked, m);
	proc_handler_add(procs, "void current_preset(out string path, out string folder, out bool showing)", procCurrentPreset, m);
	signal_handler_connect(obs_get_signal_handler(), "pm_tempo_bar", onBar, m);
	return m;
}

void destroy(void *data)
{
	auto *m = static_cast<Milkdrop *>(data);
	signal_handler_disconnect(obs_get_signal_handler(), "pm_tempo_bar", onBar, m);
	std::unique_ptr<ProjectMRenderer> renderer, waiting;
	{
		std::lock_guard lock(m->mutex);
		renderer = std::move(m->renderer);
		waiting = std::move(m->waiting);
		// The renderer holds the feed too, so the last reference goes with
		// it below: closing a capture device takes a moment as well.
		if (renderer) {
			renderer->setAudio(m->feed);
		}
		m->feed.reset();
	}
	// Stopped on the reaper's thread: OBS may destroy a source on its
	// graphics thread. One still waiting on the driver is let go at once.
	for (auto *r : {&renderer, &waiting}) {
		if (*r && (*r)->startedNs() == 0) {
			(*r)->release();
		}
		retire(std::move(*r));
	}
	obs_enter_graphics();
	if (m->texture) {
		gs_texture_destroy(m->texture);
	}
	obs_leave_graphics();
	delete m;
}

void save(void *data, obs_data_t *settings)
{
	auto *m = static_cast<Milkdrop *>(data);
	std::lock_guard lock(m->mutex);
	if (m->current >= 0 && m->current < (int)m->folder.names.size()) {
		obs_data_set_string(settings, kLastPreset, m->folder.names[(size_t)m->current].c_str());
	}
}

void show(void *data)
{
	auto *m = static_cast<Milkdrop *>(data);
	std::lock_guard lock(m->mutex);
	m->showing = true;
	m->activeSinceNs = os_gettime_ns();
	if (m->renderer) {
		m->renderer->setActive(true);
	}
}

void hide(void *data)
{
	auto *m = static_cast<Milkdrop *>(data);
	std::lock_guard lock(m->mutex);
	m->showing = false;
	if (m->renderer) {
		m->renderer->setActive(false);
	}
}

void videoTick(void *data, float seconds)
{
	static_cast<Milkdrop *>(data)->tick(seconds);
}

void videoRender(void *data, gs_effect_t *)
{
	static_cast<Milkdrop *>(data)->render();
}

uint32_t getWidth(void *data)
{
	return static_cast<Milkdrop *>(data)->width;
}

uint32_t getHeight(void *data)
{
	return static_cast<Milkdrop *>(data)->height;
}

// --- Properties --------------------------------------------------------------------

// The buttons exist only in a source's own properties (see getProperties),
// but check anyway: OBS can build properties without a source.
bool onNext(obs_properties_t *, obs_property_t *, void *data)
{
	if (!data) {
		return false;
	}
	static_cast<Milkdrop *>(data)->manual = 1;
	return false;
}

bool onPrevious(obs_properties_t *, obs_property_t *, void *data)
{
	if (!data) {
		return false;
	}
	static_cast<Milkdrop *>(data)->manual = -1;
	return false;
}

bool onUnblock(obs_properties_t *, obs_property_t *, void *data)
{
	auto *m = static_cast<Milkdrop *>(data);
	PresetLibrary::instance().clearBlocked();
	if (m) {
		m->flags->reblock = true;
	}
	return false;
}

bool onRenderPreviews(obs_properties_t *, obs_property_t *, void *data)
{
	auto *m = static_cast<Milkdrop *>(data);
	if (!m) {
		return false;
	}
	std::lock_guard lock(m->mutex);
	PresetLibrary &library = PresetLibrary::instance();
	std::vector<PreviewRenderer::Job> jobs;
	for (size_t i = 0; i < m->folder.names.size(); ++i) {
		const std::string &name = m->folder.names[i];
		// Presets kept out only by a hidden label still get previews.
		if (m->picker.blocked(name) && !m->hiddenByLabel.count(name)) {
			continue;
		}
		PreviewRenderer::Job job;
		job.presetPath = m->folder.paths[i];
		if (library.thumbnailFile(m->folder.root, name).empty()) {
			job.thumbPath = library.ownThumbnailFile(m->folder.root, name);
		}
		if (library.previewFile(m->folder.root, name).empty()) {
			job.stripPath = library.ownPreviewFile(m->folder.root, name);
		}
		if (!job.thumbPath.empty() || !job.stripPath.empty()) {
			jobs.push_back(std::move(job));
		}
	}
	blog(LOG_INFO, "%s rendering %zu missing thumbnails and previews", kLog, jobs.size());
	if (jobs.empty()) {
		return false;
	}
	if (!previews) {
		PreviewRenderer::Events events;
		events.started = [](const PreviewRenderer::Job &job) { PresetLibrary::instance().beginLoad(job.presetPath); };
		events.finished = [](const PreviewRenderer::Job &job, bool ok, bool presetAtFault,
				     const std::string &why) {
			if (presetAtFault) {
				// Rejected: blocked; crashed: a strike.
				auto &library = PresetLibrary::instance();
				if (why.rfind("crashed", 0) == 0) {
					library.strike(job.presetPath, "rendering its preview: " + why);
				} else {
					library.block(job.presetPath, "rendering its preview: " + why);
				}
				return;
			}
			PresetLibrary::instance().endLoad(job.presetPath);
			if (!ok) {
				// Disk or OpenGL trouble: not the preset's fault.
				blog(LOG_WARNING, "%s previews: '%s': %s", kLog, job.presetPath.c_str(), why.c_str());
			}
		};
		events.idle = []() { blog(LOG_INFO, "%s previews: done", kLog); };
		previews = std::make_unique<PreviewRenderer>(std::vector<std::string>{m->folder.root}, std::move(events));
	}
	previews->enqueue(std::move(jobs));
	return false;
}

// The chosen input's meter, gain, channels and visual offset, in a dialog.
bool onInputSetup(obs_properties_t *, obs_property_t *, void *data)
{
	auto *m = static_cast<Milkdrop *>(data);
	obs_data_t *settings = obs_source_get_settings(m->source);
	const std::string saved = obs_data_get_string(settings, kAudio);
	obs_data_release(settings);
	if (const auto key = pm::audio::feedKeyFromVisualizer(saved)) {
		pm::audio::openInputDialog(static_cast<QWidget *>(obs_frontend_get_main_window()), *key);
	}
	return false;
}

obs_properties_t *getProperties(void *data)
{
	auto *m = static_cast<Milkdrop *>(data);
	obs_properties_t *props = obs_properties_create();

	obs_properties_add_path(props, kFolder, "Preset folder", OBS_PATH_DIRECTORY, nullptr,
				m && !m->folder.root.empty() ? m->folder.root.c_str() : nullptr);

	obs_property_t *audio = obs_properties_add_list(props, kAudio, "Audio", OBS_COMBO_TYPE_LIST,
							OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(audio, "None", "");
	std::string chosen;
	if (m) {
		obs_data_t *settings = obs_source_get_settings(m->source);
		chosen = obs_data_get_string(settings, kAudio);
		obs_data_release(settings);
	}
	bool found = chosen.empty();
	const auto add = [&](const std::string &label, const std::string &feedKey) {
		const std::string key = pm::audio::visualizerKeyFromFeed(feedKey);
		obs_property_list_add_string(audio, label.c_str(), key.c_str());
		found = found || key == chosen;
	};
	// The same inputs as Beat / Audio Modulate and the tempo settings,
	// devices included, and the other output tracks after the master mix.
	bool first = true;
	for (const pm::audio::Feed::Choice &choice : pm::audio::Feed::allChoices()) {
		if (choice.header) {
			const size_t i = obs_property_list_add_string(audio, choice.label.c_str(), kHeaderValue);
			obs_property_list_item_disable(audio, i, true);
			continue;
		}
		add(choice.label, choice.key);
		if (std::exchange(first, false)) {
			for (int track = 2; track <= pm::audio::kMaxMixTracks; ++track) {
				add("Output mix (track " + std::to_string(track) + ")", pm::audio::mixKey(track));
			}
		}
	}
	if (!found) {
		const auto key = pm::audio::feedKeyFromVisualizer(chosen);
		const bool lineIn = key && pm::audio::parseFeedKey(*key).kind == pm::audio::KeyKind::LineIn;
		obs_property_list_add_string(audio, lineIn ? "(audio device not connected)" : "(missing source)",
					     chosen.c_str());
	}
	obs_property_set_long_description(audio, "What the visualizer reacts to: everything OBS outputs on a "
						 "track, one audio source, or an input device (a line-in, which "
						 "drives visuals only and is never streamed).");
	if (m) {
		obs_properties_add_button2(props, "audio_input_setup", "Input level, gain, channels and offset...",
					   onInputSetup, data);
		std::shared_ptr<pm::audio::Feed> feed;
		{
			std::lock_guard lock(m->mutex);
			feed = m->feed;
		}
		const std::string status = feed ? feed->statusText() : "Not listening to anything";
		obs_properties_add_text(props, "audio_status", status.c_str(), OBS_TEXT_INFO);
	}

	obs_property_t *mode = obs_properties_add_list(props, kSwitch, "Change preset", OBS_COMBO_TYPE_LIST,
						       OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(mode, "By hand", (int)Switch::Off);
	obs_property_list_add_int(mode, "Every few bars (Tempo clock)", (int)Switch::Bars);
	obs_property_list_add_int(mode, "Every few seconds", (int)Switch::Seconds);
	obs_properties_add_int(props, kSwitchBars, "Bars", 1, 256, 1);
	obs_properties_add_int(props, kSwitchSeconds, "Seconds", 1, 3600, 1);
	obs_property_t *order = obs_properties_add_list(props, kOrder, "Order", OBS_COMBO_TYPE_LIST,
							OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(order, "In order", (int)PresetPicker::Order::Sequential);
	obs_property_list_add_int(order, "Shuffle", (int)PresetPicker::Order::Shuffle);
	obs_properties_add_bool(props, kSmooth, "Blend into the next preset");
	obs_properties_add_float(props, kSoftCut, "Blend seconds", 0.0, 30.0, 0.1);

	obs_properties_add_bool(props, kSkipScanned, "Skip presets OpenDrop VJ's library scan found broken, black or frozen");
	obs_properties_add_int(props, kWidth, "Width", 16, 7680, 1);
	obs_properties_add_int(props, kHeight, "Height", 16, 4320, 1);

	if (m) {
		obs_properties_add_button2(props, "next", "Next preset", onNext, data);
		obs_properties_add_button2(props, "previous", "Previous preset", onPrevious, data);
		obs_properties_add_button2(props, "render_previews", "Render missing thumbnails and previews",
					   onRenderPreviews, data);
	}
	const std::string unblock = "Unblock presets that crashed or failed (" +
				    std::to_string(PresetLibrary::instance().blockedCount()) + " blocked, " +
				    std::to_string(PresetLibrary::instance().suspectCount()) + " with one crash)";
	obs_properties_add_button2(props, "unblock", unblock.c_str(), onUnblock, data);
	return props;
}

} // namespace

void registerMilkdropSource()
{
	setCrashDumpFolder(QFileInfo(moduleConfigPath("milkdrop-crashes")).absoluteFilePath().toStdString());
	obs_source_info info = {};
	info.id = kId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW;
	info.get_name = getName;
	info.create = create;
	info.destroy = destroy;
	info.update = update;
	info.get_defaults = getDefaults;
	info.get_properties = getProperties;
	info.save = save;
	info.show = show;
	info.hide = hide;
	info.video_tick = videoTick;
	info.video_render = videoRender;
	info.get_width = getWidth;
	info.get_height = getHeight;
	obs_register_source(&info);
}

void shutdownMilkdrop()
{
	previews.reset();
}

void unloadMilkdrop()
{
	reaper.stop();
}

} // namespace pm::viz
