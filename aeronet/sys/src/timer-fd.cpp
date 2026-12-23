#include "aeronet/timer-fd.hpp"

#ifdef AERONET_LINUX
#include <sys/timerfd.h>
#include <unistd.h>
#endif

#include <cstdint>
#include <ctime>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/errno-throw.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/system-error-message.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/timedef.hpp"

namespace aeronet {

#ifdef AERONET_LINUX

namespace {
constexpr timespec ToTimespec(SysDuration dur) {
  using namespace std::chrono;
  if (dur <= SysDuration::zero()) {
    return {0, 0};
  }
  const auto ns = duration_cast<nanoseconds>(dur);
  const auto secs = duration_cast<seconds>(ns);
  const auto rem = ns - secs;
  return {static_cast<time_t>(secs.count()), static_cast<long>(rem.count())};
}
}  // namespace

// NOLINTNEXTLINE(misc-include-cleaner)
TimerFd::TimerFd() : _timer(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC)) {
  if (!_timer) {
    ThrowSystemError("Unable to create a new TimerFd");
  }
  log::debug("TimerFd fd # {} opened", fd());

  // Disabled by default.
  itimerspec spec{};  // NOLINT(misc-include-cleaner)
  (void)::timerfd_settime(fd(), 0, &spec, nullptr);
}

void TimerFd::armPeriodic(SysDuration interval) const {
  itimerspec spec{};  // NOLINT(misc-include-cleaner)
  // Always compute the timespec: non-positive durations map to {0,0} which disables the timer.
  const auto ts = ToTimespec(interval);
  spec.it_interval = ts;
  spec.it_value = ts;  // start after first interval

  if (::timerfd_settime(fd(), 0, &spec, nullptr) != 0) {
    const NativeHandle timerFd = fd();
    ThrowSystemError("timerfd_settime failed (fd # {})", timerFd);
  }
}

void TimerFd::drain() const {
  while (true) {
    std::uint64_t expirations = 0;
    const auto ret = ::read(fd(), &expirations, sizeof(expirations));
    if (std::cmp_equal(ret, sizeof(expirations))) {
      // Keep draining in case multiple expirations accumulated.
      continue;
    }
    if (ret == -1) {
      const auto err = LastSystemError();
      if (err != error::kWouldBlock) {
        log::error("TimerFd drain failed err={}: {}", err, SystemErrorMessage(err));
      }
    }

    // Short read should not happen; treat as drained.
    return;
  }
}

// ---- macOS, Windows: EventFd that is never signaled ----
#else

TimerFd::TimerFd() = default;

void TimerFd::armPeriodic(SysDuration interval) const {
  // Nothing to arm: the maintenance of the server is driven by the poll timeout of its event loop.
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(interval).count();
  log::debug("TimerFd armPeriodic interval={}ms (relying on poll timeout)", ms);
}

void TimerFd::drain() const { _timer.read(); }

#endif

}  // namespace aeronet
