#pragma once

#include <qpointer.h>

#include "dmabuf.hpp"
#include "manager.hpp"

namespace qs::wayland::buffer {

class WlBufferManagerPrivate {
public:
	explicit WlBufferManagerPrivate(WlBufferManager* manager);

	void dmabufReady();

	WlBufferManager* manager;
	dmabuf::LinuxDmabufManager dmabuf;
	QPointer<QQuickWindow> renderWindow;

	bool mDmabufFormatsReady = false;
	bool mRenderFormatsReady = false;
	bool mRenderFormatsFailed = false;
};

} // namespace qs::wayland::buffer
