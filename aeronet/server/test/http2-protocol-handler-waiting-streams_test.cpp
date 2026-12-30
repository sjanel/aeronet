// Http2ProtocolHandler: the streams waiting for their client - the responses taking turns with the credit of the
// connection, and the streams released once they waited Http2Config::streamIdleTimeout without progress.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/router.hpp"
#include "aeronet/temp-file.hpp"
#include "http2-protocol-loopback.hpp"

namespace aeronet::http2 {
namespace {

// Answers GET /string with a copy of 'body', which must outlive the router.
void SetStringRoute(Router& router, const std::string& body) {
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });
}

// The credit that a client gives to the connection when it creates it (Http2Config::connectionWindowSize).
constexpr std::size_t kConnectionWindowSize = 1UL << 20U;

// Large enough to never limit a response.
constexpr uint32_t kLargeStreamWindowSize = 8U << 20U;

// The responses compete for the credit of the connection: the first one took all the credit that the client gives when
// it creates the connection, and the others wait for more.
void StartResponsesWithoutConnectionCredit(Http2ProtocolLoopback& loop, std::span<const std::string_view> paths) {
  loop.connect();
  uint32_t streamId = 1;
  for (const std::string_view path : paths) {
    loop.sendHeaders(streamId, MakeGetHeaders(path));
    streamId += 2;
  }
  loop.roundTrip();
  EXPECT_EQ(loop.receivedData(1).size(), kConnectionWindowSize);
  EXPECT_EQ(loop.handler.connection().connectionSendWindow(), 0);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), paths.size());
}

// The client gives 'credit' to the connection and nothing else (it gives back the credit that it consumed by itself),
// then receives what the server sends with it.
void GiveConnectionCredit(Http2ProtocolLoopback& loop, uint32_t credit) {
  loop.client.discardPendingOutput();
  loop.client.sendWindowUpdate(0, credit);
  loop.roundTrip();
}

constexpr std::chrono::milliseconds kDefaultStreamIdleTimeout = std::chrono::seconds{60};

// Sends the headers of a POST to /upload on stream 1, and the start of its body, which never ends.
void StartUploadThatStalls(Http2ProtocolLoopback& loop) {
  loop.sendHeaders(1, MakeRequestHeaders("POST", "/upload"), false);
  loop.sendData(1, "start of a body that never ends", false);
  loop.roundTrip();
  ASSERT_EQ(loop.handler.connection().activeStreamCount(), 1U);
}

// Whether the stream `streamId` was answered 408 then reset with NO_ERROR, which stops its request body (RFC 9113
// §8.1).
[[nodiscard]] bool WasAnswered408AndReset(const Http2ProtocolLoopback& loop, uint32_t streamId) {
  return std::ranges::any_of(loop.clientHeaders,
                             [streamId](const HeaderEvent& ev) {
                               return ev.streamId == streamId && ev.endStream && GetHeaderValue(ev, ":status") == "408";
                             }) &&
         std::ranges::contains(loop.streamResets, StreamReset(streamId, ErrorCode::NoError));
}

// Whether the stream `streamId` was reset with CANCEL.
[[nodiscard]] bool WasCancelled(const Http2ProtocolLoopback& loop, uint32_t streamId) {
  return std::ranges::contains(loop.streamResets, StreamReset(streamId, ErrorCode::Cancel));
}

// Half of the output limit of the connection is read ahead of the socket (see
// FileReadAheadIsBoundedWhateverTheFlowControlCredit), 1 MiB shared by the file sends: more than a client reading
// 64 KiB every 10 s reads in streamIdleTimeout.
constexpr uint32_t kSlowReaderMaxOutboundBufferBytes = 2U << 20U;
constexpr std::size_t kSlowReaderWriteBytes = 64UL << 10U;
constexpr std::chrono::seconds kSlowReaderWritePeriod{10};
constexpr std::size_t kSlowReaderBytesPerIdleTimeout =
    kSlowReaderWriteBytes * static_cast<std::size_t>(kDefaultStreamIdleTimeout / kSlowReaderWritePeriod);

// Sends a request of /file on stream 1, with all the credit that it needs: the file is read ahead of the socket.
void StartFileReadAhead(Http2ProtocolLoopback& loop) {
  loop.connect();
  loop.client.sendWindowUpdate(0, kLargeStreamWindowSize);
  loop.sendHeaders(1, MakeGetHeaders("/file"));
  loop.pumpClientToServer();
}

