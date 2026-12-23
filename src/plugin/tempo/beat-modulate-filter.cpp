#include "plugin/tempo/beat-modulate-filter.hpp"

#include "core/audio-analysis.hpp"
#include "core/tempo.hpp"
#include "plugin/audio/audio-feed.hpp"
#include "plugin/audio/audio-input-panel.hpp"
#include "plugin/module-paths.hpp"
#include "plugin/tempo/tempo-service.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>

#include <QWidget>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace pm::tempo {

namespace {

enum class Target {
	Opacity,
	Brightness,
	Zoom,
	Setting,
};

struct TargetInfo {
	Target target;
	const char *key;
	const char *label;
};

constexpr TargetInfo kTargets[] = {
	{Target::Opacity, "opacity", "Opacity (%)"},
	{Target::Brightness, "brightness", "Brightness (%)"},
	{Target::Zoom, "zoom", "Zoom in (%)"},
	{Target::Setting, "setting", "A setting of this source or a filter"},
};

Target targetFromKey(const char *key)
{
	for (const TargetInfo &info : kTargets) {
		if (key && std::strcmp(key, info.key) == 0) {
			return info.target;
		}
	}
	return Target::Opacity;
}

constexpr const char *kThisSource = "";

struct Filter {
	obs_source_t *self = nullptr;
	gs_effect_t *effect = nullptr;
	gs_eparam_t *opacityParam = nullptr;
	gs_eparam_t *brightnessParam = nullptr;
	gs_eparam_t *zoomParam = nullptr;

	Target target = Target::Opacity;
	std::atomic<bool> audioMode{false}; // the modulator is an audio band, not the beat LFO
	Lfo lfo;

	// Audio modulator: a feed shared with every other consumer of the
	// source, and this filter's own band, envelope and shaping.
	// update() runs on the UI thread, tick() on the graphics thread:
	// audioMutex guards the feed, the modulator and the shaper.
	std::mutex audioMutex;
	std::shared_ptr<pm::audio::Feed> feed;
	std::string feedKey;
	uint64_t cursor = 0;
	pm::audio::AudioModulator audio;
	pm::audio::Shaper shaper;
	double low = 0.0, high = 100.0;
	std::string owner; // filter name; empty = the source itself
	std::string setting;

