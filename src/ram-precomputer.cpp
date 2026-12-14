#include "ram-precomputer.hpp"
#include "plugin-support.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

namespace ramreact {
namespace {

size_t default_ten_percent_ram_bytes()
{
#ifdef _WIN32
	MEMORYSTATUSEX ms = {};
	ms.dwLength = sizeof(ms);
	if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
		size_t cap = static_cast<size_t>(ms.ullTotalPhys / 10ULL);
		return std::max<size_t>(cap, 256ULL * 1024ULL * 1024ULL);
	}
#elif defined(__APPLE__)
	uint64_t mem = 0;
	size_t len = sizeof(mem);
	if (sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) == 0 && mem > 0) {
		size_t cap = static_cast<size_t>(mem / 10ULL);
		return std::max<size_t>(cap, 256ULL * 1024ULL * 1024ULL);
	}
#elif defined(__linux__)
	long pages = sysconf(_SC_PHYS_PAGES);
	long page_sz = sysconf(_SC_PAGE_SIZE);
	if (pages > 0 && page_sz > 0) {
		uint64_t mem = static_cast<uint64_t>(pages) * static_cast<uint64_t>(page_sz);
		size_t cap = static_cast<size_t>(mem / 10ULL);
		return std::max<size_t>(cap, 256ULL * 1024ULL * 1024ULL);
	}
#endif
	return 2ULL * 1024ULL * 1024ULL * 1024ULL;
}

std::string av_err_str(int errnum)
{
	char buf[AV_ERROR_MAX_STRING_SIZE] = {};
	av_strerror(errnum, buf, sizeof(buf));
	return std::string(buf);
}

struct MemCursor {
	const uint8_t *data = nullptr;
	int64_t size = 0;
	int64_t pos = 0;
};

int pre_read_packet(void *opaque, uint8_t *buf, int buf_size)
{
	auto *c = static_cast<MemCursor *>(opaque);
	if (!c || buf_size <= 0 || c->pos < 0 || c->pos >= c->size)
		return AVERROR_EOF;
	int64_t rem = c->size - c->pos;
	int n = static_cast<int>(std::min<int64_t>(buf_size, rem));
	if (n <= 0)
		return AVERROR_EOF;
	std::memcpy(buf, c->data + c->pos, static_cast<size_t>(n));
	c->pos += n;
	return n;
}

int64_t pre_seek(void *opaque, int64_t offset, int whence)
{
	auto *c = static_cast<MemCursor *>(opaque);
	if (!c)
		return AVERROR(EINVAL);
	if (whence == AVSEEK_SIZE)
		return c->size;
	int base = whence & ~AVSEEK_FORCE;
	int64_t np = 0;
	switch (base) {
	case SEEK_SET:
		np = offset;
		break;
	case SEEK_CUR:
		np = c->pos + offset;
		break;
	case SEEK_END:
		np = c->size + offset;
		break;
	default:
		return AVERROR(EINVAL);
	}
	if (np < 0 || np > c->size)
		return AVERROR(EINVAL);
	c->pos = np;
	return c->pos;
}

int sws_cs_from_av(AVColorSpace cs, int height)
{
	switch (cs) {
	case AVCOL_SPC_BT709:
		return SWS_CS_ITU709;
	case AVCOL_SPC_BT470BG:
	case AVCOL_SPC_SMPTE170M:
		return SWS_CS_ITU601;
	case AVCOL_SPC_SMPTE240M:
		return SWS_CS_SMPTE240M;
	case AVCOL_SPC_BT2020_NCL:
	case AVCOL_SPC_BT2020_CL:
		return SWS_CS_BT2020;
	default:
		return (height >= 720) ? SWS_CS_ITU709 : SWS_CS_ITU601;
	}
}

int detect_cw_rotation_deg(const AVStream *vst)
{
	if (!vst || !vst->codecpar)
		return 0;
	const uint8_t *mat_data = nullptr;
	size_t mat_size = 0;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 100)
	if (vst->codecpar->coded_side_data) {
		const AVPacketSideData *sd = av_packet_side_data_get(
			vst->codecpar->coded_side_data, vst->codecpar->nb_coded_side_data,
			AV_PKT_DATA_DISPLAYMATRIX);
		if (sd) {
			mat_data = sd->data;
			mat_size = sd->size;
		}
	}
#else
	for (int i = 0; i < vst->nb_side_data; ++i) {
		if (vst->side_data[i].type == AV_PKT_DATA_DISPLAYMATRIX) {
			mat_data = vst->side_data[i].data;
			mat_size = vst->side_data[i].size;
			break;
		}
	}
#endif
	if (!mat_data || mat_size < static_cast<size_t>(9 * sizeof(int32_t)))
		return 0;
	double cw = -av_display_rotation_get(reinterpret_cast<const int32_t *>(mat_data));
	if (!std::isfinite(cw))
		return 0;
	int norm = static_cast<int>(std::llround(cw / 90.0)) * 90;
	return ((norm % 360) + 360) % 360;
}

void rotate_plane_u8(const uint8_t *src, int src_stride, uint8_t *dst, int dst_stride, int w, int h,
		     int cw_deg)
{
	if (cw_deg == 90) {
		for (int y = 0; y < h; ++y) {
			const uint8_t *row = src + y * src_stride;
			int dx = (h - 1) - y;
			for (int x = 0; x < w; ++x)
				dst[x * dst_stride + dx] = row[x];
		}
	} else if (cw_deg == 270) {
		for (int y = 0; y < h; ++y) {
			const uint8_t *row = src + y * src_stride;
			for (int x = 0; x < w; ++x)
				dst[((w - 1) - x) * dst_stride + y] = row[x];
		}
	} else if (cw_deg == 180) {
		for (int y = 0; y < h; ++y) {
			const uint8_t *row = src + y * src_stride;
			uint8_t *drow = dst + ((h - 1) - y) * dst_stride;
			for (int x = 0; x < w; ++x)
				drow[(w - 1) - x] = row[x];
		}
	}
}

void rotate_nv12_uv(const uint8_t *src, int src_stride, uint8_t *dst, int dst_stride, int cw,
		    int ch, int cw_deg)
{
	if (cw_deg == 90) {
		for (int y = 0; y < ch; ++y) {
			const auto *row = reinterpret_cast<const uint16_t *>(src + y * src_stride);
			int dx = (ch - 1) - y;
			for (int x = 0; x < cw; ++x) {
				auto *drow = reinterpret_cast<uint16_t *>(dst + x * dst_stride);
				drow[dx] = row[x];
			}
		}
	} else if (cw_deg == 270) {
		for (int y = 0; y < ch; ++y) {
			const auto *row = reinterpret_cast<const uint16_t *>(src + y * src_stride);
			for (int x = 0; x < cw; ++x) {
				auto *drow =
					reinterpret_cast<uint16_t *>(dst + ((cw - 1) - x) * dst_stride);
				drow[y] = row[x];
			}
		}
	} else if (cw_deg == 180) {
		for (int y = 0; y < ch; ++y) {
			const auto *row = reinterpret_cast<const uint16_t *>(src + y * src_stride);
			auto *drow = reinterpret_cast<uint16_t *>(dst + ((ch - 1) - y) * dst_stride);
			for (int x = 0; x < cw; ++x)
				drow[(cw - 1) - x] = row[x];
		}
	}
}

