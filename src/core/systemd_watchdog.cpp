#include "systemd_watchdog.hpp"
#include <algorithm>
#include <cstring>

#include <qbytearray.h>
#include <qcoreapplication.h>
#include <qtenvironmentvariables.h>
#include <qtimer.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace qs::core {

namespace {

bool pidAllowedBySystemd() {
	const QByteArray pidEnv = qgetenv("WATCHDOG_PID");
	if (pidEnv.isEmpty()) return true;
	bool ok = false;
	const qint64 wantPid = pidEnv.toLongLong(&ok);
	return !ok || wantPid <= 0 || wantPid == static_cast<qint64>(::getpid());
}

void sendSdNotify(const QByteArray& socketPath, const char* state) {
	if (socketPath.isEmpty() || !state || !*state) return;

	sockaddr_un addr {};
	addr.sun_family = AF_UNIX;
	const bool isAbstract = socketPath.startsWith('@');
	const qsizetype maxLen = static_cast<qsizetype>(sizeof(addr.sun_path)) - (isAbstract ? 0 : 1);
	if (socketPath.size() > maxLen) return;

	socklen_t addrLen = 0;
	if (isAbstract) {
		addr.sun_path[0] = '\0';
		std::memcpy(
		    addr.sun_path + 1,
		    socketPath.constData() + 1,
		    static_cast<size_t>(socketPath.size() - 1)
		);
		addrLen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + socketPath.size());
	} else {
		std::memcpy(addr.sun_path, socketPath.constData(), static_cast<size_t>(socketPath.size()));
		addr.sun_path[socketPath.size()] = '\0';
		addrLen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + socketPath.size() + 1);
	}

	const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return;

	::sendto(
	    fd,
	    state,
	    std::strlen(state),
	    MSG_NOSIGNAL,
	    reinterpret_cast<const sockaddr*>(&addr),
	    addrLen
	);
	::close(fd);
}

} // namespace

void notifySystemdReadyAndStartWatchdog() {
	static bool started = false;
	if (started) return;
	started = true;

	const QByteArray socketPath = qgetenv("NOTIFY_SOCKET");
	if (socketPath.isEmpty() || !pidAllowedBySystemd()) return;

	sendSdNotify(socketPath, "READY=1");

	const QByteArray wdEnv = qgetenv("WATCHDOG_USEC");
	bool ok = false;
	const qint64 wdUsec = wdEnv.toLongLong(&ok);
	if (!ok || wdUsec <= 0) return;

	const int intervalMs = static_cast<int>(std::clamp<qint64>(wdUsec / 2000, 1000, 30000));
	auto* timer = new QTimer(QCoreApplication::instance());
	timer->setInterval(intervalMs);
	QObject::connect(timer, &QTimer::timeout, timer, [socketPath]() {
		sendSdNotify(socketPath, "WATCHDOG=1");
	});
	timer->start();
}

} // namespace qs::core
