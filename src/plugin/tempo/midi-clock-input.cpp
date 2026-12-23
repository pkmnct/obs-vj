#include "plugin/tempo/midi-clock-input.hpp"

#include "plugin/midi/midi-input.hpp"

#include <QComboBox>
#include <QObject>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace pm::tempo {

namespace {

constexpr const char *kPort = "port";

// The clock counts as heard for this long after its last pulse.
constexpr double kQuietSeconds = 1.0;

int64_t steadyNowNs()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
		       std::chrono::steady_clock::now().time_since_epoch())
		.count();
}

} // namespace

MidiClockInput::MidiClockInput() = default;

MidiClockInput::~MidiClockInput()
{
	stop();
}

void MidiClockInput::start(obs_data_t *settings)
{
	const std::string port = obs_data_get_string(settings, kPort);
	{
		std::lock_guard lock(mutex_);
		port_ = port;
		clock_.reset();
		portState_ = "not connected";
	}
	if (port.empty()) {
		return;
	}
	context_ = std::make_unique<QObject>();
	QObject *context = context_.get();
	input_ = std::make_unique<midi::MidiInput>(
		[](const std::string &, const midi::Message &) {},
		[this, context] {
			// Observer thread: reopen on the UI thread. Dropped if the
			// input stopped meanwhile (the context is gone).
			QMetaObject::invokeMethod(context, [this] { syncPort(); }, Qt::QueuedConnection);
		});
	input_->setRealtimeCallback(
		[this](const std::string &, std::span<const uint8_t> bytes, int64_t steadyNs) {
			onRealtime(bytes, steadyNs);
		});
	syncPort();
}

void MidiClockInput::stop()
{
	// Closing the port stops its callbacks.
	input_.reset();
	context_.reset();
	std::lock_guard lock(mutex_);
	port_.clear();
	clock_.reset();
	portState_.clear();
}

void MidiClockInput::syncPort()
{
	if (!input_) {
		return;
	}
	std::string port;
	{
		std::lock_guard lock(mutex_);
		port = port_;
	}
	input_->sync([&](const std::string &name) { return name == port; });

	std::string state = "not connected";
	for (const midi::PortStatus &s : input_->status()) {
		if (s.name != port) {
			continue;
		}
		if (s.open) {
			state.clear();
		} else if (!s.error.empty()) {
			state = s.error;
			blog(LOG_WARNING, "[obs-vj] tempo: could not open MIDI clock port \"%s\": %s",
			     port.c_str(), s.error.c_str());
		}
	}
	std::lock_guard lock(mutex_);
	if (state.empty() && !portState_.empty()) {
		blog(LOG_INFO, "[obs-vj] tempo: MIDI clock from \"%s\"", port.c_str());
	}
	if (!state.empty()) {
		clock_.reset();
	}
	portState_ = state;
}

void MidiClockInput::onRealtime(std::span<const uint8_t> bytes, int64_t steadyNs)
{
	Service *service = Service::instance();
	if (!service) {
		return;
	}
	// The arrival time, from the steady clock to the service's: how long
	// ago it was, back from now.
	const int64_t age = std::max<int64_t>(0, steadyNowNs() - steadyNs);
	const uint64_t now = Service::now();
	const uint64_t ns = now - std::min<uint64_t>((uint64_t)age, now);
	const int quantum = service->quantum();

	std::optional<Observation> observation;
	{
		std::lock_guard lock(mutex_);
		clock_.setBeatsPerBar(quantum);
		observation = clock_.feed(bytes, ns);
	}
	if (observation) {
		service->observe(Source::MidiClock, *observation);
	}
}

std::string MidiClockInput::statusText() const
{
	std::lock_guard lock(mutex_);
	if (port_.empty()) {
		return "Off";
	}
	if (!portState_.empty()) {
		return port_ + ": " + portState_;
	}
	const uint64_t now = Service::now();
	const bool heard = clock_.receiving() && now >= clock_.lastClockNs() &&
			   (double)(now - clock_.lastClockNs()) / 1e9 < kQuietSeconds;
	const std::optional<double> bpm = clock_.bpm();
	if (!heard || !bpm) {
		return port_ + ": waiting for clock";
	}
	char text[64];
	std::snprintf(text, sizeof(text), ": %.1f BPM%s", *bpm, clock_.playing() ? "" : ", stopped");
	return port_ + text;
}

std::vector<std::string> MidiClockInput::availablePorts() const
{
	if (input_) {
		return input_->availablePorts();
	}
	// Off: list the ports without opening any.
	midi::MidiInput lister([](const std::string &, const midi::Message &) {}, nullptr);
	return lister.availablePorts();
}

QWidget *MidiClockInput::createSettingsWidget(obs_data_t *settings, QWidget *parent)
{
	auto *widget = new QWidget(parent);
	auto *layout = new QVBoxLayout(widget);
	layout->setContentsMargins(0, 0, 0, 0);

	auto *combo = new QComboBox(widget);
	combo->setToolTip("The MIDI input that sends clock (24 pulses per beat): a DJ mixer, CDJ, drum machine "
			  "or DAW.");
	combo->addItem("Off", QString());
	const std::string current = obs_data_get_string(settings, kPort);
	const std::vector<std::string> ports = availablePorts();
	for (const std::string &port : ports) {
		combo->addItem(QString::fromStdString(port), QString::fromStdString(port));
	}
	if (!current.empty() && std::find(ports.begin(), ports.end(), current) == ports.end()) {
		combo->addItem(QString::fromStdString(current + " (not connected)"), QString::fromStdString(current));
	}
	combo->setCurrentIndex(std::max(0, combo->findData(QString::fromStdString(current))));
	layout->addWidget(combo);

	QObject::connect(combo, &QComboBox::currentIndexChanged, combo, [combo, settings](int index) {
		obs_data_set_string(settings, kPort, combo->itemData(index).toString().toUtf8().constData());
		if (Service *service = Service::instance()) {
			service->applyInputSettings(Source::MidiClock);
		}
	});
	return widget;
}

} // namespace pm::tempo
