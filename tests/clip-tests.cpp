// Standalone tests for the clip core: playhead and analysis (no OBS, no
// framework).

#include "core/clip.hpp"
#include "core/clip-analysis.hpp"

#include <cmath>
#include <cstdio>
#include <numbers>
#include <vector>

using namespace pm::clip;
using pm::tempo::Snapshot;

static int failures = 0;

static void check(bool ok, const char *expr, int line)
{
	if (!ok) {
		std::printf("clip-tests.cpp:%d: CHECK failed: %s\n", line, expr);
		++failures;
	}
}

#define CHECK(cond) check((cond), #cond, __LINE__)

static bool near(double a, double b, double eps = 1e-6)
{
	return std::abs(a - b) < eps;
}

static Snapshot at(double beat, double bpm = 120.0)
{
	Snapshot s;
	s.beat = beat;
	s.bpm = bpm;
	return s;
}

static void testKeys()
{
	for (int i = 0; i < kModeCount; ++i) {
		CHECK(modeFromKey(modeKey((Mode)i)) == (Mode)i);
	}
	for (int i = 0; i < kQuantizeCount; ++i) {
		CHECK(quantizeFromKey(quantizeKey((Quantize)i)) == (Quantize)i);
	}
	CHECK(!modeFromKey("nope"));
	CHECK(near(quantizeBeats(Quantize::Off, 8, 4), 0.0));
	CHECK(near(quantizeBeats(Quantize::Beat, 8, 4), 1.0));
	CHECK(near(quantizeBeats(Quantize::Bar, 8, 3), 3.0));
	CHECK(near(quantizeBeats(Quantize::Beats, 8, 4), 8.0));
	CHECK(near(quantizeBeats(Quantize::Beats, 0, 4), 1.0));
}

static void testSpec()
{
	Settings s;
	s.bpm = 43.1;
	s.multiplier = 3.0; // the prototype's Flower clip
	CHECK(near(effectiveBpm(s), 129.3));
	s.multiplier = 0.0;
	CHECK(near(effectiveBpm(s), 0.0));

	s.bpm = 60.0;
	s.multiplier = 2.0;
	s.loopStart = 2.0;
	s.loopEnd = 0.0; // to the end
	s.downbeat = 0.5; // outside the loop: its start instead
	pm::tempo::LoopSpec spec = loopSpec(s, 10.0);
	CHECK(near(spec.clipBpm, 120.0));
	CHECK(near(spec.downbeat, 2.0));
	CHECK(near(pm::tempo::loopBeats(spec), 16.0));
	s.downbeat = 3.0;
	CHECK(near(loopSpec(s, 10.0).downbeat, 3.0));

	CHECK(near(wrap(10.5, 2.0, 10.0), 2.5));
	CHECK(near(wrap(1.0, 2.0, 10.0), 9.0));
	CHECK(frameAt(0.0, 30.0) == 0);
	CHECK(frameAt(1.0, 30.0) == 30);
	CHECK(frameAt(29.0 / 30.0, 30.0) == 29);
	CHECK(frameAt(0.0499, 30.0) == 1);
}

