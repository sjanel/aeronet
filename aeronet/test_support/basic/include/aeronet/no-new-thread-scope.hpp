#pragma once

#ifdef AERONET_LINUX
#include <gtest/gtest.h>
#include <pthread.h>
#include <sys/resource.h>

#include <cerrno>
#include <cstring>

namespace aeronet::test {

// While alive, this process cannot start any new thread (unless privileged): its soft RLIMIT_NPROC is 0. The hard limit
// is kept, so the soft one can be restored - lowering the hard limit is irreversible.
// Use it in the test process, not in a forked child: ThreadSanitizer cannot start a thread in a child forked while
// another thread was alive - it aborts instead of failing. ThreadSanitizer also starts its background thread along with
// the second thread of the process: start a thread before, so that it is not under the limit.
class NoNewThreadScope {
 public:
  NoNewThreadScope() {
    if (::getrlimit(RLIMIT_NPROC, &_saved) == 0) {
      const rlimit noNewThread{0, _saved.rlim_max};
      _active = ::setrlimit(RLIMIT_NPROC, &noNewThread) == 0;
    }
  }

  NoNewThreadScope(const NoNewThreadScope&) = delete;
  NoNewThreadScope(NoNewThreadScope&&) = delete;
  NoNewThreadScope& operator=(const NoNewThreadScope&) = delete;
  NoNewThreadScope& operator=(NoNewThreadScope&&) = delete;

  ~NoNewThreadScope() {
    if (_active && ::setrlimit(RLIMIT_NPROC, &_saved) != 0) {
      ADD_FAILURE() << "cannot restore RLIMIT_NPROC: " << std::strerror(errno);
    }
  }

  // Whether the limit is set. It does not apply to a privileged user: check CanStartThread() as well.
  [[nodiscard]] bool active() const noexcept { return _active; }

 private:
  rlimit _saved{};
  bool _active{false};
};

// Whether a thread can be started right now, without the exception of std::thread.
inline bool CanStartThread() {
  pthread_t thread{};
  if (::pthread_create(&thread, nullptr, [](void*) -> void* { return nullptr; }, nullptr) != 0) {
    return false;
  }
  ::pthread_join(thread, nullptr);
  return true;
}

}  // namespace aeronet::test
#endif
