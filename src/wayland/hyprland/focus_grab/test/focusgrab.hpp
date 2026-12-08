#pragma once

#include <qobject.h>
#include <qtmetamacros.h>

class TestFocusGrab: public QObject {
	Q_OBJECT;

private slots:
	void addRemoveIdempotentAndCleansUpConnections();
	void pooledHideShowDoesNotStackOrReaddRemovedWindow();
	void windowDestroyedCleansUpTrackedState();
};
