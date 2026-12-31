#include "aeronet/file.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef AERONET_LINUX
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#if defined(SYS_openat2) && __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#ifdef RESOLVE_CACHED
#define AERONET_HAS_OPENAT2
#endif
#endif
#endif

#ifdef AERONET_POSIX
#include <unistd.h>
#elifdef AERONET_WINDOWS
#include <io.h>
#include <windows.h>

#include <memory>
#include <new>
#endif

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/base-fd.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/log-escape.hpp"
#include "aeronet/log.hpp"
#include "aeronet/mime-mappings.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/system-error-message.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timedef.hpp"

namespace aeronet {

namespace {

#ifdef AERONET_POSIX
// O_NONBLOCK has no effect on regular files, but the opening of a FIFO (or of some devices) does not block until a
// writer comes (see File::isRegularFile()).
constexpr int kReadOnlyFlags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
#elifdef AERONET_WINDOWS
constexpr int kReadOnlyFlags = _O_RDONLY | _O_BINARY;
#endif

inline BaseFd OpenFileBaseFd(const char* path) noexcept {
#ifdef AERONET_POSIX
  return BaseFd(::open(path, kReadOnlyFlags));
#elifdef AERONET_WINDOWS
  return BaseFd(static_cast<NativeHandle>(_open(path, kReadOnlyFlags)), BaseFd::HandleKind::CrtFd);
#endif
}

inline BaseFd CreateFileBaseFd(const char* path, File::OpenMode mode) {
  if (mode != File::OpenMode::ReadOnly) {
    throw std::invalid_argument("Unsupported File::OpenMode");
  }
  BaseFd fd = OpenFileBaseFd(path);
  if (!fd) [[unlikely]] {
    log::error("Unable to open file '{}' (error {}: {})", LogEscaped(path), errno, SystemErrorMessage(errno));
  }
  return fd;
}

inline BaseFd OpenFileBaseFd([[maybe_unused]] const char* path, [[maybe_unused]] File::PathLookup lookup) noexcept {
#ifdef AERONET_HAS_OPENAT2
  open_how how{};
  how.flags = static_cast<decltype(how.flags)>(kReadOnlyFlags);
  how.resolve = (lookup.refuseLinks ? RESOLVE_NO_SYMLINKS : 0U) | (lookup.onlyCached ? RESOLVE_CACHED : 0U);
  return BaseFd(static_cast<int>(::syscall(SYS_openat2, AT_FDCWD, path, &how, sizeof(how))));
#else
  errno = ENOSYS;
  return BaseFd();
#endif
}

#ifdef AERONET_POSIX
inline void ReadStat(const struct stat& st, std::size_t& sizeOut, SysTimePoint& mtimeOut, auto& identity,
                     bool& isRegularOut) {
  identity.device = static_cast<uint64_t>(st.st_dev);
  identity.inode = static_cast<uint64_t>(st.st_ino);
  isRegularOut = S_ISREG(st.st_mode);
  sizeOut = static_cast<std::size_t>(st.st_size);
  // POSIX names the modification-time timespec `st_mtim`; Apple/BSD name it `st_mtimespec`.
#ifdef AERONET_MACOS
  const auto& mtimespec = st.st_mtimespec;
#else
  const auto& mtimespec = st.st_mtim;
#endif
  mtimeOut =
      SaturatedSysTimePoint(static_cast<std::int64_t>(mtimespec.tv_sec), static_cast<std::int64_t>(mtimespec.tv_nsec));
}
#endif

// Stat the descriptor once, filling size, last-modification time, identity and type. On failure the descriptor is
// closed, the size is set to File::kError and the mtime is left at the kInvalidTimePoint sentinel.
inline void StatFile(BaseFd& fd, std::size_t& sizeOut, SysTimePoint& mtimeOut, auto& identity, bool& isRegularOut) {
#ifdef AERONET_POSIX
  struct stat st{};
  if (fd && ::fstat(fd.fd(), &st) == 0) {
    ReadStat(st, sizeOut, mtimeOut, identity, isRegularOut);
    return;
  }
#elifdef AERONET_WINDOWS
  HANDLE handle = fd ? reinterpret_cast<HANDLE>(_get_osfhandle(static_cast<int>(fd.fd()))) : INVALID_HANDLE_VALUE;
  if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(handle, &info)) {
      identity.device = static_cast<uint64_t>(info.dwVolumeSerialNumber);
      identity.inode = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
      isRegularOut = ::GetFileType(handle) == FILE_TYPE_DISK &&
                     (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) == 0;
      sizeOut = static_cast<std::size_t>((static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow);

      ULARGE_INTEGER uli{};
      uli.LowPart = info.ftLastWriteTime.dwLowDateTime;
      uli.HighPart = info.ftLastWriteTime.dwHighDateTime;
      constexpr uint64_t kFileTimeToUnixEpoch100ns = 116444736000000000ULL;
      constexpr int64_t kTicksPerSecond = 10'000'000;
      // Whole seconds rounded down (the sub-second part is non-negative), then saturated to the SysTimePoint range.
      const int64_t ticks = static_cast<int64_t>(uli.QuadPart - kFileTimeToUnixEpoch100ns);
      int64_t secondsSinceEpoch = ticks / kTicksPerSecond;
      int64_t subSecondTicks = ticks % kTicksPerSecond;
      if (subSecondTicks < 0) {
        subSecondTicks += kTicksPerSecond;
        --secondsSinceEpoch;
      }
      mtimeOut = SaturatedSysTimePoint(secondsSinceEpoch, subSecondTicks * 100);
      return;
    }
  }
#endif
  fd.close();
  sizeOut = File::kError;
}

inline BaseFd DuplicateFileBaseFd(const BaseFd& src) {
  if (!src) {
    return BaseFd();
  }
#ifdef AERONET_POSIX
  const int fd = ::fcntl(src.fd(), F_DUPFD_CLOEXEC, 0);
  if (fd == -1) [[unlikely]] {
    log::error("Unable to duplicate file descriptor {} (error {}: {})", src.fd(), errno, SystemErrorMessage(errno));
  }
  return BaseFd(fd);
#elifdef AERONET_WINDOWS
  // A duplicated handle (_dup) would share the file object, hence the file position, with its source. Unlike POSIX
  // pread(), readAt() positions the file before reading it, so copies used concurrently (a cached File copied into the
  // responses of several server threads, say) would race on that position: reopen the file instead, so that the copy
  // has a file object of its own.
  const HANDLE srcHandle = reinterpret_cast<HANDLE>(_get_osfhandle(static_cast<int>(src.fd())));
  const HANDLE handle =
      ::ReOpenFile(srcHandle, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
  if (handle == INVALID_HANDLE_VALUE) [[unlikely]] {
    const auto err = static_cast<int>(::GetLastError());
    log::error("Unable to reopen file descriptor {} (error {}: {})", static_cast<int>(src.fd()), err,
               SystemErrorMessage(err));
    return BaseFd();
  }
  const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDONLY | _O_BINARY);
  if (fd == -1) [[unlikely]] {
    log::error("Unable to associate a file descriptor to the reopened file descriptor {} (error {}: {})",
               static_cast<int>(src.fd()), errno, SystemErrorMessage(errno));
    ::CloseHandle(handle);
    return BaseFd();
  }
  return BaseFd(static_cast<NativeHandle>(fd), BaseFd::HandleKind::CrtFd);
#endif
}

#ifdef AERONET_LINUX
// Read at most 'length' bytes without waiting for the disk. The error is EOPNOTSUPP only if the file system may have to
// read them from a disk, and cannot tell: 0 for the ones in memory.
inline ssize_t ReadNoWait(int fd, std::byte* pData, std::size_t length, std::size_t offset) noexcept {
  const iovec ioVec{pData, length};
  const auto readResult = ::preadv2(fd, &ioVec, 1, static_cast<off_t>(offset), RWF_NOWAIT);
  if (readResult == -1 && errno == EOPNOTSUPP) {
    // TMPFS_MAGIC and RAMFS_MAGIC of linux/magic.h
    static constexpr uint32_t kTmpfsMagic = 0x01021994;
    static constexpr uint32_t kRamfsMagic = 0x858458f6;
    struct statfs st{};
    const auto type = ::fstatfs(fd, &st) == 0 ? static_cast<uint32_t>(st.f_type) : 0U;
    errno = type == kTmpfsMagic || type == kRamfsMagic ? 0 : EOPNOTSUPP;
  }
  return readResult;
}
#endif

}  // namespace

