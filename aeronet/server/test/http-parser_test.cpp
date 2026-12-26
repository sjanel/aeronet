#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>

#include "aeronet/char-hexadecimal-converter.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/reset-before-each-test.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"

using namespace std::chrono_literals;

namespace aeronet {

namespace {

// Shared server used by most tests. A short poll interval keeps NeedMore round-trips fast.
test::TestServer ts;
const test::ResetBeforeEachTest resetTs(ts);
const auto port = ts.port();

// Echo the request body back in the response.
void InstallEchoHandler() {
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(req.body()); });
}

// Sends an HTTP request with a fixed-length body split into two TCP writes.
// Returns the raw response string.
std::string SendSplit(uint16_t targetPort, std::string_view head, std::string_view firstChunk,
                      std::string_view restChunk, std::chrono::milliseconds delayBetween = 15ms) {
  test::ClientConnection conn(targetPort);
  NativeHandle fd = conn.fd();
  test::sendAll(fd, head);
  test::sendAll(fd, firstChunk);
  std::this_thread::sleep_for(delayBetween);
  test::sendAll(fd, restChunk);
  return test::recvUntilClosed(fd);
}

// Sends head, then body in parts of at most partSize bytes, each in its own write, pausing between them so that the
// server reads them separately. Returns the raw response string.
std::string SendInParts(uint16_t targetPort, std::string_view head, std::string_view body, std::size_t partSize,
                        std::chrono::microseconds delayBetween = 2ms) {
  test::ClientConnection conn(targetPort);
  NativeHandle fd = conn.fd();
  EXPECT_TRUE(SetTcpNoDelay(fd));  // the parts are not coalesced while the previous one is not acknowledged
  test::sendAll(fd, head);
  while (!body.empty()) {
    const std::size_t partLen = std::min(partSize, body.size());
    test::sendAll(fd, body.substr(0, partLen));
    body.remove_prefix(partLen);
    std::this_thread::sleep_for(delayBetween);
  }
  return test::recvUntilClosed(fd);
}

// The response to 'raw', waited for at most 2 s: a server waiting for the rest of a request that can no longer be valid
// (until a timeout, if configured) answers nothing.
std::string SendAndCollectPromptly(std::string_view raw) {
  test::ClientConnection conn(port);
  test::sendAll(conn.fd(), raw);
  return test::recvUntilClosed(conn.fd(), 2s);
}

constexpr std::string_view kChunkedHead =
    "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n";

// FNV-1a: tells large bodies apart without echoing them.
uint64_t Fnv1a(std::string_view data) {
  uint64_t hash = 14695981039346656037ULL;
  for (const char ch : data) {
    hash = (hash ^ static_cast<unsigned char>(ch)) * 1099511628211ULL;
  }
  return hash;
}

}  // namespace

TEST(HttpParserRequestHead, BareCRIsRejectedWithoutWaitingForAnotherLineTerminator) {
  const std::string resp = test::sendAndCollect(port, "GET / HTTP/1.1\r\nHost: bad\rX");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
}

// A client using LF as line terminator never sends the CR the head is searched for: the request is answered 400 as soon
// as it is received, instead of waiting for the rest of a head that cannot be valid.
TEST(HttpParserRequestHead, BareLfLineEndingsAreRejectedWithoutWaiting) {
  InstallEchoHandler();
  for (const std::string_view raw : {
           "GET / HTTP/1.1\nHost: x\n\n",
           "GET / HTTP/1.1\nHost: x\nConnection: close\n\n",
           "GET / HTTP/1.0\n\n",
           "GET / HTTP/1.1\nHost: x\n",
           "POST / HTTP/1.1\nHost: x\nContent-Length: 5\n\nHello",
           "GET / HTTP/1.1\r\nHost: x\n\n",
           "GET / HTTP/1.1\r\nHost: x\r\n\n",
           "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\n",
           "GET / HTTP/1.1\nHost: x\r\n\r\n",
       }) {
    SCOPED_TRACE(raw);
    const std::string resp = SendAndCollectPromptly(raw);
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
    EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
  }
}

// Same for fewer bytes than the shortest request line, otherwise waited for: a bare CR or LF cannot start a request.
TEST(HttpParserRequestHead, ShortInputThatCannotStartARequestIsRejectedWithoutWaiting) {
  InstallEchoHandler();
  for (const std::string_view raw : {"\n", "\n\n", "GET /\n", "\r\n\n", "\rX", "GET\r\r"}) {
    SCOPED_TRACE(raw);
    const std::string resp = SendAndCollectPromptly(raw);
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
    EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
  }
}

// The line being received, not the ones parsed by the previous reads, is the one a bare LF is looked for in.
TEST(HttpParserRequestHead, BareLfInTheRestOfAHeadReceivedInSeveralReadsIsRejected) {
  InstallEchoHandler();
  for (const std::string_view rest : {"\nHost: x\n\n", "Host: x\n\n", "\n", "st: x\r\nX: y\n"}) {
    SCOPED_TRACE(rest);
    test::ClientConnection conn(port);
    ASSERT_TRUE(SetTcpNoDelay(conn.fd()));
    test::sendAll(conn.fd(), "GET / HTTP/1.1\r\nHo");
    std::this_thread::sleep_for(15ms);
    test::sendAll(conn.fd(), rest);
    const std::string resp = test::recvUntilClosed(conn.fd(), 2s);
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
  }
}

// A CR followed by its LF in another read is a CRLF, whichever line it ends.
TEST(HttpParserRequestHead, CrLfSplitBetweenReadsIsNotABareLf) {
  InstallEchoHandler();
  struct Split {
    std::string_view first;
    std::string_view rest;
  };
  for (const auto& [first, rest] : {
           Split{"GET / HTTP/1.1\r", "\nHost: x\r\nConnection: close\r\n\r\n"},
           Split{"GET / HTTP/1.1\r\nHost: x\r", "\nConnection: close\r\n\r\n"},
           Split{"GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r", "\n"},
       }) {
    SCOPED_TRACE(first);
    const std::string resp = SendSplit(port, first, "", rest);
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  }
}

