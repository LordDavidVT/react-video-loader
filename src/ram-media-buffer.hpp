#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace ramreact {

enum class StorageMode {
	Ram,
	TempFile
};

struct PrecomputedVideoFrame {
	int64_t pts_ns = 0; // Strictly non-decreasing media timestamp starting at 0
	uint64_t offset = 0;
	uint32_t size = 0;
	bool is_keyframe = true;
};

// Pre-calculated random-access media stored 100% in RAM:
//   - Video: All-Intra (GOP=1) or ultra-short-GOP H.264 (0 B-frames, multi-slice) with
//     rotation already baked in, enabling <2-8ms random-access scrubbing at 60-200+ FPS.
//   - Audio: Fully pre-decoded 48kHz stereo int16 PCM for O(1) instant seeking & zero drift.
struct PrecomputedMedia {
	static constexpr int kAudioSampleRate = 48000;
	static constexpr int kAudioChannels = 2;

	int width = 0;
	int height = 0;
	int gop_size = 1;
	int color_space_av = 1; // AVCOL_SPC_BT709 (1) or AVCOL_SPC_SMPTE170M (6)
	bool full_range = false;
	int64_t duration_ns = 0;
	std::string encoder_used;

	std::vector<uint8_t> video_extradata;
	std::vector<uint8_t> video_blob;
	std::vector<PrecomputedVideoFrame> frames;

	bool has_audio = false;
	std::vector<int16_t> audio_pcm; // Interleaved stereo L,R samples at 48kHz

	bool has_video() const noexcept { return !frames.empty() && !video_blob.empty(); }

	bool empty() const noexcept { return !has_video() && (!has_audio || audio_pcm.empty()); }

	size_t memory_bytes() const noexcept
	{
		return video_blob.size() + video_extradata.size() +
		       frames.size() * sizeof(PrecomputedVideoFrame) +
		       audio_pcm.size() * sizeof(int16_t);
	}

	void release() noexcept
	{
		std::vector<uint8_t>().swap(video_extradata);
		std::vector<uint8_t>().swap(video_blob);
		std::vector<PrecomputedVideoFrame>().swap(frames);
		std::vector<int16_t>().swap(audio_pcm);
		has_audio = false;
		width = 0;
		height = 0;
		duration_ns = 0;
	}
};

struct RamMediaBuffer {
	StorageMode mode = StorageMode::Ram;
	std::vector<uint8_t> bytes;
	std::shared_ptr<PrecomputedMedia> precomputed;
	std::string temp_file_path; // UTF-8 path when mode == StorageMode::TempFile
	size_t file_size_bytes = 0;
	std::string container_hint; // e.g. "matroska", "mp4", "webm", "precomputed"

	~RamMediaBuffer() { release(); }

	bool is_precomputed() const noexcept { return precomputed && !precomputed->empty(); }

	size_t size() const noexcept
	{
		if (mode == StorageMode::TempFile)
			return file_size_bytes;
		size_t total = bytes.size();
		if (precomputed)
			total += precomputed->memory_bytes();
		return total;
	}

	size_t ram_footprint() const noexcept
	{
		if (mode == StorageMode::TempFile)
			return 0;
		return size();
	}

	size_t disk_footprint() const noexcept
	{
		return (mode == StorageMode::TempFile) ? file_size_bytes : 0;
	}

	bool empty() const noexcept
	{
		if (mode == StorageMode::TempFile)
			return temp_file_path.empty() || file_size_bytes == 0;
		if (is_precomputed())
			return false;
		return bytes.empty();
	}

	void release() noexcept
	{
		std::vector<uint8_t>().swap(bytes);
		if (precomputed) {
			precomputed->release();
			precomputed.reset();
		}
		if (!temp_file_path.empty()) {
			try {
				std::error_code ec;
				std::filesystem::remove(std::filesystem::u8path(temp_file_path), ec);
			} catch (...) {
			}
			temp_file_path.clear();
		}
		file_size_bytes = 0;
	}
};

struct VideoMetadata {
	std::string url;
	std::string title;
	std::string uploader;
	std::string extractor;
	double duration_sec = 0.0;
	int width = 0;
	int height = 0;
	std::string video_codec;
	std::string audio_codec;
};

enum class RamItemStatus {
	Queued,
	FetchingInfo,
	Downloading,
	Remuxing,
	Ready,
	Error,
	Cancelled
};

struct RamVideoItem {
	uint64_t id = 0;
	StorageMode storage_mode = StorageMode::Ram;
	VideoMetadata meta;
	RamItemStatus status = RamItemStatus::Queued;
	double progress = 0.0; // 0..100
	std::string status_text;
	std::string error_text;
	size_t live_bytes = 0;
	std::shared_ptr<RamMediaBuffer> buffer;
	bool auto_play = true;

	size_t total_bytes() const noexcept
	{
		if (buffer)
			return buffer->size();
		return live_bytes;
	}

	size_t ram_bytes() const noexcept
	{
		if (buffer)
			return buffer->ram_footprint();
		return (storage_mode == StorageMode::Ram) ? live_bytes : 0;
	}

	size_t disk_bytes() const noexcept
	{
		if (buffer)
			return buffer->disk_footprint();
		return (storage_mode == StorageMode::TempFile) ? live_bytes : 0;
	}
};

inline std::string format_bytes(size_t bytes)
{
	char buf[64];
	if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
		std::snprintf(buf, sizeof(buf), "%.2f GB",
			      static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
	} else if (bytes >= 1024ULL * 1024ULL) {
		std::snprintf(buf, sizeof(buf), "%.1f MB",
			      static_cast<double>(bytes) / (1024.0 * 1024.0));
	} else if (bytes >= 1024ULL) {
		std::snprintf(buf, sizeof(buf), "%.0f KB",
			      static_cast<double>(bytes) / 1024.0);
	} else {
		std::snprintf(buf, sizeof(buf), "%zu B", bytes);
	}
	return std::string(buf);
}

inline std::string format_time_ms(int64_t ms)
{
	if (ms < 0)
		ms = 0;
	int64_t total_sec = ms / 1000;
	int64_t hours = total_sec / 3600;
	int64_t mins = (total_sec % 3600) / 60;
	int64_t secs = total_sec % 60;
	char buf[32];
	if (hours > 0) {
		std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld",
			      static_cast<long long>(hours),
			      static_cast<long long>(mins),
			      static_cast<long long>(secs));
	} else {
		std::snprintf(buf, sizeof(buf), "%lld:%02lld",
			      static_cast<long long>(mins),
			      static_cast<long long>(secs));
	}
	return std::string(buf);
}

} // namespace ramreact
