#include "core/config-migration.hpp"
#include "plugin/module-paths.hpp"
#include "plugin/audio/audio-feed.hpp"
#include "plugin/control-dock.hpp"
#include "plugin/dock-layouts.hpp"
#include "plugin/layout-store.hpp"
#include "plugin/mapping-controller.hpp"
#include "plugin/renderer.hpp"
#include "plugin/mixer/channel-manager.hpp"
#include "plugin/mixer/compositor-filter.hpp"
#include "plugin/mixer/mixer-dock.hpp"
#include "plugin/mixer/mixer-store.hpp"
#include "plugin/midi/midi-router.hpp"
#include "plugin/tempo/beat-modulate-filter.hpp"
#include "plugin/tempo/tempo-dock.hpp"
#include "plugin/tempo/tempo-service.hpp"
#include "plugin/clip/clip-source.hpp"
#include "plugin/visualizer/milkdrop-source.hpp"
#include "plugin/visualizer/preset-browser-dock.hpp"

#include <obs-frontend-api.h>
#include <obs-hotkey.h>
#include <obs-module.h>

#include <QAction>
#include <QCoreApplication>
#include <QMainWindow>
#include <QMenu>
#include <QMetaObject>
#include <QPointer>
#include <QString>
#include <QWidget>

#include <functional>
#include <string>
#include <tuple>
#include <vector>

OBS_DECLARE_MODULE()

MODULE_EXPORT const char *obs_module_name(void)
{
	return "OBS VJ";
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return "VJ mixer, clips, beat and audio sync, MilkDrop visuals and projection mapping";
}

