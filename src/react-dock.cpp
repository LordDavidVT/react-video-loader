#include "react-dock.hpp"
#include "plugin-support.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QScrollBar>
#include <QSpinBox>
#include <QStyle>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <limits>

namespace ramreact {
namespace {

constexpr int kItemIdRole = Qt::UserRole + 1;
constexpr int kItemUrlRole = Qt::UserRole + 2;
constexpr int kItemStatusRole = Qt::UserRole + 3;

} // namespace

ClickableSlider::ClickableSlider(Qt::Orientation orientation, QWidget *parent)
	: QSlider(orientation, parent)
{
}

int ClickableSlider::valueForPos(const QPointF &pos) const
{
	if (maximum() <= minimum())
		return minimum();
	double ratio = 0.0;
	if (orientation() == Qt::Horizontal && width() > 0) {
		ratio = pos.x() / static_cast<double>(width());
	} else if (orientation() == Qt::Vertical && height() > 0) {
		ratio = 1.0 - (pos.y() / static_cast<double>(height()));
	}
	ratio = std::clamp(ratio, 0.0, 1.0);
	return minimum() +
	       static_cast<int>(std::llround(ratio * static_cast<double>(maximum() - minimum())));
}

void ClickableSlider::mousePressEvent(QMouseEvent *ev)
{
	if (ev->button() == Qt::LeftButton && maximum() > minimum()) {
		dragging_ = true;
		setSliderDown(true);
		int val = valueForPos(ev->position());
		setValue(val);
		emit sliderPressed();
		emit sliderMoved(val);
		ev->accept();
		return;
	}
	QSlider::mousePressEvent(ev);
}

void ClickableSlider::mouseMoveEvent(QMouseEvent *ev)
{
	if (dragging_ && (ev->buttons() & Qt::LeftButton) && maximum() > minimum()) {
		int val = valueForPos(ev->position());
		if (val != value()) {
			setValue(val);
			emit sliderMoved(val);
		}
		ev->accept();
		return;
	}
	QSlider::mouseMoveEvent(ev);
}

void ClickableSlider::mouseReleaseEvent(QMouseEvent *ev)
{
	if (dragging_ && ev->button() == Qt::LeftButton) {
		dragging_ = false;
		if (maximum() > minimum()) {
			int val = valueForPos(ev->position());
			if (val != value())
				setValue(val);
		}
		setSliderDown(false);
		emit sliderReleased();
		ev->accept();
		return;
	}
	QSlider::mouseReleaseEvent(ev);
}

ReactDock::ReactDock(ReactManager *manager, QWidget *parent)
	: QWidget(parent), manager_(manager)
{
	setObjectName("obs_ram_react_dock_widget");
	setMinimumWidth(340);
	buildUi();

	connect(manager_, &ReactManager::libraryChanged, this, &ReactDock::refreshLibrary);
	connect(manager_, &ReactManager::sourcesChanged, this, &ReactDock::refreshSources);
	connect(manager_, &ReactManager::statusToast, this, &ReactDock::showToast);

	poll_timer_ = new QTimer(this);
	poll_timer_->setInterval(50);
	connect(poll_timer_, &QTimer::timeout, this, &ReactDock::refreshPlaybackUi);
	poll_timer_->start();

	refreshSources();
	refreshLibrary();
	refreshPlaybackUi();
}

void ReactDock::buildUi()
{
	auto *root = new QVBoxLayout(this);
	root->setContentsMargins(8, 8, 8, 8);
	root->setSpacing(6);

	// -------------------------------------------------------------------------
	// 1. URL Input Row
	// -------------------------------------------------------------------------
	auto *url_row = new QHBoxLayout();
	url_row->setSpacing(4);

	url_edit_ = new QLineEdit(this);
	url_edit_->setPlaceholderText(
		QStringLiteral("Paste YouTube, TikTok, X, Reddit, Twitch, or video URL..."));
	url_edit_->setClearButtonEnabled(true);
	connect(url_edit_, &QLineEdit::returnPressed, this, &ReactDock::onLoadRamClicked);
	url_row->addWidget(url_edit_, 1);

	quality_combo_ = new QComboBox(this);
	quality_combo_->addItem(QStringLiteral("1080p"), 1080);
	quality_combo_->addItem(QStringLiteral("720p"), 720);
	quality_combo_->addItem(QStringLiteral("1440p"), 1440);
	quality_combo_->addItem(QStringLiteral("Best"), 0);
	quality_combo_->addItem(QStringLiteral("480p"), 480);
	quality_combo_->setToolTip(QStringLiteral("Maximum video resolution to download into RAM"));
	{
		int saved_h = manager_->settings().max_height;
		int idx = quality_combo_->findData(saved_h);
		if (idx >= 0)
			quality_combo_->setCurrentIndex(idx);
	}
	connect(quality_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
		&ReactDock::onQualityChanged);
	url_row->addWidget(quality_combo_);

	root->addLayout(url_row);

	// Primary load buttons side-by-side under URL input
	auto *act_row = new QHBoxLayout();
	act_row->setSpacing(4);

	btn_load_ram_ = new QPushButton(QStringLiteral("Load video into RAM"), this);
	btn_load_ram_->setToolTip(
		QStringLiteral("Download link straight into RAM (zero disk writes) and play automatically"));
	connect(btn_load_ram_, &QPushButton::clicked, this, &ReactDock::onLoadRamClicked);
	act_row->addWidget(btn_load_ram_, 1);

	btn_load_temp_ = new QPushButton(QStringLiteral("Load video into temporary storage"), this);
	btn_load_temp_->setToolTip(
		QStringLiteral("Download link to temporary disk storage (minimal RAM usage) and play automatically"));
	connect(btn_load_temp_, &QPushButton::clicked, this, &ReactDock::onLoadTempClicked);
	act_row->addWidget(btn_load_temp_, 1);

	root->addLayout(act_row);

	// Secondary convenience actions (Paste & Play, background queue)
	auto *act_row2 = new QHBoxLayout();
	act_row2->setSpacing(4);

	btn_paste_play_ = new QPushButton(QStringLiteral("Paste && Play"), this);
	btn_paste_play_->setToolTip(
		QStringLiteral("Grab URL from clipboard, download into RAM, and play immediately"));
	connect(btn_paste_play_, &QPushButton::clicked, this, &ReactDock::onPasteAndPlayClicked);
	act_row2->addWidget(btn_paste_play_, 1);

	btn_queue_ram_ = new QPushButton(QStringLiteral("+ Queue (RAM)"), this);
	btn_queue_ram_->setToolTip(
		QStringLiteral("Preload link into RAM in the background without interrupting playback"));
	connect(btn_queue_ram_, &QPushButton::clicked, this, &ReactDock::onQueueRamClicked);
	act_row2->addWidget(btn_queue_ram_);

	btn_queue_temp_ = new QPushButton(QStringLiteral("+ Queue (Temp)"), this);
	btn_queue_temp_->setToolTip(
		QStringLiteral("Preload link into temporary storage in the background without interrupting playback"));
	connect(btn_queue_temp_, &QPushButton::clicked, this, &ReactDock::onQueueTempClicked);
	act_row2->addWidget(btn_queue_temp_);

	root->addLayout(act_row2);

	// -------------------------------------------------------------------------
	// 2. Download Progress Strip (hidden when idle)
	// -------------------------------------------------------------------------
	dl_strip_ = new QWidget(this);
	auto *dl_lay = new QVBoxLayout(dl_strip_);
	dl_lay->setContentsMargins(0, 2, 0, 2);
	dl_lay->setSpacing(3);

	auto *dl_top = new QHBoxLayout();
	dl_top->setSpacing(4);
	dl_label_ = new QLabel(QStringLiteral("Downloading..."), dl_strip_);
	dl_label_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	dl_top->addWidget(dl_label_, 1);

	btn_cancel_dl_ = new QPushButton(QStringLiteral("Cancel"), dl_strip_);
	btn_cancel_dl_->setFixedHeight(22);
	connect(btn_cancel_dl_, &QPushButton::clicked, this, &ReactDock::onCancelActiveDownload);
	dl_top->addWidget(btn_cancel_dl_);
	dl_lay->addLayout(dl_top);

	dl_progress_ = new QProgressBar(dl_strip_);
	dl_progress_->setRange(0, 100);
	dl_progress_->setTextVisible(false);
	dl_progress_->setFixedHeight(8);
	dl_lay->addWidget(dl_progress_);

	dl_strip_->setVisible(false);
	root->addWidget(dl_strip_);

	// -------------------------------------------------------------------------
	// 3. Now Playing & Playback Controls Frame
	// -------------------------------------------------------------------------
	auto *player_frame = new QFrame(this);
	player_frame->setFrameShape(QFrame::StyledPanel);
	auto *p_lay = new QVBoxLayout(player_frame);
	p_lay->setContentsMargins(8, 6, 8, 6);
	p_lay->setSpacing(5);

	title_label_ = new QLabel(QStringLiteral("No video loaded in RAM"), player_frame);
	QFont title_font = title_label_->font();
	title_font.setBold(true);
	title_label_->setFont(title_font);
	title_label_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	p_lay->addWidget(title_label_);

	subtitle_label_ = new QLabel(
		QStringLiteral("Paste any YouTube or web video link above to react."), player_frame);
	subtitle_label_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	subtitle_label_->setStyleSheet(QStringLiteral("color: palette(placeholder-text); font-size: 11px;"));
	p_lay->addWidget(subtitle_label_);

	// Seek slider + time display
	auto *seek_row = new QHBoxLayout();
	seek_row->setSpacing(6);

	seek_slider_ = new ClickableSlider(Qt::Horizontal, player_frame);
	seek_slider_->setRange(0, 0);
	seek_slider_->setEnabled(false);
	connect(seek_slider_, &QSlider::sliderPressed, this, [this]() {
		user_scrubbing_ = true;
		if (manager_)
			manager_->set_scrubbing(true);
	});
	connect(seek_slider_, &QSlider::sliderMoved, this, [this](int val) {
		int64_t dur = seek_slider_->maximum();
		time_label_->setText(
			QString::fromStdString(format_time_ms(val) + " / " + format_time_ms(dur)));
		if (manager_)
			manager_->seek_ms(val);
	});
	connect(seek_slider_, &QSlider::sliderReleased, this, [this]() {
		user_scrubbing_ = false;
		if (manager_) {
			manager_->seek_ms(seek_slider_->value());
			manager_->set_scrubbing(false);
		}
	});
	seek_row->addWidget(seek_slider_, 1);

	time_label_ = new QLabel(QStringLiteral("0:00 / 0:00"), player_frame);
	time_label_->setStyleSheet(QStringLiteral("font-family: Consolas, monospace; font-size: 11px;"));
	seek_row->addWidget(time_label_);

	p_lay->addLayout(seek_row);

	// Transport buttons row 1
	auto *ctrl_row1 = new QHBoxLayout();
	ctrl_row1->setSpacing(4);

	btn_restart_ = new QPushButton(QStringLiteral("|<<"), player_frame);
	btn_restart_->setToolTip(QStringLiteral("Restart from beginning"));
	btn_restart_->setFixedWidth(36);
	connect(btn_restart_, &QPushButton::clicked, this, [this]() {
		if (manager_)
			manager_->restart_playback();
	});
	ctrl_row1->addWidget(btn_restart_);

	btn_rew_ = new QPushButton(QStringLiteral("-5s"), player_frame);
	btn_rew_->setToolTip(QStringLiteral("Rewind 5 seconds"));
	btn_rew_->setFixedWidth(38);
	connect(btn_rew_, &QPushButton::clicked, this, [this]() {
		if (manager_)
			manager_->seek_relative_ms(-5000);
	});
	ctrl_row1->addWidget(btn_rew_);

	btn_play_pause_ = new QPushButton(QStringLiteral("Play"), player_frame);
	btn_play_pause_->setToolTip(QStringLiteral("Play / Pause"));
	btn_play_pause_->setIconSize(QSize(16, 16));
	btn_play_pause_->setIcon(QIcon(QStringLiteral(":/res/images/media/media_play.svg")));
	btn_play_pause_->setProperty("class", QStringLiteral("icon-media-play"));
	connect(btn_play_pause_, &QPushButton::clicked, this, [this]() {
		if (manager_) {
			manager_->toggle_play_pause();
			QTimer::singleShot(15, this, &ReactDock::refreshPlaybackUi);
		}
	});
	ctrl_row1->addWidget(btn_play_pause_, 1);

	btn_fwd_ = new QPushButton(QStringLiteral("+5s"), player_frame);
	btn_fwd_->setToolTip(QStringLiteral("Forward 5 seconds"));
	btn_fwd_->setFixedWidth(38);
	connect(btn_fwd_, &QPushButton::clicked, this, [this]() {
		if (manager_)
			manager_->seek_relative_ms(5000);
	});
	ctrl_row1->addWidget(btn_fwd_);

	btn_delete_ = new QPushButton(player_frame);
	btn_delete_->setToolTip(
		QStringLiteral("Delete video (asks for confirmation first)"));
	btn_delete_->setFixedWidth(34);
	btn_delete_->setIconSize(QSize(16, 16));
	btn_delete_->setIcon(QIcon(QStringLiteral(":/res/images/trash.svg")));
	btn_delete_->setProperty("class", QStringLiteral("icon-trash"));
	connect(btn_delete_, &QPushButton::clicked, this, &ReactDock::onDeleteCurrentClicked);
	ctrl_row1->addWidget(btn_delete_);

	p_lay->addLayout(ctrl_row1);

	// Transport buttons row 2 (Speed, Loop)
	auto *ctrl_row2 = new QHBoxLayout();
	ctrl_row2->setSpacing(4);

	auto *spd_lbl = new QLabel(QStringLiteral("Speed:"), player_frame);
	ctrl_row2->addWidget(spd_lbl);

	speed_combo_ = new QComboBox(player_frame);
	speed_combo_->addItem(QStringLiteral("0.5x"), 0.5);
	speed_combo_->addItem(QStringLiteral("0.75x"), 0.75);
	speed_combo_->addItem(QStringLiteral("1.0x"), 1.0);
	speed_combo_->addItem(QStringLiteral("1.25x"), 1.25);
	speed_combo_->addItem(QStringLiteral("1.5x"), 1.5);
	speed_combo_->addItem(QStringLiteral("2.0x"), 2.0);
	speed_combo_->setCurrentIndex(2); // 1.0x
	connect(speed_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
		&ReactDock::onSpeedChanged);
	ctrl_row2->addWidget(speed_combo_);

	btn_loop_ = new QPushButton(QStringLiteral("Loop"), player_frame);
	btn_loop_->setCheckable(true);
	btn_loop_->setToolTip(QStringLiteral("Loop current video"));
	connect(btn_loop_, &QPushButton::toggled, this, &ReactDock::onLoopToggled);
	ctrl_row2->addWidget(btn_loop_);

	ctrl_row2->addStretch(1);

	p_lay->addLayout(ctrl_row2);
	root->addWidget(player_frame);

	// -------------------------------------------------------------------------
	// 4. Videos in RAM List (double-click to play, Delete key to purge RAM)
	// -------------------------------------------------------------------------
	auto *list_header = new QHBoxLayout();
	auto *lh_lbl = new QLabel(QStringLiteral("Loaded videos (double-click to play, Del to delete):"), this);
	lh_lbl->setStyleSheet(QStringLiteral("font-size: 11px;"));
	list_header->addWidget(lh_lbl, 1);

	ram_label_ = new QLabel(QStringLiteral("RAM: 0 B"), this);
	ram_label_->setStyleSheet(QStringLiteral("font-size: 11px; font-weight: bold;"));
	list_header->addWidget(ram_label_);
	root->addLayout(list_header);

	list_widget_ = new QListWidget(this);
	list_widget_->setSelectionMode(QAbstractItemView::SingleSelection);
	list_widget_->setContextMenuPolicy(Qt::CustomContextMenu);
	list_widget_->installEventFilter(this);
	list_widget_->setMinimumHeight(90);
	connect(list_widget_, &QListWidget::itemDoubleClicked, this, &ReactDock::onItemDoubleClicked);
	connect(list_widget_, &QListWidget::customContextMenuRequested, this,
		&ReactDock::onListContextMenu);
	root->addWidget(list_widget_, 1);

	// -------------------------------------------------------------------------
	// 5. Footer Bar (Target Source, Audio Monitoring, Clear All, Settings)
	// -------------------------------------------------------------------------
	auto *footer = new QHBoxLayout();
	footer->setSpacing(4);

	source_combo_ = new QComboBox(this);
	source_combo_->setToolTip(QStringLiteral("Target 'React Video Loader' OBS source"));
	source_combo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
	source_combo_->setMinimumContentsLength(10);
	connect(source_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
		&ReactDock::onSourceComboChanged);
	footer->addWidget(source_combo_, 1);

	btn_add_source_ = new QPushButton(QStringLiteral("+"), this);
	btn_add_source_->setFixedWidth(26);
	btn_add_source_->setToolTip(QStringLiteral("Add a new 'React Video Loader' source to current scene"));
	connect(btn_add_source_, &QPushButton::clicked, this, &ReactDock::onAddSourceClicked);
	footer->addWidget(btn_add_source_);

	btn_monitor_ = new QPushButton(QStringLiteral("Monitor"), this);
	btn_monitor_->setCheckable(true);
	btn_monitor_->setToolTip(QStringLiteral("Toggle OBS Audio Monitoring (hear video in headphones)"));
	connect(btn_monitor_, &QPushButton::toggled, this, &ReactDock::onMonitorToggled);
	footer->addWidget(btn_monitor_);

	btn_clear_all_ = new QPushButton(QStringLiteral("Clear All"), this);
	btn_clear_all_->setToolTip(QStringLiteral("Delete ALL videos from RAM and temporary storage"));
	connect(btn_clear_all_, &QPushButton::clicked, this, &ReactDock::onClearAllClicked);
	footer->addWidget(btn_clear_all_);

	btn_settings_ = new QPushButton(QStringLiteral("Settings"), this);
	connect(btn_settings_, &QPushButton::clicked, this, &ReactDock::onOpenSettings);
	footer->addWidget(btn_settings_);

	root->addLayout(footer);

	toast_label_ = new QLabel(this);
	toast_label_->setWordWrap(true);
	toast_label_->setStyleSheet(QStringLiteral("font-size: 11px;"));
	toast_label_->setVisible(false);
	root->addWidget(toast_label_);

	btn_fix_cookies_ = new QPushButton(QStringLiteral("Auto Setup YouTube Cookies"), this);
	btn_fix_cookies_->setToolTip(QStringLiteral(
		"Opens a browser window to sign in to YouTube once and saves cookies automatically"));
	btn_fix_cookies_->setVisible(false);
	connect(btn_fix_cookies_, &QPushButton::clicked, this, &ReactDock::onAutoCookiesClicked);
	root->addWidget(btn_fix_cookies_);
}

bool ReactDock::eventFilter(QObject *obj, QEvent *ev)
{
	if (obj == list_widget_ && ev->type() == QEvent::KeyPress) {
		auto *ke = static_cast<QKeyEvent *>(ev);
		if (ke->key() == Qt::Key_Delete || ke->key() == Qt::Key_Backspace) {
			onDeleteSelectedClicked();
			return true;
		}
		if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
			uint64_t id = selectedItemId();
			if (id != 0 && manager_)
				manager_->play_item(id);
			return true;
		}
	}
	return QWidget::eventFilter(obj, ev);
}

