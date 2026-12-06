#include "aeronet/test_util.hpp"

#ifdef AERONET_POSIX
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>  // NOLINT(misc-include-cleaner) used by timeval
#elifdef AERONET_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/errno-throw.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/simple-charconv.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/socket.hpp"
#include "aeronet/system-error-message.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/timestring.hpp"
#include "aeronet/tolower-str.hpp"
#include "aeronet/toupperlower.hpp"
#include "aeronet/vector.hpp"
#ifdef AERONET_ENABLE_BROTLI
#include "aeronet/brotli-decoder.hpp"
#endif
#ifdef AERONET_ENABLE_ZLIB
#include "aeronet/zlib-decoder.hpp"
#include "aeronet/zlib-variant.hpp"
#endif
#ifdef AERONET_ENABLE_ZSTD
#include "aeronet/zstd-decoder.hpp"
#endif

namespace aeronet::test {
using namespace std::chrono_literals;

namespace {
constexpr std::size_t kChunkSize = 1UL << 13U;

// Blocking recv() retried on EINTR: with SO_RCVTIMEO set, it is never restarted after a signal handler, and on Linux it
// even fails with EINTR when the process is merely stopped then resumed (SIGSTOP / SIGCONT), see signal(7).
auto BlockingRecv(NativeHandle fd, char* buf) {
  for (;;) {
    const auto recvBytes = ::recv(fd, buf, static_cast<int>(kChunkSize), 0);
    if (recvBytes != -1 || LastSystemError() != error::kInterrupted) {
      return recvBytes;
    }
  }
}

}  // namespace

void sendAll(NativeHandle fd, std::string_view data, std::chrono::milliseconds totalTimeout) {
  const char* cursor = data.data();
  const auto start = std::chrono::steady_clock::now();
  const auto maxTs = start + totalTimeout;

  // Bound how long a single blocking send() may park in the kernel. On a *blocking* socket, when the peer
  // stops draining (e.g. a stalled server), send() blocks indefinitely and the deadline below would never be
  // observed — that is exactly how http-connect_test could hang for ~100s instead of failing fast. SO_SNDTIMEO
  // makes send() return EAGAIN periodically so we can re-check the wall-clock deadline. Best-effort: some
  // callers use mock sockets that do not support SO_SNDTIMEO.
  try {
    setSendTimeout(fd, std::min(totalTimeout, std::chrono::milliseconds{100}));
  } catch (const std::exception& ex) {
    log::debug("sendAll: setSendTimeout failed ({})", ex.what());
  }

  bool alreadyLoggedError = false;

  for (std::size_t remaining = data.size(); remaining > 0;) {
    if (std::chrono::steady_clock::now() >= maxTs) {
      log::error("sendAll timed out after {} ms", totalTimeout.count());
      throw std::runtime_error("sendAll timed out");
    }
    const auto sent = SafeSend(fd, cursor, remaining);
    if (sent == -1) {
      const auto err = LastSystemError();
      if (err == error::kWouldBlock || err == error::kInterrupted) {
        // SO_SNDTIMEO elapsed with no progress (or the socket is non-blocking), or the blocking send() was interrupted
        // (see BlockingRecv): loop back and re-check maxTs.
        continue;
      }
      if (!alreadyLoggedError) {
        alreadyLoggedError = true;
        log::error("sendAll failed with error {}", err);
      }
      std::this_thread::sleep_for(1ms);  // NOLINT(misc-include-cleaner) include chrono is there
      continue;
    }
    cursor += sent;
    remaining -= static_cast<std::size_t>(sent);
  }
}

bool IsTransientRecvError(int err) {
  return err == error::kWouldBlock || err == error::kTimedOut || err == error::kInterrupted;
}

int64_t RecvAppend(NativeHandle fd, std::string& out, std::size_t maxBytes, int flags) {
  int64_t nbReceived = 0;
  int err = 0;
  const std::size_t oldSize = out.size();
  out.resize_and_overwrite(oldSize + maxBytes, [fd, maxBytes, flags, oldSize, &nbReceived, &err](
                                                   char* pData, [[maybe_unused]] std::size_t newSize) {
#ifdef AERONET_WINDOWS
    nbReceived = ::recv(fd, pData + oldSize, static_cast<int>(maxBytes), flags);
#else
    nbReceived = ::recv(fd, pData + oldSize, maxBytes, flags);
#endif
    if (nbReceived < 0) {
      err = LastSystemError();
      return oldSize;
    }
    return oldSize + static_cast<std::size_t>(nbReceived);
  });
  if (nbReceived < 0 && !IsTransientRecvError(err)) {
    log::error("RecvAppend: recv on fd # {} failed: {} ({})", static_cast<int64_t>(fd), err, SystemErrorMessage(err));
    // Logging may have overwritten it, while the caller may check it.
#ifdef AERONET_WINDOWS
    ::WSASetLastError(err);
#else
    errno = err;
#endif
  }
  return nbReceived;
}

std::string RecvHead(NativeHandle fd) {
  static constexpr std::size_t kHeadChunkSize = 1024;
  std::string head;
  for (;;) {
    // The end of the head may begin in the previously received bytes.
    const std::size_t searchPos = head.size() - std::min(head.size(), http::DoubleCRLF.size() - 1);
    if (RecvAppend(fd, head, kHeadChunkSize) <= 0 || head.find(http::DoubleCRLF, searchPos) != std::string::npos) {
      return head;
    }
  }
}

std::string recvWithTimeout(NativeHandle fd, std::chrono::milliseconds totalTimeout,
                            std::size_t expectedReceivedBytes) {
  std::string out;
  auto start = std::chrono::steady_clock::now();
  auto maxTs = start + totalTimeout;

  while (std::chrono::steady_clock::now() < maxTs) {
    const std::size_t oldSize = out.size();

    if (out.capacity() < out.size() + kChunkSize) {
      const auto desired = out.size() + kChunkSize;
      const auto doubled = (out.capacity() > 0) ? (out.capacity() * 2UL) : desired;
      out.reserve(std::max(doubled, desired));
    }

#ifdef AERONET_WINDOWS
    // On Windows there is no per-call MSG_DONTWAIT; use select() so recv never blocks.
    {
      fd_set readSet;
      FD_ZERO(&readSet);  // NOLINT(readability-isolate-declaration)
      FD_SET(fd, &readSet);
      timeval tv{};
      tv.tv_usec = 1000;  // 1 ms
      if (::select(0, &readSet, nullptr, nullptr, &tv) <= 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
        continue;
      }
    }
#endif

    bool again = false;
    bool peerClosed = false;

    out.resize_and_overwrite(oldSize + kChunkSize,
                             [fd, oldSize, &again, &peerClosed](char* data, [[maybe_unused]] std::size_t newCap) {
#ifdef AERONET_WINDOWS
                               const auto recvBytes = ::recv(fd, data + oldSize, static_cast<int>(kChunkSize), 0);
#else
                               const auto recvBytes = ::recv(fd, data + oldSize, kChunkSize, MSG_DONTWAIT);
#endif
                               if (recvBytes == -1) {
                                 const auto recvErr = LastSystemError();
                                 if (recvErr == error::kWouldBlock) {
                                   std::this_thread::sleep_for(std::chrono::milliseconds{1});
                                   again = true;
                                   return oldSize;
                                 }
                                 if (recvErr == error::kConnectionReset || recvErr == error::kConnectionAborted) {
                                   peerClosed = true;
                                   return oldSize;
                                 }
                                 ThrowSystemError("Error from non-blocking recv");
                               }
                               if (recvBytes == 0) {
                                 // End of the input: nothing more can arrive, whatever the bytes received so far.
                                 peerClosed = true;
                               }
                               return oldSize + static_cast<std::size_t>(recvBytes);
                             });

    if (peerClosed) {
      return out;
    }

    if (again) {
      continue;
    }

    auto headerEnd = out.find(http::DoubleCRLF);
    if (headerEnd != std::string::npos) {
      std::size_t bodyStart = headerEnd + http::DoubleCRLF.size();
      std::string_view headers(out.data(), headerEnd);

      auto tePos = headers.find("Transfer-Encoding: chunked");
      if (tePos == std::string_view::npos) {
        tePos = headers.find("transfer-encoding: chunked");
      }
      if (tePos != std::string_view::npos) {
        if (out.size() >= bodyStart + 5) {
          std::string_view body(out.data() + bodyStart, out.size() - bodyStart);
          if (body.contains(http::EndChunk)) {
            return out;
          }
        }
      } else {
        auto clPos = headers.find("Content-Length:");
        if (clPos == std::string_view::npos) {
          clPos = headers.find("content-length:");
        }
        if (clPos != std::string_view::npos) {
          auto lineStart = clPos;
          auto lineEnd = headers.find(http::CRLF, lineStart);
          if (lineEnd == std::string_view::npos) {
            // Content-Length is the last header line (e.g. an empty-body response ending in
            // "content-length: 0\r\n\r\n"): its terminating CRLF is part of the DoubleCRLF that is excluded
            // from `headers`, so the value runs to the end of `headers`.
            lineEnd = headers.size();
          }
          auto colonPos = headers.find(':', lineStart);
          if (colonPos != std::string_view::npos && colonPos < lineEnd) {
            auto valueStart = colonPos + 1;
            while (valueStart < lineEnd && headers[valueStart] == ' ') {
              ++valueStart;
            }
            std::string_view lengthStr = headers.substr(valueStart, lineEnd - valueStart);
            std::size_t contentLength = 0;
            auto [ptr, ec] = std::from_chars(lengthStr.data(), lengthStr.data() + lengthStr.size(), contentLength);
            if (ec == std::errc{} && out.size() >= bodyStart + contentLength) {
              return out;
            }
          }
        }
      }
      if (out.size() == oldSize) {
        return out;
      }
    }
    if ((expectedReceivedBytes != 0 && out.size() >= expectedReceivedBytes)) {
      log::info("recvWithTimeout received expected {} bytes", out.size());
      return out;
    }
  }

  log::warn("timeout reached in recvWithTimeout returning {} bytes after {} ms", out.size(),
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());

  return out;
}

std::string recvUntilClosed(NativeHandle fd, SysDuration recvTimeout) {
  return std::move(RecvUntilEnd(fd, recvTimeout).data);
}

ReceivedUntilEnd RecvUntilEnd(NativeHandle fd, SysDuration recvTimeout) {
  // Ensure a receive timeout is set so that a stuck server causes a test failure
  // rather than blocking the whole test suite indefinitely.
  try {
    setRecvTimeout(fd, recvTimeout);
  } catch (const std::exception& ex) {
    // Best-effort: some callers use mock sockets that do not support SO_RCVTIMEO.
    log::debug("RecvUntilEnd: setRecvTimeout failed ({})", ex.what());
  }
  ReceivedUntilEnd received;
  std::string& out = received.data;
  for (;;) {
    const std::size_t oldSize = out.size();

    if (out.capacity() < out.size() + kChunkSize) {
      out.reserve((out.capacity() * 2UL) + kChunkSize);
    }

    out.resize_and_overwrite(oldSize + kChunkSize,
                             [fd, oldSize, &received](char* data, [[maybe_unused]] std::size_t newCap) {
                               const auto recvBytes = BlockingRecv(fd, data + oldSize);
                               if (recvBytes == -1) {
                                 const auto recvErr = LastSystemError();
                                 if (recvErr == error::kWouldBlock) {
                                   std::this_thread::sleep_for(1ms);
                                   received.end = ReceivedUntilEnd::End::TimedOut;
                                   return oldSize;
                                 }
                                 if (recvErr == error::kConnectionReset || recvErr == error::kConnectionAborted) {
                                   received.end = ReceivedUntilEnd::End::Reset;
                                   return oldSize;
                                 }
                                 if (recvErr == error::kTimedOut) {
                                   // SO_RCVTIMEO expired (WSAETIMEDOUT on Windows, EAGAIN on Linux handled above).
                                   // Return what we have - caller will detect no progress and break.
                                   received.end = ReceivedUntilEnd::End::TimedOut;
                                   return oldSize;
                                 }
                                 ThrowSystemError("Error from blocking recv");
                               }

                               return oldSize + static_cast<std::size_t>(recvBytes);
                             });

    if (out.size() == oldSize) {
      break;
    }
  }
  return received;
}

std::string sendAndCollect(uint16_t port, std::string_view raw) {
  ClientConnection clientConnection(port);
  auto fd = clientConnection.fd();

  sendAll(fd, raw);
  return recvUntilClosed(fd);
}

std::string SendExpectingContinue(NativeHandle fd, std::string_view head, std::string_view body) {
  sendAll(fd, head);
  std::string received = RecvHead(fd);
  if (received == http::HTTP11_100_CONTINUE) {
    sendAll(fd, body);
  }
  return received + recvUntilClosed(fd);
}

namespace {
Socket ConnectLoop(auto port, std::chrono::milliseconds timeout, int receiveBufferSize) {
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  for (const auto deadline = std::chrono::steady_clock::now() + timeout; std::chrono::steady_clock::now() < deadline;
       std::this_thread::sleep_for(std::chrono::milliseconds{1})) {
    Socket sock(Socket::Type::Stream);
    auto fd = sock.fd();
    if (receiveBufferSize > 0) {
      SetReceiveBufferSize(fd, receiveBufferSize);
    }

    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
      return sock;
    }

    log::debug("connect failed for fd # {}: {}", static_cast<int64_t>(fd), LastSystemError());
  }
  const auto timeoutMs = timeout.count();
  ThrowSystemError("connect to port {} failed after {} ms", port, timeoutMs);
}
}  // namespace

