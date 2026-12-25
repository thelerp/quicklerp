#pragma once

#include <qobject.h>
#include <qtmetamacros.h>

class TestLazyLoader: public QObject {
	Q_OBJECT;

private slots:
	void cancelActiveAsyncWhileLoading();
	void cancelSetLoadingEmitsSignal();
	void incubationFailureNullsIncubator();
	void reentrantDeactivateOnCompletion();
	void noWatchDisablesWatchFiles();
	void quickItemReturnsVisualItemOrNull();
};
