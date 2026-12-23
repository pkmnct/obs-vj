// Standalone tests for input conditioning (no OBS, no framework): channel
// pairs, mono/stereo modes, gain, the visual offset, the raw stereo ring,
// meter ballistics and feed keys.

#include "core/audio-input.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace pm::audio;

static int failures = 0;

static void check(bool ok, const char *expr, int line)
{
	if (!ok) {
		std::printf("audio-input-tests.cpp:%d: CHECK failed: %s\n", line, expr);
		++failures;
	}
}

#define CHECK(cond) check((cond), #cond, __LINE__)
#define NEAR(a, b, tol) check(std::abs((a) - (b)) <= (tol), #a " ~ " #b, __LINE__)

// Planar test audio: channel c holds the constant value c + 1 (so 1, 2,
// 3, ...) scaled by `scale`.
struct Planar {
	std::vector<std::vector<float>> data;
	std::vector<const float *> planes;
	Planar(size_t channels, size_t frames, float scale = 0.1f)
	{
		data.resize(channels);
		for (size_t c = 0; c < channels; ++c) {
			data[c].assign(frames, scale * (float)(c + 1));
			planes.push_back(data[c].data());
		}
	}
};

static void testPairs()
{
	PairPick p = pickPair(2, 0);
	CHECK(p.available && !p.all && p.left == 0 && p.right == 1);
	p = pickPair(2, 1);
	CHECK(!p.available && p.left == 0 && p.right == 1); // falls back to 1/2
	p = pickPair(4, 1);
	CHECK(p.available && p.left == 2 && p.right == 3);
	p = pickPair(3, 1);
	CHECK(p.available && p.left == 2 && p.right == 2); // the odd channel on both sides
	p = pickPair(1, 0);
	CHECK(p.available && p.left == 0 && p.right == 0);
	p = pickPair(1, 1);
	CHECK(!p.available);
	p = pickPair(6, kAllChannels);
	CHECK(p.all && p.available);
	CHECK(channelPairLabel(0) == "1/2");
	CHECK(channelPairLabel(1) == "3/4");
	CHECK(channelPairLabel(kAllChannels) == "All channels");
}

static void testCondition()
{
	const size_t n = 64;
	std::vector<float> l(n), r(n), m(n);

	// Stereo, pair 3/4 of a four-channel input: 0.3 and 0.4.
	Planar quad(4, n);
	InputConfig config;
	config.channelPair = 1;
	BlockLevels lv = condition(quad.planes.data(), 4, n, config, l.data(), r.data(), m.data());
	NEAR(l[0], 0.3f, 1e-6f);
	NEAR(r[5], 0.4f, 1e-6f);
	NEAR(m[9], 0.35f, 1e-6f);
	NEAR(lv.peakLeft, 0.3f, 1e-6f);
	NEAR(lv.rmsRight, 0.4f, 1e-6f);

	// All channels: evens (0.1, 0.3) left, odds (0.2, 0.4) right.
	config.channelPair = kAllChannels;
	condition(quad.planes.data(), 4, n, config, l.data(), r.data(), m.data());
	NEAR(l[0], 0.2f, 1e-6f);
	NEAR(r[0], 0.3f, 1e-6f);

	// Mono sums; left / right only copy one side.
	Planar stereo(2, n);
	config = {};
	config.mode = ChannelMode::Mono;
	condition(stereo.planes.data(), 2, n, config, l.data(), r.data(), m.data());
	NEAR(l[0], 0.15f, 1e-6f);
	NEAR(r[0], 0.15f, 1e-6f);
	config.mode = ChannelMode::Left;
	condition(stereo.planes.data(), 2, n, config, l.data(), r.data(), m.data());
	NEAR(l[0], 0.1f, 1e-6f);
	NEAR(r[0], 0.1f, 1e-6f);
	NEAR(m[0], 0.1f, 1e-6f); // one cable in input 1: not halved
	config.mode = ChannelMode::Right;
	condition(stereo.planes.data(), 2, n, config, l.data(), r.data(), m.data());
	NEAR(l[0], 0.2f, 1e-6f);

	// Gain: +6.02 dB doubles.
	config = {};
	config.gainDb = 20.0 * std::log10(2.0);
	lv = condition(stereo.planes.data(), 2, n, config, l.data(), r.data(), nullptr);
	NEAR(l[0], 0.2f, 1e-5f);
	NEAR(lv.peakRight, 0.4f, 1e-5f);

	// A missing plane is silence; a mono input goes to both sides.
	const float *gap[2] = {stereo.planes[0], nullptr};
	condition(gap, 2, n, InputConfig{}, l.data(), r.data(), m.data());
	NEAR(l[0], 0.1f, 1e-6f);
	NEAR(r[0], 0.1f, 1e-6f); // the right copies the left rather than go silent
	Planar one(1, n);
	condition(one.planes.data(), 1, n, InputConfig{}, l.data(), r.data(), m.data());
	NEAR(r[0], 0.1f, 1e-6f);

	// Nothing to do.
	lv = condition(stereo.planes.data(), 2, 0, InputConfig{}, nullptr, nullptr, nullptr);
	CHECK(lv.peakLeft == 0.0f);
}

