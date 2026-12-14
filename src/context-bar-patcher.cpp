#include "context-bar-patcher.hpp"
#include "ram-source.hpp"
#include "react-manager.hpp"

#include <QEvent>
#include <QHBoxLayout>
#include <QPushButton>
#include <QSlider>
#include <QStyle>
#include <QTimer>

#include <obs-frontend-api.h>
#include <obs-module.h>

#include <cstring>
#include <memory>
#include <string>

namespace ramreact {
namespace {

using WeakSourcePtr = std::shared_ptr<obs_weak_source_t>;

struct SelectedSourceSearch {
	int total_selected = 0;
	WeakSourcePtr weak_source;
};

bool find_selected_ram_source_cb(obs_scene_t *, obs_sceneitem_t *item, void *param)
{
	auto *out = static_cast<SelectedSourceSearch *>(param);
	if (!item)
		return true;

	if (obs_sceneitem_selected(item)) {
		++out->total_selected;
		if (out->total_selected == 1) {
			obs_source_t *src = obs_sceneitem_get_source(item);
			if (src) {
				const char *id = obs_source_get_unversioned_id(src);
				if (id && std::strcmp(id, kSourceId) == 0) {
					obs_weak_source_t *weak = obs_source_get_weak_source(src);
					if (weak) {
						out->weak_source = WeakSourcePtr(
							weak, [](obs_weak_source_t *w) {
								if (w)
									obs_weak_source_release(w);
							});
					}
				}
			}
		} else {
			// Multiple scene items selected: OBS does not target a single RAM React source
			out->weak_source.reset();
			return false;
		}
	}

	if (obs_sceneitem_is_group(item)) {
		obs_sceneitem_group_enum_items(item, &find_selected_ram_source_cb, param);
		if (out->total_selected > 1)
			return false;
	}
	return true;
}

WeakSourcePtr get_selected_ram_react_weak_source()
{
	obs_source_t *scene_src = nullptr;
	if (obs_frontend_preview_program_mode_active())
		scene_src = obs_frontend_get_current_preview_scene();
	if (!scene_src)
		scene_src = obs_frontend_get_current_scene();
	if (!scene_src)
		return {};

	obs_scene_t *scene = obs_scene_from_source(scene_src);
	SelectedSourceSearch search;
	if (scene)
		obs_scene_enum_items(scene, &find_selected_ram_source_cb, &search);
	obs_source_release(scene_src);

	if (search.total_selected != 1)
		return {};
	return search.weak_source;
}

std::string resolve_weak_source_name(const WeakSourcePtr &weak)
{
	if (!weak)
		return {};
	obs_source_t *src = obs_weak_source_get_source(weak.get());
	if (!src)
		return {};
	const char *nm = obs_source_get_name(src);
	std::string out = nm ? nm : "";
	obs_source_release(src);
	return out;
}

void set_themed_icon_class(QPushButton *btn, const char *css_class, const char *fallback_res)
{
	if (!btn)
		return;
	if (btn->property("class").toString() == QLatin1String(css_class))
		return;
	if (fallback_res && *fallback_res)
		btn->setIcon(QIcon(QString::fromLatin1(fallback_res)));
	btn->setProperty("class", QString::fromLatin1(css_class));
	btn->style()->unpolish(btn);
	btn->style()->polish(btn);
}

} // namespace

ContextBarPatcher::ContextBarPatcher(ReactManager *manager, QWidget *main_window,
				     QObject *parent)
	: QObject(parent), manager_(manager), main_window_(main_window)
{
	tryAttachToEmptySpace();
	// Also retry once after OBS finishes building its UI layout
	QTimer::singleShot(500, this, &ContextBarPatcher::tryAttachToEmptySpace);
}

ContextBarPatcher::~ContextBarPatcher()
{
	if (empty_space_)
		empty_space_->removeEventFilter(this);
}

void ContextBarPatcher::tryAttachToEmptySpace()
{
	if (!main_window_ || empty_space_)
		return;

	QWidget *es = main_window_->findChild<QWidget *>(QStringLiteral("emptySpace"));
	if (!es)
		return;

	empty_space_ = es;
	empty_space_->installEventFilter(this);

	// Patch if a MediaControls widget is already present right now
	if (QWidget *mc = empty_space_->findChild<QWidget *>(QStringLiteral("MediaControls")))
		schedulePatchMediaControls(mc);
}

bool ContextBarPatcher::eventFilter(QObject *watched, QEvent *event)
{
	if (watched == empty_space_) {
		if (event->type() == QEvent::ChildAdded || event->type() == QEvent::ChildPolished) {
			auto *ce = static_cast<QChildEvent *>(event);
			if (QWidget *w = qobject_cast<QWidget *>(ce->child()))
				schedulePatchMediaControls(w);
		} else if (event->type() == QEvent::LayoutRequest) {
			if (QWidget *mc = empty_space_->findChild<QWidget *>(
				    QStringLiteral("MediaControls"))) {
				if (!mc->property("ramReactPatched").toBool())
					schedulePatchMediaControls(mc);
			}
		}
	}
	return QObject::eventFilter(watched, event);
}

void ContextBarPatcher::schedulePatchMediaControls(QWidget *mc)
{
	QPointer<QWidget> mc_ptr(mc);
	QTimer::singleShot(0, this, [this, mc_ptr]() {
		if (mc_ptr)
			patchMediaControls(mc_ptr.data());
	});
}

void ContextBarPatcher::patchMediaControls(QWidget *mc)
{
	if (!mc || !manager_)
		return;
	if (mc->objectName() != QStringLiteral("MediaControls"))
		return;
	if (mc->property("ramReactPatched").toBool())
		return;

	WeakSourcePtr weak_src = get_selected_ram_react_weak_source();
	if (!weak_src)
		return;

	auto *layout = qobject_cast<QHBoxLayout *>(mc->layout());
	if (!layout)
		return;

	mc->setProperty("ramReactPatched", true);

	// Hide OBS's default restart-prone playPause, dead prev/next, and square stop button
	const char *to_hide[] = {"playPauseButton", "previousButton", "stopButton", "nextButton"};
	for (const char *name : to_hide) {
		if (auto *b = mc->findChild<QPushButton *>(QString::fromLatin1(name))) {
			b->setShortcut(QKeySequence());
			b->setVisible(false);
		}
	}

	// Clean Play / Pause toggle button (starts/resumes and pauses in place — never a square!)
	auto *play_btn = new QPushButton(mc);
	play_btn->setObjectName(QStringLiteral("ramReactPlayPauseButton"));
	play_btn->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
	play_btn->setFixedSize(24, 24);
	play_btn->setIconSize(QSize(18, 18));
	play_btn->setFlat(true);
	play_btn->setToolTip(QStringLiteral("Play / Pause"));
	set_themed_icon_class(play_btn, "icon-media-play", ":/res/images/media/media_play.svg");

	// Trash Bin button (opens confirmation popup before deleting the loaded video)
	auto *bin_btn = new QPushButton(mc);
	bin_btn->setObjectName(QStringLiteral("ramReactDeleteButton"));
	bin_btn->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
	bin_btn->setFixedSize(24, 24);
	bin_btn->setIconSize(QSize(18, 18));
	bin_btn->setFlat(true);
	bin_btn->setToolTip(QStringLiteral("Delete video"));
	set_themed_icon_class(bin_btn, "icon-trash", ":/res/images/trash.svg");

	layout->insertWidget(0, play_btn);
	layout->insertWidget(1, bin_btn);

	QPointer<ReactManager> mgr = manager_;
	QPointer<QWidget> win = main_window_;
	QPointer<QPushButton> play_ptr(play_btn);
	QPointer<QPushButton> bin_ptr(bin_btn);
	QPointer<QSlider> slider_ptr(mc->findChild<QSlider *>(QStringLiteral("slider")));

	auto sync_ui = [mgr, weak_src, play_ptr, bin_ptr, slider_ptr]() {
		if (!mgr || !play_ptr || !bin_ptr)
			return;
		std::string src_name = resolve_weak_source_name(weak_src);
		PlaybackSnapshot snap = src_name.empty()
						? PlaybackSnapshot{}
						: mgr->playback_snapshot_for_source(src_name);
		bool has_video = (snap.active_item_id != 0 && snap.state != PlayerState::None);
		bool is_playing = (snap.state == PlayerState::Playing);

		if (play_ptr->isEnabled() != has_video)
			play_ptr->setEnabled(has_video);
		if (bin_ptr->isEnabled() != has_video)
			bin_ptr->setEnabled(has_video);
		set_themed_icon_class(play_ptr,
				      is_playing ? "icon-media-pause" : "icon-media-play",
				      is_playing ? ":/res/images/media/media_pause.svg"
						 : ":/res/images/media/media_play.svg");
		QString want_tip = is_playing ? QStringLiteral("Pause") : QStringLiteral("Play");
		if (play_ptr->toolTip() != want_tip)
			play_ptr->setToolTip(want_tip);
		if (slider_ptr && has_video && snap.duration_ms > 0 && !slider_ptr->isEnabled())
			slider_ptr->setEnabled(true);
	};

	connect(play_btn, &QPushButton::clicked, mc, [mgr, weak_src, sync_ui, mc_ptr = QPointer<QWidget>(mc)]() {
		if (!mgr)
			return;
		std::string src_name = resolve_weak_source_name(weak_src);
		if (!src_name.empty()) {
			mgr->toggle_play_pause_for_source(src_name);
			sync_ui();
			if (mc_ptr)
				QTimer::singleShot(15, mc_ptr.data(), sync_ui);
		}
	});

	connect(bin_btn, &QPushButton::clicked, mc, [mgr, win, weak_src, sync_ui]() {
		if (!mgr)
			return;
		std::string src_name = resolve_weak_source_name(weak_src);
		if (!src_name.empty()) {
			mgr->confirm_and_delete_for_source(src_name, win.data());
			sync_ui();
		}
	});

	auto *timer = new QTimer(mc);
	timer->setInterval(50);
	connect(timer, &QTimer::timeout, mc, sync_ui);
	timer->start();

	sync_ui();
}

} // namespace ramreact
