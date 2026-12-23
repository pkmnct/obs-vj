#include "plugin/visualizer/projectm-engine.hpp"

#include "core/visualizer.hpp"
#include "plugin/visualizer/gl-context.hpp"

#ifdef _WIN32
#include <GL/glew.h>
#include <windows.h>
// After windows.h.
#include <dbghelp.h>
#else
#include <OpenGL/gl3.h>
#include <dlfcn.h>
#endif

#include <projectM-4/projectM.h>

#include "plugin/visualizer/viz-platform.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

namespace pm::viz {

namespace {

constexpr const char *kLog = "[projection-mapping] milkdrop:";
// Frames a preset renders cleanly after loading before it counts as good.
constexpr uint64_t kSettleFrames = 90;

// --- Guarded projectM calls ------------------------------------------------------
//
// projectM runs preset code (expressions, generated shaders) from files we
// don't control. On Windows a crash inside it is turned into an error code
// on this thread instead of taking OBS down. The instance it happened in is
// then abandoned, never touched again (not even destroyed): its state can't
// be trusted. This is best effort: memory it corrupted stays corrupted. The
// crash journal (see milkdrop-source.cpp) is the backstop for what this
// can't catch.

#ifdef _WIN32
// Evidence of a caught crash, so it can be traced (to projectM, or to the
// graphics driver): where it happened, logged, and a minidump.
using MiniDumpWriteDumpFn = BOOL(WINAPI *)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
					   PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
MiniDumpWriteDumpFn writeMiniDump = nullptr; // loaded up front: not in a crash
std::atomic<bool> caughtCrash{false};
std::wstring dumpDir;
thread_local char crashWhere[512];

void recordCrash(EXCEPTION_POINTERS *info)
{
	caughtCrash = true;
	// "module+offset": the plugin (projectM is linked in) or a driver.
	const void *address = info->ExceptionRecord->ExceptionAddress;
	HMODULE module = nullptr;
	char name[MAX_PATH] = "?";
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			       static_cast<LPCSTR>(address), &module) &&
	    GetModuleFileNameA(module, name, sizeof name)) {
		const char *slash = std::strrchr(name, '\\');
		std::memmove(name, slash ? slash + 1 : name, std::strlen(slash ? slash + 1 : name) + 1);
	}
	const uintptr_t offset = reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(module);
	int n = std::snprintf(crashWhere, sizeof crashWhere, " at %s+0x%llx", name, (unsigned long long)offset);
	if (info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
	    info->ExceptionRecord->NumberParameters >= 2 && n > 0 && n < (int)sizeof crashWhere) {
		const ULONG_PTR *p = info->ExceptionRecord->ExceptionInformation;
		n += std::snprintf(crashWhere + n, sizeof crashWhere - n, " (%s 0x%llx)",
				   p[0] == 0 ? "reading" : p[0] == 1 ? "writing" : "executing",
				   (unsigned long long)p[1]);
	}

	if (!writeMiniDump || dumpDir.empty()) {
		return;
	}
	CreateDirectoryW(dumpDir.c_str(), nullptr);
	SYSTEMTIME t;
	GetLocalTime(&t);
	wchar_t file[MAX_PATH];
	swprintf(file, MAX_PATH, L"%ls\\milkdrop-%04u%02u%02u-%02u%02u%02u-%lu.dmp", dumpDir.c_str(), t.wYear,
		 t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, GetCurrentThreadId());
	HANDLE handle = CreateFileW(file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return;
	}
	MINIDUMP_EXCEPTION_INFORMATION exception = {GetCurrentThreadId(), info, FALSE};
	const auto type = static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo |
						     MiniDumpWithUnloadedModules);
	if (writeMiniDump(GetCurrentProcess(), GetCurrentProcessId(), handle, type, &exception, nullptr, nullptr) &&
	    n > 0 && n < (int)sizeof crashWhere) {
		std::snprintf(crashWhere + n, sizeof crashWhere - n, "; dump: %ls", file);
	}
	CloseHandle(handle);
}

