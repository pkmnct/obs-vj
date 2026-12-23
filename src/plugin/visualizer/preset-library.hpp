#pragma once

// What the plugin knows about MilkDrop presets beyond the files: which ones
// must not be loaded again, and where their thumbnails and previews are.
// Shared by every MilkDrop source and the preview renderer. Any thread.
//
// Bad presets (plugin_config/obs-vj/milkdrop-presets.json):
//   blocked   presets that projectM rejected, or that crashed or hung it
//             kStrikes times, with why. Never picked again; the list can
//             be cleared from a source's properties.
//   strikes   presets that crashed or hung projectM fewer times than that:
//             still played. One crash is weak evidence: the graphics
//             driver crashes too (AMD's, when a Remote Desktop session
//             disconnects), whatever preset happens to be on screen.
//   loading   presets being loaded right now: written to disk before the
//             load and removed once the preset has rendered cleanly for a
//             while. One still listed at startup was loading when OBS died,
//             and gets a strike: a crash nothing caught costs at most
//             kStrikes crashes, not one per show.
//
// OpenDrop VJ: its library scan (preset-scan.json) and its thumbnail and
// preview cache are read where it keeps them, for presets under the same
// folder it scanned, so its renders are reused instead of recomputed.
// Our own renders go to plugin_config/obs-vj/milkdrop-cache
// in the same format.

#include "core/visualizer.hpp"

#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace pm::viz {

struct PresetFolder {
	std::string root;                  // absolute, UTF-8
	std::vector<std::string> names;    // relative to root, without ".milk"
	std::vector<std::string> paths;    // absolute, same order
};

class PresetLibrary {
public:
	static PresetLibrary &instance();

	// Every .milk file under `root`, sorted by name.
	static PresetFolder scanFolder(const std::string &root);

	bool blocked(const std::string &path) const;
	std::set<std::string> blockedPaths() const;
	// At once: projectM rejected it, or it can't work.
	void block(const std::string &path, const std::string &why);
	// It crashed or hung projectM: blocked on the kStrikes-th time. Returns
	// whether it is blocked now.
	static constexpr int kStrikes = 2;
	bool strike(const std::string &path, const std::string &why);
	// Presets with strikes that aren't blocked yet.
	size_t suspectCount() const;
	size_t blockedCount() const;
	void clearBlocked();
	// One preset's standing, for the preset browser: blocked (with why),
	// or how many strikes it has (with the latest why).
	struct Standing {
		bool blocked = false;
		int strikes = 0;
		std::string why;
	};
	// Every preset that is blocked or has strikes, by path.
	std::map<std::string, Standing> troubled() const;
	// Unblocks one preset and forgets its strikes.
	void unblock(const std::string &path);

	// Presets kept out of automatic switching because the user hid their
	// labels (the preset browser sets them), by presetPathKey. Not blocked,
	// and not saved here. Returns whether the set changed.
	bool setSkipped(std::set<std::string> paths);
	std::set<std::string> skippedPaths() const;

	void beginLoad(const std::string &path);
	void endLoad(const std::string &path);

	// OpenDrop VJ's verdicts for presets in `folder`, by index; presets it
	// didn't scan are left out. Empty if it never scanned that folder.
	std::map<size_t, cache::ScanVerdict> openDropVerdicts(const PresetFolder &folder) const;

	// Cached images for a preset (ours first, then OpenDrop VJ's), or
	// empty when there is none. `name` is relative to `root`.
	std::string thumbnailFile(const std::string &root, const std::string &name) const;
	std::string previewFile(const std::string &root, const std::string &name) const;
	// Where we write a preset's images.
	std::string ownThumbnailFile(const std::string &root, const std::string &name) const;
	std::string ownPreviewFile(const std::string &root, const std::string &name) const;

	// OpenDrop VJ's folders, empty when not found.
	static std::string openDropCacheDir();
	static std::string openDropPresetDir();

private:
	PresetLibrary();
	void loadLocked();
	// The file's contents, made under mutex_ (cheap), and written after
	// it is released (slow: flushed to disk), so threads that only read
	// the lists, OBS's graphics thread among them, never wait on a disk.
	struct Snapshot {
		std::string json;
		uint64_t generation = 0;
	};
	Snapshot snapshotLocked();
	void write(const Snapshot &snapshot);
	std::string ownCacheDir(const std::string &root) const;

	mutable std::mutex mutex_;
	std::mutex writeMutex_; // never taken before mutex_
	uint64_t generation_ = 0; // under mutex_
	uint64_t written_ = 0;    // under writeMutex_
	std::string file_;
	std::map<std::string, std::string> blocked_;
	struct Strikes {
		int count = 0;
		std::string why; // the latest
	};
	std::map<std::string, Strikes> strikes_;
	std::set<std::string> skipped_;
	// Under mutex_; true when it is now blocked.
	bool strikeLocked(const std::string &path, const std::string &why);
	std::set<std::string> loading_;

	// The scan file, read once.
	mutable bool scanRead_ = false;
	mutable std::map<std::string, std::optional<std::pair<double, double>>> scan_;
};

} // namespace pm::viz
