#pragma once

#ifdef AERONET_POSIX
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>  // IWYU pragma: keep (F_DUPFD_CLOEXEC, with AERONET_WANT_SENDFILE_PREAD_OVERRIDES)
#include <netdb.h>  // IWYU pragma: keep (struct addrinfo)
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>  // IWYU pragma: keep (struct iovec)
#include <unistd.h>

#include "aeronet/decimal-writer.hpp"
#include "aeronet/ndigits.hpp"
#endif

// Auto-define AERONET_WANT_SYS_OVERRIDES on Linux. This guards all
// Linux-specific system call overrides (epoll, accept4, recvmsg, memfd, etc.)
// that are not available on macOS or Windows.
#ifndef AERONET_WANT_SYS_OVERRIDES
#ifdef AERONET_LINUX
#define AERONET_WANT_SYS_OVERRIDES 1
#else
#define AERONET_WANT_SYS_OVERRIDES 0
#endif
#endif

#if AERONET_WANT_SYS_OVERRIDES
#include <linux/memfd.h>
#include <sys/epoll.h>
#include <sys/statfs.h>  // IWYU pragma: keep (struct statfs)
#include <sys/syscall.h>

#include <thread>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/system-error-message.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_ENABLE_OPENSSL
#include <openssl/bio.h>
#include <openssl/ssl.h>
#endif

#ifdef AERONET_LINUX
#include <linux/errqueue.h>   // IWYU pragma: keep (struct sock_extended_err, SO_EE_ORIGIN_ZEROCOPY)
#include <linux/sock_diag.h>  // IWYU pragma: keep (SK_MEMINFO_SNDBUF)
#endif

#ifdef __GLIBC__
extern "C" void* __libc_malloc(size_t) noexcept;          // NOLINT(bugprone-reserved-identifier)
extern "C" void* __libc_realloc(void*, size_t) noexcept;  // NOLINT(bugprone-reserved-identifier)
extern "C" void* __libc_calloc(size_t, size_t) noexcept;  // NOLINT(bugprone-reserved-identifier)
#endif

namespace aeronet::test {
// Resolve a file descriptor back to the filesystem path it was opened with. Both the read/lseek/
// fstat overrides in file-sys-test-support.hpp and the pread/sendfile/fcntl overrides below key
// their action queues by path, so this single definition keeps them in agreement.
#ifdef AERONET_POSIX
inline std::optional<std::string> PathForFd(int fd) {
  static constexpr std::string_view kPathPrefix = "/proc/self/fd/";
  char linkBuf[kPathPrefix.size() + std::numeric_limits<int>::digits10 + 2];
  char* ptr = AppendFixed<kPathPrefix>(linkBuf);
  ptr = WriteInt(ptr, fd, ndigits(fd));
  *ptr = '\0';

  std::string pathBuf(512U, '\0');
  const auto len = ::readlink(linkBuf, pathBuf.data(), pathBuf.size());
  if (len <= 0) {
    return std::nullopt;
  }
  pathBuf.resize(static_cast<std::size_t>(len));
  return pathBuf;
}
#else
inline std::optional<std::string> PathForFd(int /*fd*/) { return std::nullopt; }
#endif
}  // namespace aeronet::test