static void testConfig()
{
	InputConfig c;
	c.gainDb = 99.0;
	c.offsetMs = -9999.0;
	c.channelPair = 17;
	c = clamped(c);
	CHECK(c.gainDb == kMaxGainDb);
	CHECK(c.offsetMs == kMinOffsetMs);
	CHECK(c.channelPair == kAllChannels);
	c.gainDb = NAN;
	CHECK(clamped(c).gainDb == 0.0);
	CHECK(channelModeFromKey("mono") == ChannelMode::Mono);
	CHECK(channelModeFromKey("left") == ChannelMode::Left);
	CHECK(channelModeFromKey(nullptr) == ChannelMode::Stereo);
	CHECK(channelModeFromKey("bogus") == ChannelMode::Stereo);
	for (ChannelMode mode : {ChannelMode::Stereo, ChannelMode::Mono, ChannelMode::Left, ChannelMode::Right}) {
		CHECK(channelModeFromKey(channelModeKey(mode)) == mode);
	}
	NEAR(dbToGain(0.0), 1.0, 1e-12);
	NEAR(gainToDb(0.5), -6.0206, 1e-3);
	CHECK(gainToDb(0.0) == -60.0);
	CHECK(gainToDb(1e-9) == -60.0);
}

static void testOffset()
{
	CHECK(holdBackItems(100.0, 0.01) == 10);
	CHECK(holdBackItems(-100.0, 0.01) == 0); // nothing can run ahead
	CHECK(holdBackItems(0.0, 0.01) == 0);
	CHECK(holdBackItems(50.0, 1.0 / 48000.0) == 2400);
	CHECK(holdBackItems(50.0, 0.0) == 0);
	CHECK(beatShiftNs(40.0) == 40'000'000);
	CHECK(beatShiftNs(-25.0) == -25'000'000);
	CHECK(beatShiftNs(NAN) == 0);
}

static void testRing()
{
	StereoRing ring(8);
	std::vector<float> out(64);
	uint64_t cursor = 0;
	CHECK(ring.readSince(cursor, out.data(), 16) == 0);

	const float l1[3] = {1, 2, 3}, r1[3] = {-1, -2, -3};
	ring.write(l1, r1, 3);
	CHECK(ring.written() == 3);
	CHECK(ring.readSince(cursor, out.data(), 16) == 3);
	CHECK(out[0] == 1 && out[1] == -1 && out[4] == 3 && out[5] == -3);
	CHECK(cursor == 3);
	CHECK(ring.readSince(cursor, out.data(), 16) == 0);

	// Held back: the newest two wait.
	const float l2[4] = {4, 5, 6, 7};
	ring.write(l2, nullptr, 4); // a null right copies the left
	CHECK(ring.readSince(cursor, out.data(), 16, 2) == 2);
	CHECK(out[0] == 4 && out[1] == 4 && out[2] == 5);
	CHECK(cursor == 5);
	CHECK(ring.readSince(cursor, out.data(), 16, 2) == 0);
	CHECK(ring.readSince(cursor, out.data(), 16) == 2);
	CHECK(out[0] == 6 && out[2] == 7);

	// A reader that fell behind skips to the newest it can take.
	const float l3[10] = {10, 11, 12, 13, 14, 15, 16, 17, 18, 19};
	ring.write(l3, l3, 10); // more than the ring holds: the oldest go
	CHECK(ring.written() == 17);
	uint64_t slow = 1;
	CHECK(ring.readSince(slow, out.data(), 16) == 8); // only the ring's eight
	CHECK(out[0] == 12 && out[14] == 19);
	uint64_t fresh = 0;
	CHECK(ring.readSince(fresh, out.data(), 3) == 3); // a new reader gets the latest
	CHECK(out[0] == 17 && out[4] == 19);
	CHECK(fresh == 17);
	// A hold-back larger than the ring is capped.
	uint64_t held = 0;
	CHECK(ring.readSince(held, out.data(), 16, 100) == 1);
	CHECK(out[0] == 12);

	// A growing hold-back pauses the reader; nothing is played twice.
	uint64_t live = 17;
	CHECK(ring.readSince(live, out.data(), 16, 4) == 0);
	CHECK(live == 17);
	const float l4[5] = {20, 21, 22, 23, 24};
	ring.write(l4, l4, 5); // written 22: head 18
	CHECK(ring.readSince(live, out.data(), 16, 4) == 1);
	CHECK(out[0] == 20); // frame 17: the next one, not a repeat
	CHECK(live == 18);

	// A cursor from somewhere else starts again from the latest.
	uint64_t stray = 1000;
	CHECK(ring.readSince(stray, out.data(), 2) == 2);
	CHECK(out[2] == 24 && stray == 22);
}

