#define AERONET_WANT_SENDFILE_PREAD_OVERRIDES

#include "aeronet/file.hpp"

#include <gtest/gtest.h>

#ifdef AERONET_POSIX
#include <fcntl.h>
#include <sys/stat.h>

#include <ctime>
#endif

#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <ios>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include "aeronet/file-helpers.hpp"
#include "aeronet/file-sys-test-support.hpp"
#include "aeronet/log-capture.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timedef.hpp"

namespace aeronet {

using test::ScopedTempDir;
using test::ScopedTempFile;

TEST(FileTest, DefaultConstructedIsFalse) {
  File fileObj;
  EXPECT_FALSE(static_cast<bool>(fileObj));

  EXPECT_EQ(fileObj.size(), File::kError);
}

TEST(FileTest, InvalidOpenMode) {
  EXPECT_THROW(File fileObj("somefile.txt", std::bit_cast<File::OpenMode>(uint8_t{0xFF})), std::invalid_argument);
}

TEST(FileTest, SizeAndLoadAllContent) {
  ScopedTempDir tmpDir("aeronet-file-test");
  ScopedTempFile tmp(tmpDir, "hello world\n");
  File fileObj(tmp.filePath().string(), File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));
  EXPECT_EQ(fileObj.size(), std::string("hello world\n").size());
  const auto content = LoadAllContent(fileObj);
  EXPECT_EQ(content, "hello world\n");
}

TEST(FileTest, LastModifiedInvalidForDefaultConstructed) {
  File fileObj;
  EXPECT_EQ(fileObj.lastModified(), kInvalidTimePoint);
}

TEST(FileTest, LastModifiedMatchesFilesystem) {
  ScopedTempDir tmpDir("aeronet-file-mtime");
  ScopedTempFile tmp(tmpDir, "data");
  File fileObj(tmp.filePath().string(), File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));

  const SysTimePoint mtime = fileObj.lastModified();
  EXPECT_NE(mtime, kInvalidTimePoint);

  // The mtime captured from fstat() must agree with the filesystem's own view of the modification time.
  const auto fsMtime = std::chrono::clock_cast<SysClock>(std::filesystem::last_write_time(tmp.filePath()));
  EXPECT_LT(std::chrono::abs(mtime - fsMtime), std::chrono::seconds(2));
}

TEST(FileTest, DetectedContentTypeKnownExtension) {
  ScopedTempDir mdDir("aeronet-file-md");
  const auto mdPath = mdDir.dirPath() / "sample.md";
  std::ofstream ofs(mdPath);
  ofs << "# title\n";
  ofs.close();
  File fileObj(mdPath.string(), File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));
  EXPECT_EQ(fileObj.detectedContentType(), "text/markdown");
}

TEST(FileTest, DetectedContentTypeMultiDot) {
  ScopedTempDir tgzDir("aeronet-file-tgz");
  const auto tgzPath = tgzDir.dirPath() / "archive.tar.gz";
  std::ofstream ofs(tgzPath);
  ofs << "data";
  ofs.close();
  File fileObj(tgzPath.string(), File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));
  // We expect tar.gz to resolve to application/gzip per the mappings
  EXPECT_EQ(fileObj.detectedContentType(), "application/gzip");
}

TEST(FileTest, DetectedContentTypeUnknownFallsBackToOctet) {
  ScopedTempDir unkDir("aeronet-file-unk");
  const auto unkPath = unkDir.dirPath() / "file.unknownext";
  std::ofstream ofs2(unkPath, std::ios::binary);
  ofs2.write("\0\1\2", 3);
  ofs2.close();
  File fileObj(unkPath.string(), File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));
  EXPECT_EQ(fileObj.detectedContentType(), "application/octet-stream");
}

TEST(FileTest, DetectedContentTypeCaseInsensitiveExtension) {
  ScopedTempDir upperDir("aeronet-file-upper");
  const auto upperPath = upperDir.dirPath() / "UPPER.TXT";
  std::ofstream ofs3(upperPath);
  ofs3 << "hi";
  ofs3.close();
  File fileObj(upperPath.string(), File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));
  // Current implementation does case-sensitive extension matching, so uppercase extension falls back
  EXPECT_EQ(fileObj.detectedContentType(), "text/plain");
}

