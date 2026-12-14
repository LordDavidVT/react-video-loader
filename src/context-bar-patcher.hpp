#pragma once

#include <QObject>
#include <QPointer>
#include <QWidget>

namespace ramreact {

class ReactManager;

// Customizes OBS Studio's native source context bar (MediaControls) exclusively
// when a `ram_react_video_source` is selected:
//   - Replaces OBS's square stop + dead playlist + restart-prone buttons with:
//       1) A clean Play / Pause toggle button (start & stop in place)
//       2) A Trash Bin button that confirms before deleting the video
//   - Leaves every other OBS source type completely untouched.
class ContextBarPatcher : public QObject {
	Q_OBJECT

public:
	explicit ContextBarPatcher(ReactManager *manager, QWidget *main_window,
				   QObject *parent = nullptr);
	~ContextBarPatcher() override;

protected:
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	void tryAttachToEmptySpace();
	void schedulePatchMediaControls(QWidget *mc);
	void patchMediaControls(QWidget *mc);

	QPointer<ReactManager> manager_;
	QPointer<QWidget> main_window_;
	QPointer<QWidget> empty_space_;
};

} // namespace ramreact