int crashFilter(EXCEPTION_POINTERS *info)
{
	switch (info->ExceptionRecord->ExceptionCode) {
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
	case EXCEPTION_DATATYPE_MISALIGNMENT:
	case EXCEPTION_FLT_DIVIDE_BY_ZERO:
	case EXCEPTION_FLT_INVALID_OPERATION:
	case EXCEPTION_FLT_OVERFLOW:
	case EXCEPTION_FLT_STACK_CHECK:
	case EXCEPTION_ILLEGAL_INSTRUCTION:
	case EXCEPTION_IN_PAGE_ERROR:
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_INT_OVERFLOW:
	case EXCEPTION_PRIV_INSTRUCTION:
	case 0xE06D7363: // a C++ exception escaping projectM's C API
		recordCrash(info);
		return EXCEPTION_EXECUTE_HANDLER;
	default:
		return EXCEPTION_CONTINUE_SEARCH;
	}
}

// No C++ objects with destructors in these: __try needs plain frames.
unsigned long guardedCreate(projectm_handle *out)
{
	__try {
		*out = projectm_create();
		return 0;
	} __except (crashFilter(GetExceptionInformation())) {
		return GetExceptionCode();
	}
}

unsigned long guardedLoad(projectm_handle handle, const char *data, bool smooth)
{
	__try {
		projectm_load_preset_data(handle, data, smooth);
		return 0;
	} __except (crashFilter(GetExceptionInformation())) {
		return GetExceptionCode();
	}
}

unsigned long guardedRender(projectm_handle handle)
{
	__try {
		projectm_opengl_render_frame(handle);
		return 0;
	} __except (crashFilter(GetExceptionInformation())) {
		return GetExceptionCode();
	}
}
#else
unsigned long guardedCreate(projectm_handle *out)
{
	*out = projectm_create();
	return 0;
}

unsigned long guardedLoad(projectm_handle handle, const char *data, bool smooth)
{
	projectm_load_preset_data(handle, data, smooth);
	return 0;
}

unsigned long guardedRender(projectm_handle handle)
{
	projectm_opengl_render_frame(handle);
	return 0;
}
#endif

// Also says where, on Windows (the last crash on this thread).
std::string crashText(unsigned long code)
{
	char text[64];
	std::snprintf(text, sizeof text, "crashed inside projectM (exception 0x%08lX)", code);
#ifdef _WIN32
	return text + std::string(crashWhere);
#else
	return text;
#endif
}

std::filesystem::path toPath(const std::string &utf8)
{
	return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

// Preset files are read here, not by projectM: it opens files with the
// ANSI code page on Windows, which can't open every path.
bool readFile(const std::string &path, std::string &data)
{
	std::ifstream in(toPath(path), std::ios::binary);
	if (!in) {
		return false;
	}
	std::ostringstream text;
	text << in.rdbuf();
	data = text.str();
	return true;
}

// A colour texture and framebuffer to render into.
struct Target {
	GLuint texture = 0;
	GLuint framebuffer = 0;
	uint32_t width = 0;
	uint32_t height = 0;

	bool create(uint32_t w, uint32_t h)
	{
		width = w;
		height = h;
		glGenTextures(1, &texture);
		glBindTexture(GL_TEXTURE_2D, texture);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glBindTexture(GL_TEXTURE_2D, 0);
		glGenFramebuffers(1, &framebuffer);
		glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
		const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		return complete;
	}

	void destroy()
	{
		if (framebuffer) {
			glDeleteFramebuffers(1, &framebuffer);
		}
		if (texture) {
			glDeleteTextures(1, &texture);
		}
		framebuffer = texture = 0;
	}

	// Binds for projectM: it draws its final image into the framebuffer
	// bound when it's called (patched, see cmake/patch-projectm.cmake).
	void bind() const { glBindFramebuffer(GL_FRAMEBUFFER, framebuffer); }

	void bindForRead() const
	{
		glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
		glReadBuffer(GL_COLOR_ATTACHMENT0);
		glPixelStorei(GL_PACK_ALIGNMENT, 4);
		glPixelStorei(GL_PACK_ROW_LENGTH, 0);
	}
};

projectm_handle makeInstance(uint32_t width, uint32_t height, const std::vector<std::string> &texturePaths,
			     unsigned long &crash)
{
	projectm_handle handle = nullptr;
	crash = guardedCreate(&handle);
	if (!handle) {
		return nullptr;
	}
	projectm_set_window_size(handle, width, height);
	// We choose the presets: projectM never switches on its own.
	projectm_set_preset_locked(handle, true);
	projectm_set_preset_duration(handle, 1.0e9);
	projectm_set_hard_cut_enabled(handle, false);
	projectm_set_aspect_correction(handle, true);
	std::vector<const char *> paths;
	for (const std::string &p : texturePaths) {
		paths.push_back(p.c_str());
	}
	if (!paths.empty()) {
		projectm_set_texture_search_paths(handle, paths.data(), paths.size());
	}
	return handle;
}

} // namespace

