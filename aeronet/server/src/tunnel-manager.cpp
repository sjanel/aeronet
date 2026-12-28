#include "tunnel-manager.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/connect-target.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/event.hpp"
#include "aeronet/host-resolver.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/connection-io.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/tcp-connector.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"
#include "aeronet/vector.hpp"
#include "http-error-build.hpp"
#include "pending-tunnel.hpp"

#ifdef AERONET_ENABLE_HTTP2
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-protocol-handler.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/tunnel-bridge.hpp"
#endif

namespace aeronet::internal {

namespace {

constexpr std::string_view kTooManyPendingTunnels = "Too many CONNECT targets being resolved";
constexpr std::string_view kResolutionTimedOut = "CONNECT target resolution timed out";
constexpr std::string_view kUnableToConnect = "Unable to establish CONNECT tunnel";

}  // namespace

TunnelManager::TunnelManager(ServerContext& ctx) : _ctx(ctx), _resolver(ctx.lifecycle.wakeupFd) {}

TunnelManager& TunnelManager::Of(ServerContext& ctx) {
  if (ctx.tunnels == nullptr) {
    ctx.tunnels = std::make_unique<TunnelManager>(ctx);
  }
  return *ctx.tunnels;
}

// ============================================================================
// HTTP/1.1 tunnels
// ============================================================================

TunnelManager::LoopAction TunnelManager::startHttp1Tunnel(ConnectionIt& cnxIt, std::size_t consumedBytes) {
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);

  // authority-form requires a numeric port (RFC 9110 §9.3.6 / RFC 3986 port = *DIGIT). Reject anything
  // else (empty, non-numeric, or > 65535) up front with 400 instead of handing it to the resolver.
  const ConnectTarget target(state.request.path());
  if (target.invalid()) {
    _ctx.http1.emitSimpleError(cnxIt, http::StatusCodeBadRequest, "Malformed CONNECT target");
    return LoopAction::Break;
  }

  // CONNECT is disabled unless the target is explicitly allowlisted or unrestricted access was requested with "*".
  if (!_ctx.config.connectTargetAllowed(target.host)) {
    _ctx.http1.emitSimpleError(cnxIt, http::StatusCodeForbidden, "CONNECT target not allowed");
    return LoopAction::Break;
  }

  // Save client fd - connectUpstream may invalidate the platform-specific connection iterator.
  const auto clientFd = cnxIt->fd();

  // The connection reads nothing more until the tunnel is established (its target resolved and connected): a close of
  // the client read with its request would not be reported by any event anymore (edge-triggered polling).
  if (IsPeerClosed(clientFd)) {
    state.requestDrainAndClose();
    return LoopAction::Break;
  }

  if (!IsNumericHost(target.host)) {
    if (_pendingTunnels.size() >= kMaxPendingTunnels) {
      _ctx.http1.emitSimpleError(cnxIt, http::StatusCodeServiceUnavailable, kTooManyPendingTunnels);
      return LoopAction::Break;
    }
    // Resolving a host name can block for seconds: it runs in the background. Until it completes, the connection reads
    // nothing and keeps the request in its input buffer (see completeHttp1Tunnel()).
    setHttp1TunnelPending(cnxIt, true);
    resolveTarget(clientFd, 0, consumedBytes, target.host, target.port);
    return LoopAction::SwitchProtocol;
  }

  const auto upstreamFd = connectUpstream(clientFd, target.host, target.port);

  // Re-find client iterator after potential connections reallocation inside connectUpstream.
  cnxIt = _ctx.connections.iterator(clientFd);
  assert(cnxIt != _ctx.connections.end() && "Client connection cannot vanish during connection insertion");

  if (upstreamFd == kInvalidHandle) {
    _ctx.http1.emitSimpleError(cnxIt, http::StatusCodeBadGateway, kUnableToConnect);
    return LoopAction::Break;
  }

  // From now on, both connections bypass HTTP parsing. Keep any bytes following the CONNECT head so that they are
  // forwarded as tunnel data (with the request until it is answered, if the connection is in progress).
  if (!waitForUpstreamConnect(cnxIt, upstreamFd, consumedBytes)) {
    establishHttp1Tunnel(cnxIt, upstreamFd);
  }
  return LoopAction::SwitchProtocol;
}

void TunnelManager::establishHttp1Tunnel(ConnectionIt cnxIt, NativeHandle upstreamFd) {
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);

  _ctx.maintenance.endRequestTimers(state);

  // A 2xx response to CONNECT has no content: the tunneled bytes directly follow its head (RFC 9110 §9.3.6).
  _ctx.io.queueData(cnxIt,
                    HttpMessageData(BuildTunnelEstablished(_ctx.config.globalHeaders, _ctx.dateHeader.current())));
  _ctx.http1.endRequest(state, http::StatusCodeOK);

  // Enter tunneling mode: link client -> upstream (upstream -> client is set by registerUpstream).
  state.peerFd = upstreamFd;
  _ctx.maintenance.refreshKeepAliveDeadline(cnxIt);
}

void TunnelManager::completeHttp1Tunnel(const PendingTunnel& pending) {
  const NativeHandle upstreamFd = connectUpstream(pending);
  if (upstreamFd == kInvalidHandle) {
    refuseHttp1Tunnel(pending.clientFd, pending.consumedBytes, http::StatusCodeBadGateway, kUnableToConnect);
    return;
  }
  // The connection insertion may have invalidated the connection iterators.
  const auto cnxIt = _ctx.connections.iterator(pending.clientFd);
  if (!waitForUpstreamConnect(cnxIt, upstreamFd, pending.consumedBytes)) {
    acceptHttp1Tunnel(cnxIt, upstreamFd, pending.consumedBytes);
  }
}

void TunnelManager::setHttp1TunnelPending(ConnectionIt cnxIt, bool pending) {
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);
  if (state.tunnelPending == pending) {
    return;  // its target was resolved, its connection is in progress
  }
  state.tunnelPending = pending;
  if (!_ctx.io.updateReadInterest(cnxIt)) [[unlikely]] {
    // Failure logged. Its input would not be reported: closed once its output is written.
    state.requestDrainAndClose();
  }
}

bool TunnelManager::waitForUpstreamConnect(ConnectionIt cnxIt, NativeHandle upstreamFd, std::size_t consumedBytes) {
  // The 200 response is only sent once the connection succeeds (see completeConnection()): a failure is answered 502.
  if (!_ctx.connections.connectionState(upstreamFd).connectPending) {
    return false;
  }
  _ctx.connections.connectionState(cnxIt).peerFd = upstreamFd;
  setHttp1TunnelPending(cnxIt, true);
  _connectingTunnels.emplace_back(consumedBytes, cnxIt->fd(), upstreamFd, 0U);
  return true;
}

