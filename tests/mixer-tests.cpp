// Standalone tests for the VJ mixer core (no OBS, no framework).

#include "core/blend.hpp"
#include "core/mixer.hpp"

#include <cmath>
#include <cstdio>
#include <string>

using namespace pm;

static int failures = 0;

static void check(bool ok, const char *expr, int line)
{
	if (!ok) {
		std::printf("mixer-tests.cpp:%d: CHECK failed: %s\n", line, expr);
		++failures;
	}
}

#define CHECK(cond) check((cond), #cond, __LINE__)

static bool near(double a, double b, double eps = 1e-9)
{
	return std::abs(a - b) < eps;
}

static MixerState sixChannels()
{
	MixerState state;
	setChannelCount(state, 6);
	return state;
}

static void testAssignAndClear()
{
	MixerState state = sixChannels();
	CHECK(state.channels.size() == 6);
	CHECK(assign(state, 6, "clip-a").empty());
	CHECK(assign(state, 6, "logo") == "clip-a");
	CHECK(state.channels[5].sourceUuid == "logo");
	// Assigned sources join the library once.
	CHECK(state.library.size() == 2);
	assign(state, 2, "logo");
	CHECK(state.library.size() == 2);
	CHECK((channelsWithSource(state, "logo") == std::vector<int>{2, 6}));
	CHECK(clear(state, 6) == "logo");
	CHECK(state.channels[5].sourceUuid.empty());
	// Out-of-range channels are ignored.
	CHECK(assign(state, 0, "x").empty());
	CHECK(assign(state, 7, "x").empty());
	CHECK(state.library.size() == 2);
}

static void testChannelCountKeepsExtraChannels()
{
	MixerState state = sixChannels();
	CHECK(setChannelCount(state, 8) == 8);
	assign(state, 8, "camera");
	CHECK(setChannelCount(state, 6) == 6);
	// Hidden, not deleted: the assignment survives going back up.
	CHECK(state.channels.size() == 8);
	CHECK(channelsWithSource(state, "camera").empty());
	setChannelCount(state, 8);
	CHECK(state.channels[7].sourceUuid == "camera");
	CHECK(setChannelCount(state, 0) == 1);
	CHECK(setChannelCount(state, 1000) == kMaxChannels);
}

static void testPlacementRoundTrip()
{
	PixelTransform t;
	t.posX = 300;
	t.posY = -40;
	t.rot = 180;
	t.scaleX = 1.42;
	t.scaleY = 1.5;
	t.cropLeft = 8;
	t.cropBottom = 12;
	SourcePlacement p = placementFromPixels(t, {1024, 768});
	PixelTransform back = placementToPixels(p, {1024, 768});
	CHECK(near(back.posX, 300) && near(back.posY, -40));
	CHECK(near(back.scaleX, 1.42) && near(back.scaleY, 1.5));
	CHECK(back.rot == 180 && back.cropLeft == 8 && back.cropBottom == 12);

	// Doubling the canvas doubles positions and scale, as OBS does for its
	// own items.
	PixelTransform big = placementToPixels(p, {2048, 1536});
	CHECK(near(big.posX, 600) && near(big.posY, -80));
	CHECK(near(big.scaleX, 2.84));
	// A wider canvas keeps the height scale and keeps the item centred
	// where it was relative to the canvas centre (libobs semantics).
	PixelTransform wide = placementToPixels(p, {2048, 768});
	CHECK(near(wide.scaleX, 1.42));
	CHECK(near(wide.posX - 1024, 300 - 512));
}

static void testRememberAndRecall()
{
	MixerState state = sixChannels();
	CHECK(!recallPlacement(state, "cam").has_value());
	SourcePlacement p;
	p.fit = FitMode::Free;
	p.posX = 0.25;
	rememberPlacement(state, "cam", p);
	auto recalled = recallPlacement(state, "cam");
	CHECK(recalled && recalled->posX == 0.25 && recalled->fit == FitMode::Free);
	rememberPlacement(state, "", p);
	CHECK(state.placements.size() == 1);
}

