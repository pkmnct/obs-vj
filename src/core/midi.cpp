#include "core/midi.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>

namespace pm::midi {

// --- Messages ----------------------------------------------------------------

std::optional<Message> parse(std::span<const uint8_t> bytes)
{
	if (bytes.empty() || bytes[0] < 0x80 || bytes[0] >= 0xF0) {
		return std::nullopt;
	}
	const uint8_t status = bytes[0] & 0xF0;
	Message m;
	m.channel = (bytes[0] & 0x0F) + 1;
	auto data = [&](size_t i) { return i < bytes.size() ? (int)(bytes[i] & 0x7F) : -1; };

	switch (status) {
	case 0x80:
	case 0x90:
		if (data(2) < 0) {
			return std::nullopt;
		}
		m.number = data(1);
		m.value = data(2);
		m.type = status == 0x90 && m.value > 0 ? MessageType::NoteOn : MessageType::NoteOff;
		return m;
	case 0xB0:
		if (data(2) < 0) {
			return std::nullopt;
		}
		m.type = MessageType::ControlChange;
		m.number = data(1);
		m.value = data(2);
		return m;
	case 0xC0:
		if (data(1) < 0) {
			return std::nullopt;
		}
		m.type = MessageType::ProgramChange;
		m.number = data(1);
		m.value = 127;
		return m;
	case 0xE0:
		if (data(2) < 0) {
			return std::nullopt;
		}
		m.type = MessageType::PitchBend;
		m.value = data(1) | (data(2) << 7);
		return m;
	default:
		return std::nullopt; // aftertouch is not used
	}
}

Address addressOf(const Message &message)
{
	Address a;
	a.channel = message.channel;
	a.number = message.number;
	switch (message.type) {
	case MessageType::ControlChange:
		a.type = AddressType::ControlChange;
		break;
	case MessageType::NoteOn:
	case MessageType::NoteOff:
		a.type = AddressType::Note;
		break;
	case MessageType::PitchBend:
		a.type = AddressType::PitchBend;
		a.number = 0;
		break;
	case MessageType::ProgramChange:
		a.type = AddressType::ProgramChange;
		break;
	}
	return a;
}

std::string describe(const Address &a)
{
	const std::string ch = " ch" + std::to_string(a.channel);
	switch (a.type) {
	case AddressType::ControlChange:
		return "CC " + std::to_string(a.number) + ch;
	case AddressType::Note:
		return "Note " + std::to_string(a.number) + ch;
	case AddressType::PitchBend:
		return "Pitch" + ch;
	case AddressType::ProgramChange:
		return "Program " + std::to_string(a.number) + ch;
	}
	return "?";
}

// --- Targets -----------------------------------------------------------------

namespace {

struct ParamEntry {
	Param param;
	ParamInfo info;
};

const std::array<ParamEntry, 36> kParams = {{
	{Param::Opacity, {"opacity", "opacity", ParamKind::Continuous, 0, 1, false, true}},
	{Param::Hue, {"hue", "hue", ParamKind::Continuous, -180, 180, false, true}},
	{Param::Mute, {"mute", "mute", ParamKind::Switch, 0, 1, false, true}},
	{Param::GridEnabled, {"grid", "grid on/off", ParamKind::Switch, 0, 1, false, true}},
	{Param::GridWidth, {"grid_width", "grid width", ParamKind::Continuous, 1, 32, true, true}},
	{Param::GridHeight, {"grid_height", "grid height", ParamKind::Continuous, 1, 32, true, true}},
	{Param::DistortEnabled, {"distort", "distort on/off", ParamKind::Switch, 0, 1, false, true}},
	{Param::DistortAmount, {"distort_amount", "distort amount", ParamKind::Continuous, 0, 100, false, true}},
	{Param::KeyEnabled, {"key", "chroma key on/off", ParamKind::Switch, 0, 1, false, true}},
	{Param::KeySimilarity, {"key_similarity", "key similarity", ParamKind::Continuous, 1, 1000, true, true}},
	{Param::KeySmoothness, {"key_smoothness", "key smoothness", ParamKind::Continuous, 1, 1000, true, true}},
	{Param::KeySpill, {"key_spill", "key spill reduction", ParamKind::Continuous, 1, 1000, true, true}},
	{Param::TransitionMs, {"crossfade_ms", "crossfade time", ParamKind::Continuous, 0, 5000, true, true}},
	{Param::NextSource, {"next_source", "next library source", ParamKind::Trigger, 0, 1, false, true}},
	{Param::PreviousSource,
	 {"previous_source", "previous library source", ParamKind::Trigger, 0, 1, false, true}},
	{Param::CycleFit, {"cycle_fit", "cycle Fit/Fill/Stretch", ParamKind::Trigger, 0, 1, false, true}},
	{Param::MediaPlayPause, {"media_play_pause", "play/pause", ParamKind::Trigger, 0, 1, false, true}},
	{Param::MediaRestart, {"media_restart", "restart media", ParamKind::Trigger, 0, 1, false, true}},
	{Param::MediaNext, {"media_next", "next media", ParamKind::Trigger, 0, 1, false, true}},
	{Param::MediaPrevious, {"media_previous", "previous media", ParamKind::Trigger, 0, 1, false, true}},
	{Param::SelectLane, {"select_lane", "select lane", ParamKind::Trigger, 0, 1, false, true}},
	{Param::LoadSource, {"load_source", "load source", ParamKind::Trigger, 0, 1, false, true}},
	{Param::MasterLevel, {"master_level", "Master level", ParamKind::Continuous, 0, 1, false, false}},
	{Param::Blackout, {"blackout", "Blackout", ParamKind::Switch, 0, 1, false, false}},
	{Param::MasterFilterEnabled,
	 {"master_filter_enabled", "Master filter on/off", ParamKind::Switch, 0, 1, false, false}},
	{Param::MasterFilterValue,
	 {"master_filter_value", "Master filter value", ParamKind::Continuous, 0, 1, false, false}},
	{Param::MilkdropPreset, {"milkdrop_preset", "Play MilkDrop preset", ParamKind::Trigger, 0, 1, false, false}},
	{Param::RecallSnapshot, {"recall_snapshot", "Recall snapshot", ParamKind::Trigger, 0, 1, false, false}},
	{Param::NextSnapshot, {"next_snapshot", "Next snapshot", ParamKind::Trigger, 0, 1, false, false}},
	{Param::PreviousSnapshot,
	 {"previous_snapshot", "Previous snapshot", ParamKind::Trigger, 0, 1, false, false}},
	{Param::BankUp, {"bank_up", "Bank up", ParamKind::Trigger, 0, 1, false, false}},
	{Param::BankDown, {"bank_down", "Bank down", ParamKind::Trigger, 0, 1, false, false}},
	{Param::TempoTap, {"tempo_tap", "Tempo: tap", ParamKind::Trigger, 0, 1, false, false}},
	{Param::TempoResync, {"tempo_resync", "Tempo: resync (now is beat 1)", ParamKind::Trigger, 0, 1, false, false}},
	{Param::TempoNudgeBack, {"tempo_nudge_back", "Tempo: nudge back", ParamKind::Trigger, 0, 1, false, false}},
	{Param::TempoNudgeForward,
	 {"tempo_nudge_forward", "Tempo: nudge forward", ParamKind::Trigger, 0, 1, false, false}},
}};

bool containsNoCase(const std::string &haystack, const std::string &needle)
{
	if (needle.empty()) {
		return false;
	}
	auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(), [](char a, char b) {
		return std::tolower((unsigned char)a) == std::tolower((unsigned char)b);
	});
	return it != haystack.end();
}

} // namespace

