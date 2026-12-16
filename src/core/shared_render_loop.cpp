#include "shared_render_loop.hpp"
#include <algorithm>
#include <deque>
#include <functional>

#include <QtCore/private/qabstractanimation_p.h>
#include <QtCore/qabstractanimation.h>
#include <QtCore/qcoreapplication.h>
#include <QtCore/qloggingcategory.h>
#include <QtCore/qmutex.h>
#include <QtCore/qpointer.h>
#include <QtCore/qrunnable.h>
#include <QtCore/qtenvironmentvariables.h>
#include <QtCore/qthread.h>
#include <QtCore/qtimer.h>
#include <QtCore/qwaitcondition.h>
#include <QtGui/qevent.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qoffscreensurface.h>
#include <QtGui/qpixmapcache.h>
#include <QtGui/qsurfaceformat.h>
#include <QtQml/qqmlengine.h>
#include <QtQuick/private/qquickanimatorcontroller_p.h>
#include <QtQuick/private/qquickdeliveryagent_p_p.h>
#include <QtQuick/private/qquickpixmap_p.h>
#include <QtQuick/private/qquickwindow_p.h>
#include <QtQuick/private/qsgcontext_p.h>
#include <QtQuick/private/qsgdefaultrendercontext_p.h>
#include <QtQuick/private/qsgrenderer_p.h>
#include <QtQuick/private/qsgrhisupport_p.h>
#include <QtQuick/qquickitem.h>
#include <QtQuick/qquickwindow.h>
#include <dlfcn.h>
#include <rhi/qrhi.h>

#include "generation.hpp"

namespace qs::core {

namespace {
QPointer<SharedRhiRenderLoop> g_activeSharedRenderLoop; // NOLINT
} // namespace

void SharedRhiRenderLoop::teardownActiveOnExit() {
	if (g_activeSharedRenderLoop) {
		g_activeSharedRenderLoop->teardownGraphics(false);
	}
}

class SharedRhiRenderLoop::RenderThread final: public QThread {
public:
	struct Command {
		enum class Type {
			RenderFrame,
			GrabFrame,
			ReleaseSwapchain,
			ReleaseResources,
			CleanupWindow,
			TeardownGraphics,
			PostJob,
		};

		Type type = Type::PostJob;
		FrameRequest frameReq;
		FrameSyncResult* syncResult = nullptr;
		QQuickWindow* window = nullptr;
		QSGRenderContext* rc = nullptr;
		bool flag1 = false;
		bool flag2 = false;
		bool* outFlag = nullptr;
		QList<TeardownWindowEntry> teardownWindows;
		QList<QSGRenderContext*> pendingRcs;
		QRunnable* job = nullptr;
		bool* doneFlag = nullptr;
	};

	explicit RenderThread(SharedRhiRenderLoop* loop): m_loop(loop) {
		this->setObjectName(QStringLiteral("SharedRhiRenderThread"));
	}

	void enqueueAsync(Command cmd) {
		QMutexLocker lock(&this->m_mutex);
		if (this->m_stop) {
			if (cmd.job && cmd.job->autoDelete()) delete cmd.job;
			return;
		}
		this->m_queue.push_back(std::move(cmd));
		this->m_workerCv.wakeOne();
	}

	void enqueueAndWait(Command cmd, bool& doneFlag) {
		QMutexLocker lock(&this->m_mutex);
		if (this->m_stop) {
			doneFlag = true;
			return;
		}
		cmd.doneFlag = &doneFlag;
		this->m_queue.push_back(std::move(cmd));
		this->m_workerCv.wakeOne();
		while (!doneFlag) {
			this->m_guiCv.wait(&this->m_mutex);
		}
	}

	void enqueueFrameAndWaitForSync(Command cmd, FrameSyncResult& res) {
		QMutexLocker lock(&this->m_mutex);
		if (this->m_stop) {
			res.done = true;
			return;
		}
		cmd.syncResult = &res;
		this->m_queue.push_back(std::move(cmd));
		this->m_workerCv.wakeOne();
		while (!res.done) {
			this->m_guiCv.wait(&this->m_mutex);
		}
	}

	void signalSyncDone(FrameSyncResult& res) {
		QMutexLocker lock(&this->m_mutex);
		res.done = true;
		this->m_guiCv.wakeOne();
	}

	[[nodiscard]] QAnimationDriver* animatorDriver() const { return this->m_animatorDriver; }

