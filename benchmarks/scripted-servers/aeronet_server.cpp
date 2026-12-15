// aeronet_server.cpp - Benchmark server for wrk testing
//
// Implements standard benchmark endpoints for comparison with other frameworks.
// All endpoints are designed to stress specific aspects of HTTP handling.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifdef AERONET_LINUX
#include <sys/resource.h>
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
#include <span>
#endif

#include "aeronet/aeronet-server.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/ndigits.hpp"
#include "aeronet/static-file-handler.hpp"
#include "aeronet/toupperlower.hpp"
#include "aeronet/zerocopy-mode.hpp"
#include "scripted-servers-helpers.hpp"

using namespace aeronet;

namespace {

constexpr std::size_t kCompressionMinBytes = 16UL;  // Compress responses larger than 16 bytes
constexpr std::size_t kClientBenchLargeBodySize = 1UL << 20U;
constexpr std::size_t kClientBenchPostBodySize = 4096;
constexpr std::size_t kClientBenchHeaderCount = 32;
constexpr std::size_t kClientBenchHeaderValueSize = 64;

struct ClientBenchPayloads {
  ClientBenchPayloads()
      : largeBody(kClientBenchLargeBodySize, 'x'),
        postBody(kClientBenchPostBodySize, 'A'),
        jsonBody(bench::BuildJson(200)),
        compressBody(bench::BuildJson(800)),
        headerValue(kClientBenchHeaderValueSize, 'x') {
    for (std::size_t idx = 0; idx < std::size(headerNames); ++idx) {
      headerNames[idx] = std::format("x-bench-header-{}", idx);
    }
  }

  std::string largeBody;
  std::string postBody;
  std::string jsonBody;
  std::string compressBody;
  std::string compressedBody;
  std::string headerValue;
  std::string headerNames[kClientBenchHeaderCount];
};

/// Raise the soft file-descriptor limit to the hard limit so that benchmarks
/// with many concurrent connections (and their associated file sends) do not
/// hit EMFILE.
void RaiseFileDescriptorLimit() noexcept {
#ifdef AERONET_LINUX
  struct rlimit rl{};
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
    rl.rlim_cur = rl.rlim_max;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
      std::cerr << "Warning: could not raise file descriptor limit to " << rl.rlim_max << "\n";
    }
  }
#endif
}

HttpServerConfig CreateConfig(const bench::BenchConfig& benchCfg) {
  HttpServerConfig config;
  config.port = benchCfg.port;
  config.nbThreads = static_cast<decltype(config.nbThreads)>(benchCfg.numThreads);
  config.maxRequestsPerConnection = std::numeric_limits<uint32_t>::max();
  config.maxHeaderBytes = 256UL * 1024;  // 256KB headers for stress tests
  config.maxBodyBytes = 64UL << 20U;     // 64MB bodies for large body tests
  config.globalHeaders.clear();          // No global headers
  config.compression.addVaryAcceptEncodingHeader = true;
  config.compression.minBytes = kCompressionMinBytes;  // Compress responses larger than 16 bytes
  config.compression.preferredFormats = {Encoding::gzip};
  config.zerocopyMode = ZerocopyMode::Disabled;  // because we're benchmarking on localhost
#ifdef AERONET_ENABLE_HTTP2
  config.http2.sendContentLengthHeader = false;
#endif

  // Configure TLS if enabled
  if (benchCfg.tlsEnabled) {
#ifdef AERONET_ENABLE_OPENSSL
    if (benchCfg.certFile.empty() || benchCfg.keyFile.empty()) {
      std::cerr << "Error: --tls requires both --cert and --key\n";
      std::exit(1);
    }
    config.withTlsCertKey(benchCfg.certFile, benchCfg.keyFile);
    if (benchCfg.h2Enabled) {
      config.withTlsAlpnProtocols({"h2", "http/1.1"});
    }
    std::cout << "TLS enabled with cert=" << benchCfg.certFile << " key=" << benchCfg.keyFile << "\n";
#else
    std::cerr << "Error: --tls requires aeronet built with OpenSSL (AERONET_ENABLE_OPENSSL=ON)\n";
    std::exit(1);
#endif
  }

  return config;
}