const char *cuvid_name_for_codec(AVCodecID id)
{
	switch (id) {
	case AV_CODEC_ID_AV1:
		return "av1_cuvid";
	case AV_CODEC_ID_VP9:
		return "vp9_cuvid";
	case AV_CODEC_ID_HEVC:
		return "hevc_cuvid";
	case AV_CODEC_ID_H264:
		return "h264_cuvid";
	default:
		return nullptr;
	}
}

#ifdef _WIN32
enum AVPixelFormat get_d3d11_format(AVCodecContext *, const enum AVPixelFormat *pix_fmts)
{
	for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
		if (*p == AV_PIX_FMT_D3D11)
			return *p;
	}
	return pix_fmts[0];
}
#elif defined(__APPLE__)
enum AVPixelFormat get_vt_format(AVCodecContext *, const enum AVPixelFormat *pix_fmts)
{
	for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
		if (*p == AV_PIX_FMT_VIDEOTOOLBOX)
			return *p;
	}
	return pix_fmts[0];
}
#endif

struct OpenedVideoDecoder {
	AVCodecContext *ctx = nullptr;
	AVBufferRef *hw_device = nullptr;
	bool is_cuvid = false;
	bool is_hw_frames = false;
	AVPixelFormat hw_pix_fmt = AV_PIX_FMT_NONE;
	std::string name;

	~OpenedVideoDecoder() { close(); }

	void close()
	{
		if (ctx)
			avcodec_free_context(&ctx);
		if (hw_device)
			av_buffer_unref(&hw_device);
		is_cuvid = false;
		is_hw_frames = false;
		hw_pix_fmt = AV_PIX_FMT_NONE;
		name.clear();
	}

	bool open(const AVCodecParameters *par, AVRational pkt_tb, bool allow_cuvid, bool allow_hwaccel)
	{
		close();
		if (!par)
			return false;

		// 1. Try NVIDIA CUVID hardware decoder (outputs NV12 directly to CPU, ~550-1000 fps)
		if (allow_cuvid && par->width >= 64 && par->height >= 64) {
			if (const char *cname = cuvid_name_for_codec(par->codec_id)) {
				if (const AVCodec *c = avcodec_find_decoder_by_name(cname)) {
					AVCodecContext *dc = avcodec_alloc_context3(c);
					if (dc && avcodec_parameters_to_context(dc, par) >= 0) {
						dc->pkt_timebase = pkt_tb;
						if (avcodec_open2(dc, c, nullptr) >= 0) {
							ctx = dc;
							is_cuvid = true;
							name = cname;
							return true;
						}
					}
					avcodec_free_context(&dc);
				}
			}
		}

		// 2. Try platform hardware acceleration (D3D11VA on Windows, VideoToolbox on macOS)
#ifdef _WIN32
		if (allow_hwaccel && par->width >= 64 && par->height >= 64) {
			const AVCodec *c = nullptr;
			// Native "av1" decoder supports D3D11VA hwaccel whereas libaom-av1 does not
			if (par->codec_id == AV_CODEC_ID_AV1)
				c = avcodec_find_decoder_by_name("av1");
			if (!c)
				c = avcodec_find_decoder(par->codec_id);
			if (c) {
				AVBufferRef *dev = nullptr;
				if (av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_D3D11VA, nullptr,
							   nullptr, 0) >= 0) {
					AVCodecContext *dc = avcodec_alloc_context3(c);
					if (dc && avcodec_parameters_to_context(dc, par) >= 0) {
						dc->pkt_timebase = pkt_tb;
						dc->hw_device_ctx = av_buffer_ref(dev);
						dc->get_format = &get_d3d11_format;
						if (avcodec_open2(dc, c, nullptr) >= 0) {
							ctx = dc;
							hw_device = dev;
							is_hw_frames = true;
							hw_pix_fmt = AV_PIX_FMT_D3D11;
							name = std::string(c->name) + "+d3d11va";
							return true;
						}
					}
					avcodec_free_context(&dc);
					av_buffer_unref(&dev);
				}
			}
		}
#elif defined(__APPLE__)
		if (allow_hwaccel && par->width >= 64 && par->height >= 64) {
			const AVCodec *c = avcodec_find_decoder(par->codec_id);
			if (c) {
				AVBufferRef *dev = nullptr;
				if (av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
							   nullptr, nullptr, 0) >= 0) {
					AVCodecContext *dc = avcodec_alloc_context3(c);
					if (dc && avcodec_parameters_to_context(dc, par) >= 0) {
						dc->pkt_timebase = pkt_tb;
						dc->hw_device_ctx = av_buffer_ref(dev);
						dc->get_format = &get_vt_format;
						if (avcodec_open2(dc, c, nullptr) >= 0) {
							ctx = dc;
							hw_device = dev;
							is_hw_frames = true;
							hw_pix_fmt = AV_PIX_FMT_VIDEOTOOLBOX;
							name = std::string(c->name) + "+videotoolbox";
							return true;
						}
					}
					avcodec_free_context(&dc);
					av_buffer_unref(&dev);
				}
			}
		}
#else
		(void)allow_hwaccel;
#endif

		// 3. Multi-threaded software decoder fallback
		const AVCodec *c = avcodec_find_decoder(par->codec_id);
		if (!c)
			return false;
		AVCodecContext *dc = avcodec_alloc_context3(c);
		if (!dc)
			return false;
		if (avcodec_parameters_to_context(dc, par) < 0) {
			avcodec_free_context(&dc);
			return false;
		}
		dc->pkt_timebase = pkt_tb;
		unsigned hw = std::thread::hardware_concurrency();
		dc->thread_count = static_cast<int>(std::clamp<unsigned>(hw, 2u, 8u));
		dc->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
		if (avcodec_open2(dc, c, nullptr) < 0) {
			avcodec_free_context(&dc);
			return false;
		}
		ctx = dc;
		name = c->name ? c->name : "sw";
		return true;
	}
};

struct OpenedVideoEncoder {
	AVCodecContext *ctx = nullptr;
	AVPixelFormat pix_fmt = AV_PIX_FMT_NV12;
	std::string name;

	~OpenedVideoEncoder() { close(); }

	void close()
	{
		if (ctx)
			avcodec_free_context(&ctx);
		name.clear();
	}

