#include "aeronet/internal/connection-io.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/event.hpp"
#include "aeronet/file-loader.hpp"  // IWYU pragma: keep (destruction of ServerContext::fileLoader)
#include "aeronet/file-payload.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/internal/reserve-exponential.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/log-escape.hpp"
#include "aeronet/log.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/tcp-cork-guard.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"
#include "aeronet/vector.hpp"
#include "aeronet/zerocopy-output.hpp"
#include "aeronet/zerocopy.hpp"
#include "tunnel-manager.hpp"

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/tls-transport.hpp"
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/async-handler-state.hpp"
#include "aeronet/internal/http1-pipeline.hpp"
#endif

namespace aeronet::internal {

namespace {

// Maximum number of buffers gathered in a write of the HTTP/1 output (up to 2 per message: its head and its payload).
constexpr std::size_t kMaxGatheredBuffers = 64;
static_assert(kMaxGatheredBuffers <= ZeroCopyState::kMaxBuffers);

// The events of a connection watched besides its writability: not its input while the tunnel of its HTTP/1.1 CONNECT
// request is pending, nothing being read until it is established (see TunnelManager::setHttp1TunnelPending()), nor
// while it is not read (see ConnectionIo::unwatchInput()), nor its end once read, which a level-triggered poller
// (Windows) would report at each poll.
constexpr EventBmp ReadInterest(const ConnectionState& state) noexcept {
  if (state.eofReceived || state.isInputUnwatched()) {
    return EventEt;
  }
  return (state.tunnelPending ? 0U : EventIn) | EventRdHup | EventEt;
}

#ifdef AERONET_ENABLE_WEBSOCKET
// Tells the WebSocket handler of a connection being closed that its transport closes: its application gets onClose
// with AbnormalClosure, unless the connection already ended (closing handshake, failure). Its callback may throw: the
// connection closes anyway, possibly while the server stops.
void NotifyWebSocketTransportClosing(IProtocolHandler& handler, NativeHandle fd) {
  try {
    handler.onTransportClosing();
  } catch (const std::exception& ex) {
    log::error("Exception in the WebSocket onClose callback of fd # {}: {}", fd, LogEscaped(ex.what()));
  } catch (...) {
    log::error("Unknown exception in the WebSocket onClose callback of fd # {}", fd);
  }
}
#endif

// Fairness budget of a flush, for the output that no write of the application bounds: the bytes of files, and those
// that a protocol handler reads from its files as its output is written. A client reading as fast as they are sent
// would otherwise hold the event loop until the end of its files. Large enough for the cost of the additional event
// loop iterations to be negligible.
constexpr std::size_t kMaxBytesPerFlush = 1UL << 20U;

// Several buffers of at most this size together are copied to be written as a single one: cheaper than a gather write.
constexpr std::size_t kMaxCopiedWriteSize = 4096;

// The largest file read into the buffer of the head of its response (see HttpServerConfig::inlineFileThresholdBytes).
// Encrypted in user space, a file is read anyway: with its head, it takes fewer system calls.
std::size_t InlineFileThreshold(const HttpServerConfig& config, const ConnectionState& state) noexcept {
  static constexpr std::size_t kMinUserSpaceTlsThreshold = 64UL << 10U;
  const std::size_t threshold = config.inlineFileThresholdBytes;
  return threshold < kMinUserSpaceTlsThreshold && threshold != 0 && state.encryptsOutputInUserSpace()
             ? kMinUserSpaceTlsThreshold
             : threshold;
}

// Copies the concatenation of 'buffers' to 'out', without its first 'nbSkipped' bytes. Returns the end of the copy.
char* CopyBuffers(std::span<const std::string_view> buffers, std::size_t nbSkipped, char* out) {
  for (const std::string_view buffer : buffers) {
    const std::size_t nbBytes = std::min(nbSkipped, buffer.size());
    nbSkipped -= nbBytes;
    out = Append(buffer.substr(nbBytes), out);
  }
  return out;
}

// A single buffer is written directly, without setting up a gather write.
TransportResult WriteBuffers(ConnectionState& state, std::span<const std::string_view> buffers,
                             bool sendfileFollows = false) {
  if (sendfileFollows) {
    return state.transport.get<PlainTransport>()->writeBeforeMore(buffers);
  }
  return buffers.size() == 1 ? state.transportWrite(buffers.front()) : state.transportWrite(buffers);
}

}  // namespace

// ============================================================================
// Output
// ============================================================================

TransportResult ConnectionIo::writeMessage(ConnectionIt cnxIt, const HttpMessageData& data, bool sendfileFollows,
                                           bool& zerocopySent) {
  const std::string_view buffers[]{data.firstBuffer(), data.secondBuffer()};
  // Most messages are a single buffer, their body being stored after their head.
  const std::size_t nbBuffers = buffers[1].empty() ? 1 : 2;
  return writeMessages(cnxIt, std::span<const std::string_view>(buffers, nbBuffers),
                       {data.remainingSize(), data.retainedSize(), 1}, sendfileFollows, zerocopySent);
}

TransportResult ConnectionIo::writeMessages(ConnectionIt cnxIt, std::span<const std::string_view> buffers,
                                            [[maybe_unused]] const ConnectionState::GatheredOutput& output,
                                            bool sendfileFollows, [[maybe_unused]] bool& zerocopySent) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
#ifdef AERONET_LINUX
  const HttpServerConfig& config = ctx.config;
  if (state.zerocopyEnabled && output.size >= config.zerocopyMinBytes && ctx.connections.now >= _zerocopy.retryTime) {
    // A buffer written with MSG_ZEROCOPY is retained until the completion of its sends. The retained buffers of a
    // connection are bounded by maxZerocopyPendingBytes, each counting for at least zerocopyMinBytes, a single larger
    // write being allowed while less than that is retained.
    if (!state.zerocopyBuffers.canRetain(output.nbMessages, output.retainedSize, config.zerocopyMinBytes,
                                         config.maxZerocopyPendingBytes)) {
      ++ctx.stats.zerocopyRetainLimitFallbacks;
    } else {
      PlainTransport* plain = state.transport.get<PlainTransport>();
      assert(plain != nullptr);

      // Written, the buffers must be kept: retained, or queued for the rest of a partial write (see queueUnwritten()),
      // then taken over if the connection is reset (see releaseConnection()).
      state.zerocopyBuffers.ensureRoomFor(output.nbMessages);
      if (state.protocolHandler == nullptr) {
        state.outQueue.ensureRoomWhenEmpty();
      }

      ReserveExponential(_zerocopy.resetBuffers, _zerocopy.resetBuffers.size() + ctx.connections.size());

      const std::uint32_t firstSeq = plain->zerocopy().nextSeq();
      const auto [bytesSent, status] = plain->writeZerocopy(buffers);
      if (bytesSent != 0) {
        zerocopySent = true;
        ctx.stats.zerocopySends += plain->zerocopy().nextSeq() - firstSeq;
        ctx.stats.zerocopyBytes += bytesSent;
        // Watched until their completion, even when keep-alive does not apply (see
        // ConnectionMaintenance::watchZerocopySends()).
        ctx.maintenance.armDeadlineIfUnset(state, cnxIt->fd(), ctx.connections.now + config.keepAliveTimeout);
      }
      switch (status) {
        case ZerocopySendStatus::Sent:
          return {bytesSent, TransportHint::None};
        case ZerocopySendStatus::WouldBlock:
          return {bytesSent, TransportHint::WriteReady};
        case ZerocopySendStatus::Error:
          return {0, TransportHint::Error};
        case ZerocopySendStatus::NoBufferSpace:
          // Locked memory (RLIMIT_MEMLOCK, for the whole user) or socket option memory (net.core.optmem_max) exhausted:
          // copy for a while instead of failing each zerocopy send.
          ++ctx.stats.zerocopyNoBufferSpaceFallbacks;
          _zerocopy.retryTime = ctx.connections.now + kZerocopyNoBufferSpaceBackoff;
          if (!_zerocopy.noBufferSpaceLogged) {
            _zerocopy.noBufferSpaceLogged = true;
            log::warn(
                "MSG_ZEROCOPY send failed with ENOBUFS (RLIMIT_MEMLOCK or net.core.optmem_max too low?): copying for "
                "{} ms, or until other sends complete",
                std::chrono::duration_cast<std::chrono::milliseconds>(kZerocopyNoBufferSpaceBackoff).count());
          }
          break;
        default:
          // Interrupted, or not supported: copy instead.
          break;
      }
      if (bytesSent != 0) {
        return {bytesSent, TransportHint::None};  // the next write copies the rest
      }
    }
  }
#endif
  return WriteBuffers(state, buffers, sendfileFollows);
}