// Beat lock: the frame shown follows from the beat alone.
static void testBeatLock()
{
	Settings s;
	s.bpm = 120.0; // 8 s loop = 16 beats
	s.loopEnd = 8.0;
	s.downbeat = 1.0;
	Playhead p;
	p.configure(s, 12.0);
	CHECK(p.mode() == Mode::BeatLock);

	// Launched at beat 13.3 with bar quantize: starts on beat 16.
	const double launch = pm::tempo::nextBoundary(13.3, quantizeBeats(Quantize::Bar, 0, 4));
	CHECK(near(launch, 16.0));
	p.launch(13.3, launch);
	CHECK(p.state() == State::Waiting);
	CHECK(near(p.update(at(14.0), 0.016), 1.0)); // holds the downbeat
	CHECK(p.state() == State::Waiting);

	constexpr double fps = 30.0;
	CHECK(frameAt(p.update(at(16.0), 0.016), fps) == 30); // downbeat frame
	CHECK(p.state() == State::Playing);
	CHECK(frameAt(p.update(at(21.5), 0.016), fps) == 30 + 82); // 5.5 beats = 2.75 s
	CHECK(near(p.speed(), 1.0));
	// 15.5 beats in: 1 + 7.75 s wraps to 0.75 s.
	CHECK(frameAt(p.update(at(31.5), 0.016), fps) == 22);
	CHECK(frameAt(p.update(at(32.0), 0.016), fps) == 30); // next loop: downbeat again

	// Faster clock: same beat, same frame; the media just runs faster.
	CHECK(frameAt(p.update(at(37.5, 150.0), 0.016), fps) == 30 + 82);
	CHECK(near(p.speed(), 1.25));

	// Seek: the lock carries on from the new phase.
	p.seek(5.0, 40.0);
	CHECK(near(p.update(at(40.0), 0.0), 5.0));
	CHECK(near(p.update(at(42.0), 0.0), 6.0));
	// Jump a bar: 4 beats = 2 s.
	p.jump(4.0, 42.0);
	CHECK(near(p.update(at(42.0), 0.0), 0.0)); // 8 s wraps to the loop start

	// Pause freezes; resume re-locks.
	const double frozen = p.update(at(43.0), 0.0);
	p.setPaused(true);
	CHECK(near(p.update(at(45.0), 0.5), frozen));
	CHECK(p.state() == State::Paused);
	p.setPaused(false);
	CHECK(near(p.update(at(45.0), 0.0), frozen + 1.0));

	// Loop off: one pass, then holds the frame before the downbeat.
	s.loop = false;
	p.configure(s, 12.0);
	p.launch(0.0, 0.0);
	CHECK(near(p.update(at(15.0), 0.0), 0.5));
	p.update(at(16.0), 0.0);
	CHECK(p.state() == State::Ended);
	CHECK(frameAt(p.time(), fps) == 29);

	// No tempo: plays free.
	s.bpm = 0.0;
	p.configure(s, 12.0);
	CHECK(p.mode() == Mode::Free);
}

static void testFree()
{
	Settings s;
	s.mode = Mode::Free;
	s.loopStart = 1.0;
	s.loopEnd = 5.0;
	Playhead p;
	p.configure(s, 10.0);
	p.launch(0.0, 0.0);
	CHECK(near(p.update(at(0.0), 0.0), 1.0));
	CHECK(near(p.update(at(2.0), 1.0), 2.0));
	CHECK(near(p.update(at(9.0), 3.5), 1.5)); // wrapped
	CHECK(near(p.speed(), 1.0));

	// Quantized: waits, then counts only the time since the launch beat.
	p.launch(3.5, 4.0);
	CHECK(near(p.update(at(3.9), 0.2), 1.0));
	CHECK(near(p.update(at(4.5), 0.3), 1.25)); // 0.5 beats at 120 = 0.25 s

	// Loop off ends at the loop end.
	s.loop = false;
	p.configure(s, 10.0);
	p.update(at(20.0), 10.0);
	CHECK(p.state() == State::Ended);
	CHECK(near(p.time(), 5.0, 1e-3));

	p.stop();
	CHECK(p.state() == State::Stopped);
	CHECK(near(p.update(at(30.0), 1.0), 1.0));
}

static void testSpeedFollow()
{
	Settings s;
	s.mode = Mode::SpeedFollow;
	s.bpm = 60.0;
	Playhead p;
	p.configure(s, 100.0);
	p.launch(0.0, 0.0);
	CHECK(near(p.update(at(0.0, 120.0), 0.5), 1.0)); // starts at the target speed: 2x
	CHECK(near(p.speed(), 2.0));

	// The clock slows to 60: the speed eases down, the position never jumps.
	double last = p.time();
	const double eased = p.update(at(1.0, 60.0), Playhead::kSpeedSmoothing);
	CHECK(eased > last);
	CHECK(p.speed() < 2.0 && p.speed() > 1.0);
	CHECK(near(p.speed(), 2.0 - (1.0 - std::exp(-1.0))));
	for (int i = 0; i < 200; ++i) {
		last = p.time();
		p.update(at(1.0, 60.0), 0.016);
		CHECK(p.time() > last);
	}
	CHECK(near(p.speed(), 1.0, 1e-3));

	// The multiplier is a tempo correction: 60 x 2 = 120 plays at 1x.
	s.multiplier = 2.0;
	p.configure(s, 100.0);
	for (int i = 0; i < 200; ++i) {
		p.update(at(1.0, 120.0), 0.016);
	}
	CHECK(near(p.speed(), 1.0, 1e-3));
}

// --- Analysis ----------------------------------------------------------------

