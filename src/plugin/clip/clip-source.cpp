#include "plugin/clip/clip-source.hpp"

#include "core/clip.hpp"
#include "plugin/clip/clip-analyzer.hpp"
#include "plugin/clip/clip-cache.hpp"
#include "plugin/clip/clip-convert.hpp"

#include <filesystem>
#include "plugin/clip/clip-sidecar.hpp"
#include "plugin/tempo/tempo-service.hpp"

#include <obs-module.h>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace pm::clip {

namespace {

constexpr const char *kId = "pm_clip_source";
// A private source inside each Clip that shows decoded pictures (frames
// handed to obs_source_output_video); HAP textures are drawn by the Clip.
constexpr const char *kPicturesId = "pm_clip_pictures";

// Settings keys. The tempo and loop ones match the sidecar (and the
// prototype's video_mapping.json).
constexpr const char *kFile = "file";
constexpr const char *kMode = "mode";
constexpr const char *kBpm = "bpm";
constexpr const char *kMultiplier = "bpm_multiplier";
constexpr const char *kLoopStart = "loop_start";
constexpr const char *kLoopEnd = "loop_end";
constexpr const char *kDownbeat = "downbeat_start";
constexpr const char *kLoopBeats = "loop_beats";
constexpr const char *kQuantize = "quantize";
constexpr const char *kQuantizeBeats = "quantize_beats";
constexpr const char *kLoop = "loop";
constexpr const char *kCacheMb = "cache_mb";
constexpr const char *kStatus = "clip_status";
constexpr const char *kAnalyze = "analyze";
constexpr const char *kAnalysisStatus = "analysis_status";
constexpr const char *kSaveSidecar = "save_sidecar";
constexpr const char *kConvertKind = "convert_kind";
constexpr const char *kConvertClip = "convert_clip";
constexpr const char *kConvertFolder = "convert_folder";
constexpr const char *kConvertSubfolders = "convert_subfolders";
constexpr const char *kConvertFolderRun = "convert_folder_run";
constexpr const char *kConvertCancel = "convert_cancel";
constexpr const char *kConvertStatus = "convert_status";

constexpr int kDefaultCacheMb = 1024;
constexpr int kDefaultQuantizeBeats = 8;

constexpr const char *kFileFilter = "Video files (*.mov *.mp4 *.m4v *.mkv *.webm *.avi *.mxf *.mpg *.ts);;"
				    "All files (*.*)";

struct Clip {
	obs_source_t *source = nullptr;
	obs_weak_source_t *weak = nullptr;
	FrameCache cache;
	// Shows decoded pictures (see kPicturesId).
	obs_source_t *pictures = nullptr;

	// Written by update (UI thread), applied by the next tick.
	std::mutex mutex;
	Settings settings;
	Quantize quantize = Quantize::Bar;
	int quantizeBeats = kDefaultQuantizeBeats;
	FrameCache::Config cacheConfig;
	bool changed = true;
	bool allowCompressed = true; // false once the GPU path failed here (for this file)
	bool cpuForced = false;      // PM_CLIP_CPU

	// Graphics thread only: tick, activate and the media actions run
	// there.
	Playhead playhead;
	double duration = 0.0;
	// Atomic: show/hide run on whichever thread changes the showing count
	// (the UI thread for previews and pre-roll), and the media actions on
	// theirs.
	std::atomic<bool> launchPending{true};
	std::atomic<bool> showing{false};
	FramePtr shown;
	double lastBeat = 0.0;
	// A HAP frame being shown, drawn from `texture`; graphics thread.
	FramePtr hapFrame;
	gs_texture_t *texture = nullptr;
	gs_color_format textureFormat = GS_UNKNOWN;
	uint32_t textureWidth = 0, textureHeight = 0;
	FramePtr uploaded; // the frame whose blocks are in `texture` (held, so its address cannot be reused)
	std::atomic<bool> gpuFailed{false};
	std::atomic<uint32_t> width{0}, height{0};

	// Read by the media control getters from any thread.
	std::atomic<int64_t> timeMs{0};
	std::atomic<int64_t> durationMs{0};
	std::atomic<int> mediaState{OBS_MEDIA_STATE_NONE};

	// An explicit launch (the clip browser's "launch_at" proc): the beat
	// the downbeat lands on, applied once frames are coming. Going on air
	// before `explicitUntil` does not relaunch.
	std::atomic<bool> launchRequested{false};
	std::atomic<double> launchAt{0.0};
	std::atomic<uint64_t> explicitUntil{0};
	// A frame of the current file has been output since it was opened.
	std::atomic<bool> hasFrame{false};

	std::thread analysis;
	std::atomic<bool> analyzing{false};
	std::atomic<bool> cancelAnalysis{false};

