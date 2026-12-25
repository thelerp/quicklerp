#include "lazyloader.hpp"

#include <qcoreapplication.h>
#include <qqmlcomponent.h>
#include <qqmlengine.h>
#include <qqmlincubator.h>
#include <qquickitem.h>
#include <qsignalspy.h>
#include <qtenvironmentvariables.h>
#include <qtest.h>
#include <qtestcase.h>

#include "../lazyloader.hpp"
#include "../qmlglobal.hpp"

void TestLazyLoader::cancelActiveAsyncWhileLoading() { // NOLINT
	QQmlEngine engine;
	QQmlComponent comp(&engine);
	comp.setData("import QtQuick; QtObject { property int v: 42 }", QUrl("qrc:/test_ok.qml"));
	QVERIFY(comp.isReady());

	LazyLoader loader;
	loader.setComponent(&comp);
	// Complete reload so incubateIfReady() is allowed to run.
	loader.reload(nullptr);

	QSignalSpy loadingSpy(&loader, &LazyLoader::loadingChanged);
	QSignalSpy activeSpy(&loader, &LazyLoader::activeChanged);

	loader.setActiveAsync(true);
	// Even if Qt finishes synchronously for trivial objects or stays async:
	if (loader.isLoading()) {
		QCOMPARE(loadingSpy.count(), 1);
		loader.setActiveAsync(false);
		QVERIFY(!loader.isLoading());
		QVERIFY(!loader.isActive());
		QCOMPARE(loadingSpy.count(), 2);
		QCoreApplication::processEvents();
		QVERIFY(!loader.isActive());
		QCOMPARE(activeSpy.count(), 0);
	} else {
		// If incubation completed immediately, activeAsync(false) should still unload.
		loader.setActiveAsync(false);
		QVERIFY(!loader.isActive());
		QVERIFY(!loader.isLoading());
	}
}

void TestLazyLoader::cancelSetLoadingEmitsSignal() { // NOLINT
	QQmlEngine engine;
	QQmlIncubationController controller;
	engine.setIncubationController(&controller);

	QQmlComponent comp(&engine);
	// With an incubation controller installed, Asynchronous incubation stays pending
	// until incubateFor() is driven, letting us deterministically test in-flight cancellation.
	comp.setData(
	    "import QtQuick; Item { Repeater { model: 20; Item { width: 10; height: 10 } } }",
	    QUrl("qrc:/test_async.qml")
	);
	QVERIFY(comp.isReady());

	LazyLoader loader;
	loader.setComponent(&comp);
	loader.reload(nullptr);

	QSignalSpy loadingSpy(&loader, &LazyLoader::loadingChanged);
	QSignalSpy activeSpy(&loader, &LazyLoader::activeChanged);

	loader.setLoading(true);
	QVERIFY(loader.isLoading());
	QCOMPARE(loadingSpy.count(), 1);

	loader.setLoading(false);
	QVERIFY(!loader.isLoading());
	QVERIFY(!loader.isActive());
	QCOMPARE(loadingSpy.count(), 2);

	// Also verify setActiveAsync(false) cancels an in-flight async load.
	loadingSpy.clear();
	loader.setActiveAsync(true);
	QVERIFY(loader.isLoading());
	QCOMPARE(loadingSpy.count(), 1);

	loader.setActiveAsync(false);
	QVERIFY(!loader.isLoading());
	QVERIFY(!loader.isActive());
	QCOMPARE(loadingSpy.count(), 2);

	// Drive incubation controller to prove the cancelled incubator will never finish.
	controller.incubateFor(50);
	QCoreApplication::processEvents();
	QVERIFY(!loader.isActive());
	QCOMPARE(activeSpy.count(), 0);
}

void TestLazyLoader::incubationFailureNullsIncubator() { // NOLINT
	QQmlEngine engine;
	QQmlComponent comp(&engine);
	comp.setData("import QtQuick; NonExistentTypeFooBar {}", QUrl("qrc:/test_fail.qml"));
	// Component with invalid type errors on load; instead test runtime failure with required property missing.
	QQmlComponent reqComp(&engine);
	reqComp.setData(
	    "import QtQuick; QtObject { required property int mustProvide }",
	    QUrl("qrc:/test_req.qml")
	);
	QVERIFY(reqComp.isReady());

	LazyLoader loader;
	loader.setComponent(&reqComp);
	loader.reload(nullptr);

	QSignalSpy loadingSpy(&loader, &LazyLoader::loadingChanged);
	loader.setActive(true);
	QCoreApplication::processEvents();

	// After incubation fails, incubator must be nulled so isLoading() is false and cleanup does not UAF.
	QVERIFY(!loader.isLoading());
	QVERIFY(!loader.isActive());
	QVERIFY(loadingSpy.count() >= 2);

	// Calling setActive(false) / setLoading(false) afterwards must not touch a freed incubator.
	loader.setActive(false);
	loader.setLoading(false);
	QVERIFY(!loader.isLoading());
	QVERIFY(!loader.isActive());
}

