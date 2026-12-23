#include "lan-server.hpp"

#include <sys/resource.h>
#include <sys/utsname.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/file.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/tcp-no-delay-mode.hpp"
#include "aeronet/zerocopy-mode.hpp"
#include "lan-payload.hpp"

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/test-tls-helper.hpp"
#include "aeronet/tls-config.hpp"
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/websocket-endpoint.hpp"
#include "aeronet/websocket-handler.hpp"
#endif

namespace aeronet::lan {

namespace {

// Largest payload of a request: bounds the memory and the files that a client can make the server use.
constexpr std::size_t kMaxPayloadSize = 256UL << 20U;
// Size of the writes creating the payload files.
constexpr std::size_t kFileChunkSize = 1UL << 20U;
#ifdef AERONET_ENABLE_OPENSSL
constexpr int kCertificateValiditySeconds = 30 * 24 * 3600;
#endif

template <class T>
bool ParseUnsigned(std::string_view text, T& value) noexcept {
  const char* pBeg = text.data();
  const char* pEnd = pBeg + text.size();
  const auto [ptr, errc] = std::from_chars(pBeg, pEnd, value);
  return !text.empty() && errc == std::errc{} && ptr == pEnd;
}

template <class Enum>
struct EnumName {
  std::string_view name;
  Enum value;
};

template <class Enum, std::size_t N>
bool ParseEnum(std::string_view text, const EnumName<Enum> (&names)[N], Enum& value) noexcept {
  const auto* pName = std::ranges::find(names, text, &EnumName<Enum>::name);
  if (pName == std::end(names)) {
    return false;
  }
  value = pName->value;
  return true;
}

constexpr EnumName<ZerocopyMode> kZerocopyModes[]{
    {"disabled", ZerocopyMode::Disabled},
    {"opportunistic", ZerocopyMode::Opportunistic},
    {"enabled", ZerocopyMode::Enabled},
};

constexpr EnumName<TcpNoDelayMode> kTcpNoDelayModes[]{
    {"auto", TcpNoDelayMode::Auto},
    {"disabled", TcpNoDelayMode::Disabled},
    {"enabled", TcpNoDelayMode::Enabled},
};

#ifdef AERONET_ENABLE_OPENSSL
constexpr EnumName<TLSConfig::KtlsMode> kKtlsModes[]{
    {"disabled", TLSConfig::KtlsMode::Disabled},
    {"opportunistic", TLSConfig::KtlsMode::Opportunistic},
    {"enabled", TLSConfig::KtlsMode::Enabled},
    {"required", TLSConfig::KtlsMode::Required},
};
#endif

// Applies the query parameters of 'req' to 'config': zerocopyMode (disabled, opportunistic, enabled),
// zerocopyMinBytes, maxZerocopyPendingBytes, maxOutboundBufferBytes, socketSendBufferBytes, inlineFileThresholdBytes,
// keepAliveTimeoutMs, tcpNoDelay (auto, disabled, enabled) and, on the TLS listener, ktls (disabled, opportunistic,
// enabled, required). Returns an error message, empty on success.
std::string ApplyConfigParams(const HttpRequestView& req, HttpServerConfig& config, [[maybe_unused]] bool isTls) {
  for (const auto& [key, value] : req.queryParamsRange()) {
    bool valid = false;
    if (key == "zerocopyMode") {
      valid = ParseEnum(value, kZerocopyModes, config.zerocopyMode);
    } else if (key == "zerocopyMinBytes") {
      valid = ParseUnsigned(value, config.zerocopyMinBytes);
    } else if (key == "maxZerocopyPendingBytes") {
      valid = ParseUnsigned(value, config.maxZerocopyPendingBytes);
    } else if (key == "maxOutboundBufferBytes") {
      valid = ParseUnsigned(value, config.maxOutboundBufferBytes);
    } else if (key == "socketSendBufferBytes") {
      valid = ParseUnsigned(value, config.socketSendBufferBytes);
    } else if (key == "inlineFileThresholdBytes") {
      valid = ParseUnsigned(value, config.inlineFileThresholdBytes);
    } else if (key == "keepAliveTimeoutMs") {
      uint32_t milliseconds = 0;
      valid = ParseUnsigned(value, milliseconds);
      config.keepAliveTimeout = std::chrono::milliseconds{milliseconds};
    } else if (key == "tcpNoDelay") {
      valid = ParseEnum(value, kTcpNoDelayModes, config.tcpNoDelay);
#ifdef AERONET_ENABLE_OPENSSL
    } else if (key == "ktls" && isTls) {
      valid = ParseEnum(value, kKtlsModes, config.tls.ktlsMode);
#endif
    } else {
      return Format("unknown configuration parameter '{}'", key);
    }
    if (!valid) {
      return Format("invalid value '{}' for {}", value, key);
    }
  }
  return {};
}

struct PayloadParams {
  std::size_t size{};
  uint64_t seed{};
};

// Reads the size (required, at most kMaxPayloadSize) and the seed (0 by default) of a payload. Returns an error
// message, empty on success.
std::string_view ReadPayloadParams(const HttpRequestView& req, PayloadParams& params) {
  if (!ParseUnsigned(req.queryParamValueOrEmpty("size"), params.size) || params.size > kMaxPayloadSize) {
    return "missing or invalid size (at most 256 MiB)";
  }
  if (req.hasQueryParam("seed") && !ParseUnsigned(req.queryParamValueOrEmpty("seed"), params.seed)) {
    return "invalid seed";
  }
  return {};
}

struct StreamParams {
  std::size_t nbChunks{};
  std::size_t chunkSize{};
  uint64_t seed{};
  bool chunked{false};
};

std::string_view ReadStreamParams(const HttpRequestView& req, StreamParams& params) {
  if (!ParseUnsigned(req.queryParamValueOrEmpty("chunks"), params.nbChunks) ||
      !ParseUnsigned(req.queryParamValueOrEmpty("chunkSize"), params.chunkSize) || params.chunkSize == 0 ||
      params.nbChunks > kMaxPayloadSize / params.chunkSize) {
    return "missing or invalid chunks or chunkSize (at most 256 MiB in all)";
  }
  if (req.hasQueryParam("seed") && !ParseUnsigned(req.queryParamValueOrEmpty("seed"), params.seed)) {
    return "invalid seed";
  }
  params.chunked = req.queryParamValueOrEmpty("chunked") == "1";
  return {};
}

// First line of the file at 'path', empty if it cannot be read.
std::string FirstLine(const char* path) {
  std::ifstream in(path);
  std::string line;
  std::getline(in, line);
  return line;
}

std::string InfoJson(const HttpRequestView& req, bool isTls) {
  utsname names{};
  const std::string_view kernel = ::uname(&names) == 0 ? std::string_view(names.release) : "unknown";
  rlimit memlock{};
  std::string memlockBytes = "unknown";
  if (::getrlimit(RLIMIT_MEMLOCK, &memlock) == 0) {
    memlockBytes = memlock.rlim_cur == RLIM_INFINITY ? std::string("unlimited") : std::to_string(memlock.rlim_cur);
  }
  return Format(
      R"({{"clientAddress":"{}","tls":{},"alpn":"{}","kernel":"{}","memlockBytes":"{}","optmemMaxBytes":"{}"}})",
      req.clientAddress(), isTls, req.alpnProtocol(), kernel, memlockBytes, FirstLine("/proc/sys/net/core/optmem_max"));
}

HttpServerConfig BaseConfig(uint16_t port) {
  HttpServerConfig config;
  config.withPort(port);
  // The payloads are random: compressing them would cost for nothing, and take them off the paths under test.
  config.compression.minBytes = std::numeric_limits<std::size_t>::max();
  return config;
}

#ifdef AERONET_ENABLE_WEBSOCKET
std::unique_ptr<websocket::WebSocketHandler> MakeEchoHandler(const HttpRequestView& /*req*/,
                                                             std::string_view /*subprotocol*/) {
  auto handler = std::make_unique<websocket::WebSocketHandler>();
  websocket::WebSocketHandler* pHandler = handler.get();  // valid as long as the connection lives
  handler->setCallbacks(websocket::WebSocketCallbacks{
      .onMessage =
          [pHandler](std::span<const std::byte> payload, bool isBinary) {
            if (isBinary) {
              pHandler->sendBinary(payload);
            } else {
              pHandler->sendText(std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()));
            }
          },
      .onPing = {},
      .onPong = {},
      .onClose = {},
      .onError = {},
  });
  return handler;
}
#endif

}  // namespace

