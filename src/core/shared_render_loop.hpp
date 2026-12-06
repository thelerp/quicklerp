#pragma once

#include <private/qsgrenderloop_p.h>
#include <qelapsedtimer.h>
#include <qhash.h>
#include <qobject.h>
#include <qset.h>

QT_BEGIN_NAMESPACE
class QRhi;
class QOffscreenSurface;
class QQuickWindow;
class QQmlEngine;
class QSGContext;
class QSGRenderContext;
QT_END_NAMESPACE

namespace qs::core {

/// Single-QRhi (and optionally single-QSGRenderContext) Qt Quick render loop
/// for multi-surface Wayland shells. Shares one GPU device/GL context, one
/// texture atlas, and one glyph cache across all QQuickWindows instead of
/// spawning a separate QRhi + QSGRenderThread per PanelWindow.
class SharedRhiRenderLoop: public QSGRenderLoop {
	Q_OBJECT;

public:
	explicit SharedRhiRenderLoop(bool shareRenderContext = true);
	~SharedRhiRenderLoop() override;

	void show(QQuickWindow* window) override;
	void hide(QQuickWindow* window) override;
	void windowDestroyed(QQuickWindow* window) override;

	void exposureChanged(QQuickWindow* window) override;
	QImage grab(QQuickWindow* window) override;

	void maybeUpdate(QQuickWindow* window) override;
	void update(QQuickWindow* window) override { this->maybeUpdate(window); }
	void handleUpdateRequest(QQuickWindow* window) override;

	void releaseResources(QQuickWindow* window) override;

	[[nodiscard]] QAnimationDriver* animationDriver() const override { return nullptr; }
	[[nodiscard]] QSGContext* sceneGraphContext() const override;
	[[nodiscard]] QSGRenderContext* createRenderContext(QSGContext* sg) const override;

protected:
	bool eventFilter(QObject* watched, QEvent* event) override;

private:
	struct WindowData {
		QSGRenderContext* rc = nullptr;
		QElapsedTimer timeBetweenRenders;
		bool updatePending : 1 = false;
		bool swapchainOutOfDate : 1 = false;
		bool signaledInitialized : 1 = false;
		bool filterInstalled : 1 = false;
	};

	bool ensureRhi(QQuickWindow* window, WindowData& data);
	void renderWindow(QQuickWindow* window);
	void releaseSwapchain(QQuickWindow* window);
	void handleDeviceLoss();
	void teardownGraphics();

	QHash<QQuickWindow*, WindowData> m_windows;
	QSGContext* m_sg = nullptr;
	mutable QSet<QSGRenderContext*> m_pendingRenderContexts;

	QRhi* m_sharedRhi = nullptr;
	bool m_ownSharedRhi = true;
	bool m_rhiDeviceLost = false;
	bool m_rhiDoomed = false;
	QOffscreenSurface* m_sharedOffscreen = nullptr;
	int m_sharedSampleCount = 1;

	bool m_shareRenderContext = true;
	mutable QSGRenderContext* m_sharedRc = nullptr;

	bool m_inPolish = false;
	bool m_swRastFallbackDueToSwapchainFailure = false;
};

void maybeInstallSharedRenderLoop();
void scheduleMemoryTrim(QQmlEngine* engine, int delayMs = 2500);

} // namespace qs::core
