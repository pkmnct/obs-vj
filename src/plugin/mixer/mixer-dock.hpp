#pragma once

#include "core/midi.hpp"

#include <QImage>
#include <QPointer>
#include <QString>
#include <QWidget>

#include <memory>
#include <string>
#include <vector>

class QCheckBox;
class QHBoxLayout;
class QLabel;
class QMenu;
class QShortcut;
class QStackedWidget;
class QTimer;

namespace pm {

class ChannelManager;
class MidiRouter;
class PreviewAtlas;
class MixerLane;
class LibraryTile;
class LibraryPanel;
class LibrarySection;
class ClipTile;
class ClipLibrary;
class MasterPanel;

// The VJ Mixer dock: a snapshot bar and one lane per channel (pre-fader
// live preview, source picker, fader and hue synced both ways with MIDI,
// grid, distort, chroma key, blend, mute, fit and media transport). It also
// fills the two panels that live in docks of their own (LibraryPanel,
// MasterPanel): the master strip, and a library of live source tiles to drag
// onto lanes.
class MixerDock : public QWidget {
	Q_OBJECT

public:
	MixerDock(ChannelManager *mixer, MidiRouter *midi, QWidget *parent = nullptr);
	~MixerDock() override;

	// The library and the master strip, each added to OBS as its own dock.
	// The panels share this dock's previews, MIDI hooks and state.
	QWidget *libraryPanel() const;
	QWidget *masterPanel() const;

	// OBS is closing: it is about to clear the scene collection, which
	// empties the mixer and would show the setup page for a moment. The
	// three panels stop repainting, so they keep their last picture until
	// OBS removes them.
	void freezeForExit();

	// The latest atlas frame; previews paint their slice of it.
	const QImage &frame() const { return frame_; }
	// Number of the atlas readback frame() holds; a request change shows
	// from two readbacks later.
	uint64_t atlasFrame() const;

	int selectedChannel() const { return selected_; }
	void selectChannel(int channel);
	// Loads on the Tempo dock's launch quantize.
	void loadIntoSelected(const std::string &uuid);
	// Loads a clip file, making its Clip source if the library has none.
	void loadClip(int channel, const QString &path);
	// Opens the filters of the clip's Clip source (made first if the clip
	// has none). Filters on that source apply whenever the clip plays, in
	// any lane, since loading a clip always reuses the same source.
	void openClipFilters(const QString &path);
	// Lets the lane's preview pick its key colour (or stops it).
	void pickKeyColor(int channel, bool picking);

	// Library management, also used by the tiles.
	const std::string &selectedSource() const { return selectedSource_; }
	void selectLibrarySource(const std::string &uuid);
	void showLibraryMenu(const std::string &uuid, const QPoint &globalPos);
	// The selected clip file; empty when a source tile (or nothing) is.
	const QString &selectedClip() const { return selectedClip_; }
	void selectClip(const QString &path);
	void showClipMenu(const QString &path, const QPoint &globalPos);
	void toggleSection(LibrarySection *section);
	void showSectionMenu(LibrarySection *section, const QPoint &globalPos);

	// MIDI learn on a control: right-click offers "Learn MIDI" for each
	// target, and a dot plus the tooltip show what drives it. With
	// `menu` false only the dot and tooltip are added (the widget has its
	// own context menu, which calls addMidiActions).
	struct MidiHookTarget {
		QString label; // "" for a single target
		midi::Target target;
	};
	void attachMidi(QWidget *widget, std::vector<MidiHookTarget> targets, bool menu = true);
	void addMidiActions(QMenu *menu, const std::vector<MidiHookTarget> &targets);
	// A "MIDI pad" submenu: learn (or forget) a pad that loads `sourceRef`
	// (a source uuid, or "file:<path>") into each lane.
	void addLoadMidiActions(QMenu *menu, const std::string &sourceRef);
	MidiRouter *midi() const { return midi_; }

signals:
	// The layout button, or setup with "Arrange docks" ticked.
	void resetLayoutRequested();
	// Setup without "Arrange docks": open the library and master docks.
	void panelsRequested();

protected:
	void showEvent(QShowEvent *event) override;
	void hideEvent(QHideEvent *event) override;
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	friend class LibraryPanel;
	friend class MasterPanel;

	void noteShown(bool lanes, bool library);
	void setAtlasActive(bool active);
	// A panel going away (OBS deletes docks in its own order).
	void libraryGone();
	void masterGone();
	// The library's tiles; none without the library panel.
	const std::vector<LibraryTile *> &tiles() const;
	QString libraryFilterText() const;
	void onStructureChanged();
	void rebuildLanes();
	void updateLanePreviews();
	void updateEscapes();
	bool anyPicking() const;
	// Queued; rebuildLibraryNow does it.
	void rebuildLibrary();
	void rebuildLibraryNow();
	bool libraryRebuildQueued_ = false;
	// Library context menus open; a rebuild waits for them.
	void execLibraryMenu(QMenu &menu, const QPoint &globalPos);
	int libraryMenus_ = 0;
	bool libraryRebuildWaiting_ = false;
	void layoutLibrary(bool force);
	void refreshLibraryBadges();
	void refreshClipTiles();
	ClipTile *clipTile(const QString &path) const;
	void repaintSelection();
	void addClipFolder();
	// Clips without a tempo in a folder (all clips with `root` empty).
	void analyseWithoutTempo(const QString &root, const QString &subfolder);
	void updateAnalysisStatus();
	void refreshControls();
	void rebuildMaster();
	void refreshMaster();
	void rebuildSnapshots();
	void updatePreviewRequests();
	void updateShowing();
	void openSettings();
	void runSetup();
	void populateAddMenu();
	void removeFromLibrary(const std::string &uuid);
	void renameSource(const std::string &uuid);
	void updateLibraryButtons();
	void refreshMidi();
	void refreshMidiStatus();
	void openMidiDialog();

	ChannelManager *mixer_;
	MidiRouter *midi_;
	std::unique_ptr<PreviewAtlas> atlas_;
	QImage frame_;
	uint64_t lastFrame_ = 0;
	QTimer *repaintTimer_;
	QTimer *hideTimer_;
	bool atlasActive_ = false; // lanes or library shown
	bool lanesShown_ = false;
	bool libraryShown_ = false;
	int selected_ = 1;

	QStackedWidget *pages_;
	QPointer<LibraryPanel> libraryPanel_; // the panels belong to OBS's docks and can go first
	QPointer<MasterPanel> masterPanel_;
	QLabel *setupStatus_;
	QLabel *setupIntro_;
	std::string introScene_; // the mix scene setupIntro_ names
	QCheckBox *arrangeDocks_;
	QHBoxLayout *snapshotBar_;
	QHBoxLayout *lanesLayout_;
	std::vector<MixerLane *> lanes_;
	QShortcut *learnEscape_ = nullptr; // anywhere in OBS: cancels MIDI learn (and a pick)
	QShortcut *pickEscape_ = nullptr;  // focus in the dock: cancels a key colour pick
	std::vector<int> laneOrder_;

	QLabel *statusLabel_;

	struct MidiHook {
		QPointer<QWidget> widget;
		QPointer<QLabel> dot;
		QString baseTip;
		std::vector<MidiHookTarget> targets;
	};
	std::vector<MidiHook> midiHooks_;
	QWidget *learnBanner_;
	QLabel *learnText_;
	QTimer *learnedTimer_;
	QWidget *bankBox_;
	QLabel *bankLabel_;
	QLabel *midiStatus_;

	std::string selectedSource_;
	QString selectedClip_;
	ClipLibrary *clips_;
};

} // namespace pm
