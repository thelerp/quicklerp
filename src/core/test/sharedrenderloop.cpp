#include "sharedrenderloop.hpp"

#include <atomic>
#include <memory>
#include <vector>

#include <QtCore/qcoreapplication.h>
#include <QtCore/qrunnable.h>
#include <qsignalspy.h>
#include <QtCore/qthread.h>
#include <QtGui/qguiapplication.h>
#include <QtQuick/private/qquickwindow_p.h>
#include <QtQuick/private/qsgrenderloop_p.h>
#include <QtQuick/qquickitem.h>
#include <QtQuick/qquickwindow.h>
#include <qtest.h>
#include <qtestcase.h>

#include "../../window/proxywindow.hpp"
#include "../shared_render_loop.hpp"

void TestSharedRenderLoop::multiWindowSharedThreadSingleInitAndGrab() { // NOLINT
	// Construct BOTH windows BEFORE showing either — this triggers the
	// classic double sceneGraphInitialized() bug if m_sharedRc::initialized
	// is not properly disconnected/tracked.
	QQuickWindow w1;
	QQuickWindow w2;
	w1.resize(128, 128);
	w2.resize(128, 128);
	w1.setColor(Qt::red);
	w2.setColor(Qt::blue);

	std::atomic<int> w1InitCount {0};
	std::atomic<int> w2InitCount {0};
	std::atomic<QThread*> w1InitThread {nullptr};
	std::atomic<QThread*> w2InitThread {nullptr};
	std::atomic<int> w1BeforeFrame {0};
	std::atomic<int> w1AfterFrame {0};

	QObject::connect(
	    &w1,
	    &QQuickWindow::sceneGraphInitialized,
	    &w1,
	    [&]() {
		    w1InitCount.fetch_add(1);
		    w1InitThread.store(QThread::currentThread());
	    },
	    Qt::DirectConnection
	);
	QObject::connect(
	    &w2,
	    &QQuickWindow::sceneGraphInitialized,
	    &w2,
	    [&]() {
		    w2InitCount.fetch_add(1);
		    w2InitThread.store(QThread::currentThread());
	    },
	    Qt::DirectConnection
	);
	QObject::connect(
	    &w1,
	    &QQuickWindow::beforeFrameBegin,
	    &w1,
	    [&]() { w1BeforeFrame.fetch_add(1); },
	    Qt::DirectConnection
	);
	QObject::connect(
	    &w1,
	    &QQuickWindow::afterFrameEnd,
	    &w1,
	    [&]() { w1AfterFrame.fetch_add(1); },
	    Qt::DirectConnection
	);

	// Show w1 first and wait until it initializes and renders.
	w1.show();
	QTRY_VERIFY_WITH_TIMEOUT(w1InitCount.load() >= 1, 5000);
	QCoreApplication::processEvents();

	// w2 has NOT been shown yet — it must NOT have received a premature init.
	QCOMPARE(w1InitCount.load(), 1);
	QCOMPARE(w2InitCount.load(), 0);

	// Now show w2 and wait for it to initialize.
	w2.show();
	QTRY_VERIFY_WITH_TIMEOUT(w2InitCount.load() >= 1, 5000);
	QCoreApplication::processEvents();

	// Both windows must have received sceneGraphInitialized() EXACTLY ONCE!
	QCOMPARE(w1InitCount.load(), 1);
	QCOMPARE(w2InitCount.load(), 1);

	const bool singleThread = qEnvironmentVariableIntValue("QS_SHARED_RHI_SINGLE_THREAD") == 1;
	QThread* guiThread = QGuiApplication::instance()->thread();
	if (singleThread) {
		QCOMPARE(w1InitThread.load(), guiThread);
		QCOMPARE(w2InitThread.load(), guiThread);
	} else {
		// Must run on ONE dedicated render thread (not GUI thread, and identical for both windows).
		QVERIFY(w1InitThread.load() != nullptr);
		QVERIFY(w1InitThread.load() != guiThread);
		QCOMPARE(w1InitThread.load(), w2InitThread.load());
	}

	// Both windows must share the exact same QRhi, and share QSGRenderContext iff QS_SHARED_RC != 0.
	const bool shareRc = !qEnvironmentVariableIsSet("QS_SHARED_RC")
	                  || qEnvironmentVariableIntValue("QS_SHARED_RC") != 0;
	auto* d1 = QQuickWindowPrivate::get(&w1);
	auto* d2 = QQuickWindowPrivate::get(&w2);
	QVERIFY(d1->rhi != nullptr);
	QCOMPARE(d1->rhi, d2->rhi);
	QVERIFY(d1->context != nullptr);
	QVERIFY(d2->context != nullptr);
	if (shareRc) QCOMPARE(d1->context, d2->context);
	else QVERIFY(d1->context != d2->context);

	// Exercise normal (non-inExpose) parallel update frames on both windows.
	std::atomic<int> w1Swaps {0};
	std::atomic<int> w2Swaps {0};
	QObject::connect(
	    &w1,
	    &QQuickWindow::frameSwapped,
	    &w1,
	    [&]() { w1Swaps.fetch_add(1); },
	    Qt::DirectConnection
	);
	QObject::connect(
	    &w2,
	    &QQuickWindow::frameSwapped,
	    &w2,
	    [&]() { w2Swaps.fetch_add(1); },
	    Qt::DirectConnection
	);
	for (int i = 0; i < 4; ++i) {
		w1.update();
		w2.update();
		QCoreApplication::processEvents();
	}
	QTRY_VERIFY_WITH_TIMEOUT(w1Swaps.load() >= 1 && w2Swaps.load() >= 1, 5000);
	QCOMPARE(w1InitCount.load(), 1);
	QCOMPARE(w2InitCount.load(), 1);

	// Test postJob runs on the render thread.
	std::atomic<bool> jobRan {false};
	std::atomic<QThread*> jobThread {nullptr};
	w1.scheduleRenderJob(
	    QRunnable::create([&]() {
		    jobThread.store(QThread::currentThread());
		    jobRan.store(true);
	    }),
	    QQuickWindow::NoStage
	);
	QTRY_VERIFY_WITH_TIMEOUT(jobRan.load(), 5000);
	QCOMPARE(jobThread.load(), w1InitThread.load());

	// Test grabWindow() works cleanly and emits balanced beforeFrameBegin/afterFrameEnd.
	const int beforeGrabBegin = w1BeforeFrame.load();
	const int beforeGrabEnd = w1AfterFrame.load();
	QImage grabbed = w1.grabWindow();
	QVERIFY(!grabbed.isNull());
	QCOMPARE(grabbed.deviceIndependentSize().toSize(), QSize(128, 128));
	QVERIFY(w1BeforeFrame.load() > beforeGrabBegin);
	QVERIFY(w1AfterFrame.load() > beforeGrabEnd);
	QCOMPARE(w1BeforeFrame.load(), w1AfterFrame.load());

	w1.close();
	w2.close();
	QCoreApplication::processEvents();
}

