// End-to-end coverage of the native HTTP/2 client engine against a live aeronet server:
// prior-knowledge h2c over plain http (HttpVersionMode::Http2), the Auto cleartext fallback to
// HTTP/1.1, and -- with OpenSSL -- ALPN negotiation over https for every HttpVersionMode.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifdef AERONET_POSIX
#include <sys/socket.h>
#endif

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/client-connection.hpp"
#include "aeronet/client-protocol.hpp"
#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/fault-injecting-transport.hpp"
#include "aeronet/fault-policy.hpp"
#include "aeronet/file.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-view.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-process-result-error-msg.hpp"
#include "aeronet/http2-test-helpers.hpp"
#include "aeronet/log-capture.hpp"
#include "aeronet/log.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/reset-before-each-test.hpp"
#include "aeronet/response-body-sink.hpp"
#include "aeronet/retry-config.hpp"
#include "aeronet/router.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/toupperlower.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"
#include "aeronet/vector.hpp"
#include "collecting-body-sink.hpp"
#include "first-read-recording-transport.hpp"
#include "http-client-test-access.hpp"
#include "raw-test-server.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL

#include "aeronet/test_server_http2_tls_fixture.hpp"
#include "aeronet/test_server_tls_fixture.hpp"
#endif

namespace aeronet {

namespace {

constexpr std::size_t kLargeBodySize = 1UL << 20U;  // 1 MiB: many DATA frames, several flow-control windows

std::string MakeLargeBody() {
  std::string body(kLargeBodySize, '\0');
  for (std::size_t charPos = 0; charPos < body.size(); ++charPos) {
    body[charPos] = static_cast<char>('A' + (charPos % 53));
  }
  return body;
}

// The size of the bodies of /identity-coding and /same-size-coded, too large to be copied into their response.
constexpr std::size_t kCodedBodySize = 5000;

std::atomic<bool> lastSeenHttp2{false};

// NOTE: HttpRequestView::clientAddress() is not usable here: requests dispatched through the HTTP/2
// handler carry no owner state (pre-existing server-side gap), so only the version is recorded.
void Observe(const HttpRequestView& req) {
  lastSeenHttp2.store(req.version() == http::HTTP_2_0, std::memory_order_relaxed);
}

HttpClient MakeHttp2Client() {
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2);
  cfg.decompression.maxExpansionRatio = 100000;
  return HttpClient(std::move(cfg));
}

test::TestServer CreateTestServer() {
  HttpServerConfig cfg;
  cfg.withPort(0);
  cfg.withKeepAliveTimeout(std::chrono::seconds{5});
  cfg.withPollInterval(std::chrono::milliseconds{20});
  cfg.decompression.maxExpansionRatio = 100000;
  test::TestServer testServer(std::move(cfg));

  auto routerProxy = testServer.router();
  routerProxy.setPath(http::Method::GET, "/hello", [](const HttpRequestView& req) {
    Observe(req);
    return req.makeResponse(http::StatusCodeOK, "world", "text/plain");
  });
  // Late enough that a read right after the request surely finds nothing.
  routerProxy.setPath(http::Method::GET, "/delayed-hello", [](const HttpRequestView& req) {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    return req.makeResponse(http::StatusCodeOK, "world", "text/plain");
  });
  routerProxy.setPath(http::Method::GET, "/set-cookies", [](const HttpRequestView& req) {
    Observe(req);
    return req.makeResponse("set")
        .headerAddLine(http::SetCookie, "a=1; Expires=Wed, 09 Jun 2027 10:18:14 GMT")
        .headerAddLine(http::SetCookie, "b=2");
  });
  routerProxy.setPath(http::Method::HEAD, "/hello", [](const HttpRequestView& req) {
    Observe(req);
    return req.makeResponse(http::StatusCodeOK, "world", "text/plain");
  });
  routerProxy.setPath(http::Method::POST, "/echo", [](const HttpRequestView& req) {
    Observe(req);
    return req.makeResponse(http::StatusCodeOK, req.body(), "application/test");
  });
  // The HTTP/2 stream id of the request: consecutive requests on a connection get increasing odd ids.
  routerProxy.setPath(http::Method::GET, "/stream-id", [](const HttpRequestView& req) {
    Observe(req);
    return req.makeResponse(http::StatusCodeOK, std::to_string(req.streamId()), "text/plain");
  });
  routerProxy.setPath(http::Method::GET, "/big", [](const HttpRequestView& req) {
    Observe(req);
    return req.makeResponse(http::StatusCodeOK, MakeLargeBody(), "application/octet-stream");
  });
  // The large body compressed by the handler itself, with an upper-case coding (codings are case-insensitive).
  routerProxy.setPath(http::Method::GET, "/upper-case-coding", [](const HttpRequestView& req) {
    Observe(req);
    const Encoding enc = test::SupportedEncodings().front();
    std::string coding(GetEncodingStr(enc));
    std::ranges::transform(coding, coding.begin(), [](char ch) { return toupper(ch); });
    return req.makeResponse().contentEncoding(coding).body(std::string_view(test::Compress(enc, MakeLargeBody())),
                                                           "application/octet-stream");
  });
  // A body whose only coding is identity: nothing to decode.
  routerProxy.setPath(http::Method::GET, "/identity-coding", [](const HttpRequestView& req) {
    Observe(req);
    return req.makeResponse()
        .contentEncoding(http::identity)
        .body(std::string_view(std::string(kCodedBodySize, 'i')), "text/plain");
  });
  // A body of the same size, compressed by the handler.
  routerProxy.setPath(http::Method::GET, "/same-size-coded", [](const HttpRequestView& req) {
    Observe(req);
    const Encoding enc = test::SupportedEncodings().front();
    return req.makeResponse()
        .contentEncoding(GetEncodingStr(enc))
        .body(std::string_view(test::Compress(enc, std::string(kCodedBodySize, 's'))), "text/plain");
  });
  routerProxy.setPath(http::Method::GET, "/redirect", [](const HttpRequestView& req) {
    Observe(req);
    return req.makeResponse(http::StatusCodeFound, "", "text/plain").location("/hello");
  });
  // A redirect with a body compressed by the handler, to the large body compressed by the handler.
  routerProxy.setPath(http::Method::GET, "/coded-redirect", [](const HttpRequestView& req) {
    Observe(req);
    const Encoding enc = test::SupportedEncodings().front();
    return req.makeResponse(http::StatusCodeFound)
        .location("/upper-case-coding")
        .contentEncoding(GetEncodingStr(enc))
        .body(std::string_view(test::Compress(enc, "moved to /upper-case-coding")), "text/plain");
  });
  // A redirect carrying a body, which a sink must never receive when the redirect is followed.
  routerProxy.setPath(http::Method::GET, "/redirect-with-body", [](const HttpRequestView& req) {
    Observe(req);
    return req.makeResponse(http::StatusCodeFound, "moved to /hello", "text/plain").location("/hello");
  });
  routerProxy.setPath(http::Method::POST, "/see-other", [](const HttpRequestView& req) {
    Observe(req);
    return req.makeResponse(http::StatusCodeSeeOther, "", "text/plain").location("/hello");
  });
  routerProxy.setPath(http::Method::GET, "/headers", [](const HttpRequestView& req) {
    Observe(req);
    auto resp = req.makeResponse(http::StatusCodeOK, "hdr", "text/plain");
    resp.header("x-echoed", req.headerValueOrEmpty("x-custom-token"));
    resp.header("x-server", "aeronet");
    return resp;
  });
  // 303 See Other -> rewrite to GET /headers with the request body dropped. A user header set on the
  // original POST must survive the drop-body rewrite and reach /headers (where it is reflected back).
  routerProxy.setPath(http::Method::POST, "/see-other-headers", [](const HttpRequestView& req) {
    Observe(req);
    return req.makeResponse(http::StatusCodeSeeOther, "", "text/plain").location("/headers");
  });
  // Reflect the received request trailers (RFC 9113 §8.1): the response body echoes the decoded request
  // body, and the observed trailer values + count are surfaced as response headers.
  routerProxy.setPath(http::Method::GET | http::Method::POST | http::Method::PUT, "/trailer-echo",
                      [](const HttpRequestView& req) {
                        Observe(req);
                        auto resp = req.makeResponse(http::StatusCodeOK, req.body(), "text/plain");
                        resp.header("echo-checksum", req.trailerValueOrEmpty("x-checksum"));
                        resp.header("echo-signature", req.trailerValueOrEmpty("x-signature"));
                        resp.header("echo-trailer-count", req.trailers().size());
                        return resp;
                      });
  routerProxy.setPath(http::Method::POST, "/see-other-trailer-echo", [](const HttpRequestView& req) {
    Observe(req);
    return req.makeResponse(http::StatusCodeSeeOther, "", "text/plain").location("/trailer-echo");
  });

  return testServer;
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
test::TestServer ts = CreateTestServer();
const test::ResetBeforeEachTest resetTs(ts);
const auto port = ts.port();

[[nodiscard]] std::string Url(std::string_view path) {
  return "http://127.0.0.1:" + std::to_string(port) + std::string(path);
}

class ScriptedHttp2Transport final : public TransportBackend<ScriptedHttp2Transport> {
 public:
  enum class Action : uint8_t {
    RstStream,
    RefusedStream,
    HeadThenRefusedStream,
    GoAway,
    CloseOnRead,
    WriteError,
    WriteReadReady,
    WriteWriteReady,
    ReadWriteReady,
    RespondWithField,
    RespondWithData,                // a final head, then one DATA frame (see Response)
    DataWithoutHeaders,             // DATA ending the stream, no HEADERS at all
    EmptyDataWithoutHeaders,        // an empty DATA ending the stream, no HEADERS at all
    DataAfterInterimHead,           // a 103, DATA, then the final 200 and its body
    DataAfterMalformedInterimHead,  // a 103 with a connection-specific field, and DATA in the same read
  };

  explicit ScriptedHttp2Transport(Action action) : _action(action) {
    switch (action) {
      case Action::RstStream:
      case Action::RefusedStream:
      case Action::HeadThenRefusedStream:
      case Action::GoAway:
        break;
      case Action::DataWithoutHeaders:
      case Action::EmptyDataWithoutHeaders:
        addSettings();
        addDataFrame(action == Action::DataWithoutHeaders ? "hello" : "", /*endStream=*/true);
        return;
      case Action::DataAfterInterimHead:
        addSettings();
        addStatusHeadersFrame("103", /*endStream=*/false);
        addDataFrame("smuggled", /*endStream=*/false);
        addStatusHeadersFrame("200", /*endStream=*/false);
        addDataFrame("hello", /*endStream=*/true);
        return;
      case Action::DataAfterMalformedInterimHead: {
        addSettings();
        // Received together, both frames are processed at once: the DATA arrives once the response already failed.
        RawBytes head = StatusBlock("103");
        http2::AppendLiteralField(head, "connection", "close");
        RawBytes frames;
        AppendHeadersFrame(frames, head, /*endStream=*/false);
        AppendDataFrame(frames, "smuggled", /*endStream=*/false);
        addRead(frames);
        return;
      }
      default:
        return;
    }
    addSettings();

    if (action == Action::HeadThenRefusedStream) {
      addStatusHeadersFrame("200", /*endStream=*/false);
    }
    RawBytes fault;
    if (action == Action::GoAway) {
      // The stream 0 as the last one, NO_ERROR, then the debug data: any bytes, chosen by the server.
      static constexpr std::string_view kPayload("\0\0\0\0\0\0\0\0bye\nforged", 18);
      http2::WriteFrame(fault, http2::FrameType::GoAway, 0, 0, static_cast<uint32_t>(kPayload.size()));
      fault.unchecked_append(std::as_bytes(std::span<const char>(kPayload)));
    } else {
      http2::WriteRstStreamFrame(
          fault, 1, action == Action::RstStream ? http2::ErrorCode::Cancel : http2::ErrorCode::RefusedStream);
    }
    addRead(fault);
  }

  // A response holding a hand-encoded field in its head, or else in its trailers, the block of the field ending the
  // stream or not, as Http2Connection drops the connection-specific ones and never sends invalid pseudo-header fields
  // or field names. Literals without indexing leave the HPACK dynamic table of the client untouched.
  ScriptedHttp2Transport(std::string_view fieldName, std::string_view fieldValue, bool inTrailers,
                         bool endStream = true)
      : _action(Action::RespondWithField) {
    addSettings();

    RawBytes head = StatusBlock("200");
    RawBytes trailers;
    http2::AppendLiteralField(inTrailers ? trailers : head, fieldName, fieldValue);
    addHeadersFrame(head, !inTrailers && endStream);
    if (inTrailers) {
      addHeadersFrame(trailers, endStream);
    }
  }

  // A final response: its head (the :status, then the fields), not ending the stream, then one DATA frame.
  struct Response {
    std::string_view status;
    std::span<const http::HeaderView> fields;
    std::string_view data;
    bool dataEndsStream;
  };

  explicit ScriptedHttp2Transport(const Response& response) : _action(Action::RespondWithData) {
    addSettings();

    RawBytes head = StatusBlock(response.status);
    for (const http::HeaderView& field : response.fields) {
      http2::AppendLiteralField(head, field.name, field.value);
    }
    addHeadersFrame(head, /*endStream=*/false);
    addDataFrame(response.data, response.dataEndsStream);
  }

  TransportResult read(char* buf, std::size_t len) {
    if (_action == Action::ReadWriteReady) {
      return {0, TransportHint::WriteReady};
    }
    if (_nextRead == _reads.size()) {
      return {0, TransportHint::None};
    }
    const std::string& data = _reads[_nextRead++];
    if (data.size() > len) {
      ADD_FAILURE() << "scripted HTTP/2 frame exceeds the client read buffer";
      return {0, TransportHint::Error};
    }
    std::ranges::copy(data, buf);
    return {data.size(), TransportHint::None};
  }

  TransportResult write(std::string_view data) {
    switch (_action) {
      case Action::WriteError:
        return {0, TransportHint::Error};
      case Action::WriteReadReady:
        return {0, TransportHint::ReadReady};
      case Action::WriteWriteReady:
        return {0, TransportHint::WriteReady};
      default:
        _written.append(data);
        return {data.size(), TransportHint::None};
    }
  }

  // A read always returns at once (a scripted frame, then the closing of the connection, or the scripted readiness),
  // like one of bytes decrypted by TLS: no readiness of the socket signals it. There is nothing to read while the
  // writes would block.
  [[nodiscard]] bool hasPendingReadData() const noexcept {
    return _action != Action::WriteReadReady && _action != Action::WriteWriteReady;
  }

  [[nodiscard]] std::size_t bytesWritten() const noexcept { return _written.size(); }

  // All bytes accepted by write(), in order.
  [[nodiscard]] std::string_view written() const noexcept { return _written; }

 private:
  void addRead(const RawBytes& frames) {
    _reads.emplace_back(reinterpret_cast<const char*>(frames.data()), frames.size());
  }

  void addSettings() {
    RawBytes settings;
    http2::WriteSettingsFrame(settings, std::span<const http2::SettingsEntry>{});
    addRead(settings);
  }

  // A field block starting with a :status, a literal without indexing (the HPACK dynamic table of the client is
  // untouched).
  static RawBytes StatusBlock(std::string_view status) {
    http2::HpackEncoder encoder(4096, 4096);
    RawBytes block;
    encoder.encode(block, http::PseudoHeaderStatus, status, http2::HpackEncoder::IndexingMode::WithoutIndexing);
    return block;
  }

  static void AppendHeadersFrame(RawBytes& frames, const RawBytes& block, bool endStream) {
    http2::WriteFrame(frames, http2::FrameType::Headers, http2::ComputeHeaderFrameFlags(endStream, true), 1,
                      static_cast<uint32_t>(block.size()));
    frames.unchecked_append(block);
  }

  static void AppendDataFrame(RawBytes& frames, std::string_view data, bool endStream) {
    http2::WriteFrame(frames, http2::FrameType::Data, endStream ? http2::FrameFlags::DataEndStream : 0, 1,
                      static_cast<uint32_t>(data.size()));
    frames.unchecked_append(std::as_bytes(std::span<const char>(data)));
  }

  void addHeadersFrame(const RawBytes& block, bool endStream) {
    RawBytes frame;
    AppendHeadersFrame(frame, block, endStream);
    addRead(frame);
  }

  void addStatusHeadersFrame(std::string_view status, bool endStream) {
    addHeadersFrame(StatusBlock(status), endStream);
  }

  void addDataFrame(std::string_view data, bool endStream) {
    RawBytes frame;
    AppendDataFrame(frame, data, endStream);
    addRead(frame);
  }

  Action _action;
  vector<std::string> _reads;
  uint32_t _nextRead{0};
  std::string _written;
};

class LoopbackHttp2Transport final : public TransportBackend<LoopbackHttp2Transport> {
 public:
  enum class ResponseMode : uint8_t {
    MissingStatus,
    InvalidStatus1,
    InvalidStatus2,
    InvalidStatus3,
    InvalidStatus4,
    InvalidStatus5,
    InterimEndingTheStream,
    SwitchingProtocolsThenOk,
    InterimThenOk,
    EmptyData,
    NoContentType,
    InvalidContentType,
    NotModifiedWithBodyHeaders,
    NotModifiedWithInvalidBodyHeaders,
    NotModifiedWithNegativeLength,
    EarlyResponse,
    EarlyResponseThenNoErrorReset,
    ResetNoErrorBeforeResponseEnd,
    LongerThanContentLength,
    LargeBody,
  };

  LoopbackHttp2Transport(const Http2Config& config, ResponseMode responseMode)
      : _server(config, /*isServer=*/true), _responseMode(responseMode) {
    _serverSink.onHeadersDecodedFn = ([this](uint32_t streamId, const SvToSvMap&, bool) {
      if (!_responded) {
        _responded = true;
        respond(streamId);
      }
    });
    _serverSink.onStreamResetFn = ([this](uint32_t, http2::ErrorCode errorCode) {
      _sawReset = true;
      _resetCode = errorCode;
    });
  }

  TransportResult read(char* buf, std::size_t len) {
    if (!_server.hasPendingOutput()) {
      return {0, _idleWouldBlock ? TransportHint::ReadReady : TransportHint::Error};
    }
    const std::span<const std::byte> output = _server.getPendingOutput();
    const std::size_t readSize = std::min(output.size(), len);
    std::memcpy(buf, output.data(), readSize);
    _server.onOutputWritten(readSize);
    return {readSize, TransportHint::None};
  }

  TransportResult write(std::string_view data) {
    _clientInput.append(data);
    while (!_clientInput.empty()) {
      const auto input = std::as_bytes(std::span<const char>(_clientInput.data(), _clientInput.size()));
      const auto processed = _server.processInput(input);
      EXPECT_NE(processed.action, http2::Http2Connection::ProcessResult::Action::Error);
      if (processed.bytesConsumed == 0) {
        break;
      }
      _clientInput.erase_front(processed.bytesConsumed);
    }
    _bytesWritten += data.size();
    return {data.size(), TransportHint::None};
  }

  [[nodiscard]] bool sawReset() const noexcept { return _sawReset; }
  [[nodiscard]] http2::ErrorCode resetCode() const noexcept { return _resetCode; }
  [[nodiscard]] std::size_t bytesWritten() const noexcept { return _bytesWritten; }
  [[nodiscard]] bool hasPendingReadData() const noexcept { return _server.hasPendingOutput(); }

  void queuePing() {
    _idleWouldBlock = true;
    _server.sendPing({});
  }

  void queueGoAway() {
    _idleWouldBlock = true;
    _server.initiateGoAway();
  }

 private:
  void respond(uint32_t streamId) {
    switch (_responseMode) {
      case ResponseMode::MissingStatus:
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCode{}, HeadersView{}, true), http2::ErrorCode::NoError);
        break;
      case ResponseMode::InvalidStatus1: {
        RawChars headers;
        headers.append(":status: 099\r\n");
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true),
                  http2::ErrorCode::NoError);
        break;
      }
      case ResponseMode::InvalidStatus2: {
        RawChars headers;
        headers.append(":status: E70\r\n");
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true),
                  http2::ErrorCode::NoError);
        break;
      }
      case ResponseMode::InvalidStatus3: {
        RawChars headers;
        headers.append(":status: 37o\r\n");
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true),
                  http2::ErrorCode::NoError);
        break;
      }
      case ResponseMode::InvalidStatus4: {
        RawChars headers;
        headers.append(":status: 1000\r\n");
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true),
                  http2::ErrorCode::NoError);
        break;
      }
      case ResponseMode::InvalidStatus5: {
        RawChars headers;
        headers.append(":status: 000\r\n");
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true),
                  http2::ErrorCode::NoError);
        break;
      }
      case ResponseMode::InterimEndingTheStream:
        // No final response can follow (RFC 9113 §8.1).
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeEarlyHints, HeadersView{}, true),
                  http2::ErrorCode::NoError);
        break;
      case ResponseMode::SwitchingProtocolsThenOk:
        // HTTP/2 has no 101 (RFC 9113 §8.6): the valid final response after it does not make it an interim one.
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeSwitchingProtocols, HeadersView{}, false),
                  http2::ErrorCode::NoError);
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, true), http2::ErrorCode::NoError);
        break;
      case ResponseMode::InterimThenOk:
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeContinue, HeadersView{}, false),
                  http2::ErrorCode::NoError);
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, true), http2::ErrorCode::NoError);
        break;
      case ResponseMode::EmptyData: {
        RawChars headers;
        headers.append("content-type: text/plain\r\n");
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeOK, HeadersView(headers), false),
                  http2::ErrorCode::NoError);
        EXPECT_EQ(_server.sendData(streamId, std::span<const std::byte>{}, true), http2::ErrorCode::NoError);
        break;
      }
      case ResponseMode::NoContentType: {
        static constexpr std::byte kBody[]{std::byte{'r'}, std::byte{'a'}, std::byte{'w'}};
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, false), http2::ErrorCode::NoError);
        EXPECT_EQ(_server.sendData(streamId, kBody, true), http2::ErrorCode::NoError);
        break;
      }
      case ResponseMode::InvalidContentType: {
        static constexpr std::byte kBody[]{std::byte{'r'}, std::byte{'a'}, std::byte{'w'}};
        RawChars headers;
        headers.append("content-type: a\r\n");
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeOK, HeadersView(headers), false),
                  http2::ErrorCode::NoError);
        EXPECT_EQ(_server.sendData(streamId, kBody, true), http2::ErrorCode::NoError);
        break;
      }
      case ResponseMode::NotModifiedWithBodyHeaders:
      case ResponseMode::NotModifiedWithInvalidBodyHeaders:
      case ResponseMode::NotModifiedWithNegativeLength: {
        RawChars headers;
        if (_responseMode == ResponseMode::NotModifiedWithBodyHeaders) {
          headers.append("content-type: text/html\r\ncontent-length: 42\r\n");
        } else if (_responseMode == ResponseMode::NotModifiedWithInvalidBodyHeaders) {
          headers.append("content-type: a\r\ncontent-length: 4x2\r\n");
        } else {
          headers.append("content-length: -1\r\n");
        }
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeNotModified, HeadersView(headers), true),
                  http2::ErrorCode::NoError);
        break;
      }
      case ResponseMode::EarlyResponse:
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, true), http2::ErrorCode::NoError);
        break;
      case ResponseMode::EarlyResponseThenNoErrorReset:
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, true), http2::ErrorCode::NoError);
        _server.sendRstStream(streamId, http2::ErrorCode::NoError);
        break;
      case ResponseMode::ResetNoErrorBeforeResponseEnd:
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, false), http2::ErrorCode::NoError);
        _server.sendRstStream(streamId, http2::ErrorCode::NoError);
        break;
      case ResponseMode::LongerThanContentLength: {
        static constexpr std::byte kBody[]{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
        RawChars headers;
        headers.append("content-length: 2\r\n");
        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeOK, HeadersView(headers), false),
                  http2::ErrorCode::NoError);
        EXPECT_EQ(_server.sendData(streamId, kBody, false), http2::ErrorCode::NoError);
        break;
      }
      case ResponseMode::LargeBody: {
        static constexpr std::byte kBody[4096]{};

        EXPECT_EQ(_server.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, false), http2::ErrorCode::NoError);
        for (int idx = 0; idx < 4; ++idx) {
          EXPECT_EQ(_server.sendData(streamId, kBody, false), http2::ErrorCode::NoError);
        }
        break;
      }
    }
  }

  http2::Http2Connection _server;
  http2::RecordingEventSink _serverSink{_server};
  ResponseMode _responseMode;
  RawChars _clientInput;
  std::size_t _bytesWritten{0};
  http2::ErrorCode _resetCode{http2::ErrorCode::NoError};
  bool _responded{false};
  bool _sawReset{false};
  bool _idleWouldBlock{false};
};