ClientConnection::ClientConnection(uint16_t port, std::chrono::milliseconds timeout, int receiveBufferSize)
    : _socket(ConnectLoop(port, timeout, receiveBufferSize)) {}

int countOccurrences(std::string_view haystack, std::string_view needle) {
  if (needle.empty()) {
    return 0;
  }
  int count = 0;
  std::size_t pos = 0;
  while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
    ++count;
    pos += needle.size();
  }
  return count;
}

int RecvPipelinedResponses(NativeHandle fd, int nbResponses, std::chrono::milliseconds totalTimeout) {
  setRecvTimeout(fd, 50ms);
  // The received bytes whose status lines are not counted yet: only a truncated status line at the end.
  std::string pending;
  int nbReceived = 0;
  const auto deadline = std::chrono::steady_clock::now() + totalTimeout;
  while (nbReceived < nbResponses && std::chrono::steady_clock::now() < deadline) {
    const auto nb = RecvAppend(fd, pending, 1UL << 16U);
    if (nb == 0) {
      break;
    }
    if (nb < 0) {
      if (IsTransientRecvError(LastSystemError())) {
        continue;  // receive timeout: retry until the deadline
      }
      break;  // logged by RecvAppend
    }
    nbReceived += countOccurrences(pending, http::HTTP11SPSv);
    pending.erase(0, pending.size() - std::min(pending.size(), http::HTTP11SPSv.size() - 1));
  }
  return nbReceived;
}