	std::thread conversion;
	std::atomic<bool> converting{false};
	std::atomic<bool> cancelConversion{false};
};

std::string name(const Clip *clip)
{
	const char *n = obs_source_get_name(clip->source);
	return n ? n : "";
}

// --- Sidecar -------------------------------------------------------------------

// The sidecar's values become this source's defaults, so a value set in
// the properties still wins, and clearing it falls back to the sidecar.
void applySidecarDefaults(obs_data_t *settings, const std::string &path)
{
	const std::string sidecar = sidecarFor(path);
	obs_data_t *data = sidecar.empty() ? nullptr : obs_data_create_from_json_file(sidecar.c_str());
	if (!sidecar.empty() && !data) {
		blog(LOG_WARNING, "[projection-mapping] clip: could not read %s", sidecar.c_str());
	}
	auto value = [data](const char *key, double fallback) {
		if (!data) {
			return fallback;
		}
		obs_data_item_t *item = obs_data_item_byname(data, key);
		if (!item) {
			return fallback;
		}
		const double v = obs_data_item_get_double(item);
		obs_data_item_release(&item);
		return std::isfinite(v) ? v : fallback;
	};
	obs_data_set_default_double(settings, kBpm, value(kBpm, 0.0));
	obs_data_set_default_double(settings, kMultiplier, value(kMultiplier, 1.0));
	obs_data_set_default_double(settings, kLoopStart, value(kLoopStart, 0.0));
	obs_data_set_default_double(settings, kLoopEnd, value(kLoopEnd, 0.0));
	obs_data_set_default_double(settings, kDownbeat, value(kDownbeat, 0.0));
	obs_data_set_default_int(settings, kLoopBeats, (long long)std::lround(value(kLoopBeats, 0.0)));
	obs_data_release(data);
}

// Writes the settings' tempo and loop as the sidecar of `path`.
bool saveSidecar(obs_data_t *settings, const std::string &path, std::string &written)
{
	if (path.empty()) {
		return false;
	}
	written = sidecarForWriting(path);
	obs_data_t *data = obs_data_create();
	for (const char *key : {kBpm, kMultiplier, kLoopStart, kLoopEnd, kDownbeat}) {
		obs_data_set_double(data, key, obs_data_get_double(settings, key));
	}
	if (obs_data_get_int(settings, kLoopBeats) > 0) {
		obs_data_set_int(data, kLoopBeats, obs_data_get_int(settings, kLoopBeats));
	}
	// An explicit save replaces the whole file: keep the old one as .bak.
	const bool ok = obs_data_save_json_pretty_safe(data, written.c_str(), "tmp", "bak");
	obs_data_release(data);
	return ok;
}

// --- Status ------------------------------------------------------------------

std::string megabytes(size_t bytes)
{
	char text[32];
	std::snprintf(text, sizeof(text), "%.0f MB", (double)bytes / (1024.0 * 1024.0));
	return text;
}

std::string statusText(const FrameCache &cache, const Settings &settings)
{
	const FrameCache::Status s = cache.status();
	switch (s.phase) {
	case FrameCache::Phase::Closed:
		return cache.isOpen() ? "Opening..." : "No file (or not showing)";
	case FrameCache::Phase::Opening:
		return "Opening...";
	case FrameCache::Phase::Failed:
		return "Error: " + s.error;
	case FrameCache::Phase::Ready:
		break;
	}
	char text[512];
	std::string codec = s.info.codec;
	if (s.info.compressed) {
		codec = std::string(pm::hap::formatLabel(s.info.hapFormat)) + " (" + pm::hap::formatName(s.info.hapFormat) +
			", GPU)";
	}
	std::snprintf(text, sizeof(text), "%s %dx%d, %.2f fps, %.2f s%s. ", codec.c_str(), s.info.width, s.info.height,
		      s.info.frameRate, s.info.duration, s.info.intraOnly ? " (intra-only)" : "");
	std::string out = text;
	if (s.whole) {
		std::snprintf(text, sizeof(text), "Whole loop cached: %zu of %zu frames, %s%s.", s.frames, s.loopFrames,
			      megabytes(s.bytes).c_str(), s.info.compressed ? " of compressed textures" : "");
	} else {
		std::snprintf(text, sizeof(text), "Streaming: the loop needs %s, over the limit or the %s shared by all clips.",
			      megabytes(s.neededBytes).c_str(), megabytes(FrameCache::kGlobalBudget).c_str());
	}
	out += text;
	Playhead playhead;
	playhead.configure(settings, s.info.duration);
	if (settings.mode != Mode::Free && playhead.mode() == Mode::Free) {
		out += " No clip BPM: playing free.";
	}
	return out;
}

obs_media_state mediaState(const Clip *clip, bool hasFile, FrameCache::Phase phase)
{
	if (!hasFile) {
		return OBS_MEDIA_STATE_NONE;
	}
	if (phase == FrameCache::Phase::Failed) {
		return OBS_MEDIA_STATE_ERROR;
	}
	switch (clip->playhead.state()) {
	case State::Stopped:
		return OBS_MEDIA_STATE_STOPPED;
	case State::Waiting:
	case State::Playing:
		return OBS_MEDIA_STATE_PLAYING;
	case State::Paused:
		return OBS_MEDIA_STATE_PAUSED;
	case State::Ended:
		return OBS_MEDIA_STATE_ENDED;
	}
	return OBS_MEDIA_STATE_NONE;
}

// --- Tempo ---------------------------------------------------------------------

// The clock at `ns`; a fixed 120 BPM if the tempo service is gone.
tempo::Snapshot clockAt(uint64_t ns)
{
	if (tempo::Service *service = tempo::Service::instance()) {
		return service->snapshot(ns);
	}
	tempo::Snapshot s;
	s.beat = (double)ns * 1e-9 * s.bpm / 60.0;
	return s;
}

uint64_t frameIntervalNs()
{
	obs_video_info ovi = {};
	if (!obs_get_video_info(&ovi) || ovi.fps_num == 0) {
		return 16'666'667;
	}
	return (uint64_t)ovi.fps_den * 1'000'000'000ull / ovi.fps_num;
}

// --- HAP on the GPU --------------------------------------------------------------

// HAP frames are DXT textures uploaded as they are. Hap and Hap Alpha show
// as they sample; Hap Q is scaled YCoCg in DXT5 and converts to RGB here.
// The vertex shader scales the texture coordinates to the picture inside the
// texture's padding to a multiple of 4.
const char *kHapEffect = R"(
uniform float4x4 ViewProj;
uniform texture2d image;
uniform float2 uv_scale;
uniform float2 uv_max;

sampler_state def_sampler {
	Filter   = Linear;
	AddressU = Clamp;
	AddressV = Clamp;
};

struct VertInOut {
	float4 pos : POSITION;
	float2 uv  : TEXCOORD0;
};

VertInOut VSDefault(VertInOut vert_in)
{
	VertInOut vert_out;
	vert_out.pos = mul(float4(vert_in.pos.xyz, 1.0), ViewProj);
	vert_out.uv  = vert_in.uv * uv_scale;
	return vert_out;
}

float4 PSRgb(VertInOut vert_in) : TARGET
{
	return float4(image.Sample(def_sampler, min(vert_in.uv, uv_max)).rgb, 1.0);
}

float4 PSRgba(VertInOut vert_in) : TARGET
{
	return image.Sample(def_sampler, min(vert_in.uv, uv_max));
}

float4 PSYCoCg(VertInOut vert_in) : TARGET
{
	float4 c = image.Sample(def_sampler, min(vert_in.uv, uv_max));
	float scale = 1.0 / ((255.0 / 8.0) * c.z + 1.0);
	float co = (c.x - 0.5019608) * scale;
	float cg = (c.y - 0.5019608) * scale;
	float y = c.w;
	return float4(y + co - cg, y + cg, y - co - cg, 1.0);
}

technique Rgb
{
	pass
	{
		vertex_shader = VSDefault(vert_in);
		pixel_shader  = PSRgb(vert_in);
	}
}

technique Rgba
{
	pass
	{
		vertex_shader = VSDefault(vert_in);
		pixel_shader  = PSRgba(vert_in);
	}
}

technique YCoCg
{
	pass
	{
		vertex_shader = VSDefault(vert_in);
		pixel_shader  = PSYCoCg(vert_in);
	}
}
)";

