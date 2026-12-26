#include "connection-loopback.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <system_error>
#include <utility>

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/connection.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/event.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/internal/connection-io.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/internal/protocol-dispatch.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/router.hpp"
#include "aeronet/tcp-no-delay-mode.hpp"
#include "aeronet/test-transport.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"

#ifdef AERONET_WINDOWS
#include "aeronet/socket-ops.hpp"
#else
#include <sys/socket.h>

#include <cerrno>
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/internal/http1-pipeline.hpp"
#endif

namespace aeronet::test {

ConnectionLoopback::ConnectionLoopback(HttpServerConfig config, Router router)
    : ctx(std::move(config), std::move(router)) {
  NativeHandle serverFd = kInvalidHandle;
  NativeHandle clientFd = kInvalidHandle;
#ifdef AERONET_WINDOWS
  CreateLocalSocketPair(serverFd, clientFd);
#else
  int fds[2];
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
    throw std::system_error(errno, std::generic_category(), "socketpair");
  }
  serverFd = fds[0];
  clientFd = fds[1];
#endif
  _clientFd = BaseFd(clientFd);
  Connection cnx{BaseFd(serverFd)};

  ctx.config.tcpNoDelay = TcpNoDelayMode::Disabled;  // the local sockets are not TCP ones

  // As SingleHttpServer::acceptNewConnections() for a connection without TLS.
  if (!ctx.eventLoop.add(EventLoop::EventFd{serverFd, EventIn | EventRdHup | EventEt})) {
    throw std::system_error(std::make_error_code(std::errc::io_error), "EventLoop::add");
  }
  // As a running server: its connections are persistent.
  ctx.lifecycle.enterStarting();
  ctx.lifecycle.enterRunning();
  // The time of the event loop does not move: no timeout expires. Not the epoch, which the timers take for unset.
  ctx.connections.now = std::chrono::steady_clock::time_point(std::chrono::hours(1));
  const auto cnxIt = ctx.connections.emplace(std::move(cnx));
  _fd = serverFd;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  // No client address: the peer of a local socket pair.
  state.initializeStateNewConnection(ctx.config, sockaddr_storage{}, ctx.compressionState, ctx.sharedBuffers.response);
  state.transport = Transport(std::make_unique<TestTransport>(_pipe));
#ifdef AERONET_LINUX
  // Not a plain socket.
  state.zerocopyEnabled = false;
#endif
  ctx.maintenance.refreshKeepAliveDeadline(cnxIt);
  ctx.maintenance.startHeaderReadTimer(state);
}

ConnectionLoopback::~ConnectionLoopback() {
  if (!closed()) {
    ctx.io.closeConnectionNow(ctx.connections.iterator(_fd));
  }
}

void ConnectionLoopback::feed(std::string_view data) {
  if (closed()) {
    return;
  }
  _pipe.pushToServer(data);
  serveEvent(&ConnectionLoopback::serveInput);
  // As SingleHttpServer::resumeDeferredConnections() at the end of an iteration of the event loop: the input deferred
  // once the responses or the reads of the event reached the fairness budget (HttpServerConfig::maxPerEventReadBytes).
  while (!closed() && ctx.io.hasDeferredConnections()) {
    (void)ctx.io.takeDeferredConnections();
    serveEvent(&ConnectionLoopback::resumeDeferredConnection);
  }
}

void ConnectionLoopback::closeClient() {
  _pipe.closeClientEnd();
  feed({});
}

#ifdef AERONET_ENABLE_HTTP2
void ConnectionLoopback::startHttp2() {
  ConnectionState& cnxState = state();
  ASSERT_TRUE(cnxState.inBuffer.empty() && cnxState.protocolHandler == nullptr);
  ctx.dispatch.installHttp2Handler(_fd, cnxState, false);
}
#endif

void ConnectionLoopback::serveEvent(internal::CloseStatus (ConnectionLoopback::*serve)()) {
  bool served = false;
  ctx.io.serveOrClose(_fd, [this, serve, &served] {
    if ((this->*serve)() == internal::CloseStatus::Close) {
      ctx.io.closeConnection(ctx.connections.iterator(_fd));
    }
    served = true;
  });
  _nbExceptions += served ? 0 : 1;
}

