#include "aeronet/internal/server-context.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>

#include "aeronet/adaptive-poll-timeout.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/file-load-progress.hpp"
#include "aeronet/file-loader.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router.hpp"
#include "aeronet/string-trim.hpp"
#include "aeronet/string-view-size-only-sentinel.hpp"
#include "tunnel-manager.hpp"  // IWYU pragma: keep (destruction of ServerContext::tunnels)

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <atomic>
#include <cassert>

#include "aeronet/async-resume-poster.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/static-file-handler.hpp"
#include "aeronet/thread-pool.hpp"
#endif

namespace aeronet::internal {

PollTimeoutPolicy MakePollTimeoutPolicy(const HttpServerConfig& config) {
  return PollTimeoutPolicy{
      .baseTimeout = config.pollInterval,
      .minFactor = config.pollIntervalMinFactor,
      .maxFactor = config.pollIntervalMaxFactor,
  };
}

// The default globalHeaders ("server: aeronet") never contain the separator that makes ConcatenatedHeaders throw.
// NOLINTNEXTLINE(bugprone-exception-escape)
ServerContext::ServerContext() noexcept = default;

ServerContext::ServerContext(HttpServerConfig cfg, Router rtr)
    : config(std::move(cfg)),
      compressionState(config.compression),
      eventLoop(MakePollTimeoutPolicy(config)),
      router(std::move(rtr)),
      telemetry(config.telemetry) {}

ServerContext::ServerContext(const ServerContext& other, [[maybe_unused]] CopySetupTag tag)
    : callbacks(other.callbacks),
      updates(other.updates),
      config(other.config),
      compressionState(config.compression),
      // do not copy the decompression state, we just use our own.
      // the event loop is created by SingleHttpServer::initListener().
      router(other.router),
      telemetry(config.telemetry) {
#ifdef AERONET_ENABLE_OPENSSL
  // Inherits the shared ticket key store for MultiHttpServer fan-out.
  tls.shareTicketKeyStore(other.tls.sharedTicketKeyStore());
#endif
}

// The date header cache, the access log writer and the tunnels (null when not running) are not moved: the cache is
// refreshed and the writer created again by the next run.
ServerContext::ServerContext(ServerContext&& other) noexcept
    : stats(std::exchange(other.stats, {})),
      callbacks(std::move(other.callbacks)),
      updates(std::move(other.updates)),
      config(std::move(other.config)),
      compressionState(std::move(other.compressionState)),
      decompressionState(std::move(other.decompressionState)),
#if defined(AERONET_ENABLE_WEBSOCKET) && defined(AERONET_ENABLE_ZLIB)
      webSocketDeflateStreams(std::move(other.webSocketDeflateStreams)),
#endif
      eventLoop(std::move(other.eventLoop)),
      lifecycle(std::move(other.lifecycle)),
      router(std::move(other.router)),
      telemetry(std::move(other.telemetry)),
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
      threadPool(std::move(other.threadPool)),
#endif
      connections(std::move(other.connections)),
      sharedBuffers(std::move(other.sharedBuffers)),
      io(std::move(other.io)),
      maintenance(std::move(other.maintenance)),
      http1(std::move(other.http1)),
      dispatch(std::move(other.dispatch))
#ifdef AERONET_ENABLE_OPENSSL
      ,
      tls(std::move(other.tls))
#endif
{
  compressionState.pCompressionConfig = &config.compression;
  bindComponents();
}

ServerContext& ServerContext::operator=(ServerContext&& other) noexcept {
  if (this != &other) {
    stats = std::exchange(other.stats, {});
    callbacks = std::move(other.callbacks);
    updates = std::move(other.updates);
    config = std::move(other.config);

    compressionState = std::move(other.compressionState);
    compressionState.pCompressionConfig = &config.compression;

    decompressionState = std::move(other.decompressionState);
#if defined(AERONET_ENABLE_WEBSOCKET) && defined(AERONET_ENABLE_ZLIB)
    webSocketDeflateStreams = std::move(other.webSocketDeflateStreams);
#endif
    eventLoop = std::move(other.eventLoop);
    lifecycle = std::move(other.lifecycle);
    router = std::move(other.router);
    // The connections before the telemetry: the old connections, holding spans of the old context, go first.
    connections = std::move(other.connections);
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    // After the connections, whose coroutine frames hold the tasks it runs.
    threadPool = std::move(other.threadPool);
#endif
    sharedBuffers = std::move(other.sharedBuffers);
    telemetry = std::move(other.telemetry);
    io = std::move(other.io);
    maintenance = std::move(other.maintenance);
    http1 = std::move(other.http1);
    dispatch = std::move(other.dispatch);
#ifdef AERONET_ENABLE_OPENSSL
    tls = std::move(other.tls);
#endif
    bindComponents();
  }
  return *this;
}

ServerContext::~ServerContext() = default;

void ServerContext::bindComponents() noexcept {
  io.bind(*this);
  maintenance.bind(*this);
  http1.bind(*this);
  dispatch.bind(*this);
#ifdef AERONET_ENABLE_OPENSSL
  tls.bind(*this);
#endif
}

void ServerContext::emitRequestMetrics(const HttpRequestView& request, http::StatusCode status, std::size_t bodySize) {
  std::string_view clientIp = "-";

  if (config.accessLog.useForwardedFor) {
    const std::string_view xff = request.headerValueOrEmpty("x-forwarded-for");
    if (!xff.empty()) {
      // Use the first (leftmost) IP from X-Forwarded-For
      const auto comma = xff.find(',');
      clientIp = TrimOws(xff.substr(0, comma));
    }
  }

  if (clientIp == "-") {
    const auto requestClientIp = request.clientAddress();
    if (!requestClientIp.empty()) {
      clientIp = requestClientIp;
    }
  }

  RequestMetrics metrics{
      status,
      request.method(),
      request.version(),
      // The request is counted already: when its head is parsed over HTTP/1.x, when it completes over HTTP/2.
      request._pConnectionInfo->requestsServed > 1,
      request.path(),
      clientIp,
      request.headerValueOrEmpty("user-agent"),
      // A request answered before its body is received only holds its Content-Length: none of it was read.
      IsSvSizeOnlyView(request._body) ? 0 : request._body.size(),
      bodySize,
      // Not from connections.now, read before the handlers run by this iteration of the event loop.
      std::chrono::steady_clock::now() - request.reqStart(),
  };

  if (accessLog) {
    accessLog.log(metrics);
  }

  if (callbacks.metrics) {
    callbacks.metrics(metrics);
  }
}

std::size_t ServerContext::loadedFileBytes(const FilePayload& filePayload, FileLoadProgress& progress,
                                           std::size_t maxBytes, NativeHandle connectionFd, uint32_t streamId,
                                           bool wereLoaded) {
  const auto& [file, offset, length] = filePayload;
  maxBytes = std::min({maxBytes, length, FileLoadProgress::kRegionSize});
  if (config.maxFileLoadThreads == 0) {
    return maxBytes;
  }
  const std::size_t end = offset + length;
  const auto loadState = [&](std::size_t regionOffset, std::size_t regionLength) {
    return fileLoader && fileLoader->isLoading(file, regionOffset, regionLength)
               ? File::LoadState::NotLoaded
               : file.loadState(regionOffset, regionLength);
  };
  // Whether the region starting at progress.loadedEnd, whose state is Unknown, was loaded recently.
  const auto wasLoaded = [&] {
    return fileLoader && fileLoader->wasLoaded(file, progress.loadedEnd,
                                               std::min(end - progress.loadedEnd, FileLoadProgress::kRegionSize));
  };
  const auto startLoad = [&](File::LoadState state) {
    if (!ensureFileLoader().load(file, end - progress.loadedEnd, {connectionFd, streamId, progress.loadedEnd},
                                 state == File::LoadState::Unknown)) {
      return false;
    }
    progress.loading = 1;
    return true;
  };
  if (offset >= progress.loadedEnd) {
    if (progress.loading != 0) {
      return 0;
    }
    const File::LoadState state = loadState(offset, maxBytes);
    if (state == File::LoadState::Loaded || (state == File::LoadState::Unknown && wereLoaded)) {
      return maxBytes;
    }
    progress.moveTo(offset);
    if (state == File::LoadState::Unknown && wasLoaded()) {
      progress.loadedEnd += FileLoadProgress::kRegionSize;
      return maxBytes;
    }
    return startLoad(state) ? 0 : maxBytes;
  }
  // The file is read from the disk: its next region is loaded while this one is sent, not earlier (the client may read
  // slowly).
  if (progress.loading == 0 && progress.loadedEnd < end &&
      progress.loadedEnd - offset <= FileLoadProgress::kRegionSize) {
    const File::LoadState state =
        loadState(progress.loadedEnd, std::min(end - progress.loadedEnd, FileLoadProgress::kRegionSize));
    if (state == File::LoadState::Loaded || (state == File::LoadState::Unknown && wasLoaded())) {
      progress.loadedEnd += FileLoadProgress::kRegionSize;
    } else {
      (void)startLoad(state);
    }
  }
  return std::min(maxBytes, progress.loadedEnd - offset);
}

bool ServerContext::mayReadFile(const FilePayload& filePayload) const noexcept {
  return config.maxFileLoadThreads == 0 ||
         (fileLoader && fileLoader->wasLoaded(filePayload.file, filePayload.offset, filePayload.length));
}

FileLoader& ServerContext::ensureFileLoader() {
  if (!fileLoader) {
    fileLoader = std::make_unique<FileLoader>(lifecycle.wakeupFd, config.maxFileLoadThreads);
  }
  return *fileLoader;
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
ServerContext::AsyncRoute ServerContext::asyncRoute(const Router::RoutingResult& routingResult) {
  if (const RequestHandler* pHandler = routingResult.requestHandler(); pHandler != nullptr) [[unlikely]] {
    const auto* pFileHandler = pHandler->target<StaticFileHandler>();
    assert(pFileHandler != nullptr);  // the only one that may not answer
    return {pFileHandler->loadingHandler(), &ensureFileLoader().threads()};
  }
  return {routingResult.sharedAsyncRequestHandler(), threadPool.get()};
}

void ServerContext::PostAsyncResume(DeferredWork& work) noexcept {
  auto& ctx = *static_cast<ServerContext*>(work.resumePoster.pContext);
  std::scoped_lock lock(ctx.updates.lock);
  ctx.updates.asyncResumptions.push(work);
  ctx.updates.hasAsyncResumptions.store(true, std::memory_order_release);
  // Still under the lock: once it is released, the server may be destroyed (see
  // SingleHttpServer::waitForOrphanedAsyncWork()).
  ctx.lifecycle.wakeupFd.send();
}

void ServerContext::ensureThreadPool() {
  if (!threadPool) {
    threadPool = std::make_shared<ThreadPool>(config.threadPool);
  }
}
#endif

}  // namespace aeronet::internal
