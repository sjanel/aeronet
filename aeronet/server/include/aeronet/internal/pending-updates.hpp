#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <coroutine>

#include "aeronet/native-handle.hpp"
#endif

#include "aeronet/vector.hpp"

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
    Queue updates;
    std::scoped_lock guard(lock);
    updates.swap(queue);
    hasUpdates.store(false, std::memory_order_release);
    return updates;
  }

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Async callback posted from background threads to resume coroutines.
  struct AsyncCallback {
    NativeHandle connectionFd;  // connection fd for O(1) hash map lookup
    uint32_t connectionGeneration;
    std::coroutine_handle<> handle;
  };
#endif

  // Protected by lock since callers may post from other threads.
  mutable std::mutex lock;
  vector<std::function<void(HttpServerConfig&)>> config;
  vector<std::function<void(Router&)>> router;
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  vector<AsyncCallback> asyncCallbacks;
#endif

  std::atomic<bool> hasConfig{false};
  std::atomic<bool> hasRouter{false};
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  std::atomic<bool> hasAsyncCallbacks{false};
#endif
  // Whether a router update was posted by another thread than the event loop since the last check of
  // SingleHttpServer::enterIdle(). Protected by lock.
  bool routerPostedByOtherThread{false};
};

}  // namespace internal
}  // namespace aeronet