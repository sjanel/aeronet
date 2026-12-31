#include "connection-loopback.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/router.hpp"
#include "test-server-context.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/async-handler-state.hpp"
#include "aeronet/request-task.hpp"
#endif

#ifndef AERONET_MACOS
#include "aeronet/file-load-progress.hpp"
#include "aeronet/file-loader-test-support.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/file.hpp"
#include "aeronet/temp-file.hpp"
#endif

#ifdef AERONET_LINUX
#include <cstdint>

#include "aeronet/system-error.hpp"
#include "aeronet/vector.hpp"

#define AERONET_WANT_SENDFILE_PREAD_OVERRIDES
#include "aeronet/sys-test-support.hpp"
#endif

namespace aeronet::test {
namespace {

// A route echoing the method, the path and the body of its requests.
Router EchoRouter() {
  Router router;
  router.setPath(http::Method::GET | http::Method::POST, "/echo", [](const HttpRequestView& req) {
    std::string body(http::MethodToStr(req.method()));
    body.append(" ").append(req.path()).append(" ").append(req.body());
    return HttpResponse(body);
  });
  return router;
}

// The output of a loopback serving 'input' fed in pieces of 'pieceSize' bytes (all of it at once with 0), the client
// closing its connection after it.
std::string Serve(std::string_view input, std::size_t pieceSize, HttpServerConfig config = HttpServerConfig()) {
  ConnectionLoopback loop(std::move(config), EchoRouter());
  if (pieceSize == 0) {
    pieceSize = input.size();
  }
  for (std::size_t pos = 0; pos < input.size(); pos += pieceSize) {
    loop.feed(input.substr(pos, pieceSize));
  }
  loop.closeClient();
  EXPECT_TRUE(loop.closed());
  return loop.takeOutput();
}

// A protocol handler with output to write, then the same number of bytes again 'nbRefills' times: what an HTTP/2 one
// reads from its files as its output is written.
class RefillingHandler final : public IProtocolHandler {
 public:
  RefillingHandler(std::size_t nbBytes, int nbRefills) : _output(nbBytes), _pending(nbBytes), _nbRefills(nbRefills) {}

  [[nodiscard]] ProtocolType type() const noexcept override { return ProtocolType::Http2; }

  [[nodiscard]] ProtocolProcessResult processInput(std::span<const std::byte> /*data*/) override { return {}; }

  [[nodiscard]] std::span<const std::byte> getPendingOutput() const noexcept override {
    return std::span(_output).first(_pending);
  }

  void onOutputWritten(std::size_t bytesWritten) override {
    _pending -= bytesWritten;
    if (_pending == 0 && _nbRefills != 0) {
      --_nbRefills;
      _pending = _output.size();
    }
  }

  void onTransportClosing() override {}

