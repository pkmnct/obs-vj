#include "plugin/tempo/link-input.hpp"

#include <QCheckBox>
#include <QVBoxLayout>
#include <QWidget>

#include <cmath>
#include <cstdio>

namespace pm::tempo {

namespace {

constexpr const char *kEnabled = "enabled";
constexpr const char *kStartStopSync = "start_stop_sync";
constexpr const char *kSendTempo = "send_tempo";

// Tempo differences smaller than this are rounding, not a change.
constexpr double kTempoEpsilon = 0.005;

void setDefaults(obs_data_t *settings)
{
	obs_data_set_default_bool(settings, kEnabled, true);
	obs_data_set_default_bool(settings, kStartStopSync, false);
	obs_data_set_default_bool(settings, kSendTempo, true);
}

} // namespace

LinkInput::LinkInput()
	: session_(std::make_unique<LinkSession>(
		  &Service::now,
		  [] {
			  Service *service = Service::instance();
			  return service ? service->quantum() : kDefaultQuantum;
		  },
		  [this](const LinkState &state) { onPoll(state); }))
{
}

LinkInput::~LinkInput()
{
	stop();
}

void LinkInput::start(obs_data_t *settings)
{
	setDefaults(settings);
	sendTempo_ = obs_data_get_bool(settings, kSendTempo);
	enabled_ = obs_data_get_bool(settings, kEnabled);
	if (!enabled_) {
		return;
	}
	lastInternalBpm_.reset();
	internalDrove_ = false;
	rejoins_ = 0;
	hadPeers_ = false;
	session_->start(obs_data_get_bool(settings, kStartStopSync));
	blog(LOG_INFO, "[obs-vj] tempo: joined the Ableton Link session");
}

void LinkInput::stop()
{
	if (session_->running()) {
		session_->stop();
		blog(LOG_INFO, "[obs-vj] tempo: left the Ableton Link session");
	}
	enabled_ = false;
	peers_ = 0;
	bpm_ = 0.0;
}

void LinkInput::update(obs_data_t *settings)
{
	setDefaults(settings);
	// Options change in place; leaving and rejoining is only for on/off.
	if (obs_data_get_bool(settings, kEnabled) && session_->running()) {
		sendTempo_ = obs_data_get_bool(settings, kSendTempo);
		session_->setStartStopSync(obs_data_get_bool(settings, kStartStopSync));
		return;
	}
	stop();
	start(settings);
}

void LinkInput::onPoll(const LinkState &state)
{
	peers_ = state.peers;
	bpm_ = state.bpm;
	if (state.peers > 0) {
		hadPeers_ = true;
	}
	if (state.rejoins != rejoins_) {
		rejoins_ = state.rejoins;
		if (hadPeers_) {
			blog(LOG_INFO, "[obs-vj] tempo: alone in the Ableton Link session for %d s, "
				       "rejoined it",
			     LinkSession::kRejoinAfterSeconds);
		}
		hadPeers_ = false;
	}
	Service *service = Service::instance();
	if (!service) {
		return;
	}
	if (const std::optional<Observation> observation = linkObservation(state)) {
		service->observe(Source::AbletonLink, *observation);
	}

	// Leading: when the internal tempo drives the clock (no peers, or the
	// clock is set to Internal) and it changes here (typed, tapped, set by
	// MIDI or a script), the session takes it. It is never sent while an
	// input drives the clock, so a tempo heard from elsewhere does not echo
	// back to the session.
	const bool internalDrives = service->snapshot(state.ns).source == Source::Internal;
	const double internalBpm = service->internalBpm();
	if (sendTempo_ && internalDrives && internalDrove_ && lastInternalBpm_ &&
	    std::abs(internalBpm - *lastInternalBpm_) > kTempoEpsilon &&
	    std::abs(internalBpm - state.bpm) > kTempoEpsilon) {
		session_->requestTempo(internalBpm);
	}
	lastInternalBpm_ = internalBpm;
	internalDrove_ = internalDrives;
}

std::string LinkInput::statusText() const
{
	if (!enabled_) {
		return "Off";
	}
	const int peers = peers_;
	if (peers == 0) {
		return "No peers";
	}
	char text[64];
	std::snprintf(text, sizeof(text), "%d %s, %.1f BPM", peers, peers == 1 ? "peer" : "peers", bpm_.load());
	return text;
}

QWidget *LinkInput::createSettingsWidget(obs_data_t *settings, QWidget *parent)
{
	setDefaults(settings);
	auto *widget = new QWidget(parent);
	auto *layout = new QVBoxLayout(widget);
	layout->setContentsMargins(0, 0, 0, 0);

	auto *enabled = new QCheckBox("Join the Ableton Link session", widget);
	enabled->setToolTip("Follow the tempo and beat of Link apps on the network (Ableton Live, Traktor, "
			    "Rekordbox, Serato, phone apps) while any are in the session.");
	auto *startStop = new QCheckBox("Start/stop sync", widget);
	startStop->setToolTip("Follow the session's play state. The apps must have start/stop sync on too.");
	auto *sendTempo = new QCheckBox("Send tempo changes to the session", widget);
	sendTempo->setToolTip("When the internal tempo drives the clock, a tempo typed or tapped here is "
			      "sent to the Link session.");
	enabled->setChecked(obs_data_get_bool(settings, kEnabled));
	startStop->setChecked(obs_data_get_bool(settings, kStartStopSync));
	sendTempo->setChecked(obs_data_get_bool(settings, kSendTempo));
	layout->addWidget(enabled);
	layout->addWidget(startStop);
	layout->addWidget(sendTempo);

	auto refresh = [=] {
		startStop->setEnabled(enabled->isChecked());
		sendTempo->setEnabled(enabled->isChecked());
	};
	refresh();
	auto bind = [settings](QCheckBox *box, const char *key) {
		QObject::connect(box, &QCheckBox::toggled, box, [settings, key](bool checked) {
			obs_data_set_bool(settings, key, checked);
			if (Service *service = Service::instance()) {
				service->applyInputSettings(Source::AbletonLink);
			}
		});
	};
	bind(enabled, kEnabled);
	bind(startStop, kStartStopSync);
	bind(sendTempo, kSendTempo);
	QObject::connect(enabled, &QCheckBox::toggled, widget, refresh);
	return widget;
}

} // namespace pm::tempo
