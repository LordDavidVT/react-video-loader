#include "ram-source.hpp"
#include "plugin-support.h"

#include <QApplication>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QTimer>
#include <QWidget>

#include <util/platform.h>

#include <algorithm>
#include <cctype>
#include <cstring>

namespace ramreact {
namespace {

std::mutex g_registry_mtx;
std::vector<RamReactSource *> g_sources;
std::function<void()> g_sources_changed_cb;
std::function<void(const std::string &, const std::string &, int, StorageMode)> g_url_request_cb;
std::function<void(const std::string &, uint64_t)> g_delete_request_cb;
std::function<bool(std::string &)> g_auto_cookies_cb;

bool is_cookie_error_text(const std::string &text)
{
	std::string low;
	low.reserve(text.size());
	for (unsigned char c : text)
		low.push_back(static_cast<char>(std::tolower(c)));
	return low.find("cookie") != std::string::npos ||
	       low.find("sign-in") != std::string::npos ||
	       low.find("sign in") != std::string::npos;
}

std::string trim_str(const std::string &s)
{
	size_t b = 0;
	while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])))
		++b;
	size_t e = s.size();
	while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
		--e;
	return s.substr(b, e - b);
}

void notify_sources_changed()
{
	std::function<void()> cb;
	{
		std::lock_guard<std::mutex> lock(g_registry_mtx);
		cb = g_sources_changed_cb;
	}
	if (cb)
		cb();
}

enum video_format to_obs_video_format(PixelFormat pf)
{
	switch (pf) {
	case PixelFormat::I420:
		return VIDEO_FORMAT_I420;
	case PixelFormat::NV12:
		return VIDEO_FORMAT_NV12;
	case PixelFormat::I422:
		return VIDEO_FORMAT_I422;
	case PixelFormat::I444:
		return VIDEO_FORMAT_I444;
	case PixelFormat::BGRA:
		return VIDEO_FORMAT_BGRA;
	default:
		return VIDEO_FORMAT_I420;
	}
}

enum obs_media_state to_obs_media_state(PlayerState s)
{
	switch (s) {
	case PlayerState::Playing:
		return OBS_MEDIA_STATE_PLAYING;
	case PlayerState::Paused:
		return OBS_MEDIA_STATE_PAUSED;
	case PlayerState::Stopped:
		return OBS_MEDIA_STATE_STOPPED;
	case PlayerState::Ended:
		return OBS_MEDIA_STATE_ENDED;
	case PlayerState::Error:
		return OBS_MEDIA_STATE_ERROR;
	case PlayerState::None:
	default:
		return OBS_MEDIA_STATE_NONE;
	}
}

const char *source_get_name(void *)
{
	return obs_module_text("RamReact.SourceName");
}

void *source_create(obs_data_t *settings, obs_source_t *source)
{
	return new RamReactSource(settings, source);
}

void source_destroy(void *data)
{
	delete static_cast<RamReactSource *>(data);
}

void source_update(void *data, obs_data_t *settings)
{
	static_cast<RamReactSource *>(data)->update(settings);
}

void source_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "video_url", "");
	obs_data_set_default_int(settings, "max_height", -1);
	obs_data_set_default_bool(settings, "loop", false);
	obs_data_set_default_bool(settings, "clear_on_stop", true);
}

bool on_url_prop_modified(void *priv, obs_properties_t *, obs_property_t *, obs_data_t *settings)
{
	auto *self = static_cast<RamReactSource *>(priv);
	if (self && settings) {
		const char *u = obs_data_get_string(settings, "video_url");
		self->on_dialog_url_edited(u ? u : "");
	}
	return false;
}

bool on_quality_prop_modified(void *priv, obs_properties_t *, obs_property_t *, obs_data_t *settings)
{
	auto *self = static_cast<RamReactSource *>(priv);
	if (self && settings) {
		int mh = static_cast<int>(obs_data_get_int(settings, "max_height"));
		self->on_dialog_quality_edited(mh);
	}
	return false;
}

