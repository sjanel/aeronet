#include "aeronet/single-http-server.hpp"

#ifdef AERONET_WINDOWS
#include <ws2tcpip.h>
#else
#include <sys/socket.h>  // sockaddr_storage
#endif

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/connection.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/event.hpp"
#include "aeronet/file-loader.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/internal/connection-io.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/internal/http1-pipeline.hpp"
#include "aeronet/internal/protocol-dispatch.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/server-stats.hpp"
#include "aeronet/signal-handler.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/tcp-no-delay-mode.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"
#include "tunnel-manager.hpp"

#ifdef AERONET_ENABLE_HTTP2
#include "aeronet/http2-frame-types.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/tls-metrics.hpp"
#endif

#ifdef AERONET_ENABLE_TEST_HOOKS
#include "aeronet/transport-test-hook.hpp"
#endif

namespace aeronet {

namespace {

// Whether the accepted sockets get TCP_NODELAY (see TcpNoDelayMode).
bool TcpNoDelayActive(const HttpServerConfig& config) { return config.tcpNoDelay != TcpNoDelayMode::Disabled; }

// Tells whether the connection of a socket reported with 'events' failed: reset by its peer, for instance.
bool IsConnectionFailed([[maybe_unused]] NativeHandle fd, [[maybe_unused]] EventBmp events) noexcept {
#ifdef AERONET_WINDOWS
  return (events & EventErr) != 0;  // not told by SO_ERROR
#else
  return GetSocketError(fd) != 0;  // kqueue only reports a hang-up
#endif
}

// Resumes a file send whose next bytes were loaded, 'pContext' being the ServerContext.
void ResumeFileSend(void* pContext, const internal::FileLoader::Requester& requester) {
  internal::ServerContext& ctx = *static_cast<internal::ServerContext*>(pContext);
  const auto [fd, streamId, offset] = requester;
  const auto cnxIt = ctx.connections.findConnection(fd);
  if (cnxIt == ctx.connections.end()) {
    return;
  }
  // Possibly a newer connection with the same descriptor. If it is loading a region at the same offset, it is taken
  // for loaded: at worst, the event loop reads it.
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  ctx.io.serveOrClose(fd, [&] {
    if (streamId == 0 ? state.isSendingFile() && state.fileSend.loadProgress.complete(offset) &&
                            state.fileSend.filePayload.offset >= offset
                      : state.protocolHandler != nullptr && state.protocolHandler->onFileLoaded(streamId, offset)) {
      ctx.io.deferOutput(fd, state);
    }
  });
}

}  // namespace

// ============================================================================
// Event loop
// ============================================================================

void SingleHttpServer::eventLoop() {
  // Apply any pending config updates posted from other threads.
  applyPendingUpdates();

  if (_ctx.tunnels != nullptr && _ctx.tunnels->hasResolvedTargets()) {
    _ctx.tunnels->completeResolvedTunnels();
  }
  if (_ctx.fileLoader != nullptr && _ctx.fileLoader->hasLoaded()) {
    _ctx.fileLoader->resumeLoaded(&ResumeFileSend, &_ctx);
  }

  // Poll for events. The connections deferred by ConnectionIo::deferInput() and deferOutput() are served at the end of
  // this iteration: the poll then only collects the events already ready, without waiting.
  const bool waitForEvents = !_ctx.io.hasDeferredConnections();
  const std::span<const EventLoop::EventFd> events = _ctx.eventLoop.poll(waitForEvents);

  // Update cached now time. The Date header is not derived from it: each response reads its own second (see
  // internal::DateHeaderCache), the handlers run after this point and may block.
  const auto now = std::chrono::steady_clock::now();
  _ctx.connections.now = now;

  // Publish the loop heartbeat (see internal::Lifecycle::loopHeartbeat): a single relaxed store of the 'now' we just
  // read. A dedicated probe listener (MultiHttpServer, see BuiltinProbesConfig::dedicatedPort) reads it to tell a loop
  // wedged inside a request handler from an idle or progressing one - without any bookkeeping on the handler hot path.
  _ctx.lifecycle.loopHeartbeat(now);

  bool maintenanceTick = false;

  if (events.data() == nullptr) [[unlikely]] {
    // Unrecoverable poll failure (logged by EventLoop::poll()): the server stops, right away in the maintenance below.
    // Waiting for a later maintenance tick would spin on a poll that keeps failing without waiting.
    _ctx.telemetry.counterAdd("aeronet.events.errors", 1);
    log::error("Event loop poll failed: stopping the server");
    _ctx.lifecycle.exchangeStopping();
    maintenanceTick = true;
  } else if (!events.empty()) {
    // Read before the batch: the wakeup below may close the listener, whose event already polled in this batch must
    // then not be taken for the event of a connection.
    const NativeHandle listenFd = _listenSocket.fd();
    for (const EventLoop::EventFd event : events) {
      const NativeHandle fd = event.fd;
      if (fd == listenFd) {
        // Always attempt to accept new connections when the listener is signaled (unless closed since).
        // The lifecycle controls higher-level acceptance semantics; accepting here is safe and allows probes to
        // connect during drain.
        if (_listenSocket) {
          acceptNewConnections();
        }
      } else if (fd == _ctx.lifecycle.wakeupFd.fd()) {
        _ctx.lifecycle.wakeupFd.read();
        // When stop() is called from another thread it sets the state to Stopping and sends a wakeup. Close the
        // listener immediately so no new connections are accepted while we wait for the maintenance tick to clean up.
        if (_ctx.lifecycle.isStopping()) {
          closeListener();
          maintenanceTick = true;
        }
      } else if (fd == _maintenanceTimer.fd()) {
        _maintenanceTimer.drain();
        maintenanceTick = true;
      } else {
        _ctx.io.serveOrClose(fd, [&] { handleConnectionEvent(event, now); });
      }
    }
    // Request handlers run from the read path and may have blocked.
    restartKeepAliveIdleWindows(events, listenFd, now);
    _ctx.telemetry.counterAdd("aeronet.events.processed", static_cast<uint64_t>(events.size()));
  } else {
    // timeout / error::kInterrupted (treated as timeout). Retry pending writes to handle edge-triggered epoll timing
    // issues. With EPOLLET, if a socket becomes writable after sendfile() returns EAGAIN but before
    // epoll_ctl(EPOLL_CTL_MOD), we miss the edge. Periodic retries ensure we eventually resume. Not for a poll that did
    // not wait: there is one for each MiB of a download.
    maintenanceTick = waitForEvents;
  }

  if (_ctx.io.hasDeferredConnections()) {
    resumeDeferredConnections();
  }

  // Under high load epoll_wait may return immediately and never hit the timeout path.
  // We still need periodic maintenance for timeouts and edge-triggered sendfile progress.
  // On Windows the TimerFd does not fire real events (armPeriodic is a no-op);
  // maintenance runs only when poll returns empty (timeout). Under sustained event activity
  // the poll may never timeout, starving maintenance. Fall back to a time-based check.
#ifdef AERONET_WINDOWS
  if (!maintenanceTick && now - _lastMaintenanceTp >= _ctx.config.pollInterval) {
    maintenanceTick = true;
  }
#endif
  if (maintenanceTick) {
    runMaintenance(now);
  }
}

AERONET_ALWAYS_INLINE void SingleHttpServer::handleConnectionEvent(EventLoop::EventFd event,
                                                                   std::chrono::steady_clock::time_point now) {
  internal::ConnectionStorage& connections = _ctx.connections;
  const NativeHandle fd = event.fd;
  const EventBmp bmp = event.eventBmp;
  const auto cnxIt = connections.iterator(fd);
  if (!IsValid(connections, cnxIt)) [[unlikely]] {
    log::warn("fd # {} not found (stale epoll event or race)", fd);
    // Remove stale entry from the event-loop poller so it doesn't keep firing.
    // Safe to call here because we are inside the event-loop thread.
    _ctx.eventLoop.del(fd);
    return;
  }

  ConnectionState& eventState = connections.connectionState(cnxIt);
  eventState.lastActivity = now;
  _ctx.maintenance.refreshKeepAliveDeadline(cnxIt);

  CloseStatus closeStatus = CloseStatus::Keep;
  // EPOLLERR/EPOLLHUP/EPOLLRDHUP can be delivered without EPOLLIN.
  // Treat them as a read trigger so we promptly observe EOF/errors and close.
  EventBmp readEvents = bmp & (EventIn | EventErr | EventHup | EventRdHup);
#ifdef AERONET_LINUX
  // EPOLLERR also reports the zerocopy completion notifications queued in the socket error queue: read them,
  // releasing the buffers of the completed sends. A socket error (reset, timeout) comes with EPOLLHUP: an
  // EPOLLERR explained by notifications calls for no read.
  bool zerocopyCompletions = false;
  if ((bmp & EventErr) != 0 && _ctx.io.pollZerocopyCompletions(eventState).nbSends != 0) {
    readEvents &= ~EventErr;
    zerocopyCompletions = true;
  }
#endif
  bool readTrigger = readEvents != 0;
  // No read tells that the connection failed when its input is not read, or not anymore after its end (a tunnel
  // endpoint): a level-triggered poller (Windows) would report it at each poll.
  if (readTrigger && (eventState.isInputUnwatched() || (eventState.eofReceived && eventState.isTunneling())) &&
      IsConnectionFailed(fd, readEvents)) {
    if (!eventState.isTunneling()) {
      eventState.eofReceived = true;  // no input to wait for in a lingering close
      _ctx.io.closeConnection(cnxIt);
    } else if (_ctx.tunnels->handleFailure(cnxIt) == CloseStatus::Close) {
      _ctx.io.closeConnection(cnxIt);
    }
    return;
  }
  if ((bmp & EventOut) != 0) {
#ifdef AERONET_ENABLE_OPENSSL
    // A TLS handshake waiting for the socket to be writable (its flight did not fit in the socket send buffer)
    // is driven by the read path: the writable event alone would only flush the (empty) output.
    readTrigger = readTrigger || (eventState.transport.isTls() && !eventState.transport.handshakeDone());
#endif
    closeStatus = handleWritableClient(cnxIt);
  }
  if (readTrigger) {
    closeStatus =
        std::max(handleReadableClient(cnxIt, (readEvents & (EventErr | EventHup | EventRdHup)) == 0), closeStatus);
  }
#ifdef AERONET_LINUX
  else if (zerocopyCompletions && (bmp & EventOut) == 0 && eventState.canCloseConnectionForDrain()) {
    // A drain close was waiting for these completions.
    closeStatus = CloseStatus::Close;
  }
#endif
  if (closeStatus == CloseStatus::Close) {
    // A handler (e.g. the half-close of a tunnel peer) may have already recycled this connection via a nested
    // closeConnection call. Guard against that.
    const auto finalIt = connections.iterator(fd);
    if (IsValid(connections, finalIt)) {
      _ctx.io.closeConnection(finalIt);
    }
  }
}

void SingleHttpServer::resumeDeferredConnections() {
  // Re-process connections deferred by the per-event fairness cap, or whose input was left by the output backpressure.
  // Edge-triggered polling (EPOLLET / EV_CLEAR) only fires on state transitions;
  // a connection that still had TCP data after hitting the cap won't generate a new
  // read event, so we must re-read it here before waiting for events again.
  //
  // Taken out of ConnectionIo so that resumeDeferredConnection can safely defer inputs again without invalidating our
  // iteration and without losing them to a blanket clear().
  for (const NativeHandle pendingFd : _ctx.io.takeDeferredConnections()) {
    const auto pendingIt = _ctx.connections.findConnection(pendingFd);
    if (pendingIt == _ctx.connections.end()) {
      continue;
    }
    _ctx.io.serveOrClose(pendingFd, [&] { completeOutOfBatchRead(pendingFd, resumeDeferredConnection(pendingIt)); });
  }
}

void SingleHttpServer::runMaintenance(std::chrono::steady_clock::time_point now) {
#ifdef AERONET_WINDOWS
  _lastMaintenanceTp = now;
#endif
  const auto nbActiveConnections = _ctx.connections.size();

  _ctx.telemetry.gauge("aeronet.connections.active_count", static_cast<int64_t>(nbActiveConnections));
  _ctx.telemetry.gauge("aeronet.events.capacity_current_count", static_cast<int64_t>(_ctx.eventLoop.capacity()));

  _ctx.maintenance.sweepIdleConnections();

  if (_ctx.tunnels != nullptr) {
    _ctx.tunnels->expirePendingTunnels(now);
  }

#ifdef AERONET_LINUX
  _ctx.io.releaseResetZerocopyBuffers(now);
#endif

  if (_ctx.accessLog) {
    _ctx.accessLog.flush();
  }

  internal::Lifecycle& lifecycle = _ctx.lifecycle;
  if (lifecycle.isStopping() || (lifecycle.isDraining() && nbActiveConnections == 0)) {
    closeListenerAndConnections();
    enterIdle();
    if (!isInMultiHttpServer()) {
      log::info("Server stopped");
    }
  } else if (lifecycle.isDraining()) {
    if (lifecycle.drainDeadlineReached(now)) {
      log::warn("Drain deadline reached with {} active connection(s); forcing close", nbActiveConnections);
      closeListenerAndConnections();
      enterIdle();
      log::info("Server drained after deadline");
    }
  } else if (SignalHandler::IsStopRequested()) {
    beginDrain(SignalHandler::GetMaxDrainPeriod());
  }

  // After the closes above, whose counters are then exported without waiting for the next tick.
  _ctx.telemetry.flush();

  // Also shrink per-thread scratch buffers used during decompression / header parsing, and the input buffer lent to the
  // reads.
  _ctx.sharedBuffers.shrink_to_fit();
  _ctx.io.shrinkLentInBuffer();
}

void SingleHttpServer::updateMaintenanceTimer() {
  // Periodic maintenance timer: drives idle sweeps / housekeeping without relying on epoll_wait timeouts.
  using namespace std::chrono;

  const HttpServerConfig& config = _ctx.config;
  // The timeouts are positive, max() for a disabled one (without effect here).
  milliseconds minTimeout = milliseconds::max();
  const auto consider = [&](milliseconds dur) { minTimeout = std::min(minTimeout, dur); };

  // Keep-alive enabled or not: it also applies to the HTTP/2 connections and to the output waiting for its client.
  consider(config.keepAliveTimeout);
  consider(config.headerReadTimeout);
  consider(config.bodyReadTimeout);
  consider(config.pollInterval);

#ifdef AERONET_ENABLE_OPENSSL
  if (config.tls.enabled) {
    consider(config.tls.handshakeTimeout);
  }
#endif

  assert(minTimeout != milliseconds::max());

  _maintenanceTimer.armPeriodic(minTimeout);
}

#ifdef AERONET_LINUX
void SingleHttpServer::syncListenerTcpNoDelay() {
  const bool enable = TcpNoDelayActive(_ctx.config);
  // A closed listener is synced by initListener() once created again.
  if (enable == _listenerTcpNoDelay || !_listenSocket) {
    return;
  }
  if (SetTcpNoDelay(_listenSocket.fd(), enable)) [[likely]] {
    _listenerTcpNoDelay = enable;
  } else {
    const auto err = LastSystemError();
    log::error("setsockopt(TCP_NODELAY, {}) failed for listener fd # {} err={}", enable, _listenSocket.fd(), err);
    _ctx.telemetry.counterAdd("aeronet.connections.errors.tcp_nodelay_failed", 1UL);
  }
}
#endif

void SingleHttpServer::closeListener() noexcept {
  if (_listenSocket) {
#ifndef AERONET_WINDOWS
    // On POSIX, epoll_ctl(DEL) / kevent(EV_DELETE) are kernel-level thread-safe,
    // so removing the fd from the event loop while the poll thread is blocked is fine.
    _ctx.eventLoop.del(_listenSocket.fd());
#endif
    // On Windows, EventLoop::del() modifies user-space structures: calling it from a different thread while the event
    // loop polls would be a data race. Just close the socket: the event loop drops it by itself.
    _listenSocket.close();
    // Trigger wakeup to break any blocking poll quickly.
    _ctx.lifecycle.wakeupFd.send();
  }
}

void SingleHttpServer::closeListenerAndConnections() {
  closeListener();
  _ctx.io.closeAllConnections();
}

void SingleHttpServer::restartKeepAliveIdleWindows(std::span<const EventLoop::EventFd> events, NativeHandle listenFd,
                                                   std::chrono::steady_clock::time_point batchStart) {
  // Keep-alive enabled or not: keepAliveTimeout also bounds the time a response waits for its client without progress.
  // The batches too short to matter (see kIdleWindowPrecision) do not update their connections a second time.
  std::chrono::milliseconds idleTimeout = _ctx.config.keepAliveTimeout;
#ifdef AERONET_ENABLE_HTTP2
  idleTimeout = std::min(idleTimeout, _ctx.config.http2.streamIdleTimeout);
#endif
  const auto workEnd = std::chrono::steady_clock::now();
  if (workEnd - batchStart < idleTimeout / internal::ConnectionMaintenance::kIdleWindowPrecision) {
    return;
  }
  for (const EventLoop::EventFd event : events) {
    // The listener as polled: the stop wakeup of this batch may have closed it since.
    if (event.fd != listenFd && event.fd != _ctx.lifecycle.wakeupFd.fd() && event.fd != _maintenanceTimer.fd()) {
      _ctx.maintenance.restartKeepAliveIdleWindow(event.fd, workEnd);
    }
  }
}

ServerStats SingleHttpServer::stats() const {
  const internal::ServerStatsInternal& stats = _ctx.stats;
  ServerStats statsOut;
  statsOut.totalBytesQueued = stats.totalBytesQueued.load();
  statsOut.totalBytesWrittenImmediate = stats.totalBytesWrittenImmediate.load();
  statsOut.totalBytesWrittenFlush = stats.totalBytesWrittenFlush.load();
  statsOut.deferredWriteEvents = stats.deferredWriteEvents.load();
  statsOut.flushCycles = stats.flushCycles.load();
  statsOut.epollModFailures = stats.epollModFailures.load();
  statsOut.maxConnectionOutboundBuffer = stats.maxConnectionOutboundBuffer.load();
  statsOut.totalRequestsServed = stats.totalRequestsServed.load();
  statsOut.zerocopySends = stats.zerocopySends.load();
  statsOut.zerocopyBytes = stats.zerocopyBytes.load();
  statsOut.zerocopyCompletedSends = stats.zerocopyCompletedSends.load();
  statsOut.zerocopyCopiedSends = stats.zerocopyCopiedSends.load();
  statsOut.zerocopyNoBufferSpaceFallbacks = stats.zerocopyNoBufferSpaceFallbacks.load();
  statsOut.zerocopyRetainLimitFallbacks = stats.zerocopyRetainLimitFallbacks.load();
  statsOut.zerocopyResetConnections = stats.zerocopyResetConnections.load();
#ifdef AERONET_ENABLE_OPENSSL
  const TlsMetricsInternal& tlsMetrics = _ctx.tls.metrics();
  statsOut.tlsHandshakesSucceeded = tlsMetrics.handshakesSucceeded.load();
  statsOut.tlsHandshakesFull = tlsMetrics.handshakesFull.load();
  statsOut.tlsHandshakesResumed = tlsMetrics.handshakesResumed.load();
  statsOut.tlsHandshakesFailed = tlsMetrics.handshakesFailed.load();
  statsOut.tlsHandshakesRejectedConcurrency = tlsMetrics.handshakesRejectedConcurrency.load();
  statsOut.tlsHandshakesRejectedRateLimit = tlsMetrics.handshakesRejectedRateLimit.load();
  statsOut.tlsClientCertPresent = tlsMetrics.clientCertPresent.load();
  statsOut.tlsAlpnStrictMismatches = tlsMetrics.alpnStrictMismatches.load();
  // The maps are updated by the event loop on TLS handshakes.
  std::scoped_lock lock(tlsMetrics.mapsMutex.mutex);
  statsOut.tlsAlpnDistribution.reserve(tlsMetrics.alpnDistribution.size());
  for (const auto& [key, value] : tlsMetrics.alpnDistribution) {
    statsOut.tlsAlpnDistribution.emplace_back(key, value);
  }
  statsOut.tlsHandshakeFailureReasons.reserve(tlsMetrics.handshakeFailureReasons.size());
  for (const auto& [key, value] : tlsMetrics.handshakeFailureReasons) {
    statsOut.tlsHandshakeFailureReasons.emplace_back(key, value);
  }
  statsOut.tlsVersionCounts.reserve(tlsMetrics.versionCounts.size());
  for (const auto& [key, value] : tlsMetrics.versionCounts) {
    statsOut.tlsVersionCounts.emplace_back(key, value);
  }
  statsOut.tlsCipherCounts.reserve(tlsMetrics.cipherCounts.size());
  for (const auto& [key, value] : tlsMetrics.cipherCounts) {
    statsOut.tlsCipherCounts.emplace_back(key, value);
  }
  statsOut.tlsHandshakeDurationCount = tlsMetrics.handshakeDurationCount.load();
  statsOut.tlsHandshakeDurationTotalNs = tlsMetrics.handshakeDurationTotalNs.load();
  statsOut.tlsHandshakeDurationMaxNs = tlsMetrics.handshakeDurationMaxNs.load();
  statsOut.ktlsSendEnabledConnections = tlsMetrics.ktlsSendEnabledConnections.load();
  statsOut.ktlsSendEnableFallbacks = tlsMetrics.ktlsSendEnableFallbacks.load();
  statsOut.ktlsSendForcedShutdowns = tlsMetrics.ktlsSendForcedShutdowns.load();
  statsOut.ktlsSendBytes = tlsMetrics.ktlsSendBytes.load();
  statsOut.tlsIdleBufferReleases = tlsMetrics.idleBufferReleases.load();
#endif
  return statsOut;
}

// ============================================================================
// Connections
// ============================================================================

void SingleHttpServer::acceptNewConnections() {
  // Cap the number of connections accepted per event-loop iteration to avoid starving existing connections when a burst
  // of new connections arrives (e.g. wrk opening 1000b connections simultaneously).  Remaining connections stay in the
  // kernel backlog and will be accepted on the next EPOLLIN on the listen socket.
  const auto maxAcceptBatch = _ctx.config.maxAcceptBatchSize;
  assert(maxAcceptBatch > 0);
  for (decltype(_ctx.config.maxAcceptBatchSize) accepted = 0; accepted < maxAcceptBatch; ++accepted) {
    sockaddr_storage peerAddress;
    Connection cnx(_listenSocket, peerAddress);
    if (!cnx) {
      // no more waiting connections
      break;
    }
    const NativeHandle cnxFd = cnx.fd();
    _ctx.io.serveOrClose(cnxFd, [&] { serveNewConnection(std::move(cnx), peerAddress); });
    // Once served: most connections closed by their first request (Connection: close) are never registered.
    _ctx.io.serveOrClose(cnxFd, [&] { _ctx.io.registerAcceptedConnection(); });
  }
}

void SingleHttpServer::serveNewConnection(Connection&& cnx, const sockaddr_storage& peerAddress) {
  internal::ConnectionStorage& connections = _ctx.connections;
  const HttpServerConfig& config = _ctx.config;
  const auto cnxFd = cnx.fd();
  // Not inherited from the listener like TCP_NODELAY: a socket whose SO_SNDBUF is set no longer returns to the
  // automatic tuning (Linux), which a configuration update back to 0 needs for the connections accepted after it.
  if (config.socketSendBufferBytes != 0 && !SetSendBufferSize(cnxFd, static_cast<int>(config.socketSendBufferBytes)))
      [[unlikely]] {
    const auto err = LastSystemError();
    log::error("setsockopt(SO_SNDBUF, {}) failed for fd # {} err={}", config.socketSendBufferBytes, cnxFd, err);
    _ctx.telemetry.counterAdd("aeronet.connections.errors.send_buffer_failed", 1UL);
  }

  _ctx.maintenance.reserveDeadline();
  const ConnectionIt cnxIt = connections.emplace(std::move(cnx));
  _ctx.io.deferRegistration(cnxFd);

  _ctx.telemetry.counterAdd("aeronet.connections.accepted", 1UL);

  ConnectionState& state = connections.connectionState(cnxIt);

  // The timeouts of the connection start now: a handler may have blocked since the start of the event loop iteration.
  state.lastActivity = std::chrono::steady_clock::now();
  state.initializeStateNewConnection(config, peerAddress);

#ifdef AERONET_LINUX
  // Inherited from the listener (see syncListenerTcpNoDelay()): no setsockopt() per connection.
  state.corkable = _listenerTcpNoDelay;
#else
  if (TcpNoDelayActive(config)) {
    state.corkable = SetTcpNoDelay(cnxFd);
    if (!state.corkable) [[unlikely]] {
      const auto err = LastSystemError();
      log::error("setsockopt(TCP_NODELAY) failed for fd # {} err={}", cnxFd, err);
      _ctx.telemetry.counterAdd("aeronet.connections.errors.tcp_nodelay_failed", 1UL);
    }
  }
#endif

#ifdef AERONET_ENABLE_OPENSSL
  if (_ctx.tls.hasContext()) {
    if (!_ctx.tls.startHandshake(state, cnxFd)) {
      _ctx.io.closeConnection(cnxIt);
      return;
    }
  } else {
    state.transport = Transport(cnxFd);
  }
#else
  state.transport = Transport(cnxFd);
#endif

#ifdef AERONET_ENABLE_TEST_HOOKS
  // Test hook: allow tests to wrap/decorate the transport for fault injection.
  state.transport = test::ApplyTransportDecorator(std::move(state.transport));
#endif

#ifdef AERONET_LINUX
  // MSG_ZEROCOPY needs a plain socket: accepted ones inherit SO_ZEROCOPY from the listener (see initListener()).
  state.zerocopyEnabled = state.zerocopyEnabled && _ctx.io.zerocopySupported() && state.transport.isPlain();
#endif

  _ctx.maintenance.refreshKeepAliveDeadline(cnxIt);

  // The header read timer of its first request starts now: a client that does not send it is answered 408 once
  // headerReadTimeout elapsed. The timers of the next ones start with their first bytes (see handleReadableClient()).
  _ctx.maintenance.startHeaderReadTimer(state);

  // Serve the input that came with the connection setup (TLS ClientHello, request, h2c preface...) without waiting
  // for its first readable event.
  completeOutOfBatchRead(cnxFd, handleReadableClient(cnxIt, true));
}

bool SingleHttpServer::finalizeTlsHandshakeIfReady([[maybe_unused]] NativeHandle fd, ConnectionState& state) {
  if (state.tlsEstablished || !state.transport.handshakeDone()) {
    return false;
  }
#ifdef AERONET_ENABLE_OPENSSL
  _ctx.tls.finalizeHandshake(fd, state);
#ifdef AERONET_ENABLE_HTTP2
  if (_ctx.config.http2.enable && state.tlsInfo.selectedAlpn() == http2::kAlpnH2) {
    // The server sends its SETTINGS right away, flushed by the caller through the protocol gather path.
    _ctx.dispatch.installHttp2Handler(fd, state, true);
  }
#endif
#endif
  state.tlsEstablished = true;
  return state.isAnyCloseRequested();
}

SingleHttpServer::CloseStatus SingleHttpServer::handleWritableClient(ConnectionIt cnxIt) {
  const NativeHandle fd = cnxIt->fd();
  if (_ctx.connections.connectionState(cnxIt).isTunneling() &&
      _ctx.tunnels->handleWritable(cnxIt) == CloseStatus::Close) {
    return CloseStatus::Close;
  }
  _ctx.io.flushOutbound(cnxIt);

  // Once EPOLLOUT drained the output, resume the input left by its backpressure directly: edge-triggered polling may
  // not deliver another read event.
  _ctx.dispatch.processBufferedInput(fd);
  ConnectionState& state = _ctx.connections.connectionState(fd);
  // The records that the TLS transport read ahead while the input processing was stopped are not reported by the
  // kernel either.
  if (!state.hasPendingOutput() && !state.isAnyCloseRequested() && state.transport.hasPendingReadData()) {
    _ctx.io.deferInput(fd, state);
  }
  return state.canCloseConnectionForDrain() ? CloseStatus::Close : CloseStatus::Keep;
}

SingleHttpServer::CloseStatus SingleHttpServer::resumeDeferredConnection(ConnectionIt cnxIt) {
  const auto fd = cnxIt->fd();
  ConnectionState& deferredState = _ctx.connections.connectionState(cnxIt);
  const bool inputDeferred = deferredState.inputDeferred;
  const bool outputDeferred = deferredState.outputDeferred;
  deferredState.inputDeferred = false;
  deferredState.outputDeferred = false;
  if (deferredState.isLingering()) {
    return _ctx.io.discardLingeringInput(cnxIt);
  }
  if (outputDeferred) {
    _ctx.io.flushOutbound(cnxIt);
    if (!inputDeferred) {
      return deferredState.canCloseConnectionForDrain() ? CloseStatus::Close : CloseStatus::Keep;
    }
  }
  _ctx.dispatch.processBufferedInput(fd);
  ConnectionState& state = _ctx.connections.connectionState(_ctx.connections.iterator(fd));
  if (state.inputDeferred || state.isAnyCloseRequested()) {
    // Its responses reached the fairness budget or the output limit again, or it closes: nothing more to read now.
    return state.canCloseConnectionForDrain() ? CloseStatus::Close : CloseStatus::Keep;
  }
  return handleReadableClient(_ctx.connections.iterator(fd), false);
}

void SingleHttpServer::completeOutOfBatchRead(NativeHandle fd, CloseStatus closeStatus) {
  if (closeStatus == CloseStatus::Close) {
    if (const auto cnxIt = _ctx.connections.iterator(fd); IsValid(_ctx.connections, cnxIt)) {
      _ctx.io.closeConnection(cnxIt);
    }
  } else {
    // Not covered by restartKeepAliveIdleWindows(): the requests read here (such as the ones that a client sends with
    // its connection setup, like an h2c client with prior knowledge) may have run handlers that blocked.
    _ctx.maintenance.restartKeepAliveIdleWindow(fd);
  }
}

SingleHttpServer::CloseStatus SingleHttpServer::handleReadableClient(ConnectionIt cnxIt, bool stopOnShortRead) {
  internal::ConnectionStorage& connections = _ctx.connections;
  const HttpServerConfig& config = _ctx.config;
  ConnectionState* pCnx = connections.pConnectionState(cnxIt);
  assert(pCnx != nullptr);

  if (pCnx->isLingering()) [[unlikely]] {
    return _ctx.io.discardLingeringInput(cnxIt);
  }

  // Pending output can legitimately be non-empty when we get EPOLLIN.
  // This happens with partial writes and very commonly with TLS (SSL_read/handshake progress
  // can generate outbound records that must be written before further progress).
  // Opportunistically flush here; if still blocked on write, yield and wait for EPOLLOUT: the input is read once the
  // output drained, edge-triggered polling not reporting it again. HTTP/2 reads on up to its output high-water mark.
  if (pCnx->hasPendingOutputOrFile()) {
    _ctx.io.flushServedOutput(cnxIt);
    if (pCnx->outputBlocksInput()) {
      // The flush waits for the writable event (a failure to register it drops the output), for the end of this
      // iteration once it used its budget up, or for its file to be loaded.
      assert(pCnx->waitingWritable || pCnx->outputDeferred || pCnx->fileSend.loadProgress.loading != 0);
      pCnx->inputBlockedByOutput = true;
      _ctx.io.unwatchInput(cnxIt);
      return CloseStatus::Keep;
    }
  }
  _ctx.io.watchInput(cnxIt);

  // A tunnel endpoint relays raw bytes to its peer.
  if (pCnx->isTunneling() || pCnx->tunnelPending) {
    return _ctx.tunnels->handleReadable(cnxIt, stopOnShortRead);
  }

  // The input is resumed at the end of this event loop iteration: the complete requests or frames left in the input
  // buffer are served, then the socket is read (see resumeDeferredConnection()). Read now, the end of the input of a
  // client half-closing its connection would close it before they are.
  if (pCnx->inputDeferred) {
    return CloseStatus::Keep;
  }

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  if (pCnx->protocolHandler == nullptr && internal::Http1Pipeline::PauseReadingDuringAsyncHandler(*pCnx)) {
    _ctx.io.unwatchInput(cnxIt);
    return pCnx->canCloseConnectionForDrain() ? CloseStatus::Close : CloseStatus::Keep;
  }
#endif

  std::size_t bytesReadThisEvent = 0;
  // The bytes written while serving the input count toward the fairness budget too: a small request can have a large
  // response, so a client pipelining such requests (an HTTP/2 client keeping several streams busy, say) would otherwise
  // keep the event loop on its connection, while the other ones wait, until it has sent a whole budget of requests.
  const uint64_t bytesWrittenAtEventStart = _ctx.totalBytesWritten();
  const NativeHandle fd = cnxIt->fd();

  // Without pending input, the connection reads into the input buffer of the event loop rather than into its own:
  // HTTP/2 or WebSocket messages of tens of kilobytes on many connections would otherwise be received in cold memory,
  // and each idle keep-alive connection would hold an input buffer. It is released below if the input was entirely
  // served, the connection keeping it otherwise.
  _ctx.io.lendInBuffer(*pCnx);

  while (true) {
    // Re-set the pointer on each loop iteration in case of connection state reallocations.
    cnxIt = connections.iterator(fd);
    pCnx = connections.pConnectionState(fd);

    const std::size_t chunkSize = config.computeReadChunkSize(bytesReadThisEvent, pCnx->readSizeShift);
    assert(chunkSize > 0);
    const auto [count, want] = pCnx->transportRead(config, chunkSize);
    // If the TLS handshake completed during this read, finalize it before the error / EOF handling below: its result
    // (negotiated ALPN, cipher, version, client certificate, metrics) is recorded even if the same read failed.
    if (finalizeTlsHandshakeIfReady(fd, *pCnx)) {
      return CloseStatus::Close;
    }
    if (count != 0) {
      _ctx.maintenance.trackReceivedBytes(*pCnx, connections.now);
    }
    if (want == TransportHint::Error) [[unlikely]] {
      log::debug("Closing fd # {} on transport read error err={}", fd, LastSystemError());
#ifdef AERONET_ENABLE_OPENSSL
      _ctx.tls.reportInterruptedHandshake(*pCnx, fd, want);
#endif
      // No input to wait for in a lingering close.
      pCnx->eofReceived = true;
      return CloseStatus::Close;
    }
    if (want != TransportHint::None) {
      // Non-fatal: transport needs the socket to be readable or writable before proceeding.
      if (want == TransportHint::WriteReady && !pCnx->waitingWritable && !_ctx.io.enableWritableInterest(cnxIt)) {
        return CloseStatus::Close;
      }
      break;
    }
    if (count == 0) {
#ifdef AERONET_ENABLE_OPENSSL
      _ctx.tls.reportInterruptedHandshake(*pCnx, fd);
#endif
      // The reading stops while the HTTP/1 output waits for the socket: the end of the input of a client half-closing
      // its connection right after its requests is only read once their responses are written.
      assert(pCnx->outQueue.empty() && !pCnx->isSendingFile());
      pCnx->eofReceived = true;
      if (pCnx->hasPendingOutput() || pCnx->isLoadingProtocolFile() || pCnx->isProtocolAwaitingDeferredWork()) {
        // HTTP/2 reads on while its output waits for the socket (see ConnectionState::outputBlocksInput()), for the
        // disk or for deferred work: its responses are written (flushed below), then it closes. (So is the server
        // preface queued by the TLS handshake that this read completed.)
        pCnx->requestDrainAndClose();
        _ctx.io.unwatchInput(cnxIt);
        break;
      }
      // An orderly EOF only tells that the peer stopped sending: while the kernel still sends with zerocopy, close once
      // these sends completed instead of aborting them (see ConnectionIo::closeConnection()).
      if (pCnx->hasZerocopySendsInFlight()) {
        pCnx->requestDrainAndClose();
        return CloseStatus::Keep;
      }
      return CloseStatus::Close;
    }

    bytesReadThisEvent += static_cast<std::size_t>(count);
    _ctx.telemetry.counterAdd("aeronet.bytes.read", static_cast<uint64_t>(count));

    // A plain socket read returning less than requested emptied the kernel receive queue. Edge-triggered polling
    // reports any byte arriving after it, so the next read would only return EAGAIN: skip that syscall.
    // Server TLS reads qualify too: they read ahead and decrypt records until the socket would block, unless the
    // transport reports pending input (a peer close_notify or an error to report after the returned data).
    const bool drained =
        stopOnShortRead && count < chunkSize &&
        (pCnx->transport.isPlain() || (pCnx->transport.isTls() && !pCnx->transport.hasPendingReadData()));

    if (_ctx.dispatch.processConnectionInput(cnxIt)) {
      // Stopped by output waiting for the socket, the input processing recorded the input it left in the input buffer
      // or in the transport. Edge-triggered polling does not report the input left in the socket either: read it once
      // the output drained.
      if (!drained) {
        ConnectionState& state = connections.connectionState(fd);
        if (state.outputBlocksInput()) {
          state.inputBlockedByOutput = true;
        }
      }
      break;
    }

    // CONNECT can switch this connection from HTTP parsing to raw tunneling inside
    // processConnectionInput(). The client can receive the 200 response and send its
    // first tunnel bytes before this edge-triggered read loop runs again. Continue in
    // tunnel mode immediately so those bytes are never fed back into the HTTP parser.
    cnxIt = connections.iterator(fd);
    pCnx = connections.pConnectionState(fd);
    if (pCnx->isTunneling()) {
      return _ctx.tunnels->relayInput(cnxIt, stopOnShortRead);
    }

    // A drained read left nothing to read, and later data raises a new event: no need to defer the connection.
    if (!drained &&
        config.fairnessBudgetExhausted(bytesReadThisEvent +
                                       static_cast<std::size_t>(_ctx.totalBytesWritten() - bytesWrittenAtEventStart))) {
      // Edge-triggered polling (EPOLLET / EV_CLEAR): data may remain in the TCP buffer
      // after the fairness cap. No new read event fires on a non-empty→non-empty transition,
      // so defer this fd to read it again after the other ready connections have been served.
      _ctx.io.deferInput(fd, *pCnx);
      break;
    }

    // The head of the current HTTP/1.1 request may still be incomplete after this read: bound its size and its
    // reception time.
    if (pCnx->parsingHeaders && _ctx.http1.rejectIncompleteHead(cnxIt)) {
      break;  // closed once its error response is written
    }

    if (drained) {
      break;
    }
  }
  // The input processing may have inserted connections.
  cnxIt = connections.iterator(fd);
  pCnx = connections.pConnectionState(fd);
  _ctx.io.releaseServedInBuffer(*pCnx);
  // Try to flush again after reading new data, in case TLS needed the read to proceed with write
  if (pCnx->hasPendingOutput()) {
    _ctx.io.flushServedOutput(cnxIt);
  }
  return pCnx->canCloseConnectionForDrain() ? CloseStatus::Close : CloseStatus::Keep;
}

}  // namespace aeronet
