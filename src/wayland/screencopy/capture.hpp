#pragma once

#include <memory>

#include <qcolor.h>
#include <qlist.h>
#include <qobject.h>
#include <qpointer.h>
#include <qqmlintegration.h>
#include <qrect.h>
#include <qsize.h>
#include <qstring.h>
#include <qtimer.h>
#include <qtmetamacros.h>

#include "../buffer/manager.hpp"
#include "manager.hpp"

namespace qs::wayland::screencopy {

///! Holds a single captured frame in GPU or SHM memory for zero-copy display and off-thread export.
class ScreencopyFrame: public QObject {
	Q_OBJECT;
	QML_ELEMENT;
	QML_UNCREATABLE("ScreencopyFrame instances are created by ScreencopyCapture.");
	// clang-format off
	Q_PROPERTY(bool valid READ valid NOTIFY validChanged);
	Q_PROPERTY(QSize sourceSize READ sourceSize NOTIFY validChanged);
	// clang-format on

public:
	explicit ScreencopyFrame(std::shared_ptr<buffer::WlBuffer> buffer, QObject* parent = nullptr);
	~ScreencopyFrame() override = default;

	[[nodiscard]] bool valid() const { return this->mBuffer != nullptr; }
	[[nodiscard]] QSize sourceSize() const;
	[[nodiscard]] std::shared_ptr<buffer::WlBuffer> buffer() const { return this->mBuffer; }

	/// Crops (in upright display pixel coordinates; empty rect = full frame), encodes PNG on a
	/// worker thread, and atomically writes to `path`. Emits `saved(path, ok, error)`.
	Q_INVOKABLE void
	saveToFile(const QString& path, const QRect& cropRect = QRect(), int compression = 1);

	/// Samples a single pixel at upright display pixel coordinates `(x, y)`.
	/// Emits `pixelSampled(x, y, color, ok)`.
	Q_INVOKABLE void samplePixel(int x, int y);

	/// Releases the underlying GPU/SHM buffer immediately. Any in-flight save/sample keeps its own
	/// shared reference until pixel readback completes.
	Q_INVOKABLE void release();

signals:
	void validChanged();
	void released();
	void saved(const QString& path, bool ok, const QString& error);
	void pixelSampled(int x, int y, const QColor& color, bool ok);

private:
	std::shared_ptr<buffer::WlBuffer> mBuffer;
};

///! Captures one-shot frames from monitors or toplevel windows before any overlay is shown.
class ScreencopyCapture: public QObject {
	Q_OBJECT;
	QML_ELEMENT;
	// clang-format off
	Q_PROPERTY(bool busy READ busy NOTIFY busyChanged);
	Q_PROPERTY(int timeoutMs READ timeoutMs WRITE setTimeoutMs NOTIFY timeoutMsChanged);
	// clang-format on

public:
	explicit ScreencopyCapture(QObject* parent = nullptr);
	~ScreencopyCapture() override;

	[[nodiscard]] bool busy() const { return !this->mJobs.isEmpty(); }
	[[nodiscard]] int timeoutMs() const { return this->mTimeoutMs; }
	void setTimeoutMs(int ms);

	/// Starts a one-shot capture of `source` (Quickshell.ShellScreen or Quickshell.Wayland.Toplevel).
	/// Emits `captured(frame, tag)` on success or `failed(error, tag)` on error/timeout.
	Q_INVOKABLE void
	capture(QObject* source, bool paintCursor = false, const QString& tag = QString());

	/// Cancels all in-flight captures without emitting `failed`.
	Q_INVOKABLE void cancel();

signals:
	void busyChanged();
	void timeoutMsChanged();
	void captured(qs::wayland::screencopy::ScreencopyFrame* frame, const QString& tag);
	void failed(const QString& error, const QString& tag);

private:
	struct CaptureJob {
		QPointer<QObject> source;
		bool paintCursor = false;
		QString tag;
		QPointer<ScreencopyContext> context;
		QTimer* timer = nullptr;
	};

	void startJobContext(CaptureJob* job);
	void finishJob(CaptureJob* job);
	void onBuffersReady();

	QList<CaptureJob*> mJobs;
	int mTimeoutMs = 4000;
	bool mWaitingForBuffers = false;
};

} // namespace qs::wayland::screencopy