LanServer::OwnedDir::OwnedDir(const std::filesystem::path& baseDir) {
  std::filesystem::path base = baseDir;
  if (base.empty()) {
    std::error_code errc;
    base = std::filesystem::is_directory("/dev/shm", errc) ? std::filesystem::path("/dev/shm")
                                                           : std::filesystem::temp_directory_path();
  }
  std::string dirTemplate = (base / "aeronet-lan-XXXXXX").string();
  if (::mkdtemp(dirTemplate.data()) == nullptr) {  // NOLINT(misc-include-cleaner) cstdlib header
    throw std::system_error(errno, std::generic_category(), "mkdtemp(" + dirTemplate + ")");
  }
  _path = std::move(dirTemplate);
}

LanServer::OwnedDir::~OwnedDir() {
  std::error_code errc;
  std::filesystem::remove_all(_path, errc);
}

LanServer::LanServer(const LanServerOptions& options) : _fileDir(options.fileBaseDir) {
  open(_plain, BaseConfig(options.port), false);
#ifdef AERONET_ENABLE_OPENSSL
  if (options.enableTls) {
    const auto [certPem, keyPem] = test::MakeEphemeralCertKey("aeronet-lan", kCertificateValiditySeconds);
    HttpServerConfig config = BaseConfig(options.tlsPort);
    config.withTlsCertKeyMemory(certPem, keyPem).withTlsKtlsMode(TLSConfig::KtlsMode::Opportunistic);
#ifdef AERONET_ENABLE_HTTP2
    config.withTlsAlpnProtocols({"h2", "http/1.1"});
#else
    config.withTlsAlpnProtocols({"http/1.1"});
#endif
    open(_tls, std::move(config), true);
  }
#endif
}