#ifdef AERONET_POSIX
namespace aeronet::test {

// Allocation failure injection utilities used by sys tests. Tests can call
// `FailNextMalloc()` / `FailNextRealloc()` to cause the next N allocations
// to return ENOMEM. These helpers also provide portable resolver helpers to
// obtain the real `malloc`/`realloc` implementations via RTLD_NEXT when
// needed. Do NOT override `free` from here — that can break the dynamic
// loader and sanitizer internals.

// Use simple inline counters and atomic builtins to avoid C++ runtime
// initialization that can be unsafe when allocator hooks run during
// dynamic loader/sanitizer initialization.
inline int g_malloc_failure_counter = 0;
inline int g_realloc_failure_counter = 0;
// Optional: allow tests to skip a number of successful allocations before
// beginning to fail. This enables testing cases where the second (or Nth)
// allocation should fail while previous ones succeed.
inline int g_malloc_fail_after = 0;
inline int g_realloc_fail_after = 0;
// Optional: every realloc of at least this size fails until reset (0 disables it), the smaller ones succeeding.
inline size_t g_realloc_fail_min_size = 0;
// Same for malloc and calloc (nmemb * size bytes), reset by ResetToSysMalloc().
inline size_t g_malloc_fail_min_size = 0;
inline size_t g_calloc_fail_min_size = 0;
// Optional: every allocation of the thread that raises it fails until it lowers it, those of the others succeeding.
inline thread_local bool g_fail_thread_allocations = false;
// Optional: called before each malloc and calloc of the thread that sets it. It must not allocate.
inline thread_local void (*g_on_thread_allocation)() = nullptr;

__attribute__((no_sanitize("address"))) inline void FailNextMalloc(int count = 1) {
  // Backwards compatible: request `count` immediate failing allocations.
  __atomic_store_n(&g_malloc_fail_after, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_malloc_failure_counter, count, __ATOMIC_RELAXED);
}

// New overload: skip `expectedSuccessfulAllocs` successful mallocs, then
// cause `expectedUnsuccessfulAllocs` subsequent mallocs to fail.
__attribute__((no_sanitize("address"))) inline void FailNextMalloc(int expectedSuccessfulAllocs,
                                                                   int expectedUnsuccessfulAllocs) {
  __atomic_store_n(&g_malloc_fail_after, expectedSuccessfulAllocs, __ATOMIC_RELAXED);
  __atomic_store_n(&g_malloc_failure_counter, expectedUnsuccessfulAllocs, __ATOMIC_RELAXED);
}

// Fail all subsequent malloc calls until reset. Useful for coarse-grained
// failure testing when the exact allocation index is unknown.
__attribute__((no_sanitize("address"))) inline void FailAllMallocs() {
  __atomic_store_n(&g_malloc_fail_after, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_malloc_failure_counter, std::numeric_limits<int>::max(), __ATOMIC_RELAXED);
}

// Fail every malloc of at least `minSize` bytes until reset, the smaller ones succeeding (see FailReallocsOfAtLeast).
__attribute__((no_sanitize("address"))) inline void FailMallocsOfAtLeast(size_t minSize) {
  __atomic_store_n(&g_malloc_fail_min_size, minSize, __ATOMIC_RELAXED);
}

// Fail every calloc of at least `minSize` bytes until reset, the smaller ones succeeding (see FailReallocsOfAtLeast).
__attribute__((no_sanitize("address"))) inline void FailCallocsOfAtLeast(size_t minSize) {
  __atomic_store_n(&g_calloc_fail_min_size, minSize, __ATOMIC_RELAXED);
}

// Reset malloc behavior to normal (no injected failures), calloc included.
__attribute__((no_sanitize("address"))) inline void ResetToSysMalloc() {
  __atomic_store_n(&g_malloc_fail_after, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_malloc_failure_counter, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_malloc_fail_min_size, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_calloc_fail_min_size, 0, __ATOMIC_RELAXED);
}

__attribute__((no_sanitize("address"))) inline void FailNextRealloc(int count = 1) {
  __atomic_store_n(&g_realloc_fail_after, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_realloc_failure_counter, count, __ATOMIC_RELAXED);
}

// New overload for realloc
__attribute__((no_sanitize("address"))) inline void FailNextRealloc(int expectedSuccessfulAllocs,
                                                                    int expectedUnsuccessfulAllocs) {
  __atomic_store_n(&g_realloc_fail_after, expectedSuccessfulAllocs, __ATOMIC_RELAXED);
  __atomic_store_n(&g_realloc_failure_counter, expectedUnsuccessfulAllocs, __ATOMIC_RELAXED);
}

// Fail all subsequent realloc calls until reset.
__attribute__((no_sanitize("address"))) inline void FailAllReallocs() {
  __atomic_store_n(&g_realloc_fail_after, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_realloc_failure_counter, std::numeric_limits<int>::max(), __ATOMIC_RELAXED);
}

// Fail every realloc of at least `minSize` bytes until reset, the smaller ones succeeding: targets a large allocation
// (a compression workspace, for instance) among the small ones of the same code path.
__attribute__((no_sanitize("address"))) inline void FailReallocsOfAtLeast(size_t minSize) {
  __atomic_store_n(&g_realloc_fail_min_size, minSize, __ATOMIC_RELAXED);
}

// Reset realloc behavior to normal (no injected failures).
__attribute__((no_sanitize("address"))) inline void ResetToSysRealloc() {
  __atomic_store_n(&g_realloc_fail_after, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_realloc_failure_counter, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_realloc_fail_min_size, 0, __ATOMIC_RELAXED);
}

[[nodiscard]] inline __attribute__((no_sanitize("address"))) bool ShouldFailMalloc() {
  if (g_fail_thread_allocations) {
    return true;
  }
  // First, consume any configured successful allocation allowances.
  int after = __atomic_load_n(&g_malloc_fail_after, __ATOMIC_RELAXED);
  while (after > 0) {
    int desired = after - 1;
    if (__atomic_compare_exchange_n(&g_malloc_fail_after, &after, desired, /*weak=*/true, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED)) {
      // This allocation is allowed to succeed.
      return false;
    }
    // `after` was updated with current value by compare_exchange; loop again.
  }

  // No remaining successful-allocation skips; now behave like previous failure counter semantics.
  int remaining = __atomic_load_n(&g_malloc_failure_counter, __ATOMIC_RELAXED);
  while (remaining > 0) {
    int desired = remaining - 1;
    if (__atomic_compare_exchange_n(&g_malloc_failure_counter, &remaining, desired, /*weak=*/true, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED)) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] inline __attribute__((no_sanitize("address"))) bool ShouldFailRealloc() {
  if (g_fail_thread_allocations) {
    return true;
  }
  int after = __atomic_load_n(&g_realloc_fail_after, __ATOMIC_RELAXED);
  while (after > 0) {
    int desired = after - 1;
    if (__atomic_compare_exchange_n(&g_realloc_fail_after, &after, desired, /*weak=*/true, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED)) {
      return false;
    }
  }

  int remaining = __atomic_load_n(&g_realloc_failure_counter, __ATOMIC_RELAXED);
  while (remaining > 0) {
    int desired = remaining - 1;
    if (__atomic_compare_exchange_n(&g_realloc_failure_counter, &remaining, desired, /*weak=*/true, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED)) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] inline __attribute__((no_sanitize("address"))) bool ShouldFailReallocOfSize(size_t size) {
  const size_t minSize = __atomic_load_n(&g_realloc_fail_min_size, __ATOMIC_RELAXED);
  return minSize != 0 && size >= minSize;
}

[[nodiscard]] inline __attribute__((no_sanitize("address"))) bool ShouldFailMallocOfSize(size_t size) {
  const size_t minSize = __atomic_load_n(&g_malloc_fail_min_size, __ATOMIC_RELAXED);
  return minSize != 0 && size >= minSize;
}

[[nodiscard]] inline __attribute__((no_sanitize("address"))) bool ShouldFailCallocOfSize(size_t nmemb, size_t size) {
  const size_t minSize = __atomic_load_n(&g_calloc_fail_min_size, __ATOMIC_RELAXED);
  size_t total = 0;
  return minSize != 0 && (__builtin_mul_overflow(nmemb, size, &total) || total >= minSize);
}

// Portable resolver for RTLD_NEXT symbols. This is inline to allow inclusion
// in test translation units. It aborts if symbol resolution fails.
// The overrides keep the result in a static local, whose initialization is thread-safe: they are called from the server
// event loops and the test threads.
template <typename Fn>
Fn ResolveNext(const char* name) {
  void* sym = dlsym(RTLD_NEXT, name);
  if (sym == nullptr) {
    std::abort();
  }
  return reinterpret_cast<Fn>(sym);
}

}  // namespace aeronet::test

#else  // AERONET_POSIX — no-op stubs for Windows
// Malloc/realloc failure injection requires POSIX dlsym + __atomic builtins
// and cannot be ported to MSVC. Tests guard their bodies with
// AERONET_WANT_MALLOC_OVERRIDES (compile-time) or GTEST_SKIP (runtime);
// stubs exist only so those translation units compile on Windows.
namespace aeronet::test {

inline int g_malloc_failure_counter = 0;
inline int g_realloc_failure_counter = 0;
inline int g_malloc_fail_after = 0;
inline int g_realloc_fail_after = 0;

inline void FailNextMalloc([[maybe_unused]] int count = 1) {}
inline void FailNextMalloc([[maybe_unused]] int expectedSuccessfulAllocs,
                           [[maybe_unused]] int expectedUnsuccessfulAllocs) {}
inline void FailAllMallocs() {}
inline void FailMallocsOfAtLeast([[maybe_unused]] std::size_t minSize) {}
inline void FailCallocsOfAtLeast([[maybe_unused]] std::size_t minSize) {}
inline void ResetToSysMalloc() {}
inline void FailNextRealloc([[maybe_unused]] int count = 1) {}
inline void FailNextRealloc([[maybe_unused]] int expectedSuccessfulAllocs,
                            [[maybe_unused]] int expectedUnsuccessfulAllocs) {}
inline void FailAllReallocs() {}
inline void FailReallocsOfAtLeast([[maybe_unused]] std::size_t minSize) {}
inline void ResetToSysRealloc() {}
[[nodiscard]] inline bool ShouldFailMalloc() { return false; }
[[nodiscard]] inline bool ShouldFailRealloc() { return false; }
[[nodiscard]] inline bool ShouldFailReallocOfSize([[maybe_unused]] std::size_t size) { return false; }
[[nodiscard]] inline bool ShouldFailMallocOfSize([[maybe_unused]] std::size_t size) { return false; }

template <typename Fn>
Fn ResolveNext(const char* /*name*/) {
  std::abort();  // Never called: AERONET_WANT_MALLOC_OVERRIDES is 0 on Windows.
}

}  // namespace aeronet::test

#endif  // AERONET_POSIX

// Disable overriding malloc/realloc for:
// 1. Builds instrumented with AddressSanitizer or ThreadSanitizer - their runtime replaces the allocation functions,
//    and may call them very early during initialization and also during background thread setup
//    (pthread_getattr_np), which can conflict with our failure injection overrides.
// 2. Non-glibc systems (like musl/Alpine) - without __libc_malloc fallback,
//    dlsym resolution can deadlock or recurse during early initialization.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define AERONET_WANT_MALLOC_OVERRIDES 0
#elif defined(__clang__) && defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define AERONET_WANT_MALLOC_OVERRIDES 0
#endif
#endif

#ifndef AERONET_WANT_MALLOC_OVERRIDES
#ifdef __GLIBC__
#define AERONET_WANT_MALLOC_OVERRIDES 1
#else
#define AERONET_WANT_MALLOC_OVERRIDES 0
#endif
#endif

#if AERONET_WANT_MALLOC_OVERRIDES
// NOLINTBEGIN(misc-definitions-in-headers): defined once per test binary
void* CallRealMalloc(size_t size) {
  using MallocFn = void* (*)(size_t);
  static MallocFn fn = nullptr;
  static volatile int resolving = 0;
  if (fn != nullptr) {
    return fn(size);
  }
  // Try to become the resolver using an atomic CAS builtin (no libc calls)
  if (!__sync_bool_compare_and_swap(&resolving, 0, 1)) {
    // Another resolver in progress; fall back to direct libc symbol to avoid
    // calling dlsym while it's being resolved.
#ifdef __GLIBC__
    return __libc_malloc(size);
#else
    while (fn == nullptr) {
      __asm__ __volatile__("pause");
    }
    return fn(size);
#endif
  }

  // We are the resolver. Resolve the next-in-chain allocator via RTLD_NEXT.
  fn = aeronet::test::ResolveNext<MallocFn>("malloc");
  __sync_synchronize();
  resolving = 0;
  return fn(size);
}

void* CallRealRealloc(void* ptr, size_t size) {
  using ReallocFn = void* (*)(void*, size_t);
  static ReallocFn fn = nullptr;
  static volatile int resolving = 0;
  if (fn != nullptr) {
    return fn(ptr, size);
  }
  if (!__sync_bool_compare_and_swap(&resolving, 0, 1)) {
#ifdef __GLIBC__
    return __libc_realloc(ptr, size);
#else
    while (fn == nullptr) {
      __asm__ __volatile__("pause");
    }
    return fn(ptr, size);
#endif
  }

  fn = aeronet::test::ResolveNext<ReallocFn>("realloc");
  __sync_synchronize();
  resolving = 0;
  return fn(ptr, size);
}

void* CallRealCalloc(size_t nmemb, size_t size) {
  using CallocFn = void* (*)(size_t, size_t);
  static CallocFn fn = nullptr;
  static volatile int resolving = 0;
  if (fn != nullptr) {
    return fn(nmemb, size);
  }
  if (!__sync_bool_compare_and_swap(&resolving, 0, 1)) {
#ifdef __GLIBC__
    return __libc_calloc(nmemb, size);
#else
    while (fn == nullptr) {
      __asm__ __volatile__("pause");
    }
    return fn(nmemb, size);
#endif
  }

  fn = aeronet::test::ResolveNext<CallocFn>("calloc");
  __sync_synchronize();
  resolving = 0;
  return fn(nmemb, size);
}
// NOLINTEND(misc-definitions-in-headers)
#endif  // AERONET_WANT_MALLOC_OVERRIDES

// Note: we intentionally do NOT override `free` to avoid interfering with
// runtime loader and sanitizer internals which may call `free` during
// dlsym/dlerror initialization. Only `malloc`/`realloc`/`calloc` are
// overridden for deterministic failure injection in tests.

// Provide malloc/realloc/calloc overrides only when allowed. On Clang+ASAN we
// skip overrides to avoid AddressSanitizer runtime initialization problems.
// calloc must be overridden because compilers (e.g. clang -O3) can fold
// malloc+memset(0) into calloc, bypassing a malloc-only override.
// noexcept as in glibc: GCC rejects a later inclusion of <malloc.h> otherwise.
#if AERONET_WANT_MALLOC_OVERRIDES
// NOLINTBEGIN(misc-definitions-in-headers): interposers, defined once per test binary
extern "C" void* malloc(size_t size) noexcept {
  if (aeronet::test::g_on_thread_allocation != nullptr) {
    aeronet::test::g_on_thread_allocation();
  }
  if (aeronet::test::ShouldFailMalloc() || aeronet::test::ShouldFailMallocOfSize(size)) {
    errno = ENOMEM;
    return nullptr;
  }
  return CallRealMalloc(size);
}

extern "C" void* calloc(size_t nmemb, size_t size) noexcept {
  if (aeronet::test::g_on_thread_allocation != nullptr) {
    aeronet::test::g_on_thread_allocation();
  }
  if (aeronet::test::ShouldFailMalloc() || aeronet::test::ShouldFailCallocOfSize(nmemb, size)) {
    errno = ENOMEM;
    return nullptr;
  }
  return CallRealCalloc(nmemb, size);
}

extern "C" void* realloc(void* ptr, size_t size) noexcept {
  if (aeronet::test::ShouldFailRealloc() || aeronet::test::ShouldFailReallocOfSize(size)) {
    errno = ENOMEM;
    return nullptr;
  }
  return CallRealRealloc(ptr, size);
}

// free is intentionally left un-overridden.
// NOLINTEND(misc-definitions-in-headers)
#endif  // AERONET_WANT_MALLOC_OVERRIDES

namespace aeronet::test {

// RAII guard that forces all malloc/realloc calls to fail while in scope and
// restores normal behavior on destruction.
struct FailAllAllocationsGuard {
  FailAllAllocationsGuard() noexcept {
    FailAllMallocs();
    FailAllReallocs();
  }
  FailAllAllocationsGuard(const FailAllAllocationsGuard&) = delete;
  FailAllAllocationsGuard& operator=(const FailAllAllocationsGuard&) = delete;
  ~FailAllAllocationsGuard() {
    ResetToSysMalloc();
    ResetToSysRealloc();
  }
};

// Restores malloc and realloc on destruction: an injected failure that no allocation met does not leak into the next
// test.
struct AllocationFailuresResetGuard {
  AllocationFailuresResetGuard() noexcept = default;
  AllocationFailuresResetGuard(const AllocationFailuresResetGuard&) = delete;
  AllocationFailuresResetGuard& operator=(const AllocationFailuresResetGuard&) = delete;
  ~AllocationFailuresResetGuard() {
    ResetToSysMalloc();
    ResetToSysRealloc();
  }
};

#if AERONET_WANT_SYS_OVERRIDES
inline int CreateMemfd(std::string_view name) {
  const std::string nameStr(name);
  int retfd = static_cast<int>(::syscall(SYS_memfd_create, nameStr.c_str(), MFD_CLOEXEC));
  if (retfd < 0) {
    throw std::runtime_error("memfd_create failed: " + std::string(SystemErrorMessage(errno)));
  }
  return retfd;
}
#endif  // AERONET_WANT_SYS_OVERRIDES

template <typename Action>
class ActionQueue {
 public:
  ActionQueue() noexcept = default;
  ActionQueue(const ActionQueue&) = delete;
  ActionQueue& operator=(const ActionQueue&) = delete;

  void reset() {
    std::scoped_lock<std::mutex> lock(_mutex);
    _actions.clear();
  }

  void setActions(std::initializer_list<Action> actions) {
    std::scoped_lock<std::mutex> lock(_mutex);
    _actions.assign(actions.begin(), actions.end());
  }

  void setActions(vector<Action> actions) {
    std::scoped_lock<std::mutex> lock(_mutex);
    _actions.clear();
    for (auto& action : actions) {
      _actions.emplace_back(std::move(action));
    }
  }

  void push(Action action) {
    std::scoped_lock<std::mutex> lock(_mutex);
    _actions.emplace_back(std::move(action));
  }

  [[nodiscard]] std::optional<Action> pop() {
    std::scoped_lock<std::mutex> lock(_mutex);
    if (_actions.empty()) {
      return std::nullopt;
    }
    Action front = std::move(_actions.front());
    _actions.pop_front();
    return front;
  }

  /// Tell whether all the queued actions were consumed.
  [[nodiscard]] bool empty() {
    std::scoped_lock<std::mutex> lock(_mutex);
    return _actions.empty();
  }

 private:
  std::mutex _mutex;
  std::deque<Action> _actions;
};

template <typename Key, typename Action, typename Hash = std::hash<Key>, typename Eq = std::equal_to<Key>>
class KeyedActionQueue {
 public:
  KeyedActionQueue() noexcept = default;
  KeyedActionQueue(const KeyedActionQueue&) = delete;
  KeyedActionQueue& operator=(const KeyedActionQueue&) = delete;

  void reset() {
    std::scoped_lock<std::mutex> lock(_mutex);
    _queues.clear();
  }

  void setActions(const Key& key, std::initializer_list<Action> actions) {
    std::scoped_lock<std::mutex> lock(_mutex);
    _queues[key] = std::deque<Action>(actions.begin(), actions.end());
  }

  void setActions(const Key& key, vector<Action> actions) {
    std::scoped_lock<std::mutex> lock(_mutex);
    auto& queue = _queues[key];
    queue.clear();
    for (auto& action : actions) {
      queue.emplace_back(std::move(action));
    }
  }

  void push(const Key& key, Action action) {
    std::scoped_lock<std::mutex> lock(_mutex);
    _queues[key].emplace_back(std::move(action));
  }

  [[nodiscard]] std::optional<Action> pop(const Key& key) {
    std::scoped_lock<std::mutex> lock(_mutex);
    auto it = _queues.find(key);
    if (it == _queues.end() || it->second.empty()) {
      return std::nullopt;
    }
    Action front = std::move(it->second.front());
    it->second.pop_front();
    if (it->second.empty()) {
      _queues.erase(it);
    }
    return front;
  }

  [[nodiscard]] std::size_t size(const Key& key) {
    std::scoped_lock<std::mutex> lock(_mutex);
    auto it = _queues.find(key);
    if (it == _queues.end()) {
      return 0;
    }
    return it->second.size();
  }

 private:
  std::mutex _mutex;
  std::unordered_map<Key, std::deque<Action>, Hash, Eq> _queues;
};

template <typename Queue>
class QueueResetGuard {
 public:
  explicit QueueResetGuard(Queue& queue) noexcept : _queue(queue) {}
  QueueResetGuard(const QueueResetGuard&) = delete;
  QueueResetGuard& operator=(const QueueResetGuard&) = delete;
  ~QueueResetGuard() { _queue.reset(); }

 private:
  Queue& _queue;
};

}  // namespace aeronet::test

namespace aeronet::test {
// The duplications of descriptors (fcntl(F_DUPFD_CLOEXEC)), keyed by file path.
inline KeyedActionQueue<std::string, int> g_dup_path_errnos;

inline void ResetDupActions() { g_dup_path_errnos.reset(); }

inline void SetDupPathErrors(std::string_view path, std::initializer_list<int> errors) {
  g_dup_path_errnos.setActions(std::string(path), errors);
}
}  // namespace aeronet::test

// Socket syscall action queues: allow tests to simulate syscall errors.
// Action type for socket syscalls: return value (-1 for error) and errno.
using SyscallAction = std::pair<int, int>;  // (return value, errno)

// Simple action type for IO overrides: first = return value (bytes or -1), second = errno to set when returning -1.
using IoAction = std::pair<int64_t, int>;

namespace aeronet::test {
inline ActionQueue<SyscallAction> g_socket_actions;
inline ActionQueue<SyscallAction> g_setsockopt_actions;
// The setsockopt actions of one descriptor (played before g_setsockopt_actions), whatever the other calls in between.
inline KeyedActionQueue<int, SyscallAction> g_setsockopt_fd_actions;
inline ActionQueue<SyscallAction> g_bind_actions;
inline ActionQueue<SyscallAction> g_listen_actions;
inline ActionQueue<SyscallAction> g_accept_actions;
inline ActionQueue<SyscallAction> g_getsockname_actions;
inline ActionQueue<SyscallAction> g_shutdown_actions;
inline ActionQueue<std::pair<int64_t, int>> g_send_actions;  // (ret, errno)
inline KeyedActionQueue<int, IoAction> g_recv_actions;

#ifdef AERONET_POSIX
inline thread_local vector<std::string>* g_send_capture = nullptr;

/// Captures send() payloads on the current thread without writing them to a socket.
class SendCaptureGuard {
 public:
  explicit SendCaptureGuard(vector<std::string>& messages) noexcept : _previous(g_send_capture) {
    g_send_capture = &messages;
  }

  SendCaptureGuard(const SendCaptureGuard&) = delete;
  SendCaptureGuard(SendCaptureGuard&&) = delete;
  SendCaptureGuard& operator=(const SendCaptureGuard&) = delete;
  SendCaptureGuard& operator=(SendCaptureGuard&&) = delete;

  ~SendCaptureGuard() { g_send_capture = _previous; }

 private:
  vector<std::string>* _previous;
};
#endif

// Install IO actions on the next accepted client socket.
// This is required because tests create a client-side fd, but the server writes on the
// server-side accepted fd (same process, different fd number).
struct AcceptInstallActions {
  vector<IoAction> writeActions;
  vector<IoAction> writevActions;
  vector<IoAction> sendfileActions;
};

inline ActionQueue<AcceptInstallActions> g_on_accept_install_actions;
inline std::atomic<int> g_last_accepted_fd{-1};
inline std::atomic<std::size_t> g_accept_count{0};

#if AERONET_WANT_SYS_OVERRIDES
// Epoll control action for MOD failures
struct EpollCtlAction {
  int ret{0};  // return value (0 for success, -1 for failure)
  int err{0};  // errno to set on failure
};

inline ActionQueue<EpollCtlAction> g_epoll_ctl_actions;
// Action queue for failing epoll_ctl ADD operations (used to test accept-path error handling)
inline ActionQueue<EpollCtlAction> g_epoll_ctl_add_actions;
// Global flag to fail all epoll_ctl MOD operations for testing error handling
inline std::atomic<bool> g_epoll_ctl_mod_fail{false};
inline std::atomic<int> g_epoll_ctl_mod_fail_errno{0};
// Counter to track how many MOD operations were intercepted (for test validation)
inline std::atomic<std::size_t> g_epoll_ctl_mod_fail_count{0};

// Epoll create action for create failures
struct EpollCreateAction {
  bool fail{false};
  int err{0};
};

inline ActionQueue<EpollCreateAction> g_epoll_create_actions;

// Epoll wait action for wait failures
struct EpollWaitAction {
  enum class Kind : std::uint8_t { Events, Error };
  Kind kind{Kind::Events};
  int result{0};
  int err{0};
  vector<struct epoll_event> events;
};

inline ActionQueue<EpollWaitAction> g_epoll_wait_actions;

// Optional default action used when the epoll_wait action queue is exhausted.
// This is primarily to make tests deterministic when the system under test
// calls epoll_wait more times than expected due to timing.
// Read by the epoll_wait hook from the server event loops, set and reset by the test threads.
inline std::mutex g_epoll_wait_default_action_mutex;
inline std::optional<EpollWaitAction> g_epoll_wait_default_action;  // guarded by g_epoll_wait_default_action_mutex

// When set, only the epoll_wait calls of this thread play the actions: the other event loops of the process (the
// shared server of a test binary) poll for real. Reset by ResetEpollHooks().
inline std::atomic<std::thread::id> g_epoll_wait_thread;

// Helper to fail all epoll_ctl MOD operations with a specific error
inline void FailAllEpollCtlMod(int err) {
  g_epoll_ctl_mod_fail.store(true, std::memory_order_release);
  g_epoll_ctl_mod_fail_errno.store(err, std::memory_order_relaxed);
  g_epoll_ctl_mod_fail_count.store(0, std::memory_order_release);
}
#endif  // AERONET_WANT_SYS_OVERRIDES

#ifdef AERONET_ENABLE_OPENSSL
// --- OpenSSL kTLS controls (tests only) ---
// Allow tests to inject custom return values for BIO_ctrl when called with
// BIO_CTRL_GET_KTLS_SEND, and to force SSL_get_wbio
// to return nullptr a configurable number of times.

struct BioCtrlAction {
  long ret{0};
  int err{0};
};

// Queue of actions keyed by cmd (e.g., BIO_CTRL_GET_KTLS_SEND)
inline KeyedActionQueue<int, BioCtrlAction> g_bio_ctrl_actions;

// Force N next calls to SSL_get_wbio to return nullptr.
inline std::atomic<int> g_ssl_get_wbio_force_null{0};

inline void ForceNextSslGetWbioNull(int count = 1) {
  g_ssl_get_wbio_force_null.store(count, std::memory_order_release);
}

// Helpers for tests to push actions
inline void PushBioCtrlAction(int cmd, long ret, int err = 0) { g_bio_ctrl_actions.push(cmd, BioCtrlAction{ret, err}); }

#endif  // AERONET_ENABLE_OPENSSL

// Interposed overrides for OpenSSL functions (tests only).
// These rely on POSIX dlsym(RTLD_NEXT, ...) to resolve the real OpenSSL symbols,
// which is not available on Windows (ResolveNext calls std::abort there).
#if defined(AERONET_ENABLE_OPENSSL) && defined(AERONET_POSIX)
extern "C" long BIO_ctrl(BIO* b, int cmd, long larg, void* parg) {  // NOLINT
  using Fn = long (*)(BIO*, int, long, void*);
  static const Fn real_fn = aeronet::test::ResolveNext<Fn>("BIO_ctrl");

#ifdef BIO_CTRL_GET_KTLS_SEND
  if (cmd == BIO_CTRL_GET_KTLS_SEND) {
    if (auto act = aeronet::test::g_bio_ctrl_actions.pop(cmd)) {
      errno = act->err;
      return act->ret;
    }
  }
#endif
  return real_fn(b, cmd, larg, parg);
}

extern "C" BIO* SSL_get_wbio(const SSL* s) {  // NOLINT
  using Fn = BIO* (*)(const SSL*);
  static const Fn real_fn = aeronet::test::ResolveNext<Fn>("SSL_get_wbio");
  int remaining = aeronet::test::g_ssl_get_wbio_force_null.load(std::memory_order_acquire);
  while (remaining > 0) {
    if (aeronet::test::g_ssl_get_wbio_force_null.compare_exchange_weak(
            remaining, remaining - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
      return nullptr;
    }
  }
  return real_fn(s);
}
#endif  // AERONET_ENABLE_OPENSSL && AERONET_POSIX

#if AERONET_WANT_SYS_OVERRIDES
inline void ResetEpollCtlModFail() {
  g_epoll_ctl_mod_fail.store(false, std::memory_order_release);
  g_epoll_ctl_mod_fail_errno.store(0, std::memory_order_relaxed);
  g_epoll_ctl_mod_fail_count.store(0, std::memory_order_release);
}

inline std::size_t GetEpollCtlModFailCount() { return g_epoll_ctl_mod_fail_count.load(std::memory_order_acquire); }
#endif  // AERONET_WANT_SYS_OVERRIDES

inline void ResetSocketActions() {
  g_socket_actions.reset();
  g_setsockopt_actions.reset();
  g_setsockopt_fd_actions.reset();
  g_bind_actions.reset();
  g_listen_actions.reset();
  g_accept_actions.reset();
  g_getsockname_actions.reset();
  g_shutdown_actions.reset();
  g_send_actions.reset();
  g_on_accept_install_actions.reset();
  g_last_accepted_fd.store(-1, std::memory_order_release);
  g_accept_count.store(0, std::memory_order_release);
#if AERONET_WANT_SYS_OVERRIDES
  g_epoll_ctl_actions.reset();
  g_epoll_ctl_add_actions.reset();
  g_epoll_create_actions.reset();
  g_epoll_wait_actions.reset();
  ResetEpollCtlModFail();
#endif  // AERONET_WANT_SYS_OVERRIDES
}

inline void PushSocketAction(SyscallAction action) { g_socket_actions.push(action); }
inline void PushSetsockoptAction(SyscallAction action) { g_setsockopt_actions.push(action); }
inline void PushBindAction(SyscallAction action) { g_bind_actions.push(action); }
inline void PushListenAction(SyscallAction action) { g_listen_actions.push(action); }
inline void PushAcceptAction(SyscallAction action) { g_accept_actions.push(action); }
inline void PushGetsocknameAction(SyscallAction action) { g_getsockname_actions.push(action); }
inline void PushShutdownAction(SyscallAction action) { g_shutdown_actions.push(action); }
inline void PushSendAction(std::pair<int64_t, int> action) { g_send_actions.push(action); }
// NEW
inline void SetRecvActions(int fd, std::initializer_list<IoAction> actions) { g_recv_actions.setActions(fd, actions); }
inline void PushRecvAction(int fd, IoAction action) { g_recv_actions.push(fd, action); }

#if AERONET_WANT_SYS_OVERRIDES
inline void PushEpollCtlAction(EpollCtlAction action) { g_epoll_ctl_actions.push(action); }
inline void PushEpollCtlAddAction(EpollCtlAction action) { g_epoll_ctl_add_actions.push(action); }
inline void PushEpollCreateAction(EpollCreateAction action) { g_epoll_create_actions.push(action); }
inline void PushEpollWaitAction(EpollWaitAction action) { g_epoll_wait_actions.push(std::move(action)); }
#endif  // AERONET_WANT_SYS_OVERRIDES

#ifdef AERONET_POSIX
// The result of an override playing 'action': its return value, or -1 with its errno.
inline int PlayAction(SyscallAction action) {
  const auto [ret, err] = action;
  if (ret < 0) {
    errno = err;
    return -1;
  }
  return ret;
}

// Same for an override processing at most 'maxBytes' bytes: as the real call, it never returns more.
inline ssize_t PlayIoAction(IoAction action, std::size_t maxBytes) {
  const auto [ret, err] = action;
  if (ret < 0) {
    errno = err;
    return -1;
  }
  return static_cast<ssize_t>(std::min(static_cast<std::size_t>(ret), maxBytes));
}

// Same for an override reading into 'buf': the bytes that it returns are all 'fill'.
inline ssize_t PlayReadAction(IoAction action, void* buf, std::size_t count, char fill) {
  const ssize_t ret = PlayIoAction(action, count);
  if (buf != nullptr && ret > 0) {
    std::memset(buf, fill, static_cast<std::size_t>(ret));
  }
  return ret;
}

// The bytes of 'nbBuffers' scattered buffers.
inline std::size_t IovecBytes(const struct iovec* iov, std::size_t nbBuffers) {
  std::size_t total = 0;
  for (std::size_t idx = 0; idx < nbBuffers; ++idx) {
    total += iov[idx].iov_len;
  }
  return total;
}

// The bytes of the buffers of 'msg', whose number is an int on some systems.
inline std::size_t MessageBytes(const struct msghdr& msg) {
  return IovecBytes(msg.msg_iov, static_cast<std::size_t>(msg.msg_iovlen));
}

// Pop the next action of 'queue' for the path of 'fd', if any.
template <typename Action>
std::optional<Action> PopPathAction(KeyedActionQueue<std::string, Action>& queue, int fd) {
  const auto path = PathForFd(fd);
  return path ? queue.pop(*path) : std::nullopt;
}
#endif  // AERONET_POSIX

#if AERONET_WANT_SYS_OVERRIDES
// The action played by an epoll_wait() call of this thread, if any: the next one of the queue, else the default one.
inline std::optional<EpollWaitAction> PopEpollWaitAction() {
  const std::thread::id hookedThread = g_epoll_wait_thread.load(std::memory_order_acquire);
  if (hookedThread != std::thread::id{} && hookedThread != std::this_thread::get_id()) {
    return std::nullopt;
  }
  if (auto action = g_epoll_wait_actions.pop()) {
    return action;
  }
  const std::scoped_lock lock(g_epoll_wait_default_action_mutex);
  return g_epoll_wait_default_action;
}

inline void ResetEpollHooks() {
  test::g_epoll_create_actions.reset();
  test::g_epoll_wait_actions.reset();
  test::g_epoll_wait_thread.store(std::thread::id{}, std::memory_order_release);
  {
    std::scoped_lock lock(test::g_epoll_wait_default_action_mutex);
    test::g_epoll_wait_default_action.reset();
  }
  test::ResetEpollCtlModFail();
  test::FailNextMalloc(0);
  test::FailNextRealloc(0);
}

inline void SetEpollCreateActions(std::initializer_list<EpollCreateAction> actions) {
  test::g_epoll_create_actions.setActions(actions);
}

inline void SetEpollWaitActions(vector<EpollWaitAction> actions) {
  {
    std::scoped_lock lock(test::g_epoll_wait_default_action_mutex);
    if (actions.empty()) {
      test::g_epoll_wait_default_action.reset();
    } else {
      // Repeat the last action if the queue is exhausted.
      test::g_epoll_wait_default_action.emplace(actions.back());
    }
  }
  test::g_epoll_wait_actions.setActions(std::move(actions));
}

struct EventLoopHookGuard {
  EventLoopHookGuard() = default;

  EventLoopHookGuard(const EventLoopHookGuard&) = delete;
  EventLoopHookGuard(EventLoopHookGuard&&) = delete;
  EventLoopHookGuard& operator=(const EventLoopHookGuard&) = delete;
  EventLoopHookGuard& operator=(EventLoopHookGuard&&) = delete;

  ~EventLoopHookGuard() { ResetEpollHooks(); }
};

[[nodiscard]] inline EpollCreateAction EpollCreateFail(int err) { return EpollCreateAction{true, err}; }

[[nodiscard]] inline EpollWaitAction WaitReturn(int readyCount, vector<epoll_event> events) {
  EpollWaitAction action;
  action.kind = EpollWaitAction::Kind::Events;
  action.result = readyCount;
  action.events = std::move(events);
  return action;
}

[[nodiscard]] inline EpollWaitAction WaitError(int err) {
  EpollWaitAction action;
  action.kind = EpollWaitAction::Kind::Error;
  action.err = err;
  return action;
}

epoll_event inline MakeEvent(int fd, uint32_t mask) {
  epoll_event ev{};
  ev.events = mask;
  ev.data.fd = fd;
  return ev;
}
#endif  // AERONET_WANT_SYS_OVERRIDES

}  // namespace aeronet::test

// IO override control: enable/disable replacement of ::read/::write for tests.

namespace aeronet::test {
inline KeyedActionQueue<int, IoAction> g_read_actions;
inline KeyedActionQueue<int, IoAction> g_write_actions;

// connect override action queue: return (0 for success) or (-1, errno)
inline ActionQueue<std::pair<int, int>> g_connect_actions;

// The socket of the last connect() call of the override (AERONET_WANT_SOCKET_OVERRIDES) passed to the real connect(),
// -1 until then: the upstream of a CONNECT tunnel, once its request sent (the test connecting nothing meanwhile).
inline std::atomic<int> g_last_connect_fd{-1};

inline void PushConnectAction(std::pair<int, int> action) { g_connect_actions.push(action); }

// Delay applied to each getaddrinfo call (in milliseconds), simulating a slow DNS resolver.
inline std::atomic<int> g_getaddrinfo_delay_ms{0};

struct GetAddrInfoDelayGuard {
  explicit GetAddrInfoDelayGuard(int delayMs) { g_getaddrinfo_delay_ms.store(delayMs, std::memory_order_release); }

  GetAddrInfoDelayGuard(const GetAddrInfoDelayGuard&) = delete;
  GetAddrInfoDelayGuard(GetAddrInfoDelayGuard&&) noexcept = delete;
  GetAddrInfoDelayGuard& operator=(const GetAddrInfoDelayGuard&) = delete;
  GetAddrInfoDelayGuard& operator=(GetAddrInfoDelayGuard&&) noexcept = delete;

  ~GetAddrInfoDelayGuard() { g_getaddrinfo_delay_ms.store(0, std::memory_order_release); }
};

#ifdef AERONET_WANT_SOCKET_OVERRIDES
// While set, each getaddrinfo call waits until it is cleared. Counts the calls waiting.
inline std::atomic<bool> g_getaddrinfo_held{false};
inline std::atomic<uint32_t> g_getaddrinfo_nb_held{0};

// Let the getaddrinfo calls held by a GetAddrInfoHold, and the next ones, proceed. Returns once none is held anymore: a
// next GetAddrInfoHold only holds its own calls.
inline void ReleaseGetAddrInfoCalls() noexcept {
  g_getaddrinfo_held.store(false, std::memory_order_release);
  while (g_getaddrinfo_nb_held.load(std::memory_order_acquire) != 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
}

// Wait until 'nbCalls' getaddrinfo calls are held by the GetAddrInfoHold in scope, for at most 'timeout'. Tell whether
// they are.
[[nodiscard]] inline bool WaitForHeldGetAddrInfoCalls(uint32_t nbCalls,
                                                      std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (g_getaddrinfo_nb_held.load(std::memory_order_acquire) < nbCalls) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  return true;
}

// Holds each getaddrinfo call until ReleaseGetAddrInfoCalls() or its destruction, simulating a DNS resolver answering
// when the test decides. WaitForHeldGetAddrInfoCalls() then tells when resolutions are in progress, taken by a resolver
// thread (out of the reach of a cancellation): a sleep can only guess it, a loaded machine may start the thread late.
struct GetAddrInfoHold {
  GetAddrInfoHold() noexcept { g_getaddrinfo_held.store(true, std::memory_order_release); }

  GetAddrInfoHold(const GetAddrInfoHold&) = delete;
  GetAddrInfoHold(GetAddrInfoHold&&) noexcept = delete;
  GetAddrInfoHold& operator=(const GetAddrInfoHold&) = delete;
  GetAddrInfoHold& operator=(GetAddrInfoHold&&) noexcept = delete;

  ~GetAddrInfoHold() { ReleaseGetAddrInfoCalls(); }
};
#endif  // AERONET_WANT_SOCKET_OVERRIDES

// Tells whether 'host' is under the special-use "invalid" top-level domain (RFC 6761 section 6.4), which never
// resolves. The fully qualified form (one trailing dot) is accepted, and the comparison ignores case.
inline bool IsInvalidTldHost(std::string_view host) {
  static constexpr std::string_view kInvalidTld = "invalid";
  if (host.ends_with('.')) {
    host.remove_suffix(1U);
  }
  if (host.size() < kInvalidTld.size() ||
      !CaseInsensitiveEqual(host.substr(host.size() - kInvalidTld.size()), kInvalidTld)) {
    return false;
  }
  return host.size() == kInvalidTld.size() || host[host.size() - kInvalidTld.size() - 1U] == '.';
}

#ifdef AERONET_POSIX
// The redirections of the connect() override: to an IPv4 address 'from', to 'to' instead, with the same port (both in
// network order). Guarded by g_connect_redirections_mutex.
struct ConnectRedirection {
  in_addr_t from;
  in_addr_t to;
};

inline std::mutex g_connect_redirections_mutex;
inline vector<ConnectRedirection> g_connect_redirections;

// Whether 'addr' is redirected (see ConnectRedirectionGuard): then 'redirected' is its new address.
inline bool RedirectedConnectAddress(const sockaddr_in& addr, sockaddr_in& redirected) {
  const std::scoped_lock lock(g_connect_redirections_mutex);
  for (const ConnectRedirection& redirection : g_connect_redirections) {
    if (redirection.from == addr.sin_addr.s_addr) {
      redirected = addr;
      redirected.sin_addr.s_addr = redirection.to;
      return true;
    }
  }
  return false;
}

// While it lives, the connect() override (AERONET_WANT_SOCKET_OVERRIDES) connects to the IPv4 address 'to' instead of
// 'from', with the same port: the tests reach their loopback servers through addresses of other address spaces (see
// AddressSpace), such as 203.0.113.7 (public, never routed: documentation).
class ConnectRedirectionGuard {
 public:
  explicit ConnectRedirectionGuard(std::string_view from, std::string_view to = "127.0.0.1") {
    ConnectRedirection redirection{};
    if (::inet_pton(AF_INET, std::string(from).c_str(), &redirection.from) != 1 ||
        ::inet_pton(AF_INET, std::string(to).c_str(), &redirection.to) != 1) {
      throw std::invalid_argument("ConnectRedirectionGuard: invalid IPv4 address");
    }
    _from = redirection.from;
    const std::scoped_lock lock(g_connect_redirections_mutex);
    g_connect_redirections.push_back(redirection);
  }

  ConnectRedirectionGuard(const ConnectRedirectionGuard&) = delete;
  ConnectRedirectionGuard(ConnectRedirectionGuard&&) = delete;
  ConnectRedirectionGuard& operator=(const ConnectRedirectionGuard&) = delete;
  ConnectRedirectionGuard& operator=(ConnectRedirectionGuard&&) = delete;

  ~ConnectRedirectionGuard() {
    const std::scoped_lock lock(g_connect_redirections_mutex);
    const auto it = std::ranges::find_if(g_connect_redirections,
                                         [this](const ConnectRedirection& entry) { return entry.from == _from; });
    if (it != g_connect_redirections.end()) {
      g_connect_redirections.erase(it);
    }
  }

 private:
  in_addr_t _from{};
};
#endif  // AERONET_POSIX

inline void ResetIoActions() {
  g_read_actions.reset();
  g_write_actions.reset();
  g_recv_actions.reset();
}

inline void SetReadActions(int fd, std::initializer_list<IoAction> actions) { g_read_actions.setActions(fd, actions); }
inline void SetWriteActions(int fd, std::initializer_list<IoAction> actions) {
  g_write_actions.setActions(fd, actions);
}
inline void PushReadAction(int fd, IoAction action) { g_read_actions.push(fd, action); }
inline void PushWriteAction(int fd, IoAction action) { g_write_actions.push(fd, action); }

inline KeyedActionQueue<int, IoAction> g_writev_actions;
inline KeyedActionQueue<int, IoAction> g_sendmsg_actions;

#ifdef AERONET_POSIX
inline void SetWritevActions(int fd, std::initializer_list<IoAction> actions) {
  g_writev_actions.setActions(fd, actions);
}

inline void SetSendmsgActions(int fd, std::initializer_list<IoAction> actions) {
  g_sendmsg_actions.setActions(fd, actions);
}

inline void PushSendmsgAction(int fd, IoAction action) { g_sendmsg_actions.push(fd, action); }
#endif  // AERONET_POSIX

#ifdef AERONET_LINUX
// The free bytes of the send buffer of any socket, as getsockopt(SO_MEMINFO) reports them to this thread. Negative: the
// real ones.
inline thread_local int64_t g_send_buffer_room = -1;

struct SendBufferRoomGuard {
  explicit SendBufferRoomGuard(uint32_t room) noexcept : previous(std::exchange(g_send_buffer_room, room)) {}

  SendBufferRoomGuard(const SendBufferRoomGuard&) = delete;
  SendBufferRoomGuard(SendBufferRoomGuard&&) = delete;
  SendBufferRoomGuard& operator=(const SendBufferRoomGuard&) = delete;
  SendBufferRoomGuard& operator=(SendBufferRoomGuard&&) = delete;

  ~SendBufferRoomGuard() { g_send_buffer_room = previous; }

  int64_t previous;
};

// The bytes acknowledged by the peer of any socket, as getsockopt(TCP_INFO) reports them to this thread. Negative: the
// real ones.
inline thread_local int64_t g_acked_bytes = -1;
#endif

}  // namespace aeronet::test

#ifdef AERONET_WANT_SENDFILE_PREAD_OVERRIDES

// Minimal overrides for sendfile(2) and pread(2) to simulate errno paths in tests
namespace aeronet::test {
inline KeyedActionQueue<int, IoAction> g_pread_actions;
inline KeyedActionQueue<int, IoAction> g_sendfile_actions;            // keyed by out_fd (destination)
inline KeyedActionQueue<std::string, IoAction> g_pread_path_actions;  // keyed by file path
// Keyed by the path of the file sent, after g_sendfile_actions: without g_on_accept_install_actions, whose override of
// accept4() hides the synchronization through the sockets from ThreadSanitizer.
inline KeyedActionQueue<std::string, IoAction> g_sendfile_path_actions;
#ifdef AERONET_LINUX
// The reads limited to the page cache (preadv2(RWF_NOWAIT)), keyed by file path. WouldBlock: not in the page cache.
inline KeyedActionQueue<std::string, IoAction> g_preadv2_path_actions;

// The file system type that fstatfs() returns: the one of the temporary files, tmpfs or not, does not matter.
inline constexpr uint32_t kOverlayfsMagic = 0x794c7630;
inline std::atomic<uint32_t> g_fstatfs_type{kOverlayfsMagic};
#endif

// While it lives, the pread() calls wait: a file being loaded by a background thread stays so.
class HeldPreads {
 public:
  HeldPreads() noexcept { Held().store(true, std::memory_order_release); }

  HeldPreads(const HeldPreads&) = delete;
  HeldPreads(HeldPreads&&) = delete;
  HeldPreads& operator=(const HeldPreads&) = delete;
  HeldPreads& operator=(HeldPreads&&) = delete;

  ~HeldPreads() { release(); }

  static void release() noexcept { Held().store(false, std::memory_order_release); }

  static void wait() {
    while (Held().load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
  }

 private:
  static std::atomic<bool>& Held() noexcept {
    static std::atomic<bool> held{false};
    return held;
  }
};

inline void SetSendfileActions(int outFd, std::initializer_list<IoAction> actions) {
  g_sendfile_actions.setActions(outFd, actions);
}

inline void SetPreadPathActions(std::string_view path, std::initializer_list<IoAction> actions) {
  g_pread_path_actions.setActions(std::string(path), actions);
}
}  // namespace aeronet::test

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) ssize_t pread(int fd, void* buf, size_t count, off_t offset) {
  aeronet::test::HeldPreads::wait();
  auto act = aeronet::test::g_pread_actions.pop(fd);
  if (!act) {
    act = aeronet::test::PopPathAction(aeronet::test::g_pread_path_actions, fd);
  }
  if (act) {
    return aeronet::test::PlayReadAction(*act, buf, count, 'B');
  }
  static const auto real = aeronet::test::ResolveNext<ssize_t (*)(int, void*, size_t, off_t)>("pread");
  return real(fd, buf, count, offset);
}

#ifdef AERONET_LINUX
// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) ssize_t preadv2(int fd, const struct iovec* iov, int iovcnt,
                                                                   off_t offset, int flags) {
  if (auto act = aeronet::test::PopPathAction(aeronet::test::g_preadv2_path_actions, fd)) {
    return aeronet::test::PlayReadAction(*act, iov->iov_base, iov->iov_len, 'B');
  }
  static const auto real =
      aeronet::test::ResolveNext<ssize_t (*)(int, const struct iovec*, int, off_t, int)>("preadv2");
  const ssize_t ret = real(fd, iov, iovcnt, offset, flags);
  if (ret == -1 && errno == EOPNOTSUPP && (flags & RWF_NOWAIT) != 0) {
    // overlayfs (the files of a container) and tmpfs cannot tell what the page cache holds: the files just written by
    // the tests are in it. The tests of such file systems play EOPNOTSUPP.
    return real(fd, iov, iovcnt, offset, flags & ~RWF_NOWAIT);
  }
  return ret;
}
#endif

#ifdef AERONET_LINUX
// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) int fstatfs([[maybe_unused]] int fd, struct statfs* buf) {
  buf->f_type = static_cast<decltype(buf->f_type)>(aeronet::test::g_fstatfs_type.load(std::memory_order_relaxed));
  return 0;
}
#endif

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) ssize_t sendfile(int out_fd, int in_fd, off_t* offset,
                                                                    size_t count) {
  auto act = aeronet::test::g_sendfile_actions.pop(out_fd);
  if (!act) {
    act = aeronet::test::PopPathAction(aeronet::test::g_sendfile_path_actions, in_fd);
  }
  if (act) {
    const ssize_t ret = aeronet::test::PlayIoAction(*act, count);
    // pretend we sent ret bytes by advancing offset if provided
    if (offset != nullptr && ret > 0) {
      *offset += ret;
    }
    return ret;
  }
  static const auto real = aeronet::test::ResolveNext<ssize_t (*)(int, int, off_t*, size_t)>("sendfile");
  return real(out_fd, in_fd, offset, count);
}

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) int fcntl(int fd, int cmd, ...) {
  if (cmd == F_DUPFD_CLOEXEC) {
    if (auto error = aeronet::test::PopPathAction(aeronet::test::g_dup_path_errnos, fd)) {
      errno = *error;
      return -1;
    }
  }
  va_list args;
  va_start(args, cmd);
  void* pArg = va_arg(args, void*);  // or an int, or none
  va_end(args);
  static const auto real = aeronet::test::ResolveNext<int (*)(int, int, ...)>("fcntl");
  return real(fd, cmd, pArg);
}