gs_effect_t *gHapEffect = nullptr; // graphics thread

gs_effect_t *hapEffect()
{
	if (!gHapEffect) {
		char *error = nullptr;
		gHapEffect = gs_effect_create(kHapEffect, "pm-clip-hap.effect", &error);
		if (!gHapEffect) {
			blog(LOG_ERROR, "[projection-mapping] clip: HAP shader failed: %s", error ? error : "?");
		}
		bfree(error);
	}
	return gHapEffect;
}

void freeTexture(Clip *clip)
{
	if (clip->texture) {
		gs_texture_destroy(clip->texture);
		clip->texture = nullptr;
	}
	clip->uploaded = nullptr;
	clip->textureFormat = GS_UNKNOWN;
}

// Uploads the frame's blocks (if they are not up yet) and draws them.
bool drawTexture(Clip *clip)
{
	const DecodedFrame &f = *clip->hapFrame;
	const gs_color_format format = f.hapFormat == pm::hap::Format::Dxt1 ? GS_DXT1 : GS_DXT5;
	const uint32_t tw = pm::hap::alignTo4(f.width), th = pm::hap::alignTo4(f.height);
	// OBS's OpenGL backend (macOS) cannot update a compressed texture through
	// map/unmap (it reports a pixel-row pitch and then fails the upload), and
	// its Metal backend cannot hold one at all. OpenGL does take the blocks
	// when the texture is created, so a new frame there is a new texture;
	// Direct3D maps and fills one texture in place.
	const bool recreate = gs_get_device_type() == GS_DEVICE_OPENGL;
	if (recreate) {
		if (clip->uploaded != clip->hapFrame || !clip->texture) {
			const size_t row = pm::hap::rowBytes(f.hapFormat, f.width);
			if (row * (th / 4) > f.blocks.size()) {
				return false;
			}
			freeTexture(clip);
			const uint8_t *data = f.blocks.data();
			clip->texture = gs_texture_create(tw, th, format, 1, &data, 0);
			if (!clip->texture) {
				return false;
			}
			clip->textureFormat = format;
			clip->textureWidth = tw;
			clip->textureHeight = th;
			clip->uploaded = clip->hapFrame;
		}
	} else {
		if (!clip->texture || clip->textureFormat != format || clip->textureWidth != tw || clip->textureHeight != th) {
			freeTexture(clip);
			clip->texture = gs_texture_create(tw, th, format, 1, nullptr, GS_DYNAMIC);
			clip->textureFormat = format;
			clip->textureWidth = tw;
			clip->textureHeight = th;
			if (!clip->texture) {
				return false;
			}
		}
		if (clip->uploaded != clip->hapFrame) {
			uint8_t *dst = nullptr;
			uint32_t pitch = 0;
			if (!gs_texture_map(clip->texture, &dst, &pitch)) {
				return false;
			}
			// Rows of 4x4 blocks: the driver's pitch may be wider than ours, but
			// not narrower (a backend that counts pitch in pixels would skew it).
			const size_t row = pm::hap::rowBytes(f.hapFormat, f.width);
			if (pitch < row) {
				gs_texture_unmap(clip->texture);
				return false;
			}
			const size_t copy = row;
			for (uint32_t r = 0; r < th / 4; ++r) {
				std::memcpy(dst + (size_t)r * pitch, f.blocks.data() + r * row, copy);
			}
			gs_texture_unmap(clip->texture);
			clip->uploaded = clip->hapFrame;
		}
	}
	gs_effect_t *effect = hapEffect();
	if (!effect) {
		return false;
	}
	const char *technique = f.hapFormat == pm::hap::Format::Dxt1     ? "Rgb"
				: f.hapFormat == pm::hap::Format::YCoCg5 ? "YCoCg"
									 : "Rgba";
	vec2 scale, limit;
	vec2_set(&scale, (float)f.width / (float)tw, (float)f.height / (float)th);
	// Never sample past the middle of the last picture texel, so the padding
	// does not bleed in through filtering.
	vec2_set(&limit, ((float)f.width - 0.5f) / (float)tw, ((float)f.height - 0.5f) / (float)th);
	gs_effect_set_vec2(gs_effect_get_param_by_name(effect, "uv_max"), &limit);
	gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), clip->texture);
	gs_effect_set_vec2(gs_effect_get_param_by_name(effect, "uv_scale"), &scale);
	while (gs_effect_loop(effect, technique)) {
		gs_draw_sprite(clip->texture, 0, f.width, f.height);
	}
	return true;
}

// --- Callbacks -----------------------------------------------------------------

const char *getName(void *)
{
	return "Clip";
}

const char *getPicturesName(void *)
{
	return "Clip pictures";
}

void *createPictures(obs_data_t *, obs_source_t *)
{
	return new int(0);
}

void destroyPictures(void *data)
{
	delete static_cast<int *>(data);
}

uint32_t getWidth(void *data)
{
	return static_cast<Clip *>(data)->width;
}

uint32_t getHeight(void *data)
{
	return static_cast<Clip *>(data)->height;
}

void videoRender(void *data, gs_effect_t *)
{
	auto *clip = static_cast<Clip *>(data);
	if (clip->hapFrame) {
		if (!drawTexture(clip) && !clip->gpuFailed.exchange(true)) {
			blog(LOG_WARNING,
			     "[projection-mapping] clip '%s': could not show HAP on the GPU; decoding it on the CPU instead",
			     name(clip).c_str());
		}
	} else if (clip->pictures) {
		obs_source_video_render(clip->pictures);
	}
}

void getDefaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, kMode, modeKey(Mode::BeatLock));
	obs_data_set_default_double(settings, kBpm, 0.0);
	obs_data_set_default_double(settings, kMultiplier, 1.0);
	obs_data_set_default_double(settings, kLoopStart, 0.0);
	obs_data_set_default_double(settings, kLoopEnd, 0.0);
	obs_data_set_default_double(settings, kDownbeat, 0.0);
	obs_data_set_default_int(settings, kLoopBeats, 0);
	obs_data_set_default_string(settings, kQuantize, quantizeKey(Quantize::Bar));
	obs_data_set_default_int(settings, kQuantizeBeats, kDefaultQuantizeBeats);
	obs_data_set_default_bool(settings, kLoop, true);
	obs_data_set_default_int(settings, kCacheMb, kDefaultCacheMb);
	obs_data_set_default_string(settings, kConvertKind, hapKindKey(HapKind::Hap));
	obs_data_set_default_bool(settings, kConvertSubfolders, false);
}