const ParamInfo &paramInfo(Param param)
{
	for (const ParamEntry &e : kParams) {
		if (e.param == param) {
			return e.info;
		}
	}
	return kParams[0].info;
}

std::optional<Param> paramFromKey(const std::string &key)
{
	for (const ParamEntry &e : kParams) {
		if (key == e.info.key) {
			return e.param;
		}
	}
	return std::nullopt;
}

std::vector<Param> allParams()
{
	std::vector<Param> params;
	for (const ParamEntry &e : kParams) {
		params.push_back(e.param);
	}
	return params;
}

std::string milkdropRef(const std::string &sourceUuid, const std::string &presetPath)
{
	return sourceUuid + "|" + presetPath;
}

bool splitMilkdropRef(const std::string &ref, std::string &sourceUuid, std::string &presetPath)
{
	// A uuid has no '|'; a path may, so split at the first.
	const size_t bar = ref.find('|');
	if (bar == std::string::npos || bar == 0 || bar + 1 >= ref.size()) {
		return false;
	}
	sourceUuid = ref.substr(0, bar);
	presetPath = ref.substr(bar + 1);
	return true;
}

std::string describe(const Target &t)
{
	const ParamInfo &info = paramInfo(t.param);
	if (t.param == Param::LoadSource) {
		// A clip file is named; a source uuid is resolved by the UI.
		std::string what = "source";
		if (t.name.rfind("file:", 0) == 0) {
			const size_t slash = t.name.find_last_of("/\\");
			what = t.name.substr(slash == std::string::npos ? 5 : slash + 1);
		}
		return "Load " + what + " into " + (t.channel > 0 ? "CH " + std::to_string(t.channel) : std::string("strip"));
	}
	if (info.perChannel) {
		return (t.channel > 0 ? "CH " + std::to_string(t.channel) : std::string("Strip")) + " " + info.label;
	}
	switch (t.param) {
	case Param::MasterFilterEnabled:
		return "Master: " + t.name + " on/off";
	case Param::MasterFilterValue:
		return "Master: " + t.name;
	case Param::MilkdropPreset: {
		std::string uuid, path;
		if (!splitMilkdropRef(t.name, uuid, path)) {
			return info.label;
		}
		const size_t slash = path.find_last_of("/\\");
		std::string file = slash == std::string::npos ? path : path.substr(slash + 1);
		if (file.size() > 5 && file.compare(file.size() - 5, 5, ".milk") == 0) {
			file.resize(file.size() - 5);
		}
		return "MilkDrop: " + file;
	}
	case Param::RecallSnapshot:
		return "Snapshot " + std::to_string(t.index);
	default:
		return info.label;
	}
}