LanServer::~LanServer() { stop(); }

void LanServer::open(Listener& listener, HttpServerConfig config, bool isTls) {
  listener.isTls = isTls;
  listener.server = std::make_unique<SingleHttpServer>(config, makeRouter(listener));
  // The port of an ephemeral listener: a configuration update keeps it, without warning.
  config.port = listener.server->port();
  listener.initialConfig = std::move(config);
}

void LanServer::start() const {
  _plain.server->start();
  if (_tls.server) {
    _tls.server->start();
  }
}

void LanServer::run() const {
  if (!_tls.server) {
    _plain.server->run();
    return;
  }
  SingleHttpServer::AsyncHandle tlsHandle = _tls.server->startDetached();
  _plain.server->run();
  tlsHandle.stop();
  tlsHandle.rethrowIfError();
}

void LanServer::stop() const noexcept {
  if (_plain.server) {
    _plain.server->stop();
  }
  if (_tls.server) {
    _tls.server->stop();
  }
}

HttpResponse LanServer::Configure(Listener& listener, const HttpRequestView& req) {
  HttpServerConfig config = listener.initialConfig;
  std::string error = ApplyConfigParams(req, config, listener.isTls);
  if (error.empty()) {
    // The server would log an invalid configuration and keep its own: tell the client instead.
    try {
      HttpServerConfig validated = config;
      validated.validate();
    } catch (const std::exception& ex) {
      error = ex.what();
    }
  }
  if (!error.empty()) {
    return req.makeResponse(http::StatusCodeBadRequest, std::move(error));
  }
  const uint64_t generation = ++listener.postedConfigGeneration;
  // Applied by applyPendingUpdates() at the start of the next event-loop iteration (after this response is written).
  // Updating 'appliedConfigGeneration' in the updater lets the client wait on GET /lan/config until
  // applyPendingUpdates() - including syncListenerTcpNoDelay() on the listening socket - has finished.
  listener.server->postConfigUpdate([&listener, generation, config = std::move(config)](HttpServerConfig& current) {
    current = config;
    listener.appliedConfigGeneration = generation;
  });
  return req.makeResponse(Format("{}", generation));
}