void TestSharedRenderLoop::destroyUnshownWindowCleanly() { // NOLINT
	// Creating and destroying a QQuickWindow without ever calling show() must not
	// crash or invalidate/destroy m_sharedRc.
	auto unshown = std::make_unique<QQuickWindow>();
	unshown->resize(64, 64);
	unshown.reset();
	QCoreApplication::processEvents();

	QQuickWindow shown;
	shown.resize(64, 64);
	std::atomic<int> inits {0};
	QObject::connect(
	    &shown,
	    &QQuickWindow::sceneGraphInitialized,
	    &shown,
	    [&]() { inits.fetch_add(1); },
	    Qt::DirectConnection
	);
	shown.show();
	QTRY_VERIFY_WITH_TIMEOUT(inits.load() == 1, 5000);
	shown.close();
	QCoreApplication::processEvents();
}

void TestSharedRenderLoop::reentrantWindowAddAndDestroy() { // NOLINT
	// Trigger adding many windows inside afterAnimating() to force map rehash
	// and verify no dangling WindowData reference occurs.
	QQuickWindow primary;
	primary.resize(96, 96);
	std::vector<std::unique_ptr<QQuickWindow>> extras;
	bool spawned = false;

	QObject::connect(&primary, &QQuickWindow::afterAnimating, &primary, [&]() {
		if (spawned) return;
		spawned = true;
		for (int i = 0; i < 8; ++i) {
			auto w = std::make_unique<QQuickWindow>();
			w->resize(32, 32);
			w->show();
			extras.push_back(std::move(w));
		}
	});

	primary.show();
	QTRY_VERIFY_WITH_TIMEOUT(spawned, 5000);
	QCoreApplication::processEvents();

	// Cleanly destroy all extra windows and primary.
	for (auto& w: extras) {
		w->close();
	}
	extras.clear();
	primary.close();
	QCoreApplication::processEvents();
}

