#include "plugin/clip/clip-analyzer.hpp"

#include "plugin/clip/clip-decoder.hpp"
#include "plugin/clip/clip-sidecar.hpp"

#include <obs-data.h>

extern "C" {
#include <libavutil/frame.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <vector>

namespace pm::clip {

namespace {

// Frames are analysed this small (width; height keeps the aspect), at up
// to this many a second: enough for flashes and cuts at DJ tempos.
constexpr int kAnalysisWidth = 96;
constexpr double kMaxSampleRate = 30.0;

// swscale wants the full-range YUV formats as their plain ones with the
// range set separately.
AVPixelFormat plainFormat(int format, bool &fullRange)
{
	switch (format) {
	case AV_PIX_FMT_YUVJ420P:
		fullRange = true;
		return AV_PIX_FMT_YUV420P;
	case AV_PIX_FMT_YUVJ422P:
		fullRange = true;
		return AV_PIX_FMT_YUV422P;
	case AV_PIX_FMT_YUVJ444P:
		fullRange = true;
		return AV_PIX_FMT_YUV444P;
	default:
		return (AVPixelFormat)format;
	}
}

} // namespace

bool analyzeFile(const std::string &path, const std::atomic<bool> &cancel, FileAnalysis &out, std::string &error)
{
	Decoder decoder;
	if (!decoder.open(path, error, false) /* needs decoded pictures */) {
		return false;
	}
	const MediaInfo &info = decoder.info();
	// Every k-th frame, so samples stay evenly spaced.
	const int every = std::max(1, (int)std::ceil(info.frameRate / kMaxSampleRate - 1e-6));
	const double rate = info.frameRate / every;
	const int width = kAnalysisWidth;
	const int height = std::max(
		1, info.width > 0 ? (int)std::lround((double)kAnalysisWidth * info.height / info.width) : kAnalysisWidth);

	std::vector<uint8_t> rgb((size_t)width * height * 3);
	uint8_t *dst[4] = {rgb.data(), nullptr, nullptr, nullptr};
	int dstStride[4] = {width * 3, 0, 0, 0};
	SwsContext *sws = nullptr;
	std::vector<Features> frames;
	int index = 0;
	while (!cancel) {
		FramePtr frame = decoder.next();
		if (!frame || frame->time > kAnalysisSeconds) {
			break;
		}
		if (index++ % every != 0) {
			continue;
		}
		const AVFrame *f = frame->frame;
		bool fullRange = f->color_range == AVCOL_RANGE_JPEG;
		const AVPixelFormat format = plainFormat(f->format, fullRange);
		SwsContext *next = sws_getCachedContext(sws, f->width, f->height, format, width, height,
							AV_PIX_FMT_RGB24, SWS_AREA, nullptr, nullptr, nullptr);
		if (!next) {
			// sws_getCachedContext freed the old context.
			error = "could not scale the frames";
			return false;
		}
		if (next != sws) {
			sws = next;
			const int *coefficients = sws_getCoefficients(SWS_CS_DEFAULT);
			sws_setColorspaceDetails(sws, coefficients, fullRange ? 1 : 0, coefficients, 1, 0, 1 << 16,
						 1 << 16);
		}
		sws_scale(sws, f->data, f->linesize, 0, f->height, dst, dstStride);
		frames.push_back(frameFeatures(rgb.data(), width, height, width * 3));
	}
	sws_freeContext(sws);
	if (cancel) {
		error = "cancelled";
		return false;
	}
	if (frames.size() < 8) {
		error = "too short to analyse";
		return false;
	}
	out.result = analyze(frames, rate);
	out.duration = info.duration;
	out.sampleRate = rate;
	out.frames = frames.size();
	return true;
}

AnalysisSettings analysisSettings(const FileAnalysis &a)
{
	const Analysis &r = a.result;
	auto ms = [](double v) { return std::round(v * 1000.0) / 1000.0; };
	AnalysisSettings out;
	if (r.bpm > 0.0) {
		out.hasTempo = true;
		out.bpm = ms(r.bpm);
		out.multiplier = r.multiplier;
		out.downbeat = ms(r.downbeat);
	}
	// A loop to the end of the media is "to the end" (0).
	const double frame = 1.0 / std::max(1.0, a.sampleRate);
	const bool toEnd = r.loopEnd >= a.duration - 1.5 * frame;
	out.loopStart = r.loopStart;
	out.loopEnd = toEnd ? 0.0 : ms(r.loopEnd);
	return out;
}

bool writeAnalysisSidecar(const std::string &mediaPath, const FileAnalysis &analysis, std::string &written)
{
	written = sidecarForWriting(mediaPath);
	obs_data_t *data = os_file_exists(written.c_str()) ? obs_data_create_from_json_file(written.c_str()) : nullptr;
	if (!data) {
		data = obs_data_create();
	}
	const AnalysisSettings s = analysisSettings(analysis);
	if (s.hasTempo) {
		obs_data_set_double(data, "bpm", s.bpm);
		obs_data_set_double(data, "bpm_multiplier", s.multiplier);
		obs_data_set_double(data, "downbeat_start", s.downbeat);
	} else if (!obs_data_has_user_value(data, "bpm")) {
		// Analysed without finding a tempo: 0 tells the browser not to ask again.
		obs_data_set_double(data, "bpm", 0.0);
	}
	obs_data_set_double(data, "loop_start", s.loopStart);
	obs_data_set_double(data, "loop_end", s.loopEnd);
	// No backup: it would sit next to the media, and analysis can redo it.
	const bool ok = obs_data_save_json_pretty_safe(data, written.c_str(), "tmp", nullptr);
	obs_data_release(data);
	return ok;
}

bool decodeThumbnail(const std::string &path, double time, int maxWidth, int maxHeight, Thumbnail &out,
		     std::string &error)
{
	Decoder decoder;
	// Decoded pictures, not HAP's compressed textures (those frames hold no AVFrame).
	if (!decoder.open(path, error, false)) {
		return false;
	}
	const MediaInfo &info = decoder.info();
	out.duration = info.duration;
	if (info.duration > 0.0) {
		time = std::clamp(time, 0.0, std::max(0.0, info.duration - 0.05));
	}
	if (time > 0.0) {
		decoder.seek(time);
	}
	FramePtr frame = decoder.next(time);
	if (!frame && time > 0.0) {
		// Past the end, or a seek the file does not support: the first frame.
		decoder.seek(0.0);
		frame = decoder.next();
	}
	if (!frame) {
		error = "no video frame";
		return false;
	}
	const AVFrame *f = frame->frame;
	if (!f || f->width <= 0 || f->height <= 0) {
		error = "empty frame";
		return false;
	}
	const double scale = std::min((double)maxWidth / f->width, (double)maxHeight / f->height);
	out.width = std::max(1, (int)std::lround(f->width * scale));
	out.height = std::max(1, (int)std::lround(f->height * scale));
	out.rgba.assign((size_t)out.width * out.height * 4, 0);

	bool fullRange = f->color_range == AVCOL_RANGE_JPEG;
	const AVPixelFormat format = plainFormat(f->format, fullRange);
	SwsContext *sws = sws_getContext(f->width, f->height, format, out.width, out.height, AV_PIX_FMT_RGBA,
					 SWS_BILINEAR, nullptr, nullptr, nullptr);
	if (!sws) {
		error = "could not scale the frame";
		return false;
	}
	const int *coefficients = sws_getCoefficients(SWS_CS_DEFAULT);
	sws_setColorspaceDetails(sws, coefficients, fullRange ? 1 : 0, coefficients, 1, 0, 1 << 16, 1 << 16);
	uint8_t *dst[4] = {out.rgba.data(), nullptr, nullptr, nullptr};
	int dstStride[4] = {out.width * 4, 0, 0, 0};
	sws_scale(sws, f->data, f->linesize, 0, f->height, dst, dstStride);
	sws_freeContext(sws);
	// Formats with alpha keep it; show thumbnails opaque.
	for (size_t i = 3; i < out.rgba.size(); i += 4) {
		out.rgba[i] = 255;
	}
	return true;
}

} // namespace pm::clip
