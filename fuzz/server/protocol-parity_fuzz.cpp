#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <ostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/log.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/reserved-headers.hpp"
#include "aeronet/router-config.hpp"
#include "aeronet/router.hpp"
#include "connection-loopback.hpp"
#include "fuzz-router.hpp"
#include "http2/http2-fuzz-peer.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

// The same requests served over HTTP/1.1 and over HTTP/2, by two servers with the same configuration, routes,
// middleware and handlers: the application must not see any difference, nor the client but for the framing of the
// messages.
namespace aeronet::fuzz {
namespace {

using http2::fuzz::Field;

// ---- The requests, and what the handlers answer

// What the handler of a request does.
struct ResponsePlan {
  uint8_t status;       // among kStatuses
  uint8_t contentType;  // among kContentTypes
  uint8_t bodyKind;     // see MakeResponse()
  std::vector<Field> fields;
  std::vector<std::string> body;  // its parts, each one repeated 'repeat' times
  uint8_t repeat;
  std::vector<Field> trailers;
  bool fromRequest;      // built with HttpRequestView::makeResponse(), which may compress the body as it is appended
  bool fieldsAfterBody;  // a header set after the body, as an ETag computed from it
  bool declaresLength;   // a streamed response with a Content-Length
  bool shortCircuited;   // answered by the request middleware
  bool throws;           // after its response is built, or once the first part of its body is written
  bool readsInChunks;    // reads the body of the request with readBody() or readBodyAsync() instead of at once
};

struct RequestPlan {
  uint8_t method;       // among kMethods
  uint8_t route;        // among kRoutes
  std::string pathEnd;  // appended to the route: the rest of the path, the query
  std::vector<Field> fields;
  std::vector<std::string> body;
  std::vector<Field> trailers;
  uint8_t encoding;  // of the body, among the supported ones, identity otherwise
  bool lengthKnown;  // with a Content-Length (unless it has trailers), chunked over HTTP/1.1 otherwise
  bool expectContinue;
  bool bodyReadApart;  // received after the head has been processed
  ResponsePlan response;
};

constexpr http::Method kMethods[]{http::Method::GET,   http::Method::HEAD,   http::Method::POST,
                                  http::Method::PUT,   http::Method::DELETE, http::Method::OPTIONS,
                                  http::Method::PATCH, http::Method::TRACE};

constexpr std::string_view kRoutes[]{"/buffered", "/streamed", "/async",    "/cors",    "/limited",
                                     "/users/",   "/slash/",   "/get-only", "/missing", "*"};

constexpr http::StatusCode kStatuses[]{200, 201, 204, 205, 206, 301, 304, 400, 404, 416, 500, 503};

constexpr std::string_view kContentTypes[]{"text/plain", "application/json", "text/html; charset=utf-8", "image/png"};

constexpr std::size_t kLimitedBodyBytes = 16;

// The chunks of the bodies read with readBody().
constexpr std::size_t kReadBodyBytes = 100;

// The fields that frame the messages of each protocol, or that describe its connections.
constexpr std::string_view kFramingFields[]{"connection",       "content-length", "host",    "keep-alive",
                                            "proxy-connection", "trailer",        "upgrade", "transfer-encoding"};

// Added to the responses by the response middleware.
constexpr LowerAsciiKey kMiddlewareField = "x-middleware";

bool IsFramingField(std::string_view name) { return std::ranges::contains(kFramingFields, name); }

// ---- The server

struct ServerSetup {
  uint32_t maxBodyBytes;
  uint32_t minCompressedBytes;
  uint8_t trailingSlashPolicy;  // among RouterConfig::TrailingSlashPolicy
  bool mergeUnknownRequestHeaders;
  bool decompressBodies;
  bool varyUncompressed;
  bool defaultCors;
  bool redirectsToHttps;
  bool responseMiddlewareSetsStatus;
};

HttpServerConfig MakeConfig(const ServerSetup& setup) {
  HttpServerConfig config;
  // The limits of the size of a head are not compared: each protocol counts it its own way.
  static constexpr uint32_t kMaxHeadBytes = 1U << 20U;
  config.maxHeaderBytes = kMaxHeadBytes;
  config.http2.maxHeaderListSize = kMaxHeadBytes;
  // A request fits in a read: HTTP/1.1 runs the async handlers, and the middleware before them, once its head is read.
  config.minReadChunkBytes = config.maxPerEventReadBytes;
  config.maxBodyBytes = setup.maxBodyBytes;
  config.mergeUnknownRequestHeaders = setup.mergeUnknownRequestHeaders;
  config.http2.mergeUnknownRequestHeaders = setup.mergeUnknownRequestHeaders;
  config.compression.minBytes = setup.minCompressedBytes;
  config.compression.addVaryAcceptEncodingToUncompressed = setup.varyUncompressed;
  config.decompression.enable = setup.decompressBodies;
  config.decompression.maxDecompressedBytes = 64U << 10U;
  if (setup.redirectsToHttps) {
    config.httpsRedirect.targetPort = 8443;
  }
  config.validate();
  return config;
}

// What the application saw of a request, and the plan of its response, shared by the handlers of a server.
struct Application {
  const ResponsePlan* pPlan{nullptr};
  std::string seen;
  std::string readBody;
  bool responseMiddlewareSetsStatus{false};
};

void AddFields(auto& response, const std::vector<Field>& fields) {
  for (const auto& [name, value] : fields) {
    response.headerAddLine(LowerAsciiKey(std::string_view(name)), value);
  }
}

void AddTrailers(auto& response, const std::vector<Field>& trailers) {
  for (const auto& [name, value] : trailers) {
    response.trailerAddLine(LowerAsciiKey(std::string_view(name)), value);
  }
}

std::vector<std::string> BodyParts(const ResponsePlan& plan) {
  std::vector<std::string> parts;
  for (const std::string& part : plan.body) {
    std::string& repeated = parts.emplace_back();
    for (uint32_t idx = 0; idx < plan.repeat; ++idx) {
      repeated.append(part);
    }
  }
  return parts;
}

HttpResponse MakeResponse(const HttpRequestView& req, const ResponsePlan& plan) {
  const http::StatusCode status = kStatuses[plan.status % std::size(kStatuses)];
  const std::string_view contentType = kContentTypes[plan.contentType % std::size(kContentTypes)];
  HttpResponse response = plan.fromRequest ? req.makeResponse(status) : HttpResponse(status);
  if (!plan.fieldsAfterBody) {
    AddFields(response, plan.fields);
  }
  std::string whole;
  switch (plan.bodyKind % 4U) {
    case 0:
      break;
    case 1:
      for (const std::string& part : BodyParts(plan)) {
        response.bodyAppend(part, contentType);
      }
      break;
    case 2:
      for (const std::string& part : BodyParts(plan)) {
        whole.append(part);
      }
      response.body(std::move(whole), contentType);
      break;
    default:
      for (const std::string& part : BodyParts(plan)) {
        whole.append(part);
      }
      response.body(std::string_view(whole), contentType);
      break;
  }
  if (plan.fieldsAfterBody) {
    AddFields(response, plan.fields);
  }
  AddTrailers(response, plan.trailers);
  if (plan.throws) {
    throw std::runtime_error("thrown by the handler");
  }
  return response;
}

void WriteResponse(const ResponsePlan& plan, HttpResponseWriter& writer) {
  writer.status(kStatuses[plan.status % std::size(kStatuses)]);
  writer.contentType(kContentTypes[plan.contentType % std::size(kContentTypes)]);
  AddFields(writer, plan.fields);
  const std::vector<std::string> parts = BodyParts(plan);
  if (plan.declaresLength) {
    std::size_t length = 0;
    for (const std::string& part : parts) {
      length += part.size();
    }
    writer.contentLength(length);
  }
  for (const std::string& part : parts) {
    writer.writeBody(std::string_view(part));
    if (plan.throws) {
      throw std::runtime_error("thrown by the streaming handler");
    }
  }
  AddTrailers(writer, plan.trailers);
  writer.end();
}

Router MakeRouter(const ServerSetup& setup, Application& app) {
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://app.example")
      .allowCredentials(true)
      .allowMethods(http::Method::GET | http::Method::PUT)
      .allowRequestHeader("x-a")
      .exposeHeader("x-b");
  RouterConfig routerConfig;
  routerConfig.withTrailingSlashPolicy(static_cast<RouterConfig::TrailingSlashPolicy>(setup.trailingSlashPolicy));
  if (setup.defaultCors) {
    routerConfig.withDefaultCorsPolicy(CorsPolicy(CorsPolicy::Active::On));
  }
  Router router(std::move(routerConfig));

  const auto see = [&app](const HttpRequestView& req, std::string_view body) {
    app.seen.append("handler ").append(Describe(req, body, kFramingFields));
    for (const auto& [name, value] : req.pathParams()) {
      app.seen.append(" p:").append(name).append("=").append(value);
    }
  };
  // The handlers taking the request by constant reference, the middleware reads its body in chunks.
  const auto bodyOf = [&app](const HttpRequestView& req) {
    return app.pPlan->readsInChunks ? std::string_view(app.readBody) : req.body();
  };
  const auto handler = [&app, see, bodyOf](const HttpRequestView& req) {
    see(req, bodyOf(req));
    return MakeResponse(req, *app.pPlan);
  };
  router.setPath(http::kAllMethods, "/buffered", RequestHandler(handler));
  router.setPath(http::kAllMethods, "/cors", RequestHandler(handler)).cors(std::move(cors));
  router.setPath(http::kAllMethods, "/limited", RequestHandler(handler)).maxBodyBytes(kLimitedBodyBytes);
  router.setPath(http::kAllMethods, "/users/{id}/orders/{order}", RequestHandler(handler));
  router.setPath(http::kAllMethods, "/slash/", RequestHandler(handler));
  router.setPath(http::Method::GET, "/get-only", RequestHandler(handler));
  router.setPath(http::kAllMethods, "/streamed",
                 StreamingHandler{[&app, see, bodyOf](const HttpRequestView& req, HttpResponseWriter& writer) {
                   see(req, bodyOf(req));
                   WriteResponse(*app.pPlan, writer);
                 }});
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  router.setPath(http::kAllMethods, "/async", [&app, see](HttpRequestView& req) -> RequestTask<HttpResponse> {
    if (app.pPlan->readsInChunks) {
      std::string body;
      do {
        body.append(co_await req.readBodyAsync(kReadBodyBytes));
      } while (req.hasMoreBody());
      see(req, body);
    } else {
      see(req, co_await req.bodyAwaitable());
    }
    co_return MakeResponse(req, *app.pPlan);
  });
#endif
  router.addRequestMiddleware([&app](HttpRequestView& req) {
    app.seen.append("middleware ").append(http::MethodToStr(req.method())).append(" ").append(req.path()).append("; ");
    app.readBody.clear();
    if (app.pPlan->readsInChunks && req.isBodyReady() && !req.path().starts_with("/async")) {
      do {
        app.readBody.append(req.readBody(kReadBodyBytes));
      } while (req.hasMoreBody());
    }
    return app.pPlan->shortCircuited ? MiddlewareResult::ShortCircuit(MakeResponse(req, *app.pPlan))
                                     : MiddlewareResult::Continue();
  });
  router.addResponseMiddleware([&app](const HttpRequestView& /*req*/, HttpResponse& response) {
    response.headerAddLine(kMiddlewareField, "1");
    if (app.responseMiddlewareSetsStatus) {
      response.status(http::StatusCodeNotFound);
    }
  });
  return router;
}

// ---- The answers, as received by the client

// The metrics of a request, but what depends on its connection.
struct Metrics {
  http::StatusCode status;
  http::Method method;
  std::string path;
  std::size_t bytesIn;
};

struct Answer {
  std::string seen;
  // The final response, without the framing fields. An interim status, or 0, without final response.
  http::StatusCode status{0};
  std::vector<Field> fields;  // sorted by name, in their order for each name
  // Its value: the server pads it with zeros when it compresses a body (see useLeadingZeroesInContentLength).
  std::optional<std::size_t> contentLength;
  std::string body;
  std::vector<Field> trailers;
  bool complete{false};
  // Its stream was reset for a malformed request.
  bool resetAsMalformed{false};
  std::vector<Metrics> metrics;
};

void PrintFields(const std::vector<Field>& fields, std::ostream* os) {
  for (const auto& [name, value] : fields) {
    *os << "\n    " << name << ": " << ::testing::PrintToString(value);
  }
}

void PrintTo(const Answer& answer, std::ostream* os) {
  *os << "\n  seen: " << ::testing::PrintToString(answer.seen) << "\n  status " << answer.status
      << (answer.complete ? "" : ", incomplete") << ", content-length "
      << (answer.contentLength ? std::to_string(*answer.contentLength) : "none") << ", fields";
  PrintFields(answer.fields, os);
  *os << "\n  body of " << answer.body.size() << " bytes: " << ::testing::PrintToString(answer.body.substr(0, 200))
      << "\n  trailers";
  PrintFields(answer.trailers, os);
  for (const Metrics& metrics : answer.metrics) {
    *os << "\n  metrics: " << metrics.status << ' ' << http::MethodToStr(metrics.method) << ' '
        << ::testing::PrintToString(metrics.path) << ", " << metrics.bytesIn << " bytes in";
  }
}

std::size_t ParseSize(std::string_view digits, int base) {
  std::size_t size = 0;
  const auto [ptr, errc] = std::from_chars(digits.data(), digits.data() + digits.size(), size, base);
  EXPECT_TRUE(errc == std::errc{} && ptr == digits.data() + digits.size()) << ::testing::PrintToString(digits);
  return size;
}

// Adds a field of a response to 'answer', unless it frames the message.
void AddField(Answer& answer, std::string_view name, std::string_view value) {
  if (name == http::ContentLength.get()) {
    EXPECT_FALSE(answer.contentLength.has_value()) << "two content-length fields";
    answer.contentLength = ParseSize(value, 10);
  } else if (!IsFramingField(name)) {
    answer.fields.emplace_back(std::string(name), std::string(value));
  }
}

// The server of a connection, with the application state of its handlers.
class ServedConnection {
 public:
  explicit ServedConnection(const ServerSetup& setup)
      : _app{.responseMiddlewareSetsStatus = setup.responseMiddlewareSetsStatus},
        _loop(MakeConfig(setup), MakeRouter(setup, _app)) {
    _loop.ctx.callbacks.metrics = [this](const RequestMetrics& metrics) {
      _metrics.emplace_back(metrics.status, metrics.method, std::string(metrics.path), metrics.bytesIn);
    };
  }

