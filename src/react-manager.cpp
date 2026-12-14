#include "react-manager.hpp"
#include "ram-cookie-helper.hpp"
#include "ram-source.hpp"
#include "plugin-support.h"

#include <QApplication>
#include <QClipboard>
#include <QDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>

#include <util/platform.h>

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

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace fs = std::filesystem;

namespace ramreact {
namespace {

uint64_t total_physical_ram_bytes()
{
#ifdef _WIN32
	MEMORYSTATUSEX ms = {};
	ms.dwLength = sizeof(ms);
	if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0)
		return ms.ullTotalPhys;
#elif defined(__APPLE__)
	uint64_t mem = 0;
	size_t len = sizeof(mem);
	if (sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) == 0 && mem > 0)
		return mem;
#elif defined(__linux__)
	long pages = sysconf(_SC_PHYS_PAGES);
	long page_sz = sysconf(_SC_PAGE_SIZE);
	if (pages > 0 && page_sz > 0)
		return static_cast<uint64_t>(pages) * static_cast<uint64_t>(page_sz);
#endif
	return 0;
}

size_t system_ten_percent_ram_bytes()
{
	uint64_t total = total_physical_ram_bytes();
	if (total > 0) {
		size_t cap = static_cast<size_t>(total / 10ULL);
		return std::max<size_t>(cap, 256ULL * 1024ULL * 1024ULL);
	}
	return 2ULL * 1024ULL * 1024ULL * 1024ULL;
}

int default_download_max_ram_mb()
{
	uint64_t total = total_physical_ram_bytes();
	if (total > 0) {
		uint64_t total_gb = total / (1024ULL * 1024ULL * 1024ULL);
		if (total_gb >= 48)
			return 16384;
		if (total_gb >= 24)
			return 8192;
	}
	return 4096;
}

std::string format_properties_progress(const DownloadProgress &dp, StorageMode mode)
{
	const std::string title_line =
		(!dp.metadata.title.empty() && dp.metadata.title != dp.metadata.url)
			? (dp.metadata.title + "\n")
			: std::string();

	if (dp.stage == RamItemStatus::Downloading ||
	    (dp.stage == RamItemStatus::Remuxing && dp.percent > 0.0 && dp.percent < 99.0)) {
		double pct = std::clamp(dp.percent, 0.0, 100.0);
		constexpr int kBarWidth = 18;
		int filled = static_cast<int>(std::llround((pct / 100.0) * kBarWidth));
		std::string bar = "[";
		for (int i = 0; i < kBarWidth; ++i)
			bar += (i < filled) ? "\xE2\x96\x88" : "\xE2\x96\x91";
		bar += "] ";
		return title_line + bar + dp.status_text;
	}

	if (!dp.status_text.empty())
		return title_line + dp.status_text;

	return title_line + ((mode == StorageMode::TempFile) ? "Loading to temporary storage..."
							     : "Loading to RAM...");
}

std::string trim_copy(const std::string &s)
{
	size_t b = 0;
	while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])))
		++b;
	size_t e = s.size();
	while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
		--e;
	return s.substr(b, e - b);
}

std::string make_unique_obs_source_name(const std::string &base)
{
	obs_source_t *existing = obs_get_source_by_name(base.c_str());
	if (!existing)
		return base;
	obs_source_release(existing);

	for (int i = 2; i < 1000; ++i) {
		std::string cand = base + " " + std::to_string(i);
		obs_source_t *e = obs_get_source_by_name(cand.c_str());
		if (!e)
			return cand;
		obs_source_release(e);
	}
	return base + " (New)";
}

void set_source_monitoring_compat(obs_source_t *src, bool enabled)
{
	if (!src)
		return;
#if LIBOBS_API_MAJOR_VER >= 33
	obs_source_set_monitoring_enabled(src, enabled);
#else
	obs_source_set_monitoring_type(
		src, enabled ? OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT : OBS_MONITORING_TYPE_NONE);
#endif
}

bool get_source_monitoring_compat(const obs_source_t *src)
{
	if (!src)
		return false;
#if LIBOBS_API_MAJOR_VER >= 33
	return obs_source_get_monitoring_enabled(src);
#else
	return obs_source_get_monitoring_type(src) != OBS_MONITORING_TYPE_NONE;
#endif
}

} // namespace

ReactManager::ReactManager(QObject *parent) : QObject(parent) {}

ReactManager::~ReactManager()
{
	shutdown();
}

void ReactManager::initialize()
{
	// Clean any stale temporary files left over from a prior abnormal OBS exit
	RamDownloader::cleanup_temp_storage();

	// Resolve plugin config & tools directories (preserve UTF-8 for non-ASCII Windows usernames)
	char *cfg_dir = obs_module_config_path("");
	if (cfg_dir) {
		os_mkdirs(cfg_dir);
		fs::path base = fs::u8path(cfg_dir);
		config_dir_ = base.u8string();
		config_file_path_ = (base / "config.json").u8string();
		user_tools_dir_ = (base / "tools").u8string();
		bfree(cfg_dir);
	}

	char *data_tools = obs_module_file("tools");
	if (data_tools) {
		bundled_tools_dir_ = data_tools;
		bfree(data_tools);
	} else {
		// Derive from locale file path if tools dir wasn't queried directly
		char *loc = obs_module_file("locale/en-US.ini");
		if (loc) {
			fs::path p = fs::u8path(loc);
			bundled_tools_dir_ = (p.parent_path().parent_path() / "tools").u8string();
			bfree(loc);
		}
	}

	load_settings();

	RamReactSource::set_sources_changed_callback([this]() {
		if (shutting_down_.load())
			return;
		QMetaObject::invokeMethod(
			this,
			[this]() {
				auto names = RamReactSource::list_source_names();
				{
					std::lock_guard<std::mutex> lock(mtx_);
					if (!target_source_name_.empty() &&
					    std::find(names.begin(), names.end(),
						      target_source_name_) == names.end()) {
						target_source_name_.clear();
					}
					if (target_source_name_.empty() && !names.empty()) {
						if (!settings_.preferred_source_name.empty() &&
						    std::find(names.begin(), names.end(),
							      settings_.preferred_source_name) !=
							    names.end()) {
							target_source_name_ =
								settings_.preferred_source_name;
						} else {
							target_source_name_ = names.front();
						}
					}
				}
				emit sourcesChanged();
			},
			Qt::QueuedConnection);
	});

	RamReactSource::set_url_request_callback(
		[this](const std::string &source_name, const std::string &url, int max_height,
		       StorageMode storage_mode) {
			if (shutting_down_.load())
				return;
			QMetaObject::invokeMethod(
				this,
				[this, source_name, url, max_height, storage_mode]() {
					if (shutting_down_.load())
						return;
					if (!source_name.empty())
						set_target_source_name(source_name);
					enqueue_url_for_source(url, source_name, true, max_height,
							       storage_mode);
				},
				Qt::QueuedConnection);
		});

	RamReactSource::set_delete_request_callback(
		[this](const std::string &source_name, uint64_t active_id) {
			if (shutting_down_.load())
				return;
			QMetaObject::invokeMethod(
				this,
				[this, source_name, active_id]() {
					if (shutting_down_.load())
						return;
					(void)source_name;
					if (active_id != 0)
						delete_item(active_id);
				},
				Qt::QueuedConnection);
		});

	RamReactSource::set_auto_cookies_callback([this](std::string &feedback_out) -> bool {
		if (shutting_down_.load())
			return false;
		return run_auto_youtube_cookies_dialog(nullptr, &feedback_out);
	});

	obs_frontend_add_save_callback(&ReactManager::on_frontend_save, this);
	obs_frontend_add_event_callback(&ReactManager::on_frontend_event, this);
	register_hotkeys();
}