	bool open(int width, int height, double fps, int gop, AVColorSpace cs, bool full_range)
	{
		close();
		int fr_num = static_cast<int>(std::llround(std::clamp(fps, 1.0, 120.0) * 1000.0));
		int fr_den = 1000;

		auto configure_common = [&](AVCodecContext *ec, AVPixelFormat pf) {
			ec->width = width;
			ec->height = height;
			ec->pix_fmt = pf;
			ec->time_base = AVRational{1, 1000000}; // 1us ticks preserve exact VFR PTS
			ec->framerate = AVRational{fr_num, fr_den};
			ec->gop_size = gop;
			ec->max_b_frames = 0;
			ec->slices = 4;
			ec->colorspace = cs;
			ec->color_range = full_range ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
		};

		// 1. NVIDIA NVENC (500-1000+ fps, zero CPU load)
		if (width >= 160 && height >= 64 && width <= 4096 && height <= 4096) {
			if (const AVCodec *c = avcodec_find_encoder_by_name("h264_nvenc")) {
				AVCodecContext *ec = avcodec_alloc_context3(c);
				if (ec) {
					configure_common(ec, AV_PIX_FMT_NV12);
					av_opt_set(ec->priv_data, "preset", "p1", 0);
					av_opt_set(ec->priv_data, "tune", "ull", 0);
					av_opt_set(ec->priv_data, "rc", "constqp", 0);
					av_opt_set(ec->priv_data, "qp", (gop <= 1) ? "25" : "24", 0);
					av_opt_set(ec->priv_data, "zerolatency", "1", 0);
					av_opt_set(ec->priv_data, "forced-idr", "1", 0);
					av_opt_set(ec->priv_data, "no-scenecut", "1", 0);
					av_opt_set(ec->priv_data, "b_ref_mode", "disabled", 0);
					if (avcodec_open2(ec, c, nullptr) >= 0) {
						ctx = ec;
						pix_fmt = AV_PIX_FMT_NV12;
						name = "h264_nvenc";
						return true;
					}
					avcodec_free_context(&ec);
				}
			}
		}

		// 2. AMD AMF hardware encoder fallback
		if (width >= 160 && height >= 64 && width <= 4096 && height <= 4096) {
			if (const AVCodec *c = avcodec_find_encoder_by_name("h264_amf")) {
				AVCodecContext *ec = avcodec_alloc_context3(c);
				if (ec) {
					configure_common(ec, AV_PIX_FMT_NV12);
					av_opt_set(ec->priv_data, "usage", "ultralowlatency", 0);
					av_opt_set(ec->priv_data, "quality", "speed", 0);
					av_opt_set(ec->priv_data, "rc", "cqp", 0);
					av_opt_set(ec->priv_data, "qp_i", "25", 0);
					av_opt_set(ec->priv_data, "qp_p", "24", 0);
					av_opt_set(ec->priv_data, "header_insertion_mode", "idr", 0);
					if (avcodec_open2(ec, c, nullptr) >= 0) {
						ctx = ec;
						pix_fmt = AV_PIX_FMT_NV12;
						name = "h264_amf";
						return true;
					}
					avcodec_free_context(&ec);
				}
			}
		}

		// 2b. Apple VideoToolbox hardware encoder on macOS
#ifdef __APPLE__
		if (width >= 160 && height >= 64 && width <= 4096 && height <= 4096) {
			if (const AVCodec *c = avcodec_find_encoder_by_name("h264_videotoolbox")) {
				AVCodecContext *ec = avcodec_alloc_context3(c);
				if (ec) {
					configure_common(ec, AV_PIX_FMT_NV12);
					ec->bit_rate = (gop <= 1) ? 20000000 : 10000000;
					av_opt_set(ec->priv_data, "realtime", "0", 0);
					av_opt_set(ec->priv_data, "allow_sw", "0", 0);
					if (avcodec_open2(ec, c, nullptr) >= 0) {
						ctx = ec;
						pix_fmt = AV_PIX_FMT_NV12;
						name = "h264_videotoolbox";
						return true;
					}
					avcodec_free_context(&ec);
				}
			}
		}
#endif

		// 3. Multi-threaded libx264 ultrafast fallback (~600 fps on modern desktop CPUs)
		if (const AVCodec *c = avcodec_find_encoder_by_name("libx264")) {
			AVCodecContext *ec = avcodec_alloc_context3(c);
			if (ec) {
				configure_common(ec, AV_PIX_FMT_YUV420P);
				unsigned hw = std::thread::hardware_concurrency();
				ec->thread_count = static_cast<int>(std::clamp<unsigned>(hw, 2u, 8u));
				av_opt_set(ec->priv_data, "preset", "ultrafast", 0);
				av_opt_set(ec->priv_data, "tune", "zerolatency", 0);
				av_opt_set(ec->priv_data, "crf", (gop <= 1) ? "25" : "24", 0);
				char xparams[128];
				std::snprintf(xparams, sizeof(xparams),
					      "repeat-headers=1:scenecut=0:bframes=0:slices=4:keyint=%d",
					      gop);
				av_opt_set(ec->priv_data, "x264-params", xparams, 0);
				if (avcodec_open2(ec, c, nullptr) >= 0) {
					ctx = ec;
					pix_fmt = AV_PIX_FMT_YUV420P;
					name = "libx264";
					return true;
				}
				avcodec_free_context(&ec);
			}
		}

		return false;
	}
};

} // namespace