static void testFeatures()
{
	constexpr int w = 8, h = 4;
	std::vector<uint8_t> gray(w * h * 3, 128);
	Features f = frameFeatures(gray.data(), w, h, w * 3);
	CHECK(near(f[8], 1.0)); // brightness bin 128 * 16 / 256
	CHECK(near(f[kHistogramBins], 1.0)); // hue 0 (grey)
	CHECK(near(f[2 * kHistogramBins], 1.0)); // no saturation
	CHECK(near(f[3 * kHistogramBins], 0.0)); // no edges
	CHECK(near(f[3 * kHistogramBins + 1], 128.0 / 255.0, 1e-6));
	CHECK(near(f[3 * kHistogramBins + 2], 0.0));

	std::vector<uint8_t> blue(w * h * 3, 0);
	for (int i = 0; i < w * h; ++i) {
		blue[(size_t)i * 3 + 2] = 255;
	}
	f = frameFeatures(blue.data(), w, h, w * 3);
	CHECK(near(f[kHistogramBins + 10], 1.0)); // 240 degrees
	CHECK(near(f[3 * kHistogramBins - 1], 1.0)); // fully saturated

	// Half black, half white: an edge down the middle.
	std::vector<uint8_t> split(w * h * 3, 0);
	for (int y = 0; y < h; ++y) {
		for (int x = w / 2; x < w; ++x) {
			for (int c = 0; c < 3; ++c) {
				split[((size_t)y * w + x) * 3 + c] = 255;
			}
		}
	}
	f = frameFeatures(split.data(), w, h, w * 3);
	CHECK(near(f[3 * kHistogramBins], 3.0 / (w * h))); // 3 rows of 4 have an x neighbour
	CHECK(f[3 * kHistogramBins + 2] > 0.2f);
	CHECK(featureDistance(f, f) == 0.0);
}

// Frames with a step in one feature at each pulse frame: the change signal
// has a peak exactly there.
static std::vector<Features> pulses(int count, double period, double offset, int accentEvery = 0,
				    int accentBeat = 0)
{
	std::vector<Features> frames((size_t)count);
	double level = 0.0;
	int beat = 0;
	double next = offset;
	for (int i = 0; i < count; ++i) {
		if (i == (int)std::lround(next)) {
			const bool accent = accentEvery > 0 && beat % accentEvery == accentBeat;
			level += accent ? 3.0 : 1.0;
			++beat;
			next = offset + beat * period;
		}
		frames[(size_t)i][0] = (float)level;
		// A little texture so the signal is never flat.
		frames[(size_t)i][1] = (float)(0.01 * std::sin(i * 1.7));
	}
	return frames;
}

static void testTempo()
{
	// 120 BPM at 30 frames per second: a beat every 15 frames.
	TempoEstimate t = detectTempo(changeSignal(pulses(300, 15.0, 3.0)), 30.0);
	CHECK(near(t.bpm, 120.0, 0.5));
	CHECK(t.confidence > 0.5);

	// 128 BPM: 14.0625 frames, not a whole number.
	t = detectTempo(changeSignal(pulses(400, 30.0 * 60.0 / 128.0, 2.0)), 30.0);
	CHECK(near(t.bpm, 128.0, 1.0));

	// Accents on every 4th beat must not halve the tempo.
	t = detectTempo(changeSignal(pulses(400, 15.0, 0.0, 4, 0)), 30.0);
	CHECK(near(t.bpm, 120.0, 0.5));

	// Nothing periodic: no tempo.
	std::vector<Features> flat(100);
	CHECK(detectTempo(changeSignal(flat), 30.0).bpm == 0.0);
}

static void testDownbeat()
{
	// Beats at frames 5, 20, 35, ...; the accent is on the third beat
	// (frame 35), so the bar starts there.
	const std::vector<double> change = changeSignal(pulses(300, 15.0, 5.0, 4, 2));
	CHECK(near(detectDownbeat(change, 30.0, 120.0), 35.0 / 30.0, 0.02));
	// No accents: the first beat.
	CHECK(near(detectDownbeat(changeSignal(pulses(300, 15.0, 5.0)), 30.0, 120.0, 1), 5.0 / 30.0, 0.02));

	// Two-frame flashes: the change into a flash and out of it are as big,
	// but the beat is where it brightens.
	std::vector<Features> flashes(300);
	constexpr size_t kMean = 3 * kHistogramBins + 1;
	for (int i = 0; i < 300; ++i) {
		const bool lit = (i - 7) % 15 >= 0 && (i - 7) % 15 < 3 && i >= 7;
		flashes[(size_t)i][0] = lit ? 1.0f : 0.0f;
		flashes[(size_t)i][kMean] = lit ? 0.8f : 0.1f;
	}
	CHECK(near(detectDownbeat(onsetSignal(flashes), 30.0, 120.0, 1), 7.0 / 30.0, 0.02));
}

