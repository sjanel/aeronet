#pragma once

#include <cassert>
#include <cstdint>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/internal/keep-alive-deadline-queue.hpp"
#include "aeronet/native-handle.hpp"

namespace aeronet::internal {

struct ServerContext;

// The timeouts of the connections of a SingleHttpServer: the deadline queue of the idle keep-alive connections (also
// watching the lingering closes, the HTTP/2 and WebSocket timeouts and the zerocopy sends in flight), the header read,
// body read and per-route request timers of HTTP/1.1, and the periodic sweep of the connections that need a closer look
// (missed writable edges, HTTP/1.1 timers, drain closes).
class ConnectionMaintenance {
 public:
  using ConnectionIt = ConnectionStorage::ConnectionIt;

  // Work shorter than this fraction of an idle timeout does not restart it (78 ms for the default keepAliveTimeout):
  // the idle time starts that much early at most.
  static constexpr int kIdleWindowPrecision = 64;

  explicit ConnectionMaintenance(ServerContext& ctx) noexcept : _pCtx(&ctx) {}

  // Points to the context of the server owning this component, after a move of that context.
  void bind(ServerContext& ctx) noexcept { _pCtx = &ctx; }

  // Registers (or unregisters) the keep-alive deadline of a connection according to its current state.
  void refreshKeepAliveDeadline(ConnectionIt cnxIt);

  // Restarts the keep-alive idle window from workEnd, once the input of the connection is served, and the idle times of
  // its HTTP/2 streams started meanwhile: the time spent by its handlers is not idle time.
  void restartKeepAliveIdleWindow(NativeHandle fd, std::chrono::steady_clock::time_point workEnd);
  // Same from now, without reading the clock for a connection that still waits for its first request: no handler ran.
  void restartKeepAliveIdleWindow(NativeHandle fd);

  // Makes room for the deadline of a connection about to be accepted: arming it then never fails.
  void reserveDeadline();

  // Registers the deadlines of all the connections again (the timeouts of the configuration changed).
  void rebuildKeepAliveDeadlines();

  // Arms the deadline of a connection at expiresAt, unless one is armed already.
  void armDeadlineIfUnset(ConnectionState& state, NativeHandle fd, std::chrono::steady_clock::time_point expiresAt);

  // Arms the deadline of a connection at expiresAt, replacing the armed one.
  void armDeadline(ConnectionState& state, NativeHandle fd, std::chrono::steady_clock::time_point expiresAt) {
    _deadlines.upsert(state, fd, expiresAt);
  }

  // Arms the deadline of a connection at expiresAt if it is armed later. Without one, it is being checked, which arms
  // it for all the timers of the connection.
  void bringDeadlineForward(ConnectionState& state, NativeHandle fd, std::chrono::steady_clock::time_point expiresAt) {
    if (KeepAliveDeadlineQueue::contains(state) && expiresAt < _deadlines.expiresAt(state)) {
      _deadlines.upsert(state, fd, expiresAt);
    }
  }

  // The timers below only update the connection and the counts deciding the sweeps (see ConnectionSweepState): inlined,
  // as they run for each request.

  // Starts the header read timer of the next HTTP/1.1 request of the connection (see
  // HttpServerConfig::headerReadTimeout), whose start is also the reference of the relative deadlines of the request.
  void startHeaderReadTimer(ConnectionState& state) noexcept {
    assert(!state.parsingHeaders && state.protocolHandler == nullptr);
    state.headerStartTp = state.lastActivity;
    state.parsingHeaders = true;
    ++_sweepState.headerReadConnections;
  }

  // Stops it: the request head was received, or the connection no longer receives HTTP/1.1 requests.
  void stopHeaderReadTimer(ConnectionState& state) noexcept {
    if (state.parsingHeaders) {
      assert(_sweepState.headerReadConnections > 0U);
      --_sweepState.headerReadConnections;
      state.parsingHeaders = false;
    }
  }

