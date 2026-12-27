#pragma once

#include <coroutine>
#include <cstdint>

#include "aeronet/native-handle.hpp"
#include "aeronet/thread-pool-task.hpp"

namespace aeronet {

struct DeferredWork;

// Posts the resumption of a suspended coroutine to the event loop running it, from any thread: the deferred work of a
// request copies it on the event loop thread, then uses it from its background thread once complete.
struct AsyncResumePoster {
  // Cannot fail: the coroutine would never be resumed. The coroutine may destroy the work before it returns.
  void (*pPost)(DeferredWork& work) noexcept = nullptr;
  // The server context of the connection (any state in tests).
  void* pContext{nullptr};
  NativeHandle connectionFd{kInvalidHandle};
  uint32_t connectionGeneration{0};
};

// The deferred work of a suspended coroutine, in its frame: queued in the thread pool, then, once complete, in the
// resumptions of the event loop of the coroutine, without any allocation.
struct DeferredWork : ThreadPoolTask {
  AsyncResumePoster resumePoster;
  std::coroutine_handle<> handle;
};

}  // namespace aeronet
