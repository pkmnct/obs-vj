#include "plugin/mixer/clip-library.hpp"

#include "plugin/clip/clip-analyzer.hpp"
#include "plugin/clip/clip-convert.hpp"
#include "plugin/clip/clip-sidecar.hpp"
#include "plugin/module-paths.hpp"

#include <obs-module.h>

#include <QCollator>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <cmath>

#ifdef Q_OS_MACOS
#include <sys/stat.h>
#endif

namespace pm {

namespace {

constexpr const char *kConfigFile = "clip-library.json";
constexpr int kThumbnailWidth = 160;
constexpr int kThumbnailHeight = 120;
// A folder of more is cut off here: the library is for picking clips by eye.
constexpr int kMaxFiles = 4000;

QString cleanFolder(const QString &folder)
{
	return QDir::cleanPath(QFileInfo(folder).absoluteFilePath());
}

// Whether two clean folder paths are the same directory. Volumes that ignore
// case (APFS and NTFS by default) reach one folder by many spellings; listing
// each would show every clip once per spelling.
bool sameFolder(const QString &a, const QString &b)
{
	if (a == b) {
		return true;
	}
#if defined(Q_OS_MACOS)
	if (a.compare(b, Qt::CaseInsensitive) != 0) {
		return false;
	}
	// Same letters apart from case: the same folder only if the volume says so
	// (a case-sensitive volume can hold both).
	struct stat sa{}, sb{};
	return ::stat(a.toLocal8Bit().constData(), &sa) == 0 && ::stat(b.toLocal8Bit().constData(), &sb) == 0 &&
	       sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
#elif defined(Q_OS_WIN)
	return a.compare(b, Qt::CaseInsensitive) == 0;
#else
	return false;
#endif
}

bool hasFolder(const QStringList &folders, const QString &folder)
{
	return std::any_of(folders.begin(), folders.end(), [&](const QString &f) { return sameFolder(f, folder); });
}

} // namespace

const QStringList &ClipLibrary::videoPatterns()
{
	static const QStringList patterns = {"*.mov", "*.mp4", "*.m4v", "*.mkv", "*.webm",
					     "*.avi", "*.mxf", "*.mpg", "*.mpeg", "*.ts"};
	return patterns;
}

ClipLibrary::ClipLibrary(QObject *parent)
	: QObject(parent),
	  watcher_(new QFileSystemWatcher(this)),
	  rescanTimer_(new QTimer(this))
{
	thumbnailDir_ = moduleConfigPath("clip-thumbnails");
	rescanTimer_->setSingleShot(true);
	rescanTimer_->setInterval(700);
	connect(rescanTimer_, &QTimer::timeout, this, &ClipLibrary::rescan);
	connect(watcher_, &QFileSystemWatcher::directoryChanged, rescanTimer_, qOverload<>(&QTimer::start));
	load();
	thumbnailThread_ = std::thread([this] { thumbnailWorker(); });
	analysisThread_ = std::thread([this] { analysisWorker(); });
	scanThread_ = std::thread([this] { scanWorker(); });
	rescan();
}

ClipLibrary::~ClipLibrary()
{
	{
		std::lock_guard lock(mutex_);
		stop_ = true;
	}
	cancelAnalysis_ = true;
	wake_.notify_all();
	thumbnailThread_.join();
	analysisThread_.join();
	scanThread_.join();
}

// --- Folders -----------------------------------------------------------------

void ClipLibrary::load()
{
	const QString path = moduleConfigPath(kConfigFile);
	QFile file(path);
	if (path.isEmpty() || !file.open(QIODevice::ReadOnly)) {
		return;
	}
	const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
	for (const QJsonValue &v : root.value("folders").toArray()) {
		if (!v.toString().isEmpty() && !hasFolder(folders_, v.toString())) {
			folders_ << v.toString();
		}
	}
	for (const QJsonValue &v : root.value("collapsed").toArray()) {
		collapsed_.insert(v.toString());
	}
	const QJsonObject labels = root.value("labels").toObject();
	for (auto it = labels.begin(); it != labels.end(); ++it) {
		if (!it.value().toString().isEmpty()) {
			labels_.insert(it.key(), it.value().toString());
		}
	}
}

void ClipLibrary::save() const
{
	const QString path = moduleConfigPath(kConfigFile);
	if (path.isEmpty()) {
		return;
	}
	QDir().mkpath(QFileInfo(path).absolutePath());
	QJsonObject root;
	root["folders"] = QJsonArray::fromStringList(folders_);
	QStringList collapsed(collapsed_.begin(), collapsed_.end());
	collapsed.sort();
	root["collapsed"] = QJsonArray::fromStringList(collapsed);
	QJsonObject labels;
	for (auto it = labels_.begin(); it != labels_.end(); ++it) {
		labels[it.key()] = it.value();
	}
	root["labels"] = labels;
	QSaveFile file(path);
	if (file.open(QIODevice::WriteOnly)) {
		file.write(QJsonDocument(root).toJson());
		if (!file.commit()) {
			blog(LOG_WARNING, "[vj-mixer] could not save %s", path.toUtf8().constData());
		}
	}
}

void ClipLibrary::addFolder(const QString &folder)
{
	const QString clean = cleanFolder(folder);
	if (clean.isEmpty() || hasFolder(folders_, clean)) {
		return;
	}
	folders_ << clean;
	folders_.sort(Qt::CaseInsensitive);
	save();
	rescan();
}

void ClipLibrary::removeFolder(const QString &folder)
{
	if (folders_.removeAll(folder) == 0) {
		return;
	}
	save();
	rescan();
}

void ClipLibrary::setCollapsed(const QString &key, bool collapsed)
{
	if (collapsed == collapsed_.contains(key)) {
		return;
	}
	if (collapsed) {
		collapsed_.insert(key);
	} else {
		collapsed_.remove(key);
	}
	save();
}

void ClipLibrary::readSidecar(ClipFile &clip)
{
	clip.analysed = false;
	clip.bpm = 0.0;
	clip.multiplier = 1.0;
	clip.downbeat = 0.0;
	const std::string sidecar = clip::findSidecar(clip.path.toStdString());
	if (sidecar.empty()) {
		return;
	}
	QFile file(QString::fromStdString(sidecar));
	if (!file.open(QIODevice::ReadOnly)) {
		return;
	}
	const QJsonObject o = QJsonDocument::fromJson(file.readAll()).object();
	if (!o.contains("bpm")) {
		return;
	}
	auto number = [&o](const char *key, double fallback) {
		const double v = o.value(key).toDouble(fallback);
		return std::isfinite(v) ? v : fallback;
	};
	clip.analysed = true;
	clip.bpm = std::max(0.0, number("bpm", 0.0));
	clip.multiplier = number("bpm_multiplier", 1.0);
	clip.downbeat = std::max(0.0, number("downbeat_start", 0.0));
}

void ClipLibrary::rescan()
{
	{
		std::lock_guard lock(mutex_);
		scanFolders_ = folders_;
		scanRequested_ = true;
	}
	wake_.notify_all();
}

std::vector<ClipFile> ClipLibrary::scanFolders(const QStringList &folders, QStringList &dirs)
{
	std::vector<ClipFile> files;
	for (const QString &root : folders) {
		if (!QFileInfo(root).isDir()) {
			continue;
		}
		const QDir rootDir(root);
		dirs << root;
		QDirIterator subdirs(root, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
		while (subdirs.hasNext() && dirs.size() < 500) {
			dirs << subdirs.next();
		}
		QDirIterator it(root, videoPatterns(), QDir::Files | QDir::Readable, QDirIterator::Subdirectories);
		std::vector<ClipFile> found;
		while (it.hasNext() && (int)(files.size() + found.size()) < kMaxFiles) {
			const QFileInfo info(it.next());
			if (info.fileName().startsWith('.')) {
				continue; // macOS resource forks (._clip.mov) and the like
			}
			ClipFile clip;
			clip.path = info.absoluteFilePath();
			clip.name = info.completeBaseName();
			clip.root = root;
			const QString dir = rootDir.relativeFilePath(info.absolutePath());
			clip.subfolder = dir == "." ? QString() : QDir::fromNativeSeparators(dir);
			clip.size = info.size();
			clip.modified = info.lastModified().toMSecsSinceEpoch();
			readSidecar(clip);
			found.push_back(std::move(clip));
		}
		// Prefer HAP: a clip with a converted sibling (name.hap.mov, .hapa.mov,
		// .hapq.mov) is listed once, as the HAP one, under the original's name.
		auto key = [](const QString &p) { return QDir::cleanPath(QDir::fromNativeSeparators(p)).toLower(); };
		QSet<QString> present;
		for (const ClipFile &c : found) {
			present.insert(key(c.path));
		}
		std::erase_if(found, [&](const ClipFile &c) {
			for (int k = 0; k < clip::kHapKindCount; ++k) {
				const QString converted =
					QString::fromStdString(clip::convertedPath(c.path.toStdString(), (clip::HapKind)k));
				if (key(converted) != key(c.path) && present.contains(key(converted))) {
					return true;
				}
			}
			return false;
		});
		for (ClipFile &c : found) {
			for (const char *tag : {".hap", ".hapa", ".hapq"}) {
				if (c.name.endsWith(tag, Qt::CaseInsensitive)) {
					c.name.chop((int)strlen(tag));
					break;
				}
			}
		}
		files.insert(files.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
	}
	return files;
}

void ClipLibrary::scanWorker()
{
	// Which folders existed at the last scan. A volume that is plugged in or
	// ejected raises no directory-changed event, so while idle the worker
	// looks every few seconds (here, not on the UI thread: a stalled network
	// volume can block a stat for a long time) and scans when that changed.
	QSet<QString> present;
	auto presentNow = [](const QStringList &folders) {
		QSet<QString> now;
		for (const QString &f : folders) {
			if (QFileInfo(f).isDir()) {
				now.insert(f);
			}
		}
		return now;
	};
	for (;;) {
		QStringList folders;
		{
			std::unique_lock lock(mutex_);
			const bool requested = wake_.wait_for(lock, std::chrono::seconds(4),
							      [this] { return stop_ || scanRequested_; });
			if (stop_) {
				return;
			}
			folders = scanFolders_;
			if (!requested) {
				lock.unlock();
				if (folders.isEmpty() || presentNow(folders) == present) {
					continue;
				}
				lock.lock();
			}
			scanRequested_ = false;
		}
		present = presentNow(folders);
		const QDateTime started = QDateTime::currentDateTimeUtc();
		QStringList dirs;
		std::vector<ClipFile> files = scanFolders(folders, dirs);
		// Thumbnails of clips no longer listed (or of an old downbeat or
		// file version) go, unless a folder is missing: an unplugged drive's
		// clips keep theirs.
		if (std::all_of(folders.begin(), folders.end(), [](const QString &f) { return QFileInfo(f).isDir(); })) {
			pruneThumbnails(files, started);
		}
		QMetaObject::invokeMethod(
			this,
			[this, folders, dirs, files = std::move(files)]() mutable {
				// A scan of folders since changed is stale; a newer one is coming.
				if (folders == folders_) {
					applyScan(std::move(files), dirs);
				}
			},
			Qt::QueuedConnection);
	}
}

void ClipLibrary::labelAndSort(std::vector<ClipFile> &files) const
{
	QCollator collator;
	collator.setNumericMode(true);
	collator.setCaseSensitivity(Qt::CaseInsensitive);
	for (ClipFile &clip : files) {
		clip.label = labels_.value(clip.path);
		if (clip.label.isEmpty()) {
			// A HAP clip shown in place of its original keeps the original's label.
			const QString stem = clip.path.left(clip.path.lastIndexOf('.')); // ".../name.hap"
			const int dot = stem.lastIndexOf('.');
			const QString tag = dot > 0 ? stem.mid(dot) : QString();
			if (tag.compare(".hap", Qt::CaseInsensitive) == 0 || tag.compare(".hapa", Qt::CaseInsensitive) == 0 ||
			    tag.compare(".hapq", Qt::CaseInsensitive) == 0) {
				const QString base = stem.left(dot) + ".";
				for (auto it = labels_.begin(); it != labels_.end(); ++it) {
					if (it.key().startsWith(base, Qt::CaseInsensitive) && it.key().indexOf('.', base.size()) < 0) {
						clip.label = it.value();
						break;
					}
				}
			}
		}
	}
	std::stable_sort(files.begin(), files.end(), [&](const ClipFile &a, const ClipFile &b) {
		if (a.root != b.root) {
			return folders_.indexOf(a.root) < folders_.indexOf(b.root);
		}
		if (a.subfolder != b.subfolder) {
			// A folder's own clips before its subfolders'.
			if (a.subfolder.isEmpty() || b.subfolder.isEmpty()) {
				return a.subfolder.isEmpty();
			}
			return collator.compare(a.subfolder, b.subfolder) < 0;
		}
		const int byLabel = collator.compare(a.displayName(), b.displayName());
		return byLabel != 0 ? byLabel < 0 : collator.compare(a.name, b.name) < 0;
	});
}

void ClipLibrary::setLabel(const QString &path, const QString &label)
{
	const QString clean = label.trimmed();
	if (clean == labels_.value(path)) {
		return;
	}
	if (clean.isEmpty()) {
		labels_.remove(path);
	} else {
		labels_.insert(path, clean);
	}
	save();
	labelAndSort(files_);
	emit filesChanged();
}

void ClipLibrary::applyScan(std::vector<ClipFile> files, const QStringList &dirs)
{
	labelAndSort(files);
	const QStringList watched = watcher_->directories();
	if (QSet<QString>(watched.begin(), watched.end()) != QSet<QString>(dirs.begin(), dirs.end())) {
		if (!watched.isEmpty()) {
			watcher_->removePaths(watched);
		}
		if (!dirs.isEmpty()) {
			watcher_->addPaths(dirs);
		}
	}
	QHash<QString, const ClipFile *> previous;
	for (const ClipFile &before : files_) {
		previous.insert(before.path, &before);
	}
	for (const ClipFile &after : files) {
		if (const ClipFile *before = previous.value(after.path)) {
			invalidateThumbnail(*before, after);
		}
	}
	if (files != files_) {
		files_ = std::move(files);
		emit filesChanged();
	}
}

double ClipLibrary::thumbnailTime(const ClipFile &clip)
{
	// The downbeat frame is the one a launch starts on.
	return clip.downbeat > 0.0 ? clip.downbeat : 0.5;
}

QString ClipLibrary::thumbnailName(const QString &path, qint64 size, qint64 modified, double time)
{
	// By path, size, date and frame time, so an edited file or a new
	// downbeat gets a new one.
	const QByteArray key = (path + "|" + QString::number(size) + "|" + QString::number(modified) + "|" +
				QString::number(std::llround(time * 1000.0)))
				       .toUtf8();
	return QCryptographicHash::hash(key, QCryptographicHash::Sha1).toHex() + ".jpg";
}

void ClipLibrary::pruneThumbnails(const std::vector<ClipFile> &files, const QDateTime &scanStarted) const
{
	if (thumbnailDir_.isEmpty()) {
		return;
	}
	QSet<QString> keep;
	for (const ClipFile &clip : files) {
		keep.insert(thumbnailName(clip.path, clip.size, clip.modified, thumbnailTime(clip)));
	}
	QDir dir(thumbnailDir_);
	for (const QFileInfo &info : dir.entryInfoList({"*.jpg"}, QDir::Files)) {
		// One saved since the scan began may be for a sidecar it read
		// before an analysis rewrote it: the next scan decides.
		if (!keep.contains(info.fileName()) && info.lastModified().toUTC() < scanStarted) {
			dir.remove(info.fileName());
		}
	}
}

void ClipLibrary::invalidateThumbnail(const ClipFile &before, const ClipFile &after)
{
	if (before.size != after.size || before.modified != after.modified || before.downbeat != after.downbeat) {
		thumbnails_.remove(after.path);
		thumbnailsAsked_.remove(after.path);
	}
}

const ClipFile *ClipLibrary::file(const QString &path) const
{
	for (const ClipFile &f : files_) {
		if (f.path == path) {
			return &f;
		}
	}
	return nullptr;
}

// --- Thumbnails ----------------------------------------------------------------

QImage ClipLibrary::thumbnail(const QString &path)
{
	auto it = thumbnails_.constFind(path);
	if (it != thumbnails_.constEnd()) {
		return *it;
	}
	if (!thumbnailsAsked_.contains(path)) {
		thumbnailsAsked_.insert(path);
		const ClipFile *clip = file(path);
		const double time = clip ? thumbnailTime(*clip) : 0.5;
		{
			std::lock_guard lock(mutex_);
			thumbnailJobs_.push_back({path, time});
		}
		wake_.notify_all();
	}
	return {};
}

void ClipLibrary::thumbnailWorker()
{
	for (;;) {
		ThumbnailJob job;
		{
			std::unique_lock lock(mutex_);
			wake_.wait(lock, [this] { return stop_ || !thumbnailJobs_.empty(); });
			if (stop_) {
				return;
			}
			job = thumbnailJobs_.front();
			thumbnailJobs_.pop_front();
		}
		const QFileInfo info(job.path);
		const QString cached = thumbnailDir_.isEmpty()
					       ? QString()
					       : thumbnailDir_ + "/" +
							 thumbnailName(job.path, info.size(),
								       info.lastModified().toMSecsSinceEpoch(), job.time);
		QImage image;
		if (!cached.isEmpty() && QFileInfo::exists(cached)) {
			image.load(cached);
		}
		if (image.isNull()) {
			clip::Thumbnail thumb;
			std::string error;
			if (clip::decodeThumbnail(job.path.toStdString(), job.time, kThumbnailWidth, kThumbnailHeight, thumb,
						  error)) {
				image = QImage(thumb.rgba.data(), thumb.width, thumb.height, thumb.width * 4,
					       QImage::Format_RGBA8888)
						.copy();
				if (!cached.isEmpty()) {
					QDir().mkpath(thumbnailDir_);
					image.save(cached, "JPG", 85);
				}
			} else {
				blog(LOG_INFO, "[vj-mixer] no thumbnail for %s: %s", job.path.toUtf8().constData(),
				     error.c_str());
			}
		}
		const QString path = job.path;
		QMetaObject::invokeMethod(
			this,
			[this, path, image] {
				// An empty image stays: the tile draws its placeholder.
				thumbnails_.insert(path, image);
				emit thumbnailReady(path);
			},
			Qt::QueuedConnection);
	}
}

// --- Analysis ------------------------------------------------------------------

void ClipLibrary::analyze(const QStringList &paths)
{
	int added = 0;
	{
		std::lock_guard lock(mutex_);
		for (const QString &path : paths) {
			if (analysisQueue_.contains(path)) {
				continue;
			}
			analysisQueue_ << path;
			analysisJobs_.push_back(path);
			++added;
		}
		if (added && analysisTotal_ == 0) {
			analysisDone_ = 0;
			errors_.clear();
		}
		analysisTotal_ += added;
	}
	if (added) {
		wake_.notify_all();
		emit analysisChanged();
	}
}

void ClipLibrary::cancelAnalysis()
{
	{
		std::lock_guard lock(mutex_);
		analysisJobs_.clear();
		cancelAnalysis_ = true;
	}
	// The running clip reports back (cancelled) and resets the counts.
	if (analysisCurrent_.isEmpty()) {
		analysisQueue_.clear();
		analysisDone_ = analysisTotal_ = 0;
		emit analysisChanged();
	}
}

void ClipLibrary::dismissAnalysisErrors()
{
	if (!errors_.isEmpty()) {
		errors_.clear();
		emit analysisChanged();
	}
}

bool ClipLibrary::queuedForAnalysis(const QString &path) const
{
	return analysisQueue_.contains(path);
}

void ClipLibrary::analysisWorker()
{
	for (;;) {
		QString path;
		{
			std::unique_lock lock(mutex_);
			wake_.wait(lock, [this] { return stop_ || !analysisJobs_.empty(); });
			if (stop_) {
				return;
			}
			path = analysisJobs_.front();
			analysisJobs_.pop_front();
			cancelAnalysis_ = false; // a cancel from here on stops this clip
		}
		QMetaObject::invokeMethod(
			this,
			[this, path] {
				analysisCurrent_ = path;
				emit analysisChanged();
			},
			Qt::QueuedConnection);

		clip::FileAnalysis analysis;
		std::string error;
		bool ok = clip::analyzeFile(path.toStdString(), cancelAnalysis_, analysis, error);
		if (ok) {
			std::string written;
			ok = clip::writeAnalysisSidecar(path.toStdString(), analysis, written);
			if (ok) {
				blog(LOG_INFO, "[vj-mixer] analysed %s: %.2f BPM x %g, written to %s",
				     path.toUtf8().constData(), analysis.result.bpm, analysis.result.multiplier,
				     written.c_str());
				// Analysed clips are also converted to HAP so they play from the GPU. The
				// sidecar is written first: the conversion copies it beside the new clip.
				// A failed conversion does not undo the analysis; it is reported.
				clip::ConvertOptions options;
				options.kind = clip::HapKind::Hap;
				const clip::ConvertResult converted = clip::convertToHap(
					path.toStdString(), options, [this](double) { return !cancelAnalysis_; });
				if (converted.cancelled || cancelAnalysis_) {
					ok = false;
					error = "cancelled";
				} else if (!converted.ok) {
					ok = false;
					error = "analysed, but HAP conversion failed: " + converted.error;
				} else if (!converted.skipped) {
					blog(LOG_INFO, "[vj-mixer] converted %s to %s", path.toUtf8().constData(),
					     converted.output.c_str());
				}
			} else {
				error = "could not write " + written;
			}
		}
		const QString message = QString::fromStdString(error);
		QMetaObject::invokeMethod(
			this, [this, path, ok, message] { analysisFinished(path, ok, message); }, Qt::QueuedConnection);
	}
}

void ClipLibrary::analysisFinished(const QString &path, bool ok, const QString &error)
{
	analysisQueue_.removeAll(path);
	analysisCurrent_.clear();
	++analysisDone_;
	if (!ok && error != "cancelled") {
		errors_ << QFileInfo(path).fileName() + ": " + error;
		blog(LOG_WARNING, "[vj-mixer] could not analyse %s: %s", path.toUtf8().constData(),
		     error.toUtf8().constData());
	}
	for (ClipFile &clip : files_) {
		if (clip.path == path) {
			const ClipFile before = clip;
			readSidecar(clip);
			invalidateThumbnail(before, clip);
		}
	}
	bool idle;
	{
		std::lock_guard lock(mutex_);
		idle = analysisJobs_.empty();
	}
	if (idle) {
		analysisQueue_.clear();
		analysisDone_ = analysisTotal_ = 0;
	}
	emit fileUpdated(path);
	emit analysisChanged();
}

} // namespace pm