void TunnelManager::acceptHttp1Tunnel(ConnectionIt cnxIt, NativeHandle upstreamFd, std::size_t consumedBytes) {
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);
  // Pending until it is answered: if that throws, the output before the 200 response is still written (see
  // ConnectionIo::closeFailedConnection()).
  establishHttp1Tunnel(cnxIt, upstreamFd);
  setHttp1TunnelPending(cnxIt, false);
  // The request was kept in the input buffer, where the request views point to, until answered.
  state.inBuffer.erase_front(consumedBytes);
  // Not relayed right away: the relay may close both connections, which the event or the resolution completing the
  // tunnel would not expect. No event reports the bytes left in the input buffer or in the socket meanwhile.
  _ctx.io.deferInput(cnxIt->fd(), state);
}

void TunnelManager::refuseHttp1Tunnel(NativeHandle clientFd, std::size_t consumedBytes, http::StatusCode statusCode,
                                      std::string_view reason) {
  const auto cnxIt = _ctx.connections.iterator(clientFd);
  assert(IsValid(_ctx.connections, cnxIt));  // its close forgets its pending tunnel
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);
  assert(!state.isTunneling());  // unlinked from its upstream, if any
  setHttp1TunnelPending(cnxIt, false);
  _ctx.http1.emitSimpleError(cnxIt, statusCode, reason);
  // The request was kept in the input buffer, where the request views point to, until answered.
  state.inBuffer.erase_front(consumedBytes);
  // Its response may wait for the socket, queued behind the responses to the requests pipelined before it: the
  // keep-alive deadline, removed while the tunnel was pending, bounds that wait again (see
  // ConnectionMaintenance::closeExpiredKeepAliveConnections()). A client that never reads would keep the connection
  // forever otherwise.
  _ctx.maintenance.refreshKeepAliveDeadline(cnxIt);
  // Closed once its response is written (see SingleHttpServer::resumeDeferredConnection()), not right away: the event
  // or the resolution refusing the tunnel would not expect it.
  _ctx.io.deferInput(clientFd, state);
}

CloseStatus TunnelManager::relayInput(ConnectionIt cnxIt, bool stopOnShortRead) {
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);
  if (state.eofReceived) {
    return CloseStatus::Keep;  // its end is relayed already: an input deferred before it
  }
  const auto peerIt = _ctx.connections.iterator(state.peerFd);
  const bool peerValid = IsValid(_ctx.connections, peerIt);
  std::size_t bytesReadThisEvent = 0;
  bool hitEagain = false;
  // A read stops once maxOutboundBufferBytes are buffered, forwarded before the next one: the relay goes on until the
  // socket is drained (no event reports the bytes left in it), the fairness budget of the event is spent (readInput()
  // then defers this endpoint), or the peer has a whole output buffer to write.
  do {
    // Backpressure: while a whole output buffer waits for the peer, the bytes of this endpoint stay in its socket,
    // which slows its sender down (TCP flow control). So do they while the HTTP/1 output of the peer waits (the 200
    // response, and the responses to the requests pipelined before the CONNECT request of a client): the tunnel bytes
    // follow it, and a file response may stage its bytes in the tunnel buffer. The relay resumes once the peer wrote
    // them (see resumeRelaysTowards()).
    if (peerValid) {
      ConnectionState& peerState = _ctx.connections.connectionState(peerIt);
      if (peerState.tunnelOrFileBuffer.size() >= _ctx.config.maxOutboundBufferBytes ||
          peerState.hasPendingOutputOrFile()) {
        peerState.relayPausedByBacklog = true;
        return CloseStatus::Keep;
      }
    }
    if (readInput(cnxIt, bytesReadThisEvent, hitEagain, stopOnShortRead) == CloseStatus::Close) {
      return CloseStatus::Close;
    }

    if (!state.inBuffer.empty()) {
      if (!peerValid) [[unlikely]] {
        return CloseStatus::Close;
      }
      if (!forward(peerIt, state.inBuffer)) [[unlikely]] {
        // Fatal transport error while forwarding to peer: it closes, and this side with it (see closeTunnelsOf()).
        _ctx.io.closeConnection(peerIt);
        return CloseStatus::Keep;
      }
    }

    if (state.eofReceived) {
      if (!peerValid) [[unlikely]] {
        return CloseStatus::Close;
      }
      if (!_ctx.connections.connectionState(peerIt).eofReceived) {
        // This side is not read anymore, and still written to until the peer ends too.
        shutdownWrite(peerIt);
        return CloseStatus::Keep;
      }
      // Both sides ended: each one closes once its last bytes are written.
      const NativeHandle fd = cnxIt->fd();
      if (unlinkEndpoint(peerIt) == CloseStatus::Close) {
        _ctx.io.closeConnection(peerIt);
      }
      return unlinkEndpoint(_ctx.connections.iterator(fd));  // the iterators may be invalid (Windows)
    }
  } while (!hitEagain);
  return CloseStatus::Keep;
}

// ============================================================================
// Shared by HTTP/1.1 and HTTP/2 tunnels
// ============================================================================

NativeHandle TunnelManager::connectUpstream(NativeHandle clientFd, std::string_view host, uint16_t port) {
  assert(IsNumericHost(host));
  ConnectResult cres = ConnectTCP(std::span<char>(const_cast<char*>(host.data()), host.size()), port);
  if (cres.failed()) {
    return kInvalidHandle;
  }
  return registerUpstream(clientFd, std::move(cres));
}

NativeHandle TunnelManager::connectUpstream(const PendingTunnel& pending) {
  if (!pending.addresses) {
    return kInvalidHandle;
  }
  ConnectResult cres = ConnectTCP(*pending.addresses);
  if (cres.failed()) {
    return kInvalidHandle;
  }
  return registerUpstream(pending.clientFd, std::move(cres));
}

NativeHandle TunnelManager::registerUpstream(NativeHandle clientFd, ConnectResult&& cres) {
  assert(!cres.failed());
  const auto upstreamFd = cres.cnx.fd();

  // Insert upstream connection state. Insertion may invalidate connection iterators by growing the POSIX fd-indexed
  // vector or rehashing the Windows map, so callers must not hold them across this call. A duplicate fd for a newly
  // connected socket indicates a library bug (the kernel assigns unique fds for each socket()).
  // Before its registration: if it throws, the closed socket is not left in the event loop (Windows).
  const auto upIt = _ctx.connections.emplace(std::move(cres.cnx));

  // Register upstream in event loop for edge-triggered reads and writes so we can detect
  // completion of non-blocking connect (EPOLLOUT) as well as incoming data.
  if (!_ctx.eventLoop.add(EventLoop::EventFd{upstreamFd, EventIn | EventOut | EventRdHup | EventEt})) [[unlikely]] {
    _ctx.io.releaseConnection(upIt);
    return kInvalidHandle;
  }

  ConnectionState& state = _ctx.connections.connectionState(upIt);

  // Set upstream transport to plain (no TLS). Tunneled bytes are relayed from reused buffers, with copying writes only
  // (never MSG_ZEROCOPY, whose kernel reads outlive the write).
  state.transport = Transport(upstreamFd);
  state.peerFd = clientFd;
  state.connectPending = cres.status == ConnectResult::Status::Pending;

  return upstreamFd;
}