	// Graphics thread (tick and render).
	double value = 0.0;
	double lastWritten = NAN;
};

constexpr const char *kModBeat = "beat";
constexpr const char *kModAudio = "audio";
constexpr const char *kFollowLevel = "level";
constexpr const char *kFollowPeaks = "peaks";

void updateAudio(Filter *f, obs_data_t *settings)
{
	using namespace pm::audio;
	ModulatorConfig m;
	const Band band = bandFromKey(obs_data_get_string(settings, "audio_band"));
	m.range = bandRange(band, obs_data_get_double(settings, "audio_low_cut"),
			    obs_data_get_double(settings, "audio_high_cut"),
			    {obs_data_get_double(settings, "audio_band_lo"), obs_data_get_double(settings, "audio_band_hi")});
	m.onset = std::strcmp(obs_data_get_string(settings, "audio_follow"), kFollowPeaks) == 0;
	m.envelope.attackMs = obs_data_get_double(settings, "audio_attack");
	m.envelope.releaseMs = obs_data_get_double(settings, "audio_release");
	m.envelope.gainDb = obs_data_get_double(settings, "audio_gain");
	m.envelope.gate = obs_data_get_double(settings, "audio_gate") / 100.0;
	m.onsetSensitivity = obs_data_get_double(settings, "audio_sensitivity") / 100.0;

	// The feed is only held while the filter uses audio. Acquired and
	// released outside the lock: starting or stopping one takes a while.
	const std::string key = obs_data_get_string(settings, "audio_source");
	std::shared_ptr<Feed> acquired, released;
	bool change = false;
	{
		std::lock_guard lock(f->audioMutex);
		change = f->audioMode ? (!f->feed || key != f->feedKey) : (bool)f->feed;
	}
	if (change && f->audioMode) {
		acquired = Feed::acquire(key);
	}
	std::lock_guard lock(f->audioMutex);
	f->audio.configure(m);
	if (change) {
		released = std::move(f->feed);
		f->feed = std::move(acquired);
		f->feedKey = f->audioMode ? key : std::string();
		f->cursor = 0;
		f->audio.reset();
	}
	// `released` is dropped after the lock goes (declared before it).
}

void update(void *data, obs_data_t *settings)
{
	auto *f = static_cast<Filter *>(data);
	f->audioMode = std::strcmp(obs_data_get_string(settings, "mod_source"), kModAudio) == 0;
	updateAudio(f, settings);
	pm::audio::ShapeConfig shape;
	shape.amount = obs_data_get_double(settings, "amount") / 100.0;
	shape.curve = obs_data_get_double(settings, "curve");
	shape.smoothingMs = obs_data_get_double(settings, "smoothing");
	{
		std::lock_guard lock(f->audioMutex);
		f->shaper.configure(shape);
	}
	f->target = targetFromKey(obs_data_get_string(settings, "target"));
	f->lfo.shape = shapeFromKey(obs_data_get_string(settings, "shape")).value_or(Shape::Sine);
	f->lfo.periodBeats = obs_data_get_double(settings, "rate");
	f->lfo.phase = obs_data_get_double(settings, "phase");
	f->lfo.width = obs_data_get_double(settings, "width");
	f->lfo.seed = (uint32_t)obs_data_get_int(settings, "seed");
	f->low = obs_data_get_double(settings, "low");
	f->high = obs_data_get_double(settings, "high");
	f->owner = obs_data_get_string(settings, "setting_owner");
	f->setting = obs_data_get_string(settings, "setting_name");
	f->lastWritten = NAN;
}

void *create(obs_data_t *settings, obs_source_t *source)
{
	auto *f = new Filter;
	f->self = source;
	const QByteArray path = moduleDataPath("effects/beat-modulate.effect").toUtf8();
	if (!path.isEmpty()) {
		obs_enter_graphics();
		char *errors = nullptr;
		f->effect = gs_effect_create_from_file(path.constData(), &errors);
		if (!f->effect) {
			blog(LOG_ERROR, "[obs-vj] beat modulate effect failed: %s", errors ? errors : "?");
		} else {
			f->opacityParam = gs_effect_get_param_by_name(f->effect, "opacity");
			f->brightnessParam = gs_effect_get_param_by_name(f->effect, "brightness");
			f->zoomParam = gs_effect_get_param_by_name(f->effect, "zoom");
		}
		bfree(errors);
		obs_leave_graphics();
	}
	update(f, settings);
	return f;
}

void destroy(void *data)
{
	auto *f = static_cast<Filter *>(data);
	if (f->effect) {
		obs_enter_graphics();
		gs_effect_destroy(f->effect);
		obs_leave_graphics();
	}
	delete f;
}

// The source or filter whose setting is modulated, with a reference; null
// if it is gone or would be this filter.
obs_source_t *settingOwner(Filter *f)
{
	obs_source_t *parent = obs_filter_get_parent(f->self);
	if (!parent) {
		return nullptr;
	}
	if (f->owner.empty()) {
		return obs_source_get_ref(parent);
	}
	obs_source_t *filter = obs_source_get_filter_by_name(parent, f->owner.c_str());
	if (filter == f->self) {
		obs_source_release(filter);
		return nullptr;
	}
	return filter;
}

void writeSetting(Filter *f)
{
	if (f->setting.empty() || !obs_source_enabled(f->self)) {
		return;
	}
	if (!std::isnan(f->lastWritten) && std::abs(f->value - f->lastWritten) < 1e-6) {
		return;
	}
	obs_source_t *owner = settingOwner(f);
	if (!owner) {
		return;
	}
	// Keep the setting's own number type: an int setting given a double
	// reads back as 0 in many sources.
	obs_data_t *current = obs_source_get_settings(owner);
	obs_data_item_t *item = obs_data_item_byname(current, f->setting.c_str());
	const bool isInt = item && obs_data_item_numtype(item) == OBS_DATA_NUM_INT;
	obs_data_item_release(&item);
	obs_data_release(current);

	obs_data_t *change = obs_data_create();
	if (isInt) {
		obs_data_set_int(change, f->setting.c_str(), (long long)std::llround(f->value));
	} else {
		obs_data_set_double(change, f->setting.c_str(), f->value);
	}
	obs_source_update(owner, change);
	obs_data_release(change);
	obs_source_release(owner);
	f->lastWritten = f->value;
}

void tick(void *data, float seconds)
{
	auto *f = static_cast<Filter *>(data);
	double modulation;
	if (f->audioMode) {
		// Every analysis frame since the last tick steps the envelope,
		// so a kick shorter than a video frame still registers.
		std::lock_guard lock(f->audioMutex);
		if (f->feed) {
			const double dt = f->feed->frameSeconds();
			f->feed->read(f->cursor, [&](const pm::audio::SpectrumFrame &frame) { f->audio.process(frame, dt); });
		}
		modulation = f->shaper.process(f->audio.value(), seconds);
	} else {
		Service *service = Service::instance();
		const double beat = service ? service->snapshot().beat : 0.0;
		std::lock_guard lock(f->audioMutex);
		modulation = f->shaper.process(lfoValue(f->lfo, beat), seconds);
	}
	f->value = f->low + (f->high - f->low) * modulation;
	if (f->target == Target::Setting) {
		writeSetting(f);
	}
}

void render(void *data, gs_effect_t *)
{
	auto *f = static_cast<Filter *>(data);
	if (f->target == Target::Setting || !f->effect) {
		obs_source_skip_video_filter(f->self);
		return;
	}
	if (!obs_source_process_filter_begin(f->self, GS_RGBA, OBS_ALLOW_DIRECT_RENDERING)) {
		return;
	}
	const double v = f->value / 100.0;
	float opacity = 1.0f, brightness = 1.0f, zoom = 1.0f;
	switch (f->target) {
	case Target::Opacity:
		opacity = (float)std::clamp(v, 0.0, 1.0);
		break;
	case Target::Brightness:
		brightness = (float)std::max(v, 0.0);
		break;
	case Target::Zoom:
		zoom = (float)std::max(1.0 + v, 0.01);
		break;
	case Target::Setting:
		break;
	}
	gs_effect_set_float(f->opacityParam, opacity);
	gs_effect_set_float(f->brightnessParam, brightness);
	gs_effect_set_float(f->zoomParam, zoom);
	obs_source_process_filter_end(f->self, f->effect, 0, 0);
}

// --- Properties ----------------------------------------------------------------

void fillSettingList(Filter *f, obs_property_t *list, const char *ownerName)
{
	obs_property_list_clear(list);
	obs_property_list_add_string(list, "(choose a setting)", "");
	obs_source_t *parent = obs_filter_get_parent(f->self);
	if (!parent) {
		return;
	}
	obs_source_t *owner = (!ownerName || !*ownerName) ? obs_source_get_ref(parent)
							   : obs_source_get_filter_by_name(parent, ownerName);
	if (!owner || owner == f->self) {
		obs_source_release(owner);
		return;
	}
	obs_properties_t *props = obs_source_properties(owner);
	for (obs_property_t *p = obs_properties_first(props); p; obs_property_next(&p)) {
		const obs_property_type type = obs_property_get_type(p);
		if (type != OBS_PROPERTY_FLOAT && type != OBS_PROPERTY_INT) {
			continue;
		}
		const char *name = obs_property_name(p);
		const char *description = obs_property_description(p);
		std::string label = description && *description ? description : name;
		label += " (";
		label += name;
		label += ")";
		obs_property_list_add_string(list, label.c_str(), name);
	}
	obs_properties_destroy(props);
	obs_source_release(owner);
}

bool targetModified(obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	const bool setting = targetFromKey(obs_data_get_string(settings, "target")) == Target::Setting;
	obs_property_set_visible(obs_properties_get(props, "setting_owner"), setting);
	obs_property_set_visible(obs_properties_get(props, "setting_name"), setting);
	return true;
}

// Shows the settings of the chosen modulator, and of the chosen shape or band.
bool shapeModified(obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	const bool audio = std::strcmp(obs_data_get_string(settings, "mod_source"), kModAudio) == 0;
	const Shape shape = shapeFromKey(obs_data_get_string(settings, "shape")).value_or(Shape::Sine);
	auto show = [&](const char *name, bool visible) {
		if (obs_property_t *p = obs_properties_get(props, name)) {
			obs_property_set_visible(p, visible);
		}
	};
	for (const char *name : {"shape", "rate", "phase"}) {
		show(name, !audio);
	}
	show("width", !audio && (shape == Shape::Square || shape == Shape::Pulse));
	show("seed", !audio && (shape == Shape::Random || shape == Shape::SmoothRandom));

	const pm::audio::Band band = pm::audio::bandFromKey(obs_data_get_string(settings, "audio_band"));
	const bool peaks = std::strcmp(obs_data_get_string(settings, "audio_follow"), kFollowPeaks) == 0;
	for (const char *name : {"audio_source", "audio_band", "audio_follow", "audio_attack", "audio_release",
				 "audio_gain", "audio_gate", "audio_status", "audio_input_setup"}) {
		show(name, audio);
	}
	show("audio_low_cut", audio && (band == pm::audio::Band::Lows || band == pm::audio::Band::Mids));
	show("audio_high_cut", audio && (band == pm::audio::Band::Mids || band == pm::audio::Band::Highs));
	show("audio_band_lo", audio && band == pm::audio::Band::Custom);
	show("audio_band_hi", audio && band == pm::audio::Band::Custom);
	show("audio_sensitivity", audio && peaks);
	show("audio_attack", audio && !peaks);
	return true;
}

bool ownerModified(void *data, obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	fillSettingList(static_cast<Filter *>(data), obs_properties_get(props, "setting_name"),
			obs_data_get_string(settings, "setting_owner"));
	return true;
}


// The chosen input's meter, gain, channels and visual offset, in a dialog.
bool openInputSetup(obs_properties_t *, obs_property_t *, void *data)
{
	auto *f = static_cast<Filter *>(data);
	obs_data_t *settings = obs_source_get_settings(f->self);
	const std::string key = obs_data_get_string(settings, "audio_source");
	obs_data_release(settings);
	if (key == "\x01") {
		return false;
	}
	pm::audio::openInputDialog(static_cast<QWidget *>(obs_frontend_get_main_window()), key);
	return false;
}

obs_properties_t *properties(void *data)
{
	auto *f = static_cast<Filter *>(data);
	obs_properties_t *props = obs_properties_create();

	obs_property_t *modSource = obs_properties_add_list(props, "mod_source", "Driven by", OBS_COMBO_TYPE_LIST,
							     OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(modSource, "The beat (LFO on the tempo clock)", kModBeat);
	obs_property_list_add_string(modSource, "Audio (a band of the music)", kModAudio);
	obs_property_set_modified_callback(modSource, shapeModified);

	obs_property_t *target = obs_properties_add_list(props, "target", "Modulate", OBS_COMBO_TYPE_LIST,
							  OBS_COMBO_FORMAT_STRING);
	for (const TargetInfo &info : kTargets) {
		obs_property_list_add_string(target, info.label, info.key);
	}
	obs_property_set_modified_callback(target, targetModified);

	obs_property_t *owner = obs_properties_add_list(props, "setting_owner", "Of", OBS_COMBO_TYPE_LIST,
							 OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(owner, "This source", kThisSource);
	if (obs_source_t *parent = obs_filter_get_parent(f->self)) {
		std::pair<Filter *, obs_property_t *> ctx{f, owner};
		obs_source_enum_filters(
			parent,
			[](obs_source_t *, obs_source_t *child, void *param) {
				auto *c = static_cast<std::pair<Filter *, obs_property_t *> *>(param);
				if (child != c->first->self) {
					const char *filterName = obs_source_get_name(child);
					obs_property_list_add_string(c->second, filterName, filterName);
				}
			},
			&ctx);
	}
	obs_property_set_modified_callback2(owner, ownerModified, f);

	obs_property_t *settingList = obs_properties_add_list(props, "setting_name", "Setting", OBS_COMBO_TYPE_LIST,
							       OBS_COMBO_FORMAT_STRING);
	fillSettingList(f, settingList, f->owner.c_str());

	obs_property_t *shape = obs_properties_add_list(props, "shape", "Shape", OBS_COMBO_TYPE_LIST,
							 OBS_COMBO_FORMAT_STRING);
	for (int i = 0; i < kShapeCount; ++i) {
		obs_property_list_add_string(shape, shapeLabel((Shape)i), shapeKey((Shape)i));
	}
	obs_property_set_modified_callback(shape, shapeModified);

	obs_property_t *rate = obs_properties_add_list(props, "rate", "Every", OBS_COMBO_TYPE_LIST,
							OBS_COMBO_FORMAT_FLOAT);
	for (const Division &d : kDivisions) {
		obs_property_list_add_float(rate, d.label, d.beats);
	}

	obs_properties_add_float_slider(props, "phase", "Phase (part of the period)", 0.0, 1.0, 0.01);
	obs_properties_add_float_slider(props, "width", "Width (part of the period)", 0.01, 1.0, 0.01);
	obs_properties_add_int(props, "seed", "Random seed", 0, 9999, 1);

	obs_property_t *audioSource = obs_properties_add_list(props, "audio_source", "Audio source", OBS_COMBO_TYPE_LIST,
							       OBS_COMBO_FORMAT_STRING);
	// Master mix, every source with audio, and input devices: choosing a
	// device makes a capture of it that drives visuals only.
	{
		obs_data_t *current = obs_source_get_settings(f->self);
		const std::string chosen = obs_data_get_string(current, "audio_source");
		obs_data_release(current);
		bool found = false;
		for (const pm::audio::Feed::Choice &choice : pm::audio::Feed::allChoices()) {
			const size_t i = obs_property_list_add_string(audioSource, choice.label.c_str(),
								      choice.header ? "\x01" : choice.key.c_str());
			if (choice.header) {
				obs_property_list_item_disable(audioSource, i, true);
			}
			found = found || (!choice.header && choice.key == chosen);
		}
		if (!found) {
			const bool lineIn = pm::audio::parseFeedKey(chosen).kind == pm::audio::KeyKind::LineIn;
			obs_property_list_add_string(audioSource,
						     lineIn ? "(audio device not connected)" : "(missing source)",
						     chosen.c_str());
		}
	}
	obs_properties_add_button2(props, "audio_input_setup", "Input level, gain, channels and offset...",
				   openInputSetup, f);
	{
		std::shared_ptr<pm::audio::Feed> feed;
		{
			std::lock_guard lock(f->audioMutex);
			feed = f->feed;
		}
		const std::string status = feed ? feed->statusText() : "Listening starts once Audio is applied";
		obs_properties_add_text(props, "audio_status", status.c_str(), OBS_TEXT_INFO);
	}
	obs_property_t *band = obs_properties_add_list(props, "audio_band", "Band", OBS_COMBO_TYPE_LIST,
							OBS_COMBO_FORMAT_STRING);
	for (pm::audio::Band b : {pm::audio::Band::Lows, pm::audio::Band::Mids, pm::audio::Band::Highs,
				  pm::audio::Band::Overall, pm::audio::Band::Custom}) {
		obs_property_list_add_string(band, pm::audio::bandLabel(b), pm::audio::bandKey(b));
	}
	obs_property_set_modified_callback(band, shapeModified);
	obs_property_t *follow = obs_properties_add_list(props, "audio_follow", "Follow", OBS_COMBO_TYPE_LIST,
							  OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(follow, "The level (envelope)", kFollowLevel);
	obs_property_list_add_string(follow, "Peaks (a hit fires, then fades)", kFollowPeaks);
	obs_property_set_modified_callback(follow, shapeModified);
	obs_properties_add_float(props, "audio_low_cut", "Lows end at (Hz)", 40.0, 2000.0, 10.0);
	obs_properties_add_float(props, "audio_high_cut", "Highs start at (Hz)", 500.0, 16000.0, 100.0);
	obs_properties_add_float(props, "audio_band_lo", "From (Hz)", 20.0, 20000.0, 10.0);
	obs_properties_add_float(props, "audio_band_hi", "To (Hz)", 20.0, 20000.0, 100.0);
	obs_properties_add_float_slider(props, "audio_attack", "Attack (ms)", 0.0, 500.0, 1.0);
	obs_properties_add_float_slider(props, "audio_release", "Release / fade (ms)", 0.0, 2000.0, 5.0);
	obs_properties_add_float_slider(props, "audio_gain", "Gain (dB, this filter only)", -30.0, 40.0, 0.5);
	obs_properties_add_float_slider(props, "audio_gate", "Gate / threshold (%)", 0.0, 95.0, 1.0);
	obs_properties_add_float_slider(props, "audio_sensitivity", "Peak sensitivity (%)", 0.0, 100.0, 1.0);

	obs_properties_add_float(props, "low", "Low (at no modulation)", -100000.0, 100000.0, 0.1);
	obs_properties_add_float(props, "high", "High (at full modulation)", -100000.0, 100000.0, 0.1);
	obs_properties_add_float_slider(props, "amount", "Amount (%)", 0.0, 200.0, 1.0);
	obs_properties_add_float_slider(props, "curve", "Curve (- eases out, + eases in)", -1.0, 1.0, 0.05);
	obs_properties_add_float_slider(props, "smoothing", "Smoothing (ms)", 0.0, 2000.0, 5.0);

	obs_data_t *current = obs_source_get_settings(f->self);
	shapeModified(props, nullptr, current);
	obs_data_release(current);
	return props;
}

void defaults(obs_data_t *settings)
{
	// New settings default to the old behaviour: the beat LFO, unshaped.
	obs_data_set_default_string(settings, "mod_source", kModBeat);
	obs_data_set_default_string(settings, "audio_source", "");
	obs_data_set_default_string(settings, "audio_band", pm::audio::bandKey(pm::audio::Band::Lows));
	obs_data_set_default_string(settings, "audio_follow", kFollowLevel);
	obs_data_set_default_double(settings, "audio_low_cut", 200.0);
	obs_data_set_default_double(settings, "audio_high_cut", 2000.0);
	obs_data_set_default_double(settings, "audio_band_lo", 20.0);
	obs_data_set_default_double(settings, "audio_band_hi", 20000.0);
	obs_data_set_default_double(settings, "audio_attack", 5.0);
	obs_data_set_default_double(settings, "audio_release", 150.0);
	obs_data_set_default_double(settings, "audio_gain", 0.0);
	obs_data_set_default_double(settings, "audio_gate", 0.0);
	obs_data_set_default_double(settings, "audio_sensitivity", 50.0);
	obs_data_set_default_double(settings, "amount", 100.0);
	obs_data_set_default_double(settings, "curve", 0.0);
	obs_data_set_default_double(settings, "smoothing", 0.0);
	obs_data_set_default_string(settings, "target", "opacity");
	obs_data_set_default_string(settings, "shape", shapeKey(Shape::Pulse));
	obs_data_set_default_double(settings, "rate", 1.0);
	obs_data_set_default_double(settings, "phase", 0.0);
	obs_data_set_default_double(settings, "width", 0.5);
	obs_data_set_default_int(settings, "seed", 0);
	obs_data_set_default_double(settings, "low", 0.0);
	obs_data_set_default_double(settings, "high", 100.0);
	obs_data_set_default_string(settings, "setting_owner", kThisSource);
	obs_data_set_default_string(settings, "setting_name", "");
}

const char *name(void *)
{
	return "Beat / Audio Modulate";
}

} // namespace

void registerBeatModulateFilter()
{
	obs_source_info info = {};
	info.id = "pm_beat_modulate";
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_VIDEO;
	info.get_name = name;
	info.create = create;
	info.destroy = destroy;
	info.update = update;
	info.get_defaults = defaults;
	info.get_properties = properties;
	info.video_tick = tick;
	info.video_render = render;
	obs_register_source(&info);
}

} // namespace pm::tempo
