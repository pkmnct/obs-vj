#pragma once

#include "core/mixer.hpp"

#include <obs.hpp>

#include <QObject>
#include <QSize>
#include <QString>
#include <QStringList>

#include <atomic>
#include <map>
#include <string>
#include <vector>

class QTimer;

namespace pm {

// Live values of one channel, read from its OBS scenes and filters.
struct ChannelControls {
	int number = 0;
	bool exists = false; // CH n and CH n FX scenes are present
	std::string sourceUuid;
	QString sourceName;
	bool sourceMissing = false; // assigned, but the source was deleted

	double opacity = 1.0; // Opacity filter on CH n (F faders)
	bool visible = true;  // CH n item in the mix scene (mute)
	bool inMix = false;   // CH n has an item in the mix scene
	double hue = 0.0;     // Color Correction on CH n FX (K knobs)

	bool gridAvailable = false;
	bool gridEnabled = false;
	int gridWidth = 2, gridHeight = 2;
	bool distortAvailable = false;
	bool distortEnabled = false;
	double distortAmount = 0.0; // the shader's threshold, 0..100

	// Chroma Key on CH n FX, applied before the other effects so it keys
	// the source's own colours.
	bool keyAvailable = false;
	bool keyEnabled = false;
	std::string keyColorType = "green"; // green, blue, magenta or custom
	uint32_t keyColor = 0x00FF00;       // the colour keyed, 0xBBGGRR as OBS stores it
	int keySimilarity = 400, keySmoothness = 80, keySpill = 100; // 1..1000

	std::string blend = "normal";
	int transitionMs = 0; // effective (channel or global default)
	bool transitionIsDefault = true;
	FitMode fit = FitMode::Fit;

	bool media = false; // loaded source has media controls
	bool hasSpeed = false;
	double speed = 100.0;
	obs_media_state mediaState = OBS_MEDIA_STATE_NONE;
};

// A filter on the mix scene shown on the master strip, with the one
// parameter worth a knob during a show.
struct MasterFilter {
	std::string name;
	bool enabled = false;
	std::string key; // empty: on/off only
	double value = 0.0, minimum = 0.0, maximum = 1.0;
	bool integer = false;
};

// Keeps the channel scenes, their filters and the mix scene items in step
// with the mixer state, and implements every mixer action. UI-thread only.
//
// Structure (created by name, only what is missing):
//   <mix scene> holds CH 1..CH n as nested scene items, CH 1 at the bottom,
//               and the Master filter last
//   CH n        Opacity filter; holds CH n FX
//   CH n FX     Chroma Key, Color Correction, Grid, Distort filters; holds
//               the source
//   VJ Library  holds every library source so none is destroyed while
//               not loaded anywhere
class ChannelManager : public QObject {
	Q_OBJECT

public:
	explicit ChannelManager(QObject *parent = nullptr);
	~ChannelManager() override;

	// --- State and lifecycle ----------------------------------------------

	const MixerState &state() const { return state_; }
	bool configured() const { return state_.configured; }

	// The state to save: current item placements are captured first, so
	// moving a source by hand in OBS is remembered.
	MixerState stateForSave();

	// Replaces the state (collection load). OBS objects are looked up and
	// watched on the next event loop turn.
	void setState(MixerState state);

	// Returns false (with a reason in `error`) and changes nothing if the
	// new mix scene cannot be used (see mixSceneProblem) or raising the
	// channel count would take over scenes the mixer did not make.
	bool setSettings(const MixerSettings &settings, QString *error = nullptr);

	// Sets the VJ Mixer up in this collection: creates the mix scene if
	// missing (an existing one must be empty) and the empty channels and
	// the library (refusing if scenes with their names exist). The program
	// is never switched; in studio mode the mix scene is previewed.
	// Nothing already in the collection is removed or changed. Returns false (with a reason) if it cannot
	// run. `report` says what was done.
	bool setUp(QString *report);

	// Scene collection is being unloaded.
	void resetForCollectionChange();
	// OBS is exiting.
	void shutdown();

	// --- Channels ---------------------------------------------------------

	int shownCount() const;
	// Shown channel numbers in the mix scene's order (bottom first); the
	// dock follows this, so reordering CH items in OBS reorders lanes.
	std::vector<int> laneOrder() const;
	ChannelControls controls(int channel) const;

	void assign(int channel, const std::string &sourceUuid);
	void clearChannel(int channel);
	// Loads a source as a performer does: on the Tempo dock's launch
	// quantize boundary (at once if that is off). A Clip source not on air
	// is pre-rolled so it is decoding by then, launched with its downbeat
	// on that beat, and swapped in once its first frame is out. A newer
	// load into the channel replaces a waiting one.
	void load(int channel, const std::string &sourceUuid);
	// Loads waiting for their boundary: channel -> source.
	std::map<int, std::string> pendingLoads() const;

