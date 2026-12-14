#pragma once

#include "react-manager.hpp"

#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QSlider>
#include <QTimer>
#include <QWidget>

namespace ramreact {

class ClickableSlider : public QSlider {
	Q_OBJECT
public:
	explicit ClickableSlider(Qt::Orientation orientation, QWidget *parent = nullptr);

protected:
	void mousePressEvent(QMouseEvent *ev) override;
	void mouseMoveEvent(QMouseEvent *ev) override;
	void mouseReleaseEvent(QMouseEvent *ev) override;

private:
	int valueForPos(const QPointF &pos) const;
	bool dragging_ = false;
};

class ReactDock : public QWidget {
	Q_OBJECT

public:
	explicit ReactDock(ReactManager *manager, QWidget *parent = nullptr);
	~ReactDock() override = default;

protected:
	bool eventFilter(QObject *obj, QEvent *ev) override;

private slots:
	void onLoadRamClicked();
	void onLoadTempClicked();
	void onQueueRamClicked();
	void onQueueTempClicked();
	void onPasteAndPlayClicked();
	void onCancelActiveDownload();
	void onDeleteCurrentClicked();
	void onDeleteSelectedClicked();
	void onClearAllClicked();
	void onQualityChanged(int index);
	void onSpeedChanged(int index);
	void onSourceComboChanged(int index);
	void onAddSourceClicked();
	void onMonitorToggled(bool checked);
	void onLoopToggled(bool checked);
	void onOpenSettings();
	void onAutoCookiesClicked();
	void onItemDoubleClicked(QListWidgetItem *item);
	void onListContextMenu(const QPoint &pos);
	void refreshLibrary();
	void refreshSources();
	void refreshPlaybackUi();
	void showToast(const QString &msg, bool isError);

private:
	void buildUi();
	uint64_t selectedItemId() const;
	uint64_t activeDownloadId() const;

	QPointer<ReactManager> manager_;
	QTimer *poll_timer_ = nullptr;

	// URL input bar
	QLineEdit *url_edit_ = nullptr;
	QPushButton *btn_load_ram_ = nullptr;
	QPushButton *btn_load_temp_ = nullptr;
	QPushButton *btn_paste_play_ = nullptr;
	QPushButton *btn_queue_ram_ = nullptr;
	QPushButton *btn_queue_temp_ = nullptr;
	QComboBox *quality_combo_ = nullptr;

	// Active download strip
	QWidget *dl_strip_ = nullptr;
	QLabel *dl_label_ = nullptr;
	QProgressBar *dl_progress_ = nullptr;
	QPushButton *btn_cancel_dl_ = nullptr;

	// Now Playing & transport
	QLabel *title_label_ = nullptr;
	QLabel *subtitle_label_ = nullptr;
	ClickableSlider *seek_slider_ = nullptr;
	QLabel *time_label_ = nullptr;
	QPushButton *btn_restart_ = nullptr;
	QPushButton *btn_rew_ = nullptr;
	QPushButton *btn_play_pause_ = nullptr;
	QPushButton *btn_fwd_ = nullptr;
	QComboBox *speed_combo_ = nullptr;
	QPushButton *btn_loop_ = nullptr;
	QPushButton *btn_delete_ = nullptr;

	// RAM queue list
	QListWidget *list_widget_ = nullptr;

	// Footer
	QComboBox *source_combo_ = nullptr;
	QPushButton *btn_add_source_ = nullptr;
	QPushButton *btn_monitor_ = nullptr;
	QLabel *ram_label_ = nullptr;
	QPushButton *btn_clear_all_ = nullptr;
	QPushButton *btn_settings_ = nullptr;
	QLabel *toast_label_ = nullptr;
	QPushButton *btn_fix_cookies_ = nullptr;

	QString last_submitted_url_;

	bool user_scrubbing_ = false;
	bool updating_controls_ = false;
	uint64_t current_dl_id_ = 0;
};

} // namespace ramreact