#ifdef AERONET_LINUX
bool ConnectionIo::writeHandlerOutputWithZerocopy(ConnectionIt cnxIt, TransportResult& result) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  IProtocolHandler& handler = *state.protocolHandler;
  const std::size_t minBytes = ctx.config.zerocopyMinBytes;
  if (handler.pendingOutputSize() < minBytes || ctx.connections.now < _zerocopy.retryTime) {
    return false;
  }
  StringViewBuffer& fragments = ctx.sharedBuffers.sv;
  RawChars copies;
  // The copies are retained too, counting for 'minBytes'.
  const std::size_t room = state.zerocopyBuffers.room(minBytes, ctx.config.maxZerocopyPendingBytes);
  const ZerocopyOutput output = handler.getZerocopyOutput(fragments, copies, minBytes, room - std::min(room, minBytes));
  if (output.size == 0) {
    return false;
  }

  bool zerocopySent = false;
  if (output.nbPayloads == 0) {
    result = WriteBuffers(state, fragments);
  } else {
    result = writeMessages(cnxIt, fragments, {output.size, output.retainedSize + copies.size(), output.nbPayloads + 1U},
                           false, zerocopySent);
  }
  if (!zerocopySent) {
    if (result.bytesProcessed != 0) {
      handler.onOutputWritten(result.bytesProcessed);
    }
    return true;
  }
  state.retainZerocopyBuffer(HttpMessageData(std::move(copies)));
  handler.onZerocopyOutputWritten(result.bytesProcessed);
  return true;
}

ZerocopyCompletions ConnectionIo::pollZerocopyCompletions(ConnectionState& state) {
  const ZerocopyCompletions completions = state.pollZerocopyCompletions(_pCtx->sharedBuffers);
  if (completions.nbSends != 0) {
    // Memory for other sends was given back.
    _zerocopy.retryTime = {};
  }
  _pCtx->stats.zerocopyCompletedSends += completions.nbSends;
  _pCtx->stats.zerocopyCopiedSends += completions.nbCopiedSends;
  return completions;
}

void ConnectionIo::releaseResetZerocopyBuffers(std::chrono::steady_clock::time_point now) {
  auto& buffers = _zerocopy.resetBuffers;
  const auto firstKept = std::ranges::find_if(
      buffers, [now](const ZerocopyRuntime::ResetBuffers& reset) { return now < reset.releaseTime; });
  buffers.erase(buffers.begin(), firstKept);
}

void ConnectionIo::waitForResetZerocopyBuffers() {
  if (!_zerocopy.resetBuffers.empty()) {
    std::this_thread::sleep_until(_zerocopy.resetBuffers.back().releaseTime);
    _zerocopy.resetBuffers.clear();
  }
}
#endif

void ConnectionIo::lendRequest(ConnectionState& state) {
  if (state.pRequest == nullptr) {
    ServerContext& ctx = *_pCtx;
    state.pRequest = _requests.acquire(kMaxRecycledRequests);
    state.request().init(ctx.config, ctx.compressionState, &ctx.sharedBuffers.response, state);
  }
}

void ConnectionIo::releaseRequest(ConnectionState& state) noexcept {
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  if (state.isRequestUsedByAsyncHandler()) {
    return;
  }
#endif
  state.request().reset();
  _requests.recycle(std::move(state.pRequest), kMaxRecycledRequests);
}

void ConnectionIo::recycle(RawChars buffer) noexcept {
  RawChars& recycled = _pCtx->sharedBuffers.response;
  if (recycled.capacity() < buffer.capacity() && buffer.capacity() <= ConnectionState::kMaxIdleBufferCapacity) {
    recycled.swap(buffer);
  }
}

bool ConnectionIo::queueOutput(ConnectionState& state, HttpMessageData& data) {
  const bool copied = state.queueOutput(std::move(data));
  if (copied) {
    // NOLINTNEXTLINE(bugprone-use-after-move): its buffer is left to it
    recycle(data.releaseBuffer());
  }
  return copied;
}

