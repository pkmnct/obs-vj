#pragma once

class QMainWindow;
class QMenu;

namespace pm {

// Arranges the plugin's docks (VJ Mixer, VJ Library, VJ Master and
// Projection Mapping) in a default VJ layout and leaves OBS's own docks
// where they are. The arrangement before the reset is kept, so
// restorePreviousDockLayout can undo it.
void resetVjLayout(QMainWindow *mainWindow);
void restorePreviousDockLayout(QMainWindow *mainWindow);

// Opens VJ Library and VJ Master next to VJ Mixer, each unless already
// open; nothing else moves. False if a dock is missing.
bool showSplitDocks(QMainWindow *mainWindow);

// Once, on the first start with the split docks: if VJ Mixer is open (even
// in a background tab), runs showSplitDocks. Their controls used to be
// inside VJ Mixer, and OBS keeps docks a saved layout does not mention
// hidden. Call once OBS has restored its layout.
void showSplitDocksOnce(QMainWindow *mainWindow);

// The plugin's docks fill in after OBS restores the layout (the mixer builds
// its lanes once the scene collection loads), which resizes them and the
// docks around them. saveDockSizes records the sizes of the docked ones (call
// as OBS exits); restoreDockSizes puts them back, now and again a moment
// later, once their contents are built (call when OBS finishes loading).
void saveDockSizes(QMainWindow *mainWindow);
void restoreDockSizes(QMainWindow *mainWindow);

// Named snapshots of the OBS main window's dock arrangement (which docks
// are shown, where, and which are floating), so a layout can be switched
// to and from the everyday one. Presets are global, not per scene
// collection, and live in the plugin's config folder.
//
// Returns the submenu to attach to a Tools menu action; it has Reset VJ
// Layout and Restore Previous Layout, then lists the saved layouts, with
// Save and Delete entries.
QMenu *createDockLayoutsMenu(QMainWindow *mainWindow);

} // namespace pm