void ReactManager::shutdown()
{
	bool expected = false;
	if (!shutting_down_.compare_exchange_strong(expected, true))
		return;

	{
		std::lock_guard<std::mutex> lock(mtx_);
		active_prop_status_item_.clear();
	}

	RamReactSource::set_sources_changed_callback(nullptr);
	RamReactSource::set_url_request_callback(nullptr);
	RamReactSource::set_delete_request_callback(nullptr);
	RamReactSource::set_auto_cookies_callback(nullptr);
	obs_frontend_remove_save_callback(&ReactManager::on_frontend_save, this);
	obs_frontend_remove_event_callback(&ReactManager::on_frontend_event, this);
	unregister_hotkeys();

	// Cancel and join all background download threads
	std::vector<std::shared_ptr<DownloadJob>> active_jobs;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		for (auto &kv : jobs_) {
			kv.second->cancel_flag.store(true);
			active_jobs.push_back(kv.second);
		}
		jobs_.clear();
	}
	for (auto &job : active_jobs) {
		if (job && job->worker.joinable())
			job->worker.join();
	}

	if (tool_update_thread_.joinable())
		tool_update_thread_.join();

	// Unload all active players and free every RAM/temp buffer immediately
	{
		std::lock_guard<std::mutex> lock(mtx_);
		active_prop_status_item_.clear();
	}

	RamReactSource::for_each_source([](RamReactSource &src) {
		src.clear_properties_status(false);
		src.unload_video(true, false);
	});
	{
		std::lock_guard<std::mutex> lock(mtx_);
		for (auto &item : items_) {
			if (item.buffer)
				item.buffer->release();
		}
		items_.clear();
	}

	RamDownloader::cleanup_temp_storage();
	save_settings();
}

void ReactManager::load_settings()
{
	int auto_dl_ram_mb = default_download_max_ram_mb();
	{
		std::lock_guard<std::mutex> lock(mtx_);
		settings_.max_ram_mb = auto_dl_ram_mb;
	}
	if (config_file_path_.empty())
		return;
	obs_data_t *data = obs_data_create_from_json_file(config_file_path_.c_str());
	if (!data)
		return;

	std::lock_guard<std::mutex> lock(mtx_);
	obs_data_set_default_int(data, "config_version", 1);
	obs_data_set_default_int(data, "max_height", 1080);
	obs_data_set_default_int(data, "max_ram_mb", auto_dl_ram_mb);
	obs_data_set_default_bool(data, "precompute_ram", true);
	obs_data_set_default_int(data, "precompute_max_minutes", 45);
	obs_data_set_default_bool(data, "auto_monitor_audio", true);
	obs_data_set_default_bool(data, "auto_delete_previous", false);

	int cfg_ver = static_cast<int>(obs_data_get_int(data, "config_version"));
	settings_.max_height = static_cast<int>(obs_data_get_int(data, "max_height"));
	int saved_ram = static_cast<int>(obs_data_get_int(data, "max_ram_mb"));
	if (cfg_ver < 2 && saved_ram == 4096 && auto_dl_ram_mb > 4096)
		saved_ram = auto_dl_ram_mb;
	settings_.max_ram_mb = std::max(256, saved_ram);
	settings_.precompute_ram = obs_data_get_bool(data, "precompute_ram");
	settings_.precompute_max_minutes =
		std::clamp(static_cast<int>(obs_data_get_int(data, "precompute_max_minutes")), 5, 180);
	if (const char *cb = obs_data_get_string(data, "cookies_browser"))
		settings_.cookies_browser = cb;
	if (const char *cf = obs_data_get_string(data, "cookies_file"))
		settings_.cookies_file = cf;
	if (const char *cp = obs_data_get_string(data, "custom_yt_dlp_path"))
		settings_.custom_yt_dlp_path = cp;
	settings_.auto_monitor_audio = obs_data_get_bool(data, "auto_monitor_audio");
	settings_.auto_delete_previous = obs_data_get_bool(data, "auto_delete_previous");
	if (const char *ps = obs_data_get_string(data, "preferred_source_name")) {
		settings_.preferred_source_name = ps;
		target_source_name_ = ps;
	}

	obs_data_release(data);
}

void ReactManager::save_settings()
{
	if (config_file_path_.empty())
		return;
	ReactSettings s = settings();
	obs_data_t *data = obs_data_create();
	obs_data_set_int(data, "config_version", 3);
	obs_data_set_int(data, "max_height", s.max_height);
	obs_data_set_int(data, "max_ram_mb", s.max_ram_mb);
	obs_data_set_bool(data, "precompute_ram", s.precompute_ram);
	obs_data_set_int(data, "precompute_max_minutes", s.precompute_max_minutes);
	obs_data_set_string(data, "cookies_browser", s.cookies_browser.c_str());
	obs_data_set_string(data, "cookies_file", s.cookies_file.c_str());
	obs_data_set_string(data, "custom_yt_dlp_path", s.custom_yt_dlp_path.c_str());
	obs_data_set_bool(data, "auto_monitor_audio", s.auto_monitor_audio);
	obs_data_set_bool(data, "auto_delete_previous", s.auto_delete_previous);
	obs_data_set_string(data, "preferred_source_name", s.preferred_source_name.c_str());

	obs_data_save_json_safe(data, config_file_path_.c_str(), "tmp", "bak");
	obs_data_release(data);
}

ReactSettings ReactManager::settings() const
{
	std::lock_guard<std::mutex> lock(mtx_);
	return settings_;
}

size_t ReactManager::precompute_ram_cap_bytes() const
{
	return system_ten_percent_ram_bytes();
}

void ReactManager::update_settings(const ReactSettings &s)
{
	{
		std::lock_guard<std::mutex> lock(mtx_);
		settings_ = s;
		settings_.max_ram_mb = std::max(256, settings_.max_ram_mb);
	}
	save_settings();
}

