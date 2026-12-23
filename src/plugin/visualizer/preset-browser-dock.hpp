#pragma once

// The MilkDrop preset browser dock: the presets of a MilkDrop source's
// folder as a grid of thumbnails (OpenDrop VJ's and our own cache, see
// preset-library.hpp), searchable and filtered by subfolder. Hovering a
// preset plays its animated preview when one is cached; double-clicking
// (or Enter) switches the chosen MilkDrop source to it, through the
// source's load_preset procedure (milkdrop-source.cpp). Blocked presets and
// presets with a crash strike are marked, and can be unblocked from the
// context menu. Favourites are kept in
// plugin_config/obs-projection-mapping/milkdrop-favourites.json.

class QWidget;

namespace pm {
class MidiRouter;
}

namespace pm::viz {

// `midi` (may be null) lets a preset be bound to a controller pad, to play on
// a chosen MilkDrop source.
QWidget *createPresetBrowserDock(QWidget *parent, MidiRouter *midi);
// OBS_FRONTEND_EVENT_EXIT: stops polling sources before they go away.
void shutdownPresetBrowser();

} // namespace pm::viz
