#include "popupwindow.hpp"

#include <qquickitem.h>
#include <qquickwindow.h>
#include <qsignalspy.h>
#include <qtenvironmentvariables.h>
#include <qtest.h>
#include <qtestcase.h>
#include <qwindow.h>

#include "../popupwindow.hpp"
#include "../proxywindow.hpp"

void TestPopupWindow::initiallyVisible() { // NOLINT
	auto parent = ProxyWindowBase();
	auto popup = ProxyPopupWindow();

	popup.anchor()->setWindow(&parent);
	popup.setVisible(true);

	parent.reload();
	popup.reload();

	QVERIFY(popup.isVisible());
	QVERIFY(popup.backingWindow()->isVisible());
	QCOMPARE(popup.backingWindow()->transientParent(), parent.backingWindow());
}

void TestPopupWindow::reloadReparent() { // NOLINT
	// first generation
	auto parent = ProxyWindowBase();
	auto popup = ProxyPopupWindow();

	auto* win2 = new QQuickWindow();
	win2->setVisible(true);

	parent.setVisible(true);
	popup.anchor()->setWindow(&parent);
	popup.setVisible(true);

	parent.reload();
	popup.reload();

	// second generation
	auto newParent = ProxyWindowBase();
	auto newPopup = ProxyPopupWindow();

	newPopup.anchor()->setWindow(&newParent);
	newPopup.setVisible(true);

	auto* oldWindow = popup.backingWindow();
	auto* oldTransientParent = oldWindow->transientParent();

	auto spy = QSignalSpy(oldWindow, &QWindow::visibleChanged);

	newParent.reload(&parent);
	newPopup.reload(&popup);

	QVERIFY(newPopup.isVisible());
	QVERIFY(newPopup.backingWindow()->isVisible());
	QCOMPARE(newPopup.backingWindow()->transientParent(), oldTransientParent);
	QCOMPARE(newPopup.backingWindow()->transientParent(), newParent.backingWindow());
	QCOMPARE(spy.length(), 0);
}

void TestPopupWindow::reloadUnparent() { // NOLINT
	// first generation
	auto parent = ProxyWindowBase();
	auto popup = ProxyPopupWindow();

	popup.anchor()->setWindow(&parent);
	popup.setVisible(true);

	parent.reload();
	popup.reload();

	// second generation
	auto newPopup = ProxyPopupWindow();

	// parent not set
	newPopup.setVisible(true);
	newPopup.reload(&popup);

	QVERIFY(!newPopup.isVisible());
	QVERIFY(!newPopup.backingWindow() || !newPopup.backingWindow()->isVisible());
}

void TestPopupWindow::invisibleWithoutParent() { // NOLINT
	auto popup = ProxyPopupWindow();

	popup.setVisible(true);
	popup.reload();

	QVERIFY(!popup.isVisible());
}

void TestPopupWindow::moveWithParent() { // NOLINT
	auto parent = ProxyWindowBase();
	auto popup = ProxyPopupWindow();

	popup.anchor()->setWindow(&parent);
	auto rect = popup.anchor()->rect();
	rect.x = 10;
	rect.y = 10;
	popup.anchor()->setRect(rect);
	popup.setVisible(true);

	parent.reload();
	popup.reload();

	QCOMPARE(popup.x(), parent.x() + 10);
	QCOMPARE(popup.y(), parent.y() + 10);

	parent.backingWindow()->setX(10);
	parent.backingWindow()->setY(10);

	QCOMPARE(popup.x(), parent.x() + 10);
	QCOMPARE(popup.y(), parent.y() + 10);
}

void TestPopupWindow::attachParentLate() { // NOLINT
	auto parent = ProxyWindowBase();
	auto popup = ProxyPopupWindow();

	popup.setVisible(true);

	parent.reload();
	popup.reload();

	QVERIFY(!popup.isVisible());

	popup.anchor()->setWindow(&parent);
	QVERIFY(popup.isVisible());
	QVERIFY(popup.backingWindow()->isVisible());
	QCOMPARE(popup.backingWindow()->transientParent(), parent.backingWindow());
}

