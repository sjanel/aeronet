#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>

#include "aeronet/amc-type-traits.hpp"
#include "aeronet/base-fd.hpp"
#include "aeronet/mime-mappings.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timedef.hpp"

namespace aeronet {

class File {
 public:
  enum class OpenMode : uint8_t { ReadOnly };

  // How TryOpen() looks a path up. Each restriction fails with another errno than the given one on the systems that do
  // not support it: only Linux does, since 5.6 for the links, and 5.12.
  struct PathLookup {
    bool refuseLinks{false};  // fails with ELOOP if the path has a symbolic link, in its directories included
    bool onlyCached{false};   // fails with EAGAIN rather than read a directory or an inode from the disk
  };

  // Whether the page cache holds a region of a file.
  enum class LoadState : uint8_t {
    Loaded,
    NotLoaded,
    Unknown,  // the system cannot tell: overlayfs, some network file systems, and Windows
  };

  static constexpr std::size_t kError = std::numeric_limits<std::size_t>::max();

  // Returned by readLoadedAt() only.
  static constexpr std::size_t kNotLoaded = kError - 1U;

 private:
  struct Identity {
    uint64_t device{};
    uint64_t inode{};

    bool operator==(const Identity&) const noexcept = default;
  };

 public:
  static constexpr std::size_t kIdentitySize = sizeof(Identity);

  // Default-constructed File is closed / empty.
  File() noexcept = default;

  // Open a file by path. Throws on error.
  // On success, the returned File owns the underlying descriptor and will close it on destruction.
  // On failure, operator bool() returns false.
  explicit File(const std::string& path, OpenMode mode = OpenMode::ReadOnly) : File(path.c_str(), mode) {}

  // Open a file by path. Throws on error.
  // On success, the returned File owns the underlying descriptor and will close it on destruction.
  // On failure, operator bool() returns false.
  explicit File(std::string_view path, OpenMode mode = OpenMode::ReadOnly);

  // Open a file by path (must be null-terminated). Throws on error.
  // On success, the returned File owns the underlying descriptor and will close it on destruction.
  // On failure, operator bool() returns false.
  explicit File(const char* path, OpenMode mode = OpenMode::ReadOnly);

  // Open a null-terminated path that may well not exist: a failure is not logged, and leaves its reason in errno. The
  // content type is not detected (see detectedContentType()).
  [[nodiscard]] static File TryOpen(const char* path) noexcept { return TryOpen(path, PathLookup{}); }
  [[nodiscard]] static File TryOpen(const char* path, PathLookup lookup) noexcept;

  // Read the metadata of the file at a null-terminated path (symbolic links followed) without opening it: the returned
  // File has no descriptor. Its size() is kError if they cannot be read, and always on Windows.
  [[nodiscard]] static File TryStat(const char* path) noexcept;

  // Copy: the copy owns its own descriptor to the same underlying file, duplicated (dup) on POSIX, and reopened on
  // Windows so that the copy also has its own file position (readAt() and sendfile position the file there).
  // size()/lastModified()/detectedContentType() metadata is copied as-is from the source (not re-queried), since it
  // describes the same file at the same open-time snapshot.
  // If duplication fails, the resulting File behaves like a failed open: operator bool() is false, size() is
  // kError, lastModified() is the invalid sentinel.
  File(const File& rhs);
  File(File&&) noexcept = default;
  File& operator=(const File& rhs);
  File& operator=(File&&) noexcept = default;

  ~File() = default;

  // Returns true when the File currently holds an opened descriptor.
  explicit operator bool() const noexcept { return static_cast<bool>(_fd); }

  // Return the file size in bytes, at the time of opening.
  [[nodiscard]] std::size_t size() const noexcept { return _fileSize; }

