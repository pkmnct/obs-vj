#include "plugin/midi/midi-router.hpp"
#include "plugin/midi/midi-store.hpp"
#include "plugin/mixer/channel-manager.hpp"
#include "plugin/module-paths.hpp"
#include "plugin/tempo/tempo-service.hpp"

#include <obs-module.h>
#include <callback/calldata.h>
#include <callback/proc.h>
#include <util/platform.h>

#include <QDir>
#include <QFileInfo>
#include <QMetaObject>
#include <QTimer>

#include <algorithm>
#include <cmath>

namespace pm {

using namespace midi;

namespace {

constexpr int kMonitorLines = 100;
constexpr auto kActivityWindow = std::chrono::milliseconds(500);

QString configFile()
{
	return moduleConfigPath("midi.json");
}

QString userProfileDir()
{
	return moduleConfigPath("midi-profiles");
}

QString builtInProfileDir()
{
	return moduleDataPath("midi-profiles");
}

std::optional<Profile> readProfile(const QString &path)
{
	obs_data_t *data = obs_data_create_from_json_file(path.toUtf8().constData());
	if (!data) {
		return std::nullopt;
	}
	Profile profile = profileFromData(data);
	obs_data_release(data);
	return profile;
}

std::optional<MasterFilter> masterFilter(ChannelManager *mixer, const std::string &name)
{
	for (const MasterFilter &f : mixer->masterFilters()) {
		if (f.name == name) {
			return f;
		}
	}
	return std::nullopt;
}

} // namespace

MidiRouter::MidiRouter(ChannelManager *mixer, QObject *parent)
	: QObject(parent),
	  mixer_(mixer),
	  saveTimer_(new QTimer(this))
{
	saveTimer_->setSingleShot(true);
	saveTimer_->setInterval(1000);
	connect(saveTimer_, &QTimer::timeout, this, &MidiRouter::save);

	input_ = std::make_unique<MidiInput>(
		[this](const std::string &port, const Message &message) { queueMessage(port, message); },
		[this] {
			// Observer thread: reopen ports on the UI thread.
			if (!shuttingDown_) {
				QMetaObject::invokeMethod(this, &MidiRouter::syncPorts, Qt::QueuedConnection);
			}
		});
}

MidiRouter::~MidiRouter()
{
	shutdown();
}

void MidiRouter::shutdown()
{
	if (shuttingDown_.exchange(true)) {
		return;
	}
	if (saveTimer_->isActive()) {
		saveTimer_->stop();
		save();
	}
	// Stops the MIDI callbacks before anything they touch goes away.
	input_.reset();
}

// --- Config ------------------------------------------------------------------

void MidiRouter::load()
{
	const QString path = configFile();
	if (QFileInfo::exists(path)) {
		obs_data_t *data = obs_data_create_from_json_file_safe(path.toUtf8().constData(), "bak");
		config_ = configFromData(data);
		obs_data_release(data);
		blog(LOG_INFO, "[vj-mixer] MIDI: profile \"%s\", %zu direct binding(s)", config_.profile.name.c_str(),
		     config_.bindings.size());
	} else {
		// First run: a built-in profile for a connected controller.
		const std::vector<std::string> available = input_ ? input_->availablePorts() : std::vector<std::string>{};
		for (const ProfileFile &file : profiles()) {
			MidiConfig candidate;
			candidate.profile = file.profile;
			const bool connected = std::any_of(available.begin(), available.end(),
							   [&](const std::string &port) { return portWanted(candidate, port); });
			if (file.builtIn && connected) {
				config_.profile = file.profile;
				blog(LOG_INFO, "[vj-mixer] MIDI: found a controller for profile \"%s\"",
				     file.profile.name.c_str());
				break;
			}
		}
	}
	syncPorts();
	emit configChanged();
}

void MidiRouter::save()
{
	const QString path = configFile();
	os_mkdirs(QFileInfo(path).absolutePath().toUtf8().constData());
	obs_data_t *data = configToData(config_);
	if (!obs_data_save_json_pretty_safe(data, path.toUtf8().constData(), "tmp", "bak")) {
		blog(LOG_WARNING, "[vj-mixer] MIDI: could not save %s", path.toUtf8().constData());
	}
	obs_data_release(data);
}

void MidiRouter::edited()
{
	saveTimer_->start();
	emit configChanged();
}

void MidiRouter::setConfig(MidiConfig config)
{
	config_ = std::move(config);
	soft_.reset();
	syncPorts();
	edited();
}

void MidiRouter::setProfile(const Profile &profile)
{
	config_.profile = profile;
	config_.stripLinks.clear();
	config_.bank = 0;
	soft_.reset();
	syncPorts();
	edited();
}

std::vector<MidiRouter::ProfileFile> MidiRouter::profiles() const
{
	std::vector<ProfileFile> result;
	auto scan = [&](const QString &dir, bool builtIn) {
		if (dir.isEmpty()) {
			return;
		}
		for (const QFileInfo &file : QDir(dir).entryInfoList({"*.json"}, QDir::Files, QDir::Name)) {
			if (auto profile = readProfile(file.absoluteFilePath())) {
				result.push_back({file.absoluteFilePath(), std::move(*profile), builtIn});
			}
		}
	};
	scan(builtInProfileDir(), true);
	scan(userProfileDir(), false);
	return result;
}

bool MidiRouter::exportProfile(const Profile &profile, const QString &path, QString *error) const
{
	obs_data_t *data = profileToData(profile);
	const bool ok = obs_data_save_json_pretty_safe(data, path.toUtf8().constData(), "tmp", "bak");
	obs_data_release(data);
	if (!ok && error) {
		*error = "Could not write " + path;
	}
	return ok;
}

std::optional<Profile> MidiRouter::importProfile(const QString &path, QString *error) const
{
	auto profile = readProfile(path);
	if (!profile) {
		if (error) {
			*error = path + " is not a profile (JSON) file.";
		}
		return std::nullopt;
	}
	// Keep a copy with the user's profiles so it is listed from now on.
	const QString dir = userProfileDir();
	os_mkdirs(dir.toUtf8().constData());
	exportProfile(*profile, QDir(dir).filePath(QFileInfo(path).fileName()), nullptr);
	return profile;
}

// --- Ports -------------------------------------------------------------------

void MidiRouter::syncPorts()
{
	if (!input_) {
		return;
	}
	input_->sync([this](const std::string &name) { return portWanted(config_, name); });
	for (const PortStatus &s : input_->status()) {
		if (!s.error.empty()) {
			blog(LOG_WARNING, "[vj-mixer] MIDI: could not open \"%s\": %s", s.name.c_str(), s.error.c_str());
		}
	}
	emit portsChanged();
}

std::vector<PortStatus> MidiRouter::ports() const
{
	return input_ ? input_->status() : std::vector<PortStatus>{};
}

QString MidiRouter::backendName() const
{
	return input_ ? QString::fromStdString(input_->backendName()) : QString();
}

bool MidiRouter::recentlyActive(const std::string &port) const
{
	auto it = activity_.find(port);
	return it != activity_.end() && std::chrono::steady_clock::now() - it->second < kActivityWindow;
}

// --- Messages ----------------------------------------------------------------

void MidiRouter::queueMessage(const std::string &port, const Message &message)
{
	// MIDI thread.
	if (shuttingDown_) {
		return;
	}
	{
		std::lock_guard lock(queueMutex_);
		queue_.push_back({port, message, os_gettime_ns()});
	}
	if (!drainQueued_.exchange(true)) {
		QMetaObject::invokeMethod(this, &MidiRouter::drain, Qt::QueuedConnection);
	}
}

void MidiRouter::drain()
{
	std::vector<Queued> batch;
	{
		std::lock_guard lock(queueMutex_);
		batch.swap(queue_);
		drainQueued_ = false;
	}
	if (batch.empty()) {
		return;
	}
	const auto now = std::chrono::steady_clock::now();
	for (const Queued &q : batch) {
		activity_[q.port] = now;
	}

	if (learning_) {
		for (const Queued &q : batch) {
			if (q.message.type != MessageType::NoteOff) {
				learnFrom(q.message);
				break;
			}
		}
		return;
	}

	// A fader sweep queues many positions; for controls that only set
	// absolute values, only the last one in the batch matters. Buttons and
	// encoders keep every message (presses and steps add up).
	std::vector<std::vector<Resolved>> resolved(batch.size());
	std::map<std::pair<std::string, Address>, size_t> last;
	std::vector<bool> coalescable(batch.size(), false);
	for (size_t i = 0; i < batch.size(); ++i) {
		resolved[i] = resolve(config_, batch[i].message);
		coalescable[i] = !resolved[i].empty() &&
				 std::all_of(resolved[i].begin(), resolved[i].end(),
					     [](const Resolved &r) { return r.kind == ControlKind::Absolute; });
		if (coalescable[i]) {
			last[{batch[i].port, addressOf(batch[i].message)}] = i;
		}
	}

	for (size_t i = 0; i < batch.size(); ++i) {
		const Queued &q = batch[i];
		if (coalescable[i] && last[{q.port, addressOf(q.message)}] != i) {
			continue;
		}
		QString what;
		messageNs_ = q.ns;
		for (const Resolved &r : resolved[i]) {
			apply(r, q.message, &what);
		}
		if (what.isEmpty()) {
			what = "(not bound)";
		}
		monitor_.append(QString("%1 · %2 = %3 → %4")
					.arg(QString::fromStdString(q.port), addressLabel(addressOf(q.message)))
					.arg(q.message.value)
					.arg(what));
	}
	while (monitor_.size() > kMonitorLines) {
		monitor_.removeFirst();
	}
	emit monitorChanged();
}

void MidiRouter::learnFrom(const Message &message)
{
	const Target target = *learning_;
	const ParamInfo &info = paramInfo(target.param);
	const Address address = addressOf(message);

	Binding b;
	b.address = address;
	b.target = target;
	if (const Control *control = config_.profile.find(address)) {
		b.kind = control->kind;
		b.relative = control->relative;
	} else if (address.type == AddressType::Note || address.type == AddressType::ProgramChange) {
		b.kind = ControlKind::Button;
	} else if (address.type == AddressType::ControlChange && info.kind != ParamKind::Continuous) {
		b.kind = ControlKind::Button; // a CC button (127 / 0) on a switch or trigger
	}
	bind(config_, b);
	learning_.reset();
	soft_.reset();
	const QString description =
		QString("%1 → %2").arg(addressLabel(address), QString::fromStdString(describe(target)));
	blog(LOG_INFO, "[vj-mixer] MIDI: learned %s", description.toUtf8().constData());
	edited();
	emit learnChanged();
	emit learned(description);
}

std::pair<double, double> MidiRouter::range(const Resolved &r) const
{
	const ParamInfo &info = paramInfo(r.target.param);
	return {r.response.minimum.value_or(info.minimum), r.response.maximum.value_or(info.maximum)};
}

void MidiRouter::apply(const Resolved &r, const Message &message, QString *what)
{
	const ParamInfo &info = paramInfo(r.target.param);
	const QString name = QString::fromStdString(describe(r.target));
	auto note = [&](const QString &text) {
		if (!what->isEmpty()) {
			*what += "; ";
		}
		*what += text;
	};

	if (info.perChannel && (!mixer_->configured() || r.target.channel < 1 || r.target.channel > mixer_->shownCount())) {
		note(name + " (no such channel)");
		return;
	}
	if ((r.target.param == Param::MasterFilterEnabled || r.target.param == Param::MasterFilterValue) &&
	    !masterFilter(mixer_, r.target.name)) {
		note(name + " (filter not found)");
		return;
	}

	if (r.target.param == Param::MilkdropPreset) {
		std::string uuid, path;
		OBSSourceAutoRelease source;
		if (splitMilkdropRef(r.target.name, uuid, path)) {
			source = obs_get_source_by_uuid(uuid.c_str());
		}
		if (!source) {
			note(name + " (MilkDrop source not found)");
			return;
		}
	}
	if (r.target.param == Param::LoadSource && !mixer_->sourceRefAvailable(r.target.name)) {
		note(name + " (source or file not found)");
		return;
	}

	const Action action = actionFor(r, message);
	const auto [lo, hi] = range(r);
	switch (action.type) {
	case ActionType::None:
		return;
	case ActionType::Set: {
		const auto current = currentValue(r.target);
		if (r.kind == ControlKind::Absolute && info.kind == ParamKind::Continuous && r.response.softTakeover &&
		    current && !soft_.accept(targetKey(r.target), action.value, *current, hi - lo)) {
			note(name + " (waiting to pick up)");
			return;
		}
		setValue(r.target, action.value);
		break;
	}
	case ActionType::Step: {
		const double current = currentValue(r.target).value_or(lo);
		setValue(r.target, std::clamp(current + action.value, std::min(lo, hi), std::max(lo, hi)));
		break;
	}
	case ActionType::SetOn:
		setValue(r.target, action.value);
		break;
	case ActionType::Toggle: {
		const double current = currentValue(r.target).value_or(0.0);
		if (info.kind == ParamKind::Switch) {
			setValue(r.target, current >= 0.5 ? 0.0 : 1.0);
		} else {
			setValue(r.target, std::abs(current - hi) < std::abs(current - lo) ? lo : hi);
		}
		break;
	}
	case ActionType::Trigger:
		trigger(r.target);
		break;
	}
	note(name);
}

std::optional<double> MidiRouter::currentValue(const Target &t) const
{
	if (paramInfo(t.param).perChannel) {
		const ChannelControls c = mixer_->controls(t.channel);
		switch (t.param) {
		case Param::Opacity:
			return c.opacity;
		case Param::Hue:
			return c.hue;
		case Param::Mute:
			return c.visible ? 0.0 : 1.0;
		case Param::GridEnabled:
			return c.gridEnabled ? 1.0 : 0.0;
		case Param::GridWidth:
			return c.gridWidth;
		case Param::GridHeight:
			return c.gridHeight;
		case Param::DistortEnabled:
			return c.distortEnabled ? 1.0 : 0.0;
		case Param::DistortAmount:
			return c.distortAmount;
		case Param::KeyEnabled:
			return c.keyEnabled ? 1.0 : 0.0;
		case Param::KeySimilarity:
			return c.keySimilarity;
		case Param::KeySmoothness:
			return c.keySmoothness;
		case Param::KeySpill:
			return c.keySpill;
		case Param::TransitionMs:
			return c.transitionMs;
		default:
			return std::nullopt;
		}
	}
	switch (t.param) {
	case Param::MasterLevel:
		return mixer_->masterLevel();
	case Param::Blackout:
		return mixer_->blackedOut() ? 1.0 : 0.0;
	case Param::MasterFilterEnabled:
		if (auto f = masterFilter(mixer_, t.name)) {
			return f->enabled ? 1.0 : 0.0;
		}
		return std::nullopt;
	case Param::MasterFilterValue:
		if (auto f = masterFilter(mixer_, t.name); f && !f->key.empty() && f->maximum > f->minimum) {
			return (f->value - f->minimum) / (f->maximum - f->minimum);
		}
		return std::nullopt;
	default:
		return std::nullopt;
	}
}

void MidiRouter::setValue(const Target &t, double v)
{
	const int ch = t.channel;
	const bool on = v >= 0.5;
	switch (t.param) {
	case Param::Opacity:
		mixer_->setOpacity(ch, v);
		break;
	case Param::Hue:
		mixer_->setHue(ch, v);
		break;
	case Param::Mute:
		mixer_->setVisible(ch, !on);
		break;
	case Param::GridEnabled:
		mixer_->setGridEnabled(ch, on);
		break;
	case Param::GridWidth:
		mixer_->setGridSize(ch, (int)std::lround(v), mixer_->controls(ch).gridHeight);
		break;
	case Param::GridHeight:
		mixer_->setGridSize(ch, mixer_->controls(ch).gridWidth, (int)std::lround(v));
		break;
	case Param::DistortEnabled:
		mixer_->setDistortEnabled(ch, on);
		break;
	case Param::DistortAmount:
		mixer_->setDistortAmount(ch, v);
		break;
	case Param::KeyEnabled:
		mixer_->setKeyEnabled(ch, on);
		break;
	case Param::KeySimilarity:
		mixer_->setKeySimilarity(ch, (int)std::lround(v));
		break;
	case Param::KeySmoothness:
		mixer_->setKeySmoothness(ch, (int)std::lround(v));
		break;
	case Param::KeySpill:
		mixer_->setKeySpill(ch, (int)std::lround(v));
		break;
	case Param::TransitionMs:
		mixer_->setTransitionMs(ch, (int)std::lround(v));
		break;
	case Param::MasterLevel:
		mixer_->setMasterLevel(v);
		break;
	case Param::Blackout:
		if (on != mixer_->blackedOut()) {
			mixer_->toggleBlackout();
		}
		break;
	case Param::MasterFilterEnabled:
		mixer_->setMasterFilterEnabled(t.name, on);
		break;
	case Param::MasterFilterValue:
		if (auto f = masterFilter(mixer_, t.name); f && !f->key.empty()) {
			mixer_->setMasterFilterValue(t.name, f->minimum + std::clamp(v, 0.0, 1.0) * (f->maximum - f->minimum));
		}
		break;
	default:
		break;
	}
}

void MidiRouter::trigger(const Target &t)
{
	const int ch = t.channel;
	switch (t.param) {
	case Param::NextSource:
		mixer_->stepSource(ch, 1);
		break;
	case Param::PreviousSource:
		mixer_->stepSource(ch, -1);
		break;
	case Param::CycleFit:
		mixer_->cycleFit(ch);
		break;
	case Param::MediaPlayPause:
		mixer_->mediaPlayPause(ch);
		break;
	case Param::MediaRestart:
		mixer_->mediaRestart(ch);
		break;
	case Param::MediaNext:
		mixer_->mediaNext(ch);
		break;
	case Param::MediaPrevious:
		mixer_->mediaPrevious(ch);
		break;
	case Param::SelectLane:
		emit laneSelected(ch);
		break;
	case Param::LoadSource: {
		// Goes through load(): on the Tempo dock's launch quantize, with a
		// Clip source pre-rolled, like a performer's drag.
		const std::string uuid = mixer_->resolveSourceRef(t.name, true);
		if (!uuid.empty()) {
			mixer_->load(ch, uuid);
		}
		break;
	}
	case Param::MilkdropPreset: {
		// The MilkDrop source's load_preset procedure, as the preset
		// browser calls it: plays that preset next (cued if hidden).
		std::string uuid, path;
		if (splitMilkdropRef(t.name, uuid, path)) {
			OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
			if (source) {
				calldata_t cd;
				calldata_init(&cd);
				calldata_set_string(&cd, "path", path.c_str());
				proc_handler_call(obs_source_get_proc_handler(source), "load_preset", &cd);
				calldata_free(&cd);
			}
		}
		break;
	}
	case Param::RecallSnapshot:
		mixer_->recallSnapshot(t.index - 1);
		break;
	case Param::NextSnapshot:
		mixer_->stepSnapshot(1);
		break;
	case Param::PreviousSnapshot:
		mixer_->stepSnapshot(-1);
		break;
	case Param::BankUp:
		setBank(config_.bank + 1);
		break;
	case Param::BankDown:
		setBank(config_.bank - 1);
		break;
	case Param::TempoTap:
		if (auto *tempo = tempo::Service::instance()) {
			tempo->tap(messageNs_ ? messageNs_ : tempo::Service::now());
		}
		break;
	case Param::TempoResync:
		if (auto *tempo = tempo::Service::instance()) {
			tempo->resync();
		}
		break;
	case Param::TempoNudgeBack:
	case Param::TempoNudgeForward:
		if (auto *tempo = tempo::Service::instance()) {
			tempo->nudge(t.param == Param::TempoNudgeBack ? -0.05 : 0.05);
		}
		break;
	default:
		break;
	}
}

// --- Learn, labels, strips -----------------------------------------------------

void MidiRouter::startLearn(const Target &target)
{
	learning_ = target;
	emit learnChanged();
}

void MidiRouter::cancelLearn()
{
	if (learning_) {
		learning_.reset();
		emit learnChanged();
	}
}

void MidiRouter::forget(const Target &target)
{
	if (unbind(config_, target) > 0) {
		edited();
	}
}

QString MidiRouter::addressLabel(const Address &address) const
{
	const QString raw = QString::fromStdString(describe(address));
	if (const Control *control = config_.profile.find(address)) {
		return QString::fromStdString(control->id) + " · " + raw;
	}
	return raw;
}

QString MidiRouter::bindingLabel(const Target &target) const
{
	QStringList labels;
	for (const Address &a : addressesFor(config_, target)) {
		labels << addressLabel(a);
	}
	return labels.join(", ");
}

int MidiRouter::stripForChannel(int channel) const
{
	for (size_t s = 0; s < config_.profile.strips.size(); ++s) {
		if (stripChannel(config_, s) == channel) {
			return (int)s;
		}
	}
	return -1;
}

void MidiRouter::linkStrip(int strip, int channel)
{
	if (strip < 0 || strip >= stripCount()) {
		return;
	}
	if (config_.stripLinks.size() < (size_t)stripCount()) {
		// Fill in the defaults the missing entries stood for.
		for (size_t s = config_.stripLinks.size(); s < (size_t)stripCount(); ++s) {
			config_.stripLinks.push_back((int)s + 1);
		}
	}
	// Links are stored for bank 0; the picker shows the current bank.
	const int base = channel > 0 ? channel - config_.bank * bankSize(config_) : 0;
	config_.stripLinks[(size_t)strip] = channel > 0 ? std::max(1, base) : 0;
	soft_.reset();
	edited();
}

void MidiRouter::setBank(int bank)
{
	const int maximum = std::max(0, (kMaxChannels - 1) / bankSize(config_));
	bank = std::clamp(bank, 0, maximum);
	if (bank == config_.bank) {
		return;
	}
	config_.bank = bank;
	soft_.reset(); // every strip now points at different values
	edited();
}

std::optional<double> MidiRouter::pickup(const Target &target) const
{
	const auto current = currentValue(target);
	if (!current) {
		return std::nullopt;
	}
	const ParamInfo &info = paramInfo(target.param);
	return soft_.pending(targetKey(target), *current, info.maximum - info.minimum);
}

} // namespace pm
