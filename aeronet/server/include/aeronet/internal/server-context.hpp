#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "aeronet/access-log-writer.hpp"
#include "aeronet/adaptive-poll-timeout.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/file-load-progress.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-request-dispatch.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/connection-io.hpp"
#include "aeronet/internal/connection-maintenance.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/internal/date-header-cache.hpp"
#include "aeronet/internal/http1-pipeline.hpp"
#include "aeronet/internal/lifecycle.hpp"
#include "aeronet/internal/pending-updates.hpp"
#include "aeronet/internal/protocol-dispatch.hpp"
#include "aeronet/internal/shared-buffers.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/router.hpp"
#include "aeronet/server-callbacks.hpp"
#include "aeronet/single-writer-counter.hpp"
#include "aeronet/tracing/tracer.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/async-resume-poster.hpp"
#include "aeronet/path-handlers.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/internal/tls-acceptor.hpp"
#include "aeronet/tls-handshake-callback.hpp"
#endif

#ifdef AERONET_ENABLE_HTTP2
#include "aeronet/hpack.hpp"
#include "aeronet/internal/http2-stream-request.hpp"
#include "aeronet/internal/recycled-objects.hpp"
#endif

#if defined(AERONET_ENABLE_WEBSOCKET) && defined(AERONET_ENABLE_ZLIB)
#include "aeronet/websocket-shared-deflate-streams.hpp"
#endif

namespace aeronet {
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
class ThreadPool;
#endif
}  // namespace aeronet

namespace aeronet::internal {

class FileLoader;
class TunnelManager;

// Updated by the event loop, read by SingleHttpServer::stats() from any thread.
struct ServerStatsInternal {
  SingleWriterCounter<uint64_t> totalBytesQueued;
  SingleWriterCounter<uint64_t> totalBytesWrittenImmediate;
  SingleWriterCounter<uint64_t> totalBytesWrittenFlush;
  SingleWriterCounter<uint64_t> deferredWriteEvents;
  SingleWriterCounter<uint64_t> flushCycles;
  SingleWriterCounter<uint64_t> epollModFailures;
  SingleWriterCounter<std::size_t> maxConnectionOutboundBuffer;
  SingleWriterCounter<uint64_t> totalRequestsServed;
  SingleWriterCounter<uint64_t> zerocopySends;
  SingleWriterCounter<uint64_t> zerocopyBytes;
  SingleWriterCounter<uint64_t> zerocopyCompletedSends;
  SingleWriterCounter<uint64_t> zerocopyCopiedSends;
  SingleWriterCounter<uint64_t> zerocopyNoBufferSpaceFallbacks;
  SingleWriterCounter<uint64_t> zerocopyRetainLimitFallbacks;
  SingleWriterCounter<uint64_t> zerocopyResetConnections;
};

// The user callbacks of a server, used by its event loop only (see SingleHttpServer::submitCallbacksUpdate()).
struct ServerCallbacks {
  ParserErrorCallback parserErr;
  MetricsCallback metrics;
  MiddlewareMetricsCallback middlewareMetrics;
#ifdef AERONET_ENABLE_OPENSSL
  TlsHandshakeCallback tlsHandshake;
#endif
  ExpectationHandler expectation;
};

[[nodiscard]] PollTimeoutPolicy MakePollTimeoutPolicy(const HttpServerConfig& config);

// What the parts of a SingleHttpServer share: its configuration and runtime state, and the components serving its
// connections. Owned by the server (which keeps the lifecycle, the listener, the event loop dispatch and the updates),
// it is the single reference through which the components reach each other, as do the objects working on the
// connections (CONNECT tunnels, streaming response writers, HTTP/2 tunnel bridges).
// Each component points back to it: its copy and move operations point the components of the result to it.
struct ServerContext {
  // Default configuration and router, without event loop (created by SingleHttpServer::initListener()).
  ServerContext() noexcept;

  ServerContext(HttpServerConfig cfg, Router rtr);

  // The configuration, the router, the callbacks, the pending updates and the shared session ticket key store of
  // 'other', without any runtime state (no event loop).
  struct CopySetupTag {};
  ServerContext(const ServerContext& other, CopySetupTag);

  ServerContext(const ServerContext&) = delete;
  ServerContext(ServerContext&& other) noexcept;
  ServerContext& operator=(const ServerContext&) = delete;
  ServerContext& operator=(ServerContext&& other) noexcept;

  ~ServerContext();

  // The steps of the request pipeline shared by HTTP/1.1 and HTTP/2.
  [[nodiscard]] RequestPipeline requestPipeline() noexcept { return {router, telemetry, callbacks.middlewareMetrics}; }

  // Bytes written to all the connections so far, counted toward the fairness budget of the events that wrote them.
  [[nodiscard]] uint64_t totalBytesWritten() const noexcept {
    return stats.totalBytesWrittenImmediate.load() + stats.totalBytesWrittenFlush.load();
  }