bool precompute_ram_media(
	RamMediaBuffer &buffer,
	VideoMetadata &meta_inout,
	const PrecomputeOptions &opts,
	const std::atomic<bool> &cancel_flag,
	const std::function<void(const PrecomputeProgress &)> &progress_cb,
	bool &was_cancelled_out,
	std::string &skip_or_error_out)
{
	was_cancelled_out = false;
	if (buffer.mode != StorageMode::Ram || buffer.bytes.empty()) {
		skip_or_error_out = "Buffer is not an in-RAM media container";
		return false;
	}

	// Open the in-RAM container for reading
	MemCursor cursor{buffer.bytes.data(), static_cast<int64_t>(buffer.bytes.size()), 0};
	constexpr int kIoBuf = 64 * 1024;
	auto *io_buf = static_cast<uint8_t *>(av_malloc(kIoBuf));
	if (!io_buf) {
		skip_or_error_out = "Out of memory allocating AVIO buffer";
		return false;
	}
	AVIOContext *avio = avio_alloc_context(io_buf, kIoBuf, 0, &cursor, &pre_read_packet,
					       nullptr, &pre_seek);
	if (!avio) {
		av_free(io_buf);
		skip_or_error_out = "Failed to allocate AVIOContext";
		return false;
	}
	avio->seekable = AVIO_SEEKABLE_NORMAL;

	AVFormatContext *fmt = avformat_alloc_context();
	if (!fmt) {
		av_freep(&avio->buffer);
		avio_context_free(&avio);
		skip_or_error_out = "Failed to allocate AVFormatContext";
		return false;
	}
	fmt->pb = avio;
	fmt->flags |= AVFMT_FLAG_CUSTOM_IO;

	auto cleanup_input = [&]() {
		if (fmt)
			avformat_close_input(&fmt);
		if (avio) {
			av_freep(&avio->buffer);
			avio_context_free(&avio);
		}
	};

	int ret = avformat_open_input(&fmt, nullptr, nullptr, nullptr);
	if (ret < 0) {
		skip_or_error_out = "Precompute open failed: " + av_err_str(ret);
		cleanup_input();
		return false;
	}
	ret = avformat_find_stream_info(fmt, nullptr);
	if (ret < 0) {
		skip_or_error_out = "Precompute probe failed: " + av_err_str(ret);
		cleanup_input();
		return false;
	}

	int v_idx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	int a_idx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
	if (v_idx < 0 && a_idx < 0) {
		skip_or_error_out = "No video or audio streams found";
		cleanup_input();
		return false;
	}

	double dur_sec = meta_inout.duration_sec;
	if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
		dur_sec = static_cast<double>(fmt->duration) / AV_TIME_BASE;
	else if (v_idx >= 0 && fmt->streams[v_idx]->duration != AV_NOPTS_VALUE &&
		 fmt->streams[v_idx]->duration > 0)
		dur_sec = static_cast<double>(fmt->streams[v_idx]->duration) *
			  av_q2d(fmt->streams[v_idx]->time_base);

	if (opts.max_duration_sec > 0.0 && dur_sec > opts.max_duration_sec) {
		skip_or_error_out = "Video exceeds pre-calculation duration cap (" +
				    std::to_string(static_cast<int>(dur_sec / 60.0)) + " min)";
		ram_log(LOG_INFO, "Skipping RAM pre-calculation: %s", skip_or_error_out.c_str());
		cleanup_input();
		return false;
	}

	int rotation_cw_deg = 0;
	int raw_w = 0, raw_h = 0;
	int out_w = 0, out_h = 0;
	double fps = 30.0;
	AVColorSpace out_cs = AVCOL_SPC_BT709;
	bool out_full_range = false;

	if (v_idx >= 0) {
		AVStream *vst = fmt->streams[v_idx];
		rotation_cw_deg = detect_cw_rotation_deg(vst);
		raw_w = vst->codecpar->width;
		raw_h = vst->codecpar->height;
		int rot_w = (rotation_cw_deg == 90 || rotation_cw_deg == 270) ? raw_h : raw_w;
		int rot_h = (rotation_cw_deg == 90 || rotation_cw_deg == 270) ? raw_w : raw_h;
		out_w = std::max(2, rot_w & ~1);
		out_h = std::max(2, rot_h & ~1);

		if (vst->avg_frame_rate.num > 0 && vst->avg_frame_rate.den > 0)
			fps = av_q2d(vst->avg_frame_rate);
		else if (vst->r_frame_rate.num > 0 && vst->r_frame_rate.den > 0)
			fps = av_q2d(vst->r_frame_rate);
		if (!std::isfinite(fps) || fps < 1.0 || fps > 125.0)
			fps = 30.0;

		if (vst->codecpar->color_space == AVCOL_SPC_BT470BG ||
		    vst->codecpar->color_space == AVCOL_SPC_SMPTE170M)
			out_cs = AVCOL_SPC_SMPTE170M;
		else
			out_cs = (out_h >= 720 || vst->codecpar->color_space == AVCOL_SPC_BT709)
					 ? AVCOL_SPC_BT709
					 : AVCOL_SPC_SMPTE170M;
		out_full_range = (vst->codecpar->color_range == AVCOL_RANGE_JPEG);
	}

	// Pick optimal GOP (GOP=1 All-Intra whenever practical; GOP=4 or GOP=8 for longer 30-45 min
	// videos within the 10% total system RAM ceiling) so 30+ minutes ALWAYS pre-calculates cleanly!
	const size_t sys_ten_pct = default_ten_percent_ram_bytes();
	size_t hard_ram_cap = (opts.max_ram_bytes > 0) ? std::min(opts.max_ram_bytes, sys_ten_pct)
						       : sys_ten_pct;
	int chosen_gop = 1;
	if (v_idx >= 0 && dur_sec > 0.0) {
		double px_scale =
			std::clamp((static_cast<double>(out_w) * out_h) / (1920.0 * 1080.0), 0.15, 4.0);
		double fps_scale = std::clamp(fps / 30.0, 0.4, 2.5);
		double est_audio = (a_idx >= 0) ? (dur_sec * 192000.0) : 0.0;
		double est_g1 = dur_sec * 1.65e6 * px_scale * fps_scale;
		double est_g4 = dur_sec * 0.85e6 * px_scale * fps_scale;
		double est_g8 = dur_sec * 0.55e6 * px_scale * fps_scale;

		double cap_d = static_cast<double>(hard_ram_cap);
		if (est_audio + est_g1 <= cap_d * 0.85) {
			chosen_gop = 1;
		} else if (est_audio + est_g4 <= cap_d * 0.88) {
			chosen_gop = 4;
		} else if (est_audio + est_g8 <= cap_d * 0.92) {
			chosen_gop = 8;
		} else {
			skip_or_error_out = "Estimated pre-calculated RAM exceeds Max RAM limit";
			ram_log(LOG_INFO, "Skipping RAM pre-calculation: %s (dur=%.0fs, cap=%s)",
				skip_or_error_out.c_str(), dur_sec,
				format_bytes(hard_ram_cap).c_str());
			cleanup_input();
			return false;
		}
	}

	// Stream start reference (same rule as RamPlayer)
	int64_t stream_start_ns = 0;
	bool stream_start_known = false;
	if (fmt->start_time != AV_NOPTS_VALUE) {
		stream_start_ns = av_rescale_q(fmt->start_time, AV_TIME_BASE_Q,
					       AVRational{1, 1000000000});
		stream_start_known = true;
	} else {
		int64_t best = INT64_MAX;
		if (v_idx >= 0 && fmt->streams[v_idx]->start_time != AV_NOPTS_VALUE) {
			best = std::min(best, av_rescale_q(fmt->streams[v_idx]->start_time,
							   fmt->streams[v_idx]->time_base,
							   AVRational{1, 1000000000}));
		}
		if (a_idx >= 0 && fmt->streams[a_idx]->start_time != AV_NOPTS_VALUE) {
			best = std::min(best, av_rescale_q(fmt->streams[a_idx]->start_time,
							   fmt->streams[a_idx]->time_base,
							   AVRational{1, 1000000000}));
		}
		if (best != INT64_MAX) {
			stream_start_ns = best;
			stream_start_known = true;
		}
	}

	auto compute_media_ns = [&](int64_t raw_pts, AVRational tb) -> int64_t {
		if (raw_pts == AV_NOPTS_VALUE)
			return 0;
		int64_t ns = av_rescale_q(raw_pts, tb, AVRational{1, 1000000000});
		if (!stream_start_known) {
			stream_start_ns = (ns > 10000000000LL || ns < -10000000000LL) ? ns : 0;
			stream_start_known = true;
		}
		int64_t rel = ns - stream_start_ns;
		return rel < 0 ? 0 : rel;
	};

	// Open video decoder + encoder (with automatic hw->sw fallback if hw decode fails on packet 0)
	OpenedVideoDecoder vdec;
	OpenedVideoEncoder venc;
	if (v_idx >= 0) {
		if (!vdec.open(fmt->streams[v_idx]->codecpar, fmt->streams[v_idx]->time_base, true,
			       true)) {
			skip_or_error_out = "Failed to open video decoder for pre-calculation";
			cleanup_input();
			return false;
		}
		if (!venc.open(out_w, out_h, fps, chosen_gop, out_cs, out_full_range)) {
			skip_or_error_out = "Failed to open H.264 encoder for pre-calculation";
			cleanup_input();
			return false;
		}
		ram_log(LOG_INFO,
			"Pre-calculating %dx%d @ %.1ffps (%.1fs) in RAM: dec=%s -> enc=%s (GOP=%d, cap=%s)",
			out_w, out_h, fps, dur_sec, vdec.name.c_str(), venc.name.c_str(),
			chosen_gop, format_bytes(hard_ram_cap).c_str());
	}

	AVCodecContext *adec = nullptr;
	if (a_idx >= 0) {
		const AVCodec *ac = avcodec_find_decoder(fmt->streams[a_idx]->codecpar->codec_id);
		if (ac) {
			adec = avcodec_alloc_context3(ac);
			if (adec &&
			    avcodec_parameters_to_context(adec, fmt->streams[a_idx]->codecpar) >= 0 &&
			    avcodec_open2(adec, ac, nullptr) >= 0) {
				// Audio decoder ready
			} else {
				avcodec_free_context(&adec);
				a_idx = -1;
			}
		} else {
			a_idx = -1;
		}
	}

	auto pre = std::make_shared<PrecomputedMedia>();
	pre->width = out_w;
	pre->height = out_h;
	pre->gop_size = chosen_gop;
	pre->color_space_av = static_cast<int>(out_cs);
	pre->full_range = out_full_range;
	pre->encoder_used = venc.name;
	if (venc.ctx && venc.ctx->extradata && venc.ctx->extradata_size > 0) {
		pre->video_extradata.assign(venc.ctx->extradata,
					    venc.ctx->extradata + venc.ctx->extradata_size);
	}
	if (dur_sec > 0.0) {
		if (v_idx >= 0) {
			size_t est_frames = static_cast<size_t>(dur_sec * fps) + 64;
			pre->frames.reserve(est_frames);
			size_t est_blob = std::min<size_t>(
				hard_ram_cap / 2,
				static_cast<size_t>(dur_sec * ((chosen_gop == 1) ? 1.2e6 : 0.6e6)));
			try {
				pre->video_blob.reserve(est_blob);
			} catch (...) {
			}
		}
		if (a_idx >= 0) {
			size_t est_samples = static_cast<size_t>(dur_sec * PrecomputedMedia::kAudioSampleRate + 48000) *
					     PrecomputedMedia::kAudioChannels;
			try {
				pre->audio_pcm.reserve(est_samples);
			} catch (...) {
			}
		}
	}

	AVPacket *in_pkt = av_packet_alloc();
	AVPacket *enc_pkt = av_packet_alloc();
	AVFrame *dec_frame = av_frame_alloc();
	AVFrame *sw_frame = av_frame_alloc();
	AVFrame *conv_frame = av_frame_alloc();
	AVFrame *rot_frame = av_frame_alloc();

	SwsContext *sws = nullptr;
	int sws_w = 0, sws_h = 0;
	AVPixelFormat sws_src_fmt = AV_PIX_FMT_NONE;
	int sws_src_cs = -1, sws_src_range = -1;

	SwrContext *swr = nullptr;
	int swr_in_rate = 0, swr_in_ch = 0;
	AVSampleFormat swr_in_fmt = AV_SAMPLE_FMT_NONE;
	std::vector<int16_t> pcm_scratch;

	auto cleanup_all = [&]() {
		if (sws)
			sws_freeContext(sws);
		if (swr)
			swr_free(&swr);
		av_packet_free(&in_pkt);
		av_packet_free(&enc_pkt);
		av_frame_free(&dec_frame);
		av_frame_free(&sw_frame);
		av_frame_free(&conv_frame);
		av_frame_free(&rot_frame);
		if (adec)
			avcodec_free_context(&adec);
		vdec.close();
		venc.close();
		cleanup_input();
	};

	if (!in_pkt || !enc_pkt || !dec_frame || !sw_frame || !conv_frame || !rot_frame) {
		cleanup_all();
		skip_or_error_out = "Failed to allocate FFmpeg frames/packets";
		return false;
	}

	auto ensure_conv_frame = [&](int w, int h, AVPixelFormat pf) -> bool {
		if (conv_frame->data[0] && conv_frame->width == w && conv_frame->height == h &&
		    conv_frame->format == pf && av_frame_make_writable(conv_frame) >= 0) {
			return true;
		}
		av_frame_unref(conv_frame);
		conv_frame->format = pf;
		conv_frame->width = w;
		conv_frame->height = h;
		return av_frame_get_buffer(conv_frame, 32) >= 0;
	};

	auto ensure_rot_frame = [&](int w, int h, AVPixelFormat pf) -> bool {
		if (rot_frame->data[0] && rot_frame->width == w && rot_frame->height == h &&
		    rot_frame->format == pf && av_frame_make_writable(rot_frame) >= 0) {
			return true;
		}
		av_frame_unref(rot_frame);
		rot_frame->format = pf;
		rot_frame->width = w;
		rot_frame->height = h;
		return av_frame_get_buffer(rot_frame, 32) >= 0;
	};

	auto ensure_sws = [&](const AVFrame *src, int dst_w, int dst_h, AVPixelFormat dst_fmt) -> bool {
		AVPixelFormat sfmt = static_cast<AVPixelFormat>(src->format);
		int scs = sws_cs_from_av(src->colorspace, src->height);
		int srange = (src->color_range == AVCOL_RANGE_JPEG || sfmt == AV_PIX_FMT_YUVJ420P ||
			      sfmt == AV_PIX_FMT_YUVJ422P || sfmt == AV_PIX_FMT_YUVJ444P)
				     ? 1
				     : 0;
		if (sws && sws_w == src->width && sws_h == src->height && sws_src_fmt == sfmt &&
		    sws_src_cs == scs && sws_src_range == srange) {
			return true;
		}
		if (sws)
			sws_freeContext(sws);
		sws = sws_getContext(src->width, src->height, sfmt, dst_w, dst_h, dst_fmt,
				     SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
		if (!sws)
			return false;
		int dcs = sws_cs_from_av(out_cs, dst_h);
		sws_setColorspaceDetails(sws, sws_getCoefficients(scs), srange,
					 sws_getCoefficients(dcs), out_full_range ? 1 : 0, 0,
					 1 << 16, 1 << 16);
		sws_w = src->width;
		sws_h = src->height;
		sws_src_fmt = sfmt;
		sws_src_cs = scs;
		sws_src_range = srange;
		return true;
	};

	auto ensure_swr = [&](const AVFrame *af) -> bool {
		AVSampleFormat ifmt = static_cast<AVSampleFormat>(af->format);
		int ich = af->ch_layout.nb_channels;
		int irate = af->sample_rate;
		if (swr && swr_in_rate == irate && swr_in_fmt == ifmt && swr_in_ch == ich)
			return true;
		if (swr)
			swr_free(&swr);
		AVChannelLayout out_lay, in_lay;
		av_channel_layout_default(&out_lay, PrecomputedMedia::kAudioChannels);
		if (af->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC && ich > 0)
			av_channel_layout_copy(&in_lay, &af->ch_layout);
		else
			av_channel_layout_default(&in_lay, std::max(1, ich));
		int r = swr_alloc_set_opts2(&swr, &out_lay, AV_SAMPLE_FMT_S16,
					    PrecomputedMedia::kAudioSampleRate, &in_lay, ifmt,
					    irate, 0, nullptr);
		av_channel_layout_uninit(&out_lay);
		av_channel_layout_uninit(&in_lay);
		if (r < 0 || !swr || swr_init(swr) < 0) {
			swr_free(&swr);
			return false;
		}
		swr_in_rate = irate;
		swr_in_fmt = ifmt;
		swr_in_ch = ich;
		return true;
	};

	bool ram_cap_hit = false;
	bool encode_failed = false;
	int64_t last_enc_pts_us = -1;
	int64_t last_video_media_ns = 0;
	uint64_t sent_video_frames = 0;
	uint64_t encoded_video_frames = 0;
	auto start_time = std::chrono::steady_clock::now();
	auto last_prog_time = start_time - std::chrono::seconds(1);

	auto report_progress = [&](int64_t media_ns, bool force) {
		if (!progress_cb)
			return;
		auto now = std::chrono::steady_clock::now();
		if (!force && (now - last_prog_time) < std::chrono::milliseconds(150))
			return;
		last_prog_time = now;
		double pct = 0.0;
		if (dur_sec > 0.0)
			pct = std::clamp((static_cast<double>(media_ns) / 1e9) / dur_sec * 100.0,
					 0.0, 99.5);
		double elapsed = std::max(
			0.05,
			std::chrono::duration<double>(now - start_time).count());
		double cur_fps = static_cast<double>(encoded_video_frames) / elapsed;
		size_t used = pre->memory_bytes();

		char buf[220];
		if (encoded_video_frames > 10) {
			std::snprintf(buf, sizeof(buf),
				      "Pre-calculating in RAM: %.0f%% (%s @ %.0f fps)",
				      pct, format_bytes(used).c_str(), cur_fps);
		} else {
			std::snprintf(buf, sizeof(buf),
				      "Pre-calculating in RAM: %.0f%% (%s)",
				      pct, format_bytes(used).c_str());
		}
		PrecomputeProgress pp;
		pp.percent = pct;
		pp.bytes_used = used;
		pp.fps = cur_fps;
		pp.status_text = buf;
		progress_cb(pp);
	};

	auto drain_encoder = [&]() -> bool {
		while (true) {
			av_packet_unref(enc_pkt);
			int r = avcodec_receive_packet(venc.ctx, enc_pkt);
			if (r == AVERROR(EAGAIN) || r == AVERROR_EOF)
				return true;
			if (r < 0) {
				encode_failed = true;
				skip_or_error_out = "Encoder receive failed: " + av_err_str(r);
				return false;
			}
			if (enc_pkt->size <= 0)
				continue;

			size_t cur_mem = pre->memory_bytes();
			if (cur_mem + static_cast<size_t>(enc_pkt->size) + sizeof(PrecomputedVideoFrame) >
			    hard_ram_cap) {
				ram_cap_hit = true;
				skip_or_error_out = "Pre-calculated RAM cap reached";
				return false;
			}

			PrecomputedVideoFrame meta;
			int64_t pts_us = (enc_pkt->pts != AV_NOPTS_VALUE) ? enc_pkt->pts : 0;
			meta.pts_ns = std::max<int64_t>(0, pts_us * 1000LL);
			if (!pre->frames.empty() && meta.pts_ns < pre->frames.back().pts_ns)
				meta.pts_ns = pre->frames.back().pts_ns;
			meta.offset = static_cast<uint64_t>(pre->video_blob.size());
			meta.size = static_cast<uint32_t>(enc_pkt->size);
			meta.is_keyframe = (chosen_gop <= 1) ||
					   pre->frames.empty() ||
					   ((enc_pkt->flags & AV_PKT_FLAG_KEY) != 0);

			try {
				pre->video_blob.insert(pre->video_blob.end(), enc_pkt->data,
						       enc_pkt->data + enc_pkt->size);
				pre->frames.push_back(meta);
			} catch (...) {
				ram_cap_hit = true;
				skip_or_error_out = "Out of RAM during video pre-calculation";
				return false;
			}
			++encoded_video_frames;
			last_video_media_ns = std::max(last_video_media_ns, meta.pts_ns);
			report_progress(meta.pts_ns, false);
		}
	};

	auto encode_decoded_video = [&](AVFrame *vf) -> bool {
		AVFrame *src = vf;
		if (vdec.is_hw_frames && vf->format == vdec.hw_pix_fmt) {
			av_frame_unref(sw_frame);
			if (av_hwframe_transfer_data(sw_frame, vf, 0) < 0) {
				encode_failed = true;
				skip_or_error_out = "Hardware frame transfer failed";
				return false;
			}
			sw_frame->pts = vf->pts;
			sw_frame->best_effort_timestamp = vf->best_effort_timestamp;
			sw_frame->colorspace = vf->colorspace;
			sw_frame->color_range = vf->color_range;
			src = sw_frame;
		}

		int64_t raw_pts = (vf->best_effort_timestamp != AV_NOPTS_VALUE)
					  ? vf->best_effort_timestamp
					  : vf->pts;
		int64_t media_ns = compute_media_ns(raw_pts, fmt->streams[v_idx]->time_base);

		const int target_unrot_w =
			(rotation_cw_deg == 90 || rotation_cw_deg == 270) ? out_h : out_w;
		const int target_unrot_h =
			(rotation_cw_deg == 90 || rotation_cw_deg == 270) ? out_w : out_h;

		AVFrame *ready = src;
		if (src->format != venc.pix_fmt || src->width != target_unrot_w ||
		    src->height != target_unrot_h) {
			if (!ensure_sws(src, target_unrot_w, target_unrot_h, venc.pix_fmt) ||
			    !ensure_conv_frame(target_unrot_w, target_unrot_h, venc.pix_fmt)) {
				encode_failed = true;
				skip_or_error_out = "Color conversion failed during pre-calculation";
				return false;
			}
			sws_scale(sws, src->data, src->linesize, 0, src->height, conv_frame->data,
				  conv_frame->linesize);
			ready = conv_frame;
		}

		if (rotation_cw_deg != 0) {
			if (!ensure_rot_frame(out_w, out_h, venc.pix_fmt)) {
				encode_failed = true;
				skip_or_error_out = "Rotation buffer alloc failed";
				return false;
			}
			rotate_plane_u8(ready->data[0], ready->linesize[0], rot_frame->data[0],
					rot_frame->linesize[0], ready->width, ready->height,
					rotation_cw_deg);
			int cw = (ready->width + 1) / 2;
			int ch = (ready->height + 1) / 2;
			if (venc.pix_fmt == AV_PIX_FMT_NV12) {
				rotate_nv12_uv(ready->data[1], ready->linesize[1],
					       rot_frame->data[1], rot_frame->linesize[1], cw, ch,
					       rotation_cw_deg);
			} else {
				rotate_plane_u8(ready->data[1], ready->linesize[1],
						rot_frame->data[1], rot_frame->linesize[1], cw, ch,
						rotation_cw_deg);
				rotate_plane_u8(ready->data[2], ready->linesize[2],
						rot_frame->data[2], rot_frame->linesize[2], cw, ch,
						rotation_cw_deg);
			}
			ready = rot_frame;
		}

		int64_t pts_us = media_ns / 1000LL;
		if (pts_us <= last_enc_pts_us)
			pts_us = last_enc_pts_us + 1;
		last_enc_pts_us = pts_us;
		ready->pts = pts_us;
		ready->pict_type =
			((chosen_gop <= 1) || ((sent_video_frames % chosen_gop) == 0))
				? AV_PICTURE_TYPE_I
				: AV_PICTURE_TYPE_NONE;
		++sent_video_frames;

		int sret = avcodec_send_frame(venc.ctx, ready);
		if (sret < 0) {
			encode_failed = true;
			skip_or_error_out = "Encoder send_frame failed: " + av_err_str(sret);
			return false;
		}
		return drain_encoder();
	};

	auto handle_decoded_audio = [&](AVFrame *af) -> bool {
		if (!ensure_swr(af))
			return true;

		int64_t raw_pts = (af->best_effort_timestamp != AV_NOPTS_VALUE)
					  ? af->best_effort_timestamp
					  : af->pts;
		int64_t media_ns = compute_media_ns(raw_pts, fmt->streams[a_idx]->time_base);

		int64_t expected_frames = av_rescale_q(
			media_ns, AVRational{1, 1000000000},
			AVRational{1, PrecomputedMedia::kAudioSampleRate});
		size_t cur_frames = pre->audio_pcm.size() / PrecomputedMedia::kAudioChannels;

		// Align audio timeline to media_ns=0 (initial offset or mid-stream >50ms silence gap)
		if (expected_frames > static_cast<int64_t>(cur_frames)) {
			int64_t gap = expected_frames - static_cast<int64_t>(cur_frames);
			bool is_initial = (cur_frames == 0 && gap < PrecomputedMedia::kAudioSampleRate * 10);
			bool is_real_gap = (cur_frames > 0 && gap > PrecomputedMedia::kAudioSampleRate / 20 &&
					    gap < PrecomputedMedia::kAudioSampleRate * 10);
			if (is_initial || is_real_gap) {
				size_t pad_samples = static_cast<size_t>(gap) * PrecomputedMedia::kAudioChannels;
				if (pre->memory_bytes() + pad_samples * sizeof(int16_t) <= hard_ram_cap) {
					try {
						pre->audio_pcm.resize(pre->audio_pcm.size() + pad_samples, 0);
					} catch (...) {
						ram_cap_hit = true;
						return false;
					}
				}
			}
		}

		int max_out = swr_get_out_samples(swr, af->nb_samples) + 64;
		if (max_out <= 0)
			return true;
		size_t needed = static_cast<size_t>(max_out) * PrecomputedMedia::kAudioChannels;
		if (pcm_scratch.size() < needed)
			pcm_scratch.resize(needed);

		uint8_t *out_ptr[1] = {reinterpret_cast<uint8_t *>(pcm_scratch.data())};
		int conv = swr_convert(swr, out_ptr, max_out,
				       const_cast<const uint8_t **>(af->extended_data),
				       af->nb_samples);
		if (conv <= 0)
			return true;

		size_t add_samples = static_cast<size_t>(conv) * PrecomputedMedia::kAudioChannels;
		if (pre->memory_bytes() + add_samples * sizeof(int16_t) > hard_ram_cap) {
			ram_cap_hit = true;
			skip_or_error_out = "Pre-calculated RAM cap reached";
			return false;
		}
		try {
			pre->audio_pcm.insert(pre->audio_pcm.end(), pcm_scratch.begin(),
					      pcm_scratch.begin() + add_samples);
		} catch (...) {
			ram_cap_hit = true;
			skip_or_error_out = "Out of RAM while buffering PCM audio";
			return false;
		}
		pre->has_audio = true;
		if (v_idx < 0)
			report_progress(media_ns, false);
		return true;
	};

	bool hw_decode_fallback_tried = false;
	bool got_first_video_frame = false;

	auto retry_from_start_with_sw_decoder = [&]() -> bool {
		if (hw_decode_fallback_tried || (!vdec.is_cuvid && !vdec.is_hw_frames))
			return false;
		hw_decode_fallback_tried = true;
		ram_log(LOG_INFO, "Hardware decoder '%s' unavailable for this stream; falling back to CPU decoder",
			vdec.name.c_str());

		if (!vdec.open(fmt->streams[v_idx]->codecpar, fmt->streams[v_idx]->time_base, false,
			       false))
			return false;
		if (adec)
			avcodec_flush_buffers(adec);
		if (swr)
			swr_init(swr);
		avformat_seek_file(fmt, -1, INT64_MIN, 0, INT64_MAX, AVSEEK_FLAG_BACKWARD);
		pre->video_blob.clear();
		pre->frames.clear();
		pre->audio_pcm.clear();
		pre->has_audio = false;
		sent_video_frames = 0;
		encoded_video_frames = 0;
		last_enc_pts_us = -1;
		encode_failed = false;
		return true;
	};

	report_progress(0, true);

	while (true) {
		if (cancel_flag.load(std::memory_order_relaxed)) {
			was_cancelled_out = true;
			skip_or_error_out = "Cancelled";
			cleanup_all();
			return false;
		}

		av_packet_unref(in_pkt);
		int rret = av_read_frame(fmt, in_pkt);
		if (rret < 0)
			break;

		if (in_pkt->stream_index == v_idx && vdec.ctx && venc.ctx) {
			int sret = avcodec_send_packet(vdec.ctx, in_pkt);
			if (sret < 0 && sret != AVERROR(EAGAIN) && !got_first_video_frame &&
			    retry_from_start_with_sw_decoder()) {
				continue;
			}
			if (sret >= 0 || sret == AVERROR(EAGAIN)) {
				while (avcodec_receive_frame(vdec.ctx, dec_frame) == 0) {
					got_first_video_frame = true;
					bool ok = encode_decoded_video(dec_frame);
					av_frame_unref(dec_frame);
					if (!ok)
						break;
				}
			}
			if (ram_cap_hit || encode_failed)
				break;
		} else if (in_pkt->stream_index == a_idx && adec) {
			int sret = avcodec_send_packet(adec, in_pkt);
			if (sret >= 0 || sret == AVERROR(EAGAIN)) {
				while (avcodec_receive_frame(adec, dec_frame) == 0) {
					bool ok = handle_decoded_audio(dec_frame);
					av_frame_unref(dec_frame);
					if (!ok)
						break;
				}
			}
			if (ram_cap_hit)
				break;
		}
	}

	// Flush decoders and encoder cleanly
	if (!ram_cap_hit && !encode_failed && !cancel_flag.load(std::memory_order_relaxed)) {
		if (v_idx >= 0 && vdec.ctx && venc.ctx) {
			avcodec_send_packet(vdec.ctx, nullptr);
			while (avcodec_receive_frame(vdec.ctx, dec_frame) == 0) {
				bool ok = encode_decoded_video(dec_frame);
				av_frame_unref(dec_frame);
				if (!ok || cancel_flag.load(std::memory_order_relaxed))
					break;
			}
			if (!ram_cap_hit && !encode_failed && !cancel_flag.load(std::memory_order_relaxed)) {
				avcodec_send_frame(venc.ctx, nullptr);
				drain_encoder();
			}
		}
		if (a_idx >= 0 && adec && !ram_cap_hit && !cancel_flag.load(std::memory_order_relaxed)) {
			avcodec_send_packet(adec, nullptr);
			while (avcodec_receive_frame(adec, dec_frame) == 0) {
				bool ok = handle_decoded_audio(dec_frame);
				av_frame_unref(dec_frame);
				if (!ok)
					break;
			}
			// Flush remaining SwrContext delay samples
			if (swr && !ram_cap_hit) {
				int rem_out = swr_get_out_samples(swr, 0) + 64;
				if (rem_out > 0) {
					size_t needed = static_cast<size_t>(rem_out) *
							PrecomputedMedia::kAudioChannels;
					if (pcm_scratch.size() < needed)
						pcm_scratch.resize(needed);
					uint8_t *out_ptr[1] = {
						reinterpret_cast<uint8_t *>(pcm_scratch.data())};
					int flushed = swr_convert(swr, out_ptr, rem_out, nullptr, 0);
					if (flushed > 0) {
						size_t add_s = static_cast<size_t>(flushed) *
							       PrecomputedMedia::kAudioChannels;
						if (pre->memory_bytes() + add_s * sizeof(int16_t) <=
						    hard_ram_cap) {
							pre->audio_pcm.insert(
								pre->audio_pcm.end(),
								pcm_scratch.begin(),
								pcm_scratch.begin() + add_s);
							pre->has_audio = true;
						}
					}
				}
			}
		}
	}

	cleanup_all();

	if (cancel_flag.load(std::memory_order_relaxed)) {
		was_cancelled_out = true;
		skip_or_error_out = "Cancelled";
		return false;
	}
	if (ram_cap_hit || encode_failed || pre->empty()) {
		ram_log(LOG_WARNING, "RAM pre-calculation bypassed (%s); using compressed RAM stream",
			skip_or_error_out.c_str());
		return false;
	}

	// Shrink vectors to exact footprint so zero excess heap capacity lingers in RAM
	pre->video_blob.shrink_to_fit();
	pre->frames.shrink_to_fit();
	pre->audio_pcm.shrink_to_fit();

	int64_t final_dur_ns = last_video_media_ns;
	if (pre->has_audio) {
		int64_t audio_dur_ns =
			av_rescale_q(static_cast<int64_t>(pre->audio_pcm.size() /
							  PrecomputedMedia::kAudioChannels),
				     AVRational{1, PrecomputedMedia::kAudioSampleRate},
				     AVRational{1, 1000000000});
		final_dur_ns = std::max(final_dur_ns, audio_dur_ns);
	}
	if (final_dur_ns <= 0 && dur_sec > 0.0)
		final_dur_ns = static_cast<int64_t>(dur_sec * 1e9);
	pre->duration_ns = final_dur_ns;

	double total_elapsed = std::max(
		0.01,
		std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count());
	ram_log(LOG_INFO,
		"Pre-calculated in RAM: %zu frames (GOP=%d, %s) + %s PCM in %.2fs (%.0f fps) — total %s",
		pre->frames.size(), pre->gop_size, pre->encoder_used.c_str(),
		format_bytes(pre->audio_pcm.size() * sizeof(int16_t)).c_str(), total_elapsed,
		static_cast<double>(pre->frames.size()) / total_elapsed,
		format_bytes(pre->memory_bytes()).c_str());

	// Swap in pre-calculated buffer and immediately free raw downloaded bytes!
	std::vector<uint8_t>().swap(buffer.bytes);
	buffer.precomputed = std::move(pre);
	buffer.container_hint = "precomputed";

	if (buffer.precomputed->width > 0 && buffer.precomputed->height > 0) {
		meta_inout.width = buffer.precomputed->width;
		meta_inout.height = buffer.precomputed->height;
	}
	if (buffer.precomputed->duration_ns > 0)
		meta_inout.duration_sec = static_cast<double>(buffer.precomputed->duration_ns) / 1e9;
	if (buffer.precomputed->has_video())
		meta_inout.video_codec = "h264 (RAM All-Key)";
	if (buffer.precomputed->has_audio)
		meta_inout.audio_codec = "pcm_48k";

	return true;
}

} // namespace ramreact