HttpRequest MakeFinalizedHttp2Request(HttpClient& client, http::Method method = http::Method::GET) {
  auto req = client.makeRequest(method, "http://example.test/resource");
  return req;
}

// Concatenation of the DATA frame payloads of 'streamId' in the bytes written by a client (connection preface first).
std::string ClientDataPayload(std::string_view written, uint32_t streamId) {
  std::string payload;
  if (!written.starts_with(http2::kConnectionPreface)) {
    ADD_FAILURE() << "client output does not start with the connection preface";
    return payload;
  }
  written.remove_prefix(http2::kConnectionPreface.size());
  while (!written.empty()) {
    if (written.size() < http2::FrameHeader::kSize) {
      ADD_FAILURE() << "truncated frame header in client output";
      break;
    }
    const auto header = http2::ParseFrameHeader(std::as_bytes(std::span<const char>(written)));
    written.remove_prefix(http2::FrameHeader::kSize);
    if (written.size() < header.length()) {
      ADD_FAILURE() << "truncated frame payload in client output";
      break;
    }
    if (header.type() == http2::FrameType::Data && header.streamId() == streamId) {
      payload.append(written.substr(0, header.length()));
    }
    written.remove_prefix(header.length());
  }
  return payload;
}

// A transport whose server sent all of 'input' already, delivered by reads of at most 'maxReadSize' bytes, then closed
// the connection.
class ByteStreamTransport final : public TransportBackend<ByteStreamTransport> {
 public:
  explicit ByteStreamTransport(std::string input,
                               std::size_t maxReadSize = std::numeric_limits<std::size_t>::max()) noexcept
      : _input(std::move(input)), _maxReadSize(maxReadSize) {}

  TransportResult read(char* buf, std::size_t len) {
    const std::size_t readSize = std::min({len, _maxReadSize, _input.size() - _inputPos});
    std::memcpy(buf, _input.data() + _inputPos, readSize);
    _inputPos += readSize;
    ++_nbReads;
    return {readSize, TransportHint::None};
  }

  TransportResult write(std::string_view data) { return write(std::span<const std::string_view>(&data, 1)); }

  TransportResult write(std::span<const std::string_view> buffers) {
    if (_writeSizes.size() == _maxWrites) {
      return {0, TransportHint::Error};
    }
    std::size_t size = 0;
    for (const std::string_view buffer : buffers) {
      _written.append(buffer);
      size += buffer.size();
    }
    _writeSizes.push_back(size);
    return {size, TransportHint::None};
  }

  // The next writes fail once 'maxWrites' succeeded.
  void setMaxWrites(std::size_t maxWrites) noexcept { _maxWrites = maxWrites; }

  // No readiness of the socket signals these reads.
  static bool hasPendingReadData() noexcept { return true; }

  [[nodiscard]] std::string_view written() const noexcept { return _written; }
  [[nodiscard]] const vector<std::size_t>& writeSizes() const noexcept { return _writeSizes; }
  [[nodiscard]] uint32_t nbReads() const noexcept { return _nbReads; }

 private:
  std::string _input;
  std::size_t _maxReadSize;
  std::size_t _maxWrites{std::numeric_limits<std::size_t>::max()};
  std::size_t _inputPos{0};
  std::string _written;
  vector<std::size_t> _writeSizes;
  uint32_t _nbReads{0};
};

std::string ToString(const RawBytes& bytes) { return {reinterpret_cast<const char*>(bytes.data()), bytes.size()}; }

// The first frames of a server granting windows of 'size' bytes to the upload of the client.
std::string ServerWindows(uint32_t size) {
  RawBytes frames;
  const http2::SettingsEntry settings[]{{http2::SettingsParameter::InitialWindowSize, size}};
  http2::WriteSettingsFrame(frames, settings);
  http2::WriteWindowUpdateFrame(frames, 0, size - http2::kDefaultInitialWindowSize);
  return ToString(frames);
}

// The frames of a 200 response on 'streamId', its body split in DATA frames of at most 'dataFrameSize' bytes, the last
// one ending the stream.
std::string ResponseFrames(std::span<const http::HeaderView> fields, std::string_view body,
                           std::size_t dataFrameSize = 16384, uint32_t streamId = 1) {
  RawBytes block;
  http2::AppendLiteralField(block, http::PseudoHeaderStatus, "200");
  for (const http::HeaderView& field : fields) {
    http2::AppendLiteralField(block, field.name, field.value);
  }
  RawBytes frames;
  http2::WriteFrame(frames, http2::FrameType::Headers, http2::ComputeHeaderFrameFlags(body.empty(), true), streamId,
                    static_cast<uint32_t>(block.size()));
  frames.unchecked_append(block);
  while (!body.empty()) {
    const std::string_view data = body.substr(0, dataFrameSize);
    body.remove_prefix(data.size());
    http2::WriteFrame(frames, http2::FrameType::Data, body.empty() ? http2::FrameFlags::DataEndStream : 0, streamId,
                      static_cast<uint32_t>(data.size()));
    frames.unchecked_append(std::as_bytes(std::span<const char>(data)));
  }
  return ToString(frames);
}

// 'size' bytes that differ from one frame, or one read, to the next.
std::string PatternBody(std::size_t size) {
  std::string body(size, '\0');
  for (std::size_t pos = 0; pos < size; ++pos) {
    body[pos] = static_cast<char>('a' + ((pos + (pos / 251)) % 26));
  }
  return body;
}

}  // namespace

// The body of a response is received whole whatever the reads that deliver its frames, larger or smaller than them, and
// whether its size is announced or not.
TEST(HttpClientHttp2TransportTest, ResponseBodyIsReceivedWhateverTheReads) {
  static constexpr std::size_t kNoLimit = std::numeric_limits<std::size_t>::max();
  struct Case {
    std::size_t bodySize;
    std::size_t dataFrameSize;
    std::size_t maxReadSize;
  };
  static constexpr Case kCases[]{
      {5, 16384, kNoLimit},       {5, 16384, 1},          {5, 2, kNoLimit},
      {5000, 16384, 100},         {16384, 16384, 16384},  {16384, 16384, kNoLimit},
      {100000, 1000, kNoLimit},   {100000, 1000, 1500},   {100000, 16384, kNoLimit},
      {200000, 16384, 20000},     {200000, 100000, 1500}, {200000, 100000, kNoLimit},
      {3000000, 16384, kNoLimit},  // larger than what is reserved from a content-length
  };
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  config.http2.maxFrameSize = 100000;
  config.http2.initialWindowSize = 1U << 23U;
  config.http2.connectionWindowSize = 1U << 23U;
  HttpClient client(config);
  for (const Case& testCase : kCases) {
    const std::string body = PatternBody(testCase.bodySize);
    const std::string length = std::to_string(body.size());
    for (const bool sendLength : {false, true}) {
      SCOPED_TRACE(testing::Message() << testCase.bodySize << " bytes in frames of " << testCase.dataFrameSize
                                      << ", reads of " << testCase.maxReadSize << ", length: " << sendLength);
      vector<http::HeaderView> fields{{"content-type", "text/plain"}, {"x-field", "value"}};
      if (sendLength) {
        fields.push_back({"content-length", length});
      }
      HttpRequest req = MakeFinalizedHttp2Request(client);
      ByteStreamTransport transport(ServerWindows(1U << 20U) + ResponseFrames(fields, body, testCase.dataFrameSize),
                                    testCase.maxReadSize);
      internal::ClientConnection connection(config);
      bool requestSent = false;

      const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

      ASSERT_TRUE(result) << ErrcToStr(result.error());
      EXPECT_EQ(result->status(), http::StatusCodeOK);
      EXPECT_EQ(result->headerValueOrEmpty("x-field"), "value");
      EXPECT_EQ(result->headerValueOrEmpty(http::ContentType), "text/plain");
      EXPECT_EQ(result->headerValueOrEmpty(http::ContentLength), length);
      EXPECT_EQ(result->bodyInMemory().size(), body.size());
      EXPECT_TRUE(result->bodyInMemory() == body);
      EXPECT_TRUE(connection.keepAlive());
      if (sendLength && body.size() <= (1U << 20U)) {
        EXPECT_FALSE(result->hasBodyCaptured());  // received in the response itself
      }
    }
  }
}

// The room of a body received in the response is reserved with its head, also when the response has no content-type.
TEST(HttpClientHttp2TransportTest, InlineBodyIsReservedWithTheHead) {
  static constexpr http::HeaderView kFields[]{{"content-length", "100000"}, {"content-type", "text/plain"}};
  HttpClient client = MakeHttp2Client();
  const std::string body = PatternBody(100000);
  for (const std::size_t nbFields : {1UL, 2UL}) {
    HttpRequest req = MakeFinalizedHttp2Request(client);
    ByteStreamTransport transport(ServerWindows(1U << 20U) + ResponseFrames(std::span(kFields).first(nbFields), body));
    internal::ClientConnection connection(client.config());
    bool requestSent = false;

    const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_TRUE(result->bodyInMemory() == body);
    EXPECT_LT(result->capacityInlined(), body.size() + 300);
  }
}

// The frames that are not split by the end of the reads are read several at a time.
TEST(HttpClientHttp2TransportTest, LargeBodyIsReadSeveralFramesAtATime) {
  static constexpr uint32_t kNbFrames = 60;
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);
  const std::string body = PatternBody(kNbFrames * 16384UL);
  HttpRequest req = MakeFinalizedHttp2Request(client);
  ByteStreamTransport transport(ServerWindows(1U << 20U) + ResponseFrames({}, body));
  internal::ClientConnection connection(config);
  bool requestSent = false;

  const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_TRUE(result->bodyInMemory() == body);
  EXPECT_TRUE(result->hasBodyCaptured());  // of unknown size: the accumulator moves to the response
  EXPECT_LT(transport.nbReads(), (kNbFrames * 3U) / 4U);
}

// Whatever its content-length, a response larger than maxResponseBytes fails, and only its stream.
TEST(HttpClientHttp2TransportTest, AnnouncedBodyAboveMaxResponseBytesIsTooLarge) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  config.maxResponseBytes = 1000;
  HttpClient client(config);
  static constexpr http::HeaderView kFields[]{{"content-length", "2000"}};
  HttpRequest req = MakeFinalizedHttp2Request(client);
  ByteStreamTransport transport(ServerWindows(1U << 20U) + ResponseFrames(kFields, PatternBody(2000), 500));
  internal::ClientConnection connection(config);
  bool requestSent = false;

  const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::responseTooLarge);
  EXPECT_TRUE(connection.keepAlive());
}

// The codings of a repeated content-encoding form a single list (RFC 9110 §5.3), as over HTTP/1.1. The other repeated
// fields keep their lines.
TEST(HttpClientHttp2TransportTest, RepeatedContentEncodingIsASingleList) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2).withDecompression(false);
  HttpClient client(config);
  static constexpr http::HeaderView kFields[]{
      {"content-encoding", "gzip"}, {"link", "</a>"}, {"content-encoding", ""},
      {"content-encoding", "br"},   {"link", "</b>"},
  };
  HttpRequest req = MakeFinalizedHttp2Request(client);
  ByteStreamTransport transport(ServerWindows(1U << 20U) + ResponseFrames(kFields, "coded"));
  internal::ClientConnection connection(config);
  bool requestSent = false;

  const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->bodyInMemory(), "coded");
  EXPECT_EQ(result->headerValueOrEmpty(http::ContentEncoding), "gzip, br");
  EXPECT_TRUE(result->hasContentEncoding());
  uint32_t nbLinks = 0;
  for (const auto& [name, value] : result->headers()) {
    EXPECT_FALSE(name == http::ContentEncoding && value != "gzip, br") << value;
    nbLinks += name == "link" ? 1U : 0U;
  }
  EXPECT_EQ(nbLinks, 2U);
}

// The frames received behind a GOAWAY belong to the streams it keeps: the response completes, on a connection that is
// not used again.
TEST(HttpClientHttp2TransportTest, ResponseReceivedWithAGoAwayCompletes) {
  RawBytes goAway;
  http2::WriteGoAwayFrame(goAway, 1, http2::ErrorCode::NoError, http2::ErrorMsg::NoError);
  HttpClient client = MakeHttp2Client();
  HttpRequest req = MakeFinalizedHttp2Request(client);
  ByteStreamTransport transport(ServerWindows(1U << 20U) + ToString(goAway) + ResponseFrames({}, "last"));
  internal::ClientConnection connection(client.config());
  bool requestSent = false;

  const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->bodyInMemory(), "last");
  EXPECT_FALSE(connection.keepAlive());
}

// A request whose body fits in a flush is written at once, its body and trailers included.
TEST(HttpClientHttp2TransportTest, RequestIsWrittenAtOnce) {
  for (const std::size_t bodySize : {0UL, 100UL, 5000UL, 65535UL}) {
    for (const bool hasTrailers : {false, true}) {
      if (bodySize == 0 && hasTrailers) {
        continue;
      }
      SCOPED_TRACE(testing::Message() << bodySize << " bytes, trailers: " << hasTrailers);
      const std::string body = PatternBody(bodySize);
      HttpClient client = MakeHttp2Client();
      auto req = client.makeRequest(http::Method::POST, "http://example.test/upload");
      if (!body.empty()) {
        req.body(body, "text/plain");
      }
      if (hasTrailers) {
        req.trailerAddLine("x-checksum", "abc");
      }
      ByteStreamTransport transport(ServerWindows(1U << 20U) + ResponseFrames({}, "ok"));
      internal::ClientConnection connection(client.config());
      bool requestSent = false;

      const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

      ASSERT_TRUE(result) << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), "ok");
      EXPECT_TRUE(ClientDataPayload(transport.written(), 1) == body);
      // Then only the acknowledgment of the SETTINGS.
      ASSERT_EQ(transport.writeSizes().size(), 2U);
      EXPECT_EQ(transport.writeSizes()[1], http2::FrameHeader::kSize);
    }
  }
}

// A large upload is written by batches of frames, from memory or from a file.
TEST(HttpClientHttp2TransportTest, LargeUploadIsWrittenByBatches) {
  static constexpr std::size_t kBatchSize = 65536;
  static constexpr std::size_t kNbBatches = 8;
  const std::string body = PatternBody((kNbBatches * kBatchSize) - 1000);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, body);
  for (const bool fromFile : {false, true}) {
    SCOPED_TRACE(fromFile ? "file" : "memory");
    HttpClient client = MakeHttp2Client();
    auto req = client.makeRequest(http::Method::POST, "http://example.test/upload");
    if (fromFile) {
      req.file(File(tmp.filePath().string()), "text/plain");
    } else {
      req.bodyStatic(body, "text/plain");
    }
    ByteStreamTransport transport(ResponseFrames({}, "ok"));
    internal::ClientConnection connection(client.config(), ServerWindows(1U << 20U));
    bool requestSent = false;

    const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "ok");
    EXPECT_TRUE(ClientDataPayload(transport.written(), 1) == body);
    EXPECT_EQ(transport.writeSizes().size(), kNbBatches);
    EXPECT_LT(std::ranges::max(transport.writeSizes()), kBatchSize + 1000);
  }
}

// The frames received with the connection are processed with its first request, which fails if they are invalid.
TEST(HttpClientHttp2TransportTest, InvalidFramesReceivedWithTheConnectionFailTheRequestUnsent) {
  RawBytes frame;  // of a stream which is not open
  http2::WriteFrame(frame, http2::FrameType::Data, 0, 1, 0);
  HttpClient client = MakeHttp2Client();
  for (const bool hasBody : {false, true}) {
    auto req = client.makeRequest(http::Method::POST, "http://example.test/upload");
    if (hasBody) {
      req.body("body", "text/plain");
    }
    ByteStreamTransport transport({});
    internal::ClientConnection connection(client.config(), ToString(frame));
    bool requestSent = false;

    const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse);
    EXPECT_FALSE(requestSent);
    EXPECT_FALSE(connection.keepAlive());
    EXPECT_TRUE(transport.written().empty());
  }
}

// A failure to write the last frames of the client does not affect a response already complete, only its connection.
TEST(HttpClientHttp2TransportTest, WriteFailureAfterTheResponseOnlyDropsTheConnection) {
  HttpClient client = MakeHttp2Client();
  HttpRequest req = MakeFinalizedHttp2Request(client);
  ByteStreamTransport transport(ServerWindows(1U << 20U) + ResponseFrames({}, "complete"));
  transport.setMaxWrites(1);  // the request, then the acknowledgment of the SETTINGS fails
  internal::ClientConnection connection(client.config());
  bool requestSent = false;

  const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->bodyInMemory(), "complete");
  EXPECT_FALSE(connection.keepAlive());
}