bool on_load_ram_button_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	auto *self = static_cast<RamReactSource *>(data);
	if (!self)
		return false;
	std::string feedback;
	bool ok = self->trigger_load_from_properties(StorageMode::Ram, feedback);
	if (obs_property_t *info = obs_properties_get(props, "status_info")) {
		obs_property_set_description(info, feedback.c_str());
		obs_property_text_set_info_type(info,
						ok ? OBS_TEXT_INFO_NORMAL : OBS_TEXT_INFO_WARNING);
		return true;
	}
	return false;
}

bool on_load_temp_button_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	auto *self = static_cast<RamReactSource *>(data);
	if (!self)
		return false;
	std::string feedback;
	bool ok = self->trigger_load_from_properties(StorageMode::TempFile, feedback);
	if (obs_property_t *info = obs_properties_get(props, "status_info")) {
		obs_property_set_description(info, feedback.c_str());
		obs_property_text_set_info_type(info,
						ok ? OBS_TEXT_INFO_NORMAL : OBS_TEXT_INFO_WARNING);
		return true;
	}
	return false;
}

bool on_delete_button_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	auto *self = static_cast<RamReactSource *>(data);
	if (!self)
		return false;

	if (self->active_item_id() == 0) {
		if (obs_property_t *info = obs_properties_get(props, "status_info")) {
			obs_property_set_description(info, "No video loaded to delete.");
			obs_property_text_set_info_type(info, OBS_TEXT_INFO_NORMAL);
			return true;
		}
		return false;
	}

	// Defer modal dialog + obs_source_update_properties out of WidgetInfo::ButtonClicked so
	// OBS can never destroy `props` / `WidgetInfo` while this callback is still on the stack.
	std::string src_name = self->name();
	QTimer::singleShot(0, QApplication::instance(), [src_name]() {
		bool has_video = false;
		std::string summary;
		RamReactSource::with_source_by_name(src_name, [&](RamReactSource &src) {
			if (src.active_item_id() != 0) {
				has_video = true;
				bool dummy_err = false;
				summary = src.status_summary(dummy_err);
			}
		});
		if (!has_video)
			return;

		QWidget *parent = QApplication::activeModalWidget();
		if (!parent)
			parent = QApplication::activeWindow();

		QMessageBox box(parent);
		box.setWindowTitle(QStringLiteral("Delete Video"));
		box.setIcon(QMessageBox::Warning);
		box.setText(QStringLiteral("Are you sure you want to delete this video?"));
		box.setInformativeText(QString::fromStdString(summary));
		QPushButton *del_btn =
			box.addButton(QStringLiteral("Delete"), QMessageBox::DestructiveRole);
		QPushButton *cancel_btn = box.addButton(QMessageBox::Cancel);
		box.setDefaultButton(cancel_btn);
		box.exec();
		if (box.clickedButton() != del_btn)
			return;

		RamReactSource::with_source_by_name(src_name, [](RamReactSource &src) {
			src.trigger_delete_from_properties();
			src.set_properties_status("Video deleted.", false, true);
		});
	});
	return false;
}

bool on_auto_cookies_button_clicked(obs_properties_t *, obs_property_t *, void *data)
{
	auto *self = static_cast<RamReactSource *>(data);
	if (!self)
		return false;

	std::function<bool(std::string &)> cb;
	{
		std::lock_guard<std::mutex> lock(g_registry_mtx);
		cb = g_auto_cookies_cb;
	}
	if (!cb)
		return false;

	// Defer modal dialog out of WidgetInfo::ButtonClicked so obs_source_update_properties()
	// can safely reload the Properties view after the dialog closes without UAF on `props`.
	std::string src_name = self->name();
	QTimer::singleShot(0, QApplication::instance(), [src_name, cb]() {
		std::string feedback;
		bool ok = cb(feedback);
		if (!feedback.empty() || ok) {
			RamReactSource::with_source_by_name(src_name, [&](RamReactSource &src) {
				src.set_properties_status(feedback, !ok, true);
			});
		}
	});
	return false;
}