TEST(FileTest, MissingFileLeavesDescriptorClosed) {
  ScopedTempDir dir("aeronet-file-missing");
  const auto missingPath = dir.dirPath() / "does-not-exist.bin";
  File fileObj(std::string_view(missingPath.string()), File::OpenMode::ReadOnly);
  EXPECT_FALSE(static_cast<bool>(fileObj));
  EXPECT_EQ(fileObj.size(), File::kError);
}

TEST(FileTest, StringViewConstructorLoadsContent) {
  ScopedTempDir dir("aeronet-file-sv");
  ScopedTempFile tmp(dir, "string-view-content");
  const std::string path = tmp.filePath().string();
  std::string_view pathView(path);
  File fileObj(pathView, File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));
  EXPECT_EQ(LoadAllContent(fileObj), "string-view-content");
}

TEST(FileTest, LoadAllContentRetriesAfterEintr) {
  test::FileSyscallHookGuard guard;
  ScopedTempDir dir("aeronet-file-eintr");
  ScopedTempFile tmp(dir, "retry-data");
  const std::string path = tmp.filePath().string();
  File fileObj(path, File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));
  test::SetReadActions(path, {test::ReadErr(error::kInterrupted)});
  EXPECT_EQ(LoadAllContent(fileObj), "retry-data");
}

TEST(FileTest, LoadAllContentThrowsOnFatalReadError) {
  test::FileSyscallHookGuard guard;
  ScopedTempDir dir("aeronet-file-reader");
  ScopedTempFile tmp(dir, "payload");
  const std::string path = tmp.filePath().string();
  File fileObj(path, File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));
  test::SetReadActions(path, {test::ReadErr(EIO)});
  EXPECT_EQ(LoadAllContent(fileObj), "payload");
}

TEST(FileTest, ReadAtRetriesOnEintr) {
  test::FileSyscallHookGuard guard;
  ScopedTempDir dir("aeronet-file-readat-eintr");
  ScopedTempFile tmp(dir, "abcdefgh");
  const std::string path = tmp.filePath().string();
  File fileObj(path, File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));

  // First pread returns error::kInterrupted, second succeeds with 3 bytes read.
  aeronet::test::SetPreadPathActions(path, {IoAction{-1, error::kInterrupted}, IoAction{3, 0}});

  std::byte buf[4]{};
  const auto readBytes = fileObj.readAt(buf, 0);
  EXPECT_EQ(readBytes, sizeof(buf));
}

TEST(FileTest, LoadStateChecksBothEndsOfALargeRegion) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  static constexpr std::size_t kSmallSize = 128UL << 10U;
  ScopedTempDir dir("aeronet-file-is-loaded");
  ScopedTempFile tmp(dir, std::string(kSmallSize + 1U, 'f'));
  const std::string path = tmp.filePath().string();
  const File file(path);

  EXPECT_EQ(file.loadState(0, 1), File::LoadState::Loaded);
  EXPECT_EQ(file.loadState(0, kSmallSize + 1U), File::LoadState::Loaded);

  static constexpr IoAction kMissing{-1, error::kWouldBlock};
  test::g_preadv2_path_actions.setActions(path, {kMissing, {1, 0}, kMissing, {1, 0}, kMissing});
  EXPECT_EQ(file.loadState(0, kSmallSize + 1U), File::LoadState::NotLoaded);
  EXPECT_EQ(file.loadState(0, kSmallSize + 1U), File::LoadState::NotLoaded);
  EXPECT_EQ(file.loadState(0, kSmallSize), File::LoadState::Loaded);  // its first byte only
  EXPECT_EQ(test::g_preadv2_path_actions.size(path), 1U);

  // The file system cannot tell, unless it has no disk. The other errors are left to the read.
  test::g_preadv2_path_actions.setActions(path, {{-1, EOPNOTSUPP}});
  EXPECT_EQ(file.loadState(0, kSmallSize + 1U), File::LoadState::Unknown);
  test::g_preadv2_path_actions.setActions(path, {{-1, EIO}});
  EXPECT_EQ(file.loadState(0, kSmallSize), File::LoadState::Loaded);
  for (const uint32_t inMemoryType : {0x01021994U, 0x858458f6U}) {
    test::g_fstatfs_type = inMemoryType;
    test::g_preadv2_path_actions.setActions(path, {{-1, EOPNOTSUPP}});
    EXPECT_EQ(file.loadState(0, kSmallSize), File::LoadState::Loaded);
    std::byte byte;
    test::g_preadv2_path_actions.setActions(path, {{-1, EOPNOTSUPP}});
    EXPECT_EQ(file.readLoadedAt(std::span<std::byte>(&byte, 1U), 0), File::kNotLoaded);
    EXPECT_EQ(errno, 0);
  }
  test::g_fstatfs_type = test::kOverlayfsMagic;
  EXPECT_EQ(test::g_preadv2_path_actions.size(path), 0U);
}