uint64_t ReactDock::selectedItemId() const
{
	auto *it = list_widget_->currentItem();
	if (!it)
		return 0;
	return it->data(kItemIdRole).toULongLong();
}

uint64_t ReactDock::activeDownloadId() const
{
	return current_dl_id_;
}

void ReactDock::onLoadRamClicked()
{
	if (!manager_)
		return;
	QString txt = url_edit_->text().trimmed();
	if (txt.isEmpty())
		return;
	last_submitted_url_ = txt;
	manager_->enqueue_url(txt.toStdString(), true, StorageMode::Ram);
	url_edit_->clear();
}

void ReactDock::onLoadTempClicked()
{
	if (!manager_)
		return;
	QString txt = url_edit_->text().trimmed();
	if (txt.isEmpty())
		return;
	last_submitted_url_ = txt;
	manager_->enqueue_url(txt.toStdString(), true, StorageMode::TempFile);
	url_edit_->clear();
}

void ReactDock::onQueueRamClicked()
{
	if (!manager_)
		return;
	QString txt = url_edit_->text().trimmed();
	if (txt.isEmpty()) {
		QClipboard *cb = QApplication::clipboard();
		if (cb)
			txt = cb->text().trimmed();
	}
	if (txt.isEmpty())
		return;
	manager_->enqueue_url(txt.toStdString(), false, StorageMode::Ram);
	url_edit_->clear();
}