obs_properties_t *source_get_properties(void *data)
{
	auto *self = static_cast<RamReactSource *>(data);

	obs_properties_t *props = obs_properties_create();
	obs_properties_set_flags(props, OBS_PROPERTIES_DEFER_UPDATE);

	obs_property_t *url_p = obs_properties_add_text(
		props, "video_url", obs_module_text("RamReact.VideoUrl"), OBS_TEXT_DEFAULT);
	obs_property_set_long_description(url_p, obs_module_text("RamReact.VideoUrlTip"));
	if (self)
		obs_property_set_modified_callback2(url_p, &on_url_prop_modified, self);

	obs_property_t *qual_p = obs_properties_add_list(
		props, "max_height", obs_module_text("RamReact.MaxQuality"),
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(qual_p, obs_module_text("RamReact.Quality.Dock"), -1);
	obs_property_list_add_int(qual_p, "1080p", 1080);
	obs_property_list_add_int(qual_p, "720p", 720);
	obs_property_list_add_int(qual_p, "1440p", 1440);
	obs_property_list_add_int(qual_p, obs_module_text("RamReact.Quality.Best"), 0);
	obs_property_list_add_int(qual_p, "480p", 480);
	if (self)
		obs_property_set_modified_callback2(qual_p, &on_quality_prop_modified, self);

	if (self) {
		obs_properties_add_button2(props, "load_video_btn",
					   obs_module_text("RamReact.LoadRamButton"),
					   &on_load_ram_button_clicked, self);
		obs_properties_add_button2(props, "load_temp_btn",
					   obs_module_text("RamReact.LoadTempButton"),
					   &on_load_temp_button_clicked, self);
		obs_properties_add_button2(props, "delete_video_btn",
					   obs_module_text("RamReact.DeleteButton"),
					   &on_delete_button_clicked, self);

		bool is_err = false;
		std::string status = self->status_summary(is_err);
		obs_property_t *info_p =
			obs_properties_add_text(props, "status_info", status.c_str(), OBS_TEXT_INFO);
		obs_property_text_set_info_type(
			info_p, is_err ? OBS_TEXT_INFO_ERROR : OBS_TEXT_INFO_NORMAL);
		obs_property_text_set_info_word_wrap(info_p, true);

		if (is_err && is_cookie_error_text(status)) {
			obs_properties_add_button2(props, "auto_cookies_btn",
						   obs_module_text("RamReact.AutoCookiesButton"),
						   &on_auto_cookies_button_clicked, self);
		}
	}

	obs_properties_add_bool(props, "loop", obs_module_text("RamReact.Loop"));
	obs_properties_add_bool(props, "clear_on_stop",
				obs_module_text("RamReact.ClearOnStop"));
	return props;
}

void source_media_play_pause(void *data, bool pause)
{
	static_cast<RamReactSource *>(data)->set_paused(pause);
}

void source_media_restart(void *data)
{
	static_cast<RamReactSource *>(data)->restart();
}

void source_media_stop(void *data)
{
	static_cast<RamReactSource *>(data)->stop();
}

int64_t source_media_get_duration(void *data)
{
	return static_cast<RamReactSource *>(data)->duration_ms();
}

int64_t source_media_get_time(void *data)
{
	return static_cast<RamReactSource *>(data)->position_ms();
}

void source_media_set_time(void *data, int64_t ms)
{
	static_cast<RamReactSource *>(data)->seek_ms(ms);
}

enum obs_media_state source_media_get_state(void *data)
{
	return to_obs_media_state(static_cast<RamReactSource *>(data)->state());
}

} // namespace