#endif  // AERONET_WANT_SENDFILE_PREAD_OVERRIDES

#ifdef AERONET_WANT_READ_WRITE_OVERRIDES

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) ssize_t read(int fd, void* buf, size_t count) {
  if (auto act = aeronet::test::g_read_actions.pop(fd)) {
    return aeronet::test::PlayReadAction(*act, buf, count, 'A');
  }
  static const auto real = aeronet::test::ResolveNext<ssize_t (*)(int, void*, size_t)>("read");
  return real(fd, buf, count);
}

// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
extern "C" __attribute__((no_sanitize("address"))) ssize_t write(int fd, const void* buf, size_t count) {
  if (auto act = aeronet::test::g_write_actions.pop(fd)) {
    return aeronet::test::PlayIoAction(*act, count);
  }
  static const auto real = aeronet::test::ResolveNext<ssize_t (*)(int, const void*, size_t)>("write");
  return real(fd, buf, count);
}

// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
extern "C" __attribute__((no_sanitize("address"))) ssize_t writev(int fd, const struct iovec* iov, int iovcnt) {
  if (auto act = aeronet::test::g_writev_actions.pop(fd)) {
    return aeronet::test::PlayIoAction(*act, aeronet::test::IovecBytes(iov, static_cast<std::size_t>(iovcnt)));
  }
  static const auto real = aeronet::test::ResolveNext<ssize_t (*)(int, const struct iovec*, int)>("writev");
  return real(fd, iov, iovcnt);
}