void ReactDock::onQueueTempClicked()
{
	if (!manager_)
		return;
	QString txt = url_edit_->text().trimmed();
	if (txt.isEmpty()) {
		QClipboard *cb = QApplication::clipboard();
		if (cb)
			txt = cb->text().trimmed();
	}
	if (txt.isEmpty())
		return;
	manager_->enqueue_url(txt.toStdString(), false, StorageMode::TempFile);
	url_edit_->clear();
}

void ReactDock::onPasteAndPlayClicked()
{
	if (manager_)
		manager_->paste_clipboard_and_play();
}

void ReactDock::onCancelActiveDownload()
{
	if (manager_ && current_dl_id_ != 0)
		manager_->cancel_download(current_dl_id_);
}

void ReactDock::onDeleteCurrentClicked()
{
	if (!manager_)
		return;
	PlaybackSnapshot snap = manager_->playback_snapshot();
	if (snap.active_item_id != 0) {
		manager_->confirm_and_delete_item(snap.active_item_id, this);
		return;
	}
	uint64_t sel = selectedItemId();
	if (sel != 0)
		manager_->confirm_and_delete_item(sel, this);
}

void ReactDock::onDeleteSelectedClicked()
{
	if (!manager_)
		return;
	uint64_t sel = selectedItemId();
	if (sel != 0) {
		manager_->confirm_and_delete_item(sel, this);
	} else {
		onDeleteCurrentClicked();
	}
}