 private:
  std::vector<std::byte> _output;
  std::size_t _pending;
  int _nbRefills;
};

std::string_view::size_type Count(std::string_view str, std::string_view pattern) {
  std::string_view::size_type count = 0;
  for (auto pos = str.find(pattern); pos != std::string_view::npos; pos = str.find(pattern, pos + pattern.size())) {
    ++count;
  }
  return count;
}

}  // namespace

TEST(ConnectionLoopbackTest, ServesARequestAndKeepsTheConnection) {
  ConnectionLoopback loop(HttpServerConfig(), EchoRouter());
  loop.feed("GET /echo HTTP/1.1\r\nHost: h\r\n\r\n");
  const std::string output = loop.takeOutput();
  EXPECT_TRUE(output.starts_with("HTTP/1.1 200 \r\n")) << output;
  EXPECT_TRUE(output.contains(std::string("date: ").append(kCachedDate))) << output;
  EXPECT_TRUE(output.ends_with("\r\n\r\nGET /echo ")) << output;
  EXPECT_FALSE(loop.closed());

  loop.feed("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\n\r\nabc");
  EXPECT_TRUE(loop.takeOutput().ends_with("\r\n\r\nPOST /echo abc"));
  EXPECT_FALSE(loop.closed());

  loop.closeClient();
  EXPECT_TRUE(loop.closed());
  EXPECT_TRUE(loop.takeOutput().empty());
  loop.feed("GET /echo HTTP/1.1\r\nHost: h\r\n\r\n");  // dropped
  EXPECT_TRUE(loop.takeOutput().empty());
}

// An idle connection holds no request: it is lent the last one released by the event loop for each of its requests.
TEST(ConnectionLoopbackTest, RequestIsLentUntilItIsServed) {
  std::vector<const HttpRequestView*> requests;
  Router router;
  router.setDefault([&requests](const HttpRequestView& req) {
    requests.push_back(&req);
    return HttpResponse(req.headerValueOrEmpty("x-id"));
  });
  ConnectionLoopback loop(HttpServerConfig(), std::move(router));
  EXPECT_EQ(loop.state().pRequest, nullptr);
  for (const std::string_view input : {
           "GET / HTTP/1.1\r\nHost: h\r\nX-Id: 1\r\n\r\n",                                         // whole
           "POST / HTTP/1.1\r\nHost: h\r\nX-Id: 2\r\nContent-Length: 5\r\n\r\nabcde",              // fixed length body
           "POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n1\r\na\r\n0\r\n\r\n",  // chunked body
       }) {
    // Kept from the first bytes of the request to its last one, whatever the read ending there.
    for (std::size_t firstRead = 1; firstRead < input.size(); ++firstRead) {
      loop.feed(input.substr(0, firstRead));
      EXPECT_NE(loop.state().pRequest, nullptr) << firstRead;
      EXPECT_TRUE(loop.takeOutput().empty());
      loop.feed(input.substr(firstRead));
      EXPECT_EQ(loop.state().pRequest, nullptr) << firstRead;
      EXPECT_TRUE(loop.takeOutput().starts_with("HTTP/1.1 200 \r\n"));
    }
  }
  ASSERT_FALSE(requests.empty());
  EXPECT_TRUE(std::ranges::all_of(requests, [&requests](const auto* pReq) { return pReq == requests.front(); }));
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(ConnectionLoopbackTest, RequestIsKeptByItsAsyncHandler) {
  Router router;
  router.setPath(http::Method::POST, "/async", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const std::string_view body = co_await req.bodyAwaitable();
    co_return HttpResponse(body);
  });
  ConnectionLoopback loop(HttpServerConfig(), std::move(router));
  loop.feed("POST /async HTTP/1.1\r\nHost: h\r\nContent-Length: 5\r\n\r\nab");
  EXPECT_NE(loop.state().pRequest, nullptr);
  loop.feed("cde");
  EXPECT_TRUE(loop.takeOutput().ends_with("\r\n\r\nabcde"));
  EXPECT_EQ(loop.state().pRequest, nullptr);

  // An abandoned handler still uses the request until its deferred work completes, even without input left (the request
  // of a connection that failed is erased).
  ConnectionState& state = loop.state();
  loop.ctx.io.lendRequest(state);
  AsyncHandlerState& async = state.ensureAsyncState(loop.ctx.connections.asyncHandlerStatePool());
  async.active = true;
  loop.ctx.io.releaseServedInBuffer(state);
  EXPECT_NE(state.pRequest, nullptr);
  async.active = false;
  loop.ctx.io.releaseServedInBuffer(state);
  EXPECT_EQ(state.pRequest, nullptr);
}
#endif

// Nothing was received: no request was lent to the connection.
TEST(ConnectionLoopbackTest, TimeoutOfTheFirstRequestIsAnsweredWithoutRequest) {
  HttpServerConfig config;
  config.withHeaderReadTimeout(std::chrono::milliseconds{100});
  ConnectionLoopback loop(std::move(config), EchoRouter());
  loop.ctx.connections.now += std::chrono::seconds{1};
  loop.ctx.maintenance.sweepIdleConnections();
  EXPECT_TRUE(loop.takeOutput().starts_with("HTTP/1.1 408 "));
  EXPECT_TRUE(loop.closed());
}

TEST(ConnectionLoopbackTest, ReadsDoNotChangeTheResponses) {
  // Pipelined requests, a chunked body with trailers, Connection: close ending the connection before the last request.
  static constexpr std::string_view kInput =
      "GET /echo?a=1 HTTP/1.1\r\nHost: h\r\n\r\n"
      "POST /echo HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n3;ext=1\r\nabc\r\n2\r\nde\r\n0\r\nx-t: "
      "v\r\n\r\n"
      "HEAD /echo HTTP/1.1\r\nHost: h\r\n\r\n"
      "GET /missing HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n"
      "GET /echo HTTP/1.1\r\nHost: h\r\n\r\n";
  const std::string whole = Serve(kInput, 0);
  EXPECT_EQ(Count(whole, "HTTP/1.1 200 \r\n"), 3U) << whole;
  EXPECT_TRUE(whole.contains("POST /echo abcde")) << whole;
  EXPECT_TRUE(whole.contains("HTTP/1.1 404 ")) << whole;
  EXPECT_EQ(Count(whole, "HTTP/1.1 "), 4U) << whole;  // the request after Connection: close is not served
  for (const std::size_t pieceSize : {1U, 2U, 7U, 64U}) {
    EXPECT_EQ(Serve(kInput, pieceSize), whole) << pieceSize;
  }
}

TEST(ConnectionLoopbackTest, ContinueIsSentOnlyToAClientWaitingForIt) {
  static constexpr std::string_view kHead =
      "POST /echo HTTP/1.1\r\nHost: h\r\nExpect: 100-continue\r\nContent-Length: 2\r\n\r\n";
  ConnectionLoopback loop(HttpServerConfig(), EchoRouter());
  loop.feed(kHead);
  EXPECT_EQ(loop.takeOutput(), "HTTP/1.1 100 Continue\r\n\r\n");
  loop.feed("ok");
  EXPECT_TRUE(loop.takeOutput().ends_with("\r\n\r\nPOST /echo ok"));

  // The body received with the head: the response directly.
  std::string request(kHead);
  request.append("ok");
  const std::string output = Serve(request, 0);
  EXPECT_TRUE(output.starts_with("HTTP/1.1 200 \r\n")) << output;
}

TEST(ConnectionLoopbackTest, HeadTooLargeIsAnsweredThenClosed) {
  HttpServerConfig config;
  config.maxHeaderBytes = 128;
  for (const std::size_t pieceSize : {0U, 1U, 50U}) {
    const std::string request = std::string("GET /echo HTTP/1.1\r\nx-long: ").append(200, 'a').append("\r\n\r\n");
    const std::string output = Serve(request, pieceSize, config);
    EXPECT_TRUE(output.starts_with("HTTP/1.1 431 ")) << pieceSize << ' ' << output;
  }
}

TEST(ConnectionLoopbackTest, RoutesHaveTheConfiguredBodyLimit) {
  HttpServerConfig config;
  config.maxBodyBytes = 2;
  const std::string output = Serve("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\n\r\nabc", 0, config);
  EXPECT_TRUE(output.starts_with("HTTP/1.1 413 ")) << output;
  EXPECT_TRUE(
      Serve("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 2\r\n\r\nab", 0, config).ends_with("POST /echo ab"));
}

TEST(ConnectionLoopbackTest, InputDeferredByTheFairnessBudgetIsServed) {
  HttpServerConfig config;
  config.maxPerEventReadBytes = 1024;
  config.minReadChunkBytes = 512;
  std::string input;
  for (int idx = 0; idx < 40; ++idx) {
    input.append("GET /echo HTTP/1.1\r\nHost: h\r\n\r\n");
  }
  input.append("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 5000\r\n\r\n").append(5000, 'x');
  for (const std::size_t pieceSize : {0U, 100U}) {
    const std::string output = Serve(input, pieceSize, config);
    EXPECT_EQ(Count(output, "HTTP/1.1 200 \r\n"), 41U) << pieceSize;
    EXPECT_TRUE(output.ends_with(std::string("POST /echo ").append(5000, 'x'))) << pieceSize;
  }
}

// The output that a protocol handler holds is written at once, however large: a streaming handler makes room for its
// next bytes this way. What it adds to it meanwhile is written after the other ready connections were served.
TEST(ConnectionLoopbackTest, OnlyTheRefilledOutputIsDeferred) {
  static constexpr std::size_t kNbBytes = 3UL << 20U;
  ConnectionLoopback loop;
  ConnectionState& state = loop.state();

  state.protocolHandler = std::make_unique<RefillingHandler>(kNbBytes, 0);
  loop.flush();
  EXPECT_EQ(loop.takeOutput().size(), kNbBytes);
  EXPECT_FALSE(state.outputDeferred);

  state.protocolHandler = std::make_unique<RefillingHandler>(kNbBytes, 2);
  for (int nbFlushesLeft = 2; nbFlushesLeft >= 0; --nbFlushesLeft) {
    state.outputDeferred = false;
    loop.flush();
    EXPECT_EQ(loop.takeOutput().size(), kNbBytes);
    EXPECT_EQ(state.outputDeferred, nbFlushesLeft != 0);
    EXPECT_FALSE(state.waitingWritable);
  }
  EXPECT_FALSE(state.hasPendingOutput());
}

TEST(ConnectionLoopbackTest, IncompleteRequestAtCloseIsNotAnswered) {
  EXPECT_TRUE(Serve("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 10\r\n\r\nabc", 0).empty());
  EXPECT_TRUE(Serve("GET /echo HTTP/1.1\r\nHost:", 0).empty());
}

#ifdef AERONET_LINUX

namespace {

// A connection sending a file, to a socket that only takes the bytes given to flush(). The loads of the file from the
// disk last until completeLoad().
class FileSendLoopbackTest : public ::testing::Test {
 protected:
  static constexpr std::size_t kRegionSize = internal::FileLoadProgress::kRegionSize;
  static constexpr IoAction kNotInPageCache{-1, error::kWouldBlock};
  static constexpr IoAction kInPageCache{1, 0};