void TunnelManager::resolveTarget(NativeHandle clientFd, uint32_t streamId, std::size_t consumedBytes,
                                  std::string_view host, uint16_t port) {
  // From now: a handler may have blocked since the start of the event loop iteration.
  auto pending = std::make_shared<PendingTunnel>(host, port, clientFd, streamId, consumedBytes,
                                                 std::chrono::steady_clock::now() + _ctx.config.keepAliveTimeout);
  _pendingTunnels.push_back(pending);
  _resolver.resolve(std::move(pending));
}

void TunnelManager::expirePendingTunnels(std::chrono::steady_clock::time_point now) {
  const auto isExpired = [now](const std::shared_ptr<PendingTunnel>& pending) { return pending->deadline <= now; };
  // Looked for again each time: a client connection closing on a failure forgets its other pending tunnels.
  for (auto it = std::ranges::find_if(_pendingTunnels, isExpired); it != _pendingTunnels.end();
       it = std::ranges::find_if(_pendingTunnels, isExpired)) {
    const std::shared_ptr<PendingTunnel> pending = std::move(*it);
    _pendingTunnels.erase(it);
    // Its resolution, if in progress, cannot be interrupted: its result will be ignored.
    pending->cancelled = true;
    _resolver.cancel(*pending);
    log::warn("CONNECT target {}:{} not resolved within the keep-alive timeout", pending->host(), pending->port);
    _ctx.io.serveOrClose(pending->clientFd, [this, &pending] { expirePendingTunnel(*pending); });
  }
}

void TunnelManager::expirePendingTunnel(const PendingTunnel& pending) {
#ifdef AERONET_ENABLE_HTTP2
  if (pending.streamId != 0) {
    const auto cnxIt = _ctx.connections.iterator(pending.clientFd);
    assert(IsValid(_ctx.connections, cnxIt));  // its close forgets its pending tunnels
    auto* h2Handler =
        static_cast<http2::Http2ProtocolHandler*>(_ctx.connections.connectionState(cnxIt).protocolHandler.get());
    if (h2Handler->isTunnelPending(pending.streamId)) {  // not reset meanwhile
      h2Handler->failPendingTunnel(pending.streamId, http::StatusCodeGatewayTimeout, kResolutionTimedOut);
      _ctx.io.flushOutbound(cnxIt);
    }
    return;
  }
#endif
  refuseHttp1Tunnel(pending.clientFd, pending.consumedBytes, http::StatusCodeGatewayTimeout, kResolutionTimedOut);
}

void TunnelManager::completeResolvedTunnels() {
  while (const std::shared_ptr<HostResolution> resolution = _resolver.takeResolved()) {
    // The resolver only resolves the targets of pending tunnels.
    const auto& pending = static_cast<const PendingTunnel&>(*resolution);
    if (pending.cancelled) {
      continue;  // its client connection closed meanwhile
    }
    const auto pendingIt = std::ranges::find_if(
        _pendingTunnels, [&pending](const std::shared_ptr<PendingTunnel>& tunnel) { return tunnel.get() == &pending; });
    assert(pendingIt != _pendingTunnels.end());
    _pendingTunnels.erase(pendingIt);
    _ctx.io.serveOrClose(pending.clientFd, [this, &pending] {
#ifdef AERONET_ENABLE_HTTP2
      if (pending.streamId != 0) {
        completeH2Tunnel(pending);
        return;
      }
#endif
      completeHttp1Tunnel(pending);
    });
  }
}

CloseStatus TunnelManager::handleReadable(ConnectionIt cnxIt, bool stopOnShortRead) {
  const ConnectionState& state = _ctx.connections.connectionState(cnxIt);
  if (state.tunnelPending) {
    // Nothing is read until the tunnel is established (its target resolved and connected), its input not even watched
    // (see setHttp1TunnelPending()): the tunnel then reads the bytes left in the socket. A client leaving meanwhile is
    // closed right away, which cancels the resolution, or closes the upstream connection in progress. The bytes a
    // client sent before closing hide its close: they are forwarded once the tunnel is established, its close then
    // half-closing the connection to the target (RFC 9110 §9.3.6 asks to forward the data from the closed side).
    return IsPeerClosed(cnxIt->fd()) ? CloseStatus::Close : CloseStatus::Keep;
  }
  if (state.connectPending) {
    // An upstream whose connection is in progress is read once it completed (see completeConnection()), a poller
    // possibly reporting its readability first (kqueue reports each filter on its own): reading it now would take a
    // failed connection for the end of its input (closing its client without the 502 response), or relay the first
    // bytes of the target before the 200 response.
    return CloseStatus::Keep;
  }
#ifdef AERONET_ENABLE_HTTP2
  if (state.peerStreamId != 0) {
    return relayToStream(cnxIt, stopOnShortRead);
  }
#endif
  return relayInput(cnxIt, stopOnShortRead);
}

CloseStatus TunnelManager::handleWritable(ConnectionIt cnxIt) {
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);
  const auto fd = cnxIt->fd();

  const bool connected = state.connectPending;
  if (connected) {
    if (completeConnection(cnxIt) == CloseStatus::Close) {
      return CloseStatus::Close;
    }
    if (state.connectPending) {
      return CloseStatus::Keep;
    }
  }

  // Write the tunneled bytes buffered for this endpoint, then its half-close if it waits for them. The relays that
  // these bytes stopped resume once the HTTP/1 output is written too (see ConnectionIo::resumeInputIfOutputDrained()).
  if ((!state.tunnelOrFileBuffer.empty() || state.shutdownWritePending) && !state.tunnelTransportWrite(fd)) {
    return handleFailure(cnxIt);
  }
#ifdef AERONET_ENABLE_HTTP2
  // The upstream of an HTTP/2 tunnel ended by both sides wrote the last bytes of its client (see closeUpstream()).
  if (state.peerStreamId != 0 && state.tunnelOrFileBuffer.empty() && !state.shutdownWritePending &&
      h2TunnelEnded(state)) {
    return CloseStatus::Close;
  }
