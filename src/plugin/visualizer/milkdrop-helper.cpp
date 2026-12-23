// pm-milkdrop-helper.exe: runs projectM (the engine, projectm-engine.*) for
// the plugin, in a process of its own. See helper-protocol.hpp.
//
//   pm-milkdrop-helper.exe --in <pipe name> --out <pipe name>
//
// The pipes are the plugin's named pipes, opened here. The first message is a Config; a
// width of 0 starts preview mode (thumbnails and previews), anything else
// a live renderer. The helper ends when the plugin says Quit or its pipe
// closes, and after a crash it caught (kExitAfterCrash).

#include "plugin/visualizer/helper-protocol.hpp"
#include "plugin/visualizer/projectm-engine.hpp"
#include "plugin/visualizer/viz-platform.hpp"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

using namespace pm::viz;
namespace hp = pm::viz::helper;

namespace {

HANDLE in = INVALID_HANDLE_VALUE;
HANDLE out = INVALID_HANDLE_VALUE;
std::mutex outMutex;

// The plugin is gone, or the stream is broken: nothing left to do.
[[noreturn]] void quit(UINT code)
{
	ExitProcess(code);
}

void send(const std::vector<uint8_t> &message)
{
	std::lock_guard lock(outMutex);
	size_t done = 0;
	while (done < message.size()) {
		DWORD wrote = 0;
		if (!WriteFile(out, message.data() + done, (DWORD)(message.size() - done), &wrote, nullptr)) {
			quit(0);
		}
		done += wrote;
	}
}

bool readExact(void *data, size_t size)
{
	auto *p = static_cast<uint8_t *>(data);
	while (size) {
		DWORD got = 0;
		if (!ReadFile(in, p, (DWORD)std::min<size_t>(size, 1u << 20), &got, nullptr) || got == 0) {
			return false;
		}
		p += got;
		size -= got;
	}
	return true;
}

bool readMessage(hp::Msg &type, std::vector<uint8_t> &payload)
{
	hp::Header header{};
	if (!readExact(&header, sizeof header) || header.size > hp::kMaxMessage) {
		return false;
	}
	payload.resize(header.size);
	type = (hp::Msg)header.type;
	return readExact(payload.data(), payload.size());
}

// After a crash it caught: say so (done by the caller), then make way for
// a fresh process.
void exitIfCrashed()
{
	if (crashWasCaught()) {
		std::lock_guard lock(outMutex);
		FlushFileBuffers(out);
		quit(hp::kExitAfterCrash);
	}
}

void sendEvent(hp::EventKind kind, const std::string &path, const std::string &text = {})
{
	send(hp::Writer(hp::Msg::Event).u8((uint8_t)kind).str(path).str(text).finish());
}

int runLive(const hp::Config &config)
{
	// Frames go out through shared memory the plugin made, its handle
	// duplicated into this process.
	const auto mapping = reinterpret_cast<HANDLE>((uintptr_t)config.frameMapping);
	auto *memory = mapping ? static_cast<uint8_t *>(MapViewOfFile(mapping, FILE_MAP_WRITE | FILE_MAP_READ, 0, 0,
								       hp::frameMemorySize(config.width, config.height)))
			       : nullptr;
	if (!memory) {
		blog(LOG_ERROR, "[obs-vj] milkdrop: the helper can't open the frame memory (error %lu)",
		     GetLastError());
		return 1;
	}
	auto *header = reinterpret_cast<hp::FrameHeader *>(memory);
	const size_t bytes = hp::frameBytes(config.width, config.height);
	long back = 0; // the slot this side owns (see helper-protocol.hpp)

	RendererConfig rc;
	rc.width = config.width;
	rc.height = config.height;
	rc.fps = config.fps;
	rc.meshWidth = config.meshWidth;
	rc.meshHeight = config.meshHeight;
	rc.softCutSeconds = config.softCutSeconds;
	rc.beatSensitivity = config.beatSensitivity;
	rc.texturePaths = config.texturePaths;

	std::atomic<ProjectMEngine *> engine{nullptr};
	RendererFrame frame;
	ProjectMEngine::Events events;
	events.presetLoading = [](const std::string &path) { sendEvent(hp::EventKind::Loading, path); };
	events.presetFailed = [](const std::string &path, const std::string &message) {
		sendEvent(hp::EventKind::Failed, path, message);
	};
	events.presetRefused = [](const std::string &path, const std::string &why) {
		sendEvent(hp::EventKind::Refused, path, why);
	};
	events.presetSettled = [](const std::string &path) { sendEvent(hp::EventKind::Settled, path); };
	events.presetCrashed = [](const std::string &path, const std::string &what) {
		sendEvent(hp::EventKind::Crashed, path, what);
		exitIfCrashed();
	};
	// On the render thread, right after the frame is out.
	events.frameReady = [&] {
		ProjectMEngine *e = engine.load();
		if (!e || !e->takeFrame(frame) || frame.pixels.size() != bytes) {
			return;
		}
		std::memcpy(memory + hp::kFrameHeaderSize + size_t(back) * bytes, frame.pixels.data(), bytes);
		header->serial[back] = frame.serial;
		back = InterlockedExchange(&header->latest, back | hp::kFresh) & 3;
	};

	auto audio = std::make_shared<AudioRing>(48000);
	auto e = std::make_unique<ProjectMEngine>(rc, std::move(events));
	e->setAudio(audio);
	engine = e.get();

	// The state, sent when it changes (the heartbeat: every frame).
	std::atomic<bool> stop{false};
	std::thread status([&] {
		hp::Status last;
		bool sent = false;
		while (!stop) {
			hp::Status now;
			now.startedNs = e->startedNs();
			now.loadingSinceNs = e->loadingSinceNs();
			now.heartbeatNs = e->heartbeatNs();
			now.current = e->currentPreset();
			now.active = e->activePreset();
			now.error = e->error();
			if (!sent || !(now == last)) {
				send(now.write());
				last = std::move(now);
				sent = true;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	});

	hp::Msg type;
	std::vector<uint8_t> payload;
	while (readMessage(type, payload)) {
		hp::Reader r(payload.data(), payload.size());
		if (type == hp::Msg::Quit) {
			break;
		} else if (type == hp::Msg::Frame) {
			e->requestFrame();
		} else if (type == hp::Msg::Audio) {
			audio->writeStereo(reinterpret_cast<const float *>(r.rest()), r.left() / (2 * sizeof(float)));
		} else if (type == hp::Msg::Load) {
			const bool smooth = r.u8() != 0;
			const std::string path = r.str();
			if (r.ok()) {
				e->loadPreset(path, smooth);
			}
		} else if (type == hp::Msg::Active) {
			e->setActive(r.u8() != 0);
		}
	}
	stop = true;
	status.join();
	engine = nullptr;
	e.reset(); // a clean stop (waits up to 3 s for the render thread)
	return 0;
}

int runPreviews(const hp::Config &config)
{
	auto job = [](hp::Writer w, const PreviewEngine::Job &j) {
		return std::move(w.str(j.presetPath).str(j.thumbPath).str(j.stripPath));
	};
	PreviewEngine::Events events;
	events.started = [&](const PreviewEngine::Job &j) { send(job(hp::Writer(hp::Msg::Started), j).finish()); };
	events.finished = [&](const PreviewEngine::Job &j, bool ok, bool atFault, const std::string &why) {
		send(job(hp::Writer(hp::Msg::Finished), j).u8(ok).u8(atFault).str(why).finish());
		exitIfCrashed();
	};
	events.idle = [] { send(hp::Writer(hp::Msg::Idle).finish()); };
	PreviewEngine previews(config.texturePaths, std::move(events));

	hp::Msg type;
	std::vector<uint8_t> payload;
	while (readMessage(type, payload)) {
		hp::Reader r(payload.data(), payload.size());
		if (type == hp::Msg::Quit) {
			break;
		} else if (type == hp::Msg::Job) {
			PreviewEngine::Job j;
			j.presetPath = r.str();
			j.thumbPath = r.str();
			j.stripPath = r.str();
			if (r.ok()) {
				previews.enqueue({std::move(j)});
			}
		} else if (type == hp::Msg::Cancel) {
			previews.cancel();
		}
	}
	return 0;
}

} // namespace

// --- What the engine needs from libobs (viz-platform.hpp) -------------------

void blog(int level, const char *format, ...)
{
	char text[4096];
	va_list args;
	va_start(args, format);
	std::vsnprintf(text, sizeof text, format, args);
	va_end(args);
	send(hp::Writer(hp::Msg::Log).u32((uint32_t)level).str(text).finish());
}

uint64_t os_gettime_ns()
{
	// As libobs computes it, from the same counter: times compare across
	// the processes.
	static const uint64_t frequency = [] {
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		return (uint64_t)f.QuadPart;
	}();
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	const uint64_t count = (uint64_t)now.QuadPart;
	return count / frequency * 1000000000ull + count % frequency * 1000000000ull / frequency;
}

void os_set_thread_name(const char *name)
{
	wchar_t wide[64];
	MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, 64);
	SetThreadDescription(GetCurrentThread(), wide);
}

int main(int argc, char **argv)
{
	for (int i = 1; i + 1 < argc; i += 2) {
		if (std::strcmp(argv[i], "--in") == 0) {
			in = CreateFileA(argv[i + 1], GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
		} else if (std::strcmp(argv[i], "--out") == 0) {
			out = CreateFileA(argv[i + 1], GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
		}
	}
	if (in == INVALID_HANDLE_VALUE || out == INVALID_HANDLE_VALUE) {
		std::fprintf(stderr, "%s is started by the obs-vj plugin\n", hp::kExeName);
		return 2;
	}
	// No error dialogs: a crash the guard misses just ends the process,
	// and the plugin starts another.
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

	hp::Msg type;
	std::vector<uint8_t> payload;
	hp::Config config;
	if (!readMessage(type, payload) || type != hp::Msg::Config) {
		return 2;
	}
	hp::Reader r(payload.data(), payload.size());
	if (!config.read(r)) {
		return 2;
	}
	setCrashDumpFolder(config.dumpFolder);
	// Skip static destructors: an engine thread left behind may still run.
	quit((UINT)(config.width ? runLive(config) : runPreviews(config)));
}
