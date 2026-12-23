#include "plugin/dock-layouts.hpp"
#include "plugin/module-paths.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/config-file.h>

#include <QAction>
#include <QByteArray>
#include <QDockWidget>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMainWindow>
#include <QMenu>
#include <QMessageBox>
#include <QSaveFile>
#include <QTimer>

#include <algorithm>
#include <utility>
#include <vector>

namespace pm {

namespace {

// Bumped if the state format ever needs migrating. The state itself is
// Qt's QMainWindow::saveState() data, versioned by Qt.
constexpr int kDockStateVersion = 1;

// The layout before the first reset since the last restore, in memory only:
// it is for undoing resets in this session, not a saved layout. Further
// resets keep it, so it is never a reset layout.
QByteArray previousState;

struct Preset {
	QString name;
	QByteArray state;
};

QString storePath()
{
	return moduleConfigPath("dock-layouts.json");
}

QDockWidget *dockNamed(QMainWindow *window, const char *name)
{
	return window->findChild<QDockWidget *>(name);
}

// "Open" as the Docks menu shows it: true even in a background tab or a
// minimized window, where the dock is not visible.
bool isOpen(QDockWidget *dock)
{
	return dock && dock->toggleViewAction()->isChecked();
}

// False if the file exists but cannot be read; saving over it then would
// lose every preset in it.
bool loadPresets(std::vector<Preset> &presets)
{
	presets.clear();
	QFile file(storePath());
	if (!file.exists()) {
		return true;
	}
	if (!file.open(QIODevice::ReadOnly)) {
		return false;
	}
	QJsonParseError error;
	const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
	if (error.error != QJsonParseError::NoError || !document.isObject()) {
		return false;
	}
	const QJsonObject root = document.object();
	for (const QJsonValue &value : root.value("presets").toArray()) {
		const QJsonObject o = value.toObject();
		Preset p{o.value("name").toString(), QByteArray::fromBase64(o.value("state").toString().toLatin1())};
		if (!p.name.isEmpty() && !p.state.isEmpty()) {
			presets.push_back(std::move(p));
		}
	}
	return true;
}

void warnUnreadable(QWidget *parent)
{
	QMessageBox::warning(parent, "Dock layouts",
			     QString("The dock layouts file cannot be read, so it was left as it is:\n%1\n"
				     "Fix or remove it to save layouts again.")
				     .arg(QDir::toNativeSeparators(storePath())));
}

bool savePresets(const std::vector<Preset> &presets)
{
	const QString path = storePath();
	if (path.isEmpty()) {
		return false;
	}
	QDir().mkpath(QFileInfo(path).absolutePath());

	QJsonArray array;
	for (const Preset &p : presets) {
		array.append(QJsonObject{{"name", p.name}, {"state", QString::fromLatin1(p.state.toBase64())}});
	}
	QSaveFile file(path);
	if (!file.open(QIODevice::WriteOnly)) {
		return false;
	}
	file.write(QJsonDocument(QJsonObject{{"version", kDockStateVersion}, {"presets", array}}).toJson());
	return file.commit();
}

void saveCurrent(QMainWindow *window)
{
	std::vector<Preset> presets;
	if (!loadPresets(presets)) {
		warnUnreadable(window);
		return;
	}
	bool ok = false;
	const QString name = QInputDialog::getText(window, "Save dock layout", "Name:", QLineEdit::Normal, "VJ", &ok).trimmed();
	if (!ok || name.isEmpty()) {
		return;
	}

	auto existing = std::find_if(presets.begin(), presets.end(), [&](const Preset &p) { return p.name == name; });
	if (existing != presets.end() &&
	    QMessageBox::question(window, "Save dock layout",
				  QString("A layout named \"%1\" exists. Replace it?").arg(name)) != QMessageBox::Yes) {
		return;
	}
	Preset preset{name, window->saveState(kDockStateVersion)};
	if (existing != presets.end()) {
		*existing = std::move(preset);
	} else {
		presets.push_back(std::move(preset));
	}
	if (!savePresets(presets)) {
		QMessageBox::warning(window, "Save dock layout", "Could not write the dock layouts file.");
	}
}

void apply(QMainWindow *window, const Preset &preset)
{
	if (!window->restoreState(preset.state, kDockStateVersion)) {
		QMessageBox::warning(window, "Dock layout", QString("Could not apply \"%1\".").arg(preset.name));
	} else {
		previousState.clear(); // the next reset saves this layout, not an older one
	}
}

void remove(QMainWindow *window, const QString &name)
{
	if (QMessageBox::question(window, "Delete dock layout", QString("Delete the layout \"%1\"?").arg(name)) !=
	    QMessageBox::Yes) {
		return;
	}
	std::vector<Preset> presets;
	if (!loadPresets(presets)) {
		warnUnreadable(window);
		return;
	}
	std::erase_if(presets, [&](const Preset &p) { return p.name == name; });
	if (!savePresets(presets)) {
		QMessageBox::warning(window, "Dock layout", "Could not write the dock layouts file.");
	}
}

} // namespace

void resetVjLayout(QMainWindow *window)
{
	QDockWidget *mixer = dockNamed(window, "vj-mixer");
	QDockWidget *library = dockNamed(window, "vj-library");
	QDockWidget *master = dockNamed(window, "vj-master");
	QDockWidget *mapping = dockNamed(window, "projection-mapping");
	// Whichever of the docks exist get arranged; a missing one is skipped.
	std::vector<QDockWidget *> found;
	for (QDockWidget *dock : {mixer, library, master, mapping}) {
		if (dock) {
			found.push_back(dock);
		}
	}
	if (found.empty()) {
		QMessageBox::warning(window, "Reset VJ layout", "None of the plugin's docks could be found.");
		return;
	}
	if (previousState.isEmpty()) {
		previousState = window->saveState(kDockStateVersion);
	}

	// Like a layout built by hand: the mixer is a tall column on the left,
	// with the library under it and the master strip beside it. Projection
	// Mapping goes on the right.
	for (QDockWidget *dock : found) {
		dock->setFloating(false);
		window->removeDockWidget(dock);
	}
	// The first of mixer, library, master that exists anchors the column.
	QDockWidget *anchor = mixer ? mixer : library ? library : master;
	if (anchor) {
		window->addDockWidget(Qt::LeftDockWidgetArea, anchor);
		if (library && library != anchor) {
			window->splitDockWidget(anchor, library, Qt::Vertical);
		}
		if (master && master != anchor) {
			window->splitDockWidget(anchor, master, Qt::Horizontal);
		}
	}
	if (mapping) {
		window->addDockWidget(Qt::RightDockWidgetArea, mapping);
	}
	for (QDockWidget *dock : found) {
		dock->show();
	}
	const int height = std::max(300, window->height() / 2);
	if (mixer && master) {
		window->resizeDocks({mixer, master}, {460, 200}, Qt::Horizontal);
	}
	if (mixer && library) {
		window->resizeDocks({mixer, library}, {height * 3 / 5, height * 2 / 5}, Qt::Vertical);
	}
}

bool showSplitDocks(QMainWindow *window)
{
	QDockWidget *mixer = dockNamed(window, "vj-mixer");
	QDockWidget *library = dockNamed(window, "vj-library");
	QDockWidget *master = dockNamed(window, "vj-master");
	if (!mixer || !library || !master) {
		return false;
	}
	for (auto [dock, orientation] : {std::pair{library, Qt::Vertical}, std::pair{master, Qt::Horizontal}}) {
		if (isOpen(dock)) {
			continue;
		}
		dock->setFloating(mixer->isFloating());
		if (mixer->isFloating()) {
			// Nothing to split beside.
		} else if (!window->tabifiedDockWidgets(mixer).isEmpty()) {
			// Splitting a tabbed dock adds a tab behind it; a new split of
			// the same dock area stays in view.
			window->addDockWidget(window->dockWidgetArea(mixer), dock, orientation);
		} else {
			window->splitDockWidget(mixer, dock, orientation);
		}
		dock->show();
	}
	return true;
}

namespace {

const char *const kSizedDocks[] = {"vj-mixer", "vj-library", "vj-master", "projection-mapping", "pm-tempo",
				   "pm-milkdrop-presets"};

QString sizesPath()
{
	return moduleConfigPath("dock-sizes.json");
}

void applyDockSizes(QMainWindow *window)
{
	QFile file(sizesPath());
	if (!file.open(QIODevice::ReadOnly)) {
		return;
	}
	const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
	QList<QDockWidget *> docks;
	QList<int> widths, heights;
	for (const char *name : kSizedDocks) {
		QDockWidget *dock = dockNamed(window, name);
		const QJsonObject o = root.value(name).toObject();
		if (!dock || dock->isFloating() || !dock->isVisible() || !o.contains("w") || !o.contains("h")) {
			continue;
		}
		docks.append(dock);
		widths.append(o.value("w").toInt());
		heights.append(o.value("h").toInt());
	}
	if (docks.isEmpty()) {
		return;
	}
	window->resizeDocks(docks, widths, Qt::Horizontal);
	window->resizeDocks(docks, heights, Qt::Vertical);
}

} // namespace

void saveDockSizes(QMainWindow *window)
{
	QJsonObject root;
	for (const char *name : kSizedDocks) {
		QDockWidget *dock = dockNamed(window, name);
		if (dock && !dock->isFloating() && dock->isVisible()) {
			root.insert(name, QJsonObject{{"w", dock->width()}, {"h", dock->height()}});
		}
	}
	const QString path = sizesPath();
	if (path.isEmpty() || root.isEmpty()) {
		return;
	}
	QDir().mkpath(QFileInfo(path).absolutePath());
	QSaveFile file(path);
	if (file.open(QIODevice::WriteOnly)) {
		file.write(QJsonDocument(root).toJson());
		file.commit();
	}
}

void restoreDockSizes(QMainWindow *window)
{
	// Once the queued work of loading has run, and again after the mixer's
	// lanes and library have been built.
	QTimer::singleShot(0, window, [window] { applyDockSizes(window); });
	QTimer::singleShot(1500, window, [window] { applyDockSizes(window); });
}

void showSplitDocksOnce(QMainWindow *window)
{
	config_t *config = obs_frontend_get_user_config();
	constexpr const char *kSection = "ProjectionMapping";
	constexpr const char *kKey = "VjSplitDocksShown";
	if (!config || config_get_bool(config, kSection, kKey)) {
		return;
	}
	// Only for someone already using the mixer; a new user gets them from
	// setup. Used up only once the docks are there to decide on.
	QDockWidget *mixer = dockNamed(window, "vj-mixer");
	if (!mixer) {
		return;
	}
	if (!isOpen(mixer) || showSplitDocks(window)) {
		config_set_bool(config, kSection, kKey, true);
	}
}

void restorePreviousDockLayout(QMainWindow *window)
{
	if (previousState.isEmpty()) {
		QMessageBox::warning(window, "Dock layout", "There is no previous layout to restore.");
	} else if (!window->restoreState(previousState, kDockStateVersion)) {
		QMessageBox::warning(window, "Dock layout", "The previous layout could not be restored.");
	} else {
		previousState.clear(); // the next reset saves the layout it replaces
	}
}

QMenu *createDockLayoutsMenu(QMainWindow *mainWindow)
{
	auto *menu = new QMenu(mainWindow);
	// Created once: clear() does not delete submenus, so making a new one on
	// every open would leak.
	auto *del = new QMenu("Delete Layout", menu);

	// Rebuilt on open, so layouts saved a moment ago are there and the
	// file is the only state.
	QObject::connect(menu, &QMenu::aboutToShow, menu, [menu, del, mainWindow] {
		menu->clear();
		QAction *reset = menu->addAction("Reset VJ Layout");
		QObject::connect(reset, &QAction::triggered, mainWindow, [mainWindow] { resetVjLayout(mainWindow); });
		QAction *restore = menu->addAction("Restore Previous Layout");
		restore->setEnabled(!previousState.isEmpty());
		QObject::connect(restore, &QAction::triggered, mainWindow,
				 [mainWindow] { restorePreviousDockLayout(mainWindow); });
		menu->addSeparator();
		std::vector<Preset> presets;
		if (!loadPresets(presets)) {
			QAction *unreadable = menu->addAction("Saved layouts unreadable...");
			QObject::connect(unreadable, &QAction::triggered, mainWindow,
					 [mainWindow] { warnUnreadable(mainWindow); });
		}
		for (const Preset &p : presets) {
			QAction *action = menu->addAction(p.name);
			QObject::connect(action, &QAction::triggered, mainWindow, [mainWindow, p] { apply(mainWindow, p); });
		}
		if (!presets.empty()) {
			menu->addSeparator();
		}
		QAction *save = menu->addAction("Save Current Layout...");
		QObject::connect(save, &QAction::triggered, mainWindow, [mainWindow] { saveCurrent(mainWindow); });

		del->clear();
		menu->addMenu(del);
		del->setEnabled(!presets.empty());
		for (const Preset &p : presets) {
			QObject::connect(del->addAction(p.name), &QAction::triggered, mainWindow,
					 [mainWindow, name = p.name] { remove(mainWindow, name); });
		}
	});
	return menu;
}

} // namespace pm
