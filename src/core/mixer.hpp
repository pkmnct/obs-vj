#pragma once

// The VJ mixer data model. Hardware and the dock bind to stable channels
// (CH 1..CH n); sources are loaded into channels from a library:
//
//   Mix scene (VJ Mix)
//    +- CH n:     channel scene, holds only the Opacity filter (the fader)
//        +- CH n FX: holds the loaded source and the channel effects
//                    (key, hue, grid, distort); lane previews render this
//
// Sources are referenced by UUID so renaming them breaks nothing. Item
// placements are stored relative to the canvas so they survive switching
// between profiles with different canvas sizes.

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pm {

constexpr int kMaxChannels = 32;
constexpr int kHardwareStrips = 6; // MPD24: F1..F6 and K1..K6

// How a source is sized inside its channel.
enum class FitMode {
	Free,    // the transform as placed by hand
	Fit,     // scale to fit inside the canvas (letterbox)
	Fill,    // scale to cover the canvas, cropping the overflow
	Stretch, // stretch to the canvas
};

// Mirrors obs_bounds_type; the plugin static_asserts that they match.
enum class BoundsType {
	None = 0,
	Stretch = 1,
	ScaleInner = 2,
	ScaleOuter = 3,
	ScaleToWidth = 4,
	ScaleToHeight = 5,
	MaxOnly = 6,
};

constexpr uint32_t kAlignTopLeft = 1 | 4; // OBS_ALIGN_LEFT | OBS_ALIGN_TOP

// A scene item transform in pixels, as libobs's obs_transform_info plus
// crop.
struct PixelTransform {
	double posX = 0.0, posY = 0.0;
	double rot = 0.0;
	double scaleX = 1.0, scaleY = 1.0;
	uint32_t alignment = kAlignTopLeft;
	BoundsType boundsType = BoundsType::None;
	uint32_t boundsAlignment = 0;
	double boundsX = 0.0, boundsY = 0.0;
	bool cropToBounds = false;
	int cropLeft = 0, cropTop = 0, cropRight = 0, cropBottom = 0;
};

// A transform in libobs's canvas-relative units: the origin is the canvas
// centre and 1.0 is half the canvas height on both axes. Scale is stored
// with the canvas height it was measured at. OBS keeps its own items this
// way, so a recalled placement moves exactly as a loaded item would when
// the canvas size changes.
struct SourcePlacement {
	FitMode fit = FitMode::Fit;
	double posX = 0.0, posY = 0.0;
	double rot = 0.0;
	double scaleX = 1.0, scaleY = 1.0;
	double scaleRefHeight = 0.0; // canvas height scale was measured at; 0 = unknown
	uint32_t alignment = kAlignTopLeft;
	BoundsType boundsType = BoundsType::None;
	uint32_t boundsAlignment = 0;
	double boundsX = 0.0, boundsY = 0.0;
	bool cropToBounds = false;
	int cropLeft = 0, cropTop = 0, cropRight = 0, cropBottom = 0;
};

struct CanvasSize {
	double width = 0.0;
	double height = 0.0;
};

SourcePlacement placementFromPixels(const PixelTransform &t, CanvasSize canvas, FitMode fit = FitMode::Free);
PixelTransform placementToPixels(const SourcePlacement &p, CanvasSize canvas);

// The transform for a fit mode: bounds covering the whole canvas. Crop is
// kept from `base` (source effects such as a crop travel with the source).
// Free returns `base` unchanged.
PixelTransform fitTransform(FitMode fit, CanvasSize canvas, const PixelTransform &base = {});

struct Channel {
	std::string sourceUuid; // empty when nothing is loaded
	int transitionMs = -1;  // crossfade on swap; -1 = the global default
};

// The channel's FX and mix settings at a moment. FX settings are opaque
// JSON (obs_data) strings; the core compares but never parses them.
struct ChannelSnapshot {
	std::string sourceUuid;
	std::string blendMode = "normal";
	std::string colorJson;   // Color Correction (hue)
	std::string gridJson;    // Grid shader, plus its enabled state
	std::string distortJson; // Distort shader, plus its enabled state
	std::string keyJson;     // Chroma Key, plus its enabled state; empty in older snapshots
	bool hasLevels = false;  // opacity and mute are included
	double opacity = 1.0;
	bool visible = true;

	bool operator==(const ChannelSnapshot &) const = default;
};

struct Snapshot {
	std::string name;
	std::vector<ChannelSnapshot> channels;
};

struct MixerSettings {
	std::string mixScene = "VJ Mix";
	// obs-shaderfilter shader files for the grid and distort effects. Empty
	// means the built-in ones: the plugin's own shaders/repeat-grid.shader, and
	// obs-shaderfilter's examples/VHS.shader. A path saved here wins.
	std::string gridShader;
	std::string distortShader;
	// The defaults before the built-in shaders: one machine's files. Loaded
	// settings and channel filters with these paths move to the built-ins.
	static constexpr const char *kLegacyGridShader = "D:/OBS Config/Shaders/Repeat Grid.shader";
	static constexpr const char *kLegacyDistortShader = "D:/OBS Config/Shaders/Custom VHS.shader";
	int channelCount = kHardwareStrips; // channels shown; extra ones are kept
	int transitionMs = 0;               // default crossfade on swap, 0 = cut
	int blackoutMs = 500;
	int previewFps = 30;
	bool livePreviews = true;            // live library tiles
	bool snapshotsIncludeLevels = false; // snapshots store opacity and mute
	// How sources fill the output when they are new to the library, have
	// no saved placement, or are reset. Never Free.
	FitMode defaultFit = FitMode::Stretch;
};

struct MixerState {
	bool configured = false; // channel scenes exist in this collection
	MixerSettings settings;
	// Every channel ever created; only the first settings.channelCount are
	// shown. Lowering the count keeps the rest (and their scenes).
	std::vector<Channel> channels;
	std::map<std::string, SourcePlacement> placements; // by source UUID
	std::vector<std::string> library;                  // source UUIDs
	std::vector<Snapshot> snapshots;
	double masterLevel = 1.0; // master fader position (restored after blackout)
};

// Channel names. Channel numbers are 1-based, as on the hardware.
std::string channelSceneName(int number); // "CH 3"
std::string channelFxSceneName(int number); // "CH 3 FX"
constexpr const char *kLibrarySceneName = "VJ Library";

// Hardware hint shown on a lane, e.g. "F1 / K1", or "mouse only".
std::string hardwareHint(int number);

// --- Operations (all take 1-based channel numbers) ------------------------

// Grows the channel list if needed. Returns the clamped count.
int setChannelCount(MixerState &state, int count);

// Loads a source into a channel; returns the previously loaded UUID.
// Unknown channel numbers are ignored and return an empty string. The
// source is added to the library if it is not there yet.
std::string assign(MixerState &state, int channel, const std::string &sourceUuid);
std::string clear(MixerState &state, int channel);

// Channels (1-based) the source is loaded in, among the shown channels.
std::vector<int> channelsWithSource(const MixerState &state, const std::string &sourceUuid);

void rememberPlacement(MixerState &state, const std::string &sourceUuid, const SourcePlacement &placement);
std::optional<SourcePlacement> recallPlacement(const MixerState &state, const std::string &sourceUuid);

void addToLibrary(MixerState &state, const std::string &sourceUuid);
void removeFromLibrary(MixerState &state, const std::string &sourceUuid);

// Saves (or overwrites, when a snapshot of that name exists) a snapshot.
// Returns its index.
int saveSnapshot(MixerState &state, Snapshot snapshot);

struct ChannelRecall {
	int channel = 0; // 1-based
	bool changeSource = false;
	bool changeFx = false;
	bool changeBlend = false;
	bool changeLevels = false;
	ChannelSnapshot target;
};

// What recalling `target` over the live `current` state changes. Channels
// that already match are skipped. The key is only compared when both have
// one: a snapshot saved before channels had a key leaves it alone, and a
// channel whose key filter is gone does not count as changed forever. A channel whose saved source no longer
// exists is skipped entirely, rather than half applied. Levels are only
// compared when the target has them.
std::vector<ChannelRecall> snapshotRecallPlan(const Snapshot &current, const Snapshot &target,
					      const std::function<bool(const std::string &)> &sourceExists);

// --- Library groups ------------------------------------------------------------

// The VJ Library groups its sources by what they are.
enum class LibraryGroup {
	Clips,      // clip and media sources (clip folders are listed here too)
	Generative, // shaders, visualizers, browser sources
	Captures,   // cameras, screen, window and game capture, NDI, Spout, Syphon
	Scenes,
	Other,
};
constexpr int kLibraryGroupCount = 5;

const char *libraryGroupKey(LibraryGroup group); // stable, for saved UI state
const char *libraryGroupLabel(LibraryGroup group);

// Mirrors obs_icon_type; the plugin static_asserts that they match.
enum class SourceIcon {
	Unknown = 0,
	Image = 1,
	Color = 2,
	Slideshow = 3,
	AudioInput = 4,
	AudioOutput = 5,
	DesktopCapture = 6,
	WindowCapture = 7,
	GameCapture = 8,
	Camera = 9,
	Text = 10,
	Media = 11,
	Browser = 12,
	Custom = 13,
	ProcessAudioOutput = 14,
};

// The group of a source of type `typeId` (its unversioned id is fine) with
// the type's icon. Scenes and groups pass isScene.
LibraryGroup classifyLibrarySource(std::string_view typeId, SourceIcon icon, bool isScene);

// --- Distort ----------------------------------------------------------------

// obs-shaderfilter's stock VHS.shader has no amount of its own, so the mixer's
// (0-100) scales its strength sliders from none to full.
struct DistortStrength {
	const char *key; // the shader's setting
	double value;
};
std::array<DistortStrength, 4> distortStrengths(double amount);
// The shader divides by noiseQuality, a line count whose slider starts at 1:
// below that the whole channel is black.
constexpr double kMinNoiseQuality = 1.0;

} // namespace pm