bool crashWasCaught()
{
#ifdef _WIN32
	return caughtCrash.load();
#else
	return false;
#endif
}

void setCrashDumpFolder(const std::string &folder)
{
#ifdef _WIN32
	if (HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll")) {
		writeMiniDump = reinterpret_cast<MiniDumpWriteDumpFn>(GetProcAddress(dbghelp, "MiniDumpWriteDump"));
	}
	dumpDir = toPath(folder).wstring();
#else
	(void)folder;
#endif
}

// --- ProjectMEngine ------------------------------------------------------------

struct ProjectMEngine::Shared {
	RendererConfig config;
	Events events;

	mutable std::mutex mutex;
	std::condition_variable wake;
	bool stopping = false;
	bool active = true;
	int frameRequests = 0;
	std::optional<std::pair<std::string, bool>> pendingPreset;
	std::shared_ptr<const AudioStream> tap;
	RendererFrame front;
	std::string current;
	std::string error;

	std::atomic<uint64_t> heartbeat{0};
	// When the current load started (os_gettime_ns), until its first frame
	// is rendered; 0 otherwise.
	std::atomic<uint64_t> loadingSince{0};
	// When the OpenGL context was up (os_gettime_ns); 0 before.
	std::atomic<uint64_t> startedAt{0};
	std::string loadingPath; // what loadingSince is about (under mutex)
	bool abandoned = false;
	bool cleanStop = false; // stopped by the destructor, not abandon()
	bool exited = false; // run() returned
	std::condition_variable done;

	// Render thread only.
	std::string loading; // the preset projectM is loading, for its callback
	bool loadFailed = false;
};

ProjectMEngine::ProjectMEngine(RendererConfig config, Events events) : shared_(std::make_shared<Shared>())
{
	shared_->config = std::move(config);
	shared_->events = std::move(events);
	thread_ = std::thread([shared = shared_] {
		run(shared);
		std::lock_guard lock(shared->mutex);
		shared->exited = true;
		shared->done.notify_all();
	});
}

namespace {

// A thread we stop waiting for may still run this plugin's code later, so
// the plugin must not be unloaded under it: keep it loaded until the
// process ends (once is enough).
void pinModule()
{
	static std::once_flag once;
	std::call_once(once, [] {
#ifdef _WIN32
		HMODULE module = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
				   reinterpret_cast<LPCWSTR>(&pinModule), &module);
#else
		Dl_info info = {};
		if (dladdr(reinterpret_cast<void *>(&pinModule), &info) && info.dli_fname) {
			dlopen(info.dli_fname, RTLD_NOW | RTLD_NODELETE);
		}
#endif
	});
}

// Lets go of a thread without waiting for it.
void detachThread(std::thread &thread)
{
	if (thread.joinable()) {
		pinModule();
		thread.detach();
	}
}

// Waits on `wake` until `ready`, handling window messages meanwhile (see
// GlContext::pumpMessages).
template<typename Pred>
void waitPumping(std::condition_variable &wake, std::unique_lock<std::mutex> &lock, Pred ready)
{
	while (!ready()) {
		wake.wait_for(lock, std::chrono::milliseconds(100));
		lock.unlock();
		GlContext::pumpMessages();
		lock.lock();
	}
}

