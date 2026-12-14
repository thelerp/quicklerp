#include "popupwindow.hpp"
#include <functional>
#include <memory>
#include <utility>

#include <qcoreapplication.h>
#include <qguiapplication.h>
#include <qpa/qplatformscreen.h>
#include <qpa/qwindowsysteminterface.h>
#include <qquickitem.h>
#include <qquickwindow.h>
#include <qscreen.h>
#include <qsignalspy.h>
#include <qtenvironmentvariables.h>
#include <qtest.h>
#include <qtestcase.h>
#include <qwindow.h>

#include "../../core/qmlscreen.hpp"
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

namespace {

class PolishProbeItem: public QQuickItem {
public:
	int polishCount = 0;
	QSize seenWindowSize;
	QSizeF seenContentSize;
	QWindow* seenTransientParent = nullptr;
	QScreen* seenScreen = nullptr;
	std::function<void()> onPolish;

protected:
	void updatePolish() override {
		++this->polishCount;
		if (auto* w = this->window()) {
			this->seenWindowSize = w->size();
			this->seenTransientParent = w->transientParent();
			this->seenScreen = w->screen();
		}
		if (auto* p = this->parentItem()) {
			this->seenContentSize = p->size();
		}
		if (this->onPolish) {
			this->onPolish();
		}
	}
};

class TestPlatformScreen: public QPlatformScreen {
public:
	TestPlatformScreen(QRect geom, qreal dpr, QString name)
	    : mGeometry(geom)
	    , mDpr(dpr)
	    , mName(std::move(name)) {}

	[[nodiscard]] QRect geometry() const override { return this->mGeometry; }
	[[nodiscard]] int depth() const override { return 32; }
	[[nodiscard]] QImage::Format format() const override {
		return QImage::Format_ARGB32_Premultiplied;
	}
	[[nodiscard]] qreal devicePixelRatio() const override { return this->mDpr; }
	[[nodiscard]] QString name() const override { return this->mName; }

private:
	QRect mGeometry;
	qreal mDpr;
	QString mName;
};

class ScopedTestScreen {
public:
	ScopedTestScreen(QRect geom, qreal dpr, QString name) {
		this->platformScreen = new TestPlatformScreen(geom, dpr, std::move(name));
		QWindowSystemInterface::handleScreenAdded(this->platformScreen);
		QCoreApplication::processEvents();
	}

	~ScopedTestScreen() { this->remove(); }

	ScopedTestScreen(const ScopedTestScreen&) = delete;
	ScopedTestScreen& operator=(const ScopedTestScreen&) = delete;

	[[nodiscard]] QScreen* screen() const {
		return this->platformScreen ? this->platformScreen->screen() : nullptr;
	}

	void remove() {
		if (this->platformScreen) {
			auto* ps = this->platformScreen;
			this->platformScreen = nullptr;
			QWindowSystemInterface::handleScreenRemoved(ps);
			QCoreApplication::processEvents();
		}
	}

private:
	TestPlatformScreen* platformScreen = nullptr;
};

class ScreenTrackingProxyWindow: public ProxyWindowBase {
public:
	bool compositorPicksScreen = true;
	int screenDestroyedCount = 0;

	void setScreen(QuickshellScreenInfo* screen) override {
		this->compositorPicksScreen = screen == nullptr || screen->screen == nullptr;
		this->ProxyWindowBase::setScreen(screen);
	}

protected:
	void onScreenDestroyed() override {
		++this->screenDestroyedCount;
		this->compositorPicksScreen = true;
		this->ProxyWindowBase::onScreenDestroyed();
	}
};

bool isWaylandPlatform() {
	return QGuiApplication::platformName().startsWith(QLatin1String("wayland"));
}

} // namespace