TEST(HttpParserRequestHead, WaitsWhenHeaderCRIsLastBufferedByte) {
  InstallEchoHandler();
  const std::string resp = SendSplit(port, "GET / HTTP/1.1\r\nHost: x\r", {}, "\nConnection: close\r\n\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// =============================================================================
// Fixed-length body (decodeFixedLengthBody)
// =============================================================================

// GET with no Content-Length: body treated as empty immediately (no waiting).
TEST(HttpParserFixedLength, NoContentLength) {
  InstallEchoHandler();
  std::string req = "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// Content-Length: 0 — empty body, Ready immediately.
TEST(HttpParserFixedLength, ZeroContentLength) {
  InstallEchoHandler();
  std::string req = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// Body fully present in the first TCP segment — Ready path.
TEST(HttpParserFixedLength, FullBodyInOneShot) {
  InstallEchoHandler();
  std::string body = "Hello";
  std::string req = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nConnection: close\r\n\r\n" + body;
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("Hello")) << resp;
}

// NeedMore path (line 132): headers arrive first, body bytes arrive later.
// The server must buffer partial data and only dispatch once totalNeeded bytes are present.
TEST(HttpParserFixedLength, NeedMore_PartialBodyThenRest) {
  InstallEchoHandler();
  std::string head = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\nConnection: close\r\n\r\n";
  std::string resp = SendSplit(port, head, "Hello", "World");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("HelloWorld")) << resp;
}

// NeedMore with only 1 byte of body delivered initially.
TEST(HttpParserFixedLength, NeedMore_OneByteAtATime) {
  InstallEchoHandler();
  std::string head = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\nConnection: close\r\n\r\n";
  std::string resp = SendSplit(port, head, "A", "BCD");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("ABCD")) << resp;
}

// Content-Length with non-numeric value → 400 Bad Request.
TEST(HttpParserFixedLength, InvalidContentLength_NonNumeric) {
  std::string req = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: abc\r\nConnection: close\r\n\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
}

// Content-Length with trailing non-numeric chars → 400 Bad Request.
TEST(HttpParserFixedLength, InvalidContentLength_TrailingGarbage) {
  std::string req = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5abc\r\nConnection: close\r\n\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
}

// Content-Length value exceeds configured maxBodyBytes → 413 Payload Too Large.
TEST(HttpParserFixedLength, ContentLengthExceedsMaxBodyBytes) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxBodyBytes(16); });
  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req) { return req.makeResponse(req.body()); });

  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 32\r\nConnection: close\r\n\r\n" + std::string(32, 'X');
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 413")) << resp;
}

// Expect: 100-continue with Content-Length: 0 — server must NOT send 100 Continue.
TEST(HttpParserFixedLength, Expect100Continue_ZeroBody_NoInterim) {
  InstallEchoHandler();
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nExpect: 100-continue\r\nConnection: close\r\n\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_FALSE(resp.starts_with("HTTP/1.1 100")) << "Should not receive 100 Continue for zero-length body\n" << resp;
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// Expect: 100-continue with a non-zero body — server sends 100 Continue, then the final 200.
TEST(HttpParserFixedLength, Expect100Continue_NonZeroBody_InterimThenFinal) {
  InstallEchoHandler();
  test::ClientConnection conn(port);
  const std::string resp = test::SendExpectingContinue(
      conn.fd(), "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\nConnection: close\r\n\r\n",
      "Hello");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("Hello")) << resp;
}

// Expect: 100-continue with the body received along with the head: 100 Continue is not needed (RFC 9110 §10.1.1).
TEST(HttpParserFixedLength, Expect100Continue_BodyWithHead_NoInterim) {
  InstallEchoHandler();
  const std::string resp = test::sendAndCollect(
      port,
      "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\nConnection: close\r\n\r\nHello");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("Hello")) << resp;
}

// =============================================================================
// Chunked body (decodeChunkedBody)
// =============================================================================

// Minimal chunked request: a single chunk followed by the terminator.
TEST(HttpParserChunked, SingleChunk) {
  InstallEchoHandler();
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "5\r\nHello\r\n"
      "0\r\n\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("Hello")) << resp;
}

// Multiple chunks must be concatenated in order.
TEST(HttpParserChunked, MultipleChunks) {
  InstallEchoHandler();
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "3\r\nfoo\r\n"
      "3\r\nbar\r\n"
      "3\r\nbaz\r\n"
      "0\r\n\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("foobarbaz")) << resp;
}

