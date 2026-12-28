// Http2ProtocolHandler: the requests - malformed ones, bodies and their limits, trailers, requests answered before
// their end and the recycling of the request objects.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-view.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router.hpp"
#include "aeronet/unix-dogstatsd-sink.hpp"
#include "aeronet/vector.hpp"
#include "http2-protocol-loopback.hpp"

#ifdef AERONET_POSIX
#define AERONET_WANT_SOCKET_OVERRIDES
#include "aeronet/sys-test-support.hpp"
#endif

namespace aeronet::http2 {
namespace {

// The header block of a request whose :authority and host field are only sent when not empty.
[[nodiscard]] RawChars MakeHostRequestHeaders(std::string_view method, std::string_view scheme,
                                              std::string_view authority, std::string_view path,
                                              std::string_view host) {
  RawChars headers = MakeHeaders({{":method", method}, {":scheme", scheme}});
  if (!authority.empty()) {
    headers.append(MakeHttp1HeaderLine(":authority", authority));
  }
  headers.append(MakeHttp1HeaderLine(":path", path));
  if (!host.empty()) {
    headers.append(MakeHttp1HeaderLine("host", host));
  }
  return headers;
}

// A HEADERS frame of fields encoded by hand, as Http2Connection drops the connection-specific ones. Literals without
// indexing leave the HPACK dynamic tables of the connection untouched.
[[nodiscard]] RawBytes MakeRawHeadersFrame(uint32_t streamId, const RawChars& fields, bool endStream) {
  HpackEncoder encoder(4096, 4096);
  RawBytes block;
  for (const auto [name, value] : HeadersView(fields)) {
    encoder.encode(block, name, value, HpackEncoder::IndexingMode::WithoutIndexing);
  }
  RawBytes frame;
  WriteFrame(frame, FrameType::Headers, ComputeHeaderFrameFlags(endStream, true), streamId,
             static_cast<uint32_t>(block.size()));
  frame.unchecked_append(block);
  return frame;
}

// The RST_STREAM frames of `output`, as sent on the wire: the receiving connection ignores a late one, on a stream that
// it closed already.
[[nodiscard]] StreamResets StreamResetsOf(std::span<const std::byte> output) {
  StreamResets resets;
  while (!output.empty()) {
    const FrameHeader header = ParseFrameHeader(output);
    if (header.type() == FrameType::RstStream) {
      RstStreamFrame reset;
      EXPECT_EQ(ParseRstStreamFrame(output.subspan(FrameHeader::kSize, header.length()), reset), FrameParseResult::Ok);
      resets.emplace_back(header.streamId(), reset.errorCode);
    }
    output = output.subspan(FrameHeader::kSize + header.length());
  }
  return resets;
}

// Sends the request 'headers' on stream 'streamId', then its 'body' in a DATA frame ending the stream, each delivered
// to the server, and lets the server answer.
void SendRequestWithBody(Http2ProtocolLoopback& loop, uint32_t streamId, const RawChars& headers,
                         std::string_view body) {
  loop.sendHeaders(streamId, headers, false);
  loop.pumpClientToServer();
  loop.sendData(streamId, body, true);
  loop.roundTrip();
}

// The :status of the HEADERS frames received by the client on a stream, separated by spaces: the interim responses,
// then the final one.
[[nodiscard]] std::string StatusesOf(const Http2ProtocolLoopback& loop, uint32_t streamId) {
  std::string statuses;
  for (const HeaderEvent& ev : loop.clientHeaders) {
    if (ev.streamId == streamId) {
      if (!statuses.empty()) {
        statuses.push_back(' ');
      }
      statuses.append(GetHeaderValue(ev, ":status"));
    }
  }
  return statuses;
}

// Makes the server of 'loop' append "METHOD path status bytesIn" to 'recorded', for each request recorded.
void RecordRequests(Http2ProtocolLoopback& loop, vector<std::string>& recorded) {
  loop.ctx.callbacks.metrics = [&recorded](const RequestMetrics& metrics) {
    std::string line(http::MethodToStr(metrics.method));
    line.append(" ").append(metrics.path).append(" ").append(std::to_string(metrics.status));
    line.append(" ").append(std::to_string(metrics.bytesIn));
    recorded.push_back(std::move(line));
  };
}

// A request that the server answers from its headers alone, before the end of its body.
struct EarlyAnswerCase {
  std::string_view description;
  std::string_view method;
  std::string_view authority;
  std::string_view path;  // empty for a CONNECT, which has no :scheme and :path
  std::string_view acceptEncoding;
  std::string_view status;
  bool resolveInBackground;  // the CONNECT target is resolved in the background, and found unreachable
};

constexpr EarlyAnswerCase kEarlyAnswerCases[]{
    {"unknown method", "BREW", "example.com", "/upload", "", "501", false},
    {"undecodable :path", "POST", "example.com", "/up%ZZload", "", "400", false},
    {":path without leading slash", "POST", "example.com", "upload", "", "400", false},
    {"invalid :authority", "POST", "evil.example/x", "/upload", "", "400", false},
    {
        "no acceptable content-coding",
        "POST",
        "example.com",
        "/upload",
        "hypothetical-encoding, identity;q=0",
        "406",
        false,
    },
    {"malformed CONNECT target", "CONNECT", "example.com:https", "", "", "400", false},
    {"CONNECT target not allowed", "CONNECT", "blocked.example.com:443", "", "", "403", false},
    {"unreachable CONNECT target", "CONNECT", "example.com:443", "", "", "502", false},
    {"unreachable CONNECT target resolved in the background", "CONNECT", "example.com:443", "", "", "502", true},
};

// Opens stream 'streamId' with the request headers of 'testCase', without END_STREAM (its body follows), and lets the
// server answer them. The answer stays in the output of the server.
void SendRequestHeadersAnsweredEarly(Http2ProtocolLoopback& loop, const EarlyAnswerCase& testCase,
                                     uint32_t streamId = 1) {
  RawChars headers = MakeHeaders({{":method", testCase.method}, {":authority", testCase.authority}});
  if (!testCase.path.empty()) {
    headers.append(MakeHeaders({{":scheme", "https"}, {":path", testCase.path}}));
  }
  if (!testCase.acceptEncoding.empty()) {
    headers.append(MakeHttp1HeaderLine("accept-encoding", testCase.acceptEncoding));
  }
  loop.sendHeaders(streamId, headers, false);
  loop.pumpClientToServer();
  if (testCase.resolveInBackground) {
    ASSERT_TRUE(loop.handler.isTunnelPending(streamId));
    loop.handler.onTunnelResolved(streamId, kInvalidHandle);
  }
}

// Initial window of the clients granting no credit for response bodies until their WINDOW_UPDATE.
constexpr uint32_t kNoCreditClientWindow = 0;

// Opens stream 1 with a request answered early, on a loop whose client granted no credit for response bodies: the body
// of the answer waits for it.
void AnswerEarlyWithoutCredit(Http2ProtocolLoopback& loop) {
  loop.connect();

  const EarlyAnswerCase& unknownMethod = kEarlyAnswerCases[0];
  ASSERT_EQ(unknownMethod.status, "501");
  SendRequestHeadersAnsweredEarly(loop, unknownMethod);
  loop.pumpServerToClient();

  ASSERT_EQ(loop.clientHeaders.size(), 1U);
  EXPECT_EQ(loop.status(1), "501");
  EXPECT_FALSE(loop.clientHeaders.front().endStream);
  EXPECT_TRUE(loop.clientData.empty());
  EXPECT_TRUE(loop.streamResets.empty());
}

// More streams than the default Http2Config::maxResetStreams, all of them reset: counted, these resets would close the
// connection.
constexpr uint32_t kMoreStreamsThanMaxResetStreams = Http2Config{}.maxResetStreams + 100U;

}  // namespace

// ============== Malformed requests ==============

TEST(Http2ProtocolHandler, RejectsMalformedRequestPseudoHeaderSets) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  const RawChars cases[]{
      MakeHeaders({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.com"}}),  // no :path
      MakeHeaders({{":scheme", "https"}, {":path", "/"}}),                                     // no :method
      MakeHeaders({{":method", "GET"}, {":path", "/"}}),                                       // no :scheme
      MakeHeaders({{":method", "GE T"}, {":scheme", "https"}, {":path", "/"}}),
      MakeHeaders({{":method", "GET"}, {":scheme", ""}, {":path", "/"}}),
      MakeHeaders({{":method", "GET"}, {":scheme", "https"}, {":authority", ""}, {":path", "/"}}),
      MakeHeaders({{":method", "GET"}, {":scheme", "https"}, {":path", ""}}),
      MakeHeaders({{":method", "BREW"}, {":scheme", ""}, {":path", "/"}}),
      MakeHeaders({{":method", "CONNECT"}}),  // no :authority
      MakeHeaders({{":method", "CONNECT"}, {":authority", ""}}),
      MakeHeaders({{":method", "CONNECT"}, {":authority", "example.com:443"}, {":scheme", "https"}}),
      MakeHeaders({{":method", "CONNECT"}, {":authority", "example.com:443"}, {":path", "/"}}),
      MakeHeaders({{":method", "CONNECT"}, {":authority", "example.com:443"}, {":path", ""}}),
      // A response pseudo-header field, then an undefined one.
      MakeHeaders({{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {":status", "200"}}),
      MakeHeaders({{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {":unknown", "value"}}),
      // Extended CONNECT (RFC 8441) is not supported.
      MakeHeaders({
          {":method", "CONNECT"},
          {":protocol", "websocket"},
          {":scheme", "https"},
          {":authority", "example.com"},
          {":path", "/chat"},
      }),
  };

  StreamResets expectedResets;
  uint32_t streamId = 1;
  for (const RawChars& headers : cases) {
    loop.request(streamId, headers);
    expectedResets.emplace_back(streamId, ErrorCode::ProtocolError);
    streamId += 2;
  }

  EXPECT_FALSE(handlerCalled);
  EXPECT_EQ(loop.streamResets, expectedResets);
}

TEST(Http2ProtocolHandler, ConnectionSpecificFieldsMakeTheRequestMalformed) {
  Router router;
  int handlerCalls = 0;
  std::string teValue;
  router.setDefault([&handlerCalls, &teValue](const HttpRequestView& req) {
    ++handlerCalls;
    teValue.assign(req.headerValueOrEmpty(http::TE));
    return req.makeResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  static constexpr http::HeaderView kFields[]{
      {"connection", "close"},          {"keep-alive", "timeout=5"}, {"proxy-connection", "keep-alive"},
      {"transfer-encoding", "chunked"}, {"upgrade", "websocket"},    {"te", "gzip"},
  };

  StreamResets expectedResets;
  uint32_t streamId = 1;
  for (const http::HeaderView& field : kFields) {
    loop.feedHandler(MakeRawHeadersFrame(streamId, MakeGetHeaders("/", {field}), true));
    expectedResets.emplace_back(streamId, ErrorCode::ProtocolError);
    streamId += 2;
  }

  // The trailers are part of the message.
  loop.feedHandler(MakeRawHeadersFrame(streamId, MakeGetHeaders("/"), false));
  loop.feedHandler(MakeRawHeadersFrame(streamId, MakeHeaders({{"transfer-encoding", "chunked"}}), true));
  expectedResets.emplace_back(streamId, ErrorCode::ProtocolError);
  streamId += 2;

  EXPECT_EQ(handlerCalls, 0);
  // Read from the output of the server, as the client does not know the streams of hand-made frames.
  EXPECT_EQ(StreamResetsOf(DrainPendingOutput(loop.handler)), expectedResets);

  // Only these streams are affected: the HPACK state stays in sync, and te: trailers is allowed.
  loop.request(streamId, MakeGetHeaders("/", {{"te", "trailers"}}));

  EXPECT_EQ(handlerCalls, 1);
  EXPECT_EQ(teValue, "trailers");
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, AuthorityIsOptionalForOrdinaryRequest) {
  Router router;
  router.setPath(http::Method::GET, "/without-authority",
                 [](const HttpRequestView& req) { return HttpResponse(200, req.authority()); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeHeaders({{":method", "GET"}, {":scheme", "https"}, {":path", "/without-authority"}}));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, ParsesSupportedMethodsAndReturns501ForUnknown) {
  Router router;
  vector<http::Method> seen;
  router.setDefault([&seen](const HttpRequestView& req) {
    seen.push_back(req.method());
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  struct MethodCase {
    std::string_view method;
    uint32_t streamId;
    http::Method expected;
    bool reachesHandler;  // false for methods handled before reaching handler
  };

  // TRACE in HTTP/2 returns 405 since there's no wire format to echo (per RFC 9113).
  // It gets handled by ProcessSpecialMethods and never reaches the default handler.
  // CONNECT also does not reach the handler; its target has no port and is answered 400.
  const MethodCase cases[]{
      MethodCase{"PUT", 1, http::Method::PUT, true},           MethodCase{"PAT", 3, http::kMethodInvalid, false},

      MethodCase{"DELETE", 5, http::Method::DELETE, true},     MethodCase{"DELATE", 7, http::kMethodInvalid, false},

      MethodCase{"HEAD", 9, http::Method::HEAD, true},         MethodCase{"HEED", 11, http::kMethodInvalid, false},

      MethodCase{"OPTIONS", 13, http::Method::OPTIONS, true},  MethodCase{"OPTIANS", 15, http::kMethodInvalid, false},

      MethodCase{"PATCH", 17, http::Method::PATCH, true},      MethodCase{"POTCH", 19, http::kMethodInvalid, false},

      MethodCase{"CONNECT", 21, http::Method::CONNECT, false}, MethodCase{"CONNACT", 23, http::kMethodInvalid, false},

      MethodCase{"TRACE", 25, http::Method::TRACE, false},  // HTTP/2 TRACE -> 405 before handler
      MethodCase{"TRYCE", 27, http::kMethodInvalid, false},    MethodCase{"POST", 29, http::Method::POST, true},
      MethodCase{"GET", 31, http::Method::GET, true},          MethodCase{"GAT", 33, http::kMethodInvalid, false},
      MethodCase{"PAST", 35, http::kMethodInvalid, false},     MethodCase{"BREW", 37, http::kMethodInvalid, false},
  };

  for (const auto& tc : cases) {
    // CONNECT omits :scheme and :path per RFC 9113 §8.5, but other methods require both.
    loop.request(tc.streamId,
                 tc.method == "CONNECT" ? MakeConnectHeaders("example.com") : MakeRequestHeaders(tc.method, "/m"));
  }

  // Count expected handler invocations (methods that reach the handler)
  const auto expectedCount = std::ranges::count_if(cases, [](const auto& tc) { return tc.reachesHandler; });
  ASSERT_EQ(seen.size(), static_cast<size_t>(expectedCount));

  // Verify the methods that do reach the handler
  size_t seenIdx = 0;
  for (const auto& tc : cases) {
    if (tc.reachesHandler) {
      EXPECT_EQ(seen[static_cast<uint32_t>(seenIdx)], tc.expected);
      ++seenIdx;
    }
  }

  EXPECT_EQ(loop.status(cases[std::size(cases) - 1].streamId), "501");
}

// A :path whose percent-encoding is invalid or truncated is answered 400.
TEST(Http2ProtocolHandler, InvalidPercentEncodingInPathReturns400) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  uint32_t streamId = 1;
  for (const std::string_view path : {"/test%ZZinvalid", "/test%2"}) {
    loop.request(streamId, MakeGetHeaders(path));
    EXPECT_EQ(loop.status(streamId), "400") << path;
    streamId += 2;
  }
}

// As over HTTP/1, an encoded slash in :path is not a path separator: it is rejected instead of being routed as one.
TEST(Http2ProtocolHandler, EncodedSlashInPathReturns400) {
  Router router;
  router.setPath(http::Method::GET, "/a/b", [](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  uint32_t streamId = 1;
  for (const std::string_view path : {"/a%2Fb", "/a%2fb"}) {
    loop.request(streamId, MakeGetHeaders(path));
    EXPECT_EQ(loop.status(streamId), "400") << path;
    streamId += 2;
  }
}

// RFC 9113 §8.3.1: a :path starts with '/', except the '*' of OPTIONS. As over HTTP/1.1, any other one is answered 400
// without reaching the middleware, whose checks of the paths it would bypass, nor the handlers.
TEST(Http2ProtocolHandler, PathWithoutLeadingSlashReturns400) {
  Router router;
  vector<std::string> paths;
  router.addRequestMiddleware([&paths](HttpRequestView& req) {
    paths.emplace_back(req.path());
    return req.path().starts_with("/admin") ? MiddlewareResult::ShortCircuit(HttpResponse(403))
                                            : MiddlewareResult::Continue();
  });
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  router.setPath(http::Method::GET | http::Method::OPTIONS, "/*",
                 [](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  struct Case {
    std::string_view method;
    std::string_view path;
    std::string_view status;
  };
  uint32_t streamId = 1;
  for (const Case& testCase : {
           Case{"GET", "admin", "400"},
           Case{"GET", "admin/x", "400"},
           Case{"GET", "%2Fadmin", "400"},
           Case{"GET", "?q=/admin", "400"},
           Case{"GET", "http://example.com/admin", "400"},
           Case{"GET", "*", "400"},
           Case{"OPTIONS", "admin", "400"},
           Case{"OPTIONS", "*/admin", "400"},
           Case{"OPTIONS", "*", "200"},  // answered by the server itself
           Case{"GET", "/admin/x", "403"},
           Case{"GET", "/*", "200"},
       }) {
    loop.request(streamId, MakeRequestHeaders(testCase.method, testCase.path));
    EXPECT_EQ(loop.status(streamId), testCase.status) << testCase.method << ' ' << testCase.path;
    streamId += 2;
  }
  EXPECT_EQ(paths, (vector<std::string>{"/admin/x", "/*"}));
}

// As over HTTP/1 (RFC 9112 §3.2), a request whose :authority or Host header field is not uri-host [ ":" port ]
// (RFC 9110 §7.2) is answered 400 without reaching the handler. So is one whose Host is not its :authority (RFC 9113
// §8.3.1), but for the case of the host and the default port of its scheme.
TEST(Http2ProtocolHandler, InvalidAuthorityOrHostReturns400) {
  Router router;
  int nbHandlerCalls = 0;
  router.setDefault([&nbHandlerCalls](const HttpRequestView&) {
    ++nbHandlerCalls;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  struct Case {
    std::string_view authority;  // not sent when empty
    std::string_view host;       // not sent when empty
    std::string_view status;
  };
  uint32_t streamId = 1;
  for (const Case& testCase : {
           Case{"a b/c@d", "", "400"},
           Case{"evil.example/x", "", "400"},
           Case{"user@example.com", "", "400"},  // RFC 9113 §8.3.1: no userinfo
           Case{"example.com:8x", "", "400"},
           Case{":443", "", "400"},
           Case{"[::1", "", "400"},
           Case{"", "evil.example/x", "400"},
           Case{"example.com", "a b/c@d", "400"},
           Case{"example.com:8080", "", "200"},
           Case{"[::1]:8080", "example.com", "400"},
           Case{"example.com", "evil.example", "400"},
           Case{"example.com:8443", "example.com", "400"},
           Case{"example.com", "example.com:80", "400"},  // the scheme is https
           Case{"[::1]:8080", "[::1]:8080", "200"},
           Case{"example.com:443", "Example.com", "200"},
           Case{"", "host.example:80", "200"},
           Case{"", "", "200"},
       }) {
    loop.request(streamId, MakeHostRequestHeaders("GET", "https", testCase.authority, "/p", testCase.host));
    EXPECT_EQ(loop.status(streamId), testCase.status) << testCase.authority << ' ' << testCase.host;
    streamId += 2;
  }
  EXPECT_EQ(nbHandlerCalls, 5);
}

// A plaintext listener redirecting to https answers every request with the redirect, as over HTTP/1.1: from the
// :authority, else from the Host header, without receiving the body (the stream is then reset without error).
TEST(Http2ProtocolHandler, HttpsRedirectAnswersBeforeRouting) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.withHttpsRedirect(8443, http::StatusCodePermanentRedirect);
  loop.connect();

  struct Case {
    std::string_view method;
    std::string_view authority;
    std::string_view host;
    bool endStream;
    std::string_view status;
    std::string_view location;
  };
  uint32_t streamId = 1;
  for (const Case& testCase : {
           Case{"GET", "example.com:80", "", true, "308", "https://example.com:8443/page?q=a%20b"},
           Case{"HEAD", "", "host.example", true, "308", "https://host.example:8443/page?q=a%20b"},
           Case{"POST", "example.com", "", false, "308", "https://example.com:8443/page?q=a%20b"},
           Case{"GET", "", "", true, "400", ""},
           // An invalid host is refused, not copied into the Location.
           Case{"GET", "evil.example/x", "", true, "400", ""},
           Case{"GET", "", "evil.example/x", true, "400", ""},
       }) {
    loop.streamResets.clear();
    loop.request(streamId,
                 MakeHostRequestHeaders(testCase.method, "http", testCase.authority, "/page?q=a%20b", testCase.host),
                 testCase.endStream);

    EXPECT_EQ(loop.status(streamId), testCase.status) << testCase.method << ' ' << testCase.authority;
    EXPECT_EQ(loop.responseField(streamId, "location"), testCase.location);
    const StreamResets expectedResets =
        testCase.endStream ? StreamResets{} : StreamResets{{streamId, ErrorCode::NoError}};
    EXPECT_EQ(loop.streamResets, expectedResets);
    streamId += 2;
  }

  // The targets of CONNECT and OPTIONS * are not paths: they are not appended to the authority.
  loop.request(streamId, MakeConnectHeaders("example.com:443"));
  EXPECT_EQ(loop.status(streamId), "308");
  EXPECT_EQ(loop.responseField(streamId, "location"), "https://example.com:8443");
  streamId += 2;
  loop.request(streamId, MakeRequestHeaders("OPTIONS", "*"));
  EXPECT_EQ(loop.status(streamId), "308");
  EXPECT_EQ(loop.responseField(streamId, "location"), "https://example.com:8443");
  EXPECT_FALSE(handlerCalled);
}

#ifdef AERONET_POSIX
TEST(Http2ProtocolHandler, CountsMalformedRequests) {
  test::UnixDogstatsdSink sink;
  vector<std::string> messages;
  test::SendCaptureGuard sendCapture(messages);

  Router router;
  router.setDefault([](const HttpRequestView& req) { return req.makeResponse(200); });

  // The client grants no credit for response bodies: the 501 of stream 1 keeps waiting for it.
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kNoCreditClientWindow, 0, {},
                             DogStatsDTelemetry(sink.path()));
  loop.connect();

  // Valid trailers on a stream answered early are ignored: they are not a malformed request.
  SendRequestHeadersAnsweredEarly(loop, kEarlyAnswerCases[0]);
  const RawChars trailers = MakeHeaders({{"x-checksum", "abc"}});
  loop.sendHeaders(1, trailers);

  // Refused by the handler: no :method, then a content-length that is not a number.
  loop.sendHeaders(3, MakeHeaders({{":scheme", "https"}, {":path", "/"}}));
  loop.sendHeaders(5, MakeGetHeaders("/", {{"content-length", "1x"}}), false);

  // Refused by the connection, while decoding the field section.
  loop.sendHeaders(7, MakeGetHeaders("/", {{":unknown", "value"}}));

  // Trailers not ending the stream, then with a pseudo-header field.
  const RawChars openRequest = MakeGetHeaders("/");
  loop.sendHeaders(9, openRequest, false);
  loop.sendHeaders(9, trailers, false);
  loop.sendHeaders(11, openRequest, false);
  loop.sendHeaders(11, MakeHeaders({{":path", "/"}}));

  loop.roundTrip();

  EXPECT_EQ(loop.streamResets, (StreamResets{{3U, ErrorCode::ProtocolError},
                                             {5U, ErrorCode::ProtocolError},
                                             {7U, ErrorCode::ProtocolError},
                                             {9U, ErrorCode::ProtocolError},
                                             {11U, ErrorCode::ProtocolError}}));
  loop.ctx.telemetry.flush();
  ASSERT_EQ(messages.size(), 1U);
  EXPECT_TRUE(messages.front().contains("aeronet.http2.streams.rejected_malformed:5|c"));
}
#endif

// A CONNECT to a target out of the allowlist is answered 403 from its headers, and its stream request released: the
// DATA frame that the client sends next, on its half-closed stream, is for an unknown stream request.
TEST(Http2ProtocolHandler, DataForUnknownStreamIsIgnored) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeConnectHeaders("forbidden.example:443"), false);
  loop.pumpClientToServer();
  loop.sendData(1, "tunnel-data-after-reject", true);
  loop.roundTrip();

  EXPECT_EQ(loop.status(1), "403");
}

// ============== Request bodies ==============

TEST(Http2ProtocolHandler, PostWithBodyDispatchesAfterEndStream) {
  Router router;
  std::string capturedBody;
  router.setPath(http::Method::POST, "/submit", [&capturedBody](const HttpRequestView& req) {
    capturedBody = req.body();
    return HttpResponse(201, "created");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  SendRequestWithBody(loop, 1, MakeRequestHeaders("POST", "/submit"), "request body content");

  EXPECT_EQ(capturedBody, "request body content");
  EXPECT_EQ(loop.status(1), "201");
}

TEST(Http2ProtocolHandler, PostWithMultipleDataFramesAccumulatesBody) {
  Router router;
  std::string capturedBody;
  router.setPath(http::Method::POST, "/collect", [&capturedBody](const HttpRequestView& req) {
    capturedBody = req.body();
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeRequestHeaders("POST", "/collect"), false);
  loop.pumpClientToServer();
  for (int idx = 0; idx < 5; ++idx) {
    loop.sendData(1, "chunk" + std::to_string(idx), idx == 4);
    loop.pumpClientToServer();
  }
  loop.pumpServerToClient();

  EXPECT_EQ(capturedBody, "chunk0chunk1chunk2chunk3chunk4");
  EXPECT_EQ(loop.status(1), "200");
}

TEST(Http2ProtocolHandler, PostWithInvalidGzipBodyReturnsError) {
  Router router;
  router.setPath(http::Method::POST, "/submit", [](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.decompression.enable = true;
  loop.connect();

  const std::string_view invalidGzip = "this is not valid gzip data!!!";
  SendRequestWithBody(
      loop, 1,
      MakeRequestHeaders("POST", "/submit",
                         {{http::ContentLength, std::to_string(invalidGzip.size())}, {http::ContentEncoding, "gzip"}}),
      invalidGzip);

  // A decompression failure is an error of the client.
  const std::string status = loop.status(1);
  ASSERT_FALSE(status.empty());
  EXPECT_GE(std::stoi(status), 400);
  EXPECT_LT(std::stoi(status), 500);
}

TEST(Http2ProtocolHandler, RequestBodyAboveMaxBodyBytesIsRefusedWhileReceived) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.maxBodyBytes = 20000;
  loop.connect();

  loop.sendHeaders(1, MakeRequestHeaders("POST", "/upload"), false);
  loop.pumpClientToServer();

  // Within the limit: kept.
  const std::string chunk(16384, 'X');
  loop.sendData(1, chunk, false);
  loop.roundTrip();
  EXPECT_TRUE(loop.clientHeaders.empty());

  // Above it: answered 413 right away, then the stream is reset without error so that the client stops sending.
  loop.sendData(1, chunk, false);
  loop.roundTrip();
  ASSERT_EQ(loop.clientHeaders.size(), 1U);
  EXPECT_EQ(loop.status(1), "413");
  EXPECT_TRUE(loop.clientHeaders.back().endStream);
  EXPECT_EQ(loop.streamResets, (StreamResets{{1U, ErrorCode::NoError}}));
  EXPECT_FALSE(handlerCalled);

  // The connection still serves requests.
  loop.request(3, MakeGetHeaders("/after"));
  EXPECT_TRUE(handlerCalled);
  EXPECT_EQ(loop.status(3), "200");
}

TEST(Http2ProtocolHandler, DeclaredContentLengthAboveMaxBodyBytesIsRefusedBeforeTheBody) {
  Router router;
  int nbHandlerCalls = 0;
  router.setDefault([&nbHandlerCalls](const HttpRequestView&) {
    ++nbHandlerCalls;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.maxBodyBytes = 1000;
  loop.connect();

  uint32_t streamId = 1;
  for (const std::string_view contentLength : {"1001", "99999999999999999999999999"}) {
    loop.request(streamId, MakeRequestHeaders("POST", "/upload", {{"content-length", contentLength}}), false);
    EXPECT_EQ(loop.status(streamId), "413") << contentLength;
    EXPECT_EQ(loop.lastStreamReset(), StreamReset(streamId, ErrorCode::NoError));
    streamId += 2;
  }
  EXPECT_EQ(nbHandlerCalls, 0);

  // Within the limit: the body is received.
  loop.sendHeaders(streamId, MakeRequestHeaders("POST", "/upload", {{"content-length", "1000"}}), false);
  loop.sendData(streamId, std::string(1000, 'b'), true);
  loop.roundTrip();
  EXPECT_EQ(loop.status(streamId), "200");
  EXPECT_EQ(nbHandlerCalls, 1);
}

// The limit of the compressed size of a body to decompress bounds it as the server limit does: from its declared
// content-length, before it is received, else from the DATA frame exceeding it. A body without coding to decode is not
// bounded by it.
TEST(Http2ProtocolHandler, MaxCompressedBytesRefusesABodyToDecompressBeforeItIsReceived) {
  Router router;
  int nbHandlerCalls = 0;
  router.setDefault([&nbHandlerCalls](const HttpRequestView&) {
    ++nbHandlerCalls;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.decompression.enable = true;
  loop.serverConfig.decompression.maxCompressedBytes = 1000;
  loop.connect();

  const auto sendHead = [&loop](uint32_t streamId, std::string_view contentEncoding, std::string_view contentLength) {
    RawChars headers = MakeRequestHeaders("POST", "/upload", {{"content-encoding", contentEncoding}});
    if (!contentLength.empty()) {
      headers.append(MakeHttp1HeaderLine("content-length", contentLength));
    }
    loop.request(streamId, headers, false);
  };
  const auto sendData = [&loop](uint32_t streamId, std::size_t size, bool endStream) {
    loop.sendData(streamId, std::string(size, 'd'), endStream);
    loop.roundTrip();
  };
  const auto expectRefused = [&loop](uint32_t streamId) {
    EXPECT_EQ(loop.status(streamId), "413") << streamId;
    EXPECT_EQ(loop.lastStreamReset(), StreamReset(streamId, ErrorCode::NoError));
  };

  // Declared above it: refused from the headers.
  sendHead(1, "gzip", "1001");
  expectRefused(1);

  // Without content-length: received up to it, refused from the DATA frame exceeding it.
  sendHead(3, "identity, gzip", "");
  sendData(3, 1000, false);
  EXPECT_EQ(loop.clientHeaders.size(), 1U);
  sendData(3, 1, false);
  expectRefused(3);
  EXPECT_EQ(nbHandlerCalls, 0);

  uint32_t streamId = 5;
  for (const std::string_view contentLength : {"1001", ""}) {
    sendHead(streamId, "identity", contentLength);
    sendData(streamId, 1001, true);
    EXPECT_EQ(loop.status(streamId), "200") << contentLength;
    streamId += 2;
  }
  EXPECT_EQ(nbHandlerCalls, 2);
}

TEST(Http2ProtocolHandler, DeclaredContentLengthBodiesAreReceivedWhole) {
  Router router;
  vector<std::string> receivedBodies;
  router.setDefault([&receivedBodies](const HttpRequestView& req) {
    receivedBodies.emplace_back(req.body());
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.maxBodyBytes = 8UL << 20U;
  loop.connect();

  // The declared body is allocated at once up to the connection receive window: bodies below, at and above it.
  const std::size_t connectionWindow = loop.handler.connection().localSettings().connectionWindowSize;
  uint32_t streamId = 1;
  for (const std::size_t bodySize : {
           std::size_t{1},
           std::size_t{180293},
           connectionWindow,
           connectionWindow + 1U,
           ((3U * connectionWindow) + 12345U),
       }) {
    const std::string body = MakePatternedBody(bodySize);
    loop.sendHeaders(streamId, MakeRequestHeaders("POST", "/upload", {{"content-length", std::to_string(bodySize)}}),
                     false);
    loop.pumpClientToServer();

    // In DATA frames of 16 KiB, letting the server return the credit after each.
    static constexpr std::size_t kFrameSize = 16384;
    for (std::size_t pos = 0; pos < bodySize; pos += kFrameSize) {
      const std::string_view frame = std::string_view(body).substr(pos, kFrameSize);
      loop.sendData(streamId, frame, pos + frame.size() == bodySize);
      loop.roundTrip();
    }

    EXPECT_EQ(loop.status(streamId), "200") << bodySize;
    ASSERT_FALSE(receivedBodies.empty());
    EXPECT_EQ(receivedBodies.back(), body) << bodySize;
    streamId += 2;
  }
  EXPECT_EQ(receivedBodies.size(), 5U);
}

// A body received in a single DATA frame, possibly with other frames in the same read, is not copied: the handler reads
// it from the input.
TEST(Http2ProtocolHandler, SingleFrameBodyIsReadFromTheInput) {
  Router router;
  vector<std::string_view> receivedBodies;
  router.setPath(http::Method::POST, "/body", [&receivedBodies](const HttpRequestView& req) {
    EXPECT_FALSE(req.body().empty());
    receivedBodies.push_back(req.body());
    return HttpResponse(200);
  });
  router.setPath(http::Method::POST, "/writer", [&receivedBodies](const HttpRequestView& req, HttpResponseWriter&) {
    receivedBodies.push_back(req.body());
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  uint32_t streamId = 1;
  for (const std::string_view path : {"/body", "/writer"}) {
    const std::string body = MakePatternedBody(5000);
    // Whether the body is in the input it was received with, for the same bytes in one then in two frames.
    for (const bool singleFrame : {true, false}) {
      for (const uint32_t id : {streamId, streamId + 2U}) {
        loop.sendHeaders(id, MakeRequestHeaders("POST", path), false);
        if (!singleFrame) {
          loop.sendData(id, std::string_view(body).substr(0, 1), false);
        }
        loop.sendData(id, std::string_view(body).substr(singleFrame ? 0 : 1), true);
      }
      const auto input = DrainPendingOutput(loop.client);
      const std::string_view inputView(reinterpret_cast<const char*>(input.data()), input.size());
      receivedBodies.clear();
      loop.feedHandler(input);
      ASSERT_EQ(receivedBodies.size(), 2U);
      for (const std::string_view receivedBody : receivedBodies) {
        const auto pos =
            reinterpret_cast<std::uintptr_t>(receivedBody.data()) - reinterpret_cast<std::uintptr_t>(inputView.data());
        EXPECT_EQ(pos < inputView.size(), singleFrame) << path;
        EXPECT_EQ(receivedBody.size(), body.size());
        if (singleFrame) {
          EXPECT_EQ(receivedBody, body);
        }
      }
      loop.pumpServerToClient();
      EXPECT_EQ(loop.status(streamId), "200");
      EXPECT_EQ(loop.status(streamId + 2U), "200");
      streamId += 4;
    }
  }
}

// The empty DATA frames around the body, or making an empty one, change nothing to it.
TEST(Http2ProtocolHandler, EmptyDataFramesAroundTheBody) {
  Router router;
  router.setDefault([](const HttpRequestView& req) { return HttpResponse(200, "<" + std::string(req.body()) + ">"); });
  Http2ProtocolLoopback loop(router);
  loop.connect();

  static constexpr std::string_view kFrames[][3]{
      {"", "", ""}, {"abc", "", ""}, {"", "abc", ""}, {"", "", "abc"}, {"a", "", "bc"}, {"ab", "c", ""},
  };
  uint32_t streamId = 1;
  for (const auto& frames : kFrames) {
    std::string body;
    for (const std::string_view frame : frames) {
      body += frame;
    }
    for (const bool declared : {false, true}) {
      RawChars headers = MakeRequestHeaders("POST", "/");
      if (declared) {
        headers.append(MakeHttp1HeaderLine("content-length", std::to_string(body.size())));
      }
      loop.sendHeaders(streamId, headers, false);
      loop.sendData(streamId, frames[0], false);
      loop.sendData(streamId, frames[1], false);
      loop.sendData(streamId, frames[2], true);
      loop.roundTrip();
      EXPECT_EQ(loop.receivedData(streamId), "<" + body + ">");
      streamId += 2;
    }
  }
}

// RFC 9113 §8.1.1: a content-length that is not a number, or that differs from the sum of the DATA frame lengths
// (checked as they arrive, then when the stream ends, after DATA or trailers), makes the request malformed: its stream
// is reset with PROTOCOL_ERROR, without response, and the connection keeps serving the other streams.
TEST(Http2ProtocolHandler, ContentLengthNotMatchingTheBodyIsMalformed) {
  Router router;
  vector<std::string> receivedBodies;
  router.setDefault([&receivedBodies](const HttpRequestView& req) {
    receivedBodies.emplace_back(req.body());
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  struct Case {
    std::string_view contentLength;
    std::size_t bodySize;  // sent in DATA frames of 16 KiB at most, none with END_STREAM on the HEADERS frame when 0
    bool endWithTrailers;
    bool malformed;
  };
  static constexpr Case kCases[]{
      {"abc", 10, false, true},       {"", 10, false, true},         {"-1", 10, false, true},
      {"1,1", 1, false, true},        {"5", 0, false, true},         {"99999999999999999999999999", 0, false, true},
      {"0", 0, false, false},         {"20000", 32768, false, true}, {"1000", 999, false, true},
      {"1000", 999, true, true},      {"1000", 1000, true, false},   {"1000", 1000, false, false},
      {"40000", 40000, false, false},
  };

  uint32_t streamId = 1;
  for (const Case& testCase : kCases) {
    const std::string body(testCase.bodySize, 'c');
    const bool endStreamOnHeaders = testCase.bodySize == 0 && !testCase.endWithTrailers;

    loop.sendHeaders(streamId, MakeRequestHeaders("POST", "/upload", {{"content-length", testCase.contentLength}}),
                     endStreamOnHeaders);
    static constexpr std::size_t kFrameSize = 16384;
    for (std::size_t pos = 0; pos < body.size(); pos += kFrameSize) {
      const std::string_view frame = std::string_view(body).substr(pos, kFrameSize);
      const bool lastFrame = pos + frame.size() == body.size();
      loop.sendData(streamId, frame, lastFrame && !testCase.endWithTrailers);
    }
    if (testCase.endWithTrailers) {
      loop.sendHeaders(streamId, MakeHeaders({{"x-checksum", "abc123"}}));
    }

    const std::size_t nbResponses = loop.clientHeaders.size();
    const std::size_t nbResets = loop.streamResets.size();
    const std::size_t nbRequests = receivedBodies.size();
    loop.roundTrip();

    if (testCase.malformed) {
      EXPECT_EQ(loop.clientHeaders.size(), nbResponses) << testCase.contentLength;
      ASSERT_EQ(loop.streamResets.size(), nbResets + 1) << testCase.contentLength;
      EXPECT_EQ(loop.streamResets.back(), StreamReset(streamId, ErrorCode::ProtocolError));
      EXPECT_EQ(receivedBodies.size(), nbRequests) << testCase.contentLength;
    } else {
      ASSERT_EQ(loop.clientHeaders.size(), nbResponses + 1) << testCase.contentLength;
      EXPECT_EQ(loop.status(streamId), "200") << testCase.contentLength;
      EXPECT_EQ(loop.streamResets.size(), nbResets) << testCase.contentLength;
      ASSERT_EQ(receivedBodies.size(), nbRequests + 1) << testCase.contentLength;
      EXPECT_EQ(receivedBodies.back(), body);
    }
    streamId += 2;
  }
}

// The header limit of a route is checked for its requests: 431 above it.
TEST(Http2ProtocolHandler, PerRouteMaxHeaderBytes) {
  Router router;
  router.setPath(http::Method::GET, "/small-hdr", [](const HttpRequestView&) { return HttpResponse(200); })
      .maxHeaderBytes(10);
  router.setPath(http::Method::GET, "/ok-hdr", [](const HttpRequestView&) { return HttpResponse(200); })
      .maxHeaderBytes(4096);

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.request(1, MakeGetHeaders("/small-hdr", {{"x-big-header", "this-value-is-way-too-long-for-the-limit"}}));
  EXPECT_EQ(loop.status(1), "431");

  loop.request(3, MakeGetHeaders("/ok-hdr", {{"x-small", "ok"}}));
  EXPECT_EQ(loop.status(3), "200");
}

// The body limit of a route is checked for its requests: 413 above it.
TEST(Http2ProtocolHandler, PerRouteMaxBodyBytes) {
  Router router;
  router.setPath(http::Method::POST, "/small-body", [](const HttpRequestView&) { return HttpResponse(200); })
      .maxBodyBytes(5);
  std::string capturedBody;
  router
      .setPath(http::Method::POST, "/ok-body",
               [&capturedBody](const HttpRequestView& req) {
                 capturedBody = req.body();
                 return HttpResponse(201);
               })
      .maxBodyBytes(1024);

  Http2ProtocolLoopback loop(router);
  loop.connect();

  SendRequestWithBody(loop, 1, MakeRequestHeaders("POST", "/small-body"), "this body is too big for the route limit");
  EXPECT_EQ(loop.status(1), "413");

  SendRequestWithBody(loop, 3, MakeRequestHeaders("POST", "/ok-body"), "small body");
  EXPECT_EQ(capturedBody, "small body");
  EXPECT_EQ(loop.status(3), "201");
}

#ifdef AERONET_ENABLE_ZLIB
// The body limit of a route applies to the body as received, before its decompression, as over HTTP/1.1.
TEST(Http2ProtocolHandler, PerRouteMaxBodyBytesAppliesToTheCompressedBody) {
  const std::string body(5000, 'a');
  const RawChars compressed = ::aeronet::test::Compress(Encoding::gzip, body);
  ASSERT_LT(compressed.size(), body.size());

  std::size_t receivedSize = 0;
  const auto handler = [&receivedSize](const HttpRequestView& req) {
    receivedSize = req.body().size();
    return HttpResponse(200);
  };
  Router router;
  router.setPath(http::Method::POST, "/fits", handler).maxBodyBytes(compressed.size());
  router.setPath(http::Method::POST, "/too-large", handler).maxBodyBytes(compressed.size() - 1U);

  Http2ProtocolLoopback loop(router);
  loop.connect();
  SendRequestWithBody(loop, 1, MakeRequestHeaders("POST", "/fits", {{"content-encoding", "gzip"}}), compressed);
  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(receivedSize, body.size());

  receivedSize = 0;
  SendRequestWithBody(loop, 3, MakeRequestHeaders("POST", "/too-large", {{"content-encoding", "gzip"}}), compressed);
  EXPECT_EQ(loop.status(3), "413");
  // Not decompressed: a body that cannot be is refused for its size too.
  SendRequestWithBody(loop, 5, MakeRequestHeaders("POST", "/too-large", {{"content-encoding", "gzip"}}),
                      std::string(compressed.size(), 'x'));
  EXPECT_EQ(loop.status(5), "413");
  EXPECT_EQ(receivedSize, 0U);
}
#endif

// ============== Expect: 100-continue (RFC 9110 §10.1.1) ==============

// A client waiting for 100 Continue gets it once the server waits for its body, then the final response once the body
// is received, whatever the handler and with or without content-length.
TEST(Http2ProtocolHandler, ExpectContinueIsAnsweredBeforeTheBody) {
  Router router;
  router.setPath(http::Method::POST, "/echo", [](const HttpRequestView& req) { return HttpResponse(req.body()); });
  router.setPath(http::Method::POST, "/stream", [](const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.writeBody(req.body());
    writer.end();
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  uint32_t streamId = 1;
  for (const std::string_view path : {"/echo", "/stream"}) {
    for (const std::string_view expect : {"100-continue", "custom, 100-Continue"}) {
      for (const bool declaresLength : {true, false}) {
        SCOPED_TRACE(std::string(path) + ' ' + std::string(expect) + (declaresLength ? " with" : " without") +
                     " content-length");
        RawChars headers = MakeRequestHeaders("POST", path, {{"expect", expect}});
        if (declaresLength) {
          headers.append(MakeHttp1HeaderLine("content-length", "5"));
        }
        loop.request(streamId, headers, false);
        ASSERT_EQ(StatusesOf(loop, streamId), "100");
        EXPECT_FALSE(loop.clientHeaders.back().endStream);

        loop.sendData(streamId, "hello", true);
        loop.roundTrip();
        EXPECT_EQ(StatusesOf(loop, streamId), "100 200");
        EXPECT_EQ(loop.receivedData(streamId), "hello");
        streamId += 2;
      }
    }
  }
  EXPECT_TRUE(loop.streamResets.empty());
}

// No 100 Continue for a request without content, nor for another expectation.
TEST(Http2ProtocolHandler, No100ContinueWithoutBodyToWaitFor) {
  Router router;
  router.setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Ended with its headers.
  loop.request(1, MakeRequestHeaders("POST", "/", {{"expect", "100-continue"}}));
  EXPECT_EQ(StatusesOf(loop, 1), "200");

  // Declared empty: only the end of the stream is missing.
  loop.request(3, MakeRequestHeaders("POST", "/", {{"expect", "100-continue"}, {"content-length", "0"}}), false);
  EXPECT_EQ(StatusesOf(loop, 3), "");
  loop.sendData(3, "", true);
  loop.roundTrip();
  EXPECT_EQ(StatusesOf(loop, 3), "200");

  SendRequestWithBody(loop, 5, MakeRequestHeaders("POST", "/", {{"expect", "custom"}}), "hello");
  EXPECT_EQ(StatusesOf(loop, 5), "200");
}

// A final status known from the head is sent instead of 100 Continue, so that the client does not send its body for
// nothing: the stream is then reset without error.
TEST(Http2ProtocolHandler, FinalStatusKnownFromHeadIsSentWithout100Continue) {
  Router router;
  int nbHandlerCalls = 0;
  const auto handler = [&nbHandlerCalls](const HttpRequestView&) {
    ++nbHandlerCalls;
    return HttpResponse(200);
  };
  router.setPath(http::Method::GET, "/get-only", handler);
  router.setPath(http::Method::POST, "/http1-only", handler).http2Enable(PathEntryConfig::Http2Enable::Disable);
  router.setPath(http::Method::POST, "/small-header", handler).maxHeaderBytes(10);
  router.setPath(http::Method::POST, "/small-body", handler).maxBodyBytes(4);
  router.setPath(http::Method::POST, "/cors", handler)
      .cors(CorsPolicy(CorsPolicy::Active::On).allowOrigin("https://app.example"));
  router.setPath(http::Method::POST, "/private", handler).before([](HttpRequestView&) {
    return MiddlewareResult::ShortCircuit(HttpResponse(401));
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  vector<std::string> recorded;
  RecordRequests(loop, recorded);

  struct Case {
    std::string_view method;
    std::string_view path;
    std::string_view status;
  };
  uint32_t streamId = 1;
  for (const Case& testCase : {
           Case{"POST", "/missing", "404"},
           Case{"POST", "/get-only", "405"},
           Case{"TRACE", "/get-only", "405"},
           Case{"OPTIONS", "*", "200"},
           Case{"POST", "/http1-only", "404"},
           Case{"POST", "/small-header", "431"},
           Case{"POST", "/small-body", "413"},
           Case{"POST", "/cors", "403"},
           Case{"POST", "/private", "401"},
       }) {
    SCOPED_TRACE(testCase.path);
    recorded.clear();
    loop.request(
        streamId,
        MakeRequestHeaders(testCase.method, testCase.path,
                           {{"expect", "100-continue"}, {"content-length", "5"}, {"origin", "https://evil.example"}}),
        false);
    EXPECT_EQ(StatusesOf(loop, streamId), testCase.status);
    EXPECT_EQ(loop.lastStreamReset(), StreamReset(streamId, ErrorCode::NoError));
    // Recorded once, without body: none of it was received.
    const std::string expected =
        std::string(testCase.method) + ' ' + std::string(testCase.path) + ' ' + std::string(testCase.status) + " 0";
    EXPECT_EQ(recorded, vector<std::string>{expected});
    streamId += 2;
  }
  EXPECT_EQ(nbHandlerCalls, 0);
}

// The request middleware of a request getting 100 Continue runs before it, without the body, and not again once the
// body is received: its parameters are then installed again for the handler.
TEST(Http2ProtocolHandler, RequestMiddlewareRunsOnceBefore100Continue) {
  Router router;
  vector<std::string> middlewareCalls;
  router.addRequestMiddleware([&middlewareCalls](HttpRequestView& req) {
    middlewareCalls.push_back(std::string(req.pathParamValueOrEmpty("id")) + '|' +
                              std::string(req.queryParamValueOrEmpty("q")) + '|' + std::string(req.body()));
    return MiddlewareResult::Continue();
  });
  router.setPath(http::Method::POST, "/items/{id}", [](const HttpRequestView& req) {
    return HttpResponse(std::string(req.pathParamValueOrEmpty("id")) + '|' +
                        std::string(req.queryParamValueOrEmpty("q")) + '|' + std::string(req.body()));
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.request(1, MakeRequestHeaders("POST", "/items/42?q=abc", {{"expect", "100-continue"}}), false);
  EXPECT_EQ(StatusesOf(loop, 1), "100");
  EXPECT_EQ(middlewareCalls, vector<std::string>{"42|abc|"});

  // Another request is routed before the body.
  loop.request(3, MakeRequestHeaders("POST", "/items/7?q=d"));
  EXPECT_EQ(loop.receivedData(3), "7|d|");
  EXPECT_EQ(middlewareCalls, (vector<std::string>{"42|abc|", "7|d|"}));

  loop.sendData(1, "hello", true);
  loop.roundTrip();
  EXPECT_EQ(StatusesOf(loop, 1), "100 200");
  EXPECT_EQ(loop.receivedData(1), "42|abc|hello");
  ASSERT_EQ(middlewareCalls.size(), 2U);

  // The next request, which recycles the request of the previous one, runs it again.
  SendRequestWithBody(loop, 5, MakeRequestHeaders("POST", "/items/5"), "world");
  EXPECT_EQ(loop.receivedData(5), "5||world");
  EXPECT_EQ(middlewareCalls.back(), "5||world");
}

// The route of a request is matched again once its body is received: a router update may have removed it since
// 100 Continue was sent.
TEST(Http2ProtocolHandler, RouteRemovedAfter100ContinueIsAnswered404) {
  Router router;
  bool handlerCalled = false;
  router.setPath(http::Method::POST, "/items/{id}", [&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.request(1, MakeRequestHeaders("POST", "/items/42", {{"expect", "100-continue"}}), false);
  EXPECT_EQ(StatusesOf(loop, 1), "100");

  loop.ctx.router = Router{};
  loop.sendData(1, "hello", true);
  loop.roundTrip();
  EXPECT_EQ(StatusesOf(loop, 1), "100 404");
  EXPECT_FALSE(handlerCalled);
}

// ============== Recorded requests ==============

// The requests that the server answers itself, before their routing, are recorded by the metrics callback and the
// access log, and counted, as over HTTP/1.1.
TEST(Http2ProtocolHandler, RequestsAnsweredBeforeTheirRoutingAreRecorded) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.decompression.enable = true;
  loop.connect();
  vector<std::string> recorded;
  RecordRequests(loop, recorded);

  loop.request(1, MakeGetHeaders("/not-acceptable", {{"accept-encoding", "identity;q=0"}}));
  EXPECT_EQ(loop.status(1), "406");
  EXPECT_EQ(recorded, vector<std::string>{"GET /not-acceptable 406 0"});

  SendRequestWithBody(loop, 3, MakeRequestHeaders("POST", "/unknown-coding", {{"content-encoding", "snappy"}}), "abc");
  EXPECT_EQ(loop.status(3), "415");
  ASSERT_EQ(recorded.size(), 2U);
  EXPECT_EQ(recorded.back(), "POST /unknown-coding 415 3");

  EXPECT_EQ(loop.ctx.stats.totalRequestsServed.load(), 2U);
}

// ============== Request trailers (RFC 9113 §8.1) ==============
// A trailing HEADERS block that ends the stream carries request trailers. The server surfaces them through
// HttpRequestView::trailers() / trailerValueOrEmpty(), and rejects malformed trailing blocks.

TEST(Http2ProtocolHandler, RequestTrailersSurfacedToHandler) {
  Router router;
  std::string seenBody;
  std::string seenChecksum;
  std::string seenSignature;
  int seenTrailerCount = -1;
  router.setPath(http::Method::POST, "/echo", [&](const HttpRequestView& req) {
    seenBody = std::string(req.body());
    seenChecksum = std::string(req.trailerValueOrEmpty("x-checksum"));
    seenSignature = std::string(req.trailerValueOrEmpty("x-signature"));
    seenTrailerCount = static_cast<int>(req.trailers().size());
    return HttpResponse(200, "ok");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // HEADERS and DATA without END_STREAM: the trailing HEADERS block ends the stream.
  loop.sendHeaders(1, MakeRequestHeaders("POST", "/echo"), false);
  loop.sendData(1, "payload", false);
  loop.sendHeaders(1, MakeHeaders({{"x-checksum", "abc123"}, {"x-signature", "sig-42"}}));
  loop.roundTrip();

  EXPECT_EQ(seenBody, "payload");
  EXPECT_EQ(seenChecksum, "abc123");
  EXPECT_EQ(seenSignature, "sig-42");
  EXPECT_EQ(seenTrailerCount, 2);
  EXPECT_EQ(loop.status(1), "200");
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, RequestTrailersWithoutBodyDispatchesEmptyBody) {
  Router router;
  std::string seenBody = "unset";
  std::string seenChecksum;
  router.setPath(http::Method::POST, "/echo", [&](const HttpRequestView& req) {
    seenBody = std::string(req.body());
    seenChecksum = std::string(req.trailerValueOrEmpty("x-checksum"));
    return HttpResponse(200, "ok");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // No body: HEADERS (no END_STREAM) directly followed by the trailing HEADERS block.
  loop.sendHeaders(1, MakeRequestHeaders("POST", "/echo"), false);
  loop.sendHeaders(1, MakeHeaders({{"x-checksum", "no-body"}}));
  loop.roundTrip();

  EXPECT_TRUE(seenBody.empty());
  EXPECT_EQ(seenChecksum, "no-body");
  EXPECT_EQ(loop.status(1), "200");
  EXPECT_TRUE(loop.streamResets.empty());
}

// A trailing HEADERS block that does not end the stream (RFC 9113 §8.1), with a pseudo-header field (RFC 9113 §8.3), or
// with a field forbidden in trailers (RFC 9110 §6.5.1), resets the stream with PROTOCOL_ERROR.
TEST(Http2ProtocolHandler, MalformedRequestTrailersAreRejected) {
  Router router;
  bool handlerCalled = false;
  router.setPath(http::Method::POST, "/echo", [&](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200, "ok");
  });

  for (const http::HeaderView trailer : {http::HeaderView{"x-checksum", "abc123"}, http::HeaderView{":method", "GET"},
                                         http::HeaderView{"authorization", "Bearer token"},
                                         http::HeaderView{"content-length", "0"}, http::HeaderView{"te", "trailers"}}) {
    SCOPED_TRACE(trailer.name);
    Http2ProtocolLoopback loop(router);
    loop.connect();

    loop.sendHeaders(1, MakeRequestHeaders("POST", "/echo"), false);
    loop.sendHeaders(1, MakeHeaders({trailer}), trailer.name != "x-checksum");
    loop.roundTrip();

    EXPECT_FALSE(handlerCalled);
    EXPECT_EQ(loop.lastStreamReset(), StreamReset(1U, ErrorCode::ProtocolError));
  }
}

// ============== Requests without body ==============

// readBody() reads an empty body, as over HTTP/1.1.
TEST(Http2ProtocolHandler, RequestWithoutBodyIsReadAsAnEmptyBody) {
  Router router;
  router
      .setPath(http::Method::GET, "/chunks",
               [](const HttpRequestView& req) {
                 EXPECT_TRUE(req.isBodyReady());
                 EXPECT_FALSE(req.hasMoreBody());
                 return HttpResponse(200);
               })
      .before([](HttpRequestView& req) {
        EXPECT_EQ(req.readBody(), "");
        return MiddlewareResult::Continue();
      });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/chunks"));

  EXPECT_EQ(loop.status(1), "200");
}

// ============== Requests answered before their end ==============

// A response sent before the end of the request completes the exchange: the server then resets the stream with
// NO_ERROR, so that the client stops sending a body that nobody reads (RFC 9113 §8.1), as for a 413 or a redirect.
TEST(Http2ProtocolHandler, EarlyAnswerResetsStreamWithoutErrorSoThatClientStopsSending) {
  for (const EarlyAnswerCase& testCase : kEarlyAnswerCases) {
    SCOPED_TRACE(testCase.description);
    Router router;
    bool handlerCalled = false;
    router.setDefault([&handlerCalled](const HttpRequestView&) {
      handlerCalled = true;
      return HttpResponse(200);
    });
    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.tunnelBridge->resolveInBackground = testCase.resolveInBackground;
    loop.connect();

    SendRequestHeadersAnsweredEarly(loop, testCase);
    loop.pumpServerToClient();

    ASSERT_EQ(loop.clientHeaders.size(), 1U);
    EXPECT_EQ(loop.status(1), testCase.status);
    EXPECT_FALSE(handlerCalled);
    EXPECT_EQ(loop.streamResets, (StreamResets{{1U, ErrorCode::NoError}}));

    // The stream is closed for the client: the rest of the body is not sent.
    EXPECT_EQ(loop.client.sendData(1, AsBytes(std::string(1024UL, 'b')), false), ErrorCode::StreamClosed);
  }
}

// The client sends the rest of its request before it receives the early answer: the server ignores these frames, on a
// stream it reset (RFC 9113 §5.1). They do not reach the handler as DATA of an unknown stream, and the trailers are not
// taken for a new request (without :method, which would reset the stream with PROTOCOL_ERROR).
TEST(Http2ProtocolHandler, RequestFramesSentBeforeEarlyAnswerIsReceivedAreIgnored) {
  for (const EarlyAnswerCase& testCase : kEarlyAnswerCases) {
    SCOPED_TRACE(testCase.description);
    Router router;
    bool handlerCalled = false;
    router.setDefault([&handlerCalled](const HttpRequestView&) {
      handlerCalled = true;
      return HttpResponse(200);
    });
    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.tunnelBridge->resolveInBackground = testCase.resolveInBackground;
    loop.connect();

    SendRequestHeadersAnsweredEarly(loop, testCase);

    // The client did not read the answer yet: it sends the rest of its request.
    loop.sendData(1, std::string(1024, 'b'), false);
    if (testCase.path.empty()) {
      // The client ends its side of the tunnel.
      loop.sendData(1, "", true);
    } else {
      loop.sendHeaders(1, MakeHeaders({{"x-checksum", "abc"}}));
    }
    loop.pumpClientToServer();

    // A single reset: the late frames are not answered with another one. The client, whose stream the answer closes,
    // then ignores it (RFC 9113 §5.1).
    const auto serverOutput = DrainPendingOutput(loop.handler);
    EXPECT_EQ(StreamResetsOf(serverOutput), (StreamResets{{1U, ErrorCode::NoError}}));
    Http2ProtocolLoopback::feedConn(loop.client, serverOutput);

    ASSERT_EQ(loop.clientHeaders.size(), 1U);
    EXPECT_EQ(loop.status(1), testCase.status);
    EXPECT_FALSE(handlerCalled);
    EXPECT_TRUE(loop.streamResets.empty());
    EXPECT_TRUE(loop.client.isOpen());
  }
}

// The reset of a stream answered early waits for the part of the response body held by flow control: it goes out after
// the last DATA frame, instead of cutting the response.
TEST(Http2ProtocolHandler, EarlyAnswerWaitingForCreditResetsStreamAfterItsBody) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kNoCreditClientWindow);
  AnswerEarlyWithoutCredit(loop);

  loop.client.sendWindowUpdate(1, 1024);
  loop.roundTrip();

  EXPECT_EQ(loop.receivedData(1), "Unsupported HTTP method");
  EXPECT_TRUE(loop.lastDataEndsStream());
  EXPECT_EQ(loop.streamResets, (StreamResets{{1U, ErrorCode::NoError}}));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// Valid trailers end the request of a stream whose response waits for credit: they are ignored like its DATA frames,
// the response goes on, and the stream needs no reset once it is sent.
TEST(Http2ProtocolHandler, EarlyAnswerWaitingForCreditIgnoresValidTrailers) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kNoCreditClientWindow);
  AnswerEarlyWithoutCredit(loop);

  loop.request(1, MakeHeaders({{"x-checksum", "abc"}}));
  EXPECT_FALSE(handlerCalled);
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  loop.client.sendWindowUpdate(1, 1024);
  loop.roundTrip();

  EXPECT_EQ(loop.receivedData(1), "Unsupported HTTP method");
  EXPECT_TRUE(loop.lastDataEndsStream());
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// Malformed trailers (RFC 9113 §8.1) still reset the stream, along with the rest of its response.
TEST(Http2ProtocolHandler, EarlyAnswerWaitingForCreditResetsStreamOnMalformedTrailers) {
  struct Case {
    std::string_view name;
    bool endStream;
  };
  for (const Case& testCase : {Case{"x-checksum", false}, Case{":path", true}}) {
    SCOPED_TRACE(testCase.name);
    Router router;
    Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                               Http2ProtocolLoopback::kDefaultBufferBytes, kNoCreditClientWindow);
    AnswerEarlyWithoutCredit(loop);

    loop.request(1, MakeHeaders({{testCase.name, "abc"}}), testCase.endStream);

    EXPECT_TRUE(loop.clientData.empty());
    EXPECT_EQ(loop.streamResets, (StreamResets{{1U, ErrorCode::ProtocolError}}));
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  }
}

// The request of a stream answered early is released, while the stream lives on with the rest of its response (here
// waiting for credit): the DATA frames that the client is still entitled to send on it are ignored, and the connection
// goes on.
TEST(Http2ProtocolHandler, DataFrameOnStreamWithReleasedRequestIsIgnored) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kNoCreditClientWindow);
  AnswerEarlyWithoutCredit(loop);

  loop.sendData(1, "trailing-body-after-reject", true);
  loop.roundTrip();

  // Ignored: no additional response frames, no stream reset, no dispatch to the router.
  EXPECT_EQ(loop.clientHeaders.size(), 1U);
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_FALSE(handlerCalled);

  // A new request on a fresh stream is answered as usual.
  loop.request(3, MakeGetHeaders("/ok"));
  EXPECT_EQ(loop.status(3), "200");
  EXPECT_TRUE(handlerCalled);
}

// A handler answers a request in the HEADERS frame that completes it, before the RST_STREAM that the client sent right
// after is read: the client resets a stream closed by both endpoints, which is ignored and not counted toward
// Http2Config::maxResetStreams. Such resets buy the client nothing over a plain request flood.
TEST(Http2ProtocolHandler, ResetsOfStreamsAlreadyAnsweredDoNotCloseTheConnection) {
  Router router;
  uint32_t nbHandlerCalls = 0;
  router.setDefault([&nbHandlerCalls](const HttpRequestView&) {
    ++nbHandlerCalls;
    return HttpResponse(200, "ok");
  });
  Http2ProtocolLoopback loop(router);
  loop.connect();

  const RawChars headers = MakeGetHeaders("/");
  for (uint32_t idx = 0; idx < kMoreStreamsThanMaxResetStreams; ++idx) {
    const uint32_t streamId = 1U + (2U * idx);
    loop.sendHeaders(streamId, headers);
    loop.client.sendRstStream(streamId, ErrorCode::Cancel);
    loop.roundTrip();
    ASSERT_TRUE(loop.handler.connection().isOpen()) << "stream " << streamId;
  }
  EXPECT_EQ(nbHandlerCalls, kMoreStreamsThanMaxResetStreams);
}

// Neither is the NO_ERROR reset that ends a request answered before its end (RFC 9113 §8.1).
TEST(Http2ProtocolHandler, EarlyAnswersDoNotCountTowardMaxResetStreams) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  Http2ProtocolLoopback loop(router);
  loop.connect();

  const EarlyAnswerCase& unknownMethod = kEarlyAnswerCases[0];
  ASSERT_EQ(unknownMethod.status, "501");
  for (uint32_t idx = 0; idx < kMoreStreamsThanMaxResetStreams; ++idx) {
    const uint32_t streamId = 1U + (2U * idx);
    SendRequestHeadersAnsweredEarly(loop, unknownMethod, streamId);
    loop.pumpServerToClient();
    ASSERT_TRUE(loop.handler.connection().isOpen()) << "stream " << streamId;
  }
  EXPECT_EQ(loop.streamResets.size(), kMoreStreamsThanMaxResetStreams);
  EXPECT_TRUE(std::ranges::all_of(loop.streamResets,
                                  [](const StreamReset& reset) { return reset.second == ErrorCode::NoError; }));
}

// ============== Request recycling ==============
// The requests of closed streams are reused by the next streams (with the capacity of their maps and buffers), which
// must start from a fresh state.

TEST(Http2ProtocolHandler, RecycledRequestStartsFromAFreshState) {
  Router router;
  const HttpRequestView* pFirstRequest = nullptr;
  router.setPath(http::Method::POST, "/items/{id}", [&pFirstRequest](const HttpRequestView& req) {
    pFirstRequest = &req;
    EXPECT_EQ(req.authority(), "example.com");
    EXPECT_EQ(req.headerValueOrEmpty("x-first"), "1");
    EXPECT_EQ(req.queryParamValueOrEmpty("q"), "v");
    EXPECT_EQ(req.pathParamValueOrEmpty("id"), "42");
    EXPECT_EQ(req.trailerValueOrEmpty("x-sum"), "abc");
    EXPECT_EQ(req.body(), "payload");
    return HttpResponse(http::StatusCodeOK);
  });
  const HttpRequestView* pSecondRequest = nullptr;
  router
      .setPath(http::Method::GET, "/second",
               [&pSecondRequest](const HttpRequestView& req) {
                 pSecondRequest = &req;
                 // Nothing is left from the previous request handled by the same object.
                 EXPECT_TRUE(req.authority().empty());
                 EXPECT_EQ(req.scheme(), "http");
                 EXPECT_EQ(req.headers().size(), 1U);
                 EXPECT_EQ(req.headerValueOrEmpty("x-second"), "2");
                 EXPECT_TRUE(req.queryParams().empty());
                 EXPECT_EQ(req.queryParamsRange().begin(), req.queryParamsRange().end());
                 EXPECT_TRUE(req.pathParams().empty());
                 EXPECT_TRUE(req.trailers().empty());
                 EXPECT_TRUE(req.body().empty());
                 EXPECT_FALSE(req.hasMoreBody());
                 // :method GET, :scheme http, :path /second, x-second 2
                 EXPECT_EQ(req.headSpanSize(), std::string_view(":methodGET:schemehttp:path/secondx-second2").size());
                 return HttpResponse(http::StatusCodeOK);
               })
      .maxBodyBytes(1);  // a body left from the previous request would be answered 413

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeRequestHeaders("POST", "/items/42?q=v", {{"x-first", "1"}}), false);
  loop.sendData(1, "payload", false);
  loop.sendHeaders(1, MakeHeaders({{"x-sum", "abc"}}));
  loop.roundTrip();
  EXPECT_EQ(loop.status(1), "200");

  loop.request(3, MakeHeaders({{":method", "GET"}, {":scheme", "http"}, {":path", "/second"}, {"x-second", "2"}}));
  EXPECT_EQ(loop.status(3), "200");

  ASSERT_NE(pFirstRequest, nullptr);
  EXPECT_EQ(pFirstRequest, pSecondRequest);  // the same (recycled) object
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, MoreConcurrentRequestsThanRecycledOnes) {
  Router router;
  router.setPath(http::Method::POST, "/echo",
                 [](const HttpRequestView& req) { return HttpResponse(http::StatusCodeOK, req.body()); });

  // Without recycling, with fewer recycled requests than requests at the same time, and with more.
  for (const uint8_t maxRecycledRequests : {uint8_t{0}, uint8_t{8}, uint8_t{255}}) {
    Http2ProtocolLoopback loop(router);
    loop.serverConfig.http2.maxRecycledRequests = maxRecycledRequests;
    loop.connect();

    // Requests receiving their bodies at the same time: some are released, the other ones reused by the next round.
    // Each request must see its own headers and body.
    static constexpr uint32_t kNbStreams = 12;
    uint32_t streamId = 1;
    for (int round = 0; round < 3; ++round) {
      if (round == 2) {
        // The limit is read on each release: lowered below the requests kept, these are reused first.
        loop.serverConfig.http2.maxRecycledRequests = std::min<uint8_t>(maxRecycledRequests, 2);
      }
      const uint32_t firstStreamId = streamId;
      for (uint32_t idx = 0; idx < kNbStreams; ++idx, streamId += 2) {
        loop.sendHeaders(streamId,
                         MakeHeaders({
                             {":method", "POST"},
                             {":scheme", "https"},
                             {":path", "/echo"},
                             {"x-stream", std::to_string(streamId)},
                         }),
                         false);
        loop.sendData(streamId, "body-", false);
      }
      loop.pumpClientToServer();
      for (uint32_t id = firstStreamId; id != streamId; id += 2) {
        loop.sendData(id, std::to_string(id) + std::string(id, 'x'), true);
      }
      loop.roundTrip();

      for (uint32_t id = firstStreamId; id != streamId; id += 2) {
        EXPECT_EQ(loop.status(id), "200");
        EXPECT_EQ(loop.receivedData(id), "body-" + std::to_string(id) + std::string(id, 'x'));
      }
    }
    EXPECT_TRUE(loop.streamResets.empty());
  }
}

TEST(Http2ProtocolHandler, RecycledRequestReleasesItsLargeBuffers) {
  Router router;
  router.setPath(http::Method::POST, "/size", [](const HttpRequestView& req) {
    return HttpResponse(http::StatusCodeOK, std::to_string(req.body().size()));
  });
  router.setPath(http::Method::GET, "/count", [](const HttpRequestView& req) {
    return HttpResponse(http::StatusCodeOK, std::to_string(req.headers().size()));
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  const auto post = [&loop](uint32_t streamId, std::size_t bodySize) {
    loop.sendHeaders(streamId, MakeHeaders({{":method", "POST"}, {":scheme", "https"}, {":path", "/size"}}), false);
    loop.sendData(streamId, std::string(bodySize, 'b'), true);
    loop.roundTrip();
    EXPECT_EQ(loop.receivedData(streamId), std::to_string(bodySize));
  };
  const auto get = [&loop](uint32_t streamId, int nbHeaders) {
    RawChars hdrs = MakeGetHeaders("/count");
    for (int idx = 0; idx < nbHeaders; ++idx) {
      hdrs.append(MakeHttp1HeaderLine("x-h" + std::to_string(idx), "v"));
    }
    loop.request(streamId, hdrs);
    EXPECT_EQ(loop.receivedData(streamId), std::to_string(nbHeaders));
  };

  post(1, 20000);  // a body buffer too large to be kept
  get(3, 100);     // a header map too large to be kept

  // A header list above the limit is refused without being stored, but the Huffman decoding of its value (which the
  // dynamic table may need) grows the storage of the decoder: the next request takes this storage over, too large to be
  // kept once recycled.
  loop.request(5, MakeGetHeaders("/count", {{"x-huge", std::string(20000, 'h')}}));
  EXPECT_EQ(loop.lastStreamReset(), StreamReset(5U, ErrorCode::EnhanceYourCalm));
  get(7, 1);

  // The next requests reuse the recycled ones.
  post(9, 10);
  get(11, 2);
  EXPECT_EQ(loop.status(11), "200");
}

}  // namespace aeronet::http2