ToolPaths ReactManager::current_tool_paths() const
{
	ReactSettings s = settings();
	return RamDownloader::resolve_tools(s.custom_yt_dlp_path, user_tools_dir_,
					    bundled_tools_dir_);
}

std::string ReactManager::user_tools_dir() const
{
	return user_tools_dir_;
}

std::string ReactManager::bundled_tools_dir() const
{
	return bundled_tools_dir_;
}

void ReactManager::cleanup_finished_jobs()
{
	std::vector<std::shared_ptr<DownloadJob>> to_join;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		for (auto it = jobs_.begin(); it != jobs_.end();) {
			if (it->second->finished.load()) {
				to_join.push_back(it->second);
				it = jobs_.erase(it);
			} else {
				++it;
			}
		}
	}
	for (auto &j : to_join) {
		if (j && j->worker.joinable())
			j->worker.join();
	}
}

uint64_t ReactManager::enqueue_url(const std::string &raw_url, bool auto_play,
				   StorageMode storage_mode)
{
	return enqueue_url_for_source(raw_url, "", auto_play, -1, storage_mode);
}

uint64_t ReactManager::enqueue_url_for_source(const std::string &raw_url,
					      const std::string &requested_source_name,
					      bool auto_play, int max_height_override,
					      StorageMode storage_mode)
{
	std::string url = trim_copy(raw_url);
	if (url.empty()) {
		emit statusToast(QStringLiteral("Paste a video link first."), true);
		return 0;
	}
	if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
		emit statusToast(QStringLiteral("URL must start with http:// or https://"), true);
		return 0;
	}

	cleanup_finished_jobs();

	uint64_t id = 0;
	ReactSettings s;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		id = next_id_++;
		s = settings_;

		RamVideoItem item;
		item.id = id;
		item.storage_mode = storage_mode;
		item.meta.url = url;
		item.meta.title = url;
		item.status = RamItemStatus::FetchingInfo;
		item.status_text = "Fetching video info...";
		item.auto_play = auto_play;
		items_.push_back(std::move(item));
	}

	emit libraryChanged();

	// Track which source's Properties dialog should dynamically display progress (never on canvas)
	std::string progress_source = requested_source_name;
	if (progress_source.empty())
		progress_source = target_source_name();
	if (!progress_source.empty()) {
		auto names = RamReactSource::list_source_names();
		if (std::find(names.begin(), names.end(), progress_source) == names.end())
			progress_source.clear();
	}
	if (!progress_source.empty()) {
		update_source_prop_status_ui(
			progress_source, id,
			(storage_mode == StorageMode::TempFile)
				? "Fetching video info (temporary storage)..."
				: "Fetching video info (RAM)...",
			false, true);
	}

	auto job = std::make_shared<DownloadJob>();
	job->item_id = id;

	// Full video downloads use max_ram_mb; pre-calculation is strictly capped at <=10% of total system RAM
	const size_t download_ram_cap =
		static_cast<size_t>(std::max(256, s.max_ram_mb)) * 1024ULL * 1024ULL;
	const size_t precalc_total_cap = system_ten_percent_ram_bytes();
	size_t precalc_budget = precalc_total_cap;
	if (storage_mode == StorageMode::Ram && !s.auto_delete_previous) {
		size_t used_precalc = 0;
		{
			std::lock_guard<std::mutex> lock(mtx_);
			for (const auto &it : items_) {
				if (it.buffer && it.buffer->is_precomputed())
					used_precalc += it.buffer->precomputed->memory_bytes();
			}
		}
		precalc_budget =
			(used_precalc >= precalc_total_cap) ? 0 : (precalc_total_cap - used_precalc);
	}

	DownloadOptions opts;
	opts.url = url;
	opts.storage_mode = storage_mode;
	opts.max_height = (max_height_override >= 0) ? max_height_override : s.max_height;
	opts.max_ram_bytes = download_ram_cap;
	opts.precompute_ram = s.precompute_ram && (precalc_budget >= 64ULL * 1024ULL * 1024ULL);
	opts.precompute_max_ram_bytes = precalc_budget;
	opts.precompute_max_minutes = static_cast<double>(std::clamp(s.precompute_max_minutes, 5, 180));
	opts.cookies_browser = s.cookies_browser;
	opts.cookies_file = s.cookies_file;
	opts.custom_yt_dlp_path = s.custom_yt_dlp_path;
	opts.user_tools_dir = user_tools_dir_;
	opts.bundled_tools_dir = bundled_tools_dir_;

	{
		std::lock_guard<std::mutex> lock(mtx_);
		jobs_[id] = job;
	}

	job->worker = std::thread([this, job, opts, auto_play, requested_source_name,
				   progress_source, storage_mode]() {
		RamItemStatus prev_stage = RamItemStatus::FetchingInfo;
		DownloadResult res = RamDownloader::download_to_ram(
			opts, job->cancel_flag,
			[this, id = job->item_id, progress_source, storage_mode,
			 &prev_stage](const DownloadProgress &dp) {
				if (shutting_down_.load())
					return;
				bool stage_changed = (dp.stage != prev_stage);
				prev_stage = dp.stage;
				{
					std::lock_guard<std::mutex> lock(mtx_);
					for (auto &it : items_) {
						if (it.id == id) {
							it.status = dp.stage;
							it.progress = dp.percent;
							it.live_bytes = dp.bytes_in_ram;
							it.status_text = dp.status_text;
							if (!dp.metadata.title.empty())
								it.meta = dp.metadata;
							break;
						}
					}
				}
				std::string prop_text = format_properties_progress(dp, storage_mode);
				QMetaObject::invokeMethod(
					this,
					[this, id, progress_source, prop_text, stage_changed,
					 stage = dp.stage]() {
						if (shutting_down_.load())
							return;
						emit libraryChanged();
						if (!progress_source.empty() &&
						    (stage == RamItemStatus::FetchingInfo ||
						     stage == RamItemStatus::Downloading ||
						     stage == RamItemStatus::Remuxing)) {
							update_source_prop_status_ui(
								progress_source, id, prop_text,
								false, stage_changed);
						}
					},
					Qt::QueuedConnection);
			});

		job->finished.store(true);

		if (shutting_down_.load())
			return;

		bool should_autoplay = false;
		std::string err_msg;
		std::string title_done;
		{
			std::lock_guard<std::mutex> lock(mtx_);
			for (auto it = items_.begin(); it != items_.end(); ++it) {
				if (it->id != job->item_id)
					continue;
				if (res.cancelled) {
					items_.erase(it);
				} else if (res.ok && res.buffer) {
					it->meta = res.metadata;
					it->buffer = res.buffer;
					it->live_bytes = res.buffer->size();
					it->status = RamItemStatus::Ready;
					it->progress = 100.0;
					it->status_text = (storage_mode == StorageMode::TempFile)
								  ? "Ready in temporary storage"
								  : "Ready in RAM";
					it->error_text.clear();
					should_autoplay = auto_play;
					title_done = it->meta.title;
				} else {
					it->status = RamItemStatus::Error;
					it->error_text = res.error;
					it->status_text = "Error: " + res.error;
					err_msg = res.error;
					title_done = it->meta.title;
				}
				break;
			}
		}

		bool was_cancelled = res.cancelled;
		QMetaObject::invokeMethod(
			this,
			[this, id = job->item_id, should_autoplay, was_cancelled, err_msg,
			 title_done, requested_source_name, progress_source, storage_mode]() {
				if (shutting_down_.load())
					return;
				cleanup_finished_jobs();
				emit libraryChanged();
				if (was_cancelled) {
					clear_source_prop_status_for_item_ui(id);
				} else if (!err_msg.empty()) {
					if (!progress_source.empty()) {
						update_source_prop_status_ui(
							progress_source, id,
							"Error: " + err_msg, true, true);
					}
					emit statusToast(QString::fromStdString(err_msg), true);
				} else if (should_autoplay) {
					play_item_on_source(id, requested_source_name);
				} else if (!title_done.empty()) {
					clear_source_prop_status_for_item_ui(id);
					QString where = (storage_mode == StorageMode::TempFile)
								? QStringLiteral("temporary storage")
								: QStringLiteral("RAM");
					emit statusToast(
						QStringLiteral("Loaded to %1: %2")
							.arg(where,
							     QString::fromStdString(title_done)),
						false);
				}
			},
			Qt::QueuedConnection);
	});

	return id;
}

