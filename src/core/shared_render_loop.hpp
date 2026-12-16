#pragma once

#include <memory>
#include <unordered_map>

#include <private/qsgrenderloop_p.h>
#include <qobject.h>
#include <qquickgraphicsconfiguration.h>
#include <qset.h>

QT_BEGIN_NAMESPACE
class QRhi;
class QOffscreenSurface;
class QQuickWindow;
class QQmlEngine;
class QRunnable;
class QSGContext;
class QSGRenderContext;
class QUnifiedTimer;
QT_END_NAMESPACE

#ifdef QS_TEST
class TestSharedRenderLoop;
#endif

namespace qs::core {

/// Single-QRhi (and optionally single-QSGRenderContext) Qt Quick render loop
/// for multi-surface Wayland shells. Shares one GPU device/GL context, one
/// texture atlas, and one glyph cache across all QQuickWindows on a single
/// dedicated render thread (with QS_SHARED_RHI_SINGLE_THREAD=1 escape hatch
/// for GUI-thread rendering) instead of spawning a separate QRhi + render
/// thread per PanelWindow.
class SharedRhiRenderLoop: public QSGRenderLoop {
	Q_OBJECT;
#ifdef QS_TEST
	friend class ::TestSharedRenderLoop;
#endif

public:
	explicit SharedRhiRenderLoop(bool shareRenderContext = true, bool singleThread = false);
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
	void postJob(QQuickWindow* window, QRunnable* job) override;
	void trimSharedContextCaches();

	[[nodiscard]] QAnimationDriver* animationDriver() const override { return nullptr; }
	[[nodiscard]] QSGContext* sceneGraphContext() const override;
	[[nodiscard]] QSGRenderContext* createRenderContext(QSGContext* sg) const override;

protected:
	bool eventFilter(QObject* watched, QEvent* event) override;

private:
	class RenderThread;

	struct WindowData {
		QSGRenderContext* rc = nullptr;
		bool updatePending : 1 = false;
		bool swapchainOutOfDate : 1 = false;
		bool signaledInitialized : 1 = false;
		bool filterInstalled : 1 = false;
		bool preparedForRhi : 1 = false;
		bool exposed : 1 = false;
		bool swapchainJustBecameRenderable : 1 = false;
	};

	struct FrameRequest {
		QQuickWindow* window = nullptr;
		QSGRenderContext* rc = nullptr;
		QOffscreenSurface* offscreen = nullptr;
		QSize initialPixelSize;
		QString title;
		int totalWindows = 0;
		bool wantsPreMulAlpha = false;
		bool needsPresent = false;
		bool waitForPresent = false;
		bool swapchainOutOfDate = false;
		bool swapchainJustBecameRenderable = false;
		bool signaledInitialized = false;
		bool forceSwRast = false;
	};

	struct FrameSyncResult {
		bool done = false;
		bool rhiFailed = false;
		bool rhiDeviceLost = false;
		bool swRastFallback = false;
		bool signaledInitialized = false;
		bool swapchainOutOfDate = false;
		bool swapchainJustBecameRenderable = false;
		bool requeueUpdate = false;
		QImage grabImage;
	};

	struct TeardownWindowEntry {
		QQuickWindow* window = nullptr;
		QSGRenderContext* rc = nullptr;
		bool signaledInitialized = false;
	};

	bool prepareWindowOnGuiThread(QQuickWindow* window, WindowData* data);
	void disconnectSharedRcSignals(QQuickWindow* window = nullptr);
	static void teardownActiveOnExit();
	void registerExitTeardownRoutine();
	void renderWindow(QQuickWindow* window, bool inExpose = false);
	void releaseSwapchain(QQuickWindow* window);
	void handleDeviceLoss();
	void scheduleUpdateForVisibleWindows();
	void teardownGraphics(bool deleteRenderContexts = false);

	// Render-thread (or GUI-thread in singleThread mode) operations.
	qsizetype updateWindowAnimationCount(
	    QQuickWindow* window,
	    QUnifiedTimer*& unifiedTimer,
	    qsizetype countBefore
	);
	bool ensureRhiOnRenderThread(const FrameRequest& req, FrameSyncResult& res);
	bool ensureSwapchainOnRenderThread(const FrameRequest& req, FrameSyncResult& res);
	void releaseSwapchainOnRenderThread(QQuickWindow* window);
	void renderFrameOnRenderThread(
	    const FrameRequest& req,
	    FrameSyncResult& res,
	    bool* guiReleased = nullptr
	);
	void grabFrameOnRenderThread(const FrameRequest& req, FrameSyncResult& res);
	void releaseResourcesOnRenderThread(QQuickWindow* window, bool releaseContextCaches);
	void cleanupWindowOnRenderThread(
	    QQuickWindow* window,
	    QSGRenderContext* rc,
	    bool signaledInitialized,
	    bool hasHandle,
	    bool& deleteRcOnGui
	);
	void teardownGraphicsOnRenderThread(
	    const QList<TeardownWindowEntry>& windows,
	    const QList<QSGRenderContext*>& pendingRcs,
	    bool deleteRenderContexts
	);
	void runJobOnRenderThread(QRunnable* job);

	// GUI-thread owned state.
	std::unordered_map<QQuickWindow*, std::unique_ptr<WindowData>> m_windows;
	QSGContext* m_sg = nullptr;
	mutable QSet<QSGRenderContext*> m_pendingRenderContexts;
	QOffscreenSurface* m_sharedOffscreen = nullptr;
	bool m_attemptedOffscreenCreate = false;
	bool m_shareRenderContext = true;
	bool m_singleThread = false;
	bool m_rhiDeviceLost = false;
	bool m_rhiDoomed = false;
	bool m_sharedRcInitialized = false;
	bool m_inPolish = false;
	bool m_swRastFallbackDueToSwapchainFailure = false;
	bool m_exitTeardownRegisteredAfterInit = false;

	// Render-thread owned state (accessed only on m_renderThread when !m_singleThread).
	QRhi* m_sharedRhi = nullptr;
	bool m_ownSharedRhi = true;
	int m_sharedSampleCount = 1;
	QQuickGraphicsConfiguration m_sharedGraphicsConfig;
	mutable QSGRenderContext* m_sharedRc = nullptr;
	std::unordered_map<QQuickWindow*, qsizetype> m_animatingWindowCounts;

	RenderThread* m_renderThread = nullptr;
};

void maybeInstallSharedRenderLoop();
void scheduleMemoryTrim(QQmlEngine* engine, int delayMs = 2500);

} // namespace qs::core