// The stream of a response of `body` (stream 1) waits for credit that the client does not give, while the client gave
// a file response (stream 3) all the credit it needs: once the output holding the first frames of both is written
// slowly (returning the time it drained), the rest of the file is read ahead of the socket, and stream 1 waits.
std::chrono::steady_clock::time_point StartCreditStarvedResponseAndFileRead(Http2ProtocolLoopback& loop) {
  loop.connect();
  loop.client.sendWindowUpdate(0, kLargeStreamWindowSize);
  loop.sendHeaders(1, MakeGetHeaders("/string"));
  loop.sendHeaders(3, MakeGetHeaders("/file"));
  loop.client.sendWindowUpdate(3, kLargeStreamWindowSize);
  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 2U);

  // The first frames of both responses, as much as the initial windows allow, written 32 KiB every 10 s: 50 s.
  std::size_t nbToWrite = loop.handler.pendingOutputSize();
  EXPECT_GT(nbToWrite, 2U * kDefaultInitialWindowSize);
  while (nbToWrite != 0) {
    loop.advanceTime(kSlowReaderWritePeriod);
    const std::size_t nbBytes = std::min(nbToWrite, kSlowReaderWriteBytes / 2U);
    loop.writeServerOutputPart(nbBytes);
    nbToWrite -= nbBytes;
    EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  }
  EXPECT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
  EXPECT_EQ(loop.receivedData(3).size(), kDefaultInitialWindowSize);
  // The output drained: the file is read ahead again, the first response gets no credit.
  EXPECT_GT(loop.handler.pendingOutputSize(), kSlowReaderBytesPerIdleTimeout);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 2U);
  // Its own credit, given back by the client as it consumes the data, is not sent.
  loop.client.discardPendingOutput();
  return loop.ctx.connections.now;
}

}  // namespace

// ============== Responses taking turns with the credit of the connection ==============

// The pending responses were always served in the same order, each taking all the credit that it could: when the
// connection lacks credit (two downloads of a client giving as much credit to the connection as to each stream), the
// first one was sent whole before the others got a byte. They take turns instead.
TEST(Http2ProtocolHandler, ResponsesTakeTurnsWithTheCreditOfTheConnection) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedContent(2UL << 20U, 'a');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  const std::string body = MakePatternedBody(2UL << 20U);

  Router router;
  SetFileRoute(router, "/file", tmpFile.filePath().string());
  SetStringRoute(router, body);

  // The files are read ahead while the output retained is under half of this limit (see
  // FileSendsShareTheReadAheadRoom): the bodies kept in memory leave them room.
  static constexpr uint32_t kMaxOutboundBufferBytes = 16U << 20U;
  Http2ProtocolLoopback loop(router, kMaxOutboundBufferBytes, Http2ProtocolLoopback::kDefaultBufferBytes,
                             kLargeStreamWindowSize);
  static constexpr std::string_view kPaths[]{"/file", "/string", "/file", "/string", "/file"};
  StartResponsesWithoutConnectionCredit(loop, kPaths);

  static constexpr uint32_t kCredit = 32U << 10U;
  static constexpr std::size_t kNbTurns = 4;
  std::size_t received[std::size(kPaths)]{kConnectionWindowSize};
  for (std::size_t turn = 1; turn <= kNbTurns; ++turn) {
    for (std::size_t grant = 0; grant < std::size(kPaths); ++grant) {
      GiveConnectionCredit(loop, kCredit);
    }
    for (std::size_t stream = 0; stream < std::size(kPaths); ++stream) {
      received[stream] += kCredit;
      EXPECT_EQ(loop.receivedData(static_cast<uint32_t>((2 * stream) + 1)).size(), received[stream])
          << "stream " << (2 * stream) + 1 << " turn " << turn;
    }
  }

  // Credit for all of them.
  GiveConnectionCredit(loop, 16U << 20U);
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
  EXPECT_TRUE(loop.streamResets.empty());
  for (std::size_t stream = 0; stream < std::size(kPaths); ++stream) {
    EXPECT_EQ(loop.receivedData(static_cast<uint32_t>((2 * stream) + 1)),
              kPaths[stream] == "/file" ? fileContent : body)
        << "stream " << (2 * stream) + 1;
  }
}