void TestPopupWindow::prepareShowRestoresSizeBeforePolish() { // NOLINT
	qunsetenv("QS_DELETE_ON_INVISIBLE");

	auto parent = ProxyWindowBase();
	auto popup = ProxyPopupWindow();

	PolishProbeItem probe;
	probe.setParentItem(popup.contentItem());

	popup.setImplicitWidth(200);
	popup.setImplicitHeight(140);
	popup.anchor()->setWindow(&parent);
	popup.setVisible(true);

	parent.reload();
	popup.reload();

	auto* backing = popup.backingWindow();
	QVERIFY(backing != nullptr);
	QCOMPARE(backing->size(), QSize(200, 140));

	// Simulate compositor shrinking the popup on a previous show (e.g. PopupAdjustment::Resize).
	backing->resize(80, 50);
	QCoreApplication::processEvents();
	QCOMPARE(backing->size(), QSize(80, 50));
	QCOMPARE(popup.contentItem()->size(), QSizeF(80, 50));

	popup.setVisible(false);
	QCOMPARE(popup.backingWindow(), backing);
	QVERIFY(!backing->isVisible());
	QCOMPARE(backing->size(), QSize(80, 50));

	// Dirty polish before re-showing and verify prepareShow() restored implicit size
	// and transientParent/screen BEFORE polishItems() runs.
	probe.polishCount = 0;
	probe.polish();

	QSize anchoringSize;
	auto anchorConn = QObject::connect(popup.anchor(), &PopupAnchor::anchoring, [&] {
		anchoringSize = backing->size();
	});

	popup.setVisible(true);
	QCOMPARE(popup.backingWindow(), backing);
	QCOMPARE(probe.polishCount, 1);
	QCOMPARE(probe.seenWindowSize, QSize(200, 140));
	QCOMPARE(probe.seenContentSize, QSizeF(200, 140));
	QCOMPARE(probe.seenTransientParent, parent.backingWindow());
	QCOMPARE(probe.seenScreen, parent.backingWindow()->screen());
	QCOMPARE(anchoringSize, QSize(200, 140));

	// Also verify layout-driven resize during polishItems() is reflected in finalizeShow()'s
	// reposition() before the window is shown.
	popup.setVisible(false);
	probe.polishCount = 0;
	probe.onPolish = [&] {
		popup.setImplicitWidth(260);
		popup.setImplicitHeight(170);
	};
	probe.polish();

	anchoringSize = {};
	popup.setVisible(true);
	QCOMPARE(probe.polishCount, 1);
	QCOMPARE(backing->size(), QSize(260, 170));
	QCOMPARE(anchoringSize, QSize(260, 170));

	QObject::disconnect(anchorConn);
}

void TestPopupWindow::crossScreenPopupReuse() { // NOLINT
	qunsetenv("QS_DELETE_ON_INVISIBLE");

	std::unique_ptr<ScopedTestScreen> syntheticScreen;
	QScreen* screen1 = QGuiApplication::primaryScreen();
	QScreen* screen2 = nullptr;

	for (auto* s: QGuiApplication::screens()) {
		if (s != screen1) {
			screen2 = s;
			break;
		}
	}

	if (!screen2) {
		if (isWaylandPlatform()) {
			QSKIP("Need >= 2 screens on Wayland to test cross-screen popup reuse");
		}
		syntheticScreen = std::make_unique<ScopedTestScreen>(
		    QRect(1920, 0, 2560, 1440),
		    2.0,
		    QStringLiteral("QS-TEST-2")
		);
		screen2 = syntheticScreen->screen();
	}

	QVERIFY(screen1 != nullptr);
	QVERIFY(screen2 != nullptr);
	QVERIFY(screen1 != screen2);

	QuickshellScreenInfo screen1Info(nullptr, screen1);
	QuickshellScreenInfo screen2Info(nullptr, screen2);

	auto parent1 = ProxyWindowBase();
	auto parent2 = ProxyWindowBase();
	parent1.setScreen(&screen1Info);
	parent2.setScreen(&screen2Info);
	parent1.reload();
	parent2.reload();

	QCOMPARE(parent1.backingWindow()->screen(), screen1);
	QCOMPARE(parent2.backingWindow()->screen(), screen2);

	auto popup = ProxyPopupWindow();
	PolishProbeItem probe;
	probe.setParentItem(popup.contentItem());

	popup.anchor()->setWindow(&parent1);
	popup.setVisible(true);
	popup.reload();

	auto* backing = popup.backingWindow();
	QVERIFY(backing != nullptr);
	QCOMPARE(backing->screen(), screen1);
	QCOMPARE(backing->transientParent(), parent1.backingWindow());

	// Hide (pooled), move anchor to parent2 on screen2, and re-show.
	popup.setVisible(false);
	QCOMPARE(popup.backingWindow(), backing);
	QVERIFY(!backing->isVisible());

	popup.anchor()->setWindow(&parent2);
	probe.polishCount = 0;
	probe.seenScreen = nullptr;
	probe.polish();

	popup.setVisible(true);
	QCOMPARE(popup.backingWindow(), backing);
	QCOMPARE(backing->transientParent(), parent2.backingWindow());
	QCOMPARE(backing->screen(), screen2);
	QCOMPARE(probe.polishCount, 1);
	QCOMPARE(probe.seenScreen, screen2);

	// Reparenting while visible should also sync screen to parent1's screen.
	popup.anchor()->setWindow(&parent1);
	QCOMPARE(popup.backingWindow(), backing);
	QCOMPARE(backing->transientParent(), parent1.backingWindow());
	QCOMPARE(backing->screen(), screen1);
}

