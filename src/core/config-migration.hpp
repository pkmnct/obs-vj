#pragma once

// The plugin was called obs-projection-mapping until 0.1.0-beta.1. OBS names a
// plugin's settings folder (plugin_config/<name>) after its file, so the first
// start under the new name takes the old folder over: MIDI, tempo and audio
// input settings, dock layouts, clip folders, MilkDrop favourites and caches.

#include <filesystem>
#include <string>

namespace pm {

enum class ConfigMigration {
	Nothing, // no old folder, or the new one is already in use
	Moved,
	Failed, // `error` says why; the old folder is untouched
};

// Renames the folder `oldName` next to `current` to `current`, unless `current`
// exists and has something in it. Never merges or overwrites.
ConfigMigration migrateConfigFolder(const std::filesystem::path &current, const std::string &oldName,
				    std::string &error);

} // namespace pm
