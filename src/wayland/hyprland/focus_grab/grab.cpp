#include "grab.hpp"

#include <private/qwaylandwindow_p.h>
#include <qobject.h>
#include <qtmetamacros.h>
#include <qwindow.h>
#include <wayland-hyprland-focus-grab-v1-client-protocol.h>

namespace qs::hyprland::focus_grab {

FocusGrab::FocusGrab(::hyprland_focus_grab_v1* grab) {
	if (grab) this->init(grab);
}

FocusGrab::~FocusGrab() {
	for (auto& entry: this->trackedWindows) {
		this->disconnectWindow(entry);
	}
	this->trackedWindows.clear();

	if (this->isInitialized()) {
		this->destroy();
	}
}

bool FocusGrab::isActive() const { return this->active; }

namespace {

void clearConn(QMetaObject::Connection& conn) {
	QObject::disconnect(conn);
	conn = {};
}

} // namespace

void FocusGrab::disconnectWayland(TrackedWindow& entry) {
	clearConn(entry.surfaceCreatedConn);
	clearConn(entry.surfaceDestroyedConn);
	clearConn(entry.waylandDestroyedConn);
}

void FocusGrab::disconnectWindow(TrackedWindow& entry) {
	clearConn(entry.visibleConn);
	this->disconnectWayland(entry);
	clearConn(entry.destroyedConn);
}

void FocusGrab::syncWaylandSurface(TrackedWindow& entry, QWaylandWindow* waylandWindow) {
	if (!waylandWindow || !waylandWindow->surface()) return;
	if (entry.addedSurface == waylandWindow->surface()) return;

	entry.addedSurface = waylandWindow->surface();
	this->addWaylandWindow(waylandWindow);
	this->sync();
}

void FocusGrab::connectVisibleWatcher(QWindow* window, TrackedWindow& entry) {
	if (entry.visibleConn) return;

	entry.visibleConn = QObject::connect(window, &QWindow::visibleChanged, this, [this, window]() {
		if (!window->isVisible()) return;
		auto entryIt = this->trackedWindows.find(window);
		if (entryIt == this->trackedWindows.end()) return;

		if (window->handle() == nullptr) {
			window->create();
		}

		if (auto* waylandWindow = dynamic_cast<QWaylandWindow*>(window->handle())) {
			clearConn(entryIt->visibleConn);
			this->attachWaylandWindow(window, *entryIt, waylandWindow);
		}
	});
}

void FocusGrab::attachWaylandWindow(
    QWindow* window,
    TrackedWindow& entry,
    QWaylandWindow* waylandWindow
) {
	if (!waylandWindow) return;

	if (entry.waylandWindow != waylandWindow) {
		this->disconnectWayland(entry);
		if (entry.waylandWindow) {
			this->pendingAdditions.removeAll(entry.waylandWindow);
		}
		entry.waylandWindow = waylandWindow;
		entry.addedSurface = nullptr;

		entry.surfaceCreatedConn = QObject::connect(
		    waylandWindow,
		    &QWaylandWindow::surfaceCreated,
		    this,
		    [this, window]() {
			    auto entryIt = this->trackedWindows.find(window);
			    if (entryIt == this->trackedWindows.end()) return;
			    this->syncWaylandSurface(*entryIt, dynamic_cast<QWaylandWindow*>(window->handle()));
		    }
		);

		entry.surfaceDestroyedConn = QObject::connect(
		    waylandWindow,
		    &QWaylandWindow::surfaceDestroyed,
		    this,
		    [this, window]() {
			    auto entryIt = this->trackedWindows.find(window);
			    if (entryIt == this->trackedWindows.end()) return;
			    entryIt->addedSurface = nullptr;
			    if (entryIt->waylandWindow) {
				    this->pendingAdditions.removeAll(entryIt->waylandWindow);
			    }
		    }
		);

		entry.waylandDestroyedConn = QObject::connect(
		    waylandWindow,
		    &QObject::destroyed,
		    this,
		    [this, window, waylandWindow]() {
			    auto entryIt = this->trackedWindows.find(window);
			    if (entryIt == this->trackedWindows.end()) return;
			    this->pendingAdditions.removeAll(waylandWindow);
			    if (entryIt->waylandWindow == waylandWindow) {
				    entryIt->waylandWindow = nullptr;
				    entryIt->addedSurface = nullptr;
				    entryIt->surfaceCreatedConn = {};
				    entryIt->surfaceDestroyedConn = {};
				    entryIt->waylandDestroyedConn = {};
				    this->connectVisibleWatcher(window, *entryIt);
			    }
		    }
		);
	}

	this->syncWaylandSurface(entry, waylandWindow);
}

void FocusGrab::addWindow(QWindow* window) {
	if (!window) return;

	auto it = this->trackedWindows.find(window);
	if (it == this->trackedWindows.end()) {
		it = this->trackedWindows.insert(window, TrackedWindow {});
		it->destroyedConn = QObject::connect(window, &QObject::destroyed, this, [this, window]() {
			auto entryIt = this->trackedWindows.find(window);
			if (entryIt != this->trackedWindows.end()) {
				this->disconnectWindow(*entryIt);
				if (entryIt->waylandWindow) {
					this->pendingAdditions.removeAll(entryIt->waylandWindow);
				}
				this->trackedWindows.erase(entryIt);
			}
		});
	}

	if (auto* waylandWindow = dynamic_cast<QWaylandWindow*>(window->handle())) {
		clearConn(it->visibleConn);
		this->attachWaylandWindow(window, *it, waylandWindow);
	} else {
		this->connectVisibleWatcher(window, *it);
	}
}

void FocusGrab::removeWindow(QWindow* window) {
	if (!window) return;

	QWaylandWindow* trackedWayland = nullptr;
	::wl_surface* addedSurface = nullptr;
	if (auto it = this->trackedWindows.find(window); it != this->trackedWindows.end()) {
		trackedWayland = it->waylandWindow;
		addedSurface = it->addedSurface;
		this->disconnectWindow(*it);
		this->trackedWindows.erase(it);
	}

	if (trackedWayland) {
		this->pendingAdditions.removeAll(trackedWayland);
	}

	if (auto* waylandWindow = dynamic_cast<QWaylandWindow*>(window->handle())) {
		this->pendingAdditions.removeAll(waylandWindow);
		if (waylandWindow->surface() && addedSurface == waylandWindow->surface()) {
			if (this->isInitialized()) {
				this->remove_surface(waylandWindow->surface());
			}
			this->commitRequired = true;
		}
	}
}

void FocusGrab::addWaylandWindow(QWaylandWindow* window) {
	if (this->isInitialized()) {
		this->add_surface(window->surface());
	}
	this->pendingAdditions.append(window);
	this->commitRequired = true;
}

void FocusGrab::sync() {
	if (this->transactionActive) return;

	if (this->commitRequired) {
		if (this->isInitialized()) {
			this->commit();
		}
		this->commitRequired = false;

		// the protocol will always send cleared() when the grab is deactivated,
		// even if it was due to window destruction, so we don't need to track it.
		if (!this->pendingAdditions.isEmpty()) {
			this->pendingAdditions.clear();

			if (!this->active) {
				this->active = true;
				emit this->activated();
			}
		}
	}
}

void FocusGrab::startTransaction() { this->transactionActive = true; }

void FocusGrab::completeTransaction() {
	this->transactionActive = false;
	this->sync();
}

void FocusGrab::hyprland_focus_grab_v1_cleared() {
	this->active = false;
	emit this->cleared();
}

} // namespace qs::hyprland::focus_grab