  FileSendLoopbackTest() {
    static constexpr std::size_t kFileSize = 4U * kRegionSize;
    loop.state().attachFilePayload(FilePayload{.file = File(path), .offset = 0, .length = kFileSize});
    socketTakes(0);
  }

  void socketTakes(std::size_t nbBytes) {
    vector<IoAction> actions(32, IoAction{-1, error::kWouldBlock});
    if (nbBytes != 0) {
      actions.front() = {static_cast<int64_t>(nbBytes), 0};
    }
    g_sendfile_actions.setActions(loop.fd(), std::move(actions));
  }

  void flush(std::size_t nbBytes) {
    socketTakes(nbBytes);
    loop.flush();
    socketTakes(0);
  }

  // Ends the load in progress, as the event loop of a server.
  void completeLoad() {
    const FileRequesters requesters = TakeLoaded(*loop.ctx.fileLoader, 1);
    ASSERT_EQ(requesters.size(), 1U);
    EXPECT_TRUE(progress().complete(requesters.front().offset));
  }

  void sweepAfterKeepAliveTimeout() {
    loop.ctx.connections.now += loop.ctx.config.keepAliveTimeout + std::chrono::milliseconds{1};
    loop.ctx.maintenance.sweepIdleConnections();
  }

  internal::FileLoadProgress& progress() { return loop.state().fileSend.loadProgress; }