// Waits a little for a stopping thread; one stuck in a preset is let go
// rather than waited on forever (its state lives on with the thread).
template<typename SharedT>
void stopThread(std::thread &thread, SharedT &shared, const char *what)
{
	if (!thread.joinable()) {
		return;
	}
	std::unique_lock lock(shared.mutex);
	shared.stopping = true;
	shared.wake.notify_all();
	const bool exited = shared.done.wait_for(lock, std::chrono::seconds(3), [&] { return shared.exited; });
	lock.unlock();
	if (exited) {
		thread.join();
	} else {
		blog(LOG_WARNING, "%s the %s thread did not stop; leaving it behind", kLog, what);
		detachThread(thread);
	}
}

} // namespace

ProjectMEngine::~ProjectMEngine()
{
	if (thread_.joinable()) {
		{
			std::lock_guard lock(shared_->mutex);
			shared_->cleanStop = true;
		}
		stopThread(thread_, *shared_, "render");
	}
}

void ProjectMEngine::abandon()
{
	{
		std::lock_guard lock(shared_->mutex);
		shared_->stopping = true;
		shared_->abandoned = true;
		shared_->tap.reset();
	}
	shared_->wake.notify_all();
	detachThread(thread_);
}

void ProjectMEngine::release()
{
	{
		std::lock_guard lock(shared_->mutex);
		shared_->stopping = true;
		shared_->cleanStop = true;
		shared_->tap.reset();
	}
	shared_->wake.notify_all();
	detachThread(thread_);
}

std::string ProjectMEngine::activePreset() const
{
	std::lock_guard lock(shared_->mutex);
	return shared_->loadingSince.load() ? shared_->loadingPath : shared_->current;
}

void ProjectMEngine::setAudio(std::shared_ptr<const AudioStream> tap)
{
	// The old one goes after the lock: closing an audio device takes a
	// moment, and OBS's graphics thread wants this lock every frame.
	std::lock_guard lock(shared_->mutex);
	shared_->tap.swap(tap);
}

void ProjectMEngine::loadPreset(const std::string &path, bool smooth)
{
	{
		std::lock_guard lock(shared_->mutex);
		shared_->pendingPreset = std::make_pair(path, smooth);
	}
	shared_->wake.notify_all();
}

void ProjectMEngine::requestFrame()
{
	{
		std::lock_guard lock(shared_->mutex);
		++shared_->frameRequests;
	}
	shared_->wake.notify_all();
}

void ProjectMEngine::setActive(bool active)
{
	{
		std::lock_guard lock(shared_->mutex);
		shared_->active = active;
	}
	shared_->wake.notify_all();
}

bool ProjectMEngine::takeFrame(RendererFrame &frame)
{
	std::lock_guard lock(shared_->mutex);
	if (shared_->front.serial == 0 || shared_->front.serial == frame.serial) {
		return false;
	}
	std::swap(frame, shared_->front);
	// The old buffer goes back to be reused; mark it as not a frame.
	shared_->front.serial = frame.serial;
	return true;
}

uint64_t ProjectMEngine::heartbeatNs() const
{
	return shared_->heartbeat.load();
}

uint64_t ProjectMEngine::startedNs() const
{
	return shared_->startedAt.load();
}

uint64_t ProjectMEngine::loadingSinceNs() const
{
	return shared_->loadingSince.load();
}

std::string ProjectMEngine::currentPreset() const
{
	std::lock_guard lock(shared_->mutex);
	return shared_->current;
}

std::string ProjectMEngine::error() const
{
	std::lock_guard lock(shared_->mutex);
	return shared_->error;
}