#endif

  if (connected) {
    // Registered for its writable event to learn the completion of its connection (see registerUpstream()), it is
    // from now on only while bytes wait for it, like the other connections: a level-triggered poller (Windows) would
    // report it writable at each poll, and kqueue each time its send buffer drains.
    const bool updated =
        state.waitingWritable ||
        (state.tunnelOrFileBuffer.empty() ? _ctx.eventLoop.mod(EventLoop::EventFd{fd, EventIn | EventRdHup | EventEt})
                                          : _ctx.io.enableWritableInterest(cnxIt));
    if (!updated) [[unlikely]] {
      return CloseStatus::Close;
    }
    // The bytes of the target reported before the connection completed (see handleReadable()) are read from the end of
    // this iteration: no event reports them again.
    _ctx.io.deferInput(fd, state);
  }
  return CloseStatus::Keep;
}

CloseStatus TunnelManager::handleFailure([[maybe_unused]] ConnectionIt cnxIt) {
#ifdef AERONET_ENABLE_HTTP2
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);
  if (state.peerStreamId != 0 && state.eofReceived) {
    // The client connection releases the upstreams of its tunnels when it closes (see closeTunnelsOf()).
    const auto peerIt = _ctx.connections.iterator(state.peerFd);
    assert(IsValid(_ctx.connections, peerIt));
    auto* pH2Handler =
        static_cast<http2::Http2ProtocolHandler*>(_ctx.connections.connectionState(peerIt).protocolHandler.get());
    const http2::Http2Stream* pStream = pH2Handler->connection().getStream(state.peerStreamId);
    if (pStream != nullptr && pStream->canSend()) {
      // The stream still waits for the last bytes of the target, or for the end of its side (see relayToStream()). A
      // level-triggered poller (Windows) would report the failure at each poll meanwhile.
      state.failedAfterEnd = true;
      _ctx.eventLoop.del(cnxIt->fd());
      _ctx.io.forgetWritableInterest(state);
      state.tunnelOrFileBuffer.clear();
      state.shutdownWritePending = false;
      if (state.relayPausedByBacklog) {
        resumeRelaysTowards(cnxIt);  // the next bytes of the client are dropped
      }
      return CloseStatus::Keep;
    }
  }
#endif
  return CloseStatus::Close;
}

CloseStatus TunnelManager::unlinkEndpoint(ConnectionIt cnxIt) {
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);
  // The other side is not read while the HTTP/1 output of this one waits (see relayInput()), and it ended since.
  assert(!state.hasPendingOutputOrFile());
  state.peerFd = kInvalidHandle;
  state.shutdownWritePending = false;
  state.relayPausedByBacklog = false;
  state.inBuffer.clear();
  state.requestDrainAndClose();
  if (!state.tunnelOrFileBuffer.empty()) {
    (void)state.queueOutput(HttpMessageData(std::exchange(state.tunnelOrFileBuffer, {})));
    // Its input is not read meanwhile, and a level-triggered poller (Windows) would report it at each poll: watched
    // again once this output is written, for a lingering close.
    assert(state.waitingWritable);
    if (!_ctx.eventLoop.mod(EventLoop::EventFd{cnxIt->fd(), EventOut | EventEt})) [[unlikely]] {
      state.clearBuffers();
    }
  }
  if (state.canCloseConnectionForDrain()) {
    return CloseStatus::Close;
  }
  // A tunnel has no keep-alive deadline: its idle time only counts from now.
  state.lastActivity = std::max(state.lastActivity, _ctx.connections.now);
  _ctx.maintenance.refreshKeepAliveDeadline(cnxIt);
  return CloseStatus::Keep;
}

CloseStatus TunnelManager::completeConnection(ConnectionIt cnxIt) {
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);
  const auto fd = cnxIt->fd();
  const auto connectingIt = std::ranges::find(_connectingTunnels, fd, &ConnectingTunnel::upstreamFd);
  assert(connectingIt != _connectingTunnels.end());  // the close of the client connection, or of its stream, forgets it
  // SO_ERROR tells whether the connection succeeded. It is 0 as well for a connection still in progress, whose event is
  // the one of a closed socket that had the same descriptor (see EventLoop::delBeforeClose()).
  const int err = GetSocketError(fd);
  if (sockaddr_storage peerAddr; err == 0 && !GetPeerAddress(fd, peerAddr)) [[unlikely]] {
    return CloseStatus::Keep;
  }
  const ConnectingTunnel connecting = *connectingIt;
  _connectingTunnels.erase(connectingIt);
  const auto clientIt = _ctx.connections.iterator(connecting.clientFd);

  if (err != 0) {
    log::debug("CONNECT upstream fd # {} failed to connect: err={}", fd, err);
    state.connectPending = false;
    // Unlinked first: this upstream closes now, the client connection once its response is written. The read of the
    // same event, if any, only finds the end of its input (its connection failed).
    state.peerFd = kInvalidHandle;
    ConnectionState& clientState = _ctx.connections.connectionState(clientIt);
#ifdef AERONET_ENABLE_HTTP2
    state.peerStreamId = 0;
#endif
    _ctx.io.serveOrClose(connecting.clientFd, [&] {
#ifdef AERONET_ENABLE_HTTP2
      if (connecting.streamId != 0) {
        static_cast<http2::Http2ProtocolHandler*>(clientState.protocolHandler.get())
            ->onTunnelResolved(connecting.streamId, kInvalidHandle);
        _ctx.io.flushOutbound(clientIt);
        return;
      }
#endif
      clientState.peerFd = kInvalidHandle;
      refuseHttp1Tunnel(connecting.clientFd, connecting.consumedBytes, http::StatusCodeBadGateway, kUnableToConnect);
    });
    return CloseStatus::Close;
  }

#ifdef AERONET_ENABLE_HTTP2
  if (connecting.streamId != 0) {
    // Answered while still marked connecting: the bytes its client sent meanwhile, and the end of its side, are only
    // buffered for this upstream (see forward() and shutdownWrite()), then written by handleWritable(). Writing them
    // now could close this connection during its own event.
    ConnectionState& clientState = _ctx.connections.connectionState(clientIt);
    static_cast<http2::Http2ProtocolHandler*>(clientState.protocolHandler.get())
        ->onTunnelResolved(connecting.streamId, fd);
    state.connectPending = false;
    _ctx.io.flushOutbound(clientIt);
    return CloseStatus::Keep;
  }
#endif
  state.connectPending = false;
  acceptHttp1Tunnel(clientIt, fd, connecting.consumedBytes);
  return CloseStatus::Keep;
}

void TunnelManager::resumeRelaysTowards(ConnectionIt cnxIt) {
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);
  state.relayPausedByBacklog = false;