  QueueResetGuard<decltype(g_preadv2_path_actions)> preadGuard{g_preadv2_path_actions};
  QueueResetGuard<decltype(g_sendfile_actions)> sendfileGuard{g_sendfile_actions};
  ScopedTempDir tmpDir;
  ScopedTempFile file{tmpDir, std::string(4U * kRegionSize, 'f')};
  std::string path{file.filePath().string()};
  ConnectionLoopback loop;
};

}  // namespace

// However many times the output is flushed, a file is not loaded further than the region following the one being sent.
TEST_F(FileSendLoopbackTest, OnlyTheNextRegionIsLoadedAhead) {
  g_preadv2_path_actions.setActions(path, {kNotInPageCache});
  flush(0);
  completeLoad();
  EXPECT_EQ(progress().loadedEnd, kRegionSize);

  // Each region found in the page cache takes two of them: its first and last bytes.
  g_preadv2_path_actions.setActions(path, vector<IoAction>(8, kInPageCache));
  for (int nbFlushes = 0; nbFlushes < 4; ++nbFlushes) {
    flush(1000);
    EXPECT_EQ(progress().loadedEnd, 2U * kRegionSize);
  }
  EXPECT_EQ(g_preadv2_path_actions.size(path), 6U);

  flush(kRegionSize - 4000U);
  EXPECT_EQ(loop.state().fileSend.filePayload.offset, kRegionSize);
  flush(0);
  EXPECT_EQ(progress().loadedEnd, 3U * kRegionSize);
  EXPECT_EQ(g_preadv2_path_actions.size(path), 4U);
}

// The last write tried once keepAliveTimeout elapsed may find that the next bytes are not in the page cache: the
// connection then waits for the disk.
TEST_F(FileSendLoopbackTest, LoadStartedByTheLastWriteKeepsTheConnection) {
  g_preadv2_path_actions.setActions(path, {kInPageCache, kInPageCache});
  flush(1000);
  ASSERT_TRUE(loop.state().waitingWritable);
  ASSERT_EQ(progress().loading, 0U);

  for (int nbTimeouts = 0; nbTimeouts < 3; ++nbTimeouts) {
    if (nbTimeouts == 0) {
      g_preadv2_path_actions.setActions(path, {kNotInPageCache});
    }
    sweepAfterKeepAliveTimeout();
    ASSERT_FALSE(loop.closed());
    EXPECT_TRUE(loop.state().isFileSendWaitingForDisk());
  }

  // Once loaded, the client is waited for again.
  completeLoad();
  EXPECT_FALSE(loop.state().isFileSendWaitingForDisk());
  sweepAfterKeepAliveTimeout();
  EXPECT_TRUE(loop.closed());
}

// The load of the next region does not keep a connection whose client does not read the current one.
TEST_F(FileSendLoopbackTest, RegionLoadedAheadDoesNotKeepAStalledClient) {
  g_preadv2_path_actions.setActions(path, {kNotInPageCache, kNotInPageCache});
  flush(0);
  completeLoad();
  flush(1000);
  ASSERT_EQ(progress().loading, 1U);
  EXPECT_FALSE(loop.state().isFileSendWaitingForDisk());

  sweepAfterKeepAliveTimeout();
  EXPECT_TRUE(loop.closed());
}
#endif

#ifdef AERONET_WINDOWS
// The system cannot tell whether the page cache holds a file: the event loop reads none of its bytes before a
// background thread loaded them. They are then sent without another load for a while.
TEST(ConnectionLoopbackTest, FileIsLoadedOnceBeforeItIsSent) {
  static constexpr std::size_t kRegionSize = internal::FileLoadProgress::kRegionSize;
  ScopedTempDir tmpDir;
  const ScopedTempFile file(tmpDir, std::string(2U * kRegionSize, 'f'));
  const auto makePayload = [path = file.filePath().string()] {
    return FilePayload{.file = File(path), .offset = 0, .length = 2U * kRegionSize};
  };
  ConnectionLoopback loop;
  ConnectionState& state = loop.state();
  state.attachFilePayload(makePayload());
  loop.flush();
  EXPECT_TRUE(state.isFileSendWaitingForDisk());
  EXPECT_EQ(state.fileSend.filePayload.offset, 0U);

  const FileRequesters requesters = TakeLoaded(*loop.ctx.fileLoader, 1);
  ASSERT_EQ(requesters.size(), 1U);
  EXPECT_TRUE(state.fileSend.loadProgress.complete(requesters.front().offset));
  loop.flush();
  EXPECT_GT(state.fileSend.filePayload.offset, 0U);

  internal::FileLoadProgress progress;
  EXPECT_EQ(loop.ctx.loadedFileBytes(makePayload(), progress, kRegionSize, loop.fd(), 0), kRegionSize);
}
#endif

}  // namespace aeronet::test
