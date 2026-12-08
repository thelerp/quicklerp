#pragma once

#include <private/qwaylandwindow_p.h>
#include <qhash.h>
#include <qlist.h>
#include <qobject.h>
#include <qobjectdefs.h>
#include <qtclasshelpermacros.h>
#include <qtmetamacros.h>
#include <qwayland-hyprland-focus-grab-v1.h>
#include <qwindow.h>
#include <wayland-hyprland-focus-grab-v1-client-protocol.h>

#ifdef QS_TEST
class TestFocusGrab;
#endif

namespace qs::hyprland::focus_grab {
using HyprlandFocusGrab = QtWayland::hyprland_focus_grab_v1;

class FocusGrab
    : public QObject
    , public HyprlandFocusGrab {
	using QWaylandWindow = QtWaylandClient::QWaylandWindow;

	Q_OBJECT;
#ifdef QS_TEST
	friend class ::TestFocusGrab;
#endif

public:
	explicit FocusGrab(::hyprland_focus_grab_v1* grab);
	~FocusGrab() override;
	Q_DISABLE_COPY_MOVE(FocusGrab);

	[[nodiscard]] bool isActive() const;
	void addWindow(QWindow* window);
	void removeWindow(QWindow* window);
	void sync();
	void startTransaction();
	void completeTransaction();

signals:
	void activated();
	void cleared();

private:
	struct TrackedWindow {
		QMetaObject::Connection visibleConn;
		QMetaObject::Connection surfaceCreatedConn;
		QMetaObject::Connection surfaceDestroyedConn;
		QMetaObject::Connection waylandDestroyedConn;
		QMetaObject::Connection destroyedConn;
		QWaylandWindow* waylandWindow = nullptr;
		::wl_surface* addedSurface = nullptr;
	};

	void hyprland_focus_grab_v1_cleared() override;

	void disconnectWindow(TrackedWindow& entry);
	void disconnectWayland(TrackedWindow& entry);
	void connectVisibleWatcher(QWindow* window, TrackedWindow& entry);
	void syncWaylandSurface(TrackedWindow& entry, QWaylandWindow* waylandWindow);
	void attachWaylandWindow(QWindow* window, TrackedWindow& entry, QWaylandWindow* waylandWindow);
	void addWaylandWindow(QWaylandWindow* window);

	QHash<QWindow*, TrackedWindow> trackedWindows;
	QList<QWaylandWindow*> pendingAdditions;
	bool commitRequired = false;
	bool transactionActive = false;
	bool active = false;
};

} // namespace qs::hyprland::focus_grab