RamReactSource::RamReactSource(obs_data_t *settings, obs_source_t *source) : source_(source)
{
	if (source_) {
		// Unbuffered + decoupled async video: OBS displays every frame on the very next
		// render tick (<16ms) with ZERO queued frames, making Play/Pause and scrubbing instant!
		obs_source_set_async_unbuffered(source_, true);
		obs_source_set_async_decoupled(source_, true);
	}

	PlayerCallbacks cb;
	cb.get_time_ns = []() -> uint64_t { return os_gettime_ns(); };
	cb.on_video_frame = [this](const DecodedVideoFrame &f) { handle_video_frame(f); };
	cb.on_audio_frame = [this](const DecodedAudioFrame &a) { handle_audio_frame(a); };
	cb.on_clear_frame = [this]() { handle_clear_frame(); };
	cb.on_state_changed = [this](PlayerState s) { handle_state_changed(s); };

	player_ = std::make_unique<RamPlayer>(std::move(cb));

	// Initialize saved settings without auto-downloading stale URLs on cold OBS startup
	if (settings) {
		player_->set_loop(obs_data_get_bool(settings, "loop"));
		player_->set_clear_on_stop(obs_data_get_bool(settings, "clear_on_stop"));
		const char *saved_url = obs_data_get_string(settings, "video_url");
		std::lock_guard<std::mutex> lock(prop_mtx_);
		last_submitted_url_ = trim_str(saved_url ? saved_url : "");
		pending_dialog_url_ = last_submitted_url_;
		pending_dialog_max_height_ = static_cast<int>(obs_data_get_int(settings, "max_height"));
	}

	{
		std::lock_guard<std::mutex> lock(g_registry_mtx);
		g_sources.push_back(this);
	}
	notify_sources_changed();
}

RamReactSource::~RamReactSource()
{
	destroying_.store(true);
	{
		std::lock_guard<std::mutex> lock(g_registry_mtx);
		g_sources.erase(std::remove(g_sources.begin(), g_sources.end(), this),
				g_sources.end());
	}
	if (player_) {
		player_->unload();
		player_.reset();
	}
	notify_sources_changed();
}

void RamReactSource::update(obs_data_t *settings)
{
	if (!settings || !player_)
		return;
	player_->set_loop(obs_data_get_bool(settings, "loop"));
	player_->set_clear_on_stop(obs_data_get_bool(settings, "clear_on_stop"));

	const char *raw_url = obs_data_get_string(settings, "video_url");
	std::string url = trim_str(raw_url ? raw_url : "");
	int mh = static_cast<int>(obs_data_get_int(settings, "max_height"));

	bool should_download = false;
	{
		std::lock_guard<std::mutex> lock(prop_mtx_);
		pending_dialog_url_ = url;
		pending_dialog_max_height_ = mh;
		if (!url.empty() && url != last_submitted_url_) {
			last_submitted_url_ = url;
			should_download = true;
		} else if (url.empty()) {
			last_submitted_url_.clear();
		}
	}

	if (should_download) {
		submit_url_request(url, mh, StorageMode::Ram);
	}
}

void RamReactSource::on_deactivate() {}

std::string RamReactSource::name() const
{
	if (!source_)
		return {};
	const char *n = obs_source_get_name(source_);
	return n ? std::string(n) : std::string();
}

std::string RamReactSource::status_summary(bool &is_error_out) const
{
	std::lock_guard<std::mutex> lock(prop_mtx_);
	is_error_out = false;
	if (!live_prop_status_.empty()) {
		is_error_out = live_prop_is_error_;
		return live_prop_status_;
	}
	if (active_item_id_.load() != 0 && active_ram_bytes_ > 0) {
		std::string where = (active_storage_mode_ == StorageMode::TempFile)
					    ? "Temporary Storage"
					    : "RAM";
		return "Loaded in " + where + ": \"" + active_title_ + "\" (" +
		       format_bytes(active_ram_bytes_) + ")";
	}
	return "No video loaded. Paste a link above and click 'Load video into RAM' or 'Load video into temporary storage'.";
}

