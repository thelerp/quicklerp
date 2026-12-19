#pragma once

namespace qs::core {

/// Sends READY=1 to systemd ($NOTIFY_SOCKET) and starts a GUI-thread WATCHDOG=1
/// heartbeat timer if $WATCHDOG_USEC is set. Safe no-op outside systemd.
void notifySystemdReadyAndStartWatchdog();

} // namespace qs::core