void ConnectionIo::queueData(ConnectionIt cnxIt, HttpMessageData httpResponseData) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  if (state.isAnyCloseRequested()) {
    return;
  }

  FilePayload* pFilePayload = httpResponseData.getIfFilePayload();
  // A small file is read after the head of its response, written with it at once (see
  // HttpServerConfig::inlineFileThresholdBytes). Its bytes then count in the output of the connection: it stays a file
  // if they could take that output over maxOutboundBufferBytes, the server not reading files into memory beyond it. The
  // file of a HEAD response has no bytes: it is only closed.
  if (pFilePayload != nullptr && pFilePayload->length <= InlineFileThreshold(ctx.config, state) &&
      state.bufferedOutputBytes() + httpResponseData.remainingSize() + pFilePayload->length <=
          ctx.config.maxOutboundBufferBytes) {
    const auto inlining = httpResponseData.inlineFilePayload(ctx.mayReadFile(*pFilePayload));
    if (inlining == HttpMessageData::FileInlining::Incomplete) [[unlikely]] {
      // As for a file failing while sent: the connection is closed after the bytes read, which the client reads as an
      // incomplete body (RFC 9112 §8).
      log::warn("File shorter than its response, closing connection fd # {}", cnxIt->fd());
      state.requestDrainAndClose();
    }
    // A file to read from the disk is sent as a larger one, once loaded (see ServerContext::loadedFileBytes()).
    pFilePayload = httpResponseData.getIfFilePayload();
  }
  const std::uint64_t extraQueuedBytes = pFilePayload != nullptr ? pFilePayload->length : 0;

  const auto bufferedSz = httpResponseData.remainingSize();

  // The response to a request followed by others in the input is written with theirs (see batchOutputOf()), unless it
  // has a file or would make the batch too large: the batch is then written along with it.
  if (&state == _pOutputBatch && pFilePayload == nullptr && !state.waitingWritable && !state.isSendingFile() &&
      state.bufferedOutputBytes() + bufferedSz <= kMaxBatchedOutputBytes) {
    (void)queueOutput(state, httpResponseData);
    ctx.stats.totalBytesQueued += static_cast<uint64_t>(bufferedSz);
    return;
  }

  if (state.hasPendingOutputOrFile()) {
    // Previous output is queued: the output batched for the requests served before this one, or output waiting for the
    // socket to become writable. Queue this data (its file payload included) after it.
    const bool merged = queueOutput(state, httpResponseData);
    ctx.stats.totalBytesQueued += static_cast<uint64_t>(bufferedSz + extraQueuedBytes);
    // The batched output is written first, with this data. While the socket is full (its writable event awaited), small
    // data merged into the waiting output leaves the write to that event: retrying it would most often fail, for each
    // event of a stream. A new queued entry (at most every OutputQueue::kMaxMergedSize bytes) retries it, so that a
    // handler writing a long response without returning to the event loop keeps it flowing out as the peer reads.
    if (!merged || !state.waitingWritable) {
      flushOutbound(cnxIt);
    }
    ctx.stats.maxConnectionOutboundBuffer.updateMax(state.bufferedOutputBytes());
    return;
  }

  // The writes of the response are coalesced into fewer TCP segments. A plain socket holds the end of its head for its
  // file, without TCP_CORK (see PlainTransport::writeBeforeMore()): an empty file would leave it held.
  const bool isPlain = state.transport.isPlain();
  const bool sendfileFollows = isPlain && extraQueuedBytes != 0;
  // TLS corks the socket (several records, or its head then its file): the guard uncorks on scope exit, flushing any
  // accumulated data.
  const TcpCorkGuard corkGuard(state.needsCork(bufferedSz, pFilePayload != nullptr && !isPlain) ? cnxIt->fd()
                                                                                                : kInvalidHandle);

  // Plain TCP path: try immediate write optimization
  bool zerocopySent = false;
  const auto [written, want] = writeMessage(cnxIt, httpResponseData, sendfileFollows, zerocopySent);
  if (want == TransportHint::Error) {
    // A failed write sent nothing with MSG_ZEROCOPY: the data can be released.
    state.requestDrainAndClose();
    return;
  }
  ctx.stats.totalBytesQueued += static_cast<uint64_t>(bufferedSz + extraQueuedBytes);
  ctx.stats.totalBytesWrittenImmediate += static_cast<uint64_t>(written);
  if (written == bufferedSz) {
    // The head of its response written, the file is sent.
    const bool sendFile = pFilePayload != nullptr && state.attachFilePayload(std::move(*pFilePayload));
    if (!zerocopySent) {
      recycle(httpResponseData.releaseBuffer());
    }
#ifdef AERONET_LINUX
    else {
      state.retainZerocopyBuffer(std::move(httpResponseData));
    }
#endif
    if (sendFile) {
      std::size_t budget = kMaxBytesPerFlush;
      flushFilePayload(cnxIt, budget);
    }
    return;
  }
  // Partial write: the rest of the response, its file included, waits for the socket.
  httpResponseData.addOffset(static_cast<std::size_t>(written));
  queueUnwritten(cnxIt, std::move(httpResponseData), zerocopySent);
}

void ConnectionIo::queueData(ConnectionIt cnxIt, std::span<const std::string_view> buffers) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  assert(!state.isAnyCloseRequested());
  std::size_t size = 0;
  for (const std::string_view buffer : buffers) {
    size += buffer.size();
  }

  if (state.hasPendingOutputOrFile()) {
    RawChars data(size);
    data.setEnd(CopyBuffers(buffers, 0, data.data()));
    queueData(cnxIt, HttpMessageData(std::move(data)));
    return;
  }

  const TcpCorkGuard corkGuard(state.needsCork(size, false) ? cnxIt->fd() : kInvalidHandle);
  TransportResult result;
  if (buffers.size() != 1 && size <= kMaxCopiedWriteSize) {
    char copy[kMaxCopiedWriteSize];
    result = state.transportWrite(std::string_view(copy, CopyBuffers(buffers, 0, copy)));
  } else {
    result = WriteBuffers(state, buffers);
  }
  const auto [written, want] = result;
  if (want == TransportHint::Error) {
    state.requestDrainAndClose();
    return;
  }
  ctx.stats.totalBytesQueued += static_cast<uint64_t>(size);
  ctx.stats.totalBytesWrittenImmediate += static_cast<uint64_t>(written);
  if (written != size) {
    RawChars unwritten(size - written);
    unwritten.setEnd(CopyBuffers(buffers, written, unwritten.data()));
    queueUnwritten(cnxIt, HttpMessageData(std::move(unwritten)), false);
  }
}