std::string targetKey(const Target &t)
{
	return std::string(paramInfo(t.param).key) + ":" + std::to_string(t.channel) + ":" + t.name + ":" +
	       std::to_string(t.index);
}

// --- Profiles and config -------------------------------------------------------

const Control *Profile::find(const Address &address) const
{
	for (const Control &c : controls) {
		if (c.address == address) {
			return &c;
		}
	}
	return nullptr;
}

const Control *Profile::find(const std::string &id) const
{
	for (const Control &c : controls) {
		if (c.id == id) {
			return &c;
		}
	}
	return nullptr;
}

int stripLink(const MidiConfig &config, size_t strip)
{
	if (strip < config.stripLinks.size()) {
		return std::max(0, config.stripLinks[strip]);
	}
	return (int)strip + 1;
}

int bankSize(const MidiConfig &config)
{
	if (config.profile.bankSize > 0) {
		return config.profile.bankSize;
	}
	return std::max(1, (int)config.profile.strips.size());
}

int stripChannel(const MidiConfig &config, size_t strip)
{
	const int link = stripLink(config, strip);
	return link > 0 ? link + config.bank * bankSize(config) : 0;
}

bool portWanted(const MidiConfig &config, const std::string &portName)
{
	if (!config.ports.empty()) {
		return std::find(config.ports.begin(), config.ports.end(), portName) != config.ports.end();
	}
	return containsNoCase(portName, config.profile.portMatch);
}

// --- Resolution ----------------------------------------------------------------