static void testFitModes()
{
	PixelTransform base;
	base.cropTop = 10;
	PixelTransform fit = fitTransform(FitMode::Fit, {1024, 768}, base);
	CHECK(fit.boundsType == BoundsType::ScaleInner && fit.boundsX == 1024 && fit.boundsY == 768);
	CHECK(fit.posX == 0 && fit.posY == 0 && fit.alignment == kAlignTopLeft);
	CHECK(fit.cropTop == 10 && !fit.cropToBounds);
	PixelTransform fill = fitTransform(FitMode::Fill, {1024, 768}, base);
	CHECK(fill.boundsType == BoundsType::ScaleOuter && fill.cropToBounds);
	CHECK(fitTransform(FitMode::Stretch, {1024, 768}).boundsType == BoundsType::Stretch);

	// Fit placements refit to the new canvas, whatever their stored bounds.
	SourcePlacement p = placementFromPixels(fill, {1024, 768}, FitMode::Fill);
	PixelTransform refit = placementToPixels(p, {2048, 768});
	CHECK(refit.boundsX == 2048 && refit.boundsY == 768 && refit.boundsType == BoundsType::ScaleOuter);
}

static void testSaveSnapshotOverwritesByName()
{
	MixerState state = sixChannels();
	CHECK(saveSnapshot(state, {"A", {}}) == 0);
	CHECK(saveSnapshot(state, {"B", {}}) == 1);
	Snapshot again{"A", {ChannelSnapshot{}}};
	CHECK(saveSnapshot(state, again) == 0);
	CHECK(state.snapshots.size() == 2 && state.snapshots[0].channels.size() == 1);
}

static void testRecallPlanSkipsUnchangedAndMissing()
{
	auto channel = [](const char *uuid, const char *hue) {
		ChannelSnapshot c;
		c.sourceUuid = uuid;
		c.colorJson = hue;
		return c;
	};
	Snapshot current{"live", {channel("a", "{}"), channel("b", "{}"), channel("c", "{}"), channel("d", "{}")}};
	Snapshot target{"A", {channel("a", "{}"), channel("x", "{}"), channel("c", "{\"hue_shift\":90}"),
			      channel("gone", "{}")}};
	target.channels[0].blendMode = "additive";

	auto plan = snapshotRecallPlan(current, target, [](const std::string &uuid) { return uuid != "gone"; });
	CHECK(plan.size() == 3);
	CHECK(plan[0].channel == 1 && plan[0].changeBlend && !plan[0].changeSource && !plan[0].changeFx);
	CHECK(plan[1].channel == 2 && plan[1].changeSource && !plan[1].changeFx);
	CHECK(plan[2].channel == 3 && plan[2].changeFx && !plan[2].changeSource);
	// Channel 4's source was deleted: skipped, no crash.

	// Levels only count when the snapshot has them.
	Snapshot quiet = current;
	quiet.channels[0].opacity = 0.0;
	CHECK(snapshotRecallPlan(current, quiet, [](const std::string &) { return true; }).empty());
	quiet.channels[0].hasLevels = true;
	auto levels = snapshotRecallPlan(current, quiet, [](const std::string &) { return true; });
	CHECK(levels.size() == 1 && levels[0].changeLevels);

	// Clearing a channel needs no source to exist.
	Snapshot cleared = current;
	cleared.channels[1].sourceUuid.clear();
	auto clearPlan = snapshotRecallPlan(current, cleared, [](const std::string &) { return false; });
	CHECK(clearPlan.size() == 1 && clearPlan[0].channel == 2 && clearPlan[0].changeSource);

	// A key differing from the live one is an FX change; a snapshot saved
	// before channels had a key leaves the live key alone.
	Snapshot keyed = current;
	keyed.channels[0].keyJson = R"({"enabled":true})";
	CHECK(snapshotRecallPlan(keyed, current, [](const std::string &) { return true; }).empty());
	// Nor does a live channel without a key filter count as changed.
	CHECK(snapshotRecallPlan(current, keyed, [](const std::string &) { return true; }).empty());
	Snapshot otherKey = keyed;
	otherKey.channels[0].keyJson = R"({"enabled":false})";
	auto keyPlan = snapshotRecallPlan(otherKey, keyed, [](const std::string &) { return true; });
	CHECK(keyPlan.size() == 1 && keyPlan[0].channel == 1 && keyPlan[0].changeFx);
}