void TestSharedRenderLoop::hideShowReuseChurn() { // NOLINT
	// Exercise 25x hide/show churn on BOTH a raw QQuickWindow and a reused
	// ProxyWindowBase (matching PanelWindow/PopupWindow reuse across toggles).
	ProxyWindowBase proxy;
	proxy.setImplicitWidth(96);
	proxy.setImplicitHeight(96);
	proxy.setColor(Qt::green);
	proxy.setVisible(true);

	QQuickItem child;
	child.setParentItem(proxy.contentItem());

	proxy.reload();

	QQuickWindow* backing = proxy.backingWindow();
	QVERIFY(backing != nullptr);
	QCOMPARE(child.window(), backing);

	std::atomic<int> initCount {0};
	std::atomic<int> swapCount {0};
	QObject::connect(
	    backing,
	    &QQuickWindow::sceneGraphInitialized,
	    backing,
	    [&]() { initCount.fetch_add(1); },
	    Qt::DirectConnection
	);
	QObject::connect(
	    backing,
	    &QQuickWindow::frameSwapped,
	    backing,
	    [&]() { swapCount.fetch_add(1); },
	    Qt::DirectConnection
	);

	QSignalSpy windowChangedSpy(&child, &QQuickItem::windowChanged);

	QTRY_VERIFY_WITH_TIMEOUT(initCount.load() == 1 && swapCount.load() >= 1, 5000);
	auto* wd = QQuickWindowPrivate::get(backing);
	QVERIFY(wd->swapchain != nullptr);

	constexpr int CYCLES = 25;
	for (int i = 0; i < CYCLES; ++i) {
		const int prevSwaps = swapCount.load();

		// Hide: backing window must be reused, swapchain must be released cleanly.
		proxy.setVisible(false);
		QCoreApplication::processEvents();
		QCOMPARE(proxy.backingWindow(), backing);
		QVERIFY(!backing->isVisible());
		QCOMPARE(wd->swapchain, nullptr);
		QCOMPARE(child.window(), backing);

		// Mutate geometry & color while hidden on alternating cycles.
		const qint32 targetSize = 96 + ((i % 4) * 16);
		proxy.setImplicitWidth(targetSize);
		proxy.setImplicitHeight(targetSize);
		proxy.setColor((i % 2) == 0 ? QColor(Qt::cyan) : QColor(Qt::magenta));

		// Also test same-tick show -> hide -> show on every 5th cycle.
		if (i % 5 == 0) {
			proxy.setVisible(true);
			proxy.setVisible(false);
		}

		// Re-show: same QQuickWindow, fresh swapchain, NO duplicate sceneGraphInitialized().
		proxy.setVisible(true);
		QCOMPARE(proxy.backingWindow(), backing);
		QTRY_VERIFY_WITH_TIMEOUT(swapCount.load() > prevSwaps, 5000);
		QCoreApplication::processEvents();

		QCOMPARE(initCount.load(), 1);
		QVERIFY(wd->swapchain != nullptr);
	}

	// Zero QQuickItem reparenting across all 25 hide/show cycles!
	QCOMPARE(windowChangedSpy.length(), 0);
	QCOMPARE(initCount.load(), 1);

	// Verify the reused window still grabs cleanly with the final size.
	QImage grabbed = backing->grabWindow();
	QVERIFY(!grabbed.isNull());
	QCOMPARE(grabbed.deviceIndependentSize().toSize(), QSize(proxy.width(), proxy.height()));

	proxy.setVisible(false);
	QCoreApplication::processEvents();
	QCOMPARE(wd->swapchain, nullptr);
}

int main(int argc, char** argv) {
	qputenv("QS_SHARED_RHI", "1");
	if (!qEnvironmentVariableIsSet("QS_SHARED_RC")) {
		qputenv("QS_SHARED_RC", "1");
	}
	QGuiApplication app(argc, argv);
	qs::core::maybeInstallSharedRenderLoop();
	TestSharedRenderLoop tc;
	return QTest::qExec(&tc, argc, argv);
}