std::vector<Resolved> resolve(const MidiConfig &config, const Message &message)
{
	std::vector<Resolved> result;
	const Address address = addressOf(message);
	const Control *control = config.profile.find(address);

	for (const Binding &b : config.bindings) {
		if (b.address == address) {
			Resolved r;
			r.target = b.target;
			r.kind = b.kind;
			r.relative = b.relative;
			r.response = b.response;
			r.controlId = control ? control->id : std::string();
			result.push_back(std::move(r));
		}
	}
	if (!result.empty() || !control) {
		return result;
	}

	for (size_t s = 0; s < config.profile.strips.size(); ++s) {
		const int channel = stripChannel(config, s);
		if (channel <= 0) {
			continue;
		}
		for (const StripControl &sc : config.profile.strips[s].controls) {
			if (sc.control != control->id) {
				continue;
			}
			Resolved r;
			r.target.param = sc.role;
			r.target.channel = channel;
			r.kind = control->kind;
			r.relative = control->relative;
			r.fromStrip = true;
			r.controlId = control->id;
			result.push_back(std::move(r));
		}
	}
	return result;
}

std::vector<Address> addressesFor(const MidiConfig &config, const Target &target)
{
	std::vector<Address> result;
	auto add = [&](const Address &a) {
		if (std::find(result.begin(), result.end(), a) == result.end()) {
			result.push_back(a);
		}
	};
	for (const Binding &b : config.bindings) {
		if (b.target == target) {
			add(b.address);
		}
	}
	if (paramInfo(target.param).perChannel) {
		for (size_t s = 0; s < config.profile.strips.size(); ++s) {
			if (stripChannel(config, s) != target.channel) {
				continue;
			}
			for (const StripControl &sc : config.profile.strips[s].controls) {
				const Control *c = config.profile.find(sc.control);
				if (sc.role == target.param && c) {
					// A direct binding on the same control overrides the role.
					const bool overridden =
						std::any_of(config.bindings.begin(), config.bindings.end(),
							    [&](const Binding &b) { return b.address == c->address; });
					if (!overridden) {
						add(c->address);
					}
				}
			}
		}
	}
	return result;
}

void bind(MidiConfig &config, const Binding &binding)
{
	std::erase_if(config.bindings, [&](const Binding &b) { return b.address == binding.address; });
	config.bindings.push_back(binding);
}

int unbind(MidiConfig &config, const Target &target)
{
	return (int)std::erase_if(config.bindings, [&](const Binding &b) { return b.target == target; });
}

// --- Values --------------------------------------------------------------------

double normalized(const Message &message)
{
	if (message.type == MessageType::PitchBend) {
		return std::clamp(message.value / 16383.0, 0.0, 1.0);
	}
	if (message.type == MessageType::NoteOff) {
		return 0.0;
	}
	return std::clamp(message.value / 127.0, 0.0, 1.0);
}

bool isPress(const Message &message)
{
	switch (message.type) {
	case MessageType::NoteOn:
	case MessageType::ProgramChange:
		return true;
	case MessageType::NoteOff:
		return false;
	default:
		return normalized(message) >= 0.5;
	}
}

bool isRelease(const Message &message)
{
	return message.type != MessageType::ProgramChange && !isPress(message);
}

int relativeTicks(int value, RelativeMode mode)
{
	value &= 0x7F;
	switch (mode) {
	case RelativeMode::TwosComplement:
		return value < 64 ? value : value - 128;
	case RelativeMode::BinaryOffset:
		return value - 64;
	case RelativeMode::SignMagnitude:
		return (value & 64) ? -(value & 63) : (value & 63);
	}
	return 0;
}