void ReactManager::paste_clipboard_and_play(StorageMode storage_mode)
{
	QClipboard *cb = QApplication::clipboard();
	if (!cb)
		return;
	std::string text = trim_copy(cb->text().toStdString());
	if (text.empty()) {
		emit statusToast(QStringLiteral("Clipboard is empty."), true);
		return;
	}
	enqueue_url(text, true, storage_mode);
}

void ReactManager::cancel_download(uint64_t id)
{
	std::shared_ptr<DownloadJob> job;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		auto it = jobs_.find(id);
		if (it != jobs_.end()) {
			job = it->second;
			job->cancel_flag.store(true);
		}
		items_.erase(std::remove_if(items_.begin(), items_.end(),
					    [id](const RamVideoItem &x) { return x.id == id; }),
			     items_.end());
	}
	clear_source_prop_status_for_item_ui(id);
	emit libraryChanged();
}

void ReactManager::delete_item(uint64_t id)
{
	if (id == 0)
		return;

	// Cancel if still downloading
	{
		std::lock_guard<std::mutex> lock(mtx_);
		auto jit = jobs_.find(id);
		if (jit != jobs_.end())
			jit->second->cancel_flag.store(true);
	}

	clear_source_prop_status_for_item_ui(id);

	// Unload from any source currently playing this video
	RamReactSource::for_each_source([id](RamReactSource &src) {
		if (src.active_item_id() == id)
			src.unload_video();
	});

	size_t freed_bytes = 0;
	StorageMode freed_mode = StorageMode::Ram;
	std::string freed_title;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		for (auto it = items_.begin(); it != items_.end(); ++it) {
			if (it->id == id) {
				freed_title = it->meta.title;
				freed_mode = it->storage_mode;
				if (it->buffer) {
					freed_bytes = it->buffer->size();
					freed_mode = it->buffer->mode;
					it->buffer->release();
					it->buffer.reset();
				}
				items_.erase(it);
				break;
			}
		}
	}

	if (freed_bytes > 0) {
		const char *where =
			(freed_mode == StorageMode::TempFile) ? "temporary storage" : "RAM";
		ram_log(LOG_INFO, "Deleted video [%llu] '%s' from %s, freed %s",
			static_cast<unsigned long long>(id), freed_title.c_str(), where,
			format_bytes(freed_bytes).c_str());
		emit statusToast(QStringLiteral("Deleted from %1 (freed %2)")
					 .arg(QString::fromLatin1(where),
					      QString::fromStdString(format_bytes(freed_bytes))),
				 false);
	}
	emit libraryChanged();
}

void ReactManager::delete_current()
{
	uint64_t active_id = 0;
	std::string tgt = target_source_name();
	if (!tgt.empty()) {
		RamReactSource::with_source_by_name(
			tgt, [&](RamReactSource &src) { active_id = src.active_item_id(); });
	}
	if (active_id == 0) {
		RamReactSource::for_each_source([&](RamReactSource &src) {
			if (active_id == 0 && src.active_item_id() != 0)
				active_id = src.active_item_id();
		});
	}
	if (active_id != 0) {
		delete_item(active_id);
	} else if (!tgt.empty()) {
		uint64_t st_id = 0;
		{
			std::lock_guard<std::mutex> lock(mtx_);
			auto it = active_prop_status_item_.find(tgt);
			if (it != active_prop_status_item_.end())
				st_id = it->second;
		}
		if (st_id != 0) {
			clear_source_prop_status_for_item_ui(st_id);
			delete_item(st_id);
		}
	}
}

void ReactManager::clear_all()
{
	{
		std::lock_guard<std::mutex> lock(mtx_);
		for (auto &kv : jobs_)
			kv.second->cancel_flag.store(true);
		active_prop_status_item_.clear();
	}

	RamReactSource::for_each_source([](RamReactSource &src) {
		src.clear_properties_status(false);
		src.unload_video();
	});

	size_t total_freed = 0;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		for (auto &item : items_) {
			if (item.buffer) {
				total_freed += item.buffer->size();
				item.buffer->release();
				item.buffer.reset();
			}
		}
		items_.clear();
	}

	if (total_freed > 0) {
		emit statusToast(QStringLiteral("Cleared all videos (freed %1)")
					 .arg(QString::fromStdString(format_bytes(total_freed))),
				 false);
	}
	emit libraryChanged();
}