void ReactDock::onClearAllClicked()
{
	if (manager_)
		manager_->confirm_and_clear_all(this);
}

void ReactDock::onQualityChanged(int index)
{
	if (!manager_ || index < 0)
		return;
	ReactSettings s = manager_->settings();
	s.max_height = quality_combo_->itemData(index).toInt();
	manager_->update_settings(s);
}

void ReactDock::onSpeedChanged(int index)
{
	if (!manager_ || updating_controls_ || index < 0)
		return;
	double sp = speed_combo_->itemData(index).toDouble();
	manager_->set_speed(sp);
}

void ReactDock::onSourceComboChanged(int index)
{
	if (!manager_ || updating_controls_ || index < 0)
		return;
	QString name = source_combo_->itemData(index).toString();
	if (!name.isEmpty())
		manager_->set_target_source_name(name.toStdString());
}

void ReactDock::onAddSourceClicked()
{
	if (!manager_)
		return;
	manager_->create_source_in_current_scene("React Video Loader");
	refreshSources();
}

void ReactDock::onMonitorToggled(bool checked)
{
	if (!manager_ || updating_controls_)
		return;
	manager_->set_monitoring_enabled(checked);
}

void ReactDock::onLoopToggled(bool checked)
{
	if (!manager_ || updating_controls_)
		return;
	manager_->set_loop(checked);
}