// The file to decode for `path`: its converted HAP sibling (name.hap.mov,
// .hapa.mov, .hapq.mov) when one exists, else `path`. The setting keeps the
// original path, so labels, MIDI bindings and sidecars stay attached to it.
std::string preferHap(const std::string &path)
{
	if (path.empty()) {
		return path;
	}
	for (int k = 0; k < kHapKindCount; ++k) {
		const std::string converted = convertedPath(path, (HapKind)k);
		std::error_code ec;
		if (converted != path && std::filesystem::exists(
			    std::filesystem::path(std::u8string(converted.begin(), converted.end())), ec)) {
			return converted;
		}
	}
	return path;
}

void update(void *data, obs_data_t *settings)
{
	auto *clip = static_cast<Clip *>(data);
	const std::string path = obs_data_get_string(settings, kFile);
	applySidecarDefaults(settings, path);
	const std::string playPath = preferHap(path);

	Settings s;
	s.mode = modeFromKey(obs_data_get_string(settings, kMode)).value_or(Mode::BeatLock);
	s.bpm = std::max(0.0, obs_data_get_double(settings, kBpm));
	s.multiplier = obs_data_get_double(settings, kMultiplier);
	s.loopStart = std::max(0.0, obs_data_get_double(settings, kLoopStart));
	s.loopEnd = std::max(0.0, obs_data_get_double(settings, kLoopEnd));
	s.downbeat = std::max(0.0, obs_data_get_double(settings, kDownbeat));
	s.loopBeats = (double)std::max(0LL, obs_data_get_int(settings, kLoopBeats));
	s.loop = obs_data_get_bool(settings, kLoop);

	FrameCache::Config config;
	config.path = playPath;
	config.loopStart = s.loopStart;
	config.loopEnd = s.loopEnd;
	config.downbeat = s.downbeat;
	config.limitBytes = (size_t)std::max(0LL, obs_data_get_int(settings, kCacheMb)) << 20;

	std::lock_guard lock(clip->mutex);
	if (playPath != clip->cacheConfig.path && !clip->cpuForced) {
		// A new file gets the GPU path again.
		clip->allowCompressed = true;
		clip->gpuFailed = false;
	}
	config.compressed = clip->allowCompressed;
	clip->settings = s;
	clip->quantize = quantizeFromKey(obs_data_get_string(settings, kQuantize)).value_or(Quantize::Bar);
	clip->quantizeBeats = (int)obs_data_get_int(settings, kQuantizeBeats);
	clip->cacheConfig = config;
	clip->changed = true;
}

// proc void launch_at(in float beat): starts the clip with its downbeat on
// `beat` of the tempo clock (now or later), as soon as its frames are
// ready. Going on air within a few seconds of that beat does not relaunch.
void procLaunchAt(void *data, calldata_t *params)
{
	auto *clip = static_cast<Clip *>(data);
	const double beat = calldata_float(params, "beat");
	const uint64_t now = os_gettime_ns();
	const tempo::Snapshot snap = clockAt(now);
	const double wait = snap.bpm > 0.0 ? std::max(0.0, beat - snap.beat) * 60.0 / snap.bpm : 0.0;
	clip->launchAt = beat;
	clip->explicitUntil = now + (uint64_t)((wait + 5.0) * 1e9);
	clip->launchRequested = true;
}

// proc void is_ready(out bool ready): the requested launch is applied and
// a frame is showing, or the file failed to open (nothing to wait for).
void procIsReady(void *data, calldata_t *params)
{
	auto *clip = static_cast<Clip *>(data);
	const bool failed = clip->cache.status().phase == FrameCache::Phase::Failed;
	calldata_set_bool(params, "ready", failed || (!clip->launchRequested && clip->hasFrame));
}

void *create(obs_data_t *settings, obs_source_t *source)
{
	auto *clip = new Clip();
	clip->source = source;
	clip->weak = obs_source_get_weak_source(source);
	// Pictures are made for the moment they show: no buffering.
	// PM_CLIP_CPU=1 decodes HAP on the CPU (to compare it with the GPU path).
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
	const char *cpuOnly = std::getenv("PM_CLIP_CPU");
#ifdef _MSC_VER
#pragma warning(pop)
#endif
	clip->cpuForced = cpuOnly && *cpuOnly && *cpuOnly != '0';
	clip->allowCompressed = !clip->cpuForced;
	clip->pictures = obs_source_create_private(kPicturesId, "clip pictures", nullptr);
	obs_source_set_async_unbuffered(clip->pictures, true);
	proc_handler_t *procs = obs_source_get_proc_handler(source);
	proc_handler_add(procs, "void launch_at(in float beat)", procLaunchAt, clip);
	proc_handler_add(procs, "void is_ready(out bool ready)", procIsReady, clip);
	update(clip, settings);
	return clip;
}

void destroy(void *data)
{
	auto *clip = static_cast<Clip *>(data);
	clip->cancelAnalysis = true;
	if (clip->analysis.joinable()) {
		clip->analysis.join();
	}
	clip->cancelConversion = true;
	if (clip->conversion.joinable()) {
		clip->conversion.join();
	}
	clip->cache.close();
	obs_source_release(clip->pictures);
	if (clip->texture) {
		obs_enter_graphics();
		freeTexture(clip);
		obs_leave_graphics();
	}
	obs_weak_source_release(clip->weak);
	delete clip;
}

void show(void *data)
{
	static_cast<Clip *>(data)->showing = true;
}

void hide(void *data)
{
	// Frees the decoded frames; showing again decodes them again.
	auto *clip = static_cast<Clip *>(data);
	clip->showing = false;
	// Shown again, it is ready only once the reopened cache has a frame out.
	clip->hasFrame = false;
	clip->cache.close();
}

void activate(void *data)
{
	// Going on air (re)launches on the next quantize boundary, unless it
	// was just launched for this.
	auto *clip = static_cast<Clip *>(data);
	if (os_gettime_ns() > clip->explicitUntil) {
		clip->launchPending = true;
	}
}