void RamReactSource::set_properties_status(const std::string &status_text, bool is_error,
					   bool force_refresh)
{
	if (destroying_.load() || !source_)
		return;

	bool should_refresh = false;
	{
		std::lock_guard<std::mutex> lock(prop_mtx_);
		bool changed = (live_prop_status_ != status_text) ||
			       (live_prop_is_error_ != is_error);
		live_prop_status_ = status_text;
		live_prop_is_error_ = is_error;

		auto now = std::chrono::steady_clock::now();
		if (force_refresh ||
		    (changed && (now - last_prop_refresh_ >= std::chrono::milliseconds(220)))) {
			last_prop_refresh_ = now;
			should_refresh = true;
		}
	}

	if (!should_refresh)
		return;

	// Avoid interrupting the user if they are currently typing inside a Properties URL box
	if (!force_refresh) {
		if (QWidget *fw = QApplication::focusWidget()) {
			if (qobject_cast<QLineEdit *>(fw)) {
				QWidget *win = fw->window();
				if (win && win->objectName() == QStringLiteral("OBSBasicProperties"))
					return;
			}
		}
	}

	obs_source_update_properties(source_);
}

void RamReactSource::clear_properties_status(bool force_refresh)
{
	if (destroying_.load() || !source_)
		return;

	bool had_status = false;
	{
		std::lock_guard<std::mutex> lock(prop_mtx_);
		had_status = !live_prop_status_.empty();
		live_prop_status_.clear();
		live_prop_is_error_ = false;
		last_prop_refresh_ = std::chrono::steady_clock::now();
	}

	if (force_refresh && had_status) {
		obs_source_update_properties(source_);
	}
}

void RamReactSource::on_dialog_url_edited(const std::string &url)
{
	std::lock_guard<std::mutex> lock(prop_mtx_);
	pending_dialog_url_ = trim_str(url);
}

void RamReactSource::on_dialog_quality_edited(int max_height)
{
	std::lock_guard<std::mutex> lock(prop_mtx_);
	pending_dialog_max_height_ = max_height;
}

bool RamReactSource::trigger_load_from_properties(StorageMode mode, std::string &feedback_out)
{
	std::string url;
	int mh = -1;
	{
		std::lock_guard<std::mutex> lock(prop_mtx_);
		url = pending_dialog_url_;
		mh = pending_dialog_max_height_;
	}
	if (url.empty() && source_) {
		if (obs_data_t *s = obs_source_get_settings(source_)) {
			const char *u = obs_data_get_string(s, "video_url");
			url = trim_str(u ? u : "");
			mh = static_cast<int>(obs_data_get_int(s, "max_height"));
			obs_data_release(s);
		}
	}

	if (url.empty()) {
		feedback_out = "Paste a video URL first.";
		return false;
	}
	if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
		feedback_out = "URL must start with http:// or https://";
		return false;
	}

	feedback_out = (mode == StorageMode::TempFile)
			       ? "Fetching video info (temporary storage)..."
			       : "Fetching video info (RAM)...";
	{
		std::lock_guard<std::mutex> lock(prop_mtx_);
		last_submitted_url_ = url;
		live_prop_status_ = feedback_out;
		live_prop_is_error_ = false;
	}
	if (source_) {
		if (obs_data_t *s = obs_source_get_settings(source_)) {
			obs_data_set_string(s, "video_url", url.c_str());
			obs_data_set_int(s, "max_height", mh);
			obs_data_release(s);
		}
	}

	submit_url_request(url, mh, mode);
	return true;
}

