#include "aeronet/timer-fd.hpp"

#ifdef AERONET_LINUX
#include <sys/timerfd.h>
#include <unistd.h>
#elifdef AERONET_MACOS
#include <sys/event.h>
#include <sys/time.h>
#include <sys/types.h>

#include <cerrno>
#endif

#include <cstdint>
#include <ctime>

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
  // One read takes all the expirations accumulated and resets the counter.
  std::uint64_t expirations;
  if (::read(fd(), &expirations, sizeof(expirations)) == -1) {
    const auto err = LastSystemError();
    if (err != error::kWouldBlock) {
      log::error("TimerFd drain failed err={}: {}", err, SystemErrorMessage(err));
    }
  }
}

// ---- macOS: kqueue with an EVFILT_TIMER ----
#elifdef AERONET_MACOS

namespace {
constexpr uintptr_t kTimerIdent = 1;  // the only timer of its kqueue
}  // namespace

// Disabled by default: no timer is registered. A kqueue descriptor is always close-on-exec.
TimerFd::TimerFd() : _timer(::kqueue()) {
  if (!_timer) {
    ThrowSystemError("Unable to create a new TimerFd");
  }
  log::debug("TimerFd kqueue fd # {} opened", fd());
}

void TimerFd::armPeriodic(SysDuration interval) const {
  struct kevent change;
  if (interval <= SysDuration::zero()) {
    EV_SET(&change, kTimerIdent, EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);
  } else {
    // Adding a timer already registered replaces its interval, and restarts it.
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count();
    EV_SET(&change, kTimerIdent, EVFILT_TIMER, EV_ADD, NOTE_NSECONDS, static_cast<intptr_t>(ns), nullptr);
  }
  // ENOENT: the timer to disable was not armed.
  if (::kevent(fd(), &change, 1, nullptr, 0, nullptr) == -1 && LastSystemError() != ENOENT) {
    const NativeHandle timerFd = fd();
    ThrowSystemError("kevent EVFILT_TIMER failed (fd # {})", timerFd);
  }
}

void TimerFd::drain() const {
  // One event takes all the expirations accumulated: the filter clears its state once retrieved.
  struct kevent expirations;
  static constexpr timespec kNoWait{};
  if (::kevent(fd(), nullptr, 0, &expirations, 1, &kNoWait) == -1) {
    const auto err = LastSystemError();
    log::error("TimerFd drain failed err={}: {}", err, SystemErrorMessage(err));
  }
}

// ---- Windows: EventFd that is never signaled ----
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