// Without keep-alive, or after a GOAWAY, the connection is closed right after a complete response: the acknowledgment
// of the SETTINGS received with it is not sent.
TEST(HttpClientHttp2TransportTest, ClosedConnectionDoesNotAcknowledgeTheSettings) {
  RawBytes goAway;
  http2::WriteGoAwayFrame(goAway, 1, http2::ErrorCode::NoError, http2::ErrorMsg::NoError);
  for (const bool keepAlive : {false, true}) {
    for (const bool withGoAway : {false, true}) {
      SCOPED_TRACE(testing::Message() << "keep-alive: " << keepAlive << ", GOAWAY: " << withGoAway);
      HttpClientConfig config;
      config.withHttpVersion(HttpVersionMode::Http2);
      config.keepAlive = keepAlive;
      HttpClient client(config);
      HttpRequest req = MakeFinalizedHttp2Request(client);
      ByteStreamTransport transport(ServerWindows(1U << 20U) + (withGoAway ? ToString(goAway) : std::string()) +
                                    ResponseFrames({}, "last"));
      internal::ClientConnection connection(config);
      bool requestSent = false;

      const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

      ASSERT_TRUE(result) << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), "last");
      const bool kept = keepAlive && !withGoAway;
      EXPECT_EQ(connection.keepAlive(), kept);
      EXPECT_EQ(transport.writeSizes().size(), kept ? 2U : 1U);  // the request, then the acknowledgment
    }
  }
}

// A response received with the connection, before the request is written, does not prevent its sending, even on a
// connection closed right after.
TEST(HttpClientHttp2TransportTest, ResponseReceivedWithTheConnectionDoesNotDropTheRequest) {
  RawBytes goAway;
  http2::WriteGoAwayFrame(goAway, 1, http2::ErrorCode::NoError, http2::ErrorMsg::NoError);
  for (const bool keepAlive : {false, true}) {
    for (const bool withGoAway : {false, true}) {
      for (const std::size_t bodySize : {0UL, 100000UL}) {
        SCOPED_TRACE(testing::Message() << "keep-alive: " << keepAlive << ", GOAWAY: " << withGoAway << ", body of "
                                        << bodySize << " bytes");
        HttpClientConfig config;
        config.withHttpVersion(HttpVersionMode::Http2);
        config.keepAlive = keepAlive;
        HttpClient client(config);
        auto req = client.makeRequest(http::Method::POST, "http://example.test/upload");
        if (bodySize != 0) {
          req.body(PatternBody(bodySize), "text/plain");
        }
        ByteStreamTransport transport({});
        internal::ClientConnection connection(
            config,
            ServerWindows(1U << 20U) + (withGoAway ? ToString(goAway) : std::string()) + ResponseFrames({}, "early"));
        bool requestSent = false;

        const auto result =
            connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

        ASSERT_TRUE(result) << ErrcToStr(result.error());
        EXPECT_EQ(result->bodyInMemory(), "early");
        EXPECT_TRUE(requestSent);
        EXPECT_TRUE(transport.written().starts_with(http2::kConnectionPreface));
        EXPECT_EQ(connection.keepAlive(), keepAlive && !withGoAway);
      }
    }
  }
}

// A stream is still reset on a connection closed right after: the server learns why its response, or the upload, stops.
TEST(HttpClientHttp2TransportTest, ClosedConnectionStillResetsItsStream) {
  using Mode = LoopbackHttp2Transport::ResponseMode;
  struct Case {
    Mode mode;
    HttpClientErrc error;
    http2::ErrorCode resetCode;
  };
  for (const Case& testCase : {
           Case{Mode::EarlyResponse, HttpClientErrc::noError, http2::ErrorCode::NoError},
           Case{Mode::LongerThanContentLength, HttpClientErrc::malformedResponse, http2::ErrorCode::ProtocolError},
           Case{Mode::LargeBody, HttpClientErrc::responseTooLarge, http2::ErrorCode::Cancel},
       }) {
    SCOPED_TRACE(static_cast<int>(testCase.mode));
    HttpClientConfig config;
    config.withHttpVersion(HttpVersionMode::Http2);
    config.keepAlive = false;
    config.maxResponseBytes = 10000;
    HttpClient client(config);
    auto req = client.makeRequest(http::Method::POST, "http://example.test/upload");
    req.body(std::string(1UL << 20U, 'x'), "application/octet-stream");
    LoopbackHttp2Transport transport(config.http2, testCase.mode);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    EXPECT_EQ(result ? HttpClientErrc::noError : result.error(), testCase.error);
    EXPECT_TRUE(transport.sawReset());
    EXPECT_EQ(transport.resetCode(), testCase.resetCode);
    EXPECT_FALSE(connection.keepAlive());
  }

  // A field section that the HPACK decoder rejects: the reset is queued by the connection itself.
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  config.keepAlive = false;
  HttpClient client(config);
  HttpRequest req = MakeFinalizedHttp2Request(client);
  ScriptedHttp2Transport transport("X-Upper", "v", /*inTrailers=*/false, /*endStream=*/false);
  internal::ClientConnection connection(config);
  bool requestSent = false;
  const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse);
  RawBytes reset;
  http2::WriteRstStreamFrame(reset, 1, http2::ErrorCode::ProtocolError);
  EXPECT_TRUE(transport.written().ends_with(ToString(reset)));
  EXPECT_FALSE(connection.keepAlive());
}

// The DATA still arriving on a stream that was reset is not taken for the body of the next response, even behind its
// head.
TEST(HttpClientHttp2TransportTest, LateDataOfAResetStreamIsNotTheBodyOfTheNextResponse) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  config.maxResponseBytes = 1000;
  HttpClient client(config);
  internal::ClientConnection connection(config);
  bool requestSent = false;

  const std::string tooLarge = ResponseFrames({}, PatternBody(3000), 1500);
  const std::string lateFrame = tooLarge.substr(tooLarge.size() - http2::FrameHeader::kSize - 1500);
  ByteStreamTransport firstTransport(ServerWindows(1U << 20U) + tooLarge.substr(0, tooLarge.size() - lateFrame.size()));
  HttpRequest firstReq = MakeFinalizedHttp2Request(client);
  const auto firstResult =
      connection.exchange(client, firstTransport, kInvalidHandle, firstReq, SteadyClock::now(), requestSent);
  ASSERT_FALSE(firstResult);
  EXPECT_EQ(firstResult.error(), HttpClientErrc::responseTooLarge);
  ASSERT_TRUE(connection.keepAlive());

  std::string frames = ResponseFrames({}, "next", 16384, 3);
  frames.insert(frames.size() - http2::FrameHeader::kSize - 4, lateFrame);
  ByteStreamTransport transport(std::move(frames));
  HttpRequest req = MakeFinalizedHttp2Request(client);
  const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->bodyInMemory(), "next");
  EXPECT_TRUE(connection.keepAlive());
}

// A pooled connection which received an invalid frame is not used again.
TEST(HttpClientHttp2TransportTest, InvalidFrameOnAPooledConnectionPreventsItsReuse) {
  HttpClient client = MakeHttp2Client();
  internal::ClientConnection connection(client.config());
  bool requestSent = false;
  HttpRequest req = MakeFinalizedHttp2Request(client);
  ByteStreamTransport transport(ServerWindows(1U << 20U) + ResponseFrames({}, "ok"));
  ASSERT_TRUE(connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent));
  ASSERT_TRUE(connection.keepAlive());

  ByteStreamTransport invalidFrame(ResponseFrames({}, "unexpected", 16384, 5));  // of a stream which is not open
  Transport borrowed = Transport::Borrow(invalidFrame);
  EXPECT_FALSE(connection.prepareForReuse(borrowed, kInvalidHandle));
}

// The beginning of a frame received behind a response is kept for the next exchange when the memory is released.
TEST(HttpClientHttp2TransportTest, ReleaseUnusedMemoryKeepsAPartialFrame) {
  RawBytes ping;
  http2::WritePingFrame(ping, http2::PingFrame{});
  const std::string pingFrame = ToString(ping);
  HttpClient client = MakeHttp2Client();
  internal::ClientConnection connection(client.config());
  bool requestSent = false;
  HttpRequest firstReq = MakeFinalizedHttp2Request(client);
  ByteStreamTransport firstTransport(ServerWindows(1U << 20U) + ResponseFrames({}, "first") + pingFrame.substr(0, 12));
  ASSERT_TRUE(connection.exchange(client, firstTransport, kInvalidHandle, firstReq, SteadyClock::now(), requestSent));
  connection.releaseUnusedMemory();

  HttpRequest req = MakeFinalizedHttp2Request(client);
  ByteStreamTransport transport(pingFrame.substr(12) + ResponseFrames({}, "second", 16384, 3));
  const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->bodyInMemory(), "second");
}

// The memory of an idle connection can be released between two exchanges.
TEST(HttpClientHttp2TransportTest, ReleaseUnusedMemoryKeepsTheConnectionUsable) {
  HttpClient client = MakeHttp2Client();
  internal::ClientConnection connection(client.config());
  const std::string body = PatternBody(200000);
  std::string windows = ServerWindows(1U << 20U);
  for (uint32_t streamId = 1; streamId <= 9; streamId += 2) {
    HttpRequest req = MakeFinalizedHttp2Request(client);
    ByteStreamTransport transport(std::exchange(windows, {}) + ResponseFrames({}, body, 16384, streamId));
    bool requestSent = false;
    const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_TRUE(result->bodyInMemory() == body);
    EXPECT_TRUE(connection.keepAlive());
    connection.releaseUnusedMemory();
  }
}

TEST(HttpClientHttp2TransportTest, PeerResetAndGoAwayAbortCurrentExchange) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);

  for (const auto action : {
           ScriptedHttp2Transport::Action::RstStream,
           ScriptedHttp2Transport::Action::RefusedStream,
           ScriptedHttp2Transport::Action::GoAway,
       }) {
    SCOPED_TRACE(static_cast<int>(action));
    HttpRequest req = MakeFinalizedHttp2Request(client);

    ScriptedHttp2Transport transport(action);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
    EXPECT_TRUE(requestSent);
    EXPECT_GT(transport.bytesWritten(), 0U);
    // A stream reset by the server leaves the connection usable, unlike a GOAWAY. A refused one does not: its refusal
    // is usually tied to the connection.
    EXPECT_EQ(connection.keepAlive(), action == ScriptedHttp2Transport::Action::RstStream);
    // The stream refused by the RST_STREAM or the GOAWAY was not processed: HttpClient sends the request again,
    // whatever its method.
    EXPECT_EQ(connection.closedUnanswered(), action != ScriptedHttp2Transport::Action::RstStream);
    EXPECT_EQ(connection.refused(), action != ScriptedHttp2Transport::Action::RstStream);
  }
}

// The logs of an exchange escape the text that the server controls: it cannot forge a line.
TEST(HttpClientHttp2TransportTest, LogsEscapeTheInputOfTheServer) {
  if (!test::LogCapture::kCapturesLogs) {
    GTEST_SKIP() << "the logs are not captured on this platform";
  }
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);
  const test::ScopedLogLevel level(log::level::debug);

  const auto logsOfExchange = [&](ScriptedHttp2Transport transport) {
    HttpRequest req = MakeFinalizedHttp2Request(client);
    internal::ClientConnection connection(config);
    bool requestSent = false;
    test::LogCapture capture;
    EXPECT_FALSE(connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent));
    return capture.take();
  };
  const std::string goAwayLogs = logsOfExchange(ScriptedHttp2Transport(ScriptedHttp2Transport::Action::GoAway));
  EXPECT_TRUE(goAwayLogs.contains(R"(: bye\nforged))")) << goAwayLogs;
  const std::string lengthLogs =
      logsOfExchange(ScriptedHttp2Transport("content-length", "1\x1B[2J", /*inTrailers=*/false));
  EXPECT_TRUE(lengthLogs.contains(R"(invalid content-length '1\u001b[2J')")) << lengthLogs;
}

// A server refusing a stream after the head of its response contradicts itself: the request may have been processed.
TEST(HttpClientHttp2TransportTest, RefusedStreamAfterTheHeadOfTheResponseIsNotRefused) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);
  HttpRequest req = MakeFinalizedHttp2Request(client);
  ScriptedHttp2Transport transport(ScriptedHttp2Transport::Action::HeadThenRefusedStream);
  internal::ClientConnection connection(config);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
  EXPECT_FALSE(connection.closedUnanswered());
  EXPECT_FALSE(connection.refused());
  EXPECT_FALSE(connection.keepAlive());
}

// The response takes a round trip at least: the client waits for it instead of trying a read first, which would fail
// with EAGAIN (a wasted system call per exchange).
TEST(HttpClientHttp2TransportTest, FirstReadWaitsForTheResponse) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);
  auto req = client.makeRequest(http::Method::GET, Url("/delayed-hello"));
  test::ClientConnection socket(port);
  ASSERT_TRUE(SetNonBlocking(socket.fd()));
  test::FirstReadRecordingTransport transport(socket.fd());
  internal::ClientConnection connection(config);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, socket.fd(), req, SteadyClock::now() + std::chrono::seconds{5},
                                    requestSent);

  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->bodyInMemory(), "world");
  EXPECT_EQ(transport.wouldBlockReadsBeforeData(), 0U);
}

TEST(HttpClientHttp2TransportTest, WriteFailureAndReadinessTimeoutBeforeSending) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);

  for (const auto action : {
           ScriptedHttp2Transport::Action::WriteError,
           ScriptedHttp2Transport::Action::WriteReadReady,
           ScriptedHttp2Transport::Action::WriteWriteReady,
       }) {
    HttpRequest req = MakeFinalizedHttp2Request(client);
    ScriptedHttp2Transport transport(action);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), action == ScriptedHttp2Transport::Action::WriteError ? HttpClientErrc::writeError
                                                                                   : HttpClientErrc::timeout);
    EXPECT_FALSE(requestSent);
  }
}

TEST(HttpClientHttp2TransportTest, ReadCloseAndWriteReadinessAreReported) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);

  for (const auto action :
       {ScriptedHttp2Transport::Action::CloseOnRead, ScriptedHttp2Transport::Action::ReadWriteReady}) {
    HttpRequest req = MakeFinalizedHttp2Request(client);

    ScriptedHttp2Transport transport(action);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), action == ScriptedHttp2Transport::Action::CloseOnRead ? HttpClientErrc::connectionClosed
                                                                                    : HttpClientErrc::timeout);
    EXPECT_TRUE(requestSent);
    EXPECT_EQ(connection.closedUnanswered(), action == ScriptedHttp2Transport::Action::CloseOnRead);
    // The request may have been processed by the server closing the connection.
    EXPECT_FALSE(connection.refused());
  }
}

namespace {

// Transport of a server that does not read the request: no write progresses. Its reads return the scripted frames in
// order (an empty one: no bytes yet), then the end of the input.
class StalledWriteTransport final : public TransportBackend<StalledWriteTransport> {
 public:
  void addRead(const RawBytes& frames) {
    _reads.emplace_back(reinterpret_cast<const char*>(frames.data()), frames.size());
  }

  TransportResult read(char* buf, std::size_t len) {
    if (_nextRead == _reads.size()) {
      return {0, TransportHint::None};
    }
    const std::string& data = _reads[_nextRead++];
    if (data.empty()) {
      return {0, TransportHint::ReadReady};
    }
    if (data.size() > len) {
      ADD_FAILURE() << "scripted HTTP/2 frames exceed the client read buffer";
      return {0, TransportHint::Error};
    }
    std::ranges::copy(data, buf);
    return {data.size(), TransportHint::None};
  }

  TransportResult write(std::string_view data) noexcept {
    if (_writesBeforeStall != 0) {
      --_writesBeforeStall;
      return {data.size(), TransportHint::None};
    }
    if (_nextRead < _reads.size() || _afterReads == TransportHint::WriteReady) {
      return {0, TransportHint::WriteReady};
    }
    return {_afterReads == TransportHint::None ? data.size() : 0, _afterReads};
  }

  // What the writes give once the reads are over: they still stall (WriteReady, the default), fail (Error) or succeed
  // (None).
  void setWritesAfterReads(TransportHint hint) noexcept { _afterReads = hint; }

  // The first 'nbWrites' writes succeed.
  void setWritesBeforeStall(uint32_t nbWrites) noexcept { _writesBeforeStall = nbWrites; }

  // The frames are held by the transport, like the records that TLS read ahead: no readiness of the socket signals
  // them.
  void setReadsHeld() noexcept { _readsHeld = true; }

  [[nodiscard]] bool hasPendingReadData() const noexcept { return _readsHeld && _nextRead < _reads.size(); }

 private:
  vector<std::string> _reads;
  TransportHint _afterReads{TransportHint::WriteReady};
  uint32_t _nextRead{0};
  uint32_t _writesBeforeStall{0};
  bool _readsHeld{false};
};

}  // namespace

// While the request waits for the transport, the input is read: its end, or a frame breaking the protocol, fails the
// exchange instead of letting it wait until its timeout. The client waits for the socket of a raw server that sent a
// byte, readable (the transport never reads it) and writable.
TEST(HttpClientHttp2TransportTest, InputEndingOrBreakingTheProtocolStopsAStalledWrite) {
  const test::RawServer server([](NativeHandle fd, int) {
    static constexpr char kByte = 'x';
    EXPECT_EQ(SafeSend(fd, &kByte, 1), 1);
    test::WaitReadable(fd, 5000);  // until the client closes the connection
  });
  for (const bool breaksProtocol : {false, true}) {
    SCOPED_TRACE(breaksProtocol ? "protocol error" : "end of input");
    StalledWriteTransport transport;
    if (breaksProtocol) {
      RawBytes frames;
      http2::WriteSettingsFrame(frames, std::span<const http2::SettingsEntry>{});
      http2::WriteFrame(frames, http2::FrameType::Data, 0, /*streamId=*/0, 0);  // DATA on stream 0
      transport.addRead(frames);
    } else {
      transport.addRead(RawBytes{});  // nothing to read yet, then the end of the input
    }
    const test::ClientConnection socket(server.port());
    HttpClientConfig config;
    config.withHttpVersion(HttpVersionMode::Http2);
    HttpClient client(config);  // destroyed before the socket that its event loop watches
    HttpRequest req = MakeFinalizedHttp2Request(client);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, socket.fd(), req, SteadyClock::now() + std::chrono::seconds{5},
                                      requestSent);

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), breaksProtocol ? HttpClientErrc::malformedResponse : HttpClientErrc::connectionClosed);
    EXPECT_FALSE(requestSent);
    EXPECT_TRUE(connection.closedUnanswered());
  }
}

// The end of the exchange may be received while the last write of the request stalls: the client does not wait for more
// input. A connection closed or failing after a complete response does not affect it.
TEST(HttpClientHttp2TransportTest, ExchangeEndingDuringTheLastWriteDoesNotWaitForMoreInput) {
  const test::RawServer server([](NativeHandle fd, int) {
    static constexpr char kByte = 'x';
    EXPECT_EQ(SafeSend(fd, &kByte, 1), 1);
    test::WaitReadable(fd, 5000);  // until the client closes the connection
  });
  enum class Then : uint8_t { WritesResume, WriteFails, InputEnds, Refused };
  for (const Then then : {Then::WritesResume, Then::WriteFails, Then::InputEnds, Then::Refused}) {
    SCOPED_TRACE(static_cast<int>(then));
    StalledWriteTransport transport;
    RawBytes frames;
    http2::WriteSettingsFrame(frames, std::span<const http2::SettingsEntry>{});
    if (then == Then::Refused) {
      http2::WriteRstStreamFrame(frames, 1, http2::ErrorCode::RefusedStream);
    } else {
      frames.append(std::as_bytes(std::span<const char>(ResponseFrames({}, "early"))));
    }
    transport.addRead(frames);
    if (then == Then::WritesResume || then == Then::Refused) {
      transport.setWritesAfterReads(TransportHint::None);
    } else if (then == Then::WriteFails) {
      transport.setWritesAfterReads(TransportHint::Error);
    }
    const test::ClientConnection socket(server.port());
    HttpClient client = MakeHttp2Client();  // destroyed before the socket that its event loop watches
    auto req = client.makeRequest(http::Method::POST, "http://example.test/upload");
    req.body(PatternBody(5000), "text/plain");
    internal::ClientConnection connection(client.config());
    bool requestSent = false;

    const auto result = connection.exchange(client, transport, socket.fd(), req,
                                            SteadyClock::now() + std::chrono::seconds{2}, requestSent);

    if (then == Then::Refused) {
      EXPECT_FALSE(result);
      EXPECT_TRUE(connection.refused());  // sent again by HttpClient
    } else {
      ASSERT_TRUE(result) << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), "early");
      EXPECT_EQ(connection.keepAlive(), then == Then::WritesResume);
    }
  }
}

