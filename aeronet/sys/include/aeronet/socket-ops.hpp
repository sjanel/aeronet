#pragma once

#ifdef AERONET_WINDOWS
#include <ws2tcpip.h>
#else
#include <netinet/in.h>  // INET6_ADDRSTRLEN
#include <sys/socket.h>  // sockaddr_storage
#endif

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "aeronet/base-fd.hpp"
#include "aeronet/event.hpp"
#include "aeronet/native-handle.hpp"

namespace aeronet {

// Capacity required for the longest textual IPv6 address, including the null terminator.
inline constexpr std::size_t kFormattedAddressCapacity = INET6_ADDRSTRLEN;

#ifdef AERONET_WINDOWS
// Ensure Winsock (WSAStartup) has been called. Thread-safe, idempotent.
// Must be called before any Winsock API (socket, getaddrinfo, etc.).
void EnsureWinsockInitialized();
#endif

// Cross-platform socket operations.
// All Linux / macOS / Windows specifics are hidden in the .cpp file.
// These thin wrappers centralise system calls so that
// higher-level modules (http, main, objects …) never include
// platform networking headers directly.

// Set a file descriptor to non-blocking mode.
// Returns true on success.
bool SetNonBlocking(NativeHandle fd) noexcept;

// Set the close-on-exec flag on a file descriptor.
// Returns true on success. No-op on Windows.
bool SetCloseOnExec(NativeHandle fd) noexcept;

// Suppress SIGPIPE on a socket (macOS: SO_NOSIGPIPE).
// No-op on Linux (uses MSG_NOSIGNAL per-send) and Windows.
// Returns true on success.
bool SetNoSigPipe(NativeHandle fd) noexcept;

// Create a socket with the options that all the sockets of aeronet have: non-blocking mode, close-on-exec (POSIX) and
// no SIGPIPE (macOS). On Linux, they are set atomically with the creation. Returns a closed BaseFd on error (see
// LastSystemError()).
[[nodiscard]] BaseFd CreateNonBlockingSocket(int family, int type, int protocol) noexcept;

// Set the options of CreateNonBlockingSocket() on a socket made otherwise, by accept() for instance.
// Returns true on success, false on error (see LastSystemError()).
[[nodiscard]] bool SetNonBlockingSocketOptions(NativeHandle fd) noexcept;

#ifdef AERONET_POSIX
// Set both ends of a pipe to non-blocking mode and close-on-exec.
void SetPipeNonBlockingCloExec(NativeHandle pipeRd, NativeHandle pipeWr) noexcept;
#endif

// Enable (or, with enable false, disable) TCP_NODELAY on a TCP socket: Nagle's algorithm is then disabled.
// On Linux, the sockets accepted by a listener inherit its TCP_NODELAY.
// Returns true on success.
bool SetTcpNoDelay(NativeHandle fd, bool enable = true) noexcept;

// Set the size of the kernel send buffer of a socket (SO_SNDBUF), which disables its automatic tuning on Linux.
// Returns true on success.
bool SetSendBufferSize(NativeHandle fd, int bytes) noexcept;

// Set TCP_CORK (Linux) to coalesce small writes into full TCP segments.
// When corked, the kernel accumulates data and avoids sending partial segments.
// Clearing the cork flushes any accumulated data immediately.
// *Linux-only*: macOS TCP_NOPUSH does not flush on clear (unlike TCP_CORK),
// causing data stalls when TCP_NODELAY is also set. writev already coalesces there.
// No-op on macOS and Windows. Returns true on success.
[[nodiscard]] bool SetTcpCork(NativeHandle fd, bool enable) noexcept;

// Retrieve the pending socket error (SO_ERROR).
// Returns the error code (0 means no error, >0 is errno).
// On failure to query, returns the errno from getsockopt itself.
int GetSocketError(NativeHandle fd) noexcept;

// Probe whether an idle, connected keep-alive socket should NOT be reused, without consuming any data
// (MSG_PEEK, non-blocking). An idle HTTP/1.1 keep-alive connection must be quiet, so this returns true for
// anything readable: an orderly close (FIN/EOF), a socket error (e.g. RST), or unexpected pending bytes —
// the latter notably covers a TLS `close_notify` (sent as a readable record, not EOF) on graceful close.
// Returns false only when the socket is quiet (no pending data). Intended for an HTTP client to vet a
// pooled connection before sending a request on it, so a dead connection never silently swallows it. The
// sole false positive (a TLS session ticket arriving while idle) merely costs one extra reconnect.
[[nodiscard]] bool IsConnectionStale(NativeHandle fd) noexcept;

// Tell whether the peer of a connected socket closed it (orderly close or reset), without consuming any data
// (MSG_PEEK, non-blocking). Pending bytes are not a close: they hide an orderly close behind them.
[[nodiscard]] bool IsPeerClosed(NativeHandle fd) noexcept;

// Wait at most `timeoutMs` milliseconds until the socket `fd` signals one of the `interest` events (EventIn, EventOut),
// an error or a hang-up, without any registration in an event loop. Returns the signaled events, 0 on timeout, or -1 on
// error, a signal interrupting the wait included (errno is set).
[[nodiscard]] int64_t PollSocket(NativeHandle fd, EventBmp interest, int timeoutMs) noexcept;

// Fill `addr` with the local address bound to `fd`.
// Returns true on success.
bool GetLocalAddress(NativeHandle fd, sockaddr_storage& addr) noexcept;

// Fill `addr` with the remote peer address of `fd`.
// Returns true on success.
bool GetPeerAddress(NativeHandle fd, sockaddr_storage& addr) noexcept;

// Determine whether a sockaddr_storage represents a loopback address.
// Supports AF_INET (127.0.0.0/8) and AF_INET6 (::1).
bool IsLoopback(const sockaddr_storage& addr) noexcept;

// Format a sockaddr_storage as a human-readable IP string into the provided buffer.
// Returns the number of characters written (excluding null terminator), or 0 on failure.
// The buffer must be at least kFormattedAddressCapacity bytes for safety.
// bufLen should be > 1, otherwise it's undefined behaviour.
uint8_t FormatAddress(const sockaddr_storage& addr, char* buf, uint8_t bufLen) noexcept;

// Parse 'text', an IPv4 address in dotted-decimal form or an IPv6 address (without brackets nor zone identifier), as
// inet_pton() does, into the family and the address of 'addr' (its other fields are left unspecified).
// Returns false, leaving 'addr' unspecified, when 'text' is neither.
[[nodiscard]] bool ParseAddress(std::string_view text, sockaddr_storage& addr) noexcept;

// Send data on a connected socket with platform-appropriate flags
// (MSG_NOSIGNAL on Linux, SO_NOSIGPIPE on macOS, none on Windows).
// Non-blocking: the socket must already be in non-blocking mode or
// the caller must accept blocking behaviour.
// Returns the number of bytes sent, or -1 on error (errno is set).
int64_t SafeSend(NativeHandle fd, const void* data, std::size_t len) noexcept;

// Shutdown the write half of a socket connection.
// Returns true on success, false on error (errno is set).
bool ShutdownWrite(NativeHandle fd) noexcept;

// Shutdown both read and write halves of a socket connection.
// Returns true on success, false on error (errno is set).
bool ShutdownReadWrite(NativeHandle fd) noexcept;

// Make the next close of this TCP socket abortive (SO_LINGER with a zero timeout): the connection is reset and the
// kernel drops its unsent and unacknowledged data at close, instead of sending it after close returns.
// Returns true on success, false on error (errno is set).
bool SetAbortiveClose(NativeHandle fd) noexcept;

#ifdef AERONET_LINUX
// Bytes of the send queue of a TCP socket, not yet acknowledged by the peer (SIOCOUTQ), or -1 on error (errno is set).
[[nodiscard]] int64_t SendQueueBytes(NativeHandle fd) noexcept;
#endif

// Bytes received on a socket and not read yet (FIONREAD), or -1 on error (errno is set).
[[nodiscard]] int64_t ReceiveQueueBytes(NativeHandle fd) noexcept;

// Read from a given offset without changing the file pointer (pread semantics).
// Returns the number of bytes read, or -1 on error (errno is set).
int64_t ReadOffset(NativeHandle fd, void* buffer, std::size_t len, std::size_t offset) noexcept;

#ifdef AERONET_WINDOWS
// The most bytes to give to the kernel in one send() or WSASend(). While the send buffer of a non-blocking socket is
// not full, Windows takes the whole write, whatever its size: SO_SNDBUF would not bound the memory of the kernel (64
// MiB for a body of 64 MiB that the client does not read), and the frames that HTTP/2 sends ahead of its queued output
// (PING acknowledgements, flow-control credit) would wait behind all of it. Larger writes are not faster.
inline constexpr std::size_t kMaxSendSize = 256UL << 10U;

// Create a connected non-blocking loopback TCP socket pair, whose ends close abortively (no TIME_WAIT left behind).
// On success, readFd receives the "read" end and writeFd the "write" end.
// Retries a few times when a step fails, then throws std::system_error.
void CreateLocalSocketPair(NativeHandle& readFd, NativeHandle& writeFd);
#endif

}  // namespace aeronet
