// Standalone tests for the visualizer core (no OBS, no framework): the
// audio ring, preset picking and OpenDrop VJ compatible cache keys.

#include "core/visualizer.hpp"

#include <cmath>
#include <cstdio>
#include <set>
#include <vector>

using namespace pm::viz;

static int failures = 0;

static void check(bool ok, const char *expr, int line)
{
	if (!ok) {
		std::printf("visualizer-tests.cpp:%d: CHECK failed: %s\n", line, expr);
		++failures;
	}
}

#define CHECK(cond) check((cond), #cond, __LINE__)

static bool near(float a, float b)
{
	return std::fabs(a - b) < 1e-6f;
}

static void testRingReads()
{
	AudioRing ring(8);
	const float frames[4] = {1.0f, -1.0f, 2.0f, -2.0f};
	ring.writeStereo(frames, 2);
	CHECK(ring.written() == 2);
	uint64_t cursor = 0;
	float out[16] = {};
	CHECK(ring.readSince(cursor, out, 8) == 2);
	CHECK(cursor == 2);
	CHECK(near(out[0], 1.0f) && near(out[1], -1.0f));
	CHECK(near(out[2], 2.0f) && near(out[3], -2.0f));
	// Nothing new: nothing read.
	CHECK(ring.readSince(cursor, out, 8) == 0);
}

static void testRingWrapAndSkipAhead()
{
	AudioRing ring(4);
	std::vector<float> frames;
	for (int i = 0; i < 10; ++i) {
		frames.push_back((float)i);
		frames.push_back((float)-i);
	}
	uint64_t cursor = 0;
	ring.writeStereo(frames.data(), 3); // 0 1 2
	float out[16] = {};
	CHECK(ring.readSince(cursor, out, 16) == 3);

	// Ten more frames than the ring holds: the reader gets the newest four.
	ring.writeStereo(frames.data(), 10);
	CHECK(ring.written() == 3 + 4); // only what fits is counted as written
	CHECK(ring.readSince(cursor, out, 16) == 4);
	CHECK(near(out[0], 6.0f) && near(out[6], 9.0f) && near(out[7], -9.0f));

	// maxFrames below what's waiting: the newest maxFrames.
	ring.writeStereo(frames.data(), 3); // 0 1 2
	CHECK(ring.readSince(cursor, out, 2) == 2);
	CHECK(near(out[0], 1.0f) && near(out[2], 2.0f));

	// A cursor from the future (a replaced ring) starts over.
	cursor = 1000;
	CHECK(ring.readSince(cursor, out, 2) == 0);
	CHECK(cursor == ring.written());
}

static void testPickerSequential()
{
	PresetPicker picker;
	picker.setPresets({"a", "b", "c", "d"});
	CHECK(picker.next(-1) == 0);
	CHECK(picker.next(0) == 1);
	CHECK(picker.next(3) == 0);
	CHECK(picker.previous(0) == 3);

	picker.block("b");
	CHECK(picker.next(0) == 2);
	CHECK(picker.previous(2) == 0);
	CHECK(picker.indexOf("c") == 2);
	CHECK(picker.indexOf("z") == -1);

	picker.setBlocked({"a", "b", "c", "d"});
	CHECK(picker.next(0) == -1);
	CHECK(picker.previous(0) == -1);

	PresetPicker empty;
	CHECK(empty.next(-1) == -1);
}

static void testPickerShuffle()
{
	PresetPicker picker;
	picker.setPresets({"a", "b", "c", "d", "e"});
	picker.setOrder(PresetPicker::Order::Shuffle);
	picker.setSeed(42);
	picker.block("c");
	std::set<int> seen;
	int current = -1;
	for (int i = 0; i < 200; ++i) {
		const int next = picker.next(current);
		CHECK(next >= 0 && next < 5);
		CHECK(next != current);
		CHECK(next != 2);
		seen.insert(next);
		current = next;
	}
	CHECK(seen.size() == 4);

	// One preset left: it stays.
	picker.setBlocked({"a", "b", "c", "d"});
	CHECK(picker.next(4) == 4);
	CHECK(picker.next(0) == 4);
}

static void testPresetPathKey()
{
	CHECK(presetPathKey("D:\\projectM\\a b\\x.milk") == presetPathKey("D:/projectM/a b/x.milk"));
#ifdef _WIN32
	CHECK(presetPathKey("D:/projectM/X.milk") == "D:/PROJECTM/X.MILK");
	CHECK(presetPathKey("d:/projectm/x.milk") == presetPathKey("D:\\PROJECTM\\X.MILK"));
#else
	CHECK(presetPathKey("/presets/X.milk") == "/presets/X.milk");
#endif
#ifdef _WIN32
	// Every letter, not just A-Z: \u00e9 (UTF-8 c3 a9) is \u00c9 (c3 89).
	CHECK(presetPathKey("D:/Pr\xc3\xa9sets/\xc3\xbc.milk") == "D:/PR\xc3\x89SETS/\xc3\x9c.MILK");
	CHECK(presetPathKey("D:/Pr\xc3\xa9sets") == presetPathKey("d:/PR\xc3\x89SETS"));
	// As NTFS compares (checked on a real volume): \u03c3 and \u03a3 name one
	// file, the final \u03c2 another.
	CHECK(presetPathKey("/\xcf\x83.milk") == presetPathKey("/\xce\xa3.milk"));
	CHECK(presetPathKey("/\xcf\x83.milk") != presetPathKey("/\xcf\x82.milk"));
#else
	CHECK(presetPathKey("/\xc3\x89t\xc3\xa9.milk") == "/\xc3\x89t\xc3\xa9.milk");
#endif
}

