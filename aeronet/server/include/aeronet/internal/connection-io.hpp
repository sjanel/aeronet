#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/event.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/internal/recycled-objects.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/vector.hpp"
#include "aeronet/zerocopy-buffers.hpp"
#include "aeronet/zerocopy.hpp"

namespace aeronet::internal {

struct ServerContext;

// Whether a connection must be closed once the handling of its event completes.
enum class CloseStatus : uint8_t { Keep, Close };

// The I/O of the connections of a SingleHttpServer, shared by all the protocols: the output (queued behind the output
// waiting for the socket, gathered, written with MSG_ZEROCOPY when eligible, files sent with sendfile() or encrypted
// in user space), the writable interest, the input buffers lent to the reads, the input deferred to the end of the
// event loop iteration, and the close of the connections.
class ConnectionIo {
 public:
  using ConnectionIt = ConnectionStorage::ConnectionIt;

  explicit ConnectionIo(ServerContext& ctx) noexcept : _pCtx(&ctx) {}

  // Points to the context of the server owning this component, after a move of that context.
  void bind(ServerContext& ctx) noexcept { _pCtx = &ctx; }

  // Queues the data on the connection, writing it right away when no output is waiting for the socket. On transport
  // failure, the connection is closed once its output is dropped. The output may exceed maxOutboundBufferBytes: the
  // input is not read while it waits for the socket, so a whole response, already in memory, keeps its persistent
  // connection. Only a streamed response, whose output grows while it waits, is bounded (see Http1WriterTransport).
  void queueData(ConnectionIt cnxIt, HttpMessageData httpResponseData);

  // Same as above for the concatenation of 'buffers' (not empty), only read during the call: written in place when no
  // output is waiting for the socket, the bytes that could not be written being copied. The connection must not be
  // closing.
  void queueData(ConnectionIt cnxIt, std::span<const std::string_view> buffers);

  // Writes the pending output of the connection: its HTTP/1 output (with its file payloads), then the output of its
  // protocol handler, until the socket would block. Returns true if some output was written, WebSocket frames excluded:
  // its client reads, which counts as activity (see ConnectionState::lastActivity).
  bool flushOutbound(ConnectionIt cnxIt);

  // Same for the output queued while the input is served, unless it is postponed (see
  // ConnectionState::postponesServedOutput()).
  void flushServedOutput(ConnectionIt cnxIt);

  // The connection of the HTTP/1.1 request followed by other requests in its input buffer, while they are served
  // (nullptr otherwise): queueData() does not write their responses right away, but keeps them to write them
  // together, in a single write, once they are served. Responding to each pipelined request with its own write would
  // cost a syscall per request and, with Nagle's algorithm, delay the responses after the first one until the client
  // acknowledges it. A streamed response is not batched: its writes would wait for the end of its handler.
  void batchOutputOf(ConnectionState* pState) noexcept { _pOutputBatch = pState; }

  // Largest output batched for a connection: a response that would exceed it is written right away, along with the
  // batched ones.
  static constexpr std::size_t kMaxBatchedOutputBytes = std::size_t{64} << 10U;

  // Enable / disable the writable interest (EPOLLOUT) of a connection, updating ConnectionState::waitingWritable.
  // Return true on success, false on failure: the output of the connection is then dropped and it closes.
  bool enableWritableInterest(ConnectionIt cnxIt);
  bool disableWritableInterest(ConnectionIt cnxIt);

  // Tells that a connection just accepted is served before its registration in the event loop: its interests are only
  // recorded until registerAcceptedConnection(). A connection closed by its first request is never registered.
  void deferRegistration(NativeHandle fd) noexcept { _unregisteredFd = fd; }

  // Registers the connection just accepted with its current interests, unless it closed meanwhile: the events ready by
  // then are reported. Closes it on failure.
  void registerAcceptedConnection();

  // Replaces the events watched for a connection. Returns false on failure (logged).
  [[nodiscard]] bool updateInterest(NativeHandle fd, EventBmp events);

  // Registers the interests of the connection again once its read interest changed (none while the tunnel of its
  // HTTP/1.1 CONNECT request is pending, see ConnectionState::tunnelPending), its writable one kept. Returns false on
  // failure (logged).
  bool updateReadInterest(ConnectionIt cnxIt);

