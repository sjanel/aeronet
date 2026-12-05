#pragma once

#include <cstdint>
#include <limits>

#include "aeronet/chrono-lite.hpp"

namespace aeronet {

// Configuration of the threads running the deferred work of the async handlers (HttpRequestView::deferWork()). They are
// started on demand, and stop once idle: a server that never defers work has no thread.
struct ThreadPoolConfig {
  // Throws std::invalid_argument if it is not valid.
  void validate() const;

  bool operator==(const ThreadPoolConfig&) const noexcept = default;

  // Time a thread waits for work before it stops. std::chrono::milliseconds::max() keeps the idle threads.
  // Default: 10 s.
  std::chrono::milliseconds idleThreadTimeout{std::chrono::seconds{10}};

  // Tasks that may wait for a thread, all the threads being busy. Beyond, the work is rejected: co_await deferWork()
  // throws std::system_error (std::errc::resource_unavailable_try_again). 0 only accepts work that a thread can start
  // right away. std::numeric_limits<uint32_t>::max() means no limit (the default).
  uint32_t maxQueuedTasks{std::numeric_limits<uint32_t>::max()};

  // Most threads running at once, for all the event loops of a MultiHttpServer. Must be positive. Default: 512.
  uint16_t maxThreads{512};
};

}  // namespace aeronet
