#include "core/visualizer.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace pm::viz {

// --- AudioRing -----------------------------------------------------------------

AudioRing::AudioRing(size_t capacityFrames) : capacity_(std::max<size_t>(capacityFrames, 1)), data_(capacity_ * 2, 0.0f) {}

void AudioRing::put(size_t index, float left, float right)
{
	data_[index * 2] = left;
	data_[index * 2 + 1] = right;
}

void AudioRing::writeStereo(const float *interleaved, size_t frames)
{
	if (frames == 0) {
		return;
	}
	std::lock_guard lock(mutex_);
	size_t skip = frames > capacity_ ? frames - capacity_ : 0;
	for (size_t i = skip; i < frames; ++i) {
		put((size_t)((written_ + i - skip) % capacity_), interleaved[i * 2], interleaved[i * 2 + 1]);
	}
	written_ += frames - skip;
}

size_t AudioRing::readSince(uint64_t &cursor, float *out, size_t maxFrames) const
{
	std::lock_guard lock(mutex_);
	if (cursor > written_) {
		cursor = written_; // a ring that was replaced; start over
	}
	uint64_t available = written_ - cursor;
	available = std::min<uint64_t>(available, std::min(maxFrames, capacity_));
	const uint64_t start = written_ - available;
	for (uint64_t i = 0; i < available; ++i) {
		const size_t index = (size_t)((start + i) % capacity_);
		out[i * 2] = data_[index * 2];
		out[i * 2 + 1] = data_[index * 2 + 1];
	}
	cursor = written_;
	return (size_t)available;
}

uint64_t AudioRing::written() const
{
	std::lock_guard lock(mutex_);
	return written_;
}

// --- PresetPicker --------------------------------------------------------------

void PresetPicker::setPresets(std::vector<std::string> presets)
{
	presets_ = std::move(presets);
}

uint64_t PresetPicker::nextRandom()
{
	// xorshift64
	random_ ^= random_ << 13;
	random_ ^= random_ >> 7;
	random_ ^= random_ << 17;
	return random_;
}

int PresetPicker::next(int current)
{
	const int count = (int)presets_.size();
	if (count == 0) {
		return -1;
	}
	if (order_ == Order::Shuffle) {
		std::vector<int> candidates;
		candidates.reserve(presets_.size());
		for (int i = 0; i < count; ++i) {
			if (i != current && !blocked(presets_[i])) {
				candidates.push_back(i);
			}
		}
		if (candidates.empty()) {
			return current >= 0 && current < count && !blocked(presets_[current]) ? current : -1;
		}
		return candidates[nextRandom() % candidates.size()];
	}
	const int start = current >= 0 && current < count ? current : -1;
	for (int step = 1; step <= count; ++step) {
		const int i = ((start + step) % count + count) % count;
		if (!blocked(presets_[i])) {
			return i;
		}
	}
	return -1;
}

int PresetPicker::previous(int current)
{
	const int count = (int)presets_.size();
	if (count == 0) {
		return -1;
	}
	const int start = current >= 0 && current < count ? current : 0;
	for (int step = 1; step <= count; ++step) {
		const int i = ((start - step) % count + count) % count;
		if (!blocked(presets_[i])) {
			return i;
		}
	}
	return -1;
}

int PresetPicker::indexOf(std::string_view name) const
{
	for (size_t i = 0; i < presets_.size(); ++i) {
		if (presets_[i] == name) {
			return (int)i;
		}
	}
	return -1;
}

std::string presetPathKey(std::string_view path)
{
	std::string key(path);
	std::replace(key.begin(), key.end(), '\\', '/');
#ifdef _WIN32
	// Windows ignores case in paths, for every letter, comparing names in
	// upper case (as NTFS's upcase table does): so are the keys. Plain
	// ASCII, nearly every preset, without the conversions.
	if (std::all_of(key.begin(), key.end(), [](char c) { return (unsigned char)c < 0x80; })) {
		for (char &c : key) {
			if (c >= 'a' && c <= 'z') {
				c = char(c - 'a' + 'A');
			}
		}
		return key;
	}
	const int wide = MultiByteToWideChar(CP_UTF8, 0, key.data(), (int)key.size(), nullptr, 0);
	if (wide <= 0) {
		return key;
	}
	std::wstring text((size_t)wide, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, key.data(), (int)key.size(), text.data(), wide);
	std::wstring upper((size_t)wide, L'\0');
	if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, text.data(), wide, upper.data(), wide, nullptr,
			  nullptr, 0) != wide) {
		return key;
	}
	const int bytes = WideCharToMultiByte(CP_UTF8, 0, upper.data(), wide, nullptr, 0, nullptr, nullptr);
	std::string folded((size_t)std::max(bytes, 0), '\0');
	WideCharToMultiByte(CP_UTF8, 0, upper.data(), wide, folded.data(), bytes, nullptr, nullptr);
	return folded;