namespace {

// In saved scene collections, like the dock and hotkey ids below: never renamed.
constexpr const char *kSaveKey = "projection-mapping";
constexpr const char *kMixerSaveKey = "vj-mixer";
constexpr int kSnapshotHotkeys = 8;

// Owned by the OBS main window, which Qt destroys before OBS unloads
// modules; QPointer turns that into a null check instead of a dangling
// pointer.
QPointer<pm::MappingController> controller;
QPointer<pm::ChannelManager> mixer;
QPointer<pm::MixerDock> mixerDock;
QPointer<pm::MidiRouter> midiRouter;

// Global hotkeys. Output windows are frameless, topmost and hide the
// cursor, so there must always be a way to turn them off from the keyboard.
struct Hotkey {
	const char *name;
	const char *description;
	const char *saveKey;
	const char *defaultKey; // OBS key name, or nullptr for unbound
	std::function<void(pm::MappingController *)> action;
	obs_hotkey_id id = OBS_INVALID_HOTKEY_ID;
};

Hotkey hotkeys[] = {
	{"projection_mapping.outputs_off", "Projection Mapping: Turn outputs off", "hotkey_outputs_off", "OBS_KEY_F12",
	 [](pm::MappingController *c) { c->setLive(false); }},
	{"projection_mapping.toggle_live", "Projection Mapping: Toggle outputs live", "hotkey_toggle_live", nullptr,
	 [](pm::MappingController *c) { c->setLive(!c->live()); }},
	{"projection_mapping.toggle_test_pattern", "Projection Mapping: Toggle test pattern",
	 "hotkey_toggle_test_pattern", nullptr, [](pm::MappingController *c) { c->setTestPattern(!c->testPattern()); }},
};

// VJ mixer hotkeys: blackout and snapshot recall. Built at load, since the
// snapshot ones are numbered; unbound by default.
struct MixerHotkey {
	std::string name;
	std::string description;
	std::string saveKey;
	std::function<void(pm::ChannelManager *)> action;
	obs_hotkey_id id = OBS_INVALID_HOTKEY_ID;
};

std::vector<MixerHotkey> mixerHotkeys;

void buildMixerHotkeys()
{
	mixerHotkeys.push_back({"vj_mixer.blackout", "VJ Mixer: Blackout", "hotkey_blackout",
				[](pm::ChannelManager *m) { m->toggleBlackout(); }});
	for (int n = 1; n <= kSnapshotHotkeys; ++n) {
		const std::string number = std::to_string(n);
		mixerHotkeys.push_back({"vj_mixer.recall_snapshot_" + number, "VJ Mixer: Recall snapshot " + number,
					"hotkey_recall_snapshot_" + number,
					[n](pm::ChannelManager *m) { m->recallSnapshot(n - 1); }});
	}
}

void onMixerHotkey(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (!pressed) {
		return;
	}
	auto *hotkey = static_cast<MixerHotkey *>(data);
	QMetaObject::invokeMethod(
		qApp,
		[hotkey] {
			if (mixer) {
				hotkey->action(mixer);
			}
		},
		Qt::QueuedConnection);
}

void onHotkey(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (!pressed) {
		return;
	}
	auto *hotkey = static_cast<Hotkey *>(data);
	// Hotkeys fire on the OBS hotkey thread; the controller is UI-thread only.
	QMetaObject::invokeMethod(
		qApp,
		[hotkey] {
			if (controller) {
				hotkey->action(controller);
			}
		},
		Qt::QueuedConnection);
}

void loadHotkey(Hotkey &hotkey, obs_data_t *data)
{
	obs_data_array_t *bindings = data ? obs_data_get_array(data, hotkey.saveKey) : nullptr;
	if (!bindings && hotkey.defaultKey) {
		// Default: Ctrl+Shift+<key>.
		bindings = obs_data_array_create();
		obs_data_t *binding = obs_data_create();
		obs_data_set_string(binding, "key", hotkey.defaultKey);
		obs_data_set_bool(binding, "control", true);
		obs_data_set_bool(binding, "shift", true);
		obs_data_array_push_back(bindings, binding);
		obs_data_release(binding);
	}
	if (bindings) {
		obs_hotkey_load(hotkey.id, bindings);
		obs_data_array_release(bindings);
	}
}

void onMixerSave(obs_data_t *saveData, bool saving)
{
	if (!mixer) {
		return;
	}
	if (saving) {
		obs_data_t *data = pm::mixerToData(mixer->stateForSave());
		for (MixerHotkey &hotkey : mixerHotkeys) {
			obs_data_array_t *bindings = obs_hotkey_save(hotkey.id);
			obs_data_set_array(data, hotkey.saveKey.c_str(), bindings);
			obs_data_array_release(bindings);
		}
		obs_data_set_obj(saveData, kMixerSaveKey, data);
		obs_data_release(data);
		return;
	}

	obs_data_t *data = obs_data_get_obj(saveData, kMixerSaveKey);
	mixer->setState(pm::mixerFromData(data));
	for (MixerHotkey &hotkey : mixerHotkeys) {
		obs_data_array_t *bindings = data ? obs_data_get_array(data, hotkey.saveKey.c_str()) : nullptr;
		if (bindings) {
			obs_hotkey_load(hotkey.id, bindings);
			obs_data_array_release(bindings);
		}
	}
	obs_data_release(data);
}

void onSave(obs_data_t *saveData, bool saving, void *)
{
	onMixerSave(saveData, saving);
	if (!controller) {
		return;
	}

	if (saving) {
		obs_data_t *data = pm::layoutToData(controller->layout());
		obs_data_set_bool(data, "live", controller->live());
		obs_data_set_string(data, "live_monitors", controller->monitorFingerprint().toUtf8().constData());
		obs_data_set_bool(data, "test_pattern", controller->testPattern());
		for (Hotkey &hotkey : hotkeys) {
			obs_data_array_t *bindings = obs_hotkey_save(hotkey.id);
			obs_data_set_array(data, hotkey.saveKey, bindings);
			obs_data_array_release(bindings);
		}
		obs_data_set_obj(saveData, kSaveKey, data);
		obs_data_release(data);
		return;
	}

	// Apply the layout synchronously so any save that happens before the
	// event loop runs again sees this collection's layout, not an empty one.
	obs_data_t *data = obs_data_get_obj(saveData, kSaveKey);
	controller->setLayout(pm::layoutFromData(data));
	controller->setTestPattern(data && obs_data_get_bool(data, "test_pattern"));
	for (Hotkey &hotkey : hotkeys) {
		loadHotkey(hotkey, data);
	}
	const bool live = data && obs_data_get_bool(data, "live");
	// Saves from before the fingerprint have none: treated as changed.
	const QString monitors = QString::fromUtf8(data ? obs_data_get_string(data, "live_monitors") : "");
	obs_data_release(data);

	// Only opening windows is deferred: collection loading can happen
	// before the main window is shown.
	QMetaObject::invokeMethod(
		controller.data(),
		[live, monitors] {
			if (controller) {
				controller->restoreLive(live, monitors);
			}
		},
		Qt::QueuedConnection);
}

void onFrontendEvent(enum obs_frontend_event event, void *)
{
	if (!controller) {
		return;
	}
	switch (event) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
		pm::showSplitDocksOnce(static_cast<QMainWindow *>(obs_frontend_get_main_window()));
		break;
	case OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN:
		// The first event of OBS closing, just before it clears the scene
		// collection: keep the VJ panels from flashing their setup page.
		if (mixerDock) {
			mixerDock->freezeForExit();
		}
		break;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
		controller->resetForCollectionChange();
		if (mixer) {
			mixer->resetForCollectionChange();
		}
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		// Displays, textures and the effect must be released while
		// graphics is alive. The frontend drops save callbacks after
		// this, so unhook here.
		controller->shutdown();
		if (midiRouter) {
			midiRouter->shutdown();
		}
		if (mixer) {
			mixer->shutdown();
		}
		pm::viz::shutdownPresetBrowser();
		pm::viz::shutdownMilkdrop();
		pm::tempo::Service::shutdown();
		// Line-in capture sources go while libobs still has its sources.
		pm::audio::Feed::shutdownAll();
		pm::render::shutdown();
		obs_frontend_remove_save_callback(onSave, nullptr);
		for (Hotkey &hotkey : hotkeys) {
			obs_hotkey_unregister(hotkey.id);
			hotkey.id = OBS_INVALID_HOTKEY_ID;
		}
		for (MixerHotkey &hotkey : mixerHotkeys) {
			obs_hotkey_unregister(hotkey.id);
			hotkey.id = OBS_INVALID_HOTKEY_ID;
		}
		break;
	default:
		break;
	}
}