  ServedConnection(const ServedConnection&) = delete;
  ServedConnection(ServedConnection&&) = delete;
  ServedConnection& operator=(const ServedConnection&) = delete;
  ServedConnection& operator=(ServedConnection&&) = delete;

  ~ServedConnection() { EXPECT_EQ(_loop.nbExceptions(), 0); }

  void startRequest(const ResponsePlan& plan) {
    _app.pPlan = &plan;
    _app.seen.clear();
    _metrics.clear();
  }

  test::ConnectionLoopback& loop() noexcept { return _loop; }

  // Adds what the server recorded of the request to its answer, whose fields it sorts.
  void endRequest(Answer& answer) {
    answer.seen = std::move(_app.seen);
    answer.metrics = std::move(_metrics);
    std::ranges::stable_sort(answer.fields, {}, &Field::name);
    std::ranges::stable_sort(answer.trailers, {}, &Field::name);
  }

 private:
  Application _app;
  std::vector<Metrics> _metrics;
  test::ConnectionLoopback _loop;
};

// ---- A request, in both protocols

struct Request {
  http::Method method;
  std::string target;
  std::vector<Field> fields;
  std::vector<std::string> body;
  std::vector<Field> trailers;
  std::optional<std::size_t> contentLength;
  bool bodyReadApart;
};

void PrintTo(const Request& request, std::ostream* os) {
  *os << http::MethodToStr(request.method) << ' ' << ::testing::PrintToString(request.target) << ", content-length "
      << (request.contentLength ? std::to_string(*request.contentLength) : "none") << ", chunks of";
  for (const std::string& chunk : request.body) {
    *os << ' ' << chunk.size();
  }
  *os << " bytes" << (request.bodyReadApart ? ", read apart" : "") << ", fields";
  PrintFields(request.fields, os);
  *os << "\n  trailers";
  PrintFields(request.trailers, os);
}

// The fields that both protocols can carry with the same meaning: names in lower case, not the framing ones, values
// trimmed, without the control characters that only HTTP/1.1 refuses.
std::vector<Field> CommonFields(const std::vector<Field>& fields) {
  std::vector<Field> common;
  for (const auto& [name, value] : fields) {
    std::string kept;
    std::ranges::copy_if(value, std::back_inserter(kept),
                         [](char ch) { return ch == '\t' || (static_cast<unsigned char>(ch) >= 0x20U && ch != 0x7F); });
    const std::size_t first = std::min(kept.find_first_not_of(" \t"), kept.size());
    kept = kept.substr(first, kept.find_last_not_of(" \t") + 1U - first);
    if (!name.empty() && !IsFramingField(name) && name != http::Expect.get() &&
        !http::IsConnectionSpecificField(name, kept)) {
      common.emplace_back(name, std::move(kept));
    }
  }
  return common;
}

Request MakeRequest(const RequestPlan& plan) {
  Request request;
  request.method = kMethods[plan.method % std::size(kMethods)];
  request.target = kRoutes[plan.route % std::size(kRoutes)];
  if (request.target != "*") {
    // What an HTTP/1.1 request line cannot carry in its target.
    std::ranges::copy_if(plan.pathEnd, std::back_inserter(request.target),
                         [](char ch) { return ch != ' ' && ch != '\r' && ch != '\n'; });
  }
  request.fields = CommonFields(plan.fields);
  request.trailers = CommonFields(plan.trailers);
  // HTTP/1.1 runs the async handlers before the body is received, HTTP/2 after: they are given it at once.
  const bool bodyMayWait = !request.target.starts_with("/async");
  const bool expectContinue = plan.expectContinue && bodyMayWait;
  if (expectContinue) {
    request.fields.emplace_back("expect", "100-continue");
  }
  std::ranges::copy_if(plan.body, std::back_inserter(request.body), [](const auto& chunk) { return !chunk.empty(); });
  const auto& encodings = test::SupportedEncodings();
  if (plan.encoding < encodings.size() && !request.body.empty()) {
    std::string whole;
    for (const std::string& chunk : request.body) {
      whole.append(chunk);
    }
    const RawChars compressed = test::Compress(encodings[plan.encoding], whole);
    const std::string_view bytes = compressed;
    const std::size_t half = bytes.size() / 2U;
    request.body = {std::string(bytes.substr(0, half)), std::string(bytes.substr(half))};
    std::erase_if(request.fields, [](const Field& field) { return field.name == http::ContentEncoding.get(); });
    request.fields.emplace_back("content-encoding", std::string(GetEncodingStr(encodings[plan.encoding])));
  }
  if (plan.lengthKnown && request.trailers.empty()) {
    std::size_t length = 0;
    for (const std::string& chunk : request.body) {
      length += chunk.size();
    }
    request.contentLength = length;
  }
  // A client waiting for 100 Continue: HTTP/2 answers it from the head even when the body follows.
  request.bodyReadApart = expectContinue || (plan.bodyReadApart && bodyMayWait);
  return request;
}

// ---- HTTP/1.1

void AppendLines(std::string& out, const std::vector<Field>& fields) {
  for (const auto& [name, value] : fields) {
    out.append(name).append(": ").append(value).append(http::CRLF);
  }
}

// Takes the next line of 'input', without its CRLF.
std::string_view TakeLine(std::string_view& input) {
  const std::size_t pos = input.find(http::CRLF);
  if (pos == std::string_view::npos) {
    ADD_FAILURE() << "line without end: " << ::testing::PrintToString(input);
    return std::exchange(input, {});
  }
  const std::string_view line = input.substr(0, pos);
  input.remove_prefix(pos + http::CRLF.size());
  return line;
}

// Takes the field lines of 'input', up to the empty line.
std::vector<Field> TakeFields(std::string_view& input) {
  std::vector<Field> fields;
  for (std::string_view line = TakeLine(input); !line.empty(); line = TakeLine(input)) {
    const std::size_t colonPos = line.find(": ");
    if (colonPos == std::string_view::npos) {
      ADD_FAILURE() << "field line " << ::testing::PrintToString(line);
      break;
    }
    fields.emplace_back(std::string(line.substr(0, colonPos)), std::string(line.substr(colonPos + 2U)));
  }
  return fields;
}

// Reads the only final response of 'output', the interim ones skipped (RFC 9112 §6).
Answer ReadHttp1Response(std::string_view output, http::Method method) {
  Answer answer;
  std::vector<Field> fields;
  do {
    const std::string_view statusLine = TakeLine(output);
    if (!statusLine.starts_with("HTTP/1.1 ")) {
      ADD_FAILURE() << "status line " << ::testing::PrintToString(statusLine);
      return answer;
    }
    answer.status = static_cast<http::StatusCode>(ParseSize(statusLine.substr(9, 3), 10));
    fields = TakeFields(output);
  } while (answer.status < http::StatusCodeOK);

  bool chunked = false;
  for (const auto& [name, value] : fields) {
    AddField(answer, name, value);
    chunked = chunked || name == http::TransferEncoding.get();
  }
  answer.complete = true;
  if (method == http::Method::HEAD || answer.status == http::StatusCodeNoContent ||
      answer.status == http::StatusCodeNotModified) {
    // Ended by its head.
  } else if (chunked) {
    EXPECT_FALSE(answer.contentLength.has_value()) << "chunked response with a content-length";
    while (true) {
      if (output.empty()) {
        answer.complete = false;
        break;
      }
      const std::size_t chunkSize = ParseSize(TakeLine(output), 16);
      if (chunkSize == 0) {
        answer.trailers = TakeFields(output);
        break;
      }
      answer.body.append(output.substr(0, chunkSize));
      output.remove_prefix(std::min(chunkSize, output.size()));
      EXPECT_TRUE(TakeLine(output).empty()) << "bytes after a chunk";
    }
  } else if (!answer.contentLength.has_value()) {
    ADD_FAILURE() << "response without framing";
  } else {
    const std::size_t length = *answer.contentLength;
    answer.body = output.substr(0, length);
    answer.complete = answer.body.size() == length;
    output.remove_prefix(answer.body.size());
  }
  EXPECT_TRUE(output.empty()) << "bytes after the response: " << ::testing::PrintToString(output);
  return answer;
}

// A client sending requests over HTTP/1.1, on a new connection each time the server closes the previous one.
class Http1Client {
 public:
  explicit Http1Client(const ServerSetup& setup) : _setup(setup) {}

