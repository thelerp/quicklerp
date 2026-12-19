
#include "manager.hpp"
#include <cstdint>

#include <drm_fourcc.h>
#include <qdebug.h>
#include <qguiapplication.h>
#include <qimage.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qmatrix4x4.h>
#include <qnamespace.h>
#include <qquickwindow.h>
#include <qrect.h>
#include <qtenvironmentvariables.h>
#include <qtmetamacros.h>
#include <qtransform.h>
#include <qvectornd.h>
#include <qwindow.h>

#include "../../core/logcat.hpp"
#include "../../window/proxywindow.hpp"
#include "dmabuf.hpp"
#include "manager_p.hpp"
#include "qsg.hpp"
#include "shm.hpp"

namespace qs::wayland::buffer {

namespace {
QS_LOGGING_CATEGORY(logBuffer, "quickshell.wayland.buffer", QtWarningMsg);
}

void WlBufferRequest::DmaFormat::pushMod(uint64_t mod) {
	if (mod == DRM_FORMAT_MOD_INVALID) {
		this->implicit = true;
	} else {
		this->modifiers.push(mod);
	}
}

bool WlBufferRequest::DmaFormat::modsDefined() const {
	return this->implicit || !this->modifiers.isEmpty();
}

void WlBufferRequest::reset() { *this = WlBufferRequest(); }

QRect mapDisplayRectToBuffer(
    const QRect& displayRect,
    const QSize& bufSize,
    WlBufferTransform transform
) {
	if (!bufSize.isValid() || bufSize.isEmpty()) return {};

	const QSize displaySize = transform.flipSize() ? bufSize.transposed() : bufSize;
	const QRect bounds(QPoint(0, 0), displaySize);
	const QRect clamped = displayRect.isEmpty() ? bounds : displayRect.intersected(bounds);
	if (clamped.isEmpty()) return {};

	if (transform == WlBufferTransform::Normal0) return clamped;

	QTransform fwd;
	fwd.translate(displaySize.width() * 0.5, displaySize.height() * 0.5);
	if (transform.flip()) fwd.scale(-1.0, 1.0);
	if (const int deg = transform.degrees(); deg != 0) fwd.rotate(deg);
	fwd.translate(-bufSize.width() * 0.5, -bufSize.height() * 0.5);

	bool invertible = false;
	const QTransform inv = fwd.inverted(&invertible);
	if (!invertible) return QRect(QPoint(0, 0), bufSize);

	return inv.mapRect(QRectF(clamped)).toAlignedRect().intersected(QRect(QPoint(0, 0), bufSize));
}

QImage applyBufferTransform(const QImage& raw, WlBufferTransform transform) {
	if (raw.isNull() || transform == WlBufferTransform::Normal0) return raw;

	QImage out = raw;
	if (const int deg = transform.degrees(); deg != 0) {
		out = out.transformed(QTransform().rotate(deg));
	}
	if (transform.flip()) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
		out = out.flipped(Qt::Horizontal);
#else
		out = out.mirrored(true, false);
#endif
	}
	return out;
}

WlBuffer* WlBufferSwapchain::createBackbuffer(const WlBufferRequest& request, bool* newBuffer) {
	static const bool noReuse = qEnvironmentVariableIsSet("QS_NO_BUFFER_REUSE");
	auto& buffer = this->presentSecondBuffer ? this->buffer1 : this->buffer2;

	if (!buffer || !buffer->isCompatible(request) || noReuse) {
		buffer.reset(WlBufferManager::instance()->createBuffer(request));
		if (newBuffer) *newBuffer = true;
	}

	return buffer.get();
}

WlBufferManager::WlBufferManager(): p(new WlBufferManagerPrivate(this)) {}

WlBufferManager::~WlBufferManager() { delete this->p; }

WlBufferManager* WlBufferManager::instance() {
	static auto* instance = new WlBufferManager();
	return instance;
}

void WlBufferManager::initWindow(QQuickWindow* window) {
	if (window && window->isSceneGraphInitialized()) {
		this->p->renderWindow = window;
	}
	if (this->p->mRenderFormatsReady) return;
	qCDebug(logBuffer) << "Initializing buffer manager";

	static bool initWaiting = false;
	if (!window || !window->isSceneGraphInitialized()) {
		if (initWaiting) return;
		initWaiting = true;
		qCDebug(logBuffer) << "Waiting for scene graph to come online";
		ProxiedWindow::callOnScenegraphInit([this](QQuickWindow* w) { this->initWindow(w); });
		return;
	}

	this->p->renderWindow = window;
	qCDebug(logBuffer) << "Initializing render formats";
	auto success = this->p->dmabuf.initRenderFormats(window);

	if (!success) {
		qCWarning(
		    logBuffer
		) << "Render format initialization failed. All buffers will fall back to SHM.";
		this->p->mRenderFormatsFailed = true;
	}

	this->p->mRenderFormatsReady = true;
	if (this->p->mDmabufFormatsReady) emit this->ready();
}

