#pragma once

#include <memory>

#include <qcontainerfwd.h>
#include <qquickwindow.h>
#include <qrect.h>
#include <qsgimagenode.h>
#include <qsgnode.h>
#include <qsgtexture.h>
#include <qsize.h>
#include <qvectornd.h>

#include "manager.hpp"

namespace qs::wayland::buffer {

// Interact only from QSG thread.
class WlBufferQSGTexture {
public:
	virtual ~WlBufferQSGTexture() = default;
	Q_DISABLE_COPY_MOVE(WlBufferQSGTexture);

	[[nodiscard]] virtual QSGTexture* texture() const = 0;
	virtual void sync(const WlBuffer* /*buffer*/, QQuickWindow* /*window*/) {}

protected:
	WlBufferQSGTexture() = default;
};

// Interact only from QSG thread.
class WlBufferQSGDisplayNode: public QSGTransformNode {
public:
	explicit WlBufferQSGDisplayNode(QQuickWindow* window);

	bool syncSwapchain(const WlBufferSwapchain& swapchain);
	bool syncBuffer(const std::shared_ptr<WlBuffer>& buffer);
	void setRect(const QRectF& rect);
	void setFiltering(QSGTexture::Filtering filtering);

private:
	using BufferSlot = QPair<WlBuffer*, std::unique_ptr<WlBufferQSGTexture>>;

	[[nodiscard]] bool hasLiveTexture() const;
	void clearImageNode();
	void resetSlot(BufferSlot& slot);
	bool setImageTexture(QSGTexture* texture);

	QQuickWindow* window;
	QSGImageNode* imageNode = nullptr;
	QSGTexture::Filtering filtering = QSGTexture::Nearest;
	QRectF lastRect;
	QSize lastBufferSize;
	WlBufferTransform lastTransform;
	bool hasGeometry = false;
	BufferSlot buffer1;
	BufferSlot buffer2;
	std::shared_ptr<WlBuffer> pinnedBuffer;
	bool presentSecondBuffer = false;
};

} // namespace qs::wayland::buffer