  Answer send(const Request& request, const ResponsePlan& plan) {
    if (!_connection || _connection->loop().closed() || _connection->loop().state().isAnyCloseRequested()) {
      _connection.emplace(_setup);
    }
    std::string head(http::MethodToStr(request.method));
    head.append(" ").append(request.target).append(" HTTP/1.1\r\nhost: example.com\r\n");
    AppendLines(head, request.fields);
    std::string body;
    const bool chunked = !request.trailers.empty() || (!request.body.empty() && !request.contentLength.has_value());
    if (chunked) {
      head.append("transfer-encoding: chunked\r\n");
      for (const std::string& chunk : request.body) {
        char size[2U * sizeof(std::size_t)];
        const char* const sizeEnd = std::to_chars(std::begin(size), std::end(size), chunk.size(), 16).ptr;
        body.append(std::string_view(size, sizeEnd)).append(http::CRLF).append(chunk).append(http::CRLF);
      }
      body.append("0\r\n");
      AppendLines(body, request.trailers);
      body.append(http::CRLF);
    } else {
      if (request.contentLength.has_value()) {
        head.append("content-length: ").append(std::to_string(*request.contentLength)).append(http::CRLF);
      }
      for (const std::string& chunk : request.body) {
        body.append(chunk);
      }
    }
    head.append(http::CRLF);

    _connection->startRequest(plan);
    test::ConnectionLoopback& loop = _connection->loop();
    if (request.bodyReadApart) {
      loop.feed(head);
      loop.feed(body);
    } else {
      loop.feed(head + body);
    }
    Answer answer = ReadHttp1Response(loop.takeOutput(), request.method);
    _connection->endRequest(answer);
    return answer;
  }

