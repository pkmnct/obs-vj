#include "plugin/tempo/audio-input.hpp"

#include "plugin/audio/audio-feed.hpp"
#include "plugin/audio/audio-input-panel.hpp"

#include <obs-module.h>

#include <QComboBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QSlider>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace pm::tempo {

namespace {

constexpr int kDefaultSensitivity = 50;
constexpr uint64_t kSecondNs = 1'000'000'000ull;
// Audio not analyzed for this long is "no audio".
constexpr uint64_t kSilentNs = 2 * kSecondNs;

const char *kSourceKey = "source_uuid";
const char *kSensitivityKey = "sensitivity";

} // namespace

AudioInput::AudioInput() = default;

AudioInput::~AudioInput()
{
	stop();
}

// --- Lifecycle -----------------------------------------------------------------

void AudioInput::start(obs_data_t *settings)
{
	obs_data_set_default_int(settings, kSensitivityKey, kDefaultSensitivity);
	sensitivity_ = std::clamp((int)obs_data_get_int(settings, kSensitivityKey), 0, 100);
	key_ = obs_data_get_string(settings, kSourceKey);
	if (key_.empty()) {
		return;
	}
	feed_ = pm::audio::Feed::acquire(key_);
	{
		std::lock_guard lock(statusMutex_);
		statusFeed_ = feed_;
	}
	// No block is running yet: the detector is ours until the listener
	// is added.
	detector_.reset((double)feed_->sampleRate());
	listener_ = feed_->addBlockListener(
		[this](const float *mono, size_t count, uint32_t rate, uint64_t ns) { onBlock(mono, count, rate, ns); });
	blog(LOG_INFO, "[obs-vj] tempo: listening for beats in '%s'", feed_->displayName().c_str());
}

void AudioInput::stop()
{
	if (feed_) {
		feed_->removeBlockListener(listener_);
		listener_ = 0;
	}
	std::shared_ptr<pm::audio::Feed> released;
	{
		std::lock_guard lock(statusMutex_);
		status_ = {};
		released = std::move(statusFeed_);
	}
	feed_.reset();
	key_.clear();
	// `released` (maybe the last reference: stopping a feed takes a
	// moment) goes outside the lock.
}

void AudioInput::update(obs_data_t *settings)
{
	const std::string key = obs_data_get_string(settings, kSourceKey);
	if (key == key_) {
		sensitivity_ = std::clamp((int)obs_data_get_int(settings, kSensitivityKey), 0, 100);
		return;
	}
	stop();
	start(settings);
}

// --- Audio -------------------------------------------------------------------

double AudioInput::threshold() const
{
	// Sensitivity 0 wants confidence 0.6, 100 takes 0.2. Noise stays under
	// about 0.1; clear beats score near 1.
	return 0.6 - 0.4 * (double)sensitivity_.load() / 100.0;
}

void AudioInput::onBlock(const float *mono, size_t count, uint32_t rate, uint64_t ns)
{
	if ((double)rate != detector_.sampleRate()) {
		detector_.reset((double)rate);
	}
	beats_.clear();
	detector_.process(mono, count, ns, beats_);

	// Only beats the detector is sure of drive the clock, so a quiet
	// room or a breakdown doesn't; the clock carries on meanwhile.
	const double minConfidence = threshold();
	Service *service = Service::instance();
	for (const BeatEvent &beat : beats_) {
		if (service && beat.confidence >= minConfidence) {
			Observation o;
			o.ns = beat.ns;
			o.bpm = beat.bpm;
			o.beat = true;
			service->observe(Source::Audio, o);
		}
	}

	std::lock_guard lock(statusMutex_);
	status_.bpm = detector_.bpm();
	status_.confidence = detector_.confidence();
	status_.levels = detector_.levels();
	status_.lastAudioNs = Service::now();
}

BandLevels AudioInput::levels() const
{
	std::lock_guard lock(statusMutex_);
	if (!status_.lastAudioNs || Service::now() - status_.lastAudioNs > kSilentNs) {
		return {};
	}
	return status_.levels;
}

