#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/event.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/test_util.hpp"

namespace aeronet::test {

namespace {

// Long enough to tell a helper that returned at once from one that waited for its timeout, on a loaded machine.
constexpr std::chrono::milliseconds kLongTimeout{20000};

// Whether 'response' is complete, and none of its beginnings is.
bool CompleteAtItsEnd(std::string_view response) {
  for (std::size_t size = 0; size < response.size(); ++size) {
    if (IsHttp1ResponseComplete(response.substr(0, size))) {
      ADD_FAILURE() << "complete after " << size << " bytes over " << response.size() << ": " << response;
      return false;
    }
  }
  return IsHttp1ResponseComplete(response);
}

}  // namespace

TEST(IsHttp1ResponseCompleteTest, ContentLength) {
  EXPECT_TRUE(CompleteAtItsEnd("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nServer: x\r\n\r\nhello"));
  EXPECT_TRUE(CompleteAtItsEnd("HTTP/1.1 200 OK\r\ncontent-length:5\r\n\r\nhello"));
  EXPECT_TRUE(CompleteAtItsEnd("HTTP/1.1 200 OK\r\nCONTENT-LENGTH: \t005 \r\n\r\nhello"));
  // The body can look like the end of a head.
  EXPECT_TRUE(CompleteAtItsEnd("HTTP/1.1 200 OK\r\ncontent-length: 6\r\n\r\n\r\n\r\nab"));
  // The next response may follow.
  EXPECT_TRUE(IsHttp1ResponseComplete("HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nokHTTP/1.1 200 OK\r\n"));
}

TEST(IsHttp1ResponseCompleteTest, ContentLengthAsLastHeader) {
  EXPECT_TRUE(CompleteAtItsEnd("HTTP/1.1 200 OK\r\nserver: x\r\ncontent-length: 0\r\n\r\n"));
  EXPECT_TRUE(CompleteAtItsEnd("HTTP/1.1 200 OK\r\nserver: x\r\nContent-Length: 2\r\n\r\nok"));
}

TEST(IsHttp1ResponseCompleteTest, Chunked) {
  EXPECT_TRUE(CompleteAtItsEnd("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n0\r\n\r\n"));
  EXPECT_TRUE(
      CompleteAtItsEnd("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, Chunked\r\n\r\n2;ext=1\r\nok\r\n0\r\n\r\n"));
  // Data that looks like the last chunk.
  EXPECT_TRUE(CompleteAtItsEnd("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n9\r\nab0\r\n\r\ncd\r\n0\r\n\r\n"));
  // Trailers
  EXPECT_TRUE(CompleteAtItsEnd(
      "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n2\r\nok\r\n0\r\nx-a: 1\r\nx-b: 2\r\n\r\n"));
}

TEST(IsHttp1ResponseCompleteTest, NeverCompleteWithoutUsableFraming) {
  for (std::string_view received : {
           "",
           "HTTP/1.1 200 OK\r\nconnection: close\r\n\r\nhello",
           "HTTP/1.1 101 Switching Protocols\r\nupgrade: websocket\r\n\r\n",
           "HTTP/1.1 200 OK\r\nx-content-length: 0\r\n\r\n",
           "HTTP/1.1 200 OK\r\ncontent-length: \r\n\r\n",
           "HTTP/1.1 200 OK\r\ncontent-length: 1x\r\n\r\nhello",
           "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\nzz\r\nhello\r\n0\r\n\r\n",
           "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n\r\n0\r\n\r\n",
           "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n2\r\nhello\r\n0\r\n\r\n",
           "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\nFFFFFFFF\r\nhello\r\n0\r\n\r\n",
           "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\nFFFFFFFFFFFFFFFFFF\r\nhello\r\n0\r\n\r\n",
       }) {
    EXPECT_FALSE(IsHttp1ResponseComplete(received)) << received;
  }
}

TEST(ParseResponseTest, ChunkedBodyIsDecoded) {
  const auto resp = parseResponseOrThrow(
      "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\nx-a: b\r\n\r\n5;ext\r\nhello\r\n6\r\n world\r\n0\r\nx-t: "
      "1\r\n\r\n");
  EXPECT_EQ(resp.statusCode, 200);
  EXPECT_EQ(resp.reason, "OK");
  EXPECT_TRUE(resp.chunked);
  EXPECT_EQ(resp.body, "hello world");
  EXPECT_EQ(getHeader(resp, "x-a"), "b");
}

TEST(ParseResponseTest, TruncatedChunkedBodyKeepsTheWholeChunks) {
  const auto resp =
      parseResponseOrThrow("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n wor");
  EXPECT_TRUE(resp.chunked);
  EXPECT_EQ(resp.body, "hello");
}

TEST(ParseResponseTest, PlainBody) {
  const auto resp = parseResponseOrThrow("HTTP/1.1 404 Not Found\r\ncontent-length: 5\r\n\r\nhello");
  EXPECT_EQ(resp.statusCode, 404);
  EXPECT_EQ(resp.reason, "Not Found");
  EXPECT_FALSE(resp.chunked);
  EXPECT_EQ(resp.body, "hello");
}

TEST(PollSocketTest, ReportsTheAwaitedEventsOnly) {
  LoopbackPeer peer;
  const ClientConnection client(peer.port());
  const NativeHandle peerFd = peer.accept();

  EXPECT_EQ(PollSocket(client.fd(), EventIn, 0ms), 0U);
  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(PollSocket(client.fd(), EventIn, 50ms), 0U);
  EXPECT_GE(std::chrono::steady_clock::now() - start, 25ms);  // the timers of Windows are coarse
  EXPECT_EQ(PollSocket(client.fd(), EventOut, kLongTimeout), EventOut);
  EXPECT_EQ(PollSocket(client.fd(), EventIn | EventOut, kLongTimeout), EventOut);

  sendAll(peerFd, "x");
  EXPECT_EQ(PollSocket(client.fd(), EventIn, kLongTimeout), EventIn);
  EXPECT_EQ(PollSocket(client.fd(), EventIn | EventOut, kLongTimeout), EventIn | EventOut);
}

TEST(PollSocketTest, ClosedByThePeer) {
  LoopbackPeer peer;
  ClientConnection client(peer.port());
  const NativeHandle peerFd = peer.accept();
  client.close();
  EXPECT_EQ(PollSocket(peerFd, EventIn, kLongTimeout), EventIn);
}

TEST(RecvWithTimeoutTest, ReturnsAtTheEndOfAResponseOfAnOpenConnection) {
  static constexpr std::string_view kResponses[]{
      "HTTP/1.1 200 OK\r\nserver: x\r\ncontent-length: 0\r\n\r\n",
      "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n2\r\nok\r\n0\r\nx-t: 1\r\n\r\n",
  };
  LoopbackPeer peer;
  const ClientConnection client(peer.port());
  const NativeHandle peerFd = peer.accept();
  for (const std::string_view response : kResponses) {
    sendAll(peerFd, response);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(recvWithTimeout(client.fd(), kLongTimeout), response);
    EXPECT_LT(std::chrono::steady_clock::now() - start, kLongTimeout / 2);
  }
}

TEST(RecvWithTimeoutTest, ReturnsWhatWasReceived) {
  LoopbackPeer peer;
  ClientConnection client(peer.port());
  const NativeHandle peerFd = peer.accept();

  EXPECT_EQ(recvWithTimeout(peerFd, 0ms), "");
  EXPECT_EQ(recvWithTimeout(peerFd, 10ms), "");

  sendAll(client.fd(), "tunnel");
  EXPECT_EQ(recvWithTimeout(peerFd, 50ms), "tunnel");  // until the timeout: nothing tells its end
  sendAll(client.fd(), "tunnel");
  EXPECT_EQ(recvWithTimeout(peerFd, kLongTimeout, 6), "tunnel");

  sendAll(client.fd(), "HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\nab");
  client.close();
  EXPECT_TRUE(recvWithTimeout(peerFd, kLongTimeout).ends_with("ab"));
}

}  // namespace aeronet::test
