#include "plugin/tempo/prodj-input.hpp"

#include <obs-module.h>

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QLabel>
#include <QWidget>

#include <algorithm>
#include <cstdio>

namespace pm::tempo {

namespace {

constexpr const char *kEnabled = "enabled";
constexpr const char *kInterface = "interface";
constexpr const char *kPlayer = "player";
constexpr const char *kVirtualPlayer = "virtual_player";

void setDefaults(obs_data_t *settings)
{
	obs_data_set_default_bool(settings, kEnabled, false);
	obs_data_set_default_string(settings, kInterface, "");
	obs_data_set_default_int(settings, kPlayer, 0);
	obs_data_set_default_bool(settings, kVirtualPlayer, false);
}

void report(const prodj::Event &event, uint64_t ns)
{
	Service *service = Service::instance();
	if (!service) {
		return;
	}
	Observation o;
	o.ns = ns;
	o.bpm = event.bpm;
	o.beat = event.beat;
	o.beatInBar = event.beatInBar;
	o.playing = event.playing;
	service->observe(Source::ProDjLink, o);
}

} // namespace

ProDjInput::ProDjInput() : listener_(&Service::now, &report) {}

ProDjInput::~ProDjInput()
{
	stop();
}

void ProDjInput::start(obs_data_t *settings)
{
	setDefaults(settings);
	enabled_ = obs_data_get_bool(settings, kEnabled);
	if (!enabled_) {
		return;
	}

	prodj::ListenerConfig config;
	config.interfaceIp = prodj::parseIp(obs_data_get_string(settings, kInterface)).value_or(0);
	const int player = (int)obs_data_get_int(settings, kPlayer);
	if (prodj::isPlayer(player)) {
		config.player = player;
	}
	config.virtualPlayer = obs_data_get_bool(settings, kVirtualPlayer);
	virtualPlayer_ = config.virtualPlayer;

	if (listener_.start(config)) {
		blog(LOG_INFO, "[obs-vj] Pro DJ Link: listening on %s%s",
		     config.interfaceIp ? prodj::formatIp(config.interfaceIp).c_str() : "any interface",
		     config.virtualPlayer ? ", as virtual player 7" : "");
	} else {
		blog(LOG_WARNING, "[obs-vj] Pro DJ Link: %s", listener_.state().error.c_str());
	}
}

void ProDjInput::stop()
{
	listener_.stop();
}

std::string ProDjInput::statusText() const
{
	if (!enabled_) {
		return "Off";
	}
	const prodj::ListenerState s = listener_.state();
	if (!s.running) {
		return "Not listening: " + s.error;
	}

	std::string text;
	if (s.followed == 0) {
		text = s.devices ? "Listening, no player playing" : "Listening, no devices seen";
	} else if (s.model.empty()) {
		text = "Waiting for player " + std::to_string(s.followed);
	} else {
		text = "Following player " + std::to_string(s.followed) + " (" + s.model + ")";
		if (s.reason != prodj::Reason::Fixed) {
			text += std::string(", ") + prodj::reasonLabel(s.reason);
		}
		if (!s.playing) {
			text += ", stopped";
		}
		if (s.bpm) {
			char bpm[32];
			std::snprintf(bpm, sizeof bpm, ", %.1f BPM", *s.bpm);
			text += bpm;
		}
	}
	if (s.devices) {
		text += " (" + std::to_string(s.devices) + (s.devices == 1 ? " device)" : " devices)");
	}
	if (virtualPlayer_) {
		if (!s.announcing) {
			text += "; virtual player waiting for a device to announce to";
		} else if (!s.status) {
			text += "; virtual player gets no status (is rekordbox using port 50002 here?)";
		}
	}
	if (!s.error.empty()) {
		text += "; " + s.error;
	}
	return text;
}

QWidget *ProDjInput::createSettingsWidget(obs_data_t *settings, QWidget *parent)
{
	setDefaults(settings);
	auto *widget = new QWidget(parent);
	auto *form = new QFormLayout(widget);
	form->setContentsMargins(0, 0, 0, 0);

	auto apply = [] {
		if (Service *service = Service::instance()) {
			service->applyInputSettings(Source::ProDjLink);
		}
	};

	auto *enabled = new QCheckBox(QStringLiteral("Listen for Pioneer CDJ/XDJ players"));
	enabled->setChecked(obs_data_get_bool(settings, kEnabled));
	form->addRow(enabled);

	auto *network = new QComboBox;
	network->addItem(QStringLiteral("Any"), QString());
	const std::string current = obs_data_get_string(settings, kInterface);
	bool found = current.empty();
	for (const prodj::Interface &i : prodj::listInterfaces()) {
		const std::string ip = prodj::formatIp(i.ip);
		network->addItem(QString::fromStdString(i.name + " (" + ip + ")"), QString::fromStdString(ip));
		found = found || ip == current;
	}
	if (!found) {
		// Saved, but not up now.
		network->addItem(QString::fromStdString(current + " (not connected)"), QString::fromStdString(current));
	}
	network->setCurrentIndex(std::max(0, network->findData(QString::fromStdString(current))));
	form->addRow(QStringLiteral("Network"), network);

	auto *player = new QComboBox;
	player->addItem(QStringLiteral("Auto: master, on air, then playing"), 0);
	for (int i = 1; i <= prodj::kMaxPlayer; ++i) {
		player->addItem(QStringLiteral("Player %1").arg(i), i);
	}
	player->setCurrentIndex(std::max(0, player->findData((int)obs_data_get_int(settings, kPlayer))));
	form->addRow(QStringLiteral("Follow"), player);

	auto *virtualPlayer = new QCheckBox(QStringLiteral("Join as virtual player 7 (to follow the master)"));
	virtualPlayer->setChecked(obs_data_get_bool(settings, kVirtualPlayer));
	virtualPlayer->setToolTip(QStringLiteral(
		"Players send which deck is master and on air only to devices on the network. Without this, the "
		"on-air deck (with a DJM) or a playing deck is followed. rekordbox on this computer also uses port "
		"50002, so only one of them may receive status."));
	form->addRow(virtualPlayer);

	auto *note = new QLabel(QStringLiteral(
		"Listening only hears broadcasts, so it runs alongside rekordbox. Decks send beats while they "
		"play tracks analysed by rekordbox."));
	note->setWordWrap(true);
	form->addRow(note);

	QObject::connect(enabled, &QCheckBox::toggled, widget, [settings, apply](bool on) {
		obs_data_set_bool(settings, kEnabled, on);
		apply();
	});
	QObject::connect(network, &QComboBox::activated, widget, [settings, network, apply](int index) {
		obs_data_set_string(settings, kInterface, network->itemData(index).toString().toUtf8().constData());
		apply();
	});
	QObject::connect(player, &QComboBox::activated, widget, [settings, player, apply](int index) {
		obs_data_set_int(settings, kPlayer, player->itemData(index).toInt());
		apply();
	});
	QObject::connect(virtualPlayer, &QCheckBox::toggled, widget, [settings, apply](bool on) {
		obs_data_set_bool(settings, kVirtualPlayer, on);
		apply();
	});
	return widget;
}

} // namespace pm::tempo