// A response that got only a part of the credit that it could use is served first with the next one: otherwise, a
// response without stream credit for more than what the connection is given would leave it the same few bytes each
// time.
TEST(Http2ProtocolHandler, ResponseCutByTheCreditOfTheConnectionIsServedFirstNext) {
  const std::string body = MakePatternedBody(2UL << 20U);

  Router router;
  SetStringRoute(router, body);

  // The first stream has a credit of its own of kCredit each time, the second one has no limit.
  static constexpr uint32_t kCredit = 32U << 10U;
  Http2ProtocolLoopback loop(router, 8U << 20U, Http2ProtocolLoopback::kDefaultBufferBytes, kConnectionWindowSize);
  static constexpr std::string_view kPaths[]{"/string", "/string"};
  StartResponsesWithoutConnectionCredit(loop, kPaths);
  ASSERT_EQ(loop.handler.connection().getStream(1)->sendWindow(), 0);

  for (std::size_t turn = 0; turn < 8U; ++turn) {
    loop.client.discardPendingOutput();
    loop.client.sendWindowUpdate(1, kCredit);
    loop.client.sendWindowUpdate(0, kCredit + 1U);
    loop.roundTrip();
  }
  EXPECT_GE(loop.receivedData(1).size(), kConnectionWindowSize + (static_cast<std::size_t>(3U * kCredit)));
  EXPECT_GE(loop.receivedData(3).size(), 3U * kCredit);
  EXPECT_EQ(loop.receivedData(1).size() + loop.receivedData(3).size(),
            kConnectionWindowSize + (static_cast<std::size_t>(8U * (kCredit + 1U))));
}

// So is a response cut by the end of another one: the last bytes of the responses that complete use credit too.
TEST(Http2ProtocolHandler, ResponseCutByTheEndOfAnotherOneIsServedFirstNext) {
  static constexpr uint32_t kCredit = 32U << 10U;
  const std::string body = MakePatternedBody(1UL << 20U);

  Router router;
  // The first response waits for its last kCredit bytes.
  router.setPath(http::Method::GET, "/first", [](const HttpRequestView&) {
    return HttpResponse(200, std::string(kConnectionWindowSize + kCredit, 'F'));
  });
  SetStringRoute(router, body);

  Http2ProtocolLoopback loop(router, 8U << 20U, Http2ProtocolLoopback::kDefaultBufferBytes, kLargeStreamWindowSize);
  static constexpr std::string_view kPaths[]{"/first", "/string", "/string", "/string"};
  StartResponsesWithoutConnectionCredit(loop, kPaths);

  // Stream 3 has no credit of its own: stream 5 is the first one that lacks the credit used by the end of stream 1.
  // The streams before it then follow the others.
  loop.feedHandler(InitialWindowSizeSettings(0));
  loop.client.discardPendingOutput();
  for (const uint32_t streamId : {1U, 5U, 7U}) {
    loop.client.sendWindowUpdate(streamId, kLargeStreamWindowSize);
  }
  loop.roundTrip();
  ASSERT_LE(loop.handler.connection().getStream(3)->sendWindow(), 0);

  GiveConnectionCredit(loop, kCredit);
  EXPECT_EQ(loop.receivedData(1).size(), kConnectionWindowSize + kCredit);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 3U);

  loop.client.sendWindowUpdate(3, kLargeStreamWindowSize);
  loop.pumpClientToServer();
  for (const uint32_t streamId : {5U, 7U, 3U, 5U}) {
    const std::size_t receivedBefore = loop.receivedData(streamId).size();
    GiveConnectionCredit(loop, kCredit);
    EXPECT_EQ(loop.receivedData(streamId).size(), receivedBefore + kCredit) << "stream " << streamId;
  }
}

// ============== Streams waiting for their client (Http2Config::streamIdleTimeout) ==============

// A stream whose request body never completes was kept, with the part of the body received, as long as the connection
// lived: the connection is not idle (keepAliveTimeout does not apply to it), HttpServerConfig::bodyReadTimeout only
// watches HTTP/1.1 bodies, and the per-route request timeout starts once the body is received. A client answering
// PING frames kept it forever. It is answered 408 once it waited streamIdleTimeout.
TEST(Http2ProtocolHandler, StreamWhoseRequestBodyStallsIsEventuallyClosed) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  StartUploadThatStalls(loop);
  const auto lastProgress = loop.ctx.connections.now;

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout, false));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout + std::chrono::milliseconds{1}, false));
  loop.pumpServerToClient();
  EXPECT_TRUE(WasAnswered408AndReset(loop, 1));
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
  EXPECT_FALSE(handlerCalled);
}

