#include "shared_render_loop.hpp"
#include <algorithm>
#include <functional>
#include <utility>

#include <QtCore/qcoreapplication.h>
#include <QtCore/qhash.h>
#include <QtCore/qpointer.h>
#include <QtCore/qrunnable.h>
#include <QtCore/qscopeguard.h>
#include <QtCore/qtenvironmentvariables.h>
#include <QtCore/qthread.h>
#include <QtCore/qtimer.h>
#include <QtGui/qevent.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qoffscreensurface.h>
#include <QtGui/qopenglcontext.h>
#include <QtGui/qpixmapcache.h>
#include <QtGui/qsurfaceformat.h>
#include <QtQml/qqmlengine.h>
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

namespace qs::core {

namespace {

QPointer<SharedRhiRenderLoop> g_activeSharedRenderLoop; // NOLINT

bool memStatsEnabled() {
	static const bool enabled = qEnvironmentVariableIntValue("QS_MEM_STATS") == 1;
	return enabled;
}

void ensureGlContextCurrent(QRhi* rhi) {
	if (rhi && (rhi->backend() != QRhi::OpenGLES2 || QOpenGLContext::currentContext() == nullptr)) {
		rhi->makeThreadLocalNativeContextCurrent();
	}
}

void destroyWindowSwapchain(QQuickWindowPrivate* d) {
	if (!d) return;
	delete d->swapchain;
	d->swapchain = nullptr;
	delete d->rpDescForSwapchain;
	d->rpDescForSwapchain = nullptr;
	delete d->depthStencilForSwapchain;
	d->depthStencilForSwapchain = nullptr;
	d->hasActiveSwapchain = false;
	d->hasRenderableSwapchain = false;
	d->swapchainJustBecameRenderable = false;
}

} // namespace

void SharedRhiRenderLoop::teardownActiveOnExit() {
	if (g_activeSharedRenderLoop) {
		g_activeSharedRenderLoop->teardownGraphics(false);
	}
}

SharedRhiRenderLoop::SharedRhiRenderLoop(bool shareRenderContext)
    : m_sg(QSGContext::createDefaultContext())
    , m_shareRenderContext(shareRenderContext) {
	g_activeSharedRenderLoop = this;
	qAddPostRoutine(&SharedRhiRenderLoop::teardownActiveOnExit);
	qInfo() << "SharedRhiRenderLoop active (shared QRhi +"
	        << (this->m_shareRenderContext ? "shared QSGRenderContext"
	                                       : "per-window QSGRenderContext")
	        << ", single-threaded GUI mode)";
}

SharedRhiRenderLoop::~SharedRhiRenderLoop() {
	if (g_activeSharedRenderLoop == this) {
		g_activeSharedRenderLoop = nullptr;
	}
	this->teardownGraphics(true);
	delete this->m_sharedOffscreen;
	this->m_sharedOffscreen = nullptr;
	delete this->m_sg;
	this->m_sg = nullptr;
}

void SharedRhiRenderLoop::registerExitTeardownRoutine() {
	if (this->m_exitTeardownRegisteredAfterInit) return;
	this->m_exitTeardownRegisteredAfterInit = true;
	qAddPostRoutine(&SharedRhiRenderLoop::teardownActiveOnExit);
}

void SharedRhiRenderLoop::disconnectSharedRcSignals(QQuickWindow* window) {
	if (!this->m_shareRenderContext || !this->m_sharedRc) return;
	if (window) {
		QObject::disconnect(
		    this->m_sharedRc,
		    &QSGRenderContext::initialized,
		    window,
		    &QQuickWindow::sceneGraphInitialized
		);
		QObject::disconnect(
		    this->m_sharedRc,
		    &QSGRenderContext::invalidated,
		    window,
		    &QQuickWindow::sceneGraphInvalidated
		);
		return;
	}
	this->m_sharedRc->disconnect(SIGNAL(initialized()));
	this->m_sharedRc->disconnect(SIGNAL(invalidated()));
}

bool SharedRhiRenderLoop::prepareWindow(QQuickWindow* window, WindowData* data) {
	if (!data->filterInstalled) {
		window->installEventFilter(this);
		data->filterInstalled = true;
	}
	if (!data->preparedForRhi) {
		auto* cd = QQuickWindowPrivate::get(window);
		if (!cd->context) {
			cd->context = this->createRenderContext(this->m_sg);
		}
		data->rc = cd->context;
		this->disconnectSharedRcSignals(window);

		QSGRhiSupport::instance()->prepareWindowForRhi(window);
		if (!window->handle()) {
			window->create();
		}
		if (!window->handle()) return false;
		data->preparedForRhi = true;
	}

	if (!this->m_attemptedOffscreenCreate) {
		this->m_attemptedOffscreenCreate = true;
		if (QSGRhiSupport::instance()->rhiBackend() == QRhi::OpenGLES2) {
			auto* offscreen = new QOffscreenSurface();
			offscreen->setFormat(window->requestedFormat());
			offscreen->create();
			if (offscreen->isValid()) {
				this->m_sharedOffscreen = offscreen;
			} else {
				delete offscreen;
			}
		}
	}
	return true;
}

void SharedRhiRenderLoop::show(QQuickWindow* window) {
	auto it = this->m_windows.find(window);
	if (it == this->m_windows.end()) {
		auto data = std::make_unique<WindowData>();
		auto* ptr = data.get();
		this->m_windows.emplace(window, std::move(data));
		this->prepareWindow(window, ptr);
		it = this->m_windows.find(window);
	} else {
		this->prepareWindow(window, it->second.get());
	}

	if (it != this->m_windows.end() && window->isExposed()) {
		it->second->exposed = true;
		this->maybeUpdate(window);
	}
}

void SharedRhiRenderLoop::hide(QQuickWindow* window) {
	auto it = this->m_windows.find(window);
	if (it != this->m_windows.end()) {
		it->second->updatePending = false;
		if (!window->isVisible() || !window->isExposed()) {
			it->second->exposed = false;
			it->second->swapchainOutOfDate = false;
			it->second->swapchainJustBecameRenderable = false;
		}
	}
	if (!window->isVisible() || !window->isExposed()) {
		this->releaseResources(window);
		this->releaseSwapchain(window);
		scheduleMemoryTrim(this->m_qmlEngine, 8000);
	}
}

void SharedRhiRenderLoop::releaseSwapchain(QQuickWindow* window) {
	if (!window || !this->m_sharedRhi) return;
	auto* d = QQuickWindowPrivate::get(window);
	if (!d || (!d->swapchain && !d->rpDescForSwapchain && !d->depthStencilForSwapchain)) return;
	ensureGlContextCurrent(this->m_sharedRhi);
	destroyWindowSwapchain(d);
}

void SharedRhiRenderLoop::releaseWindowResources(QQuickWindow* window, bool releaseContextCaches) {
	if (!window) return;
	auto* d = QQuickWindowPrivate::get(window);
	if (!d) return;

	if (this->m_sharedRhi) ensureGlContextCurrent(this->m_sharedRhi);
	d->cleanupNodesOnShutdown();
	delete d->renderer;
	d->renderer = nullptr;

	if (releaseContextCaches && d->context && d->context->isValid()) {
		emit d->context->releaseCachedResourcesRequested();
	}
}

void SharedRhiRenderLoop::windowDestroyed(QQuickWindow* window) {
	auto it = this->m_windows.find(window);
	if (it == this->m_windows.end()) return;

	auto data = std::move(it->second);
	this->m_windows.erase(it);
	if (data->filterInstalled) {
		window->removeEventFilter(this);
	}

	auto* d = QQuickWindowPrivate::get(window);
	if (d) {
		if (this->m_sharedRhi) ensureGlContextCurrent(this->m_sharedRhi);
		d->cleanupNodesOnShutdown();
		delete d->renderer;
		d->renderer = nullptr;
		destroyWindowSwapchain(d);
		if (this->m_shareRenderContext && d->context == this->m_sharedRc) {
			d->context = nullptr;
		}
		d->rhi = nullptr;
	}

	if (data->signaledInitialized) {
		emit window->sceneGraphInvalidated();
	}

	if (!this->m_shareRenderContext && data->rc) {
		if (data->rc->isValid()) {
			if (this->m_sharedRhi) ensureGlContextCurrent(this->m_sharedRhi);
			data->rc->invalidate();
		}
		this->m_pendingRenderContexts.remove(data->rc);
		delete data->rc;
	}

	if (this->m_windows.empty()) {
		scheduleMemoryTrim(this->m_qmlEngine, 1500);
	}
}

void SharedRhiRenderLoop::teardownGraphics(bool deleteRenderContexts) {
	if (!this->m_sharedRhi && !this->m_sharedRc && this->m_pendingRenderContexts.isEmpty()) return;

	if (this->m_sharedRhi) ensureGlContextCurrent(this->m_sharedRhi);

	for (auto& [window, data]: this->m_windows) {
		auto* d = QQuickWindowPrivate::get(window);
		if (d) {
			d->cleanupNodesOnShutdown();
			delete d->renderer;
			d->renderer = nullptr;
			destroyWindowSwapchain(d);
			if (deleteRenderContexts && this->m_shareRenderContext && d->context == this->m_sharedRc) {
				d->context = nullptr;
			}
			d->rhi = nullptr;
		}
		if (data->signaledInitialized) {
			data->signaledInitialized = false;
			emit window->sceneGraphInvalidated();
		}
		if (!this->m_shareRenderContext && data->rc) {
			if (data->rc->isValid()) data->rc->invalidate();
			if (deleteRenderContexts) {
				this->m_pendingRenderContexts.remove(data->rc);
				delete data->rc;
				data->rc = nullptr;
			}
		}
		data->swapchainOutOfDate = false;
		data->swapchainJustBecameRenderable = false;
	}

	if (this->m_sharedRc) {
		this->disconnectSharedRcSignals();
		if (this->m_sharedRc->isValid()) this->m_sharedRc->invalidate();
		if (deleteRenderContexts) {
			this->m_pendingRenderContexts.remove(this->m_sharedRc);
			delete this->m_sharedRc;
			this->m_sharedRc = nullptr;
		}
		this->m_sharedRcInitialized = false;
	}

	if (deleteRenderContexts) {
		for (QSGRenderContext* rc: std::as_const(this->m_pendingRenderContexts)) {
			if (rc && rc->isValid()) rc->invalidate();
			delete rc;
		}
		this->m_pendingRenderContexts.clear();
	}

	if (this->m_sharedRhi) {
		if (this->m_ownSharedRhi) {
			QSGRhiSupport::instance()->destroyRhi(this->m_sharedRhi, this->m_sharedGraphicsConfig);
		}
		this->m_sharedRhi = nullptr;
		this->m_ownSharedRhi = true;
	}
}

void SharedRhiRenderLoop::scheduleUpdateForVisibleWindows() {
	for (auto& [window, data]: this->m_windows) {
		if (window->isVisible() && window->isExposed()) {
			data->exposed = true;
			data->swapchainJustBecameRenderable = true;
			this->maybeUpdate(window);
		}
	}
}

void SharedRhiRenderLoop::handleDeviceLoss() {
	qWarning("SharedRhiRenderLoop: graphics device lost, tearing down shared RHI");
	this->m_rhiDeviceLost = true;
	this->teardownGraphics(false);
	this->scheduleUpdateForVisibleWindows();
}

bool SharedRhiRenderLoop::eventFilter(QObject* watched, QEvent* event) {
	if (event->type() == QEvent::PlatformSurface) {
		auto* surfaceEv = static_cast<QPlatformSurfaceEvent*>(event);
		if (surfaceEv->surfaceEventType() == QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed) {
			if (auto* w = qobject_cast<QQuickWindow*>(watched)) {
				if (auto it = this->m_windows.find(w); it != this->m_windows.end()) {
					it->second->exposed = false;
					it->second->updatePending = false;
					it->second->swapchainOutOfDate = false;
					it->second->swapchainJustBecameRenderable = false;
				}
				this->releaseSwapchain(w);
			}
		}
	}
	return QObject::eventFilter(watched, event);
}

bool SharedRhiRenderLoop::ensureRhi(QQuickWindow* window, WindowData* data) {
	auto* cd = QQuickWindowPrivate::get(window);
	auto* rhiSupport = QSGRhiSupport::instance();

	if (!this->m_sharedRhi) {
		auto rhiResult = rhiSupport->createRhi(
		    window,
		    this->m_sharedOffscreen,
		    this->m_swRastFallbackDueToSwapchainFailure
		);
		this->m_sharedRhi = rhiResult.rhi;
		this->m_ownSharedRhi = rhiResult.own;
		if (!this->m_sharedRhi) {
			if (!this->m_rhiDeviceLost) {
				this->m_rhiDoomed = true;
				this->handleContextCreationFailure(window);
			}
			return false;
		}
		this->m_sharedGraphicsConfig = window->graphicsConfiguration();
		this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
		this->m_sharedSampleCount =
		    rhiSupport->chooseSampleCountForWindowWithRhi(window, this->m_sharedRhi);
	}

	const bool needsRcInit = data->rc && !data->rc->isValid();
	if (needsRcInit || !cd->swapchain) {
		this->m_sharedRhi->makeThreadLocalNativeContextCurrent();
	}
	cd->rhi = this->m_sharedRhi;

	if (data->rc) {
		if (!data->rc->isValid()) {
			if (this->m_shareRenderContext) this->disconnectSharedRcSignals();
			QSGDefaultRenderContext::InitParams rcParams;
			rcParams.rhi = this->m_sharedRhi;
			rcParams.sampleCount = this->m_sharedSampleCount;
			rcParams.initialSurfacePixelSize = window->size() * window->effectiveDevicePixelRatio();
			rcParams.maybeSurface = window;
			data->rc->initialize(&rcParams);
			if (this->m_shareRenderContext) {
				this->m_sharedRcInitialized = true;
				if (!data->signaledInitialized) {
					data->signaledInitialized = true;
					emit window->sceneGraphInitialized();
				}
			} else {
				data->signaledInitialized = true;
			}
		} else if (!data->signaledInitialized) {
			data->signaledInitialized = true;
			emit window->sceneGraphInitialized();
		}
	}

	if (!this->m_windows.contains(window)) return false;

	this->m_rhiDeviceLost = false;
	this->registerExitTeardownRoutine();

	if (!cd->swapchain) {
		QRhiSwapChain::Flags flags = QRhiSwapChain::UsedAsTransferSource | QRhiSwapChain::NoVSync;
		const bool userOpaque = window->property("_qs_opaque").toBool();
		if (window->requestedFormat().alphaBufferSize() > 0 && !userOpaque) {
			flags |= QRhiSwapChain::SurfaceHasPreMulAlpha;
		}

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

bool SharedRhiRenderLoop::ensureSwapchain(QQuickWindow* window, WindowData* data) {
	auto* cd = QQuickWindowPrivate::get(window);
	if (!cd->swapchain) return false;

	const QSize effectiveOutputSize = cd->swapchain->surfacePixelSize();
	if (effectiveOutputSize.isEmpty()) {
		cd->hasRenderableSwapchain = false;
		return false;
	}

	const QSize previousOutputSize = cd->swapchain->currentPixelSize();
	if (!cd->hasActiveSwapchain || previousOutputSize != effectiveOutputSize
	    || data->swapchainJustBecameRenderable || cd->swapchainJustBecameRenderable
	    || data->swapchainOutOfDate)
	{
		cd->hasActiveSwapchain = cd->swapchain->createOrResize();
		if (!cd->hasActiveSwapchain) {
			cd->hasRenderableSwapchain = false;
			if (this->m_sharedRhi->isDeviceLost()) {
				this->handleDeviceLoss();
				return false;
			}
			if (previousOutputSize.isEmpty() && !this->m_swRastFallbackDueToSwapchainFailure
			    && QSGRhiSupport::instance()->attemptReinitWithSwRastUponFail())
			{
				this->m_swRastFallbackDueToSwapchainFailure = true;
				this->teardownGraphics(false);
				this->scheduleUpdateForVisibleWindows();
				return false;
			}
			qWarning(
			    "SharedRhiRenderLoop: failed to build or resize swapchain for %p",
			    static_cast<void*>(window)
			);
			return false;
		}
		cd->swapchainJustBecameRenderable = false;
		data->swapchainJustBecameRenderable = false;
		data->swapchainOutOfDate = false;
		cd->hasRenderableSwapchain = true;
		if (memStatsEnabled()) {
			qInfo().nospace() << "[shared-rhi] swapchain ready win=" << static_cast<void*>(window)
			                  << " title=\"" << window->title()
			                  << "\" size=" << effectiveOutputSize.width() << "x"
			                  << effectiveOutputSize.height()
			                  << " totalWindows=" << this->m_windows.size();
		}
	}
	return true;
}

void SharedRhiRenderLoop::renderWindow(QQuickWindow* window, bool /*inExpose*/) {
	if (this->m_rhiDoomed) return;

	auto* cd = QQuickWindowPrivate::get(window);
	auto lookupRenderable = [&]() -> WindowData* {
		auto it = this->m_windows.find(window);
		if (it == this->m_windows.end()) return nullptr;
		WindowData* d = it->second.get();
		if (!cd->isRenderable() || !cd->updatesEnabled || !window->isExposed() || !d->exposed) {
			return nullptr;
		}
		return d;
	};

	WindowData* data = lookupRenderable();
	if (!data) return;

	const bool alsoSwap = data->updatePending;
	data->updatePending = false;

	if (!this->prepareWindow(window, data)) return;

	QQuickWindow* prevPolishing = std::exchange(this->m_polishingWindow, window);
	auto restorePolishing =
	    qScopeGuard([this, prevPolishing]() { this->m_polishingWindow = prevPolishing; });

	cd->deliveryAgentPrivate()->flushFrameSynchronousEvents(window);
	if (!(data = lookupRenderable())) return;

	cd->polishItems();
	if (!(data = lookupRenderable())) return;

	const bool needsPresent = (alsoSwap || data->updatePending) && window->isVisible()
	                       && window->isExposed() && data->exposed;
	data->updatePending = false;
	this->m_polishingWindow = prevPolishing;
	restorePolishing.dismiss();

	emit window->afterAnimating();
	if (!(data = lookupRenderable())) return;

	if (!this->ensureRhi(window, data)) return;
	if (!(data = lookupRenderable())) return;
	if (!this->ensureSwapchain(window, data)) return;

	emit window->beforeFrameBegin();
	if (!this->m_windows.contains(window)) return;

	const QRhi::FrameOpResult beginRes = this->m_sharedRhi->beginFrame(cd->swapchain);
	if (beginRes != QRhi::FrameOpSuccess) {
		emit window->afterFrameEnd();
		if (beginRes == QRhi::FrameOpDeviceLost) {
			this->handleDeviceLoss();
		} else if (beginRes == QRhi::FrameOpSwapChainOutOfDate) {
			data->swapchainOutOfDate = true;
			this->maybeUpdate(window);
		}
		return;
	}

	ensureGlContextCurrent(this->m_sharedRhi);
	cd->syncSceneGraph();
	if (data->rc) data->rc->endSync();
	cd->renderSceneGraph();

	QRhi::EndFrameFlags endFlags;
	if (!needsPresent) endFlags |= QRhi::SkipPresent;
	const QRhi::FrameOpResult endRes = this->m_sharedRhi->endFrame(cd->swapchain, endFlags);
	emit window->afterFrameEnd();
	if (needsPresent && endRes == QRhi::FrameOpSuccess) {
		emit window->frameSwapped();
	}

	if (endRes == QRhi::FrameOpDeviceLost) {
		this->handleDeviceLoss();
		return;
	}
	if (endRes == QRhi::FrameOpSwapChainOutOfDate) {
		if (auto wit = this->m_windows.find(window); wit != this->m_windows.end()) {
			wit->second->swapchainOutOfDate = true;
			this->maybeUpdate(window);
		}
		return;
	}

	if (auto wit = this->m_windows.find(window);
	    wit != this->m_windows.end() && wit->second->updatePending)
	{
		this->maybeUpdate(window);
	}
}

void SharedRhiRenderLoop::exposureChanged(QQuickWindow* window) {
	auto it = this->m_windows.find(window);
	if (it == this->m_windows.end()) return;
	WindowData* data = it->second.get();

	if (!window->isExposed()) {
		data->exposed = false;
		data->updatePending = false;
		data->swapchainOutOfDate = false;
		data->swapchainJustBecameRenderable = false;
		this->releaseResources(window);
		this->releaseSwapchain(window);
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
	auto it = this->m_windows.find(window);
	if (it == this->m_windows.end() || !window->handle()) return {};
	WindowData* data = it->second.get();

	if (!this->prepareWindow(window, data)) return {};

	auto* cd = QQuickWindowPrivate::get(window);
	{
		QQuickWindow* prevPolishing = std::exchange(this->m_polishingWindow, window);
		auto restore =
		    qScopeGuard([this, prevPolishing]() { this->m_polishingWindow = prevPolishing; });
		cd->polishItems();
	}

	it = this->m_windows.find(window);
	if (it == this->m_windows.end() || !window->handle()) return {};
	data = it->second.get();

	if (!this->ensureRhi(window, data)) return {};
	it = this->m_windows.find(window);
	if (it == this->m_windows.end()) return {};
	data = it->second.get();
	if (!this->ensureSwapchain(window, data)) return {};

	emit window->beforeFrameBegin();
	if (!this->m_windows.contains(window)) return {};

	const QRhi::FrameOpResult beginRes = this->m_sharedRhi->beginFrame(cd->swapchain);
	if (beginRes != QRhi::FrameOpSuccess) {
		emit window->afterFrameEnd();
		if (beginRes == QRhi::FrameOpDeviceLost) {
			this->handleDeviceLoss();
		} else if (beginRes == QRhi::FrameOpSwapChainOutOfDate) {
			data->swapchainOutOfDate = true;
			this->maybeUpdate(window);
		}
		return {};
	}

	ensureGlContextCurrent(this->m_sharedRhi);
	cd->syncSceneGraph();
	if (data->rc) data->rc->endSync();
	cd->renderSceneGraph();

	QImage img = QSGRhiSupport::instance()->grabAndBlockInCurrentFrame(
	    this->m_sharedRhi,
	    cd->swapchain->currentFrameCommandBuffer()
	);
	const QRhi::FrameOpResult endRes = this->m_sharedRhi->endFrame(cd->swapchain, QRhi::SkipPresent);
	emit window->afterFrameEnd();

	if (endRes == QRhi::FrameOpDeviceLost) {
		this->handleDeviceLoss();
		return {};
	}
	if (!img.isNull()) {
		img.setDevicePixelRatio(window->effectiveDevicePixelRatio());
	}
	return img;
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

	auto it = this->m_windows.find(window);
	if (it == this->m_windows.end()) return;

	auto* cd = QQuickWindowPrivate::get(window);
	if (!cd->isRenderable() || !window->isExposed() || !it->second->exposed) return;

	it->second->updatePending = true;
	if (this->m_polishingWindow == window) return;
	window->requestUpdate();
}

void SharedRhiRenderLoop::handleUpdateRequest(QQuickWindow* window) {
	this->renderWindow(window, false);
}

QSGContext* SharedRhiRenderLoop::sceneGraphContext() const { return this->m_sg; }

QSGRenderContext* SharedRhiRenderLoop::createRenderContext(QSGContext* sg) const {
	if (this->m_shareRenderContext) {
		if (!this->m_sharedRc) {
			this->m_sharedRc = sg->createRenderContext();
		}
		return this->m_sharedRc;
	}
	QSGRenderContext* rc = sg->createRenderContext();
	this->m_pendingRenderContexts.insert(rc);
	return rc;
}

void SharedRhiRenderLoop::releaseResources(QQuickWindow* w) {
	if (!this->m_windows.contains(w)) return;
	auto* d = QQuickWindowPrivate::get(w);
	if (!d) return;

	bool releaseContextCaches = false;
	if (d->context) {
		if (!this->m_shareRenderContext) {
			releaseContextCaches = true;
		} else {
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
	this->releaseWindowResources(w, releaseContextCaches);
}

void SharedRhiRenderLoop::postJob(QQuickWindow* /*window*/, QRunnable* job) {
	if (!job) return;
	if (this->m_sharedRhi) ensureGlContextCurrent(this->m_sharedRhi);
	job->run();
	if (job->autoDelete()) delete job;
}

void SharedRhiRenderLoop::trimSharedContextCaches() {
	if (!this->m_shareRenderContext || !this->m_sharedRc || !this->m_sharedRcInitialized) return;
	for (const auto& [win, data]: this->m_windows) {
		Q_UNUSED(win);
		if (data && data->updatePending) return;
	}
	if (this->m_sharedRhi) ensureGlContextCurrent(this->m_sharedRhi);
	if (this->m_sharedRc->isValid()) {
		emit this->m_sharedRc->releaseCachedResourcesRequested();
	}
}

void maybeInstallSharedRenderLoop() {
	if (const int pxLimit = qEnvironmentVariableIntValue("QS_PIXMAP_CACHE_KB"); pxLimit > 0) {
		QPixmapCache::setCacheLimit(pxLimit);
	}
	if (qEnvironmentVariableIntValue("QS_SHARED_RHI") != 1) return;
	const bool shareRc = !qEnvironmentVariableIsSet("QS_SHARED_RC")
	                  || qEnvironmentVariableIntValue("QS_SHARED_RC") != 0;
	QSGRenderLoop::setInstance(new SharedRhiRenderLoop(shareRc));
}

namespace {
using MallctlFn = int (*)(const char*, void*, size_t*, void*, size_t);

void purgeJemallocAndLog(bool logStats) {
	auto* fn = reinterpret_cast<MallctlFn>(dlsym(RTLD_DEFAULT, "mallctl"));
	if (!fn) return;
	fn("thread.tcache.flush", nullptr, nullptr, nullptr, 0);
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
			purgeJemallocAndLog(qEnvironmentVariableIntValue("QS_MEM_STATS") == 1);
		});
	}
	timer->start(delayMs);
}

} // namespace qs::core
