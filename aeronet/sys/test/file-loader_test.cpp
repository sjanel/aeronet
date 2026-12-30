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
#include "aeronet/file-loader-test-support.hpp"
#include "aeronet/file.hpp"
#include "aeronet/no-new-thread-scope.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/vector.hpp"

#define AERONET_WANT_SENDFILE_PREAD_OVERRIDES
#include "aeronet/sys-test-support.hpp"

namespace aeronet::internal {

namespace {

// The loads of a stream are requested at the offset streamId * kOffsetPerStream.
constexpr std::size_t kOffsetPerStream = 1000;

// Takes loads until 'nbLoads' of them are done, or 5 s elapsed. Returns their stream identifiers, sorted.
vector<uint32_t> TakeStreamIds(FileLoader& loader, std::size_t nbLoads) {
  vector<uint32_t> streamIds;
  for (const FileLoader::Requester& requester : test::TakeLoaded(loader, nbLoads)) {
    EXPECT_EQ(requester.connectionFd, 42);
    EXPECT_EQ(requester.offset, requester.streamId * kOffsetPerStream);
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
      ASSERT_TRUE(loader.load(file, FileLoadProgress::kRegionSize, {42, streamId, streamId * kOffsetPerStream}));
    }
  }
  loader.setMaxThreads(1);
  EXPECT_EQ(TakeStreamIds(loader, 8), (vector<uint32_t>{0, 1, 2, 3, 4, 5, 6, 7}));
  EXPECT_FALSE(loader.hasLoaded());
}

// The sends waiting for the same region of a file, opened by each of them, share its load.
TEST(FileLoader, RegionBeingLoadedIsLoadedOnce) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string(100000, 'f'));
  test::ScopedTempFile otherTmp(tmpDir, std::string(100000, 'g'));
  const File other(otherTmp.filePath().string());
  const EventFd wakeupFd;
  test::QueueResetGuard<decltype(test::g_dup_path_errnos)> dupGuard(test::g_dup_path_errnos);
  const test::HeldPreads heldPreads;
  FileLoader loader(wakeupFd, 1);
  {
    const File file(tmp.filePath().string());
    EXPECT_FALSE(loader.isLoading(file, 0, 1));
    ASSERT_TRUE(loader.load(file, 50000, {42, 1, 1000}));
  }
  const File file(tmp.filePath().string());
  EXPECT_FALSE(loader.isLoading(file, 0, 1000));
  EXPECT_TRUE(loader.isLoading(file, 0, 1001));
  EXPECT_TRUE(loader.isLoading(file, 50999, 100));
  EXPECT_FALSE(loader.isLoading(file, 51000, 100));
  EXPECT_FALSE(loader.isLoading(other, 1000, 50000));

  // A load of its own duplicates the file, which fails here.
  test::g_dup_path_errnos.setActions(tmp.filePath().string(), {EMFILE, EMFILE});
  EXPECT_TRUE(loader.load(file, 50000, {42, 1, 1000}));
  EXPECT_TRUE(loader.load(file, 49000, {42, 2, 2000}));
  EXPECT_FALSE(loader.load(file, 49001, {42, 2, 2000}));  // ends after the region being loaded
  EXPECT_FALSE(loader.load(file, 50000, {42, 0, 0}));     // starts before it
  EXPECT_TRUE(loader.load(other, 50000, {42, 1, 1000}));

  test::HeldPreads::release();
  EXPECT_EQ(TakeStreamIds(loader, 4), (vector<uint32_t>{1, 1, 1, 2}));
  EXPECT_FALSE(loader.isLoading(file, 0, 100000));
  EXPECT_FALSE(loader.isLoading(other, 0, 100000));
}

// No memory is needed to resume the sends, and those may load other regions, or the same one again.
TEST(FileLoader, ResumesWithoutMemory) {
  static constexpr uint32_t kNbStreams = 100;
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string(100000, 'f'));
  const EventFd wakeupFd;
  struct Context {
    File file;
    FileLoader loader;
    uint32_t nbResumed{0};
  } context{.file = File(tmp.filePath().string()), .loader = FileLoader(wakeupFd, 1)};
  FileLoader& loader = context.loader;
  {
    const test::HeldPreads heldPreads;
    for (uint32_t streamId = 0; streamId < kNbStreams; ++streamId) {
      ASSERT_TRUE(loader.load(context.file, 1000, {42, streamId, 0}, true));
    }
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (!loader.hasLoaded() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  {
    const test::FailAllAllocationsGuard noMemory;
    loader.resumeLoaded(
        [](void* pContext, [[maybe_unused]] const FileLoader::Requester& requester) {
          ++static_cast<Context*>(pContext)->nbResumed;
        },
        &context);
  }
  EXPECT_EQ(context.nbResumed, kNbStreams);

  ASSERT_TRUE(loader.load(context.file, 1000, {42, 1, 1000}));
  while (!loader.hasLoaded() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  loader.resumeLoaded(
      [](void* pContext, const FileLoader::Requester& requester) {
        Context& ctx = *static_cast<Context*>(pContext);
        EXPECT_FALSE(ctx.loader.isLoading(ctx.file, requester.offset, 1000));
        EXPECT_TRUE(ctx.loader.load(ctx.file, 1000, requester));
      },
      &context);
  EXPECT_EQ(TakeStreamIds(loader, 1), vector<uint32_t>{1});
}

// Where the file system cannot tell whether a region is loaded, the loader remembers it.
TEST(FileLoader, RemembersTheRegionsWhoseStateIsUnknown) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string(100000, 'f'));
  const File file(tmp.filePath().string());
  const EventFd wakeupFd;
  FileLoader loader(wakeupFd, 1);
  for (const bool isUnknown : {false, true}) {
    EXPECT_FALSE(loader.wasLoaded(file, 1000, 5000));
    ASSERT_TRUE(loader.load(file, 5000, {42, 1, 1000}, isUnknown));
    EXPECT_EQ(TakeStreamIds(loader, 1), vector<uint32_t>{1});
    EXPECT_EQ(loader.wasLoaded(file, 1000, 5000), isUnknown);
  }
}

TEST(FileLoader, QueueIsBounded) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  const File file(tmp.filePath().string());
  const EventFd wakeupFd;
  const test::HeldPreads heldPreads;
  FileLoader loader(wakeupFd, 1);
  uint32_t nbLoads = 0;
  while (nbLoads < 1000 && loader.load(file, 7, {42, nbLoads, nbLoads * kOffsetPerStream})) {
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
  progress.moveTo(100);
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
    ASSERT_TRUE(loader.load(file, 100000, {42, streamId, streamId * kOffsetPerStream}));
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
  EXPECT_FALSE(loader.isLoading(file, 0, 7));
}

}  // namespace aeronet::internal