bool ReactManager::confirm_and_delete_item(uint64_t id, QWidget *parent)
{
	if (id == 0)
		return false;

	std::string title;
	size_t bytes = 0;
	StorageMode mode = StorageMode::Ram;
	bool found = false;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		for (const auto &it : items_) {
			if (it.id == id) {
				found = true;
				title = it.meta.title;
				bytes = it.total_bytes();
				mode = it.buffer ? it.buffer->mode : it.storage_mode;
				break;
			}
		}
	}
	if (!found)
		return false;

	QWidget *dlg_parent = parent;
	if (!dlg_parent)
		dlg_parent = static_cast<QWidget *>(obs_frontend_get_main_window());

	QMessageBox box(dlg_parent);
	box.setWindowTitle(QStringLiteral("Delete Video"));
	box.setIcon(QMessageBox::Warning);
	box.setText(QStringLiteral("Are you sure you want to delete \"%1\"?")
			    .arg(QString::fromStdString(title)));
	QString where = (mode == StorageMode::TempFile) ? QStringLiteral("temporary storage")
							: QStringLiteral("RAM");
	if (bytes > 0) {
		box.setInformativeText(
			QStringLiteral("This will stop playback and remove %1 from %2.")
				.arg(QString::fromStdString(format_bytes(bytes)), where));
	} else {
		box.setInformativeText(
			QStringLiteral("This will stop playback and remove the video from %1.")
				.arg(where));
	}
	QPushButton *del_btn = box.addButton(QStringLiteral("Delete"), QMessageBox::DestructiveRole);
	QPushButton *cancel_btn = box.addButton(QMessageBox::Cancel);
	box.setDefaultButton(cancel_btn);
	box.exec();
	if (box.clickedButton() != del_btn)
		return false;

	delete_item(id);
	return true;
}

bool ReactManager::confirm_and_delete_for_source(const std::string &source_name, QWidget *parent)
{
	uint64_t active_id = 0;
	if (!source_name.empty()) {
		RamReactSource::with_source_by_name(
			source_name, [&](RamReactSource &src) { active_id = src.active_item_id(); });
	}
	if (active_id != 0)
		return confirm_and_delete_item(active_id, parent);

	uint64_t status_id = 0;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		auto it = active_prop_status_item_.find(source_name);
		if (it != active_prop_status_item_.end())
			status_id = it->second;
	}
	if (status_id != 0)
		return confirm_and_delete_item(status_id, parent);

	return false;
}

bool ReactManager::confirm_and_clear_all(QWidget *parent)
{
	size_t count = 0;
	size_t ram = 0;
	size_t disk = 0;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		count = items_.size();
		for (const auto &it : items_) {
			ram += it.ram_bytes();
			disk += it.disk_bytes();
		}
	}
	if (count == 0)
		return false;

	QWidget *dlg_parent = parent;
	if (!dlg_parent)
		dlg_parent = static_cast<QWidget *>(obs_frontend_get_main_window());

	QMessageBox box(dlg_parent);
	box.setWindowTitle(QStringLiteral("Delete All Videos"));
	box.setIcon(QMessageBox::Warning);
	box.setText(QStringLiteral("Are you sure you want to delete all %1 loaded video(s)?")
			    .arg(count));
	box.setInformativeText(
		QStringLiteral("This will stop playback and free %1 total.")
			.arg(QString::fromStdString(format_bytes(ram + disk))));
	QPushButton *del_btn =
		box.addButton(QStringLiteral("Delete All"), QMessageBox::DestructiveRole);
	QPushButton *cancel_btn = box.addButton(QMessageBox::Cancel);
	box.setDefaultButton(cancel_btn);
	box.exec();
	if (box.clickedButton() != del_btn)
		return false;

	clear_all();
	return true;
}

std::vector<RamVideoItem> ReactManager::snapshot_items() const
{
	std::lock_guard<std::mutex> lock(mtx_);
	return items_;
}

size_t ReactManager::total_ram_bytes() const
{
	std::lock_guard<std::mutex> lock(mtx_);
	size_t total = 0;
	for (const auto &it : items_)
		total += it.ram_bytes();
	return total;
}

size_t ReactManager::total_disk_bytes() const
{
	std::lock_guard<std::mutex> lock(mtx_);
	size_t total = 0;
	for (const auto &it : items_)
		total += it.disk_bytes();
	return total;
}

std::vector<std::string> ReactManager::available_sources() const
{
	return RamReactSource::list_source_names();
}

std::string ReactManager::target_source_name() const
{
	std::lock_guard<std::mutex> lock(mtx_);
	return target_source_name_;
}

void ReactManager::set_target_source_name(const std::string &name)
{
	{
		std::lock_guard<std::mutex> lock(mtx_);
		target_source_name_ = name;
		settings_.preferred_source_name = name;
	}
	save_settings();
	emit sourcesChanged();
}

std::string ReactManager::create_source_in_current_scene(const std::string &requested_name)
{
	obs_source_t *scene_source = obs_frontend_get_current_scene();
	if (!scene_source) {
		emit statusToast(QStringLiteral("No active OBS scene to add React Video Loader source."),
				 true);
		return {};
	}
	obs_scene_t *scene = obs_scene_from_source(scene_source);
	if (!scene) {
		obs_source_release(scene_source);
		return {};
	}

	std::string desired = requested_name.empty() ? "React Video Loader" : requested_name;
	std::string unique_name = make_unique_obs_source_name(desired);

	obs_source_t *new_src = obs_source_create(kSourceId, unique_name.c_str(), nullptr, nullptr);
	if (!new_src) {
		obs_source_release(scene_source);
		emit statusToast(QStringLiteral("Failed to create React Video Loader source."), true);
		return {};
	}

	ReactSettings s = settings();
	if (s.auto_monitor_audio) {
		set_source_monitoring_compat(new_src, true);
	}

	obs_sceneitem_t *item = obs_scene_add(scene, new_src);
	if (item) {
		struct obs_video_info ovi = {};
		if (obs_get_video_info(&ovi) && ovi.base_width > 0 && ovi.base_height > 0) {
			struct vec2 bounds = {
				static_cast<float>(ovi.base_width),
				static_cast<float>(ovi.base_height),
			};
			struct vec2 pos = {0.0f, 0.0f};
			obs_sceneitem_set_pos(item, &pos);
			obs_sceneitem_set_alignment(item, OBS_ALIGN_TOP | OBS_ALIGN_LEFT);
			obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
			obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
			obs_sceneitem_set_bounds(item, &bounds);
		}
		obs_sceneitem_set_visible(item, true);
	}

	obs_source_release(new_src);
	obs_source_release(scene_source);

	set_target_source_name(unique_name);
	ram_log(LOG_INFO, "Auto-created '%s' in current scene", unique_name.c_str());
	return unique_name;
}

std::string ReactManager::ensure_target_source_ui()
{
	auto names = RamReactSource::list_source_names();
	std::string cur = target_source_name();
	if (!cur.empty() && std::find(names.begin(), names.end(), cur) != names.end())
		return cur;
	if (!names.empty()) {
		set_target_source_name(names.front());
		return names.front();
	}
	return create_source_in_current_scene("React Video Loader");
}

bool ReactManager::play_item(uint64_t id)
{
	return play_item_on_source(id, "");
}

