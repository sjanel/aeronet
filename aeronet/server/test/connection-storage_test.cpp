#include "aeronet/internal/connection-storage.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <span>
#include <utility>

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <coroutine>
#endif

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/connection.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/file.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/sys-test-support.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/async-await-state.hpp"
#include "aeronet/async-handler-state.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/request-task.hpp"
#endif

#ifdef AERONET_POSIX
#include "aeronet/http-request-view.hpp"
#include "aeronet/native-handle.hpp"
#endif

namespace aeronet::internal {

namespace {

// Helper to call recycleOrRelease with proper arguments based on TLS configuration
void RecycleConnection(ConnectionStorage& storage, uint32_t maxCached, ConnectionStorage::ConnectionIt it) {
#ifdef AERONET_ENABLE_OPENSSL
  uint32_t handshakes = 0;
  storage.recycleOrRelease(it, maxCached, false, handshakes);
#else
  storage.recycleOrRelease(it, maxCached);
#endif
}

// Protocol handler owning a token: the weak pointers to it expire once the handler is destroyed.
class ReleaseTrackingProtocolHandler final : public IProtocolHandler {
 public:
  [[nodiscard]] ProtocolType type() const noexcept override { return ProtocolType::WebSocket; }

  [[nodiscard]] ProtocolProcessResult processInput(std::span<const std::byte> /*data*/) override { return {}; }

  [[nodiscard]] std::span<const std::byte> getPendingOutput() const noexcept override { return {}; }

  void onOutputWritten(std::size_t /*bytesWritten*/) override {}

  void onTransportClosing() override {}

  std::shared_ptr<int> token{std::make_shared<int>()};
};

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
// The coroutine of an async handler, created suspended (never started by the tests).
RequestTask<HttpResponse> MakeTestTask() { co_return HttpResponse(http::StatusCodeOK); }

// Protocol handler reporting background work in flight until told otherwise (dropAsyncTask() is not overridden).
class AsyncWorkProtocolHandler final : public IProtocolHandler {
 public:
  [[nodiscard]] ProtocolType type() const noexcept override { return ProtocolType::Http2; }

  [[nodiscard]] ProtocolProcessResult processInput(std::span<const std::byte> /*data*/) override { return {}; }

  [[nodiscard]] std::span<const std::byte> getPendingOutput() const noexcept override { return {}; }

  void onOutputWritten(std::size_t /*bytesWritten*/) override {}

  void onTransportClosing() override {}

  [[nodiscard]] bool hasAsyncWorkInFlight() const noexcept override { return workInFlight; }