	void setOpacity(int channel, double opacity);
	void setVisible(int channel, bool visible);
	void setHue(int channel, double hue);
	void setGridEnabled(int channel, bool enabled);
	void setGridSize(int channel, int width, int height);
	void setDistortEnabled(int channel, bool enabled);
	void setDistortAmount(int channel, double amount);
	void setKeyEnabled(int channel, bool enabled);
	// "green", "blue" or "magenta".
	void setKeyPreset(int channel, const std::string &type);
	// A custom key colour, 0xBBGGRR.
	void setKeyColor(int channel, uint32_t color);
	void setKeySimilarity(int channel, int value);
	void setKeySmoothness(int channel, int value);
	void setKeySpill(int channel, int value);
	void setBlend(int channel, const std::string &blend);
	void setTransitionMs(int channel, int ms); // -1 = global default
	void setFit(int channel, FitMode fit);
	// Fit -> Fill -> Stretch -> Fit (a free placement goes to Fit).
	void cycleFit(int channel);
	// Clears the loaded source's transform and crop and sizes it to the full
	// output the default way (settings.defaultFit).
	void resetPlacement(int channel);
	// Loads the next (+1) or previous (-1) library source, wrapping.
	void stepSource(int channel, int direction);

	void openChannelFilters(int channel);
	void openSourceFilters(int channel);

	void mediaPlayPause(int channel);
	void mediaRestart(int channel);
	void mediaPrevious(int channel);
	void mediaNext(int channel);
	void setSpeed(int channel, double percent);

	// CH n FX, rendered by the lane previews (pre-fader).
	OBSSource previewSource(int channel) const;
	// The loaded source as the key sees it, for picking the key colour.
	OBSSource keySampleSource(int channel) const;

	// --- Library ------------------------------------------------------------

	// The library, sorted by name; deleted sources are skipped.
	std::vector<OBSSource> librarySources() const;
	// Video inputs and scenes (not the plugin's own or the mix scene) that
	// are not in the library yet, sorted by name.
	std::vector<OBSSource> addableSources() const;
	bool inLibrary(const std::string &uuid) const;
	std::vector<int> channelsWithSource(const std::string &uuid) const;

	void addToLibrary(obs_source_t *source);
	// Creates an input of the given type, adds it to the library and opens
	// its properties. Returns null if the type cannot be created.
	OBSSource createSource(const char *type, const std::string &name);
	// A name not used by any source: `base`, or `base 2`, `base 3`, ...
	static std::string uniqueSourceName(const std::string &base);

	// The library's Clip source playing `path` (the first, if several do),
	// or null.
	OBSSource clipSourceFor(const QString &path) const;
	// A Clip source for `path`, named after the file and added to the
	// library (its properties are not opened). Null if it cannot be made.
	OBSSource createClipSource(const QString &path);
	// A saved reference to a source, as a MIDI "load source" binding keeps
	// it: a source uuid, or "file:<path>" for a clip file. Returns the
	// source's uuid, or empty. `create` makes the file's Clip source if the
	// library has none.
	std::string resolveSourceRef(const std::string &ref, bool create);
	// Whether the reference can be resolved (a source that exists, or a file
	// that does).
	bool sourceRefAvailable(const std::string &ref) const;
	// The file a Clip source plays; empty for other sources.
	static QString clipFile(obs_source_t *source);

	struct LibraryRemoval {
		std::vector<int> loadedIn;  // channels (shown or not) using it
		bool deletesSource = false; // in no scene but the library: OBS frees it
	};
	LibraryRemoval checkRemoval(const std::string &uuid) const;
	// Removes from the library; refused (false) while loaded in a channel.
	bool removeFromLibrary(const std::string &uuid);
	bool renameSource(const std::string &uuid, const std::string &name, QString *error);
	void openSourceProperties(const std::string &uuid);
	void openSourceFiltersByUuid(const std::string &uuid);

	// --- Master -------------------------------------------------------------

	std::vector<MasterFilter> masterFilters() const;
	void setMasterFilterEnabled(const std::string &name, bool enabled);
	void setMasterFilterValue(const std::string &name, double value);

	double masterLevel() const { return state_.masterLevel; }
	void setMasterLevel(double level);
	bool blackedOut() const { return blackout_; }
	void toggleBlackout();

	// --- Snapshots ----------------------------------------------------------

	void saveSnapshot(const std::string &name);
	void overwriteSnapshot(int index);
	// With launch quantize set in the Tempo dock, the recall waits for the
	// next beat or bar; a newer recall replaces a waiting one.
	void recallSnapshot(int index);
	// Recalls the snapshot after (+1) or before (-1) the last one recalled.
	void stepSnapshot(int direction);
	void renameSnapshot(int index, const std::string &name);
	void deleteSnapshot(int index);