#else
	return key;
#endif
}

// --- Cache ---------------------------------------------------------------------

namespace cache {

uint64_t fnv1a64(std::string_view bytes)
{
	uint64_t hash = 0xcbf29ce484222325ull;
	for (const char c : bytes) {
		hash ^= (uint8_t)c;
		hash *= 0x00000100000001b3ull;
	}
	return hash;
}

std::string fileStem(std::string_view presetName)
{
	std::string key = "v2";
	key.push_back('\0');
	key.append(presetName);
	char text[17];
	std::snprintf(text, sizeof text, "%016llx", (unsigned long long)fnv1a64(key));
	return text;
}

std::string presetName(std::string_view relativePath)
{
	constexpr std::string_view kExtension = ".milk";
	if (relativePath.size() >= kExtension.size()) {
		const std::string_view tail = relativePath.substr(relativePath.size() - kExtension.size());
		bool match = true;
		for (size_t i = 0; i < tail.size(); ++i) {
			if (std::tolower((unsigned char)tail[i]) != kExtension[i]) {
				match = false;
				break;
			}
		}
		if (match) {
			relativePath.remove_suffix(kExtension.size());
		}
	}
	return std::string(relativePath);
}

std::vector<float> syntheticPcm()
{
	uint64_t state = 0x9E3779B97F4A7C15ull;
	std::vector<float> pcm(960);
	for (float &v : pcm) {
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		v = (float)((double)(state >> 11) / (double)(1ull << 53)) * 2.0f - 1.0f;
	}
	return pcm;
}

ScanVerdict scanVerdict(bool rendered, double meanLuma, double motion)
{
	// OpenDrop VJ's thresholds (core/src/preset_analysis.rs).
	if (!rendered) {
		return ScanVerdict::Failed;
	}
	if (meanLuma < 3.0) {
		return ScanVerdict::Black;
	}
	if (motion < 0.6) {
		return ScanVerdict::Frozen;
	}
	return ScanVerdict::Good;
}

const char *scanVerdictText(ScanVerdict verdict)
{
	switch (verdict) {
	case ScanVerdict::Failed:
		return "failed, crashed or hung in a library scan";
	case ScanVerdict::Black:
		return "renders black";
	case ScanVerdict::Frozen:
		return "doesn't move";
	case ScanVerdict::Good:
		break;
	}
	return "good";
}

void flipRows(uint8_t *pixels, size_t rowBytes, size_t rows)
{
	std::vector<uint8_t> temp(rowBytes);
	for (size_t top = 0, bottom = rows ? rows - 1 : 0; top < bottom; ++top, --bottom) {
		uint8_t *a = pixels + top * rowBytes;
		uint8_t *b = pixels + bottom * rowBytes;
		std::memcpy(temp.data(), a, rowBytes);
		std::memcpy(a, b, rowBytes);
		std::memcpy(b, temp.data(), rowBytes);
	}
}

} // namespace cache

std::string knownProjectMBug(std::string_view text)
{
	// Shader lines: warp_N=... and comp_N=... (the code after a backquote).
	constexpr size_t kMaxIdentifier = 255;
	size_t pos = 0;
	while (pos < text.size()) {
		size_t end = text.find('\n', pos);
		if (end == std::string_view::npos) {
			end = text.size();
		}
		std::string_view line = text.substr(pos, end - pos);
		pos = end + 1;
		const bool shader = line.rfind("warp_", 0) == 0 || line.rfind("comp_", 0) == 0;
		const size_t eq = line.find('=');
		if (!shader || eq == std::string_view::npos) {
			continue;
		}
		size_t run = 0;
		bool inIdentifier = false;
		for (const char c : line.substr(eq + 1)) {
			const bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
			const bool digit = c >= '0' && c <= '9';
			if (alpha || (inIdentifier && digit)) {
				inIdentifier = true;
				if (++run > kMaxIdentifier) {
					return "a shader identifier longer than 255 characters (projectM bug #1053)";
				}
			} else {
				inIdentifier = false;
				run = 0;
			}
		}
	}
	return {};
}

} // namespace pm::viz
