#include "plugin/clip/clip-decoder.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>

namespace pm::clip {

namespace {

// FFmpeg pixel formats OBS shows as they are. RGB0 and BGR0 get their
// padding byte set opaque (HAP decodes to RGB0).
video_format obsFormat(int format)
{
	switch (format) {
	case AV_PIX_FMT_YUV420P:
	case AV_PIX_FMT_YUVJ420P:
		return VIDEO_FORMAT_I420;
	case AV_PIX_FMT_NV12:
		return VIDEO_FORMAT_NV12;
	case AV_PIX_FMT_YUYV422:
		return VIDEO_FORMAT_YUY2;
	case AV_PIX_FMT_UYVY422:
		return VIDEO_FORMAT_UYVY;
	case AV_PIX_FMT_YVYU422:
		return VIDEO_FORMAT_YVYU;
	case AV_PIX_FMT_YUV422P:
	case AV_PIX_FMT_YUVJ422P:
		return VIDEO_FORMAT_I422;
	case AV_PIX_FMT_YUV444P:
	case AV_PIX_FMT_YUVJ444P:
		return VIDEO_FORMAT_I444;
	case AV_PIX_FMT_RGBA:
	case AV_PIX_FMT_RGB0:
		return VIDEO_FORMAT_RGBA;
	case AV_PIX_FMT_BGRA:
		return VIDEO_FORMAT_BGRA;
	case AV_PIX_FMT_BGR0:
		return VIDEO_FORMAT_BGRX;
	case AV_PIX_FMT_BGR24:
		return VIDEO_FORMAT_BGR3;
	case AV_PIX_FMT_GRAY8:
		return VIDEO_FORMAT_Y800;
	case AV_PIX_FMT_YUVA420P:
		return VIDEO_FORMAT_I40A;
	case AV_PIX_FMT_YUVA422P:
		return VIDEO_FORMAT_I42A;
	case AV_PIX_FMT_YUVA444P:
		return VIDEO_FORMAT_YUVA;
	case AV_PIX_FMT_YUV420P10LE:
		return VIDEO_FORMAT_I010;
	case AV_PIX_FMT_P010LE:
		return VIDEO_FORMAT_P010;
	case AV_PIX_FMT_YUV422P10LE:
		return VIDEO_FORMAT_I210;
	case AV_PIX_FMT_YUV444P12LE:
		return VIDEO_FORMAT_I412;
	case AV_PIX_FMT_YUVA444P12LE:
		return VIDEO_FORMAT_YA2L;
	default:
		return VIDEO_FORMAT_NONE;
	}
}

// What to convert an unsupported format to: the nearest OBS format.
AVPixelFormat conversionTarget(int format)
{
	const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get((AVPixelFormat)format);
	if (!desc) {
		return AV_PIX_FMT_BGRA;
	}
	if (desc->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_ALPHA)) {
		return AV_PIX_FMT_BGRA;
	}
	const bool deep = desc->comp[0].depth > 8;
	if (desc->log2_chroma_w == 0 && desc->log2_chroma_h == 0) {
		return deep ? AV_PIX_FMT_YUV444P12LE : AV_PIX_FMT_YUV444P;
	}
	if (desc->log2_chroma_h == 0) {
		return deep ? AV_PIX_FMT_YUV422P10LE : AV_PIX_FMT_YUV422P;
	}
	return deep ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
}

video_colorspace obsColorspace(const AVFrame *f)
{
	const bool hlg = f->color_trc == AVCOL_TRC_ARIB_STD_B67;
	switch (f->colorspace) {
	case AVCOL_SPC_BT709:
		return f->color_trc == AVCOL_TRC_IEC61966_2_1 ? VIDEO_CS_SRGB : VIDEO_CS_709;
	case AVCOL_SPC_FCC:
	case AVCOL_SPC_BT470BG:
	case AVCOL_SPC_SMPTE170M:
	case AVCOL_SPC_SMPTE240M:
		return VIDEO_CS_601;
	case AVCOL_SPC_BT2020_NCL:
		return hlg ? VIDEO_CS_2100_HLG : VIDEO_CS_2100_PQ;
	default:
		if (f->color_primaries == AVCOL_PRI_BT2020) {
			return hlg ? VIDEO_CS_2100_HLG : VIDEO_CS_2100_PQ;
		}
		// Untagged: HD and up is almost always 709.
		return f->height >= 720 ? VIDEO_CS_709 : VIDEO_CS_601;
	}
}

uint8_t obsTrc(const AVFrame *f)
{
	switch (f->color_trc) {
	case AVCOL_TRC_BT709:
	case AVCOL_TRC_GAMMA22:
	case AVCOL_TRC_GAMMA28:
	case AVCOL_TRC_SMPTE170M:
	case AVCOL_TRC_SMPTE240M:
	case AVCOL_TRC_IEC61966_2_1:
		return VIDEO_TRC_SRGB;
	case AVCOL_TRC_SMPTE2084:
		return VIDEO_TRC_PQ;
	case AVCOL_TRC_ARIB_STD_B67:
		return VIDEO_TRC_HLG;
	default:
		return VIDEO_TRC_DEFAULT;
	}
}

bool fullRange(const AVFrame *f)
{
	switch (f->format) {
	case AV_PIX_FMT_YUVJ420P:
	case AV_PIX_FMT_YUVJ422P:
	case AV_PIX_FMT_YUVJ444P:
		return true;
	default:
		return f->color_range == AVCOL_RANGE_JPEG;
	}
}

std::string errorText(int code)
{
	char text[AV_ERROR_MAX_STRING_SIZE] = {};
	av_strerror(code, text, sizeof(text));
	return text;
}

} // namespace