void RamReactSource::trigger_delete_from_properties()
{
	uint64_t id = active_item_id_.load();
	std::string src_name = name();

	// Keep last_submitted_url_ equal to pending_dialog_url_ so clicking OK in the
	// already-open Properties dialog won't re-download the video that was just deleted.
	{
		std::lock_guard<std::mutex> lock(prop_mtx_);
		if (!pending_dialog_url_.empty())
			last_submitted_url_ = pending_dialog_url_;
		live_prop_status_.clear();
		live_prop_is_error_ = false;
	}

	std::function<void(const std::string &, uint64_t)> cb;
	{
		std::lock_guard<std::mutex> lock(g_registry_mtx);
		cb = g_delete_request_cb;
	}

	if (cb && id != 0) {
		unload_video(false);
		cb(src_name, id);
	} else {
		unload_video(false);
	}
}

void RamReactSource::submit_url_request(const std::string &url, int max_height_override,
					StorageMode storage_mode)
{
	std::function<void(const std::string &, const std::string &, int, StorageMode)> cb;
	{
		std::lock_guard<std::mutex> lock(g_registry_mtx);
		cb = g_url_request_cb;
	}
	if (cb)
		cb(name(), url, max_height_override, storage_mode);
}

bool RamReactSource::load_video(uint64_t item_id,
				std::shared_ptr<const RamMediaBuffer> buffer,
				const VideoMetadata &meta, bool auto_play)
{
	if (!player_ || !buffer || buffer->empty())
		return false;
	active_item_id_.store(item_id);

	{
		std::lock_guard<std::mutex> lock(prop_mtx_);
		live_prop_status_.clear();
		live_prop_is_error_ = false;
		active_title_ = meta.title;
		active_ram_bytes_ = buffer->size();
		active_storage_mode_ = buffer->mode;
		if (!meta.url.empty()) {
			last_submitted_url_ = meta.url;
			pending_dialog_url_ = meta.url;
		}
	}
	if (source_ && !meta.url.empty()) {
		if (obs_data_t *s = obs_source_get_settings(source_)) {
			obs_data_set_string(s, "video_url", meta.url.c_str());
			obs_data_release(s);
		}
	}

	ram_log(LOG_INFO, "Loading video [%llu] '%s' (%s) into source '%s'",
		static_cast<unsigned long long>(item_id), meta.title.c_str(),
		format_bytes(buffer->size()).c_str(), name().c_str());
	bool ok = player_->load(std::move(buffer), auto_play);
	if (source_)
		obs_source_update_properties(source_);
	return ok;
}

void RamReactSource::unload_video(bool clear_url_setting, bool refresh_props)
{
	active_item_id_.store(0);
	{
		std::lock_guard<std::mutex> lock(prop_mtx_);
		live_prop_status_.clear();
		live_prop_is_error_ = false;
		active_title_.clear();
		active_ram_bytes_ = 0;
		if (clear_url_setting) {
			last_submitted_url_.clear();
			pending_dialog_url_.clear();
		}
	}
	if (clear_url_setting && source_) {
		if (obs_data_t *s = obs_source_get_settings(source_)) {
			obs_data_set_string(s, "video_url", "");
			obs_data_release(s);
		}
	}
	if (player_)
		player_->unload();
	if (refresh_props && source_ && !destroying_.load())
		obs_source_update_properties(source_);
}

void RamReactSource::play()
{
	if (player_)
		player_->play();
}

void RamReactSource::pause()
{
	if (player_)
		player_->pause();
}

void RamReactSource::set_paused(bool paused)
{
	if (player_)
		player_->set_paused(paused);
}

void RamReactSource::toggle_play_pause()
{
	if (!player_)
		return;
	PlayerState st = player_->state();
	if (source_) {
		if (st == PlayerState::Playing)
			obs_source_media_play_pause(source_, true);
		else if (st == PlayerState::Paused)
			obs_source_media_play_pause(source_, false);
		else if (st == PlayerState::Ended || st == PlayerState::Stopped)
			obs_source_media_restart(source_);
		return;
	}
	if (st == PlayerState::Playing)
		player_->pause();
	else
		player_->play();
}

