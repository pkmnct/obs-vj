// Standalone tests for taking over the settings of the plugin's old name.

#include "core/config-migration.hpp"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>

using namespace pm;
namespace fs = std::filesystem;

static int failures = 0;

static void check(bool ok, const char *expr, int line)
{
	if (!ok) {
		std::printf("config-migration-tests.cpp:%d: CHECK failed: %s\n", line, expr);
		++failures;
	}
}

#define CHECK(cond) check((cond), #cond, __LINE__)

static void write(const fs::path &path, const std::string &text)
{
	fs::create_directories(path.parent_path());
	std::ofstream(path) << text;
}

static std::string read(const fs::path &path)
{
	std::ifstream in(path);
	return {std::istreambuf_iterator<char>(in), {}};
}

int main()
{
	const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
	const fs::path root = fs::temp_directory_path() / ("obs-vj-migration-" + std::to_string(stamp));
	const std::string oldName = "obs-projection-mapping";
	std::string error;

	// A new user: nothing to take over, nothing made.
	fs::path base = root / "new-user";
	fs::create_directories(base);
	CHECK(migrateConfigFolder(base / "obs-vj", oldName, error) == ConfigMigration::Nothing);
	CHECK(!fs::exists(base / "obs-vj"));

	// An upgrade, with the trailing slash OBS gives: everything moves, once.
	base = root / "upgrade";
	write(base / oldName / "midi.json", "midi");
	write(base / oldName / "midi-profiles" / "apc.json", "apc");
	CHECK(migrateConfigFolder(base / "obs-vj" / "", oldName, error) == ConfigMigration::Moved);
	CHECK(read(base / "obs-vj" / "midi.json") == "midi");
	CHECK(read(base / "obs-vj" / "midi-profiles" / "apc.json") == "apc");
	CHECK(!fs::exists(base / oldName));
	CHECK(migrateConfigFolder(base / "obs-vj" / "", oldName, error) == ConfigMigration::Nothing);

	// An empty new folder is only in the way.
	base = root / "empty";
	write(base / oldName / "tempo.json", "tempo");
	fs::create_directories(base / "obs-vj");
	CHECK(migrateConfigFolder(base / "obs-vj", oldName, error) == ConfigMigration::Moved);
	CHECK(read(base / "obs-vj" / "tempo.json") == "tempo");

	// Settings under the new name are never overwritten or merged.
	base = root / "both";
	write(base / oldName / "tempo.json", "old");
	write(base / "obs-vj" / "tempo.json", "new");
	CHECK(migrateConfigFolder(base / "obs-vj", oldName, error) == ConfigMigration::Nothing);
	CHECK(read(base / "obs-vj" / "tempo.json") == "new");
	CHECK(read(base / oldName / "tempo.json") == "old");

	CHECK(migrateConfigFolder({}, oldName, error) == ConfigMigration::Nothing);
	CHECK(error.empty());

	std::error_code ec;
	fs::remove_all(root, ec);
	if (failures) {
		std::printf("%d check(s) failed\n", failures);
		return 1;
	}
	std::printf("all config migration tests passed\n");
	return 0;
}