// --- DecodedFrame ------------------------------------------------------------

DecodedFrame::DecodedFrame(AVFrame *f, double t, double d) : frame(f), time(t), duration(d), bytes(0)
{
	for (AVBufferRef *buf : frame->buf) {
		if (buf) {
			bytes += buf->size;
		}
	}
}

DecodedFrame::DecodedFrame(std::vector<uint8_t> b, pm::hap::Format f, uint32_t w, uint32_t h, double t, double d)
	: frame(nullptr), blocks(std::move(b)), hapFormat(f), width(w), height(h), time(t), duration(d), bytes(0)
{
	bytes = blocks.size();
}

DecodedFrame::~DecodedFrame()
{
	av_frame_free(&frame);
}

obs_source_frame DecodedFrame::toObs() const
{
	obs_source_frame f = {};
	for (int i = 0; i < MAX_AV_PLANES && i < AV_NUM_DATA_POINTERS; ++i) {
		f.data[i] = frame->data[i];
		f.linesize[i] = (uint32_t)std::max(0, frame->linesize[i]);
	}
	f.width = (uint32_t)frame->width;
	f.height = (uint32_t)frame->height;
	f.format = obsFormat(frame->format);
	f.full_range = fullRange(frame);
	f.trc = obsTrc(frame);
	video_format_get_parameters_for_format(obsColorspace(frame), f.full_range ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL,
					       f.format, f.color_matrix, f.color_range_min, f.color_range_max);
	return f;
}

// --- Decoder -----------------------------------------------------------------

Decoder::Decoder() = default;

Decoder::~Decoder()
{
	close();
}

void Decoder::close()
{
	sws_freeContext(sws_);
	sws_ = nullptr;
	av_frame_free(&frame_);
	av_packet_free(&packet_);
	avcodec_free_context(&codec_);
	avformat_close_input(&format_);
	stream_ = -1;
}