bool ReactManager::play_item_on_source(uint64_t id, const std::string &requested_source_name)
{
	std::shared_ptr<const RamMediaBuffer> buf;
	VideoMetadata meta;
	bool auto_del_prev = false;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		auto_del_prev = settings_.auto_delete_previous;
		for (const auto &it : items_) {
			if (it.id == id && it.status == RamItemStatus::Ready && it.buffer) {
				buf = it.buffer;
				meta = it.meta;
				break;
			}
		}
	}

	if (!buf || buf->empty())
		return false;

	std::string src_name;
	if (!requested_source_name.empty()) {
		auto names = RamReactSource::list_source_names();
		if (std::find(names.begin(), names.end(), requested_source_name) != names.end()) {
			src_name = requested_source_name;
			set_target_source_name(src_name);
		}
	}
	if (src_name.empty())
		src_name = ensure_target_source_ui();
	if (src_name.empty())
		return false;

	{
		std::lock_guard<std::mutex> lock(mtx_);
		active_prop_status_item_.erase(src_name);
	}

	uint64_t prev_id = 0;
	bool loaded = false;
	RamReactSource::with_source_by_name(src_name, [&](RamReactSource &src) {
		prev_id = src.active_item_id();
		loaded = src.load_video(id, buf, meta, true);
	});

	if (loaded) {
		// Ensure scene item is visible in current scene (including inside groups)
		obs_source_t *scene_source = obs_frontend_get_current_scene();
		if (scene_source) {
			obs_scene_t *scene = obs_scene_from_source(scene_source);
			if (scene) {
				obs_sceneitem_t *si =
					obs_scene_find_source_recursive(scene, src_name.c_str());
				if (si && !obs_sceneitem_visible(si))
					obs_sceneitem_set_visible(si, true);
			}
			obs_source_release(scene_source);
		}

		if (auto_del_prev && prev_id != 0 && prev_id != id) {
			delete_item(prev_id);
		}
		emit libraryChanged();
		emit statusToast(QStringLiteral("Playing: %1").arg(QString::fromStdString(meta.title)),
				 false);
	}
	return loaded;
}

void ReactManager::toggle_play_pause()
{
	toggle_play_pause_for_source(target_source_name());
}

void ReactManager::toggle_play_pause_for_source(const std::string &source_name)
{
	if (!source_name.empty()) {
		RamReactSource::with_source_by_name(
			source_name, [](RamReactSource &src) { src.toggle_play_pause(); });
	}
}

void ReactManager::set_paused(bool paused)
{
	std::string tgt = target_source_name();
	if (!tgt.empty()) {
		RamReactSource::with_source_by_name(
			tgt, [paused](RamReactSource &src) { src.set_paused(paused); });
	}
}

void ReactManager::stop_playback()
{
	std::string tgt = target_source_name();
	if (!tgt.empty()) {
		RamReactSource::with_source_by_name(tgt, [](RamReactSource &src) { src.stop(); });
	}
}

void ReactManager::restart_playback()
{
	std::string tgt = target_source_name();
	if (!tgt.empty()) {
		RamReactSource::with_source_by_name(tgt, [](RamReactSource &src) { src.restart(); });
	}
}

void ReactManager::seek_ms(int64_t ms)
{
	std::string tgt = target_source_name();
	if (!tgt.empty()) {
		RamReactSource::with_source_by_name(
			tgt, [ms](RamReactSource &src) { src.seek_ms(ms); });
	}
}

void ReactManager::seek_relative_ms(int64_t delta_ms)
{
	std::string tgt = target_source_name();
	if (!tgt.empty()) {
		RamReactSource::with_source_by_name(
			tgt, [delta_ms](RamReactSource &src) { src.seek_relative_ms(delta_ms); });
	}
}

void ReactManager::set_scrubbing(bool active)
{
	std::string tgt = target_source_name();
	if (!tgt.empty()) {
		RamReactSource::with_source_by_name(
			tgt, [active](RamReactSource &src) { src.set_scrubbing(active); });
	}
}

void ReactManager::set_speed(double speed)
{
	std::string tgt = target_source_name();
	if (!tgt.empty()) {
		RamReactSource::with_source_by_name(
			tgt, [speed](RamReactSource &src) { src.set_speed(speed); });
	}
}

void ReactManager::set_loop(bool loop)
{
	std::string tgt = target_source_name();
	if (!tgt.empty()) {
		RamReactSource::with_source_by_name(
			tgt, [loop](RamReactSource &src) { src.set_loop(loop); });
	}
}

void ReactManager::set_monitoring_enabled(bool enabled)
{
	std::string tgt = target_source_name();
	if (tgt.empty())
		return;
	obs_source_t *src = obs_get_source_by_name(tgt.c_str());
	if (!src)
		return;
	set_source_monitoring_compat(src, enabled);
	obs_source_release(src);
}

PlaybackSnapshot ReactManager::playback_snapshot() const
{
	std::string tgt = target_source_name();
	if (tgt.empty()) {
		auto names = RamReactSource::list_source_names();
		if (!names.empty())
			tgt = names.front();
	}
	return playback_snapshot_for_source(tgt);
}

PlaybackSnapshot ReactManager::playback_snapshot_for_source(const std::string &tgt) const
{
	PlaybackSnapshot snap;
	if (tgt.empty())
		return snap;

	RamReactSource::with_source_by_name(tgt, [&](RamReactSource &src) {
		snap.has_source = true;
		snap.source_name = src.name();
		snap.active_item_id = src.active_item_id();
		snap.state = src.state();
		snap.position_ms = src.position_ms();
		snap.duration_ms = src.duration_ms();
		snap.speed = src.speed();
		snap.loop = src.looping();
		if (src.obs_source())
			snap.monitoring_enabled = get_source_monitoring_compat(src.obs_source());
	});

	if (snap.active_item_id != 0) {
		std::lock_guard<std::mutex> lock(mtx_);
		for (const auto &it : items_) {
			if (it.id == snap.active_item_id) {
				snap.title = it.meta.title;
				std::string sub;
				if (it.meta.width > 0 && it.meta.height > 0)
					sub += std::to_string(it.meta.width) + "x" +
					       std::to_string(it.meta.height);
				if (it.buffer) {
					if (!sub.empty())
						sub += "  •  ";
					sub += format_bytes(it.buffer->size()) +
					       (it.buffer->mode == StorageMode::TempFile
							? " in Temp"
							: " in RAM");
				}
				if (!it.meta.extractor.empty()) {
					if (!sub.empty())
						sub += "  •  ";
					sub += it.meta.extractor;
				}
				snap.subtitle = sub;
				break;
			}
		}
	}

	return snap;
}

