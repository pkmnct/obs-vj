#include "core/config-migration.hpp"

#include <system_error>

namespace pm {

namespace fs = std::filesystem;

ConfigMigration migrateConfigFolder(const fs::path &current, const std::string &oldName, std::string &error)
{
	// OBS gives the folder with a trailing slash: "…/obs-vj/" has no
	// filename, and its parent would be itself.
	const fs::path target = current.has_filename() ? current : current.parent_path();
	if (target.empty() || oldName.empty()) {
		return ConfigMigration::Nothing;
	}
	const fs::path old = target.parent_path() / oldName;
	std::error_code ec;
	if (old == target || !fs::is_directory(old, ec)) {
		return ConfigMigration::Nothing;
	}
	if (fs::exists(target, ec)) {
		if (!fs::is_directory(target, ec) || !fs::is_empty(target, ec) || ec) {
			return ConfigMigration::Nothing;
		}
		// Empty: only in the way (Windows won't rename onto a folder).
		if (!fs::remove(target, ec)) {
			error = ec.message();
			return ConfigMigration::Failed;
		}
	}
	fs::rename(old, target, ec);
	if (ec) {
		error = ec.message();
		return ConfigMigration::Failed;
	}
	return ConfigMigration::Moved;
}

} // namespace pm