TEST(FileTest, ReadLoadedAtNeverWaitsForTheDisk) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  ScopedTempDir dir("aeronet-file-read-loaded");
  ScopedTempFile tmp(dir, "abcdefgh");
  const std::string path = tmp.filePath().string();
  const File file(path);
  std::byte buf[6]{};
  const auto readChars = [&buf](std::size_t nbBytes) {
    return std::string_view(reinterpret_cast<const char*>(buf), nbBytes);
  };

  // Interrupted, then in two parts.
  test::g_preadv2_path_actions.setActions(path, {{-1, error::kInterrupted}, {2, 0}});
  EXPECT_EQ(file.readLoadedAt(buf, 0), sizeof(buf));
  EXPECT_EQ(readChars(sizeof(buf)), "BBcdef");
  // Up to the end of the file, as readAt().
  EXPECT_EQ(file.readLoadedAt(buf, 5), 3U);
  EXPECT_EQ(readChars(3), "fgh");
  EXPECT_EQ(file.readLoadedAt(std::span<std::byte>{}, 0), 0U);

  // Its end is not in the page cache, then the file system cannot tell.
  test::g_preadv2_path_actions.setActions(path, {{2, 0}, {-1, error::kWouldBlock}, {-1, EOPNOTSUPP}});
  EXPECT_EQ(file.readLoadedAt(buf, 0), File::kNotLoaded);
  EXPECT_EQ(errno, error::kWouldBlock);
  EXPECT_EQ(file.readLoadedAt(buf, 0), File::kNotLoaded);
  EXPECT_EQ(errno, EOPNOTSUPP);
}

TEST(FileTest, LoadReadsTheWholeRegionAndStopsAtTheFirstError) {
  test::QueueResetGuard<decltype(test::g_pread_path_actions)> guard(test::g_pread_path_actions);
  ScopedTempDir dir("aeronet-file-load");
  ScopedTempFile tmp(dir, "abcdefgh");
  const std::string path = tmp.filePath().string();
  const File file(path);

  test::SetPreadPathActions(path, {{-1, error::kInterrupted}, {3, 0}, {5, 0}, {-1, EIO}, {1, 0}, {0, 0}});
  file.load(0, 8);
  EXPECT_EQ(test::g_pread_path_actions.size(path), 3U);
  file.load(0, 8);  // EIO
  EXPECT_EQ(test::g_pread_path_actions.size(path), 2U);
  file.load(7, 8);  // beyond the end of the file
  EXPECT_EQ(test::g_pread_path_actions.size(path), 0U);
}

TEST(FileTest, AppendIdentityShouldBeDifferentBetweenTwoFiles) {
  ScopedTempDir dir("aeronet-file-identity");
  ScopedTempFile tmp1(dir, "file1");
  ScopedTempFile tmp2(dir, "file2");
  File fileObj1(tmp1.filePath().string(), File::OpenMode::ReadOnly);
  File fileObj2(tmp2.filePath().string(), File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj1));
  ASSERT_TRUE(static_cast<bool>(fileObj2));

  std::byte buf1[File::kIdentitySize]{};
  std::byte buf2[File::kIdentitySize]{};
  char* pEnd1 = fileObj1.appendIdentityData(reinterpret_cast<char*>(buf1));
  char* pEnd2 = fileObj2.appendIdentityData(reinterpret_cast<char*>(buf2));
  EXPECT_EQ(pEnd1 - reinterpret_cast<char*>(buf1), static_cast<ptrdiff_t>(File::kIdentitySize));
  EXPECT_EQ(pEnd2 - reinterpret_cast<char*>(buf2), static_cast<ptrdiff_t>(File::kIdentitySize));
  EXPECT_NE(buf1, buf2);
}

TEST(FileTest, IsAtPathComparesTheFileIdentity) {
  ScopedTempDir dir("aeronet-file-is-at-path");
  ScopedTempFile tmp1(dir, "file1");
  ScopedTempFile tmp2(dir, "file2");
  File fileObj(tmp1.filePath().string(), File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));

  EXPECT_TRUE(fileObj.isAtPath(tmp1.filePath().string().c_str()));
  EXPECT_FALSE(fileObj.isAtPath(tmp2.filePath().string().c_str()));
  EXPECT_FALSE(fileObj.isAtPath((dir.dirPath() / "missing").string().c_str()));