#ifdef AERONET_ENABLE_HTTP2
  if (state.peerStreamId != 0) {
    // The upstream of an HTTP/2 tunnel: its client stream gets flow-control credit again.
    const auto peerIt = _ctx.connections.iterator(state.peerFd);
    if (IsValid(_ctx.connections, peerIt)) {
      ConnectionState& peerState = _ctx.connections.connectionState(peerIt);
      static_cast<http2::Http2ProtocolHandler*>(peerState.protocolHandler.get())->onTunnelUpstreamDrained(cnxIt->fd());
      _ctx.io.flushOutbound(peerIt);
    }
    return;
  }
  if (state.protocolHandler && state.protocolHandler->type() == ProtocolType::Http2) {
    // The client connection of HTTP/2 tunnels wrote its output: their upstreams are read again.
    const auto* h2Handler = static_cast<const http2::Http2ProtocolHandler*>(state.protocolHandler.get());
    for (const auto& [upstreamFd, streamId] : h2Handler->tunnelUpstreams()) {
      const auto upIt = _ctx.connections.iterator(upstreamFd);
      if (IsValid(_ctx.connections, upIt)) {
        _ctx.io.deferInput(upstreamFd, _ctx.connections.connectionState(upIt));
      }
    }
    return;
  }
#endif
  // An endpoint of an HTTP/1.1 tunnel: its peer is read again. Deferred to the next event-loop iteration: no event
  // reports the bytes left in its socket.
  const auto peerIt = _ctx.connections.iterator(state.peerFd);
  if (IsValid(_ctx.connections, peerIt)) {
    _ctx.io.deferInput(state.peerFd, _ctx.connections.connectionState(peerIt));
  }
}