void ConnectionIo::queueUnwritten(ConnectionIt cnxIt, HttpMessageData data, bool zerocopySent) {
  ConnectionState& state = _pCtx->connections.connectionState(cnxIt);
  assert(state.outQueue.empty() && !state.outQueueFrontZerocopySent);
  (void)state.queueOutput(std::move(data));
  state.outQueueFrontZerocopySent = zerocopySent;

  _pCtx->stats.maxConnectionOutboundBuffer.updateMax(state.bufferedOutputBytes());
  if (!state.waitingWritable) {
    enableWritableInterest(cnxIt);
  }

  // Try flushing it immediately (its file once it is written).
  flushOutbound(cnxIt);
}

std::size_t ConnectionIo::writeOutput(ConnectionIt cnxIt, TransportHint& want) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  bool zerocopySent = false;
  TransportResult result;
  if (state.outQueue.size() == 1) {
    result = writeMessage(cnxIt, state.outQueue.front(), false, zerocopySent);
  } else {
    StringViewBuffer& buffers = ctx.sharedBuffers.sv;
    const ConnectionState::GatheredOutput output = state.gatherOutput(buffers, kMaxGatheredBuffers);
    result = writeMessages(cnxIt, buffers, output, false, zerocopySent);
  }
  want = result.want;
  ctx.stats.totalBytesWrittenFlush += result.bytesProcessed;
  if (want == TransportHint::Error) {
    log::error("send/transportWrite failed fd # {} err={}", cnxIt->fd(), LastSystemError());
    // Drops the output (its first entry being retained if previous zerocopy sends may still read it, the socket staying
    // open until they complete) and closes.
    state.clearBuffers();
  } else if (result.bytesProcessed != 0) {
    state.outputWritten(result.bytesProcessed, zerocopySent);
  }
  return result.bytesProcessed;
}

bool ConnectionIo::flushOutbound(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  ++ctx.stats.flushCycles;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);

  const NativeHandle fd = cnxIt->fd();

  // Cork the socket to coalesce the writes of the flush into fewer TCP segments.
  TcpCorkGuard corkGuard(state.flushNeedsCork() ? fd : kInvalidHandle);

  // The HTTP/1 output, in order: the file being sent (if any), then the queued entries (each file being sent after the
  // head of its response).
  const uint64_t bytesWrittenBefore = ctx.stats.totalBytesWrittenFlush.load();
  std::size_t budget = kMaxBytesPerFlush;
  for (;;) {
    if (state.isSendingFile()) {
      flushFilePayload(cnxIt, budget);
      if (state.isSendingFile()) {
        break;
      }
    }
    if (state.outQueue.empty()) {
      break;
    }
    TransportHint want = TransportHint::None;
    const std::size_t written = writeOutput(cnxIt, want);
    if (want == TransportHint::Error) {
      break;
    }
    assert(want != TransportHint::WriteReady || !state.outQueue.empty());
    if (!state.isSendingFile() && (written == 0 || want != TransportHint::None)) {
      // The socket is not writable (anymore). Wait for the writable event (enabled below) instead of retrying, which
      // would block the whole event loop for as long as the peer does not read.
      break;
    }
  }
  bool httpOutputWritten = ctx.stats.totalBytesWrittenFlush.load() != bytesWrittenBefore;
  if (state.protocolHandler != nullptr && state.outQueue.empty()) {
    // The output of the protocol handler follows the HTTP/1 one (its 101 Switching Protocols response).
    StringViewBuffer& fragments = ctx.sharedBuffers.sv;
    // The output that it already holds is written as far as the socket takes it: a streaming handler makes room for its
    // next bytes this way.
    budget = std::max(budget, state.protocolHandler->pendingOutputSize());
    while (state.protocolHandler->hasPendingOutput()) {
      TransportResult result;
#ifdef AERONET_LINUX
      const bool isWritten = state.zerocopyEnabled && writeHandlerOutputWithZerocopy(cnxIt, result);
#else
      static constexpr bool isWritten = false;
#endif
      if (!isWritten) {
        const bool hasFileRegion = state.protocolHandler->getPendingOutputFragments(fragments);
        if (hasFileRegion && state.corkable) {
          // The header of the DATA frame of a file, its payload and the next frame are written apart.
          corkGuard.cork(fd);
        }

        result = fragments.empty() ? state.protocolHandler->sendFileRegion() : state.transportWrite(fragments);
        if (result.bytesProcessed != 0) {
          state.protocolHandler->onOutputWritten(result.bytesProcessed);
        }
      }
      const auto [written, want] = result;
      ctx.stats.totalBytesWrittenFlush += written;
      // Not the output of a WebSocket: its idle timeout watches the messages of the peer.
      httpOutputWritten |= written != 0 && state.protocol != ProtocolType::WebSocket;
      if (want == TransportHint::Error) [[unlikely]] {
        const auto savedErr = LastSystemError();
        log::error("{} failed fd # {} err={}", fragments.empty() ? "sendfile" : "gather transportWrite", fd, savedErr);
        state.protocolHandler->discardPendingOutput();
        // The output may stop in the middle of a frame, on a socket that still works after a failed read of a file:
        // what the handler sends until the connection closes would be read as the rest of this frame.
        if (!ShutdownWrite(fd)) {
          log::debug("shutdown of the write side failed for fd # {} err={}", fd, LastSystemError());
        }
        state.requestDrainAndClose();
        break;
      }
      if (want != TransportHint::None || written == 0) {
        assert(want != TransportHint::WriteReady || state.protocolHandler->hasPendingOutput());
        break;
      }
      budget -= std::min(budget, written);
      if (budget == 0 && state.protocolHandler->hasPendingOutput()) {
        deferOutput(fd, state);
        break;
      }
    }
  }

  // The client reads its responses: the connection is active, even if its writes are only retried by the maintenance
  // sweeps (a slow but steady reader may cause no writable event). The time of the iteration may be older than the last
  // activity: the idle window restarts from the end of a slow handler, before the sweep of the same iteration retries
  // the writes.
  if (httpOutputWritten) {
    state.lastActivity = std::max(state.lastActivity, ctx.connections.now);
  }

  const bool hasPendingOutput = state.hasPendingOutput();
  const bool outputDrained =
      !hasPendingOutput && !state.isSendingFile() && (!state.isTunneling() || state.tunnelOrFileBuffer.empty());

  bool interestUpdated = true;
  if (hasPendingOutput) {
    // A deferred output does not wait for the socket.
    interestUpdated = state.outputDeferred || state.waitingWritable || enableWritableInterest(cnxIt);
  } else if (outputDrained) {
    // Output is drained (any TransportHint::WriteReady left bytes unwritten, handled above): drop writable interest.
    interestUpdated = !state.waitingWritable || disableWritableInterest(cnxIt);
  }
  if (!interestUpdated || (outputDrained && state.isAnyCloseRequested())) {
#ifdef AERONET_ENABLE_HTTP2
    if (state.protocol == ProtocolType::Http2 && state.canCloseConnectionForDrain()) {
      // Closed by the next maintenance unless the caller does it: it may serve the target of a tunnel, whose end lets
      // the connection of its client close after a GOAWAY.
      ctx.maintenance.bringDeadlineForward(state, fd, ctx.connections.now);
    }
#endif
    return httpOutputWritten;
  }

  resumeInputIfOutputDrained(fd, state);
  return httpOutputWritten;
}