 private:
  const ServerSetup& _setup;
  std::optional<ServedConnection> _connection;
};

// ---- HTTP/2

// A client sending requests over a single HTTP/2 connection.
class Http2Client {
 public:
  explicit Http2Client(const ServerSetup& setup)
      : _connection(setup), _peer(Http2Config{}.headerTableSize), _checker(true, false) {
    _connection.loop().feed(http2::kConnectionPreface);
    // Enough credit for the responses.
    static constexpr uint32_t kWindow = 1U << 30U;
    append(http2::fuzz::SettingsStep{false, {{4, kWindow}}});
    append(http2::fuzz::WindowUpdateStep{0, kWindow});
    exchange();
  }

  Answer send(const Request& request, const ResponsePlan& plan) {
    const uint32_t streamId = _nextStreamId;
    _nextStreamId += 2U;
    std::vector<Field> fields{{":method", std::string(http::MethodToStr(request.method))},
                              {":scheme", "http"},
                              {":authority", "example.com"},
                              {":path", request.target}};
    fields.insert(fields.end(), request.fields.begin(), request.fields.end());
    if (request.contentLength.has_value()) {
      fields.emplace_back("content-length", std::to_string(*request.contentLength));
    }
    _connection.startRequest(plan);
    static constexpr uint16_t kFragmentSize = 16384;
    const bool hasTrailers = !request.trailers.empty();
    append(http2::fuzz::HeadersStep{streamId, request.body.empty() && !hasTrailers, false, 0, 0, kFragmentSize,
                                    std::move(fields)});
    if (request.bodyReadApart) {
      exchange();
    }
    for (std::size_t idx = 0; idx < request.body.size(); ++idx) {
      append(http2::fuzz::DataStep{streamId, idx + 1U == request.body.size() && !hasTrailers, false, 0,
                                   request.body[idx]});
    }
    if (hasTrailers) {
      append(http2::fuzz::HeadersStep{streamId, true, false, 0, 0, kFragmentSize, request.trailers});
    }
    exchange();

    Answer answer = readResponse(streamId);
    _connection.endRequest(answer);
    return answer;
  }