  bool workInFlight{true};
};
#endif

}  // namespace

TEST(ConnectionStorage, ShrinkToFitOnEmptyStorageIsNoOp) {
  ConnectionStorage storage;

  storage.shrink_to_fit();

  EXPECT_TRUE(storage.empty());
  EXPECT_EQ(storage.size(), 0U);
}

// The states are cached for an hour from the close of their connection, whatever their last activity.
TEST(ConnectionStorage, SweepCachedConnectionsRemovesExpired) {
  ConnectionStorage storage;

  // Create connections and then recycle them to populate the cache
  auto it1 = storage.emplace(Connection(BaseFd(100)));
  ASSERT_TRUE(it1 != storage.end());
  auto it2 = storage.emplace(Connection(BaseFd(101)));
  ASSERT_TRUE(it2 != storage.end());
  auto it3 = storage.emplace(Connection(BaseFd(102)));
  ASSERT_TRUE(it3 != storage.end());

  const auto now = std::chrono::steady_clock::now();
  // A connection idle for long, closed recently.
  storage.connectionState(it3).lastActivity = now - std::chrono::hours{3};

  // Recycle all connections (adds them to cache)
  storage.now = now - std::chrono::hours{2};
  RecycleConnection(storage, 10, it1);  // old, should be swept
  RecycleConnection(storage, 10, it2);  // old, should be swept
  storage.now = now - std::chrono::minutes{5};
  RecycleConnection(storage, 10, it3);  // recent, should stay

  EXPECT_EQ(storage.nbCachedConnections(), 3U);

  // Sweep with 1 hour timeout - should remove first two
  storage.now = now;
  storage.sweepCachedConnections(std::chrono::hours{1});

  EXPECT_EQ(storage.nbCachedConnections(), 1U);
}

TEST(ConnectionStorage, SweepCachedConnectionsRemovesAll) {
  ConnectionStorage storage;

  auto it1 = storage.emplace(Connection(BaseFd(200)));
  ASSERT_TRUE(it1 != storage.end());

  const auto now = std::chrono::steady_clock::now();
  storage.now = now - std::chrono::hours{3};
  RecycleConnection(storage, 10, it1);

  EXPECT_EQ(storage.nbCachedConnections(), 1U);

  // Sweep with 1 hour timeout
  storage.now = now;
  storage.sweepCachedConnections(std::chrono::hours{1});

  EXPECT_EQ(storage.nbCachedConnections(), 0U);
}

// A closed connection releases what it used once its state is cached, not when the state is reused by another
// connection, possibly an hour later: the file it was sending (a deleted file would keep its disk space), its protocol
// handler. Its large buffers are halved.
TEST(ConnectionStorage, CachedStateReleasesWhatItsConnectionUsed) {
  ConnectionStorage storage;

  auto it = storage.emplace(Connection(BaseFd(250)));
  ConnectionState* pState = storage.pConnectionState(it);
  // Closed in the middle of a file transfer.
  ASSERT_TRUE(pState->attachFilePayload(FilePayload{File{}, 0, 4}));
  auto handler = std::make_unique<ReleaseTrackingProtocolHandler>();
  const std::weak_ptr<int> handlerToken = handler->token;
  pState->protocolHandler = std::move(handler);
  pState->inBuffer.reserve(4U * ConnectionState::kMaxIdleBufferCapacity);
  pState->inBuffer.append("POST / HTTP/1.1\r\n");

  storage.now = std::chrono::steady_clock::now();
  RecycleConnection(storage, 10, it);
  ASSERT_EQ(storage.nbCachedConnections(), 1U);

  // The state, cached, stays allocated.
  EXPECT_FALSE(pState->isSendingFile());
  EXPECT_EQ(pState->fileSend.filePayload.length, 0U);
  EXPECT_EQ(pState->protocolHandler, nullptr);
  EXPECT_TRUE(handlerToken.expired());
  EXPECT_TRUE(pState->inBuffer.empty());
  EXPECT_EQ(pState->inBuffer.capacity(), 2U * ConnectionState::kMaxIdleBufferCapacity);
  EXPECT_EQ(pState->lastActivity, storage.now);

  // Reused as is.
  it = storage.emplace(Connection(BaseFd(251)));
  EXPECT_EQ(storage.pConnectionState(it), pState);
  EXPECT_EQ(storage.nbCachedConnections(), 0U);
}

#ifdef AERONET_POSIX
TEST(ConnectionStorage, ConnectionStateAddressSurvivesFdVectorGrowth) {
  ConnectionStorage storage;

  constexpr NativeHandle firstFd = 100;
  auto firstIt = storage.emplace(Connection(BaseFd(firstFd)));
  ConnectionState* const pFirstState = storage.pConnectionState(firstIt);
  HttpRequestView* const pFirstRequest = &pFirstState->request;

  // Force both fd-indexed vectors to grow. Async coroutine frames may retain pFirstRequest, so neither address may
  // change when a later accept or CONNECT insertion uses a higher fd.
  constexpr NativeHandle highFd = 4096;
  ASSERT_TRUE(storage.emplace(Connection(BaseFd(highFd))) != storage.end());

  EXPECT_EQ(storage.pConnectionState(firstFd), pFirstState);
  EXPECT_EQ(&storage.connectionState(storage.iterator(firstFd)).request, pFirstRequest);
}

#if AERONET_WANT_MALLOC_OVERRIDES
// Whichever allocation fails, no connection is stored, and the storage goes on.
TEST(ConnectionStorage, FailedEmplaceStoresNothing) {
  static constexpr NativeHandle kFirstFd = 1000;
  static constexpr NativeHandle kFd = 5000;
  int nbFailures = 0;
  for (bool failed = true; failed; nbFailures += failed ? 1 : 0) {
    ConnectionStorage storage;
    storage.emplace(Connection(BaseFd(kFirstFd)));
    test::FailNextMalloc(nbFailures, 1);
    test::FailNextRealloc(nbFailures, 1);
    failed = false;
    try {
      storage.emplace(Connection(BaseFd(kFd)));
    } catch (const std::bad_alloc&) {
      failed = true;
    }
    test::ResetToSysMalloc();
    test::ResetToSysRealloc();
    EXPECT_EQ(storage.size(), failed ? 1U : 2U);
    EXPECT_EQ(IsValid(storage, storage.iterator(kFd)), !failed);
    storage.shrink_to_fit();
    EXPECT_TRUE(IsValid(storage, storage.iterator(kFirstFd)));
    if (failed) {
      EXPECT_EQ(storage.emplace(Connection(BaseFd(kFd)))->fd(), kFd);
      EXPECT_NE(storage.pConnectionState(kFd), nullptr);
    }
  }
  EXPECT_GT(nbFailures, 1);
}

TEST(ConnectionStorage, ClosingDoesNotAllocate) {
  static constexpr uint32_t kNbConnections = 20;
  ConnectionStorage storage;
  for (uint32_t idx = 0; idx < kNbConnections; ++idx) {
    [[maybe_unused]] const auto it = storage.emplace(Connection(BaseFd(static_cast<NativeHandle>(1000U + idx))));
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    if (idx % 2U != 0) {
      storage.connectionState(it).protocolHandler = std::make_unique<AsyncWorkProtocolHandler>();
    }
#endif
  }
  {
    const test::FailAllAllocationsGuard guard;
    for (uint32_t idx = 0; idx < kNbConnections; ++idx) {
      EXPECT_NO_THROW(
          RecycleConnection(storage, kNbConnections, storage.iterator(static_cast<NativeHandle>(1000U + idx))));
    }
  }
  EXPECT_TRUE(storage.empty());
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  EXPECT_EQ(storage.nbCachedConnections(), kNbConnections / 2U);
  EXPECT_EQ(storage.nbOrphanedConnectionStates(), kNbConnections / 2U);
#else
  EXPECT_EQ(storage.nbCachedConnections(), kNbConnections);
#endif
}
#endif

TEST(ConnectionStorage, ShrinkToFitTrimsTrailingNulls) {
  ConnectionStorage storage;

  // Create 10 connections
  for (NativeHandle fd = 1; fd <= 10; ++fd) {
    auto it = storage.emplace(Connection(BaseFd(10 + fd)));
    ASSERT_TRUE(it != storage.end());
  }

  // Recycle last 3 connections (make their states nullptr)
  for (NativeHandle fd = 8; fd <= 10; ++fd) {
    RecycleConnection(storage, 10, storage.iterator(10 + fd));
  }

  // Before shrinking, vector capacity remains at least 10 entries
  // After shrink, we expect the vectors trimmed to the last non-null index (7 entries)
  storage.shrink_to_fit();

  EXPECT_EQ(storage.size(), 7U);
  EXPECT_FALSE(storage.empty());
}

#ifndef AERONET_WINDOWS
// A descriptor kept aside (a deferred connection, a file load) can be the one of a connection closed since, whose slot
// was trimmed by a maintenance sweep.
TEST(ConnectionStorage, FindConnectionOfAClosedDescriptor) {
  ConnectionStorage storage;
  for (NativeHandle fd = 101; fd <= 110; ++fd) {
    ASSERT_TRUE(storage.emplace(Connection(BaseFd(fd))) != storage.end());
  }
  for (const NativeHandle fd : {105, 109, 110}) {
    RecycleConnection(storage, 10, storage.iterator(fd));
  }
  storage.shrink_to_fit();
  ASSERT_EQ(storage.end() - storage.begin(), 108);

  EXPECT_EQ(storage.findConnection(108)->fd(), 108);
  for (const NativeHandle closedFd : {50, 105, 109, 110, 1000}) {
    EXPECT_TRUE(storage.findConnection(closedFd) == storage.end()) << closedFd;
  }
}
#endif

// A late event of the poller can reference a closed connection whose trailing slot was trimmed by shrink_to_fit().
TEST(ConnectionStorage, StaleFdBeyondShrunkVectorIsReportedGone) {
  ConnectionStorage storage;

  // Emplace 10 connections; the vector is indexed by (fd - 1), so it grows to hold fd 110.
  for (NativeHandle fd = 101; fd <= 110; ++fd) {
    ASSERT_TRUE(storage.emplace(Connection(BaseFd(fd))) != storage.end());
  }

  // Close the three highest fds and trim the trailing null slots: the vector now ends at fd 107.
  for (NativeHandle fd = 108; fd <= 110; ++fd) {
    RecycleConnection(storage, 10, storage.iterator(fd));
  }
  storage.shrink_to_fit();
  ASSERT_EQ(storage.end() - storage.begin(), 107);

  // A live, in-range fd stays valid.
  EXPECT_TRUE(IsValid(storage, storage.iterator(107)));

  // A dead but in-range fd (slot present yet empty) is reported gone via the emptiness check.
  EXPECT_FALSE(IsValid(storage, storage.iterator(50)));

  // Stale fds whose (fd - 1) index now lands at/after the shrunk vector end are reported gone as well.
  for (NativeHandle staleFd = 108; staleFd <= 115; ++staleFd) {
    EXPECT_FALSE(IsValid(storage, storage.iterator(staleFd))) << "stale fd " << staleFd;
  }

  // Invalid / non-positive fds wrap to a huge index and are likewise reported gone.
  EXPECT_FALSE(IsValid(storage, storage.iterator(0)));
  EXPECT_FALSE(IsValid(storage, storage.iterator(kInvalidHandle)));
}

TEST(ConnectionStorage, ShrinkToFitShrinksLargeCapacity) {
  ConnectionStorage storage;

  // Create a large number of connections to grow internal vectors' capacity
  const int total = 800;
  for (int i = 0; i < total; ++i) {
    auto it = storage.emplace(Connection(BaseFd(i + 10)));
    ASSERT_TRUE(it != storage.end());
  }

  // Keep first 129 active, recycle the rest to create trailing nulls
  const int keep = 129;
  for (int i = keep; i < total; ++i) {
    RecycleConnection(storage, 0xFFFFFFFF, storage.iterator(i + 10));
  }

  // Sanity: nb active should equal 'keep'
  EXPECT_EQ(storage.size(), static_cast<std::size_t>(keep));

  // Now call shrink_to_fit which should erase trailing slots and trigger capacity shrink branch
  storage.shrink_to_fit();

  // POSIX only: verify trailing null vector slots were trimmed (maps have no trailing slots).
  EXPECT_LT(storage.end() - storage.begin(), total);
  EXPECT_EQ(storage.size(), static_cast<std::size_t>(keep));
}

TEST(ConnectionStorage, ShrinkToFitDoesNotShrinkSmallEmptyCapacity) {
  ConnectionStorage storage;

  // Create a large number of connections to grow internal vectors' capacity
  const int total = 140;
  for (int i = 0; i < total; ++i) {
    auto it = storage.emplace(Connection(BaseFd(i + 10)));
    ASSERT_TRUE(it != storage.end());
  }

  // Keep first 130 active, recycle the rest to create trailing nulls
  const int keep = 130;
  for (int i = keep; i < total; ++i) {
    RecycleConnection(storage, 0xFFFFFFFF, storage.iterator(i + 10));
  }

  // Sanity: nb active should equal 'keep'
  EXPECT_EQ(storage.size(), static_cast<std::size_t>(keep));

  // Now call shrink_to_fit which should erase trailing slots and trigger capacity shrink branch
  storage.shrink_to_fit();

  // POSIX only: verify trailing null vector slots were trimmed (maps have no trailing slots).
  EXPECT_LT(storage.end() - storage.begin(), total);
  EXPECT_EQ(storage.size(), static_cast<std::size_t>(keep));
}
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(ConnectionStorage, RecycleOrReleaseWithActiveAsyncState) {
  ConnectionStorage storage;

  auto it = storage.emplace(Connection(BaseFd(300)));
  ASSERT_TRUE(it != storage.end());

  auto& state = storage.connectionState(it);
  (void)state.ensureAsyncState(storage.asyncHandlerStatePool());

  // Simulate an active async handler with its coroutine (clear() destroys it)
  state.asyncState->active = true;
  state.asyncState->task.coroutine = MakeTestTask();

  // Recycle should clear the async state
  RecycleConnection(storage, 10, it);

  EXPECT_EQ(storage.nbCachedConnections(), 1U);
}

TEST(ConnectionStorage, RecycleOrReleaseWithHandleButNotActive) {
  ConnectionStorage storage;

  auto it = storage.emplace(Connection(BaseFd(400)));
  ASSERT_TRUE(it != storage.end());

  auto& state = storage.connectionState(it);
  (void)state.ensureAsyncState(storage.asyncHandlerStatePool());

  // Coroutine set but not active - this covers the branch: coroutine valid && !asyncState.active
  state.asyncState->task.coroutine = MakeTestTask();
  state.asyncState->active = false;

  // Recycle should clear the async state (covers the || branch)
  RecycleConnection(storage, 10, it);

  EXPECT_EQ(storage.nbCachedConnections(), 1U);
}

TEST(ConnectionStorage, FindConnectionChecksFdAndGeneration) {
  ConnectionStorage storage;

  auto it = storage.emplace(Connection(BaseFd(700)));
  const uint32_t generation = storage.connectionState(it).generation;

  EXPECT_TRUE(storage.findConnection(700, generation) == it);
  // Same fd, another connection.
  EXPECT_TRUE(storage.findConnection(700, generation + 1) == storage.end());
  // Fd never used.
  EXPECT_TRUE(storage.findConnection(5000, generation) == storage.end());

  RecycleConnection(storage, 10, it);
  EXPECT_TRUE(storage.findConnection(700, generation) == storage.end());
}

TEST(ConnectionStorage, ClosedConnectionIsKeptUntilItsDeferredWorkCompletes) {
  ConnectionStorage storage;

  auto it = storage.emplace(Connection(BaseFd(500)));
  auto& state = storage.connectionState(it);
  const uint32_t generation = state.generation;
  auto& asyncState = state.ensureAsyncState(storage.asyncHandlerStatePool());
  asyncState.active = true;
  asyncState.task.coroutine = MakeTestTask();
  asyncState.task.await.reason = AsyncAwaitState::Reason::WaitingForCallback;
  const auto handle = std::coroutine_handle<>::from_address(asyncState.task.coroutine.coroutineAddress());

  // The coroutine waits for deferred work, which may use it: the state is not reused.
  RecycleConnection(storage, 10, it);
  EXPECT_EQ(storage.nbCachedConnections(), 0U);
  EXPECT_EQ(storage.nbOrphanedConnectionStates(), 1U);

  // Completion of another connection.
  storage.releaseOrphanedAsyncTask(generation + 1, handle, 10);
  EXPECT_EQ(storage.nbOrphanedConnectionStates(), 1U);

  storage.releaseOrphanedAsyncTask(generation, handle, 10);
  EXPECT_FALSE(storage.hasOrphanedConnectionStates());
  EXPECT_EQ(storage.nbCachedConnections(), 1U);
}

TEST(ConnectionStorage, ClosedConnectionIsKeptUntilAllItsDeferredWorkCompleted) {
  ConnectionStorage storage;

  auto it = storage.emplace(Connection(BaseFd(600)));
  auto& state = storage.connectionState(it);
  const uint32_t generation = state.generation;
  auto handler = std::make_unique<AsyncWorkProtocolHandler>();
  AsyncWorkProtocolHandler* pHandler = handler.get();
  state.protocolHandler = std::move(handler);

  RecycleConnection(storage, 10, it);
  EXPECT_EQ(storage.nbOrphanedConnectionStates(), 1U);

  // One work completed, another one still runs.
  storage.releaseOrphanedAsyncTask(generation, std::coroutine_handle<>{}, 10);
  EXPECT_EQ(storage.nbOrphanedConnectionStates(), 1U);

  pHandler->workInFlight = false;
  storage.releaseOrphanedAsyncTask(generation, std::coroutine_handle<>{}, 10);
  EXPECT_FALSE(storage.hasOrphanedConnectionStates());
  EXPECT_EQ(storage.nbCachedConnections(), 1U);
}
#endif

}  // namespace aeronet::internal