  // Return the last modification time captured from the same fstat() performed at open time, clamped to the range of
  // SysTimePoint (see SaturatedSysTimePoint()).
  // Returns kInvalidTimePoint if the metadata could not be obtained (in which case the File is also closed).
  [[nodiscard]] SysTimePoint lastModified() const noexcept { return _mtime; }

  // Tell whether the opened descriptor is a regular file (not a directory, a FIFO, a device...), from the same fstat()
  // performed at open time. A read-only File is opened without blocking (O_NONBLOCK on POSIX), so that a path replaced
  // by a FIFO after its type was checked is detected here, instead of blocking the opening.
  [[nodiscard]] bool isRegularFile() const noexcept { return _isRegularFile; }

  // Writes file's current descriptor identity and metadata to pData, returning the pointer past the last written byte.
  // pData must point to a buffer of at least kIdentitySize bytes.
  // An invalid result means fstat failed.
  char* appendIdentityData(char* pData) const noexcept;

  // Tell whether the null-terminated 'path' (symbolic links followed) currently designates this opened file: same
  // device and inode (volume and file index on Windows). False when the path cannot be queried.
  [[nodiscard]] bool isAtPath(const char* path) const noexcept;

  // Tell whether both opened files are the same one: same device and inode (volume and file index on Windows).
  [[nodiscard]] bool isSameFile(const File& other) const noexcept { return _identity == other._identity; }

  // Read up to dst.size() bytes starting at the given absolute offset.
  // Uses pread() so it does not modify the file's current offset.
  // Returns the number of bytes read (0 on EOF). Returns kError on error.
  [[nodiscard]] std::size_t readAt(std::span<std::byte> dst, std::size_t offset) const;

  // As readAt(), but never waits for the disk: returns kNotLoaded if the page cache does not hold the whole region
  // (errno is then error::kWouldBlock), if the system cannot tell (EOPNOTSUPP, see LoadState::Unknown), or if readAt()
  // is to be called instead (another errno). dst is then unspecified.
  [[nodiscard]] std::size_t readLoadedAt(std::span<std::byte> dst, std::size_t offset) const noexcept;

  // Tell whether a region (not empty, within the file) most likely is in the page cache, from its first byte, and its
  // last one if it is large: the page cache reads and drops the pages of a file by groups. Loaded also for the files in
  // memory (tmpfs), on error, that readAt() reports, and on macOS, where nothing is loaded in the background. Always
  // Unknown on Windows.
  // A missing byte is read by the kernel meanwhile: once NotLoaded, only load() tells when the whole region is loaded.
  [[nodiscard]] LoadState loadState(std::size_t offset, std::size_t length) const noexcept;

  // Load a region in the page cache, waiting for the disk, and on Linux start loading the next three ones, of the same
  // length: a file loaded region by region is then read from the disk as fast as at once. Stops at the first error,
  // that readAt() reports.
  void load(std::size_t offset, std::size_t length) const noexcept;

  // Returns the probable content type based on the file extension.
  // If not found, or for a file opened by TryOpen(), return 'application/octet-stream'.
  [[nodiscard]] std::string_view detectedContentType() const;

  using trivially_relocatable = amc::is_trivially_relocatable<BaseFd>::type;

 private:
  friend struct ConnectionState;
  // The socket transports stream a file body straight to the socket via sendfile(2) and need the raw fd.
  friend class SocketTransportState;

  // Returns the raw underlying file descriptor. Valid only when BaseFd is opened.
  // The caller does NOT take ownership of the descriptor; the File instance remains
  // responsible for closing it (unless you explicitly adopt the fd elsewhere first).
  [[nodiscard]] NativeHandle fd() const noexcept { return _fd.fd(); }

  BaseFd _fd;
  MIMETypeIdx _mimeMappingIdx = kUnknownMIMEMappingIdx;
  bool _isRegularFile{false};  // in the padding before _identity
  Identity _identity;
  std::size_t _fileSize{kError};
  SysTimePoint _mtime{kInvalidTimePoint};
};

}  // namespace aeronet
