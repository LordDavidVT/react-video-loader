#include "ram-remuxer.hpp"
#include "plugin-support.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <limits>

namespace fs = std::filesystem;

namespace ramreact {
namespace {

constexpr size_t kMaxMemorySinkBytes = 16ULL * 1024ULL * 1024ULL * 1024ULL; // 16 GB hard safety cap

std::string av_err_str(int errnum)
{
	char buf[AV_ERROR_MAX_STRING_SIZE] = {};
	av_strerror(errnum, buf, sizeof(buf));
	return std::string(buf);
}

struct MemoryReadCursor {
	const uint8_t *data = nullptr;
	int64_t size = 0;
	int64_t pos = 0;
};

int mem_read_packet(void *opaque, uint8_t *buf, int buf_size)
{
	auto *c = static_cast<MemoryReadCursor *>(opaque);
	if (!c || buf_size <= 0 || c->pos < 0 || c->pos >= c->size)
		return AVERROR_EOF;
	int64_t remaining = c->size - c->pos;
	int to_read = static_cast<int>(std::min<int64_t>(buf_size, remaining));
	if (to_read <= 0)
		return AVERROR_EOF;
	std::memcpy(buf, c->data + c->pos, static_cast<size_t>(to_read));
	c->pos += to_read;
	return to_read;
}

int64_t mem_read_seek(void *opaque, int64_t offset, int whence)
{
	auto *c = static_cast<MemoryReadCursor *>(opaque);
	if (!c)
		return AVERROR(EINVAL);
	if (whence == AVSEEK_SIZE)
		return c->size;

	int base_whence = whence & ~AVSEEK_FORCE;
	int64_t new_pos = 0;
	switch (base_whence) {
	case SEEK_SET:
		new_pos = offset;
		break;
	case SEEK_CUR:
		new_pos = c->pos + offset;
		break;
	case SEEK_END:
		new_pos = c->size + offset;
		break;
	default:
		return AVERROR(EINVAL);
	}

	if (new_pos < 0 || new_pos > c->size)
		return AVERROR(EINVAL);
	c->pos = new_pos;
	return c->pos;
}

struct MemoryWriteSink {
	std::vector<uint8_t> bytes;
	int64_t pos = 0;
	bool oom_or_overflow = false;
};

#if LIBAVFORMAT_VERSION_MAJOR >= 61
using AvioWriteBuf = const uint8_t *;
#else
using AvioWriteBuf = uint8_t *;
#endif

int mem_write_packet(void *opaque, AvioWriteBuf buf, int buf_size)
{
	if (buf_size <= 0)
		return 0;
	auto *s = static_cast<MemoryWriteSink *>(opaque);
	if (!s || s->pos < 0)
		return AVERROR(EINVAL);

	uint64_t pos_u = static_cast<uint64_t>(s->pos);
	uint64_t add_u = static_cast<uint64_t>(buf_size);
	if (pos_u > kMaxMemorySinkBytes || add_u > kMaxMemorySinkBytes - pos_u) {
		s->oom_or_overflow = true;
		return AVERROR(ENOMEM);
	}

	size_t end_pos = static_cast<size_t>(pos_u + add_u);
	try {
		if (end_pos > s->bytes.size())
			s->bytes.resize(end_pos);
	} catch (...) {
		s->oom_or_overflow = true;
		return AVERROR(ENOMEM);
	}
	std::memcpy(s->bytes.data() + static_cast<size_t>(pos_u), buf, static_cast<size_t>(buf_size));
	s->pos += buf_size;
	return buf_size;
}

int64_t mem_write_seek(void *opaque, int64_t offset, int whence)
{
	auto *s = static_cast<MemoryWriteSink *>(opaque);
	if (!s)
		return AVERROR(EINVAL);
	if (whence == AVSEEK_SIZE)
		return static_cast<int64_t>(s->bytes.size());

	int base_whence = whence & ~AVSEEK_FORCE;
	int64_t new_pos = 0;
	switch (base_whence) {
	case SEEK_SET:
		new_pos = offset;
		break;
	case SEEK_CUR:
		new_pos = s->pos + offset;
		break;
	case SEEK_END:
		new_pos = static_cast<int64_t>(s->bytes.size()) + offset;
		break;
	default:
		return AVERROR(EINVAL);
	}

	if (new_pos < 0 || static_cast<uint64_t>(new_pos) > kMaxMemorySinkBytes)
		return AVERROR(EINVAL);
	try {
		if (static_cast<size_t>(new_pos) > s->bytes.size())
			s->bytes.resize(static_cast<size_t>(new_pos), 0);
	} catch (...) {
		s->oom_or_overflow = true;
		return AVERROR(ENOMEM);
	}
	s->pos = new_pos;
	return s->pos;
}

struct InputHandle {
	MemoryReadCursor cursor;
	AVIOContext *avio = nullptr;
	AVFormatContext *fmt = nullptr;