void ConnectionIo::flushServedOutput(ConnectionIt cnxIt) {
  if (!_pCtx->connections.connectionState(cnxIt).postponesServedOutput()) {
    flushOutbound(cnxIt);
  }
}

void ConnectionIo::resumeInputIfOutputDrained(NativeHandle fd, ConnectionState& state) {
  // Whatever drained the output (a writable event, a flush before reading, the maintenance retry of a missed writable
  // event), no read event reports the input left by its backpressure. HTTP/2 resumes it below its output high-water
  // mark (see ConnectionState::outputBlocksInput()): the output of its downloads may never be written entirely.
  if (state.inputBlockedByOutput && !state.outputBlocksInput()) {
    state.inputBlockedByOutput = false;
    if (!state.isAnyCloseRequested()) {
      deferInput(fd, state);
    }
  }
  // Same for the tunnel relays toward this connection, stopped by its output (see TunnelManager::relayInput()). Those
  // toward an HTTP/1.1 tunnel endpoint resume once its HTTP/1 output (the 200 response, and the responses before it)
  // and its tunnel buffer are written (see TunnelManager::handleWritable()). Those toward an HTTP/2 connection resume
  // below half of the limit that stopped them: the other streams of the connection could keep its output from ever
  // being empty.
  if (state.relayPausedByBacklog) [[unlikely]] {
    const bool drained = state.protocolHandler != nullptr
                             ? state.protocolHandler->pendingOutputSize() < _pCtx->config.maxOutboundBufferBytes / 2
                             : !state.hasPendingOutputOrFile() && state.tunnelOrFileBuffer.empty();
    if (drained) {
      assert(_pCtx->tunnels != nullptr);
      _pCtx->tunnels->resumeRelaysTowards(_pCtx->connections.iterator(fd));
    }
  }
}

bool ConnectionIo::flushUserSpaceTlsBuffer(ConnectionIt cnxIt) {
  ConnectionState& state = _pCtx->connections.connectionState(cnxIt);
  if (state.tunnelOrFileBuffer.empty()) {
    return false;
  }

  // Loop to drain the TLS buffer until it's empty or we would block (edge-triggered epoll requirement)
  for (;;) {
    const auto [written, want] = state.transportWrite(state.tunnelOrFileBuffer);

    if (want == TransportHint::Error) [[unlikely]] {
      // Drops the rest of the file (not read anymore) and the output queued behind it, and closes.
      state.clearBuffers();
      return true;
    }

    state.tunnelOrFileBuffer.erase_front(written);
    // Note: fileSend.offset and fileSend.remaining were already updated in transportFile when the data was read.
    // Do NOT update them again here or we'll double-count and prematurely mark the transfer complete.
    _pCtx->stats.totalBytesWrittenFlush += written;

    // If buffer is now empty, we're done
    if (state.tunnelOrFileBuffer.empty()) {
      if (state.fileSend.filePayload.length == 0) {
        state.fileSendActive = false;
      }
      return false;
    }

    // If we would block or transport needs write progress, enable writable interest and return
    if (want == TransportHint::WriteReady || written == 0) {
      if (!state.waitingWritable) {
        enableWritableInterest(cnxIt);
      }
      // Do NOT set fileSendActive = false here: tunnelOrFileBuffer is still non-empty.
      // Clearing active would cause flushOutbound to disable writable interest before the
      // remaining TLS bytes are actually written, producing truncated responses.
      return true;
    }

    // Otherwise, continue the loop to write more
  }
}