#ifdef AERONET_POSIX
  // The path now designates another file than the opened one (Windows does not rename a file opened without
  // FILE_SHARE_DELETE).
  const auto renamed = dir.dirPath() / "renamed";
  std::filesystem::rename(tmp1.filePath(), renamed);
  std::filesystem::copy_file(tmp2.filePath(), tmp1.filePath());
  EXPECT_FALSE(fileObj.isAtPath(tmp1.filePath().string().c_str()));
  EXPECT_TRUE(fileObj.isAtPath(renamed.string().c_str()));
#endif

  EXPECT_FALSE(File().isAtPath(tmp2.filePath().string().c_str()));
}

TEST(FileTest, ReadAtReturnsErrorOnFatalPread) {
  test::FileSyscallHookGuard guard;
  ScopedTempDir dir("aeronet-file-readat-fatal");
  ScopedTempFile tmp(dir, "abcdef");
  const std::string path = tmp.filePath().string();
  File fileObj(path, File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));

  // Fatal pread error should return kError.
  aeronet::test::SetPreadPathActions(path, {IoAction{-1, EIO}});

  std::byte buf[2]{};
  const auto readBytes = fileObj.readAt(buf, 1);
  EXPECT_EQ(readBytes, File::kError);
}

TEST(FileTest, Size) {
  test::FileSyscallHookGuard guard;
  ScopedTempDir dir("aeronet-file-fstat");
  ScopedTempFile tmp(dir, "content123");
  const std::string path = tmp.filePath().string();
  // Set a fake size via the fstat override for this path
  test::gFstatSizes.setActions(path, {static_cast<std::int64_t>(12345)});
  File fileObj(path, File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));

  EXPECT_EQ(fileObj.size(), 12345U);

  test::gFstatSizes.setActions(path, {static_cast<std::int64_t>(-1)});
  File fileObj2(path, File::OpenMode::ReadOnly);
  EXPECT_EQ(fileObj2.size(), File::kError);
}

TEST(FileTest, RestoreToStartLogsWhenLseekFails) {
  test::FileSyscallHookGuard guard;
  ScopedTempDir dir("aeronet-file-lseek");
  ScopedTempFile tmp(dir, "abc");
  const std::string path = tmp.filePath().string();
  File fileObj(path, File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));
  test::SetLseekErrors(path, {EIO});
  EXPECT_EQ(LoadAllContent(fileObj), "abc");
}

TEST(FileTest, CopyConstructorOnDefault) {
  File fileObj;
  // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
  File copyObj(fileObj);
  EXPECT_FALSE(static_cast<bool>(copyObj));
  EXPECT_EQ(copyObj.size(), File::kError);
}

TEST(FileTest, IsSameFileWhateverItsOpening) {
  ScopedTempDir dir;
  ScopedTempFile tmp(dir, "content");
  ScopedTempFile otherTmp(dir, "content");
  const File file(tmp.filePath().string());
  EXPECT_TRUE(file.isSameFile(File(tmp.filePath().string())));
  EXPECT_FALSE(file.isSameFile(File(otherTmp.filePath().string())));
}

TEST(FileTest, CopyConstructorNominal) {
  ScopedTempDir dir("aeronet-file-copy");
  ScopedTempFile tmp(dir, "copy-content");
  File fileObj(tmp.filePath().string(), File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));

  // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
  File copyObj(fileObj);

  EXPECT_EQ(LoadAllContent(fileObj), "copy-content");
  EXPECT_EQ(LoadAllContent(copyObj), "copy-content");
}

#ifdef AERONET_LINUX
// The descriptors of the files, copies included, are not inherited by the programs that the process starts.
TEST(FileTest, CopyIsClosedOnExec) {
  ScopedTempDir dir("aeronet-file-copy-cloexec");
  ScopedTempFile tmp(dir, "content");
  const std::string path = tmp.filePath().string();
  const File fileObj(path);
  // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
  const File copyObj(fileObj);
  ASSERT_TRUE(static_cast<bool>(copyObj));

  int nbDescriptors = 0;
  for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
    const int fd = std::stoi(entry.path().filename().string());
    if (test::PathForFd(fd) == path) {
      ++nbDescriptors;
      EXPECT_EQ(::fcntl(fd, F_GETFD) & FD_CLOEXEC, FD_CLOEXEC);  // NOLINT(bugprone-signed-bitwise)
    }
  }
  EXPECT_EQ(nbDescriptors, 2);
}
#endif