// Each DATA frame received with data restarts the wait of a request body. Neither PING frames, nor DATA frames without
// data, nor the frames of other streams do.
TEST(Http2ProtocolHandler, RequestBodyProgressRestartsTheIdleTimeOfItsStream) {
  using namespace std::chrono_literals;
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  StartUploadThatStalls(loop);

  loop.clockAdvance = 50s;
  loop.sendData(1, "more", false);
  loop.pumpClientToServer();
  const auto lastProgress = loop.ctx.connections.now;

  loop.clockAdvance = 100s;
  loop.client.sendPing(PingFrame{});
  loop.sendData(1, "", false);
  loop.request(3, MakeGetHeaders("/"));

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout, false));
  loop.pumpServerToClient();
  EXPECT_FALSE(WasAnswered408AndReset(loop, 1));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout + 1ms, false));
  loop.pumpServerToClient();
  EXPECT_TRUE(WasAnswered408AndReset(loop, 1));
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

// So was a stream whose response waits for flow-control credit that the client never grants: the rest of its body (up
// to maxStreamPendingBytes per stream, maxOutboundBufferBytes per connection) was kept as long as the connection lived.
// It is reset with CANCEL once it waited streamIdleTimeout, its memory released.
TEST(Http2ProtocolHandler, ResponseWaitingForCreditIsEventuallyReleased) {
  const std::string body = MakePatternedBody(100000);
  Router router;
  SetStringRoute(router, body);

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/string"));
  // The client read what its initial window allowed, and does not send the credit for the rest.
  ASSERT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
  ASSERT_EQ(loop.handler.connection().activeStreamCount(), 1U);
  const auto lastProgress = loop.ctx.connections.now;

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout, false));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout + std::chrono::milliseconds{1}, false));
  loop.pumpServerToClient();
  EXPECT_TRUE(WasCancelled(loop, 1));
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
  EXPECT_EQ(loop.handler.pendingOutputSize(), 0U);
}

// Each DATA frame sent restarts the wait of a response, whether its credit was granted on the stream or was already
// there. Neither PING frames nor connection-level credit without stream credit do.
TEST(Http2ProtocolHandler, ResponseProgressRestartsTheIdleTimeOfItsStream) {
  using namespace std::chrono_literals;
  const std::string body = MakePatternedBody(100000);
  Router router;
  SetStringRoute(router, body);

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/string"));
  ASSERT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
  // The client gives back the credit it consumed by itself: only the credit below is granted.
  loop.client.discardPendingOutput();

  loop.clockAdvance = 50s;
  loop.client.sendWindowUpdate(1, 1000);
  loop.roundTrip();
  ASSERT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize + 1000U);
  const auto lastProgress = loop.ctx.connections.now;

  loop.clockAdvance = 100s;
  loop.client.sendPing(PingFrame{});
  loop.client.sendWindowUpdate(0, 1000);
  loop.roundTrip();
  ASSERT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize + 1000U);

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout, false));
  loop.pumpServerToClient();
  EXPECT_FALSE(WasCancelled(loop, 1));

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout + 1ms, false));
  loop.pumpServerToClient();
  EXPECT_TRUE(WasCancelled(loop, 1));
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

// A response whose frames wait in the output of the connection progresses as the socket writes them: a client reading
// slowly but steadily keeps its download, although the output read ahead of the socket takes longer than
// streamIdleTimeout to be written (only the drain of the output, which resumes the reads of the file, restarted its
// wait).
TEST(Http2ProtocolHandler, SlowButSteadyReaderKeepsItsResponse) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedContent(2UL << 20U, 'a');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  SetFileRoute(router, "/file", tmpFile.filePath().string());

  Http2ProtocolLoopback loop(router, kSlowReaderMaxOutboundBufferBytes, Http2ProtocolLoopback::kDefaultBufferBytes,
                             kLargeStreamWindowSize);
  StartFileReadAhead(loop);
  ASSERT_GT(loop.handler.pendingOutputSize(), kSlowReaderBytesPerIdleTimeout);

  std::size_t nbWrites = 0;
  while (loop.handler.hasPendingOutput()) {
    ASSERT_LT(++nbWrites, 100U);
    loop.advanceTime(kSlowReaderWritePeriod);
    loop.writeServerOutputPart(kSlowReaderWriteBytes);
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  }
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_EQ(loop.receivedData(1), fileContent);
  EXPECT_TRUE(loop.lastDataEndsStream());
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