void ReactDock::onItemDoubleClicked(QListWidgetItem *item)
{
	if (!manager_ || !item)
		return;
	uint64_t id = item->data(kItemIdRole).toULongLong();
	int st = item->data(kItemStatusRole).toInt();
	if (static_cast<RamItemStatus>(st) == RamItemStatus::Ready) {
		manager_->play_item(id);
	}
}

void ReactDock::onListContextMenu(const QPoint &pos)
{
	QListWidgetItem *item = list_widget_->itemAt(pos);
	QMenu menu(this);

	if (item) {
		uint64_t id = item->data(kItemIdRole).toULongLong();
		QString url = item->data(kItemUrlRole).toString();
		auto st = static_cast<RamItemStatus>(item->data(kItemStatusRole).toInt());

		if (st == RamItemStatus::Ready) {
			QAction *a_play = menu.addAction(QStringLiteral("Play in OBS"));
			connect(a_play, &QAction::triggered, this, [this, id]() { manager_->play_item(id); });
		}
		if (st == RamItemStatus::FetchingInfo || st == RamItemStatus::Downloading ||
		    st == RamItemStatus::Remuxing) {
			QAction *a_cancel = menu.addAction(QStringLiteral("Cancel Download"));
			connect(a_cancel, &QAction::triggered, this,
				[this, id]() { manager_->cancel_download(id); });
		} else {
			QAction *a_del = menu.addAction(QStringLiteral("Delete video"));
			connect(a_del, &QAction::triggered, this,
				[this, id]() { manager_->confirm_and_delete_item(id, this); });
		}
		if (!url.isEmpty()) {
			QAction *a_copy = menu.addAction(QStringLiteral("Copy URL"));
			connect(a_copy, &QAction::triggered, this, [url]() {
				if (auto *cb = QApplication::clipboard())
					cb->setText(url);
			});
		}
		menu.addSeparator();
	}

	QAction *a_clear = menu.addAction(QStringLiteral("Clear All Videos"));
	connect(a_clear, &QAction::triggered, this, &ReactDock::onClearAllClicked);
	menu.exec(list_widget_->viewport()->mapToGlobal(pos));
}

void ReactDock::refreshSources()
{
	if (!manager_)
		return;
	updating_controls_ = true;
	source_combo_->clear();
	auto names = manager_->available_sources();
	std::string cur = manager_->target_source_name();
	if (names.empty()) {
		source_combo_->addItem(QStringLiteral("(Auto-create on Play)"), QString());
	} else {
		int sel_idx = 0;
		for (int i = 0; i < static_cast<int>(names.size()); ++i) {
			QString qn = QString::fromStdString(names[i]);
			source_combo_->addItem(qn, qn);
			if (names[i] == cur)
				sel_idx = i;
		}
		source_combo_->setCurrentIndex(sel_idx);
	}
	updating_controls_ = false;
}

