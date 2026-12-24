#include "aeronet/file-loader.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/event-fd.hpp"
#include "aeronet/file-load-progress.hpp"
#include "aeronet/file.hpp"
#include "aeronet/no-new-thread-scope.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/vector.hpp"

#define AERONET_WANT_SENDFILE_PREAD_OVERRIDES
#include "aeronet/sys-test-support.hpp"

namespace aeronet::internal {

namespace {

// Takes loads until 'nbLoads' of them are done, or 5 s elapsed. Returns their stream identifiers, sorted.
vector<uint32_t> TakeStreamIds(FileLoader& loader, std::size_t nbLoads) {
  vector<FileLoader::Requester> requesters;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (requesters.size() < nbLoads && std::chrono::steady_clock::now() < deadline) {
    if (loader.hasLoaded()) {
      loader.takeLoaded(requesters);
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
  }
  vector<uint32_t> streamIds;
  for (const FileLoader::Requester& requester : requesters) {
    EXPECT_EQ(requester.connectionFd, 42);
    EXPECT_EQ(requester.offset, requester.streamId * 1000U);
    streamIds.push_back(requester.streamId);
  }
  std::ranges::sort(streamIds);
  return streamIds;
}

}  // namespace

TEST(FileLoader, ReturnsTheRequestersOfTheLoadsDone) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string(100000, 'f'));
  const EventFd wakeupFd;
  FileLoader loader(wakeupFd, 2);
  EXPECT_FALSE(loader.hasLoaded());
  {
    // Closed once its loads are queued: they have their own descriptor.
    const File file(tmp.filePath().string());
    for (uint32_t streamId = 0; streamId < 8; ++streamId) {
      ASSERT_TRUE(loader.load(file, FileLoadProgress::kRegionSize, {42, streamId, streamId * 1000U}));
    }
  }
  loader.setMaxThreads(1);
  EXPECT_EQ(TakeStreamIds(loader, 8), (vector<uint32_t>{0, 1, 2, 3, 4, 5, 6, 7}));
  EXPECT_FALSE(loader.hasLoaded());
}

TEST(FileLoader, QueueIsBounded) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  const File file(tmp.filePath().string());
  const EventFd wakeupFd;
  const test::HeldPreads heldPreads;
  FileLoader loader(wakeupFd, 1);
  uint32_t nbLoads = 0;
  while (nbLoads < 1000 && loader.load(file, 7, {42, 0, 0})) {
    ++nbLoads;
  }
  // The one that the thread may have taken already, and the queued ones.
  EXPECT_GE(nbLoads, 256U);
  EXPECT_LE(nbLoads, 257U);
  test::HeldPreads::release();
  EXPECT_EQ(TakeStreamIds(loader, nbLoads).size(), nbLoads);
}

TEST(FileLoadProgressTest, OnlyTheRegionBeingLoadedCompletes) {
  FileLoadProgress progress;
  EXPECT_FALSE(progress.complete(0));
  progress.loadedEnd = 100;
  progress.loading = 1;
  EXPECT_FALSE(progress.complete(0));
  EXPECT_EQ(progress.loading, 1U);
  EXPECT_FALSE(progress.blocks(99));  // loaded ahead
  EXPECT_TRUE(progress.blocks(100));
  EXPECT_TRUE(progress.complete(100));
  EXPECT_EQ(progress.loading, 0U);
  EXPECT_FALSE(progress.blocks(100));
  EXPECT_EQ(progress.loadedEnd, 100U + FileLoadProgress::kRegionSize);
}

TEST(FileLoader, DestroyedWithLoadsNotTaken) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string(100000, 'f'));
  const EventFd wakeupFd;
  const File file(tmp.filePath().string());
  FileLoader loader(wakeupFd, 1);
  for (uint32_t streamId = 0; streamId < 64; ++streamId) {
    ASSERT_TRUE(loader.load(file, 100000, {42, streamId, 0}));
  }
}

TEST(FileLoader, RefusesWhatItCannotLoad) {
  const EventFd wakeupFd;
  FileLoader loader(wakeupFd, 1);
  EXPECT_FALSE(loader.load(File(), 1, {42, 0, 0}));

  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  const File file(tmp.filePath().string());
  const test::NoNewThreadScope noNewThread;
  ASSERT_TRUE(noNewThread.active()) << std::strerror(errno);
  if (test::CanStartThread()) {
    GTEST_SKIP() << "privileged user: RLIMIT_NPROC does not apply";
  }
  EXPECT_FALSE(loader.load(file, 7, {42, 0, 0}));
  EXPECT_FALSE(loader.hasLoaded());
}

}  // namespace aeronet::internal