// A GOAWAY received while the last frames of the client wait for the transport, after a complete response, prevents the
// reuse of the connection.
TEST(HttpClientHttp2TransportTest, GoAwayReceivedDuringTheLastWriteDropsTheConnection) {
  const test::RawServer server([](NativeHandle fd, int) {
    test::WaitReadable(fd, 5000);  // sends nothing, until the client closes the connection
  });
  for (const bool withGoAway : {false, true}) {
    SCOPED_TRACE(withGoAway ? "GOAWAY" : "SETTINGS");
    StalledWriteTransport transport;
    RawBytes response;
    http2::WriteSettingsFrame(response, std::span<const http2::SettingsEntry>{});
    response.append(std::as_bytes(std::span<const char>(ResponseFrames({}, "complete"))));
    transport.addRead(response);
    RawBytes last;
    if (withGoAway) {
      http2::WriteGoAwayFrame(last, 1, http2::ErrorCode::NoError, http2::ErrorMsg::NoError);
    } else {
      http2::WriteSettingsFrame(last, std::span<const http2::SettingsEntry>{});
    }
    transport.addRead(last);
    transport.setReadsHeld();
    transport.setWritesBeforeStall(1);  // the request, then the acknowledgment of the SETTINGS stalls
    transport.setWritesAfterReads(TransportHint::None);
    const test::ClientConnection socket(server.port());
    HttpClient client = MakeHttp2Client();  // destroyed before the socket that its event loop watches
    HttpRequest req = MakeFinalizedHttp2Request(client);
    internal::ClientConnection connection(client.config());
    bool requestSent = false;

    const auto result = connection.exchange(client, transport, socket.fd(), req,
                                            SteadyClock::now() + std::chrono::seconds{2}, requestSent);

    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "complete");
    EXPECT_EQ(connection.keepAlive(), !withGoAway);
  }
}

// A connection closed after the head of the response is not a request left unanswered.
// The frames that TLS read ahead are processed before waiting for the socket, which does not signal them: a server that
// answered early may read the rest of the upload only later, or never.
TEST(HttpClientHttp2TransportTest, StalledWriteProcessesTheFramesHeldByTheTransport) {
  const test::RawServer server([](NativeHandle fd, int) {
    test::WaitReadable(fd, 5000);  // sends nothing, until the client closes the connection
  });
  for (const bool refused : {false, true}) {
    SCOPED_TRACE(refused ? "refused" : "early response");
    StalledWriteTransport transport;
    RawBytes settings;
    http2::WriteSettingsFrame(settings, std::span<const http2::SettingsEntry>{});
    transport.addRead(settings);
    RawBytes answer;
    if (refused) {
      http2::WriteRstStreamFrame(answer, 1, http2::ErrorCode::RefusedStream);
    } else {
      answer.append(std::as_bytes(std::span<const char>(ResponseFrames({}, "early"))));
    }
    transport.addRead(answer);
    transport.setReadsHeld();
    transport.setWritesAfterReads(TransportHint::None);
    const test::ClientConnection socket(server.port());
    HttpClient client = MakeHttp2Client();  // destroyed before the socket that its event loop watches
    auto req = client.makeRequest(http::Method::POST, "http://example.test/upload");
    req.body(PatternBody(5000), "text/plain");
    internal::ClientConnection connection(client.config());
    bool requestSent = false;

    const auto result = connection.exchange(client, transport, socket.fd(), req,
                                            SteadyClock::now() + std::chrono::seconds{2}, requestSent);

    if (refused) {
      EXPECT_FALSE(result);
      EXPECT_TRUE(connection.refused());
    } else {
      ASSERT_TRUE(result) << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), "early");
    }
  }
}

TEST(HttpClientHttp2TransportTest, CloseAfterTheHeadOfTheResponseIsNotUnanswered) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);
  HttpRequest req = MakeFinalizedHttp2Request(client);
  ScriptedHttp2Transport transport("x-field", "value", /*inTrailers=*/false, /*endStream=*/false);
  internal::ClientConnection connection(config);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
  EXPECT_FALSE(connection.closedUnanswered());
}

TEST(HttpClientHttp2TransportTest, MissingAndInvalidStatusAreMalformedResponses) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);
  HttpRequest req = MakeFinalizedHttp2Request(client);

  for (const auto mode : {
           LoopbackHttp2Transport::ResponseMode::MissingStatus,
           LoopbackHttp2Transport::ResponseMode::InvalidStatus1,
           LoopbackHttp2Transport::ResponseMode::InvalidStatus2,
           LoopbackHttp2Transport::ResponseMode::InvalidStatus3,
           LoopbackHttp2Transport::ResponseMode::InvalidStatus4,
           LoopbackHttp2Transport::ResponseMode::InvalidStatus5,
           LoopbackHttp2Transport::ResponseMode::InterimEndingTheStream,
           LoopbackHttp2Transport::ResponseMode::SwitchingProtocolsThenOk,
       }) {
    LoopbackHttp2Transport transport(config.http2, mode);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse);
    EXPECT_TRUE(requestSent);
    EXPECT_TRUE(connection.keepAlive());  // the malformed response only concerns its stream
  }
}

// RFC 9113 §8.2.2, in the head of a response as well as in its trailers.
TEST(HttpClientHttp2TransportTest, ConnectionSpecificFieldsAreMalformedResponses) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);
  HttpRequest req = MakeFinalizedHttp2Request(client);

  static constexpr http::HeaderView kFields[]{
      {"connection", "close"},          {"keep-alive", "timeout=5"}, {"proxy-connection", "keep-alive"},
      {"transfer-encoding", "chunked"}, {"upgrade", "websocket"},    {"te", "gzip"},
  };

  for (const bool inTrailers : {false, true}) {
    for (const http::HeaderView& field : kFields) {
      ScriptedHttp2Transport transport(field.name, field.value, inTrailers);
      internal::ClientConnection connection(config);
      bool requestSent = false;

      auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

      ASSERT_FALSE(result) << field.name;
      EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse) << field.name;
      EXPECT_TRUE(connection.keepAlive()) << field.name;  // the malformed response only concerns its stream
    }

    // The one exception of §8.2.2.
    ScriptedHttp2Transport transport("te", "trailers", inTrailers);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_TRUE(result);
    EXPECT_EQ(result->status(), http::StatusCodeOK);
  }
}

// RFC 9113 §8.3.2 and §8.1: the head of a response has no request pseudo-header field, and its trailers have none at
// all and end the stream. A malformed response still open is reset with PROTOCOL_ERROR.
TEST(HttpClientHttp2TransportTest, PseudoHeaderFieldsAndOpenTrailersAreMalformedResponses) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);
  HttpRequest req = MakeFinalizedHttp2Request(client);

  RawBytes protocolErrorReset;
  http2::WriteRstStreamFrame(protocolErrorReset, 1, http2::ErrorCode::ProtocolError);
  const std::string_view protocolErrorResetView(reinterpret_cast<const char*>(protocolErrorReset.data()),
                                                protocolErrorReset.size());

  struct Case {
    http::HeaderView field;
    bool inTrailers;
    bool trailersEndStream;
  };
  for (const Case& testCase : {
           Case{{http::PseudoHeaderPath, "/"}, false, true},
           Case{{http::PseudoHeaderMethod, "GET"}, false, true},
           Case{{http::PseudoHeaderStatus, "200"}, true, true},
           Case{{http::PseudoHeaderPath, "/"}, true, true},
           Case{{"x-checksum", "abc"}, true, false},
       }) {
    ScriptedHttp2Transport transport(testCase.field.name, testCase.field.value, testCase.inTrailers,
                                     testCase.trailersEndStream);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_FALSE(result) << testCase.field.name;
    EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse) << testCase.field.name;
    EXPECT_TRUE(connection.keepAlive()) << testCase.field.name;  // the malformed response only concerns its stream
    EXPECT_EQ(transport.written().ends_with(protocolErrorResetView), !testCase.trailersEndStream)
        << testCase.field.name;
  }
}

// The trailers count against maxResponseBytes, like the head.
TEST(HttpClientHttp2TransportTest, TrailersBeyondMaxResponseBytesAreTooLarge) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  config.maxResponseBytes = 200;
  HttpClient client(config);
  HttpRequest req = MakeFinalizedHttp2Request(client);
  const std::string largeValue(config.maxResponseBytes, 'x');

  for (const std::string_view value : {std::string_view{"abc"}, std::string_view{largeValue}}) {
    ScriptedHttp2Transport transport("x-checksum", value, /*inTrailers=*/true, /*endStream=*/true);
    internal::ClientConnection connection(config);
    bool requestSent = false;
    const auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);
    if (value.size() < config.maxResponseBytes) {
      EXPECT_TRUE(result);
    } else {
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error(), HttpClientErrc::responseTooLarge);
    }
    EXPECT_TRUE(connection.keepAlive());
  }
}

// RFC 9113 §8.1: the content of a response follows its final head. DATA before it, without any HEADERS or after an
// interim response only, makes the response malformed: it was taken as the body of a made-up 200 response, or put in
// front of the body of the final response. A stream still open is reset with PROTOCOL_ERROR. When the response already
// failed (a malformed interim head), the failure reported is that first one.
TEST(HttpClientHttp2TransportTest, DataBeforeTheFinalHeadIsAMalformedResponse) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);
  HttpRequest req = MakeFinalizedHttp2Request(client);

  RawBytes protocolErrorReset;
  http2::WriteRstStreamFrame(protocolErrorReset, 1, http2::ErrorCode::ProtocolError);
  const std::string_view protocolErrorResetView(reinterpret_cast<const char*>(protocolErrorReset.data()),
                                                protocolErrorReset.size());

  using Action = ScriptedHttp2Transport::Action;
  struct Case {
    Action action;
    bool streamOpen;   // the stream is still open when the response fails: it is reset
    bool failsOnData;  // the DATA is the first failure of the response, not a malformed interim head before it
  };
  for (const Case& testCase : {
           Case{Action::DataWithoutHeaders, false, true},
           Case{Action::EmptyDataWithoutHeaders, false, true},
           Case{Action::DataAfterInterimHead, true, true},
           Case{Action::DataAfterMalformedInterimHead, true, false},
       }) {
    SCOPED_TRACE(testing::Message() << "action " << static_cast<int>(testCase.action));
    ScriptedHttp2Transport transport(testCase.action);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    test::LogCapture capture;
    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);
    const std::string logs = capture.take();

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse);
    if constexpr (test::LogCapture::kCapturesLogs) {
      EXPECT_EQ(logs.contains("before its final HEADERS"), testCase.failsOnData) << logs;
      EXPECT_EQ(logs.contains("connection-specific field"), !testCase.failsOnData) << logs;
    }
    EXPECT_TRUE(connection.keepAlive());  // the malformed response only concerns its stream
    EXPECT_EQ(transport.written().ends_with(protocolErrorResetView), testCase.streamOpen);
  }
}

// RFC 9110 §6.4.1 and RFC 9113 §8.1.1: the response to a HEAD request, a 204 and a 304 have no content, whatever their
// content-length, even when their HEADERS frame does not end the stream. DATA holding content makes the response
// malformed: it was installed as its body, next to the content-type and content-length received, which describe
// another response (the response then had two of each). A stream still open is reset with PROTOCOL_ERROR. An empty
// DATA frame ending the stream completes the response, its content-type and content-length kept as received.
TEST(HttpClientHttp2TransportTest, DataOnAResponseWithoutContentIsAMalformedResponse) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);

  RawBytes protocolErrorReset;
  http2::WriteRstStreamFrame(protocolErrorReset, 1, http2::ErrorCode::ProtocolError);
  const std::string_view protocolErrorResetView(reinterpret_cast<const char*>(protocolErrorReset.data()),
                                                protocolErrorReset.size());

  static constexpr http::HeaderView kBodyFields[]{
      {"content-type", "text/html"},
      {"content-length", "10"},
      {"content-encoding", "x-unknown"},
  };
  struct Case {
    http::Method method;
    http::StatusCode status;
    std::span<const http::HeaderView> fields;
  };
  struct Data {
    std::string_view payload;
    bool endsStream;
  };
  for (const Case& testCase : {
           Case{http::Method::HEAD, http::StatusCodeOK, kBodyFields},
           Case{http::Method::GET, http::StatusCodeNoContent, {}},
           Case{http::Method::GET, http::StatusCodeNotModified, kBodyFields},
       }) {
    for (const Data& data : {Data{"", true}, Data{"hello", true}, Data{"hello", false}}) {
      SCOPED_TRACE(testing::Message() << testCase.status << " with " << data.payload.size() << " bytes of DATA"
                                      << (data.endsStream ? " ending the stream" : ""));
      HttpRequest req = MakeFinalizedHttp2Request(client, testCase.method);
      const std::string status = std::to_string(testCase.status);
      ScriptedHttp2Transport transport(
          {.status = status, .fields = testCase.fields, .data = data.payload, .dataEndsStream = data.endsStream});
      internal::ClientConnection connection(config);
      bool requestSent = false;

      test::LogCapture capture;
      auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);
      const std::string logs = capture.take();

      EXPECT_TRUE(connection.keepAlive());  // a malformed response only concerns its stream
      if (data.payload.empty()) {
        ASSERT_TRUE(result) << ErrcToStr(result.error());
        EXPECT_EQ(result->status(), testCase.status);
        EXPECT_FALSE(result->hasBody());
        const bool withBodyFields = !testCase.fields.empty();
        EXPECT_EQ(result->headerValue(http::ContentType),
                  withBodyFields ? std::optional<std::string_view>("text/html") : std::nullopt);
        EXPECT_EQ(result->headerValue(http::ContentLength),
                  withBodyFields ? std::optional<std::string_view>("10") : std::nullopt);
        EXPECT_EQ(result->headerValue(http::ContentEncoding),
                  withBodyFields ? std::optional<std::string_view>("x-unknown") : std::nullopt);
        EXPECT_FALSE(result->headerValue(http::OriginalEncodingHeaderName));
        continue;
      }
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse);
      if constexpr (test::LogCapture::kCapturesLogs) {
        EXPECT_TRUE(logs.contains("of a response without content")) << logs;
      }
      EXPECT_EQ(transport.written().ends_with(protocolErrorResetView), !data.endsStream);
    }
  }
}

// A buffered body that cannot be decoded fails the exchange but not the connection, its stream being complete. An empty
// one has nothing to decode.
TEST(HttpClientHttp2TransportTest, BufferedCodedBodyIsDecodedOrRejected) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  struct Case {
    std::string_view coding;
    std::string body;
    HttpClientErrc expected;
  };
  vector<Case> cases{
      {"x-unknown", "hello", HttpClientErrc::malformedResponse},
      {"x-unknown", "", HttpClientErrc::noError},
  };
  for (const Encoding enc : test::SupportedEncodings()) {
    const std::string_view coding = GetEncodingStr(enc);
    cases.emplace_back(coding, std::string(std::string_view(test::Compress(enc, "hello"))), HttpClientErrc::noError);
    cases.emplace_back(coding, "not a coded body", HttpClientErrc::malformedResponse);
    cases.emplace_back(coding, std::string(std::string_view(test::Compress(enc, std::string(4096, 'a')))),
                       HttpClientErrc::responseTooLarge);
  }
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  config.decompression.decoderChunkSize = 1024;
  config.decompression.maxDecompressedBytes = 1024;
  config.decompression.maxExpansionRatio = 100000;
  HttpClient client(config);
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testing::Message() << testCase.coding << " with " << testCase.body.size() << " bytes");
    const http::HeaderView fields[]{{"content-type", "text/plain"}, {"content-encoding", testCase.coding}};
    HttpRequest req = MakeFinalizedHttp2Request(client);
    ScriptedHttp2Transport transport(
        {.status = "200", .fields = fields, .data = testCase.body, .dataEndsStream = true});
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    EXPECT_TRUE(connection.keepAlive());
    EXPECT_EQ(result ? HttpClientErrc::noError : result.error(), testCase.expected);
    if (!result) {
      continue;
    }
    EXPECT_EQ(result->bodyInMemory(), testCase.body.empty() ? "" : "hello");
    EXPECT_EQ(result->headerValueOrEmpty(http::ContentType), testCase.body.empty() ? "" : "text/plain");
    EXPECT_FALSE(result->headerValue(http::ContentEncoding));
    EXPECT_EQ(result->headerValueOrEmpty(http::OriginalEncodingHeaderName), testCase.coding);
    EXPECT_EQ(result->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName),
              testCase.body.empty() ? std::string{} : std::to_string(testCase.body.size()));
  }
}

// A server allowing no more stream (SETTINGS_MAX_CONCURRENT_STREAMS) fails the next request before any byte of it.
TEST(HttpClientHttp2TransportTest, StreamThatCannotBeOpenedFailsTheRequestUnsent) {
  static constexpr http2::SettingsEntry kNoStream{http2::SettingsParameter::MaxConcurrentStreams, 0};
  RawBytes settings;
  http2::WriteSettingsFrame(settings, std::span<const http2::SettingsEntry>(&kNoStream, 1));
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);
  internal::ClientConnection connection(
      config, std::string_view(reinterpret_cast<const char*>(settings.data()), settings.size()));
  ScriptedHttp2Transport transport({.status = "200", .fields = {}, .data = "hello", .dataEndsStream = true});

  // The settings are received after the first request is sent.
  for (const bool canOpenStream : {true, false}) {
    HttpRequest req = MakeFinalizedHttp2Request(client);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    EXPECT_EQ(result ? HttpClientErrc::noError : result.error(),
              canOpenStream ? HttpClientErrc::noError : HttpClientErrc::connectionClosed);
    EXPECT_EQ(requestSent, canOpenStream);
    EXPECT_EQ(connection.keepAlive(), canOpenStream);
    EXPECT_FALSE(connection.closedUnanswered());
  }
}

// A response head or trailers that the HPACK decoder rejects fail the exchange as a malformed response (an upper-case
// field name) or a too large one (a header list above maxHeaderListSize), not as a reset by the server. A stream still
// open, its END_STREAM to come with a later frame, is reset (RST_STREAM with PROTOCOL_ERROR or ENHANCE_YOUR_CALM);
// a closed one cannot be anymore (RFC 9113 §5.1).
TEST(HttpClientHttp2TransportTest, RejectedFieldBlockIsAMalformedOrTooLargeResponse) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  config.http2.maxHeaderListSize = 1024;
  HttpClient client(config);
  HttpRequest req = MakeFinalizedHttp2Request(client);
  const std::string largeValue(config.http2.maxHeaderListSize, 'v');

  struct Case {
    http::HeaderView field;
    HttpClientErrc error;
    http2::ErrorCode resetCode;
  };
  for (const bool inTrailers : {false, true}) {
    for (const bool endStream : {false, true}) {
      for (const Case& testCase : {
               Case{{"X-Upper", "v"}, HttpClientErrc::malformedResponse, http2::ErrorCode::ProtocolError},
               Case{{"x-large", largeValue}, HttpClientErrc::responseTooLarge, http2::ErrorCode::EnhanceYourCalm},
           }) {
        SCOPED_TRACE(testing::Message() << testCase.field.name << (inTrailers ? " in trailers" : " in head")
                                        << (endStream ? " ending the stream" : ""));
        ScriptedHttp2Transport transport(testCase.field.name, testCase.field.value, inTrailers, endStream);
        internal::ClientConnection connection(config);
        bool requestSent = false;

        test::LogCapture capture;
        auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);
        const std::string logs = capture.take();

        ASSERT_FALSE(result);
        EXPECT_EQ(result.error(), testCase.error);
        EXPECT_FALSE(logs.contains("reset by peer")) << logs;
        if constexpr (test::LogCapture::kCapturesLogs) {
          EXPECT_TRUE(logs.contains("rejected")) << logs;
        }
        EXPECT_TRUE(connection.keepAlive());  // the rejected response only concerns its stream
        RawBytes reset;
        http2::WriteRstStreamFrame(reset, 1, testCase.resetCode);
        const std::string_view resetView(reinterpret_cast<const char*>(reset.data()), reset.size());
        EXPECT_EQ(transport.written().ends_with(resetView), !endStream);
      }
    }
  }
}