  // Records bytes received at 'now' on the connection: the first bytes of the request following a response start its
  // header read timer (the timer of the first request started at the accept, the one of a request pipelined behind
  // another one once the latter is answered), and bytes of a body being received update its reception progress.
  void trackReceivedBytes(ConnectionState& state, std::chrono::steady_clock::time_point now) noexcept {
    // The head of a request whose body is awaited was received: its start is the reference of its relative timestamps
    // (a request answered before its body no longer awaits it, see endRequestTimers()).
    assert(!state.waitingForBody || state.headerStartTp.time_since_epoch().count() != 0);
    if (state.headerStartTp.time_since_epoch().count() == 0) {
      startHeaderReadTimer(state);
    }
    if (state.waitingForBody) {
      RecordBodyProgress(state, now);
    }
  }

  // Restarts from now the header or body read timer of a request received in part behind the ones just answered.
  static void RestartReadTimer(ConnectionState& state) noexcept;

  void clearRequestDeadline(ConnectionState& state) noexcept {
    if (state.requestDeadlineMs != ConnectionState::kInactiveRelativeMs) {
      state.requestDeadlineMs = ConnectionState::kInactiveRelativeMs;
      assert(_sweepState.requestDeadlineConnections > 0U);
      --_sweepState.requestDeadlineConnections;
    }
  }

  // Arms the per-route deadline of the HTTP/1.1 request being served, 'requestTimeout' after the reception of its head
  // (out of line: only for the routes with a timeout).
  void trackRequestDeadline(ConnectionState& state, std::chrono::milliseconds requestTimeout) noexcept;

  // Track the reception of the body of the current HTTP/1.1 request for the body read timeout. A received body (or a
  // closed connection: bodyReady true) is no longer awaited, even if the timeout was disabled since.
  void trackBodyReception(ConnectionState& state, bool bodyReady) noexcept {
    // The common case, inlined: a body received at once was never awaited.
    if (!bodyReady || state.waitingForBody) {
      updateBodyReception(state, bodyReady);
    }
  }

  // The HTTP/1.1 request is answered (or turned into a tunnel): clears its per-route deadline, the wait for its body
  // (answered before it) and its start, so that the next request starts its own timers (see trackReceivedBytes() and
  // Http1Pipeline::serveRequests()).
  void endRequestTimers(ConnectionState& state) noexcept {
    clearRequestDeadline(state);
    trackBodyReception(state, true);
    state.headerStartTp = {};
  }

  // The HTTP/1 output waits for the socket, which stops the reading until it is written: the header or body read timer
  // of the request received in part behind it stops, its client not being responsible for that time. It starts again
  // when the input is served once the output is written (see Http1Pipeline::serveRequests()). The start of a head is
  // the reference of no other timestamp yet. The per-route deadline of a request goes on.
  void suspendReadTimers(ConnectionState& state) noexcept {
    if (state.parsingHeaders) {
      stopHeaderReadTimer(state);
      state.headerStartTp = {};
    } else if (state.waitingForBody) {
      state.bodyLastActivityMs = ConnectionState::kInactiveRelativeMs;
    }
  }

  // Forgets all the timers and deadlines of a closing connection.
  void forgetConnectionMaintenance(ConnectionState& state) noexcept;

#ifdef AERONET_ENABLE_WEBSOCKET
  // Arms the deadline of a WebSocket connection when its next timeout check comes before the armed deadline (or
  // removes it when no timeout applies).
  void refreshWebSocketDeadline(NativeHandle fd, ConnectionState& state);
#endif

  // Periodic maintenance of the connections. The keep-alive idle timeout and the HTTP/2 timers are handled by the
  // deadline queue, so that idle connections do not require an O(n) scan. The full scan is reserved for the states that
  // still need periodic observation: missed writable edges, header / body / request / TLS timeouts, and graceful drain
  // closes.
  void sweepIdleConnections();