void ReactDock::refreshLibrary()
{
	if (!manager_)
		return;
	auto items = manager_->snapshot_items();
	PlaybackSnapshot snap = manager_->playback_snapshot();

	current_dl_id_ = 0;
	const RamVideoItem *active_dl = nullptr;
	size_t total_ram = 0;
	size_t total_disk = 0;

	// Check if existing QListWidget rows match the exact same item IDs in order;
	// if so, update in-place to eliminate flicker and preserve selection/scroll position.
	bool can_update_in_place = (list_widget_->count() == static_cast<int>(items.size()));
	if (can_update_in_place) {
		for (int i = 0; i < list_widget_->count(); ++i) {
			auto *existing = list_widget_->item(i);
			if (!existing || existing->data(kItemIdRole).toULongLong() != items[i].id) {
				can_update_in_place = false;
				break;
			}
		}
	}

	uint64_t prev_sel = selectedItemId();
	int prev_scroll = list_widget_->verticalScrollBar() ? list_widget_->verticalScrollBar()->value() : 0;
	if (!can_update_in_place)
		list_widget_->clear();

	int sel_row = -1;
	for (size_t i = 0; i < items.size(); ++i) {
		const auto &it = items[i];
		total_ram += it.ram_bytes();
		total_disk += it.disk_bytes();

		if (it.status == RamItemStatus::FetchingInfo ||
		    it.status == RamItemStatus::Downloading ||
		    it.status == RamItemStatus::Remuxing) {
			active_dl = &items[i];
			current_dl_id_ = it.id;
		}

		QString prefix;
		if (it.id == snap.active_item_id && it.status == RamItemStatus::Ready) {
			prefix = (snap.state == PlayerState::Playing) ? QStringLiteral("[PLAY] ")
								      : QStringLiteral("[LOAD] ");
		} else {
			switch (it.status) {
			case RamItemStatus::FetchingInfo:
				prefix = QStringLiteral("[INFO] ");
				break;
			case RamItemStatus::Downloading:
				prefix = QStringLiteral("[%1%] ").arg(static_cast<int>(it.progress));
				break;
			case RamItemStatus::Remuxing:
				if (it.progress > 0.0 && it.progress < 99.0)
					prefix = QStringLiteral("[OPT %1%] ")
							 .arg(static_cast<int>(it.progress));
				else
					prefix = QStringLiteral("[MERGE] ");
				break;
			case RamItemStatus::Ready:
				prefix = (it.storage_mode == StorageMode::TempFile)
						 ? QStringLiteral("[TEMP] ")
						 : QStringLiteral("[RAM] ");
				break;
			case RamItemStatus::Error:
				prefix = QStringLiteral("[ERR] ");
				break;
			default:
				prefix = QStringLiteral("[...] ");
				break;
			}
		}

		QString suffix;
		if (it.status == RamItemStatus::Ready) {
			QString dur = it.meta.duration_sec > 0.0
					      ? QString::fromStdString(format_time_ms(
							static_cast<int64_t>(it.meta.duration_sec * 1000.0)))
					      : QStringLiteral("?");
			suffix = QStringLiteral("  (%1 • %2)")
					 .arg(dur, QString::fromStdString(format_bytes(it.total_bytes())));
		} else if (it.status == RamItemStatus::Error) {
			suffix = QStringLiteral("  — %1").arg(QString::fromStdString(it.error_text));
		} else if (it.total_bytes() > 0) {
			suffix = QStringLiteral("  (%1)").arg(QString::fromStdString(format_bytes(it.total_bytes())));
		}

		QString display_text = prefix + QString::fromStdString(it.meta.title) + suffix;
		QString tooltip_text = QString::fromStdString(it.meta.title + "\n" + it.meta.url);
		bool is_active = (it.id == snap.active_item_id);

		QListWidgetItem *li =
			can_update_in_place ? list_widget_->item(static_cast<int>(i)) : nullptr;
		if (!li) {
			li = new QListWidgetItem(display_text);
			li->setData(kItemIdRole, QVariant::fromValue<qulonglong>(it.id));
			li->setData(kItemUrlRole, QString::fromStdString(it.meta.url));
			li->setData(kItemStatusRole, static_cast<int>(it.status));
			li->setToolTip(tooltip_text);
			if (is_active) {
				QFont f = li->font();
				f.setBold(true);
				li->setFont(f);
			}
			list_widget_->addItem(li);
		} else {
			if (li->text() != display_text)
				li->setText(display_text);
			if (li->data(kItemStatusRole).toInt() != static_cast<int>(it.status))
				li->setData(kItemStatusRole, static_cast<int>(it.status));
			if (li->toolTip() != tooltip_text)
				li->setToolTip(tooltip_text);
			QFont f = li->font();
			if (f.bold() != is_active) {
				f.setBold(is_active);
				li->setFont(f);
			}
		}

		if (it.id == prev_sel)
			sel_row = static_cast<int>(i);
	}

	if (!can_update_in_place) {
		if (sel_row >= 0)
			list_widget_->setCurrentRow(sel_row);
		if (auto *sb = list_widget_->verticalScrollBar())
			sb->setValue(std::min(prev_scroll, sb->maximum()));
	}

	// Update download progress strip
	if (active_dl) {
		if (!dl_strip_->isVisible())
			dl_strip_->setVisible(true);
		QString dl_txt = QString::fromStdString(active_dl->status_text);
		if (dl_label_->text() != dl_txt)
			dl_label_->setText(dl_txt);
		if (active_dl->status == RamItemStatus::Downloading ||
		    (active_dl->status == RamItemStatus::Remuxing &&
		     active_dl->progress > 0.0 && active_dl->progress < 99.0)) {
			if (dl_progress_->maximum() != 100)
				dl_progress_->setRange(0, 100);
			dl_progress_->setValue(
				static_cast<int>(std::clamp(active_dl->progress, 0.0, 100.0)));
		} else if (dl_progress_->maximum() != 0) {
			dl_progress_->setRange(0, 0); // indeterminate busy pulse
		}
	} else if (dl_strip_->isVisible()) {
		dl_strip_->setVisible(false);
	}

	QString usage_txt;
	if (total_disk > 0) {
		usage_txt = QStringLiteral("RAM: %1 • Temp: %2 (%3)")
				    .arg(QString::fromStdString(format_bytes(total_ram)),
					 QString::fromStdString(format_bytes(total_disk)))
				    .arg(items.size());
	} else {
		usage_txt = QStringLiteral("RAM: %1 (%2)")
				    .arg(QString::fromStdString(format_bytes(total_ram)))
				    .arg(items.size());
	}
	if (ram_label_->text() != usage_txt)
		ram_label_->setText(usage_txt);
	btn_clear_all_->setEnabled(!items.empty());
}