	// --- Status -------------------------------------------------------------

	bool shaderFilterAvailable() const;
	bool gridShaderFound() const;
	bool distortShaderFound() const;
	// The shader files the effects use: the path in the settings, or the
	// built-in one (empty if that is missing, such as an obs-shaderfilter
	// without its examples).
	std::string gridShaderPath() const;
	std::string distortShaderPath() const;
	QSize canvasSize() const;

signals:
	void stateReplaced();    // another collection's state was loaded
	void structureChanged(); // configured, channels, assignments, lane order
	void controlsChanged();  // values changed in OBS (MIDI, dock, filters dialog)
	void masterChanged();
	void snapshotsChanged();
	void canvasChanged(QSize size);
	void pendingLoadsChanged();

private:
	struct PendingLoad {
		std::string uuid;
		OBSSource preroll; // a Clip source held showing until it is loaded
		uint64_t dueNs = 0;
		QTimer *timer = nullptr;
	};
	void cancelPendingLoad(int channel);
	void cancelPendingLoads();
	void checkPendingLoad(int channel);

	struct PendingSwap {
		int64_t outgoingItem = 0;
		QTimer *timer = nullptr;
	};

	void attach();  // look up and watch OBS objects for the current state
	void detach();  // stop watching
	void ensureStructure();
	// Names of CH n / CH n FX scenes for first..last that already exist;
	// with allowOwn, the mixer's own (from an earlier, higher count) pass.
	QStringList takenChannelScenes(int first, int last, bool allowOwn) const;
	// Why `name` cannot be the mix scene, or empty if it can: one of the
	// mixer's own scene names, a non-scene source, or a scene with sources
	// (other than the current mix scene).
	QString mixSceneProblem(const std::string &name) const;
	void ensureChannel(int channel);
	void ensureLibrary();
	void ensureMaster();
	void applyHiddenChannels();
	void watch();
	static void onObsChange(void *data, calldata_t *);
	static void onObsStructure(void *data, calldata_t *);
	void queueRefresh(bool structure);
	void edited(); // state changed: schedule a collection save

	OBSSourceAutoRelease sceneSource(const std::string &name) const;
	OBSSourceAutoRelease mixSource() const;
	OBSSourceAutoRelease filter(int channel, const char *name) const;
	OBSSourceAutoRelease keyFilter(int channel) const; // null unless it is a Chroma Key filter
	OBSSourceAutoRelease compositorFilter() const;
	std::string blendOf(int channel) const; // fixed-function or shader mode key
	obs_sceneitem_t *mixItem(int channel) const;    // not referenced
	// A channel faded out completely (its own fader or the master) is hidden, so
	// its sources stop rendering; fading up shows it again. `userVisible` -1 keeps
	// the channel's own visible/mute state, 0 or 1 sets it.
	void applyFade(int channel, int userVisible = -1);
	void applyFadeAll();
	double masterOpacity() const;
	obs_sceneitem_t *loadedItem(int channel) const; // not referenced
	OBSSourceAutoRelease loadedSource(int channel) const;
	void updateFilter(obs_source_t *filter, const char *key, double value, bool integer = false);

	CanvasSize canvas() const;
	void capturePlacement(int channel);
	void applyPlacement(obs_sceneitem_t *item, const std::string &uuid);
	void finishPendingSwap(int channel);
	void addToLibraryScene(obs_source_t *source);
	bool ownScene(const std::string &name) const; // CH n, CH n FX, library, mix
	void checkCanvas();
	void refitAll();

	ChannelSnapshot captureChannel(int channel) const;
	Snapshot captureAll(const std::string &name) const;
	void applyFx(int channel, const ChannelSnapshot &target);

	void animateMaster(double target, int ms);

	MixerState state_;
	std::vector<OBSSignal> signals_;
	std::atomic<bool> refreshQueued_ = false;
	std::atomic<bool> structureQueued_ = false;
	std::map<int, PendingSwap> pendingSwaps_;
	std::map<int, PendingLoad> pendingLoads_;
	QTimer *saveTimer_;
	QTimer *canvasTimer_;
	QTimer *masterTimer_;
	QSize lastCanvas_;

	bool blackout_ = false;
	double masterFrom_ = 1.0, masterTo_ = 1.0;
	qint64 masterStartMs_ = 0;
	int masterDurationMs_ = 0;
	bool attaching_ = false;
	std::atomic<unsigned> generation_ = 0; // bumped on collection change, cancels queued work
	int lastSnapshot_ = -1;
	void recallSnapshotNow(int index);
	QTimer *launchTimer_ = nullptr;
	int pendingSnapshot_ = -1;
};

} // namespace pm