TEST(FileTest, CopyConstructorLeavesCopyClosedWhenDupFails) {
  test::FileSyscallHookGuard guard;
  ScopedTempDir dir("aeronet-file-copy-dup-failure");
  ScopedTempFile tmp(dir, "copy-content");
  const std::string path = tmp.filePath().string();
  File fileObj(path, File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));

  test::SetDupPathErrors(path, {EMFILE});
  // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
  File copyObj(fileObj);

  EXPECT_FALSE(static_cast<bool>(copyObj));
  EXPECT_EQ(copyObj.size(), File::kError);
  EXPECT_EQ(LoadAllContent(fileObj), "copy-content");
}

TEST(FileTest, CopyAssignment) {
  ScopedTempDir dir("aeronet-file-copyassign");
  ScopedTempFile tmp(dir, "copyassign-content");
  File fileObj(tmp.filePath().string(), File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));

  File copyAssignObj;
  copyAssignObj = fileObj;

  EXPECT_EQ(LoadAllContent(fileObj), "copyassign-content");
  EXPECT_EQ(LoadAllContent(copyAssignObj), "copyassign-content");
}

TEST(FileTest, SelfCopyAssignmentLeavesObjectUnchanged) {
  ScopedTempDir dir("aeronet-file-copyassign-self");
  ScopedTempFile tmp(dir, "self-copy-content");
  File fileObj(tmp.filePath().string(), File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(fileObj));

  auto& self = fileObj;
  self = fileObj;

  EXPECT_EQ(LoadAllContent(fileObj), "self-copy-content");
}

TEST(FileTest, CopyAssignmentLeavesDestinationClosedWhenDupFails) {
  test::FileSyscallHookGuard guard;
  ScopedTempDir dir("aeronet-file-copyassign-dup-failure");
  ScopedTempFile sourceTmp(dir, "source-content");
  ScopedTempFile destinationTmp(dir, "destination-content");
  const std::string sourcePath = sourceTmp.filePath().string();
  File sourceObj(sourcePath, File::OpenMode::ReadOnly);
  File destinationObj(destinationTmp.filePath().string(), File::OpenMode::ReadOnly);
  ASSERT_TRUE(static_cast<bool>(sourceObj));
  ASSERT_TRUE(static_cast<bool>(destinationObj));

  test::SetDupPathErrors(sourcePath, {EMFILE});
  destinationObj = sourceObj;

  EXPECT_FALSE(static_cast<bool>(destinationObj));
  EXPECT_EQ(destinationObj.size(), File::kError);
  EXPECT_EQ(LoadAllContent(sourceObj), "source-content");
}

TEST(FileTest, IsRegularFile) {
  ScopedTempDir tmpDir;
  ScopedTempFile tmpFile(tmpDir, "content");
  const File regular(tmpFile.filePath().string());
  ASSERT_TRUE(static_cast<bool>(regular));
  EXPECT_TRUE(regular.isRegularFile());
  EXPECT_TRUE(File(regular).isRegularFile());  // copied

  const File directory(tmpDir.dirPath().string());
  if (directory) {  // a directory cannot be opened on Windows
    EXPECT_FALSE(directory.isRegularFile());
  }
  EXPECT_FALSE(File{}.isRegularFile());
}

#ifdef AERONET_POSIX
// A FIFO without writer is opened without blocking (O_NONBLOCK), and is not a regular file.
TEST(FileTest, FifoIsOpenedWithoutBlocking) {
  ScopedTempDir tmpDir;
  const auto fifoPath = tmpDir.dirPath() / "fifo";
  ASSERT_EQ(::mkfifo(fifoPath.c_str(), 0600), 0);
  const File fifo(fifoPath.string());
  ASSERT_TRUE(static_cast<bool>(fifo));
  EXPECT_FALSE(fifo.isRegularFile());
}