void TestPopupWindow::pooledWindowSetScreenNull() { // NOLINT
	qunsetenv("QS_DELETE_ON_INVISIBLE");

	QScreen* primary = QGuiApplication::primaryScreen();
	QVERIFY(primary != nullptr);
	QuickshellScreenInfo primaryInfo(nullptr, primary);

	// 1. Primary screen -> nullptr while hidden pooled.
	{
		ScreenTrackingProxyWindow win;
		win.setScreen(&primaryInfo);
		win.reload();
		QVERIFY(win.backingWindow() != nullptr);
		QVERIFY(!win.compositorPicksScreen);

		win.setVisible(false);
		auto* backing = win.backingWindow();
		QVERIFY(backing != nullptr);
		QVERIFY(!backing->isVisible());

		QSignalSpy screenSpy(&win, &ProxyWindowBase::screenChanged);
		win.setScreen(nullptr);
		QVERIFY(win.compositorPicksScreen);
		QCOMPARE(win.backingWindow(), backing);
		QCOMPARE(win.qscreen(), primary);
		QCOMPARE(screenSpy.length(), 1);

		// Redundant setScreen(nullptr) should not spuriously emit.
		win.setScreen(nullptr);
		QCOMPARE(screenSpy.length(), 1);
	}

	// 2. Secondary screen -> nullptr while hidden pooled updates QWindow::screen() and emits once.
	std::unique_ptr<ScopedTestScreen> syntheticScreen;
	QScreen* screen2 = nullptr;
	for (auto* s: QGuiApplication::screens()) {
		if (s != primary) {
			screen2 = s;
			break;
		}
	}
	if (!screen2 && !isWaylandPlatform()) {
		syntheticScreen = std::make_unique<ScopedTestScreen>(
		    QRect(1920, 0, 1920, 1080),
		    2.0,
		    QStringLiteral("QS-TEST-NULL")
		);
		screen2 = syntheticScreen->screen();
	}

	if (screen2) {
		QuickshellScreenInfo screen2Info(nullptr, screen2);
		ScreenTrackingProxyWindow win;
		win.setScreen(&screen2Info);
		win.reload();

		auto* backing = win.backingWindow();
		QVERIFY(backing != nullptr);
		QCOMPARE(backing->screen(), screen2);

		win.setVisible(false);
		QCOMPARE(win.backingWindow(), backing);
		QVERIFY(!backing->isVisible());

		QSignalSpy screenSpy(&win, &ProxyWindowBase::screenChanged);
		win.setScreen(nullptr);
		QVERIFY(win.compositorPicksScreen);
		QCOMPARE(backing->screen(), primary);
		QCOMPARE(win.qscreen(), primary);
		QCOMPARE(screenSpy.length(), 1);
	}
}

void TestPopupWindow::pooledWindowScreenDestroyed() { // NOLINT
	qunsetenv("QS_DELETE_ON_INVISIBLE");

	if (isWaylandPlatform()) {
		QSKIP("Synthetic QScreen destruction is verified on offscreen QPA");
	}

	QScreen* primary = QGuiApplication::primaryScreen();
	QVERIFY(primary != nullptr);

	ScopedTestScreen doomed(QRect(1920, 0, 1920, 1080), 2.0, QStringLiteral("QS-TEST-DOOMED"));
	QScreen* doomedScreen = doomed.screen();
	QVERIFY(doomedScreen != nullptr);
	QVERIFY(doomedScreen != primary);

	QuickshellScreenInfo doomedInfo(nullptr, doomedScreen);
	ScreenTrackingProxyWindow win;
	win.setScreen(&doomedInfo);
	win.reload();

	auto* backing = win.backingWindow();
	QVERIFY(backing != nullptr);
	QCOMPARE(backing->screen(), doomedScreen);
	QVERIFY(!win.compositorPicksScreen);

	win.setVisible(false);
	QCOMPARE(win.backingWindow(), backing);
	QVERIFY(!backing->isVisible());

	bool compositorPicksAtNotify = false;
	QSignalSpy screenSpy(&win, &ProxyWindowBase::screenChanged);
	QObject::connect(&win, &ProxyWindowBase::screenChanged, &win, [&] {
		compositorPicksAtNotify = win.compositorPicksScreen;
	});

	doomed.remove();

	QCOMPARE(win.screenDestroyedCount, 1);
	QVERIFY(win.compositorPicksScreen);
	QVERIFY(screenSpy.length() >= 1);
	QVERIFY(compositorPicksAtNotify);
	QCOMPARE(backing->screen(), primary);
	QCOMPARE(win.qscreen(), primary);

	// Re-showing the pooled window after its previous screen was destroyed succeeds cleanly.
	win.setVisible(true);
	QCOMPARE(win.backingWindow(), backing);
	QVERIFY(backing->isVisible());
	QCOMPARE(backing->screen(), primary);
}

QTEST_MAIN(TestPopupWindow);
