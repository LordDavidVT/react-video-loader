#pragma once

#include "ram-media-buffer.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ramreact {

struct ToolPaths {
	std::string yt_dlp_path;
	std::string deno_path;
};

struct DownloadOptions {
	std::string url;
	StorageMode storage_mode = StorageMode::Ram;
	int max_height = 1080; // 0 = best, 480, 720, 1080, 1440
	size_t max_ram_bytes = 16ULL * 1024ULL * 1024ULL * 1024ULL; // Full video download RAM safeguard
	bool precompute_ram = true;          // Pre-calculate All-Intra/Short-GOP + PCM in RAM at load
	size_t precompute_max_ram_bytes = 0; // 0 = auto 10% of total physical RAM (hard max 10%)
	double precompute_max_minutes = 45.0; // Pre-calculate up to 45 min (>= 30 min guaranteed)
	std::string cookies_browser; // empty, or "chrome", "brave", "firefox", "edge", "opera", "vivaldi"
	std::string cookies_file;    // optional Netscape cookies.txt path (recommended for Brave/Chrome/Edge on Windows)
	std::string custom_yt_dlp_path;
	std::string user_tools_dir;
	std::string bundled_tools_dir;
};

struct DownloadProgress {
	RamItemStatus stage = RamItemStatus::FetchingInfo;
	double percent = 0.0; // 0..100
	size_t bytes_in_ram = 0;
	std::string status_text;
	VideoMetadata metadata;
};

struct DownloadResult {
	bool ok = false;
	bool cancelled = false;
	VideoMetadata metadata;
	std::shared_ptr<RamMediaBuffer> buffer;
	std::string error;
};

class RamDownloader {
public:
	// Locate yt-dlp.exe and deno.exe using user custom path, user tools dir,
	// bundled plugin tools dir, and system PATH.
	static ToolPaths resolve_tools(const std::string &custom_yt_dlp_path,
				       const std::string &user_tools_dir,
				       const std::string &bundled_tools_dir);

	// Download a video (YouTube, TikTok, X, Reddit, Twitch, Vimeo, direct links, etc.)
	// either 100% into RAM or into temporary storage (%TEMP%\obs-ram-react\).
	static DownloadResult download_to_ram(
		const DownloadOptions &opts,
		const std::atomic<bool> &cancel_flag,
		const std::function<void(const DownloadProgress &)> &progress_cb);

	// Remove any leftover temporary files in %TEMP%\obs-ram-react\.
	static void cleanup_temp_storage();

	// Download/update yt-dlp.exe into user_tools_dir (official GitHub release).
	static bool update_yt_dlp(
		const std::string &user_tools_dir,
		const std::atomic<bool> &cancel_flag,
		const std::function<void(const std::string &)> &status_cb,
		std::string &error_out);
};

} // namespace ramreact
