#pragma once

#ifdef AERONET_LINUX
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <ctime>
#else
#include <thread>
#endif

#include <string>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/timestring.hpp"

// Include it in a single source of a test executable, as sys-test-support.hpp: it defines clock_gettime() and time().

namespace aeronet::test {

#ifdef AERONET_LINUX
// What the wall and monotonic clocks of the process are ahead of those of the kernel.
inline std::atomic<int64_t> g_clock_offset_ns{0};
#endif

// Makes time pass at once for the code reading a clock (std::chrono, std::time), in all the threads of the process,
// until it is destroyed. It sleeps instead where the clocks are not overridden (only Linux does).
// The kernel does not see it: the waits in progress are not shortened, and a timed wait of a condition variable or of a
// future (an absolute deadline) is longer by the time skipped.
class TimeSkip {
 public:
  TimeSkip() noexcept = default;

  TimeSkip(const TimeSkip&) = delete;
  TimeSkip(TimeSkip&&) = delete;
  TimeSkip& operator=(const TimeSkip&) = delete;
  TimeSkip& operator=(TimeSkip&&) = delete;

  ~TimeSkip() {
#ifdef AERONET_LINUX
    g_clock_offset_ns.store(0, std::memory_order_relaxed);
#endif
  }

  // The clocks advance by 'duration' at least.
  static void Advance(std::chrono::nanoseconds duration) {
#ifdef AERONET_LINUX
    g_clock_offset_ns.fetch_add(duration.count(), std::memory_order_relaxed);
#else
    std::this_thread::sleep_for(duration);
#endif
  }

  // The clocks advance to 50 ms after the start of the next second of the wall clock, returned as an HTTP date (RFC
  // 7231 IMF-fixdate).
  static std::string AdvanceIntoNextSecond() {
    const SysTimePoint now = SysClock::now();
    const SysTimePoint target = std::chrono::floor<std::chrono::seconds>(now) + std::chrono::milliseconds{1050};
    Advance(target - now);
    std::string date(RFC7231DateStrLen, '\0');
    TimeToStringRFC7231(target, date.data());
    return date;
  }
};

}  // namespace aeronet::test

#ifdef AERONET_LINUX
// NOLINTBEGIN(misc-definitions-in-headers): interposers, defined once per test binary
extern "C" int clock_gettime(clockid_t clockId, struct timespec* pTime) {
  static constexpr int64_t kNanosecondsPerSecond = 1000000000;
  const auto ret = static_cast<int>(::syscall(SYS_clock_gettime, clockId, pTime));
  if (ret == 0 && (clockId == CLOCK_REALTIME || clockId == CLOCK_MONOTONIC || clockId == CLOCK_REALTIME_COARSE ||
                   clockId == CLOCK_MONOTONIC_COARSE)) {
    const int64_t nanoseconds = pTime->tv_nsec + aeronet::test::g_clock_offset_ns.load(std::memory_order_relaxed);
    pTime->tv_sec += nanoseconds / kNanosecondsPerSecond;
    pTime->tv_nsec = nanoseconds % kNanosecondsPerSecond;
  }
  return ret;
}

extern "C" time_t time(time_t* pTime) {
  struct timespec now{};
  clock_gettime(CLOCK_REALTIME, &now);
  if (pTime != nullptr) {
    *pTime = now.tv_sec;
  }
  return now.tv_sec;
}
// NOLINTEND(misc-definitions-in-headers)
#endif