Action actionFor(const Resolved &r, const Message &message)
{
	const ParamInfo &info = paramInfo(r.target.param);
	double lo = r.response.minimum.value_or(info.minimum);
	double hi = r.response.maximum.value_or(info.maximum);
	if (r.response.invert) {
		std::swap(lo, hi);
	}
	auto scaled = [&](double v) {
		double value = lo + v * (hi - lo);
		return info.integer ? std::round(value) : value;
	};

	switch (r.kind) {
	case ControlKind::Absolute: {
		const double v = normalized(message);
		switch (info.kind) {
		case ParamKind::Continuous:
			return {ActionType::Set, scaled(v)};
		case ParamKind::Switch:
			return {ActionType::SetOn, (v >= 0.5) != r.response.invert ? 1.0 : 0.0};
		case ParamKind::Trigger:
			// A fader cannot "press"; only the top of its travel fires.
			return message.value >= 127 ? Action{ActionType::Trigger, 0.0} : Action{};
		}
		break;
	}
	case ControlKind::Relative: {
		const int ticks = relativeTicks(message.value, r.relative);
		if (ticks == 0) {
			return {};
		}
		switch (info.kind) {
		case ParamKind::Continuous: {
			double perTick = r.response.step * (info.maximum - info.minimum);
			if (info.integer) {
				perTick = std::max(1.0, std::round(perTick));
			}
			return {ActionType::Step, ticks * perTick * (r.response.invert ? -1.0 : 1.0)};
		}
		case ParamKind::Switch:
			return {ActionType::SetOn, (ticks > 0) != r.response.invert ? 1.0 : 0.0};
		case ParamKind::Trigger:
			return ticks > 0 ? Action{ActionType::Trigger, 0.0} : Action{};
		}
		break;
	}
	case ControlKind::Button: {
		const bool press = isPress(message);
		const bool release = isRelease(message);
		switch (info.kind) {
		case ParamKind::Continuous:
			switch (r.response.buttonMode) {
			case ButtonMode::Momentary:
				return {ActionType::Set, press ? hi : lo};
			case ButtonMode::Trigger:
				return press ? Action{ActionType::Set, hi} : Action{};
			case ButtonMode::Toggle:
				return press ? Action{ActionType::Toggle, 0.0} : Action{};
			}
			break;
		case ParamKind::Switch:
			switch (r.response.buttonMode) {
			case ButtonMode::Momentary:
				if (press || release) {
					return {ActionType::SetOn, press != r.response.invert ? 1.0 : 0.0};
				}
				return {};
			case ButtonMode::Toggle:
			case ButtonMode::Trigger:
				return press ? Action{ActionType::Toggle, 0.0} : Action{};
			}
			break;
		case ParamKind::Trigger:
			return press ? Action{ActionType::Trigger, 0.0} : Action{};
		}
		break;
	}
	}
	return {};
}

// --- Soft takeover -------------------------------------------------------------

bool SoftTakeover::externallyChanged(const State &s, double current, double range) const
{
	return s.lastWritten && std::abs(current - *s.lastWritten) > threshold_ * range;
}

bool SoftTakeover::accept(const std::string &key, double hardware, double current, double range)
{
	range = std::max(std::abs(range), 1e-9);
	State &s = states_[key];
	if (s.engaged && externallyChanged(s, current, range)) {
		s.engaged = false;
	}
	if (!s.engaged) {
		const bool near = std::abs(hardware - current) <= threshold_ * range;
		const bool crossed = s.lastHardware && (*s.lastHardware - current) * (hardware - current) <= 0.0;
		s.engaged = near || crossed;
	}
	s.lastHardware = hardware;
	if (s.engaged) {
		s.lastWritten = hardware;
	}
	return s.engaged;
}

std::optional<double> SoftTakeover::pending(const std::string &key, double current, double range) const
{
	auto it = states_.find(key);
	if (it == states_.end() || !it->second.lastHardware) {
		return std::nullopt;
	}
	range = std::max(std::abs(range), 1e-9);
	const State &s = it->second;
	if (s.engaged && !externallyChanged(s, current, range)) {
		return std::nullopt;
	}
	if (std::abs(*s.lastHardware - current) <= threshold_ * range) {
		return std::nullopt;
	}
	return s.lastHardware;
}

} // namespace pm::midi