void TunnelManager::closeTunnelsOf(ConnectionIt cnxIt) {
  const auto fd = cnxIt->fd();
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);

  if (!_pendingTunnels.empty()) {
    const auto [first, last] =
        std::ranges::remove_if(_pendingTunnels, [this, fd](const std::shared_ptr<PendingTunnel>& pending) {
          if (pending->clientFd != fd) {
            return false;
          }
          pending->cancelled = true;
          _resolver.cancel(*pending);
          return true;
        });
    _pendingTunnels.erase(first, last);
  }
  // The client or the upstream of a tunnel whose connection to its target is in progress. An HTTP/1.1 client is linked
  // to its upstream (see waitForUpstreamConnect()), released below: not the upstreams of the streams of an HTTP/2 one.
  if (!_connectingTunnels.empty()) {
#ifdef AERONET_ENABLE_HTTP2
    const auto [first, last] =
        std::ranges::remove_if(_connectingTunnels, [this, fd](const ConnectingTunnel& connecting) {
#else
    const auto [first, last] = std::ranges::remove_if(_connectingTunnels, [fd](const ConnectingTunnel& connecting) {
#endif
          if (connecting.upstreamFd == fd) {
            return true;
          }
          if (connecting.clientFd != fd) {
            return false;
          }
#ifdef AERONET_ENABLE_HTTP2
          if (connecting.streamId != 0) {
            releaseUpstream(connecting.upstreamFd);
          }
#endif
          return true;
        });
    _connectingTunnels.erase(first, last);
  }

  // Tear down the peer of a tunnel endpoint too. Otherwise, peerFd may dangle and later accidentally match a reused fd,
  // causing spurious epoll_ctl failures and incorrect forwarding.
  if (state.peerFd != kInvalidHandle) {
    auto peerIt = _ctx.connections.iterator(state.peerFd);
    if (IsValid(_ctx.connections, peerIt)) [[likely]] {
      ConnectionState& peerState = _ctx.connections.connectionState(peerIt);
#ifdef AERONET_ENABLE_HTTP2
      if (state.peerStreamId != 0) {
        // HTTP/2 tunnel upstream being closed: its stream fails (CONNECT_ERROR), unless its tunnel ended on both sides,
        // but the peer HTTP/2 connection is NOT torn down (it may have other active streams).
        if (peerState.protocolHandler) {
          static_cast<http2::Http2ProtocolHandler*>(peerState.protocolHandler.get())->closeTunnelByUpstreamFd(fd);
          _ctx.io.flushOutbound(peerIt);
        }
      } else
#endif
          if (peerState.peerFd != fd) [[unlikely]] {
        log::error("Tunnel peer mismatch while closing fd # {} (peerFd={}, peer.peerFd={})", fd, state.peerFd,
                   peerState.peerFd);
      } else if (state.eofReceived && state.inBuffer.empty()) {
        // This endpoint ended its side, then failed: what it sent before is still written to its peer (RFC 9110
        // §9.3.6).
        if (unlinkEndpoint(peerIt) == CloseStatus::Close) {
          _ctx.io.closeConnection(peerIt);
        }
      } else {
        _ctx.maintenance.forgetConnectionMaintenance(peerState);
        _ctx.io.releaseConnection(peerIt);
      }
    }
  }

#ifdef AERONET_ENABLE_HTTP2
  // The upstreams of the tunnels of an HTTP/2 connection. Their peerFd is reset so that they do not try to close the
  // connection again.
  if (state.protocolHandler && state.protocolHandler->type() == ProtocolType::Http2) {
    auto* h2Handler = static_cast<http2::Http2ProtocolHandler*>(state.protocolHandler.get());
    for (const auto& [upFd, streamId] : h2Handler->drainTunnelUpstreamFds()) {
      releaseUpstream(upFd);
    }
  }
#endif
}

void TunnelManager::cancelHttp1Tunnel(ConnectionIt cnxIt) {
  const NativeHandle clientFd = cnxIt->fd();
  closeTunnelsOf(cnxIt);
  _ctx.connections.connectionState(clientFd).peerFd = kInvalidHandle;
  // Its input is watched again: a lingering close discards it.
  setHttp1TunnelPending(_ctx.connections.iterator(clientFd), false);
}

void TunnelManager::releaseUpstream(NativeHandle upstreamFd) {
  auto upIt = _ctx.connections.iterator(upstreamFd);
  if (IsValid(_ctx.connections, upIt)) {
    if (!SetAbortiveClose(upstreamFd)) [[unlikely]] {
      log::error("setsockopt(SO_LINGER) failed for CONNECT upstream fd # {} err={}", upstreamFd, LastSystemError());
    }
    ConnectionState& upState = _ctx.connections.connectionState(upIt);
    upState.peerFd = kInvalidHandle;
#ifdef AERONET_ENABLE_HTTP2
    upState.peerStreamId = 0;
#endif
    _ctx.maintenance.forgetConnectionMaintenance(upState);
    _ctx.io.releaseConnection(upIt);
  }
}

void TunnelManager::releaseUpstreamsOf(NativeHandle clientFd) {
  ConnectionStorage& connections = _ctx.connections;
  for (auto cnxIt = connections.begin(); cnxIt != connections.end();) {
    if (IsValid(connections, cnxIt) && connections.connectionState(cnxIt).peerFd == clientFd) {
      releaseUpstream(cnxIt->fd());
      cnxIt = connections.begin();  // the iterators may be invalid (Windows)
    } else {
      ++cnxIt;
    }
  }
}

bool TunnelManager::forward(ConnectionIt targetIt, std::string_view data) {
  ConnectionState& target = _ctx.connections.connectionState(targetIt);

  // A target still connecting (the upstream of an HTTP/2 stream taking the bytes its client sent meanwhile, see
  // completeConnection()) is watched for its writable event already: its bytes are written once connected.
  if (target.connectPending) {
    target.tunnelOrFileBuffer.append(data);
    return true;
  }

  // If the target is waiting for EPOLLOUT, or has buffered data, just buffer.
  if (target.waitingWritable || !target.tunnelOrFileBuffer.empty()) {
    target.tunnelOrFileBuffer.append(data);
    return target.waitingWritable || _ctx.io.enableWritableInterest(targetIt);
  }

  // Attempt direct write.
  const auto [written, want] = target.transportWrite(data);
  if (want == TransportHint::Error) [[unlikely]] {
    return false;
  }

  // Buffer any unwritten remainder.
  if (static_cast<std::size_t>(written) < data.size()) {
    target.tunnelOrFileBuffer.append(data.data() + written, data.size() - written);
    return target.waitingWritable || _ctx.io.enableWritableInterest(targetIt);
  }
  return true;
}

bool TunnelManager::forward(ConnectionIt targetIt, RawChars& sourceBuffer) {
  ConnectionState& target = _ctx.connections.connectionState(targetIt);

  // Buffer the bytes not written yet, swapping the buffers when possible to avoid a copy.
  const auto bufferRemainder = [&] {
    if (target.tunnelOrFileBuffer.empty()) {
      sourceBuffer.swap(target.tunnelOrFileBuffer);
    } else {
      target.tunnelOrFileBuffer.append(sourceBuffer);
      sourceBuffer.clear();
    }
    return target.waitingWritable || _ctx.io.enableWritableInterest(targetIt);
  };

  // A relay waits for its peer (see handleReadable() and setHttp1TunnelPending()), and stops while the HTTP/1 output of
  // its target waits (see relayInput()).
  assert(!target.connectPending && !target.hasPendingOutputOrFile());

  // If the target is waiting for EPOLLOUT, or has buffered data, just buffer.
  if (target.waitingWritable || !target.tunnelOrFileBuffer.empty()) {
    return bufferRemainder();
  }

  // Attempt direct write.
  const auto [written, want] = target.transportWrite(std::string_view(sourceBuffer));
  if (want == TransportHint::Error) [[unlikely]] {
    return false;
  }
  sourceBuffer.erase_front(written);
  return sourceBuffer.empty() || bufferRemainder();
}

void TunnelManager::shutdownWrite(ConnectionIt peerIt) {
  ConnectionState& peer = _ctx.connections.connectionState(peerIt);
  peer.shutdownWritePending = true;
  // A peer still connecting half-closes once connected (see handleWritable()).
  if (peer.tunnelOrFileBuffer.empty() && !peer.connectPending) {
    if (!ShutdownWrite(peerIt->fd())) {
      log::warn("Failed to shutdown write for peer fd # {}", peerIt->fd());
      if (handleFailure(peerIt) == CloseStatus::Close) {
        _ctx.io.closeConnection(peerIt);  // possibly with its peer: their states must not be used anymore
      }
      return;
    }
    peer.shutdownWritePending = false;
  }
}

CloseStatus TunnelManager::readInput(ConnectionIt cnxIt, std::size_t& bytesReadThisEvent, bool& hitEagain,
                                     bool stopOnShortRead) {
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);
  const HttpServerConfig& config = _ctx.config;
  while (!state.eofReceived && state.inBuffer.size() < config.maxOutboundBufferBytes) {
    const std::size_t chunkSize = config.computeReadChunkSize(bytesReadThisEvent, state.readSizeShift);
    assert(chunkSize > 0);
    const auto [bytesRead, want] = state.transportRead(config, chunkSize);
    if (want == TransportHint::Error) {
      return CloseStatus::Close;
    }
    if (bytesRead == 0 && want == TransportHint::None) {
      state.eofReceived = true;
      if (!_ctx.io.updateReadInterest(cnxIt)) [[unlikely]] {
        return CloseStatus::Close;
      }
      break;
    }
    if (want != TransportHint::None) {
      hitEagain = true;
      break;
    }
    bytesReadThisEvent += bytesRead;
    // A short read emptied the socket: the next one would only return EAGAIN, unless the end of the input arrived with
    // the last bytes, in the same event (see SingleHttpServer::handleReadableClient()).
    if (stopOnShortRead && bytesRead < chunkSize && !state.transport.hasPendingReadData()) {
      hitEagain = true;
      break;
    }
    if (config.fairnessBudgetExhausted(bytesReadThisEvent)) {
      // Edge-triggered polling (EPOLLET): data may remain in the TCP buffer after the fairness cap.
      // No new read event fires on a non-empty→non-empty transition, so defer this fd for
      // re-processing at the start of the next event-loop iteration (same as handleReadableClient).
      _ctx.io.deferInput(cnxIt->fd(), state);
      hitEagain = true;
      break;
    }
  }
  return CloseStatus::Keep;
}

// ============================================================================
// HTTP/2 tunnels
// ============================================================================

#ifdef AERONET_ENABLE_HTTP2

// Forwards the tunnel operations of the HTTP/2 handler of a client connection to the TunnelManager of its server,
// created by the first one.
class TunnelManager::H2Bridge final : public ITunnelBridge {
 public:
  H2Bridge(ServerContext& ctx, NativeHandle clientFd) noexcept : _ctx(ctx), _clientFd(clientFd) {}

  TunnelSetup setupTunnel(uint32_t streamId, std::string_view host, uint16_t port) override {
    return Of(_ctx).startH2Tunnel(_clientFd, streamId, host, port);
  }

  bool writeTunnel(NativeHandle upstreamFd, std::span<const std::byte> data) override {
    return Of(_ctx).writeToUpstream(upstreamFd, data);
  }

  void shutdownTunnelWrite(NativeHandle upstreamFd) override { Of(_ctx).shutdownUpstreamWrite(upstreamFd); }

  bool closeTunnel(NativeHandle upstreamFd, bool streamFailed) override {
    return Of(_ctx).closeUpstream(upstreamFd, streamFailed);
  }

