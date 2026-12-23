#pragma once

// MIDI control for the VJ mixer. Hardware binds to mixer controls (CH 3
// opacity, blackout, snapshot 2), never to OBS objects by name, so renaming
// or swapping sources cannot break a binding.
//
//   Profile: a controller's physical controls, grouped into strips
//            (strip 1 = F1 + K1), each control with a role (opacity, hue)
//   Strip links: strip -> channel (default strip i -> CH i), shifted by
//            banks, so the hardware follows channels
//   Direct bindings: one control -> one specific target (MIDI learn); they
//            win over strip roles for the same control
//
// No OBS, Qt or MIDI library dependency.

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pm::midi {

// --- Messages ----------------------------------------------------------------

enum class MessageType {
	ControlChange,
	NoteOn,
	NoteOff,
	PitchBend,
	ProgramChange,
};

struct Message {
	MessageType type = MessageType::ControlChange;
	int channel = 1; // 1..16
	int number = 0;  // CC or note number; 0 for pitch bend
	int value = 0;   // 0..127; pitch bend 0..16383
};

// Parses one channel voice message (running status is resolved by the MIDI
// backend). Note on with velocity 0 is a note off. Others return nothing.
std::optional<Message> parse(std::span<const uint8_t> bytes);

// What a control sends, independent of its value. Note on and off share an
// address.
enum class AddressType {
	ControlChange,
	Note,
	PitchBend,
	ProgramChange,
};

struct Address {
	AddressType type = AddressType::ControlChange;
	int channel = 1;
	int number = 0;

	bool operator==(const Address &) const = default;
	auto operator<=>(const Address &) const = default;
};

Address addressOf(const Message &message);
// "CC 3 ch1", "Note 36 ch10", "Pitch ch1".
std::string describe(const Address &address);

// --- Targets -----------------------------------------------------------------

enum class Param {
	// Channel
	Opacity,
	Hue,
	Mute,
	GridEnabled,
	GridWidth,
	GridHeight,
	DistortEnabled,
	DistortAmount,
	KeyEnabled,
	KeySimilarity,
	KeySmoothness,
	KeySpill,
	TransitionMs,
	NextSource,
	PreviousSource,
	CycleFit,
	MediaPlayPause,
	MediaRestart,
	MediaNext,
	MediaPrevious,
	SelectLane,
	LoadSource, // Target::name: a source uuid, or "file:<path>" for a clip file
	// Master
	MasterLevel,
	Blackout,
	MasterFilterEnabled,
	MasterFilterValue, // normalized 0..1 across the filter parameter's range
	// Show
	MilkdropPreset, // Target::name: milkdropRef(source uuid, preset path)
	RecallSnapshot,
	NextSnapshot,
	PreviousSnapshot,
	BankUp,
	BankDown,
	// Tempo
	TempoTap,
	TempoResync,
	TempoNudgeBack,
	TempoNudgeForward,
};

enum class ParamKind {
	Continuous, // a value in [minimum, maximum]
	Switch,     // on/off state: toggled or held by buttons, thresholded by faders
	Trigger,    // an action fired on press
};

struct ParamInfo {
	const char *key;   // stable name used in saved files
	const char *label; // shown in the UI
	ParamKind kind;
	double minimum = 0.0, maximum = 1.0;
	bool integer = false;
	bool perChannel = false;
};

const ParamInfo &paramInfo(Param param);
std::optional<Param> paramFromKey(const std::string &key);
std::vector<Param> allParams();

struct Target {
	Param param = Param::Opacity;
	int channel = 0;   // per-channel params: 1-based; 0 in strip roles (from the link)
	std::string name{}; // master filter params: the filter's name; LoadSource: the source reference
	int index = 0;     // RecallSnapshot: 1-based snapshot number

	bool operator==(const Target &) const = default;
};

// A MilkdropPreset target's name: "<MilkDrop source uuid>|<preset path>".
std::string milkdropRef(const std::string &sourceUuid, const std::string &presetPath);
bool splitMilkdropRef(const std::string &ref, std::string &sourceUuid, std::string &presetPath);

// "CH 3 opacity", "Blackout", "Master: Scroll Vertical value", "Snapshot 2".
std::string describe(const Target &target);
// A stable key for per-target state (soft takeover).
std::string targetKey(const Target &target);

// --- Controls, profiles and bindings ---------------------------------------

enum class ControlKind {
	Absolute, // faders and knobs: the value is a position
	Relative, // endless encoders: the value is a step
	Button,   // pads and buttons: press and release
};

enum class RelativeMode {
	TwosComplement, // 1..63 up, 127..65 down
	BinaryOffset,   // 65.. up, 63.. down (64 = no change)
	SignMagnitude,  // 1..63 up, 65..127 down
};

enum class ButtonMode {
	Toggle,    // each press flips a switch
	Momentary, // on while held
	Trigger,   // press fires once (also used for continuous targets: press = maximum)
};

// A physical control on a controller.
struct Control {
	std::string id;    // "F1"
	std::string label; // "Fader 1"
	Address address;
	ControlKind kind = ControlKind::Absolute;
	RelativeMode relative = RelativeMode::TwosComplement;
};

struct StripControl {
	std::string control; // Control::id
	Param role = Param::Opacity;
};

struct Strip {
	std::string name; // "Strip 1"
	std::vector<StripControl> controls;
};

// How a binding turns control values into target values.
struct Response {
	bool invert = false;
	std::optional<double> minimum; // default: the param's range
	std::optional<double> maximum;
	ButtonMode buttonMode = ButtonMode::Toggle;
	double step = 0.01; // relative encoders: fraction of the range per tick
	bool softTakeover = true;

	bool operator==(const Response &) const = default;
};

struct Binding {
	Address address;
	ControlKind kind = ControlKind::Absolute;
	RelativeMode relative = RelativeMode::TwosComplement;
	Target target;
	Response response;
};

struct Profile {
	std::string name = "Generic";
	std::string portMatch; // case-insensitive substring of the port name; empty matches none
	std::vector<Control> controls;
	std::vector<Strip> strips;
	int bankSize = 0; // channels per bank; 0 = the number of strips

	const Control *find(const Address &address) const;
	const Control *find(const std::string &id) const;
};

// Everything saved per machine.
struct MidiConfig {
	Profile profile;
	std::vector<std::string> ports; // port names to open; empty = those matching the profile
	std::vector<int> stripLinks;    // strip index -> channel (1-based); 0 = unlinked
	int bank = 0;
	std::vector<Binding> bindings;  // direct bindings
};

// Strip i's linked channel, before banks: the saved link, or i + 1.
int stripLink(const MidiConfig &config, size_t strip);
// The channel a strip drives in the current bank, or 0.
int stripChannel(const MidiConfig &config, size_t strip);
int bankSize(const MidiConfig &config);

bool portWanted(const MidiConfig &config, const std::string &portName);

// --- Resolution ----------------------------------------------------------------

struct Resolved {
	Target target; // channel filled in for strip roles
	ControlKind kind = ControlKind::Absolute;
	RelativeMode relative = RelativeMode::TwosComplement;
	Response response;
	bool fromStrip = false;
	std::string controlId; // the profile control, if any
};

// The targets a message drives. Direct bindings win: when any matches the
// message's address, strip roles for it are ignored.
std::vector<Resolved> resolve(const MidiConfig &config, const Message &message);

// Bindings and strip roles that drive a target (for the dock's "MIDI: F3").
std::vector<Address> addressesFor(const MidiConfig &config, const Target &target);

// Adds or replaces the direct binding for an address (learn). A control is
// bound to one target at a time.
void bind(MidiConfig &config, const Binding &binding);
// Removes direct bindings to the target; returns how many.
int unbind(MidiConfig &config, const Target &target);

// --- Values --------------------------------------------------------------------

enum class ActionType {
	Set,     // continuous: set to value
	Step,    // relative: add value (in target units)
	SetOn,   // switch: set on (value 1) or off (value 0)
	Toggle,  // switch: flip
	Trigger, // trigger: fire
	None,
};

struct Action {
	ActionType type = ActionType::None;
	double value = 0.0;
};

// Raw message value as 0..1 (pitch bend uses its 14 bits).
double normalized(const Message &message);
bool isPress(const Message &message);   // note on, or CC/value >= 64
bool isRelease(const Message &message); // note off, or CC/value < 64

// What a message does to a resolved target, before soft takeover.
Action actionFor(const Resolved &resolved, const Message &message);

// The relative step encoded in a value (+n / -n ticks).
int relativeTicks(int value, RelativeMode mode);

// Soft takeover: an absolute control is ignored after its target changed
// from elsewhere until the hardware comes within `threshold` of the
// target's value or crosses it.
class SoftTakeover {
public:
	explicit SoftTakeover(double threshold = 0.03) : threshold_(threshold) {}

	// Returns whether the hardware value (target units) may be applied.
	// `current` is the target's value now.
	bool accept(const std::string &key, double hardware, double current, double range);

	// The hardware value waiting to pick up, if the control has not
	// caught the target yet.
	std::optional<double> pending(const std::string &key, double current, double range) const;

	void reset() { states_.clear(); }

private:
	struct State {
		std::optional<double> lastHardware;
		std::optional<double> lastWritten;
		bool engaged = false;
	};

	bool externallyChanged(const State &s, double current, double range) const;

	double threshold_;
	std::map<std::string, State> states_;
};

} // namespace pm::midi