  // Stops watching the input of a connection that does not read it, until its output is written or its async handler
  // completes, or not anymore after its end: a level-triggered poller (Windows) would report it at each poll, keeping
  // the event loop busy. The failure of the connection is still reported. The others report it once: does nothing.
#ifdef AERONET_WINDOWS
  void unwatchInput(ConnectionIt cnxIt);
#else
  void unwatchInput([[maybe_unused]] ConnectionIt cnxIt) {}
#endif

  // Watches the input of a connection again, before it is read. Does nothing if it is watched.
#ifdef AERONET_WINDOWS
  void watchInput(ConnectionIt cnxIt);
#else
  void watchInput([[maybe_unused]] ConnectionIt cnxIt) {}
#endif

  // Forgets the writable interest of a connection (no event loop update).
  void forgetWritableInterest(ConnectionState& state) noexcept {
    if (state.waitingWritable) {
      state.waitingWritable = false;
      assert(_nbWritableConnections > 0U);
      --_nbWritableConnections;
    }
  }

  // Number of connections waiting for writable events.
  [[nodiscard]] uint32_t nbWritableConnections() const noexcept { return _nbWritableConnections; }

  // Resumes the input of the connection at the end of the event loop iteration (see takeDeferredConnections()), once:
  // those that hit the per-event fairness cap with data still in their TCP buffer (edge-triggered polling - EPOLLET on
  // Linux, EV_CLEAR on macOS - only fires on state transitions), or requests in their input buffer, or records read
  // ahead by their TLS transport.
  void deferInput(NativeHandle fd, ConnectionState& state);

  // Same for the output of the connection, that its socket could still take: it reached the fairness budget of a flush.
  void deferOutput(NativeHandle fd, ConnectionState& state);

  [[nodiscard]] bool hasDeferredConnections() const noexcept { return !_deferredFds.empty(); }

  // The fds whose input or output was deferred, leaving none: a resumed connection can be deferred again.
  [[nodiscard]] vector<NativeHandle> takeDeferredConnections() noexcept { return std::exchange(_deferredFds, {}); }

  // Resumes the input processing stopped by the output backpressure (see ConnectionState::inputBlockedByOutput) once
  // the output and file payload drained.
  void resumeInputIfOutputDrained(NativeHandle fd, ConnectionState& state);

  // A connection without pending input reads into the input buffer of the event loop instead of its own: the memory of
  // the previous such read, still in the CPU caches. Does nothing if it has pending input.
  void lendInBuffer(ConnectionState& state) noexcept {
    if (state.inBuffer.empty()) {
      // The empty buffer of the connection (without capacity, unless it once kept pending input) waits in its place.
      state.inBuffer.swap(_lentInBuffer);
    }
  }

  // Gives the connection a request to parse its HTTP/1 input, unless it has a pending one: the last one released, still
  // in the CPU caches.
  void lendRequest(ConnectionState& state);

  // Once the input of a connection is entirely served, its input buffer is not needed until its next read: the larger
  // of it and the input buffer of the event loop becomes the latter, the other is freed. An idle connection holds no
  // input buffer and no request, and its large body buffer is halved. A connection with pending input keeps them.
  void releaseServedInBuffer(ConnectionState& state) noexcept {
    // Pending input (a partial request or frame, a request held by an async handler or waiting for its CONNECT
    // target...) is kept where it is, along with the views pointing to it. Nothing points to an empty buffer.
    if (!state.inBuffer.empty()) {
      return;
    }

    // On a tie, the buffer just used, still in the CPU caches, is kept.
    if (_lentInBuffer.capacity() <= state.inBuffer.capacity()) {
      state.inBuffer.swap(_lentInBuffer);
    }
    if (state.inBuffer.capacity() != 0) {
      state.inBuffer = RawChars{};
    }

    // The body of the last request (its decoded chunks, or its decompressed body) is not needed anymore either: no
    // request is pending. A large buffer is halved at each idle period, so that it does not keep the size of the
    // largest upload of the connection. A small one is kept as is for the next requests.
    if (state.bodyAndTrailersBuffer.capacity() > ConnectionState::kMaxIdleBufferCapacity) {
      state.bodyAndTrailersBuffer.clear();
      state.bodyAndTrailersBuffer.shrink_to_fit();
    }

    if (state.pRequest != nullptr) {
      releaseRequest(state);
    }
  }

