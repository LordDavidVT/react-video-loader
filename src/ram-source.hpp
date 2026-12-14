#pragma once

#include "ram-media-buffer.hpp"
#include "ram-player.hpp"

#include <obs-module.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ramreact {

inline constexpr const char *kSourceId = "ram_react_video_source";

class RamReactSource {
public:
	RamReactSource(obs_data_t *settings, obs_source_t *source);
	~RamReactSource();

	void update(obs_data_t *settings);
	void on_deactivate();

	// Playback control API called from Dock / ReactManager / OBS Media Controls
	bool load_video(uint64_t item_id, std::shared_ptr<const RamMediaBuffer> buffer,
			const VideoMetadata &meta, bool auto_play = true);
	void unload_video(bool clear_url_setting = true, bool refresh_props = true);

	// Dynamic status text shown privately inside OBS's Source Properties dialog (never on canvas)
	void set_properties_status(const std::string &status_text, bool is_error,
				   bool force_refresh = false);
	void clear_properties_status(bool force_refresh = true);
	std::string status_summary(bool &is_error_out) const;

	void play();
	void pause();
	void set_paused(bool paused);
	void toggle_play_pause();
	void stop();
	void restart();
	void seek_ms(int64_t ms);
	void seek_relative_ms(int64_t delta_ms);
	void set_scrubbing(bool active);
	void set_speed(double speed);
	void set_loop(bool loop);

	PlayerState state() const;
	int64_t duration_ms() const;
	int64_t position_ms() const;
	double speed() const;
	bool looping() const;
	uint64_t active_item_id() const noexcept { return active_item_id_.load(); }
	obs_source_t *obs_source() const noexcept { return source_; }
	std::string name() const;

	// Called by OBS Properties dialog callbacks
	void on_dialog_url_edited(const std::string &url);
	void on_dialog_quality_edited(int max_height);
	bool trigger_load_from_properties(StorageMode mode, std::string &feedback_out);
	void trigger_delete_from_properties();

	// OBS source registration
	static void register_source();

	// Global thread-safe registry of live RamReactSource instances
	static std::vector<std::string> list_source_names();
	static bool with_source_by_name(const std::string &name,
					const std::function<void(RamReactSource &)> &fn);
	static void for_each_source(const std::function<void(RamReactSource &)> &fn);
	static void set_sources_changed_callback(std::function<void()> cb);

	// Hooks from Source Properties -> ReactManager
	// max_height_override: -1 means "use Dock setting", 0 means "Best", else cap (480/720/1080/1440)
	static void set_url_request_callback(
		std::function<void(const std::string &source_name, const std::string &url,
				   int max_height_override, StorageMode storage_mode)>
			cb);
	static void set_delete_request_callback(
		std::function<void(const std::string &source_name, uint64_t active_item_id)> cb);
	static void set_auto_cookies_callback(std::function<bool(std::string &feedback_out)> cb);

private:
	void handle_video_frame(const DecodedVideoFrame &frame);
	void handle_audio_frame(const DecodedAudioFrame &audio);
	void handle_clear_frame();
	void handle_state_changed(PlayerState new_state);
	void submit_url_request(const std::string &url, int max_height_override,
				StorageMode storage_mode);

	obs_source_t *source_ = nullptr;
	std::unique_ptr<RamPlayer> player_;
	std::atomic<uint64_t> active_item_id_{0};
	std::atomic<bool> destroying_{false};

	mutable std::mutex prop_mtx_;
	std::string last_submitted_url_;
	std::string pending_dialog_url_;
	int pending_dialog_max_height_ = -1;
	std::string active_title_;
	size_t active_ram_bytes_ = 0;
	StorageMode active_storage_mode_ = StorageMode::Ram;
	std::string live_prop_status_;
	bool live_prop_is_error_ = false;
	std::chrono::steady_clock::time_point last_prop_refresh_{};

	// Cached OBS color conversion parameters (decode thread only)
	bool color_cache_valid_ = false;
	enum video_colorspace cached_cs_ = VIDEO_CS_709;
	enum video_range_type cached_range_ = VIDEO_RANGE_PARTIAL;
	enum video_format cached_fmt_ = VIDEO_FORMAT_NONE;
	float cached_color_matrix_[16] = {};
	float cached_range_min_[3] = {};
	float cached_range_max_[3] = {};
};

} // namespace ramreact