File::File(std::string_view path, OpenMode mode) : File(std::string(path).c_str(), mode) {}

File::File(const char* path, OpenMode mode)
    : _fd(CreateFileBaseFd(path, mode)), _mimeMappingIdx(DetermineMIMETypeIdx(path)) {
  StatFile(_fd, _fileSize, _mtime, _identity, _isRegularFile);
}

File File::TryOpen(const char* path, PathLookup lookup) noexcept {
  File file;
  file._fd = lookup.refuseLinks || lookup.onlyCached ? OpenFileBaseFd(path, lookup) : OpenFileBaseFd(path);
  StatFile(file._fd, file._fileSize, file._mtime, file._identity, file._isRegularFile);
  return file;
}

File File::TryStat([[maybe_unused]] const char* path) noexcept {
  File file;
#ifdef AERONET_POSIX
  struct stat st{};
  if (::stat(path, &st) == 0) {
    ReadStat(st, file._fileSize, file._mtime, file._identity, file._isRegularFile);
  }
#endif
  return file;
}

File::File(const File& rhs)
    : _fd(DuplicateFileBaseFd(rhs._fd)),
      _mimeMappingIdx(rhs._mimeMappingIdx),
      _isRegularFile(rhs._isRegularFile),
      _identity(rhs._identity),
      _fileSize(_fd ? rhs._fileSize : kError),
      _mtime(_fd ? rhs._mtime : SysTimePoint::max()) {}

