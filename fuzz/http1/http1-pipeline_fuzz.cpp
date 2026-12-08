#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router.hpp"
#include "aeronet/toupperlower.hpp"
#include "http1-fuzz-dictionary.hpp"
#include "http1-protocol-loopback.hpp"
#include "http1-response-parser.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

namespace aeronet {
namespace {

using namespace std::string_view_literals;

// The server configuration fields that change how the requests are framed and answered.
struct ServerSetup {
  uint32_t maxHeaderBytes;
  uint32_t maxBodyBytes;
  uint32_t maxPerEventReadBytes;  // the fairness budget, deferring the input of the connection
  uint32_t maxRequestsPerConnection;
  bool enableKeepAlive;
  bool mergeUnknownRequestHeaders;
  bool enableTrace;
  bool decompressBodies;
};

// Bounds the decompressed request bodies, streamed beyond kStreamingDecompressionThreshold bytes.
constexpr std::size_t kMaxDecompressedBytes = 64U << 10U;
constexpr std::size_t kStreamingDecompressionThreshold = 512;

HttpServerConfig MakeConfig(const ServerSetup& setup) {
  HttpServerConfig config;
  config.maxHeaderBytes = setup.maxHeaderBytes;
  config.maxBodyBytes = setup.maxBodyBytes;
  config.minReadChunkBytes = std::min<uint32_t>(config.minReadChunkBytes, setup.maxPerEventReadBytes);
  config.maxPerEventReadBytes = setup.maxPerEventReadBytes;
  config.maxRequestsPerConnection = setup.maxRequestsPerConnection;
  config.enableKeepAlive = setup.enableKeepAlive;
  config.mergeUnknownRequestHeaders = setup.mergeUnknownRequestHeaders;
  config.traceMethodPolicy = setup.enableTrace ? HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS
                                               : HttpServerConfig::TraceMethodPolicy::Disabled;
  config.decompression.enable = setup.decompressBodies;
  config.decompression.maxDecompressedBytes = kMaxDecompressedBytes;
  config.decompression.streamingDecompressionThresholdBytes = kStreamingDecompressionThreshold;
  config.validate();
  return config;
}

// A header or trailer field of a request, sorted by name then value.
struct FieldView {
  auto operator<=>(const FieldView&) const = default;

  std::string_view name;
  std::string_view value;
};

// What the server parsed of a request: its method, target, header fields and trailers (sorted), and body.
std::string Describe(const HttpRequestView& req, std::string_view body) {
  std::string out(http::MethodToStr(req.method()));
  out.append(" ").append(req.path());
  for (const auto& [key, value] : req.queryParamsRange()) {
    out.append(" q:").append(key).append("=").append(value);
  }
  std::vector<FieldView> fields;
  const auto appendSorted = [&fields, &out](const auto& fieldRange, std::string_view prefix) {
    fields.clear();
    for (const auto& [name, value] : fieldRange) {
      fields.emplace_back(name, value);
    }
    std::ranges::sort(fields);
    for (const FieldView& field : fields) {
      out.append(prefix).append(field.name).append(":").append(field.value);
    }
  };
  appendSorted(req.headers(), " h:");
  appendSorted(req.trailers(), " t:");
  out.append(" b:").append(body);
  return out;
}

// The routes of the fuzzed server, answering what they parsed of their requests: a handler, a streaming handler and an
// async handler reading its body as it is received.
Router FuzzRouter() {
  Router router;
  router.setPath(http::kAllMethods, "/echo",
                 [](const HttpRequestView& req) { return HttpResponse(Describe(req, req.body())); });
  router.setPath(http::kAllMethods, "/stream",
                 StreamingHandler{[](const HttpRequestView& req, HttpResponseWriter& writer) {
                   const std::string description = Describe(req, req.body());
                   writer.status(http::StatusCodeOK);
                   writer.writeBody(std::string_view(description).substr(0, description.size() / 2U));
                   writer.writeBody(std::string_view(description).substr(description.size() / 2U));
                   writer.trailerAddLine("x-size", std::string_view(std::to_string(description.size())));
                   writer.end();
                 }});
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  router.setPath(http::kAllMethods, "/async", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    std::string body;
    while (req.hasMoreBody()) {
      const std::string_view chunk = co_await req.readBodyAsync();
      if (chunk.empty()) {
        break;
      }
      body.append(chunk);
    }
    co_return HttpResponse(Describe(req, body));
  });
#endif
  return router;
}

// A final response, as the server records it: its status, and whether its request is a HEAD one (without content).
struct ServerEvent {
  http::StatusCode status;
  bool headRequest;
};

// A header field of a response, in its order.
struct HeaderField {
  bool operator==(const HeaderField&) const = default;