Router CreateRouter(const bench::BenchConfig& benchCfg) {
  RouterConfig routerConfig;
  routerConfig.trailingSlashPolicy = RouterConfig::TrailingSlashPolicy::Strict;
  Router router(std::move(routerConfig));

  // Client benchmarks must measure the client rather than dynamic response generation.
  // These endpoints reuse immutable payloads and avoid per-request formatting, random
  // generation, uppercasing, and compression performed by the server benchmark routes.
  if (benchCfg.clientBenchMode) {
    auto payloads = std::make_shared<ClientBenchPayloads>();
#ifdef AERONET_ENABLE_ZLIB
    auto compressed = bench::GzipCompress(payloads->compressBody);
    if (!compressed) {
      std::cerr << "Error: could not precompress the scripted-client benchmark payload\n";
      std::exit(1);
    }
    payloads->compressedBody = std::move(*compressed);
#endif

    router.setPath(http::Method::GET, "/client-bench/headers", [payloads](const HttpRequestView& req) {
      auto resp = req.makeResponse(4096UL, http::StatusCodeOK);
      for (std::string_view name : payloads->headerNames) {
        resp.headerAddLine(LowerAsciiKey{name}, payloads->headerValue);
      }
      resp.bodyStatic("Generated 32 headers");
      return resp;
    });
    router.setPath(http::Method::GET, "/client-bench/large-get", [payloads](const HttpRequestView& req) {
      auto resp = req.makeResponse(http::StatusCodeOK);
      resp.bodyStatic(payloads->largeBody, http::ContentTypeApplicationOctetStream);
      return resp;
    });
    router.setPath(http::Method::POST, "/client-bench/post", [payloads](const HttpRequestView& req) {
      auto resp = req.makeResponse(http::StatusCodeOK);
      resp.bodyStatic(payloads->postBody, http::ContentTypeApplicationOctetStream);
      return resp;
    });
    router.setPath(http::Method::GET, "/client-bench/json", [payloads](const HttpRequestView& req) {
      auto resp = req.makeResponse(http::StatusCodeOK);
      resp.bodyStatic(payloads->jsonBody, http::ContentTypeApplicationJson);
      return resp;
    });
#ifdef AERONET_ENABLE_ZLIB
    router.setPath(http::Method::GET, "/client-bench/compress", [payloads](const HttpRequestView& req) {
      auto resp = req.makeResponse(http::StatusCodeOK);
      resp.contentEncoding(http::gzip);
      resp.bodyStatic(payloads->compressedBody, http::ContentTypeApplicationJson);
      return resp;
    });
#endif
    std::cout << "Prebuilt scripted-client endpoints registered at /client-bench/*\n";
  }

  // ============================================================
  // Endpoint 1: /ping - Minimal latency test
  // ============================================================
  router.setPath(http::Method::GET, "/ping", [](const HttpRequestView& req) { return req.makeResponse("pong"); });

  // ============================================================
  // Endpoint 2: /headers - Header stress test
  // Returns N headers based on ?count=N query param
  // ============================================================
  router.setPath(http::Method::GET, "/headers", [](const HttpRequestView& req) {
    const auto optCount = req.queryParamInt<std::size_t>("count");
    if (!optCount) {
      return req.makeResponse(http::StatusCodeBadRequest);
    }
    const std::size_t count = *optCount;
    const auto optHeaderSize = req.queryParamInt<std::size_t>("size");
    if (!optHeaderSize) {
      return req.makeResponse(http::StatusCodeBadRequest);
    }
    const std::size_t headerSize = *optHeaderSize;

    static constexpr std::string_view kHeaderNamePrefix = "x-bench-header-";
    auto resp = req.makeResponse(count * http::HeaderSize(kHeaderNamePrefix.size() + ndigits(count), headerSize),
                                 http::StatusCodeOK);
    for (std::size_t headerPos = 0; headerPos < count; ++headerPos) {
      const std::string headerName = std::format("{}{}", kHeaderNamePrefix, headerPos);
      resp.headerAddLine(LowerAsciiKey{headerName}, bench::GenerateRandomString(headerSize));
    }
    resp.body(std::format("Generated {} headers", count));
    return resp;
  });

  // ============================================================
  // Endpoint 3: /uppercase - Body uppercase test
  // Echoes POST body back in response (force allocate uppercase copy)
  // ============================================================
  router.setPath(http::Method::POST, "/uppercase", [](const HttpRequestView& req) {
    std::string_view body = req.body();
    auto resp = req.makeResponse(HttpResponse::BodySize(body.size()), http::StatusCodeOK);
    resp.bodyInlineSet(body.size(), [body](char* buf) {
      std::ranges::transform(body, buf, [](char ch) { return toupper(ch); });
      return body.size();
    });
    return resp;
  });

  // ============================================================
  // Endpoint 4: /compute - CPU-bound test
  // Performs expensive computation based on ?complexity=N
  // ============================================================
  router.setPath(http::Method::GET, "/compute", [](const HttpRequestView& req) {
    const auto optComplexity = req.queryParamInt<int>("complexity");
    if (!optComplexity) {
      return req.makeResponse(http::StatusCodeBadRequest);
    }
    const int complexity = *optComplexity;

    const auto optHashIters = req.queryParamInt<int>("hash_iters");
    if (!optHashIters) {
      return req.makeResponse(http::StatusCodeBadRequest);
    }
    const int hashIters = *optHashIters;

    // Fibonacci computation
    const uint64_t fibResult = bench::Fibonacci(complexity);

    // Hash computation
    const std::string data = std::format("benchmark-data-{}", complexity);
    const uint64_t hashResult = bench::ComputeHash(data, hashIters);
    auto body = std::format("fib({})={}, hash={}", complexity, fibResult, hashResult);

    auto resp = req.makeResponse(64UL + HttpResponse::BodySize(body.size()), http::StatusCodeOK);
    resp.headerAddLine("x-fib-result", fibResult);
    resp.headerAddLine("x-hash-result", hashResult);
    resp.body(std::move(body));
    return resp;
  });

  // ============================================================
  // Endpoint 5: /json - JSON response test
  // ============================================================
  router.setPath(http::Method::GET, "/json", [](const HttpRequestView& req) {
    const std::size_t items = req.queryParamInt<std::size_t>("items").value();

    auto resp = req.makeResponse(items * 40UL, 200);
    resp.bodyAppend("{\"items\":[", "application/json");
    for (std::size_t itemPos = 0; itemPos < items; ++itemPos) {
      if (itemPos > 0) {
        resp.bodyAppend(",");
      }
      resp.bodyAppend(std::format(R"({{"id":{},"name":"item-{}","value":{}}})", itemPos, itemPos, itemPos * 100));
    }
    resp.bodyAppend("]}");

    return resp;
  });

  // ============================================================
  // Endpoint 6: /delay - Artificial delay test
  // Sleeps for ?ms=N milliseconds
  // ============================================================
  router.setPath(http::Method::GET, "/delay", [](const HttpRequestView& req) {
    const int delayMs = req.queryParamInt<int>("ms").value();

    std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));

    return req.makeResponse(std::format("Delayed {} ms", delayMs));
  });

  // ============================================================
  // Endpoint 7: /body - Variable size body test
  // Returns body of size ?size=N bytes
  // ============================================================
  router.setPath(http::Method::GET, "/body", [](const HttpRequestView& req) {
    return req.makeResponse(bench::GenerateRandomString(req.queryParamInt<std::size_t>("size").value()));
  });

  // ============================================================
  // Endpoint 7b: /body-codec - Gzip decode/encode stress test
  // aeronet automatically decompresses request body, then we add +1 to each byte
  // returns response that will be automatically compressed
  // ============================================================
  router.setPath(http::Method::POST, "/body-codec", [](const HttpRequestView& req) {
    std::string_view body = req.body();
    auto resp = req.makeResponse(http::ContentTypeApplicationOctetStream.size(), http::StatusCodeOK);

    auto buffer = std::make_unique_for_overwrite<std::byte[]>(body.size());
    std::ranges::transform(body, buffer.get(), [](unsigned char ch) { return static_cast<std::byte>(ch + 1U); });

    resp.body(std::move(buffer), body.size(), http::ContentTypeApplicationOctetStream);
    return resp;
  });

  // ============================================================
  // Endpoint 8: /status - Health check
  // ============================================================
  router.setPath(http::Method::GET, "/status",
                 [numThreads = benchCfg.numThreads, tlsEnabled = benchCfg.tlsEnabled,
                  h2Enabled = benchCfg.h2Enabled](const HttpRequestView& req) {
                   return req.makeResponse(
                       std::format(R"({{"server":"aeronet","threads":{},"tls":{},"h2":{},"status":"ok"}})", numThreads,
                                   tlsEnabled, h2Enabled),
                       "application/json");
                 });

  // ============================================================
  // Endpoint 9: /* - Static file serving (if --static DIR given)
  // ============================================================
  if (!benchCfg.staticDir.empty()) {
    std::filesystem::path staticPath(benchCfg.staticDir);
    if (std::filesystem::is_directory(staticPath)) {
      StaticFileConfig staticCfg;
      // For benchmark runs we want to avoid extra per-request filesystem/stat work
      // (ETag/If-Modified/Last-Modified) which other frameworks sometimes skip
      // when they serve cached content at the handler level. Disable conditional
      // checks and related headers for a fairer comparison of raw send-path.
      staticCfg.enableRange = true;
      staticCfg.enableConditional = false;
      staticCfg.addLastModified = false;
      staticCfg.addEtag = false;
      staticCfg.enableDirectoryIndex = false;

      router.setDefault(StaticFileHandler(std::move(staticPath), staticCfg));

      std::cout << "Static file serving enabled at /* from " << benchCfg.staticDir << "\n";
    } else {
      std::cerr << "Warning: static directory does not exist: " << benchCfg.staticDir << "\n";
    }
  }

  // ============================================================
  // Endpoint 10+: /r{N} - Routing stress test (N literal routes)
  // ============================================================
  for (int routeIdx = 0; routeIdx < benchCfg.routeCount; ++routeIdx) {
    router.setPath(http::Method::GET, std::format("/r{}", routeIdx), [routeIdx](const HttpRequestView& req) {
      return req.makeResponse(std::format("route-{}", routeIdx));
    });
  }
  std::cout << "Registered " << benchCfg.routeCount << " literal routes (/r0 to /r" << (benchCfg.routeCount - 1)
            << ")\n";

  // ============================================================
  // Endpoint: /users/{id}/posts/{post} - Pattern matching stress test
  // ============================================================
  router.setPath(http::Method::GET, "/users/{id}/posts/{post}", [](const HttpRequestView& req) {
    const auto& params = req.pathParams();
    std::string_view userId = params.find("id")->second;
    std::string_view postId = params.find("post")->second;
    return req.makeResponse(std::format("user={},post={}", userId, postId));
  });

  // ============================================================
  // Endpoint: /api/v1/resources/{resource}/items/{item}/actions/{action} - Another pattern route
  // ============================================================
  router.setPath(http::Method::GET, "/api/v1/resources/{resource}/items/{item}/actions/{action}",
                 [](const HttpRequestView& req) {
                   const auto& params = req.pathParams();
                   std::string_view resource = params.find("resource")->second;
                   std::string_view item = params.find("item")->second;
                   std::string_view action = params.find("action")->second;
                   return req.makeResponse(std::format("resource={},item={},action={}", resource, item, action));
                 });

  // ============================================================
  // WebSocket: /ws-uncompressed - Echo without permessage-deflate
  // ============================================================