void ProjectMEngine::run(std::shared_ptr<Shared> shared)
{
	os_set_thread_name("pm-milkdrop-render");
	RendererConfig config;
	{
		std::lock_guard lock(shared->mutex);
		config = shared->config;
	}
	auto fail = [&](const std::string &what) {
		blog(LOG_WARNING, "%s %s", kLog, what.c_str());
		std::lock_guard lock(shared->mutex);
		shared->error = what;
	};

	std::string error;
	std::unique_ptr<GlContext> gl = GlContext::create(error);
	if (!gl) {
		fail("no OpenGL context: " + error);
		return;
	}
	blog(LOG_INFO, "%s rendering %ux%u at %.2f fps with %s", kLog, config.width, config.height, config.fps,
	     GlContext::describeCurrent().c_str());
	shared->startedAt = os_gettime_ns();

	Target target;
	if (!target.create(config.width, config.height)) {
		fail("the render target is not complete");
		return;
	}

	unsigned long crash = 0;
	auto makeProjectM = [&]() {
		projectm_handle handle = makeInstance(config.width, config.height, config.texturePaths, crash);
		if (handle) {
			projectm_set_mesh_size(handle, config.meshWidth, config.meshHeight);
			projectm_set_fps(handle, (int32_t)std::lround(config.fps));
			projectm_set_soft_cut_duration(handle, config.softCutSeconds);
			projectm_set_beat_sensitivity(handle, config.beatSensitivity);
			projectm_set_preset_switch_failed_event_callback(
				handle,
				[](const char *, const char *message, void *data) {
					auto *s = static_cast<Shared *>(data);
					s->loadFailed = true;
					if (s->events.presetFailed) {
						s->events.presetFailed(s->loading, message ? message : "");
					}
				},
				shared.get());
		}
		return handle;
	};
	projectm_handle projectM = makeProjectM();
	if (!projectM) {
		fail(crash ? crashText(crash) : "projectM could not start (OpenGL 3.3 missing?)");
		return;
	}

	// Readback: three pixel buffers in turn, each read once its fence says
	// the copy is done, so the render thread never waits on the GPU.
	constexpr int kSlots = 3;
	const size_t frameBytes = size_t(config.width) * config.height * 4;
	GLuint pbos[kSlots] = {};
	GLsync fences[kSlots] = {};
	glGenBuffers(kSlots, pbos);
	for (GLuint pbo : pbos) {
		glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
		glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)frameBytes, nullptr, GL_STREAM_READ);
	}
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	int slot = 0;

	const unsigned int maxPcm = std::max(1u, projectm_pcm_get_max_samples());
	std::vector<float> pcm(size_t(maxPcm) * 2);
	uint64_t audioCursor = 0;
	std::shared_ptr<const AudioStream> tap;

	RendererFrame back;
	uint64_t serial = 0;
	uint64_t statStart = 0, statFrames = 0, statRenderNs = 0, statReadNs = 0, statSlowest = 0;
	uint64_t framesSinceLoad = 0;
	bool settled = true;
	std::string current;

	for (;;) {
		GlContext::pumpMessages();
		std::optional<std::pair<std::string, bool>> preset;
		std::shared_ptr<const AudioStream> oldTap; // let go after the lock (see setAudio)
		{
			std::unique_lock lock(shared->mutex);
			// One frame per OBS frame (requestFrame, from video_tick), so
			// the renderer keeps OBS's pace without timers of its own.
			waitPumping(shared->wake, lock, [&] {
				return shared->stopping || (shared->active && shared->frameRequests > 0);
			});
			if (shared->stopping) {
				break;
			}
			shared->frameRequests = 0;
			preset.swap(shared->pendingPreset);
			if (tap != shared->tap) {
				oldTap = std::exchange(tap, shared->tap);
				audioCursor = tap ? tap->written() : 0;
			}
		}
		if (preset) {
			std::string data;
			std::string bug;
			if (!readFile(preset->first, data)) {
				shared->loading = preset->first;
				if (shared->events.presetFailed) {
					shared->events.presetFailed(preset->first, "the file can't be read");
				}
			} else if (!(bug = knownProjectMBug(data)).empty()) {
				// Refused before projectM sees it.
				if (shared->events.presetRefused) {
					shared->events.presetRefused(preset->first, bug);
				}
			} else {
				shared->loading = preset->first;
				shared->loadFailed = false;
				// On disk before projectM sees it (the crash journal).
				if (shared->events.presetLoading) {
					shared->events.presetLoading(preset->first);
				}
				{
					std::lock_guard lock(shared->mutex);
					shared->loadingPath = preset->first;
					shared->loadingSince = os_gettime_ns();
				}
				target.bind();
				crash = guardedLoad(projectM, data.c_str(), preset->second);
				if (crash) {
					blog(LOG_ERROR, "%s '%s' %s; starting over", kLog, preset->first.c_str(),
					     crashText(crash).c_str());
					if (shared->events.presetCrashed) {
						shared->events.presetCrashed(preset->first, crashText(crash));
					}
					projectM = makeProjectM(); // the old one is abandoned
					shared->loadingSince = 0;
				} else if (!shared->loadFailed) {
					// Left before it settled, but without trouble.
					if (!settled && shared->events.presetSettled) {
						shared->events.presetSettled(current);
					}
					current = preset->first;
					framesSinceLoad = 0;
					settled = false;
					std::lock_guard lock(shared->mutex);
					shared->current = current;
				}
			}
			if (!projectM) {
				fail("projectM could not restart after a crash");
				break;
			}
		}

		// Audio since the last frame (the newest, if more piled up).
		if (tap) {
			const size_t frames = tap->readSince(audioCursor, pcm.data(), maxPcm);
			if (frames) {
				projectm_pcm_add_float(projectM, pcm.data(), (unsigned int)frames, PROJECTM_STEREO);
			}
		}

		target.bind();
		const uint64_t renderStart = os_gettime_ns();
		crash = guardedRender(projectM);
		const uint64_t renderNs = os_gettime_ns() - renderStart;
		statRenderNs += renderNs;
		statSlowest = std::max(statSlowest, renderNs);
		if (crash) {
			blog(LOG_ERROR, "%s '%s' %s while rendering; starting over", kLog, current.c_str(),
			     crashText(crash).c_str());
			if (shared->events.presetCrashed) {
				shared->events.presetCrashed(current, crashText(crash));
			}
			projectM = makeProjectM();
			if (!projectM) {
				fail("projectM could not restart after a crash");
				break;
			}
			current.clear();
			settled = true;
			continue;
		}
		if (!settled && ++framesSinceLoad >= kSettleFrames) {
			settled = true;
			if (shared->events.presetSettled) {
				shared->events.presetSettled(current);
			}
		}

		// Start this frame's copy; collect the oldest finished one.
		const uint64_t readStart = os_gettime_ns();
		target.bindForRead();
		glBindBuffer(GL_PIXEL_PACK_BUFFER, pbos[slot]);
		glReadPixels(0, 0, (GLsizei)config.width, (GLsizei)config.height, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
		if (fences[slot]) {
			glDeleteSync(fences[slot]);
		}
		fences[slot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		glFlush();

		const int oldest = (slot + 1) % kSlots;
		if (fences[oldest]) {
			const GLenum state = glClientWaitSync(fences[oldest], 0, 0);
			if (state == GL_ALREADY_SIGNALED || state == GL_CONDITION_SATISFIED) {
				glDeleteSync(fences[oldest]);
				fences[oldest] = nullptr;
				glBindBuffer(GL_PIXEL_PACK_BUFFER, pbos[oldest]);
				const void *mapped =
					glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)frameBytes, GL_MAP_READ_BIT);
				if (mapped) {
					back.pixels.resize(frameBytes);
					std::memcpy(back.pixels.data(), mapped, frameBytes);
					glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
					back.width = config.width;
					back.height = config.height;
					back.serial = ++serial;
					{
						std::lock_guard lock(shared->mutex);
						std::swap(back, shared->front);
					}
					if (shared->events.frameReady) {
						shared->events.frameReady();
					}
				}
			}
		}
		glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
		slot = (slot + 1) % kSlots;
		const uint64_t beat = os_gettime_ns();
		statReadNs += beat - readStart;
		shared->heartbeat = beat;
		shared->loadingSince = 0;

		++statFrames;
		if (!statStart) {
			statStart = beat;
		} else if (beat - statStart >= 30'000'000'000ull) {
			blog(LOG_INFO,
			     "%s %ux%u: %.1f fps over the last 30 s (OBS runs at %.2f); projectM %.2f ms a frame (slowest "
			     "%.0f ms), readback %.2f ms",
			     kLog, config.width, config.height, (double)statFrames * 1e9 / (double)(beat - statStart),
			     config.fps, (double)statRenderNs / 1e6 / (double)statFrames, (double)statSlowest / 1e6,
			     (double)statReadNs / 1e6 / (double)statFrames);
			statStart = beat;
			statFrames = statRenderNs = statReadNs = statSlowest = 0;
		}
	}

	// Stopped cleanly: the preset on screen did nothing wrong.
	if (!settled && !current.empty()) {
		bool abandoned;
		{
			std::lock_guard lock(shared->mutex);
			abandoned = shared->abandoned || !shared->cleanStop;
		}
		if (!abandoned && shared->events.presetSettled) {
			shared->events.presetSettled(current);
		}
	}

	for (GLsync fence : fences) {
		if (fence) {
			glDeleteSync(fence);
		}
	}
	glDeleteBuffers(kSlots, pbos);
	if (projectM) {
		projectm_destroy(projectM);
	}
	target.destroy();
	gl->doneCurrent();
}

