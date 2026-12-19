#include "view.hpp"
#include <algorithm>
#include <cmath>

#include <qcoreevent.h>
#include <qelapsedtimer.h>
#include <qmetaobject.h>
#include <qnamespace.h>
#include <qobject.h>
#include <qqmlinfo.h>
#include <qquickitem.h>
#include <qquickwindow.h>
#include <qsize.h>
#include <qtmetamacros.h>

#include "../buffer/manager.hpp"
#include "../buffer/qsg.hpp"
#include "manager.hpp"

namespace qs::wayland::screencopy {

namespace {
qint64 screencopyPhaseClockMs() {
	static QElapsedTimer clock = []() {
		QElapsedTimer t;
		t.start();
		return t;
	}();
	return clock.elapsed();
}
} // namespace

ScreencopyView::ScreencopyView(QQuickItem* parent): QQuickItem(parent) {
	this->mCaptureTimer.setSingleShot(true);
	QObject::connect(&this->mCaptureTimer, &QTimer::timeout, this, [this]() {
		if (this->mLive && this->context && this->shouldCapture()) {
			if (this->mMaxFps > 0.0) {
				const auto minIntervalMs = std::max<qint64>(1, std::llround(1000.0 / this->mMaxFps));
				this->mLastCaptureSlot =
				    std::max(this->mLastCaptureSlot + 1, screencopyPhaseClockMs() / minIntervalMs);
			}
			this->context->captureFrame();
		}
	});

	this->bImplicitSize.setBinding([this] {
		auto constraint = this->bConstraintSize.value();
		auto size = this->bSourceSize.value().toSizeF();

		if (constraint.width() != 0 && constraint.height() != 0) {
			size.scale(constraint.width(), constraint.height(), Qt::KeepAspectRatio);
		} else if (constraint.width() != 0) {
			size = QSizeF(constraint.width(), size.height() / constraint.width());
		} else if (constraint.height() != 0) {
			size = QSizeF(size.width() / constraint.height(), constraint.height());
		}

		return size;
	});

	this->attachWindow(this->window());
}

ScreencopyView::~ScreencopyView() { this->attachWindow(nullptr); }

void ScreencopyView::setCaptureSource(QObject* captureSource) {
	if (captureSource == this->mCaptureSource) return;
	auto hadContent = this->context != nullptr || this->mStaticFrame != nullptr;
	this->destroyContext(false);
	this->detachStaticFrame(false);

	this->mCaptureSource = captureSource;

	if (captureSource) {
		QObject::connect(
		    captureSource,
		    &QObject::destroyed,
		    this,
		    &ScreencopyView::onCaptureSourceDestroyed
		);

		if (auto* frame = qobject_cast<ScreencopyFrame*>(captureSource)) {
			this->attachStaticFrame(frame);
		} else if (this->completed) {
			this->createContext();
		}
	}

	if (!this->context && !this->mStaticFrame && hadContent) this->update();
	emit this->captureSourceChanged();
}

void ScreencopyView::onCaptureSourceDestroyed() {
	this->mCaptureSource = nullptr;
	this->detachStaticFrame(false);
	this->destroyContext();
}

void ScreencopyView::attachStaticFrame(ScreencopyFrame* frame) {
	this->mStaticFrame = frame;
	if (!frame) return;

	QObject::connect(frame, &ScreencopyFrame::released, this, [this]() {
		this->detachStaticFrame(true);
	});

	if (frame->valid()) {
		this->bSourceSize = frame->sourceSize();
		this->bHasContent = true;
		this->setFlag(QQuickItem::ItemHasContents);
		this->update();
	}
}

void ScreencopyView::detachStaticFrame(bool update) {
	const bool hadFrame = this->mStaticFrame != nullptr;
	if (this->mStaticFrame) {
		QObject::disconnect(this->mStaticFrame, &ScreencopyFrame::released, this, nullptr);
		this->mStaticFrame = nullptr;
	}
	if (hadFrame) {
		this->bHasContent = false;
		this->bSourceSize = QSize();
		if (update) this->update();
	}
}

void ScreencopyView::setPaintCursors(bool paintCursors) {
	if (paintCursors == this->mPaintCursors) return;
	this->mPaintCursors = paintCursors;
	if (this->completed && this->context) this->createContext();
	emit this->paintCursorsChanged();
}

void ScreencopyView::setLive(bool live) {
	if (live == this->mLive) return;

	this->mLive = live;
	if (!live) {
		this->mCaptureTimer.stop();
	} else if (this->context && this->shouldCapture()) {
		this->scheduleNextCapture();
	}

	emit this->liveChanged();
}

void ScreencopyView::setMaxFps(qreal maxFps) {
	if (maxFps < 0.0) maxFps = 0.0;
	if (qFuzzyCompare(1.0 + maxFps, 1.0 + this->mMaxFps)) return;
	this->mMaxFps = maxFps;
	this->mLastCaptureSlot = -1;
	if (this->mLive && this->context && this->shouldCapture()) {
		this->scheduleNextCapture();
	}
	emit this->maxFpsChanged();
}

bool ScreencopyView::shouldCapture() const {
	if (!this->isVisible()) return false;
	if (auto* win = this->window(); win && !win->isExposed()) return false;
	return true;
}

void ScreencopyView::scheduleNextCapture() {
	if (!this->mLive || !this->context || !this->shouldCapture()) return;
	if (this->mMaxFps <= 0.0) {
		this->context->captureFrame();
		return;
	}

	const auto minIntervalMs = std::max<qint64>(1, std::llround(1000.0 / this->mMaxFps));
	const auto nowMs = screencopyPhaseClockMs();
	const auto currentSlot = nowMs / minIntervalMs;
	if (this->mLastCaptureSlot < 0 || currentSlot > this->mLastCaptureSlot) {
		this->mCaptureTimer.stop();
		this->mLastCaptureSlot = currentSlot;
		this->context->captureFrame();
	} else if (!this->mCaptureTimer.isActive()) {
		// Phase-align sibling ScreencopyViews with the same maxFps onto a shared
		// monotonic grid so they capture and commit in the same compositor frame.
		const qint64 nextSlotMs = (this->mLastCaptureSlot + 1) * minIntervalMs;
		const auto waitMs = std::max<qint64>(1, nextSlotMs - nowMs);
		this->mCaptureTimer.start(static_cast<int>(waitMs));
	}
}

void ScreencopyView::attachWindow(QQuickWindow* win) {
	if (this->mConnectedWindow == win) return;

	if (this->mConnectedWindow) {
		QObject::disconnect(this->mConnectedWindow, nullptr, this, nullptr);
		this->mConnectedWindow->removeEventFilter(this);
	}

	this->mConnectedWindow = win;

	if (this->mConnectedWindow) {
		QObject::connect(
		    this->mConnectedWindow,
		    &QWindow::visibleChanged,
		    this,
		    &ScreencopyView::onVisibilityOrExposeChanged
		);
		QObject::connect(
		    this->mConnectedWindow,
		    &QWindow::visibilityChanged,
		    this,
		    &ScreencopyView::onVisibilityOrExposeChanged
		);
		this->mConnectedWindow->installEventFilter(this);
	}
}

void ScreencopyView::onVisibilityOrExposeChanged() {
	if (!this->shouldCapture()) {
		this->mCaptureTimer.stop();
		return;
	}

	if (!this->context) return;

	if (this->mLive) {
		this->scheduleNextCapture();
	} else if (!this->bHasContent) {
		this->context->captureFrame();
	}
}

bool ScreencopyView::eventFilter(QObject* watched, QEvent* event) {
	if (watched == this->mConnectedWindow && event->type() == QEvent::Expose) {
		QMetaObject::invokeMethod(
		    this,
		    &ScreencopyView::onVisibilityOrExposeChanged,
		    Qt::QueuedConnection
		);
	}
	return this->QQuickItem::eventFilter(watched, event);
}

void ScreencopyView::itemChange(ItemChange change, const ItemChangeData& value) {
	this->QQuickItem::itemChange(change, value);
	if (change == ItemVisibleHasChanged) {
		this->onVisibilityOrExposeChanged();
	} else if (change == ItemSceneChange) {
		this->attachWindow(value.window);
		this->onVisibilityOrExposeChanged();
	}
}

void ScreencopyView::createContext() {
	this->destroyContext(false);
	this->context = ScreencopyManager::createContext(this->mCaptureSource, this->mPaintCursors);

	if (!this->context) {
		qmlWarning(this) << "Capture source set to non captureable object.";
		return;
	}

	this->context->setParent(this);

	QObject::connect(
	    this->context,
	    &ScreencopyContext::stopped,
	    this,
	    &ScreencopyView::destroyContextWithUpdate
	);

	QObject::connect(
	    this->context,
	    &ScreencopyContext::frameCaptured,
	    this,
	    &ScreencopyView::onFrameCaptured
	);

	if (this->shouldCapture()) {
		if (this->mLive) {
			this->scheduleNextCapture();
		} else {
			this->context->captureFrame();
		}
	}
}

void ScreencopyView::destroyContext(bool update) {
	auto hadContext = this->context != nullptr;
	this->mCaptureTimer.stop();
	this->mLastCaptureSlot = -1;
	delete this->context;
	this->context = nullptr;
	this->bHasContent = false;
	this->bSourceSize = QSize();
	if (hadContext && update) this->update();
}

void ScreencopyView::captureFrame() {
	if (this->context) this->context->captureFrame();
	else qmlWarning(this) << "Cannot capture frame, as no recording context is ready.";
}

void ScreencopyView::onFrameCaptured() {
	this->mNeedsReschedule.store(true, std::memory_order_release);
	this->setFlag(QQuickItem::ItemHasContents);
	this->update();

	const auto& frontbuffer = this->context->swapchain().frontbuffer();

	auto size = frontbuffer->size();
	if (frontbuffer->transform.flipSize()) size.transpose();

	this->bSourceSize = size;
	this->bHasContent = true;
}

void ScreencopyView::componentComplete() {
	this->QQuickItem::componentComplete();

	auto* bufManager = buffer::WlBufferManager::instance();
	if (!bufManager->isReady()) {
		QObject::connect(
		    bufManager,
		    &buffer::WlBufferManager::ready,
		    this,
		    &ScreencopyView::onBuffersReady
		);

		bufManager->initWindow(this->window());
	} else {
		this->onBuffersReady();
	}
}

void ScreencopyView::onBuffersReady() {
	this->completed = true;
	if (this->mCaptureSource && !this->mStaticFrame) this->createContext();
}

QSGNode* ScreencopyView::updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData* /*unused*/) {
	if (this->mStaticFrame) {
		auto buf = this->mStaticFrame->buffer();
		if (!buf || !this->bHasContent) {
			delete oldNode;
			this->setFlag(QQuickItem::ItemHasContents, false);
			return nullptr;
		}

		auto* node = static_cast<buffer::WlBufferQSGDisplayNode*>(oldNode); // NOLINT
		if (!node) {
			node = new buffer::WlBufferQSGDisplayNode(this->window());
		}

		if (!node->syncBuffer(buf)) {
			delete node;
			node = nullptr;
		} else {
			node->setRect(this->boundingRect());
			node->setFiltering(QSGTexture::Linear); // NOLINT (misc-include-cleaner)
		}
		return node;
	}

	if (!this->context || !this->bHasContent) {
		delete oldNode;
		this->setFlag(QQuickItem::ItemHasContents, false);
		return nullptr;
	}

	auto* node = static_cast<buffer::WlBufferQSGDisplayNode*>(oldNode); // NOLINT

	if (!node) {
		node = new buffer::WlBufferQSGDisplayNode(this->window());
	}

	auto& swapchain = this->context->swapchain();
	if (!node->syncSwapchain(swapchain)) {
		delete node;
		node = nullptr;
	} else {
		node->setRect(this->boundingRect());
		node->setFiltering(QSGTexture::Linear); // NOLINT (misc-include-cleaner)
	}

	// updatePaintNode() runs on the scene graph render thread; always dispatch
	// Wayland screencopy protocol calls back to the GUI thread, and only when
	// a newly captured frame was consumed so redundant repaints don't spam events.
	if (this->mLive && this->mNeedsReschedule.exchange(false, std::memory_order_acq_rel)) {
		QMetaObject::invokeMethod(this, &ScreencopyView::scheduleNextCapture, Qt::QueuedConnection);
	}
	return node;
}

void ScreencopyView::updateImplicitSize() {
	auto size = this->bImplicitSize.value();
	this->setImplicitSize(size.width(), size.height());
}

} // namespace qs::wayland::screencopy