// Just the terminator chunk: body must be empty.
TEST(HttpParserChunked, EmptyBody_OnlyTerminator) {
  InstallEchoHandler();
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "0\r\n\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// NeedMore path (line 151): the chunk-size line arrives without its terminating CRLF.
// The server must wait for more data before it can parse the chunk size.
TEST(HttpParserChunked, NeedMore_NoChunkSizeCRLF) {
  InstallEchoHandler();
  std::string head = "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
  // Send the chunk size "5" without its trailing CRLF.
  std::string resp = SendSplit(port, head, "5", "\r\nHello\r\n0\r\n\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("Hello")) << resp;
}

TEST(HttpParserChunked, BareCarriageReturnInChunkSizeLineIsRejected) {
  const std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "5\rX";

  const std::string resp = test::sendAndCollect(port, req);

  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
}

// A bare LF never completes into the CRLF ending a line of the chunked framing: a chunk-size line, the line ending
// chunk data, the empty line ending the body, or a trailer line. Rejected as soon as received, with no CR following it
// for the framing to find.
TEST(HttpParserChunked, BareLfLineEndingsAreRejectedWithoutWaiting) {
  InstallEchoHandler();
  for (const std::string_view chunks : {
           "5\nhello\n0\n\n",                        // LF-only framing
           "5\n",                                    // first chunk-size line
           "5;ext\n",                                // ... with an extension
           "5\r\nhello\r\n5\nhello\n",               // a following chunk-size line
           "5\r\nhello\n",                           // end of the chunk data
           "5\r\nhello\r\n0\r\n\n",                  // empty line ending the body
           "0\r\n\n",                                // ... of a body without chunk
           "5\r\nhello\r\n0\r\nX-Tag: v\n\n",        // trailer line
           "5\r\nhello\r\n0\r\nX-A: 1\r\nX-B: 2\n",  // second trailer line
       }) {
    SCOPED_TRACE(chunks);
    const std::string resp = SendAndCollectPromptly(std::string(kChunkedHead).append(chunks));
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
    EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
  }
}

// ... whether it is received in the first read of the framing or in a later one.
TEST(HttpParserChunked, BareLfInChunkedFramingReceivedInSeveralReadsIsRejected) {
  InstallEchoHandler();
  struct Split {
    std::string_view first;
    std::string_view rest;
  };
  for (const auto& [first, rest] : {
           Split{"5", "\n"},
           Split{"5\r\nhel", "lo\n"},
           Split{"5\r\nhello", "\n"},
           Split{"5\r\nhello\r\n", "5\nhello\n"},
           Split{"5\r\nhello\r\n0\r\n", "\n"},
           Split{"5\r\nhello\r\n0\r\nX-A: ", "1\n\n"},
           Split{"5\r\nhello\r\n0\r\nX-A: 1\r\nX-B", ": 2\n"},
       }) {
    SCOPED_TRACE(std::string(first).append(" | ").append(rest));
    const std::string resp = SendSplit(port, std::string(kChunkedHead).append(first), "", rest);
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
  }
}

// The CR and the LF of a CRLF of the chunked framing received in two reads are not a bare LF.
TEST(HttpParserChunked, CrLfSplitBetweenReadsIsNotABareLf) {
  InstallEchoHandler();
  struct Split {
    std::string_view first;
    std::string_view rest;
  };
  for (const auto& [first, rest] : {
           Split{"5\r", "\nhello\r\n0\r\n\r\n"},            // chunk-size line
           Split{"5\r\nhello\r", "\n0\r\n\r\n"},            // end of the chunk data
           Split{"5\r\nhello\r\n0\r\n\r", "\n"},            // empty line ending the body
           Split{"5\r\nhello\r\n0\r\nX-A: 1\r", "\n\r\n"},  // trailer line
           Split{"5\r\nhello\r\n0\r\nX-A: 1\r\n\r", "\n"},  // empty line ending the trailers
       }) {
    SCOPED_TRACE(first);
    const std::string resp = SendSplit(port, std::string(kChunkedHead).append(first), "", rest);
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    EXPECT_TRUE(resp.contains("hello")) << resp;
  }
}

// NeedMore path (line 132): chunk-size line is complete but chunk data is incomplete.
// The server knows how many bytes to expect but has not received them all yet.
TEST(HttpParserChunked, NeedMore_PartialChunkData) {
  InstallEchoHandler();
  std::string head =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "5\r\nHel";  // Only 3 of 5 data bytes
  std::string resp = SendSplit(port, head, "", "lo\r\n0\r\n\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("Hello")) << resp;
}

// NeedMore after receiving "0\r\n" but without the final "\r\n" terminator.
TEST(HttpParserChunked, NeedMore_IncompleteTerminator) {
  InstallEchoHandler();
  std::string head =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "5\r\nHello\r\n"
      "0\r\n";  // Missing the final \r\n
  std::string resp = SendSplit(port, head, "", "\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// Chunk with a semicolon extension (RFC 7230 §4.1.1): extension must be silently ignored.
TEST(HttpParserChunked, ChunkExtension_Ignored) {
  InstallEchoHandler();
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "5;name=value\r\nHello\r\n"
      "0\r\n\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("Hello")) << resp;
}

// Chunk extensions may contain obs-text (in a quoted-string, RFC 9112 §7.1.1), but no control character.
TEST(HttpParserChunked, ChunkExtensionObsTextIsAcceptedControlCharactersAreNot) {
  InstallEchoHandler();
  std::string resp = test::sendAndCollect(port,
                                          "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: "
                                          "close\r\n\r\n"
                                          "5;name=\"caf\xC3\xA9\"\r\nHello\r\n"
                                          "0\r\n\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("Hello")) << resp;

  resp = test::sendAndCollect(port,
                              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                              "5;name=\"caf\xC3\xA9\x7F\"\r\nHello\r\n"
                              "0\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
}

// chunk-ext = *( BWS ";" BWS chunk-ext-name ... ) (RFC 9112 §7.1.1): spaces and tabs are allowed around the semicolon.
TEST(HttpParserChunked, WhitespaceBeforeChunkExtensionIsAccepted) {
  InstallEchoHandler();
  for (const std::string_view sizeLine : {"5 ;ext", "5\t;ext", "5 \t ;ext", "5 ; ext", "5 \t;\t name = \"v\"", "5 ;"}) {
    SCOPED_TRACE(sizeLine);
    const std::string resp = test::sendAndCollect(
        port, std::string(kChunkedHead).append(sizeLine).append("\r\nHello\r\n").append("0 ;last\r\n\r\n"));
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    EXPECT_TRUE(resp.ends_with("Hello")) << resp;
  }
}

// ... but not elsewhere: before the chunk size, inside it, or after it when no extension follows.
TEST(HttpParserChunked, WhitespaceElsewhereInChunkSizeLineIsRejected) {
  InstallEchoHandler();
  for (const std::string_view sizeLine : {"5 ", "5\t", " 5;ext", " 5 ;ext", "5 5 ;ext", " ;ext", "\t;ext", "5 ;\x01"}) {
    SCOPED_TRACE(sizeLine);
    const std::string resp =
        SendAndCollectPromptly(std::string(kChunkedHead).append(sizeLine).append("\r\nHello\r\n").append("0\r\n\r\n"));
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
  }
}

// A chunk-size line is rejected at its first invalid byte, without waiting for a CRLF.
TEST(HttpParserChunked, InvalidChunkSizeLineIsRejectedBeforeItsEnd) {
  InstallEchoHandler();
  for (const std::string_view sizeLine : {"5x", " 5", "5 5", "5 \r", "5;\x01", "5\rX"}) {
    SCOPED_TRACE(sizeLine);
    const std::string resp = SendAndCollectPromptly(std::string(kChunkedHead).append(sizeLine));
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
  }
  // ... and at the digit making the chunk size exceed maxBodyBytes.
  const std::string resp = SendAndCollectPromptly(std::string(kChunkedHead).append(16, 'f'));
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 413")) << resp;
}

// Non-hexadecimal chunk size → 400 Bad Request.
TEST(HttpParserChunked, InvalidChunkSize_NonHex) {
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "XY\r\nbad\r\n"
      "0\r\n\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
}

// Chunk size alone (without data bytes) exceeds maxBodyBytes → 413 Payload Too Large.
TEST(HttpParserChunked, ChunkSizeExceedsMaxBodyBytes) {
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) { cfg.withMaxBodyBytes(8U); });
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(req.body()); });
  // Declare a chunk of 32 bytes which exceeds the 8-byte limit.
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "20\r\n" +
      std::string(32, 'A') + "\r\n0\r\n\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.contains("413")) << resp;
}

// Missing CRLF after chunk data → 400 Bad Request.
TEST(HttpParserChunked, MissingCRLFAfterChunkData) {
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "5\r\nHelloXX";  // "XX" instead of "\r\n"
  // Use sendAndCollect which also sends a subsequent request to flush the connection.
  test::ClientConnection conn(port);
  NativeHandle fd = conn.fd();
  test::sendAll(fd, req);
  // Force the server to see the bad terminator by completing to something it can parse.
  test::sendAll(fd, "\r\n0\r\n\r\n");
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.contains("400")) << resp;
}

// Chunked request with Expect: 100-continue → server sends interim 100 then processes body.
TEST(HttpParserChunked, Expect100Continue) {
  static constexpr std::string_view kHead =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nExpect: 100-continue\r\nConnection: close\r\n\r\n";
  static constexpr std::string_view kBody = "5\r\nHello\r\n0\r\n\r\n";
  InstallEchoHandler();
  {
    test::ClientConnection conn(port);
    const std::string resp = test::SendExpectingContinue(conn.fd(), kHead, kBody);
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200")) << resp;
    EXPECT_TRUE(resp.ends_with("Hello")) << resp;
  }
  // The whole body received with the head does not need 100 Continue.
  const std::string resp = test::sendAndCollect(port, std::string(kHead) + std::string(kBody));
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("Hello")) << resp;
}

// =============================================================================
// Chunked body with trailers
// =============================================================================

// A valid custom trailer header must be accessible via req.trailers().
TEST(HttpParserChunkedTrailers, ValidTrailer) {
  ts.router().setDefault([](const HttpRequestView& req) {
    auto val = req.trailerValueOrEmpty("x-checksum");
    return req.makeResponse(val);
  });
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "4\r\ndata\r\n"
      "0\r\n"
      "X-Checksum: abc123\r\n"
      "\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("abc123")) << resp;
}

TEST(HttpParserChunkedTrailers, ParsedTrailerValuesShouldBeTrimmed) {
  ts.router().setDefault([](const HttpRequestView& req) {
    auto val = req.trailerValueOrEmpty("x-checksum");
    return req.makeResponse(val);
  });
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "4\r\ndata\r\n"
      "0\r\n"
      "X-Checksum: \t abc123  \r\n"
      "\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200 ")) << resp;
  EXPECT_TRUE(resp.ends_with("abc123")) << resp;
}

