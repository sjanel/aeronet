#pragma once

#ifdef AERONET_LINUX
#include "aeronet/base-fd.hpp"
#else
#include "aeronet/event-fd.hpp"
#endif
#include "aeronet/native-handle.hpp"
#include "aeronet/timedef.hpp"

namespace aeronet {

// RAII wrapper around a periodic timer.
// Linux  : timerfd (non-blocking, close-on-exec)
// Others : an EventFd that is never signaled, so that the event loop has a handle to watch: the timer never fires, and
//          its owner relies on the poll timeout of the event loop.
class TimerFd {
 public:
  // Create a disabled timer.
  TimerFd();

  // Arm a periodic timer. A non-positive interval disables the timer.
  void armPeriodic(SysDuration interval) const;

  // Drain expirations (non-blocking). Safe to call even if the timer has not fired.
  void drain() const;

  [[nodiscard]] NativeHandle fd() const noexcept { return _timer.fd(); }

 private:
#ifdef AERONET_LINUX
  BaseFd _timer;
#else
  EventFd _timer;
#endif
};

}  // namespace aeronet