// A failure confined to its stream (a body longer than its content-length, or larger than maxResponseBytes) resets the
// stream while the response is still arriving, which stops it (RST_STREAM with PROTOCOL_ERROR for a malformed one,
// CANCEL otherwise), and leaves the connection usable.
TEST(HttpClientHttp2TransportTest, StreamFailuresResetOnlyTheStream) {
  using Mode = LoopbackHttp2Transport::ResponseMode;
  struct Case {
    Mode mode;
    HttpClientErrc error;
    http2::ErrorCode resetCode;
  };
  for (const Case& testCase : {
           Case{Mode::LongerThanContentLength, HttpClientErrc::malformedResponse, http2::ErrorCode::ProtocolError},
           Case{Mode::LargeBody, HttpClientErrc::responseTooLarge, http2::ErrorCode::Cancel},
       }) {
    HttpClientConfig config;
    config.withHttpVersion(HttpVersionMode::Http2);
    config.maxResponseBytes = 10000;
    HttpClient client(config);
    HttpRequest req = MakeFinalizedHttp2Request(client);
    LoopbackHttp2Transport transport(config.http2, testCase.mode);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), testCase.error);
    EXPECT_TRUE(transport.sawReset());
    EXPECT_EQ(transport.resetCode(), testCase.resetCode);
    EXPECT_TRUE(connection.keepAlive());
  }
}

TEST(HttpClientHttp2TransportTest, InterimHeadersAndEmptyDataCompleteSuccessfully) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);

  for (const auto mode :
       {LoopbackHttp2Transport::ResponseMode::InterimThenOk, LoopbackHttp2Transport::ResponseMode::EmptyData}) {
    HttpRequest req = MakeFinalizedHttp2Request(client);

    LoopbackHttp2Transport transport(config.http2, mode);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_TRUE(result);
    EXPECT_EQ(result->status(), 200);
    EXPECT_TRUE(result->bodyInMemory().empty());
    EXPECT_TRUE(requestSent);
  }
}

TEST(HttpClientHttp2TransportTest, MissingOrInvalidContentTypeDefaultsToOctetStream) {
  // HttpResponse only holds valid Content-Type values: an invalid one is ignored, as if the field were absent.
  for (const auto responseMode : {
           LoopbackHttp2Transport::ResponseMode::NoContentType,
           LoopbackHttp2Transport::ResponseMode::InvalidContentType,
       }) {
    HttpClientConfig config;
    config.withHttpVersion(HttpVersionMode::Http2);
    HttpClient client(config);
    HttpRequest req = MakeFinalizedHttp2Request(client);
    LoopbackHttp2Transport transport(config.http2, responseMode);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_TRUE(result);
    EXPECT_EQ(result->bodyInMemory(), "raw");
    EXPECT_FALSE(result->hasBodyCaptured());  // received in the response itself
    EXPECT_EQ(result->headerValueOrEmpty(http::ContentType), http::ContentTypeApplicationOctetStream);
  }
}

// The content-type and content-length of a response without content describe the content of another response (RFC
// 9110 §8.6): they are kept as received, unless invalid.
TEST(HttpClientHttp2TransportTest, BodylessResponseKeepsItsContentTypeAndLength) {
  using ResponseMode = LoopbackHttp2Transport::ResponseMode;
  for (const ResponseMode responseMode : {
           ResponseMode::NotModifiedWithBodyHeaders,
           ResponseMode::NotModifiedWithInvalidBodyHeaders,
           ResponseMode::NotModifiedWithNegativeLength,
       }) {
    const bool valid = responseMode == ResponseMode::NotModifiedWithBodyHeaders;
    HttpClientConfig config;
    config.withHttpVersion(HttpVersionMode::Http2);
    HttpClient client(config);
    HttpRequest req = MakeFinalizedHttp2Request(client);
    LoopbackHttp2Transport transport(config.http2, responseMode);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_TRUE(result) << static_cast<int>(responseMode);
    EXPECT_EQ(result->status(), http::StatusCodeNotModified);
    EXPECT_FALSE(result->hasBody());
    EXPECT_EQ(result->headerValue(http::ContentType),
              valid ? std::optional<std::string_view>("text/html") : std::nullopt);
    EXPECT_EQ(result->headerValue(http::ContentLength), valid ? std::optional<std::string_view>("42") : std::nullopt);
  }
}

TEST(HttpClientHttp2TransportTest, EarlyResponseResetsUnfinishedUpload) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);
  auto req = client.makeRequest(http::Method::POST, "http://example.test/upload");
  req.body(std::string(1UL << 20U, 'x'), "application/octet-stream");
  LoopbackHttp2Transport transport(config.http2, LoopbackHttp2Transport::ResponseMode::EarlyResponse);
  internal::ClientConnection connection(config);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_TRUE(result);
  EXPECT_EQ(result->status(), 200);
  EXPECT_TRUE(transport.sawReset());
  EXPECT_GT(transport.bytesWritten(), 0U);
}

// A server may answer before the whole request is uploaded, then stop the upload with RST_STREAM(NO_ERROR): the
// complete response stands (RFC 9113 §8.1). A NO_ERROR reset of an incomplete response still fails the exchange.
TEST(HttpClientHttp2TransportTest, NoErrorResetAfterCompleteResponseKeepsIt) {
  for (const auto mode : {
           LoopbackHttp2Transport::ResponseMode::EarlyResponseThenNoErrorReset,
           LoopbackHttp2Transport::ResponseMode::ResetNoErrorBeforeResponseEnd,
       }) {
    HttpClientConfig config;
    config.withHttpVersion(HttpVersionMode::Http2);
    HttpClient client(config);
    auto req = client.makeRequest(http::Method::POST, "http://example.test/upload");
    req.body(std::string(1UL << 20U, 'x'), "application/octet-stream");
    LoopbackHttp2Transport transport(config.http2, mode);
    internal::ClientConnection connection(config);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    if (mode == LoopbackHttp2Transport::ResponseMode::EarlyResponseThenNoErrorReset) {
      ASSERT_TRUE(result);
      EXPECT_EQ(result->status(), 200);
    } else {
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
    }
    EXPECT_TRUE(connection.keepAlive());
  }
}

TEST(HttpClientHttp2TransportTest, PooledReuseDrainsPingAndRejectsGoAway) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  HttpClient client(config);

  for (const bool queueGoAway : {false, true}) {
    HttpRequest req = MakeFinalizedHttp2Request(client);
    LoopbackHttp2Transport backend(config.http2, LoopbackHttp2Transport::ResponseMode::EmptyData);
    internal::ClientConnection connection(config);
    bool requestSent = false;
    auto result = connection.exchange(client, backend, kInvalidHandle, req, SteadyClock::now(), requestSent);
    ASSERT_TRUE(result);
    ASSERT_TRUE(connection.keepAlive());

    if (queueGoAway) {
      backend.queueGoAway();
    } else {
      backend.queuePing();
    }

    NativeHandle localFd = kInvalidHandle;
    NativeHandle peerFd = kInvalidHandle;
#ifdef AERONET_WINDOWS
    CreateLocalSocketPair(localFd, peerFd);
#else
    NativeHandle socketFds[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, socketFds), 0);
    localFd = socketFds[0];
    peerFd = socketFds[1];
#endif
    BaseFd local(localFd);
    BaseFd peer(peerFd);
    Transport transport = Transport::Borrow(backend);

    EXPECT_EQ(connection.prepareForReuse(transport, local.fd()), !queueGoAway);
    EXPECT_FALSE(backend.hasPendingReadData());
  }
}

#ifdef AERONET_POSIX

namespace {

// Connection whose exchange on stream 1 failed with a response larger than maxResponseBytes, which resets the stream.
// The rest of the response, sent by the server before it received the RST_STREAM, is drained by a first reuse check.
internal::ClientConnection MakeConnectionWithResetStream(HttpClient& client, const HttpClientConfig& config,
                                                         NativeHandle fd) {
  HttpRequest req = MakeFinalizedHttp2Request(client);
  LoopbackHttp2Transport backend(config.http2, LoopbackHttp2Transport::ResponseMode::LargeBody);
  internal::ClientConnection connection(config);
  bool requestSent = false;
  const auto result = connection.exchange(client, backend, kInvalidHandle, req, SteadyClock::now(), requestSent);
  EXPECT_EQ(result ? HttpClientErrc::noError : result.error(), HttpClientErrc::responseTooLarge);
  EXPECT_TRUE(backend.sawReset());
  EXPECT_TRUE(connection.keepAlive());
  backend.queuePing();  // the server is idle once its output is read
  Transport transport = Transport::Borrow(backend);
  EXPECT_TRUE(connection.prepareForReuse(transport, fd));
  return connection;
}

}  // namespace

// The DATA the server sent on the stream reset by the last exchange, before it received the RST_STREAM, may still be
// arriving when the connection is reused. A partial frame leaves the connection usable, its end being processed later,
// unless it may be the beginning of a GOAWAY. The bytes arriving while the input is drained are drained too, and the
// close of the connection after them refuses the reuse. (A socketpair delivers the sent bytes at once.)
TEST(HttpClientHttp2TransportTest, PooledReuseDrainsFramesStillArrivingOnResetStream) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http2);
  config.maxResponseBytes = 10000;  // below the size of the LargeBody response
  HttpClient client(config);

  static constexpr std::byte kPayload[4096]{};
  RawBytes dataFrame;
  http2::WriteFrame(dataFrame, http2::FrameType::Data, 0, 1, sizeof(kPayload));
  dataFrame.append(std::span<const std::byte>(kPayload));
  RawBytes goAwayFrame;
  http2::WriteGoAwayFrame(goAwayFrame, 1, http2::ErrorCode::NoError, http2::ErrorMsg::NoError);
  const std::span<const std::byte> data(dataFrame.data(), dataFrame.size());
  const std::span<const std::byte> goAway(goAwayFrame.data(), goAwayFrame.size());

  // One read in two finds nothing yet, the next one finds the following bytes.
  const test::FaultPolicy trickle{.maxBytesPerRead = 1000, .eagainAfterEveryNReads = 2};
  struct Case {
    std::span<const std::byte> sent;  // what the server sent since the last exchange
    test::FaultPolicy readPolicy;
    bool peerClosed;
    bool reusable;
  };
  for (const Case& testCase : {
           Case{data.first(100), test::FaultPolicy(), false, true},
           Case{
               data.first(http2::FrameHeader::kSize - 1),
               test::FaultPolicy(),
               false,
               false,
           },  // may be the beginning of a GOAWAY
           Case{goAway.first(http2::FrameHeader::kSize + 2), test::FaultPolicy(), false, false},
           Case{data, trickle, false, true},
           Case{data, trickle, true, false},
       }) {
    NativeHandle socketFds[2]{kInvalidHandle, kInvalidHandle};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, socketFds), 0);
    BaseFd local(socketFds[0]);
    BaseFd peer(socketFds[1]);
    ASSERT_TRUE(SetNonBlocking(local.fd()));
    internal::ClientConnection connection = MakeConnectionWithResetStream(client, config, local.fd());

    ASSERT_EQ(SafeSend(peer.fd(), testCase.sent.data(), testCase.sent.size()),
              static_cast<int64_t>(testCase.sent.size()));
    if (testCase.peerClosed) {
      peer.close();
    }
    test::FaultInjectingTransport backend(Transport(local.fd()), testCase.readPolicy);
    Transport transport = Transport::Borrow(backend);
    EXPECT_EQ(connection.prepareForReuse(transport, local.fd()), testCase.reusable);

    if (testCase.reusable && testCase.sent.size() < data.size()) {
      // The end of the DATA frame arrives: the completed frame is ignored, like any frame of the reset stream.
      const auto rest = data.subspan(testCase.sent.size());
      ASSERT_EQ(SafeSend(peer.fd(), rest.data(), rest.size()), static_cast<int64_t>(rest.size()));
      EXPECT_TRUE(connection.prepareForReuse(transport, local.fd()));
    }
  }
}

#endif  // AERONET_POSIX

TEST(HttpClientHttp2E2ETest, PriorKnowledgeSimpleGet) {
  HttpClient client = MakeHttp2Client();
  auto resp = client.get(Url("/hello")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
  EXPECT_TRUE(lastSeenHttp2.load(std::memory_order_relaxed));
}

// Repeated Set-Cookie fields stay separate lines, as over HTTP/1.1: commas cannot join them.
TEST(HttpClientHttp2E2ETest, RepeatedSetCookieFieldsStaySeparate) {
  HttpClient client = MakeHttp2Client();
  auto resp = client.get(Url("/set-cookies")).value();
  EXPECT_TRUE(lastSeenHttp2.load());
  vector<std::string_view> setCookies;
  for (const auto& [name, value] : resp.headers()) {
    if (name == http::SetCookie) {
      setCookies.push_back(value);
    }
  }
  std::ranges::sort(setCookies);
  ASSERT_EQ(setCookies.size(), 2U);
  EXPECT_EQ(setCookies[0], "a=1; Expires=Wed, 09 Jun 2027 10:18:14 GMT");
  EXPECT_EQ(setCookies[1], "b=2");
}

TEST(HttpClientHttp2E2ETest, AutoModeStaysHttp11OnCleartext) {
  HttpClient client;  // default HttpVersionMode::Auto
  auto resp = client.get(Url("/hello")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
  EXPECT_FALSE(lastSeenHttp2.load(std::memory_order_relaxed));
}

TEST(HttpClientHttp2E2ETest, Http11ModeStillWorks) {
  HttpClient client(HttpClientConfig{}.withHttpVersion(HttpVersionMode::Http1_1));
  auto resp = client.get(Url("/hello")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_FALSE(lastSeenHttp2.load(std::memory_order_relaxed));
}

TEST(HttpClientHttp2E2ETest, NotFoundIsAResponseNotAnError) {
  HttpClient client = MakeHttp2Client();
  // No route matches, so observe() never runs: only the status is asserted.
  auto resp = client.get(Url("/does-not-exist")).value();
  EXPECT_EQ(resp.status(), 404);
}

TEST(HttpClientHttp2E2ETest, PostEchoSmallBody) {
  HttpClient client = MakeHttp2Client();
  auto resp = client.post(Url("/echo"), "ping", "text/plain").value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "ping");
}

// Over HTTP/2, the body of a request with 'Expect: 100-continue' is sent without waiting for 100 (Continue), which RFC
// 9110 §10.1.1 allows: the interim response of the server is skipped.
TEST(HttpClientHttp2E2ETest, PostWithExpectContinueSendsTheBodyRightAway) {
  HttpClientConfig cfg;
  cfg.httpVersion = HttpVersionMode::Http2;
  cfg.expectContinueTimeout = std::chrono::seconds{20};
  HttpClient client(cfg);
  auto req = client.makeRequest(http::Method::POST, Url("/echo"));
  req.headerAddLine(http::Expect, http::h100_continue).body("ping", "text/plain");
  const auto start = std::chrono::steady_clock::now();
  auto resp = client.request(std::move(req)).value();
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds{10});
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "ping");
}

TEST(HttpClientHttp2E2ETest, PostEchoLargeBodyExercisesSendFlowControl) {
  // 1 MiB upload: far beyond the default 65535-byte stream window, so the engine must repeatedly stall
  // on flow control and resume on the server's WINDOW_UPDATEs.
  const std::string payload = MakeLargeBody();
  HttpClient client = MakeHttp2Client();
  auto resp = client.post(Url("/echo"), payload, "application/octet-stream").value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), payload);
}

// A server window below 65535 applies once the client has acknowledged the SETTINGS: until then, the server only grants
// credit up to it, below the bytes the client already sent with the default window. The upload, stalled on flow
// control, must send the SETTINGS ACK it owes, else it waits until the server closes the connection with
// SETTINGS_TIMEOUT.
TEST(HttpClientHttp2E2ETest, UploadStalledOnFlowControlAcknowledgesTheSettings) {
  test::TestServer smallWindowServer(HttpServerConfig{}
                                         .withPort(0)
                                         .withPollInterval(std::chrono::milliseconds{5})
                                         .withHttp2(Http2Config{}.withInitialWindowSize(16384)));
  smallWindowServer.router().setPath(http::Method::POST, "/echo", [](const HttpRequestView& req) {
    return req.makeResponse(http::StatusCodeOK, req.body(), "application/octet-stream");
  });

  const std::string payload = MakeLargeBody();
  HttpClient client = MakeHttp2Client();
  auto result = client.post("http://127.0.0.1:" + std::to_string(smallWindowServer.port()) + "/echo", payload,
                            "application/octet-stream");
  ASSERT_TRUE(result.has_value()) << "exchange failed with error " << static_cast<int>(result.error());
  EXPECT_EQ(result->status(), 200);
  EXPECT_EQ(result->bodyInMemory(), payload);
}

// --- Request file bodies ---------------------------------------------------
// Over HTTP/2 a file body cannot be sent with sendfile(2): the payload must be split into DATA frames
// (flow control + max frame size), so the engine reads the file in bounded chunks and frames them,
// exactly like the server reads file responses. The server echoes back the exact file bytes.

TEST(HttpClientHttp2E2ETest, PostFileBodySmall) {
  static constexpr std::string_view kPayload = "small-http2-file-body";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClient client = MakeHttp2Client();
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/test");
  auto resp = client.request(std::move(req)).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), kPayload);
  EXPECT_TRUE(lastSeenHttp2.load(std::memory_order_relaxed));
}

// A 1 MiB file body forces many DATA frames across several flow-control windows and multiple file reads
// (the per-flush cap is 64 KiB): the engine must stall on flow control, resume on WINDOW_UPDATEs, and
// reassemble the file intact on the server.
TEST(HttpClientHttp2E2ETest, PostFileBodyLargeExercisesSendFlowControl) {
  const std::string payload = MakeLargeBody();
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClient client = MakeHttp2Client();
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
  auto resp = client.request(std::move(req)).value();
  EXPECT_EQ(resp.status(), 200);
  ASSERT_EQ(resp.bodyInMemory().size(), payload.size());
  EXPECT_EQ(resp.bodyInMemory(), payload);
}

// An empty file body frames as END_STREAM on the HEADERS block (no DATA frame), Content-Length: 0.
TEST(HttpClientHttp2E2ETest, PostEmptyFileBody) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string_view{});
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);
  ASSERT_EQ(file.size(), 0U);

  HttpClient client = MakeHttp2Client();
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/test");
  auto resp = client.request(std::move(req)).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(resp.bodyInMemory().empty());
}

// A file body restricted to a [offset, offset+length) sub-range uploads only that slice.
TEST(HttpClientHttp2E2ETest, PostFileBodyWithOffsetAndLength) {
  const std::string payload = MakeLargeBody();  // 1 MiB, position-dependent
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  constexpr std::size_t kOffset = 1000;
  constexpr std::size_t kLength = 200UL * 1024;  // spans several DATA frames
  HttpClient client = MakeHttp2Client();
  auto req =
      client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), kOffset, kLength, "application/test");
  auto resp = client.request(std::move(req)).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), std::string_view(payload).substr(kOffset, kLength));
}

// The HTTP/2 file-body loop must abort when the file cannot be fully read: truncating the file after the
// request is built makes the first readAt() hit EOF before the declared body length. The scripted
// transport accepts the preface + HEADERS write; the read-error is hit before any response is read.
TEST(HttpClientHttp2E2ETest, PostFileBodyReadErrorFailsExchange) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, MakeLargeBody());
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClient client = MakeHttp2Client();
  auto req = client.makeRequest(http::Method::POST, "http://example.test/upload")
                 .file(std::move(file), "application/octet-stream");
  // Truncate under us: the open fd now reads 0 bytes though the body length was 1 MiB.
  std::filesystem::resize_file(tmp.filePath(), 0);

  // CloseOnRead accepts all writes (preface + HEADERS) and never feeds a response; the exchange fails at
  // the first file read, before any transport read.
  ScriptedHttp2Transport transport(ScriptedHttp2Transport::Action::CloseOnRead);
  internal::ClientConnection connection(client.config());
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req,
                                    SteadyClock::now() + std::chrono::seconds{1}, requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::writeError);
  EXPECT_FALSE(connection.closedUnanswered());  // not the server's doing: the request is not sent again
}

// A file that cannot be read fails the request once: it is not sent again on the other pooled connections, which would
// all be closed.
TEST(HttpClientHttp2E2ETest, FileBodyReadErrorIsNotRetriedOnPooledConnections) {
  HttpClient client = MakeHttp2Client();
  EXPECT_EQ(client.get(Url("/hello")).value().bodyInMemory(), "world");  // pools a connection

  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, MakeLargeBody());
  auto req = client.makeRequest(http::Method::PUT, Url("/echo"));
  req.file(File(tmp.filePath().string()), "application/octet-stream");
  std::filesystem::resize_file(tmp.filePath(), 0);

  test::LogCapture capture;
  const auto result = client.request(std::move(req));
  const std::string logs = capture.take();

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::writeError);
  if constexpr (test::LogCapture::kCapturesLogs) {
    static constexpr std::string_view kError = "reading request file body";
    const std::size_t pos = logs.find(kError);
    ASSERT_NE(pos, std::string::npos) << logs;
    EXPECT_EQ(logs.find(kError, pos + 1), std::string::npos) << logs;
  }
}