#ifdef AERONET_ENABLE_WEBSOCKET
  auto makeEchoFactory = [](websocket::WebSocketConfig cfg) -> WebSocketHandlerFactory {
    return [cfg = std::move(cfg)](const HttpRequestView& /*req*/, std::string_view /*subprotocol*/) {
      auto handler = std::make_unique<websocket::WebSocketHandler>(cfg);
      websocket::WebSocketHandler* hp = handler.get();
      handler->setCallbacks(websocket::WebSocketCallbacks{
          .onMessage =
              [hp](std::span<const std::byte> payload, bool isBinary) {
                if (isBinary) {
                  hp->sendBinary(payload);
                } else {
                  hp->sendText({reinterpret_cast<const char*>(payload.data()), payload.size()});
                }
              },
          .onPing = {},
          .onPong = {},
          .onClose = {},
          .onError = {},
      });
      return handler;
    };
  };

  {
    websocket::WebSocketConfig noDeflate;
#ifdef AERONET_ENABLE_ZLIB
    noDeflate.deflateConfig.enabled = false;
#endif
    auto ep = WebSocketEndpoint::WithFactory(makeEchoFactory(noDeflate));
    ep.config = noDeflate;
    router.setWebSocket("/ws-uncompressed", std::move(ep));
  }

  // ============================================================
  // WebSocket: /ws-compressed - Echo with permessage-deflate
  // ============================================================