// Trailer values may contain obs-text (bytes 0x80-0xFF), kept as is (RFC 9110 §5.5).
TEST(HttpParserChunkedTrailers, ObsTextTrailerValueIsKeptAsIs) {
  ts.router().setDefault(
      [](const HttpRequestView& req) { return req.makeResponse(req.trailerValueOrEmpty("x-name")); });
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "4\r\ndata\r\n"
      "0\r\n"
      "X-Name: r\xC3\xA9sum\xC3\xA9 \xE9\r\n"
      "\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200 ")) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\nr\xC3\xA9sum\xC3\xA9 \xE9")) << resp;
}

// NeedMore in trailer parsing: the trailer line arrives without its CRLF.
TEST(HttpParserChunkedTrailers, NeedMore_PartialTrailerLine) {
  ts.router().setDefault([](const HttpRequestView& req) {
    auto val = req.trailerValueOrEmpty("x-tag");
    return req.makeResponse(val);
  });
  std::string head =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "3\r\nfoo\r\n"
      "0\r\n"
      "X-Tag: hel";  // incomplete trailer value
  std::string resp = SendSplit(port, head, "", "lo\r\n\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("hello")) << resp;
}

TEST(HttpParserChunkedTrailers, InvalidTrailerHeaderName) {
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "3\r\nfoo\r\n"
      "0\r\n"
      "x-trailer : test\r\n"
      "\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
}

TEST(HttpParserChunkedTrailers, InvalidTrailerCR) {
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "3\r\nfoo\r\n"
      "0\r\n"
      "x-traile\r: test\r\n"
      "\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
}

TEST(HttpParserChunkedTrailers, InvalidTrailerHeaderValue) {
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "3\r\nfoo\r\n"
      "0\r\n"
      "x-trailer: ";
  req.push_back('\x01');
  req.append("\r\n\r\n");
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
}

// A forbidden header used as a trailer → 400 Bad Request.
TEST(HttpParserChunkedTrailers, ForbiddenTrailerHeader) {
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "3\r\nfoo\r\n"
      "0\r\n"
      "Transfer-Encoding: chunked\r\n"
      "\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
}

// Trailer line without a colon separator → 400 Bad Request.
TEST(HttpParserChunkedTrailers, MalformedTrailer_NoColon) {
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "3\r\nfoo\r\n"
      "0\r\n"
      "X-Bad-Trailer-No-Colon\r\n"
      "\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.contains("400")) << resp;
}

// Trailer block exceeds maxHeaderBytes → 431 Request Header Fields Too Large.
TEST(HttpParserChunkedTrailers, TrailerTooLarge) {
  // 128 is the minimum accepted value for maxHeaderBytes.
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(128); });
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(req.body()); });
  // Build a trailer value long enough to exceed the 128-byte limit.
  std::string longValue(256, 'V');
  std::string req =
      "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
      "3\r\nfoo\r\n"
      "0\r\n"
      "X-Big: " +
      longValue + "\r\n\r\n";
  std::string resp = test::sendAndCollect(port, req);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 431")) << resp;
}

