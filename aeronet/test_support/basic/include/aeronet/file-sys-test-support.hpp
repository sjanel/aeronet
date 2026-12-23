#pragma once

#ifdef AERONET_POSIX
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <string_view>

#include "aeronet/sys-test-support.hpp"

namespace aeronet::test {

struct ReadAction {
  enum class Kind : std::uint8_t { Error };
  Kind kind{Kind::Error};
  int err{0};
};

[[nodiscard]] inline ReadAction ReadErr(int err) { return ReadAction{ReadAction::Kind::Error, err}; }

inline test::KeyedActionQueue<std::string, ReadAction> gReadOverrides;
inline test::KeyedActionQueue<std::string, int> gLseekErrnos;
inline test::KeyedActionQueue<std::string, std::int64_t> gFstatSizes;
inline test::KeyedActionQueue<std::string, int> gFcntlErrnos;

inline void ResetFsHooks() {
  gReadOverrides.reset();
  gLseekErrnos.reset();
  gFstatSizes.reset();
  gFcntlErrnos.reset();
  ResetDupActions();
}

inline void SetReadActions(std::string_view path, std::initializer_list<ReadAction> actions) {
  gReadOverrides.setActions(std::string(path), actions);
}

inline void SetLseekErrors(std::string_view path, std::initializer_list<int> errs) {
  gLseekErrnos.setActions(std::string(path), errs);
}

inline void SetFcntlErrors(std::string_view path, std::initializer_list<int> errs) {
  gFcntlErrnos.setActions(std::string(path), errs);
}

class FileSyscallHookGuard {
 public:
  FileSyscallHookGuard() { ResetFsHooks(); }
  FileSyscallHookGuard(const FileSyscallHookGuard&) = delete;
  FileSyscallHookGuard& operator=(const FileSyscallHookGuard&) = delete;
  ~FileSyscallHookGuard() { ResetFsHooks(); }
};

}  // namespace aeronet::test

#ifdef AERONET_POSIX
// NOLINTBEGIN(misc-definitions-in-headers): interposers, defined once per test binary

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreserved-identifier"
#elifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpragmas"
#endif

// NOLINTNEXTLINE(bugprone-reserved-identifier,clang-diagnostic-reserved-identifier)
extern "C" ssize_t read(int __fd, void* __buf, size_t __nbytes) {
  static const auto real_read = aeronet::test::ResolveNext<ssize_t (*)(int, void*, size_t)>("read");
  const auto action = aeronet::test::PopPathAction(aeronet::test::gReadOverrides, __fd);
  if (action && action->kind == aeronet::test::ReadAction::Kind::Error) {
    errno = action->err;
    return -1;
  }
  return real_read(__fd, __buf, __nbytes);
}

// Not noexcept, as the other overrides: glibc declares lseek noexcept, musl does not, and Clang refuses a definition
// adding noexcept (it accepts one without it after the noexcept declaration of a C function in a system header).
// NOLINTNEXTLINE(bugprone-reserved-identifier,clang-diagnostic-reserved-identifier)
extern "C" off_t lseek(int __fd, off_t __offset, int __whence) {
  static const auto real_lseek = aeronet::test::ResolveNext<off_t (*)(int, off_t, int)>("lseek");
  if (const auto err = aeronet::test::PopPathAction(aeronet::test::gLseekErrnos, __fd)) {
    errno = *err;
    return static_cast<off_t>(-1);
  }
  return real_lseek(__fd, __offset, __whence);
}

// NOLINTNEXTLINE(bugprone-reserved-identifier,clang-diagnostic-reserved-identifier)
extern "C" int fstat(int __fd, struct stat* __buf) {
  static const auto real_fstat = aeronet::test::ResolveNext<int (*)(int, struct stat*)>("fstat");
  if (const auto size = aeronet::test::PopPathAction(aeronet::test::gFstatSizes, __fd)) {
    if (*size < 0) {
      // Negative value indicates an error code to return
      const int err = static_cast<int>(-*size);
      errno = err == 0 ? EIO : err;
      return -1;
    }
    // Assume caller provided a valid buffer (fstat requires a non-null buffer).
    // Set the st_size to the requested value and report success
    __buf->st_size = static_cast<off_t>(*size);
    return 0;
  }
  return real_fstat(__fd, __buf);
}

// NOLINTNEXTLINE(bugprone-reserved-identifier,clang-diagnostic-reserved-identifier)
extern "C" int fcntl(int __fd, int __cmd, ...) {
  static const auto real_fcntl = aeronet::test::ResolveNext<int (*)(int, int, ...)>("fcntl");
  const auto err = aeronet::test::PopPathAction(aeronet::test::gFcntlErrnos, __fd);
  if (err && __cmd == F_DUPFD_CLOEXEC) {
    errno = *err == 0 ? EBADF : *err;
    return -1;
  }

  va_list ap;
  va_start(ap, __cmd);
  int arg = va_arg(ap, int);
  va_end(ap);
  return real_fcntl(__fd, __cmd, arg);
}

#ifdef __clang__
#pragma clang diagnostic pop
#elifdef __GNUC__
#pragma GCC diagnostic pop
#endif

// NOLINTEND(misc-definitions-in-headers)
#endif  // AERONET_POSIX