void launch(Clip *clip, const tempo::Snapshot &now, Quantize quantize, int beats)
{
	const double interval = quantizeBeats(quantize, beats, now.quantum);
	const double at = interval > 0.0 ? tempo::nextBoundary(now.beat, interval) : now.beat;
	clip->playhead.launch(now.beat, at);
	blog(LOG_DEBUG, "[projection-mapping] clip '%s': launch at beat %.3f (now %.3f, %s)", name(clip).c_str(), at,
	     now.beat, quantizeLabel(quantize));
	obs_source_media_started(clip->source);
}

void videoTick(void *data, float seconds)
{
	auto *clip = static_cast<Clip *>(data);
	// The frame chosen now shows on the next render: aim for then.
	const uint64_t now = os_gettime_ns();
	const tempo::Snapshot snap = clockAt(now + frameIntervalNs());

	Quantize quantize;
	int quantizeBeats;
	bool hasFile;
	{
		std::lock_guard lock(clip->mutex);
		if (clip->gpuFailed && clip->allowCompressed) {
			// Fall back to decoding HAP like any other codec.
			clip->allowCompressed = false;
			clip->cacheConfig.compressed = false;
			clip->changed = true;
			clip->hapFrame = nullptr;
			clip->shown = nullptr;
		}
		hasFile = !clip->cacheConfig.path.empty();
		quantize = clip->quantize;
		quantizeBeats = clip->quantizeBeats;
		if (clip->changed) {
			clip->changed = false;
			if (clip->cacheConfig.path != clip->cache.config().path) {
				clip->duration = 0.0;
				clip->launchPending = true;
				clip->shown = nullptr;
				clip->hapFrame = nullptr;
				clip->width = clip->height = 0;
				obs_source_output_video(clip->pictures, nullptr);
				clip->hasFrame = false;
			}
			if (clip->showing && !(clip->cacheConfig == clip->cache.config())) {
				clip->cache.open(clip->cacheConfig);
			}
			clip->playhead.configure(clip->settings, clip->duration);
		}
		if (clip->showing && !clip->cache.isOpen() && hasFile) {
			clip->cache.open(clip->cacheConfig);
		}
	}

	const FrameCache::Status status = clip->cache.status();
	if (status.phase == FrameCache::Phase::Ready && status.info.duration != clip->duration) {
		clip->duration = status.info.duration;
		clip->playhead.configure(clip->playhead.settings(), clip->duration);
		clip->durationMs = (int64_t)std::llround(clip->duration * 1000.0);
	}

	if (clip->launchRequested && status.phase == FrameCache::Phase::Ready) {
		clip->launchRequested = false;
		clip->launchPending = false;
		clip->playhead.launch(snap.beat, clip->launchAt);
		obs_source_media_started(clip->source);
	}
	if (clip->launchPending && status.phase == FrameCache::Phase::Ready) {
		clip->launchPending = false;
		launch(clip, snap, quantize, quantizeBeats);
	}

	const State before = clip->playhead.state();
	const double time = clip->playhead.update(snap, seconds);
	if (before != State::Ended && clip->playhead.state() == State::Ended) {
		obs_source_media_ended(clip->source);
	}
	clip->cache.setPlayhead(time, clip->playhead.speed());

	FramePtr frame = clip->cache.frameAt(time);
	if (frame && frame != clip->shown) {
		if (frame->isTexture()) {
			if (!clip->hapFrame) {
				obs_source_output_video(clip->pictures, nullptr);
			}
			clip->hapFrame = frame;
			clip->width = frame->width;
			clip->height = frame->height;
		} else {
			clip->hapFrame = nullptr;
			obs_source_frame out = frame->toObs();
			out.timestamp = now;
			obs_source_output_video(clip->pictures, &out);
			clip->width = out.width;
			clip->height = out.height;
		}
		clip->shown = frame;
		clip->hasFrame = true;
	}

	if (std::floor(snap.beat) != std::floor(clip->lastBeat)) {
		// With obs64 --verbose: which frame each beat shows.
		const double fps = status.info.frameRate;
		blog(LOG_DEBUG,
		     "[projection-mapping] clip '%s': beat %.3f (%.1f BPM, launch %.3f) -> %s %.4f s, frame %lld; "
		     "showing %.4f s (%ux%u)",
		     name(clip).c_str(), snap.beat, snap.bpm, clip->playhead.launchBeat(),
		     modeKey(clip->playhead.mode()), time, (long long)frameAt(time, fps),
		     clip->shown ? clip->shown->time : -1.0, obs_source_get_width(clip->source),
		     obs_source_get_height(clip->source));
	}
	clip->lastBeat = snap.beat;

	clip->timeMs = (int64_t)std::llround(time * 1000.0);
	clip->mediaState = mediaState(clip, hasFile, status.phase);
}

// --- Media controls --------------------------------------------------------------

void mediaPlayPause(void *data, bool pause)
{
	auto *clip = static_cast<Clip *>(data);
	const State state = clip->playhead.state();
	if (!pause && (state == State::Stopped || state == State::Ended)) {
		clip->launchPending = true;
	} else {
		clip->playhead.setPaused(pause);
	}
}

void mediaRestart(void *data)
{
	static_cast<Clip *>(data)->launchPending = true;
}

void mediaStop(void *data)
{
	auto *clip = static_cast<Clip *>(data);
	clip->launchPending = false;
	clip->playhead.stop();
}

// Next and previous move by a bar.
void mediaJump(Clip *clip, double bars)
{
	const tempo::Snapshot now = clockAt(os_gettime_ns());
	clip->playhead.jump(bars * now.quantum, now.beat);
}

void mediaNext(void *data)
{
	mediaJump(static_cast<Clip *>(data), 1.0);
}

void mediaPrevious(void *data)
{
	mediaJump(static_cast<Clip *>(data), -1.0);
}

int64_t mediaGetDuration(void *data)
{
	return static_cast<Clip *>(data)->durationMs;
}

int64_t mediaGetTime(void *data)
{
	return static_cast<Clip *>(data)->timeMs;
}

void mediaSetTime(void *data, int64_t ms)
{
	auto *clip = static_cast<Clip *>(data);
	clip->launchPending = false;
	clip->playhead.seek((double)ms / 1000.0, clockAt(os_gettime_ns()).beat);
}

obs_media_state mediaGetState(void *data)
{
	return (obs_media_state) static_cast<Clip *>(data)->mediaState.load();
}

// --- Analysis ------------------------------------------------------------------