 private:
  template <class Step>
  void append(const Step& step) {
    _peer.append(step, http2::fuzz::kInitialMaxFrameSize, _frames);
  }

  // Sends the frames appended, and reads the ones of the server.
  void exchange() {
    std::span<const std::byte> frames(_frames.data(), _frames.size());
    while (!frames.empty()) {
      const http2::FrameHeader header = http2::ParseFrameHeader(frames);
      _checker.onPeerFrame(header, frames.subspan(http2::FrameHeader::kSize, header.length()));
      frames = frames.subspan(http2::FrameHeader::kSize + header.length());
    }
    _connection.loop().feed({reinterpret_cast<const char*>(_frames.data()), _frames.size()});
    _frames.clear();
    const std::string output = _connection.loop().takeOutput();
    _checker.receive(http2::fuzz::AsBytes(output));
    EXPECT_FALSE(_checker.goAwaySent() || _connection.loop().closed()) << "the connection failed";
  }

  Answer readResponse(uint32_t streamId) {
    Answer answer;
    const auto it = _checker.outcomes().find(streamId);
    if (it == _checker.outcomes().end()) {
      ADD_FAILURE() << "no response on stream " << streamId;
      return answer;
    }
    const http2::fuzz::StreamOutcome& outcome = it->second;
    for (std::string_view block : outcome.fieldBlocks) {
      static constexpr std::string_view kStatusField = ":status: ";
      const bool isTrailers = !block.starts_with(kStatusField);
      if (!isTrailers) {
        answer.status = static_cast<http::StatusCode>(ParseSize(block.substr(kStatusField.size(), 3), 10));
        block.remove_prefix(kStatusField.size() + 4U);
        if (answer.status < http::StatusCodeOK) {
          continue;
        }
      }
      while (!block.empty()) {
        const std::string_view line = block.substr(0, block.find('\n'));
        block.remove_prefix(line.size() + 1U);
        const std::string_view name = line.substr(0, line.find(':'));
        const std::string_view value = line.substr(name.size() + 2U);
        if (isTrailers) {
          answer.trailers.emplace_back(std::string(name), std::string(value));
        } else {
          AddField(answer, name, value);
        }
      }
    }
    answer.body = outcome.data;
    answer.complete = outcome.ended;
    answer.resetAsMalformed = outcome.resetErrorCode == static_cast<uint32_t>(http2::ErrorCode::ProtocolError);
    return answer;
  }