  // Returns how many bytes of 'filePayload' (at most 'maxBytes', and FileLoadProgress::kRegionSize) the event loop can
  // send now. 0 if they are not in the page cache: they are loaded in the background, the send of the HTTP/1 connection
  // 'connectionFd' (or of its HTTP/2 stream 'streamId') being then resumed by the event loop
  // (FileLoader::resumeLoaded()). 'wereLoaded' tells that they were in the page cache shortly before: enough where the
  // file system cannot tell.
  [[nodiscard]] std::size_t loadedFileBytes(const FilePayload& filePayload, FileLoadProgress& progress,
                                            std::size_t maxBytes, NativeHandle connectionFd, uint32_t streamId,
                                            bool wereLoaded = false);

  // Tells whether the event loop can read the bytes of 'filePayload', a small file, without asking whether they are in
  // the page cache.
  [[nodiscard]] bool mayReadFile(const FilePayload& filePayload) const noexcept;

  // Returns the loader of the files that are not in the page cache, creating it if needed.
  [[nodiscard]] FileLoader& ensureFileLoader();

  // Populates and invokes the metrics callback and the access log for a completed request (HTTP/1.x or HTTP/2),
  // answered with 'bodySize' body bytes (see RequestMetrics::bytesOut).
  void emitRequestMetrics(const HttpRequestView& request, http::StatusCode status, std::size_t bodySize);

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Returns the poster making the event loop resume the coroutines of the connection 'connectionFd'.
  [[nodiscard]] AsyncResumePoster asyncResumePoster(NativeHandle connectionFd, uint32_t connectionGeneration) noexcept {
    return {
        .pPost = &PostAsyncResume,
        .pContext = this,
        .connectionFd = connectionFd,
        .connectionGeneration = connectionGeneration,
    };
  }

  // Queues the resumption of the coroutine of 'work', complete, for the event loop of the server context of its poster,
  // and wakes it up. Called from background threads, through the poster of the connection.
  static void PostAsyncResume(DeferredWork& work) noexcept;

  struct AsyncRoute {
    SharedAsyncRequestHandler handler;
    ThreadPool* pThreadPool;  // runs its deferred work
  };

  // The async handler of a request that RequestPipeline::CallRequestHandler() did not answer: the one of its route, or
  // for a StaticFileHandler, one that loads its file in the background, then calls it.
  [[nodiscard]] AsyncRoute asyncRoute(const Router::RoutingResult& routingResult);

  // Creates the thread pool of the deferred work from the configuration, unless it already has one (the pool of a
  // previous run, or the one of the first server of its MultiHttpServer).
  void ensureThreadPool();
#endif

  ServerStatsInternal stats;
  ServerCallbacks callbacks;
  PendingUpdates updates;
  HttpServerConfig config;
  CompressionState compressionState;
  DecompressionState decompressionState;
#if defined(AERONET_ENABLE_WEBSOCKET) && defined(AERONET_ENABLE_ZLIB)
  // permessage-deflate streams of the WebSocket connections, for the directions negotiated without context takeover.
  // Declared before the connections, whose handlers use them.
  websocket::SharedDeflateStreams webSocketDeflateStreams;
#endif
  EventLoop eventLoop;
  Lifecycle lifecycle;
  DateHeaderCache dateHeader;
  Router router;
  // Telemetry context - one per SingleHttpServer instance (no global singletons). Declared before the connections,
  // whose requests hold its spans: they are destroyed first.
  tracing::TelemetryContext telemetry;
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Runs the deferred work of the async handlers, shared by all the servers of a MultiHttpServer (none before the first
  // run). Declared before the connections, whose coroutine frames hold the tasks it runs.
  std::shared_ptr<ThreadPool> threadPool;
#endif
  ConnectionStorage connections;
  SharedBuffers sharedBuffers;
#ifdef AERONET_ENABLE_HTTP2
  // Requests of the closed HTTP/2 streams, reused by the next ones of any connection.
  RecycledObjects<Http2StreamRequest> http2Requests;
  // The last header block decoded, whichever its HTTP/2 connection.
  http2::DecodedHeaders http2DecodedHeaders;
#endif
  // Structured access log writer - one per event-loop thread.
  AccessLogWriter accessLog;
  // CONNECT tunnels: created by the first CONNECT request of a run, and destroyed when the event loop stops (always
  // null when the server does not run, so the special members of the server need not care).
  std::unique_ptr<TunnelManager> tunnels;
  // Same for the files to send that are not in the page cache: created by the first one of a run.
  std::unique_ptr<FileLoader> fileLoader;

  ConnectionIo io{*this};
  ConnectionMaintenance maintenance{*this};
  Http1Pipeline http1{*this};
  ProtocolDispatch dispatch{*this};
#ifdef AERONET_ENABLE_OPENSSL
  TlsAcceptor tls{*this};
#endif

 private:
  // Points the components to this context.
  void bindComponents() noexcept;
};

}  // namespace aeronet::internal