// The socket writing nothing for streamIdleTimeout (the client stopped reading) releases the response waiting in the
// output, from its last write.
TEST(Http2ProtocolHandler, ResponseBehindAStalledOutputIsEventuallyReleased) {
  using namespace std::chrono_literals;
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedContent(2UL << 20U, 'a');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  SetFileRoute(router, "/file", tmpFile.filePath().string());

  Http2ProtocolLoopback loop(router, kSlowReaderMaxOutboundBufferBytes, Http2ProtocolLoopback::kDefaultBufferBytes,
                             kLargeStreamWindowSize);
  StartFileReadAhead(loop);

  loop.advanceTime(30s);
  loop.writeServerOutputPart(kSlowReaderWriteBytes);
  const auto lastWrite = loop.ctx.connections.now;

  EXPECT_TRUE(loop.handler.onSweep(lastWrite + kDefaultStreamIdleTimeout, false));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  EXPECT_TRUE(loop.handler.onSweep(lastWrite + kDefaultStreamIdleTimeout + 1ms, false));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  loop.writeServerOutputPart(loop.handler.pendingOutputSize());
  EXPECT_TRUE(WasCancelled(loop, 1));
  EXPECT_LT(loop.receivedData(1).size(), fileContent.size());
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

// A response waiting for credit that the client does not give waits for the client once the output holding its frames
// is written: the writes of the frames of other streams do not restart its wait.
TEST(Http2ProtocolHandler, ResponseWithoutCreditIsNotKeptByTheOutputOfOtherStreams) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedContent(2UL << 20U, 'a');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  const std::string body = MakePatternedBody(100000);

  Router router;
  SetFileRoute(router, "/file", tmpFile.filePath().string());
  SetStringRoute(router, body);

  Http2ProtocolLoopback loop(router, kSlowReaderMaxOutboundBufferBytes);
  const auto drained = StartCreditStarvedResponseAndFileRead(loop);

  std::size_t nbWrites = 0;
  while (loop.handler.hasPendingOutput()) {
    ASSERT_LT(++nbWrites, 100U);
    loop.advanceTime(kSlowReaderWritePeriod);
    loop.writeServerOutputPart(kSlowReaderWriteBytes);
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
    const Http2Stream* pStream = loop.handler.connection().getStream(1);
    ASSERT_NE(pStream, nullptr);
    EXPECT_EQ(pStream->isClosed(), loop.ctx.connections.now > drained + kDefaultStreamIdleTimeout);
  }
  EXPECT_TRUE(WasCancelled(loop, 1));
  EXPECT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
  EXPECT_FALSE(WasCancelled(loop, 3));
  EXPECT_EQ(loop.receivedData(3), fileContent);
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

// A response that used up its own credit waits for the client from the next flush that reaches it, at most one turn of
// the others later: they do not keep it.
TEST(Http2ProtocolHandler, ResponseWithoutCreditIsReleasedWhileTheOthersTakeTurns) {
  const std::string body = MakePatternedBody(2UL << 20U);
  Router router;
  SetStringRoute(router, body);

  // The first response has the credit for a single turn, the others for all of them.
  static constexpr uint32_t kCredit = 4U << 10U;
  Http2ProtocolLoopback loop(router, 16U << 20U, Http2ProtocolLoopback::kDefaultBufferBytes,
                             kConnectionWindowSize + kCredit);
  static constexpr std::string_view kPaths[]{"/string", "/string", "/string", "/string"};
  StartResponsesWithoutConnectionCredit(loop, kPaths);

  const auto start = loop.ctx.connections.now;
  const auto lastTurnEnd = start + (kSlowReaderWritePeriod * std::size(kPaths));
  static constexpr std::size_t kNbGrants = 12;
  for (std::size_t grant = 0; grant < kNbGrants; ++grant) {
    loop.advanceTime(kSlowReaderWritePeriod);
    GiveConnectionCredit(loop, kCredit);
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
    loop.pumpServerToClient();
    EXPECT_EQ(WasCancelled(loop, 1), loop.ctx.connections.now > lastTurnEnd + kDefaultStreamIdleTimeout)
        << "grant " << grant;
  }
  EXPECT_EQ(loop.receivedData(1).size(), kConnectionWindowSize + kCredit);
  // The other responses shared the rest of the credit.
  EXPECT_EQ(loop.streamResets.size(), 1U);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), std::size(kPaths) - 1U);
  EXPECT_EQ(loop.receivedData(3).size() + loop.receivedData(5).size() + loop.receivedData(7).size(),
            (kNbGrants - 1U) * kCredit);
}