QQuickWindow* WlBufferManager::renderWindow() const {
	if (this->p->renderWindow && this->p->renderWindow->isSceneGraphInitialized()) {
		return this->p->renderWindow;
	}

	for (auto* win: QGuiApplication::topLevelWindows()) {
		if (auto* quickWin = qobject_cast<QQuickWindow*>(win);
		    quickWin && quickWin->isSceneGraphInitialized())
		{
			this->p->renderWindow = quickWin;
			return quickWin;
		}
	}

	return nullptr;
}

bool WlBufferManager::isReady() const {
	return this->p->mDmabufFormatsReady && this->p->mRenderFormatsReady;
}

[[nodiscard]] WlBuffer* WlBufferManager::createBuffer(const WlBufferRequest& request) {
	static const bool dmabufDisabled = qEnvironmentVariableIsSet("QS_DISABLE_DMABUF");

	qCDebug(logBuffer).nospace() << "Creating buffer from request at " << request.width << 'x'
	                             << request.height;
	qCDebug(logBuffer).nospace() << "  Dmabuf requests on device " << request.dmabuf.device
	                             << " (disabled: " << dmabufDisabled << ')';

	for (const auto& format: request.dmabuf.formats) {
		qCDebug(logBuffer).nospace() << "    Format " << dmabuf::FourCCStr(format.format)
		                             << (format.modifiers.length() == 0 ? " (No modifiers specified)"
		                                                                : "");

		if (format.implicit) {
			qCDebug(logBuffer) << "      Implicit Modifier";
		}

		for (const auto& modifier: format.modifiers) {
			qCDebug(logBuffer) << "      Explicit Modifier" << dmabuf::FourCCModStr(modifier);
		}
	}

	qCDebug(logBuffer).nospace() << "  Shm requests";

	for (const auto& format: request.shm.formats) {
		qCDebug(logBuffer) << "    Format" << format;
	}

	if (request.width == 0 || request.height == 0) {
		qCWarning(logBuffer) << "Cannot create zero-sized buffer.";
		return nullptr;
	}

	if (!dmabufDisabled && !this->p->mRenderFormatsFailed) {
		if (auto* buf = this->p->dmabuf.createDmabuf(request)) return buf;
		qCWarning(logBuffer) << "DMA buffer creation failed, falling back to SHM.";
	}

	return shm::ShmbufManager::createShmbuf(request);
}

WlBufferManagerPrivate::WlBufferManagerPrivate(WlBufferManager* manager)
    : manager(manager)
    , dmabuf(this) {}

void WlBufferManagerPrivate::dmabufReady() {
	this->mDmabufFormatsReady = true;
	if (this->mRenderFormatsReady) emit this->manager->ready();
}

WlBufferQSGDisplayNode::WlBufferQSGDisplayNode(QQuickWindow* window): window(window) {}

bool WlBufferQSGDisplayNode::hasLiveTexture() const {
	return this->imageNode != nullptr && this->imageNode->texture() != nullptr;
}

void WlBufferQSGDisplayNode::clearImageNode() {
	if (!this->imageNode) return;
	this->removeChildNode(this->imageNode);
	delete this->imageNode;
	this->imageNode = nullptr;
	this->hasGeometry = false;
}

void WlBufferQSGDisplayNode::resetSlot(BufferSlot& slot) {
	if (slot.second && this->imageNode && this->imageNode->texture() == slot.second->texture()) {
		this->clearImageNode();
	}
	slot.first = nullptr;
	slot.second.reset();
}

bool WlBufferQSGDisplayNode::setImageTexture(QSGTexture* texture) {
	if (!texture) {
		this->clearImageNode();
		return false;
	}
	if (!this->imageNode) {
		this->imageNode = this->window->createImageNode();
		this->imageNode->setFiltering(this->filtering);
		this->appendChildNode(this->imageNode);
	}
	this->imageNode->setTexture(texture);
	return true;
}