// A file truncated in the middle of a DATA frame makes readAt() return fewer bytes than the frame header (already
// written) declares: the exchange must fail before flushing that frame, whose payload would otherwise carry stale
// output buffer bytes. Covers a short read in the first batch of frames, before anything is sent, and one after full
// batches went out.
TEST(HttpClientHttp2E2ETest, PostFileBodyShortReadFailsWithoutSendingStaleBytes) {
  static constexpr std::size_t kFrameSize = 16384;
  static constexpr std::size_t kBatchSize = 4 * kFrameSize;
  const std::string payload = MakeLargeBody();
  const std::string windows = ServerWindows(1U << 20U);

  struct Case {
    std::size_t truncatedSize;
    std::size_t expectedDataBytes;  // full batches of DATA frames flushed before the short read
  };
  for (const Case testCase : {
           Case{100, 0},
           Case{kFrameSize + 100, 0},
           Case{kBatchSize + kFrameSize + 1, kBatchSize},
           Case{(3 * kBatchSize) - 1, 2 * kBatchSize},
       }) {
    SCOPED_TRACE(testCase.truncatedSize);
    test::ScopedTempDir tmpDir;
    test::ScopedTempFile tmp(tmpDir, payload);
    File file(tmp.filePath().string());
    ASSERT_TRUE(file);

    HttpClient client = MakeHttp2Client();
    auto req = client.makeRequest(http::Method::POST, "http://example.test/upload")
                   .file(std::move(file), "application/octet-stream");
    std::filesystem::resize_file(tmp.filePath(), testCase.truncatedSize);

    ByteStreamTransport transport({});
    internal::ClientConnection connection(client.config(), windows);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req,
                                      SteadyClock::now() + std::chrono::seconds{1}, requestSent);

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), HttpClientErrc::writeError);
    EXPECT_TRUE(requestSent);  // never sent again: the file would fail the same way
    EXPECT_FALSE(connection.keepAlive());
    EXPECT_FALSE(connection.closedUnanswered());
    // Only file bytes went out, in full frames.
    const std::string dataPayload =
        transport.written().empty() ? std::string{} : ClientDataPayload(transport.written(), 1);
    EXPECT_EQ(dataPayload.size(), testCase.expectedDataBytes);
    EXPECT_TRUE(std::string_view(payload).starts_with(dataPayload));
  }
}

TEST(HttpClientHttp2E2ETest, LargeResponseBodyReassembledAcrossDataFrames) {
  // Decompression off => no Accept-Encoding => the server must ship the raw 1 MiB: it exceeds the
  // client's 65535-byte initial stream window, so the server defers behind flow control and resumes on
  // the client's automatic WINDOW_UPDATEs.
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2).withDecompression(false);
  HttpClient client(cfg);
  const std::string expected = MakeLargeBody();
  auto first = client.get(Url("/big")).value();
  EXPECT_EQ(first.status(), 200);
  EXPECT_EQ(first.bodyInMemory(), expected);
  EXPECT_FALSE(first.hasBodyCaptured());  // its content-length is known: received in the response itself
  const char* const firstAllocation = first.bodyInMemory().data();

  auto smallResponse = client.get(Url("/hello")).value();
  EXPECT_EQ(smallResponse.bodyInMemory(), "world");
  EXPECT_FALSE(smallResponse.hasBodyCaptured());
  EXPECT_EQ(first.bodyInMemory(), expected);

  auto second = client.get(Url("/big")).value();
  EXPECT_EQ(second.bodyInMemory(), expected);
  EXPECT_NE(second.bodyInMemory().data(), firstAllocation);
  EXPECT_EQ(first.bodyInMemory(), expected);
}

TEST(HttpClientHttp2E2ETest, SlowHandlerLargeResponseSurvivesKeepAliveSweep) {
  // Regression: a synchronous handler slower than keepAliveTimeout left the connection's keep-alive
  // deadline already expired by the time its response was produced, so the next maintenance sweep closed
  // the connection as if it had been idle - while the 1 MiB body was still on its way out (HTTP/2 parks
  // whatever exceeds the peer's window). The client then saw a truncated body / reset connection instead
  // of the 200 the handler returned.
  // The handler must outlive keepAliveTimeout, but keepAliveTimeout must stay comfortable enough that the
  // 1 MiB transfer itself is never mistaken for an idle connection on a loaded CI machine.
  static constexpr auto keepAliveTimeout = std::chrono::milliseconds{500};
  test::TestServer slowServer(HttpServerConfig{}
                                  .withPort(0)
                                  .withKeepAliveTimeout(keepAliveTimeout)
                                  .withPollInterval(std::chrono::milliseconds{5}));
  slowServer.router().setPath(http::Method::GET, "/slow-big", [](const HttpRequestView& req) {
    std::this_thread::sleep_for(keepAliveTimeout * 3 / 2);
    return req.makeResponse(http::StatusCodeOK, MakeLargeBody(), "application/octet-stream");
  });

  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2).withDecompression(false);
  HttpClient client(cfg);
  auto result = client.get("http://127.0.0.1:" + std::to_string(slowServer.port()) + "/slow-big");
  ASSERT_TRUE(result.has_value()) << "exchange failed with error " << static_cast<int>(result.error());
  EXPECT_EQ(result->status(), 200);
  EXPECT_EQ(result->bodyInMemory(), MakeLargeBody());
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(HttpClientHttp2E2ETest, DeferWorkHandlerResumesOverPriorKnowledgeH2c) {
  // Regression: a connection switched to HTTP/2 by the prior-knowledge preface was not flagged as HTTP/2 (only ALPN
  // "h2" was), so the event loop never handed deferWork() completions to the HTTP/2 handler and the suspended
  // coroutine was never resumed: the stream hung until the client gave up.
  test::TestServer asyncServer(HttpServerConfig{}.withPort(0).withPollInterval(std::chrono::milliseconds{5}));
  asyncServer.router().setPath(http::Method::GET, "/deferred", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const int value = co_await req.deferWork([] { return 42; });
    co_return req.makeResponse(http::StatusCodeOK, std::to_string(value), "text/plain");
  });

  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2);
  cfg.requestTimeout = std::chrono::seconds{5};
  HttpClient client(cfg);
  auto result = client.get("http://127.0.0.1:" + std::to_string(asyncServer.port()) + "/deferred");
  ASSERT_TRUE(result.has_value()) << "exchange failed with error " << static_cast<int>(result.error());
  EXPECT_EQ(result->status(), 200);
  EXPECT_EQ(result->bodyInMemory(), "42");
}
#endif

TEST(HttpClientHttp2E2ETest, TransparentResponseDecompression) {
  // Default client: Accept-Encoding advertised, the (highly repetitive) 1 MiB body is compressed by the
  // server and transparently decoded by the client, dropping the Content-Encoding header.
  HttpClient client = MakeHttp2Client();
  auto resp = client.get(Url("/big")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), MakeLargeBody());
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
  if (test::SupportedEncodings().empty()) {
    EXPECT_FALSE(resp.hasBodyCaptured());  // sent as is, received in the response itself
    EXPECT_FALSE(resp.headerValue(http::OriginalEncodingHeaderName));
  } else {
    EXPECT_TRUE(resp.hasBodyCaptured());  // the decoded body, transferred
    // The coding chosen by the server, and the size of the body it sent.
    EXPECT_FALSE(resp.headerValueOrEmpty(http::OriginalEncodingHeaderName).empty());
    EXPECT_FALSE(resp.headerValueOrEmpty(http::OriginalEncodedLengthHeaderName).empty());
  }
}

TEST(HttpClientHttp2E2ETest, UpperCaseCodingIsDecoded) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  const Encoding enc = test::SupportedEncodings().front();
  const std::string encodedLength = std::to_string(test::Compress(enc, MakeLargeBody()).size());
  HttpClient client = MakeHttp2Client();
  auto resp = client.get(Url("/upper-case-coding")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), MakeLargeBody());
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
  // The coding as stored by the client: lower-cased.
  EXPECT_EQ(resp.headerValueOrEmpty(http::OriginalEncodingHeaderName), GetEncodingStr(enc));
  EXPECT_EQ(resp.headerValueOrEmpty(http::OriginalEncodedLengthHeaderName), encodedLength);

  // Streamed to a sink, the body is decoded as it arrives, its content-length giving the coded size in the head.
  test::CollectingBodySink sink;
  auto result = client.get(Url("/upper-case-coding"), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_TRUE(sink.contentEncoding.empty());
  EXPECT_TRUE(sink.body == MakeLargeBody());
  EXPECT_EQ(sink.originalEncoding, GetEncodingStr(enc));
  EXPECT_EQ(sink.originalEncodedLength, encodedLength);
  EXPECT_EQ(result->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName), encodedLength);

  // Without decompression, the coding is kept, lower-cased.
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2).withDecompression(false);
  HttpClient rawClient(cfg);
  auto raw = rawClient.get(Url("/upper-case-coding")).value();
  EXPECT_EQ(raw.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
  EXPECT_FALSE(raw.headerValue(http::OriginalEncodingHeaderName));
  EXPECT_FALSE(raw.headerValue(http::OriginalEncodedLengthHeaderName));
}

// Only the final response of a redirect tells how its body was received: the coded body of the followed redirect is
// decoded and discarded, buffered or not.
TEST(HttpClientHttp2E2ETest, RedirectToACodedResponseTellsTheFinalCoding) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  const Encoding enc = test::SupportedEncodings().front();
  const std::string encodedLength = std::to_string(test::Compress(enc, MakeLargeBody()).size());
  HttpClient client = MakeHttp2Client();
  for (const bool toSink : {false, true}) {
    test::CollectingBodySink sink;
    auto result = toSink ? client.get(Url("/coded-redirect"), sink) : client.get(Url("/coded-redirect"));
    ASSERT_TRUE(result) << toSink << ' ' << ErrcToStr(result.error());
    EXPECT_EQ(result->status(), http::StatusCodeOK) << toSink;
    int nbOriginalEncodingLines = 0;
    int nbOriginalEncodedLengthLines = 0;
    for (const http::HeaderView header : result->headers()) {
      nbOriginalEncodingLines += static_cast<int>(header.name == http::OriginalEncodingHeaderName);
      nbOriginalEncodedLengthLines += static_cast<int>(header.name == http::OriginalEncodedLengthHeaderName);
    }
    EXPECT_EQ(nbOriginalEncodingLines, 1) << toSink;
    EXPECT_EQ(nbOriginalEncodedLengthLines, 1) << toSink;
    EXPECT_EQ(result->headerValueOrEmpty(http::OriginalEncodingHeaderName), GetEncodingStr(enc)) << toSink;
    EXPECT_EQ(result->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName), encodedLength) << toSink;
    if (toSink) {
      EXPECT_EQ(sink.headCalls, 1U);
      EXPECT_TRUE(sink.body == MakeLargeBody());
    } else {
      EXPECT_TRUE(result->bodyInMemory() == MakeLargeBody());
    }
  }
}

// Identity-only codings decode nothing: the body is installed from the receive buffer, never from the decompression
// scratch, even when the latter holds as many bytes of a previous response.
TEST(HttpClientHttp2E2ETest, IdentityCodingInstallsTheReceivedBody) {
  HttpClient client = MakeHttp2Client();
  auto resp = client.get(Url("/identity-coding")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), std::string(kCodedBodySize, 'i'));

  if (test::SupportedEncodings().empty()) {
    EXPECT_FALSE(resp.hasBodyCaptured());  // decompression is disabled: received in the response itself
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), http::identity);
    EXPECT_FALSE(resp.headerValue(http::OriginalEncodingHeaderName));
    return;
  }

  EXPECT_TRUE(resp.hasBodyCaptured());  // the receive buffer allocation, transferred
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
  EXPECT_EQ(resp.headerValueOrEmpty(http::OriginalEncodingHeaderName), http::identity);
  EXPECT_EQ(resp.headerValueOrEmpty(http::OriginalEncodedLengthHeaderName), std::to_string(kCodedBodySize));

  // A sink leaves its decoded body in the decompression scratch.
  test::CollectingBodySink sink;
  auto sinkResult = client.get(Url("/same-size-coded"), sink);
  ASSERT_TRUE(sinkResult) << ErrcToStr(sinkResult.error());
  EXPECT_EQ(sink.body, std::string(kCodedBodySize, 's'));

  resp = client.get(Url("/identity-coding")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), std::string(kCodedBodySize, 'i'));
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
}

TEST(HttpClientHttp2E2ETest, KeepAliveDisabledReconnectsPerRequest) {
  // Without keep-alive every exchange runs on a fresh connection: preface + SETTINGS each time, and the
  // engine (with its HPACK state) is dropped rather than pooled.
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2);
  cfg.keepAlive = false;
  HttpClient client(cfg);
  for (int reqIdx = 0; reqIdx < 3; ++reqIdx) {
    auto resp = client.get(Url("/hello")).value();
    ASSERT_EQ(resp.status(), 200);
    ASSERT_EQ(resp.bodyInMemory(), "world");
  }
  EXPECT_TRUE(lastSeenHttp2.load(std::memory_order_relaxed));
}

TEST(HttpClientHttp2E2ETest, ManySequentialRequestsOnOneConnection) {
  // Drives stream ids well past the closed-stream retention window (pruning), past the server's
  // SETTINGS_MAX_CONCURRENT_STREAMS default of 100 (all streams are sequential, so per-connection
  // active-stream accounting must drop back to zero after each exchange), and reuses the HPACK dynamic
  // tables across exchanges.
  HttpClient client = MakeHttp2Client();
  for (int reqIdx = 0; reqIdx < 150; ++reqIdx) {
    auto resp = client.get(Url("/hello")).value();
    ASSERT_EQ(resp.status(), 200);
    ASSERT_EQ(resp.bodyInMemory(), "world");
  }
}

TEST(HttpClientHttp2E2ETest, ReleaseUnusedMemoryKeepsPooledConnections) {
  HttpClient client = MakeHttp2Client();
  const std::string expected = MakeLargeBody();
  for (int idx = 0; idx < 3; ++idx) {
    EXPECT_TRUE(client.get(Url("/big")).value().bodyInMemory() == expected);
    client.releaseUnusedMemory();
    EXPECT_EQ(client.get(Url("/hello")).value().bodyInMemory(), "world");
  }
}

TEST(HttpClientHttp2E2ETest, RedirectFollowed) {
  HttpClient client = MakeHttp2Client();
  auto resp = client.get(Url("/redirect")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST(HttpClientHttp2E2ETest, SeeOtherRewritesToGetAndDropsBody) {
  HttpClient client = MakeHttp2Client();
  auto resp = client.post(Url("/see-other"), "discard-me", "text/plain").value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST(HttpClientHttp2E2ETest, HeadHasNoBody) {
  HttpClient client = MakeHttp2Client();
  auto resp = client.head(Url("/hello")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(resp.bodyInMemory().empty());
  // They describe the body of a GET (RFC 9110 §9.3.2).
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/plain");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "5");
}

// --- Response body sinks (HTTP/2) ---

TEST(HttpClientHttp2E2ETest, SinkStreamsLargeBodyBeyondMaxResponseBytes) {
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2).withDecompression(false);  // the server sends the 1 MiB uncompressed
  cfg.maxResponseBytes = 4096;
  HttpClient client(cfg);
  test::CollectingBodySink sink;
  auto result = client.get(Url("/big"), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_TRUE(result->bodyInMemory().empty());
  EXPECT_EQ(sink.headCalls, 1U);
  EXPECT_EQ(sink.contentType, "application/octet-stream");
  EXPECT_EQ(sink.bodySize, MakeLargeBody().size());  // its content-length
  EXPECT_TRUE(sink.body == MakeLargeBody());
  EXPECT_GT(sink.bodyCalls, 1U);

  // The connection stays usable for buffered requests.
  auto buffered = client.get(Url("/hello"));
  ASSERT_TRUE(buffered);
  EXPECT_EQ(buffered->bodyInMemory(), "world");
}

TEST(HttpClientHttp2E2ETest, SinkReceivesDecodedBody) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";  // /big is then sent as is, see SinkStreamsLargeBodyBeyondMaxResponseBytes
  }
  HttpClient client = MakeHttp2Client();  // the server compresses /big
  test::CollectingBodySink sink;
  auto result = client.get(Url("/big"), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_TRUE(sink.contentEncoding.empty());
  EXPECT_TRUE(result->headerValueOrEmpty(http::ContentEncoding).empty());
  EXPECT_EQ(sink.bodySize, ResponseBodyInfo::kUnknownSize);  // the content-length counts the coded bytes
  EXPECT_TRUE(sink.body == MakeLargeBody());
  // The coding chosen by the server, and the size of the body it sent, given to the sink and returned.
  EXPECT_FALSE(sink.originalEncoding.empty());
  EXPECT_EQ(result->headerValueOrEmpty(http::OriginalEncodingHeaderName), sink.originalEncoding);
  EXPECT_FALSE(result->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName).empty());
}

TEST(HttpClientHttp2E2ETest, SinkOnlySeesTheFinalResponseOfRedirects) {
  HttpClient client = MakeHttp2Client();
  test::CollectingBodySink sink;
  auto result = client.get(Url("/redirect-with-body"), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(sink.headCalls, 1U);
  EXPECT_EQ(sink.status, 200);
  EXPECT_EQ(sink.body, "world");

  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2);
  cfg.followRedirects = false;
  HttpClient noFollow(cfg);
  test::CollectingBodySink redirectSink;
  result = noFollow.get(Url("/redirect-with-body"), redirectSink);
  ASSERT_TRUE(result);
  EXPECT_EQ(redirectSink.status, http::StatusCodeFound);
  EXPECT_EQ(redirectSink.body, "moved to /hello");
  EXPECT_EQ(redirectSink.bodySize, redirectSink.body.size());
}

TEST(HttpClientHttp2E2ETest, SinkCanAbortTheTransfer) {
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2).withDecompression(false);
  HttpClient client(cfg);
  test::CollectingBodySink refuseHead;
  refuseHead.acceptHead = false;
  auto result = client.get(Url("/big"), refuseHead);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::aborted);
  EXPECT_EQ(refuseHead.bodyCalls, 0U);

  test::CollectingBodySink stopEarly;
  stopEarly.stopAfterBytes = 50000;
  result = client.get(Url("/big"), stopEarly);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::aborted);
  EXPECT_LT(stopEarly.body.size(), MakeLargeBody().size());

  auto after = client.get(Url("/hello"));
  ASSERT_TRUE(after);
  EXPECT_EQ(after->bodyInMemory(), "world");
}

namespace {

// HTTP/2 stream id of a GET /stream-id made by `client`.
std::string StreamIdOfNextRequest(HttpClient& client) {
  auto result = client.get(Url("/stream-id"));
  return result ? std::string(result->bodyInMemory()) : std::string(ErrcToStr(result.error()));
}

}  // namespace

// A transfer stopped by the sink only resets its stream: the next requests go on the same connection, whose stream
// ids keep increasing, and the DATA the server sent on the reset stream meanwhile is discarded without disturbing
// them (its connection-level flow-control credit is given back: large responses still flow).
TEST(HttpClientHttp2E2ETest, SinkAbortKeepsTheConnection) {
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2).withDecompression(false);
  HttpClient client(cfg);
  EXPECT_EQ(StreamIdOfNextRequest(client), "1");

  test::CollectingBodySink stopEarly;
  stopEarly.stopAfterBytes = 50000;
  auto result = client.get(Url("/big"), stopEarly);  // stream 3
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::aborted);
  EXPECT_EQ(StreamIdOfNextRequest(client), "5");

  for (int idx = 0; idx < 3; ++idx) {  // streams 7, 9, 11
    auto big = client.get(Url("/big"));
    ASSERT_TRUE(big) << idx << ' ' << ErrcToStr(big.error());
    EXPECT_TRUE(big->bodyInMemory() == MakeLargeBody()) << idx;
  }
  EXPECT_EQ(StreamIdOfNextRequest(client), "13");
}

// A sink refusing the head of a small response, received whole (HEADERS then DATA with END_STREAM, in the same read):
// once the transfer is aborted, the body is no longer counted, which is not reported as a body shorter than its
// content-length. The stream ended normally: the connection is kept.
TEST(HttpClientHttp2E2ETest, SinkRefusingAWholeResponseLogsNoError) {
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2).withDecompression(false);
  HttpClient client(cfg);
  EXPECT_EQ(StreamIdOfNextRequest(client), "1");

  test::CollectingBodySink refuseHead;
  refuseHead.acceptHead = false;
  test::LogCapture capture;
  auto result = client.get(Url("/hello"), refuseHead);  // stream 3
  const std::string logs = capture.take();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::aborted);
  EXPECT_EQ(refuseHead.headCalls, 1U);
  EXPECT_EQ(refuseHead.bodyCalls, 0U);
  EXPECT_FALSE(logs.contains("content-length")) << logs;

  EXPECT_EQ(StreamIdOfNextRequest(client), "5");
}