void RamReactSource::stop()
{
	if (player_)
		player_->stop();
}

void RamReactSource::restart()
{
	if (player_)
		player_->restart();
}

void RamReactSource::seek_ms(int64_t ms)
{
	if (player_)
		player_->seek_ms(ms);
}

void RamReactSource::seek_relative_ms(int64_t delta_ms)
{
	if (!player_)
		return;
	int64_t cur = player_->position_ms();
	player_->seek_ms(cur + delta_ms);
}

void RamReactSource::set_scrubbing(bool active)
{
	if (player_)
		player_->set_scrubbing(active);
}

void RamReactSource::set_speed(double speed)
{
	if (player_)
		player_->set_speed(speed);
}

void RamReactSource::set_loop(bool loop)
{
	if (player_)
		player_->set_loop(loop);
	if (source_) {
		obs_data_t *s = obs_source_get_settings(source_);
		if (s) {
			obs_data_set_bool(s, "loop", loop);
			obs_data_release(s);
		}
	}
}

PlayerState RamReactSource::state() const
{
	return player_ ? player_->state() : PlayerState::None;
}

int64_t RamReactSource::duration_ms() const
{
	return player_ ? player_->duration_ms() : 0;
}

int64_t RamReactSource::position_ms() const
{
	return player_ ? player_->position_ms() : 0;
}

double RamReactSource::speed() const
{
	return player_ ? player_->speed() : 1.0;
}

bool RamReactSource::looping() const
{
	return player_ ? player_->looping() : false;
}

void RamReactSource::handle_video_frame(const DecodedVideoFrame &frame)
{
	if (destroying_.load() || !source_)
		return;

	struct obs_source_frame2 obs_frame = {};
	obs_frame.width = frame.width;
	obs_frame.height = frame.height;
	obs_frame.timestamp = frame.timestamp_ns;
	obs_frame.format = to_obs_video_format(frame.format);
	obs_frame.range = frame.full_range ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL;
	obs_frame.trc = VIDEO_TRC_DEFAULT;

	enum video_colorspace cs =
		(frame.color_space == ColorSpace::BT601) ? VIDEO_CS_601 : VIDEO_CS_709;
	if (!color_cache_valid_ || cached_cs_ != cs || cached_range_ != obs_frame.range ||
	    cached_fmt_ != obs_frame.format) {
		video_format_get_parameters_for_format(cs, obs_frame.range, obs_frame.format,
						       cached_color_matrix_, cached_range_min_,
						       cached_range_max_);
		cached_cs_ = cs;
		cached_range_ = obs_frame.range;
		cached_fmt_ = obs_frame.format;
		color_cache_valid_ = true;
	}
	std::memcpy(obs_frame.color_matrix, cached_color_matrix_, sizeof(cached_color_matrix_));
	std::memcpy(obs_frame.color_range_min, cached_range_min_, sizeof(cached_range_min_));
	std::memcpy(obs_frame.color_range_max, cached_range_max_, sizeof(cached_range_max_));

	for (int i = 0; i < 4; ++i) {
		obs_frame.data[i] = const_cast<uint8_t *>(frame.data[i]);
		obs_frame.linesize[i] = frame.linesize[i];
	}

	obs_source_output_video2(source_, &obs_frame);
}

void RamReactSource::handle_audio_frame(const DecodedAudioFrame &audio)
{
	if (destroying_.load() || !source_)
		return;

	struct obs_source_audio obs_audio = {};
	obs_audio.data[0] = audio.data[0];
	obs_audio.data[1] = audio.data[1];
	obs_audio.frames = audio.frames;
	obs_audio.speakers = SPEAKERS_STEREO;
	obs_audio.format = AUDIO_FORMAT_FLOAT_PLANAR;
	obs_audio.samples_per_sec = audio.sample_rate;
	obs_audio.timestamp = audio.timestamp_ns;

	obs_source_output_audio(source_, &obs_audio);
}