void ReactDock::refreshPlaybackUi()
{
	if (!manager_ || !isVisible())
		return;
	PlaybackSnapshot snap = manager_->playback_snapshot();
	bool loaded = (snap.active_item_id != 0 && snap.state != PlayerState::None);

	QString want_title = loaded ? QString::fromStdString(snap.title)
				    : QStringLiteral("No video loaded in RAM");
	QString want_tip = loaded ? want_title : QString();
	QString want_sub =
		loaded ? QString::fromStdString(snap.subtitle)
		       : QStringLiteral("Paste any YouTube or web video link above to react.");

	if (title_label_->text() != want_title)
		title_label_->setText(want_title);
	if (title_label_->toolTip() != want_tip)
		title_label_->setToolTip(want_tip);
	if (subtitle_label_->text() != want_sub)
		subtitle_label_->setText(want_sub);

	if (btn_restart_->isEnabled() != loaded) {
		btn_restart_->setEnabled(loaded);
		btn_rew_->setEnabled(loaded);
		btn_play_pause_->setEnabled(loaded);
		btn_fwd_->setEnabled(loaded);
		speed_combo_->setEnabled(loaded);
		btn_loop_->setEnabled(loaded);
	}
	bool can_del = (loaded || selectedItemId() != 0);
	if (btn_delete_->isEnabled() != can_del)
		btn_delete_->setEnabled(can_del);

	const bool is_playing = (snap.state == PlayerState::Playing);
	QString want_play_txt = is_playing ? QStringLiteral("Pause") : QStringLiteral("Play");
	if (btn_play_pause_->text() != want_play_txt)
		btn_play_pause_->setText(want_play_txt);
	QString want_cls =
		is_playing ? QStringLiteral("icon-media-pause") : QStringLiteral("icon-media-play");
	if (btn_play_pause_->property("class").toString() != want_cls) {
		btn_play_pause_->setIcon(QIcon(
			is_playing ? QStringLiteral(":/res/images/media/media_pause.svg")
				   : QStringLiteral(":/res/images/media/media_play.svg")));
		btn_play_pause_->setProperty("class", want_cls);
		btn_play_pause_->style()->unpolish(btn_play_pause_);
		btn_play_pause_->style()->polish(btn_play_pause_);
	}

	if (!user_scrubbing_) {
		constexpr int64_t kMaxSliderMs = std::numeric_limits<int>::max();
		int64_t dur = std::clamp<int64_t>(snap.duration_ms, 0, kMaxSliderMs);
		int64_t pos = std::clamp<int64_t>(snap.position_ms, 0, dur > 0 ? dur : kMaxSliderMs);
		bool can_seek = (loaded && dur > 0);
		if (seek_slider_->isEnabled() != can_seek)
			seek_slider_->setEnabled(can_seek);
		if (dur > 0) {
			if (seek_slider_->maximum() != static_cast<int>(dur))
				seek_slider_->setRange(0, static_cast<int>(dur));
			if (seek_slider_->value() != static_cast<int>(pos))
				seek_slider_->setValue(static_cast<int>(pos));
		} else {
			if (seek_slider_->maximum() != 0)
				seek_slider_->setRange(0, 0);
			if (seek_slider_->value() != 0)
				seek_slider_->setValue(0);
		}
		QString want_time =
			QString::fromStdString(format_time_ms(pos) + " / " + format_time_ms(dur));
		if (time_label_->text() != want_time)
			time_label_->setText(want_time);
	}

	updating_controls_ = true;
	if (btn_loop_->isChecked() != snap.loop)
		btn_loop_->setChecked(snap.loop);
	if (btn_monitor_->isEnabled() != snap.has_source)
		btn_monitor_->setEnabled(snap.has_source);
	if (btn_monitor_->isChecked() != snap.monitoring_enabled)
		btn_monitor_->setChecked(snap.monitoring_enabled);

	// Sync speed combo if changed externally
	for (int i = 0; i < speed_combo_->count(); ++i) {
		if (std::abs(speed_combo_->itemData(i).toDouble() - snap.speed) < 0.02) {
			if (speed_combo_->currentIndex() != i)
				speed_combo_->setCurrentIndex(i);
			break;
		}
	}
	updating_controls_ = false;
}

void ReactDock::showToast(const QString &msg, bool isError)
{
	toast_label_->setText(msg);
	if (isError) {
		toast_label_->setStyleSheet(QStringLiteral("font-size: 11px; color: #ff6b6b;"));
	} else {
		toast_label_->setStyleSheet(QStringLiteral("font-size: 11px; color: #69db7c;"));
	}
	toast_label_->setVisible(!msg.isEmpty());

	if (btn_fix_cookies_) {
		bool is_cookie_err =
			isError &&
			(msg.contains(QStringLiteral("cookie"), Qt::CaseInsensitive) ||
			 msg.contains(QStringLiteral("sign-in"), Qt::CaseInsensitive) ||
			 msg.contains(QStringLiteral("sign in"), Qt::CaseInsensitive));
		btn_fix_cookies_->setVisible(is_cookie_err);
	}
}

void ReactDock::onAutoCookiesClicked()
{
	if (!manager_)
		return;
	if (manager_->run_auto_youtube_cookies_dialog(this)) {
		if (btn_fix_cookies_)
			btn_fix_cookies_->setVisible(false);
		if (url_edit_ && url_edit_->text().trimmed().isEmpty() &&
		    !last_submitted_url_.isEmpty()) {
			url_edit_->setText(last_submitted_url_);
		}
	}
}