  void onTunnelWindowUpdate(NativeHandle upstreamFd) override { Of(_ctx).resumeRelayToStream(upstreamFd); }

  void abandonTunnel(uint32_t streamId) override { Of(_ctx).abandonH2Tunnel(_clientFd, streamId); }

 private:
  ServerContext& _ctx;
  NativeHandle _clientFd;
};

std::unique_ptr<ITunnelBridge> TunnelManager::MakeH2Bridge(ServerContext& ctx, NativeHandle clientFd) {
  return std::make_unique<H2Bridge>(ctx, clientFd);
}

ITunnelBridge::TunnelSetup TunnelManager::startH2Tunnel(NativeHandle clientFd, uint32_t streamId, std::string_view host,
                                                        uint16_t port) {
  ITunnelBridge::TunnelSetup setup;
  if (!IsNumericHost(host)) {
    if (_pendingTunnels.size() >= kMaxPendingTunnels) {
      setup.status = ITunnelBridge::TunnelSetup::Status::Overloaded;
      return setup;
    }
    // Resolving a host name can block for seconds: it runs in the background, see completeH2Tunnel().
    resolveTarget(clientFd, streamId, 0, host, port);
    setup.status = ITunnelBridge::TunnelSetup::Status::Pending;
    return setup;
  }
  setup.upstreamFd = connectUpstream(clientFd, host, port);
  if (setup.upstreamFd != kInvalidHandle) {
    // Like a resolved target, the request waits for the connection in progress: its 200 response only once connected.
    setup.status = linkH2Upstream(clientFd, setup.upstreamFd, streamId)
                       ? ITunnelBridge::TunnelSetup::Status::Pending
                       : ITunnelBridge::TunnelSetup::Status::Established;
  }
  return setup;
}

void TunnelManager::completeH2Tunnel(const PendingTunnel& pending) {
  auto* h2Handler = static_cast<http2::Http2ProtocolHandler*>(
      _ctx.connections.connectionState(pending.clientFd).protocolHandler.get());
  if (!h2Handler->isTunnelPending(pending.streamId)) {
    return;  // the stream was reset or closed meanwhile
  }
  const NativeHandle upstreamFd = connectUpstream(pending);
  if (upstreamFd != kInvalidHandle) {
    if (linkH2Upstream(pending.clientFd, upstreamFd, pending.streamId)) {
      return;  // answered once connected (see completeConnection())
    }
  } else {
    log::warn("HTTP/2 CONNECT stream {} failed to connect to {}:{}", pending.streamId, pending.host(), pending.port);
  }
  // The connection insertion may have moved the client connection state.
  ConnectionState& clientState = _ctx.connections.connectionState(pending.clientFd);
  static_cast<http2::Http2ProtocolHandler*>(clientState.protocolHandler.get())
      ->onTunnelResolved(pending.streamId, upstreamFd);
  _ctx.io.flushOutbound(_ctx.connections.iterator(pending.clientFd));
}

bool TunnelManager::linkH2Upstream(NativeHandle clientFd, NativeHandle upstreamFd, uint32_t streamId) {
  auto upIt = _ctx.connections.iterator(upstreamFd);
  assert(upIt != _ctx.connections.end() && *upIt);
  ConnectionState& upState = _ctx.connections.connectionState(upIt);
  upState.peerStreamId = streamId;
  if (!upState.connectPending) {
    return false;
  }
  _connectingTunnels.emplace_back(0U, clientFd, upstreamFd, streamId);
  return true;
}

void TunnelManager::abandonH2Tunnel(NativeHandle clientFd, uint32_t streamId) {
  // Its target being resolved: the resolution is forgotten (one in progress completes on its thread, its result
  // ignored), which lets another CONNECT request take its place (see kMaxPendingTunnels).
  const auto pendingIt =
      std::ranges::find_if(_pendingTunnels, [clientFd, streamId](const std::shared_ptr<PendingTunnel>& pending) {
        return pending->clientFd == clientFd && pending->streamId == streamId;
      });
  if (pendingIt != _pendingTunnels.end()) {
    (*pendingIt)->cancelled = true;
    _resolver.cancel(**pendingIt);
    _pendingTunnels.erase(pendingIt);
    return;
  }
  // Its target being connected: the connection is closed (its client being in the middle of its input, this
  // connection only).
  const auto connectingIt =
      std::ranges::find_if(_connectingTunnels, [clientFd, streamId](const ConnectingTunnel& connecting) {
        return connecting.clientFd == clientFd && connecting.streamId == streamId;
      });
  if (connectingIt != _connectingTunnels.end()) {
    const NativeHandle upstreamFd = connectingIt->upstreamFd;
    _connectingTunnels.erase(connectingIt);
    [[maybe_unused]] const bool closed = closeUpstream(upstreamFd, /*streamFailed=*/true);
    assert(closed);
  }
}