  std::string name;
  std::string value;
};

// A final response, as the client parses it.
struct ParsedResponse {
  bool operator==(const ParsedResponse&) const = default;

  http::StatusCode status{};
  std::vector<HeaderField> headers;
  std::string body;
};

void PrintTo(const ServerEvent& event, std::ostream* os) { *os << event.status << (event.headRequest ? " HEAD" : ""); }

void PrintTo(const ParsedResponse& response, std::ostream* os) {
  *os << response.status << ", headers";
  for (const auto& [name, value] : response.headers) {
    *os << ' ' << ::testing::PrintToString(name) << ':' << ::testing::PrintToString(value);
  }
  *os << ", body " << ::testing::PrintToString(response.body);
}

// What the server answered to a connection.
struct ServedConnection {
  std::vector<ServerEvent> events;
  std::vector<ParsedResponse> responses;
};

// Whether the server closes the connection after 'resp' (RFC 9112 §9.6).
bool ConnectionCloses(const HttpResponse& resp) {
  std::string connection(resp.headerValueOrEmpty(http::Connection));
  std::ranges::transform(connection, connection.begin(), [](char ch) { return tolower(ch); });
  return connection.contains("close");
}

// Parses the output of the server, as its client would: the final responses to the requests whose events the server
// recorded (the interim ones skipped), each one complete, in this order, with the recorded status, and nothing else but
// the 100 Continue of a last request waiting for its body on a connection left open.
std::vector<ParsedResponse> ParseOutput(std::string_view output, const std::vector<ServerEvent>& events) {
  static constexpr std::size_t kNoLimit = std::numeric_limits<std::size_t>::max();
  std::vector<ParsedResponse> responses;
  RawChars bodyBuf;
  Http1ResponseParser parser(bodyBuf);
  RawChars buffer(output);
  bool closed = false;
  for (const ServerEvent& event : events) {
    parser.reset(event.headRequest);
    HttpResponse resp;
    // Parsed in place: the receive buffer is not taken over by the response.
    const std::span<char> received(buffer.data(), buffer.size());
    Http1ResponseParser::Status status = parser.parse(received, /*eof=*/false, resp, kNoLimit);
    if (status == Http1ResponseParser::Status::NeedMore) {
      status = parser.parse(received, /*eof=*/true, resp, kNoLimit);
    }
    if (status != Http1ResponseParser::Status::Complete) {
      ADD_FAILURE() << "response " << responses.size() << " to " << ::testing::PrintToString(event)
                    << " not parsed: status " << static_cast<int>(status);
      return responses;
    }
    ParsedResponse& response = responses.emplace_back();
    response.status = resp.status();
    for (const auto& [name, value] : resp.headers()) {
      response.headers.emplace_back(std::string(name), std::string(value));
    }
    response.body = resp.bodyInMemory();
    EXPECT_EQ(response.status, event.status) << "response " << responses.size() - 1U;
    buffer.erase_front(parser.consumed());
    if (ConnectionCloses(resp)) {
      closed = true;
      break;
    }
  }
  EXPECT_EQ(responses.size(), events.size()) << "responses closing the connection before the last one";
  const std::string_view rest(buffer.data(), buffer.size());
  EXPECT_TRUE(rest.empty() || (!closed && rest == "HTTP/1.1 100 Continue\r\n\r\n"))
      << "bytes after the responses: " << ::testing::PrintToString(rest);
  return responses;
}

// Serves 'input' received in reads of 'readSizes' bytes (the rest in a last read), its client then closing the
// connection.
ServedConnection Serve(std::string_view input, const std::vector<uint16_t>& readSizes, const ServerSetup& setup) {
  ServedConnection served;
  test::Http1ProtocolLoopback loop(MakeConfig(setup), FuzzRouter());
  loop.ctx.callbacks.metrics = [&served](const RequestMetrics& metrics) {
    served.events.push_back({.status = metrics.status, .headRequest = metrics.method == http::Method::HEAD});
  };
  loop.ctx.callbacks.parserErr = [&served, &loop](http::StatusCode status) {
    // As the server, which answers a request whose request line is not parsed with the method of the previous one.
    served.events.push_back({.status = status, .headRequest = loop.state().request.method() == http::Method::HEAD});
  };
  auto readSizeIt = readSizes.begin();
  while (!input.empty()) {
    const std::size_t readSize =
        readSizeIt == readSizes.end() ? input.size() : std::min<std::size_t>(*readSizeIt++, input.size());
    loop.feed(input.substr(0, readSize));
    input.remove_prefix(readSize);
  }
  loop.closeClient();
  EXPECT_TRUE(loop.closed()) << "the connection is not closed after its client";
  served.responses = ParseOutput(loop.takeOutput(), served.events);
  return served;
}

// Whether a request of 'input' may wait for 100 Continue: its final response then depends on whether its body is
// received with its head (a request answered without its body closes the connection, its body not being read).
bool MayExpectContinue(std::string_view input) {
  static constexpr std::string_view k100Continue = "100-continue";
  return std::ranges::search(input, k100Continue, [](char lhs, char rhs) { return tolower(lhs) == rhs; }).size() != 0;
}

// Whether 'input' holds a run of empty lines of maxHeaderBytes or more: before a request line, they count toward
// maxHeaderBytes only until it follows them (the server answers 431 once their bytes received alone, the CR of another
// one included, exceed it), so its response depends on whether it is received with them.
bool HasLongEmptyLineRun(std::string_view input, uint32_t maxHeaderBytes) {
  std::size_t runSize = 0;
  for (std::size_t pos = 0; pos + 1 < input.size();) {
    if (input[pos] == '\r' && input[pos + 1] == '\n') {
      runSize += http::CRLF.size();
      pos += http::CRLF.size();
      if (runSize >= maxHeaderBytes) {
        return true;
      }
    } else {
      runSize = 0;
      ++pos;
    }
  }
  return false;
}

// The requests of a connection are answered the same way whatever the reads they are received in (unless they wait for
// 100 Continue, or follow a long run of empty lines), each response being well framed with the status recorded by the
// server.
void SplitReadsServeLikeOneRead(const std::string& input, const std::vector<uint16_t>& readSizes,
                                const ServerSetup& setup) {
  const ServedConnection whole = Serve(input, {}, setup);
  const ServedConnection split = Serve(input, readSizes, setup);
  if (!MayExpectContinue(input) && !HasLongEmptyLineRun(input, setup.maxHeaderBytes)) {
    // Not whether the request answered by an error is a HEAD one: its request line may be parsed with the whole input
    // only, its simple error response having no content anyway.
    const auto statusOf = [](const ServerEvent& event) { return event.status; };
    EXPECT_TRUE(std::ranges::equal(split.events, whole.events, {}, statusOf, statusOf))
        << ::testing::PrintToString(split.events) << " vs " << ::testing::PrintToString(whole.events);
    EXPECT_EQ(split.responses, whole.responses);
  }
}

constexpr ServerSetup kDefaultSetup{
    .maxHeaderBytes = 8192,
    .maxBodyBytes = 1U << 20U,
    .maxPerEventReadBytes = 128U << 10U,
    .maxRequestsPerConnection = 100,
    .enableKeepAlive = true,
    .mergeUnknownRequestHeaders = true,
    .enableTrace = true,
    .decompressBodies = true,
};

// Requests of the unit tests (pipelined, chunked with trailers, compressed, expecting 100 Continue, malformed,
// smuggling attempts), each of them to the routes of FuzzRouter().
std::vector<std::string> RequestSeeds() {
  std::vector<std::string> seeds{
      "GET /echo?a=1&b= HTTP/1.1\r\nHost: h\r\n\r\nHEAD /echo HTTP/1.1\r\nHost: h\r\n\r\n"
      "POST /stream HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\n\r\nabcGET /missing HTTP/1.1\r\nHost: h\r\n\r\n",
      "POST /echo HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n3;ext=1\r\nabc\r\n2\r\nde\r\n0\r\nx-t: "
      "v\r\n\r\n"
      "GET /echo HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\nGET /echo HTTP/1.1\r\nHost: h\r\n\r\n",
      "POST /async HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n"
      "PUT /async HTTP/1.1\r\nHost: h\r\nContent-Length: 4\r\n\r\nbody",
      "POST /echo HTTP/1.1\r\nHost: h\r\nExpect: 100-continue\r\nContent-Length: 2\r\n\r\nok"
      "POST /missing HTTP/1.1\r\nHost: h\r\nExpect: 100-continue\r\nContent-Length: 2\r\n\r\nok",
      "POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 4\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
      "POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 4\r\nContent-Length: 5\r\n\r\nabcde",
      "POST /echo HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: gzip, chunked\r\n\r\n0\r\n\r\n",
      "GET /echo HTTP/1.0\r\n\r\nGET /echo HTTP/1.0\r\nConnection: keep-alive\r\n\r\n",
      "\r\n\r\nGET /echo HTTP/1.1\r\nHost: h\r\n\r\n",
      "OPTIONS * HTTP/1.1\r\nHost: h\r\n\r\nOPTIONS /echo HTTP/1.1\r\nHost: h\r\n\r\n",
      "TRACE /echo HTTP/1.1\r\nHost: h\r\nx-a: 1\r\n\r\n",
      "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n",
      "GET http://h/echo?x HTTP/1.1\r\nHost: other\r\n\r\n",
      "GET /echo HTTP/1.1\r\nHost: h\r\nx-a: 1\r\nX-A: 2\r\nCookie: a=1\r\nCookie: b=2\r\n\r\n",
      "GET /echo HTTP/1.1\r\nHost: h\r\n x-folded: 1\r\n\r\n",
      "GET /echo HTTP/1.1\nHost: h\n\n",
      "HEAD /echo HTTP/1.\nHost: h\r\n x-folded: 1\r\n\r\n",
      "POST /echo HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\nFFFFFFFFFFFFFFFFF\r\n",
      "GET /echo HTTP/1.1\r\nHost: h\r\nExpect: something\r\n\r\n",
      // Findings: a bare LF starting the trailers or in a trailer line was rejected with a message depending on the
      // reads.
      std::string("POST / HTTP/1.1\r\nHost:\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\n\0"sv),
      "POST /echo HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nx-a: 1\nb\r\n\r\n",
      // A last request whose client closes the connection while it waits for its body after 100 Continue.
      "GET /echo HTTP/1.1\r\nHost: h\r\n\r\nPOST /echo HTTP/1.1\r\nHost: h\r\nExpect: 100-continue\r\nContent-Length: "
      "2\r\n\r\n",
  };
  // Empty lines before a request line, beyond the head limit of the small limits setup when received alone.
  std::string emptyLines("GET /echo HTTP/1.1\r\nHost: h\r\n\r\n");
  for (int idx = 0; idx < 70; ++idx) {
    emptyLines.append(http::CRLF);
  }
  emptyLines.append("GET /echo HTTP/1.1\r\nHost: h\r\n\r\n");
  seeds.push_back(std::move(emptyLines));
  const std::string payload = test::MakePatternedPayload(2048);
  const std::string zeros(2U * kMaxDecompressedBytes, '\0');
  for (const Encoding encoding : test::SupportedEncodings()) {
    const std::string_view coding = GetEncodingStr(encoding);
    for (const std::string_view body : {std::string_view(payload), std::string_view(zeros)}) {
      const RawChars compressed = test::Compress(encoding, body);
      std::string request("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Encoding: ");
      request.append(coding)
          .append("\r\nContent-Length: ")
          .append(std::to_string(compressed.size()))
          .append("\r\n\r\n");
      request.append(std::string_view(compressed));
      seeds.push_back(std::move(request));
    }
  }
  return seeds;
}

std::vector<std::tuple<std::string, std::vector<uint16_t>, ServerSetup>> SplitSeeds() {
  std::vector<std::tuple<std::string, std::vector<uint16_t>, ServerSetup>> seeds;
  ServerSetup smallLimits = kDefaultSetup;
  smallLimits.maxHeaderBytes = 128;
  smallLimits.maxBodyBytes = 16;
  smallLimits.maxPerEventReadBytes = 64;
  smallLimits.maxRequestsPerConnection = 2;
  smallLimits.mergeUnknownRequestHeaders = false;
  smallLimits.enableTrace = false;
  for (std::string& request : RequestSeeds()) {
    const auto half = static_cast<uint16_t>(std::min<std::size_t>(request.size() / 2U, 1024U));
    seeds.emplace_back(request, std::vector<uint16_t>{half}, kDefaultSetup);
    seeds.emplace_back(request, std::vector<uint16_t>(std::min<std::size_t>(request.size(), 256U), 1), kDefaultSetup);
    seeds.emplace_back(std::move(request), std::vector<uint16_t>{7, 100}, smallLimits);
  }
  return seeds;
}

FUZZ_TEST(Http1PipelineFuzz, SplitReadsServeLikeOneRead)
    .WithDomains(fuzztest::String().WithDictionary(fuzz::Http1Dictionary()),
                 fuzztest::VectorOf(fuzztest::InRange<uint16_t>(1, 1024)),
                 fuzztest::StructOf<ServerSetup>(fuzztest::InRange<uint32_t>(128U, 16384U),
                                                 fuzztest::InRange<uint32_t>(1U, 1U << 20U),
                                                 fuzztest::InRange<uint32_t>(1U, 1U << 17U),
                                                 fuzztest::InRange<uint32_t>(1U, 1000U), fuzztest::Arbitrary<bool>(),
                                                 fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(),
                                                 fuzztest::Arbitrary<bool>()))
    .WithSeeds(SplitSeeds);

}  // namespace
}  // namespace aeronet