	~InputHandle() { close(); }

	void close()
	{
		if (fmt) {
			avformat_close_input(&fmt);
		}
		if (avio) {
			av_freep(&avio->buffer);
			avio_context_free(&avio);
		}
	}

	bool open(const std::vector<uint8_t> &bytes, std::string &err)
	{
		if (bytes.empty()) {
			err = "Input buffer is empty";
			return false;
		}
		cursor.data = bytes.data();
		cursor.size = static_cast<int64_t>(bytes.size());
		cursor.pos = 0;

		constexpr int kIoBufSize = 64 * 1024;
		auto *io_buf = static_cast<uint8_t *>(av_malloc(kIoBufSize));
		if (!io_buf) {
			err = "Out of memory allocating AVIO buffer";
			return false;
		}

		avio = avio_alloc_context(io_buf, kIoBufSize, 0, &cursor,
					  &mem_read_packet, nullptr, &mem_read_seek);
		if (!avio) {
			av_free(io_buf);
			err = "Failed to create AVIOContext";
			return false;
		}
		avio->seekable = AVIO_SEEKABLE_NORMAL;

		fmt = avformat_alloc_context();
		if (!fmt) {
			err = "Failed to allocate AVFormatContext";
			return false;
		}
		fmt->pb = avio;
		fmt->flags |= AVFMT_FLAG_CUSTOM_IO;

		int ret = avformat_open_input(&fmt, nullptr, nullptr, nullptr);
		if (ret < 0) {
			err = "avformat_open_input failed: " + av_err_str(ret);
			return false;
		}
		ret = avformat_find_stream_info(fmt, nullptr);
		if (ret < 0) {
			err = "avformat_find_stream_info failed: " + av_err_str(ret);
			return false;
		}
		return true;
	}

	bool open_file(const std::string &utf8_path, std::string &err)
	{
		if (utf8_path.empty()) {
			err = "Input file path is empty";
			return false;
		}
		int ret = avformat_open_input(&fmt, utf8_path.c_str(), nullptr, nullptr);
		if (ret < 0) {
			err = "avformat_open_input failed: " + av_err_str(ret);
			return false;
		}
		ret = avformat_find_stream_info(fmt, nullptr);
		if (ret < 0) {
			err = "avformat_find_stream_info failed: " + av_err_str(ret);
			return false;
		}
		return true;
	}
};

struct OutputHandle {
	MemoryWriteSink sink;
	AVIOContext *avio = nullptr;
	AVFormatContext *fmt = nullptr;
	bool owns_file_pb = false;

	~OutputHandle() { close(); }

	void close()
	{
		if (fmt) {
			if (owns_file_pb && fmt->pb) {
				avio_closep(&fmt->pb);
			} else {
				fmt->pb = nullptr;
			}
			avformat_free_context(fmt);
			fmt = nullptr;
		}
		if (avio) {
			av_freep(&avio->buffer);
			avio_context_free(&avio);
		}
		owns_file_pb = false;
	}

	bool open_matroska_file(const std::string &utf8_path, std::string &err)
	{
		int ret = avformat_alloc_output_context2(&fmt, nullptr, "matroska",
							 utf8_path.c_str());
		if (ret < 0 || !fmt) {
			err = "Failed to allocate Matroska file output context: " + av_err_str(ret);
			return false;
		}
		ret = avio_open(&fmt->pb, utf8_path.c_str(), AVIO_FLAG_WRITE);
		if (ret < 0) {
			err = "avio_open failed: " + av_err_str(ret);
			return false;
		}
		owns_file_pb = true;
		return true;
	}

