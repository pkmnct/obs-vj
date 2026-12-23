#pragma once

// The plugin's beat clock: one tempo engine (core/tempo.hpp) behind a lock,
// fed by tempo inputs and read by clips, the Beat Modulate filter, the dock
// and other plugins.
//
// Other plugins and scripts use it through libobs's global handlers:
//
//   proc   void pm_tempo_get(out float bpm, out float beat, out int quantum,
//                            out string source, out bool playing)
//   proc   void pm_tempo_tap()
//   proc   void pm_tempo_resync()
//   proc   void pm_tempo_set_bpm(in float bpm)
//   proc   void pm_tempo_nudge(in float beats)
//   signal void pm_tempo_beat(int beat, int beat_in_bar, int bar, float bpm)
//   signal void pm_tempo_bar(int bar, float bpm)
//
// Signals fire on the OBS graphics thread, once per beat and bar crossed.
// Settings are per machine (plugin_config/obs-vj/tempo.json),
// like the MIDI settings: the DJ gear belongs to the computer.

#include "core/tempo.hpp"

#include <obs.h>

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

class QWidget;

namespace pm::tempo {

// Something that drives the clock: MIDI clock, Ableton Link, Pro DJ Link,
// audio. Created by createTempoInputs (tempo-inputs.cpp); started, updated
// and stopped on the UI thread. Inputs report from any thread through
// Service::observe.
class TempoInput {
public:
	virtual ~TempoInput() = default;

	virtual Source source() const = 0;

	// `settings` is this input's object in tempo.json, never null; borrowed
	// for the call only.
	virtual void start(obs_data_t *settings) = 0;
	virtual void stop() = 0;
	// The settings changed (in the settings dialog). Restarts by default.
	virtual void update(obs_data_t *settings)
	{
		stop();
		start(settings);
	}

	// One line for the dock and the settings dialog, e.g.
	// "Following player 2 (CDJ-3000), master". Any thread.
	virtual std::string statusText() const { return {}; }

	// Optional controls for the settings dialog. They edit `settings` (kept
	// alive by the service) and then call Service::applyInputSettings.
	virtual QWidget *createSettingsWidget(obs_data_t *settings, QWidget *parent)
	{
		(void)settings;
		(void)parent;
		return nullptr;
	}
};

// Defined in tempo-inputs.cpp: every input the plugin offers.
std::vector<std::unique_ptr<TempoInput>> createTempoInputs();

class Service {
public:
	// Null before startup and after shutdown.
	static Service *instance();
	// obs_module_load: loads settings, registers procs, signals, hotkeys and
	// the tick callback, and starts the inputs.
	static void startup();
	// OBS_FRONTEND_EVENT_EXIT: stops the inputs and saves.
	static void shutdown();

	static uint64_t now();

	Snapshot snapshot() const;
	Snapshot snapshot(uint64_t ns) const;

	// Any thread.
	void observe(Source source, const Observation &observation);

	void tap();
	// A tap heard at `ns` (e.g. when a MIDI message arrived).
	void tap(uint64_t ns);
	void setInternalBpm(double bpm);
	void nudge(double beats);
	void resync();
	void setQuantum(int quantum);
	void setMode(std::optional<Source> mode);

	std::optional<Source> mode() const;
	double internalBpm() const;
	int quantum() const;
	SourceStatus status(Source source) const;
	bool live(Source source) const;

	// Launch quantize: snapshot recalls (and other launches) wait for the
	// next boundary. Positive = beats, negative = bars, 0 = immediately.
	double launchQuantize() const;
	void setLaunchQuantize(double value);
	// Milliseconds from now until the next launch boundary; 0 when
	// launches are immediate.
	int msUntilLaunch() const;
	// The next launch boundary: its beat, its time (now() clock) and how
	// far off it is. With launches immediate, the beat now.
	struct LaunchPoint {
		double beat = 0.0;
		uint64_t ns = 0;
		int ms = 0;
	};
	LaunchPoint nextLaunch() const;

	// UI thread.
	const std::vector<std::unique_ptr<TempoInput>> &inputs() const { return inputs_; }
	TempoInput *input(Source source) const;
	// This input's settings object (borrowed; owned by the service).
	obs_data_t *inputSettings(Source source);
	// After a settings widget changed an input's settings: updates the
	// input and saves.
	void applyInputSettings(Source source);
	void saveSettings();

	// Called on the graphics thread every tick with the snapshots before
	// and now, e.g. to fire beat-quantized actions. Returns an id for
	// removeTickListener.
	using TickListener = std::function<void(const Snapshot &previous, const Snapshot &current)>;
	int addTickListener(TickListener listener);
	void removeTickListener(int id);

	~Service();

private:
	Service();
	void loadSettings();
	void registerApi();
	void registerHotkeys();
	void startInputs();
	void stopInputs();
	void tick();

	static void onTick(void *data, float seconds);

	mutable std::mutex mutex_;
	Engine engine_;
	double launchQuantize_ = 0.0;

	obs_data_t *settings_ = nullptr;
	std::vector<std::unique_ptr<TempoInput>> inputs_;

	std::mutex listenersMutex_;
	std::map<int, TickListener> listeners_;
	int nextListener_ = 1;
	std::optional<Snapshot> lastTick_;

	std::vector<obs_hotkey_id> hotkeys_;
};

} // namespace pm::tempo