std::filesystem::path LanServer::payloadFile(std::size_t size, uint64_t seed) {
  std::filesystem::path path = _fileDir.path() / Format("{}-{}.bin", size, seed);
  // Both listeners may ask for the same file at once.
  const std::scoped_lock lock(_fileMutex);
  std::error_code errc;
  if (std::filesystem::exists(path, errc)) {
    return path;
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  std::string chunk(std::min(size, kFileChunkSize), '\0');
  for (std::size_t pos = 0; pos < size && out; pos += chunk.size()) {
    const std::size_t len = std::min(chunk.size(), size - pos);
    FillPayload(std::span<char>(chunk.data(), len), seed, pos);
    out.write(chunk.data(), static_cast<std::streamsize>(len));
  }
  out.close();
  if (!out) {
    std::filesystem::remove(path, errc);
    throw std::runtime_error("cannot write " + path.string());
  }
  return path;
}

Router LanServer::makeRouter(Listener& listener) {
  Router router;
  router.setPath(http::Method::GET, "/lan/info", [&listener](const HttpRequestView& req) {
    return req.makeResponse(InfoJson(req, listener.isTls), http::ContentTypeApplicationJson);
  });
  router.setPath(http::Method::GET, "/lan/stats", [&listener](const HttpRequestView& req) {
    return req.makeResponse(listener.server->stats().json_str(), http::ContentTypeApplicationJson);
  });
  router.setPath(http::Method::GET, "/lan/config", [&listener](const HttpRequestView& req) {
    return req.makeResponse(Format("{}", listener.appliedConfigGeneration));
  });
  router.setPath(http::Method::PUT, "/lan/config",
                 [&listener](const HttpRequestView& req) { return Configure(listener, req); });
  router.setPath(http::Method::GET, "/lan/bytes", [](const HttpRequestView& req) {
    PayloadParams params;
    if (const std::string_view error = ReadPayloadParams(req, params); !error.empty()) {
      return req.makeResponse(http::StatusCodeBadRequest, error);
    }
    return req.makeResponse(MakePayload(params.size, params.seed), http::ContentTypeApplicationOctetStream);
  });
  router.setPath(http::Method::GET, "/lan/file", [this](const HttpRequestView& req) {
    PayloadParams params;
    if (const std::string_view error = ReadPayloadParams(req, params); !error.empty()) {
      return req.makeResponse(http::StatusCodeBadRequest, error);
    }
    File file(payloadFile(params.size, params.seed).string());
    if (!file) {
      return req.makeResponse(http::StatusCodeInternalServerError, "cannot open the payload file");
    }
    return req.makeResponse().file(std::move(file), http::ContentTypeApplicationOctetStream);
  });
  router.setPath(http::Method::GET, "/lan/stream", [](const HttpRequestView& req, HttpResponseWriter& writer) {
    StreamParams params;
    if (const std::string_view error = ReadStreamParams(req, params); !error.empty()) {
      writer.status(http::StatusCodeBadRequest);
      writer.writeBody(error);
      writer.end();
      return;
    }
    writer.status(http::StatusCodeOK);
    writer.contentType(http::ContentTypeApplicationOctetStream);
    if (!params.chunked) {
      writer.contentLength(params.nbChunks * params.chunkSize);
    }
    std::string chunk(params.chunkSize, '\0');
    for (std::size_t idx = 0; idx < params.nbChunks; ++idx) {
      FillPayload(chunk, params.seed, idx * params.chunkSize);
      if (!writer.writeBody(chunk)) {
        break;
      }
    }
    writer.end();
  });
  router.setPath(http::Method::POST, "/lan/digest", [](const HttpRequestView& req) {
    const std::string_view body = req.body();
    return req.makeResponse(Format("{} {}", body.size(), Fnv1a64(body)));
  });
#ifdef AERONET_ENABLE_WEBSOCKET
  router.setWebSocket("/lan/ws", WebSocketEndpoint::WithFactory(MakeEchoHandler));
#endif
  return router;
}

}  // namespace aeronet::lan