  // Frees the input buffer of the event loop (between two events, it is not lent), to avoid unbounded memory growth.
  void shrinkLentInBuffer() noexcept { _lentInBuffer.shrink_to_fit(); }

  // Runs 'serve', which serves the connection 'fd' (its input, its output or its timers). An exception (std::bad_alloc
  // mostly) closes this connection only, the event loop going on.
  template <class Serve>
  void serveOrClose(NativeHandle fd, const Serve& serve) {
    try {
      serve();
    } catch (const std::exception& ex) {
      closeAfterException(fd, ex.what());
    } catch (...) {
      closeAfterException(fd, "unknown exception");
    }
  }

  // Closes the connection, unless it starts a lingering close (see startLingeringClose()).
  void closeConnection(ConnectionIt cnxIt);

  // Closes the connection right away, with the other end of its tunnels.
  void closeConnectionNow(ConnectionIt cnxIt);

  // Unregister the connection from the event loop and release its state (closing its socket). Unlike
  // closeConnection(), neither its maintenance nor its tunnels are handled.
  void releaseConnection(ConnectionIt cnxIt);

  // Closes all the connections, and the tunnels with them.
  void closeAllConnections();

  // Reads and discards the input of a lingering connection. Returns Close once the client closed it.
  CloseStatus discardLingeringInput(ConnectionIt cnxIt);

#ifdef AERONET_LINUX
  // Polls the zerocopy completion notifications of a connection (see ConnectionState::pollZerocopyCompletions()).
  ZerocopyCompletions pollZerocopyCompletions(ConnectionState& state);

  // Releases the buffers of the zerocopy sends of reset connections whose grace period elapsed.
  void releaseResetZerocopyBuffers(std::chrono::steady_clock::time_point now);

  // Waits for the end of the grace period of the buffers of the zerocopy sends of reset connections, then releases
  // them.
  void waitForResetZerocopyBuffers();

  // Whether the listening socket has SO_ZEROCOPY, inherited by the accepted sockets.
  [[nodiscard]] bool zerocopySupported() const noexcept { return _zerocopy.supported; }

  void setZerocopySupported(bool supported) noexcept { _zerocopy.supported = supported; }
#endif

 private:
  // Logs the exception 'error' thrown while the connection 'fd' was served, then closes it (see
  // closeFailedConnection()).
  void closeAfterException(NativeHandle fd, std::string_view error) noexcept;

  // Closes the connection 'fd' (possibly closed already) once its complete output is written: the responses to its
  // previous HTTP/1.1 requests, or what its protocol handler still sends (see
  // IProtocolHandler::onInputProcessingException()).
  void closeFailedConnection(NativeHandle fd);

  // Writes the unsent bytes of 'data' to the connection, with MSG_ZEROCOPY when eligible (Linux): sets 'zerocopySent'
  // in that case, the kernel then reading the buffers of 'data' until the completion of the send (see
  // ConnectionState::retainZerocopyBuffer()). 'sendfileFollows' tells that a plain connection sends the file of the
  // message right after it.
  TransportResult writeMessage(ConnectionIt cnxIt, const HttpMessageData& data, bool sendfileFollows,
                               bool& zerocopySent);

  // Same for the unsent bytes of messages, as 'buffers' (at most ZeroCopyState::kMaxBuffers), of the sizes in 'output'.
  TransportResult writeMessages(ConnectionIt cnxIt, std::span<const std::string_view> buffers,
                                const ConnectionState::GatheredOutput& output, bool sendfileFollows,
                                bool& zerocopySent);

#ifdef AERONET_LINUX
  // Writes the start of the output of the protocol handler with MSG_ZEROCOPY if it has large payloads (see
  // IProtocolHandler::getZerocopyOutput()), copying it instead when writeMessages() does: 'result' is set, and the
  // handler was told of the bytes written. Returns false, nothing being written, if the output is not eligible.
  bool writeHandlerOutputWithZerocopy(ConnectionIt cnxIt, TransportResult& result);
#endif

  // Writes the first entries of the queued HTTP/1 output, gathered up to the head of the first file response (its file
  // is sent before what follows it). Always gathered, so that a write retried after it would block starts with the same
  // bytes, at least as many, as user-space TLS requires (OpenSSL keeps the record it could not write, and fails a retry
  // with fewer bytes). Returns the number of bytes written, 'want' being set to the hint of the transport.
  std::size_t writeOutput(ConnectionIt cnxIt, TransportHint& want);

