#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <utility>

#include "aeronet/vector.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/thread-pool-task.hpp"
#endif

namespace aeronet {

struct HttpServerConfig;
class Router;

namespace internal {

struct PendingUpdates {
  PendingUpdates() noexcept = default;

  PendingUpdates(const PendingUpdates& other);
  PendingUpdates& operator=(const PendingUpdates& other);

  PendingUpdates(PendingUpdates&& other) noexcept;
  PendingUpdates& operator=(PendingUpdates&& other) noexcept;

  ~PendingUpdates() = default;

  // Takes the updates of 'queue' (one of the queues protected by the lock), clearing its flag.
  template <class Queue>
  [[nodiscard]] Queue take(Queue& queue, std::atomic<bool>& hasUpdates) {
    std::scoped_lock guard(lock);
    hasUpdates.store(false, std::memory_order_release);
    return std::exchange(queue, Queue{});
  }

  // Protected by lock since callers may post from other threads.
  mutable std::mutex lock;
  vector<std::function<void(HttpServerConfig&)>> config;
  vector<std::function<void(Router&)>> router;
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // The DeferredWork completed by background threads, whose coroutines are to resume. In their frames, kept until then.
  ThreadPoolTaskQueue asyncResumptions;
#endif

  std::atomic<bool> hasConfig{false};
  std::atomic<bool> hasRouter{false};
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  std::atomic<bool> hasAsyncResumptions{false};
#endif
  // Whether a router update was posted by another thread than the event loop since the last check of
  // SingleHttpServer::enterIdle(). Protected by lock.
  bool routerPostedByOtherThread{false};
};

}  // namespace internal
}  // namespace aeronet