#include "plugin/visualizer/preset-library.hpp"

#include "plugin/module-paths.hpp"

#include <obs-module.h>

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <algorithm>
#include <cstdio>

namespace pm::viz {

namespace {

constexpr const char *kLog = "[obs-vj] milkdrop:";

QString fromUtf8(const std::string &s)
{
	return QString::fromUtf8(s.data(), (qsizetype)s.size());
}

std::string toUtf8(const QString &s)
{
	return s.toUtf8().toStdString();
}

// Paths compare as the file system does: case-insensitively on Windows
// and macOS (by default).
QString pathKey(const QString &path)
{
	return QDir::cleanPath(QFileInfo(path).absoluteFilePath()).toLower();
}

// `root`'s path inside `outer` with native separators ("" when they are
// the same folder), or nothing when it isn't inside.
std::optional<QString> relativeInside(const QString &root, const QString &outer)
{
	const QString r = pathKey(root), o = pathKey(outer);
	if (r == o) {
		return QString();
	}
	if (!r.startsWith(o + "/")) {
		return std::nullopt;
	}
	return QDir::toNativeSeparators(QDir(outer).relativeFilePath(root));
}

QString envPath(const char *name)
{
	return qEnvironmentVariable(name);
}

} // namespace

PresetLibrary &PresetLibrary::instance()
{
	static PresetLibrary library;
	return library;
}

PresetLibrary::PresetLibrary()
{
	file_ = toUtf8(moduleConfigPath("milkdrop-presets.json"));
	std::lock_guard lock(mutex_);
	loadLocked();
}

// --- Folders -------------------------------------------------------------------

PresetFolder PresetLibrary::scanFolder(const std::string &root)
{
	PresetFolder folder;
	const QString base = fromUtf8(root);
	if (base.isEmpty() || !QFileInfo(base).isDir()) {
		return folder;
	}
	folder.root = toUtf8(QDir::cleanPath(QFileInfo(base).absoluteFilePath()));
	const QDir dir(base);
	std::vector<std::pair<std::string, std::string>> found;
	QDirIterator it(base, {"*.milk"}, QDir::Files, QDirIterator::Subdirectories | QDirIterator::FollowSymlinks);
	while (it.hasNext()) {
		const QString path = it.next();
		const std::string name = cache::presetName(toUtf8(QDir::toNativeSeparators(dir.relativeFilePath(path))));
		found.emplace_back(name, toUtf8(QDir::cleanPath(path)));
	}
	std::sort(found.begin(), found.end());
	for (auto &[name, path] : found) {
		folder.names.push_back(std::move(name));
		folder.paths.push_back(std::move(path));
	}
	return folder;
}

// --- Blocked presets and the crash journal -------------------------------------

void PresetLibrary::loadLocked()
{
	QFile file(fromUtf8(file_));
	if (!file.open(QIODevice::ReadOnly)) {
		return;
	}
	const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
	const QJsonObject blocked = root.value("blocked").toObject();
	for (auto it = blocked.begin(); it != blocked.end(); ++it) {
		blocked_[toUtf8(it.key())] = toUtf8(it.value().toString());
	}
	const QJsonObject strikes = root.value("strikes").toObject();
	for (auto it = strikes.begin(); it != strikes.end(); ++it) {
		const QJsonObject entry = it.value().toObject();
		strikes_[toUtf8(it.key())] = {entry.value("count").toInt(), toUtf8(entry.value("why").toString())};
	}
	// Still loading when OBS last stopped: maybe the crash we couldn't
	// catch (or OBS was killed).
	const QJsonArray loading = root.value("loading").toArray();
	for (const QJsonValue &value : loading) {
		const std::string path = toUtf8(value.toString());
		if (!path.empty()) {
			blog(LOG_WARNING, "%s '%s' was loading when OBS last stopped", kLog, path.c_str());
			strikeLocked(path, "OBS closed or crashed while loading it");
		}
	}
	if (!loading.isEmpty()) {
		write(snapshotLocked()); // at startup, nobody waits on mutex_ yet
	}
}

PresetLibrary::Snapshot PresetLibrary::snapshotLocked()
{
	QJsonObject blocked;
	for (const auto &[path, why] : blocked_) {
		blocked.insert(fromUtf8(path), fromUtf8(why));
	}
	QJsonObject strikes;
	for (const auto &[path, entry] : strikes_) {
		QJsonObject value;
		value.insert("count", entry.count);
		value.insert("why", fromUtf8(entry.why));
		strikes.insert(fromUtf8(path), value);
	}
	QJsonArray loading;
	for (const std::string &path : loading_) {
		loading.append(fromUtf8(path));
	}
	QJsonObject root;
	root.insert("blocked", blocked);
	root.insert("strikes", strikes);
	root.insert("loading", loading);
	return {QJsonDocument(root).toJson(QJsonDocument::Indented).toStdString(), ++generation_};
}

void PresetLibrary::write(const Snapshot &snapshot)
{
	if (file_.empty()) {
		return;
	}
	std::lock_guard lock(writeMutex_);
	// A newer snapshot is already on disk: it has everything this one has
	// that still holds.
	if (snapshot.generation <= written_) {
		return;
	}
	QDir().mkpath(QFileInfo(fromUtf8(file_)).absolutePath());
	QSaveFile file(fromUtf8(file_));
	if (file.open(QIODevice::WriteOnly)) {
		file.write(snapshot.json.data(), (qint64)snapshot.json.size());
		// Flushed to disk before the load it guards.
		if (file.commit()) {
			written_ = snapshot.generation;
		}
	}
}

bool PresetLibrary::blocked(const std::string &path) const
{
	std::lock_guard lock(mutex_);
	return blocked_.count(path) != 0;
}

bool PresetLibrary::setSkipped(std::set<std::string> paths)
{
	std::lock_guard lock(mutex_);
	if (paths == skipped_) {
		return false;
	}
	skipped_ = std::move(paths);
	return true;
}

std::set<std::string> PresetLibrary::skippedPaths() const
{
	std::lock_guard lock(mutex_);
	return skipped_;
}

std::set<std::string> PresetLibrary::blockedPaths() const
{
	std::lock_guard lock(mutex_);
	std::set<std::string> paths;
	for (const auto &entry : blocked_) {
		paths.insert(entry.first);
	}
	return paths;
}

size_t PresetLibrary::blockedCount() const
{
	std::lock_guard lock(mutex_);
	return blocked_.size();
}

void PresetLibrary::block(const std::string &path, const std::string &why)
{
	if (path.empty()) {
		return;
	}
	Snapshot snapshot;
	{
		std::lock_guard lock(mutex_);
		blocked_[path] = why;
		strikes_.erase(path);
		loading_.erase(path);
		snapshot = snapshotLocked();
	}
	write(snapshot);
	blog(LOG_WARNING, "%s blocked '%s': %s", kLog, path.c_str(), why.c_str());
}

bool PresetLibrary::strikeLocked(const std::string &path, const std::string &why)
{
	loading_.erase(path);
	if (blocked_.count(path)) {
		return true;
	}
	Strikes &entry = strikes_[path];
	entry.why = why;
	if (++entry.count < kStrikes) {
		blog(LOG_WARNING, "%s '%s': %s (strike %d of %d: it stays in play)", kLog, path.c_str(), why.c_str(),
		     entry.count, kStrikes);
		return false;
	}
	blocked_[path] = why + " (" + std::to_string(entry.count) + " times)";
	strikes_.erase(path);
	blog(LOG_WARNING, "%s blocked '%s': %s", kLog, path.c_str(), blocked_[path].c_str());
	return true;
}

bool PresetLibrary::strike(const std::string &path, const std::string &why)
{
	if (path.empty()) {
		return false;
	}
	Snapshot snapshot;
	bool nowBlocked;
	{
		std::lock_guard lock(mutex_);
		nowBlocked = strikeLocked(path, why);
		snapshot = snapshotLocked();
	}
	write(snapshot);
	return nowBlocked;
}

size_t PresetLibrary::suspectCount() const
{
	std::lock_guard lock(mutex_);
	return strikes_.size();
}

void PresetLibrary::clearBlocked()
{
	Snapshot snapshot;
	{
		std::lock_guard lock(mutex_);
		blocked_.clear();
		strikes_.clear();
		snapshot = snapshotLocked();
	}
	write(snapshot);
}

std::map<std::string, PresetLibrary::Standing> PresetLibrary::troubled() const
{
	std::lock_guard lock(mutex_);
	std::map<std::string, Standing> result;
	for (const auto &[path, why] : blocked_) {
		result[path] = {true, 0, why};
	}
	for (const auto &[path, entry] : strikes_) {
		result.try_emplace(path, Standing{false, entry.count, entry.why});
	}
	return result;
}

void PresetLibrary::unblock(const std::string &path)
{
	Snapshot snapshot;
	{
		std::lock_guard lock(mutex_);
		const size_t erased = blocked_.erase(path) + strikes_.erase(path);
		if (erased == 0) {
			return;
		}
		snapshot = snapshotLocked();
	}
	write(snapshot);
	blog(LOG_INFO, "%s unblocked '%s'", kLog, path.c_str());
}

void PresetLibrary::beginLoad(const std::string &path)
{
	Snapshot snapshot;
	{
		std::lock_guard lock(mutex_);
		if (!(loading_.insert(path).second)) {
			return;
		}
		snapshot = snapshotLocked();
	}
	write(snapshot);
}

void PresetLibrary::endLoad(const std::string &path)
{
	Snapshot snapshot;
	{
		std::lock_guard lock(mutex_);
		if (!(loading_.erase(path))) {
			return;
		}
		snapshot = snapshotLocked();
	}
	write(snapshot);
}

// --- OpenDrop VJ ---------------------------------------------------------------

namespace {

std::string findOpenDropCacheDir()
{
#ifdef _WIN32
	const QString base = envPath("LOCALAPPDATA");
	const QString dir = base.isEmpty() ? QString() : base + "/opendrop-native/cache";
#elif defined(__APPLE__)
	const QString home = envPath("HOME");
	const QString dir = home.isEmpty() ? QString() : home + "/Library/Caches/opendrop-native";
#else
	const QString dir;
#endif
	return !dir.isEmpty() && QFileInfo(dir).isDir() ? toUtf8(QDir::cleanPath(dir)) : std::string();
}

std::string findOpenDropPresetDir()
{
#ifdef _WIN32
	const QString base = envPath("APPDATA");
	const QString file = base.isEmpty() ? QString() : base + "/opendrop-native/config/ui.json";
#elif defined(__APPLE__)
	const QString home = envPath("HOME");
	const QString file = home.isEmpty() ? QString() : home + "/Library/Application Support/opendrop-native/ui.json";
#else
	const QString file;
#endif
	QFile f(file);
	if (file.isEmpty() || !f.open(QIODevice::ReadOnly)) {
		return {};
	}
	const QString dir = QJsonDocument::fromJson(f.readAll()).object().value("preset_dir").toString();
	return dir.isEmpty() ? std::string() : toUtf8(QDir::cleanPath(dir));
}

} // namespace

// Read once: OpenDrop VJ doesn't move while OBS runs, and these are asked
// for every preset.
std::string PresetLibrary::openDropCacheDir()
{
	static const std::string dir = findOpenDropCacheDir();
	return dir;
}

std::string PresetLibrary::openDropPresetDir()
{
	static const std::string dir = findOpenDropPresetDir();
	return dir;
}

std::map<size_t, cache::ScanVerdict> PresetLibrary::openDropVerdicts(const PresetFolder &folder) const
{
	std::map<size_t, cache::ScanVerdict> verdicts;
	const std::string odvjRoot = openDropPresetDir();
	const auto prefix = odvjRoot.empty() ? std::nullopt : relativeInside(fromUtf8(folder.root), fromUtf8(odvjRoot));
	if (!prefix) {
		return verdicts;
	}
	std::lock_guard lock(mutex_);
	if (!scanRead_) {
		scanRead_ = true;
		const std::string dir = openDropCacheDir();
		QFile file(fromUtf8(dir) + "/preset-scan.json");
		if (!dir.empty() && file.open(QIODevice::ReadOnly)) {
			const QJsonObject scan = QJsonDocument::fromJson(file.readAll()).object();
			for (auto it = scan.begin(); it != scan.end(); ++it) {
				const QJsonArray values = it.value().toArray();
				if (it.value().isNull() || values.size() < 2 || values[0].isNull() || values[1].isNull()) {
					scan_[toUtf8(it.key())] = std::nullopt;
				} else {
					scan_[toUtf8(it.key())] = std::make_pair(values[0].toDouble(), values[1].toDouble());
				}
			}
			blog(LOG_INFO, "%s read OpenDrop VJ's library scan (%zu presets)", kLog, scan_.size());
		}
	}
	const std::string head = prefix->isEmpty() ? std::string() : toUtf8(*prefix + QDir::separator());
	for (size_t i = 0; i < folder.names.size(); ++i) {
		auto it = scan_.find(head + folder.names[i]);
		if (it == scan_.end()) {
			continue;
		}
		verdicts[i] = it->second ? cache::scanVerdict(true, it->second->first, it->second->second)
					 : cache::ScanVerdict::Failed;
	}
	return verdicts;
}

// --- Images ----------------------------------------------------------------------

std::string PresetLibrary::ownCacheDir(const std::string &root) const
{
	char key[17];
	std::snprintf(key, sizeof key, "%016llx",
		      (unsigned long long)cache::fnv1a64(toUtf8(pathKey(fromUtf8(root)))));
	return toUtf8(moduleConfigPath("milkdrop-cache")) + "/" + key;
}

std::string PresetLibrary::ownThumbnailFile(const std::string &root, const std::string &name) const
{
	return ownCacheDir(root) + "/" + cache::fileStem(name) + ".rgba";
}

std::string PresetLibrary::ownPreviewFile(const std::string &root, const std::string &name) const
{
	return ownCacheDir(root) + "/" + cache::fileStem(name) + ".strip";
}

namespace {

std::string existingWithSize(const std::string &path, size_t bytes)
{
	const QFileInfo info(fromUtf8(path));
	return info.isFile() && (size_t)info.size() == bytes ? path : std::string();
}

std::string openDropImage(const std::string &root, const std::string &name, const char *extension, size_t bytes)
{
	const std::string cacheDir = PresetLibrary::openDropCacheDir();
	const std::string odvjRoot = PresetLibrary::openDropPresetDir();
	if (cacheDir.empty() || odvjRoot.empty()) {
		return {};
	}
	const auto prefix = relativeInside(fromUtf8(root), fromUtf8(odvjRoot));
	if (!prefix) {
		return {};
	}
	const std::string odvjName = prefix->isEmpty() ? name : toUtf8(*prefix + QDir::separator()) + name;
	return existingWithSize(cacheDir + "/thumbnails/" + cache::fileStem(odvjName) + extension, bytes);
}

} // namespace

std::string PresetLibrary::thumbnailFile(const std::string &root, const std::string &name) const
{
	std::string own = existingWithSize(ownThumbnailFile(root, name), cache::kThumbBytes);
	return own.empty() ? openDropImage(root, name, ".rgba", cache::kThumbBytes) : own;
}

std::string PresetLibrary::previewFile(const std::string &root, const std::string &name) const
{
	std::string own = existingWithSize(ownPreviewFile(root, name), cache::kPreviewBytes);
	return own.empty() ? openDropImage(root, name, ".strip", cache::kPreviewBytes) : own;
}

} // namespace pm::viz
