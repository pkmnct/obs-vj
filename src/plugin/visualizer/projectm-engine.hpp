#pragma once

// The projectM engine: projectM on a thread of its own, with its own OpenGL
// context, rendering presets into a framebuffer at the source's size and
// frame rate, fed from an audio stream, and handing finished frames out as
// pixels (read back through pixel buffer objects, without stalling).
//
// It runs in the MilkDrop helper process on Windows (milkdrop-helper.cpp)
// and in OBS's process elsewhere; the source uses it through
// projectm-renderer.hpp. It needs no libobs (viz-platform.hpp).
//
// Rendering off OBS's graphics thread keeps a slow preset (or a slow
// shader compile) from dropping OBS frames, and works whatever OBS renders
// with. Readback costs a copy through system memory per frame; sharing the
// texture with OBS directly (WGL_NV_DX_interop on Windows, IOSurface on
// macOS) is the next step, see docs/milkdrop-exploration.md.
//
// Bad presets: a preset projectM rejects is reported (presetFailed). On
// Windows a crash inside projectM (an access violation, say) is caught on
// this thread: the instance is abandoned, a new one is made, and the
// preset is reported (presetCrashed) so it is never loaded again. A preset
// that hangs stops the heartbeat; the owner can abandon() the renderer and
// start a new one, leaving the stuck thread behind.

#include "core/visualizer.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace pm::viz {

// Windows: where a caught crash's minidump goes (call once, at startup).
// Its log line also names the faulting module and offset.
void setCrashDumpFolder(const std::string &folder);
// Whether a crash inside projectM was caught in this process. After one the
// process can't be trusted (memory may be corrupt): the helper exits.
bool crashWasCaught();

struct RendererConfig {
	uint32_t width = 1280;
	uint32_t height = 720;
	double fps = 60.0;
	uint32_t meshWidth = 48;
	uint32_t meshHeight = 32;
	double softCutSeconds = 3.0;
	float beatSensitivity = 1.0f;
	std::vector<std::string> texturePaths;
};

struct RendererFrame {
	std::vector<uint8_t> pixels; // RGBA8, rows bottom first
	uint32_t width = 0;
	uint32_t height = 0;
	uint64_t serial = 0;
};

class ProjectMEngine {
public:
	// Called on the render thread, also after abandon(): they must not
	// refer to the owner.
	struct Events {
		// `path` is the preset file. presetLoading comes just before
		// projectM sees it.
		std::function<void(const std::string &path)> presetLoading;
		std::function<void(const std::string &path, const std::string &message)> presetFailed;
		std::function<void(const std::string &path, const std::string &what)> presetCrashed;
		// Not loaded: it would trip a known projectM bug (knownProjectMBug).
		std::function<void(const std::string &path, const std::string &why)> presetRefused;
		// The preset rendered cleanly for a while after loading, or was
		// left (another preset, a clean stop) without trouble.
		std::function<void(const std::string &path)> presetSettled;
		// It crashed, but not through its own fault (the graphics driver
		// went down with a Remote Desktop disconnect): not blamed, and no
		// longer loading. Only from the helper process (projectm-renderer).
		std::function<void(const std::string &path)> presetExcused;
		// A new frame is ready for takeFrame().
		std::function<void()> frameReady;
	};

	ProjectMEngine(RendererConfig config, Events events);
	// Stops the thread, waiting up to 3 s; a thread stuck in a preset is
	// left behind (as abandon() does) rather than waited on.
	~ProjectMEngine();

	void setAudio(std::shared_ptr<const AudioStream> audio);
	// Loads a preset (soft cut when `smooth`). Last request wins.
	void loadPreset(const std::string &path, bool smooth);
	// Renders only while active, one frame per request (OBS's video_tick):
	// requests that pile up while a frame renders make one frame.
	void setActive(bool active);
	void requestFrame();

	// Swaps in the newest frame if it is newer than `frame`. Any thread.
	bool takeFrame(RendererFrame &frame);

	// When the render thread last finished a frame (os_gettime_ns), or 0
	// before the first; and the preset it is on.
	uint64_t heartbeatNs() const;
	// When the OpenGL context was made (os_gettime_ns), or 0 while the
	// driver is still making it. Some drivers block here (AMD, while the
	// Remote Desktop session is disconnected): that is no preset's fault.
	uint64_t startedNs() const;
	// When the preset being loaded started loading, until its first frame
	// is out; 0 when not loading. Loads (shader compiles) take longer.
	// Read it before heartbeatNs(): the render thread updates the
	// heartbeat first, then clears this.
	uint64_t loadingSinceNs() const;
	std::string currentPreset() const;
	// Set if the renderer could not start (no OpenGL 3.3, ...).
	std::string error() const;

	// Lets go of a stuck render thread without waiting for it: its state
	// lives on with the thread. The object can then be destroyed.
	void abandon();
	// Stops it without waiting (a clean stop: no preset is blamed), for a
	// renderer still waiting on the driver for its context.
	void release();
	// The preset it is loading, or else the one it is rendering.
	std::string activePreset() const;

private:
	struct Shared;
	static void run(std::shared_ptr<Shared> shared);

	std::shared_ptr<Shared> shared_;
	std::thread thread_;
};

// Renders preset thumbnails and animated previews in the OpenDrop VJ cache
// format (core/visualizer.hpp) on a background thread with its own
// context, one preset at a time, guarded like the live renderer. Results go
// to `outputDir`; presets that fail or crash are reported.
class PreviewEngine {
public:
	struct Job {
		std::string presetPath; // the .milk file
		std::string thumbPath;  // where to write the .rgba, or empty
		std::string stripPath;  // where to write the .strip, or empty
	};
	struct Events {
		// Before a preset is loaded and after it is done (ok = written;
		// presetAtFault = projectM rejected or crashed on the preset, as
		// opposed to I/O or OpenGL trouble).
		std::function<void(const Job &job)> started;
		std::function<void(const Job &job, bool ok, bool presetAtFault, const std::string &why)> finished;
		// The queue ran empty after doing work.
		std::function<void()> idle;
	};

	PreviewEngine(std::vector<std::string> texturePaths, Events events);
	// Stops the thread, waiting up to 3 s, then leaves it behind.
	~PreviewEngine();

	void enqueue(std::vector<Job> jobs);
	void cancel();
	size_t pending() const;

private:
	struct Shared;
	static void run(std::shared_ptr<Shared> shared);

	std::shared_ptr<Shared> shared_;
	std::thread thread_;
};

} // namespace pm::viz