bool noBodyAfterHeaders(std::string_view raw) {
  const auto pivot = raw.find(http::DoubleCRLF);
  if (pivot == std::string_view::npos) {
    return false;
  }
  return raw.substr(pivot + http::DoubleCRLF.size()).empty();
}

std::string simpleGet(uint16_t port, std::string_view path) {
  ClientConnection cnx(port);
  if (cnx.fd() == kInvalidHandle) {
    throw std::runtime_error("simpleGet: failed to connect");
  }
  std::string req;
  req.reserve(64 + path.size());
  req.append("GET ").append(path).append(" HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close");
  req.append(http::DoubleCRLF);
  sendAll(cnx.fd(), req);
  return recvUntilClosed(cnx.fd());
}

namespace {
std::string dechunk(std::string_view raw) {
  std::string out;
  size_t cursor = 0;
  while (cursor < raw.size()) {
    auto lineEnd = raw.find(http::CRLF, cursor);
    if (lineEnd == std::string::npos) {
      break;  // malformed
    }
    std::string_view sizeLine = raw.substr(cursor, lineEnd - cursor);
    cursor = lineEnd + http::CRLF.size();
    // size may include optional chunk extensions after ';'
    auto sc = sizeLine.find(';');
    if (sc != std::string::npos) {
      sizeLine = sizeLine.substr(0, sc);
    }
    size_t sz = 0;
    if (sizeLine.empty()) {
      return {};  // malformed
    }
    // Use std::from_chars as a compact char->hex conversion (base 16) instead of a manual loop.
    const char* first = sizeLine.data();
    const char* last = first + sizeLine.size();
    auto conv = std::from_chars(first, last, sz, 16);
    if (conv.ec != std::errc() || conv.ptr != last) {
      return {};  // malformed / invalid hex sequence
    }
    if (sz == 0) {
      // Consume trailing CRLF after last chunk (and optional trailer headers which we ignore)
      return out;
    }
    if (cursor + sz + 2 > raw.size()) {
      return {};  // malformed
    }
    out.append(raw.substr(cursor, sz));
    cursor += sz;
    if (raw[cursor] != '\r' || raw[cursor + 1] != '\n') {
      return {};  // malformed
    }
    cursor += http::CRLF.size();
  }
  return out;  // best effort
}
}  // namespace

