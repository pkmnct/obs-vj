#pragma once

// Visualizer core: what MilkDrop sources (and later visualizers) share,
// with no OBS, Qt or OpenGL.
//
//   AudioRing      the last second or so of an audio source, as stereo
//                  float frames, written by OBS's audio thread and read by
//                  each visualizer's render thread at its own pace.
//   PresetPicker   which preset comes next (in order or shuffled), skipping
//                  presets known to fail.
//   Preset cache   the keys and formats of preset thumbnails and previews,
//                  compatible with OpenDrop VJ's cache, so its renders can
//                  be reused instead of recomputed.

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace pm::viz {

// --- Audio ---------------------------------------------------------------------

// Where the projectM engine reads its audio: interleaved stereo with a
// cursor per reader. In the MilkDrop helper process it is an AudioRing filled
// from OBS's process; in OBS's own it is the shared audio feed.
class AudioStream {
public:
	virtual ~AudioStream() = default;
	// Copies the frames written since `cursor` into `out` and moves
	// `cursor` past them. Only the newest `maxFrames` are copied if more are
	// waiting (a reader that fell behind skips ahead), so a new reader
	// (cursor 0) gets the latest audio. Returns the frames copied. Any
	// thread.
	virtual size_t readSince(uint64_t &cursor, float *out, size_t maxFrames) const = 0;
	// Frames written since construction.
	virtual uint64_t written() const = 0;
};

class AudioRing : public AudioStream {
public:
	explicit AudioRing(size_t capacityFrames = 48000);

	// Writes interleaved stereo frames. Any thread.
	void writeStereo(const float *interleaved, size_t frames);

	size_t readSince(uint64_t &cursor, float *out, size_t maxFrames) const override;
	uint64_t written() const override;
	size_t capacity() const { return capacity_; }

private:
	void put(size_t index, float left, float right);

	const size_t capacity_;
	mutable std::mutex mutex_;
	std::vector<float> data_; // interleaved stereo, capacity_ frames
	uint64_t written_ = 0;
};

// --- Presets -------------------------------------------------------------------

class PresetPicker {
public:
	enum class Order { Sequential, Shuffle };

	// `presets` are names (e.g. paths relative to the preset folder) in
	// display order.
	void setPresets(std::vector<std::string> presets);
	const std::vector<std::string> &presets() const { return presets_; }
	void setOrder(Order order) { order_ = order; }
	void setSeed(uint64_t seed) { random_ = seed ? seed : 1; }

	// Presets never picked: known to crash, hang or fail to load.
	void setBlocked(std::set<std::string> blocked) { blocked_ = std::move(blocked); }
	void block(const std::string &name) { blocked_.insert(name); }
	bool blocked(const std::string &name) const { return blocked_.count(name) != 0; }

	// The preset after `current` (or the first, when current is empty or
	// unknown), or -1 when every preset is blocked. Shuffle never picks the
	// current preset again unless it is the only one left.
	int next(int current);
	int previous(int current);
	int indexOf(std::string_view name) const;

private:
	uint64_t nextRandom();

	std::vector<std::string> presets_;
	std::set<std::string> blocked_;
	Order order_ = Order::Sequential;
	uint64_t random_ = 0x9E3779B97F4A7C15ull;
};

// --- Preset labels ---------------------------------------------------------------

// What presets are labelled by: the absolute path with '/' separators and,
// on Windows (where paths ignore case), upper-cased (any letter, as NTFS
// compares), so "D:\\projectM\\x.milk" and "d:/projectm/X.MILK" are the
// same preset.
std::string presetPathKey(std::string_view path);

// The label filter: a preset with any label in `hide` is out; when `only`
// is not empty, a preset needs at least one label in it. For std::set and
// QSet alike.
template<typename Labels, typename Set> bool labelsPass(const Labels &labels, const Set &hide, const Set &only)
{
	bool wanted = only.empty();
	for (const auto &label : labels) {
		if (hide.find(label) != hide.end()) {
			return false;
		}
		wanted = wanted || only.find(label) != only.end();
	}
	return wanted;
}

// --- Preset cache (OpenDrop VJ compatible) -------------------------------------

namespace cache {

// Thumbnail: one frame, RGBA8, rows top first, no header.
constexpr uint32_t kThumbWidth = 192;
constexpr uint32_t kThumbHeight = 108;
constexpr size_t kThumbBytes = size_t(kThumbWidth) * kThumbHeight * 4;
// Frames rendered (with synthetic audio) before a thumbnail is taken.
constexpr int kThumbWarmupFrames = 31;

// Animated preview ("strip"): kPreviewFrames frames back to back, RGBA8,
// rows top first, kPreviewStride rendered frames apart after the warm-up.
constexpr uint32_t kPreviewWidth = 256;
constexpr uint32_t kPreviewHeight = 144;
constexpr int kPreviewFrames = 12;
constexpr int kPreviewStride = 5;
constexpr size_t kPreviewBytes = size_t(kPreviewWidth) * kPreviewHeight * 4 * kPreviewFrames;

// 64-bit FNV-1a.
uint64_t fnv1a64(std::string_view bytes);

// The cache file stem for a preset: 16 hex digits of the FNV-1a hash of
// "v2\0" + name, where name is the preset's path relative to the preset
// folder, without ".milk", with the platform's separators (OpenDrop VJ's
// preset_display_name). Thumbnails are <stem>.rgba, previews <stem>.strip.
std::string fileStem(std::string_view presetName);

// A preset's name from its path relative to the preset folder: drops a
// ".milk" extension (any case); separators are kept as given.
std::string presetName(std::string_view relativePath);

// The synthetic audio thumbnails are rendered with: 480 stereo frames of
// deterministic noise per rendered frame, so every machine renders the
// same image (OpenDrop VJ's synthetic_pcm).
std::vector<float> syntheticPcm();

// A preset library scan's verdict on one preset. OpenDrop VJ's scan
// (preset-scan.json) records each preset's mean brightness (0..255) and
// motion (mean absolute change between sampled frames), or null when the
// render failed, crashed or hung.
enum class ScanVerdict { Good, Failed, Black, Frozen };
ScanVerdict scanVerdict(bool rendered, double meanLuma, double motion);
const char *scanVerdictText(ScanVerdict verdict);

// Reverses the row order of a packed image in place (glReadPixels returns
// rows bottom first).
void flipRows(uint8_t *pixels, size_t rowBytes, size_t rows);

} // namespace cache

// Preset text that trips a known projectM bug, checked before projectM
// sees it; empty when none applies.
//
// projectM#1053 (open in 4.1.8): an identifier longer than 255 characters
// in a warp or composite shader overruns a buffer in projectM's HLSL
// tokenizer, silently corrupting memory.
std::string knownProjectMBug(std::string_view presetText);

} // namespace pm::viz