void ReactDock::onOpenSettings()
{
	if (!manager_)
		return;
	QDialog dlg(this);
	dlg.setWindowTitle(QStringLiteral("React Video Loader — Settings"));
	dlg.setMinimumWidth(460);

	auto *lay = new QVBoxLayout(&dlg);
	auto *form = new QFormLayout();

	ReactSettings s = manager_->settings();
	ToolPaths tp = manager_->current_tool_paths();

	auto *yt_status = new QLabel(
		tp.yt_dlp_path.empty()
			? QStringLiteral("<b style='color:#ff6b6b'>Not Found</b>")
			: QStringLiteral("<span style='color:#69db7c'>Found:</span> %1")
				  .arg(QString::fromStdString(tp.yt_dlp_path)),
		&dlg);
	yt_status->setWordWrap(true);
	form->addRow(QStringLiteral("yt-dlp:"), yt_status);

	auto *deno_status = new QLabel(
		tp.deno_path.empty()
			? QStringLiteral("<span style='color:#ffd43b'>Not Found (recommended for YouTube 1080p+)</span>")
			: QStringLiteral("<span style='color:#69db7c'>Found:</span> %1")
				  .arg(QString::fromStdString(tp.deno_path)),
		&dlg);
	deno_status->setWordWrap(true);
	form->addRow(QStringLiteral("Deno JS:"), deno_status);

	// Update yt-dlp button
	auto *upd_row = new QHBoxLayout();
	auto *btn_upd = new QPushButton(QStringLiteral("Download / Update yt-dlp"), &dlg);
	auto *upd_lbl = new QLabel(&dlg);
	if (manager_->is_updating_tools()) {
		btn_upd->setEnabled(false);
		upd_lbl->setText(QStringLiteral("Update already in progress..."));
	}
	upd_row->addWidget(btn_upd);
	upd_row->addWidget(upd_lbl, 1);
	form->addRow(QString(), upd_row);

	QMetaObject::Connection upd_conn = connect(
		manager_, &ReactManager::toolUpdateStatus, &dlg,
		[btn_upd, upd_lbl, yt_status, this](const QString &msg, bool finished, bool ok) {
			upd_lbl->setText(msg);
			if (finished) {
				btn_upd->setEnabled(true);
				if (ok) {
					ToolPaths ntp = manager_->current_tool_paths();
					yt_status->setText(
						QStringLiteral("<span style='color:#69db7c'>Found:</span> %1")
							.arg(QString::fromStdString(ntp.yt_dlp_path)));
				}
			}
		});
	connect(btn_upd, &QPushButton::clicked, &dlg, [btn_upd, upd_lbl, this]() {
		btn_upd->setEnabled(false);
		upd_lbl->setText(QStringLiteral("Starting download..."));
		manager_->update_yt_dlp_async();
	});

	// Custom yt-dlp path
	auto *path_row = new QHBoxLayout();
	auto *custom_edit = new QLineEdit(QString::fromStdString(s.custom_yt_dlp_path), &dlg);
	custom_edit->setPlaceholderText(QStringLiteral("Optional: leave blank for automatic"));
	auto *btn_browse = new QPushButton(QStringLiteral("Browse..."), &dlg);
	connect(btn_browse, &QPushButton::clicked, &dlg, [&dlg, custom_edit]() {
#ifdef _WIN32
		QString f = QFileDialog::getOpenFileName(
			&dlg, QStringLiteral("Select yt-dlp.exe"), QString(),
			QStringLiteral("Executables (*.exe);;All Files (*)"));
#else
		QString f = QFileDialog::getOpenFileName(
			&dlg, QStringLiteral("Select yt-dlp executable"), QString(),
			QStringLiteral("All Files (*)"));
#endif
		if (!f.isEmpty())
			custom_edit->setText(f);
	});
	path_row->addWidget(custom_edit, 1);
	path_row->addWidget(btn_browse);
	form->addRow(QStringLiteral("Custom yt-dlp:"), path_row);

	// Max RAM limit for full video downloads
	auto *ram_spin = new QSpinBox(&dlg);
	ram_spin->setRange(256, 49152);
	ram_spin->setSingleStep(512);
	ram_spin->setSuffix(QStringLiteral(" MB"));
	ram_spin->setValue(std::clamp(s.max_ram_mb, 256, 49152));
	form->addRow(QStringLiteral("Max RAM per download:"), ram_spin);

	// Pre-calculation settings (strictly capped at 10% of total physical RAM)
	const std::string pre_cap_str = format_bytes(manager_->precompute_ram_cap_bytes());
	auto *chk_precalc = new QCheckBox(
		QStringLiteral("Pre-calculate video in RAM at load (max 10% of total RAM: %1)")
			.arg(QString::fromStdString(pre_cap_str)),
		&dlg);
	chk_precalc->setChecked(s.precompute_ram);
	form->addRow(QString(), chk_precalc);

	auto *precalc_min_spin = new QSpinBox(&dlg);
	precalc_min_spin->setRange(5, 120);
	precalc_min_spin->setSingleStep(5);
	precalc_min_spin->setSuffix(QStringLiteral(" min"));
	precalc_min_spin->setValue(s.precompute_max_minutes);
	precalc_min_spin->setEnabled(s.precompute_ram);
	connect(chk_precalc, &QCheckBox::toggled, precalc_min_spin, &QSpinBox::setEnabled);
	form->addRow(QStringLiteral("Pre-calc max length:"), precalc_min_spin);

	// Toggles
	auto *chk_mon = new QCheckBox(
		QStringLiteral("Auto-enable Audio Monitoring when creating a new source"), &dlg);
	chk_mon->setChecked(s.auto_monitor_audio);
	form->addRow(QString(), chk_mon);

	auto *chk_del_prev = new QCheckBox(
		QStringLiteral("Auto-delete previous video from RAM when playing a new one"), &dlg);
	chk_del_prev->setChecked(s.auto_delete_previous);
	form->addRow(QString(), chk_del_prev);

	lay->addLayout(form);

	auto *hk_hint = new QLabel(
		QStringLiteral("<i>Tip: Bind global shortcuts in OBS Settings → Hotkeys "
			       "(search \"React Video Loader\" for Play/Pause, ±5s, Paste &amp; Play, and Delete!).</i>"),
		&dlg);
	hk_hint->setWordWrap(true);
	lay->addWidget(hk_hint);

	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
	connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
	lay->addWidget(buttons);

	if (dlg.exec() == QDialog::Accepted && manager_) {
		s.custom_yt_dlp_path = custom_edit->text().trimmed().toStdString();
		s.max_ram_mb = ram_spin->value();
		s.precompute_ram = chk_precalc->isChecked();
		s.precompute_max_minutes = precalc_min_spin->value();
		s.auto_monitor_audio = chk_mon->isChecked();
		s.auto_delete_previous = chk_del_prev->isChecked();
		manager_->update_settings(s);
	}

	disconnect(upd_conn);
}

} // namespace ramreact