void ConnectionIo::flushFilePayload(ConnectionIt cnxIt, std::size_t& budget) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);

  // Only treat the send as fully complete when both the file is exhausted AND any
  // user-space TLS staging buffer has been drained.  Clearing tunnelOrFileBuffer here
  // while data is still pending would drop the last chunk of the response and produce
  // truncated bodies on macOS / any platform without kTLS.
  if (state.fileSend.filePayload.length == 0 && state.tunnelOrFileBuffer.empty()) {
    state.fileSendActive = false;
    return;
  }

  if (!state.transport.handshakeDone()) {
    return;
  }

  // With kTLS enabled, the kernel handles encryption for sendfile() directly.
  // Without kTLS, we must pread() into a buffer and SSL_write() (user-space TLS).
  const bool userSpaceTls = state.encryptsOutputInUserSpace();

  // Loop to drain file payload while we can make progress (edge-triggered epoll requires this)
  std::size_t nbLoadedBytes = 0;
  for (;;) {
    if (userSpaceTls && flushUserSpaceTlsBuffer(cnxIt)) {
      // Pending TLS bytes were not fully flushed (would block or error); return and wait for next writable event.
      return;
    }

    if (state.fileSend.filePayload.length == 0) {
      state.fileSendActive = false;
      state.tunnelOrFileBuffer.clear();
      return;
    }

    if (budget == 0) {
      deferOutput(cnxIt->fd(), state);
      return;
    }

    if (nbLoadedBytes == 0) {
      nbLoadedBytes =
          ctx.loadedFileBytes(state.fileSend.filePayload, state.fileSend.loadProgress, budget, cnxIt->fd(), 0);
      if (nbLoadedBytes == 0) {
        return;
      }
    }

    const auto res = state.transportFile(cnxIt->fd(), userSpaceTls, nbLoadedBytes);
    budget -= res.bytesDone;
    nbLoadedBytes -= res.bytesDone;
    switch (res.code) {
      case ConnectionState::FileResult::Code::Read:
        // Read case: data read from file into buffer; now try to write it immediately.
        if (userSpaceTls && flushUserSpaceTlsBuffer(cnxIt)) {
          // Attempt to flush immediately; if it blocks/fails, we'll resume on next writable.
          return;  // Would block, wait for next writable event
        }
        // Successfully flushed, continue loop to read more
        break;
      case ConnectionState::FileResult::Code::Sent:
        ctx.stats.totalBytesWrittenFlush += static_cast<std::uint64_t>(res.bytesDone);
#ifdef AERONET_ENABLE_OPENSSL
        if (!userSpaceTls) {
          ctx.tls.metrics().ktlsSendBytes += static_cast<std::uint64_t>(res.bytesDone);
        }
#endif
        // Continue loop to send more
        break;
      case ConnectionState::FileResult::Code::WouldBlock:
        if (!state.waitingWritable) {
          // The helper reports WouldBlock; enable writable interest so we can resume later.
          if (!enableWritableInterest(cnxIt)) {
            return;
          }

          // Edge-triggered epoll fix: immediately retry ONCE after enabling writable interest.
          // If the socket became writable between sendfile() returning EAGAIN and epoll_ctl(),
          // we would miss the edge. This immediate retry catches that case.
          const auto retryRes = state.transportFile(cnxIt->fd(), userSpaceTls, nbLoadedBytes);
          budget -= retryRes.bytesDone;
          nbLoadedBytes -= retryRes.bytesDone;
          if (retryRes.code == ConnectionState::FileResult::Code::Sent) {
            ctx.stats.totalBytesWrittenFlush += static_cast<std::uint64_t>(retryRes.bytesDone);
#ifdef AERONET_ENABLE_OPENSSL
            if (!userSpaceTls) {
              ctx.tls.metrics().ktlsSendBytes += static_cast<std::uint64_t>(retryRes.bytesDone);
            }
#endif
            // Socket was writable, continue the loop to send more
            break;
          }
        }
        // Would block, wait for next writable event
        return;
      default:
        assert(res.code == ConnectionState::FileResult::Code::Error);
        return;  // Error, stop
    }
  }
}

// ============================================================================
// Event loop interests
// ============================================================================

void ConnectionIo::registerAcceptedConnection() {
  const NativeHandle fd = std::exchange(_unregisteredFd, kInvalidHandle);
  if (fd == kInvalidHandle) {
    return;
  }
  ServerContext& ctx = *_pCtx;
  const auto cnxIt = ctx.connections.iterator(fd);
  const ConnectionState& state = ctx.connections.connectionState(cnxIt);
  const EventBmp writeInterest = state.waitingWritable ? EventOut : 0U;
  if (!ctx.eventLoop.add(EventLoop::EventFd{fd, ReadInterest(state) | writeInterest})) [[unlikely]] {
    closeConnectionNow(cnxIt);
    ctx.telemetry.counterAdd("aeronet.connections.errors.add_event_failed", 1UL);
  }
}

bool ConnectionIo::updateInterest(NativeHandle fd, EventBmp events) {
  return fd == _unregisteredFd || _pCtx->eventLoop.mod(EventLoop::EventFd{fd, events});
}

bool ConnectionIo::enableWritableInterest(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  assert(!state.waitingWritable);
  if (updateInterest(cnxIt->fd(), ReadInterest(state) | EventOut)) [[likely]] {
    state.waitingWritable = true;
    ++_nbWritableConnections;
    ++ctx.stats.deferredWriteEvents;
    // The output now waits for its client: the keep-alive deadline of the connection bounds the time it may wait
    // without progress (see ConnectionMaintenance::closeExpiredKeepAliveConnections()).
    return true;
  }
  // Cannot register for EPOLLOUT so buffered data will never be flushed.
  // Clear the write buffers so canCloseConnectionForDrain() can proceed;
  // without this, tunnel connections get stuck forever (exempt from keep-alive reaping).
  ++ctx.stats.epollModFailures;
  state.clearBuffers();
  return false;
}

bool ConnectionIo::disableWritableInterest(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  assert(state.waitingWritable);
  forgetWritableInterest(state);
  if (updateInterest(cnxIt->fd(), ReadInterest(state))) [[likely]] {
    return true;
  }
  ++ctx.stats.epollModFailures;
  state.clearBuffers();
  return false;
}

bool ConnectionIo::updateReadInterest(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  const ConnectionState& state = ctx.connections.connectionState(cnxIt);
  const EventBmp writeInterest = state.waitingWritable ? EventOut : 0U;
  if (updateInterest(cnxIt->fd(), ReadInterest(state) | writeInterest)) [[likely]] {
    return true;
  }
  ++ctx.stats.epollModFailures;
  return false;
}

#ifdef AERONET_WINDOWS
void ConnectionIo::unwatchInput(ConnectionIt cnxIt) {
  ConnectionState& state = _pCtx->connections.connectionState(cnxIt);
  if (!state.inputUnwatched) {
    state.inputUnwatched = true;
    updateReadInterest(cnxIt);
  }
}

void ConnectionIo::watchInput(ConnectionIt cnxIt) {
  ConnectionState& state = _pCtx->connections.connectionState(cnxIt);
  if (state.inputUnwatched) {
    state.inputUnwatched = false;
    if (!updateReadInterest(cnxIt)) [[unlikely]] {
      // Failure logged. Its input would not be reported: closed once its output is written.
      state.requestDrainAndClose();
    }
  }
}
#endif

// ============================================================================
// Input
// ============================================================================

void ConnectionIo::deferInput(NativeHandle fd, ConnectionState& state) {
  // No wakeup needed: the next poll does not wait while there are deferred inputs (see SingleHttpServer::eventLoop()).
  if (!state.inputDeferred && !state.outputDeferred) {
    _deferredFds.push_back(fd);
  }
  state.inputDeferred = true;
}