struct AnalysisDone {
	obs_weak_source_t *weak;
	bool ok;
	FileAnalysis analysis;
	std::string error;
	std::string newFile;       // the HAP clip converted from the analysed one, to switch to
	std::string convertError;  // the conversion failed (the analysis still stands)
};

std::string analysisText(const FileAnalysis &a)
{
	const Analysis &r = a.result;
	char text[256];
	if (r.bpm <= 0.0) {
		std::snprintf(text, sizeof(text), "No tempo found; loop %.3f-%.3f s.", r.loopStart, r.loopEnd);
	} else {
		std::snprintf(text, sizeof(text),
			      "%.2f BPM x %g (confidence %.0f%%), loop %.3f-%.3f s, downbeat %.3f s.", r.bpm,
			      r.multiplier, r.confidence * 100.0, r.loopStart, r.loopEnd, r.downbeat);
	}
	return text;
}

std::string baseName(const std::string &path);

// UI thread: writes the results into the source's settings.
void applyAnalysis(void *param)
{
	auto *done = static_cast<AnalysisDone *>(param);
	obs_source_t *source = obs_weak_source_get_source(done->weak);
	if (source) {
		obs_data_t *settings = obs_source_get_settings(source);
		if (done->ok) {
			const AnalysisSettings r = analysisSettings(done->analysis);
			obs_data_t *changes = obs_data_create();
			if (r.hasTempo) {
				obs_data_set_double(changes, kBpm, r.bpm);
				obs_data_set_double(changes, kMultiplier, r.multiplier);
				obs_data_set_double(changes, kDownbeat, r.downbeat);
			}
			obs_data_set_double(changes, kLoopStart, r.loopStart);
			obs_data_set_double(changes, kLoopEnd, r.loopEnd);
			std::string status = analysisText(done->analysis);
			if (!done->newFile.empty()) {
				obs_data_set_string(changes, kFile, done->newFile.c_str());
				status += " Converted to " + baseName(done->newFile) + ".";
			} else if (!done->convertError.empty()) {
				status += " HAP conversion failed: " + done->convertError;
			}
			obs_data_set_default_string(settings, kAnalysisStatus, status.c_str());
			obs_source_update(source, changes);
			obs_data_release(changes);
			blog(LOG_INFO, "[projection-mapping] clip '%s': analysed %zu frames at %.2f/s: %s",
			     obs_source_get_name(source), done->analysis.frames, done->analysis.sampleRate,
			     analysisText(done->analysis).c_str());
		} else {
			obs_data_set_default_string(settings, kAnalysisStatus, ("Failed: " + done->error).c_str());
		}
		obs_data_release(settings);
		obs_source_update_properties(source);
		obs_source_release(source);
	}
	obs_weak_source_release(done->weak);
	delete done;
}

bool onAnalyze(obs_properties_t *, obs_property_t *, void *data)
{
	auto *clip = static_cast<Clip *>(data);
	if (clip->analyzing) {
		return false;
	}
	obs_data_t *settings = obs_source_get_settings(clip->source);
	const std::string path = obs_data_get_string(settings, kFile);
	obs_data_set_default_string(settings, kAnalysisStatus, path.empty() ? "Choose a file first." : "Analysing...");
	obs_data_release(settings);
	if (path.empty()) {
		return true;
	}
	if (clip->analysis.joinable()) {
		clip->analysis.join(); // finished: `analyzing` is false
	}
	clip->analyzing = true;
	clip->cancelAnalysis = false;
	obs_weak_source_addref(clip->weak);
	clip->analysis = std::thread([clip, path] {
		auto *done = new AnalysisDone{clip->weak, false, {}, {}};
		done->ok = analyzeFile(path, clip->cancelAnalysis, done->analysis, done->error);
		if (done->ok) {
			// Also convert to HAP. The sidecar goes first: the conversion copies it
			// beside the new clip. A failed conversion leaves the analysis standing.
			std::string written;
			if (writeAnalysisSidecar(path, done->analysis, written)) {
				ConvertOptions options;
				options.kind = HapKind::Hap;
				const ConvertResult r = convertToHap(path, options, [clip](double) {
					return !clip->cancelAnalysis;
				});
				if (r.ok && r.output != path) {
					done->newFile = r.output;
				} else if (!r.ok && !r.cancelled) {
					done->convertError = r.error;
				}
			} else {
				done->convertError = "could not write " + written;
			}
		}
		clip->analyzing = false;
		obs_queue_task(OBS_TASK_UI, applyAnalysis, done, false);
	});
	return true;
}

bool onSaveSidecar(obs_properties_t *, obs_property_t *, void *data)
{
	auto *clip = static_cast<Clip *>(data);
	obs_data_t *settings = obs_source_get_settings(clip->source);
	std::string written;
	const bool ok = saveSidecar(settings, obs_data_get_string(settings, kFile), written);
	obs_data_set_default_string(settings, kAnalysisStatus,
				    ok ? ("Saved " + written).c_str() : "Could not save the sidecar.");
	obs_data_release(settings);
	return true;
}

// --- Convert for VJ ---------------------------------------------------------------

struct ConvertUpdate {
	obs_weak_source_t *weak;
	std::string text;
	bool finished = false;
	// A single clip converted: switch to it.
	std::string newFile;
	bool wroteSidecar = false;
};

// UI thread: shows the progress or the result, and on a converted clip
// points the source at it.
void applyConvert(void *param)
{
	auto *update = static_cast<ConvertUpdate *>(param);
	obs_source_t *source = obs_weak_source_get_source(update->weak);
	if (source) {
		obs_data_t *settings = obs_source_get_settings(source);
		obs_data_set_default_string(settings, kConvertStatus, update->text.c_str());
		if (!update->newFile.empty()) {
			// The sidecar's tempo, if the original had none: from this source's settings.
			std::string written;
			if (!update->wroteSidecar && obs_data_get_double(settings, kBpm) > 0.0) {
				saveSidecar(settings, update->newFile, written);
			}
			obs_data_t *changes = obs_data_create();
			obs_data_set_string(changes, kFile, update->newFile.c_str());
			obs_source_update(source, changes);
			obs_data_release(changes);
		}
		obs_data_release(settings);
		obs_source_update_properties(source);
		obs_source_release(source);
	}
	if (update->finished) {
		obs_weak_source_release(update->weak);
	}
	delete update;
}