#endif

#if defined(AERONET_WANT_READ_WRITE_OVERRIDES) || defined(AERONET_WANT_SOCKET_OVERRIDES)

// Socket I/O overrides, shared by both override families. PlainTransport reads with recv() and writes with send() /
// sendmsg(): besides their dedicated queues, these overrides consume the fd-keyed read / write / writev actions, so
// that a test injects faults on a socket the same way whatever the syscall used underneath.

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) ssize_t send(int sockfd, const void* buf, size_t len, int flags) {
  auto act = aeronet::test::g_send_actions.pop();
  if (!act) {
    act = aeronet::test::g_write_actions.pop(sockfd);
  }
  if (!act) {
    act = aeronet::test::g_writev_actions.pop(sockfd);
  }
  if (act) {
    return aeronet::test::PlayIoAction(*act, len);
  }
  if (aeronet::test::g_send_capture != nullptr) {
    aeronet::test::g_send_capture->emplace_back(static_cast<const char*>(buf), len);
    return static_cast<ssize_t>(len);
  }
  static const auto real = aeronet::test::ResolveNext<ssize_t (*)(int, const void*, size_t, int)>("send");
  return real(sockfd, buf, len, flags);
}

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) ssize_t recv(int sockfd, void* buf, size_t len, int flags) {
  if (auto act = aeronet::test::g_recv_actions.pop(sockfd)) {
    return aeronet::test::PlayReadAction(*act, buf, len, 'R');
  }
  if (auto act = aeronet::test::g_read_actions.pop(sockfd)) {
    return aeronet::test::PlayReadAction(*act, buf, len, 'A');
  }
  static const auto real = aeronet::test::ResolveNext<ssize_t (*)(int, void*, size_t, int)>("recv");
  return real(sockfd, buf, len, flags);
}