void ReactManager::update_yt_dlp_async()
{
	bool expected = false;
	if (!updating_tools_.compare_exchange_strong(expected, true))
		return;

	if (tool_update_thread_.joinable())
		tool_update_thread_.join();

	std::string dir = user_tools_dir_;
	tool_update_thread_ = std::thread([this, dir]() {
		std::string err;
		bool ok = RamDownloader::update_yt_dlp(
			dir, shutting_down_,
			[this](const std::string &msg) {
				if (shutting_down_.load())
					return;
				QMetaObject::invokeMethod(
					this,
					[this, q = QString::fromStdString(msg)]() {
						emit toolUpdateStatus(q, false, true);
					},
					Qt::QueuedConnection);
			},
			err);

		updating_tools_.store(false);
		if (shutting_down_.load())
			return;
		QString final_msg = ok ? QStringLiteral("yt-dlp updated successfully!")
				       : QString::fromStdString("Update failed: " + err);
		QMetaObject::invokeMethod(
			this,
			[this, final_msg, ok]() { emit toolUpdateStatus(final_msg, true, ok); },
			Qt::QueuedConnection);
	});
}

std::string ReactManager::auto_cookies_file_path() const
{
	if (config_dir_.empty())
		return {};
	return (fs::u8path(config_dir_) / "youtube-cookies.txt").u8string();
}

std::string ReactManager::auto_cookies_profile_dir() const
{
	if (config_dir_.empty())
		return {};
	return (fs::u8path(config_dir_) / "yt-login-profile").u8string();
}

void ReactManager::clear_saved_cookies()
{
	std::error_code ec;
	const std::string ck_path = auto_cookies_file_path();
	const std::string prof_dir = auto_cookies_profile_dir();
	if (!ck_path.empty())
		fs::remove(fs::u8path(ck_path), ec);
	if (!prof_dir.empty())
		fs::remove_all(fs::u8path(prof_dir), ec);

	ReactSettings s = settings();
	s.cookies_file.clear();
	s.cookies_browser.clear();
	update_settings(s);
	emit statusToast(QStringLiteral("Saved YouTube cookies cleared."), false);
}

bool ReactManager::run_auto_youtube_cookies_dialog(QWidget *parent, std::string *feedback_out)
{
	if (shutting_down_.load())
		return false;

	bool expected = false;
	if (!running_auto_cookies_.compare_exchange_strong(expected, true)) {
		if (feedback_out)
			*feedback_out = "YouTube cookie setup is already open.";
		return false;
	}

	struct ScopeReset {
		std::atomic<bool> &flag;
		~ScopeReset() { flag.store(false); }
	} reset_guard{running_auto_cookies_};

	QWidget *dlg_parent = parent;
	if (!dlg_parent)
		dlg_parent = QApplication::activeModalWidget();
	if (!dlg_parent)
		dlg_parent = QApplication::activeWindow();
	if (!dlg_parent)
		dlg_parent = static_cast<QWidget *>(obs_frontend_get_main_window());

	const std::string out_cookies = auto_cookies_file_path();
	const std::string profile_dir = auto_cookies_profile_dir();
	if (out_cookies.empty() || profile_dir.empty()) {
		std::string err = "Plugin config folder is unavailable.";
		if (feedback_out)
			*feedback_out = err;
		return false;
	}

	const ToolPaths tp = current_tool_paths();

	QDialog dlg(dlg_parent);
	dlg.setWindowTitle(QStringLiteral("Auto Setup YouTube Cookies"));
	dlg.setMinimumWidth(460);
	dlg.setModal(true);

	auto *lay = new QVBoxLayout(&dlg);
	lay->setSpacing(10);

	auto *intro = new QLabel(QStringLiteral("<b>Setting up YouTube cookies...</b>"), &dlg);
	intro->setWordWrap(true);
	lay->addWidget(intro);

	auto *status_lbl = new QLabel(QStringLiteral("Checking browser..."), &dlg);
	status_lbl->setWordWrap(true);
	lay->addWidget(status_lbl);

	auto *bar = new QProgressBar(&dlg);
	bar->setRange(0, 0);
	bar->setTextVisible(false);
	bar->setFixedHeight(10);
	lay->addWidget(bar);

	auto *btn_row = new QHBoxLayout();
	auto *btn_save_now = new QPushButton(QStringLiteral("Save Cookies Now"), &dlg);
	btn_save_now->setToolTip(QStringLiteral(
		"Manually capture cookies right now if you are already signed in on YouTube"));
	btn_save_now->setVisible(false);
	auto *btn_cancel = new QPushButton(QStringLiteral("Cancel"), &dlg);
	btn_row->addStretch(1);
	btn_row->addWidget(btn_save_now);
	btn_row->addWidget(btn_cancel);
	lay->addLayout(btn_row);

	std::atomic<bool> cancel_flag{false};
	std::atomic<bool> force_save_now{false};
	AutoCookieResult res;

	QObject::connect(btn_save_now, &QPushButton::clicked, &dlg,
			 [&force_save_now, status_lbl]() {
				 force_save_now.store(true);
				 status_lbl->setText(QStringLiteral("Saving YouTube cookies..."));
			 });
	QObject::connect(btn_cancel, &QPushButton::clicked, &dlg, [&cancel_flag, &dlg]() {
		cancel_flag.store(true);
		dlg.reject();
	});

	QPointer<QLabel> intro_guard(intro);
	QPointer<QLabel> status_guard(status_lbl);
	QPointer<QPushButton> save_btn_guard(btn_save_now);

	// Note: worker is strictly joined BEFORE dlg is destroyed, so &dlg stays valid throughout.
	std::thread worker([&]() {
		res = AutoCookieHelper::run_smart_youtube_cookie_setup(
			tp.yt_dlp_path, profile_dir, out_cookies, cancel_flag, force_save_now,
			[&dlg, status_guard](const std::string &st) {
				QString qs = QString::fromStdString(st);
				QMetaObject::invokeMethod(
					&dlg,
					[status_guard, qs]() {
						if (status_guard)
							status_guard->setText(qs);
					},
					Qt::QueuedConnection);
			},
			[&dlg, intro_guard, save_btn_guard](const std::string &browser_name) {
				QString qb = QString::fromStdString(browser_name);
				QMetaObject::invokeMethod(
					&dlg,
					[intro_guard, save_btn_guard, qb]() {
						if (intro_guard) {
							intro_guard->setText(
								QStringLiteral(
									"<b>Sign in to YouTube in %1</b><br>"
									"Cookies save automatically once YouTube loads.")
									.arg(qb));
						}
						if (save_btn_guard)
							save_btn_guard->setVisible(true);
					},
					Qt::QueuedConnection);
			});

		QMetaObject::invokeMethod(&dlg, [&dlg]() { dlg.accept(); }, Qt::QueuedConnection);
	});

	dlg.exec();
	cancel_flag.store(true);
	if (worker.joinable())
		worker.join();

	if (res.ok) {
		ReactSettings s = settings();
		std::string msg;
		if (res.source == AutoCookieSource::FirefoxBrowser) {
			s.cookies_browser = res.cookies_browser;
			s.cookies_file.clear();
			msg = "Using your existing Firefox YouTube cookies automatically (" +
			      std::to_string(res.cookie_count) + " cookies). Ready to load YouTube videos!";
		} else if (res.source == AutoCookieSource::DownloadsImport) {
			s.cookies_file = res.cookies_file_utf8;
			s.cookies_browser.clear();
			msg = "Imported YouTube cookies automatically from " + res.browser_used + " (" +
			      std::to_string(res.cookie_count) + " cookies). Ready to load YouTube videos!";
		} else {
			s.cookies_file = res.cookies_file_utf8;
			s.cookies_browser.clear();
			msg = "YouTube cookies saved automatically (" +
			      std::to_string(res.cookie_count) + " cookies via " + res.browser_used +
			      "). Click Load to download your video!";
		}
		update_settings(s);

		emit statusToast(QString::fromStdString(msg), false);
		if (feedback_out)
			*feedback_out = msg;
		return true;
	}

	if (res.cancelled) {
		if (feedback_out)
			*feedback_out = "YouTube cookie setup cancelled.";
		return false;
	}

	std::string err = res.error.empty() ? "Failed to capture YouTube cookies." : res.error;
	QMessageBox::warning(dlg_parent, QStringLiteral("Auto Setup YouTube Cookies"),
			     QString::fromStdString(err));
	if (feedback_out)
		*feedback_out = err;
	return false;
}

