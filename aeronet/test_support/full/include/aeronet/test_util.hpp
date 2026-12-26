#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/city-hash.hpp"
#include "aeronet/event.hpp"
#include "aeronet/hash-map.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/socket.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::test {
using namespace std::chrono_literals;

class ClientConnection {
 public:
  ClientConnection() noexcept = default;

  // Connects to 'port' on loopback, retrying until 'timeout'. A positive 'receiveBufferSize' is set before connecting,
  // so that the TCP window advertised to the server stays that small: its writes then quickly fill the socket, as for a
  // slow reader. Sets TCP_NODELAY, as most clients do: Nagle's algorithm would hold a small write until the delayed
  // acknowledgement of the previous one (about 40 ms on Linux). Throws on failure.
  explicit ClientConnection(uint16_t port, std::chrono::milliseconds timeout = std::chrono::milliseconds{500},
                            int receiveBufferSize = 0);

  [[nodiscard]] NativeHandle fd() const noexcept { return _socket.fd(); }

  void close() noexcept { _socket.close(); }

 private:
  Socket _socket;
};

// Minimal parsed HTTP response representation for test assertions.
struct ParsedResponse {
  http::StatusCode statusCode{0};
  bool chunked{false};
  std::string reason;
  std::string headersRaw;  // raw header block including final CRLFCRLF (optional)
  HashMap<std::string, std::string, CityHash, std::equal_to<>> headers;  // case-sensitive keys (sufficient for tests)
  std::string body;                                                      // decoded body (if chunked, de-chunked)
};

// Result for content-encoding/body extraction helper used by compression tests.
struct EncodingAndBody {
  std::string_view contentEncoding;  // empty if absent
  std::string body;                  // de-chunked raw body (compressed bytes if encoded)
};

// From a raw HTTP response (headers + body), return the Content-Encoding header value
// and the de-chunked raw body. The returned body is not decompressed; callers should
// apply the appropriate decoder based on contentEncoding.
EncodingAndBody extractContentEncodingAndBody(std::string_view raw);

struct RequestOptions {
  std::string method{"GET"};
  std::string target{"/"};
  std::string host{"localhost"};
  std::string connection{"close"};
  std::string body;
  vector<std::pair<std::string_view, std::string_view>> headers;  // additional headers
  std::chrono::milliseconds recvTimeout{1000ms};                  // socket receive timeout
  std::size_t maxResponseBytes{1UL << 20U};                       // 1 MiB safety cap
};

// Waits for 'timeout' at most until the socket 'fd' is ready for one of the awaited 'events' (EventIn, EventOut).
// Returns the ones it is ready for, 0 on timeout. An error or a hang-up makes it ready for all of them: the next recv,
// send or accept reports it.
EventBmp PollSocket(NativeHandle fd, EventBmp events, std::chrono::milliseconds timeout);

// Whether 'received' starts with a whole HTTP/1.1 response, as told by its Transfer-Encoding or Content-Length header.
// Never true for a response without any of them (only the end of the connection ends it), nor for a response to HEAD
// announcing the length of the body it does not have.
bool IsHttp1ResponseComplete(std::string_view received);

void sendAll(NativeHandle fd, std::string_view data, std::chrono::milliseconds totalTimeout = 500ms);

// Whether the recv error 'err' only tells that no data arrived in time (receive timeout, or nothing to read on a
// non-blocking socket) or that recv was interrupted: a new recv may succeed.
bool IsTransientRecvError(int err);

// Receives once (at most 'maxBytes', with the recv 'flags') from 'fd', appending the received bytes to 'out'. Returns
// what recv returned: the number of appended bytes, 0 when the peer closed the connection, -1 on error,
// LastSystemError() then telling which. Errors are logged, except the transient ones (see IsTransientRecvError).
int64_t RecvAppend(NativeHandle fd, std::string& out, std::size_t maxBytes, int flags = 0);

// Receives from 'fd' until the received bytes contain the end of an HTTP head ("\r\n\r\n"), the peer closed the
// connection or recv failed (a receive timeout for instance). Returns all the received bytes, that may go past the end
// of the head (empty when the peer closed the connection without sending anything).
std::string RecvHead(NativeHandle fd);

