#include "plugin/output-window.hpp"
#include "plugin/renderer.hpp"

#include <QCloseEvent>
#include <QMetaObject>
#include <QShowEvent>
#include <QPlatformSurfaceEvent>
#include <QScreen>
#include <QWindow>
#include <QtGui/qscreen_platform.h>

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include "plugin/output-window-platform.hpp"
#endif

namespace pm {

OutputWindow::OutputWindow(QScreen *screen, OutputKind kind)
	: QWidget(nullptr, Qt::Window | Qt::FramelessWindowHint | (kind == OutputKind::Projection
									   ? Qt::Tool | Qt::WindowStaysOnTopHint
									   : Qt::WindowFlags())),
	  screen_(screen),
	  kind_(kind)
{
	setAttribute(Qt::WA_PaintOnScreen);
	setAttribute(Qt::WA_StaticContents);
	setAttribute(Qt::WA_NoSystemBackground);
	setAttribute(Qt::WA_OpaquePaintEvent);
	setAttribute(Qt::WA_DontCreateNativeAncestors);
	setAttribute(Qt::WA_NativeWindow);
	setAttribute(Qt::WA_DeleteOnClose, false);

	if (kind == OutputKind::Projection) {
		setCursor(Qt::BlankCursor);
	}
	setWindowTitle(kind == OutputKind::Projection ? QStringLiteral("Projection Output")
						      : QStringLiteral("Projection Preview"));

	// Borderless window covering the monitor rather than Qt fullscreen state:
	// Qt picks the fullscreen screen itself and can leave every window on
	// the monitor it was created on. Place it on the target screen before
	// the native window exists, then pin it to the exact monitor rect.
	setScreen(screen);
	setGeometry(screen->geometry());
	show();
	placeOnScreen();

	// Qt can recreate the native window (e.g. on some screen changes); the
	// display must follow the surface, as in OBS's own OBSQTDisplay.
	windowHandle()->installEventFilter(this);
}

bool OutputWindow::eventFilter(QObject *watched, QEvent *event)
{
	if (watched == windowHandle() && event->type() == QEvent::PlatformSurface) {
		switch (static_cast<QPlatformSurfaceEvent *>(event)->surfaceEventType()) {
		case QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed:
			destroyDisplay();
#ifdef __APPLE__
			repin_ = pinned_;
			pinned_ = false;
#endif
			break;
		case QPlatformSurfaceEvent::SurfaceCreated:
			createDisplay();
#ifdef __APPLE__
			// A recreated window loses its level and frame. Wait a turn of
			// the event loop so the native view is in its window.
			if (repin_) {
				repin_ = false;
				QMetaObject::invokeMethod(this, [this] { pinNative(); }, Qt::QueuedConnection);
			}
#endif
			break;
		}
	}
	return QWidget::eventFilter(watched, event);
}

void OutputWindow::placeOnScreen()
{
#ifdef _WIN32
	auto *native = screen_->nativeInterface<QNativeInterface::QWindowsScreen>();
	MONITORINFO info = {};
	info.cbSize = sizeof(info);
	if (!native || !GetMonitorInfoW(native->handle(), &info)) {
		blog(LOG_WARNING, "[obs-vj] could not query monitor for %s",
		     qUtf8Printable(screen_->name()));
		return;
	}

	const RECT &r = info.rcMonitor;
	HWND hwnd = (HWND)winId();
	HWND insertAfter = kind_ == OutputKind::Projection ? HWND_TOPMOST : HWND_TOP;
	SetWindowPos(hwnd, insertAfter, r.left, r.top, r.right - r.left, r.bottom - r.top,
		     SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_FRAMECHANGED);

	RECT actual = {};
	GetWindowRect(hwnd, &actual);
	blog(LOG_INFO, "[obs-vj] output window on %s: monitor (%ld,%ld %ldx%ld), window (%ld,%ld %ldx%ld)",
	     qUtf8Printable(screen_->name()), r.left, r.top, r.right - r.left, r.bottom - r.top, actual.left,
	     actual.top, actual.right - actual.left, actual.bottom - actual.top);
#elif defined(__APPLE__)
	pinNative();
#else
	setGeometry(screen_->geometry());
#endif
}

#ifdef __APPLE__
void OutputWindow::pinNative()
{
	if (pinned_) {
		return;
	}
	if (!platform::pinOutputWindow(winId(), kind_ == OutputKind::Projection)) {
		// Called again when the window is shown, so this is only a failure
		// if the window is already visible.
		if (isVisible()) {
			blog(LOG_WARNING, "[obs-vj] could not place the output window on %s",
			     qUtf8Printable(screen_->name()));
		}
		return;
	}
	pinned_ = true;

	const QRect g = screen_->geometry();
	blog(LOG_INFO, "[obs-vj] output window on %s: screen (%d,%d %dx%d), window (%d,%d %dx%d)",
	     qUtf8Printable(screen_->name()), g.x(), g.y(), g.width(), g.height(), geometry().x(), geometry().y(),
	     width(), height());
}
#endif

OutputWindow::~OutputWindow()
{
	destroyDisplay();
}

void OutputWindow::destroyDisplay()
{
	if (display_) {
		obs_display_remove_draw_callback(display_, drawCallback, this);
		obs_display_destroy(display_);
		display_ = nullptr;
	}
}

void OutputWindow::setRender(OutputRender render)
{
	std::lock_guard lock(renderMutex_);
	render_ = std::move(render);
}

QSize OutputWindow::pixelSize() const
{
	return size() * devicePixelRatioF();
}

void OutputWindow::createDisplay()
{
	if (display_ || !windowHandle() || !windowHandle()->isExposed()) {
		return;
	}

	QSize size = pixelSize();
	gs_init_data info = {};
	info.cx = size.width();
	info.cy = size.height();
	info.format = GS_BGRA;
	info.zsformat = GS_ZS_NONE;
#ifdef _WIN32
	info.window.hwnd = (HWND)windowHandle()->winId();
#elif defined(__APPLE__)
	// winId() is the NSView on macOS.
	info.window.view = reinterpret_cast<decltype(info.window.view)>(windowHandle()->winId());
#else
#error "OutputWindow does not support this platform"
#endif

	display_ = obs_display_create(&info, 0xFF000000);
	if (display_) {
		obs_display_add_draw_callback(display_, drawCallback, this);
	}
}

void OutputWindow::drawCallback(void *param, uint32_t cx, uint32_t cy)
{
	auto *self = static_cast<OutputWindow *>(param);
	std::lock_guard lock(self->renderMutex_);
	render::drawOutput(self->render_, cx, cy);
}

void OutputWindow::paintEvent(QPaintEvent *event)
{
	createDisplay();
	QWidget::paintEvent(event);
}

void OutputWindow::resizeEvent(QResizeEvent *event)
{
	QWidget::resizeEvent(event);
	createDisplay();
	if (display_ && isVisible()) {
		QSize size = pixelSize();
		obs_display_resize(display_, size.width(), size.height());
	}
}

void OutputWindow::showEvent(QShowEvent *event)
{
	QWidget::showEvent(event);
#ifdef __APPLE__
	// The first show creates the native window, so this is where it can
	// first be pinned; a no-op if it already was.
	pinNative();
#endif
}

void OutputWindow::closeEvent(QCloseEvent *event)
{
	// Outputs are owned by the controller; ignore Alt+F4 and friends.
	event->ignore();
}

} // namespace pm
