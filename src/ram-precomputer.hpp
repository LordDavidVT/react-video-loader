#pragma once

#include "ram-media-buffer.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace ramreact {

struct PrecomputeOptions {
	size_t max_ram_bytes = 0;        // Hard RAM cap for pre-calculated buffer (0 = auto)
	double max_duration_sec = 2700.0; // Default 45 minutes (>= 30 min guaranteed)
};

struct PrecomputeProgress {
	double percent = 0.0; // 0..100
	size_t bytes_used = 0;
	double fps = 0.0;
	std::string status_text;
};

// Pre-calculate an in-RAM media container into an All-Intra / Ultra-Short-GOP H.264 +
// 48kHz stereo PCM random-access RAM buffer for instant <5ms scrubbing and 0ms play/pause.
//
// Returns true if `buffer.precomputed` was populated (and raw `buffer.bytes` freed).
// Returns false if skipped (e.g. massive >45min video or exceeded RAM budget), cancelled,
// or failed — leaving `buffer.bytes` intact unless cancelled!
bool precompute_ram_media(
	RamMediaBuffer &buffer,
	VideoMetadata &meta_inout,
	const PrecomputeOptions &opts,
	const std::atomic<bool> &cancel_flag,
	const std::function<void(const PrecomputeProgress &)> &progress_cb,
	bool &was_cancelled_out,
	std::string &skip_or_error_out);

} // namespace ramreact