// Credit granted while the output is not written yet is used once it is: meanwhile, the response waits for the
// output, like the others, and each write restarts its wait.
TEST(Http2ProtocolHandler, ResponseGrantedCreditWaitsForTheOutputLikeTheOthers) {
  using namespace std::chrono_literals;
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedContent(2UL << 20U, 'a');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  const std::string body = MakePatternedBody(100000);

  Router router;
  SetFileRoute(router, "/file", tmpFile.filePath().string());
  SetStringRoute(router, body);

  Http2ProtocolLoopback loop(router, kSlowReaderMaxOutboundBufferBytes);
  StartCreditStarvedResponseAndFileRead(loop);

  loop.advanceTime(30s);
  loop.client.sendWindowUpdate(1, static_cast<uint32_t>(body.size()));
  loop.pumpClientToServer();
  ASSERT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);

  std::size_t nbWrites = 0;
  while (loop.handler.hasPendingOutput()) {
    ASSERT_LT(++nbWrites, 100U);
    loop.advanceTime(kSlowReaderWritePeriod);
    loop.writeServerOutputPart(kSlowReaderWriteBytes);
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  }
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_EQ(loop.receivedData(1), body);
  EXPECT_EQ(loop.receivedData(3), fileContent);
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

// The turn of a response may come later than streamIdleTimeout, with many responses and a client reading slowly: a
// response that only lacks the credit of the connection, used by the others, is kept as long as they are written.
// Once the client gives no credit anymore, they are all released, whatever it sends besides.
TEST(Http2ProtocolHandler, ResponsesWaitingForTheirTurnAreKeptWhileTheOthersProgress) {
  using namespace std::chrono_literals;
  const std::string body = MakePatternedBody((1UL << 20U) + 100000U);
  Router router;
  SetStringRoute(router, body);

  Http2ProtocolLoopback loop(router, 16U << 20U, Http2ProtocolLoopback::kDefaultBufferBytes, kLargeStreamWindowSize);
  static constexpr std::string_view kPaths[]{
      "/string", "/string", "/string", "/string", "/string", "/string", "/string", "/string",
  };
  StartResponsesWithoutConnectionCredit(loop, kPaths);

  // A credit every 10 s: 80 s between two turns.
  static constexpr uint32_t kCredit = 4U << 10U;
  static constexpr std::size_t kNbTurns = 3;
  for (std::size_t grant = 0; grant < kNbTurns * std::size(kPaths); ++grant) {
    loop.advanceTime(10s);
    GiveConnectionCredit(loop, kCredit);
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
    ASSERT_EQ(loop.handler.connection().activeStreamCount(), std::size(kPaths)) << "grant " << grant;
  }
  EXPECT_TRUE(loop.streamResets.empty());
  for (uint32_t streamId = 3; streamId < 2U * std::size(kPaths); streamId += 2U) {
    EXPECT_EQ(loop.receivedData(streamId).size(), kNbTurns * kCredit) << "stream " << streamId;
  }

  const auto lastProgress = loop.ctx.connections.now;
  loop.client.discardPendingOutput();
  while (loop.ctx.connections.now < lastProgress + 50s) {
    loop.advanceTime(10s);
    loop.client.sendPing(PingFrame{});
    loop.client.sendWindowUpdate(3, 1000);
    loop.roundTrip();
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  }
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), std::size(kPaths));

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout + 1ms, false));
  loop.pumpServerToClient();
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
  for (uint32_t streamId = 1; streamId < 2U * std::size(kPaths); streamId += 2U) {
    EXPECT_TRUE(WasCancelled(loop, streamId)) << "stream " << streamId;
  }
}