// --- PreviewEngine -------------------------------------------------------------

struct PreviewEngine::Shared {
	std::vector<std::string> texturePaths;
	Events events;
	mutable std::mutex mutex;
	std::condition_variable wake;
	std::vector<Job> queue; // taken from the front
	size_t next = 0;
	bool stopping = false;
	bool failed = false; // set by projectM's callback during a job
	bool exited = false; // run() returned
	std::condition_variable done;
};

PreviewEngine::PreviewEngine(std::vector<std::string> texturePaths, Events events)
	: shared_(std::make_shared<Shared>())
{
	shared_->texturePaths = std::move(texturePaths);
	shared_->events = std::move(events);
	thread_ = std::thread([shared = shared_] {
		run(shared);
		std::lock_guard lock(shared->mutex);
		shared->exited = true;
		shared->done.notify_all();
	});
}

PreviewEngine::~PreviewEngine()
{
	stopThread(thread_, *shared_, "preview");
}

void PreviewEngine::enqueue(std::vector<Job> jobs)
{
	{
		std::lock_guard lock(shared_->mutex);
		shared_->queue.erase(shared_->queue.begin(), shared_->queue.begin() + (ptrdiff_t)shared_->next);
		shared_->next = 0;
		for (Job &job : jobs) {
			shared_->queue.push_back(std::move(job));
		}
	}
	shared_->wake.notify_all();
}