#ifdef AERONET_ENABLE_ZLIB
  {
    websocket::WebSocketConfig withDeflate;
    withDeflate.deflateConfig.enabled = true;
    auto ep = WebSocketEndpoint::WithFactory(makeEchoFactory(withDeflate));
    ep.config = withDeflate;
    router.setWebSocket("/ws-compressed", std::move(ep));
  }
  std::cout << "WebSocket echo endpoints registered at /ws-uncompressed and /ws-compressed\n";
#else
  std::cout
      << "WebSocket echo endpoint registered at /ws-uncompressed (no /ws-compressed without AERONET_ENABLE_ZLIB)\n";
#endif
#endif

  return router;
}

}  // namespace

int main(int argc, char* argv[]) {
  RaiseFileDescriptorLimit();

  bench::BenchConfig benchCfg(8080, argc, argv);

  try {
    HttpServerConfig config = CreateConfig(benchCfg);

    std::cout << "aeronet benchmark server starting on port " << benchCfg.port << " with " << benchCfg.numThreads
              << " threads\n";
#ifdef AERONET_ENABLE_HTTP2
    std::cout << "HTTP/2 support: enabled (h2c=" << config.http2.enableH2c << ")\n";
#else
    std::cout << "HTTP/2 support: disabled (not compiled with AERONET_ENABLE_HTTP2)\n";
#endif

    SignalHandler::Enable();

    HttpServer server(std::move(config), CreateRouter(benchCfg));

    server.run();  // Blocking call - will return on SIGINT/SIGTERM
  } catch (const std::exception& ex) {
    std::cerr << "exception caught in main: " << ex.what() << '\n';
  }

  return 0;
}
