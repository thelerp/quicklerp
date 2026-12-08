#include "focusgrab.hpp"

#include <memory>

#include <private/qwaylandwindow_p.h>
#include <qcoreapplication.h>
#include <qguiapplication.h>
#include <qtest.h>
#include <qtestcase.h>
#include <qwindow.h>

#include "../grab.hpp"

using qs::hyprland::focus_grab::FocusGrab;
using QWaylandWindow = QtWaylandClient::QWaylandWindow;

void TestFocusGrab::addRemoveIdempotentAndCleansUpConnections() { // NOLINT
	FocusGrab grab(nullptr);
	QWindow win;
	win.resize(64, 64);

	grab.addWindow(&win);
	QCOMPARE(grab.trackedWindows.size(), 1);
	QVERIFY(grab.trackedWindows.contains(&win));
	QVERIFY(static_cast<bool>(grab.trackedWindows[&win].destroyedConn));

	// Duplicate addWindow() must be idempotent.
	grab.addWindow(&win);
	QCOMPARE(grab.trackedWindows.size(), 1);

	// removeWindow() must remove all tracking and connections.
	grab.removeWindow(&win);
	QVERIFY(grab.trackedWindows.isEmpty());
	QVERIFY(grab.pendingAdditions.isEmpty());

	// Duplicate removeWindow() must be a safe no-op.
	grab.removeWindow(&win);
	QVERIFY(grab.trackedWindows.isEmpty());

	// Subsequent show/hide must not re-add the removed window.
	grab.commitRequired = false;
	win.show();
	QCoreApplication::processEvents();
	win.hide();
	QCoreApplication::processEvents();
	QVERIFY(grab.trackedWindows.isEmpty());
	QVERIFY(grab.pendingAdditions.isEmpty());
	QVERIFY(!grab.commitRequired);
}

void TestFocusGrab::pooledHideShowDoesNotStackOrReaddRemovedWindow() { // NOLINT
	FocusGrab grab(nullptr);
	grab.startTransaction();

	QWindow win;
	win.resize(64, 64);

	// Add while hidden (no native handle yet) — twice to verify idempotency.
	grab.addWindow(&win);
	grab.addWindow(&win);
	QCOMPARE(grab.trackedWindows.size(), 1);
	QVERIFY(static_cast<bool>(grab.trackedWindows[&win].visibleConn));

	win.show();
	QCoreApplication::processEvents();

	auto* ww = dynamic_cast<QWaylandWindow*>(win.handle());
	if (!ww) {
		// Non-Wayland QPA (e.g. offscreen): still verify removeWindow cleans up cleanly.
		grab.removeWindow(&win);
		QVERIFY(grab.trackedWindows.isEmpty());
		win.hide();
		QCoreApplication::processEvents();
		win.show();
		QCoreApplication::processEvents();
		QVERIFY(grab.trackedWindows.isEmpty());
		win.close();
		return;
	}

	QTRY_VERIFY_WITH_TIMEOUT(ww->surface() != nullptr, 5000);
	QCoreApplication::processEvents();

	// visibleChanged watcher must have disconnected once attached to QWaylandWindow.
	QVERIFY(!static_cast<bool>(grab.trackedWindows[&win].visibleConn));
	QVERIFY(static_cast<bool>(grab.trackedWindows[&win].surfaceCreatedConn));
	QCOMPARE(grab.pendingAdditions.size(), 1);

	// Duplicate addWindow() while visible must NOT duplicate add_surface / pendingAdditions.
	grab.addWindow(&win);
	QCOMPARE(grab.pendingAdditions.size(), 1);

	// Repeated pooled hide/show + wl_surface teardown/recreation cycles on the SAME
	// QWaylandWindow must emit exactly ONE addition per newly created wl_surface
	// (no stacked visibleChanged/surfaceCreated listeners).
	for (int cycle = 0; cycle < 3; ++cycle) {
		grab.pendingAdditions.clear();
		win.hide();
		QCoreApplication::processEvents();
		QVERIFY(grab.trackedWindows.contains(&win));

		// Exercise wl_surface destruction + recreation on the preserved QWaylandWindow
		// (matching pooled layer-shell / popup QWaylandWindow reuse).
		emit ww->surfaceDestroyed();
		QCOMPARE(grab.trackedWindows[&win].addedSurface, nullptr);

		win.show();
		QCoreApplication::processEvents();
		emit ww->surfaceCreated();
		QCOMPARE(grab.pendingAdditions.size(), 1);
	}

	// Destroying the native platform window (QWaylandWindow) while QWindow survives
	// must cleanly clear the old QWaylandWindow and re-attach on next show().
	grab.pendingAdditions.clear();
	win.destroy();
	QCoreApplication::processEvents();
	QVERIFY(grab.trackedWindows.contains(&win));
	QCOMPARE(grab.trackedWindows[&win].waylandWindow, nullptr);
	QVERIFY(static_cast<bool>(grab.trackedWindows[&win].visibleConn));

	win.show();
	QCoreApplication::processEvents();
	ww = dynamic_cast<QWaylandWindow*>(win.handle());
	QVERIFY(ww != nullptr);
	QTRY_VERIFY_WITH_TIMEOUT(ww->surface() != nullptr, 5000);
	QCoreApplication::processEvents();
	QVERIFY(!static_cast<bool>(grab.trackedWindows[&win].visibleConn));
	QCOMPARE(grab.pendingAdditions.size(), 1);

	// Now remove the window while its QWaylandWindow stays alive across hide/show.
	grab.removeWindow(&win);
	QVERIFY(grab.trackedWindows.isEmpty());
	QVERIFY(grab.pendingAdditions.isEmpty());
	QVERIFY(grab.commitRequired);

	grab.commitRequired = false;
	win.hide();
	QCoreApplication::processEvents();
	emit ww->surfaceDestroyed();
	win.show();
	QCoreApplication::processEvents();
	emit ww->surfaceCreated();

	// Must NOT re-add itself after removeWindow()!
	QVERIFY(grab.trackedWindows.isEmpty());
	QVERIFY(grab.pendingAdditions.isEmpty());
	QVERIFY(!grab.commitRequired);

	win.close();
	QCoreApplication::processEvents();
}

void TestFocusGrab::windowDestroyedCleansUpTrackedState() { // NOLINT
	FocusGrab grab(nullptr);
	auto win = std::make_unique<QWindow>();
	win->resize(64, 64);

	grab.addWindow(win.get());
	QCOMPARE(grab.trackedWindows.size(), 1);

	win->show();
	QCoreApplication::processEvents();

	win.reset();
	QCoreApplication::processEvents();

	QVERIFY(grab.trackedWindows.isEmpty());
	QVERIFY(grab.pendingAdditions.isEmpty());
}

QTEST_MAIN(TestFocusGrab);