static void testReadWindow()
{
	using pm::audio::nextReadWindow;
	using pm::audio::ReadState;
	ReadState state;

	// A new reader gets the latest visible frame only.
	uint64_t cursor = 0;
	auto w = nextReadWindow(cursor, 10, 0, 128, state);
	CHECK(w.first == 10 && w.last == 10 && cursor == 10);
	w = nextReadWindow(cursor, 13, 0, 128, state);
	CHECK(w.first == 11 && w.last == 13 && cursor == 13);

	// The hold-back grows: a pause, then on from the next frame.
	w = nextReadWindow(cursor, 14, 3, 128, state);
	CHECK(w.empty() && cursor == 13);
	w = nextReadWindow(cursor, 16, 3, 128, state);
	CHECK(w.empty() && cursor == 13);
	w = nextReadWindow(cursor, 17, 3, 128, state);
	CHECK(w.first == 14 && w.last == 14 && cursor == 14);

	// It drops: skip to the latest, not every held-back frame at once.
	w = nextReadWindow(cursor, 18, 0, 128, state);
	CHECK(w.first == 18 && w.last == 18 && cursor == 18);
	// Another reader of the same ring, still behind, skips too.
	uint64_t other = 12;
	w = nextReadWindow(other, 18, 0, 128, state);
	CHECK(w.first == 18 && w.last == 18);
	// And then reading carries on normally.
	w = nextReadWindow(cursor, 20, 0, 128, state);
	CHECK(w.first == 19 && w.last == 20);

	// A reader more than a ring behind gets what is kept.
	ReadState fresh;
	uint64_t lagging = 5;
	w = nextReadWindow(lagging, 300, 0, 128, fresh);
	CHECK(w.first == 173 && w.last == 300 && lagging == 300);

	// A cursor from another ring starts again from the latest.
	uint64_t stray = 1000;
	w = nextReadWindow(stray, 300, 0, 128, fresh);
	CHECK(w.first == 300 && w.last == 300 && stray == 300);

	// Nothing yet.
	ReadState none;
	uint64_t early = 0;
	CHECK(nextReadWindow(early, 2, 5, 128, none).empty() && early == 0);
}

static void testMeter()
{
	MeterBallistics m;
	CHECK(m.peakDb() == MeterBallistics::kFloorDb);
	m.update(0.5, 0.25, 1.0 / 30);
	NEAR(m.peakDb(), -6.02, 0.01);
	NEAR(m.holdDb(), -6.02, 0.01);
	CHECK(!m.clipped());
	// Falls at 24 dB/s; the hold stays put for its hold time.
	m.update(0.0, 0.0, 0.5);
	NEAR(m.peakDb(), -18.02, 0.01);
	NEAR(m.holdDb(), -6.02, 0.01);
	m.update(0.0, 0.0, 1.1);
	CHECK(m.holdDb() < -6.5);
	// Silence settles on the floor.
	for (int i = 0; i < 100; ++i) {
		m.update(0.0, 0.0, 0.1);
	}
	CHECK(m.peakDb() == MeterBallistics::kFloorDb);
	// Clipping lights up and stays for the hold time.
	m.update(1.2, 0.8, 0.03);
	CHECK(m.clipped());
	m.update(0.1, 0.1, 1.0);
	CHECK(m.clipped());
	m.update(0.1, 0.1, 1.0);
	CHECK(!m.clipped());
}