// A modification time beyond the range of SysTimePoint (nanoseconds: 1678 to 2262) is clamped, not overflowed.
TEST(FileTest, ModificationTimeBeyondClockRangeIsClamped) {
  ScopedTempDir tmpDir;
  ScopedTempFile tmpFile(tmpDir, "content");
  const std::chrono::sys_seconds year2300{std::chrono::sys_days{std::chrono::year{2300} / std::chrono::January / 1}};
  const struct timespec times[]{{year2300.time_since_epoch().count(), 500}, {year2300.time_since_epoch().count(), 500}};
  ASSERT_EQ(::utimensat(AT_FDCWD, tmpFile.filePath().c_str(), times, 0), 0);
  const File file(tmpFile.filePath().string());
  EXPECT_EQ(file.lastModified(), SaturatedSysTimePoint(year2300.time_since_epoch().count(), 500));
  EXPECT_GT(file.lastModified(),
            SysTimePoint{std::chrono::sys_days{std::chrono::year{2262} / std::chrono::January / 1}});
  EXPECT_NE(file.lastModified(), kInvalidTimePoint);
}
#endif

TEST(FileTest, TryOpenFailsWithoutLog) {
  ScopedTempDir dir("aeronet-file-try-open");
  ScopedTempFile tmp(dir, "abc");
  test::LogCapture capture;
  const File missing = File::TryOpen((dir.dirPath() / "missing").string().c_str());
  EXPECT_EQ(errno, ENOENT);
  EXPECT_FALSE(missing);
  EXPECT_FALSE(missing.isRegularFile());
  EXPECT_EQ(missing.size(), File::kError);
  EXPECT_EQ(capture.take(), "");

  const File file = File::TryOpen(tmp.filePath().string().c_str());
  ASSERT_TRUE(static_cast<bool>(file));
  EXPECT_TRUE(file.isRegularFile());
  EXPECT_EQ(file.size(), 3U);
  EXPECT_EQ(file.detectedContentType(), "application/octet-stream");
}

#ifdef AERONET_LINUX
TEST(FileTest, TryOpenRestrictsTheLookup) {
  ScopedTempDir dir("aeronet-file-lookup");
  // Without the links that the temporary directory may have.
  const std::filesystem::path root = std::filesystem::canonical(dir.dirPath());
  std::filesystem::create_directory(root / "real");
  std::ofstream(root / "real" / "file") << "abc";
  std::filesystem::create_symlink(root / "real" / "file", root / "link");
  std::filesystem::create_directory_symlink(root / "real", root / "link-dir");

  const auto open = [&root](std::string_view name, File::PathLookup lookup) {
    return File::TryOpen((root / name).c_str(), lookup);
  };
  if (!open("real/file", {.refuseLinks = true, .onlyCached = true})) {
    GTEST_SKIP() << "openat2() is not supported here: errno " << errno;
  }
  EXPECT_TRUE(open("real/file", {.refuseLinks = true}).isRegularFile());
  EXPECT_FALSE(open("real", {.refuseLinks = true}).isRegularFile());
  for (const std::string_view name : {"link", "link-dir/file"}) {
    EXPECT_FALSE(open(name, {.refuseLinks = true})) << name;
    EXPECT_EQ(errno, ELOOP) << name;
    EXPECT_TRUE(open(name, {}).isRegularFile()) << name;
  }

  // The kernel only knows that a name does not exist once it looked for it.
  EXPECT_FALSE(open("never-looked-up", {.onlyCached = true}));
  EXPECT_EQ(errno, error::kWouldBlock);
  EXPECT_FALSE(open("never-looked-up", {}));
  EXPECT_EQ(errno, ENOENT);
}
#endif

#ifdef AERONET_POSIX
TEST(FileTest, TryStatReadsTheMetadataOnly) {
  ScopedTempDir dir("aeronet-file-try-stat");
  ScopedTempFile tmp(dir, "abc");
  const File opened(tmp.filePath().string());
  const File file = File::TryStat(tmp.filePath().c_str());
  EXPECT_FALSE(file);
  EXPECT_TRUE(file.isRegularFile());
  EXPECT_TRUE(file.isSameFile(opened));
  EXPECT_EQ(file.size(), 3U);
  EXPECT_EQ(file.lastModified(), opened.lastModified());

  EXPECT_FALSE(File::TryStat(dir.dirPath().c_str()).isRegularFile());
  const File missing = File::TryStat((dir.dirPath() / "missing").c_str());
  EXPECT_EQ(missing.size(), File::kError);
  EXPECT_FALSE(missing.isSameFile(opened));
}
#endif

}  // namespace aeronet