// =============================================================================
// Large body — ensure chunk processing with many segments works correctly.
// =============================================================================

TEST(HttpParserChunked, LargeBody_ManyChunks) {
  InstallEchoHandler();
  constexpr std::size_t kChunkDataSize = 512;
  constexpr int kChunkCount = 64;

  ts.resetConfig();

  std::string req = "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
  std::string expected;
  char hex[16];
  for (int i = 0; i < kChunkCount; ++i) {
    std::string data(kChunkDataSize, static_cast<char>('A' + (i % 26)));
    req.append(std::string_view(hex, ToLowerHex(kChunkDataSize, hex)));
    req += "\r\n" + data + "\r\n";
    expected += data;
  }
  req += "0\r\n\r\n";

  test::ClientConnection conn(port);
  NativeHandle fd = conn.fd();
  test::sendAll(fd, req);
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  // Verify the first and last chunk segments are present in the body portion of the response.
  ASSERT_TRUE(resp.contains(expected.substr(0, 8))) << "First chunk data missing";
  ASSERT_TRUE(resp.contains(expected.substr(expected.size() - 8))) << "Last chunk data missing";
}

// Large fixed-length body to verify buffering across chunk boundaries.
TEST(HttpParserFixedLength, LargeBody) {
  InstallEchoHandler();
  constexpr std::size_t kBodySize = 128UL * 1024;  // 128 KiB
  std::string body(kBodySize, 'Z');
  std::string req = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: " + std::to_string(kBodySize) +
                    "\r\nConnection: close\r\n\r\n" + body;
  test::ClientConnection conn(port);
  NativeHandle fd = conn.fd();

  ts.resetConfig();

  test::sendAll(fd, req);
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// =============================================================================
// Chunked body received in several reads: decoded once, from where the previous read stopped.
// =============================================================================

// Whatever the byte where the reads of a body end (in a chunk size, its extension, its data, the CRLF after it, the
// last chunk or the trailers), the decoded body and trailers are the same.
TEST(HttpParserChunkedResume, BodyAndTrailersReceivedByteByByte) {
  ts.resetConfig();
  ts.router().setDefault([](const HttpRequestView& req) {
    return req.makeResponse(
        Format("{}|{}|{}", req.body(), req.trailerValueOrEmpty("x-sum"), req.trailerValueOrEmpty("x-note")));
  });
  static constexpr std::string_view kBody =
      "3\r\nfoo\r\n"
      "6;ext=1\r\nbarbaz\r\n"
      "a\r\n0123456789\r\n"
      "0\r\n"
      "X-Sum: 42\r\n"
      "X-Note: n\r\n"
      "\r\n";
  const std::string resp = SendInParts(port, kChunkedHead, kBody, 1);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("foobarbaz0123456789|42|n")) << resp;
}

TEST(HttpParserChunkedResume, BodyWithoutTrailersReceivedByteByByte) {
  ts.resetConfig();
  InstallEchoHandler();
  const std::string resp = SendInParts(port, kChunkedHead, "3\r\nfoo\r\n1;a=b\r\nX\r\n0\r\n\r\n", 1);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("fooX")) << resp;
}

// A body of many chunks, each received on its own: the chunks already decoded are not decoded again, nor lost.
TEST(HttpParserChunkedResume, LargeBodyReceivedChunkByChunk) {
  ts.resetConfig();
  ts.router().setDefault([](const HttpRequestView& req) {
    return req.makeResponse(
        Format("{}:{:x}:{}", req.body().size(), Fnv1a(req.body()), req.trailerValueOrEmpty("x-end")));
  });
  static constexpr std::size_t kNbChunks = 512;
  static constexpr std::size_t kChunkSize = 2048;

  std::string expectedBody;
  std::string chunkedBody;
  for (std::size_t chunkPos = 0; chunkPos < kNbChunks; ++chunkPos) {
    // Distinct contents: a chunk copied twice, or lost, changes the checksum.
    std::string chunk(kChunkSize, static_cast<char>('a' + (chunkPos % 26)));
    chunk.replace(0, 8, Format("{:08d}", chunkPos));
    chunkedBody += Format("{:x}\r\n", kChunkSize);
    chunkedBody += chunk;
    chunkedBody += "\r\n";
    expectedBody += chunk;
  }
  chunkedBody += "0\r\nX-End: done\r\n\r\n";

  // One chunk framing (size line, data and CRLF) per write, a little more than one per read.
  const std::string resp = SendInParts(port, kChunkedHead, chunkedBody, (kChunkSize / 2) + 100, 100us);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with(Format("{}:{:x}:done", expectedBody.size(), Fnv1a(expectedBody)))) << resp;
}

// A single chunk larger than the reads: its size line is the only part decoded again by each of them.
TEST(HttpParserChunkedResume, SingleLargeChunkReceivedInManyReads) {
  ts.resetConfig();
  ts.router().setDefault([](const HttpRequestView& req) {
    return req.makeResponse(Format("{}:{:x}", req.body().size(), Fnv1a(req.body())));
  });
  std::string body(512UL * 1024UL, 'x');
  for (std::size_t bodyPos = 0; bodyPos < body.size(); bodyPos += 997) {
    body[bodyPos] = static_cast<char>('a' + (bodyPos % 26));
  }
  const std::string chunked = Format("{:x}\r\n", body.size()) + body + "\r\n0\r\n\r\n";
  const std::string resp = SendInParts(port, kChunkedHead, chunked, 8192, 50us);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with(Format("{}:{:x}", body.size(), Fnv1a(body)))) << resp;
}