void ConnectionIo::deferOutput(NativeHandle fd, ConnectionState& state) {
  if (!state.inputDeferred && !state.outputDeferred) {
    _deferredFds.push_back(fd);
  }
  state.outputDeferred = true;
}

// ============================================================================
// Close
// ============================================================================

void ConnectionIo::closeAfterException(NativeHandle fd, std::string_view error) noexcept {
  log::error("Exception while serving fd # {}, closing its connection: {}", fd, LogEscaped(error));
  _pOutputBatch = nullptr;
  try {
    closeFailedConnection(fd);
  } catch (...) {
    log::error("Exception while closing fd # {}, left to its timeouts", fd);
  }
}

void ConnectionIo::closeFailedConnection(NativeHandle fd) {
  ServerContext& ctx = *_pCtx;
  auto cnxIt = ctx.connections.iterator(fd);
  if (!IsValid(ctx.connections, cnxIt)) {
    return;  // closed already, or not accepted yet
  }
  if (const ConnectionState& state = ctx.connections.connectionState(cnxIt); state.isTunneling()) {
    // The upstream of an HTTP/2 tunnel, or of a pending one, writes to the connection of its client, whose output may
    // be the interrupted one: the client connection closes, with its tunnels.
    const auto peerIt = ctx.connections.iterator(state.peerFd);
    assert(IsValid(ctx.connections, peerIt));
    bool servesClient = ctx.connections.connectionState(peerIt).tunnelPending;
#ifdef AERONET_ENABLE_HTTP2
    servesClient = servesClient || state.peerStreamId != 0;
#endif
    if (servesClient) {
      fd = state.peerFd;
      cnxIt = peerIt;
    }
  }
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  if (state.tunnelPending) {
    // No tunneled byte is lost: the responses to the requests before the CONNECT one are written first.
    ctx.tunnels->cancelHttp1Tunnel(cnxIt);
    cnxIt = ctx.connections.iterator(fd);  // the entries of the connection storage may have moved (Windows)
  }
  if (state.isTunneling()) {
    // Some tunneled bytes may be lost: this end closes at once, and its peer with it (see closeTunnelsOf()).
    closeConnectionNow(cnxIt);
  } else {
    state.requestDrainAndClose();
    if (state.protocolHandler == nullptr) {
      // The timeouts of the failed request must not close the connection before its output is written.
      ctx.maintenance.stopHeaderReadTimer(state);
      ctx.maintenance.endRequestTimers(state);
    }
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    if (AsyncHandlerState* pAsyncState = state.pAsyncHandlerState(); pAsyncState != nullptr) {
      Http1Pipeline::AbandonAsyncHandler(*pAsyncState);
    }
#endif
    try {
      if (state.protocolHandler != nullptr) {
        state.protocolHandler->onInputProcessingException();
        // What was processed of the input is unknown: none of it is processed again. The output may refer to it (a
        // WebSocket echo): the handler copies that part first.
        state.protocolHandler->releaseInput();
        state.inBuffer.clear();
      }
      flushOutbound(cnxIt);
    } catch (...) {
      log::error("Output of fd # {} dropped: its write threw too", fd);
      state.clearBuffers();
    }
    releaseServedInBuffer(state);
    if (state.canCloseConnectionForDrain()) {
      closeConnection(cnxIt);
    } else {
      // Bounds the wait for the rest of the output to be written. From now: a handler may have blocked since the start
      // of the event loop iteration, and a connection failing while its deadline expires would be checked again at
      // once.
      state.lastActivity = std::max(std::chrono::steady_clock::now(), ctx.connections.now);
      ctx.maintenance.armDeadlineIfUnset(state, fd, state.lastActivity + ctx.config.keepAliveTimeout);
    }
  }
  if (ctx.tunnels != nullptr) {
    ctx.tunnels->releaseUpstreamsOf(fd);
  }
}

void ConnectionIo::closeConnection(ConnectionIt cnxIt) {
  if (!startLingeringClose(cnxIt)) {
    closeConnectionNow(cnxIt);
  }
}

bool ConnectionIo::startLingeringClose(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  // A connection still waiting for writable events (a TLS read wanting to write) closes right away: a level-triggered
  // poller (Windows) would keep reporting it writable while it lingers. So does one without transport to read from (the
  // start of its TLS handshake threw).
  if (!state.canCloseConnectionForDrain() || state.waitingWritable || state.eofReceived || state.isTunneling() ||
      !state.transport || ctx.config.lingeringCloseTimeout.count() == 0) {
    return false;
  }
  const NativeHandle fd = cnxIt->fd();
  if (state.protocolHandler != nullptr) {
    // An HTTP/2 client sends frames while it reads (WINDOW_UPDATE, PING and SETTINGS acknowledgements), a WebSocket one
    // until its Close frame (not after a failure nor a closeTimeout): any of them arriving after the close would reset
    // the connection, the kernel dropping the end of the output it did not send yet. Its connection lingers, unless its
    // input ended or the deferred work of its streams still uses its handler (kept until it completes).
    if (state.protocolHandler->inputEnded()) {
      return false;
    }
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    if (state.protocolHandler->hasAsyncWorkInFlight()) {
      return false;
    }
#endif
  } else {
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    // The input buffer, reused to discard the input, holds the request that its handler or its deferred work may still
    // read: closed right away instead, the request being kept until the work completes.
    if (const AsyncHandlerState* pAsyncHandlerState = state.pAsyncHandlerState();
        pAsyncHandlerState != nullptr && pAsyncHandlerState->holdsInput()) {
      return false;
    }
#endif
    // Lingers on unread input: the request answered last starts the input buffer until it is entirely read, and the
    // socket may hold more (requests pipelined behind the response, the reading stopping with it). Without any, the
    // common case, nothing is to wait for. The receive queue is checked last, on drain closes only (a syscall).
    if (state.inBuffer.empty() && ReceiveQueueBytes(fd) <= 0) {
      return false;
    }
  }
#ifdef AERONET_ENABLE_OPENSSL
  // Its close_notify alert ends the TLS stream before the TCP one.
  if (TlsTransport* pTlsTransport = state.transport.get<TlsTransport>(); pTlsTransport != nullptr) {
    pTlsTransport->shutdown();
  }
#endif
  if (!ShutdownWrite(fd)) {
    log::debug("shutdown of the write side failed for fd # {} err={}, closing it", fd, LastSystemError());
    return false;
  }
  log::debug("fd # {} lingers before its close", fd);
  watchInput(cnxIt);  // read until its end
  ctx.maintenance.forgetConnectionMaintenance(state);
  if (state.protocolHandler != nullptr) {
    // Its protocol ends here: the tunnels of its HTTP/2 streams close, a WebSocket application gets its end, and its
    // handler, which reads no frame and writes none anymore, is released (its timers with it).
#ifdef AERONET_ENABLE_WEBSOCKET
    if (state.protocol == ProtocolType::WebSocket) {
      NotifyWebSocketTransportClosing(*state.protocolHandler, fd);
    }
#endif
    if (ctx.tunnels != nullptr) {
      ctx.tunnels->closeTunnelsOf(cnxIt);
    }
    state.protocolHandler.reset();
    state.protocol = ProtocolType::Http11;
  }
  state.closeMode = ConnectionState::CloseMode::Linger;
  state.inBuffer.clear();
  releaseServedInBuffer(state);
  // From now: a handler may have blocked since the start of the event loop iteration.
  state.lastActivity = std::chrono::steady_clock::now();
  ctx.maintenance.armDeadline(state, fd, state.lastActivity + ctx.config.lingeringCloseTimeout);
  ctx.telemetry.counterAdd("aeronet.connections.lingering_closes");
  return true;
}