// The responses to new requests are sent as soon as they are ready: they may use the credit that the connection just
// got before the responses waiting for it, which are kept as well.
TEST(Http2ProtocolHandler, ResponseWaitingForCreditIsKeptWhileNewResponsesUseIt) {
  using namespace std::chrono_literals;
  static constexpr uint32_t kSmallBodySize = 4U << 10U;
  const std::string body = MakePatternedBody((1UL << 20U) + 100000U);

  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200, std::string(kSmallBodySize, 'S')); });
  SetStringRoute(router, body);

  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kLargeStreamWindowSize);
  static constexpr std::string_view kPaths[]{"/string"};
  StartResponsesWithoutConnectionCredit(loop, kPaths);

  for (uint32_t streamId = 3; streamId <= 41U; streamId += 2U) {
    loop.advanceTime(10s);
    loop.client.discardPendingOutput();
    loop.client.sendWindowUpdate(0, kSmallBodySize);
    loop.request(streamId, MakeGetHeaders("/small"));
    ASSERT_EQ(loop.receivedData(streamId).size(), kSmallBodySize);
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
    ASSERT_EQ(loop.handler.connection().activeStreamCount(), 1U) << "stream " << streamId;
  }
  EXPECT_EQ(loop.receivedData(1).size(), kConnectionWindowSize);

  GiveConnectionCredit(loop, static_cast<uint32_t>(body.size()));
  EXPECT_EQ(loop.receivedData(1), body);
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

// The time spent by the handlers does not count in the waits started meanwhile. The ones started before go on.
TEST(Http2ProtocolHandler, WaitsStartedWhileHandlersRunRestartFromTheirEnd) {
  using namespace std::chrono_literals;
  const std::string body = MakePatternedBody(100000);
  Router router;
  SetStringRoute(router, body);

  Http2ProtocolLoopback loop(router);
  loop.connect();
  StartUploadThatStalls(loop);
  const auto firstWaitStart = loop.ctx.connections.now;

  loop.clockAdvance = 10s;
  loop.sendHeaders(3, MakeRequestHeaders("POST", "/upload"), false);
  loop.request(5, MakeGetHeaders("/string"));
  const auto workStart = loop.ctx.connections.now;
  const auto workEnd = workStart + 30s;
  loop.handler.restartStreamIdleTimes(workEnd);
  loop.state.lastActivity = workEnd;

  EXPECT_TRUE(loop.handler.onSweep(firstWaitStart + kDefaultStreamIdleTimeout + 1ms, false));
  loop.pumpServerToClient();
  EXPECT_TRUE(WasAnswered408AndReset(loop, 1));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 2U);

  EXPECT_TRUE(loop.handler.onSweep(workEnd + kDefaultStreamIdleTimeout, false));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 2U);

  EXPECT_TRUE(loop.handler.onSweep(workEnd + kDefaultStreamIdleTimeout + 1ms, false));
  loop.pumpServerToClient();
  EXPECT_TRUE(WasAnswered408AndReset(loop, 3));
  EXPECT_TRUE(WasCancelled(loop, 5));
}

// Handlers too fast to matter do not restart the waits.
TEST(Http2ProtocolHandler, FastHandlersDoNotRestartTheWaits) {
  using namespace std::chrono_literals;
  Router router;
  Http2ProtocolLoopback loop(router);
  loop.connect();
  StartUploadThatStalls(loop);
  const auto waitStart = loop.ctx.connections.now;
  loop.handler.restartStreamIdleTimes(waitStart + (kDefaultStreamIdleTimeout / 100));

  EXPECT_TRUE(loop.handler.onSweep(waitStart + kDefaultStreamIdleTimeout + 1ms, false));
  loop.pumpServerToClient();
  EXPECT_TRUE(WasAnswered408AndReset(loop, 1));
}