// The requests following a chunked body received in several reads are served: its end is found at the right place.
TEST(HttpParserChunkedResume, PipelinedRequestsAfterBodyReceivedInSeveralReads) {
  ts.resetConfig();
  InstallEchoHandler();
  test::ClientConnection conn(port);
  NativeHandle fd = conn.fd();
  ASSERT_TRUE(SetTcpNoDelay(fd));
  test::sendAll(fd, "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\nA1" +
                        std::string("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nB2"));
  std::this_thread::sleep_for(20ms);
  test::sendAll(fd, "B\r\n3\r\nB3");
  std::this_thread::sleep_for(20ms);
  test::sendAll(fd, "B\r\n0\r\n\r\nPOST / HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Length: 2\r\n\r\nC4");
  const std::string resp = test::recvUntilClosed(fd);
  EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 200"), 3) << resp;
  EXPECT_LT(resp.find("A1"), resp.find("B2B"));
  EXPECT_LT(resp.find("B2B"), resp.find("C4"));
  EXPECT_TRUE(resp.contains("B2BB3B")) << resp;
}

// =============================================================================
// Lines of a chunked body are bounded by maxHeaderBytes, whatever the way they are received.
// =============================================================================

// A chunk-size line without end was buffered (and searched again by each read) without limit.
TEST(HttpParserChunkedLimits, UnterminatedChunkSizeLineIsBounded) {
  ts.resetConfig();
  InstallEchoHandler();
  const std::string resp = SendInParts(port, kChunkedHead, "1;" + std::string(3UL * 3000U, 'a'), 3000);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
  EXPECT_TRUE(resp.contains("Chunk size line too long")) << resp;
}

TEST(HttpParserChunkedLimits, UnterminatedChunkSizeLineReceivedAtOnceIsBounded) {
  ts.resetConfig();
  InstallEchoHandler();
  const std::string resp =
      test::sendAndCollect(port, std::string(kChunkedHead) + "1;" + std::string(64UL * 1024UL, 'a'));
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
  EXPECT_TRUE(resp.contains("Chunk size line too long")) << resp;
}

TEST(HttpParserChunkedLimits, TerminatedChunkSizeLineIsBounded) {
  ts.resetConfig();
  InstallEchoHandler();
  const std::string resp =
      test::sendAndCollect(port, std::string(kChunkedHead) + "1;" + std::string(10000UL, 'a') + "\r\nX\r\n0\r\n\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
  EXPECT_TRUE(resp.contains("Chunk size line too long")) << resp;
}

// The limit includes the CRLF of the line, and does not depend on how the line is received.
TEST(HttpParserChunkedLimits, ChunkSizeLineBoundary) {
  static constexpr std::size_t kMaxHeaderBytes = 128;  // the minimum accepted value
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(kMaxHeaderBytes); });
  InstallEchoHandler();

  for (const std::size_t lineSize : {kMaxHeaderBytes - 1, kMaxHeaderBytes, kMaxHeaderBytes + 1}) {
    SCOPED_TRACE(lineSize);
    // "5;" + extension + CRLF
    const std::string line = "5;" + std::string(lineSize - 4, 'e') + "\r\n";
    ASSERT_EQ(line.size(), lineSize);
    const bool accepted = lineSize <= kMaxHeaderBytes;
    const std::string chunked = line + "Hello\r\n0\r\n\r\n";

    for (const std::size_t partSize : {chunked.size(), std::size_t{50}, std::size_t{1}}) {
      SCOPED_TRACE(partSize);
      const std::string resp = SendInParts(port, kChunkedHead, chunked, partSize, 1ms);
      if (accepted) {
        ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
        EXPECT_TRUE(resp.ends_with("Hello")) << resp;
      } else {
        ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
      }
    }
  }
  ts.resetConfig();
}

// A trailer line without end was buffered (and parsed again by each read) without limit.
TEST(HttpParserChunkedLimits, UnterminatedTrailerLineIsBounded) {
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(128); });
  InstallEchoHandler();
  const std::string resp = SendInParts(port, kChunkedHead, "3\r\nfoo\r\n0\r\nX-Big: " + std::string(300, 'V'), 100);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 431")) << resp;
  ts.resetConfig();
}

// A chunk making the body exceed its limit is rejected when announced, without waiting for (and buffering) its data.
TEST(HttpParserChunkedLimits, ChunkExceedingTheBodyLimitIsRejectedBeforeItsData) {
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) { cfg.withMaxBodyBytes(8U); });
  InstallEchoHandler();
  test::ClientConnection conn(port);
  NativeHandle fd = conn.fd();
  // 5 bytes received, then a chunk of 5 more is announced: 10 > 8. Its data is never sent.
  test::sendAll(fd, std::string(kChunkedHead) + "5\r\nhello\r\n5\r\n");
  const std::string resp = test::recvUntilClosed(fd, 3s);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 413")) << resp;
  ts.resetConfig();
}

// The body limit applies to the sum of the chunks received by several reads, and is exact.
TEST(HttpParserChunkedLimits, BodyLimitAppliesToChunksOfSeveralReads) {
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) { cfg.withMaxBodyBytes(10U); });
  InstallEchoHandler();
  const std::string atLimit = SendInParts(port, kChunkedHead, "5\r\nhello\r\n5\r\nworld\r\n0\r\n\r\n", 6, 3ms);
  ASSERT_TRUE(atLimit.starts_with("HTTP/1.1 200")) << atLimit;
  EXPECT_TRUE(atLimit.ends_with("helloworld")) << atLimit;

  const std::string overLimit =
      SendInParts(port, kChunkedHead, "5\r\nhello\r\n5\r\nworld\r\n1\r\n!\r\n0\r\n\r\n", 6, 3ms);
  ASSERT_TRUE(overLimit.starts_with("HTTP/1.1 413")) << overLimit;
  ts.resetConfig();
}

// The input of a chunked body is buffered until its end: its framing (chunk-size lines with their extensions, and the
// CRLF ending each chunk) is bounded too, to maxHeaderBytes plus 5 bytes per byte of data. Without bound, 8,000
// one-byte chunks with 8 KB extensions made the server buffer 62 MB for a body limited to 10,000 bytes.
TEST(HttpParserChunkedLimits, ChunkExtensionsCannotInflateTheBufferedBody) {
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) { cfg.withMaxBodyBytes(10000U); });
  InstallEchoHandler();
  const std::string chunk = "1;" + std::string(8000, 'e') + "\r\nz\r\n";
  // Rejected at the size line of the second chunk, its data and the next chunks being never read.
  const std::string resp = test::sendAndCollect(port, std::string(kChunkedHead) + chunk + chunk);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 413")) << resp;
  ts.resetConfig();
}

