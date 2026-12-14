#pragma once

#include "ram-media-buffer.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ramreact {

struct ProbeResult {
	bool ok = false;
	std::string format_name;
	double duration_sec = 0.0;
	int width = 0;
	int height = 0;
	std::string video_codec;
	std::string audio_codec;
	bool has_video = false;
	bool has_audio = false;
	std::string error;
};

// Probe an in-RAM media buffer using FFmpeg without touching disk.
ProbeResult probe_ram_buffer(const std::vector<uint8_t> &bytes);

// Probe a temporary media file on disk using FFmpeg.
ProbeResult probe_file_path(const std::string &utf8_path);

// Remux separate in-RAM video and audio buffers into a single seekable Matroska
// buffer in RAM (zero re-encoding, pure stream copy, full Cues seek table).
bool remux_dual_to_mkv(const std::vector<uint8_t> &video_bytes,
		       const std::vector<uint8_t> &audio_bytes,
		       RamMediaBuffer &out_buffer, VideoMetadata &meta_inout,
		       std::string &error_out);

// Inspect a single in-RAM media buffer. If already cleanly seekable (MP4/WebM/MKV),
// moves it directly with zero copy; if MPEG-TS or missing seek index, remuxes in RAM
// to a seekable Matroska buffer.
bool finalize_single_ram_buffer(std::vector<uint8_t> &&input_bytes,
				RamMediaBuffer &out_buffer,
				VideoMetadata &meta_inout,
				std::string &error_out);

// Remux separate temporary video and audio files directly into a single seekable
// Matroska file on disk (zero full-file RAM buffering, pure stream copy).
bool remux_dual_files_to_mkv(const std::string &video_file_utf8,
			     const std::string &audio_file_utf8,
			     const std::string &output_mkv_utf8,
			     RamMediaBuffer &out_buffer,
			     VideoMetadata &meta_inout,
			     std::string &error_out);

// Inspect a single temporary media file. Keeps it directly if already cleanly seekable,
// or remuxes file-to-file into output_mkv_utf8 if MPEG-TS/FLV/unindexed.
bool finalize_single_temp_file(const std::string &input_file_utf8,
			       const std::string &output_mkv_utf8,
			       RamMediaBuffer &out_buffer,
			       VideoMetadata &meta_inout,
			       std::string &error_out);

} // namespace ramreact