// Minimal GET request helper used across compression streaming tests. Parses headers into a map and returns body raw.
ParsedResponse simpleGet(uint16_t port, std::string_view target,
                         vector<std::pair<std::string_view, std::string_view>> extraHeaders) {
  RequestOptions opt;
  opt.target = std::string(target);
  opt.headers = std::move(extraHeaders);
  auto rawOpt = request(port, opt);
  if (!rawOpt) {
    throw std::runtime_error("request failed");
  }
  ParsedResponse out;
  const std::string& raw = *rawOpt;
  auto hEnd = raw.find(http::DoubleCRLF);
  if (hEnd == std::string::npos) {
    throw std::runtime_error("bad response");
  }
  out.headersRaw = raw.substr(0, hEnd + http::DoubleCRLF.size());
  auto statusLineEnd = out.headersRaw.find(http::CRLF);
  if (statusLineEnd != std::string::npos) {
    auto firstSpace = out.headersRaw.find(' ');
    if (firstSpace != std::string::npos) {
      auto secondSpace = out.headersRaw.find(' ', firstSpace + 1);
      auto codeStr = secondSpace == std::string::npos
                         ? out.headersRaw.substr(firstSpace + 1, statusLineEnd - firstSpace - 1)
                         : out.headersRaw.substr(firstSpace + 1, secondSpace - firstSpace - 1);
      try {
        out.statusCode = static_cast<http::StatusCode>(read3(codeStr.data()));
      } catch (...) {
        out.statusCode = -1;
      }
    }
  }
  size_t cursor = 0;
  auto nextLine = [&](size_t& pos) {
    auto le = out.headersRaw.find(http::CRLF, pos);
    if (le == std::string::npos) {
      return std::string_view{};
    }
    std::string_view line(out.headersRaw.data() + pos, le - pos);
    pos = le + http::CRLF.size();
    return line;
  };
  nextLine(cursor);
  while (cursor < out.headersRaw.size()) {
    auto line = nextLine(cursor);
    if (line.empty()) {
      break;
    }
    auto colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    std::string key(line.substr(0, colon));
    std::size_t vs = colon + 1;
    while (vs < line.size() && line[vs] == ' ') {
      ++vs;
    }
    std::string val(line.substr(vs));
    out.headers.emplace(std::move(key), std::move(val));
  }
  out.body = raw.substr(hEnd + http::DoubleCRLF.size());
  // Derive plainBody (dechunk if necessary)
  auto te = out.headers.find(http::TransferEncoding.get());
  if (te != out.headers.end() && te->second == "chunked") {
    out.plainBody = dechunk(out.body);
  } else {
    out.plainBody = out.body;
  }
  return out;
}