// Reads until we have a complete HTTP response or timeout.
// For chunked responses, continues reading until the end of the trailers following the last chunk.
// For responses with Content-Length, continues until body is complete.
// For Connection: close responses, reads until peer closes or timeout.
// Returns as soon as the peer closed (or reset) the connection, whatever the bytes received.
std::string recvWithTimeout(NativeHandle fd, std::chrono::milliseconds totalTimeout = 500ms,
                            std::size_t expectedReceivedBytes = 0);

std::string recvUntilClosed(NativeHandle fd, SysDuration recvTimeout = std::chrono::seconds{10});

// The bytes received until the end of the input of a connection, and how it ended.
struct ReceivedUntilEnd {
  enum class End : uint8_t { Closed, Reset, TimedOut };

  std::string data;
  End end{End::Closed};
};

// Reads until the peer closes the connection (orderly or not) or recvTimeout elapses without data. A reset may have
// discarded the data received before it was read (Windows).
ReceivedUntilEnd RecvUntilEnd(NativeHandle fd, SysDuration recvTimeout = std::chrono::seconds{10});

std::string sendAndCollect(uint16_t port, std::string_view raw);

// Sends 'head', of a request with Expect: 100-continue, then 'body' only once the server answered 100 Continue, like a
// client waiting for it (and never otherwise). Returns all the bytes received until the server closes the connection.
std::string SendExpectingContinue(NativeHandle fd, std::string_view head, std::string_view body);

int countOccurrences(std::string_view haystack, std::string_view needle);

// Receives the responses of requests pipelined on fd until nbResponses HTTP/1.1 status lines were received, the peer
// closed the connection or totalTimeout elapsed. Returns the number of received status lines. The response bodies must
// not contain "HTTP/1.1 ".
int RecvPipelinedResponses(NativeHandle fd, int nbResponses, std::chrono::milliseconds totalTimeout = 10s);

bool noBodyAfterHeaders(std::string_view raw);

// Very small blocking GET helper (Connection: close) used by tests that just need
// the full raw HTTP response bytes. Not HTTP-complete (no redirects, TLS, etc.).
std::string simpleGet(uint16_t port, std::string_view path);

// GET request helper used across compression streaming tests. Throws if the response cannot be parsed.
ParsedResponse simpleGet(uint16_t port, std::string_view target,
                         vector<std::pair<std::string_view, std::string_view>> extraHeaders);

std::string toLower(std::string input);

// A slow request handler: sleeps into the next wall-clock second, 50 ms past its start (more than the tick of a coarse
// wall clock), and returns that second as an HTTP date (RFC 7231 IMF-fixdate).
std::string SleepIntoNextSecond();

#ifdef AERONET_LINUX
// Whether a plain socket (without SO_REUSEADDR nor SO_REUSEPORT) can bind the given port, as an unrelated process
// would.
bool PortIsFreeForPlainBind(uint16_t port);

// Waits for 'timeout' at most, until the other end of 'fd' (a loopback connection of this process, whose peer is a
// server of this process) is no longer in the ESTABLISHED state of the kernel table (/proc/net/tcp): it closed its
// side, shut it down, or reset the connection. It tells, without reading 'fd', that a server gave up on a client that
// does not read, instead of sleeping a guessed time. Returns false on timeout. Throws if the table cannot be read, or
// does not list the connection.
bool WaitForPeerToLeaveEstablished(NativeHandle fd, std::chrono::milliseconds timeout);

// Waits for 'timeout' at most, until a connection of this host to the loopback port 'port' is in progress (SYN_SENT)
// when 'inProgress' is true, until none is when it is false. Returns false on timeout. Throws if the table cannot be
// read. A StalledListener keeps the connections to it in progress.
bool WaitForConnectionInProgress(uint16_t port, bool inProgress, std::chrono::milliseconds timeout);
#endif

// Very small HTTP/1.1 response parser (not resilient to all malformed cases, just for test consumption)
std::optional<ParsedResponse> parseResponse(std::string_view raw);