// The settings folder from when the plugin was called obs-projection-mapping.
void takeOverOldConfig()
{
	const QString path = pm::moduleConfigPath("");
	if (path.isEmpty()) {
		return;
	}
	std::string error;
	switch (pm::migrateConfigFolder(std::filesystem::path(path.toStdU16String()), "obs-projection-mapping", error)) {
	case pm::ConfigMigration::Moved:
		blog(LOG_INFO, "[obs-vj] took over the settings of obs-projection-mapping, the plugin's old name");
		break;
	case pm::ConfigMigration::Failed:
		blog(LOG_WARNING, "[obs-vj] could not take over the settings in plugin_config/obs-projection-mapping: %s",
		     error.c_str());
		break;
	case pm::ConfigMigration::Nothing:
		break;
	}
}

} // namespace

bool obs_module_load(void)
{
	// Two installed copies (say one in obs-plugins and an older one in
	// a system-wide folder) would each open an output window per display. The Qt
	// application is shared, so the second copy can tell and stand down.
	// The name is the plugin's old one, so that a copy installed under it
	// counts too.
	constexpr const char *kLoadedProperty = "obs-projection-mapping.loaded";
	if (qApp && qApp->property(kLoadedProperty).toBool()) {
		blog(LOG_ERROR, "[obs-vj] another copy of this plugin is already loaded; not loading this "
				"one (%s). Remove one of the copies.",
		     obs_get_module_binary_path(obs_current_module()));
		return false;
	}
	if (qApp) {
		qApp->setProperty(kLoadedProperty, true);
	}

	takeOverOldConfig(); // before anything reads its settings

	if (!pm::render::init()) {
		return false;
	}

	pm::tempo::Service::startup();
	pm::tempo::registerBeatModulateFilter();
	pm::mixer::registerCompositorFilter();
	pm::clip::registerSource();
	pm::viz::registerMilkdropSource();

	auto *mainWindow = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	controller = new pm::MappingController(mainWindow);

	auto *dock = new pm::ControlDock(controller, mainWindow, mainWindow);
	obs_frontend_add_dock_by_id("projection-mapping", "Projection Mapping", dock);

	mixer = new pm::ChannelManager(mainWindow);
	midiRouter = new pm::MidiRouter(mixer, mainWindow);
	midiRouter->load();
	mixerDock = new pm::MixerDock(mixer, midiRouter, mainWindow);
	// A dock OBS refuses (its id taken) is not OBS's to delete; the panels
	// would otherwise live on, holding their sources as showing.
	QWidget *libraryPanel = mixerDock->libraryPanel();
	QWidget *masterPanel = mixerDock->masterPanel();
	if (!obs_frontend_add_dock_by_id("vj-mixer", "VJ Mixer", mixerDock)) {
		blog(LOG_ERROR, "[obs-vj] could not add the VJ Mixer dock");
		delete libraryPanel;
		delete masterPanel;
		delete mixerDock;
	} else {
		for (auto [id, title, panel] : {std::tuple{"vj-library", "VJ Library", libraryPanel},
						std::tuple{"vj-master", "VJ Master", masterPanel}}) {
			if (!obs_frontend_add_dock_by_id(id, title, panel)) {
				blog(LOG_ERROR, "[obs-vj] could not add the %s dock", title);
				delete panel;
			}
		}
		QObject::connect(mixerDock, &pm::MixerDock::resetLayoutRequested, mainWindow,
				 [mainWindow] { pm::resetVjLayout(mainWindow); });
		QObject::connect(mixerDock, &pm::MixerDock::panelsRequested, mainWindow,
				 [mainWindow] { pm::showSplitDocks(mainWindow); });
	}

	auto *tempoDock = new pm::tempo::TempoDock(mainWindow);
	if (!obs_frontend_add_dock_by_id("pm-tempo", "Tempo", tempoDock)) {
		blog(LOG_ERROR, "[obs-vj] could not add the Tempo dock");
		delete tempoDock;
	}
	pm::tempo::addTempoStatusBar(mainWindow);

	QWidget *presetDock = pm::viz::createPresetBrowserDock(mainWindow);
	if (!obs_frontend_add_dock_by_id("pm-milkdrop-presets", "MilkDrop Presets", presetDock)) {
		blog(LOG_ERROR, "[obs-vj] could not add the MilkDrop Presets dock");
		delete presetDock;
	}

	auto *action = static_cast<QAction *>(obs_frontend_add_tools_menu_qaction("Projection Mapping Editor"));
	QObject::connect(action, &QAction::triggered, [mainWindow] {
		if (controller) {
			pm::showEditorWindow(controller, mainWindow);
		}
	});

	auto *layoutsAction = static_cast<QAction *>(obs_frontend_add_tools_menu_qaction("Dock Layouts"));
	layoutsAction->setMenu(pm::createDockLayoutsMenu(mainWindow));

	for (Hotkey &hotkey : hotkeys) {
		hotkey.id = obs_hotkey_register_frontend(hotkey.name, hotkey.description, onHotkey, &hotkey);
	}
	buildMixerHotkeys();
	for (MixerHotkey &hotkey : mixerHotkeys) {
		hotkey.id = obs_hotkey_register_frontend(hotkey.name.c_str(), hotkey.description.c_str(),
							 onMixerHotkey, &hotkey);
	}

	obs_frontend_add_save_callback(onSave, nullptr);
	obs_frontend_add_event_callback(onFrontendEvent, nullptr);

	blog(LOG_INFO, "[obs-vj] loaded (version %s)", PM_VERSION);
	return true;
}

void obs_module_unload(void)
{
	// Normally already done on OBS_FRONTEND_EVENT_EXIT; harmless if not
	// (render::shutdown is idempotent and a no-op without graphics).
	pm::tempo::Service::shutdown();
	pm::audio::Feed::shutdownAll();
	pm::render::shutdown();
	pm::clip::shutdownSources();
	pm::viz::unloadMilkdrop();
}