	bool open_matroska(size_t reserve_bytes, std::string &err)
	{
		if (reserve_bytes > 0 && reserve_bytes <= kMaxMemorySinkBytes) {
			try {
				sink.bytes.reserve(reserve_bytes);
			} catch (...) {
				err = "Out of memory reserving Matroska RAM buffer";
				return false;
			}
		}

		int ret = avformat_alloc_output_context2(&fmt, nullptr, "matroska", nullptr);
		if (ret < 0 || !fmt) {
			err = "Failed to allocate Matroska output context: " + av_err_str(ret);
			return false;
		}

		constexpr int kIoBufSize = 64 * 1024;
		auto *io_buf = static_cast<uint8_t *>(av_malloc(kIoBufSize));
		if (!io_buf) {
			err = "Out of memory allocating output AVIO buffer";
			return false;
		}

		avio = avio_alloc_context(io_buf, kIoBufSize, 1, &sink, nullptr,
					  &mem_write_packet, &mem_write_seek);
		if (!avio) {
			av_free(io_buf);
			err = "Failed to create output AVIOContext";
			return false;
		}
		avio->seekable = AVIO_SEEKABLE_NORMAL;
		fmt->pb = avio;
		fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
		return true;
	}

	bool has_io_error(std::string &err) const
	{
		if (sink.oom_or_overflow) {
			err = "Out of memory while writing Matroska RAM buffer";
			return true;
		}
		if (fmt && fmt->pb && fmt->pb->error < 0) {
			err = "Output I/O write error: " + av_err_str(fmt->pb->error);
			return true;
		}
		return false;
	}
};

void fill_probe_from_fmt(AVFormatContext *fmt, ProbeResult &res)
{
	res.ok = true;
	if (fmt->iformat && fmt->iformat->name)
		res.format_name = fmt->iformat->name;
	if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
		res.duration_sec = static_cast<double>(fmt->duration) / AV_TIME_BASE;

	int v_idx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	if (v_idx >= 0) {
		res.has_video = true;
		AVStream *st = fmt->streams[v_idx];
		res.width = st->codecpar->width;
		res.height = st->codecpar->height;
		const char *cname = avcodec_get_name(st->codecpar->codec_id);
		if (cname)
			res.video_codec = cname;
		if (res.duration_sec <= 0.0 && st->duration != AV_NOPTS_VALUE && st->duration > 0)
			res.duration_sec = static_cast<double>(st->duration) * av_q2d(st->time_base);
	}

	int a_idx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
	if (a_idx >= 0) {
		res.has_audio = true;
		AVStream *st = fmt->streams[a_idx];
		const char *cname = avcodec_get_name(st->codecpar->codec_id);
		if (cname)
			res.audio_codec = cname;
		if (res.duration_sec <= 0.0 && st->duration != AV_NOPTS_VALUE && st->duration > 0)
			res.duration_sec = static_cast<double>(st->duration) * av_q2d(st->time_base);
	}
}

void merge_probe_into_meta(const ProbeResult &p, VideoMetadata &meta)
{
	if (p.duration_sec > 0.0)
		meta.duration_sec = p.duration_sec;
	if (p.width > 0)
		meta.width = p.width;
	if (p.height > 0)
		meta.height = p.height;
	if (!p.video_codec.empty())
		meta.video_codec = p.video_codec;
	if (!p.audio_codec.empty())
		meta.audio_codec = p.audio_codec;
}

bool copy_stream_config(AVFormatContext *out_fmt, AVStream *in_st, AVStream *&out_st,
			std::string &error_out)
{
	out_st = avformat_new_stream(out_fmt, nullptr);
	if (!out_st) {
		error_out = "Failed to allocate output stream";
		return false;
	}
	int ret = avcodec_parameters_copy(out_st->codecpar, in_st->codecpar);
	if (ret < 0) {
		error_out = "avcodec_parameters_copy failed: " + av_err_str(ret);
		return false;
	}
	out_st->codecpar->codec_tag = 0;
	out_st->time_base = in_st->time_base;
	out_st->avg_frame_rate = in_st->avg_frame_rate;
	out_st->r_frame_rate = in_st->r_frame_rate;
	out_st->disposition = in_st->disposition;
	if (in_st->metadata)
		av_dict_copy(&out_st->metadata, in_st->metadata, 0);
	return true;
}

// Normalize and rescale packet timestamps cleanly from in_st->time_base to out_st->time_base.
// Handles missing PTS/DTS AFTER rescaling so fallback values are always in out_st->time_base.
void normalize_and_rescale_packet(AVPacket *pkt, const AVStream *in_st, const AVStream *out_st,
				  int64_t &last_dts)
{
	if (pkt->dts == AV_NOPTS_VALUE && pkt->pts != AV_NOPTS_VALUE)
		pkt->dts = pkt->pts;
	else if (pkt->pts == AV_NOPTS_VALUE && pkt->dts != AV_NOPTS_VALUE)
		pkt->pts = pkt->dts;

	const bool had_ts = (pkt->dts != AV_NOPTS_VALUE);
	if (had_ts) {
		av_packet_rescale_ts(pkt, in_st->time_base, out_st->time_base);
	} else {
		if (pkt->duration > 0)
			pkt->duration = av_rescale_q(pkt->duration, in_st->time_base, out_st->time_base);
		pkt->dts = (last_dts == AV_NOPTS_VALUE) ? 0 : (last_dts + 1);
		pkt->pts = pkt->dts;
	}

	if (last_dts != AV_NOPTS_VALUE && pkt->dts <= last_dts) {
		int64_t diff = (last_dts + 1) - pkt->dts;
		pkt->dts += diff;
		if (pkt->pts != AV_NOPTS_VALUE && pkt->pts < pkt->dts)
			pkt->pts = pkt->dts;
	}
	if (pkt->pts == AV_NOPTS_VALUE || pkt->pts < pkt->dts)
		pkt->pts = pkt->dts;

	last_dts = pkt->dts;
	pkt->stream_index = out_st->index;
	pkt->pos = -1;
}

bool is_fatal_write_error(int wret, const OutputHandle &out)
{
	if (out.sink.oom_or_overflow)
		return true;
	if (out.fmt && out.fmt->pb && out.fmt->pb->error < 0)
		return true;
	return wret == AVERROR(ENOMEM) || wret == AVERROR(ENOSPC) || wret == AVERROR(EIO);
}

bool remux_single_streams(AVFormatContext *in_fmt, OutputHandle &out, std::string &error_out)
{
	int v_idx = av_find_best_stream(in_fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	int a_idx = av_find_best_stream(in_fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
	if (v_idx < 0 && a_idx < 0) {
		error_out = "No playable video or audio streams found";
		return false;
	}

	std::vector<int> stream_map(in_fmt->nb_streams, -1);
	std::vector<int64_t> last_dts(in_fmt->nb_streams, AV_NOPTS_VALUE);

	auto add_stream = [&](int src_idx) -> bool {
		if (src_idx < 0)
			return true;
		AVStream *out_st = nullptr;
		if (!copy_stream_config(out.fmt, in_fmt->streams[src_idx], out_st, error_out))
			return false;
		stream_map[src_idx] = out_st->index;
		return true;
	};

	if (!add_stream(v_idx) || !add_stream(a_idx))
		return false;

	int ret = avformat_write_header(out.fmt, nullptr);
	if (ret < 0) {
		error_out = "avformat_write_header failed: " + av_err_str(ret);
		return false;
	}

	AVPacket *pkt = av_packet_alloc();
	if (!pkt) {
		error_out = "Failed to allocate AVPacket";
		return false;
	}

	uint64_t written_packets = 0;
	int consecutive_errors = 0;
	bool aborted = false;

	while (av_read_frame(in_fmt, pkt) >= 0) {
		int src_idx = pkt->stream_index;
		if (src_idx < 0 || src_idx >= static_cast<int>(stream_map.size()) ||
		    stream_map[src_idx] < 0) {
			av_packet_unref(pkt);
			continue;
		}

		AVStream *in_st = in_fmt->streams[src_idx];
		AVStream *out_st = out.fmt->streams[stream_map[src_idx]];
		normalize_and_rescale_packet(pkt, in_st, out_st, last_dts[src_idx]);

		ret = av_interleaved_write_frame(out.fmt, pkt);
		av_packet_unref(pkt);
		if (ret < 0) {
			if (is_fatal_write_error(ret, out) || ++consecutive_errors >= 32) {
				if (!out.has_io_error(error_out))
					error_out = "Remux write failed: " + av_err_str(ret);
				aborted = true;
				break;
			}
			ram_log(LOG_WARNING, "Remux single packet write warning: %s",
				av_err_str(ret).c_str());
		} else {
			consecutive_errors = 0;
			++written_packets;
		}
	}

	av_packet_free(&pkt);

	if (aborted)
		return false;
	if (written_packets == 0) {
		error_out = "No valid media packets found while remuxing";
		return false;
	}

	ret = av_write_trailer(out.fmt);
	if (ret < 0) {
		error_out = "av_write_trailer failed: " + av_err_str(ret);
		return false;
	}
	if (out.avio)
		avio_flush(out.avio);
	if (out.has_io_error(error_out))
		return false;

	return true;
}

bool remux_dual_streams(AVFormatContext *v_fmt, AVFormatContext *a_fmt, OutputHandle &out,
			std::string &error_out)
{
	int v_src_idx = av_find_best_stream(v_fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	int a_src_idx = av_find_best_stream(a_fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
	if (v_src_idx < 0) {
		error_out = "No video stream found in video track";
		return false;
	}
	if (a_src_idx < 0) {
		error_out = "No audio stream found in audio track";
		return false;
	}

	AVStream *v_in_st = v_fmt->streams[v_src_idx];
	AVStream *a_in_st = a_fmt->streams[a_src_idx];
	AVStream *v_out_st = nullptr;
	AVStream *a_out_st = nullptr;
	if (!copy_stream_config(out.fmt, v_in_st, v_out_st, error_out) ||
	    !copy_stream_config(out.fmt, a_in_st, a_out_st, error_out)) {
		return false;
	}

	int ret = avformat_write_header(out.fmt, nullptr);
	if (ret < 0) {
		error_out = "avformat_write_header failed: " + av_err_str(ret);
		return false;
	}

	AVPacket *v_pkt = av_packet_alloc();
	AVPacket *a_pkt = av_packet_alloc();
	if (!v_pkt || !a_pkt) {
		av_packet_free(&v_pkt);
		av_packet_free(&a_pkt);
		error_out = "Failed to allocate AVPackets";
		return false;
	}

	auto read_next_for_stream = [](AVFormatContext *fmt, int wanted_idx, AVPacket *pkt) -> bool {
		while (true) {
			av_packet_unref(pkt);
			if (av_read_frame(fmt, pkt) < 0)
				return false;
			if (pkt->stream_index == wanted_idx)
				return true;
		}
	};

	auto pkt_time_sec = [](const AVPacket *pkt, AVRational tb) -> double {
		int64_t ts = (pkt->dts != AV_NOPTS_VALUE) ? pkt->dts : pkt->pts;
		if (ts == AV_NOPTS_VALUE)
			return 0.0;
		return static_cast<double>(ts) * av_q2d(tb);
	};

	bool has_v = read_next_for_stream(v_fmt, v_src_idx, v_pkt);
	bool has_a = read_next_for_stream(a_fmt, a_src_idx, a_pkt);

	int64_t v_last_dts = AV_NOPTS_VALUE;
	int64_t a_last_dts = AV_NOPTS_VALUE;
	uint64_t written_packets = 0;
	int consecutive_errors = 0;
	bool aborted = false;

	auto write_one = [&](AVPacket *pkt, const AVStream *in_st, const AVStream *out_st,
			     int64_t &last_dts) -> bool {
		normalize_and_rescale_packet(pkt, in_st, out_st, last_dts);
		int wret = av_interleaved_write_frame(out.fmt, pkt);
		av_packet_unref(pkt);
		if (wret < 0) {
			if (is_fatal_write_error(wret, out) || ++consecutive_errors >= 32) {
				if (!out.has_io_error(error_out))
					error_out = "Dual remux write failed: " + av_err_str(wret);
				return false;
			}
			ram_log(LOG_WARNING, "Dual remux write packet warning: %s",
				av_err_str(wret).c_str());
		} else {
			consecutive_errors = 0;
			++written_packets;
		}
		return true;
	};

	while (has_v || has_a) {
		bool pick_video = false;
		if (has_v && !has_a) {
			pick_video = true;
		} else if (!has_v && has_a) {
			pick_video = false;
		} else {
			double vt = pkt_time_sec(v_pkt, v_in_st->time_base);
			double at = pkt_time_sec(a_pkt, a_in_st->time_base);
			pick_video = (vt <= at);
		}

		if (pick_video) {
			if (!write_one(v_pkt, v_in_st, v_out_st, v_last_dts)) {
				aborted = true;
				break;
			}
			has_v = read_next_for_stream(v_fmt, v_src_idx, v_pkt);
		} else {
			if (!write_one(a_pkt, a_in_st, a_out_st, a_last_dts)) {
				aborted = true;
				break;
			}
			has_a = read_next_for_stream(a_fmt, a_src_idx, a_pkt);
		}
	}

	av_packet_free(&v_pkt);
	av_packet_free(&a_pkt);

	if (aborted)
		return false;
	if (written_packets == 0) {
		error_out = "No valid media packets found while merging video and audio";
		return false;
	}

	ret = av_write_trailer(out.fmt);
	if (ret < 0) {
		error_out = "av_write_trailer failed: " + av_err_str(ret);
		return false;
	}
	if (out.avio)
		avio_flush(out.avio);
	if (out.has_io_error(error_out))
		return false;

	return true;
}

bool remux_single_to_mkv(const std::vector<uint8_t> &in_bytes,
			 RamMediaBuffer &out_buffer, VideoMetadata &meta_inout,
			 std::string &error_out)
{
	InputHandle in;
	if (!in.open(in_bytes, error_out))
		return false;

	OutputHandle out;
	if (!out.open_matroska(in_bytes.size() + 65536, error_out))
		return false;

	if (!remux_single_streams(in.fmt, out, error_out))
		return false;

	out_buffer.mode = StorageMode::Ram;
	out_buffer.bytes = std::move(out.sink.bytes);
	out_buffer.container_hint = "matroska";

	ProbeResult p = probe_ram_buffer(out_buffer.bytes);
	if (p.ok)
		merge_probe_into_meta(p, meta_inout);

	return true;
}

} // namespace

ProbeResult probe_ram_buffer(const std::vector<uint8_t> &bytes)
{
	ProbeResult res;
	InputHandle in;
	if (!in.open(bytes, res.error))
		return res;
	fill_probe_from_fmt(in.fmt, res);
	return res;
}

ProbeResult probe_file_path(const std::string &utf8_path)
{
	ProbeResult res;
	InputHandle in;
	if (!in.open_file(utf8_path, res.error))
		return res;
	fill_probe_from_fmt(in.fmt, res);
	return res;
}

bool remux_dual_to_mkv(const std::vector<uint8_t> &video_bytes,
		       const std::vector<uint8_t> &audio_bytes,
		       RamMediaBuffer &out_buffer, VideoMetadata &meta_inout,
		       std::string &error_out)
{
	InputHandle v_in;
	if (!v_in.open(video_bytes, error_out)) {
		error_out = "Video stream open failed: " + error_out;
		return false;
	}

	InputHandle a_in;
	if (!a_in.open(audio_bytes, error_out)) {
		error_out = "Audio stream open failed: " + error_out;
		return false;
	}

	OutputHandle out;
	if (!out.open_matroska(video_bytes.size() + audio_bytes.size() + 256 * 1024, error_out))
		return false;

	if (!remux_dual_streams(v_in.fmt, a_in.fmt, out, error_out))
		return false;

	out_buffer.mode = StorageMode::Ram;
	out_buffer.bytes = std::move(out.sink.bytes);
	out_buffer.container_hint = "matroska";

	ProbeResult p = probe_ram_buffer(out_buffer.bytes);
	if (p.ok)
		merge_probe_into_meta(p, meta_inout);

	return true;
}

bool finalize_single_ram_buffer(std::vector<uint8_t> &&input_bytes,
				RamMediaBuffer &out_buffer,
				VideoMetadata &meta_inout,
				std::string &error_out)
{
	ProbeResult p = probe_ram_buffer(input_bytes);
	if (!p.ok) {
		error_out = p.error;
		return false;
	}

	// MPEG-TS / FLV streams from HLS/Twitter/Twitch often seek poorly without an index.
	// Remuxing them in RAM to Matroska takes milliseconds and makes seeking instant.
	bool needs_remux = (p.format_name.find("mpegts") != std::string::npos) ||
			   (p.format_name.find("flv") != std::string::npos) ||
			   (p.duration_sec <= 0.0);

	if (!needs_remux) {
		out_buffer.mode = StorageMode::Ram;
		out_buffer.bytes = std::move(input_bytes);
		out_buffer.container_hint = p.format_name;
		merge_probe_into_meta(p, meta_inout);
		return true;
	}

	bool ok = remux_single_to_mkv(input_bytes, out_buffer, meta_inout, error_out);
	if (!ok) {
		// Fallback to raw buffer if remux failed for some exotic codec
		ram_log(LOG_WARNING, "Single remux fallback (%s): using original container",
			error_out.c_str());
		error_out.clear();
		out_buffer.mode = StorageMode::Ram;
		out_buffer.bytes = std::move(input_bytes);
		out_buffer.container_hint = p.format_name;
		merge_probe_into_meta(p, meta_inout);
		return true;
	}
	return true;
}

bool remux_dual_files_to_mkv(const std::string &video_file_utf8,
			     const std::string &audio_file_utf8,
			     const std::string &output_mkv_utf8,
			     RamMediaBuffer &out_buffer,
			     VideoMetadata &meta_inout,
			     std::string &error_out)
{
	InputHandle v_in;
	if (!v_in.open_file(video_file_utf8, error_out)) {
		error_out = "Video temp file open failed: " + error_out;
		return false;
	}

	InputHandle a_in;
	if (!a_in.open_file(audio_file_utf8, error_out)) {
		error_out = "Audio temp file open failed: " + error_out;
		return false;
	}

	{
		OutputHandle out;
		if (!out.open_matroska_file(output_mkv_utf8, error_out))
			return false;
		if (!remux_dual_streams(v_in.fmt, a_in.fmt, out, error_out))
			return false;
	}

	std::error_code ec;
	auto sz = fs::file_size(fs::u8path(output_mkv_utf8), ec);
	if (ec || sz == 0) {
		error_out = "Merged temporary file is empty or unreadable";
		return false;
	}
	out_buffer.mode = StorageMode::TempFile;
	out_buffer.temp_file_path = output_mkv_utf8;
	out_buffer.file_size_bytes = static_cast<size_t>(sz);
	out_buffer.container_hint = "matroska";

	ProbeResult p = probe_file_path(output_mkv_utf8);
	if (p.ok)
		merge_probe_into_meta(p, meta_inout);

	return true;
}

bool finalize_single_temp_file(const std::string &input_file_utf8,
			       const std::string &output_mkv_utf8,
			       RamMediaBuffer &out_buffer,
			       VideoMetadata &meta_inout,
			       std::string &error_out)
{
	ProbeResult p = probe_file_path(input_file_utf8);
	if (!p.ok) {
		error_out = p.error;
		return false;
	}

	bool needs_remux = (p.format_name.find("mpegts") != std::string::npos) ||
			   (p.format_name.find("flv") != std::string::npos) ||
			   (p.duration_sec <= 0.0);

	if (!needs_remux) {
		std::error_code ec;
		auto sz = fs::file_size(fs::u8path(input_file_utf8), ec);
		out_buffer.mode = StorageMode::TempFile;
		out_buffer.temp_file_path = input_file_utf8;
		out_buffer.file_size_bytes = ec ? 0 : static_cast<size_t>(sz);
		out_buffer.container_hint = p.format_name;
		merge_probe_into_meta(p, meta_inout);
		return true;
	}

	bool remux_ok = false;
	{
		InputHandle in;
		OutputHandle out;
		if (in.open_file(input_file_utf8, error_out) &&
		    out.open_matroska_file(output_mkv_utf8, error_out) &&
		    remux_single_streams(in.fmt, out, error_out)) {
			remux_ok = true;
		}
	}

	std::error_code ec;
	if (remux_ok) {
		fs::remove(fs::u8path(input_file_utf8), ec);
		auto sz = fs::file_size(fs::u8path(output_mkv_utf8), ec);
		out_buffer.mode = StorageMode::TempFile;
		out_buffer.temp_file_path = output_mkv_utf8;
		out_buffer.file_size_bytes = ec ? 0 : static_cast<size_t>(sz);
		out_buffer.container_hint = "matroska";
		ProbeResult p2 = probe_file_path(output_mkv_utf8);
		if (p2.ok)
			merge_probe_into_meta(p2, meta_inout);
		error_out.clear();
		return true;
	}

	// Fallback: keep original temp file
	fs::remove(fs::u8path(output_mkv_utf8), ec);
	error_out.clear();
	auto sz = fs::file_size(fs::u8path(input_file_utf8), ec);
	out_buffer.mode = StorageMode::TempFile;
	out_buffer.temp_file_path = input_file_utf8;
	out_buffer.file_size_bytes = ec ? 0 : static_cast<size_t>(sz);
	out_buffer.container_hint = p.format_name;
	merge_probe_into_meta(p, meta_inout);
	return true;
}

} // namespace ramreact