 private:
  // Body read progress at 'time', ignored if older than the last one ('time' may precede RestartReadTimer()).
  static void RecordBodyProgress(ConnectionState& state, std::chrono::steady_clock::time_point time) noexcept {
    const auto progressMs = std::chrono::duration_cast<std::chrono::milliseconds>(time - state.headerStartTp).count();
    if (state.bodyLastActivityMs == ConnectionState::kInactiveRelativeMs ||
        std::cmp_greater(progressMs, state.bodyLastActivityMs)) {
      state.bodyLastActivityMs = progressMs > 0 ? static_cast<uint32_t>(progressMs) : 0U;
    }
  }

  // trackBodyReception() of a body awaited, or still awaited.
  void updateBodyReception(ConnectionState& state, bool bodyReady) noexcept;

  bool closeExpiredKeepAliveConnections();

  // Checks the connection whose deadline elapsed: closes it if it is idle, or arms its next check. Returns true if it
  // was closed.
  bool checkExpiredDeadline(const KeepAliveDeadlineQueue::Entry& expired);

  // The time of the next check of a connection: 'idleCheck', the one of its idle time, or sooner for the timers of its
  // HTTP/2 handler.
  [[nodiscard]] std::chrono::steady_clock::time_point nextCheck(
      const ConnectionState& state, std::chrono::steady_clock::time_point idleCheck) const noexcept;

  // Runs the timers of the protocol handler of a connection (HTTP/2 stream deadlines, PING keepalive, GOAWAY of a
  // drain...) and writes the output they queued. Returns true if the connection was closed.
  bool sweepProtocolHandler(ConnectionIt cnxIt);

  // Closes a connection whose drain close was waiting for its output, now written. Returns true if it was closed.
  bool closeIfDrained(ConnectionIt cnxIt);

  // Sweeps a connection (see sweepIdleConnections()). 'nbFlushRetries' counts the writes retried by the sweep.
  void sweepConnection(ConnectionIt cnxIt, std::chrono::steady_clock::time_point now, int& nbFlushRetries);

  // Next check of a connection whose deadline elapsed, that is not idle for keepAliveTimeout: at keepAliveExpiry, or
  // when it is idle for TLSConfig::idleBufferReleaseDelay if it holds TLS buffers. Releases them if it is idle already.
  [[nodiscard]] std::chrono::steady_clock::time_point nextIdleCheck(
      ConnectionState& state, std::chrono::steady_clock::time_point keepAliveExpiry);

  [[nodiscard]] bool needsFullConnectionMaintenanceSweep() const noexcept;

  // Closes the connection if its header read, body read, per-route request or TLS handshake timeout elapsed. Returns
  // true if it was closed.
  bool closeIfTimedOut(ConnectionIt cnxIt, std::chrono::steady_clock::time_point now);

#ifdef AERONET_LINUX
  // Handles the expired deadline of a connection whose zerocopy sends are in flight: an idle keep-alive connection is
  // closed once they complete (like copied data the kernel keeps sending after close), and a connection whose client
  // acknowledged nothing during a whole keepAliveTimeout, or Http2Config::streamIdleTimeout if it is longer with HTTP/2
  // requests in progress, is reset, active or not. Returns true if the connection was closed.
  bool watchZerocopySends(ConnectionIt cnxIt);
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
  // Runs the idle and close timeouts of a WebSocket connection whose deadline elapsed. Returns true if it was closed.
  bool checkWebSocketTimeouts(ConnectionIt cnxIt);
#endif

  struct ConnectionSweepState {
    uint32_t requestDeadlineConnections{0};
    // The connections receiving a request head (ConnectionState::parsingHeaders) and those awaiting body bytes
    // (ConnectionState::waitingForBody). They follow these flags whatever headerReadTimeout and bodyReadTimeout, which
    // a configuration update can change while requests are received: only the sweep decision depends on them.
    uint32_t headerReadConnections{0};
    uint32_t bodyReadConnections{0};
  };

  ServerContext* _pCtx;
  KeepAliveDeadlineQueue _deadlines;
  ConnectionSweepState _sweepState;
};

}  // namespace aeronet::internal