static void testKeys()
{
	FeedKey k = parseFeedKey("");
	CHECK(k.kind == KeyKind::Mix && k.mixIndex == 0);
	k = parseFeedKey("mix:3");
	CHECK(k.kind == KeyKind::Mix && k.mixIndex == 2);
	k = parseFeedKey("mix:99");
	CHECK(k.kind == KeyKind::Mix && k.mixIndex == kMaxMixTracks - 1);
	CHECK(mixKey(1).empty());
	CHECK(mixKey(4) == "mix:4");
	CHECK(parseFeedKey(mixKey(4)).mixIndex == 3);
	k = parseFeedKey("line:{0.0.1.00000000}.{abc}");
	CHECK(k.kind == KeyKind::LineIn && k.id == "{0.0.1.00000000}.{abc}");
	CHECK(lineInKey("") == "line:default");
	CHECK(parseFeedKey("line:").id == "default");
	CHECK(parseFeedKey(lineInKey("AppleUSBAudioEngine:X:Y")).id == "AppleUSBAudioEngine:X:Y");
	k = parseFeedKey("4c5e0f5c-1d0b-4a0e-9f43-1a2b3c4d5e6f");
	CHECK(k.kind == KeyKind::Source && k.id == "4c5e0f5c-1d0b-4a0e-9f43-1a2b3c4d5e6f");

	// CoreAudio's per-device channel map settings.
	CHECK(coreAudioChannelSetting("AppleUSBAudioEngine:Pioneer:DJM-900NXS2:1410000:1", 1) ==
	      "output-AppleUSBAudioEngine_Pioneer_DJM_900NXS2_1410000_1-1");
	CHECK(coreAudioChannelSetting("a.b/c", 2) == "output-abc-2");
	// Only the last 64 characters count.
	const std::string longUid(70, 'x');
	CHECK(coreAudioChannelSetting(longUid, 1) == "output-" + std::string(64, 'x') + "-1");
}

// MilkDrop's list once left out input devices, and "" means None there but
// the master mix to a feed: every choice must survive being saved, and what
// earlier versions saved must still mean the same input.
static void testVisualizerKeys()
{
	const std::string uuid = "4c5e0f5c-1d0b-4a0e-9f43-1a2b3c4d5e6f";
	// Saved by 0.1.0-beta.1.
	CHECK(!feedKeyFromVisualizer("").has_value());
	CHECK(feedKeyFromVisualizer("mix:1") == std::string());
	CHECK(feedKeyFromVisualizer("mix:4") == std::string("mix:4"));
	CHECK(feedKeyFromVisualizer("source:" + uuid) == uuid);
	CHECK(!feedKeyFromVisualizer("source:").has_value());

	// Everything a picker offers is saved as something else than None, in
	// the form the earlier versions used, and comes back as the same feed.
	CHECK(visualizerKeyFromFeed("") == "mix:1");
	CHECK(visualizerKeyFromFeed("mix:1") == "mix:1");
	CHECK(visualizerKeyFromFeed(uuid) == "source:" + uuid);
	for (const std::string &key : {std::string(), mixKey(2), mixKey(6), uuid, lineInKey("default"),
				       lineInKey("{0.0.1.00000000}.{abc}"), lineInKey("AppleUSBAudioEngine:X:Y")}) {
		const std::string saved = visualizerKeyFromFeed(key);
		CHECK(!saved.empty());
		CHECK(feedKeyFromVisualizer(saved) == key);
	}
	CHECK(parseFeedKey(*feedKeyFromVisualizer("line:{0.0.1.00000000}.{abc}")).kind == KeyKind::LineIn);
}

int main()
{
	testPairs();
	testCondition();
	testConfig();
	testOffset();
	testRing();
	testReadWindow();
	testMeter();
	testKeys();
	testVisualizerKeys();
	if (failures) {
		std::printf("%d check(s) failed\n", failures);
		return 1;
	}
	std::printf("audio-input-tests: all passed\n");
	return 0;
}