#ifdef __GLIBC__
// Ubuntu's gcc packages enable _FORTIFY_SOURCE by default whenever any
// optimization is requested (-O1+), even without the build asking for it.
// That can turn a `recv(fd, buf, n, flags)` call site with a compile-time-
// known destination size into a call to the internal __recv_chk symbol
// instead of plain `recv`, silently bypassing the override above in
// optimized builds. Intercept it too and funnel it through the same mock.
extern "C" __attribute__((no_sanitize("address"))) ssize_t __recv_chk(int sockfd, void* buf, size_t len,
                                                                      size_t /*buflen*/, int flags) {
  return recv(sockfd, buf, len, flags);
}
#endif  // __GLIBC__

// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
extern "C" __attribute__((no_sanitize("address"))) ssize_t sendmsg(int fd, const struct msghdr* msg, int flags) {
  auto act = aeronet::test::g_sendmsg_actions.pop(fd);
#ifdef MSG_ZEROCOPY
  // MSG_ZEROCOPY sends are only driven by their dedicated queue.
  const bool regularSend = (flags & MSG_ZEROCOPY) == 0;
#else
  const bool regularSend = true;
#endif
  if (!act && regularSend) {
    act = aeronet::test::g_writev_actions.pop(fd);
  }
  if (act) {
    return aeronet::test::PlayIoAction(*act, aeronet::test::MessageBytes(*msg));
  }
  static const auto real = aeronet::test::ResolveNext<ssize_t (*)(int, const struct msghdr*, int)>("sendmsg");
  return real(fd, msg, flags);
}

