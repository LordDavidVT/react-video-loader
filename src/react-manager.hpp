#pragma once

#include "ram-downloader.hpp"
#include "ram-media-buffer.hpp"
#include "ram-player.hpp"
#include "ram-source.hpp"

#include <QObject>
#include <QString>
#include <QWidget>

#include <obs-frontend-api.h>
#include <obs-module.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ramreact {

struct ReactSettings {
	int max_height = 1080;
	int max_ram_mb = 8192;
	bool precompute_ram = true;
	int precompute_max_minutes = 45;
	std::string cookies_browser; // "", "brave", "chrome", "firefox", "edge", "opera", "vivaldi"
	std::string cookies_file;    // optional Netscape cookies.txt path
	std::string custom_yt_dlp_path;
	bool auto_monitor_audio = true;
	bool auto_delete_previous = false;
	std::string preferred_source_name;
};

struct PlaybackSnapshot {
	bool has_source = false;
	std::string source_name;
	bool monitoring_enabled = false;
	uint64_t active_item_id = 0;
	std::string title;
	std::string subtitle; // resolution / codecs / extractor / RAM size
	PlayerState state = PlayerState::None;
	int64_t position_ms = 0;
	int64_t duration_ms = 0;
	double speed = 1.0;
	bool loop = false;
};

class ReactManager : public QObject {
	Q_OBJECT

public:
	explicit ReactManager(QObject *parent = nullptr);
	~ReactManager() override;

	void initialize();
	void shutdown();

	// Settings
	ReactSettings settings() const;
	void update_settings(const ReactSettings &s);
	size_t precompute_ram_cap_bytes() const;
	ToolPaths current_tool_paths() const;
	std::string user_tools_dir() const;
	std::string bundled_tools_dir() const;

	// Library & Downloads
	uint64_t enqueue_url(const std::string &url, bool auto_play = true,
			     StorageMode storage_mode = StorageMode::Ram);
	uint64_t enqueue_url_for_source(const std::string &url,
					const std::string &requested_source_name,
					bool auto_play = true,
					int max_height_override = -1,
					StorageMode storage_mode = StorageMode::Ram);
	void paste_clipboard_and_play(StorageMode storage_mode = StorageMode::Ram);
	void cancel_download(uint64_t id);
	void delete_item(uint64_t id);
	void delete_current();
	void clear_all();
	bool confirm_and_delete_item(uint64_t id, QWidget *parent = nullptr);
	bool confirm_and_delete_for_source(const std::string &source_name,
					   QWidget *parent = nullptr);
	bool confirm_and_clear_all(QWidget *parent = nullptr);

	std::vector<RamVideoItem> snapshot_items() const;
	size_t total_ram_bytes() const;
	size_t total_disk_bytes() const;

	// Playback & Sources
	std::vector<std::string> available_sources() const;
	std::string target_source_name() const;
	void set_target_source_name(const std::string &name);
	std::string create_source_in_current_scene(const std::string &requested_name = "");

	bool play_item(uint64_t id);
	bool play_item_on_source(uint64_t id, const std::string &requested_source_name);
	void toggle_play_pause();
	void toggle_play_pause_for_source(const std::string &source_name);
	void set_paused(bool paused);
	void stop_playback();
	void restart_playback();
	void seek_ms(int64_t ms);
	void seek_relative_ms(int64_t delta_ms);
	void set_scrubbing(bool active);
	void set_speed(double speed);
	void set_loop(bool loop);
	void set_monitoring_enabled(bool enabled);

	PlaybackSnapshot playback_snapshot() const;
	PlaybackSnapshot playback_snapshot_for_source(const std::string &source_name) const;

	// Tool updater & Auto YouTube Cookies
	void update_yt_dlp_async();
	bool is_updating_tools() const noexcept { return updating_tools_.load(); }
	bool run_auto_youtube_cookies_dialog(QWidget *parent = nullptr,
					     std::string *feedback_out = nullptr);
	void clear_saved_cookies();
	std::string auto_cookies_file_path() const;
	std::string auto_cookies_profile_dir() const;

signals:
	void libraryChanged();
	void sourcesChanged();
	void statusToast(const QString &message, bool is_error);
	void toolUpdateStatus(const QString &message, bool finished, bool ok);

private:
	struct DownloadJob {
		uint64_t item_id = 0;
		std::atomic<bool> cancel_flag{false};
		std::atomic<bool> finished{false};
		std::thread worker;
	};

	void load_settings();
	void save_settings();
	void register_hotkeys();
	void unregister_hotkeys();
	void cleanup_finished_jobs();
	std::string ensure_target_source_ui();
	void update_source_prop_status_ui(const std::string &source_name, uint64_t item_id,
					  const std::string &text, bool is_error,
					  bool force_refresh);
	void clear_source_prop_status_for_item_ui(uint64_t item_id);

	static void on_frontend_save(obs_data_t *save_data, bool saving, void *private_data);
	static void on_frontend_event(enum obs_frontend_event event, void *private_data);

	mutable std::mutex mtx_;
	ReactSettings settings_;
	std::string target_source_name_;
	std::string user_tools_dir_;
	std::string bundled_tools_dir_;
	std::string config_dir_;
	std::string config_file_path_;

	uint64_t next_id_ = 1;
	std::vector<RamVideoItem> items_;
	std::unordered_map<uint64_t, std::shared_ptr<DownloadJob>> jobs_;
	std::unordered_map<std::string, uint64_t> active_prop_status_item_;

	std::atomic<bool> shutting_down_{false};
	std::atomic<bool> updating_tools_{false};
	std::atomic<bool> running_auto_cookies_{false};
	std::thread tool_update_thread_;

	obs_hotkey_id hk_play_pause_ = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id hk_rewind_ = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id hk_forward_ = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id hk_restart_ = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id hk_delete_ = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id hk_paste_play_ = OBS_INVALID_HOTKEY_ID;
};

} // namespace ramreact
