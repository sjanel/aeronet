// The loads of files in the page cache on Windows, which cannot tell what it holds. On Linux: file_test.cpp and
// file-loader_test.cpp, whose system calls are overridden.

#include <gtest/gtest.h>
#include <winsock2.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>

#include "aeronet/event-fd.hpp"
#include "aeronet/file-loader-test-support.hpp"
#include "aeronet/file-loader.hpp"
#include "aeronet/file.hpp"
#include "aeronet/temp-file.hpp"

namespace aeronet {

namespace {

// More than two reads of File::load().
constexpr std::size_t kFileSize = (1UL << 20U) + 100U;

class FileLoadTest : public ::testing::Test {
 protected:
  // The bytes that the process reads from its files during a load.
  [[nodiscard]] uint64_t nbBytesLoaded(std::size_t offset, std::size_t length) const {
    const uint64_t nbBytesBefore = NbBytesRead();
    file.load(offset, length);
    return NbBytesRead() - nbBytesBefore;
  }

  static uint64_t NbBytesRead() {
    IO_COUNTERS counters{};
    EXPECT_NE(::GetProcessIoCounters(::GetCurrentProcess(), &counters), 0);
    return counters.ReadTransferCount;
  }

  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmpFile{tmpDir, std::string(kFileSize, 'f')};
  File file{tmpFile.filePath().string()};
};

}  // namespace

TEST_F(FileLoadTest, StateIsAlwaysUnknown) {
  EXPECT_EQ(file.loadState(0, 1), File::LoadState::Unknown);
  EXPECT_EQ(file.loadState(0, kFileSize), File::LoadState::Unknown);
  std::byte buf[10];
  errno = 0;
  EXPECT_EQ(file.readLoadedAt(buf, 0), File::kNotLoaded);
  EXPECT_EQ(errno, EOPNOTSUPP);
  EXPECT_EQ(File().readLoadedAt(buf, 0), File::kNotLoaded);
  EXPECT_EQ(errno, EBADF);  // left to readAt()
}

TEST_F(FileLoadTest, LoadReadsTheRegionOnly) {
  EXPECT_EQ(nbBytesLoaded(0, kFileSize), kFileSize);
  EXPECT_EQ(nbBytesLoaded(1000, 5), 5U);
  EXPECT_EQ(nbBytesLoaded(kFileSize - 10U, 1000), 10U);  // up to the end of the file
  EXPECT_EQ(nbBytesLoaded(kFileSize, 1), 0U);
  EXPECT_EQ(nbBytesLoaded(0, 0), 0U);
}

// The loader has its own handle to the file, and remembers what it loaded.
TEST_F(FileLoadTest, LoaderRemembersTheRegion) {
  const EventFd wakeupFd;
  internal::FileLoader loader(wakeupFd, 1);
  const uint64_t nbBytesBefore = NbBytesRead();
  ASSERT_TRUE(loader.load(File(tmpFile.filePath().string()), 5000, {42, 1, 1000}, true));
  const test::FileRequesters requesters = test::TakeLoaded(loader, 1);
  ASSERT_EQ(requesters.size(), 1U);
  EXPECT_EQ(requesters.front().offset, 1000U);
  EXPECT_GE(NbBytesRead() - nbBytesBefore, 5000U);
  EXPECT_TRUE(loader.wasLoaded(file, 1000, 5000));
  EXPECT_FALSE(loader.wasLoaded(file, 0, 5000));
}

// A load does not prevent the file from being removed, or replaced by a deployment.
TEST_F(FileLoadTest, FileBeingLoadedCanBeRemoved) {
  const File copy(file);  // the one of a load
  file = File();
  std::error_code ec;
  EXPECT_TRUE(std::filesystem::remove(tmpFile.filePath(), ec)) << ec.message();
  std::byte byte{};
  EXPECT_EQ(copy.readAt(std::span<std::byte>(&byte, 1U), kFileSize - 1U), 1U);
  EXPECT_EQ(byte, std::byte{'f'});
}

}  // namespace aeronet