CloseStatus TunnelManager::relayToStream(ConnectionIt cnxIt, bool stopOnShortRead) {
  ConnectionState& state = _ctx.connections.connectionState(cnxIt);

  // Find the client HTTP/2 connection via peerFd.
  auto peerIt = _ctx.connections.iterator(state.peerFd);
  if (!IsValid(_ctx.connections, peerIt)) [[unlikely]] {
    return CloseStatus::Close;
  }

  ConnectionState& peerState = _ctx.connections.connectionState(peerIt);
  auto* pH2Handler = static_cast<http2::Http2ProtocolHandler*>(peerState.protocolHandler.get());
  if (pH2Handler == nullptr) [[unlikely]] {
    return CloseStatus::Close;
  }

  const uint32_t streamId = state.peerStreamId;
  http2::Http2Connection& h2Connection = pH2Handler->connection();
  if (const http2::Http2Stream* pStream = h2Connection.getStream(streamId); pStream == nullptr || !pStream->canSend()) {
    // Its end was relayed: it is only written to, until its tunnel ends on both sides (see closeUpstream()).
    return CloseStatus::Keep;
  }

  bool hitEagain = false;
  std::size_t bytesReadThisEvent = 0;

  while (true) {
    // Backpressure: the flow-control windows are granted by the client, which may keep granting credit without
    // reading. While its connection has a whole output buffer to write, the upstream bytes stay in the socket (see
    // resumeRelaysTowards()).
    if (h2Connection.pendingOutputSize() >= _ctx.config.maxOutboundBufferBytes) {
      peerState.relayPausedByBacklog = true;
      return CloseStatus::Keep;
    }

    // Read from upstream in a loop (edge-triggered, must drain), but respect flow control.
    // If inBuffer is already large, don't read more until we can inject it.
    if (readInput(cnxIt, bytesReadThisEvent, hitEagain, stopOnShortRead) == CloseStatus::Close) {
      return CloseStatus::Close;
    }

    if (state.inBuffer.empty()) {
      if (!state.eofReceived) {
        return CloseStatus::Keep;
      }
      // The target ended its side, its bytes all relayed: so does the stream (RFC 9113 §8.5: END_STREAM is the TCP
      // FIN). Its client may still send, the upstream staying open until the client ends its side too. The tunnel ended
      // then once the upstream wrote the last bytes of its client, and the end of its input (see handleWritable()). An
      // upstream that failed meanwhile now resets the stream.
      const bool failed = state.failedAfterEnd;
      const bool tunnelEnded = pH2Handler->endTunnelStream(streamId);
      _ctx.io.flushOutbound(peerIt);
      return failed || (tunnelEnded && state.tunnelOrFileBuffer.empty() && !state.shutdownWritePending)
                 ? CloseStatus::Close
                 : CloseStatus::Keep;
    }

    // Looked up at each round, rather than kept across the writes of the previous one. Its client is not read
    // meanwhile, and only this function ends the side of the server: it can still send.
    const http2::Http2Stream* pStream = h2Connection.getStream(streamId);
    assert(pStream != nullptr && pStream->canSend());
    const int32_t win = std::min(pStream->sendWindow(), h2Connection.connectionSendWindow());
    if (win <= 0) {
      // Wait for WINDOW_UPDATE. The windowUpdate callback will re-invoke this function.
      return CloseStatus::Keep;
    }

    const auto injectSize = std::min(state.inBuffer.size(), static_cast<RawChars::size_type>(win));

    // Inject data as HTTP/2 DATA frame(s) on the tunnel stream, within both windows.
    const auto data = std::as_bytes(std::span<const char>(state.inBuffer.data(), injectSize));
    [[maybe_unused]] const http2::ErrorCode err = pH2Handler->injectTunnelData(streamId, data);
    assert(err == http2::ErrorCode::NoError);
    state.inBuffer.erase_front(injectSize);

    // Flush the HTTP/2 handler's output through the client connection.
    if (pH2Handler->hasPendingOutput()) {
      _ctx.io.flushOutbound(peerIt);
    }

    // If we hit EAGAIN, we are done for now.
    if (hitEagain) {
      break;
    }
    // If we didn't hit EAGAIN, but we injected some data, we can loop and read more.
    // If we didn't inject anything (win <= 0), we would have returned above.
  }
  return CloseStatus::Keep;
}

bool TunnelManager::writeToUpstream(NativeHandle upstreamFd, std::span<const std::byte> data) {
  auto upIt = _ctx.connections.iterator(upstreamFd);
  // The handler forgets the upstream of a stream when it closes (closeTunnelsOf() and drainTunnelUpstreamFds()).
  assert(IsValid(_ctx.connections, upIt));
  ConnectionState& upState = _ctx.connections.connectionState(upIt);
  if (upState.failedAfterEnd) {
    return true;  // dropped, the stream being reset once the last bytes of the target are relayed
  }
  if (!forward(upIt, std::string_view(reinterpret_cast<const char*>(data.data()), data.size()))) [[unlikely]] {
    if (handleFailure(upIt) == CloseStatus::Close) {
      _ctx.io.closeConnection(upIt);
    }
  } else if (!upState.tunnelOrFileBuffer.empty()) {
    // The client stream gets no more flow-control credit until these bytes are written (see resumeRelaysTowards()).
    upState.relayPausedByBacklog = true;
    return false;
  }
  return true;
}

void TunnelManager::shutdownUpstreamWrite(NativeHandle upstreamFd) {
  auto upIt = _ctx.connections.iterator(upstreamFd);
  if (IsValid(_ctx.connections, upIt) && !_ctx.connections.connectionState(upIt).failedAfterEnd) {
    shutdownWrite(upIt);
  }
}

bool TunnelManager::closeUpstream(NativeHandle upstreamFd, bool streamFailed) {
  auto upIt = _ctx.connections.iterator(upstreamFd);
  // The handler forgets the upstream of a stream when it closes (closeTunnelsOf() and drainTunnelUpstreamFds()), and so
  // does _connectingTunnels (closeTunnelsOf()).
  assert(IsValid(_ctx.connections, upIt));
  ConnectionState& state = _ctx.connections.connectionState(upIt);
  const bool targetEndRelayed = state.eofReceived && state.inBuffer.empty();
  if (!streamFailed && targetEndRelayed) {
    // Its tunnel ended on both sides: the bytes of its client that it did not write yet, and the end of its input, are
    // written first (see handleWritable()).
    if (!state.tunnelOrFileBuffer.empty() || state.shutdownWritePending) {
      return false;
    }
  } else if (!SetAbortiveClose(upstreamFd)) [[unlikely]] {
    // The tunnel failed: a TCP reset tells the target (RFC 9113 §8.5).
    log::error("setsockopt(SO_LINGER) failed for CONNECT upstream fd # {} err={}", upstreamFd, LastSystemError());
  }
  // Clear peerFd so closeConnection won't try to tear down the client HTTP/2 connection. Closed at once, without a
  // lingering close: its input does not matter anymore.
  state.peerFd = kInvalidHandle;
  state.peerStreamId = 0;
  _ctx.io.closeConnectionNow(upIt);
  return true;
}

bool TunnelManager::h2TunnelEnded(const ConnectionState& upState) {
  if (!upState.eofReceived || !upState.inBuffer.empty()) {
    return false;
  }
  // The client connection releases the upstreams of its tunnels when it closes (see closeTunnelsOf()).
  const auto peerIt = _ctx.connections.iterator(upState.peerFd);
  assert(IsValid(_ctx.connections, peerIt));
  auto* pH2Handler =
      static_cast<http2::Http2ProtocolHandler*>(_ctx.connections.connectionState(peerIt).protocolHandler.get());
  const http2::Http2Stream* pStream = pH2Handler->connection().getStream(upState.peerStreamId);
  return pStream == nullptr || pStream->isClosed();
}

void TunnelManager::resumeRelayToStream(NativeHandle upstreamFd) {
  auto upIt = _ctx.connections.iterator(upstreamFd);
  if (!IsValid(_ctx.connections, upIt)) {
    return;
  }
  // If we have buffered data from upstream, try to inject it now that the window opened.
  const ConnectionState& state = _ctx.connections.connectionState(upIt);
  if ((!state.inBuffer.empty() || state.eofReceived) &&
      relayToStream(upIt, /*stopOnShortRead=*/false) == CloseStatus::Close) {
    _ctx.io.closeConnection(_ctx.connections.iterator(upstreamFd));
  }
}

#endif

}  // namespace aeronet::internal