#ifdef AERONET_LINUX
bool PortIsFreeForPlainBind(uint16_t port) {
  const BaseFd fd(::socket(AF_INET, SOCK_STREAM, 0));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(port);
  return fd && ::bind(fd.fd(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0;
}

namespace {

// States of the kernel table of the TCP sockets (include/net/tcp_states.h).
constexpr uint8_t kTcpEstablished = 1;
constexpr uint8_t kTcpSynSent = 2;

struct TcpSocketEntry {
  uint16_t localPort;
  uint16_t remotePort;
  uint8_t state;
};

bool ParseHex(std::string_view hex, unsigned int& value) {
  const char* const end = hex.data() + hex.size();
  // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
  const auto [ptr, ec] = std::from_chars(hex.data(), end, value, 16);
  return ec == std::errc{} && ptr == end;
}

// The TCP sockets of the host, IPv4 then IPv6 (a dual-stack socket is listed in the second table, which does not exist
// on a kernel without IPv6).
vector<TcpSocketEntry> ListTcpSockets() {
  struct Table {
    const char* path;
    bool optional;
  };
  vector<TcpSocketEntry> sockets;
  for (const auto [path, optional] : {Table{"/proc/net/tcp", false}, Table{"/proc/net/tcp6", true}}) {
    std::ifstream table(path);
    if (!table) {
      if (optional) {
        continue;
      }
      throw std::runtime_error(std::string("Cannot read ") + path);
    }
    std::string line;
    std::getline(table, line);  // header
    while (std::getline(table, line)) {
      // "sl: local_address rem_address st ...", the addresses being "address:port", in hexadecimal.
      std::string_view fields[4];
      std::string_view rest(line);
      for (std::string_view& field : fields) {
        rest.remove_prefix(std::min(rest.find_first_not_of(' '), rest.size()));
        const std::size_t end = std::min(rest.find(' '), rest.size());
        field = rest.substr(0, end);
        rest.remove_prefix(end);
      }
      unsigned int localPort = 0;
      unsigned int remotePort = 0;
      unsigned int state = 0;
      if (ParseHex(fields[1].substr(fields[1].rfind(':') + 1U), localPort) &&
          ParseHex(fields[2].substr(fields[2].rfind(':') + 1U), remotePort) && ParseHex(fields[3], state)) {
        sockets.push_back(
            {static_cast<uint16_t>(localPort), static_cast<uint16_t>(remotePort), static_cast<uint8_t>(state)});
      }
    }
  }
  return sockets;
}

uint16_t PortOf(const sockaddr_storage& addr) {
  return ntohs(addr.ss_family == AF_INET6 ? reinterpret_cast<const sockaddr_in6&>(addr).sin6_port
                                          : reinterpret_cast<const sockaddr_in&>(addr).sin_port);
}

// Polls 'reached' on the table of the sockets every ms until it holds or 'timeout' elapsed.
template <class Reached>
bool WaitForTcpTable(std::chrono::milliseconds timeout, Reached reached) {
  for (const auto deadline = std::chrono::steady_clock::now() + timeout;; std::this_thread::sleep_for(1ms)) {
    if (reached(ListTcpSockets())) {
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
  }
}

}  // namespace

bool WaitForPeerToLeaveEstablished(NativeHandle fd, std::chrono::milliseconds timeout) {
  sockaddr_storage local{};
  sockaddr_storage peer{};
  if (!GetLocalAddress(fd, local) || !GetPeerAddress(fd, peer)) {
    ThrowSystemError("Unable to get the addresses of the connection");
  }
  // The socket of the peer: its ports are the ones of 'fd', swapped.
  const uint16_t peerPort = PortOf(peer);
  const uint16_t localPort = PortOf(local);
  const auto isPeer = [peerPort, localPort](const TcpSocketEntry& entry) {
    return entry.localPort == peerPort && entry.remotePort == localPort;
  };
  // The kernel lists the connection as soon as it is established, whether the server accepted it or not.
  if (!std::ranges::any_of(ListTcpSockets(), isPeer)) {
    throw std::runtime_error("The connection is not listed in the kernel tables of the TCP sockets");
  }
  return WaitForTcpTable(timeout, [&isPeer](const vector<TcpSocketEntry>& sockets) {
    return std::ranges::none_of(
        sockets, [&isPeer](const TcpSocketEntry& entry) { return isPeer(entry) && entry.state == kTcpEstablished; });
  });
}

bool WaitForConnectionInProgress(uint16_t port, bool inProgress, std::chrono::milliseconds timeout) {
  return WaitForTcpTable(timeout, [port, inProgress](const vector<TcpSocketEntry>& sockets) {
    return std::ranges::any_of(sockets, [port](const TcpSocketEntry& entry) {
             return entry.remotePort == port && entry.state == kTcpSynSent;
           }) == inProgress;
  });
}
#endif

std::string toLower(std::string input) {
  tolower(input.data(), input.size());

  return input;
}

std::string SleepIntoNextSecond() {
  const SysTimePoint target = std::chrono::floor<std::chrono::seconds>(SysClock::now()) + 1050ms;
  std::this_thread::sleep_until(target);
  std::string date(RFC7231DateStrLen, '\0');
  TimeToStringRFC7231(target, date.data());
  return date;
}

// Very small HTTP/1.1 response parser (not resilient to all malformed cases, just for test consumption)
std::optional<ParsedResponse> parseResponse(std::string_view raw) {
  ParsedResponse pr;
  std::size_t pos = raw.find(http::CRLF);
  if (pos == std::string_view::npos) {
    return std::nullopt;
  }
  std::string_view statusLine = raw.substr(0, pos);
  // Expect: HTTP/1.1 <code> <reason>
  auto firstSpace = statusLine.find(' ');
  if (firstSpace == std::string_view::npos) {
    return std::nullopt;
  }
  auto codeEnd = statusLine.find(' ', firstSpace + 1);
  if (codeEnd == std::string_view::npos) {
    pr.reason.clear();
  } else {
    pr.reason = statusLine.substr(codeEnd + 1);
  }
  pr.statusCode = static_cast<http::StatusCode>(read3(statusLine.data() + firstSpace + 1));
  std::size_t headerEnd = raw.find(http::DoubleCRLF, pos + http::CRLF.size());
  if (headerEnd == std::string_view::npos) {
    return std::nullopt;
  }
  pr.headersRaw = raw.substr(0, headerEnd + http::DoubleCRLF.size());
  std::size_t cursor = pos + http::CRLF.size();
  while (cursor < headerEnd) {
    std::size_t lineEnd = raw.find(http::CRLF, cursor);
    if (lineEnd == std::string_view::npos || lineEnd > headerEnd) {
      break;
    }
    std::string_view line = raw.substr(cursor, lineEnd - cursor);
    cursor = lineEnd + http::CRLF.size();
    if (line.empty()) {
      break;
    }
    auto colon = line.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    std::string_view key = line.substr(0, colon);
    // skip space after colon if present
    std::size_t valueStart = colon + 1;
    if (valueStart < line.size() && line[valueStart] == ' ') {
      ++valueStart;
    }
    std::string_view value = line.substr(valueStart);
    pr.headers.insert_or_assign(std::string(key), std::string(value));
  }
  pr.chunked = false;
  auto teIt = pr.headers.find(http::TransferEncoding.get());
  if (teIt != pr.headers.end() && toLower(teIt->second).contains("chunked")) {
    pr.chunked = true;
  }
  std::string_view bodyRaw = raw.substr(headerEnd + http::DoubleCRLF.size());
  if (!pr.chunked) {
    pr.body = std::move(bodyRaw);
    pr.plainBody = pr.body;
    return pr;
  }
  // De-chunk (simple algorithm; ignores trailers)
  std::size_t bpos = 0;
  while (bpos < bodyRaw.size()) {
    std::size_t lineEnd = bodyRaw.find(http::CRLF, bpos);
    if (lineEnd == std::string_view::npos) {
      break;
    }
    std::string_view lenHex = bodyRaw.substr(bpos, lineEnd - bpos);
    bpos = lineEnd + http::CRLF.size();
    // lenHex may include chunk extensions (e.g. "4;ext=val"). Trim at first ';'.
    auto semipos = lenHex.find(';');
    std::string_view lenOnly = (semipos == std::string_view::npos) ? lenHex : lenHex.substr(0, semipos);
    // Parse hex using std::from_chars for robustness (no locale, fast).
    std::size_t chunkLen = 0;
    auto fc = std::from_chars(lenOnly.data(), lenOnly.data() + lenOnly.size(), chunkLen, 16);
    if (fc.ec != std::errc() || chunkLen == 0) {
      // Either parse error or terminating 0 chunk -> stop dechunking
      break;
    }
    if (bpos + chunkLen > bodyRaw.size()) {
      break;  // malformed / truncated
    }
    pr.body.append(bodyRaw.data() + bpos, chunkLen);
    bpos += chunkLen;
    // expect CRLF
    if (bpos + http::CRLF.size() > bodyRaw.size()) {
      break;
    }
    bpos += http::CRLF.size();  // skip CRLF
  }
  pr.plainBody = pr.body;
  return pr;
}

ParsedResponse parseResponseOrThrow(std::string_view raw) {
  auto prOpt = parseResponse(raw);
  if (!prOpt) {
    throw std::runtime_error("parseResponse: failed to parse response");
  }
  return *prOpt;
}

void setRecvTimeout(NativeHandle fd, SysDuration timeout) {
  const int timeoutMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count());
#ifdef AERONET_WINDOWS
  DWORD tv = static_cast<DWORD>(timeoutMs);
  if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv)) == SOCKET_ERROR) {
#else
  // NOLINTNEXTLINE(misc-include-cleaner) from <sys/time.h>
  struct timeval tv{
      static_cast<decltype(timeval::tv_sec)>(timeoutMs / 1000),
      static_cast<decltype(timeval::tv_usec)>((timeoutMs % 1000) * 1000),
  };
  // NOLINTNEXTLINE(misc-include-cleaner) sys/socket.h is the correct header for SOL_SOCKET and SO_RCVTIMEO
  if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == -1) {
#endif
    ThrowSystemError("Error from setRecvTimeout");
  }
}