void TestLazyLoader::reentrantDeactivateOnCompletion() { // NOLINT
	QQmlEngine engine;
	QQmlIncubationController controller;
	engine.setIncubationController(&controller);

	QQmlComponent comp(&engine);
	comp.setData("import QtQuick; QtObject { property int v: 7 }", QUrl("qrc:/test_reentrant.qml"));
	QVERIFY(comp.isReady());

	// 1. Synchronous completion: activeChanged handler calls setActive(false) re-entrantly.
	{
		LazyLoader loader;
		loader.setComponent(&comp);
		loader.reload(nullptr);

		int activatedCount = 0;
		QObject::connect(&loader, &LazyLoader::activeChanged, &loader, [&]() {
			if (loader.isActive()) {
				++activatedCount;
				QVERIFY(!loader.isLoading());
				loader.setActive(false);
			}
		});

		loader.setActive(true);
		QCOMPARE(activatedCount, 1);
		QVERIFY(!loader.isActive());
		QVERIFY(!loader.isLoading());
		QCOMPARE(loader.item(), nullptr);
		QCoreApplication::processEvents();
		QVERIFY(!loader.isActive());
		QVERIFY(!loader.isLoading());
	}

	// 2. Asynchronous completion: itemChanged handler calls setActive(false) re-entrantly.
	{
		QQmlComponent asyncComp(&engine);
		asyncComp.setData(
		    "import QtQuick; Item { Repeater { model: 10; Item { width: 4; height: 4 } } }",
		    QUrl("qrc:/test_reentrant_async.qml")
		);
		QVERIFY(asyncComp.isReady());

		LazyLoader loader;
		loader.setComponent(&asyncComp);
		loader.reload(nullptr);

		int itemReadyCount = 0;
		QObject::connect(&loader, &LazyLoader::itemChanged, &loader, [&]() {
			if (loader.isActive()) {
				++itemReadyCount;
				QVERIFY(!loader.isLoading());
				loader.setActive(false);
			}
		});

		loader.setActiveAsync(true);
		QVERIFY(loader.isLoading());
		controller.incubateFor(200);
		QCoreApplication::processEvents();

		QCOMPARE(itemReadyCount, 1);
		QVERIFY(!loader.isActive());
		QVERIFY(!loader.isLoading());
		QCOMPARE(loader.item(), nullptr);
	}

	// 3. Re-entrant deactivate followed immediately by starting a new async load must not clobber it.
	{
		QQmlComponent asyncComp(&engine);
		asyncComp.setData(
		    "import QtQuick; Item { Repeater { model: 10; Item { width: 4; height: 4 } } }",
		    QUrl("qrc:/test_reentrant_restart.qml")
		);
		QVERIFY(asyncComp.isReady());

		LazyLoader loader;
		loader.setComponent(&asyncComp);
		loader.reload(nullptr);

		bool restarted = false;
		QObject::connect(&loader, &LazyLoader::activeChanged, &loader, [&]() {
			if (loader.isActive() && !restarted) {
				restarted = true;
				loader.setActive(false);
				loader.setLoading(true);
			}
		});

		loader.setActive(true);
		QVERIFY(restarted);
		QVERIFY(loader.isLoading());
		QVERIFY(!loader.isActive());

		controller.incubateFor(200);
		QCoreApplication::processEvents();
		QVERIFY(loader.isActive());
		QVERIFY(!loader.isLoading());
	}
}

void TestLazyLoader::noWatchDisablesWatchFiles() { // NOLINT
	const bool hadNoWatch = qEnvironmentVariableIsSet("QS_NO_WATCH");
	const QByteArray oldNoWatch = qgetenv("QS_NO_WATCH");

	qunsetenv("QS_NO_WATCH");
	QuickshellSettings::instance()->setWatchFiles(true);
	QVERIFY(QuickshellSettings::instance()->watchFiles());

	qputenv("QS_NO_WATCH", "1");
	QVERIFY(!QuickshellSettings::instance()->watchFiles());

	if (hadNoWatch) qputenv("QS_NO_WATCH", oldNoWatch);
	else qunsetenv("QS_NO_WATCH");
}

void TestLazyLoader::quickItemReturnsVisualItemOrNull() { // NOLINT
	QQmlEngine engine;
	QQmlComponent itemComp(&engine);
	itemComp.setData(
	    "import QtQuick; Item { width: 42; height: 24 }",
	    QUrl("qrc:/test_quickitem.qml")
	);
	QVERIFY(itemComp.isReady());

	LazyLoader loader;
	loader.setComponent(&itemComp);
	loader.reload(nullptr);
	QCOMPARE(loader.quickItem(), nullptr);

	loader.setActive(true);
	auto* quickItem = loader.quickItem();
	QVERIFY(quickItem != nullptr);
	QCOMPARE(static_cast<QObject*>(quickItem), loader.item());
	QCOMPARE(quickItem->width(), 42.0);
	QCOMPARE(quickItem->height(), 24.0);

	loader.setActive(false);
	QCOMPARE(loader.quickItem(), nullptr);

	QQmlComponent objComp(&engine);
	objComp.setData("import QtQuick; QtObject {}", QUrl("qrc:/test_qobject.qml"));
	QVERIFY(objComp.isReady());

	loader.setComponent(&objComp);
	loader.setActive(true);
	QVERIFY(loader.item() != nullptr);
	QCOMPARE(loader.quickItem(), nullptr);

	loader.setActive(false);
	QCOMPARE(loader.quickItem(), nullptr);
}

QTEST_MAIN(TestLazyLoader);