ParsedResponse parseResponseOrThrow(std::string_view raw);

void setRecvTimeout(NativeHandle fd, SysDuration timeout);

void setSendTimeout(NativeHandle fd, SysDuration timeout);

// Sets the socket receive buffer size (SO_RCVBUF), which the kernel may round up. Throws on failure.
void SetReceiveBufferSize(NativeHandle fd, int receiveBufferSize);

std::string buildRequest(const RequestOptions& opt);

std::optional<std::string> request(uint16_t port, const RequestOptions& opt = {});

// Convenience wrapper that throws std::runtime_error on failure instead of returning std::nullopt.
// This simplifies test code by eliminating explicit ASSERT checks for has_value(); gtest will treat
// uncaught exceptions as test failures with the diagnostic message.
std::string requestOrThrow(uint16_t port, const RequestOptions& opt = {});

bool AttemptConnect(uint16_t port);

bool WaitForPeerClose(NativeHandle fd, std::chrono::milliseconds timeout);

// A TCP peer on 127.0.0.1 (ephemeral port) accepting a single connection: a tunnel upstream that a test drives itself,
// to make it stop reading, or write faster than the tunnel client reads.
class LoopbackPeer {
 public:
  // 'bufferSize', when positive, is the size of the receive and send buffers of the accepted connection.
  explicit LoopbackPeer(int bufferSize = 0);

  [[nodiscard]] uint16_t port() const noexcept { return _port; }

  // Waits up to 'timeout' for the connection, and returns its (non-blocking) socket. Throws on timeout.
  NativeHandle accept(std::chrono::milliseconds timeout = 5s);

 private:
  BaseFd _listenSocket;
  BaseFd _connection;
  uint16_t _port{0};
};

// A port of 127.0.0.1 refusing connections: an ephemeral port, released as soon as it is chosen, so nothing listens on
// it. Keeping its socket bound would not do: macOS drops the SYN sent to a bound socket that does not listen instead of
// answering a reset, leaving the connections in progress.
class RefusingPort {
 public:
  RefusingPort();

  [[nodiscard]] uint16_t port() const noexcept { return _port; }

 private:
  uint16_t _port{0};
};

// A port of 127.0.0.1 whose new connections stay in progress until release() (on Linux): its accept queue is full
// (backlog 1, two connections not accepted), the kernel dropping the SYN of the next ones, retransmitted from 1 s
// later.
class StalledListener {
 public:
  StalledListener();

  [[nodiscard]] uint16_t port() const noexcept { return _port; }

  // Accepts the connections filling the accept queue, then the next one (in progress until its SYN is retransmitted),
  // and returns it. Throws if it does not come within 'timeout'.
  NativeHandle release(std::chrono::milliseconds timeout);

 private:
  BaseFd _listener;
  BaseFd _queued[2];
  BaseFd _accepted[3];
  uint16_t _port{0};
};

// Writes into the non-blocking socket 'fd' until it accepted nothing during 'stallTime' (its peer stopped reading, and
// every buffer on the way is full), or until 'maxBytes' were written. Returns the number of written bytes.
std::size_t WriteUntilStalled(NativeHandle fd, std::size_t maxBytes, std::chrono::milliseconds stallTime = 300ms);

// Receives and discards up to 'nbBytes' from 'fd' (blocking or not), within 'timeout'. Returns the number of received
// bytes, smaller than nbBytes on timeout or when the peer closed the connection.
std::size_t ReceiveAndDiscard(NativeHandle fd, std::size_t nbBytes, std::chrono::milliseconds timeout);

bool WaitForListenerClosed(uint16_t port, std::chrono::milliseconds timeout);

// Build a minimal HTTP/1.1 GET request string. Useful for tests that need raw request bytes.
std::string SimpleGetRequest(std::string_view target, std::string_view connectionHeader = "close");

// Retrieve a header value from a ParsedResponse by key. Returns empty string if not found.
std::string getHeader(const ParsedResponse& resp, std::string_view key);

}  // namespace aeronet::test