void ReactManager::register_hotkeys()
{
	hk_play_pause_ = obs_hotkey_register_frontend(
		"ram_react.play_pause", obs_module_text("RamReact.Hotkey.PlayPause"),
		[](void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
			if (pressed)
				static_cast<ReactManager *>(data)->toggle_play_pause();
		},
		this);

	hk_rewind_ = obs_hotkey_register_frontend(
		"ram_react.rewind_5s", obs_module_text("RamReact.Hotkey.Rewind"),
		[](void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
			if (pressed)
				static_cast<ReactManager *>(data)->seek_relative_ms(-5000);
		},
		this);

	hk_forward_ = obs_hotkey_register_frontend(
		"ram_react.forward_5s", obs_module_text("RamReact.Hotkey.Forward"),
		[](void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
			if (pressed)
				static_cast<ReactManager *>(data)->seek_relative_ms(5000);
		},
		this);

	hk_restart_ = obs_hotkey_register_frontend(
		"ram_react.restart", obs_module_text("RamReact.Hotkey.Restart"),
		[](void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
			if (pressed)
				static_cast<ReactManager *>(data)->restart_playback();
		},
		this);

	hk_delete_ = obs_hotkey_register_frontend(
		"ram_react.delete_current", obs_module_text("RamReact.Hotkey.DeleteCurrent"),
		[](void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
			if (!pressed)
				return;
			auto *mgr = static_cast<ReactManager *>(data);
			QMetaObject::invokeMethod(
				mgr, [mgr]() { mgr->delete_current(); }, Qt::QueuedConnection);
		},
		this);

	hk_paste_play_ = obs_hotkey_register_frontend(
		"ram_react.paste_and_play", obs_module_text("RamReact.Hotkey.PasteAndPlay"),
		[](void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
			if (!pressed)
				return;
			auto *mgr = static_cast<ReactManager *>(data);
			QMetaObject::invokeMethod(
				mgr, [mgr]() { mgr->paste_clipboard_and_play(); },
				Qt::QueuedConnection);
		},
		this);
}

void ReactManager::unregister_hotkeys()
{
	auto unreg = [](obs_hotkey_id &id) {
		if (id != OBS_INVALID_HOTKEY_ID) {
			obs_hotkey_unregister(id);
			id = OBS_INVALID_HOTKEY_ID;
		}
	};
	unreg(hk_play_pause_);
	unreg(hk_rewind_);
	unreg(hk_forward_);
	unreg(hk_restart_);
	unreg(hk_delete_);
	unreg(hk_paste_play_);
}

void ReactManager::on_frontend_save(obs_data_t *save_data, bool saving, void *private_data)
{
	auto *mgr = static_cast<ReactManager *>(private_data);
	if (!mgr || !save_data)
		return;

	auto save_load_hk = [&](const char *key, obs_hotkey_id id) {
		if (id == OBS_INVALID_HOTKEY_ID)
			return;
		if (saving) {
			obs_data_array_t *arr = obs_hotkey_save(id);
			obs_data_set_array(save_data, key, arr);
			obs_data_array_release(arr);
		} else {
			obs_data_array_t *arr = obs_data_get_array(save_data, key);
			if (arr) {
				obs_hotkey_load(id, arr);
				obs_data_array_release(arr);
			}
		}
	};

	save_load_hk("ram_react.hk.play_pause", mgr->hk_play_pause_);
	save_load_hk("ram_react.hk.rewind_5s", mgr->hk_rewind_);
	save_load_hk("ram_react.hk.forward_5s", mgr->hk_forward_);
	save_load_hk("ram_react.hk.restart", mgr->hk_restart_);
	save_load_hk("ram_react.hk.delete_current", mgr->hk_delete_);
	save_load_hk("ram_react.hk.paste_and_play", mgr->hk_paste_play_);
}

void ReactManager::update_source_prop_status_ui(const std::string &source_name, uint64_t item_id,
						const std::string &text, bool is_error,
						bool force_refresh)
{
	if (source_name.empty())
		return;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		auto it = active_prop_status_item_.find(source_name);
		if (it != active_prop_status_item_.end() && it->second > item_id)
			return;
		active_prop_status_item_[source_name] = item_id;
	}

	RamReactSource::with_source_by_name(source_name, [&](RamReactSource &src) {
		src.set_properties_status(text, is_error, force_refresh);
	});
}

void ReactManager::clear_source_prop_status_for_item_ui(uint64_t item_id)
{
	std::vector<std::string> to_clear;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		for (auto it = active_prop_status_item_.begin();
		     it != active_prop_status_item_.end();) {
			if (it->second == item_id) {
				to_clear.push_back(it->first);
				it = active_prop_status_item_.erase(it);
			} else {
				++it;
			}
		}
	}
	for (const auto &name : to_clear) {
		RamReactSource::with_source_by_name(
			name, [](RamReactSource &src) { src.clear_properties_status(true); });
	}
}

void ReactManager::on_frontend_event(enum obs_frontend_event event, void *private_data)
{
	auto *mgr = static_cast<ReactManager *>(private_data);
	if (!mgr)
		return;
	if (event == OBS_FRONTEND_EVENT_EXIT) {
		mgr->shutdown();
	}
}

} // namespace ramreact