void setSendTimeout(NativeHandle fd, SysDuration timeout) {
  const int timeoutMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count());
#ifdef AERONET_WINDOWS
  DWORD tv = static_cast<DWORD>(timeoutMs);
  if (::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv)) == SOCKET_ERROR) {
#else
  // NOLINTNEXTLINE(misc-include-cleaner) from <sys/time.h>
  struct timeval tv{
      static_cast<decltype(timeval::tv_sec)>(timeoutMs / 1000),
      static_cast<decltype(timeval::tv_usec)>((timeoutMs % 1000) * 1000),
  };
  // NOLINTNEXTLINE(misc-include-cleaner) sys/socket.h is the correct header for SOL_SOCKET and SO_SNDTIMEO
  if (::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == -1) {
#endif
    ThrowSystemError("Error from setSendTimeout");
  }
}

namespace {

// Binds the socket 'fd' to an ephemeral port of 127.0.0.1, and returns it.
uint16_t BindLoopback(NativeHandle fd) {
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t addrLen = sizeof(addr);  // NOLINT(misc-include-cleaner) sys/socket.h is the correct header
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), addrLen) != 0 ||
      ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &addrLen) != 0) {
    ThrowSystemError("Unable to bind a socket to 127.0.0.1");
  }
  return ntohs(addr.sin_port);
}

BaseFd NewStreamSocket() {
#ifdef AERONET_WINDOWS
  EnsureWinsockInitialized();
#endif
  BaseFd socket(::socket(AF_INET, SOCK_STREAM, 0));
  if (!socket) {
    ThrowSystemError("Error from ::socket");
  }
  return socket;
}

}  // namespace

RefusingPort::RefusingPort() {
  const BaseFd socket = NewStreamSocket();
  _port = BindLoopback(socket.fd());
}

