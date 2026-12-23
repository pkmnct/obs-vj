#pragma once

// The clip browser's model: folders of video files on this machine, each
// clip's tempo from its sidecar (clip/clip-sidecar.hpp), thumbnails, and
// batch analysis for clips without a tempo. The VJ Library lists the clips
// under "Clips" and loads them into channels as Clip sources.
//
// Folders and the library's collapsed sections are per machine, like the
// MIDI and tempo settings (plugin_config/obs-projection-mapping/
// clip-library.json): the media lives on the computer. Thumbnails are
// cached in clip-thumbnails/ next to it.

#include <QDateTime>
#include <QHash>
#include <QImage>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

class QFileSystemWatcher;
class QTimer;

namespace pm {

struct ClipFile {
	QString path;      // absolute
	QString name;      // the file name without its extension
	QString label;     // the user's label (empty = none); shown and sorted instead of `name`
	QString root;      // the clip folder it was found in
	QString subfolder; // relative to root, '/'-separated; empty in root itself
	bool analysed = false; // its sidecar has a tempo (0 = none found)
	double bpm = 0.0;
	double multiplier = 1.0;
	double downbeat = 0.0;
	qint64 size = 0;     // with `modified`: a changed file needs a new thumbnail
	qint64 modified = 0; // ms since the epoch

	double effectiveBpm() const { return bpm * multiplier; }
	const QString &displayName() const { return label.isEmpty() ? name : label; }
	bool operator==(const ClipFile &) const = default;
};

class ClipLibrary : public QObject {
	Q_OBJECT

public:
	explicit ClipLibrary(QObject *parent = nullptr);
	~ClipLibrary() override;

	// File patterns a clip folder lists, e.g. "*.mp4".
	static const QStringList &videoPatterns();

	QStringList folders() const { return folders_; }
	void addFolder(const QString &folder);
	void removeFolder(const QString &folder);
	void rescan();

	// Sorted by folder, subfolder and display name (label, else file name).
	const std::vector<ClipFile> &files() const { return files_; }
	const ClipFile *file(const QString &path) const;

	// Re-labels a clip without touching its file: the label is shown on its
	// tile and sorts it within its folder, so "01 Intro", "02 Drop" put clips
	// in a custom order. An empty label restores the file name. Labels are
	// per machine, kept by path.
	void setLabel(const QString &path, const QString &label);

	// Library sections the user collapsed, by key.
	bool collapsed(const QString &key) const { return collapsed_.contains(key); }
	void setCollapsed(const QString &key, bool collapsed);

	// The clip's thumbnail; null until it is made (thumbnailReady follows).
	QImage thumbnail(const QString &path);

	// Queues clips for analysis; the results are written to their
	// sidecars. Clips already queued are skipped.
	void analyze(const QStringList &paths);
	void cancelAnalysis();
	bool analysing() const { return analysisTotal_ > 0; }
	bool queuedForAnalysis(const QString &path) const;
	int analysisDone() const { return analysisDone_; }
	int analysisTotal() const { return analysisTotal_; }
	QString analysisCurrent() const { return analysisCurrent_; }
	// "file: reason" for each clip of the last batch that failed; kept
	// until dismissed or the next batch starts.
	const QStringList &analysisErrors() const { return errors_; }
	void dismissAnalysisErrors();

signals:
	void filesChanged();
	void thumbnailReady(const QString &path);
	// A clip's sidecar changed (after analysis): its tempo is re-read.
	void fileUpdated(const QString &path);
	void analysisChanged();

private:
	void load();
	void save() const;
	// Worker thread: lists the folders' clips (with their sidecars) and
	// the directories to watch.
	static std::vector<ClipFile> scanFolders(const QStringList &folders, QStringList &dirs);
	static void readSidecar(ClipFile &file);
	void scanWorker();
	void applyScan(std::vector<ClipFile> files, const QStringList &dirs);
	// Applies the labels and sorts: folder order, a folder's own clips
	// before its subfolders', then display name.
	void labelAndSort(std::vector<ClipFile> &files) const;
	static double thumbnailTime(const ClipFile &clip);
	static QString thumbnailName(const QString &path, qint64 size, qint64 modified, double time);
	// Deletes cached thumbnails no listed clip uses (worker thread).
	// Ones saved after scanStarted stay, for the next scan to judge.
	void pruneThumbnails(const std::vector<ClipFile> &files, const QDateTime &scanStarted) const;
	// Drops the thumbnail if the file or its downbeat (the frame shown)
	// changed since it was made.
	void invalidateThumbnail(const ClipFile &before, const ClipFile &after);
	void thumbnailWorker();
	void analysisWorker();
	void analysisFinished(const QString &path, bool ok, const QString &error);

	QStringList folders_;
	QSet<QString> collapsed_;
	QHash<QString, QString> labels_; // clip path -> label
	std::vector<ClipFile> files_;
	QFileSystemWatcher *watcher_;
	QTimer *rescanTimer_;

	QHash<QString, QImage> thumbnails_;
	QSet<QString> thumbnailsAsked_;
	QString thumbnailDir_;

	QStringList analysisQueue_; // UI thread's view: queued and running
	int analysisDone_ = 0;
	int analysisTotal_ = 0;
	QString analysisCurrent_;
	QStringList errors_;

	// Workers. Each takes jobs from its queue under mutex_.
	std::mutex mutex_;
	std::condition_variable wake_;
	bool stop_ = false;
	struct ThumbnailJob {
		QString path;
		double time;
	};
	std::deque<ThumbnailJob> thumbnailJobs_;
	std::deque<QString> analysisJobs_;
	std::atomic<bool> cancelAnalysis_{false};
	bool scanRequested_ = false;
	QStringList scanFolders_;
	std::thread thumbnailThread_;
	std::thread analysisThread_;
	std::thread scanThread_;
};

} // namespace pm