void WlBufferQSGDisplayNode::setRect(const QRectF& rect) {
	if (!this->imageNode) return;
	const auto* buffer = (this->presentSecondBuffer ? this->buffer2 : this->buffer1).first;
	if (!buffer) return;

	const auto bufSize = buffer->size();
	if (this->hasGeometry && rect == this->lastRect && bufSize == this->lastBufferSize
	    && buffer->transform == this->lastTransform)
	{
		return;
	}

	auto matrix = QMatrix4x4();
	auto center = rect.center();
	auto centerX = static_cast<float>(center.x());
	auto centerY = static_cast<float>(center.y());
	matrix.translate(centerX, centerY);
	buffer->transform.apply(matrix);
	matrix.translate(-centerX, -centerY);

	auto viewRect = matrix.mapRect(rect);
	auto bufferSize = bufSize.toSizeF();

	bufferSize.scale(viewRect.width(), viewRect.height(), Qt::KeepAspectRatio);
	this->imageNode->setRect(
	    viewRect.x() + viewRect.width() / 2 - bufferSize.width() / 2,
	    viewRect.y() + viewRect.height() / 2 - bufferSize.height() / 2,
	    bufferSize.width(),
	    bufferSize.height()
	);

	this->setMatrix(matrix);
	this->lastRect = rect;
	this->lastBufferSize = bufSize;
	this->lastTransform = buffer->transform;
	this->hasGeometry = true;
}

void WlBufferQSGDisplayNode::setFiltering(QSGTexture::Filtering filtering) {
	if (this->filtering == filtering) return;
	this->filtering = filtering;
	if (this->imageNode) this->imageNode->setFiltering(filtering);
}

bool WlBufferQSGDisplayNode::syncSwapchain(const WlBufferSwapchain& swapchain) {
	auto invalidateActiveIfStale = [&]() {
		auto& active = this->presentSecondBuffer ? this->buffer2 : this->buffer1;
		auto* activeSwapBuf =
		    this->presentSecondBuffer ? swapchain.buffer2.get() : swapchain.buffer1.get();
		if (active.first != activeSwapBuf) {
			this->resetSlot(active);
		}
	};

	auto* buffer = swapchain.frontbuffer();
	if (!buffer) {
		invalidateActiveIfStale();
		return this->hasLiveTexture();
	}

	auto& texture = swapchain.presentSecondBuffer ? this->buffer2 : this->buffer1;

	if (swapchain.presentSecondBuffer == this->presentSecondBuffer && texture.first == buffer
	    && texture.second != nullptr)
	{
		return this->hasLiveTexture();
	}

	if (texture.first == buffer && texture.second != nullptr) {
		texture.second->sync(texture.first, this->window);
		auto* syncedTex = texture.second->texture();
		if (!syncedTex) {
			this->clearImageNode();
			texture.first = nullptr;
			texture.second.reset();
			invalidateActiveIfStale();
			return this->hasLiveTexture();
		}
		this->presentSecondBuffer = swapchain.presentSecondBuffer;
		return this->setImageTexture(syncedTex);
	}

	auto* created = buffer->createQsgTexture(this->window);
	auto* createdTex = created ? created->texture() : nullptr;
	if (!created || !createdTex) {
		delete created;
		this->resetSlot(texture);
		invalidateActiveIfStale();
		return this->hasLiveTexture();
	}

	// Update imageNode before replacing the slot so QSGImageNode never holds a dangling texture.
	this->presentSecondBuffer = swapchain.presentSecondBuffer;
	this->setImageTexture(createdTex);
	texture.first = buffer;
	texture.second.reset(created);
	return true;
}

bool WlBufferQSGDisplayNode::syncBuffer(const std::shared_ptr<WlBuffer>& buffer) {
	if (!buffer) {
		this->resetSlot(this->buffer1);
		this->resetSlot(this->buffer2);
		this->pinnedBuffer.reset();
		return false;
	}

	this->resetSlot(this->buffer2);
	this->presentSecondBuffer = false;

	if (this->buffer1.first == buffer.get() && this->buffer1.second != nullptr) {
		this->pinnedBuffer = buffer;
		return this->hasLiveTexture();
	}

	auto* created = buffer->createQsgTexture(this->window);
	auto* createdTex = created ? created->texture() : nullptr;
	if (!created || !createdTex) {
		delete created;
		this->resetSlot(this->buffer1);
		this->pinnedBuffer.reset();
		return false;
	}

	this->setImageTexture(createdTex);
	this->buffer1.first = buffer.get();
	this->buffer1.second.reset(created);
	this->pinnedBuffer = buffer;
	return true;
}

} // namespace qs::wayland::buffer