StalledListener::StalledListener() : _listener(NewStreamSocket()), _port(BindLoopback(_listener.fd())) {
  if (::listen(_listener.fd(), 1) != 0) {
    ThrowSystemError("Unable to listen");
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(_port);
  for (BaseFd& queued : _queued) {
    queued = NewStreamSocket();
    if (::connect(queued.fd(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
      ThrowSystemError("Unable to fill the accept queue");
    }
  }
}

NativeHandle StalledListener::release(std::chrono::milliseconds timeout) {
  setRecvTimeout(_listener.fd(), timeout);  // bounds accept() too
  for (BaseFd& accepted : _accepted) {
    accepted = BaseFd(::accept(_listener.fd(), nullptr, nullptr));
    if (!accepted) {
      ThrowSystemError("No connection accepted");
    }
  }
  return _accepted[std::size(_accepted) - 1U].fd();
}

LoopbackPeer::LoopbackPeer(int bufferSize) {
#ifdef AERONET_WINDOWS
  EnsureWinsockInitialized();
#endif
  _listenSocket = BaseFd(::socket(AF_INET, SOCK_STREAM, 0));
  if (!_listenSocket) {
    ThrowSystemError("Error from ::socket");
  }
  // Set before listen(): the accepted connection inherits them, and its TCP window scale is negotiated at connection.
  if (bufferSize > 0) {
    SetReceiveBufferSize(_listenSocket.fd(), bufferSize);
#ifdef AERONET_WINDOWS
    if (::setsockopt(_listenSocket.fd(), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bufferSize),
                     sizeof(bufferSize)) == SOCKET_ERROR) {
#else
    // NOLINTNEXTLINE(misc-include-cleaner) sys/socket.h is the correct header for SOL_SOCKET and SO_SNDBUF
    if (::setsockopt(_listenSocket.fd(), SOL_SOCKET, SO_SNDBUF, &bufferSize, sizeof(bufferSize)) == -1) {
#endif
      ThrowSystemError("Error from setsockopt(SO_SNDBUF)");
    }
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t addrLen = sizeof(addr);  // NOLINT(misc-include-cleaner) sys/socket.h is the correct header
  if (::bind(_listenSocket.fd(), reinterpret_cast<sockaddr*>(&addr), addrLen) != 0 ||
      ::listen(_listenSocket.fd(), 1) != 0 ||
      ::getsockname(_listenSocket.fd(), reinterpret_cast<sockaddr*>(&addr), &addrLen) != 0) {
    ThrowSystemError("Error while setting up the loopback peer listener");
  }
  _port = ntohs(addr.sin_port);
  if (!SetNonBlocking(_listenSocket.fd())) {
    ThrowSystemError("Unable to set the loopback peer listener non-blocking");
  }
}

NativeHandle LoopbackPeer::accept(std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!_connection) {
    _connection = BaseFd(::accept(_listenSocket.fd(), nullptr, nullptr));
    if (!_connection) {
      if (std::chrono::steady_clock::now() >= deadline) {
        ThrowSystemError("No connection accepted by the loopback peer");
      }
      std::this_thread::sleep_for(1ms);
    }
  }
  if (!SetNonBlocking(_connection.fd())) {
    ThrowSystemError("Unable to set the loopback peer connection non-blocking");
  }
  SetNoSigPipe(_connection.fd());  // macOS: a send after the tunnel closed fails with EPIPE, not SIGPIPE
  return _connection.fd();
}

std::size_t WriteUntilStalled(NativeHandle fd, std::size_t maxBytes, std::chrono::milliseconds stallTime) {
  static constexpr std::size_t kWriteChunkSize = 64UL << 10U;
  const std::string chunk(kWriteChunkSize, 'w');
  std::size_t written = 0;
  auto lastProgress = std::chrono::steady_clock::now();
  while (written < maxBytes) {
    const auto nb = SafeSend(fd, chunk.data(), std::min(kWriteChunkSize, maxBytes - written));
    if (nb > 0) {
      written += static_cast<std::size_t>(nb);
      lastProgress = std::chrono::steady_clock::now();
      continue;
    }
    if (nb < 0 && LastSystemError() != error::kWouldBlock && LastSystemError() != error::kInterrupted) {
      ThrowSystemError("Error from send in WriteUntilStalled");
    }
    if (std::chrono::steady_clock::now() - lastProgress >= stallTime) {
      break;
    }
    std::this_thread::sleep_for(1ms);
  }
  return written;
}

std::size_t ReceiveAndDiscard(NativeHandle fd, std::size_t nbBytes, std::chrono::milliseconds timeout) {
  char buf[1UL << 16U];
  std::size_t received = 0;
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (received < nbBytes && std::chrono::steady_clock::now() < deadline) {
    const std::size_t len = std::min(sizeof(buf), nbBytes - received);
#ifdef AERONET_WINDOWS
    const auto nb = ::recv(fd, buf, static_cast<int>(len), 0);
#else
    const auto nb = ::recv(fd, buf, len, 0);
#endif
    if (nb == 0) {
      break;
    }
    if (nb > 0) {
      received += static_cast<std::size_t>(nb);
    } else {
      std::this_thread::sleep_for(1ms);  // nothing yet (non-blocking socket, or receive timeout): retry
    }
  }
  return received;
}

void SetReceiveBufferSize(NativeHandle fd, int receiveBufferSize) {
#ifdef AERONET_WINDOWS
  if (::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&receiveBufferSize),
                   sizeof(receiveBufferSize)) == SOCKET_ERROR) {
#else
  // NOLINTNEXTLINE(misc-include-cleaner) sys/socket.h is the correct header for SOL_SOCKET and SO_RCVBUF
  if (::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receiveBufferSize, sizeof(receiveBufferSize)) == -1) {
#endif
    ThrowSystemError("Error from SetReceiveBufferSize");
  }
}

std::string buildRequest(const RequestOptions& opt) {
  std::string req;
  req.reserve(256 + opt.body.size());
  req.append(opt.method).append(" ").append(opt.target).append(" HTTP/1.1\r\n");
  req.append("Host: ").append(opt.host).append(http::CRLF);
  req.append("Connection: ").append(opt.connection).append(http::CRLF);
  for (auto& header : opt.headers) {
    req.append(header.first).append(http::HeaderSep).append(header.second).append(http::CRLF);
  }
  if (!opt.body.empty()) {
    bool haveCL = false;
    for (auto& header : opt.headers) {
      if (header.first.size() == http::ContentLength.size() - 1 &&
          // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
          std::equal(header.first.begin(), header.first.end(), http::ContentLength.data(),
                     [](char chA, char chB) { return aeronet::tolower(chA) == aeronet::tolower(chB); })) {
        haveCL = true;
        break;
      }
    }
    if (!haveCL) {
      req.append("Content-Length: ").append(std::to_string(opt.body.size())).append(http::CRLF);
    }
  }
  req.append(http::CRLF);
  req.append(opt.body);
  return req;
}

std::optional<std::string> request(uint16_t port, const RequestOptions& opt) {
  ClientConnection cnx(port);
  auto fd = cnx.fd();
  auto reqStr = buildRequest(opt);

  sendAll(fd, reqStr);

  return recvUntilClosed(fd, opt.recvTimeout);
}

EncodingAndBody extractContentEncodingAndBody(std::string_view raw) {
  EncodingAndBody out;
  // Find header/body separator
  auto sep = raw.find(http::DoubleCRLF);
  if (sep == std::string_view::npos) {
    // No headers found: treat entire raw as body
    out.body.assign(raw);
    out.contentEncoding = std::string_view{};
    return out;
  }
  std::string_view headers = raw.substr(0, sep);
  std::string_view body = raw.substr(sep + http::DoubleCRLF.size());

  // Find Content-Encoding header (case-insensitive search for the header name)
  // We'll do a simple search for "Content-Encoding:" / "content-encoding:" and then extract the value.
  auto pos = headers.find("Content-Encoding:");
  if (pos == std::string_view::npos) {
    pos = headers.find("content-encoding:");
  }
  if (pos != std::string_view::npos) {
    // Find line end
    auto lineEnd = headers.find('\r', pos);
    if (lineEnd == std::string_view::npos) {
      lineEnd = headers.size();
    }
    auto valueStart = headers.find_first_not_of(" \t", pos + sizeof("Content-Encoding:") - 1);
    if (valueStart != std::string_view::npos && valueStart < lineEnd) {
      out.contentEncoding = headers.substr(valueStart, lineEnd - valueStart);
    }
  }

  // De-chunk if needed (look for Transfer-Encoding: chunked header)
  bool isChunked = false;
  auto tePos = headers.find("Transfer-Encoding:");
  if (tePos == std::string_view::npos) {
    tePos = headers.find("transfer-encoding:");
  }
  if (tePos != std::string_view::npos) {
    // crude check for "chunked" substring on the same header line
    auto lineEnd = headers.find('\r', tePos);
    std::string_view val =
        (lineEnd == std::string_view::npos) ? headers.substr(tePos) : headers.substr(tePos, lineEnd - tePos);
    if (val.contains("chunked") || val.contains("Chunked")) {
      isChunked = true;
    }
  }

  if (isChunked) {
    out.body = dechunk(body);
  } else {
    out.body.assign(body);
  }

  // If a content-encoding was present, try to decompress the body now so callers
  // receive the uncompressed payload. We do best-effort decompression and fall
  // back to the original bytes on failure.
  if (!out.contentEncoding.empty()) {
    std::string encLower = toLower(std::string(out.contentEncoding));

#ifdef AERONET_ENABLE_ZLIB
    if (encLower.contains("gzip") || encLower.contains("deflate")) {
      RawChars tmp;
      ZlibDecoder decoder(encLower.contains("gzip") ? ZlibVariant::gzip : ZlibVariant::deflate);
      if (decoder.decompressFull(out.body,
                                 /*maxDecompressedBytes=*/1UL << 20U,
                                 /*decoderChunkSize=*/65536, tmp)) {
        out.body.assign(tmp.data(), tmp.data() + tmp.size());
        return out;
      }
    }
#endif

#ifdef AERONET_ENABLE_ZSTD
    if (encLower.contains("zstd")) {
      RawChars tmp;
      ZstdDecoder decoder;
      if (decoder.decompressFull(out.body, /*maxDecompressedBytes=*/1UL << 20U,
                                 /*decoderChunkSize=*/65536, tmp)) {
        out.body.assign(tmp.data(), tmp.data() + tmp.size());
        return out;
      }
    }
#endif

#ifdef AERONET_ENABLE_BROTLI
    if (encLower.contains("br")) {
      RawChars tmp;
      BrotliDecoder decoder;
      if (decoder.decompressFull(out.body, /*maxDecompressedBytes=*/1UL << 20U,
                                 /*decoderChunkSize=*/65536, tmp)) {
        out.body.assign(tmp.data(), tmp.data() + tmp.size());
        return out;
      }
    }
#endif
    throw std::invalid_argument("Unknown content encoding");
  }
  return out;
}

// Convenience wrapper that throws std::runtime_error on failure instead of returning std::nullopt.
// This simplifies test code by eliminating explicit ASSERT checks for has_value(); gtest will treat
// uncaught exceptions as test failures with the diagnostic message.
std::string requestOrThrow(uint16_t port, const RequestOptions& opt) {
  auto resp = request(port, opt);
  if (!resp.has_value()) {
    throw std::runtime_error("requestOrThrow: request failed (socket/connect/send/recv) ");
  }
  return std::move(*resp);
}

bool AttemptConnect(uint16_t port) {
  Socket sock(Socket::Type::Stream);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return ::connect(sock.fd(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
}

bool WaitForPeerClose(NativeHandle fd, std::chrono::milliseconds timeout) {
  return RecvUntilEnd(fd, timeout).end != ReceivedUntilEnd::End::TimedOut;
}

bool WaitForListenerClosed(uint16_t port, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (!AttemptConnect(port)) {
      log::info("Confirmed listener on port {} is closed", port);
      return true;
    }
    std::this_thread::sleep_for(5ms);  // NOLINT(misc-include-cleaner) include chrono is there
  }
  return !AttemptConnect(port);
}

std::string SimpleGetRequest(std::string_view target, std::string_view connectionHeader) {
  std::string req;
  req.reserve(128);
  req.append("GET ").append(target).append(" HTTP/1.1\r\n");
  req.append("Host: localhost\r\n");
  req.append("Connection: ").append(connectionHeader).append("\r\n");
  req.append("Content-Length: 0\r\n\r\n");
  return req;
}

std::string getHeader(const ParsedResponse& resp, std::string_view key) {
  const auto it = resp.headers.find(key);
  if (it == resp.headers.end()) {
    return {};
  }
  return it->second;
}

}  // namespace aeronet::test