bool Decoder::open(const std::string &path, std::string &error, bool allowCompressed)
{
	compressed_ = false;
	close();
	info_ = {};
	eof_ = false;
	draining_ = false;
	position_ = 0.0;

	int ret = avformat_open_input(&format_, path.c_str(), nullptr, nullptr);
	if (ret < 0) {
		error = "could not open the file (" + errorText(ret) + ")";
		return false;
	}
	ret = avformat_find_stream_info(format_, nullptr);
	if (ret < 0) {
		error = "could not read the file (" + errorText(ret) + ")";
		return false;
	}
	stream_ = av_find_best_stream(format_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	if (stream_ < 0) {
		error = "the file has no video";
		return false;
	}
	AVStream *stream = format_->streams[stream_];
	const AVCodec *codec = avcodec_find_decoder(stream->codecpar->codec_id);
	// HAP (Hap, Hap Alpha, Hap Q) is not decoded: its packets are textures.
	const uint32_t tag = stream->codecpar->codec_tag;
	const bool hap = stream->codecpar->codec_id == AV_CODEC_ID_HAP && allowCompressed &&
			 (tag == MKTAG('H', 'a', 'p', '1') || tag == MKTAG('H', 'a', 'p', '5') ||
			  tag == MKTAG('H', 'a', 'p', 'Y'));
	if (hap) {
		compressed_ = true;
		info_.compressed = true;
		info_.intraOnly = true;
		info_.hapFormat = tag == MKTAG('H', 'a', 'p', '1')   ? pm::hap::Format::Dxt1
				  : tag == MKTAG('H', 'a', 'p', '5') ? pm::hap::Format::Dxt5
								     : pm::hap::Format::YCoCg5;
	} else {
		if (!codec) {
			error = std::string("no decoder for ") + avcodec_get_name(stream->codecpar->codec_id);
			return false;
		}
		codec_ = avcodec_alloc_context3(codec);
		if (!codec_ || avcodec_parameters_to_context(codec_, stream->codecpar) < 0) {
			error = "could not set up the decoder";
			return false;
		}
		const AVCodecDescriptor *desc = avcodec_descriptor_get(stream->codecpar->codec_id);
		info_.intraOnly = desc && (desc->props & AV_CODEC_PROP_INTRA_ONLY);
		// Frame threading delays output by a frame per thread, which slows
		// random access; intra-only codecs thread within the frame instead.
		codec_->thread_count = 0;
		codec_->thread_type = info_.intraOnly ? FF_THREAD_SLICE : FF_THREAD_FRAME | FF_THREAD_SLICE;
		codec_->pkt_timebase = stream->time_base;
		ret = avcodec_open2(codec_, codec, nullptr);
		if (ret < 0) {
			error = "could not open the decoder (" + errorText(ret) + ")";
			return false;
		}
		frame_ = av_frame_alloc();
	}
	packet_ = av_packet_alloc();
	if (!packet_ || (!hap && !frame_)) {
		error = "out of memory";
		return false;
	}
	// Other streams (audio) are never read.
	for (unsigned i = 0; i < format_->nb_streams; ++i) {
		if ((int)i != stream_) {
			format_->streams[i]->discard = AVDISCARD_ALL;
		}
	}

	timeBase_ = av_q2d(stream->time_base);
	startPts_ = stream->start_time != AV_NOPTS_VALUE ? stream->start_time : 0;
	const AVRational rate = av_guess_frame_rate(format_, stream, nullptr);
	info_.frameRate = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 30.0;
	if (stream->duration != AV_NOPTS_VALUE && stream->duration > 0) {
		info_.duration = (double)stream->duration * timeBase_;
	} else if (format_->duration != AV_NOPTS_VALUE && format_->duration > 0) {
		info_.duration = (double)format_->duration / AV_TIME_BASE;
	}
	if (stream->nb_frames > 0) {
		// Some files state the duration without the last frame's.
		info_.duration = std::max(info_.duration, (double)stream->nb_frames / info_.frameRate);
	}
	info_.width = stream->codecpar->width;
	info_.height = stream->codecpar->height;
	if (hap) {
		// A file whose first frame this cannot unpack (another HAP variant, a
		// format that differs from its tag) is left to FFmpeg's decoder.
		bool good = false;
		while (av_read_frame(format_, packet_) >= 0) {
			if (packet_->stream_index == stream_) {
				pm::hap::Format f;
				std::vector<uint8_t> blocks;
				std::string why;
				good = pm::hap::parseFrame(packet_->data, (size_t)packet_->size,
							   pm::hap::textureBytes(info_.hapFormat, (uint32_t)info_.width,
										 (uint32_t)info_.height),
							   f, blocks, why) &&
				       f == info_.hapFormat;
				av_packet_unref(packet_);
				break;
			}
			av_packet_unref(packet_);
		}
		if (!good) {
			blog(LOG_INFO, "[obs-vj] clip: %s: HAP frames not playable from the GPU; decoding on the CPU",
			     path.c_str());
			return open(path, error, false);
		}
		avformat_seek_file(format_, stream_, INT64_MIN, startPts_, startPts_, 0);
		info_.codec = "hap";
		info_.pixelFormat = pm::hap::formatName(info_.hapFormat);
	} else {
		info_.codec = codec->name;
		const char *pixFmt = av_get_pix_fmt_name((AVPixelFormat)stream->codecpar->format);
		info_.pixelFormat = pixFmt ? pixFmt : "?";
	}
	return true;
}

bool Decoder::seek(double time)
{
	if (!format_) {
		return false;
	}
	const auto ts = startPts_ + (int64_t)std::floor(std::max(0.0, time) / timeBase_);
	int ret = av_seek_frame(format_, stream_, ts, AVSEEK_FLAG_BACKWARD);
	if (ret < 0) {
		// Some formats only seek forwards from a timestamp; start over.
		ret = avformat_seek_file(format_, stream_, INT64_MIN, startPts_, startPts_, 0);
	}
	if (codec_) {
		avcodec_flush_buffers(codec_);
	}
	draining_ = false;
	eof_ = false;
	position_ = time;
	return ret >= 0;
}

// The next frame of a HAP stream: the packet's texture, unpacked, not decoded.
FramePtr Decoder::nextTexture(double skipBefore)
{
	const AVCodecParameters *par = format_->streams[stream_]->codecpar;
	const auto width = (uint32_t)std::max(0, par->width);
	const auto height = (uint32_t)std::max(0, par->height);
	const double frameTime = 1.0 / info_.frameRate;
	for (;;) {
		if (av_read_frame(format_, packet_) < 0) {
			eof_ = true;
			return nullptr;
		}
		if (packet_->stream_index != stream_) {
			av_packet_unref(packet_);
			continue;
		}
		const int64_t pts = packet_->pts != AV_NOPTS_VALUE ? packet_->pts : packet_->dts;
		const double time = pts != AV_NOPTS_VALUE ? (double)(pts - startPts_) * timeBase_ : position_;
		const double duration = packet_->duration > 0 ? (double)packet_->duration * timeBase_ : frameTime;
		if (time + duration <= skipBefore + 1e-6) {
			av_packet_unref(packet_);
			continue;
		}
		pm::hap::Format format;
		std::vector<uint8_t> blocks;
		std::string error;
		const bool ok = pm::hap::parseFrame(packet_->data, (size_t)packet_->size,
						    pm::hap::textureBytes(info_.hapFormat, width, height), format, blocks,
						    error) &&
				format == info_.hapFormat;
		av_packet_unref(packet_);
		if (!ok) {
			// A broken frame: skip it.
			blog(LOG_DEBUG, "[obs-vj] clip: bad HAP frame at %.3f s (%s)", time,
			     error.empty() ? "format changed" : error.c_str());
			continue;
		}
		position_ = time + duration;
		return std::make_shared<const DecodedFrame>(std::move(blocks), format, width, height, time, duration);
	}
}

FramePtr Decoder::next(double skipBefore)
{
	if (eof_ || (!codec_ && !compressed_)) {
		return nullptr;
	}
	if (compressed_) {
		return nextTexture(skipBefore);
	}
	const double frameTime = 1.0 / info_.frameRate;
	for (;;) {
		int ret = avcodec_receive_frame(codec_, frame_);
		if (ret == 0) {
			const int64_t pts = frame_->best_effort_timestamp;
			const double time = pts != AV_NOPTS_VALUE ? (double)(pts - startPts_) * timeBase_ : position_;
			const double duration = frame_->duration > 0 ? (double)frame_->duration * timeBase_ : frameTime;
			if (time + duration <= skipBefore + 1e-6) {
				av_frame_unref(frame_);
				continue;
			}
			FramePtr out = convert(frame_, time, duration);
			av_frame_unref(frame_);
			if (out) {
				position_ = out->end();
				return out;
			}
			continue;
		}
		if (ret == AVERROR_EOF) {
			eof_ = true;
			return nullptr;
		}
		if (ret != AVERROR(EAGAIN) || draining_) {
			blog(LOG_WARNING, "[obs-vj] clip: decoding failed (%s)", errorText(ret).c_str());
			eof_ = true;
			return nullptr;
		}

		ret = av_read_frame(format_, packet_);
		if (ret < 0) {
			// The end of the file (or a read error): drain what is left.
			draining_ = true;
			avcodec_send_packet(codec_, nullptr);
			continue;
		}
		if (packet_->stream_index != stream_) {
			av_packet_unref(packet_);
			continue;
		}
		if (info_.intraOnly && skipBefore > 0.0 && packet_->pts != AV_NOPTS_VALUE) {
			const double time = (double)(packet_->pts - startPts_) * timeBase_;
			const double duration = packet_->duration > 0 ? (double)packet_->duration * timeBase_ : frameTime;
			if (time + duration <= skipBefore + 1e-6) {
				av_packet_unref(packet_);
				continue;
			}
		}
		ret = avcodec_send_packet(codec_, packet_);
		av_packet_unref(packet_);
		if (ret < 0 && ret != AVERROR(EAGAIN)) {
			// A broken packet: skip it.
			blog(LOG_DEBUG, "[obs-vj] clip: bad packet (%s)", errorText(ret).c_str());
		}
	}
}

FramePtr Decoder::convert(AVFrame *in, double time, double duration)
{
	AVFrame *out = av_frame_alloc();
	if (!out) {
		return nullptr;
	}
	if (obsFormat(in->format) != VIDEO_FORMAT_NONE) {
		av_frame_move_ref(out, in);
		if (out->format == AV_PIX_FMT_RGB0 || out->format == AV_PIX_FMT_BGR0) {
			if (av_frame_make_writable(out) < 0) {
				av_frame_free(&out);
				return nullptr;
			}
			for (int y = 0; y < out->height; ++y) {
				uint8_t *row = out->data[0] + (ptrdiff_t)y * out->linesize[0];
				for (int x = 0; x < out->width; ++x) {
					row[4 * x + 3] = 0xFF;
				}
			}
		}
		return std::make_shared<const DecodedFrame>(out, time, duration);
	}

	const AVPixelFormat target = conversionTarget(in->format);
	out->format = target;
	out->width = in->width;
	out->height = in->height;
	if (av_frame_get_buffer(out, 0) < 0) {
		av_frame_free(&out);
		return nullptr;
	}
	sws_ = sws_getCachedContext(sws_, in->width, in->height, (AVPixelFormat)in->format, in->width, in->height,
				    target, SWS_BILINEAR, nullptr, nullptr, nullptr);
	if (!sws_) {
		av_frame_free(&out);
		return nullptr;
	}
	sws_scale(sws_, in->data, in->linesize, 0, in->height, out->data, out->linesize);
	av_frame_copy_props(out, in);
	return std::make_shared<const DecodedFrame>(out, time, duration);
}

} // namespace pm::clip