// The bound of the framing is exact, checked at each chunk-size line, whatever the reads.
TEST(HttpParserChunkedLimits, ChunkFramingBoundary) {
  static constexpr std::size_t kMaxHeaderBytes = 128;  // the minimum accepted value
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(kMaxHeaderBytes); });
  InstallEchoHandler();

  // Two chunks of one byte. At the size line of the second one, the framing is the line of the first chunk, the CRLF
  // ending its data and the line itself, for kMaxHeaderBytes + 5 (one byte of data) allowed. At the last-chunk line,
  // 5 more bytes (CRLF, "0\r\n") for 5 more allowed.
  static constexpr std::size_t kFirstLineSize = 100;
  static constexpr std::size_t kMaxSecondLineSize = kMaxHeaderBytes + 5 - kFirstLineSize - http::CRLF.size();
  const std::string firstLine = "1;" + std::string(kFirstLineSize - 4, 'e') + "\r\n";
  for (const std::size_t secondLineSize : {kMaxSecondLineSize - 1, kMaxSecondLineSize, kMaxSecondLineSize + 1}) {
    SCOPED_TRACE(secondLineSize);
    const std::string secondLine = "1;" + std::string(secondLineSize - 4, 'f') + "\r\n";
    const std::string chunked = Format("{}a\r\n{}b\r\n0\r\n\r\n", firstLine, secondLine);
    for (const std::size_t partSize : {chunked.size(), std::size_t{50}, std::size_t{1}}) {
      SCOPED_TRACE(partSize);
      const std::string resp = SendInParts(port, kChunkedHead, chunked, partSize, 1ms);
      if (secondLineSize <= kMaxSecondLineSize) {
        ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
        EXPECT_TRUE(resp.ends_with("ab")) << resp;
      } else {
        ASSERT_TRUE(resp.starts_with("HTTP/1.1 413")) << resp;
      }
    }
  }
  ts.resetConfig();
}

// A stream may send its body one byte per chunk: 5 bytes of framing per byte of data, always allowed.
TEST(HttpParserChunkedLimits, OneBytePerChunkIsAccepted) {
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(128); });
  InstallEchoHandler();
  static constexpr std::size_t kBodySize = 2000;
  std::string chunked;
  std::string body;
  for (std::size_t pos = 0; pos < kBodySize; ++pos) {
    const char ch = static_cast<char>('a' + (pos % 26));
    chunked += "1\r\n";
    chunked.push_back(ch);
    chunked += "\r\n";
    body.push_back(ch);
  }
  chunked += "0\r\n\r\n";
  for (const std::size_t partSize : {chunked.size(), std::size_t{1000}}) {
    SCOPED_TRACE(partSize);
    const std::string resp = SendInParts(port, kChunkedHead, chunked, partSize, 1ms);
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    EXPECT_TRUE(resp.ends_with(body));
  }
  ts.resetConfig();
}

// =============================================================================
// Audit: the decoding of a body must not depend on how its bytes are split across reads
// =============================================================================

namespace {

// Status code of a raw response, 0 if there is none.
int StatusOf(std::string_view resp) {
  return resp.size() >= 12 && resp.starts_with("HTTP/1.1 ") ? std::stoi(std::string(resp.substr(9, 3))) : 0;
}

// Body of a raw response.
std::string_view BodyOf(std::string_view resp) {
  const std::size_t pos = resp.find(http::DoubleCRLF);
  return pos == std::string_view::npos ? std::string_view{} : resp.substr(pos + http::DoubleCRLF.size());
}

}  // namespace

// Each chunked body, valid or not, is sent at once, then in two parts cut at every offset, then byte by byte: it must
// be accepted or rejected the same way, and decoded to the same body and trailers.
TEST(HttpParserAudit, ChunkedBodyDecodingDoesNotDependOnReads) {
  ts.router().setDefault([](const HttpRequestView& req) {
    return req.makeResponse(
        Format("b=[{}];x=[{}];y=[{}]", req.body(), req.trailerValueOrEmpty("x"), req.trailerValueOrEmpty("y")));
  });
  using namespace std::string_view_literals;
  static constexpr std::string_view kBodies[]{
      // valid
      "5\r\nhello\r\n0\r\n\r\n",
      "5;ext=1\r\nhello\r\n0;x\r\n\r\n",
      "5 ;a=\"b c\"\r\nhello\r\n0\r\n\r\n",
      "005\r\nhello\r\n000\r\n\r\n",
      "A\r\n0123456789\r\na\r\n0123456789\r\n0\r\n\r\n",
      "3\r\nabc\r\n0\r\nX: v\r\nY: w\r\n\r\n",
      "3\r\nabc\r\n0\r\nX: v\r\nY: w\r\nX: z\r\n\r\n",
      "3\r\nabc\r\n0\r\nX:\r\nY: w\r\nX: z\r\nY: q\r\n\r\n",
      "0\r\n\r\n",
      "1\r\n\r\r\n1\r\n\n\r\n0\r\n\r\n",
      "2\r\n\r\n\r\n0\r\n\r\n",
      // invalid
      "5\nhello\r\n0\r\n\r\n",
      "5\r\nhello\n0\r\n\r\n",
      "5\r\nhelloX\r\n0\r\n\r\n",
      "5\r\nhello\r\n0\n\r\n",
      "5\r\nhello\r\n0\r\n\n",
      "5\r\nhello\r\n0\r\nX: v\n\r\n",
      "5\r\nhello\r\n0\r\nX: v\r\n\n",
      " 5\r\nhello\r\n0\r\n\r\n",
      "5 \r\nhello\r\n0\r\n\r\n",
      "0x5\r\nhello\r\n0\r\n\r\n",
      "+5\r\nhello\r\n0\r\n\r\n",
      "5;a\rb\r\nhello\r\n0\r\n\r\n",
      "5;a\x01\r\nhello\r\n0\r\n\r\n",
      "\r\n5\r\nhello\r\n0\r\n\r\n",
      "FFFFFFFFFFFFFFFFF\r\nhello\r\n0\r\n\r\n",
      "5\r\nhello\r\n0\r\nHost: x\r\n\r\n",
      "5\r\nhello\r\n0\r\nContent-Length: 3\r\n\r\n",
      "5\r\nhello\r\n0\r\nBad Name: x\r\n\r\n",
      "5\r\nhello\r\n0\r\nX: a\rb\r\n\r\n",
      "5\r\nhello\r\n0\r\n\rX\r\n",
  };

  std::size_t nbMismatches = 0;
  for (const std::string_view body : kBodies) {
    const std::string whole = test::sendAndCollect(port, std::string(kChunkedHead) + std::string(body));
    const int wholeStatus = StatusOf(whole);
    ASSERT_NE(wholeStatus, 0) << body;

    const auto compare = [&](const std::string& resp, std::string_view how, std::size_t cut) {
      const int status = StatusOf(resp);
      const bool same = wholeStatus == http::StatusCodeOK ? status == wholeStatus && BodyOf(resp) == BodyOf(whole)
                                                          : status == wholeStatus;
      if (!same && ++nbMismatches <= 8) {
        ADD_FAILURE() << how << " (cut " << cut << "): [" << status << " " << BodyOf(resp) << "] instead of ["
                      << wholeStatus << " " << BodyOf(whole) << "] for the body:\n"
                      << body;
      }
    };

    for (std::size_t cut = 1; cut < body.size(); ++cut) {
      compare(SendSplit(port, kChunkedHead, body.substr(0, cut), body.substr(cut), 3ms), "two parts", cut);
    }
    compare(SendInParts(port, kChunkedHead, body, 1, 1ms), "byte by byte", 0);
  }
  EXPECT_EQ(nbMismatches, 0U);
}

