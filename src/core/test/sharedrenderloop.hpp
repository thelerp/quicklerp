#pragma once

#include <qobject.h>
#include <qtmetamacros.h>

class TestSharedRenderLoop: public QObject {
	Q_OBJECT;

private slots:
	void multiWindowSharedThreadSingleInitAndGrab();
	void destroyUnshownWindowCleanly();
	void reentrantWindowAddAndDestroy();
	void hideShowReuseChurn();
	void deviceLossInvalidatesAndRepaintsVisibleWindows();
	void renderThreadAnimatorAdvancesAndStopsCleanly();
};
