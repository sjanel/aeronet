#include "aeronet/internal/connection-maintenance.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/internal/keep-alive-deadline-queue.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/zerocopy.hpp"

#ifdef AERONET_ENABLE_HTTP2
#include "aeronet/http2-protocol-handler.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/tls-handshake-failure-reasons.hpp"
#include "aeronet/tls-transport.hpp"
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/websocket-handler.hpp"
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/async-handler-state.hpp"
#include "aeronet/internal/http1-pipeline.hpp"
#endif

namespace aeronet::internal {

namespace {

// Tells whether the async handler of the connection is working, which suspends its idle timer. A handler that only
// waits for the rest of its body does not, as for a synchronous route: a stalled upload would hold it forever
// otherwise.
AERONET_ALWAYS_INLINE bool AsyncHandlerWorking([[maybe_unused]] const ConnectionState& state) noexcept {
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  const AsyncHandlerState* asyncState = state.pAsyncHandlerState();
  return asyncState != nullptr && asyncState->isWorking();
#else
  return false;
#endif
}

// Delay after the last activity of a connection at which its deadline checks it: its keep-alive expiry, or the release
// of its TLS buffers if it comes first.
std::chrono::milliseconds IdleCheckDelay(const HttpServerConfig& config,
                                         [[maybe_unused]] const ConnectionState& state) noexcept {
#ifdef AERONET_ENABLE_OPENSSL
  if (state.transport.isTls()) {
    return std::min(config.tls.idleBufferReleaseDelay, config.keepAliveTimeout);
  }
#endif
  return config.keepAliveTimeout;
}

}  // namespace

void ConnectionMaintenance::reserveDeadline() { _deadlines.reserve(_pCtx->connections.size() + 1U); }

void ConnectionMaintenance::refreshKeepAliveDeadline(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  const HttpServerConfig& config = ctx.config;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
#ifdef AERONET_ENABLE_WEBSOCKET
  // keepAliveTimeout bounds the idleness between HTTP requests: an upgraded connection has its own timeouts.
  if (state.protocol == ProtocolType::WebSocket) {
    refreshWebSocketDeadline(cnxIt->fd(), state);
    return;
  }
#endif
  // A lingering close keeps the deadline armed when it started (re-armed from the last activity after a rebuild).
  if (state.isLingering()) {
    armDeadlineIfUnset(state, cnxIt->fd(), state.lastActivity + config.lingeringCloseTimeout);
    return;
  }
  // A CONNECT waiting for its target resolution has a deadline of its own (TunnelManager::expirePendingTunnels()), and
  // the connection to its target the timeout of the system. keepAliveTimeout bounds the idleness of the others,
  // keep-alive enabled or not: a connection that does not send its request, stalls in its head or body (the read
  // timeouts are disabled by default) or stopped reading its output would be kept forever otherwise (see
  // closeExpiredKeepAliveConnections()).
  if (state.isTunneling() || state.tunnelPending || AsyncHandlerWorking(state)) {
#ifdef AERONET_LINUX
    // Still watched while its zerocopy sends are in flight (see watchZerocopySends()).
    if (state.hasZerocopySendsInFlight()) {
      armDeadlineIfUnset(state, cnxIt->fd(), state.lastActivity + config.keepAliveTimeout);
      return;
    }
#endif
    _deadlines.remove(state);
    return;
  }
#ifdef AERONET_ENABLE_OPENSSL
  if (state.tlsBuffersReleased) [[unlikely]] {
    // The first event since its TLS buffers were released: OpenSSL allocates them again to serve it. Bring its
    // deadline forward, to release them once it is idle again.
    state.tlsBuffersReleased = false;
    bringDeadlineForward(state, cnxIt->fd(), state.lastActivity + IdleCheckDelay(config, state));
  }
#endif
  // An armed deadline is never later than lastActivity + keepAliveTimeout, except when it watches zerocopy sends (see
  // watchZerocopySends()): lastActivity only moves forward, and a configuration update rebuilds the queue. Keep it:
  // closeExpiredKeepAliveConnections() re-arms it from lastActivity when it fires, so that an active connection costs
  // one heap update per keepAliveTimeout (or per TLS idleBufferReleaseDelay) instead of one per event.
  if (!KeepAliveDeadlineQueue::contains(state)) {
    _deadlines.upsert(state, cnxIt->fd(), nextCheck(state, state.lastActivity + IdleCheckDelay(config, state)));
  }
}

std::chrono::steady_clock::time_point ConnectionMaintenance::nextCheck(
    [[maybe_unused]] const ConnectionState& state, std::chrono::steady_clock::time_point idleCheck) const noexcept {
#ifdef AERONET_ENABLE_HTTP2
  if (state.protocol == ProtocolType::Http2) {
    const auto& handler = static_cast<const http2::Http2ProtocolHandler&>(*state.protocolHandler);
    return std::min(idleCheck, handler.nextSweep(_pCtx->connections.now));
  }
#endif
  return idleCheck;
}

std::chrono::steady_clock::time_point ConnectionMaintenance::nextIdleCheck(
    [[maybe_unused]] ConnectionState& state, std::chrono::steady_clock::time_point keepAliveExpiry) {
#ifdef AERONET_ENABLE_OPENSSL
  if (state.transport.isTls() && !state.tlsBuffersReleased) {
    const HttpServerConfig& config = _pCtx->config;
    const std::chrono::milliseconds releaseDelay = config.tls.idleBufferReleaseDelay;
    if (releaseDelay < config.keepAliveTimeout) {
      const std::chrono::steady_clock::time_point releaseAt = state.lastActivity + releaseDelay;
      if (releaseAt > _pCtx->connections.now) {
        return releaseAt;  // active since: checked again once idle for releaseDelay
      }
      // Idle for releaseDelay. The buffer of the last file sent is not one of OpenSSL.
      if (state.tunnelOrFileBuffer.empty()) {
        state.tunnelOrFileBuffer = {};
      }
      // Kept if they hold data (or the handshake is not done): checked again at the keep-alive expiry.
      state.tlsBuffersReleased = state.transport.get<TlsTransport>()->releaseBuffers();
      if (state.tlsBuffersReleased) {
        ++_pCtx->tls.metrics().idleBufferReleases;
      }
    }
  }
#endif
  return keepAliveExpiry;
}

void ConnectionMaintenance::armDeadlineIfUnset(ConnectionState& state, NativeHandle fd,
                                               std::chrono::steady_clock::time_point expiresAt) {
  if (!KeepAliveDeadlineQueue::contains(state)) {
    _deadlines.upsert(state, fd, expiresAt);
  }
}

void ConnectionMaintenance::restartKeepAliveIdleWindow(NativeHandle fd, std::chrono::steady_clock::time_point workEnd) {
  ServerContext& ctx = *_pCtx;
  const auto cnxIt = ctx.connections.iterator(fd);
  if (!IsValid(ctx.connections, cnxIt)) {
    return;
  }
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  // keepAliveTimeout bounds idleness *between* requests, and the time a response waits for its client without progress
  // (see HttpServerConfig::keepAliveTimeout): the time spent by a synchronous handler (a database query) is not idle
  // time, keep-alive enabled or not. Otherwise the client would only have the rest of keepAliveTimeout to send its next
  // request, or not even to read its response once the handler outlived it.
#ifdef AERONET_ENABLE_HTTP2
  if (state.protocol == ProtocolType::Http2) {
    static_cast<http2::Http2ProtocolHandler&>(*state.protocolHandler).restartStreamIdleTimes(workEnd);
  }
#endif
  state.lastActivity = workEnd;
  refreshKeepAliveDeadline(cnxIt);
}

void ConnectionMaintenance::restartKeepAliveIdleWindow(NativeHandle fd) {
  ConnectionStorage& connections = _pCtx->connections;
  if (const auto cnxIt = connections.iterator(fd); IsValid(connections, cnxIt)) {
    const ConnectionState& state = connections.connectionState(cnxIt);
    if (!state.parsingHeaders || state.requestsServed != 0) {
      restartKeepAliveIdleWindow(fd, std::chrono::steady_clock::now());
    }
  }
}

bool ConnectionMaintenance::closeExpiredKeepAliveConnections() {
  ServerContext& ctx = *_pCtx;
  bool closedAny = false;
  // Checked by HttpServerConfig::validate(): a deadline re-armed at now + keepAliveTimeout leaves this loop.
  assert(ctx.config.keepAliveTimeout.count() > 0);

  while (!_deadlines.empty() && _deadlines.top().expiresAt <= ctx.connections.now) {
    const auto expired = _deadlines.pop();
    ctx.io.serveOrClose(expired.fd, [&] { closedAny |= checkExpiredDeadline(expired); });
  }

  return closedAny;
}

bool ConnectionMaintenance::checkExpiredDeadline(const KeepAliveDeadlineQueue::Entry& expired) {
  ServerContext& ctx = *_pCtx;
  const HttpServerConfig& config = ctx.config;
  const auto now = ctx.connections.now;
  auto cnxIt = ctx.connections.iterator(expired.fd);
  if (!IsValid(ctx.connections, cnxIt) || ctx.connections.pConnectionState(cnxIt) != expired.pState) [[unlikely]] {
    return false;
  }

  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  if (state.isLingering()) {
    log::debug("sweepIdleConnections: fd # {} closed for lingering close timeout", expired.fd);
    ctx.io.closeConnectionNow(cnxIt);
    ctx.telemetry.counterAdd("aeronet.connections.closed_for_lingering_close_timeout");
    return true;
  }
#ifdef AERONET_ENABLE_WEBSOCKET
  if (state.protocol == ProtocolType::WebSocket) {
    return checkWebSocketTimeouts(cnxIt);
  }
#endif
  // As of the start of this check: the client gets some time to read the end of the streams that it ends.
  const bool hasRequestsInProgress = state.protocolHandler && state.protocolHandler->hasRequestsInProgress();
#ifdef AERONET_ENABLE_HTTP2
  if (state.protocol == ProtocolType::Http2) {
    if (sweepProtocolHandler(cnxIt)) {
      return true;
    }
    // The end of its tunnels may have moved the entries of the connection storage (Windows).
    cnxIt = ctx.connections.iterator(expired.fd);
    if (closeIfDrained(cnxIt)) {
      return true;
    }
    state.reclaimMemoryFromOversizedBuffers();
  }
#endif
#ifdef AERONET_LINUX
  if (state.hasZerocopySendsInFlight()) {
    return watchZerocopySends(cnxIt);
  }
#endif
  // A handler still working gets here when the deadline was armed to watch a zerocopy send since completed: its
  // completion arms it again.
  if (state.isTunneling() || state.tunnelPending || AsyncHandlerWorking(state)) {
    return false;
  }

  // keepAliveTimeout applies between requests, after the previous response has completed. An active HTTP/2
  // stream may be waiting for peer flow-control credit and therefore produce no socket events at all; reaping
  // it here would truncate a response at the current window boundary. Recheck periodically until all streams
  // complete, at which point the last event-refreshed deadline resumes normal idle expiry.
  if (hasRequestsInProgress) {
    _deadlines.upsert(state, expired.fd, nextCheck(state, now + config.keepAliveTimeout));
    return false;
  }

  // The writes of the output count as activity (see ConnectionIo::flushOutbound()).
  const std::chrono::steady_clock::time_point currentExpiry = state.lastActivity + config.keepAliveTimeout;
  if (currentExpiry > now) {
    _deadlines.upsert(state, expired.fd, nextCheck(state, nextIdleCheck(state, currentExpiry)));
    return false;
  }

  if (state.hasPendingOutputOrFile()) {
    // The writes retried by the sweeps may not have refreshed the last activity in time: a sweep runs this check
    // before its own retry (a tick period of keepAliveTimeout would always find it expired), and a sweep retries at
    // most kMaxFlushRetriesPerSweep connections. Retry once more: a client still reading is kept, and so is one whose
    // file waits for the disk (possibly since this retry).
    if (ctx.io.flushOutbound(cnxIt) || state.isFileSendWaitingForDisk()) {
      if (closeIfDrained(cnxIt)) {
        return true;
      }
      _deadlines.upsert(state, expired.fd, nextCheck(state, now + config.keepAliveTimeout));
      return false;
    }
    log::debug("sweepIdleConnections: fd # {} closed for its stalled output", expired.fd);
    ctx.io.closeConnection(cnxIt);
    ctx.telemetry.counterAdd("aeronet.connections.closed_for_stalled_output");
    return true;
  }

  if (state.protocolHandler != nullptr) {
    // An HTTP/2 one announces its close: its client, whose next request may already be on its way, would not know
    // otherwise whether it was processed (RFC 9113 §6.8). Once this is written, the connection lingers (closed right
    // away otherwise, its client not reading).
    state.protocolHandler->onKeepAliveTimeout();
    state.requestDrainAndClose();
    ctx.io.flushOutbound(cnxIt);
  }
  log::debug("sweepIdleConnections: fd # {} closed for keep-alive timeout", expired.fd);
  ctx.io.closeConnection(cnxIt);
  ctx.telemetry.counterAdd("aeronet.connections.closed_for_keep_alive");
  return true;
}

#ifdef AERONET_LINUX
bool ConnectionMaintenance::watchZerocopySends(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  const HttpServerConfig& config = ctx.config;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  const NativeHandle fd = cnxIt->fd();
  const auto now = ctx.connections.now;

  // Its buffers and their locked memory cannot be retained forever: a client acknowledging nothing during a whole
  // period does not read anymore. The activity of the connection does not count, a client may send without reading.
  const int64_t ackedBytes = AckedBytes(fd);
  if (ackedBytes < 0) [[unlikely]] {
    log::error("getsockopt(TCP_INFO) failed for fd # {} err={}", fd, LastSystemError());
  }
  // Never the sentinel value.
  const uint32_t acked = static_cast<uint32_t>(ackedBytes) & (ConnectionState::kNoZerocopyStallCheck >> 1U);
  bool stalled = std::exchange(state.zerocopyStallCheckAckedBytes, acked) == acked;
#ifdef AERONET_ENABLE_HTTP2
  const bool isHttp2 = state.protocol == ProtocolType::Http2;
  const bool hasRequestsInProgress = isHttp2 && state.protocolHandler->hasRequestsInProgress();
  if (isHttp2) {
    // Its timers may check it sooner than a whole period after the previous check. As in checkExpiredDeadline(), a
    // client with requests in progress may stop reading for longer than keepAliveTimeout: as long as a stream may wait
    // for it.
    const auto stallStart =
        static_cast<http2::Http2ProtocolHandler&>(*state.protocolHandler).zerocopyStallStart(now, stalled);
    const auto timeout = hasRequestsInProgress ? std::max(config.keepAliveTimeout, config.http2.streamIdleTimeout)
                                               : config.keepAliveTimeout;
    stalled = stalled && now >= DeadlineAfter(stallStart, timeout);
  }
#else
  static constexpr bool hasRequestsInProgress = false;
#endif
  if (stalled) {
    log::debug("fd # {}: zerocopy sends without progress, resetting the connection", fd);
    // Closed gracefully instead by releaseConnection() if its sends completed meanwhile.
    ctx.io.closeConnection(cnxIt);
    ctx.telemetry.counterAdd("aeronet.connections.closed_for_zerocopy_stall");
    return true;
  }
  // A whole period for the next check, whatever the last activity (or sooner for the HTTP/2 timers).
  _deadlines.upsert(state, fd, nextCheck(state, now + config.keepAliveTimeout));

  // The completions are read on EPOLLERR: the sends were in flight at the last event of the connection.
  if (hasRequestsInProgress || state.lastActivity + config.keepAliveTimeout > now) {
    return false;
  }

  if (state.protocolHandler != nullptr) {
    // As in checkExpiredDeadline(), a client still reading is kept.
    if (state.hasPendingOutput() && ctx.io.flushOutbound(cnxIt)) {
      return false;
    }
    state.protocolHandler->onKeepAliveTimeout();
    state.requestDrainAndClose();
    ctx.io.flushOutbound(cnxIt);
  }

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  const AsyncHandlerState* pAsyncHandlerState = state.pAsyncHandlerState();
  const bool asyncHandlerActive = pAsyncHandlerState != nullptr && pAsyncHandlerState->active;
#else
  static constexpr bool asyncHandlerActive = false;
#endif
  if (config.enableKeepAlive && !state.isTunneling() && !state.tunnelPending && !state.isSendingFile() &&
      !asyncHandlerActive) {
    // Idle for keepAliveTimeout: close it once its sends complete, as the kernel finishes sending copied data after a
    // close.
    state.requestDrainAndClose();
  }
  return false;
}
#endif

void ConnectionMaintenance::rebuildKeepAliveDeadlines() {
  ConnectionStorage& connections = _pCtx->connections;
  _deadlines.clear();
  for (auto cnxIt = connections.begin(); cnxIt != connections.end(); ++cnxIt) {
    if (!IsValid(connections, cnxIt)) {
      continue;
    }
    // The next check may come sooner than a whole period after the previous one.
    connections.connectionState(cnxIt).zerocopyStallCheckAckedBytes = ConnectionState::kNoZerocopyStallCheck;
    refreshKeepAliveDeadline(cnxIt);
  }
}

void ConnectionMaintenance::updateBodyReception(ConnectionState& state, bool bodyReady) noexcept {
  if (bodyReady) {
    if (state.waitingForBody) {
      assert(_sweepState.bodyReadConnections > 0U);
      --_sweepState.bodyReadConnections;
      state.waitingForBody = false;
      state.bodyLastActivityMs = ConnectionState::kInactiveRelativeMs;
    }
    return;
  }
  // The body of a request whose head was received: its start is the reference of its relative timestamps.
  assert(state.headerStartTp.time_since_epoch().count() != 0);
  if (_pCtx->config.bodyReadTimeout == std::chrono::milliseconds::max()) {
    return;
  }
  if (!state.waitingForBody) {
    ++_sweepState.bodyReadConnections;
    state.waitingForBody = true;
  }
  RecordBodyProgress(state, state.lastActivity);
}

void ConnectionMaintenance::RestartReadTimer(ConnectionState& state) noexcept {
  assert(state.parsingHeaders || state.waitingForBody);
  const auto now = std::chrono::steady_clock::now();
  if (state.parsingHeaders) {
    state.headerStartTp = now;
  } else {
    RecordBodyProgress(state, now);
  }
}

void ConnectionMaintenance::trackRequestDeadline(ConnectionState& state,
                                                 std::chrono::milliseconds requestTimeout) noexcept {
  if (state.requestDeadlineMs == ConnectionState::kInactiveRelativeMs) {
    ++_sweepState.requestDeadlineConnections;
  }
  // Counted from the reception of its head (HttpRequestView::reqStart(), as over HTTP/2), set when the head is parsed:
  // the same deadline each time the request is served with more of its body. Relative to headerStartTp, the largest
  // timeout (PathEntryConfig::kMaxRequestTimeout, to which longer ones are capped) may not fit in 32 bits: capped to
  // about 49.7 days.
  const std::chrono::milliseconds deadline =
      std::chrono::duration_cast<std::chrono::milliseconds>(state.request().reqStart() - state.headerStartTp) +
      std::min(requestTimeout, PathEntryConfig::kMaxRequestTimeout);
  state.requestDeadlineMs = static_cast<uint32_t>(
      std::clamp<std::chrono::milliseconds::rep>(deadline.count(), 0, ConnectionState::kInactiveRelativeMs - 1));
}

void ConnectionMaintenance::forgetConnectionMaintenance(ConnectionState& state) noexcept {
  _deadlines.remove(state);
  clearRequestDeadline(state);
  _pCtx->io.forgetWritableInterest(state);
  stopHeaderReadTimer(state);
  trackBodyReception(state, true);
}

bool ConnectionMaintenance::needsFullConnectionMaintenanceSweep() const noexcept {
  const ServerContext& ctx = *_pCtx;
  if (ctx.connections.empty()) {
    return false;
  }
  if (ctx.lifecycle.isDraining() || ctx.lifecycle.isStopping()) {
    return true;
  }
  if (ctx.io.nbWritableConnections() != 0U || _sweepState.requestDeadlineConnections != 0U) {
    return true;
  }
  if ((_sweepState.headerReadConnections != 0U && ctx.config.headerReadTimeout != std::chrono::milliseconds::max()) ||
      (_sweepState.bodyReadConnections != 0U && ctx.config.bodyReadTimeout != std::chrono::milliseconds::max())) {
    return true;
  }
#ifdef AERONET_ENABLE_OPENSSL
  // Only while handshakes are in progress: the established connections need no handshake timeout check.
  if (ctx.tls.nbHandshakesInFlight() != 0U && ctx.config.tls.handshakeTimeout != std::chrono::milliseconds::max()) {
    return true;
  }
#endif
  return false;
}

void ConnectionMaintenance::sweepIdleConnections() {
  ServerContext& ctx = *_pCtx;
  ConnectionStorage& connections = ctx.connections;
  const auto now = connections.now;
  closeExpiredKeepAliveConnections();

  if (!needsFullConnectionMaintenanceSweep()) {
    ctx.telemetry.gauge("aeronet.connections.cached_count", static_cast<int64_t>(connections.nbCachedConnections()));
    connections.sweepCachedConnections(std::chrono::hours{1});
    return;
  }

  int nbFlushRetries = 0;

#ifdef AERONET_WINDOWS
  auto cnxIt = connections.begin();
  while (cnxIt != connections.end()) {
    const NativeHandle fd = cnxIt->fd();
    ctx.io.serveOrClose(fd, [&] { sweepConnection(cnxIt, now, nbFlushRetries); });
    // A close erases the connection from the map (possibly with others), invalidating the iterators.
    cnxIt = connections.iterator(fd);
    if (cnxIt == connections.end()) {
      cnxIt = connections.begin();
    } else {
      ++cnxIt;
    }
  }
#else
  for (auto cnxIt = connections.begin(); cnxIt != connections.end(); ++cnxIt) {
    if (*cnxIt) {
      ctx.io.serveOrClose(cnxIt->fd(), [&] { sweepConnection(cnxIt, now, nbFlushRetries); });
    }
  }
#endif

  ctx.telemetry.gauge("aeronet.connections.cached_count", static_cast<int64_t>(connections.nbCachedConnections()));

  // Clean up cached connections that have been idle for too long
  connections.sweepCachedConnections(std::chrono::hours{1});
  connections.shrink_to_fit();
}

bool ConnectionMaintenance::sweepProtocolHandler(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  ConnectionStorage& connections = ctx.connections;
  ConnectionState& state = connections.connectionState(cnxIt);
  const NativeHandle fd = cnxIt->fd();
  const bool keep = state.protocolHandler->onSweep(connections.now, ctx.lifecycle.isDraining());
  if (!keep) {
    // The connection failed, the tunnels of its streams with it: releasing the connections to their targets may have
    // moved the entries of the connection storage (Windows).
    cnxIt = connections.iterator(fd);
  }
  // The output it queued (408 responses, PING and GOAWAY frames): the connection may receive no event to send it.
  if (state.protocolHandler->hasPendingOutput() && !state.waitingWritable) {
    ctx.io.flushOutbound(cnxIt);
  }
  if (!keep) {
    ctx.io.closeConnection(cnxIt);
  }
  return !keep;
}

bool ConnectionMaintenance::closeIfDrained(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  if (!ctx.connections.connectionState(cnxIt).canCloseConnectionForDrain()) {
    return false;
  }
  ctx.io.closeConnection(cnxIt);
  ctx.telemetry.counterAdd("aeronet.connections.closed_for_drain");
  return true;
}

void ConnectionMaintenance::sweepConnection(ConnectionIt cnxIt, std::chrono::steady_clock::time_point now,
                                            int& nbFlushRetries) {
  // Cap the number of sendfile / outbound retries per sweep to avoid spending the
  // entire maintenance tick retrying N connections that all return EAGAIN immediately.
  static constexpr int kMaxFlushRetriesPerSweep = 128;
  ServerContext& ctx = *_pCtx;
  ConnectionStorage& connections = ctx.connections;
  ConnectionState& state = connections.connectionState(cnxIt);

  // Retry pending outbound flushes (buffered output, file sends, and the output queued behind them) to handle
  // potential missed EPOLLOUT edges: buffered response data (including HTTP/2 DATA frames) would otherwise stay stuck
  // in the connection indefinitely.
  if ((state.isSendingFile() || state.hasPendingOutput()) && state.waitingWritable &&
      nbFlushRetries < kMaxFlushRetriesPerSweep) {
    ctx.io.flushOutbound(cnxIt);
    ++nbFlushRetries;
  }

#ifdef AERONET_LINUX
  // EPOLLERR reports the zerocopy completions: polled here as well, in case of a missed event.
  ctx.io.pollZerocopyCompletions(state);
#endif
  // The drain of the server is announced to the peers of the protocol handlers. Their timers have the deadline of their
  // connection otherwise (see checkExpiredDeadline()).
  if (state.protocolHandler && ctx.lifecycle.isDraining() && sweepProtocolHandler(cnxIt)) {
    return;
  }
  // For DrainThenClose mode, only close after buffers and file payload are fully drained
  if (closeIfDrained(cnxIt)) {
    return;
  }

  if (closeIfTimedOut(cnxIt, now)) {
    return;
  }

  state.reclaimMemoryFromOversizedBuffers();
}

bool ConnectionMaintenance::closeIfTimedOut(ConnectionIt cnxIt, std::chrono::steady_clock::time_point now) {
  ServerContext& ctx = *_pCtx;
  const HttpServerConfig& config = ctx.config;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  const NativeHandle fd = cnxIt->fd();

  std::string_view timeout;
  std::string_view counter;
  if (state.parsingHeaders && now > DeadlineAfter(state.headerStartTp, config.headerReadTimeout)) {
    // Header read timeout: active while headers are being parsed and duration exceeded.
    timeout = "header read";
    counter = "aeronet.connections.closed_for_header_read_timeout";
  } else if (state.waitingForBody && state.bodyLastActivityMs != ConnectionState::kInactiveRelativeMs &&
             now > DeadlineAfter(state.headerStartTp + std::chrono::milliseconds(state.bodyLastActivityMs),
                                 config.bodyReadTimeout)) {
    // Body read timeout: triggered when the handler is waiting for missing body bytes.
    timeout = "body read";
    counter = "aeronet.connections.closed_for_body_read_timeout";
  } else if (state.requestDeadlineMs != ConnectionState::kInactiveRelativeMs &&
             now > state.headerStartTp + std::chrono::milliseconds(state.requestDeadlineMs)) {
    // Per-route request timeout: active when a per-route deadline was set after routing.
    timeout = "per-route request";
    counter = "aeronet.connections.closed_for_request_timeout";
  } else {
#ifdef AERONET_ENABLE_OPENSSL
    // TLS handshake timeout (if enabled). Applies only while handshake pending.
    if (ctx.tls.handshakeTimedOut(state, now)) {
      ctx.tls.failHandshakeOnce(state, fd, kTlsHandshakeFailureReasonHandshakeTimeout);
      ctx.io.closeConnection(cnxIt);
      ctx.telemetry.counterAdd("aeronet.connections.closed_for_handshake_timeout");
      return true;
    }
#endif
    return false;
  }
  log::debug("sweepIdleConnections: fd # {} closed for {} timeout", fd, timeout);
  ctx.http1.emitSimpleError(cnxIt, http::StatusCodeRequestTimeout, {});
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Answered: the handler must not answer again when it completes.
  if (auto* asyncState = state.pAsyncHandlerState(); asyncState != nullptr) {
    Http1Pipeline::AbandonAsyncHandler(*asyncState);
  }
#endif
  ctx.io.closeConnection(cnxIt);
  ctx.telemetry.counterAdd(counter);
  return true;
}

#ifdef AERONET_ENABLE_WEBSOCKET
void ConnectionMaintenance::refreshWebSocketDeadline(NativeHandle fd, ConnectionState& state) {
  const auto& handler = static_cast<const websocket::WebSocketHandler&>(*state.protocolHandler);
  const auto nextCheck = handler.nextTimeoutCheck(state.lastActivity);
  if (nextCheck == std::chrono::steady_clock::time_point::max()) {
    _deadlines.remove(state);
    return;
  }
  // Like for keep-alive, an armed deadline earlier than the next check is kept: lastActivity only moves forward, so
  // the check re-arms it when it fires. Only the start of a close handshake can bring the next check closer.
  if (!KeepAliveDeadlineQueue::contains(state) || nextCheck < _deadlines.expiresAt(state)) {
    _deadlines.upsert(state, fd, nextCheck);
  }
}

bool ConnectionMaintenance::checkWebSocketTimeouts(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  const NativeHandle fd = cnxIt->fd();
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  auto& handler = static_cast<websocket::WebSocketHandler&>(*state.protocolHandler);
  const auto timeout = handler.checkTimeouts(ctx.connections.now, state.lastActivity);
  if (timeout != websocket::WebSocketHandler::Timeout::None) {
    const bool idle = timeout == websocket::WebSocketHandler::Timeout::Idle;
    log::debug("sweepIdleConnections: fd # {} closed for WebSocket {} timeout", fd, idle ? "idle" : "close");
    ctx.io.closeConnection(cnxIt);
    ctx.telemetry.counterAdd(idle ? "aeronet.connections.closed_for_websocket_idle_timeout"
                                  : "aeronet.connections.closed_for_websocket_close_timeout");
    return true;
  }
  if (handler.hasPendingOutput()) {
    ctx.io.flushOutbound(cnxIt);  // the Ping of an idle connection
  }
  refreshWebSocketDeadline(fd, state);
  return false;
}
#endif

}  // namespace aeronet::internal