#endif  // AERONET_WANT_READ_WRITE_OVERRIDES || AERONET_WANT_SOCKET_OVERRIDES

#ifdef AERONET_WANT_SOCKET_OVERRIDES

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) int socket(int domain, int type, int protocol) {
  if (auto act = aeronet::test::g_socket_actions.pop()) {
    return aeronet::test::PlayAction(*act);
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int, int, int)>("socket");
  return real(domain, type, protocol);
}

#ifdef AERONET_LINUX
// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
extern "C" __attribute__((no_sanitize("address"))) int getsockopt(int sockfd, int level, int optname, void* optval,
                                                                  // NOLINTNEXTLINE(misc-include-cleaner)
                                                                  socklen_t* optlen) {
  if (level == SOL_SOCKET && optname == SO_MEMINFO && aeronet::test::g_send_buffer_room >= 0) {
    // Its queue is made of a byte.
    auto* pMemInfo = static_cast<uint32_t*>(optval);
    pMemInfo[SK_MEMINFO_SNDBUF] = static_cast<uint32_t>(aeronet::test::g_send_buffer_room) + 1U;
    pMemInfo[SK_MEMINFO_WMEM_QUEUED] = 1U;
    return 0;
  }
  // As netinet/tcp.h and linux/tcp.h conflict: TCP_INFO, and the offset of tcpi_bytes_acked.
  static constexpr int kTcpInfo = 11;
  static constexpr std::size_t kAckedBytesOffset = 120;
  if (level == IPPROTO_TCP && optname == kTcpInfo && aeronet::test::g_acked_bytes >= 0) {
    std::memcpy(static_cast<char*>(optval) + kAckedBytesOffset, &aeronet::test::g_acked_bytes,
                sizeof(aeronet::test::g_acked_bytes));
    return 0;
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int, int, int, void*, socklen_t*)>("getsockopt");
  return real(sockfd, level, optname, optval, optlen);
}
#endif