void PreviewEngine::cancel()
{
	std::lock_guard lock(shared_->mutex);
	shared_->queue.clear();
	shared_->next = 0;
}

size_t PreviewEngine::pending() const
{
	std::lock_guard lock(shared_->mutex);
	return shared_->queue.size() - shared_->next;
}

namespace {

bool writeAtomically(const std::string &path, const std::vector<uint8_t> &bytes)
{
	std::error_code ec;
	const std::filesystem::path target = toPath(path);
	std::filesystem::create_directories(target.parent_path(), ec);
	std::filesystem::path temp = target;
	temp += ".tmp";
	{
		std::ofstream out(temp, std::ios::binary | std::ios::trunc);
		if (!out) {
			return false;
		}
		out.write(reinterpret_cast<const char *>(bytes.data()), (std::streamsize)bytes.size());
		if (!out) {
			return false;
		}
	}
	std::filesystem::rename(temp, target, ec);
	return !ec;
}

} // namespace

void PreviewEngine::run(std::shared_ptr<Shared> shared)
{
	os_set_thread_name("pm-milkdrop-previews");
	std::string error;
	std::unique_ptr<GlContext> gl = GlContext::create(error);
	if (!gl) {
		blog(LOG_WARNING, "%s previews: no OpenGL context: %s", kLog, error.c_str());
		return;
	}
	const std::vector<float> pcm = cache::syntheticPcm();

	bool worked = false; // jobs done since the last idle event
	for (;;) {
		Job job;
		{
			std::unique_lock lock(shared->mutex);
			if (worked && shared->next >= shared->queue.size() && shared->events.idle) {
				worked = false;
				auto idle = shared->events.idle;
				lock.unlock();
				idle();
				lock.lock();
			}
			waitPumping(shared->wake, lock,
				    [&] { return shared->stopping || shared->next < shared->queue.size(); });
			if (shared->stopping) {
				break;
			}
			job = shared->queue[shared->next++];
			worked = true;
		}
		GlContext::pumpMessages();
		if (shared->events.started) {
			shared->events.started(job);
		}

		std::string data;
		if (!readFile(job.presetPath, data)) {
			if (shared->events.finished) {
				shared->events.finished(job, false, false, "the file can't be read");
			}
			continue;
		}
		if (std::string bug = knownProjectMBug(data); !bug.empty()) {
			if (shared->events.finished) {
				shared->events.finished(job, false, true, bug);
			}
			continue;
		}

		// One pass per output: a fresh instance each, at that output's
		// size, the same frames OpenDrop VJ renders.
		struct Output {
			const std::string *path;
			uint32_t width, height;
			int frames, stride;
		};
		const Output outputs[] = {
			{&job.thumbPath, cache::kThumbWidth, cache::kThumbHeight, 1, 0},
			{&job.stripPath, cache::kPreviewWidth, cache::kPreviewHeight, cache::kPreviewFrames,
			 cache::kPreviewStride},
		};
		bool ok = true;
		bool presetAtFault = false;
		std::string why;
		for (const Output &output : outputs) {
			if (output.path->empty() || !ok) {
				continue;
			}
			Target target;
			unsigned long crash = 0;
			projectm_handle handle = nullptr;
			if (target.create(output.width, output.height)) {
				handle = makeInstance(output.width, output.height, shared->texturePaths, crash);
			}
			if (!handle) {
				ok = false;
				why = crash ? crashText(crash) : "projectM could not start";
				// Not this preset's doing: nothing of it has run yet.
				target.destroy();
				continue;
			}
			shared->failed = false;
			projectm_set_preset_switch_failed_event_callback(
				handle, [](const char *, const char *, void *s) { static_cast<Shared *>(s)->failed = true; },
				shared.get());
			target.bind();
			crash = guardedLoad(handle, data.c_str(), false);

			auto renderOne = [&]() {
				projectm_pcm_add_float(handle, pcm.data(), (unsigned int)(pcm.size() / 2), PROJECTM_STEREO);
				target.bind();
				return guardedRender(handle);
			};
			for (int i = 0; i < cache::kThumbWarmupFrames && !crash; ++i) {
				crash = renderOne();
			}
			std::vector<uint8_t> bytes;
			const size_t frameBytes = size_t(output.width) * output.height * 4;
			bytes.reserve(frameBytes * output.frames);
			for (int f = 0; f < output.frames && !crash && !shared->failed; ++f) {
				for (int s = 0; f > 0 && s < output.stride && !crash; ++s) {
					crash = renderOne();
				}
				if (crash) {
					break;
				}
				const size_t at = bytes.size();
				bytes.resize(at + frameBytes);
				target.bindForRead();
				glReadPixels(0, 0, (GLsizei)output.width, (GLsizei)output.height, GL_RGBA, GL_UNSIGNED_BYTE,
					     bytes.data() + at);
				cache::flipRows(bytes.data() + at, size_t(output.width) * 4, output.height);
			}

			if (crash) {
				ok = false;
				presetAtFault = true;
				why = crashText(crash);
				// Abandoned, like the live renderer's.
			} else {
				projectm_destroy(handle);
				if (shared->failed) {
					ok = false;
					presetAtFault = true;
					why = "projectM rejected the preset";
				} else if (!writeAtomically(*output.path, bytes)) {
					ok = false;
					why = "the file can't be written";
				}
			}
			target.destroy();
		}
		if (shared->events.finished) {
			shared->events.finished(job, ok, presetAtFault, why);
		}
	}
	gl->doneCurrent();
}

} // namespace pm::viz