void RamReactSource::handle_clear_frame()
{
	if (destroying_.load() || !source_)
		return;
	obs_source_output_video2(source_, nullptr);
}

void RamReactSource::handle_state_changed(PlayerState new_state)
{
	if (destroying_.load() || !source_)
		return;
	if (new_state == PlayerState::Playing)
		obs_source_media_started(source_);
	else if (new_state == PlayerState::Ended)
		obs_source_media_ended(source_);
}

void RamReactSource::register_source()
{
	struct obs_source_info info = {};
	info.id = kSourceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO |
			    OBS_SOURCE_CONTROLLABLE_MEDIA;
	info.icon_type = OBS_ICON_TYPE_MEDIA;
	info.get_name = source_get_name;
	info.create = source_create;
	info.destroy = source_destroy;
	info.update = source_update;
	info.get_defaults = source_get_defaults;
	info.get_properties = source_get_properties;

	info.media_play_pause = source_media_play_pause;
	info.media_restart = source_media_restart;
	info.media_stop = source_media_stop;
	info.media_get_duration = source_media_get_duration;
	info.media_get_time = source_media_get_time;
	info.media_set_time = source_media_set_time;
	info.media_get_state = source_media_get_state;

	obs_register_source(&info);
}

std::vector<std::string> RamReactSource::list_source_names()
{
	std::lock_guard<std::mutex> lock(g_registry_mtx);
	std::vector<std::string> names;
	names.reserve(g_sources.size());
	for (auto *s : g_sources) {
		if (s)
			names.push_back(s->name());
	}
	return names;
}

bool RamReactSource::with_source_by_name(const std::string &name,
					 const std::function<void(RamReactSource &)> &fn)
{
	RamReactSource *target = nullptr;
	obs_source_t *ref = nullptr;
	{
		std::lock_guard<std::mutex> lock(g_registry_mtx);
		for (auto *s : g_sources) {
			if (s && !s->destroying_.load() && s->name() == name) {
				ref = obs_source_get_ref(s->source_);
				if (ref) {
					target = s;
					break;
				}
			}
		}
	}
	if (!target || !ref)
		return false;
	fn(*target);
	obs_source_release(ref);
	return true;
}

void RamReactSource::for_each_source(const std::function<void(RamReactSource &)> &fn)
{
	std::vector<std::pair<RamReactSource *, obs_source_t *>> snapshot;
	{
		std::lock_guard<std::mutex> lock(g_registry_mtx);
		snapshot.reserve(g_sources.size());
		for (auto *s : g_sources) {
			if (s && !s->destroying_.load()) {
				if (obs_source_t *ref = obs_source_get_ref(s->source_))
					snapshot.emplace_back(s, ref);
			}
		}
	}
	for (auto &pair : snapshot) {
		fn(*pair.first);
		obs_source_release(pair.second);
	}
}

void RamReactSource::set_sources_changed_callback(std::function<void()> cb)
{
	std::lock_guard<std::mutex> lock(g_registry_mtx);
	g_sources_changed_cb = std::move(cb);
}

void RamReactSource::set_url_request_callback(
	std::function<void(const std::string &, const std::string &, int, StorageMode)> cb)
{
	std::lock_guard<std::mutex> lock(g_registry_mtx);
	g_url_request_cb = std::move(cb);
}

void RamReactSource::set_delete_request_callback(
	std::function<void(const std::string &, uint64_t)> cb)
{
	std::lock_guard<std::mutex> lock(g_registry_mtx);
	g_delete_request_cb = std::move(cb);
}

void RamReactSource::set_auto_cookies_callback(std::function<bool(std::string &)> cb)
{
	std::lock_guard<std::mutex> lock(g_registry_mtx);
	g_auto_cookies_cb = std::move(cb);
}

} // namespace ramreact