internal::CloseStatus ConnectionLoopback::serveInput() {
  return state().isLingering() ? ctx.io.discardLingeringInput(ctx.connections.iterator(_fd)) : readAndServe();
}

internal::CloseStatus ConnectionLoopback::resumeDeferredConnection() {
  ConnectionState& deferredState = state();
  const bool inputDeferred = deferredState.inputDeferred;
  const bool outputDeferred = deferredState.outputDeferred;
  deferredState.inputDeferred = false;
  deferredState.outputDeferred = false;
  if (deferredState.isLingering()) {
    return ctx.io.discardLingeringInput(ctx.connections.iterator(_fd));
  }
  if (outputDeferred) {
    ctx.io.flushOutbound(ctx.connections.iterator(_fd));
    if (!inputDeferred) {
      return deferredState.canCloseConnectionForDrain() ? internal::CloseStatus::Close : internal::CloseStatus::Keep;
    }
  }
  // The requests (HTTP/2 frames) left in the input buffer.
  ctx.dispatch.processBufferedInput(_fd);
  const ConnectionState& resumedState = state();
  if (resumedState.inputDeferred || resumedState.isAnyCloseRequested()) {
    return resumedState.canCloseConnectionForDrain() ? internal::CloseStatus::Close : internal::CloseStatus::Keep;
  }
  return readAndServe();
}

internal::CloseStatus ConnectionLoopback::readAndServe() {
  internal::ConnectionStorage& connections = ctx.connections;
  const HttpServerConfig& config = ctx.config;
  ConnectionState* pState = &state();

  if (pState->hasPendingOutputOrFile()) {
    ctx.io.flushOutbound(connections.iterator(_fd));
    if (pState->outputBlocksInput()) {
      pState->inputBlockedByOutput = true;
      return internal::CloseStatus::Keep;
    }
  }

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  if (pState->protocolHandler == nullptr && internal::Http1Pipeline::PauseReadingDuringAsyncHandler(*pState)) {
    return pState->canCloseConnectionForDrain() ? internal::CloseStatus::Close : internal::CloseStatus::Keep;
  }
#endif

  const uint64_t bytesWrittenAtEventStart = ctx.totalBytesWritten();
  ctx.io.lendInBuffer(*pState);
  for (std::size_t bytesRead = 0;;) {
    pState = &state();
    const auto [count, want] =
        pState->transportRead(config, config.computeReadChunkSize(bytesRead, pState->readSizeShift));
    if (count != 0) {
      ctx.maintenance.trackReceivedBytes(*pState, connections.now);
    }
    if (want == TransportHint::Error) {
      pState->eofReceived = true;
      return internal::CloseStatus::Close;
    }
    if (want != TransportHint::None) {
      break;  // all the input fed was read
    }
    if (count == 0) {
      pState->eofReceived = true;
      if (pState->hasPendingOutput()) {
        pState->requestDrainAndClose();
        break;
      }
      return internal::CloseStatus::Close;
    }
    bytesRead += count;

    // Closing, or its input deferred: no output waits for the socket, written at once.
    if (ctx.dispatch.processConnectionInput(connections.iterator(_fd))) {
      break;
    }
    pState = &state();
    if (pState->protocol == ProtocolType::WebSocket || pState->isTunneling() || pState->tunnelPending) {
      ADD_FAILURE() << "The connection loopback serves neither WebSocket nor CONNECT tunnels";
      return internal::CloseStatus::Close;
    }
    if (config.fairnessBudgetExhausted(bytesRead +
                                       static_cast<std::size_t>(ctx.totalBytesWritten() - bytesWrittenAtEventStart))) {
      ctx.io.deferInput(_fd, *pState);
      break;
    }
    if (pState->parsingHeaders && ctx.http1.rejectIncompleteHead(connections.iterator(_fd))) {
      break;
    }
  }
  pState = &state();
  ctx.io.releaseServedInBuffer(*pState);
  if (pState->hasPendingOutput()) {
    ctx.io.flushOutbound(connections.iterator(_fd));
  }
  return pState->canCloseConnectionForDrain() ? internal::CloseStatus::Close : internal::CloseStatus::Keep;
}

}  // namespace aeronet::test
