#include "core/mixer.hpp"

#include <algorithm>
#include <cctype>
#include <initializer_list>

namespace pm {

SourcePlacement placementFromPixels(const PixelTransform &t, CanvasSize canvas, FitMode fit)
{
	SourcePlacement p;
	p.fit = fit;
	p.rot = t.rot;
	p.alignment = t.alignment;
	p.boundsType = t.boundsType;
	p.boundsAlignment = t.boundsAlignment;
	p.cropToBounds = t.cropToBounds;
	p.cropLeft = t.cropLeft;
	p.cropTop = t.cropTop;
	p.cropRight = t.cropRight;
	p.cropBottom = t.cropBottom;
	p.scaleX = t.scaleX;
	p.scaleY = t.scaleY;
	if (canvas.width <= 0 || canvas.height <= 0) {
		// Nothing to be relative to; keep pixels and mark scale unknown.
		p.posX = t.posX;
		p.posY = t.posY;
		p.boundsX = t.boundsX;
		p.boundsY = t.boundsY;
		return p;
	}
	// Same conversion as libobs's pos_from_absolute / size_from_absolute.
	const double h = canvas.height;
	p.posX = (2.0 * t.posX - canvas.width) / h;
	p.posY = (2.0 * t.posY - h) / h;
	p.boundsX = 2.0 * t.boundsX / h;
	p.boundsY = 2.0 * t.boundsY / h;
	p.scaleRefHeight = h;
	return p;
}

PixelTransform fitTransform(FitMode fit, CanvasSize canvas, const PixelTransform &base)
{
	if (fit == FitMode::Free) {
		return base;
	}
	PixelTransform t;
	t.cropLeft = base.cropLeft;
	t.cropTop = base.cropTop;
	t.cropRight = base.cropRight;
	t.cropBottom = base.cropBottom;
	t.alignment = kAlignTopLeft;
	t.boundsAlignment = 0; // centred inside the bounds
	t.boundsX = canvas.width;
	t.boundsY = canvas.height;
	switch (fit) {
	case FitMode::Fit:
		t.boundsType = BoundsType::ScaleInner;
		break;
	case FitMode::Fill:
		t.boundsType = BoundsType::ScaleOuter;
		t.cropToBounds = true;
		break;
	case FitMode::Stretch:
		t.boundsType = BoundsType::Stretch;
		break;
	case FitMode::Free:
		break;
	}
	return t;
}

PixelTransform placementToPixels(const SourcePlacement &p, CanvasSize canvas)
{
	PixelTransform t;
	t.rot = p.rot;
	t.alignment = p.alignment;
	t.boundsType = p.boundsType;
	t.boundsAlignment = p.boundsAlignment;
	t.cropToBounds = p.cropToBounds;
	t.cropLeft = p.cropLeft;
	t.cropTop = p.cropTop;
	t.cropRight = p.cropRight;
	t.cropBottom = p.cropBottom;
	t.scaleX = p.scaleX;
	t.scaleY = p.scaleY;

	if (p.fit != FitMode::Free) {
		return fitTransform(p.fit, canvas, t);
	}
	if (canvas.width <= 0 || canvas.height <= 0 || p.scaleRefHeight <= 0) {
		t.posX = p.posX;
		t.posY = p.posY;
		t.boundsX = p.boundsX;
		t.boundsY = p.boundsY;
		return t;
	}
	const double h = canvas.height;
	t.posX = (p.posX * h + canvas.width) / 2.0;
	t.posY = (p.posY * h + h) / 2.0;
	t.boundsX = p.boundsX * h / 2.0;
	t.boundsY = p.boundsY * h / 2.0;
	t.scaleX = p.scaleX * h / p.scaleRefHeight;
	t.scaleY = p.scaleY * h / p.scaleRefHeight;
	return t;
}

std::string channelSceneName(int number)
{
	return "CH " + std::to_string(number);
}

std::string channelFxSceneName(int number)
{
	return channelSceneName(number) + " FX";
}

std::string hardwareHint(int number)
{
	if (number >= 1 && number <= kHardwareStrips) {
		return "F" + std::to_string(number) + " / K" + std::to_string(number);
	}
	return "mouse only";
}

int setChannelCount(MixerState &state, int count)
{
	count = std::clamp(count, 1, kMaxChannels);
	if ((int)state.channels.size() < count) {
		state.channels.resize((size_t)count);
	}
	state.settings.channelCount = count;
	return count;
}

namespace {

Channel *channelAt(MixerState &state, int number)
{
	if (number < 1 || number > (int)state.channels.size()) {
		return nullptr;
	}
	return &state.channels[(size_t)number - 1];
}

} // namespace

std::string assign(MixerState &state, int channel, const std::string &sourceUuid)
{
	Channel *c = channelAt(state, channel);
	if (!c) {
		return {};
	}
	std::string previous = std::move(c->sourceUuid);
	c->sourceUuid = sourceUuid;
	if (!sourceUuid.empty()) {
		addToLibrary(state, sourceUuid);
	}
	return previous;
}

std::string clear(MixerState &state, int channel)
{
	return assign(state, channel, {});
}

std::vector<int> channelsWithSource(const MixerState &state, const std::string &sourceUuid)
{
	std::vector<int> result;
	if (sourceUuid.empty()) {
		return result;
	}
	const int shown = std::min((int)state.channels.size(), state.settings.channelCount);
	for (int i = 0; i < shown; ++i) {
		if (state.channels[(size_t)i].sourceUuid == sourceUuid) {
			result.push_back(i + 1);
		}
	}
	return result;
}

void rememberPlacement(MixerState &state, const std::string &sourceUuid, const SourcePlacement &placement)
{
	if (!sourceUuid.empty()) {
		state.placements[sourceUuid] = placement;
	}
}

std::optional<SourcePlacement> recallPlacement(const MixerState &state, const std::string &sourceUuid)
{
	auto it = state.placements.find(sourceUuid);
	if (it == state.placements.end()) {
		return std::nullopt;
	}
	return it->second;
}

void addToLibrary(MixerState &state, const std::string &sourceUuid)
{
	if (sourceUuid.empty() ||
	    std::find(state.library.begin(), state.library.end(), sourceUuid) != state.library.end()) {
		return;
	}
	state.library.push_back(sourceUuid);
}

void removeFromLibrary(MixerState &state, const std::string &sourceUuid)
{
	std::erase(state.library, sourceUuid);
}

int saveSnapshot(MixerState &state, Snapshot snapshot)
{
	for (size_t i = 0; i < state.snapshots.size(); ++i) {
		if (state.snapshots[i].name == snapshot.name) {
			state.snapshots[i] = std::move(snapshot);
			return (int)i;
		}
	}
	state.snapshots.push_back(std::move(snapshot));
	return (int)state.snapshots.size() - 1;
}

std::vector<ChannelRecall> snapshotRecallPlan(const Snapshot &current, const Snapshot &target,
					      const std::function<bool(const std::string &)> &sourceExists)
{
	std::vector<ChannelRecall> plan;
	const size_t count = std::min(current.channels.size(), target.channels.size());
	for (size_t i = 0; i < count; ++i) {
		const ChannelSnapshot &now = current.channels[i];
		const ChannelSnapshot &want = target.channels[i];
		if (!want.sourceUuid.empty() && !sourceExists(want.sourceUuid)) {
			continue;
		}
		ChannelRecall r;
		r.channel = (int)i + 1;
		r.target = want;
		r.changeSource = want.sourceUuid != now.sourceUuid;
		r.changeFx = want.colorJson != now.colorJson || want.gridJson != now.gridJson ||
			     want.distortJson != now.distortJson ||
			     (!want.keyJson.empty() && !now.keyJson.empty() && want.keyJson != now.keyJson);
		r.changeBlend = want.blendMode != now.blendMode;
		r.changeLevels = want.hasLevels && (want.opacity != now.opacity || want.visible != now.visible);
		if (r.changeSource || r.changeFx || r.changeBlend || r.changeLevels) {
			plan.push_back(std::move(r));
		}
	}
	return plan;
}

// --- Library groups ------------------------------------------------------------

const char *libraryGroupKey(LibraryGroup group)
{
	switch (group) {
	case LibraryGroup::Clips:
		return "clips";
	case LibraryGroup::Generative:
		return "generative";
	case LibraryGroup::Captures:
		return "captures";
	case LibraryGroup::Scenes:
		return "scenes";
	case LibraryGroup::Other:
		break;
	}
	return "other";
}

const char *libraryGroupLabel(LibraryGroup group)
{
	switch (group) {
	case LibraryGroup::Clips:
		return "Clips";
	case LibraryGroup::Generative:
		return "Generative & visualizers";
	case LibraryGroup::Captures:
		return "Cameras & captures";
	case LibraryGroup::Scenes:
		return "Scenes";
	case LibraryGroup::Other:
		break;
	}
	return "Other";
}

namespace {

bool containsAny(std::string_view text, std::initializer_list<std::string_view> needles)
{
	std::string lower(text);
	std::transform(lower.begin(), lower.end(), lower.begin(),
		       [](unsigned char c) { return (char)std::tolower(c); });
	return std::any_of(needles.begin(), needles.end(),
			   [&](std::string_view n) { return lower.find(n) != std::string::npos; });
}

} // namespace

LibraryGroup classifyLibrarySource(std::string_view typeId, SourceIcon icon, bool isScene)
{
	if (isScene) {
		return LibraryGroup::Scenes;
	}
	switch (icon) {
	case SourceIcon::Camera:
	case SourceIcon::DesktopCapture:
	case SourceIcon::WindowCapture:
	case SourceIcon::GameCapture:
		return LibraryGroup::Captures;
	case SourceIcon::Media:
		return LibraryGroup::Clips;
	case SourceIcon::Browser:
		return LibraryGroup::Generative;
	default:
		break;
	}
	// Types without a telling icon, by name: plugins rarely set one.
	if (containsAny(typeId, {"clip", "ffmpeg_source", "vlc_source", "media_source"})) {
		return LibraryGroup::Clips;
	}
	if (containsAny(typeId, {"milkdrop", "projectm", "shader", "visualiz", "spectral", "waveform", "generat"})) {
		return LibraryGroup::Generative;
	}
	if (containsAny(typeId, {"capture", "dshow", "camera", "webcam", "v4l2", "ndi", "spout", "syphon"})) {
		return LibraryGroup::Captures;
	}
	return LibraryGroup::Other;
}

std::array<DistortStrength, 4> distortStrengths(double amount)
{
	const double t = std::clamp(amount, 0.0, 100.0) / 100.0;
	const auto scale = [t](double none, double full) { return none + (full - none) * t; };
	// Full is the stock shader's default.
	return {{
		{"offsetIntensity", scale(0.0, 0.02)},
		{"noiseQuality", scale(kMinNoiseQuality, 250.0)},
		{"noiseIntensity", scale(0.0, 0.88)},
		{"colorOffsetIntensity", scale(0.0, 1.3)},
	}};
}

} // namespace pm