static void testLabelFilter()
{
	using Labels = std::vector<std::string>;
	const std::set<std::string> none, strobe{"Strobe"}, classic{"Classic"}, both{"Strobe", "Classic"};
	CHECK(labelsPass(Labels{}, none, none));
	CHECK(labelsPass(Labels{"Strobe"}, none, none));
	CHECK(!labelsPass(Labels{"Strobe"}, strobe, none));
	CHECK(!labelsPass(Labels{"Gimmick", "Strobe"}, strobe, none));
	CHECK(labelsPass(Labels{"Gimmick"}, strobe, none));
	// Show only: at least one of them.
	CHECK(!labelsPass(Labels{}, none, classic));
	CHECK(!labelsPass(Labels{"Gimmick"}, none, classic));
	CHECK(labelsPass(Labels{"Gimmick", "Classic"}, none, classic));
	CHECK(labelsPass(Labels{"Strobe"}, none, both));
	// Hidden wins over shown.
	CHECK(!labelsPass(Labels{"Classic", "Strobe"}, strobe, classic));
}

static void testPickerSkipsBlocked()
{
	// What a source does with presets whose label is hidden: never picked,
	// in either direction, until they are unblocked again.
	PresetPicker picker;
	picker.setPresets({"a", "b", "c", "d"});
	picker.setBlocked({"b", "c"});
	CHECK(picker.next(0) == 3);
	CHECK(picker.previous(3) == 0);
	picker.setBlocked({});
	CHECK(picker.next(0) == 1);
}

static void testCacheKeys()
{
	// FNV-1a reference values.
	CHECK(cache::fnv1a64("") == 0xcbf29ce484222325ull);
	CHECK(cache::fnv1a64("a") == 0xaf63dc4c8601ec8cull);

	// A key OpenDrop VJ 0.2 wrote (its cache on a Windows machine, preset
	// folder D:\projectM\presets).
	CHECK(cache::fileStem("presets-cream-of-the-crop\\Dancer\\Blobby\\LuxXx - disconuggets bleeding color") ==
	      "adf25d465110a56a");

	CHECK(cache::presetName("milkdrop2\\Flexi - supersonic.milk") == "milkdrop2\\Flexi - supersonic");
	CHECK(cache::presetName("x/Y.MILK") == "x/Y");
	CHECK(cache::presetName("x/y.prjm") == "x/y.prjm");
	CHECK(cache::presetName(".milk") == "");
}

static void testSyntheticPcm()
{
	const std::vector<float> pcm = cache::syntheticPcm();
	CHECK(pcm.size() == 960);
	// OpenDrop VJ's synthetic_pcm, first values.
	CHECK(near(pcm[0], 0.7195883f));
	CHECK(near(pcm[1], -0.21139735f));
	CHECK(near(pcm[2], -0.03882426f));
	bool inRange = true;
	for (float v : pcm) {
		inRange = inRange && v >= -1.0f && v <= 1.0f;
	}
	CHECK(inRange);
	CHECK(cache::syntheticPcm() == pcm);
}

static void testScanVerdict()
{
	CHECK(cache::scanVerdict(false, 0, 0) == cache::ScanVerdict::Failed);
	CHECK(cache::scanVerdict(true, 0.0, 0.0) == cache::ScanVerdict::Black);
	CHECK(cache::scanVerdict(true, 2.99, 50.0) == cache::ScanVerdict::Black);
	CHECK(cache::scanVerdict(true, 100.0, 0.5) == cache::ScanVerdict::Frozen);
	CHECK(cache::scanVerdict(true, 84.2, 11.78) == cache::ScanVerdict::Good);
}

static void testFlipRows()
{
	uint8_t pixels[6] = {1, 2, 3, 4, 5, 6}; // 3 rows of 2 bytes
	cache::flipRows(pixels, 2, 3);
	CHECK(pixels[0] == 5 && pixels[1] == 6 && pixels[2] == 3 && pixels[4] == 1);
	uint8_t one[2] = {7, 8};
	cache::flipRows(one, 2, 1);
	CHECK(one[0] == 7);
	cache::flipRows(nullptr, 2, 0);
}

static void testKnownProjectMBug()
{
	CHECK(knownProjectMBug("").empty());
	CHECK(knownProjectMBug("[preset00]\nwarp_1=`shader_body { ret = 0; }\n").empty());
	const std::string ok(255, 'a'), bad(256, 'b');
	CHECK(knownProjectMBug("comp_1=`float " + ok + " = 1;\n").empty());
	CHECK(!knownProjectMBug("comp_1=`float " + bad + " = 1;\r\n").empty());
	CHECK(!knownProjectMBug("warp_3=`" + bad).empty()); // last line, no newline
	// Only shader code counts; digits don't start an identifier.
	CHECK(knownProjectMBug("per_frame_1=" + bad + "=1;\n").empty());
	CHECK(knownProjectMBug("comp_1=`" + std::string(300, '7') + "\n").empty());
	CHECK(!knownProjectMBug("comp_1=`_" + std::string(300, '7') + "\n").empty());
}

int main()
{
	testRingReads();
	testRingWrapAndSkipAhead();
	testPickerSequential();
	testPickerShuffle();
	testCacheKeys();
	testPresetPathKey();
	testLabelFilter();
	testPickerSkipsBlocked();
	testSyntheticPcm();
	testScanVerdict();
	testFlipRows();
	testKnownProjectMBug();
	if (failures) {
		std::printf("%d check(s) failed\n", failures);
		return 1;
	}
	std::printf("visualizer-tests: all passed\n");
	return 0;
}