static std::vector<Features> cycle(int count, int period)
{
	std::vector<Features> frames((size_t)count);
	for (int i = 0; i < count; ++i) {
		const double a = 2.0 * std::numbers::pi * i / period;
		frames[(size_t)i][0] = (float)std::sin(a);
		frames[(size_t)i][1] = (float)std::cos(a);
	}
	return frames;
}

static void testLoop()
{
	// A 40 frame cycle in 64 frames: the loop is the cycle.
	LoopEstimate l = detectLoop(cycle(64, 40), 10);
	CHECK(l.end == 40);
	CHECK(l.cost < 0.01);
	// Two whole cycles: the whole clip loops, and longest wins.
	l = detectLoop(cycle(80, 40), 10);
	CHECK(l.end == 80);
	CHECK(l.cost < 0.01);

	// A ramp never comes back round: no seam is good, so the whole clip.
	std::vector<Features> ramp(60);
	for (size_t i = 0; i < ramp.size(); ++i) {
		ramp[i][0] = 0.1f * (float)i;
	}
	CHECK(detectLoop(ramp, 10).end == 60);

	CHECK(near(snapTempoToLoop(119.0, 8.0), 120.0));
	CHECK(near(snapTempoToLoop(100.0, 8.0, 0.04), 97.5));
	CHECK(near(snapTempoToLoop(100.0, 8.0), 100.0));
	CHECK(near(foldMultiplier(43.1), 2.0));
	CHECK(near(foldMultiplier(129.0), 1.0));
	CHECK(near(foldMultiplier(200.0), 0.5));
	CHECK(near(foldMultiplier(0.0), 1.0));
}

static void testAnalyze()
{
	// 32 frames per second, 120 BPM (16 frames a beat) on frames 4, 20, ...
	// over a slow drift that repeats every 64 frames (2 s, 4 beats).
	std::vector<Features> frames = pulses(100, 16.0, 4.0);
	const std::vector<Features> drift = cycle(100, 64);
	for (size_t i = 0; i < frames.size(); ++i) {
		// The pulses toggle so the whole pattern repeats every 64 frames.
		frames[i][0] = (float)(((int)frames[i][0]) % 2);
		frames[i][2] = drift[i][0] * 0.3f;
		frames[i][3] = drift[i][1] * 0.3f;
	}
	const Analysis a = analyze(frames, 32.0);
	CHECK(near(a.loopEnd, 2.0, 1e-9));
	CHECK(near(a.bpm, 120.0, 1e-6)); // snapped to 4 beats in the loop
	CHECK(near(a.multiplier, 1.0));
	CHECK(near(a.downbeat, 4.0 / 32.0, 0.02));
}

// bc43b71: right after an analysis a loaded clip's tile kept "no tempo",
// taken from its source's stale defaults.
static void testShownTempo()
{
	// Nothing set on the source: the library's fresh tempo.
	ShownTempo t = shownTempo({114.02, 2.0}, std::nullopt, std::nullopt);
	CHECK(t.bpm == 114.02 && t.multiplier == 2.0 && t.effective() == 228.04);
	// Each value set on the source wins on its own, a zero too (plays free).
	t = shownTempo({114.0, 2.0}, 120.0, std::nullopt);
	CHECK(t.bpm == 120.0 && t.multiplier == 2.0);
	t = shownTempo({114.0, 2.0}, std::nullopt, 0.5);
	CHECK(t.bpm == 114.0 && t.multiplier == 0.5);
	CHECK(shownTempo({114.0, 1.0}, 0.0, std::nullopt).effective() == 0.0);
}

int main()
{
	testKeys();
	testSpec();
	testBeatLock();
	testFree();
	testSpeedFollow();
	testFeatures();
	testTempo();
	testDownbeat();
	testLoop();
	testAnalyze();
	testShownTempo();
	if (failures) {
		std::printf("%d check(s) failed\n", failures);
		return 1;
	}
	std::printf("clip-tests: all passed\n");
	return 0;
}
