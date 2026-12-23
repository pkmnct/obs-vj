#pragma once

// The MilkDrop source's renderers: a live one, and one for thumbnails and
// previews. On Windows each runs projectM in a helper process
// (pm-milkdrop-helper.exe, see helper-protocol.hpp): a preset that crashes
// projectM, or a graphics driver that wedges (AMD's, when a Remote Desktop
// session disconnects mid-frame), costs only the helper, which is killed
// and started again. Elsewhere they run the engine (projectm-engine.hpp)
// on threads in OBS's process.
//
// Bad presets: a preset projectM rejects is reported (presetFailed); one
// that crashes it is reported (presetCrashed), and the renderer reports an
// error() so its owner starts a new one. A preset that hangs stops the
// heartbeat; the owner can abandon() the renderer (killing its helper) and
// start a new one.

#include "plugin/audio/audio-feed.hpp"
#include "plugin/visualizer/projectm-engine.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pm::viz {

class ProjectMRenderer {
public:
	// Called on a thread of the renderer's, never after it is destroyed,
	// abandoned or released.
	using Events = ProjectMEngine::Events;

	ProjectMRenderer(RendererConfig config, Events events);
	// Stops it, waiting up to 3 s; then kills the helper.
	~ProjectMRenderer();

	// The feed it reacts to; null for none.
	void setAudio(std::shared_ptr<pm::audio::Feed> feed);
	// Loads a preset (soft cut when `smooth`). Last request wins.
	void loadPreset(const std::string &path, bool smooth);
	// Renders only while active, one frame per request (OBS's video_tick).
	void setActive(bool active);
	void requestFrame();

	// Copies in the newest frame if it is newer than `frame`. Any thread.
	bool takeFrame(RendererFrame &frame);

	// Times on os_gettime_ns's clock; see ProjectMEngine.
	uint64_t heartbeatNs() const;
	uint64_t startedNs() const;
	// Read it before heartbeatNs().
	uint64_t loadingSinceNs() const;
	std::string currentPreset() const;
	// Set if the renderer could not start or stopped (its helper crashed,
	// say): the owner makes a new one.
	std::string error() const;

	// Lets go of a stuck renderer at once (killing its helper).
	void abandon();
	// Stops it without waiting, blaming no preset.
	void release();
	// The preset it is loading, or else the one it is rendering.
	std::string activePreset() const;

	struct Impl;

private:
	std::unique_ptr<Impl> impl_;
};

// Renders preset thumbnails and animated previews in the OpenDrop VJ cache
// format (core/visualizer.hpp), one preset at a time. A preset that crashes
// the helper is reported (presetAtFault) and the rest carry on in a new one.
class PreviewRenderer {
public:
	using Job = PreviewEngine::Job;
	using Events = PreviewEngine::Events;

	PreviewRenderer(std::vector<std::string> texturePaths, Events events);
	~PreviewRenderer();

	void enqueue(std::vector<Job> jobs);
	void cancel();
	size_t pending() const;

	struct Impl;

private:
	std::unique_ptr<Impl> impl_;
};

} // namespace pm::viz
