#include "plugin/monitors.hpp"

#include <QGuiApplication>
#include <QScreen>

#include <util/base.h>

#include <CoreFoundation/CoreFoundation.h>
#include <ApplicationServices/ApplicationServices.h>

#include <algorithm>
#include <vector>

namespace pm {

namespace {

struct DisplayId {
	std::string uuid;
	QRect bounds; // global display coordinates in points, origin top-left
};

std::string toStdString(CFStringRef s)
{
	char buffer[128] = {};
	if (!CFStringGetCString(s, buffer, sizeof(buffer), kCFStringEncodingUTF8)) {
		return {};
	}
	return buffer;
}

// Active displays with their persistent UUIDs. The UUID follows the physical
// display across reboots and reconnections, like the DisplayConfig path
// does on Windows.
std::vector<DisplayId> queryDisplays()
{
	std::vector<DisplayId> result;

	CGDirectDisplayID ids[32];
	uint32_t count = 0;
	if (CGGetActiveDisplayList(32, ids, &count) != kCGErrorSuccess) {
		return result;
	}

	for (uint32_t i = 0; i < count; ++i) {
		CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(ids[i]);
		if (!uuid) {
			continue;
		}
		CFStringRef text = CFUUIDCreateString(kCFAllocatorDefault, uuid);
		CFRelease(uuid);
		if (!text) {
			continue;
		}
		const CGRect b = CGDisplayBounds(ids[i]);
		result.push_back({toStdString(text), QRect((int)b.origin.x, (int)b.origin.y, (int)b.size.width,
							   (int)b.size.height)});
		CFRelease(text);
	}
	return result;
}

} // namespace

std::vector<MonitorInfo> enumerateMonitors()
{
	std::vector<DisplayId> displays = queryDisplays();

	std::vector<MonitorInfo> monitors;
	int index = 0;
	for (QScreen *screen : QGuiApplication::screens()) {
		MonitorInfo m;
		m.screen = screen;
		m.systemName = QStringLiteral("Display %1").arg(++index);
		m.friendlyName = screen->name();

		// Qt reports geometry in points; the render target is in pixels.
		// Scale the whole rect so position and size share a unit. With
		// mixed Retina and non-Retina displays the neighbours' relative
		// positions are approximate, which is fine for arranging slices.
		const QRect g = screen->geometry();
		const qreal dpr = screen->devicePixelRatio();
		m.desktopRect = QRect((g.topLeft() * dpr), g.size() * dpr);
		m.pixelSize = m.desktopRect.size();

		auto it = std::find_if(displays.begin(), displays.end(),
				       [&g](const DisplayId &d) { return d.bounds == g; });
		if (it != displays.end()) {
			m.devicePath = "cg:" + it->uuid;
			displays.erase(it);
		} else {
			// No match (mirrored displays, or the list changed under us).
			// This id is not stable across reboots, so say so.
			blog(LOG_WARNING,
			     "[obs-vj] could not match %s to a CoreGraphics display; its id may not "
			     "survive a restart",
			     qUtf8Printable(screen->name()));
			m.devicePath = "qt:" + screen->name().toStdString() + "/" + screen->serialNumber().toStdString();
		}
		monitors.push_back(m);
	}
	return monitors;
}

} // namespace pm