// A response larger than maxResponseBytes only fails its stream too.
TEST(HttpClientHttp2E2ETest, ResponseTooLargeKeepsTheConnection) {
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2).withDecompression(false);
  cfg.maxResponseBytes = 100000;
  HttpClient client(cfg);
  EXPECT_EQ(StreamIdOfNextRequest(client), "1");
  auto result = client.get(Url("/big"));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::responseTooLarge);
  EXPECT_EQ(StreamIdOfNextRequest(client), "5");
}

TEST(HttpClientHttp2E2ETest, SinkGetsHeadResponses) {
  HttpClient client = MakeHttp2Client();
  test::CollectingBodySink sink;
  auto result = client.request(client.makeRequest(http::Method::HEAD, Url("/hello")), sink);
  ASSERT_TRUE(result);
  EXPECT_EQ(sink.headCalls, 1U);
  EXPECT_EQ(sink.bodyCalls, 0U);
  EXPECT_EQ(sink.bodySize, 0U);
}

TEST(HttpClientHttp2E2ETest, RequestBodyCompression) {
  // Opt-in outbound compression: the engine rewrites content-length to the compressed size and appends
  // content-encoding; the server transparently decompresses and echoes the original payload back.
  const std::string payload = MakeLargeBody();
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2).withRequestCompression(true);
  cfg.requestCompression.codec.minBytes = 16;
  cfg.decompression.maxExpansionRatio = 1000000;
  HttpClient client(std::move(cfg));
  auto optResp = client.post(Url("/echo"), payload, "application/octet-stream");
  ASSERT_TRUE(optResp.has_value());
  auto resp = std::move(optResp.value());
  ASSERT_EQ(resp.status(), 200);
  ASSERT_EQ(resp.bodyInMemorySize(), payload.size());
  EXPECT_EQ(resp.bodyInMemory(), payload);
}

TEST(HttpClientHttp2E2ETest, UserFramingHeadersRespected) {
  // A user-supplied Host becomes the :authority value, explicit User-Agent / Accept-Encoding suppress
  // the injected ones, and connection-specific headers (forbidden in HTTP/2) are silently dropped.
  HttpClient client = MakeHttp2Client();
  auto req = client.makeRequest(http::Method::POST, Url("/echo"));
  req.header("host", "override-authority.test")
      .header("user-agent", "custom-agent/1.0")
      .header("accept-encoding", "identity")
      .header("connection", "close")
      .header("keep-alive", "timeout=5")
      .header("proxy-connection", "keep-alive")
      .body("payload", "text/plain");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "payload");
}

TEST(HttpClientHttp2E2ETest, DropBodyRedirectKeepsUserHeader) {
  // A 303 rewrites POST -> GET and drops the body: the body's Content-Type is dropped from the rewritten
  // header block, but an unrelated user header survives and reaches the redirect target.
  HttpClient client = MakeHttp2Client();
  auto req = client.makeRequest(http::Method::POST, Url("/see-other-headers"));
  req.header("x-custom-token", "kept-across-redirect").body("discard-me", "text/plain");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.headerValueOrEmpty("x-echoed"), "kept-across-redirect");
}

TEST(HttpClientHttp2E2ETest, ClientStreamBudgetLimitsConnectionReuse) {
  // With a 2-stream budget per connection the pooled connection is not reused for the 3rd request; the
  // client reconnects transparently and all requests succeed.
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2);
  cfg.http2.maxStreamsPerConnection = 2;
  HttpClient client(cfg);
  for (int reqIdx = 0; reqIdx < 3; ++reqIdx) {
    auto resp = client.get(Url("/hello")).value();
    ASSERT_EQ(resp.status(), 200);
    ASSERT_EQ(resp.bodyInMemory(), "world");
  }
}

TEST(HttpClientHttp2E2ETest, CustomHeadersRoundTrip) {
  HttpClient client = MakeHttp2Client();
  // Uppercase name on purpose: HTTP/2 requires lowercase field names on the wire, the engine lowers it.
  auto req = client.makeRequest(http::Method::GET, Url("/headers"));
  req.header("x-custom-token", "abc123");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.headerValueOrEmpty("x-echoed"), "abc123");
  EXPECT_EQ(resp.headerValueOrEmpty("x-server"), "aeronet");
}

TEST(HttpClientHttp2E2ETest, MaxResponseBytesEnforced) {
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2);
  // The cap applies to the received (wire) body: disable decompression so no Accept-Encoding is
  // advertised and the server cannot shrink the 1 MiB body below the cap by compressing it.
  cfg.withDecompression(false);
  cfg.maxResponseBytes = 1024;
  HttpClient client(cfg);
  auto res = client.get(Url("/big"));
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error(), HttpClientErrc::responseTooLarge);
}

TEST(HttpClientHttp2E2ETest, InvalidHttp2ConfigRejectedAtConstruction) {
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2);
  cfg.http2.maxFrameSize = 1;  // below the RFC 9113 minimum of 16384
  EXPECT_THROW(HttpClient{cfg}, std::invalid_argument);
}

// --- Request trailers (RFC 9113 §8.1) --------------------------------------
// Over HTTP/2 trailers ride in a trailing HEADERS block that carries END_STREAM (no chunked reframing as
// in HTTP/1.1). END_STREAM is withheld from the initial HEADERS / final DATA frame and delivered on the
// trailing block; the server surfaces the decoded fields through req.trailers().

TEST(HttpClientHttp2E2ETest, SendsSingleRequestTrailer) {
  HttpClient client = MakeHttp2Client();
  auto req = client.makeRequest(http::Method::POST, Url("/trailer-echo"));
  req.body("payload-data", "text/plain").trailerAddLine("x-checksum", "abc123");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "payload-data");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-checksum"), "abc123");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-trailer-count"), "1");
  EXPECT_TRUE(lastSeenHttp2.load(std::memory_order_relaxed));
}

TEST(HttpClientHttp2E2ETest, SendsMultipleRequestTrailers) {
  HttpClient client = MakeHttp2Client();
  auto req = client.makeRequest(http::Method::PUT, Url("/trailer-echo"));
  req.body("second-payload", "text/plain")
      .trailerAddLine("x-checksum", "deadbeef")
      .trailerAddLine("x-signature", "sig-42");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "second-payload");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-checksum"), "deadbeef");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-signature"), "sig-42");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-trailer-count"), "2");
}

// A trailer with an empty value is still transmitted (present with an empty value, distinct from absent).
TEST(HttpClientHttp2E2ETest, TrailerWithEmptyValue) {
  HttpClient client = MakeHttp2Client();
  auto req = client.makeRequest(http::Method::POST, Url("/trailer-echo"));
  req.body("body", "text/plain").trailerAddLine("x-checksum", "");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.headerValueOrEmpty("echo-trailer-count"), "1");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-checksum"), "");
}

// A 1 MiB body forces many DATA frames across several flow-control windows; END_STREAM must be withheld
// from every DATA frame and delivered only on the trailing HEADERS block after the whole body is shipped.
TEST(HttpClientHttp2E2ETest, LargeBodyThenTrailers) {
  const std::string payload = MakeLargeBody();
  HttpClient client = MakeHttp2Client();
  auto req = client.makeRequest(http::Method::POST, Url("/trailer-echo"));
  req.body(payload, "application/octet-stream").trailerAddLine("x-checksum", "big-crc");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), payload);
  EXPECT_EQ(resp.headerValueOrEmpty("echo-checksum"), "big-crc");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-trailer-count"), "1");
}

// The trailered request must leave the pooled connection reusable: a plain, trailerless request right
// after a trailered one (same client) must frame and parse cleanly, and must not inherit stale trailers.
TEST(HttpClientHttp2E2ETest, ReusableAfterTraileredRequest) {
  HttpClient client = MakeHttp2Client();
  auto first = client.makeRequest(http::Method::POST, Url("/trailer-echo"));
  first.body("with-trailer", "text/plain").trailerAddLine("x-checksum", "c1");
  auto r1 = client.request(first).value();
  EXPECT_EQ(r1.status(), 200);
  EXPECT_EQ(r1.headerValueOrEmpty("echo-checksum"), "c1");

  // A second, trailerless request frames as a normal END_STREAM-on-DATA body and carries no trailers.
  auto r2 = client.post(Url("/trailer-echo"), "no-trailer", "text/plain").value();
  EXPECT_EQ(r2.status(), 200);
  EXPECT_EQ(r2.bodyInMemory(), "no-trailer");
  EXPECT_EQ(r2.headerValueOrEmpty("echo-trailer-count"), "0");
}

// A 303 turns the request into a GET without its body and its trailers.
TEST(HttpClientHttp2E2ETest, SeeOtherDropsTheTrailers) {
  HttpClient client = MakeHttp2Client();
  auto req = client.makeRequest(http::Method::POST, Url("/see-other-trailer-echo"));
  req.body("discard-me", "text/plain").trailerAddLine("x-checksum", "abc123");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(resp.bodyInMemory().empty());
  EXPECT_EQ(resp.headerValueOrEmpty("echo-trailer-count"), "0");
}

TEST(HttpClientHttp2E2ETest, ServerGoAwayAfterStreamBudgetReconnects) {
  // The server GOAWAYs the connection after one stream: the client observes it (during the first
  // exchange or on the pooled-connection vetting), drops the connection and reconnects transparently.

  auto routerUpdateProxy = ts.resetRouterAndGet();
  routerUpdateProxy.setPath(http::Method::GET, "/hello", [](const HttpRequestView&) {
    return HttpResponse(http::StatusCodeOK, "world", "text/plain");
  });

  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.http2.maxStreamsPerConnection = 1; });

  HttpClient client = MakeHttp2Client();
  for (int reqIdx = 0; reqIdx < 3; ++reqIdx) {
    auto resp = client.get(Url("/hello")).value();
    ASSERT_EQ(resp.status(), 200);
    ASSERT_EQ(resp.bodyInMemory(), "world");
  }
}

namespace {

// How a raw HTTP/2 server replies to a request (see ServeHttp2()).
enum class Http2Reply : uint8_t {
  Echo,           // a 200 response whose body is the one of the request
  RefusedStream,  // RST_STREAM(REFUSED_STREAM)
  GoAway,         // a GOAWAY naming the stream before it as the last one
};

// Sends all of 'bytes' on the blocking socket 'fd' of a raw server, unless it fails.
void SendAll(NativeHandle fd, std::span<const std::byte> bytes) {
  for (std::size_t offset = 0; offset < bytes.size();) {
    const int64_t nbSent = SafeSend(fd, bytes.data() + offset, bytes.size() - offset);
    if (nbSent <= 0) {
      return;
    }
    offset += static_cast<std::size_t>(nbSent);
  }
}

// Serves the h2c connection 'fd' of a raw server: replies to its requests in order with 'replies' (Echo after the last
// one), counting the echoed ones in 'nbEchoed'. Reads until the client closes the connection, like the lingering close
// of a server: closing it with unread input would reset it, the client then possibly losing the GOAWAY.
void ServeHttp2(NativeHandle fd, std::span<const Http2Reply> replies, std::atomic<int>& nbEchoed) {
  http2::Http2Connection server(Http2Config{}, /*isServer=*/true);
  http2::RecordingEventSink sink(server);
  std::string body;
  uint32_t endedStreamId = 0;
  sink.onHeadersDecodedFn = [&endedStreamId](uint32_t streamId, const SvToSvMap&, bool endStream) {
    if (endStream) {
      endedStreamId = streamId;
    }
  };
  sink.onDataFn = [&body, &endedStreamId](uint32_t streamId, std::span<const std::byte> data, bool endStream) {
    body.append(reinterpret_cast<const char*>(data.data()), data.size());
    if (endStream) {
      endedStreamId = streamId;
    }
  };
  const auto sendPendingOutput = [&server, fd] {
    while (server.hasPendingOutput()) {
      const std::span<const std::byte> output = server.getPendingOutput();
      SendAll(fd, output);
      server.onOutputWritten(output.size());
    }
  };

  RawChars input;
  std::size_t nbReplies = 0;
  bool goAwaySent = false;
  char buf[16384];
  while (test::WaitReadable(fd, 5000)) {
    const auto nbRead = ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
    if (nbRead <= 0) {
      break;
    }
    if (goAwaySent) {
      continue;  // discarded, as by a lingering close
    }
    input.append(buf, static_cast<std::size_t>(nbRead));
    std::size_t consumed = 0;
    while (consumed < input.size()) {
      const auto res =
          server.processInput(std::as_bytes(std::span<const char>(input.data() + consumed, input.size() - consumed)));
      EXPECT_NE(res.action, http2::Http2Connection::ProcessResult::Action::Error);
      if (res.bytesConsumed == 0) {
        break;
      }
      consumed += res.bytesConsumed;
    }
    input.erase_front(consumed);
    if (endedStreamId != 0) {
      switch (nbReplies < replies.size() ? replies[nbReplies] : Http2Reply::Echo) {
        case Http2Reply::Echo:
          EXPECT_EQ(server.sendHeaders(endedStreamId, http::StatusCodeOK, HeadersView{}, false),
                    http2::ErrorCode::NoError);
          EXPECT_EQ(server.sendData(endedStreamId, std::as_bytes(std::span<const char>(body)), true),
                    http2::ErrorCode::NoError);
          nbEchoed.fetch_add(1, std::memory_order_relaxed);
          break;
        case Http2Reply::RefusedStream:
          server.sendRstStream(endedStreamId, http2::ErrorCode::RefusedStream);
          break;
        case Http2Reply::GoAway: {
          // Not Http2Connection::initiateGoAway(), which would name the stream of the request as the last one.
          sendPendingOutput();
          RawBytes goAway;
          http2::WriteGoAwayFrame(goAway, endedStreamId - 2U, http2::ErrorCode::NoError, http2::ErrorMsg::NoError);
          SendAll(fd, goAway);
          goAwaySent = true;
          break;
        }
      }
      ++nbReplies;
      endedStreamId = 0;
      body.clear();
    }
    sendPendingOutput();
  }
}

}  // namespace

// A request refused by an HTTP/2 server on a pooled connection, by RST_STREAM(REFUSED_STREAM) or GOAWAY, was not
// processed: it is sent again on a new connection, whatever its method, without consuming the retry budget (RFC 9113
// §8.7).
TEST(HttpClientHttp2E2ETest, RequestRefusedOnPooledConnectionIsSentAgain) {
  for (const Http2Reply refusal : {Http2Reply::RefusedStream, Http2Reply::GoAway}) {
    SCOPED_TRACE(refusal == Http2Reply::GoAway ? "GOAWAY" : "REFUSED_STREAM");
    std::atomic<int> nbConnections{0};
    std::atomic<int> nbEchoed{0};
    const test::RawServer server([&nbConnections, &nbEchoed, refusal](NativeHandle fd, int idx) {
      nbConnections.fetch_add(1, std::memory_order_relaxed);
      const Http2Reply replies[]{Http2Reply::Echo, refusal};
      ServeHttp2(fd, idx == 0 ? std::span<const Http2Reply>(replies) : std::span<const Http2Reply>{}, nbEchoed);
    });
    const std::string url = "http://127.0.0.1:" + std::to_string(server.port()) + "/echo";
    HttpClient client = MakeHttp2Client();  // maxAttempts = 1: no backoff retry

    EXPECT_EQ(client.post(url, "first").value().bodyInMemory(), "first");
    const auto second = client.post(url, "second");
    ASSERT_TRUE(second) << ErrcToStr(second.error());
    EXPECT_EQ(second->bodyInMemory(), "second");
    EXPECT_EQ(nbConnections.load(std::memory_order_relaxed), 2);
    EXPECT_EQ(nbEchoed.load(std::memory_order_relaxed), 2);
  }
}

// A request refused on a new connection consumes the retry budget, like a failed connect: it fails without budget, and
// is sent again on another connection with it.
TEST(HttpClientHttp2E2ETest, RequestRefusedOnNewConnectionUsesTheRetryBudget) {
  for (const uint32_t maxAttempts : {1U, 2U}) {
    SCOPED_TRACE(maxAttempts);
    std::atomic<int> nbConnections{0};
    std::atomic<int> nbEchoed{0};
    const test::RawServer server([&nbConnections, &nbEchoed](NativeHandle fd, int idx) {
      nbConnections.fetch_add(1, std::memory_order_relaxed);
      static constexpr Http2Reply kRefused[]{Http2Reply::RefusedStream};
      ServeHttp2(fd, idx == 0 ? std::span<const Http2Reply>(kRefused) : std::span<const Http2Reply>{}, nbEchoed);
    });
    HttpClientConfig cfg;
    cfg.withHttpVersion(HttpVersionMode::Http2);
    RetryConfig retry;
    retry.maxAttempts = maxAttempts;
    retry.baseDelay = std::chrono::milliseconds{1};
    retry.maxDelay = std::chrono::milliseconds{4};
    cfg.withRetry(retry);
    HttpClient client(std::move(cfg));

    const auto result = client.post("http://127.0.0.1:" + std::to_string(server.port()) + "/echo", "body");
    if (maxAttempts == 1U) {
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
      EXPECT_EQ(nbConnections.load(std::memory_order_relaxed), 1);
    } else {
      ASSERT_TRUE(result) << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), "body");
      EXPECT_EQ(nbConnections.load(std::memory_order_relaxed), 2);
    }
    EXPECT_EQ(nbEchoed.load(std::memory_order_relaxed), maxAttempts == 1U ? 0 : 1);
  }
}

namespace {

// Serves the h2c connection 'fd' of a raw server: answers its first request only, then reads until the client closes
// the connection. Returns the number of requests received.
int RespondToTheFirstRequest(NativeHandle fd) {
  std::string input;
  char buf[4096];
  while (test::WaitReadable(fd, 5000)) {
    const auto nbRead = ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
    if (nbRead <= 0) {
      break;
    }
    if (input.empty()) {
      const std::string response = ServerWindows(1U << 20U) + ResponseFrames({}, "ok");
      SendAll(fd, std::as_bytes(std::span<const char>(response)));
    }
    input.append(buf, static_cast<std::size_t>(nbRead));
  }
  if (!input.starts_with(http2::kConnectionPreface)) {
    ADD_FAILURE() << "no connection preface";
    return 0;
  }
  int nbRequests = 0;
  std::span<const std::byte> frames = std::as_bytes(std::span<const char>(input));
  for (std::size_t skipped = http2::kConnectionPreface.size(); skipped + http2::FrameHeader::kSize <= frames.size();) {
    frames = frames.subspan(skipped);
    const http2::FrameHeader header = http2::ParseFrameHeader(frames);
    nbRequests += header.type() == http2::FrameType::Headers ? 1 : 0;
    skipped = http2::FrameHeader::kSize + header.length();
  }
  return nbRequests;
}

}  // namespace

// The server drains or closes a connection right after a response, or breaks the protocol. An idempotent request
// without body made at once does not check the connection: it is sent there, then again on a new connection. Another
// request, or a later one, is only sent on the new connection.
TEST(HttpClientHttp2E2ETest, IdempotentRequestMadeAtOnceSkipsTheCheckOfItsConnection) {
  RawBytes goAway;
  http2::WriteGoAwayFrame(goAway, 1, http2::ErrorCode::NoError, http2::ErrorMsg::NoError);
  RawBytes invalidFrame;
  http2::WriteFrame(invalidFrame, http2::FrameType::Data, 0, /*streamId=*/0, 0);
  struct Case {
    std::string_view name;
    http::Method method;
    std::string_view body;
    std::span<const std::byte> sent;  // by the server behind its response, the end of its output if empty
    std::chrono::milliseconds idleTime;
    int nbRequests;  // received on the first connection
  };
  for (const Case& testCase : {
           Case{"GET, GOAWAY", http::Method::GET, {}, goAway, std::chrono::milliseconds{0}, 2},
           Case{"GET, end of output", http::Method::GET, {}, {}, std::chrono::milliseconds{0}, 2},
           Case{"GET, invalid frame", http::Method::GET, {}, invalidFrame, std::chrono::milliseconds{0}, 2},
           Case{"PUT with a body, GOAWAY", http::Method::PUT, "body", goAway, std::chrono::milliseconds{0}, 1},
           Case{"POST, GOAWAY", http::Method::POST, {}, goAway, std::chrono::milliseconds{0}, 1},
           Case{"later GET, GOAWAY", http::Method::GET, {}, goAway, std::chrono::milliseconds{5}, 1},
       }) {
    SCOPED_TRACE(testCase.name);
    // Several attempts: this thread may be descheduled for longer than the idle time without check.
    int nbRequests = 0;
    for (int attempt = 0; attempt < 10 && nbRequests != testCase.nbRequests; ++attempt) {
      std::atomic<NativeHandle> firstFd{kInvalidHandle};
      std::atomic<int> nbFirstRequests{0};
      const test::RawServer server([&firstFd, &nbFirstRequests](NativeHandle fd, int idx) {
        if (idx == 0) {
          firstFd.store(fd);
          nbFirstRequests.store(RespondToTheFirstRequest(fd));  // before the next connection is accepted
        } else {
          RespondToTheFirstRequest(fd);
        }
      });
      HttpClient client = MakeHttp2Client();  // maxAttempts = 1: no backoff retry
      HttpRequest req = client.makeRequest(testCase.method, "http://127.0.0.1:" + std::to_string(server.port()) + "/");
      if (!testCase.body.empty()) {
        req.body(testCase.body);
      }
      ASSERT_EQ(client.request(req).value().bodyInMemory(), "ok");
      if (testCase.sent.empty()) {
        ASSERT_TRUE(ShutdownWrite(firstFd.load()));
      } else {
        SendAll(firstFd.load(), testCase.sent);
      }
      // The loopback of macOS delivers the bytes after the send returned.
      ASSERT_TRUE(test::WaitReadable(HttpClientTest::IdleConnectionFd(client), 5000));
      if (testCase.idleTime.count() != 0) {
        std::this_thread::sleep_for(testCase.idleTime);
      }

      const auto second = client.request(req);

      EXPECT_TRUE(second) << ErrcToStr(second.error());
      if (!second) {
        break;
      }
      EXPECT_EQ(second->bodyInMemory(), "ok");
      nbRequests = nbFirstRequests.load();
    }
    EXPECT_EQ(nbRequests, testCase.nbRequests);
  }
}