  // Sends the file of the connection, up to 'budget' bytes (decreased by the bytes sent): the rest of a longer file is
  // sent after the other ready connections were served (see deferOutput()).
  void flushFilePayload(ConnectionIt cnxIt, std::size_t& budget);

  // Queues 'data' behind the output of the connection not written yet, its buffer being recycled if it was copied into
  // that output. Returns true in that case.
  bool queueOutput(ConnectionState& state, HttpMessageData& data);

  // Queues 'data', the rest of an output written in part while no other was queued, until the socket is writable.
  // 'zerocopySent' tells whether its first part was sent with MSG_ZEROCOPY (see writeMessage()).
  void queueUnwritten(ConnectionIt cnxIt, HttpMessageData data, bool zerocopySent);

  // Keeps the buffer of an output written or copied for the next response (see HttpRequestView::makeResponse()), unless
  // the one already kept is larger.
  void recycle(RawChars buffer) noexcept;

  // Flushes the pending bytes of tunnelOrFileBuffer via user-space TLS (SSL_write), when kTLS is not available and file
  // data must be encrypted in user space. Returns true if the caller should return early: the buffer is still
  // non-empty (the write would block), or its write failed (the file send is then dropped).
  bool flushUserSpaceTlsBuffer(ConnectionIt cnxIt);

  // RFC 9112 §9.6: closing a socket with unread input resets the connection, and the reset can destroy the response
  // before the client reads it (Windows discards the received data, and the kernel of the server the output it did not
  // send yet). When the client of a connection whose drain close is due may still be sending (bytes of the answered
  // HTTP/1.1 request, or of requests pipelined behind it, are left in its input buffer; an HTTP/2 client at any time),
  // shuts down its write side and keeps it open, discarding its input, until the client closes it or
  // lingeringCloseTimeout elapsed. Returns true if the connection lingers.
  bool startLingeringClose(ConnectionIt cnxIt);

#ifdef AERONET_LINUX
  // A server stops using MSG_ZEROCOPY for this long after a send failed with ENOBUFS, or until one of its sends
  // completes.
  static constexpr std::chrono::seconds kZerocopyNoBufferSpaceBackoff{1};
  // Buffers of the zerocopy sends of a reset connection are kept this long: the reset dropped the socket send queue,
  // but the packets already handed to the network device (queuing discipline, NIC ring) may still reference them.
  static constexpr std::chrono::seconds kZerocopyResetGracePeriod{1};

  struct ZerocopyRuntime {
    // The buffers of the zerocopy sends of a reset connection, released once releaseTime elapsed.
    struct ResetBuffers {
      using trivially_relocatable = std::true_type;

      ZerocopyBuffers buffers;
      std::chrono::steady_clock::time_point releaseTime;
    };

    // In release time order. Each zerocopy write makes room for the ones of all the connections: a reset never fails.
    vector<ResetBuffers> resetBuffers;
    // No zerocopy send before this time (after ENOBUFS).
    std::chrono::steady_clock::time_point retryTime;
    // Whether the listening socket has SO_ZEROCOPY, inherited by the accepted sockets.
    bool supported{false};
    // Whether ENOBUFS was already logged (once per server).
    bool noBufferSpaceLogged{false};
  };
#endif

  static constexpr std::size_t kMaxRecycledRequests = 64;

  // Takes the request of a connection back, unless its async handler still uses it.
  void releaseRequest(ConnectionState& state) noexcept;

  ServerContext* _pCtx;
  // See batchOutputOf().
  ConnectionState* _pOutputBatch{nullptr};
  // See deferRegistration().
  NativeHandle _unregisteredFd{kInvalidHandle};
  // See deferInput() and deferOutput().
  vector<NativeHandle> _deferredFds;
  // Input buffer of the event loop, lent to the reads of the connections that have no pending input (see
  // lendInBuffer()).
  RawChars _lentInBuffer;
  // The requests not lent to a connection (see lendRequest()), at most kMaxRecycledRequests: more are only allocated
  // while that many connections have a pending request (its body being received, or its async handler running).
  RecycledObjects<ConnectionState::Http1Request> _requests;
#ifdef AERONET_LINUX
  ZerocopyRuntime _zerocopy;
#endif
  uint32_t _nbWritableConnections{0};
};

}  // namespace aeronet::internal