CloseStatus ConnectionIo::discardLingeringInput(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  lendInBuffer(state);
  CloseStatus closeStatus = CloseStatus::Keep;
  std::size_t bytesRead = 0;
  while (true) {
    const auto [count, want] =
        state.transportRead(ctx.config, ctx.config.computeReadChunkSize(bytesRead, state.readSizeShift));
    state.inBuffer.clear();
    bytesRead += count;
    if (want != TransportHint::None) {
      // A failed read ends it, as a TLS transport wanting to write: its write side is shut down.
      if (want != TransportHint::ReadReady) {
        closeStatus = CloseStatus::Close;
      }
      break;
    }
    if (count == 0) {
      closeStatus = CloseStatus::Close;
      break;
    }
    if (ctx.config.fairnessBudgetExhausted(bytesRead)) {
      deferInput(cnxIt->fd(), state);
      break;
    }
  }
  releaseServedInBuffer(state);
  ctx.telemetry.counterAdd("aeronet.bytes.read", static_cast<uint64_t>(bytesRead));
  return closeStatus;
}

void ConnectionIo::closeConnectionNow(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  const auto cfd = cnxIt->fd();

  log::debug("closeConnection called for fd # {}", cfd);

  ctx.maintenance.forgetConnectionMaintenance(ctx.connections.connectionState(cnxIt));
  if (ctx.tunnels != nullptr) {
    ctx.tunnels->closeTunnelsOf(cnxIt);
    // Releasing the other ends of its tunnels may have moved the entries of the connection storage (Windows).
    cnxIt = ctx.connections.iterator(cfd);
  }
  releaseConnection(cnxIt);
}

void ConnectionIo::releaseConnection(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  const auto fd = cnxIt->fd();
  if (fd == _unregisteredFd) {
    _unregisteredFd = kInvalidHandle;
  } else {
    ctx.eventLoop.delBeforeClose(fd);
  }
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
#ifdef AERONET_ENABLE_WEBSOCKET
  // Not the other protocol handlers: the tunnels of an HTTP/2 connection are closed by TunnelManager::closeTunnelsOf().
  if (state.protocol == ProtocolType::WebSocket) {
    NotifyWebSocketTransportClosing(*state.protocolHandler, fd);
  }
#endif
  // The input buffer of the event loop may be lent to it: a close does not always come at the end of a read.
  releaseServedInBuffer(state);
#ifdef AERONET_LINUX
  // After a graceful close, the kernel would keep sending from the buffers of the zerocopy sends still in flight: abort
  // such a connection (reset), so that the kernel drops its send queue. Drain closes wait for the completions instead
  // (see ConnectionState::canCloseConnectionForDrain()).
  pollZerocopyCompletions(state);
  if (state.hasZerocopySendsInFlight()) {
    log::debug("Resetting fd # {} with zerocopy sends still in flight", fd);
    if (!SetAbortiveClose(fd)) [[unlikely]] {
      log::error("setsockopt(SO_LINGER) failed for fd # {} err={}", fd, LastSystemError());
    }
    // The packets already handed to the network device still reference the buffers for a short while. A fresh clock
    // read: the connection may be closed out of the event loop (server stop), where the cached time is not updated.
    const auto releaseTime = std::chrono::steady_clock::now() + kZerocopyResetGracePeriod;
    state.retainZerocopySentFront();
    if (state.protocolHandler != nullptr) {
      // Same for a payload of its output written in part.
      state.protocolHandler->discardPendingOutput();
    }
    _zerocopy.resetBuffers.emplace_back(std::move(state.zerocopyBuffers), releaseTime);
    ++ctx.stats.zerocopyResetConnections;
    ctx.telemetry.counterAdd("aeronet.connections.aborted_with_zerocopy_in_flight");
  }
#endif
#ifdef AERONET_ENABLE_OPENSSL
  ctx.connections.recycleOrRelease(cnxIt, ctx.config.maxCachedConnections, ctx.config.tls.enabled,
                                   ctx.tls.handshakesInFlight());
#else
  ctx.connections.recycleOrRelease(cnxIt, ctx.config.maxCachedConnections);
#endif
}

void ConnectionIo::closeAllConnections() {
  ConnectionStorage& connections = _pCtx->connections;
#ifdef AERONET_WINDOWS
  while (!connections.empty()) {
    closeConnectionNow(connections.begin());
  }
#else
  for (auto cnxIt = connections.begin(); cnxIt != connections.end(); ++cnxIt) {
    if (*cnxIt) {
      closeConnectionNow(cnxIt);
    }
  }
#endif
  // Without connections, no tunnel is left: the resolver threads exit once their current resolution completes.
  _pCtx->tunnels.reset();
  _pCtx->fileLoader.reset();
}

}  // namespace aeronet::internal
