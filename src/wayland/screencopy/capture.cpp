#include "capture.hpp"
#include <algorithm>
#include <functional>
#include <memory>
#include <utility>

#include <qcolor.h>
#include <qdir.h>
#include <qfileinfo.h>
#include <qimage.h>
#include <qimagewriter.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qmetaobject.h>
#include <qobject.h>
#include <qpointer.h>
#include <qquickwindow.h>
#include <qrect.h>
#include <qrunnable.h>
#include <qsavefile.h>
#include <qsize.h>
#include <qstring.h>
#include <qthreadpool.h>
#include <qtimer.h>

#include "../../core/logcat.hpp"
#include "../buffer/manager.hpp"
#include "manager.hpp"

namespace qs::wayland::screencopy {

namespace {
QS_LOGGING_CATEGORY(logCapture, "quickshell.wayland.screencopy.capture", QtWarningMsg);

void readBufferAsync(
    const std::shared_ptr<buffer::WlBuffer>& buf,
    const QRect& cropRect,
    std::function<void(QImage, QString)> onReady
) {
	if (!buf) {
		onReady(QImage(), QStringLiteral("Captured frame is no longer valid"));
		return;
	}

	if (!buf->needsRenderThreadForRead()) {
		QThreadPool::globalInstance()->start([buf, cropRect, onReady = std::move(onReady)]() mutable {
			QImage img = buf->readImage(cropRect);
			QString err = img.isNull() ? QStringLiteral("Failed to read SHM frame") : QString();
			onReady(std::move(img), std::move(err));
		});
		return;
	}

	auto* win = buffer::WlBufferManager::instance()->renderWindow();
	if (!win) {
		onReady(QImage(), QStringLiteral("No initialized render window available for GPU readback"));
		return;
	}

	win->scheduleRenderJob(
	    QRunnable::create([buf, cropRect, onReady = std::move(onReady)]() mutable {
		    QImage img = buf->readImage(cropRect);
		    QString err = img.isNull() ? QStringLiteral("GPU pixel readback failed") : QString();
		    onReady(std::move(img), std::move(err));
	    }),
	    QQuickWindow::NoStage
	);
}

} // namespace

ScreencopyFrame::ScreencopyFrame(std::shared_ptr<buffer::WlBuffer> buffer, QObject* parent)
    : QObject(parent)
    , mBuffer(std::move(buffer)) {}

QSize ScreencopyFrame::sourceSize() const {
	if (!this->mBuffer) return {};
	auto sz = this->mBuffer->size();
	if (this->mBuffer->transform.flipSize()) sz.transpose();
	return sz;
}

void ScreencopyFrame::release() {
	if (!this->mBuffer) return;
	this->mBuffer.reset();
	emit this->validChanged();
	emit this->released();
}

void ScreencopyFrame::saveToFile(const QString& path, const QRect& cropRect, int compression) {
	QPointer<ScreencopyFrame> self(this);
	auto buf = this->mBuffer;
	const int level = std::clamp(compression, 0, 9);

	auto notify = [self, path](bool ok, const QString& error) {
		if (!self) return;
		QMetaObject::invokeMethod(
		    self,
		    [self, path, ok, error]() {
			    if (self) emit self->saved(path, ok, error);
		    },
		    Qt::QueuedConnection
		);
	};

	if (path.isEmpty()) {
		notify(false, QStringLiteral("Empty output path"));
		return;
	}

	readBufferAsync(
	    buf,
	    cropRect,
	    [path, level, notify = std::move(notify)](QImage img, QString err) {
		    if (img.isNull()) {
			    notify(false, err.isEmpty() ? QStringLiteral("Empty image") : err);
			    return;
		    }

		    QThreadPool::globalInstance()->start([path,
				                                      level,
				                                      img = std::move(img),
				                                      notify = std::move(notify)]() {
			    const QFileInfo fi(path);
			    if (!fi.dir().exists() && !QDir().mkpath(fi.dir().absolutePath())) {
				    notify(false, QStringLiteral("Could not create directory: ") + fi.dir().absolutePath());
				    return;
			    }

			    QSaveFile out(path);
			    if (!out.open(QIODevice::WriteOnly)) {
				    notify(false, QStringLiteral("Could not open output file: ") + out.errorString());
				    return;
			    }

			    // Convert opaque RGBX8888 -> RGB888 on the worker thread so PNG writes 3 channels
			    // instead of 4 (smaller files and faster zlib compression).
			    const QImage toWrite = (img.format() == QImage::Format_RGBX8888)
					                         ? img.convertedTo(QImage::Format_RGB888)
					                         : img;

			    QImageWriter writer(&out, "png");
			    // Qt's PNG handler scales compression 0..100 onto zlib levels 0..9.
			    writer.setCompression(level == 0 ? 0 : std::clamp(level * 11, 10, 100));
			    if (!writer.write(toWrite)) {
				    out.cancelWriting();
				    notify(false, QStringLiteral("PNG encode failed: ") + writer.errorString());
				    return;
			    }

			    if (!out.commit()) {
				    notify(false, QStringLiteral("Could not commit output file: ") + out.errorString());
				    return;
			    }

			    notify(true, QString());
		    });
	    }
	);
}

void ScreencopyFrame::samplePixel(int x, int y) {
	QPointer<ScreencopyFrame> self(this);
	auto buf = this->mBuffer;

	auto notify = [self, x, y](const QColor& color, bool ok) {
		if (!self) return;
		QMetaObject::invokeMethod(
		    self,
		    [self, x, y, color, ok]() {
			    if (self) emit self->pixelSampled(x, y, color, ok);
		    },
		    Qt::QueuedConnection
		);
	};

	readBufferAsync(
	    buf,
	    QRect(x, y, 1, 1),
	    [notify = std::move(notify)](QImage img, QString /*err*/) {
		    if (img.isNull() || img.width() < 1 || img.height() < 1) {
			    notify(QColor(), false);
			    return;
		    }
		    notify(img.pixelColor(0, 0), true);
	    }
	);
}

ScreencopyCapture::ScreencopyCapture(QObject* parent): QObject(parent) {}

ScreencopyCapture::~ScreencopyCapture() { this->cancel(); }

void ScreencopyCapture::setTimeoutMs(int ms) {
	const int clamped = std::max(500, ms);
	if (clamped == this->mTimeoutMs) return;
	this->mTimeoutMs = clamped;
	emit this->timeoutMsChanged();
}

void ScreencopyCapture::cancel() {
	if (this->mJobs.isEmpty()) return;
	const auto jobs = std::exchange(this->mJobs, {});
	for (auto* job: jobs) {
		if (job->timer) {
			job->timer->stop();
			job->timer->deleteLater();
		}
		if (job->context) {
			QObject::disconnect(job->context, nullptr, this, nullptr);
			delete job->context;
		}
		delete job;
	}
	emit this->busyChanged();
}

void ScreencopyCapture::capture(QObject* source, bool paintCursor, const QString& tag) {
	if (!source) {
		emit this->failed(QStringLiteral("No capture source provided"), tag);
		return;
	}

	const bool wasBusy = this->busy();
	auto* job = new CaptureJob();
	job->source = source;
	job->paintCursor = paintCursor;
	job->tag = tag;
	job->timer = new QTimer(this);
	job->timer->setSingleShot(true);
	QObject::connect(job->timer, &QTimer::timeout, this, [this, job]() {
		const QString failedTag = job->tag;
		qCWarning(logCapture) << "Screencopy capture timed out for tag" << failedTag;
		this->finishJob(job);
		emit this->failed(QStringLiteral("Screen capture timed out"), failedTag);
	});

	this->mJobs.append(job);
	if (!wasBusy) emit this->busyChanged();

	job->timer->start(this->mTimeoutMs);

	auto* bufManager = buffer::WlBufferManager::instance();
	if (!bufManager->isReady()) {
		if (!this->mWaitingForBuffers) {
			this->mWaitingForBuffers = true;
			QObject::connect(
			    bufManager,
			    &buffer::WlBufferManager::ready,
			    this,
			    &ScreencopyCapture::onBuffersReady,
			    Qt::SingleShotConnection
			);
			bufManager->initWindow(bufManager->renderWindow());
		}
		return;
	}

	this->startJobContext(job);
}

void ScreencopyCapture::onBuffersReady() {
	this->mWaitingForBuffers = false;
	const auto pending = this->mJobs;
	for (auto* job: pending) {
		if (this->mJobs.contains(job) && !job->context) {
			this->startJobContext(job);
		}
	}
}

void ScreencopyCapture::startJobContext(CaptureJob* job) {
	if (!job->source) {
		const QString failedTag = job->tag;
		this->finishJob(job);
		emit this->failed(QStringLiteral("Capture source was destroyed"), failedTag);
		return;
	}

	auto* ctx = ScreencopyManager::createContext(job->source, job->paintCursor);
	if (!ctx) {
		const QString failedTag = job->tag;
		this->finishJob(job);
		emit this->failed(QStringLiteral("Capture source is not supported by compositor"), failedTag);
		return;
	}

	ctx->setParent(this);
	job->context = ctx;

	QObject::connect(ctx, &ScreencopyContext::frameCaptured, this, [this, job]() {
		auto buf = job->context ? job->context->swapchain().frontbufferShared() : nullptr;
		const QString doneTag = job->tag;
		this->finishJob(job);
		if (!buf) {
			emit this->failed(QStringLiteral("Compositor delivered an empty frame"), doneTag);
			return;
		}
		auto* frame = new ScreencopyFrame(std::move(buf), this);
		emit this->captured(frame, doneTag);
	});

	QObject::connect(ctx, &ScreencopyContext::stopped, this, [this, job]() {
		const QString failedTag = job->tag;
		this->finishJob(job);
		emit this->failed(QStringLiteral("Compositor stopped screencopy session"), failedTag);
	});

	ctx->captureFrame();
}

void ScreencopyCapture::finishJob(CaptureJob* job) {
	if (!this->mJobs.removeOne(job)) return;
	if (job->timer) {
		job->timer->stop();
		job->timer->deleteLater();
	}
	if (job->context) {
		QObject::disconnect(job->context, nullptr, this, nullptr);
		job->context->deleteLater();
	}
	delete job;
	if (this->mJobs.isEmpty()) emit this->busyChanged();
}

} // namespace qs::wayland::screencopy
