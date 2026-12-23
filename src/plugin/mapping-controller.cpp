#include "plugin/mapping-controller.hpp"
#include "plugin/identify-overlay.hpp"
#include "plugin/output-window.hpp"

#include <obs-frontend-api.h>
#include <obs.h>
#include <util/config-file.h>

#include <QGuiApplication>
#include <QMainWindow>
#include <QScreen>
#include <QStringList>
#include <QTimer>

#include <algorithm>
#include <cmath>

namespace pm {

namespace {

constexpr size_t kUndoLimit = 100;

Slice defaultSlice()
{
	Slice s;
	s.name = "Slice 1";
	return s;
}

} // namespace

MappingController::MappingController(QObject *parent) : QObject(parent), saveTimer_(new QTimer(this))
{
	// Edits are persisted with the scene collection; debounce so dragging a
	// spin box does not trigger a save per step.
	saveTimer_->setSingleShot(true);
	saveTimer_->setInterval(1000);
	connect(saveTimer_, &QTimer::timeout, this, [] { obs_frontend_save(); });

	connect(qApp, &QGuiApplication::screenAdded, this, [this](QScreen *screen) {
		watchScreen(screen);
		refreshMonitors();
		sync();
	});
	connect(qApp, &QGuiApplication::screenRemoved, this, &MappingController::onScreenRemoved);
	for (QScreen *screen : QGuiApplication::screens()) {
		watchScreen(screen);
	}

	refreshMonitors();
}

MappingController::~MappingController()
{
	closeAll();
}

void MappingController::setLayout(Layout layout)
{
	layout_ = std::move(layout);
	undo_.clear();
	redo_.clear();
	sync();
	emit layoutChanged();
	emit undoStateChanged();
}

// --- Undoable edits ----------------------------------------------------------

void MappingController::pushUndo()
{
	undo_.push_back(layout_);
	if (undo_.size() > kUndoLimit) {
		undo_.erase(undo_.begin());
	}
	redo_.clear();
	emit undoStateChanged();
}

void MappingController::undo()
{
	// During a drag the layout is mid-edit; restoring a snapshot under it
	// would desynchronize history from what is on screen.
	if (inSliceEdit_ || undo_.empty()) {
		return;
	}
	redo_.push_back(std::move(layout_));
	layout_ = std::move(undo_.back());
	undo_.pop_back();
	edited();
	emit undoStateChanged();
}

void MappingController::redo()
{
	if (inSliceEdit_ || redo_.empty()) {
		return;
	}
	undo_.push_back(std::move(layout_));
	layout_ = std::move(redo_.back());
	redo_.pop_back();
	edited();
	emit undoStateChanged();
}

void MappingController::updateOutput(const Output &output)
{
	if (Output *existing = layout_.find(output.id)) {
		pushUndo();
		*existing = output;
		edited();
	}
}

std::string MappingController::addOutput(OutputKind kind)
{
	pushUndo();

	Output o;
	o.kind = kind;
	o.id = layout_.uniqueId(kind == OutputKind::Preview ? "preview" : "output");
	int number = 1 + (int)std::count_if(layout_.outputs.begin(), layout_.outputs.end(),
					     [kind](const Output &x) { return x.kind == kind; });
	o.name = (kind == OutputKind::Preview ? "Preview " : "Output ") + std::to_string(number);
	if (kind == OutputKind::Projection) {
		o.slices.push_back(defaultSlice());
	}

	// Default to the first monitor no other output uses yet. Projection
	// outputs never default to the console monitor (they would cover OBS);
	// if nothing else is free they start unassigned.
	QScreen *console = consoleScreen();
	for (const MonitorInfo &m : monitors_) {
		if (kind == OutputKind::Projection && m.screen == console) {
			continue;
		}
		bool used = std::any_of(layout_.outputs.begin(), layout_.outputs.end(),
					[&m](const Output &x) { return x.monitor.devicePath == m.devicePath; });
		if (!used) {
			o.monitor = m.ref();
			break;
		}
	}

	layout_.outputs.push_back(o);
	edited();
	return o.id;
}

void MappingController::removeOutput(const std::string &id)
{
	pushUndo();
	auto &outputs = layout_.outputs;
	outputs.erase(std::remove_if(outputs.begin(), outputs.end(), [&id](const Output &o) { return o.id == id; }),
		      outputs.end());
	edited();
}

int MappingController::setUpDisplays()
{
	Layout before = layout_;
	QScreen *console = consoleScreen();
	int added = 0;
	for (const MonitorInfo &m : monitors_) {
		if (m.screen == console) {
			continue;
		}
		bool used = std::any_of(layout_.outputs.begin(), layout_.outputs.end(),
					[&m](const Output &o) { return o.monitor.devicePath == m.devicePath; });
		if (used) {
			continue;
		}

		Output o;
		o.id = layout_.uniqueId("output");
		o.name = m.friendlyName.isEmpty() ? "Display " + std::to_string(added + 1)
						  : m.friendlyName.toStdString();
		o.monitor = m.ref();
		o.slices.push_back(defaultSlice());
		layout_.outputs.push_back(o);
		++added;
	}
	if (!added) {
		return 0;
	}

	// One undo step covers both adding and arranging.
	std::swap(before, layout_);
	pushUndo();
	std::swap(before, layout_);
	arrangeSlices(ArrangeMode::MatchDesktop);
	edited();
	return added;
}

void MappingController::arrangeAll(ArrangeMode mode)
{
	pushUndo();
	arrangeSlices(mode);
	edited();
}

void MappingController::arrangeSlices(ArrangeMode mode)
{
	const QSize canvasPx = canvasSize();
	const Size canvas{(double)canvasPx.width(), (double)canvasPx.height()};

	std::vector<Slice *> slices;
	std::vector<Size> sizes;
	std::vector<Rect> desktop;
	bool allConnected = true;
	for (Output &o : layout_.outputs) {
		if (o.kind != OutputKind::Projection) {
			continue;
		}
		const MonitorInfo *m = findMonitor(monitors_, o.monitor);
		const QRect r = m ? m->desktopRect : QRect(0, 0, 1920, 1080);
		allConnected = allConnected && m;
		for (Slice &s : o.slices) {
			// A slice filling half the window needs half the monitor of canvas.
			auto b = quadBounds(s.output);
			const double w = std::max(1.0, b[2] * r.width()), h = std::max(1.0, b[3] * r.height());
			slices.push_back(&s);
			sizes.push_back({w, h});
			desktop.push_back({r.x() + b[0] * r.width(), r.y() + b[1] * r.height(), w, h});
		}
	}

	// Matching the desktop needs every monitor's position; fall back to
	// packing when any are disconnected.
	std::vector<Quad> rects = mode == ArrangeMode::MatchDesktop && allConnected ? arrangeLikeDesktop(desktop, canvas)
										    : arrangeOnCanvas(sizes, canvas);
	for (size_t i = 0; i < rects.size(); ++i) {
		// Keep any corner-pin shape; only move and scale it.
		auto b = quadBounds(rects[i]);
		slices[i]->input = remapToBounds(slices[i]->input, b[0], b[1], b[2], b[3]);
	}
}

bool MappingController::fitCanvasToSlices(QString *error)
{
	std::vector<Quad> inputs;
	std::vector<Size> native;
	for (const Output &o : layout_.outputs) {
		if (o.kind != OutputKind::Projection) {
			continue;
		}
		const MonitorInfo *m = findMonitor(monitors_, o.monitor);
		const double mw = m ? m->pixelSize.width() : 1920.0;
		const double mh = m ? m->pixelSize.height() : 1080.0;
		for (const Slice &s : o.slices) {
			auto b = quadBounds(s.output);
			inputs.push_back(s.input);
			native.push_back({std::max(1.0, b[2] * mw), std::max(1.0, b[3] * mh)});
		}
	}
	if (inputs.empty()) {
		*error = "There are no slices to fit the canvas to.";
		return false;
	}

	QSize current = canvasSize();
	CanvasFit fit = pm::fitCanvasToSlices(inputs, native, {(double)current.width(), (double)current.height()});
	QSize target((int)fit.canvas.width, (int)fit.canvas.height);
	if (target != current && !setCanvasSize(target, error)) {
		return false;
	}

	pushUndo();
	size_t i = 0;
	for (Output &o : layout_.outputs) {
		if (o.kind != OutputKind::Projection) {
			continue;
		}
		for (Slice &s : o.slices) {
			s.input = fit.inputs[i++];
		}
	}
	edited();
	return true;
}

void MappingController::beginSliceEdit()
{
	// The undo step is recorded lazily on the first real change, so a click
	// that only selects a box leaves history (including redo) untouched.
	if (!inSliceEdit_) {
		inSliceEdit_ = true;
		sliceEditChanged_ = false;
	}
}

void MappingController::previewSliceInput(const std::string &outputId, int slice, const Quad &input)
{
	Output *o = layout_.find(outputId);
	if (!o || slice < 0 || slice >= (int)o->slices.size()) {
		return;
	}
	Quad &current = o->slices[slice].input;
	bool same = true;
	for (size_t i = 0; i < 4; ++i) {
		same = same && current[i].x == input[i].x && current[i].y == input[i].y;
	}
	if (same) {
		return;
	}
	if (!sliceEditChanged_) {
		pushUndo(); // snapshot taken before this first change
		sliceEditChanged_ = true;
	}
	current = input;
	updateRenders();
	emit sliceEdited();
	if (!inSliceEdit_) {
		// Not inside begin/end: treat as a single committed step.
		sliceEditChanged_ = false;
		emit layoutChanged();
		saveTimer_->start();
	}
}

void MappingController::endSliceEdit()
{
	if (!inSliceEdit_) {
		return;
	}
	inSliceEdit_ = false;
	if (!sliceEditChanged_) {
		return; // selection only: no refresh, no save
	}
	sliceEditChanged_ = false;
	emit layoutChanged();
	saveTimer_->start();
}

// --- Canvas ------------------------------------------------------------------

QSize MappingController::canvasSize() const
{
	struct obs_video_info ovi;
	if (obs_get_video_info(&ovi) && ovi.base_width && ovi.base_height) {
		return QSize((int)ovi.base_width, (int)ovi.base_height);
	}
	return QSize(1920, 1080);
}

QSize MappingController::plannedOutputSize(QSize base) const
{
	config_t *config = obs_frontend_get_profile_config();
	if (!config) {
		return base;
	}
	const uint64_t baseW = config_get_uint(config, "Video", "BaseCX");
	const uint64_t baseH = config_get_uint(config, "Video", "BaseCY");
	const uint64_t outW = config_get_uint(config, "Video", "OutputCX");
	const uint64_t outH = config_get_uint(config, "Video", "OutputCY");
	if (!baseW || !baseH || !outW || !outH || (outW == baseW && outH == baseH)) {
		return base;
	}
	// Keep the user's downscale ratio so streams and recordings keep a
	// comparable size instead of silently jumping to the canvas size.
	auto even = [](double v) { return std::max(2, (int)std::lround(v / 2.0) * 2); };
	return QSize(even(base.width() * (double)outW / baseW), even(base.height() * (double)outH / baseH));
}

bool MappingController::setCanvasSize(QSize size, QString *error)
{
	if (obs_video_active()) {
		*error = "Stop streaming, recording, replay buffer and virtual camera before changing the canvas size.";
		return false;
	}
	config_t *config = obs_frontend_get_profile_config();
	if (!config) {
		*error = "No active OBS profile.";
		return false;
	}

	// Even dimensions keep 4:2:0 output formats happy; 16384 is the D3D11 (and Metal)
	// texture limit.
	const QSize base(std::clamp(size.width() & ~1, 32, 16384), std::clamp(size.height() & ~1, 32, 16384));
	const QSize output = plannedOutputSize(base);

	struct VideoSize {
		uint64_t baseW, baseH, outW, outH;
	};
	auto read = [config] {
		return VideoSize{config_get_uint(config, "Video", "BaseCX"), config_get_uint(config, "Video", "BaseCY"),
				 config_get_uint(config, "Video", "OutputCX"), config_get_uint(config, "Video", "OutputCY")};
	};
	auto write = [config](const VideoSize &v) {
		config_set_uint(config, "Video", "BaseCX", v.baseW);
		config_set_uint(config, "Video", "BaseCY", v.baseH);
		config_set_uint(config, "Video", "OutputCX", v.outW);
		config_set_uint(config, "Video", "OutputCY", v.outH);
	};

	const VideoSize previous = read();
	write({(uint64_t)base.width(), (uint64_t)base.height(), (uint64_t)output.width(), (uint64_t)output.height()});
	obs_frontend_reset_video();

	// Read the video info directly: canvasSize() falls back to 1920x1080
	// when video is unavailable (e.g. a failed reset), which would make a
	// failed request for exactly 1920x1080 look like success.
	struct obs_video_info ovi;
	const bool haveVideo = obs_get_video_info(&ovi);
	const QSize applied = haveVideo ? QSize((int)ovi.base_width, (int)ovi.base_height) : QSize();
	if (!haveVideo || applied != base) {
		// Put the profile back the way it was, in memory and in effect.
		write(previous);
		obs_frontend_reset_video();
		*error = QString("OBS did not accept a %1x%2 canvas; the previous settings were restored. "
				 "Check the OBS log for details.")
				 .arg(base.width())
				 .arg(base.height());
		return false;
	}
	config_save_safe(config, "tmp", nullptr);

	blog(LOG_INFO, "[obs-vj] canvas set to %dx%d (output %dx%d)", base.width(), base.height(),
	     output.width(), output.height());
	sync();
	emit canvasChanged(applied);
	emit layoutChanged();
	return true;
}

// --- Monitors and live state ---------------------------------------------------

QScreen *MappingController::consoleScreen() const
{
	auto *mainWindow = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	return mainWindow ? mainWindow->screen() : nullptr;
}

bool MappingController::isConsoleMonitor(const MonitorRef &ref) const
{
	const MonitorInfo *m = findMonitor(monitors_, ref);
	return m && m->screen == consoleScreen();
}

bool MappingController::coversConsole() const
{
	return std::any_of(layout_.outputs.begin(), layout_.outputs.end(), [this](const Output &o) {
		return o.kind == OutputKind::Projection && o.enabled && isConsoleMonitor(o.monitor);
	});
}

void MappingController::identify()
{
	for (const MonitorInfo &m : monitors_) {
		QString title = "Not used";
		QColor color(200, 200, 200);
		for (const Output &o : layout_.outputs) {
			if (o.monitor.devicePath != m.devicePath) {
				continue;
			}
			title = QString::fromStdString(o.name);
			uint32_t c = o.kind == OutputKind::Preview ? 0xFFFFFF : outputColor(projectionIndex(layout_, o.id));
			color = QColor((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
			break;
		}
		IdentifyOverlay::show(m.screen, title, m.label(), color);
	}
}

void MappingController::setLive(bool live)
{
	if (live_ == live) {
		return;
	}
	live_ = live;
	if (live_) {
		warnIfHdr();
	}
	sync();
	emit liveChanged(live);
}

QString MappingController::monitorFingerprint() const
{
	QStringList parts;
	for (const MonitorInfo &m : monitors_) {
		const QRect &r = m.desktopRect;
		parts << QString("%1@%2,%3,%4x%5")
				 .arg(QString::fromStdString(m.devicePath))
				 .arg(r.x())
				 .arg(r.y())
				 .arg(r.width())
				 .arg(r.height());
	}
	parts.sort();
	return parts.join(';');
}

void MappingController::restoreLive(bool live, const QString &monitors)
{
	if (live && monitors != monitorFingerprint()) {
		blog(LOG_INFO, "[obs-vj] not restoring live outputs: the displays changed since they were "
			       "live (turn them back on once the layout is checked)");
		setLive(false);
		return;
	}
	if (live && coversConsole()) {
		blog(LOG_WARNING, "[obs-vj] not restoring live outputs: a projection output is on the "
				  "monitor OBS is on and would cover it");
		setLive(false);
		return;
	}
	setLive(live);
}

void MappingController::setTestPattern(bool enabled)
{
	if (testPattern_ == enabled) {
		return;
	}
	testPattern_ = enabled;
	updateRenders();
	emit testPatternChanged(enabled);
}

bool MappingController::isConnected(const MonitorRef &ref) const
{
	return findMonitor(monitors_, ref) != nullptr;
}

void MappingController::warnIfHdr()
{
	struct obs_video_info ovi;
	if (hdrWarned_ || !obs_get_video_info(&ovi)) {
		return;
	}
	if (ovi.colorspace == VIDEO_CS_2100_PQ || ovi.colorspace == VIDEO_CS_2100_HLG) {
		blog(LOG_WARNING, "[obs-vj] the canvas uses an HDR color space; outputs are drawn as SDR "
				  "without tone mapping, so highlights will clip");
		hdrWarned_ = true;
	}
}

void MappingController::resetForCollectionChange()
{
	saveTimer_->stop();
	inSliceEdit_ = false;
	sliceEditChanged_ = false;
	setLive(false);
	closeAll();
	layout_ = {};
	undo_.clear();
	redo_.clear();
	emit layoutChanged();
	emit undoStateChanged();
}

void MappingController::shutdown()
{
	saveTimer_->stop();
	closeAll();
	emit shuttingDown();
}

void MappingController::refreshMonitors()
{
	monitors_ = enumerateMonitors();
	emit monitorsChanged();
}

void MappingController::watchScreen(QScreen *screen)
{
	// Resolution and scaling changes (e.g. a CRT switched from 640x480 to
	// 800x600) need the monitor list refreshed and windows re-placed.
	connect(screen, &QScreen::geometryChanged, this, [this, screen] { onScreenChanged(screen); });
	connect(screen, &QScreen::logicalDotsPerInchChanged, this, [this, screen] { onScreenChanged(screen); });
}

void MappingController::onScreenChanged(QScreen *screen)
{
	closeWindowsOn(screen);
	refreshMonitors();
	sync();
}

void MappingController::onScreenRemoved(QScreen *screen)
{
	// Tear down windows on the departing screen before Qt deletes it.
	closeWindowsOn(screen);
	monitors_.erase(std::remove_if(monitors_.begin(), monitors_.end(),
				       [screen](const MonitorInfo &m) { return m.screen == screen; }),
			monitors_.end());
	emit monitorsChanged();
	// Re-enumerate once Qt has finished reshuffling the remaining screens.
	QTimer::singleShot(0, this, [this] {
		refreshMonitors();
		sync();
	});
}

void MappingController::closeWindowsOn(QScreen *screen)
{
	for (auto it = windows_.begin(); it != windows_.end();) {
		if (it->second->targetScreen() == screen) {
			delete it->second;
			it = windows_.erase(it);
		} else {
			++it;
		}
	}
}

void MappingController::closeAll()
{
	for (auto &[id, window] : windows_) {
		delete window;
	}
	windows_.clear();
}

void MappingController::sync()
{
	std::map<std::string, OutputWindow *> keep;

	if (live_) {
		for (const Output &o : layout_.outputs) {
			if (!o.enabled) {
				continue;
			}
			if (keep.count(o.id)) {
				blog(LOG_WARNING, "[obs-vj] duplicate output id %s ignored", o.id.c_str());
				continue;
			}
			const MonitorInfo *monitor = findMonitor(monitors_, o.monitor);
			if (!monitor) {
				blog(LOG_INFO, "[obs-vj] %s: monitor not connected (%s)", o.name.c_str(),
				     o.monitor.devicePath.empty() ? "none assigned" : o.monitor.label.c_str());
				continue;
			}

			OutputWindow *window = nullptr;
			auto it = windows_.find(o.id);
			if (it != windows_.end() && it->second->targetScreen() == monitor->screen &&
			    it->second->kind() == o.kind) {
				window = it->second;
				windows_.erase(it);
			} else {
				blog(LOG_INFO, "[obs-vj] opening %s on %s", o.name.c_str(),
				     qUtf8Printable(monitor->label()));
				window = new OutputWindow(monitor->screen, o.kind);
			}
			window->setRender(buildRender(layout_, o, testPattern_));
			keep[o.id] = window;
		}
	}

	closeAll(); // anything not kept
	windows_ = std::move(keep);
}

void MappingController::updateRenders()
{
	for (auto &[id, window] : windows_) {
		if (const Output *o = layout_.find(id)) {
			window->setRender(buildRender(layout_, *o, testPattern_));
		}
	}
}

void MappingController::edited()
{
	sync();
	emit layoutChanged();
	saveTimer_->start();
}

} // namespace pm