	void stop() {
		{
			QMutexLocker lock(&this->m_mutex);
			this->m_stop = true;
			this->m_workerCv.wakeOne();
		}
		this->wait();
	}

protected:
	void run() override {
		// Install a wall-clock QAnimationDriver so render-thread QQuickAnimator jobs
		// advance in monotonic time regardless of how many windows share this thread.
		QAnimationDriver animatorDriver;
		animatorDriver.install();
		this->m_animatorDriver = &animatorDriver;

		for (;;) {
			Command cmd;
			{
				QMutexLocker lock(&this->m_mutex);
				while (this->m_queue.empty() && !this->m_stop) {
					this->m_workerCv.wait(&this->m_mutex);
				}
				if (this->m_queue.empty() && this->m_stop) break;
				cmd = std::move(this->m_queue.front());
				this->m_queue.pop_front();
			}

			switch (cmd.type) {
			case Command::Type::RenderFrame: {
				bool guiReleased = false;
				this->m_loop->renderFrameOnRenderThread(cmd.frameReq, *cmd.syncResult, &guiReleased);
				if (!guiReleased) {
					this->signalSyncDone(*cmd.syncResult);
				}
				break;
			}
			case Command::Type::GrabFrame: {
				this->m_loop->grabFrameOnRenderThread(cmd.frameReq, *cmd.syncResult);
				this->signalSyncDone(*cmd.syncResult);
				break;
			}
			case Command::Type::ReleaseSwapchain: {
				this->m_loop->releaseSwapchainOnRenderThread(cmd.window);
				break;
			}
			case Command::Type::ReleaseResources: {
				this->m_loop->releaseResourcesOnRenderThread(cmd.window, cmd.flag1);
				break;
			}
			case Command::Type::CleanupWindow: {
				bool deleteRcOnGui = false;
				this->m_loop
				    ->cleanupWindowOnRenderThread(cmd.window, cmd.rc, cmd.flag1, cmd.flag2, deleteRcOnGui);
				if (cmd.outFlag) *cmd.outFlag = deleteRcOnGui;
				break;
			}
			case Command::Type::TeardownGraphics: {
				this->m_loop
				    ->teardownGraphicsOnRenderThread(cmd.teardownWindows, cmd.pendingRcs, cmd.flag1);
				break;
			}
			case Command::Type::PostJob: {
				this->m_loop->runJobOnRenderThread(cmd.job);
				break;
			}
			}

			if (cmd.doneFlag) {
				QMutexLocker lock(&this->m_mutex);
				*cmd.doneFlag = true;
				this->m_guiCv.wakeOne();
			}
		}

		QCoreApplication::sendPostedEvents();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		this->m_animatorDriver = nullptr;
		animatorDriver.uninstall();
	}

private:
	SharedRhiRenderLoop* m_loop = nullptr;
	QAnimationDriver* m_animatorDriver = nullptr;
	QMutex m_mutex;
	QWaitCondition m_workerCv;
	QWaitCondition m_guiCv;
	std::deque<Command> m_queue;
	bool m_stop = false;
};

SharedRhiRenderLoop::SharedRhiRenderLoop(bool shareRenderContext, bool singleThread)
    : m_sg(QSGContext::createDefaultContext())
    , m_shareRenderContext(shareRenderContext)
    , m_singleThread(singleThread) {
	g_activeSharedRenderLoop = this;
	if (!this->m_singleThread) {
		this->m_renderThread = new RenderThread(this);
		this->m_renderThread->start();
	}
	qInfo().nospace()
	    << "SharedRhiRenderLoop active (shared QRhi + "
	    << (shareRenderContext ? "shared QSGRenderContext" : "per-window QSGRenderContext") << ", "
	    << (singleThread ? "single-threaded GUI mode" : "1 dedicated shared render thread") << ")";
}

SharedRhiRenderLoop::~SharedRhiRenderLoop() {
	if (g_activeSharedRenderLoop == this) {
		g_activeSharedRenderLoop = nullptr;
	}
	this->teardownGraphics(true);

	if (this->m_renderThread) {
		this->m_renderThread->stop();
		delete this->m_renderThread;
		this->m_renderThread = nullptr;
	}

	if (this->m_sharedRc) {
		delete this->m_sharedRc;
		this->m_sharedRc = nullptr;
	}
	qDeleteAll(this->m_pendingRenderContexts);
	this->m_pendingRenderContexts.clear();
	delete this->m_sg;
	this->m_sg = nullptr;
}

void SharedRhiRenderLoop::disconnectSharedRcSignals(QQuickWindow* window) {
	if (!this->m_shareRenderContext || !this->m_sharedRc) return;

	auto disconnectOne = [this](QQuickWindow* qw) {
		QObject::disconnect(
		    this->m_sharedRc,
		    &QSGRenderContext::initialized,
		    qw,
		    &QQuickWindow::sceneGraphInitialized
		);
		QObject::disconnect(
		    this->m_sharedRc,
		    &QSGRenderContext::invalidated,
		    qw,
		    &QQuickWindow::sceneGraphInvalidated
		);
	};

	if (window) {
		disconnectOne(window);
		return;
	}

	// Disconnect automatic DirectConnections from m_sharedRc so init/invalidation
	// never broadcasts premature or duplicate signals to other windows.
	for (QWindow* w: QGuiApplication::allWindows()) {
		if (auto* qw = qobject_cast<QQuickWindow*>(w)) {
			if (QQuickWindowPrivate::get(qw)->context == this->m_sharedRc) {
				disconnectOne(qw);
			}
		}
	}
}

void SharedRhiRenderLoop::registerExitTeardownRoutine() {
	if (this->m_exitTeardownRegisteredAfterInit) return;
	this->m_exitTeardownRegisteredAfterInit = true;
	// Register AFTER QSGRhiSupport::prepareWindowForRhi / createRhi so Qt's LIFO
	// post-routine execution tears down m_sharedRhi (VkDevice / EGLContext) BEFORE
	// Qt destroys its shared QVulkanInstance / QPlatformIntegration.
	qAddPostRoutine(&SharedRhiRenderLoop::teardownActiveOnExit);
}

bool SharedRhiRenderLoop::prepareWindowOnGuiThread(QQuickWindow* window, WindowData* data) {
	if (this->m_rhiDoomed) return false;

	QSGRhiSupport* rhiSupport = QSGRhiSupport::instance();
	auto* cd = QQuickWindowPrivate::get(window);

	if (!data->preparedForRhi) {
		rhiSupport->prepareWindowForRhi(window);
		data->preparedForRhi = true;
	}

	if (!this->m_attemptedOffscreenCreate) {
		this->m_sharedOffscreen = rhiSupport->maybeCreateOffscreenSurface(window);
		this->m_attemptedOffscreenCreate = true;
	}

	if (!data->filterInstalled) {
		window->installEventFilter(this);
		data->filterInstalled = true;
	}

	if (!data->rc) {
		QSGRenderContext* rc = cd->context;
		this->m_pendingRenderContexts.remove(rc);
		if (rc && this->m_renderThread && rc->thread() != this->m_renderThread) {
			rc->moveToThread(this->m_renderThread);
		}
		data->rc = rc;
	}

	if (this->m_shareRenderContext && this->m_sharedRc) {
		if (!this->m_sharedRcInitialized) {
			this->disconnectSharedRcSignals(nullptr);
		} else if (!data->signaledInitialized) {
			this->disconnectSharedRcSignals(window);
		}
	}

	return true;
}

void SharedRhiRenderLoop::show(QQuickWindow* window) {
	auto it = this->m_windows.find(window);
	if (it == this->m_windows.end()) {
		it = this->m_windows.emplace(window, std::make_unique<WindowData>()).first;
	}
	WindowData* data = it->second.get();

	if (this->m_shareRenderContext && this->m_sharedRc) {
		this->disconnectSharedRcSignals(window);
	}

	if (!data->preparedForRhi) {
		QSGRhiSupport::instance()->prepareWindowForRhi(window);
		data->preparedForRhi = true;
	}

	if (!data->filterInstalled) {
		window->installEventFilter(this);
		data->filterInstalled = true;
	}

	if (!data->rc) {
		auto* cd = QQuickWindowPrivate::get(window);
		if (cd->context) {
			this->m_pendingRenderContexts.remove(cd->context);
			if (this->m_renderThread && cd->context->thread() != this->m_renderThread) {
				cd->context->moveToThread(this->m_renderThread);
			}
			data->rc = cd->context;
		}
	}

	this->maybeUpdate(window);
}

void SharedRhiRenderLoop::hide(QQuickWindow* window) {
	auto* cd = QQuickWindowPrivate::get(window);
	cd->fireAboutToStop();
	auto it = this->m_windows.find(window);
	if (it != this->m_windows.end()) {
		it->second->updatePending = false;
		if (!window->isVisible()) {
			it->second->exposed = false;
			it->second->swapchainOutOfDate = false;
			it->second->swapchainJustBecameRenderable = false;
		}
	}
	if (!window->isVisible()) {
		// Release cached renderer resources and the window's swapchain synchronously
		// on the render thread BEFORE the QPA hides/unmaps the native surface.
		// This frees swapchain VRAM while hidden, drains any in-flight frame so no
		// late buffer can be attached to an unconfigured Wayland surface on re-show,
		// and keeps QSGRenderContext/scene graph nodes warm for instant window reuse.
		this->releaseResources(window);
		this->releaseSwapchain(window);
	}
	if (auto* gen = EngineGeneration::currentGeneration(); gen && gen->engine) {
		scheduleMemoryTrim(gen->engine, 20000);
	}
}

void SharedRhiRenderLoop::releaseSwapchainOnRenderThread(QQuickWindow* window) {
	auto* wd = QQuickWindowPrivate::get(window);
	if (!wd->rpDescForSwapchain && !wd->swapchain && !wd->depthStencilForSwapchain
	    && !wd->hasActiveSwapchain && !wd->hasRenderableSwapchain
	    && !wd->swapchainJustBecameRenderable)
	{
		return;
	}
	if (this->m_sharedRhi) {
		this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
	}
	delete wd->rpDescForSwapchain;
	wd->rpDescForSwapchain = nullptr;
	delete wd->swapchain;
	wd->swapchain = nullptr;
	delete wd->depthStencilForSwapchain;
	wd->depthStencilForSwapchain = nullptr;
	wd->hasActiveSwapchain = wd->hasRenderableSwapchain = wd->swapchainJustBecameRenderable = false;
}

void SharedRhiRenderLoop::releaseSwapchain(QQuickWindow* window) {
	if (this->m_renderThread) {
		RenderThread::Command cmd;
		cmd.type = RenderThread::Command::Type::ReleaseSwapchain;
		cmd.window = window;
		bool done = false;
		this->m_renderThread->enqueueAndWait(std::move(cmd), done);
	} else {
		this->releaseSwapchainOnRenderThread(window);
	}
}

void SharedRhiRenderLoop::cleanupWindowOnRenderThread(
    QQuickWindow* window,
    QSGRenderContext* rc,
    bool signaledInitialized,
    bool hasHandle,
    bool& deleteRcOnGui
) {
	auto* d = QQuickWindowPrivate::get(window);

	if (this->m_sharedRhi) {
		this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
	}

	if (d->swapchain) {
		if (!hasHandle) {
			qWarning(
			    "SharedRhiRenderLoop cleanup with QQuickWindow %p swapchain %p still alive without "
			    "native handle; releasing",
			    static_cast<void*>(window),
			    static_cast<void*>(d->swapchain)
			);
		}
		this->releaseSwapchainOnRenderThread(window);
	}

	// Re-bind the shared native GL context onto m_sharedOffscreen because destroying
	// a window's swapchain/EGLSurface can leave QOpenGLContext::currentContext() null
	// while cleanupNodesOnShutdown() destroys GL/DMA-BUF textures (e.g. ScreencopyView).
	if (this->m_sharedRhi) {
		this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
	}

	if (this->m_shareRenderContext && rc == this->m_sharedRc && this->m_sharedRc) {
		if (signaledInitialized) {
			emit window->sceneGraphInvalidated();
		}
		d->cleanupNodesOnShutdown();
		d->context = nullptr;
	} else {
		d->cleanupNodesOnShutdown();
		if (rc) {
			rc->invalidate();
			if (rc->thread() == QThread::currentThread()) {
				delete rc;
			} else {
				deleteRcOnGui = true;
			}
			d->context = nullptr;
		}
	}

	this->m_animatingWindowCounts.erase(window);
	d->rhi = nullptr;
	if (this->m_renderThread) {
		QCoreApplication::sendPostedEvents();
		if (auto* driver = this->m_renderThread->animatorDriver(); !driver || !driver->isRunning()) {
			this->m_animatingWindowCounts.clear();
		}
	}
	QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

void SharedRhiRenderLoop::windowDestroyed(QQuickWindow* window) {
	this->hide(window);

	std::unique_ptr<WindowData> data;
	if (auto it = this->m_windows.find(window); it != this->m_windows.end()) {
		data = std::move(it->second);
		this->m_windows.erase(it);
	}
	if (data && data->filterInstalled) {
		window->removeEventFilter(this);
	}

	auto* d = QQuickWindowPrivate::get(window);
	QSGRenderContext* rc = (data && data->rc) ? data->rc : d->context;
	const bool signaledInitialized = data ? data->signaledInitialized : false;
	const bool hasHandle = window->handle() != nullptr;

	if (rc && !this->m_shareRenderContext) {
		this->m_pendingRenderContexts.remove(rc);
	}

	if (this->m_shareRenderContext && this->m_sharedRc) {
		QObject::disconnect(this->m_sharedRc, nullptr, window, nullptr);
	}

	bool deleteRcOnGui = false;
	if (this->m_renderThread) {
		RenderThread::Command cmd;
		cmd.type = RenderThread::Command::Type::CleanupWindow;
		cmd.window = window;
		cmd.rc = rc;
		cmd.flag1 = signaledInitialized;
		cmd.flag2 = hasHandle;
		cmd.outFlag = &deleteRcOnGui;
		bool done = false;
		this->m_renderThread->enqueueAndWait(std::move(cmd), done);
	} else {
		this->cleanupWindowOnRenderThread(window, rc, signaledInitialized, hasHandle, deleteRcOnGui);
	}

	if (deleteRcOnGui && rc) {
		delete rc;
	}

	d->animationController.reset();

	if (auto* gen = EngineGeneration::currentGeneration(); gen && gen->engine) {
		scheduleMemoryTrim(gen->engine, 2500);
	}
}

void SharedRhiRenderLoop::teardownGraphicsOnRenderThread(
    const QList<TeardownWindowEntry>& windows,
    const QList<QSGRenderContext*>& pendingRcs,
    bool deleteRenderContexts
) {
	if (this->m_sharedRhi) {
		this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
	}

	for (const auto& entry: windows) {
		QQuickWindow* win = entry.window;
		auto* wd = QQuickWindowPrivate::get(win);
		if (this->m_sharedRhi) {
			this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
		}
		if (this->m_shareRenderContext && entry.signaledInitialized) {
			emit win->sceneGraphInvalidated();
		}
		wd->cleanupNodesOnShutdown();
		if (!this->m_shareRenderContext && entry.rc) {
			entry.rc->invalidate();
		}
		this->releaseSwapchainOnRenderThread(win);
		wd->rhi = nullptr;
	}

	this->m_animatingWindowCounts.clear();
	if (this->m_renderThread) {
		QCoreApplication::sendPostedEvents();
	}

	if (this->m_sharedRhi) {
		this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
	}

	if (this->m_shareRenderContext && this->m_sharedRc) {
		this->m_sharedRc->invalidate();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		if (deleteRenderContexts && this->m_sharedRc->thread() == QThread::currentThread()) {
			delete this->m_sharedRc;
			this->m_sharedRc = nullptr;
		}
	}

	if (deleteRenderContexts) {
		for (QSGRenderContext* rc: pendingRcs) {
			if (rc && rc->thread() == QThread::currentThread()) {
				rc->invalidate();
				delete rc;
			}
		}
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
	}

	if (this->m_sharedRhi) {
		if (this->m_ownSharedRhi) {
			QSGRhiSupport::instance()->destroyRhi(this->m_sharedRhi, this->m_sharedGraphicsConfig);
		}
		this->m_sharedRhi = nullptr;
	}
	this->m_sharedGraphicsConfig = {};
}

void SharedRhiRenderLoop::teardownGraphics(bool deleteRenderContexts) {
	if (this->m_shareRenderContext && this->m_sharedRc) {
		this->disconnectSharedRcSignals(nullptr);
	}

	QList<TeardownWindowEntry> windowList;
	windowList.reserve(static_cast<qsizetype>(this->m_windows.size()));
	for (auto& [win, data]: this->m_windows) {
		windowList.append({win, data->rc, data->signaledInitialized});
	}

	QList<QSGRenderContext*> pendingRcs;
	if (deleteRenderContexts) {
		for (QSGRenderContext* rc: std::as_const(this->m_pendingRenderContexts)) {
			if (!this->m_renderThread || (rc && rc->thread() == this->m_renderThread)) {
				pendingRcs.append(rc);
			}
		}
		for (QSGRenderContext* rc: pendingRcs) {
			this->m_pendingRenderContexts.remove(rc);
		}
	}

	if (this->m_renderThread) {
		RenderThread::Command cmd;
		cmd.type = RenderThread::Command::Type::TeardownGraphics;
		cmd.teardownWindows = std::move(windowList);
		cmd.pendingRcs = std::move(pendingRcs);
		cmd.flag1 = deleteRenderContexts;
		bool done = false;
		this->m_renderThread->enqueueAndWait(std::move(cmd), done);
	} else {
		this->teardownGraphicsOnRenderThread(windowList, pendingRcs, deleteRenderContexts);
	}

	for (auto& [win, data]: this->m_windows) {
		Q_UNUSED(win);
		data->signaledInitialized = false;
		data->swapchainOutOfDate = false;
		data->swapchainJustBecameRenderable = false;
	}

	this->m_sharedRcInitialized = false;

	// QOffscreenSurface must be destroyed on the GUI thread after m_sharedRhi is torn down.
	delete this->m_sharedOffscreen;
	this->m_sharedOffscreen = nullptr;
	this->m_attemptedOffscreenCreate = false;
}

void SharedRhiRenderLoop::scheduleUpdateForVisibleWindows() {
	QMetaObject::invokeMethod(
	    this,
	    [this]() {
		    if (this->m_rhiDoomed) return;
		    QList<QPointer<QQuickWindow>> visibleWindows;
		    visibleWindows.reserve(static_cast<qsizetype>(this->m_windows.size()));
		    for (const auto& [win, data]: this->m_windows) {
			    Q_UNUSED(data);
			    if (win && win->isVisible()) {
				    visibleWindows.append(win);
			    }
		    }
		    for (const QPointer<QQuickWindow>& win: visibleWindows) {
			    if (win && win->isVisible()) {
				    this->maybeUpdate(win.data());
			    }
		    }
	    },
	    Qt::QueuedConnection
	);
}

void SharedRhiRenderLoop::handleDeviceLoss() {
	qWarning("SharedRhiRenderLoop: graphics device lost, tearing down shared RHI");
	this->m_rhiDeviceLost = true;
	this->teardownGraphics(false);
	this->scheduleUpdateForVisibleWindows();
}

bool SharedRhiRenderLoop::eventFilter(QObject* watched, QEvent* event) {
	if (event->type() == QEvent::PlatformSurface) {
		if (static_cast<QPlatformSurfaceEvent*>(event)->surfaceEventType()
		    == QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed)
		{
			if (auto* w = qobject_cast<QQuickWindow*>(watched)) {
				if (auto it = this->m_windows.find(w); it != this->m_windows.end()) {
					it->second->exposed = false;
					it->second->swapchainOutOfDate = false;
					it->second->swapchainJustBecameRenderable = false;
				}
				this->releaseSwapchain(w);
			}
		}
	}
	return QObject::eventFilter(watched, event);
}

bool SharedRhiRenderLoop::ensureRhiOnRenderThread(const FrameRequest& req, FrameSyncResult& res) {
	QQuickWindow* window = req.window;
	auto* cd = QQuickWindowPrivate::get(window);
	QSGRhiSupport* rhiSupport = QSGRhiSupport::instance();

	res.signaledInitialized = req.signaledInitialized;

	if (!this->m_sharedRhi) {
		QSGRhiSupport::RhiCreateResult rhiResult =
		    rhiSupport->createRhi(window, req.offscreen, req.forceSwRast);
		this->m_sharedRhi = rhiResult.rhi;
		this->m_ownSharedRhi = rhiResult.own;

		if (!this->m_sharedRhi) {
			res.rhiFailed = true;
			return false;
		}

		this->m_sharedGraphicsConfig = window->graphicsConfiguration();
		this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
		this->m_sharedSampleCount =
		    rhiSupport->chooseSampleCountForWindowWithRhi(window, this->m_sharedRhi);
	}

	this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
	cd->rhi = this->m_sharedRhi;

	if (req.rc) {
		if (!req.rc->isValid()) {
			QSGDefaultRenderContext::InitParams rcParams;
			rcParams.rhi = this->m_sharedRhi;
			rcParams.sampleCount = this->m_sharedSampleCount;
			rcParams.initialSurfacePixelSize = req.initialPixelSize;
			rcParams.maybeSurface = window;
			req.rc->initialize(&rcParams);
			if (this->m_shareRenderContext) {
				// We disconnected m_sharedRc::initialized from QQuickWindow::sceneGraphInitialized
				// on the GUI thread, so emit explicitly once for this window.
				if (!res.signaledInitialized) {
					res.signaledInitialized = true;
					emit window->sceneGraphInitialized();
				}
			} else {
				// Per-window rc->initialize() already emitted sceneGraphInitialized() via Qt's connection.
				res.signaledInitialized = true;
			}
		} else if (!res.signaledInitialized) {
			res.signaledInitialized = true;
			emit window->sceneGraphInitialized();
		}
	}

	// In single-thread mode, sceneGraphInitialized() ran synchronously on the GUI thread
	// and may have destroyed/removed the window.
	if (this->m_singleThread && this->m_windows.find(window) == this->m_windows.end()) return false;

	if (!cd->swapchain) {
		QRhiSwapChain::Flags flags = QRhiSwapChain::UsedAsTransferSource;
		if (req.wantsPreMulAlpha) flags |= QRhiSwapChain::SurfaceHasPreMulAlpha;

		// Never block the shared loop inside eglSwapBuffers; Wayland frame
		// callbacks via window->requestUpdate() pace each output natively.
		flags |= QRhiSwapChain::NoVSync;

		cd->swapchain = this->m_sharedRhi->newSwapChain();
		static const bool depthBufferEnabled = qEnvironmentVariableIsEmpty("QSG_NO_DEPTH_BUFFER");
		if (depthBufferEnabled) {
			cd->depthStencilForSwapchain = this->m_sharedRhi->newRenderBuffer(
			    QRhiRenderBuffer::DepthStencil,
			    QSize(),
			    this->m_sharedSampleCount,
			    QRhiRenderBuffer::UsedWithSwapChainOnly
			);
			cd->swapchain->setDepthStencil(cd->depthStencilForSwapchain);
		}
		cd->swapchain->setWindow(window);
		rhiSupport->applySwapChainFormat(cd->swapchain, window);
		cd->swapchain->setSampleCount(this->m_sharedSampleCount);
		cd->swapchain->setFlags(flags);
		cd->rpDescForSwapchain = cd->swapchain->newCompatibleRenderPassDescriptor();
		cd->swapchain->setRenderPassDescriptor(cd->rpDescForSwapchain);
	}

	return true;
}

bool SharedRhiRenderLoop::ensureSwapchainOnRenderThread(
    const FrameRequest& req,
    FrameSyncResult& res
) {
	QQuickWindow* window = req.window;
	auto* cd = QQuickWindowPrivate::get(window);

	if (!cd->swapchain) return false;

	const QSize effectiveOutputSize = cd->swapchain->surfacePixelSize();
	if (effectiveOutputSize.isEmpty()) {
		cd->hasRenderableSwapchain = false;
		return false;
	}

	QSGRhiSupport* rhiSupport = QSGRhiSupport::instance();
	const QSize previousOutputSize = cd->swapchain->currentPixelSize();
	if (!cd->hasActiveSwapchain || previousOutputSize != effectiveOutputSize
	    || req.swapchainJustBecameRenderable || cd->swapchainJustBecameRenderable
	    || req.swapchainOutOfDate)
	{
		cd->hasActiveSwapchain = cd->swapchain->createOrResize();
		if (!cd->hasActiveSwapchain) {
			cd->hasRenderableSwapchain = false;
			if (this->m_sharedRhi->isDeviceLost()) {
				res.rhiDeviceLost = true;
				return false;
			}
			if (previousOutputSize.isEmpty() && !req.forceSwRast
			    && rhiSupport->attemptReinitWithSwRastUponFail())
			{
				res.swRastFallback = true;
				return false;
			}
			qWarning(
			    "SharedRhiRenderLoop: failed to build or resize swapchain for %p",
			    static_cast<void*>(window)
			);
			return false;
		}
		cd->swapchainJustBecameRenderable = false;
		res.swapchainJustBecameRenderable = false;
		res.swapchainOutOfDate = false;
		cd->hasRenderableSwapchain = true;
		if (qEnvironmentVariableIntValue("QS_MEM_STATS") == 1) {
			qInfo().nospace() << "[shared-rhi] swapchain ready win=" << static_cast<void*>(window)
			                  << " title=\"" << req.title << "\" size=" << effectiveOutputSize.width()
			                  << "x" << effectiveOutputSize.height()
			                  << " totalWindows=" << req.totalWindows;
		}
	}

	return true;
}

qsizetype SharedRhiRenderLoop::updateWindowAnimationCount(
    QQuickWindow* window,
    QUnifiedTimer*& unifiedTimer,
    qsizetype countBefore
) {
	// Flush queued startTimers()/stopTimer() events triggered during syncSceneGraph().
	QCoreApplication::sendPostedEvents();
	if (!unifiedTimer) unifiedTimer = QUnifiedTimer::instance(false);
	const qsizetype countAfter = unifiedTimer ? unifiedTimer->runningAnimationCount() : 0;
	const qsizetype delta = countAfter - countBefore;
	if (delta > 0) {
		this->m_animatingWindowCounts[window] += delta;
	} else if (delta < 0) {
		if (auto it = this->m_animatingWindowCounts.find(window);
		    it != this->m_animatingWindowCounts.end())
		{
			it->second += delta;
			if (it->second <= 0) {
				this->m_animatingWindowCounts.erase(it);
			}
		}
	}
	return delta;
}

void SharedRhiRenderLoop::renderFrameOnRenderThread(
    const FrameRequest& req,
    FrameSyncResult& res,
    bool* guiReleased
) {
	QQuickWindow* window = req.window;
	auto* cd = QQuickWindowPrivate::get(window);

	res.swapchainOutOfDate = req.swapchainOutOfDate;
	res.swapchainJustBecameRenderable = req.swapchainJustBecameRenderable;

	if (!this->ensureRhiOnRenderThread(req, res)) return;
	if (!this->ensureSwapchainOnRenderThread(req, res)) return;

	emit window->beforeFrameBegin();
	if (this->m_singleThread && this->m_windows.find(window) == this->m_windows.end()) return;

	QRhi::FrameOpResult frameResult = this->m_sharedRhi->beginFrame(cd->swapchain);
	if (frameResult != QRhi::FrameOpSuccess) {
		if (frameResult == QRhi::FrameOpDeviceLost) res.rhiDeviceLost = true;
		else if (frameResult == QRhi::FrameOpError) {
			qWarning("SharedRhiRenderLoop: failed to begin frame");
		}
		emit window->afterFrameEnd();
		if (frameResult == QRhi::FrameOpSwapChainOutOfDate) {
			res.swapchainOutOfDate = true;
			res.requeueUpdate = true;
		}
		return;
	}

	this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
	QUnifiedTimer* unifiedTimer = this->m_renderThread ? QUnifiedTimer::instance(false) : nullptr;
	const qsizetype animCountBeforeSync = unifiedTimer ? unifiedTimer->runningAnimationCount() : 0;

	bool sceneChangedDuringSync = false;
	QMetaObject::Connection sceneChangedConn;
	if (this->m_renderThread && cd->renderer) {
		cd->renderer->clearChangedFlag();
		sceneChangedConn = QObject::connect(
		    cd->renderer,
		    &QSGAbstractRenderer::sceneGraphChanged,
		    [&sceneChangedDuringSync]() { sceneChangedDuringSync = true; }
		);
	}

	cd->syncSceneGraph();
	if (sceneChangedConn) QObject::disconnect(sceneChangedConn);
	if (req.rc) req.rc->endSync();

	if (this->m_renderThread) {
		const qsizetype delta =
		    this->updateWindowAnimationCount(window, unifiedTimer, animCountBeforeSync);

		if (auto* driver = this->m_renderThread->animatorDriver()) {
			if (driver->isRunning()) {
				if (cd->animationController) cd->animationController->lock();
				driver->advance();
				if (cd->animationController) cd->animationController->unlock();
				// Flush stopTimer() if the last finite animator finished during advance().
				QCoreApplication::sendPostedEvents();
			}

			if (!driver->isRunning()) {
				this->m_animatingWindowCounts.clear();
			} else if (this->m_animatingWindowCounts.contains(window)) {
				const qsizetype animCountAfterAdvance =
				    unifiedTimer ? unifiedTimer->runningAnimationCount() : 0;
				qsizetype totalTracked = 0;
				for (const auto& [w, cnt]: this->m_animatingWindowCounts) {
					totalTracked += cnt;
				}
				if (delta <= 0 && totalTracked > animCountAfterAdvance && !sceneChangedDuringSync) {
					this->m_animatingWindowCounts.erase(window);
				} else {
					res.requeueUpdate = true;
				}
			}
		}
	}

	// Sync is complete: for normal update frames, wake the GUI thread now so it
	// can run in parallel with GPU rendering and swapchain presentation.
	// For expose frames (waitForPresent == true), match QSGThreadedRenderLoop's
	// inExpose barrier so Wayland QPA sees the initial EGL/Vulkan buffer committed
	// before exposureChanged() returns (preventing wl_shm fallback commits from
	// colliding with wp_linux_drm_syncobj_surface_v1).
	if (guiReleased && this->m_renderThread && !req.waitForPresent) {
		*guiReleased = true;
		this->m_renderThread->signalSyncDone(res);
	}

	cd->renderSceneGraph();

	QRhi::EndFrameFlags flags;
	if (!req.needsPresent) flags |= QRhi::SkipPresent;
	QRhi::FrameOpResult endResult = this->m_sharedRhi->endFrame(cd->swapchain, flags);
	if (endResult != QRhi::FrameOpSuccess) {
		if (endResult == QRhi::FrameOpDeviceLost) {
			if (guiReleased && *guiReleased) {
				QMetaObject::invokeMethod(
				    this,
				    &SharedRhiRenderLoop::handleDeviceLoss,
				    Qt::QueuedConnection
				);
			} else {
				res.rhiDeviceLost = true;
			}
		} else if (endResult == QRhi::FrameOpError) {
			qWarning("SharedRhiRenderLoop: failed to end frame");
		} else if (endResult == QRhi::FrameOpSwapChainOutOfDate) {
			if (guiReleased && *guiReleased) {
				QPointer<QQuickWindow> guard(window);
				QMetaObject::invokeMethod(
				    this,
				    [this, guard]() {
					    if (!guard) return;
					    auto it = this->m_windows.find(guard.data());
					    if (it == this->m_windows.end()) return;
					    it->second->swapchainOutOfDate = true;
					    this->maybeUpdate(guard.data());
				    },
				    Qt::QueuedConnection
				);
			} else {
				res.swapchainOutOfDate = true;
				res.requeueUpdate = true;
			}
		}
	}

	if (req.needsPresent) cd->fireFrameSwapped();
	cd->runAndClearJobs(&cd->afterSwapJobs);
	emit window->afterFrameEnd();
}

void SharedRhiRenderLoop::grabFrameOnRenderThread(const FrameRequest& req, FrameSyncResult& res) {
	QQuickWindow* window = req.window;
	auto* cd = QQuickWindowPrivate::get(window);

	res.swapchainOutOfDate = req.swapchainOutOfDate;
	res.swapchainJustBecameRenderable = req.swapchainJustBecameRenderable;

	if (!this->ensureRhiOnRenderThread(req, res)) return;
	if (!this->ensureSwapchainOnRenderThread(req, res)) return;

	emit window->beforeFrameBegin();
	if (this->m_singleThread && this->m_windows.find(window) == this->m_windows.end()) return;

	QRhi::FrameOpResult beginResult = this->m_sharedRhi->beginFrame(cd->swapchain);
	if (beginResult != QRhi::FrameOpSuccess) {
		if (beginResult == QRhi::FrameOpDeviceLost) res.rhiDeviceLost = true;
		else if (beginResult == QRhi::FrameOpError) {
			qWarning("SharedRhiRenderLoop: failed to begin frame for grab");
		}
		if (beginResult == QRhi::FrameOpSwapChainOutOfDate) {
			res.swapchainOutOfDate = true;
			res.requeueUpdate = true;
		}
		emit window->afterFrameEnd();
		return;
	}

	this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
	QUnifiedTimer* unifiedTimer = this->m_renderThread ? QUnifiedTimer::instance(false) : nullptr;
	const qsizetype animCountBeforeSync = unifiedTimer ? unifiedTimer->runningAnimationCount() : 0;

	cd->syncSceneGraph();
	if (req.rc) req.rc->endSync();

	if (this->m_renderThread
	    && this->updateWindowAnimationCount(window, unifiedTimer, animCountBeforeSync) > 0)
	{
		res.requeueUpdate = true;
	}

	cd->renderSceneGraph();

	res.grabImage = QSGRhiSupport::instance()->grabAndBlockInCurrentFrame(
	    this->m_sharedRhi,
	    cd->swapchain->currentFrameCommandBuffer()
	);

	QRhi::FrameOpResult endResult = this->m_sharedRhi->endFrame(cd->swapchain, QRhi::SkipPresent);
	if (endResult != QRhi::FrameOpSuccess) {
		if (endResult == QRhi::FrameOpDeviceLost) res.rhiDeviceLost = true;
		else if (endResult == QRhi::FrameOpError) {
			qWarning("SharedRhiRenderLoop: failed to end frame for grab");
		} else if (endResult == QRhi::FrameOpSwapChainOutOfDate) {
			res.swapchainOutOfDate = true;
			res.requeueUpdate = true;
		}
	}

	emit window->afterFrameEnd();
}

void SharedRhiRenderLoop::releaseResourcesOnRenderThread(
    QQuickWindow* window,
    bool releaseContextCaches
) {
	auto* d = QQuickWindowPrivate::get(window);
	if (this->m_sharedRhi) {
		this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
	}
	if (d->renderer) d->renderer->releaseCachedResources();
	if (releaseContextCaches && d->context && d->context->isValid()) {
		emit d->context->releaseCachedResourcesRequested();
	}
}

void SharedRhiRenderLoop::runJobOnRenderThread(QRunnable* job) {
	if (!job) return;
	if (this->m_sharedRhi) {
		this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
	}
	const bool autoDelete = job->autoDelete();
	job->run();
	if (autoDelete) delete job;
}

void SharedRhiRenderLoop::renderWindow(QQuickWindow* window, bool inExpose) {
	auto winDataIt = this->m_windows.find(window);
	if (winDataIt == this->m_windows.end()) return;
	WindowData* data = winDataIt->second.get();

	auto* cd = QQuickWindowPrivate::get(window);
	if (!cd->isRenderable() || !cd->updatesEnabled) return;

	const bool alsoSwap = data->updatePending;
	data->updatePending = false;

	if (!this->prepareWindowOnGuiThread(window, data)) return;

	cd->deliveryAgentPrivate()->flushFrameSynchronousEvents(window);
	winDataIt = this->m_windows.find(window);
	if (winDataIt == this->m_windows.end()) return;
	data = winDataIt->second.get();
	if (!cd->isRenderable() || !cd->updatesEnabled) return;

	this->m_inPolish = true;
	cd->polishItems();
	this->m_inPolish = false;

	winDataIt = this->m_windows.find(window);
	if (winDataIt == this->m_windows.end()) return;
	data = winDataIt->second.get();
	if (!cd->isRenderable() || !cd->updatesEnabled) return;

	emit window->afterAnimating();

	winDataIt = this->m_windows.find(window);
	if (winDataIt == this->m_windows.end()) return;
	data = winDataIt->second.get();
	if (!cd->isRenderable() || !cd->updatesEnabled) return;

	FrameRequest req;
	req.window = window;
	req.rc = data->rc;
	req.offscreen = this->m_sharedOffscreen;
	req.initialPixelSize = window->size() * window->effectiveDevicePixelRatio();
	if (qEnvironmentVariableIntValue("QS_MEM_STATS") == 1) {
		req.title = window->title();
		req.totalWindows = static_cast<int>(this->m_windows.size());
	}
	const bool userOpaque = window->property("_qs_opaque").toBool();
	req.wantsPreMulAlpha = window->requestedFormat().alphaBufferSize() > 0 && !userOpaque;
	req.needsPresent = alsoSwap && window->isVisible();
	req.waitForPresent = inExpose;
	req.swapchainOutOfDate = data->swapchainOutOfDate;
	req.swapchainJustBecameRenderable = data->swapchainJustBecameRenderable;
	req.signaledInitialized = data->signaledInitialized;
	req.forceSwRast = this->m_swRastFallbackDueToSwapchainFailure;

	FrameSyncResult syncResult;
	if (this->m_renderThread) {
		RenderThread::Command cmd;
		cmd.type = RenderThread::Command::Type::RenderFrame;
		cmd.frameReq = std::move(req);
		this->m_renderThread->enqueueFrameAndWaitForSync(std::move(cmd), syncResult);
	} else {
		this->renderFrameOnRenderThread(req, syncResult, nullptr);
	}

	if (syncResult.signaledInitialized && this->m_shareRenderContext) {
		this->m_sharedRcInitialized = true;
	}
	if (!syncResult.rhiFailed && !syncResult.rhiDeviceLost && syncResult.signaledInitialized) {
		this->m_rhiDeviceLost = false;
		this->registerExitTeardownRoutine();
	}

	winDataIt = this->m_windows.find(window);
	if (winDataIt != this->m_windows.end()) {
		data = winDataIt->second.get();
		data->signaledInitialized = syncResult.signaledInitialized;
		data->swapchainOutOfDate = syncResult.swapchainOutOfDate;
		data->swapchainJustBecameRenderable = syncResult.swapchainJustBecameRenderable;
	}

	if (syncResult.rhiFailed) {
		if (!this->m_rhiDeviceLost) {
			this->m_rhiDoomed = true;
			this->handleContextCreationFailure(window);
		}
		return;
	}

	if (syncResult.rhiDeviceLost) {
		this->handleDeviceLoss();
		return;
	}

	if (syncResult.swRastFallback) {
		this->m_swRastFallbackDueToSwapchainFailure = true;
		this->teardownGraphics(false);
		this->scheduleUpdateForVisibleWindows();
		return;
	}

	if (winDataIt != this->m_windows.end()
	    && (syncResult.requeueUpdate || winDataIt->second->updatePending))
	{
		this->maybeUpdate(window);
	}
}

void SharedRhiRenderLoop::exposureChanged(QQuickWindow* window) {
	auto winDataIt = this->m_windows.find(window);
	if (winDataIt == this->m_windows.end()) return;
	WindowData* data = winDataIt->second.get();

	const bool exposed = window->isExposed();
	if (!exposed) {
		data->exposed = false;
		data->swapchainJustBecameRenderable = false;
		return;
	}

	if (!data->exposed) {
		data->exposed = true;
		data->swapchainJustBecameRenderable = true;
	}

	data->updatePending = true;
	this->renderWindow(window, true);
}

QImage SharedRhiRenderLoop::grab(QQuickWindow* window) {
	auto winDataIt = this->m_windows.find(window);
	if (winDataIt == this->m_windows.end()) return {};
	if (!window->handle()) return {};
	WindowData* data = winDataIt->second.get();

	if (!this->prepareWindowOnGuiThread(window, data)) return {};

	auto* cd = QQuickWindowPrivate::get(window);
	this->m_inPolish = true;
	cd->polishItems();
	this->m_inPolish = false;

	winDataIt = this->m_windows.find(window);
	if (winDataIt == this->m_windows.end()) return {};
	data = winDataIt->second.get();
	if (!window->handle()) return {};

	FrameRequest req;
	req.window = window;
	req.rc = data->rc;
	req.offscreen = this->m_sharedOffscreen;
	req.initialPixelSize = window->size() * window->effectiveDevicePixelRatio();
	if (qEnvironmentVariableIntValue("QS_MEM_STATS") == 1) {
		req.title = window->title();
		req.totalWindows = static_cast<int>(this->m_windows.size());
	}
	const bool userOpaque = window->property("_qs_opaque").toBool();
	req.wantsPreMulAlpha = window->requestedFormat().alphaBufferSize() > 0 && !userOpaque;
	req.needsPresent = false;
	req.swapchainOutOfDate = data->swapchainOutOfDate;
	req.swapchainJustBecameRenderable = data->swapchainJustBecameRenderable;
	req.signaledInitialized = data->signaledInitialized;
	req.forceSwRast = this->m_swRastFallbackDueToSwapchainFailure;

	FrameSyncResult syncResult;
	if (this->m_renderThread) {
		RenderThread::Command cmd;
		cmd.type = RenderThread::Command::Type::GrabFrame;
		cmd.frameReq = std::move(req);
		this->m_renderThread->enqueueFrameAndWaitForSync(std::move(cmd), syncResult);
	} else {
		this->grabFrameOnRenderThread(req, syncResult);
	}

	if (syncResult.signaledInitialized && this->m_shareRenderContext) {
		this->m_sharedRcInitialized = true;
	}
	if (!syncResult.rhiFailed && !syncResult.rhiDeviceLost && syncResult.signaledInitialized) {
		this->m_rhiDeviceLost = false;
		this->registerExitTeardownRoutine();
	}

	winDataIt = this->m_windows.find(window);
	if (winDataIt != this->m_windows.end()) {
		data = winDataIt->second.get();
		data->signaledInitialized = syncResult.signaledInitialized;
		data->swapchainOutOfDate = syncResult.swapchainOutOfDate;
		data->swapchainJustBecameRenderable = syncResult.swapchainJustBecameRenderable;
	}

	if (syncResult.rhiFailed) {
		if (!this->m_rhiDeviceLost) {
			this->m_rhiDoomed = true;
			this->handleContextCreationFailure(window);
		}
		return {};
	}

	if (syncResult.rhiDeviceLost) {
		this->handleDeviceLoss();
		return {};
	}

	if (syncResult.swRastFallback) {
		this->m_swRastFallbackDueToSwapchainFailure = true;
		this->teardownGraphics(false);
		this->scheduleUpdateForVisibleWindows();
		return {};
	}

	if (winDataIt != this->m_windows.end() && syncResult.requeueUpdate) {
		this->maybeUpdate(window);
	}

	QImage image = std::move(syncResult.grabImage);
	if (!image.isNull()) {
		image.setDevicePixelRatio(window->effectiveDevicePixelRatio());
	}
	return image;
}

void SharedRhiRenderLoop::maybeUpdate(QQuickWindow* window) {
	if (QThread::currentThread() != this->thread()) {
		QPointer<QQuickWindow> guard(window);
		QMetaObject::invokeMethod(
		    this,
		    [this, guard]() {
			    if (guard) this->maybeUpdate(guard.data());
		    },
		    Qt::QueuedConnection
		);
		return;
	}

	auto winDataIt = this->m_windows.find(window);
	if (winDataIt == this->m_windows.end()) return;

	auto* cd = QQuickWindowPrivate::get(window);
	if (!cd->isRenderable()) return;

	winDataIt->second->updatePending = true;
	if (this->m_inPolish) return;
	window->requestUpdate();
}

QSGContext* SharedRhiRenderLoop::sceneGraphContext() const { return this->m_sg; }

QSGRenderContext* SharedRhiRenderLoop::createRenderContext(QSGContext* sg) const {
	if (this->m_shareRenderContext) {
		if (!this->m_sharedRc) {
			this->m_sharedRc = sg->createRenderContext();
			if (this->m_renderThread && this->m_sharedRc->thread() != this->m_renderThread) {
				this->m_sharedRc->moveToThread(this->m_renderThread);
			}
		}
		return this->m_sharedRc;
	}
	QSGRenderContext* rc = sg->createRenderContext();
	if (this->m_renderThread && rc->thread() != this->m_renderThread) {
		rc->moveToThread(this->m_renderThread);
	}
	this->m_pendingRenderContexts.insert(rc);
	return rc;
}

void SharedRhiRenderLoop::releaseResources(QQuickWindow* w) {
	auto* d = QQuickWindowPrivate::get(w);
	if (!d) return;

	bool releaseContextCaches = false;
	if (d->context) {
		if (!this->m_shareRenderContext) {
			releaseContextCaches = true;
		} else {
			// Only flush shared QSGRenderContext caches when no other window is visible,
			// avoiding texture/glyph thrashing on active Bar/Dock/Desktop surfaces.
			releaseContextCaches = true;
			for (const auto& [win, data]: this->m_windows) {
				Q_UNUSED(data);
				if (win != w && win->isVisible()) {
					releaseContextCaches = false;
					break;
				}
			}
		}
	}

	if (this->m_renderThread) {
		RenderThread::Command cmd;
		cmd.type = RenderThread::Command::Type::ReleaseResources;
		cmd.window = w;
		cmd.flag1 = releaseContextCaches;
		bool done = false;
		this->m_renderThread->enqueueAndWait(std::move(cmd), done);
	} else {
		this->releaseResourcesOnRenderThread(w, releaseContextCaches);
	}
}

void SharedRhiRenderLoop::postJob(QQuickWindow* /*window*/, QRunnable* job) {
	if (!job) return;
	if (this->m_renderThread) {
		RenderThread::Command cmd;
		cmd.type = RenderThread::Command::Type::PostJob;
		cmd.job = job;
		this->m_renderThread->enqueueAsync(std::move(cmd));
	} else {
		this->runJobOnRenderThread(job);
	}
}

void SharedRhiRenderLoop::trimSharedContextCaches() {
	if (!this->m_shareRenderContext || !this->m_sharedRc || !this->m_sharedRcInitialized) return;
	for (const auto& [win, data]: this->m_windows) {
		Q_UNUSED(win);
		if (data && data->updatePending) return;
	}
	QSGRenderContext* rc = this->m_sharedRc;
	this->postJob(nullptr, QRunnable::create([rc]() {
		              if (rc && rc->isValid()) {
			              emit rc->releaseCachedResourcesRequested();
		              }
	              }));
}

void SharedRhiRenderLoop::handleUpdateRequest(QQuickWindow* window) { this->renderWindow(window); }

void maybeInstallSharedRenderLoop() {
	if (const int pxLimit = qEnvironmentVariableIntValue("QS_PIXMAP_CACHE_KB"); pxLimit > 0) {
		QPixmapCache::setCacheLimit(pxLimit);
	}
	if (qEnvironmentVariableIntValue("QS_SHARED_RHI") != 1) return;
	const bool shareRc = !qEnvironmentVariableIsSet("QS_SHARED_RC")
	                  || qEnvironmentVariableIntValue("QS_SHARED_RC") != 0;
	const bool singleThread = qEnvironmentVariableIntValue("QS_SHARED_RHI_SINGLE_THREAD") == 1;
	QSGRenderLoop::setInstance(new SharedRhiRenderLoop(shareRc, singleThread));
}

namespace {
using MallctlFn = int (*)(const char*, void*, size_t*, void*, size_t);

void purgeJemallocAndLog(bool logStats) {
	auto* fn = reinterpret_cast<MallctlFn>(dlsym(RTLD_DEFAULT, "mallctl"));
	if (!fn) return;
	fn("thread.tcache.flush", nullptr, nullptr, nullptr, 0);
	// MALLCTL_ARENAS_ALL == 4096 in jemalloc 5.x
	fn("arena.4096.purge", nullptr, nullptr, nullptr, 0);
	fn("arena.4096.decay", nullptr, nullptr, nullptr, 0);

	if (logStats) {
		uint64_t epoch = 1;
		size_t sz = sizeof(epoch);
		fn("epoch", &epoch, &sz, &epoch, sz);
		size_t allocated = 0, active = 0, resident = 0, mapped = 0, retained = 0;
		size_t s = sizeof(size_t);
		fn("stats.allocated", &allocated, &s, nullptr, 0);
		fn("stats.active", &active, &s, nullptr, 0);
		fn("stats.resident", &resident, &s, nullptr, 0);
		fn("stats.mapped", &mapped, &s, nullptr, 0);
		fn("stats.retained", &retained, &s, nullptr, 0);
		qInfo().nospace() << "[mem-trim] jemalloc allocated=" << (allocated / 1048576.0)
		                  << "M active=" << (active / 1048576.0)
		                  << "M resident=" << (resident / 1048576.0)
		                  << "M mapped=" << (mapped / 1048576.0)
		                  << "M retained=" << (retained / 1048576.0)
		                  << "M pixmapLimitKB=" << QPixmapCache::cacheLimit();
	}
	if (const auto dumpPath = qEnvironmentVariable("QS_PROF_DUMP"); !dumpPath.isEmpty()) {
		const QByteArray bytes = dumpPath.toLocal8Bit();
		const char* p = bytes.constData();
		const int rc = fn("prof.dump", nullptr, nullptr, &p, sizeof(p));
		qInfo() << "[mem-trim] jemalloc prof.dump ->" << dumpPath << "rc=" << rc;
	}
	if (qEnvironmentVariableIntValue("QS_MEM_CENSUS") == 1) {
		QHash<QByteArray, int> classCounts;
		int totalItems = 0;
		for (QWindow* w: QGuiApplication::allWindows()) {
			auto* qw = qobject_cast<QQuickWindow*>(w);
			if (!qw) continue;
			qInfo().nospace() << "[mem-census] Window " << static_cast<void*>(qw)
			                  << " vis=" << qw->isVisible() << " size=" << qw->width() << "x"
			                  << qw->height() << " dpr=" << qw->effectiveDevicePixelRatio();
			std::function<void(QQuickItem*)> walk = [&](QQuickItem* it) {
				if (!it) return;
				totalItems++;
				const QByteArray cls = it->metaObject()->className();
				classCounts[cls]++;
				if (cls.contains("Canvas") || cls.contains("Image") || cls.contains("ShaderEffect")
				    || cls.contains("Shape"))
				{
					if (it->width() * it->height() >= 10000 || cls.contains("Canvas")) {
						qInfo().nospace() << "[mem-census]   " << cls << " vis=" << it->isVisible()
						                  << " size=" << int(it->width()) << "x" << int(it->height())
						                  << " op=" << it->opacity() << " parent="
						                  << (it->parentItem() ? it->parentItem()->metaObject()->className()
						                                       : "none");
					}
				}
				for (QQuickItem* child: it->childItems()) walk(child);
			};
			walk(qw->contentItem());
		}
		QList<QPair<int, QByteArray>> sorted;
		for (auto it = classCounts.cbegin(); it != classCounts.cend(); ++it) {
			sorted.append({it.value(), it.key()});
		}
		std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
			return a.first > b.first;
		});
		qInfo() << "[mem-census] total QQuickItems across all windows:" << totalItems;
		for (int i = 0; i < std::min<int>(15, sorted.size()); ++i) {
			qInfo().nospace() << "[mem-census]   top[" << i << "] " << sorted[i].second << ": "
			                  << sorted[i].first;
		}
	}
}
} // namespace

void scheduleMemoryTrim(QQmlEngine* engine, int delayMs) {
	if (qEnvironmentVariableIntValue("QS_MEM_TRIM") != 1) return;
	static QTimer* timer = nullptr;
	static QPointer<QQmlEngine> targetEngine;
	targetEngine = engine;
	if (!timer) {
		timer = new QTimer(QCoreApplication::instance());
		timer->setSingleShot(true);
		QObject::connect(timer, &QTimer::timeout, []() {
			if (targetEngine) {
				targetEngine->trimComponentCache();
				targetEngine->collectGarbage();
			}
			QQuickPixmap::purgeCache();
			if (auto* loop = dynamic_cast<SharedRhiRenderLoop*>(QSGRenderLoop::instance())) {
				loop->trimSharedContextCaches();
			}
			// Do not unconditionally call QPixmapCache::clear() here; it evicts
			// live bar/dock icons on every popup close. QPixmapCache's configured
			// cacheLimit naturally bounds its resident size.
			purgeJemallocAndLog(qEnvironmentVariableIntValue("QS_MEM_STATS") == 1);
		});
	}
	timer->start(delayMs);
}

} // namespace qs::core