// The responses waiting in the output count from the end of the handlers that ran along with its last write, even once
// the sweep of the same iteration, whose time precedes the handlers, retried a write.
TEST(Http2ProtocolHandler, OutputWrittenWhileHandlersRunCountsFromTheirEnd) {
  using namespace std::chrono_literals;
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmpFile(tmpDir, MakePatternedContent(2UL << 20U, 'a'));

  Router router;
  SetFileRoute(router, "/file", tmpFile.filePath().string());

  for (const bool retriedWrite : {false, true}) {
    SCOPED_TRACE(retriedWrite);
    Http2ProtocolLoopback loop(router, kSlowReaderMaxOutboundBufferBytes, Http2ProtocolLoopback::kDefaultBufferBytes,
                               kLargeStreamWindowSize);
    StartFileReadAhead(loop);

    loop.advanceTime(10s);
    loop.writeServerOutputPart(kSlowReaderWriteBytes);
    const auto workEnd = loop.ctx.connections.now + 100s;
    loop.handler.restartStreamIdleTimes(workEnd);
    loop.state.lastActivity = workEnd;
    if (retriedWrite) {
      loop.writeServerOutputPart(kSlowReaderWriteBytes);
    }

    EXPECT_TRUE(loop.handler.onSweep(workEnd + kDefaultStreamIdleTimeout, false));
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

    EXPECT_TRUE(loop.handler.onSweep(workEnd + kDefaultStreamIdleTimeout + 1ms, false));
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  }
}

// std::chrono::milliseconds::max() keeps the streams waiting for the client as long as the connection lives.
TEST(Http2ProtocolHandler, StreamIdleTimeoutAtTheMaximumValueDisablesIt) {
  const std::string body = MakePatternedBody(100000);
  Router router;
  SetStringRoute(router, body);
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.http2.withStreamIdleTimeout(std::chrono::milliseconds::max());
  loop.connect();
  StartUploadThatStalls(loop);
  loop.request(3, MakeGetHeaders("/string"));
  ASSERT_EQ(loop.handler.connection().activeStreamCount(), 2U);

  EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now + std::chrono::hours(24), false));
  loop.pumpServerToClient();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 2U);
  EXPECT_TRUE(loop.streamResets.empty());
}

// A CONNECT tunnel waits for both of its ends as long as they want: it is not concerned.
TEST(Http2ProtocolHandler, StreamIdleTimeoutDoesNotCloseTunnels) {
  Router router;
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  loop.tunnelBridge->onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return 42; };
  loop.request(1, MakeConnectHeaders(), false);
  ASSERT_TRUE(loop.handler.isTunnelStream(1));

  EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now + std::chrono::hours(24), false));
  loop.pumpServerToClient();
  EXPECT_TRUE(loop.handler.isTunnelStream(1));
  EXPECT_TRUE(loop.streamResets.empty());
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
// Once its body is received, a request no longer waits for the client: its handler may run as long as its route
// allows (no per-route request timeout here), whatever streamIdleTimeout.
TEST(Http2ProtocolHandler, StreamIdleTimeoutDoesNotApplyToRunningHandlers) {
  HoldWork();
  Router router;
  router.setDefault(AnswerHeldWork);

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();
  StartUploadThatStalls(loop);
  loop.sendData(1, "end", true);
  loop.pumpClientToServer();
  ASSERT_TRUE(loop.handler.hasRequestsInProgress());

  EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now + std::chrono::hours(24), false));
  loop.pumpServerToClient();
  EXPECT_TRUE(loop.clientHeaders.empty());
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_TRUE(loop.handler.hasRequestsInProgress());

  // The work must complete before the handler, which owns its coroutine, is destroyed.
  ReleaseWork();
  ASSERT_TRUE(resumes.waitForPosts(1));
}

// The per-route timeout of a request counts the time spent by the other handlers, even when it ends with the idle time
// of a stream.
TEST(Http2ProtocolHandler, RequestTimeoutIsNotRestartedByOtherHandlers) {
  HoldWork();
  Router router;
  router.setPath(http::Method::GET, "/async", AnswerHeldWork).timeout(kDefaultStreamIdleTimeout);

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();
  loop.request(1, MakeGetHeaders("/async"));
  const auto requestStart = loop.ctx.connections.now;
  loop.handler.restartStreamIdleTimes(requestStart + std::chrono::seconds{30});

  EXPECT_TRUE(loop.handler.onSweep(requestStart + kDefaultStreamIdleTimeout + std::chrono::milliseconds{1}, false));
  loop.pumpServerToClient();
  EXPECT_EQ(loop.status(1), "408");

  ReleaseWork();
  ASSERT_TRUE(resumes.waitForPosts(1));
}
#endif

}  // namespace aeronet::http2