extern "C" __attribute__((no_sanitize("address"))) int setsockopt(int sockfd, int level, int optname,
                                                                  // NOLINTNEXTLINE(misc-include-cleaner)
                                                                  const void* optval, socklen_t optlen) {
  auto act = aeronet::test::g_setsockopt_fd_actions.pop(sockfd);
  if (!act) {
    act = aeronet::test::g_setsockopt_actions.pop();
  }
  if (act) {
    return aeronet::test::PlayAction(*act);
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int, int, int, const void*, socklen_t)>("setsockopt");
  return real(sockfd, level, optname, optval, optlen);
}

extern "C" __attribute__((no_sanitize("address"))) int bind(int sockfd, const struct sockaddr* addr,
                                                            // NOLINTNEXTLINE(misc-include-cleaner)
                                                            socklen_t addrlen) {
  if (auto act = aeronet::test::g_bind_actions.pop()) {
    return aeronet::test::PlayAction(*act);
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int, const struct sockaddr*, socklen_t)>("bind");
  return real(sockfd, addr, addrlen);
}

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) int listen(int sockfd, int backlog) {
  if (auto act = aeronet::test::g_listen_actions.pop()) {
    return aeronet::test::PlayAction(*act);
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int, int)>("listen");
  return real(sockfd, backlog);
}

namespace aeronet::test {
// Record the connection 'fd' returned by the real accept() or accept4(), if any, and install the actions queued for it.
// Returns 'fd'.
inline int TrackAcceptedFd(int fd) {
  if (fd < 0) {
    return fd;
  }
  g_last_accepted_fd.store(fd, std::memory_order_release);
  g_accept_count.fetch_add(1, std::memory_order_acq_rel);
  if (auto install = g_on_accept_install_actions.pop()) {
    if (!install->writeActions.empty()) {
      g_write_actions.setActions(fd, std::move(install->writeActions));
    }
    if (!install->writevActions.empty()) {
      g_writev_actions.setActions(fd, std::move(install->writevActions));
    }
#ifdef AERONET_WANT_SENDFILE_PREAD_OVERRIDES
    if (!install->sendfileActions.empty()) {
      g_sendfile_actions.setActions(fd, std::move(install->sendfileActions));
    }
#endif
  }
  return fd;
}
}  // namespace aeronet::test

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) int accept(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
  if (auto act = aeronet::test::g_accept_actions.pop()) {
    return aeronet::test::PlayAction(*act);
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int, struct sockaddr*, socklen_t*)>("accept");
  return aeronet::test::TrackAcceptedFd(real(sockfd, addr, addrlen));
}

#if AERONET_WANT_SYS_OVERRIDES
// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) int accept4(int sockfd, struct sockaddr* addr, socklen_t* addrlen,
                                                               int flags) {
  if (auto act = aeronet::test::g_accept_actions.pop()) {
    return aeronet::test::PlayAction(*act);
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int, struct sockaddr*, socklen_t*, int)>("accept4");
  return aeronet::test::TrackAcceptedFd(real(sockfd, addr, addrlen, flags));
}
#endif  // AERONET_WANT_SYS_OVERRIDES

extern "C" __attribute__((no_sanitize("address"))) int connect(int sockfd, const struct sockaddr* addr,
                                                               // NOLINTNEXTLINE(misc-include-cleaner)
                                                               socklen_t addrlen) {
  if (auto act = aeronet::test::g_connect_actions.pop()) {
    return aeronet::test::PlayAction(*act);
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int, const struct sockaddr*, socklen_t)>("connect");
  aeronet::test::g_last_connect_fd.store(sockfd, std::memory_order_release);
  if (addr != nullptr && addr->sa_family == AF_INET) {
    sockaddr_in redirected{};
    if (aeronet::test::RedirectedConnectAddress(*reinterpret_cast<const sockaddr_in*>(addr), redirected)) {
      return real(sockfd, reinterpret_cast<const sockaddr*>(&redirected), sizeof(redirected));
    }
  }
  return real(sockfd, addr, addrlen);
}