// The size limit of the trailers must not depend on how they are received: here, trailer lines taking exactly
// maxHeaderBytes are accepted at once, but refused when the read ends between the CR and the LF of the empty line.
TEST(HttpParserAudit, TrailerSizeLimitDoesNotDependOnReads) {
  static constexpr std::size_t kMaxHeaderBytes = 128;  // the minimum accepted value
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(kMaxHeaderBytes); });
  InstallEchoHandler();

  for (const std::size_t trailersSize : {kMaxHeaderBytes - 1, kMaxHeaderBytes, kMaxHeaderBytes + 1}) {
    SCOPED_TRACE(trailersSize);
    // "X: " + value + CRLF
    const std::string trailers = "X: " + std::string(trailersSize - 5, 'v') + "\r\n";
    ASSERT_EQ(trailers.size(), trailersSize);
    const std::string chunked = "3\r\nfoo\r\n0\r\n" + trailers + "\r\n";

    const int wholeStatus = StatusOf(SendInParts(port, kChunkedHead, chunked, chunked.size()));
    // Everything but the last LF, then the last LF.
    const int splitStatus = StatusOf(
        SendSplit(port, kChunkedHead, chunked.substr(0, chunked.size() - 1), chunked.substr(chunked.size() - 1)));
    EXPECT_EQ(splitStatus, wholeStatus);
    const int byteByByteStatus = StatusOf(SendInParts(port, kChunkedHead, chunked, 1, 1ms));
    EXPECT_EQ(byteByByteStatus, wholeStatus);
  }
  ts.resetConfig();
}

// Only the trailers count toward their limit: not the requests pipelined behind them, received in the same read.
TEST(HttpParserAudit, TrailerSizeLimitIgnoresThePipelinedRequests) {
  static constexpr std::size_t kMaxHeaderBytes = 128;  // the minimum accepted value
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(kMaxHeaderBytes); });
  InstallEchoHandler();

  const std::string pipelinedBody(2 * kMaxHeaderBytes, 'p');
  const std::string resp = test::sendAndCollect(
      port, Format("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nfoo\r\n0\r\nX: v\r\n\r\n"
                   "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                   pipelinedBody.size(), pipelinedBody));
  EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 200"), 2) << resp;
  EXPECT_TRUE(resp.ends_with(pipelinedBody)) << resp;
  ts.resetConfig();
}

// Same for the size limit of the head.
TEST(HttpParserAudit, HeadSizeLimitDoesNotDependOnReads) {
  static constexpr std::size_t kMaxHeaderBytes = 128;  // the minimum accepted value
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(kMaxHeaderBytes); });
  InstallEchoHandler();

  static constexpr std::string_view kStart = "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\nX-Pad: ";
  for (std::size_t headSize = kMaxHeaderBytes - 2; headSize <= kMaxHeaderBytes + 3; ++headSize) {
    SCOPED_TRACE(headSize);
    const std::string head = std::string(kStart) + std::string(headSize - kStart.size() - 4, 'p') + "\r\n\r\n";
    ASSERT_EQ(head.size(), headSize);

    const int wholeStatus = StatusOf(SendInParts(port, head, {}, 1));
    for (const std::size_t lastPartSize : {1U, 2U, 3U}) {
      SCOPED_TRACE(lastPartSize);
      const int splitStatus = StatusOf(
          SendSplit(port, {}, head.substr(0, head.size() - lastPartSize), head.substr(head.size() - lastPartSize)));
      EXPECT_EQ(splitStatus, wholeStatus);
    }
  }
  ts.resetConfig();
}

// Trailers are merged like the header fields: same defect as
// HttpRequestViewTest.MergeKeepsValueOfFieldWhoseFirstOccurrenceWasEmpty.
TEST(HttpParserAudit, RepeatedTrailersAreCombinedInOrder) {
  ts.router().setDefault([](const HttpRequestView& req) {
    return req.makeResponse(Format("x=[{}];y=[{}]", req.trailerValueOrEmpty("x"), req.trailerValueOrEmpty("y")));
  });
  const std::string resp =
      test::sendAndCollect(port, std::string(kChunkedHead) + "3\r\nabc\r\n0\r\nX:\r\nY: w\r\nX: z\r\nY: q\r\n\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_EQ(BodyOf(resp), "x=[z];y=[w,q]");
}

}  // namespace aeronet