void queueConvertUpdate(Clip *clip, std::string text, bool finished, std::string newFile = {}, bool wroteSidecar = false)
{
	auto *update = new ConvertUpdate{clip->weak, std::move(text), finished, std::move(newFile), wroteSidecar};
	obs_queue_task(OBS_TASK_UI, applyConvert, update, false);
}

std::string baseName(const std::string &path)
{
	const size_t slash = path.find_last_of("/\\");
	return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string convertSummary(const std::vector<ConvertResult> &results, bool cancelled)
{
	size_t done = 0, skipped = 0, failed = 0;
	unsigned long long in = 0, out = 0;
	std::string firstError;
	for (const ConvertResult &r : results) {
		if (r.skipped) {
			++skipped;
		} else if (r.ok) {
			++done;
			in += r.inputBytes;
			out += r.outputBytes;
		} else if (!r.cancelled) {
			++failed;
			if (firstError.empty()) {
				firstError = baseName(r.input) + ": " + r.error;
			}
		}
	}
	char text[512];
	std::snprintf(text, sizeof(text), "%s%zu converted (%llu MB to %llu MB), %zu skipped, %zu failed.",
		      cancelled ? "Cancelled. " : "Done: ", done, in >> 20, out >> 20, skipped, failed);
	return firstError.empty() ? text : std::string(text) + " " + firstError;
}

void startConversion(Clip *clip, const std::string &path, bool folder, bool subfolders, HapKind kind)
{
	if (clip->converting) {
		return;
	}
	if (clip->conversion.joinable()) {
		clip->conversion.join(); // finished: `converting` is false
	}
	clip->converting = true;
	clip->cancelConversion = false;
	obs_weak_source_addref(clip->weak);
	clip->conversion = std::thread([clip, path, folder, subfolders, kind] {
		ConvertOptions options;
		options.kind = kind;
		uint64_t lastUpdate = 0;
		auto report = [&](const std::string &label, double fraction) {
			if (clip->cancelConversion) {
				return false;
			}
			const uint64_t now = os_gettime_ns();
			// Each update rebuilds the open properties dialog: keep them rare.
			if (lastUpdate == 0 || now - lastUpdate > 3'000'000'000ull) {
				lastUpdate = now;
				char text[512];
				std::snprintf(text, sizeof(text), "Converting %s: %.0f%%", label.c_str(), fraction * 100.0);
				queueConvertUpdate(clip, text, false);
			}
			return true;
		};
		std::string text, newFile;
		bool wroteSidecar = false;
		if (folder) {
			const std::vector<ConvertResult> results = convertFolder(
				path, subfolders, options, [&](size_t index, size_t count, const std::string &file, double f) {
					char label[320];
					std::snprintf(label, sizeof(label), "%zu of %zu, %s", index + 1, count,
						      baseName(file).c_str());
					return report(label, f);
				});
			text = convertSummary(results, clip->cancelConversion);
		} else {
			const ConvertResult r =
				convertToHap(path, options, [&](double f) { return report(baseName(path), f); });
			if (r.ok) {
				text = r.skipped ? "Already converted: " + baseName(r.output)
						 : "Converted to " + baseName(r.output) + " (" +
							   std::to_string(r.inputBytes >> 20) + " MB to " +
							   std::to_string(r.outputBytes >> 20) + " MB)";
				newFile = r.output;
				wroteSidecar = !r.sidecar.empty() || !sidecarFor(r.output).empty();
				blog(LOG_INFO, "[projection-mapping] clip '%s': converted %s to %s (%zu frames)",
				     name(clip).c_str(), path.c_str(), r.output.c_str(), r.frames);
			} else {
				text = r.cancelled ? "Cancelled." : "Failed: " + r.error;
			}
		}
		clip->converting = false;
		queueConvertUpdate(clip, text, true, newFile, wroteSidecar);
	});
}

bool onConvertClip(obs_properties_t *, obs_property_t *, void *data)
{
	auto *clip = static_cast<Clip *>(data);
	obs_data_t *settings = obs_source_get_settings(clip->source);
	const std::string path = obs_data_get_string(settings, kFile);
	const HapKind kind = hapKindFromKey(obs_data_get_string(settings, kConvertKind));
	if (clip->converting) {
		obs_data_set_default_string(settings, kConvertStatus, "Already converting.");
	} else if (path.empty()) {
		obs_data_set_default_string(settings, kConvertStatus, "Choose a file first.");
	} else {
		obs_data_set_default_string(settings, kConvertStatus, "Converting...");
		startConversion(clip, path, false, false, kind);
	}
	obs_data_release(settings);
	return true;
}

bool onConvertFolder(obs_properties_t *, obs_property_t *, void *data)
{
	auto *clip = static_cast<Clip *>(data);
	obs_data_t *settings = obs_source_get_settings(clip->source);
	const std::string folder = obs_data_get_string(settings, kConvertFolder);
	const HapKind kind = hapKindFromKey(obs_data_get_string(settings, kConvertKind));
	const bool subfolders = obs_data_get_bool(settings, kConvertSubfolders);
	if (clip->converting) {
		obs_data_set_default_string(settings, kConvertStatus, "Already converting.");
	} else if (folder.empty()) {
		obs_data_set_default_string(settings, kConvertStatus, "Choose a folder first.");
	} else {
		obs_data_set_default_string(settings, kConvertStatus, "Converting...");
		startConversion(clip, folder, true, subfolders, kind);
	}
	obs_data_release(settings);
	return true;
}

bool onConvertCancel(obs_properties_t *, obs_property_t *, void *data)
{
	static_cast<Clip *>(data)->cancelConversion = true;
	return false;
}

bool onQuantizeChanged(obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	const bool beats = quantizeFromKey(obs_data_get_string(settings, kQuantize)) == Quantize::Beats;
	obs_property_set_visible(obs_properties_get(props, kQuantizeBeats), beats);
	return true;
}

obs_properties_t *getProperties(void *data)
{
	auto *clip = static_cast<Clip *>(data);
	obs_properties_t *props = obs_properties_create();

	obs_properties_add_path(props, kFile, "File", OBS_PATH_FILE, kFileFilter, nullptr);

	obs_property_t *mode = obs_properties_add_list(props, kMode, "Mode", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	for (int i = 0; i < kModeCount; ++i) {
		obs_property_list_add_string(mode, modeLabel((Mode)i), modeKey((Mode)i));
	}
	obs_property_set_long_description(mode,
					  "Beat lock: the clip's downbeat lands on the launch beat and every loop after, "
					  "so it never drifts. Speed follow: plays at the tempo's speed. Free: plays at 1x. "
					  "Without a clip BPM it plays free.");

	obs_property_t *p = obs_properties_add_float(props, kBpm, "Clip BPM (0 = unknown)", 0.0, 999.0, 0.01);
	obs_property_float_set_suffix(p, " BPM");
	p = obs_properties_add_float(props, kMultiplier, "BPM multiplier", 0.0625, 16.0, 0.001);
	obs_property_set_long_description(p, "The clip plays as BPM x multiplier, e.g. a clip pulsing at 43 BPM "
					     "with 3 plays as 129 BPM.");
	p = obs_properties_add_float(props, kLoopStart, "Loop start", 0.0, 86400.0, 0.001);
	obs_property_float_set_suffix(p, " s");
	p = obs_properties_add_float(props, kLoopEnd, "Loop end (0 = end of the file)", 0.0, 86400.0, 0.001);
	obs_property_float_set_suffix(p, " s");
	p = obs_properties_add_float(props, kDownbeat, "Downbeat", 0.0, 86400.0, 0.001);
	obs_property_float_set_suffix(p, " s");
	obs_property_set_long_description(p, "Where beat 1 of a bar is in the media. Launches start here.");
	obs_properties_add_int(props, kLoopBeats, "Beats per loop (0 = auto)", 0, 1024, 1);
	obs_properties_add_bool(props, kLoop, "Loop");

	obs_property_t *quantize = obs_properties_add_list(props, kQuantize, "Launch quantize", OBS_COMBO_TYPE_LIST,
							   OBS_COMBO_FORMAT_STRING);
	for (int i = 0; i < kQuantizeCount; ++i) {
		obs_property_list_add_string(quantize, quantizeLabel((Quantize)i), quantizeKey((Quantize)i));
	}
	obs_property_set_long_description(quantize, "Going on air, Restart and Play after Stop start the clip on "
						    "this boundary of the tempo clock.");
	obs_property_set_modified_callback(quantize, onQuantizeChanged);
	obs_properties_add_int(props, kQuantizeBeats, "Quantize beats", 1, 64, 1);

	p = obs_properties_add_int(props, kCacheMb, "Frame cache limit", 64, 16384, 64);
	obs_property_int_set_suffix(p, " MB");
	obs_property_set_long_description(p, "A loop whose decoded frames fit is decoded once and kept, for "
					     "instant beat lock. Bigger ones stream from the file.");

	obs_data_t *settings = obs_source_get_settings(clip->source);
	{
		std::lock_guard lock(clip->mutex);
		obs_data_set_default_string(settings, kStatus, statusText(clip->cache, clip->settings).c_str());
	}
	obs_data_release(settings);
	obs_properties_add_text(props, kStatus, "Status", OBS_TEXT_INFO);

	obs_properties_add_button2(props, kAnalyze, "Analyze (tempo, loop, downbeat)", onAnalyze, clip);
	obs_properties_add_text(props, kAnalysisStatus, "Analysis", OBS_TEXT_INFO);
	obs_properties_add_button2(props, kSaveSidecar, "Save to sidecar (.vj.json)", onSaveSidecar, clip);

	// Convert for VJ: transcode to HAP (plays from the GPU, far lighter than
	// H.264 for beat-locked loops). The sidecar is copied along.
	obs_property_t *kind = obs_properties_add_list(props, kConvertKind, "Convert for VJ to", OBS_COMBO_TYPE_LIST,
						       OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(kind, "Hap (DXT1, smallest)", hapKindKey(HapKind::Hap));
	obs_property_list_add_string(kind, "Hap Alpha (DXT5, with transparency)", hapKindKey(HapKind::HapAlpha));
	obs_property_list_add_string(kind, "Hap Q (best colour, DXT5)", hapKindKey(HapKind::HapQ));
	obs_property_set_long_description(kind, "HAP clips stay compressed on the GPU: a few MB a frame to upload, "
						"and a long loop fits the frame cache. The converted .mov is written "
						"beside the original (name.hap.mov); the original is kept.");
	obs_properties_add_button2(props, kConvertClip, "Convert this clip", onConvertClip, clip);
	obs_properties_add_path(props, kConvertFolder, "Folder to convert", OBS_PATH_DIRECTORY, nullptr, nullptr);
	obs_properties_add_bool(props, kConvertSubfolders, "Include subfolders");
	obs_properties_add_button2(props, kConvertFolderRun, "Convert folder", onConvertFolder, clip);
	obs_properties_add_button2(props, kConvertCancel, "Cancel conversion", onConvertCancel, clip);
	obs_properties_add_text(props, kConvertStatus, "Conversion", OBS_TEXT_INFO);
	return props;
}

} // namespace

void registerSource()
{
	obs_source_info info = {};
	info.id = kId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	// Draws itself: HAP textures through its own shader, other frames through
	// the private pictures source.
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_CONTROLLABLE_MEDIA;
	info.icon_type = OBS_ICON_TYPE_MEDIA;
	info.get_name = getName;
	info.create = create;
	info.destroy = destroy;
	info.update = update;
	info.get_defaults = getDefaults;
	info.get_properties = getProperties;
	info.get_width = getWidth;
	info.get_height = getHeight;
	info.video_render = videoRender;
	info.show = show;
	info.hide = hide;
	info.activate = activate;
	info.video_tick = videoTick;
	info.media_play_pause = mediaPlayPause;
	info.media_restart = mediaRestart;
	info.media_stop = mediaStop;
	info.media_next = mediaNext;
	info.media_previous = mediaPrevious;
	info.media_get_duration = mediaGetDuration;
	info.media_get_time = mediaGetTime;
	info.media_set_time = mediaSetTime;
	info.media_get_state = mediaGetState;
	obs_register_source(&info);

	obs_source_info pictures = {};
	pictures.id = kPicturesId;
	pictures.type = OBS_SOURCE_TYPE_INPUT;
	pictures.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_DO_NOT_DUPLICATE | OBS_SOURCE_CAP_DISABLED;
	pictures.get_name = getPicturesName;
	pictures.create = createPictures;
	pictures.destroy = destroyPictures;
	obs_register_source(&pictures);
}

void shutdownSources()
{
	FrameCache::waitForWorkers(2000);
	if (gHapEffect) {
		obs_enter_graphics();
		gs_effect_destroy(gHapEffect);
		obs_leave_graphics();
		gHapEffect = nullptr;
	}
}

} // namespace pm::clip