#ifdef AERONET_LINUX
// The getaddrinfo interceptor of a sanitizer runtime, if any (null otherwise). ThreadSanitizer's one ignores the memory
// accesses inside getaddrinfo, that glibc synchronizes with internal locks it cannot see: the override below must call
// it, as calling the next getaddrinfo (from libc) would bypass it.
// NOLINTNEXTLINE
extern "C" __attribute__((weak)) int __interceptor_getaddrinfo(const char* node, const char* service,
                                                               const struct addrinfo* hints, struct addrinfo** res);
#endif

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) int getaddrinfo(const char* node, const char* service,
                                                                   const struct addrinfo* hints,
                                                                   struct addrinfo** res) {
  const int delayMs = aeronet::test::g_getaddrinfo_delay_ms.load(std::memory_order_acquire);
  if (delayMs > 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds{delayMs});
  }
  if (aeronet::test::g_getaddrinfo_held.load(std::memory_order_acquire)) {
    aeronet::test::g_getaddrinfo_nb_held.fetch_add(1U, std::memory_order_release);
    while (aeronet::test::g_getaddrinfo_held.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    aeronet::test::g_getaddrinfo_nb_held.fetch_sub(1U, std::memory_order_release);
  }
  // RFC 6761 section 6.4: resolution libraries should answer "invalid" names negatively right away. The system ones
  // may still query the DNS, which can stall for tens of seconds on CI runners.
  if (node != nullptr && aeronet::test::IsInvalidTldHost(node)) {
    return EAI_NONAME;
  }
  using GetaddrinfoFn = int (*)(const char*, const char*, const struct addrinfo*, struct addrinfo**);
#ifdef AERONET_LINUX
  static const GetaddrinfoFn real = __interceptor_getaddrinfo != nullptr
                                        ? &__interceptor_getaddrinfo
                                        : aeronet::test::ResolveNext<GetaddrinfoFn>("getaddrinfo");
#else
  static const GetaddrinfoFn real = aeronet::test::ResolveNext<GetaddrinfoFn>("getaddrinfo");
#endif
  return real(node, service, hints, res);
}

extern "C" __attribute__((no_sanitize("address"))) int getsockname(int sockfd, struct sockaddr* addr,
                                                                   // NOLINTNEXTLINE(misc-include-cleaner)
                                                                   socklen_t* addrlen) {
  if (auto act = aeronet::test::g_getsockname_actions.pop()) {
    return aeronet::test::PlayAction(*act);
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int, struct sockaddr*, socklen_t*)>("getsockname");
  return real(sockfd, addr, addrlen);
}

extern "C" __attribute__((no_sanitize("address"))) int shutdown(int sockfd, int how) {
  if (auto act = aeronet::test::g_shutdown_actions.pop()) {
    return aeronet::test::PlayAction(*act);
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int, int)>("shutdown");
  return real(sockfd, how);
}

#if AERONET_WANT_SYS_OVERRIDES
// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) int epoll_ctl(int epfd, int op, int fd, struct epoll_event* event) {
  // Only inject failures for ADD and MOD operations, each from its own queue, to allow the normal setup / teardown.
  std::optional<aeronet::test::EpollCtlAction> act;
  if (op == EPOLL_CTL_ADD) {
    act = aeronet::test::g_epoll_ctl_add_actions.pop();
  } else if (op == EPOLL_CTL_MOD) {
    // Check global persistent fail flag first
    if (aeronet::test::g_epoll_ctl_mod_fail.load(std::memory_order_acquire)) {
      aeronet::test::g_epoll_ctl_mod_fail_count.fetch_add(1, std::memory_order_relaxed);
      errno = aeronet::test::g_epoll_ctl_mod_fail_errno.load(std::memory_order_relaxed);
      return -1;
    }
    act = aeronet::test::g_epoll_ctl_actions.pop();
  }
  if (act && act->ret != 0) {
    errno = act->err;
    return -1;
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int, int, int, struct epoll_event*)>("epoll_ctl");
  return real(epfd, op, fd, event);
}

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) int epoll_create1(int flags) {
  auto action = aeronet::test::g_epoll_create_actions.pop();
  if (action && action->fail) {
    errno = action->err;
    return -1;
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int)>("epoll_create1");
  return real(flags);
}

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) int epoll_wait(int epfd, struct epoll_event* events, int maxevents,
                                                                  int timeout) {
  if (const auto action = aeronet::test::PopEpollWaitAction()) {
    if (action->kind == aeronet::test::EpollWaitAction::Kind::Error) {
      errno = action->err;
      return -1;
    }
    const std::size_t limit = std::min(static_cast<std::size_t>(action->result), static_cast<std::size_t>(maxevents));
    for (uint32_t i = 0; i < limit && i < action->events.size(); ++i) {
      events[i] = action->events[i];
    }
    return action->result;
  }
  static const auto real = aeronet::test::ResolveNext<int (*)(int, struct epoll_event*, int, int)>("epoll_wait");
  return real(epfd, events, maxevents, timeout);
}

namespace aeronet::test {
inline KeyedActionQueue<int, IoAction> g_recvmsg_actions;

// A notification read from the socket error queue by the recvmsg(MSG_ERRQUEUE) override (see
// PushErrQueueNotification()). The defaults describe a zerocopy completion of the sends 'first' to 'last'.
struct ErrQueueNotification {
  uint32_t first{0};                      // ee_info
  uint32_t last{0};                       // ee_data
  uint8_t code{0};                        // ee_code (SO_EE_CODE_ZEROCOPY_COPIED)
  uint8_t origin{SO_EE_ORIGIN_ZEROCOPY};  // ee_origin
  uint32_t errnoValue{0};                 // ee_errno
  int level{SOL_IP};                      // cmsg_level (SOL_IPV6 for IPv6 sockets)
  int type{IP_RECVERR};                   // cmsg_type (IPV6_RECVERR for IPv6 sockets)
  bool controlMessage{true};              // whether a control message is returned at all
};

inline KeyedActionQueue<int, ErrQueueNotification> g_errqueue_notifications;

// Queue a notification returned by the next recvmsg(fd, MSG_ERRQUEUE) call (before the g_recvmsg_actions).
inline void PushErrQueueNotification(int fd, ErrQueueNotification notification) {
  g_errqueue_notifications.push(fd, notification);
}
}  // namespace aeronet::test

extern "C" __attribute__((no_sanitize("address"))) ssize_t recvmsg(int fd, struct msghdr* msg, int flags) {
  if ((flags & MSG_ERRQUEUE) != 0) {
    if (auto notification = ::aeronet::test::g_errqueue_notifications.pop(fd)) {
      if (!notification->controlMessage ||
          // NOLINTNEXTLINE(misc-include-cleaner)
          msg->msg_controllen < static_cast<socklen_t>(CMSG_LEN(sizeof(struct sock_extended_err)))) {
        msg->msg_controllen = 0;
        return 0;
      }
      auto* cmsg = reinterpret_cast<struct cmsghdr*>(msg->msg_control);
      cmsg->cmsg_len = CMSG_LEN(sizeof(struct sock_extended_err));
      cmsg->cmsg_level = notification->level;
      cmsg->cmsg_type = notification->type;
      auto* serr = reinterpret_cast<struct sock_extended_err*>(CMSG_DATA(cmsg));
      std::memset(serr, 0, sizeof(*serr));
      serr->ee_errno = notification->errnoValue;
      serr->ee_origin = notification->origin;
      serr->ee_code = notification->code;
      serr->ee_info = notification->first;
      serr->ee_data = notification->last;
      msg->msg_controllen = cmsg->cmsg_len;
      msg->msg_flags = 0;
      return 0;
    }
  }
  if (auto act = ::aeronet::test::g_recvmsg_actions.pop(fd)) {
    if (act->first >= 0) {
      msg->msg_controllen = 0;
    }
    return ::aeronet::test::PlayIoAction(*act, ::aeronet::test::MessageBytes(*msg));
  }
  static const auto real = aeronet::test::ResolveNext<ssize_t (*)(int, struct msghdr*, int)>("recvmsg");
  return real(fd, msg, flags);
}
#endif  // AERONET_WANT_SYS_OVERRIDES

#endif  // AERONET_WANT_SOCKET_OVERRIDES

#if defined(AERONET_WANT_GETRANDOM_OVERRIDES) && defined(AERONET_LINUX)
#include <sys/random.h>

#include <algorithm>
#include <cerrno>

namespace aeronet::test {
// Actions of the next getrandom() calls: a return value >= 0 limits the bytes written by the real getrandom() (a short
// read), -1 fails with the errno.
inline ActionQueue<IoAction> g_getrandom_actions;
}  // namespace aeronet::test

// NOLINTNEXTLINE
extern "C" __attribute__((no_sanitize("address"))) ssize_t getrandom(void* buf, size_t buflen, unsigned int flags) {
  if (auto act = aeronet::test::g_getrandom_actions.pop()) {
    auto [ret, err] = *act;
    if (ret < 0) {
      errno = err;
      return -1;
    }
    buflen = std::min(buflen, static_cast<size_t>(ret));
  }
  static const auto real = aeronet::test::ResolveNext<ssize_t (*)(void*, size_t, unsigned int)>("getrandom");
  return real(buf, buflen, flags);
}
#endif  // AERONET_WANT_GETRANDOM_OVERRIDES && AERONET_LINUX