static void testNamesAndHints()
{
	CHECK(channelSceneName(3) == "CH 3");
	CHECK(channelFxSceneName(3) == "CH 3 FX");
	CHECK(hardwareHint(1) == "F1 / K1");
	CHECK(hardwareHint(6) == "F6 / K6");
	CHECK(hardwareHint(7) == "mouse only");
}

static void testBlendTable()
{
	CHECK(blend::find("normal") && blend::find("normal")->shaderMode == 0);
	CHECK(blend::find("multiply") && !blend::isShader("multiply"));
	CHECK(blend::isShader("overlay") && blend::isShader("luma_key"));
	CHECK(!blend::find("not-a-mode"));
	// Keys and shader ids are unique, and shader ids are 1..n in order.
	int expected = 1;
	for (int i = 0; i < blend::kModeCount; ++i) {
		for (int j = i + 1; j < blend::kModeCount; ++j) {
			CHECK(std::string_view(blend::kModes[i].key) != blend::kModes[j].key);
		}
		if (blend::kModes[i].shaderMode != 0) {
			CHECK(blend::kModes[i].shaderMode == expected++);
		}
	}
}

static void testLibraryGroups()
{
	CHECK(classifyLibrarySource("scene", SourceIcon::Unknown, true) == LibraryGroup::Scenes);
	CHECK(classifyLibrarySource("pm_clip_source", SourceIcon::Media, false) == LibraryGroup::Clips);
	CHECK(classifyLibrarySource("ffmpeg_source", SourceIcon::Media, false) == LibraryGroup::Clips);
	CHECK(classifyLibrarySource("dshow_input", SourceIcon::Camera, false) == LibraryGroup::Captures);
	CHECK(classifyLibrarySource("monitor_capture", SourceIcon::DesktopCapture, false) == LibraryGroup::Captures);
	CHECK(classifyLibrarySource("ndi_source", SourceIcon::Unknown, false) == LibraryGroup::Captures);
	CHECK(classifyLibrarySource("spout_capture", SourceIcon::Unknown, false) == LibraryGroup::Captures);
	CHECK(classifyLibrarySource("browser_source", SourceIcon::Browser, false) == LibraryGroup::Generative);
	CHECK(classifyLibrarySource("pm_milkdrop_source", SourceIcon::Unknown, false) == LibraryGroup::Generative);
	CHECK(classifyLibrarySource("shadertastic_source", SourceIcon::Custom, false) == LibraryGroup::Generative);
	CHECK(classifyLibrarySource("text_gdiplus", SourceIcon::Text, false) == LibraryGroup::Other);
	CHECK(classifyLibrarySource("color_source", SourceIcon::Color, false) == LibraryGroup::Other);
	CHECK(classifyLibrarySource("image_source", SourceIcon::Image, false) == LibraryGroup::Other);
	CHECK(std::string(libraryGroupKey(LibraryGroup::Generative)) == "generative");
}

// 0d0f744: at amount 0 noiseQuality was 0, which the shader divides by, and
// the channel went black.
static void testDistortNeverBlacksOut()
{
	for (double amount : {-10.0, 0.0, 0.5, 50.0, 100.0, 200.0}) {
		bool found = false;
		for (const DistortStrength &s : distortStrengths(amount)) {
			if (std::string(s.key) == "noiseQuality") {
				found = true;
				CHECK(s.value >= kMinNoiseQuality && s.value <= 250.0);
			}
		}
		CHECK(found);
	}
	// None at 0 apart from that, the shader's own defaults at 100.
	const auto none = distortStrengths(0.0), full = distortStrengths(100.0);
	CHECK(none[0].value == 0.0 && none[2].value == 0.0 && none[3].value == 0.0);
	CHECK(full[0].value == 0.02 && full[1].value == 250.0 && full[2].value == 0.88 && full[3].value == 1.3);
}

int main()
{
	testBlendTable();
	testAssignAndClear();
	testChannelCountKeepsExtraChannels();
	testPlacementRoundTrip();
	testRememberAndRecall();
	testFitModes();
	testSaveSnapshotOverwritesByName();
	testRecallPlanSkipsUnchangedAndMissing();
	testNamesAndHints();
	testLibraryGroups();
	testDistortNeverBlacksOut();

	if (failures) {
		std::printf("%d check(s) failed\n", failures);
		return 1;
	}
	std::printf("all mixer tests passed\n");
	return 0;
}
