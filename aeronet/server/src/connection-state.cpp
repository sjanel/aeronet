#include "aeronet/connection-state.hpp"

#ifdef AERONET_POSIX
#include <sys/socket.h>
#elifdef AERONET_WINDOWS
#include <winsock2.h>  // sockaddr_storage, AF_INET, AF_INET6 (after connection-state.hpp, which removes the DELETE macro)
#endif

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/internal/shared-buffers.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sendfile.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/system-error-message.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"
#include "aeronet/zerocopy-mode.hpp"
#include "aeronet/zerocopy.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/async-handler-state.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/tls-config.hpp"
#include "aeronet/tls-handshake-callback.hpp"
#include "aeronet/tls-handshake.hpp"
#include "aeronet/tls-metrics.hpp"
#include "aeronet/tls-transport.hpp"
#endif

namespace aeronet {

void ConnectionState::initializeStateNewConnection(const HttpServerConfig& config, const sockaddr_storage& peerAddress,
                                                   CompressionState& compressionState, RawChars& recycledBuffer) {
  request.init(config, compressionState, &recycledBuffer);
  const bool isIpAddress = peerAddress.ss_family == AF_INET || peerAddress.ss_family == AF_INET6;
  if (isIpAddress) {
    clientAddressLength =
        FormatAddress(peerAddress, clientAddressBuffer, static_cast<uint8_t>(sizeof(clientAddressBuffer)));
  } else {
    clientAddressLength = 0;
  }

#ifdef AERONET_LINUX
  // Decide per-connection zerocopy preference at accept time (the server also requires a plain socket accepted from a
  // listener with SO_ZEROCOPY).
  switch (config.zerocopyMode) {
    case ZerocopyMode::Disabled:
      zerocopyEnabled = false;
      zerocopyStopOnCopy = false;
      break;
    case ZerocopyMode::Enabled:
      zerocopyEnabled = true;
      zerocopyStopOnCopy = false;
      break;
    default:
      assert(config.zerocopyMode == ZerocopyMode::Opportunistic);
      // The kernel copies the data sent to a local peer anyway. Loopback peers are known in advance; we don't bother
      // checking the local address since a server bound to a non-loopback IP while the peer is on loopback is not a
      // realistic scenario worth optimizing for. Other local peers (another network namespace of the host: containers
      // of the same node) are known once the kernel reports a copied send.
      zerocopyEnabled = isIpAddress && !IsLoopback(peerAddress);
      zerocopyStopOnCopy = true;
      break;
  }
#endif
}

TransportResult ConnectionState::transportRead(const HttpServerConfig& config, std::size_t chunkSize) {
  inBuffer.ensureAvailableCapacityExponential(chunkSize);

  const auto result = transport.read(inBuffer.data() + inBuffer.size(), chunkSize);
  inBuffer.addSize(result.bytesProcessed);
  if (result.bytesProcessed != 0) {
    static_assert(std::bit_width(HttpServerConfig::kMaxReadChunkBytes) < static_cast<int>(1U << kReadSizeShiftNbBits));
    static constexpr uint8_t kReadSizeShiftMask = (1U << kReadSizeShiftNbBits) - 1U;
    readSizeShift = static_cast<uint8_t>(config.adaptReadSizeShift(readSizeShift, chunkSize, result.bytesProcessed) &
                                         kReadSizeShiftMask);
  }
  return result;
}

bool ConnectionState::tunnelTransportWrite(NativeHandle fd) {
  // Empty when only the half-close waits (requested while the connection to the upstream was in progress).
  if (!tunnelOrFileBuffer.empty()) {
    const auto [written, want] = transportWrite(tunnelOrFileBuffer);
    if (want == TransportHint::Error) [[unlikely]] {
      // Fatal error writing tunnel data: close this connection
      return false;
    }
    tunnelOrFileBuffer.erase_front(written);
    // If still has data, keep EPOLLOUT registered
    if (!tunnelOrFileBuffer.empty()) {
      return true;
    }
  }
  if (shutdownWritePending) {
    if (!ShutdownWrite(fd)) {
      log::warn("Failed to shutdown write for fd # {}", fd);
      return false;
    }
    shutdownWritePending = false;
  }
  // Tunnel buffer drained: fall through to normal flushOutbound handling
  return true;
}

ConnectionState::FileResult ConnectionState::transportFile(NativeHandle clientFd, bool tlsFlow, std::size_t maxBytes) {
  // Kernel sendfile(2): use a large chunk to minimize syscalls.  The kernel transfers
  // directly from page-cache to socket buffer, so a large value just means fewer
  // transitions to/from kernel mode. A too small value would cause excessive syscalls and reduce throughput, especially
  // for large files.
  static constexpr std::size_t kSendfileChunk = 2UL << 20U;  // 2 MiB

  // TLS (pread) path: we read into a user-space buffer that then gets encrypted and
  // written via the transport. A much smaller chunk avoids allocating a huge buffer
  // and prevents deadlocks when the peer socket buffer is smaller than the chunk
  // (common in unit tests with blocking socketpairs, but also in real deployments
  // where TCP send-buffer may be ~128-256 KB).
  static constexpr std::size_t kTlsReadChunk = 128UL << 10U;  // 128 KiB

  const std::size_t chunkLimit = tlsFlow ? kTlsReadChunk : kSendfileChunk;
  // Only called with bytes left to send (see ConnectionIo::flushFilePayload()).
  assert(fileSend.filePayload.length != 0);
  maxBytes = std::min({maxBytes, fileSend.filePayload.length, chunkLimit});

  if (tlsFlow) {
    tunnelOrFileBuffer.ensureAvailableCapacityExponential(maxBytes);
  }
  int64_t result;
  do {
    if (tlsFlow) {
      result =
          ReadOffset(fileSend.filePayload.file.fd(), tunnelOrFileBuffer.data(), maxBytes, fileSend.filePayload.offset);
    } else {
      result =
          Sendfile(clientFd, static_cast<int>(fileSend.filePayload.file.fd()), fileSend.filePayload.offset, maxBytes);
    }
    // Interrupted by a signal before transferring anything: retried at once. Waiting for the next writable event
    // instead would stall the transfer of a file left alone in the output, its socket having room (no event comes).
  } while (result == -1 && LastSystemError() == error::kInterrupted);
  FileResult res{static_cast<std::size_t>(result), tlsFlow ? FileResult::Code::Read : FileResult::Code::Sent};

  if (result == -1) [[unlikely]] {
    res.bytesDone = 0;
    // LastSystemError() is errno on POSIX and WSAGetLastError() on Windows (the same slot as GetLastError(), which
    // ReadFile and the Sendfile failure paths set).
    const int errnoVal = LastSystemError();
    if (errnoVal == error::kWouldBlock) {
      // The TLS path is only entered with bytes left to read (ConnectionIo checks it), and a failed read leaves the
      // length untouched.
      assert(!tlsFlow || fileSend.filePayload.length != 0);
      res.code = FileResult::Code::WouldBlock;
      return res;
    }
    res.code = FileResult::Code::Error;
    // ECONNRESET / error::kBrokenPipe / ECONNABORTED are normal peer-close events (client closed before
    // transfer finished). Downgrade to debug to avoid flooding logs during high concurrency.
    if ((errnoVal == error::kConnectionReset || errnoVal == error::kBrokenPipe ||
         errnoVal == error::kConnectionAborted)) {
      log::debug("{} peer closed during {} sendfile fd # {} err={} msg={}", tlsFlow ? "pread" : "sendfile",
                 tlsFlow ? "TLS" : "plain", clientFd, errnoVal, SystemErrorMessage(errnoVal));
    } else {
      log::error("{} failed during {} sendfile fd # {} err={} msg={}", tlsFlow ? "pread" : "sendfile",
                 tlsFlow ? "TLS" : "plain", clientFd, errnoVal, SystemErrorMessage(errnoVal));
    }
    // The output queued behind the file must not follow its truncated body, read as the rest of it.
    clearBuffers();
    return res;
  }
  if (result == 0) [[unlikely]] {
    // The end of the file before the length announced by the response: the file shrank since its size was read. No
    // retry would progress (it would spin over TLS, and wait for a writable event that never comes with sendfile()):
    // the connection is closed after the bytes sent, which the client reads as an incomplete body (RFC 9112 §8).
    log::warn("File shorter than its response: {} bytes still due at offset {}, closing connection fd # {}",
              fileSend.filePayload.length, fileSend.filePayload.offset, clientFd);
    res.code = FileResult::Code::Error;
    clearBuffers();
    return res;
  }
  if (tlsFlow) {
    tunnelOrFileBuffer.setSize(res.bytesDone);

    // Update file send offsets according to bytes read. The send ends once these bytes are written (see
    // ConnectionIo::flushUserSpaceTlsBuffer()).
    fileSend.filePayload.offset += res.bytesDone;
    fileSend.filePayload.length -= res.bytesDone;
  } else {
    // Successful transfer (Sendfile() updated the offset). A full socket is reported as -1 (would block), not 0.
    fileSend.filePayload.length -= static_cast<std::size_t>(result);
    if (fileSend.filePayload.length == 0) {
      fileSendActive = false;
      tunnelOrFileBuffer.clear();
    }
  }
  return res;
}

void ConnectionState::installAggregatedBodyBridge() { request.installAggregatedBodyBridge(bodyStreamContext); }

#ifdef AERONET_ENABLE_OPENSSL
bool ConnectionState::finalizeAndEmitTlsHandshakeIfNeeded(NativeHandle fd, const TlsHandshakeCallback& cb,
                                                          TlsMetricsInternal& metrics, const TLSConfig& cfg) {
  auto* tlsTr = transport.get<TlsTransport>();
  if (tlsTr == nullptr) {
    return false;
  }

  auto* ssl = tlsTr->rawSsl();

  tlsInfo =
      FinalizeTlsHandshake(ssl, fd, cfg.logHandshake, tlsHandshakeEventEmitted, cb, tlsInfo.handshakeStart, metrics);

  // SelectAlpn and SelectSniRoute should abort the handshake (SSL_TLSEXT_ERR_ALERT_FATAL) before we reach here.
  assert(!tlsHandshakeObserver.alpnStrictMismatch && "ALPN strict mismatch should have aborted the handshake earlier");
  assert(!tlsHandshakeObserver.sniStrictMismatch && "SNI strict mismatch should have aborted the handshake earlier");

  const auto ktlsMode = cfg.ktlsMode;
  if (ktlsMode != TLSConfig::KtlsMode::Disabled) {
    // Attempt to enable kTLS send offload. The transport caches the result so
    // isKtlsSendEnabled() can be queried later without re-checking the BIO.
    const auto application = MaybeEnableKtlsSend(tlsTr->enableKtlsSend(), fd, ktlsMode, metrics);
    if (application == KtlsApplication::CloseConnection) {
      requestDrainAndClose();
    }
  }

  return true;
}
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
AsyncHandlerState& ConnectionState::ensureAsyncState(AsyncHandlerStatePool& asyncStatePool) {
  if (!asyncState) {
    asyncState = asyncStatePool.allocateAndConstructPoolPtr();
  }
  return *asyncState;
}
#endif

void ConnectionState::reset() {
  // The state may stay cached for up to an hour: it keeps the small buffers of the closed connection as is for the next
  // one, and halves the large ones (the partial request of a connection closed in the middle of a large upload, for
  // instance).
  const auto clearBuffer = [](RawChars& buffer) {
    buffer.clear();
    if (buffer.capacity() > kMaxIdleBufferCapacity) {
      buffer.shrink_to_fit();
    }
  };
  clearBuffer(inBuffer);
  clearBuffer(bodyAndTrailersBuffer);
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  asyncState.reset();
#endif
  clearBuffer(tunnelOrFileBuffer);

  // Cleared first: shrinking what they hold would allocate, and closing a connection must not fail.
  const auto clearAndRelease = [](auto& buffer) {
    buffer.clear();
    buffer.shrink_to_fit();
  };

  request.shrinkAndMaybeClear();

  // Its first entry is not read by the kernel anymore either (see below).
  clearAndRelease(outQueue);

#ifdef AERONET_LINUX
  // The socket is closed at this point (see internal::ConnectionStorage::recycleOrRelease()), and the kernel no longer
  // reads the zerocopy buffers: the server only closes a connection gracefully once its zerocopy sends completed, and
  // takes them over when resetting it (see internal::ConnectionIo::releaseConnection()).
  clearAndRelease(zerocopyBuffers);
#endif
  zerocopyStallCheckAckedBytes = kNoZerocopyStallCheck;
  // no need to clear request, it's built from scratch from initTrySetHead
  bodyStreamContext = {};
  transport.reset();
  lastActivity = {};
  headerStartTp = {};
  pendingRequest = {};
  bodyLastActivityMs = kInactiveRelativeMs;
  requestDeadlineMs = kInactiveRelativeMs;
  keepAliveDeadlineIndex = kNoKeepAliveDeadlineIndex;
  parsingHeaders = false;
  peerFd = kInvalidHandle;
#ifdef AERONET_ENABLE_HTTP2
  peerStreamId = 0;
#endif
  requestsServed = 0;
  clientAddressLength = 0;
  readSizeShift = 0;
  closeMode = CloseMode::None;
  waitingWritable = false;
  tlsEstablished = false;
  waitingForBody = false;
  readPaused = false;
  inputDeferred = false;
  outputDeferred = false;
  inputBlockedByOutput = false;
  relayPausedByBacklog = false;
#ifdef AERONET_ENABLE_HTTP2
  h2cRuledOut = false;
  failedAfterEnd = false;
#endif
  connectPending = false;
  tunnelPending = false;
  shutdownWritePending = false;
  eofReceived = false;
  corkable = false;
#ifdef AERONET_LINUX
  zerocopyEnabled = false;
  zerocopyStopOnCopy = false;
#endif
  outQueueFrontZerocopySent = false;
#ifdef AERONET_ENABLE_OPENSSL
  tlsInfo = {};
  tlsHandshakeObserver = {};
  tlsHandshakeEventEmitted = false;
  tlsContextKeepAlive.reset();
  tlsHandshakeInFlight = false;
  tlsBuffersReleased = false;
#endif
  fileSend = {};
  // A connection may close in the middle of a file transfer (peer gone): its next user must not look busy sending it.
  fileSendActive = false;

  // Reset protocol handler (e.g., WebSocket, HTTP/2)
  protocolHandler.reset();
  protocol = ProtocolType::Http11;
}

bool ConnectionState::encryptsOutputInUserSpace() const noexcept {
#ifdef AERONET_ENABLE_OPENSSL
  const auto* tlsTr = transport.get<TlsTransport>();
  return tlsTr != nullptr && !tlsTr->isKtlsSendEnabled();
#else
  return false;
#endif
}

bool ConnectionState::needsCork([[maybe_unused]] std::size_t nbBytes, bool severalParts) const noexcept {
  if (!corkable) {
    return false;
  }
  if (severalParts) {
    return true;
  }
  // Otherwise a single write (plain socket or kTLS: one gather write, the kernel building the TLS records), unless
  // OpenSSL encrypts more than one record.
#ifdef AERONET_ENABLE_OPENSSL
  return nbBytes > TlsTransport::kMaxRecordPlainSize && encryptsOutputInUserSpace();
#else
  return false;
#endif
}

bool ConnectionState::flushNeedsCork() const noexcept {
  if (!corkable) {
    return false;
  }
  const bool hasHttp1Output = !outQueue.empty();
  const std::size_t handlerBytes = protocolHandler != nullptr ? protocolHandler->pendingOutputSize() : 0;
  // Written apart: the file being sent from the queued output behind it, the queued output from the files of its
  // responses (it is gathered up to the head of the first one), and the protocol handler output from the HTTP/1 output
  // ahead of it (its 101 Switching Protocols response).
  const bool severalParts = (hasHttp1Output && (isSendingFile() || handlerBytes != 0)) ||
                            std::ranges::any_of(outQueue.entries(), &HttpMessageData::hasFilePayload);
  std::size_t nbBytes = bufferedOutputBytes() + handlerBytes;
  if (isSendingFile()) {
    nbBytes += fileSend.filePayload.length + tunnelOrFileBuffer.size();
  }
  return needsCork(nbBytes, severalParts);
}

bool ConnectionState::attachFilePayload(FilePayload filePayload) {
  assert(!fileSendActive && "Cannot attach file payload while a previous file send is still active");
  fileSend = {.filePayload = std::move(filePayload), .loadProgress = {}};
  fileSendActive = fileSend.filePayload.length > 0;
  // Don't enable writable interest here - let flushFilePayload do it when it actually blocks.
  // Enabling it prematurely (when the socket is already writable) causes us to miss the edge
  // in edge-triggered epoll mode.
  return fileSendActive;
}

void ConnectionState::reclaimMemoryFromOversizedBuffers() {
  // Reclaim memory from oversized buffers between keep-alive requests.
  // These buffers grow via ensureAvailableCapacityExponential during I/O but never shrink
  // on their own - capacity is retained across requests on long-lived connections.
  // shrink_to_fit halves capacity when utilization is < 25%, avoiding aggressive reallocation
  // of live data while progressively reclaiming unused memory.

  // bodyAndTrailersBuffer: grows to accommodate decompressed request bodies (up to maxBodyBytes).
  // Safe to clear - body data has been consumed by the handler - unless it holds the chunks of a request body received
  // so far, which are decoded only once.
  // inBuffer: grows during transportRead to hold pipelined/accumulated request data.
  // Cannot clear - may contain a partial next request. shrink_to_fit alone is safe.
  // Both hold the request body (and the inBuffer the request head of a waiting body) of a running async handler, or of
  // an abandoned one whose deferred work still runs: they must not move then.
  // The inBuffer also holds the CONNECT request whose tunnel is pending, answered (and logged) from its views once the
  // resolution of its target and the connection to it complete: it must not move either.
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  const bool shrinkAndClearBodyTrailersAndInBufferBuffers =
      !asyncState || (!asyncState->active && !asyncState->task.coroutine.valid());
#else
  constexpr bool shrinkAndClearBodyTrailersAndInBufferBuffers = true;
#endif

  if (shrinkAndClearBodyTrailersAndInBufferBuffers) {
    if (!isDecodingChunkedBody()) {
      bodyAndTrailersBuffer.shrink_to_fit();
      bodyAndTrailersBuffer.clear();
    }
    if (!tunnelPending) {
      inBuffer.shrink_to_fit();
    }
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    // headBuffer: its capacity is kept across the requests of the connection, and bounded by maxHeaderBytes.
    if (asyncState) {
      asyncState->headBuffer.shrink_to_fit();
    }
#endif
  }

  // outQueue: released once empty, as the common case does not use it.
  outQueue.shrink_to_fit();
#ifdef AERONET_LINUX
  // zerocopyBuffers: holds one entry per written buffer still read by the kernel. An output written in part needs the
  // room kept for it (see retainZerocopySentFront(), and IProtocolHandler::getZerocopyOutput()).
  if (!hasZerocopySendsInFlight()) {
    zerocopyBuffers.shrink_to_fit();
  }
#endif
}

#ifdef AERONET_LINUX
ZerocopyCompletions ConnectionState::pollZerocopyCompletions(internal::SharedBuffers& sharedBuffers) noexcept {
  PlainTransport* plain = transport.get<PlainTransport>();
  if (plain == nullptr || !plain->zerocopy().pendingCompletions()) {
    return {};
  }
  const ZerocopyCompletions completions = plain->pollZerocopyCompletions();
  if (completions.nbCopiedSends != 0 && zerocopyStopOnCopy) {
    // The kernel copies the data of this connection anyway (local peer, device without scatter-gather): MSG_ZEROCOPY
    // would only add the cost of pinning the pages and of the notifications.
    zerocopyEnabled = false;
  }
  zerocopyBuffers.releaseCompleted(plain->zerocopy(), [&sharedBuffers](HttpMessageData&& output) noexcept {
    sharedBuffers.recycle(std::move(output));
  });
  if (!plain->zerocopy().pendingCompletions()) {
    outQueueFrontZerocopySent = false;
    zerocopyStallCheckAckedBytes = kNoZerocopyStallCheck;
  }
  return completions;
}

void ConnectionState::retainZerocopyBuffer(HttpMessageData data) {
  const PlainTransport* plain = transport.get<PlainTransport>();
  assert(plain != nullptr);
  zerocopyBuffers.retain(std::move(data), plain->zerocopy().nextSeq());
}

void ConnectionState::retainZerocopySentFront() {
  if (outQueueFrontZerocopySent) {
    outQueueFrontZerocopySent = false;
    retainZerocopyBuffer(outQueue.pop());
  }
}
#endif

void ConnectionState::popWrittenOutput() {
  HttpMessageData entry = outQueue.pop();
  if (FilePayload* pFilePayload = entry.getIfFilePayload()) {
    // Its response head written, the file is sent next (gathered last, see gatherOutput()).
    attachFilePayload(std::move(*pFilePayload));
  }
#ifdef AERONET_LINUX
  if (outQueueFrontZerocopySent) {
    outQueueFrontZerocopySent = false;
    retainZerocopyBuffer(std::move(entry));
  }
#endif
}

ConnectionState::GatheredOutput ConnectionState::gatherOutput(StringViewBuffer& buffers, std::size_t maxBuffers) const {
  assert(!isSendingFile() && maxBuffers >= 2);

  buffers.clear();

  GatheredOutput gathered{0, 0, 0};
  for (const HttpMessageData& entry : outQueue.entries()) {
    if (buffers.size() + 2 > maxBuffers) {
      break;
    }
    for (const std::string_view buffer : {entry.firstBuffer(), entry.secondBuffer()}) {
      if (!buffer.empty()) {
        buffers.push_back(buffer);
      }
    }
    gathered.size += entry.remainingSize();
    gathered.retainedSize += entry.retainedSize();
    ++gathered.nbMessages;
    if (entry.hasFilePayload()) {
      // Its file is sent before what follows it.
      break;
    }
  }
  return gathered;
}

void ConnectionState::outputWritten(std::size_t written, bool zerocopySent) {
  outQueueFrontZerocopySent = outQueueFrontZerocopySent || zerocopySent;
  for (;;) {
    const std::size_t entrySize = outQueue.front().remainingSize();
    if (written < entrySize) {
      outQueue.frontWritten(written);
      return;
    }
    written -= entrySize;
    popWrittenOutput();
    if (written == 0) {
      return;
    }
    // The next entry, gathered in the same write: not behind a file.
    assert(!isSendingFile());
    outQueueFrontZerocopySent = zerocopySent;
  }
}

void ConnectionState::clearBuffers() {
#ifdef AERONET_LINUX
  retainZerocopySentFront();
#endif
  outQueue.clear();
  // The file to send before outQueue as well: a drain close would wait for it otherwise.
  fileSendActive = false;
  if (protocolHandler != nullptr) {
    protocolHandler->discardPendingOutput();
  }
  tunnelOrFileBuffer.clear();
  requestDrainAndClose();
}

bool ConnectionState::stopReadingIfOutputBlocked() {
  // A blocked output is also a signal to stop the readable-event loop: the requests read meanwhile would only pile up
  // while the peer does not read the responses, and the end of the input would be read before they are written. HTTP/2
  // reads on up to its output high-water mark (see outputBlocksInput()). No read event reports the input already in the
  // input buffer or in the records read ahead by the TLS transport: it is resumed once the output drained (see
  // internal::ConnectionIo::resumeInputIfOutputDrained()), like the input left in the socket (see
  // SingleHttpServer::handleReadableClient()).
  const bool outputBlocked = outputBlocksInput();
  inputBlockedByOutput = outputBlocked && (!inBuffer.empty() || transport.hasPendingReadData());
  return isAnyCloseRequested() || outputBlocked;
}

}  // namespace aeronet