File& File::operator=(const File& rhs) {
  if (this != &rhs) {
    BaseFd newFd = DuplicateFileBaseFd(rhs._fd);
    _mimeMappingIdx = rhs._mimeMappingIdx;
    _isRegularFile = rhs._isRegularFile;
    _identity = rhs._identity;
    _fileSize = newFd ? rhs._fileSize : kError;
    _mtime = newFd ? rhs._mtime : SysTimePoint::max();
    _fd = std::move(newFd);  // old fd (if any) closed by BaseFd's move-assignment
  }
  return *this;
}

char* File::appendIdentityData(char* pData) const noexcept {
  std::memcpy(pData, reinterpret_cast<const char*>(&_identity), sizeof(_identity));
  return pData + sizeof(_identity);
}

bool File::isAtPath(const char* path) const noexcept {
  if (!_fd) {
    return false;
  }
#ifdef AERONET_POSIX
  return isSameFile(TryStat(path));
#elifdef AERONET_WINDOWS
  // No access right is requested: only the file information is read (FILE_FLAG_BACKUP_SEMANTICS opens directories too).
  const HANDLE handle = ::CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  BY_HANDLE_FILE_INFORMATION info{};
  const bool sameFile = ::GetFileInformationByHandle(handle, &info) &&
                        static_cast<uint64_t>(info.dwVolumeSerialNumber) == _identity.device &&
                        ((static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow) == _identity.inode;
  ::CloseHandle(handle);
  return sameFile;
#endif
}

std::size_t File::readAt(std::span<std::byte> dst, std::size_t offset) const {
  std::size_t totalRead = 0;
  while (totalRead < dst.size()) {
    const std::span<std::byte> remaining = dst.subspan(totalRead);
    const std::size_t curOffset = offset + totalRead;
#ifdef AERONET_POSIX
    const auto readResult = ::pread(_fd.fd(), remaining.data(), remaining.size(), static_cast<off_t>(curOffset));
#elifdef AERONET_WINDOWS
    // Unlike pread(), which fails with EBADF, the CRT terminates the process (invalid parameter handler) on a closed
    // fd.
    if (!_fd) [[unlikely]] {
      log::error("Unable to read a closed file (offset {}, len {})", curOffset, remaining.size());
      return kError;
    }
    // Windows has no pread(); emulate by seeking + reading (each File, copies included, has its own file position).
    if (_lseeki64(static_cast<int>(_fd.fd()), static_cast<__int64>(curOffset), SEEK_SET) == -1) {
      log::error("Unable to seek file (fd {}, offset {}): error {}: {}", static_cast<int>(_fd.fd()), curOffset, errno,
                 SystemErrorMessage(errno));
      return kError;
    }
    const auto readResult =
        _read(static_cast<int>(_fd.fd()), remaining.data(), static_cast<unsigned int>(remaining.size()));
#endif
    if (readResult < 0) {
      if (errno == error::kInterrupted) {
        continue;  // retry the same (unadvanced) remaining span
      }
      log::error("Unable to pread file (fd {}, offset {}, len {}): error {}: {}", _fd.fd(), curOffset, remaining.size(),
                 errno, SystemErrorMessage(errno));
      return kError;
    }
    if (readResult == 0) {
      // End of file reached before filling dst entirely.
      break;
    }
    totalRead += static_cast<std::size_t>(readResult);
  }
  return totalRead;
}

std::size_t File::readLoadedAt([[maybe_unused]] std::span<std::byte> dst,
                               [[maybe_unused]] std::size_t offset) const noexcept {
#ifdef AERONET_LINUX
  std::size_t totalRead = 0;
  while (totalRead < dst.size()) {
    const auto readResult = ReadNoWait(_fd.fd(), dst.data() + totalRead, dst.size() - totalRead, offset + totalRead);
    if (readResult == 0) {
      break;  // end of file
    }
    if (readResult > 0) {
      totalRead += static_cast<std::size_t>(readResult);
    } else if (errno != error::kInterrupted) {
      return kNotLoaded;
    }
  }
  return totalRead;
#elifdef AERONET_WINDOWS
  errno = _fd ? EOPNOTSUPP : EBADF;
  return kNotLoaded;
#else
  errno = ENOSYS;
  return kNotLoaded;
#endif
}

File::LoadState File::loadState([[maybe_unused]] std::size_t offset,
                                [[maybe_unused]] std::size_t length) const noexcept {
  assert(length != 0);
#ifdef AERONET_LINUX
  // The default read-ahead of the kernel.
  static constexpr std::size_t kMaxGroupSize = 128UL << 10U;
  const auto byteState = [this](std::size_t pos) {
    std::byte byte;
    if (ReadNoWait(_fd.fd(), &byte, 1U, pos) != -1) {
      return LoadState::Loaded;
    }
    if (errno == error::kWouldBlock) {
      return LoadState::NotLoaded;
    }
    return errno == EOPNOTSUPP ? LoadState::Unknown : LoadState::Loaded;
  };
  const LoadState state = byteState(offset);
  return state == LoadState::Loaded && length > kMaxGroupSize ? byteState(offset + length - 1U) : state;
#elifdef AERONET_WINDOWS
  // An overlapped ReadFile() does not tell it either: it is pending even if the bytes are in the page cache, and
  // cancelling it waits for the disk.
  return LoadState::Unknown;
#else
  return LoadState::Loaded;
#endif
}

void File::load(std::size_t offset, std::size_t length) const noexcept {
  assert(_fd);
#ifdef AERONET_LINUX
  (void)::posix_fadvise(_fd.fd(), static_cast<off_t>(offset), static_cast<off_t>(4U * length), POSIX_FADV_WILLNEED);
#endif
  // Reading is the only way to wait for the pages.
#ifdef AERONET_WINDOWS
  // Without the read-ahead requested above on Linux, the size of the reads counts: a file of 300 KB takes 30% less time
  // than by 64 KiB. Too large for the stack.
  const std::size_t bufSize = std::min(length, std::size_t{512} << 10U);
  const std::unique_ptr<char[]> pBuf(new (std::nothrow) char[bufSize]);
  char* buf = pBuf.get();
  if (buf == nullptr) [[unlikely]] {
    return;
  }
#else
  char buf[32UL << 10U];
  static constexpr std::size_t bufSize = sizeof(buf);
#endif
  while (length != 0) {
    const int64_t nbRead = ReadOffset(_fd.fd(), buf, std::min(bufSize, length), offset);
    if (nbRead <= 0) {
      if (nbRead == -1 && LastSystemError() == error::kInterrupted) {
        continue;
      }
      break;
    }
    offset += static_cast<std::size_t>(nbRead);
    length -= static_cast<std::size_t>(nbRead);
  }
}

std::string_view File::detectedContentType() const {
  if (_mimeMappingIdx == kUnknownMIMEMappingIdx) {
    return http::ContentTypeApplicationOctetStream;
  }
  return kMIMEMappings[_mimeMappingIdx].mimeType;
}

}  // namespace aeronet