// --- UI ------------------------------------------------------------------------

std::string AudioInput::statusText() const
{
	Status status;
	std::shared_ptr<pm::audio::Feed> feed;
	{
		std::lock_guard lock(statusMutex_);
		status = status_;
		feed = statusFeed_;
	}
	if (!feed) {
		return "Off: no audio source chosen";
	}
	const std::string name = feed->displayName();
	if (name.empty()) {
		return "Waiting for its audio source (not found)";
	}
	if (!status.lastAudioNs || Service::now() - status.lastAudioNs > kSilentNs) {
		return name + ": no audio";
	}
	if (status.bpm <= 0.0) {
		return name + ": listening for a beat";
	}
	char text[96];
	const int percent = (int)std::lround(status.confidence * 100.0);
	if (status.confidence >= threshold()) {
		std::snprintf(text, sizeof text, ": %.1f BPM, confidence %d%%", status.bpm, percent);
	} else {
		std::snprintf(text, sizeof text, ": no steady beat (%.1f BPM?, confidence %d%%)", status.bpm, percent);
	}
	return name + text;
}

QWidget *AudioInput::createSettingsWidget(obs_data_t *settings, QWidget *parent)
{
	obs_data_set_default_int(settings, kSensitivityKey, kDefaultSensitivity);

	auto *widget = new QWidget(parent);
	auto *form = new QFormLayout(widget);
	form->setContentsMargins(0, 0, 0, 0);

	// Every source with audio, the master mix, and input devices (a DJ
	// mixer's booth out on an audio interface) straight from the list.
	auto *sourceCombo = new QComboBox;
	const std::string current = obs_data_get_string(settings, kSourceKey);
	pm::audio::fillSourceCombo(sourceCombo, current, true);
	form->addRow("Audio source", sourceCombo);

	// The input's own level, gain, channels and offset: shared with
	// everything else that listens to it.
	auto *panel = new pm::audio::InputPanel;
	if (!current.empty()) {
		panel->setKey(current);
	}
	panel->setVisible(!current.empty());
	form->addRow(panel);

	QObject::connect(sourceCombo, &QComboBox::activated, widget, [sourceCombo, settings, panel](int i) {
		const std::string key = sourceCombo->itemData(i).toString().toStdString();
		obs_data_set_string(settings, kSourceKey, key.c_str());
		if (key.empty()) {
			panel->clear();
		} else {
			panel->setKey(key);
		}
		panel->setVisible(!key.empty());
		if (Service *service = Service::instance()) {
			service->applyInputSettings(Source::Audio);
		}
	});

	auto *slider = new QSlider(Qt::Horizontal);
	slider->setRange(0, 100);
	slider->setTracking(false); // applies (and saves) on release
	slider->setValue((int)obs_data_get_int(settings, kSensitivityKey));
	auto *value = new QLabel(QString("%1%").arg(slider->value()));
	value->setMinimumWidth(value->fontMetrics().horizontalAdvance("100%"));
	QObject::connect(slider, &QSlider::sliderMoved, value,
			 [value](int v) { value->setText(QString("%1%").arg(v)); });
	QObject::connect(slider, &QSlider::valueChanged, widget, [value, settings](int v) {
		value->setText(QString("%1%").arg(v));
		obs_data_set_int(settings, kSensitivityKey, v);
		if (Service *service = Service::instance()) {
			service->applyInputSettings(Source::Audio);
		}
	});
	auto *row = new QHBoxLayout;
	row->addWidget(slider, 1);
	row->addWidget(value);
	form->addRow("Sensitivity", row);

	auto *hint = new QLabel("The beat drives the clock only while the detector is sure of it. Higher "
				"sensitivity follows quieter or busier music, but noise may fool it. A line in "
				"drives visuals only: it is not added to the stream or recording.");
	hint->setWordWrap(true);
	form->addRow(hint);
	return widget;
}

} // namespace pm::tempo
