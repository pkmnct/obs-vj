#include "plugin/tempo/tempo-service.hpp"

#include "plugin/module-paths.hpp"

#include <obs-module.h>
#include <util/platform.h>

#include <QFileInfo>

#include <algorithm>
#include <cmath>
#include <utility>

namespace pm::tempo {

namespace {

Service *gService = nullptr;

constexpr double kNudgeBeats = 0.05;

QString configFile()
{
	return moduleConfigPath("tempo.json");
}

struct HotkeyDef {
	const char *name;
	const char *description;
	void (*action)(Service &);
};

constexpr HotkeyDef kHotkeys[] = {
	{"pm_tempo.tap", "Tempo: Tap", [](Service &s) { s.tap(); }},
	{"pm_tempo.resync", "Tempo: Resync (now is beat 1)", [](Service &s) { s.resync(); }},
	{"pm_tempo.nudge_back", "Tempo: Nudge back", [](Service &s) { s.nudge(-kNudgeBeats); }},
	{"pm_tempo.nudge_forward", "Tempo: Nudge forward", [](Service &s) { s.nudge(kNudgeBeats); }},
};

void onHotkey(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	// Hotkeys fire on the hotkey thread; the service is thread-safe.
	if (pressed && gService) {
		static_cast<const HotkeyDef *>(data)->action(*gService);
	}
}

// --- API for other plugins and scripts ----------------------------------------

void procGet(void *, calldata_t *cd)
{
	if (!gService) {
		return;
	}
	const Snapshot s = gService->snapshot();
	calldata_set_float(cd, "bpm", s.bpm);
	calldata_set_float(cd, "beat", s.beat);
	calldata_set_int(cd, "quantum", s.quantum);
	calldata_set_string(cd, "source", sourceKey(s.source));
	calldata_set_bool(cd, "playing", s.playing);
}

void procTap(void *, calldata_t *)
{
	if (gService) {
		gService->tap();
	}
}

void procResync(void *, calldata_t *)
{
	if (gService) {
		gService->resync();
	}
}

void procSetBpm(void *, calldata_t *cd)
{
	if (gService) {
		gService->setInternalBpm(calldata_float(cd, "bpm"));
	}
}

void procNudge(void *, calldata_t *cd)
{
	if (gService) {
		gService->nudge(calldata_float(cd, "beats"));
	}
}

const char *kSignals[] = {
	"void pm_tempo_beat(int beat, int beat_in_bar, int bar, float bpm)",
	"void pm_tempo_bar(int bar, float bpm)",
	nullptr,
};

} // namespace

Service *Service::instance()
{
	return gService;
}

uint64_t Service::now()
{
	return os_gettime_ns();
}

Service::Service() = default;

Service::~Service()
{
	obs_data_release(settings_);
}

void Service::startup()
{
	if (gService) {
		return;
	}
	gService = new Service();
	gService->loadSettings();
	gService->registerApi();
	gService->registerHotkeys();
	gService->inputs_ = createTempoInputs();
	gService->startInputs();
	obs_add_tick_callback(onTick, gService);
	blog(LOG_INFO, "[obs-vj] tempo: %zu input(s)", gService->inputs_.size());
}

void Service::shutdown()
{
	if (!gService) {
		return;
	}
	obs_remove_tick_callback(onTick, gService);
	gService->stopInputs();
	gService->saveSettings();
	for (obs_hotkey_id id : gService->hotkeys_) {
		obs_hotkey_unregister(id);
	}
	// libobs has no way to remove procs; they check gService first.
	Service *service = gService;
	gService = nullptr;
	delete service;
}

// --- Settings ----------------------------------------------------------------

void Service::loadSettings()
{
	const QString path = configFile();
	settings_ = path.isEmpty() ? nullptr
				   : obs_data_create_from_json_file_safe(path.toUtf8().constData(), "bak");
	if (!settings_) {
		settings_ = obs_data_create();
	}
	obs_data_set_default_double(settings_, "internal_bpm", kDefaultBpm);
	obs_data_set_default_int(settings_, "quantum", kDefaultQuantum);
	obs_data_set_default_string(settings_, "mode", "auto");
	obs_data_set_default_double(settings_, "launch_quantize", 0.0);

	const uint64_t ns = now();
	std::lock_guard lock(mutex_);
	engine_.setQuantum((int)obs_data_get_int(settings_, "quantum"));
	engine_.setInternalBpm(obs_data_get_double(settings_, "internal_bpm"), ns);
	engine_.setMode(sourceFromKey(obs_data_get_string(settings_, "mode")));
	launchQuantize_ = obs_data_get_double(settings_, "launch_quantize");
}

void Service::saveSettings()
{
	if (!settings_) {
		return;
	}
	{
		std::lock_guard lock(mutex_);
		obs_data_set_double(settings_, "internal_bpm", engine_.internalBpm());
		obs_data_set_int(settings_, "quantum", engine_.timeline().quantum());
		const std::optional<Source> mode = engine_.mode();
		obs_data_set_string(settings_, "mode", mode ? sourceKey(*mode) : "auto");
		obs_data_set_double(settings_, "launch_quantize", launchQuantize_);
	}

	obs_data_t *hotkeys = obs_data_create();
	for (size_t i = 0; i < hotkeys_.size(); ++i) {
		obs_data_array_t *bindings = obs_hotkey_save(hotkeys_[i]);
		obs_data_set_array(hotkeys, kHotkeys[i].name, bindings);
		obs_data_array_release(bindings);
	}
	obs_data_set_obj(settings_, "hotkeys", hotkeys);
	obs_data_release(hotkeys);

	const QString path = configFile();
	if (path.isEmpty()) {
		return;
	}
	os_mkdirs(QFileInfo(path).absolutePath().toUtf8().constData());
	if (!obs_data_save_json_pretty_safe(settings_, path.toUtf8().constData(), "tmp", "bak")) {
		blog(LOG_WARNING, "[obs-vj] tempo: could not save %s", path.toUtf8().constData());
	}
}

obs_data_t *Service::inputSettings(Source source)
{
	obs_data_t *inputs = obs_data_get_obj(settings_, "inputs");
	if (!inputs) {
		inputs = obs_data_create();
		obs_data_set_obj(settings_, "inputs", inputs);
	}
	obs_data_t *settings = obs_data_get_obj(inputs, sourceKey(source));
	if (!settings) {
		settings = obs_data_create();
		obs_data_set_obj(inputs, sourceKey(source), settings);
	}
	obs_data_release(inputs);
	// The parent holds a reference, so it stays valid while settings_ does.
	obs_data_release(settings);
	return settings;
}

TempoInput *Service::input(Source source) const
{
	for (const auto &input : inputs_) {
		if (input->source() == source) {
			return input.get();
		}
	}
	return nullptr;
}

void Service::applyInputSettings(Source source)
{
	if (TempoInput *in = input(source)) {
		in->update(inputSettings(source));
	}
	saveSettings();
}

void Service::startInputs()
{
	for (const auto &input : inputs_) {
		input->start(inputSettings(input->source()));
	}
}

void Service::stopInputs()
{
	for (const auto &input : inputs_) {
		input->stop();
	}
}

// --- API, hotkeys ------------------------------------------------------------

void Service::registerApi()
{
	proc_handler_t *ph = obs_get_proc_handler();
	proc_handler_add(ph,
			 "void pm_tempo_get(out float bpm, out float beat, out int quantum, out string source, "
			 "out bool playing)",
			 procGet, nullptr);
	proc_handler_add(ph, "void pm_tempo_tap()", procTap, nullptr);
	proc_handler_add(ph, "void pm_tempo_resync()", procResync, nullptr);
	proc_handler_add(ph, "void pm_tempo_set_bpm(in float bpm)", procSetBpm, nullptr);
	proc_handler_add(ph, "void pm_tempo_nudge(in float beats)", procNudge, nullptr);
	signal_handler_add_array(obs_get_signal_handler(), kSignals);
}

void Service::registerHotkeys()
{
	obs_data_t *saved = obs_data_get_obj(settings_, "hotkeys");
	for (const HotkeyDef &def : kHotkeys) {
		const obs_hotkey_id id = obs_hotkey_register_frontend(def.name, def.description, onHotkey,
								      const_cast<HotkeyDef *>(&def));
		hotkeys_.push_back(id);
		if (saved) {
			obs_data_array_t *bindings = obs_data_get_array(saved, def.name);
			if (bindings) {
				obs_hotkey_load(id, bindings);
				obs_data_array_release(bindings);
			}
		}
	}
	obs_data_release(saved);
}

// --- Clock -------------------------------------------------------------------

Snapshot Service::snapshot() const
{
	return snapshot(now());
}

Snapshot Service::snapshot(uint64_t ns) const
{
	std::lock_guard lock(mutex_);
	return engine_.snapshot(ns);
}

void Service::observe(Source source, const Observation &observation)
{
	std::lock_guard lock(mutex_);
	engine_.observe(source, observation);
}

void Service::tap()
{
	tap(now());
}

void Service::tap(uint64_t ns)
{
	std::lock_guard lock(mutex_);
	engine_.tap(ns);
}

void Service::setInternalBpm(double bpm)
{
	const uint64_t ns = now();
	std::lock_guard lock(mutex_);
	engine_.setInternalBpm(bpm, ns);
}

void Service::nudge(double beats)
{
	std::lock_guard lock(mutex_);
	engine_.nudge(beats);
}

void Service::resync()
{
	const uint64_t ns = now();
	std::lock_guard lock(mutex_);
	engine_.resync(ns);
}

void Service::setQuantum(int quantum)
{
	std::lock_guard lock(mutex_);
	engine_.setQuantum(quantum);
}

void Service::setMode(std::optional<Source> mode)
{
	std::lock_guard lock(mutex_);
	engine_.setMode(mode);
}

std::optional<Source> Service::mode() const
{
	std::lock_guard lock(mutex_);
	return engine_.mode();
}

double Service::internalBpm() const
{
	std::lock_guard lock(mutex_);
	return engine_.internalBpm();
}

int Service::quantum() const
{
	std::lock_guard lock(mutex_);
	return engine_.timeline().quantum();
}

SourceStatus Service::status(Source source) const
{
	std::lock_guard lock(mutex_);
	return engine_.status(source);
}

bool Service::live(Source source) const
{
	const uint64_t ns = now();
	std::lock_guard lock(mutex_);
	return engine_.live(source, ns);
}

double Service::launchQuantize() const
{
	std::lock_guard lock(mutex_);
	return launchQuantize_;
}

void Service::setLaunchQuantize(double value)
{
	std::lock_guard lock(mutex_);
	launchQuantize_ = value;
}

Service::LaunchPoint Service::nextLaunch() const
{
	const uint64_t ns = now();
	std::lock_guard lock(mutex_);
	const Timeline &timeline = engine_.timeline();
	const double beat = timeline.beatAt(ns);
	if (launchQuantize_ == 0.0) {
		return {beat, ns, 0};
	}
	const double interval = launchQuantize_ > 0.0 ? launchQuantize_ : -launchQuantize_ * timeline.quantum();
	const double at = nextBoundary(beat, interval);
	const uint64_t atNs = std::max(ns, timeline.timeOfBeat(at));
	return {at, atNs, (int)((atNs - ns) / 1'000'000ull)};
}

int Service::msUntilLaunch() const
{
	return nextLaunch().ms;
}

int Service::addTickListener(TickListener listener)
{
	std::lock_guard lock(listenersMutex_);
	const int id = nextListener_++;
	listeners_.emplace(id, std::move(listener));
	return id;
}

void Service::removeTickListener(int id)
{
	std::lock_guard lock(listenersMutex_);
	listeners_.erase(id);
}

void Service::onTick(void *data, float)
{
	static_cast<Service *>(data)->tick();
}

void Service::tick()
{
	const Snapshot current = snapshot();
	if (lastTick_) {
		const Snapshot &previous = *lastTick_;
		signal_handler_t *sh = obs_get_signal_handler();
		if (crossed(previous.beat, current.beat, 1.0)) {
			const auto beat = (long long)std::floor(current.beat);
			calldata_t cd = {};
			calldata_set_int(&cd, "beat", beat);
			calldata_set_int(&cd, "beat_in_bar", current.beatInBar());
			calldata_set_int(&cd, "bar", current.bar());
			calldata_set_float(&cd, "bpm", current.bpm);
			signal_handler_signal(sh, "pm_tempo_beat", &cd);
			calldata_free(&cd);
		}
		if (crossed(previous.beat, current.beat, (double)current.quantum)) {
			calldata_t cd = {};
			calldata_set_int(&cd, "bar", current.bar());
			calldata_set_float(&cd, "bpm", current.bpm);
			signal_handler_signal(sh, "pm_tempo_bar", &cd);
			calldata_free(&cd);
		}

		std::lock_guard lock(listenersMutex_);
		for (auto &[id, listener] : listeners_) {
			listener(previous, current);
		}
	}
	lastTick_ = current;
}

} // namespace pm::tempo
