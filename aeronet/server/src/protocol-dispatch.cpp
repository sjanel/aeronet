#include "aeronet/internal/protocol-dispatch.hpp"

#include <cassert>
#include <cstddef>
#include <exception>
#include <span>

#include "aeronet/connection-state.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/protocol-handler.hpp"

#ifdef AERONET_ENABLE_HTTP2
#include <string_view>

#include "aeronet/http-server-config.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-protocol-handler.hpp"
#include "aeronet/tcp-no-delay-mode.hpp"
#endif

namespace aeronet::internal {

bool ProtocolDispatch::processConnectionInput(ConnectionIt cnxIt) {
  ConnectionState& state = _pCtx->connections.connectionState(cnxIt);

  // If we have a protocol handler installed (e.g., WebSocket, HTTP/2), use it
  if (state.protocolHandler) {
    return processProtocolHandlerInput(cnxIt);
  }

#ifdef AERONET_ENABLE_HTTP2
  // A client with prior knowledge of h2c starts its connection with the HTTP/2 connection preface (RFC 9113 §3.3): it
  // is looked for in the first bytes of a plaintext connection only, until they differ from it. The input of the
  // connection is then HTTP/1.1, whatever its reads: a preface following HTTP/1.1 requests is an HTTP/1.1 request.
  if (!state.h2cRuledOut) [[unlikely]] {
    const HttpServerConfig& config = _pCtx->config;
    if (config.http2.enable && config.http2.enableH2c && !state.transport.isTls()) {
      // At most the size of the preface (RawChars::size_type may differ from std::size_t, as on macOS).
      const std::string_view received = std::string_view(state.inBuffer).substr(0, http2::kConnectionPreface.size());
      if (http2::kConnectionPreface.starts_with(received)) {
        if (received.size() < http2::kConnectionPreface.size()) {
          // The beginning of the preface: wait for the rest of it. Other bytes are an HTTP/1.1 request, answered at
          // once (RFC 9113 §3.4), whatever its length.
          return false;
        }
        if (config.tcpNoDelay == TcpNoDelayMode::Auto) {
          _pCtx->io.enableTcpNoDelay(cnxIt->fd(), state);
        }
        // Switch to the HTTP/2 protocol handler, which waits for the client preface before sending SETTINGS.
        installHttp2Handler(cnxIt->fd(), state, false);
        return processSpecialProtocolHandler(cnxIt);
      }
      if (received.starts_with(http2::kConnectionPreface.substr(0, 4U))) {
        // Not logged above debug level, as any client can send it.
        log::debug("Invalid HTTP/2 preface, falling back to HTTP/1.1");
      }
    }
    state.h2cRuledOut = true;
  }
#endif

  // Default to HTTP/1.1 request processing
  return processHttp1Input(cnxIt);
}

void ProtocolDispatch::processBufferedInput(NativeHandle fd) {
  // Output backpressure can leave complete input in the user-space input buffer: HTTP/2 frames above the output
  // high-water mark, or HTTP/1 requests pipelined behind a response that waited for the socket (not processed after a
  // close request). So can the fairness budget, once the responses to the pipelined HTTP/1 requests reached it, or
  // once the beginning of an h2c preface used it up.
  ConnectionStorage& connections = _pCtx->connections;
  ConnectionState* pState = connections.pConnectionState(fd);
  if (pState == nullptr || pState->inBuffer.empty() || pState->outputBlocksInput()) {
    return;
  }
  if (pState->protocolHandler) {
    (void)processSpecialProtocolHandler(connections.iterator(fd));
  } else if (!pState->isTunneling() && !pState->isAnyCloseRequested()) {
    (void)processConnectionInput(connections.iterator(fd));
  }
}

bool ProtocolDispatch::processProtocolHandlerInput(ConnectionIt cnxIt) {
#ifdef AERONET_ENABLE_WEBSOCKET
  ServerContext& ctx = *_pCtx;
  if (ctx.connections.connectionState(cnxIt).protocol == ProtocolType::WebSocket) {
    const NativeHandle fd = cnxIt->fd();
    const bool closeRequested = processSpecialProtocolHandler(cnxIt);
    // A callback may have started the close handshake, whose timeout can come before the armed deadline.
    ctx.maintenance.refreshWebSocketDeadline(fd, ctx.connections.connectionState(fd));
    return closeRequested;
  }
#endif
  return processSpecialProtocolHandler(cnxIt);
}

bool ProtocolDispatch::processHttp1Input(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  const NativeHandle fd = cnxIt->fd();
  if (ctx.http1.processRequests(cnxIt)) {
    return true;
  }
  // The bytes following an upgrade request belong to the new protocol: no read event would report them. An upgraded
  // connection never goes back to HTTP/1.
  cnxIt = ctx.connections.iterator(fd);
  const ConnectionState& state = ctx.connections.connectionState(cnxIt);
  if (state.protocolHandler != nullptr && !state.inBuffer.empty() && !state.isAnyCloseRequested()) {
    return processProtocolHandlerInput(cnxIt);
  }
  return false;
}

bool ProtocolDispatch::processSpecialProtocolHandler(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  ConnectionStorage& connections = ctx.connections;
  // Save the client fd before entering the loop. processInput() may set up a tunnel through the tunnel bridge
  // (HTTP/2 CONNECT), whose insertion may invalidate cnxIt by growing the POSIX fd vector or rehashing the Windows
  // map. Re-find cnxIt by fd after each processInput() call, matching the HTTP/1.1 CONNECT path.
  const NativeHandle clientFd = cnxIt->fd();

  ConnectionState* pState = connections.pConnectionState(clientFd);
  assert(pState != nullptr);
  IProtocolHandler& handler = *pState->protocolHandler;

  // Process input in a loop until no more bytes can be consumed.
  // This is important for HTTP/2 where the client may send multiple frames
  // (e.g., connection preface + SETTINGS) in a single TCP packet.
  //
  // Batch input processing, then gather protocol-owned frame fragments directly.
  bool hasAccumulatedOutput = handler.hasPendingOutput();

  while (!pState->inBuffer.empty()) {
    // Convert input buffer to span of bytes
    std::span<const std::byte> inputData(reinterpret_cast<const std::byte*>(pState->inBuffer.data()),
                                         pState->inBuffer.size());

    // Process input through the protocol handler. An exception (of a WebSocket callback, say) fails the connection
    // instead of stopping the event loop.
    ProtocolProcessResult result;
    try {
      result = handler.processInput(inputData);
    } catch (const std::exception& ex) {
      log::error("Exception while processing the input of fd # {}: {}", clientFd, ex.what());
      return closeAfterInputProcessingException(clientFd);
    } catch (...) {
      log::error("Unknown exception while processing the input of fd # {}", clientFd);
      return closeAfterInputProcessingException(clientFd);
    }

    // processInput may insert new elements in connections.
    cnxIt = connections.iterator(clientFd);
    pState = connections.pConnectionState(clientFd);

    if (result.outputRefersToInput) {
      // The output sends data from the input buffer (the payload of a WebSocket echo, say): write it before the input
      // is erased. The handler copies the part left unsent, which waits for the writable event.
      ctx.io.flushOutbound(cnxIt);
      handler.releaseInput();
      hasAccumulatedOutput = false;
    } else if (handler.hasPendingOutput()) {
      // Remember that the handler owns output to gather once this input batch finishes.
      hasAccumulatedOutput = true;
    }

    // Consume processed bytes from input buffer
    pState->inBuffer.erase_front(result.bytesConsumed);

    // Handle result
    switch (result.action) {
      case ProtocolProcessResult::Action::Continue:
        [[fallthrough]];
      case ProtocolProcessResult::Action::ResponseReady:
        // ResponseReady was already handled above via getPendingOutput
        // If no bytes were consumed, flush before deciding whether the socket can accept more input.
        if (result.bytesConsumed == 0) {
          // HTTP/2 leaves the frames received above its output high-water mark (WebSocket processes all the complete
          // ones, whatever its output).
          const bool stoppedByOutput = handler.type() == ProtocolType::Http2 && handler.outputBlocksInput();
          if (hasAccumulatedOutput) {
            ctx.io.flushOutbound(cnxIt);
          }
          if (pState->stopReadingIfOutputBlocked()) {
            return true;
          }
          if (stoppedByOutput) {
            // The socket took the output at once: no event reports these frames. They are processed at the end of the
            // event loop iteration, after the other ready connections, and before anything more is read.
            ctx.io.deferInput(clientFd, *pState);
          }
          return stoppedByOutput;
        }
        break;

      case ProtocolProcessResult::Action::Upgrade:
        // Should not happen for WebSocket/HTTP2 handler
        log::warn("Unexpected upgrade action from protocol handler");
        break;

      case ProtocolProcessResult::Action::Close:
        // Protocol wants to close gracefully - flush GOAWAY etc. before closing
        if (hasAccumulatedOutput) {
          ctx.io.flushOutbound(cnxIt);
        }
        pState->requestDrainAndClose();
        return true;

      case ProtocolProcessResult::Action::CloseImmediate:
        // Protocol error - flush any error frames then close immediately
        if (hasAccumulatedOutput) {
          ctx.io.flushOutbound(cnxIt);
        }
        log::debug("Protocol handler reported error");
        pState->requestDrainAndClose();
        return true;
    }
  }

  // Batch-flush all accumulated output frames in a single transport write.
  if (hasAccumulatedOutput) {
    ctx.io.flushOutbound(cnxIt);
  }

  return pState->stopReadingIfOutputBlocked();
}

bool ProtocolDispatch::closeAfterInputProcessingException(NativeHandle fd) {
  ServerContext& ctx = *_pCtx;
  // processInput() may have inserted connections (HTTP/2 CONNECT).
  const ConnectionIt cnxIt = ctx.connections.iterator(fd);
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  state.protocolHandler->onInputProcessingException();
  // What was processed of the input is unknown: none of it is processed again. The output may refer to it (a WebSocket
  // echo): the handler copies that part first.
  state.protocolHandler->releaseInput();
  state.inBuffer.clear();
  ctx.io.flushOutbound(cnxIt);
  state.requestDrainAndClose();
  return true;
}

#ifdef AERONET_ENABLE_HTTP2
void ProtocolDispatch::installHttp2Handler(NativeHandle clientFd, ConnectionState& state,
                                           bool sendServerPrefaceForTls) {
  ServerContext& ctx = *_pCtx;
  state.protocolHandler = http2::CreateHttp2ProtocolHandler(ctx, state, clientFd, sendServerPrefaceForTls);
  // Async resumption, stream deadline sweeps and the HTTP/2 connection count all key off the protocol.
  ctx.maintenance.trackHttp2Connection();
  state.protocol = ProtocolType::Http2;
  // The header read timer bounds the reception of an HTTP/1.1 request head: the one started for the request expected
  // since the accept (or since the first bytes of the preface) does not apply to the HTTP/2 connection.
  ctx.maintenance.stopHeaderReadTimer(state);
}
#endif

}  // namespace aeronet::internal