void TestPopupWindow::reparentLate() { // NOLINT
	auto parent = ProxyWindowBase();
	auto popup = ProxyPopupWindow();

	popup.anchor()->setWindow(&parent);
	popup.setVisible(true);

	parent.reload();
	popup.reload();

	QCOMPARE(popup.x(), parent.x());
	QCOMPARE(popup.y(), parent.y());

	auto parent2 = ProxyWindowBase();
	parent2.reload();

	parent2.backingWindow()->setX(10);
	parent2.backingWindow()->setY(10);

	popup.anchor()->setWindow(&parent2);
	QVERIFY(popup.isVisible());
	QVERIFY(popup.backingWindow()->isVisible());
	QCOMPARE(popup.backingWindow()->transientParent(), parent2.backingWindow());
	QCOMPARE(popup.x(), parent2.x());
	QCOMPARE(popup.y(), parent2.y());
}

void TestPopupWindow::xMigrationFix() { // NOLINT
	auto parent = ProxyWindowBase();
	auto popup = ProxyPopupWindow();

	popup.anchor()->setWindow(&parent);
	popup.setVisible(true);

	parent.reload();
	popup.reload();

	QCOMPARE(popup.x(), parent.x());

	popup.setVisible(false);
	popup.setVisible(true);

	QCOMPARE(popup.x(), parent.x());
}

void TestPopupWindow::reuseAcrossHideShow() { // NOLINT
	qunsetenv("QS_DELETE_ON_INVISIBLE");

	auto parent = ProxyWindowBase();
	auto popup = ProxyPopupWindow();

	QQuickItem child;
	child.setParentItem(popup.contentItem());

	popup.setImplicitWidth(120);
	popup.setImplicitHeight(80);
	popup.anchor()->setWindow(&parent);
	popup.setVisible(true);

	parent.reload();
	popup.reload();

	auto* backing = popup.backingWindow();
	QVERIFY(backing != nullptr);
	QVERIFY(backing->isVisible());
	QCOMPARE(child.window(), backing);
	QCOMPARE(backing->type(), Qt::ToolTip);

	QSignalSpy windowChangedSpy(&child, &QQuickItem::windowChanged);
	QSignalSpy anchoringSpy(popup.anchor(), &PopupAnchor::anchoring);

	for (int i = 0; i < 25; ++i) {
		popup.setVisible(false);
		QCOMPARE(popup.backingWindow(), backing);
		QVERIFY(!backing->isVisible());
		QCOMPARE(backing->transientParent(), nullptr);

		// Toggle grabFocus and resize while hidden.
		const bool grab = (i % 2) == 0;
		popup.bindableGrabFocus().setValue(grab);
		popup.setImplicitWidth(120 + (i % 4) * 10);
		popup.setImplicitHeight(80 + (i % 3) * 10);

		const int prevAnchoring = anchoringSpy.length();
		popup.setVisible(true);
		QCOMPARE(popup.backingWindow(), backing);
		QVERIFY(backing->isVisible());
		QCOMPARE(backing->transientParent(), parent.backingWindow());
		QCOMPARE(backing->type(), grab ? Qt::Popup : Qt::ToolTip);
		QCOMPARE(backing->width(), popup.implicitWidth());
		QCOMPARE(backing->height(), popup.implicitHeight());
		QVERIFY(anchoringSpy.length() >= prevAnchoring + 1);
	}

	// Zero QQuickItem reparenting across all 25 hide/show cycles.
	QCOMPARE(windowChangedSpy.length(), 0);
}

void TestPopupWindow::deleteOnInvisibleEscapeHatch() { // NOLINT
	qputenv("QS_DELETE_ON_INVISIBLE", "1");

	auto parent = ProxyWindowBase();
	auto popup = ProxyPopupWindow();

	popup.anchor()->setWindow(&parent);
	popup.setVisible(true);

	parent.reload();
	popup.reload();

	QVERIFY(popup.backingWindow() != nullptr);
	popup.setVisible(false);
	QCOMPARE(popup.backingWindow(), nullptr);

	popup.setVisible(true);
	QVERIFY(popup.backingWindow() != nullptr);
	QVERIFY(popup.backingWindow()->isVisible());

	qunsetenv("QS_DELETE_ON_INVISIBLE");
}

QTEST_MAIN(TestPopupWindow);