namespace {

constexpr uint32_t kEarlyDataFrameSize = 16384;  // the default SETTINGS_MAX_FRAME_SIZE
constexpr std::size_t kNbEarlyDataFrames = 60;   // 960 KiB: within the 1 MiB receive windows of the client
constexpr uint32_t kLargeUploadWindow = 16U << 20U;

// Serves the h2c connection 'fd' of a raw server: once the head of the request arrived (the client writes its
// connection preface and the head of its request before any body), sends 'frames', then reads until the client closes
// the connection.
void RespondWith(NativeHandle fd, std::span<const std::byte> frames) {
  char buf[16384];
  if (!test::WaitReadable(fd, 5000) || ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0) <= 0) {
    ADD_FAILURE() << "no request";
    return;
  }
  SendAll(fd, frames);
  while (test::WaitReadable(fd, 5000) && ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0) > 0) {
  }
}

// Serves the h2c connection 'fd' of a raw server writing a 200 response larger than its send buffer before it reads the
// request body: once the head of the request arrived, it writes the whole response, then reads until the client closes
// the connection. Its windows let the client upload kLargeUploadWindow bytes without waiting for credit.
void RespondBeforeReadingTheUpload(NativeHandle fd) {
  // A send buffer far smaller than the response: the writes of the server wait for the client to read it.
  static constexpr int kSmallSendBuffer = 64 * 1024;
  EXPECT_TRUE(SetSendBufferSize(fd, kSmallSendBuffer));

  RawBytes response;
  const http2::SettingsEntry settings[]{{http2::SettingsParameter::InitialWindowSize, kLargeUploadWindow}};
  http2::WriteSettingsFrame(response, settings);
  http2::WriteSettingsAckFrame(response);
  http2::WriteWindowUpdateFrame(response, 0, kLargeUploadWindow - http2::kDefaultInitialWindowSize);
  RawBytes head;
  http2::AppendLiteralField(head, http::PseudoHeaderStatus, "200");
  http2::WriteFrame(response, http2::FrameType::Headers,
                    http2::ComputeHeaderFrameFlags(/*endStream=*/false, /*endHeaders=*/true), 1,
                    static_cast<uint32_t>(head.size()));
  response.unchecked_append(head);
  const std::string payload(kEarlyDataFrameSize, 'r');
  for (std::size_t frameNb = 1; frameNb <= kNbEarlyDataFrames; ++frameNb) {
    http2::WriteFrame(response, http2::FrameType::Data,
                      frameNb == kNbEarlyDataFrames ? http2::FrameFlags::DataEndStream : 0, 1, kEarlyDataFrameSize);
    response.unchecked_append(std::as_bytes(std::span<const char>(payload)));
  }
  RespondWith(fd, response);
}

}  // namespace

// A server may write its response before it reads the request body (full duplex, RFC 9113 §8.1): the client reads it
// during the upload, buffered or streamed to a sink, instead of waiting for the server to read the upload, while the
// server waits for the client to read the response.
TEST(HttpClientHttp2E2ETest, ResponseWrittenBeforeReadingTheUploadIsReadDuringIt) {
  const std::string body(kLargeUploadWindow, 'u');  // more than the socket buffers hold
  const std::string expected(kEarlyDataFrameSize * kNbEarlyDataFrames, 'r');
  for (const bool toSink : {false, true}) {
    SCOPED_TRACE(toSink ? "sink" : "buffered");
    const test::RawServer server([](NativeHandle fd, int) { RespondBeforeReadingTheUpload(fd); });
    HttpClientConfig cfg;
    cfg.withHttpVersion(HttpVersionMode::Http2);
    cfg.requestTimeout = std::chrono::seconds{10};
    HttpClient client(cfg);
    auto req = client.makeRequest(http::Method::POST, "http://127.0.0.1:" + std::to_string(server.port()) + "/upload");
    req.bodyStatic(body, "application/octet-stream");
    test::CollectingBodySink sink;

    const auto result = toSink ? client.request(std::move(req), sink) : client.request(std::move(req));

    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->status(), http::StatusCodeOK);
    const std::string_view received = toSink ? std::string_view(sink.body) : result->bodyInMemory();
    EXPECT_EQ(received.size(), expected.size());
    EXPECT_TRUE(received == expected);
  }
}

namespace {

// The frames of a raw h2c server answering stream 1: its SETTINGS and the acknowledgment of those of the client, a
// head holding 'status' and 'fields' that does not end the stream, then a DATA frame holding 'data' that ends it, or
// else a trailers block holding 'trailers' that ends it.
RawBytes HeadThenDataResponse(std::string_view status, std::span<const http::HeaderView> fields, std::string_view data,
                              std::span<const http::HeaderView> trailers = {}) {
  RawBytes frames;
  http2::WriteSettingsFrame(frames, std::span<const http2::SettingsEntry>{});
  http2::WriteSettingsAckFrame(frames);
  const auto appendFieldBlock = [&frames](std::span<const http::HeaderView> blockFields, std::string_view statusValue,
                                          bool endStream) {
    RawBytes block;
    if (!statusValue.empty()) {
      http2::AppendLiteralField(block, http::PseudoHeaderStatus, statusValue);
    }
    for (const http::HeaderView& field : blockFields) {
      http2::AppendLiteralField(block, field.name, field.value);
    }
    http2::WriteFrame(frames, http2::FrameType::Headers, http2::ComputeHeaderFrameFlags(endStream, /*endHeaders=*/true),
                      1, static_cast<uint32_t>(block.size()));
    frames.unchecked_append(block);
  };
  appendFieldBlock(fields, status, /*endStream=*/false);
  http2::WriteFrame(frames, http2::FrameType::Data, trailers.empty() ? http2::FrameFlags::DataEndStream : 0, 1,
                    static_cast<uint32_t>(data.size()));
  frames.unchecked_append(std::as_bytes(std::span<const char>(data)));
  if (!trailers.empty()) {
    appendFieldBlock(trailers, {}, /*endStream=*/true);
  }
  return frames;
}

}  // namespace

// A sink receives a response without content (to a HEAD request, a 204, a 304) whole, as over HTTP/1.1, also when its
// HEADERS frame does not end the stream: without body size nor content-type, its content-encoding kept as received
// (it describes another response, here with a coding the client cannot decode). DATA holding content makes the
// response malformed before the sink sees anything (RFC 9113 §8.1.1): it was delivered as its body.
TEST(HttpClientHttp2E2ETest, SinkGetsResponsesWithoutContentWhole) {
  static constexpr http::HeaderView kBodyFields[]{
      {"content-type", "text/html"},
      {"content-length", "42"},
      {"content-encoding", "x-unknown"},
  };
  struct Case {
    http::Method method;
    http::StatusCode status;
  };
  for (const Case& testCase : {
           Case{http::Method::HEAD, http::StatusCodeOK},
           Case{http::Method::GET, http::StatusCodeNoContent},
           Case{http::Method::GET, http::StatusCodeNotModified},
       }) {
    for (const std::string_view data : {std::string_view{}, std::string_view{"abc"}}) {
      SCOPED_TRACE(testing::Message() << testCase.status << " with " << data.size() << " bytes of DATA");
      const RawBytes frames = HeadThenDataResponse(std::to_string(testCase.status), kBodyFields, data);
      const test::RawServer server([&frames](NativeHandle fd, int) { RespondWith(fd, frames); });
      HttpClient client = MakeHttp2Client();
      test::CollectingBodySink sink;

      const auto result = client.request(
          client.makeRequest(testCase.method, "http://127.0.0.1:" + std::to_string(server.port()) + "/"), sink);

      if (!data.empty()) {
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse);
        EXPECT_EQ(sink.headCalls, 0U);
        continue;
      }
      ASSERT_TRUE(result) << ErrcToStr(result.error());
      EXPECT_EQ(result->status(), testCase.status);
      EXPECT_EQ(result->headerValueOrEmpty(http::ContentLength), "42");
      EXPECT_EQ(sink.headCalls, 1U);
      EXPECT_EQ(sink.status, testCase.status);
      EXPECT_EQ(sink.bodySize, 0U);
      EXPECT_TRUE(sink.contentType.empty());
      EXPECT_EQ(sink.contentEncoding, "x-unknown");
      EXPECT_EQ(sink.bodyCalls, 0U);
    }
  }
}

// A recipient must not merge trailers into the head of the response (RFC 9110 §6.5.2): they were added to its headers,
// where a content-type trailer replaced the one of the body, a content-encoding one made the plain body fail its
// decoding, and set-cookie or location ones reached the cookie jar and the redirects (a 302 followed a location
// received in its trailers only). They are discarded, as over HTTP/1.1, whether the body is buffered or streamed to a
// sink.
TEST(HttpClientHttp2E2ETest, ResponseTrailersAreDiscarded) {
  static constexpr http::HeaderView kHeadFields[]{{"content-type", "text/plain"}};
  static constexpr http::HeaderView kTrailers[]{
      {"content-type", "application/evil"},
      {"content-encoding", "gzip"},
      {"content-length", "99"},
      {"set-cookie", "session=stolen"},
      {"cache-control", "max-age=60"},
      {"location", "/elsewhere"},
      {"x-checksum", "abc"},
  };
  struct Case {
    http::StatusCode status;
    bool toSink;
  };
  for (const Case& testCase : {
           Case{http::StatusCodeOK, false},
           Case{http::StatusCodeOK, true},
           Case{http::StatusCodeFound, false},
           Case{http::StatusCodeFound, true},
       }) {
    SCOPED_TRACE(testing::Message() << testCase.status << (testCase.toSink ? " to a sink" : " buffered"));
    const RawBytes frames = HeadThenDataResponse(std::to_string(testCase.status), kHeadFields, "hello", kTrailers);
    const test::RawServer server([&frames](NativeHandle fd, int) { RespondWith(fd, frames); });
    HttpClientConfig cfg;
    cfg.withHttpVersion(HttpVersionMode::Http2).withCookies();
    HttpClient client(cfg);
    auto req = client.makeRequest(http::Method::GET, "http://127.0.0.1:" + std::to_string(server.port()) + "/");
    test::CollectingBodySink sink;

    const auto result = testCase.toSink ? client.request(std::move(req), sink) : client.request(std::move(req));

    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->status(), testCase.status);
    if (testCase.toSink) {
      EXPECT_EQ(sink.body, "hello");
      EXPECT_EQ(sink.contentType, "text/plain");
    } else {
      EXPECT_EQ(result->bodyInMemory(), "hello");
      EXPECT_EQ(result->headerValueOrEmpty(http::ContentType), "text/plain");
      EXPECT_EQ(result->headerValueOrEmpty(http::ContentLength), "5");
    }
    for (const http::HeaderView& trailer : kTrailers) {
      if (trailer.name != http::ContentType && trailer.name != http::ContentLength) {
        EXPECT_FALSE(result->hasHeader(LowerAsciiKey{trailer.name})) << trailer.name;
      }
    }
    EXPECT_TRUE(result->trailersFlatView().empty());
    EXPECT_EQ(client.cookieJar().size(), 0U);
  }
}

// Each line of a field repeated in a response stays a line of its own, as over HTTP/1.1, whatever
// http2.mergeUnknownRequestHeaders: the decoder merged them by the rules of the requests, which reject a repeated
// singleton of a request, such as a content-type or a content-md5, and, without mergeUnknownRequestHeaders, any
// repeated unknown field, such as a link: the whole response was malformed. Of repeated content-type lines, the last
// valid one describes the body, and the valid ones of a response without content are kept as received.
TEST(HttpClientHttp2E2ETest, RepeatedResponseFieldsKeepTheirLines) {
  static constexpr http::HeaderView kFields[]{
      {"link", "</a.css>; rel=preload"},
      {"content-type", "text/html"},
      {"content-md5", "Q2hlY2sgSW50ZWdyaXR5IQ=="},
      {"link", "</b.js>; rel=preload"},
      {"content-type", "text/plain"},
      {"content-md5", "SW50ZWdyaXR5IGNoZWNrIQ=="},
      {"content-type", "ab"},  // shorter than a media type: ignored
  };
  const auto lines = [](const HttpResponse& resp, std::string_view fieldName) {
    vector<std::string_view> values;
    for (const http::HeaderView header : resp.headers()) {
      if (header.name == fieldName) {
        values.push_back(header.value);
      }
    }
    return values;
  };
  for (const bool mergeUnknownRequestHeaders : {true, false}) {
    for (const http::StatusCode status : {http::StatusCodeOK, http::StatusCodeNoContent}) {
      SCOPED_TRACE(testing::Message() << status << " mergeUnknownRequestHeaders=" << mergeUnknownRequestHeaders);
      const bool withContent = status == http::StatusCodeOK;
      const RawBytes frames = HeadThenDataResponse(std::to_string(status), kFields, withContent ? "hello" : "");
      const test::RawServer server([&frames](NativeHandle fd, int) { RespondWith(fd, frames); });
      HttpClientConfig cfg;
      cfg.withHttpVersion(HttpVersionMode::Http2);
      cfg.http2.mergeUnknownRequestHeaders = mergeUnknownRequestHeaders;
      HttpClient client(cfg);

      const auto result = client.request(
          client.makeRequest(http::Method::GET, "http://127.0.0.1:" + std::to_string(server.port()) + "/"));

      ASSERT_TRUE(result) << ErrcToStr(result.error());
      EXPECT_EQ(result->status(), status);
      EXPECT_EQ(lines(*result, "link"), (vector<std::string_view>{"</a.css>; rel=preload", "</b.js>; rel=preload"}));
      EXPECT_EQ(lines(*result, "content-md5"),
                (vector<std::string_view>{"Q2hlY2sgSW50ZWdyaXR5IQ==", "SW50ZWdyaXR5IGNoZWNrIQ=="}));
      if (withContent) {
        EXPECT_EQ(result->bodyInMemory(), "hello");
        EXPECT_EQ(lines(*result, http::ContentType), (vector<std::string_view>{"text/plain"}));
      } else {
        EXPECT_EQ(lines(*result, http::ContentType), (vector<std::string_view>{"text/html", "text/plain"}));
      }
    }
  }
}

#ifdef AERONET_ENABLE_OPENSSL

namespace {

std::atomic<bool> sawHttp2{false};

test::TlsHttp2TestServer tlsTs;
const test::ResetBeforeEachTest resetTlsTs(tlsTs.server);
const uint16_t tlsPort = tlsTs.port();

void ConfigureTlsTs(auto& testServer, bool enableHttp2 = true) {
  testServer.server.postConfigUpdate([enableHttp2](HttpServerConfig& cfg) {
    cfg.http2.enable = enableHttp2;
    if (enableHttp2) {
      cfg.withTlsAlpnProtocols({"h2", "http/1.1"});  // offer h2 via ALPN (not advertised by default)
    }
  });
  testServer.server.postRouterUpdate([](Router& router) {
    router.setPath(http::Method::GET, "/hello", [](const HttpRequestView& req) {
      sawHttp2.store(req.version() == http::HTTP_2_0, std::memory_order_relaxed);
      return req.makeResponse(http::StatusCodeOK, "tls-world", "text/plain");
    });
    router.setPath(http::Method::POST, "/echo", [](const HttpRequestView& req) {
      sawHttp2.store(req.version() == http::HTTP_2_0, std::memory_order_relaxed);
      return req.makeResponse(http::StatusCodeOK, req.body(), "application/octet-stream");
    });
  });
}

HttpClientConfig TlsClientConfig(HttpVersionMode mode) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // ephemeral self-signed test certificate
  cfg.withHttpVersion(mode);
  cfg.decompression.maxExpansionRatio = 100000;
  return cfg;
}

std::string TlsUrl(uint16_t po) { return "https://localhost:" + std::to_string(po) + "/hello"; }

std::string TlsUrl(uint16_t po, std::string_view path) {
  return "https://localhost:" + std::to_string(po) + std::string(path);
}

}  // namespace

TEST(HttpClientHttp2TlsE2ETest, AutoModeNegotiatesH2ViaAlpn) {
  ConfigureTlsTs(tlsTs);
  sawHttp2.store(false, std::memory_order_relaxed);
  HttpClient client(TlsClientConfig(HttpVersionMode::Auto));
  auto resp = client.get(TlsUrl(tlsPort)).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "tls-world");
  EXPECT_TRUE(sawHttp2.load(std::memory_order_relaxed));
}

TEST(HttpClientHttp2TlsE2ETest, Http2ModeNegotiatesH2ViaAlpn) {
  ConfigureTlsTs(tlsTs);
  sawHttp2.store(false, std::memory_order_relaxed);
  HttpClient client(TlsClientConfig(HttpVersionMode::Http2));
  auto resp = client.get(TlsUrl(tlsPort)).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(sawHttp2.load(std::memory_order_relaxed));
}

TEST(HttpClientHttp2TlsE2ETest, LargeUploadAndResponseUseH2GatherPath) {
  ConfigureTlsTs(tlsTs);
  sawHttp2.store(false, std::memory_order_relaxed);
  const std::string payload = MakeLargeBody();

  HttpClient client(TlsClientConfig(HttpVersionMode::Http2));
  auto resp = client.post(TlsUrl(tlsPort, "/echo"), payload, "application/octet-stream").value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), payload);
  EXPECT_TRUE(sawHttp2.load(std::memory_order_relaxed));
}

TEST(HttpClientHttp2TlsE2ETest, SequentialPostsReuseConnectionWithPendingControlFrames) {
  ConfigureTlsTs(tlsTs);
  const uint64_t handshakesBefore = tlsTs.stats().tlsHandshakesSucceeded;

  HttpClient client(TlsClientConfig(HttpVersionMode::Http2));
  for (int reqIdx = 0; reqIdx < 3; ++reqIdx) {
    auto resp = client.post(TlsUrl(tlsPort, "/echo"), "body", "text/plain").value();
    ASSERT_EQ(resp.status(), 200);
    ASSERT_EQ(resp.bodyInMemory(), "body");
  }

  EXPECT_EQ(tlsTs.stats().tlsHandshakesSucceeded - handshakesBefore, 1U);
}

TEST(HttpClientHttp2TlsE2ETest, Http11ModeNeverNegotiatesH2) {
  ConfigureTlsTs(tlsTs);
  sawHttp2.store(false, std::memory_order_relaxed);
  HttpClient client(TlsClientConfig(HttpVersionMode::Http1_1));
  auto resp = client.get(TlsUrl(tlsPort)).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_FALSE(sawHttp2.load(std::memory_order_relaxed));
}

TEST(HttpClientHttp2TlsE2ETest, Http2ModeFailsWhenOriginHasNoH2) {
  test::TlsTestServer tlsTsNoHttp2;

  const uint16_t tlsPortNoHttp2 = tlsTsNoHttp2.port();

  ConfigureTlsTs(tlsTsNoHttp2, /*enableHttp2=*/false);
  sawHttp2.store(false, std::memory_order_relaxed);
  HttpClient client(TlsClientConfig(HttpVersionMode::Http2));
  auto res = client.get(TlsUrl(tlsPortNoHttp2));
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error(), HttpClientErrc::protocolUnsupported);
}

#endif  // AERONET_ENABLE_OPENSSL

}  // namespace aeronet