  ServedConnection _connection;
  http2::fuzz::Peer _peer;
  http2::fuzz::OutputChecker _checker;
  RawBytes _frames;
  uint32_t _nextStreamId{1};
};

// ---- The fuzz test

// The Content-Length of a whole response is the size of its body.
void ExpectRightContentLength(const Answer& answer, http::Method method) {
  if (answer.contentLength.has_value() && answer.complete && method != http::Method::HEAD &&
      answer.status != http::StatusCodeNotModified) {
    EXPECT_EQ(*answer.contentLength, answer.body.size());
  }
}

// Whether the response went through the middleware of the application, unlike the ones that the server makes itself.
bool AnsweredByTheApplication(const Answer& answer) {
  return std::ranges::contains(answer.fields, kMiddlewareField.get(), &Field::name);
}

// Whether the server refused the request itself, as malformed: 400 over HTTP/1.1, 400 or a reset of its stream over
// HTTP/2 (RFC 9113 §8.1.1).
bool IsMalformed(const Answer& answer) {
  return answer.resetAsMalformed || (answer.status == http::StatusCodeBadRequest && !AnsweredByTheApplication(answer));
}

bool SameFields(const std::vector<Field>& lhs, const std::vector<Field>& rhs) {
  return std::ranges::equal(lhs, rhs, [](const Field& lhsField, const Field& rhsField) {
    return lhsField.name == rhsField.name && lhsField.value == rhsField.value;
  });
}

// What differs between the two answers, empty when nothing does.
std::string Differences(const Answer& http1, const Answer& http2, http::Method method) {
  // The server itself refuses a body beyond its limits, HTTP/1.1 telling which limit of the chunks, and before reading
  // the trailers, which may be malformed, or a body of an unknown coding: only the statuses of these errors are the
  // same.
  const bool refusedBody = !AnsweredByTheApplication(http1) && (http1.status == http::StatusCodePayloadTooLarge ||
                                                                http1.status == http::StatusCodeUnsupportedMediaType);
  if (IsMalformed(http1) || IsMalformed(http2)) {
    return IsMalformed(http2) && (IsMalformed(http1) || refusedBody) ? "" : "malformed in one protocol only";
  }
  std::string differences;
  const auto expectSame = [&differences](bool same, std::string_view part) {
    if (!same) {
      differences.append(part).append(" ");
    }
  };
  expectSame(http1.seen == http2.seen, "seen");
  expectSame(http1.status == http2.status, "status");
  expectSame(refusedBody || SameFields(http1.fields, http2.fields), "fields");
  // A chunked response has no Content-Length.
  expectSame(!http1.contentLength || !http2.contentLength || http1.contentLength == http2.contentLength,
             "content-length");
  expectSame(refusedBody || http1.body == http2.body, "body");
  // An HTTP/1.1 response with a Content-Length has no trailers.
  expectSame(http1.contentLength || SameFields(http1.trailers, http2.trailers), "trailers");
  // An HTTP/1.1 response whose length is known ends with its last byte, even when its handler fails after it.
  const bool lengthKnown =
      method == http::Method::HEAD || !http::StatusCodeAllowsBody(http1.status) || http1.contentLength.has_value();
  expectSame(http1.complete == http2.complete || (http1.complete && lengthKnown), "complete");
  // The body refused by the server itself may not be received yet, nor counted.
  const bool sameBytesIn = AnsweredByTheApplication(http1);
  expectSame(std::ranges::equal(http1.metrics, http2.metrics,
                                [sameBytesIn](const Metrics& lhs, const Metrics& rhs) {
                                  return lhs.status == rhs.status && lhs.method == rhs.method && lhs.path == rhs.path &&
                                         (!sameBytesIn || lhs.bytesIn == rhs.bytesIn);
                                }),
             "metrics");
  return differences;
}

void SameAnswersOverHttp1AndHttp2(const std::vector<RequestPlan>& plans, const ServerSetup& setup) {
  // The exceptions of the handlers.
  log::set_level(log::level::off);
  Http1Client http1Client(setup);
  Http2Client http2Client(setup);
  for (const RequestPlan& plan : plans) {
    const Request request = MakeRequest(plan);
    const Answer http1 = http1Client.send(request, plan.response);
    const Answer http2 = http2Client.send(request, plan.response);
    ExpectRightContentLength(http1, request.method);
    ExpectRightContentLength(http2, request.method);
    ASSERT_EQ(Differences(http1, http2, request.method), "")
        << ::testing::PrintToString(request) << "\nHTTP/1.1: " << ::testing::PrintToString(http1)
        << "\nHTTP/2: " << ::testing::PrintToString(http2);
  }
}

// ---- Domains

auto FieldsDomain(std::vector<std::string> names, std::vector<std::string> values) {
  return fuzztest::VectorOf(
             fuzztest::StructOf<Field>(
                 fuzztest::OneOf(fuzztest::ElementOf(std::move(names)),
                                 fuzztest::StringOf(fuzztest::OneOf(fuzztest::LowerChar(), fuzztest::Just('-')))
                                     .WithMinSize(1)
                                     .WithMaxSize(12)),
                 fuzztest::OneOf(fuzztest::ElementOf(values),
                                 fuzztest::String().WithMaxSize(64).WithDictionary(std::move(values)))))
      .WithMaxSize(6);
}

auto RequestFieldsDomain() {
  return FieldsDomain(
      {"accept", "accept-encoding", "access-control-request-headers", "access-control-request-method", "authorization",
       "content-encoding", "content-type", "cookie", "if-none-match", "origin", "te", "user-agent", "x-a", "x-b"},
      {"gzip", "br;q=0.5, zstd", "identity;q=0", "*;q=0", "identity;q=0, gzip;q=0", "deflate", "https://app.example",
       "https://evil.example", "null", "GET", "PUT", "DELETE", "x-a", "x-c", "a=1", "trailers", "\"etag\"", ""});
}

auto TrailersDomain() {
  return FieldsDomain({"x-checksum", "x-a", "authorization", "content-type", "etag", "set-cookie", "te", "cookie"},
                      {"abc", "1", ""});
}

auto ResponseFieldsDomain() {
  return FieldsDomain({"cache-control", "content-encoding", "content-type", "etag", "keep-alive", "location", "server",
                       "set-cookie", "vary", "x-a", "x-b", "connection", "content-length", "date"},
                      {"no-store", "gzip", "identity", "\"etag\"", "W/\"etag\"", "accept-encoding", "origin", "*",
                       "a=1; Path=/", "timeout=5", "/path", "12", "a\r\nb", ""});
}

auto BodyDomain() {
  return fuzztest::VectorOf(fuzztest::OneOf(fuzztest::String().WithMaxSize(64), fuzztest::String().WithMaxSize(4096)))
      .WithMaxSize(4);
}

auto ResponsePlanDomain() {
  return fuzztest::StructOf<ResponsePlan>(
      fuzztest::Arbitrary<uint8_t>(), fuzztest::Arbitrary<uint8_t>(), fuzztest::Arbitrary<uint8_t>(),
      ResponseFieldsDomain(), BodyDomain(), fuzztest::InRange<uint8_t>(1, 8), TrailersDomain(),
      fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(),
      fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>());
}

auto RequestPlanDomain() {
  return fuzztest::StructOf<RequestPlan>(
      fuzztest::Arbitrary<uint8_t>(), fuzztest::Arbitrary<uint8_t>(),
      fuzztest::String().WithMaxSize(64).WithDictionary(std::vector<std::string>{
          "/", "42/orders/7", "/orders/", "?", "a=1", "&", "=", "+", "%", "%20", "%2F", "%00", "%25", "#", "//"}),
      RequestFieldsDomain(), BodyDomain(), TrailersDomain(), fuzztest::InRange<uint8_t>(0, 8),
      fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(), ResponsePlanDomain());
}

auto ServerSetupDomain() {
  return fuzztest::StructOf<ServerSetup>(
      fuzztest::OneOf(fuzztest::InRange<uint32_t>(1, 4096), fuzztest::Just(uint32_t{1} << 20U)),
      fuzztest::OneOf(fuzztest::InRange<uint32_t>(1, 2048), fuzztest::Just(1024U)), fuzztest::InRange<uint8_t>(0, 2),
      fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(),
      fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>());
}

constexpr ServerSetup kDefaultSetup{
    .maxBodyBytes = 1U << 20U,
    .minCompressedBytes = 64,
    .trailingSlashPolicy = 1,
    .mergeUnknownRequestHeaders = true,
    .decompressBodies = true,
    .varyUncompressed = false,
    .defaultCors = false,
    .redirectsToHttps = false,
    .responseMiddlewareSetsStatus = false,
};

constexpr uint8_t kIdentity = 8;

ResponsePlan Response(std::vector<std::string> body = {"hello"}, uint8_t bodyKind = 1) {
  return {.status = 0,
          .contentType = 0,
          .bodyKind = bodyKind,
          .fields = {{"etag", "\"etag\""}, {"x-a", "1"}},
          .body = std::move(body),
          .repeat = 1,
          .trailers = {},
          .fromRequest = true,
          .fieldsAfterBody = false,
          .declaresLength = false,
          .shortCircuited = false,
          .throws = false,
          .readsInChunks = false};
}

RequestPlan Plan(uint8_t method, uint8_t route, std::string pathEnd = {}, std::vector<Field> fields = {},
                 std::vector<std::string> body = {}) {
  return {.method = method,
          .route = route,
          .pathEnd = std::move(pathEnd),
          .fields = std::move(fields),
          .body = std::move(body),
          .trailers = {},
          .encoding = kIdentity,
          .lengthKnown = true,
          .expectContinue = false,
          .bodyReadApart = false,
          .response = Response()};
}

// The requests of a connection.
constexpr std::size_t kMaxRequests = 4;

// The scenarios of the parity tests (tests/http-protocol-parity_test.cpp), each of them on every kind of handler.
std::vector<std::tuple<std::vector<RequestPlan>, ServerSetup>> Seeds() {
  std::vector<std::tuple<std::vector<RequestPlan>, ServerSetup>> seeds;
  // As many connections as needed: FuzzTest skips the seeds out of the domains.
  const auto addSeeds = [&seeds](std::span<const RequestPlan> plans, const ServerSetup& setup) {
    for (; !plans.empty(); plans = plans.subspan(std::min(kMaxRequests, plans.size()))) {
      const auto connection = plans.first(std::min(kMaxRequests, plans.size()));
      seeds.emplace_back(std::vector<RequestPlan>(connection.begin(), connection.end()), setup);
    }
  };
  const std::string large(3000, 'z');
  for (uint8_t route = 0; route < std::size(kRoutes); ++route) {
    RequestPlan compressed = Plan(2, route, "", {{"accept-encoding", "gzip"}}, {large, large});
    compressed.encoding = 0;
    compressed.bodyReadApart = true;
    compressed.response = Response({large, "end"}, 2);
    RequestPlan withTrailers = Plan(3, route, "?a=1&b=%20", {{"cookie", "a=1"}, {"cookie", "b=2"}}, {"body"});
    withTrailers.trailers = {{"x-checksum", "abc"}};
    withTrailers.response.trailers = {{"x-checksum", "def"}};
    RequestPlan expecting = Plan(2, route, "", {}, {"a body beyond the limit of a route"});
    expecting.expectContinue = true;
    expecting.bodyReadApart = true;
    RequestPlan inChunks = Plan(2, route, "", {}, {large});
    inChunks.response.readsInChunks = true;
    RequestPlan withoutBody = Plan(0, route);
    withoutBody.response.readsInChunks = true;
    RequestPlan forbiddenTrailer = Plan(2, route, "", {}, {"body"});
    forbiddenTrailer.trailers = {{"authorization", "token"}};
    RequestPlan throwing = Plan(0, route);
    throwing.response.throws = true;
    RequestPlan shortCircuited = Plan(1, route);
    shortCircuited.response.shortCircuited = true;
    RequestPlan deniedShortCircuit = Plan(0, route, "", {{"origin", "https://evil.example"}});
    deniedShortCircuit.response.shortCircuited = true;
    deniedShortCircuit.response.trailers = {{"x-checksum", "abc"}};
    // Its Content-Length is padded with zeros to the width of the size before compression.
    RequestPlan paddedLength = Plan(0, route, "", {{"accept-encoding", "gzip"}});
    paddedLength.response = Response({large}, 2);
    paddedLength.response.repeat = 8;
    // Beyond the default size of a read.
    RequestPlan shortCircuitedUpload = Plan(2, route, "", {}, {large, large});
    shortCircuitedUpload.response.shortCircuited = true;
    RequestPlan preflight = Plan(5, route, "",
                                 {{"origin", "https://app.example"},
                                  {"access-control-request-method", "PUT"},
                                  {"access-control-request-headers", "x-a"}});
    const std::vector<RequestPlan> plans{Plan(0, route), Plan(1, route, "/"), compressed, withTrailers, expecting,
                                         inChunks, withoutBody, forbiddenTrailer,
                                         // Beyond the limit of the server, whether its path is redirected or not.
                                         Plan(2, route, "/", {}, {large}), throwing, shortCircuited, deniedShortCircuit,
                                         paddedLength, shortCircuitedUpload, preflight,
                                         Plan(0, route, "", {{"origin", "https://evil.example"}}),
                                         Plan(0, route, "", {{"accept-encoding", "identity;q=0"}}), Plan(7, route)};
    addSeeds(plans, kDefaultSetup);
    ServerSetup strict = kDefaultSetup;
    strict.trailingSlashPolicy = 2;
    strict.maxBodyBytes = 1000;
    strict.varyUncompressed = true;
    strict.defaultCors = true;
    strict.responseMiddlewareSetsStatus = true;
    addSeeds(plans, strict);
  }
  ServerSetup redirecting = kDefaultSetup;
  redirecting.redirectsToHttps = true;
  seeds.emplace_back(std::vector<RequestPlan>{Plan(0, 0, "/a%20b?c=d")}, redirecting);
  return seeds;
}

FUZZ_TEST(ProtocolParityFuzz, SameAnswersOverHttp1AndHttp2)
    .WithDomains(fuzztest::VectorOf(RequestPlanDomain()).WithMinSize(1).WithMaxSize(kMaxRequests), ServerSetupDomain())
    .WithSeeds(Seeds);

}  // namespace
}  // namespace aeronet::fuzz
