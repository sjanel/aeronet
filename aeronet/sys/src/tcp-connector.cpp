#include "aeronet/tcp-connector.hpp"

#ifdef AERONET_WINDOWS
#include <ws2tcpip.h>
// After ws2tcpip.h, which defines the types it uses
#include <mstcpip.h>
#else
#include <netdb.h>
#include <sys/socket.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>

#include "aeronet/address-space.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/decimal-writer.hpp"
#include "aeronet/event.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/ndigits.hpp"
#include "aeronet/safe-cast.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/system-error-message.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/temp-const-char-string.hpp"

namespace aeronet {

namespace {

#ifdef AERONET_WINDOWS
// Whether Windows is 10 version 1709 (build 16299) or later. The version helpers of the SDK depend on the manifest of
// the application, unlike RtlGetVersion().
bool IsWindows10Version1709OrLater() noexcept {
  using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
  const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  const auto rtlGetVersion =
      ntdll == nullptr ? nullptr : reinterpret_cast<RtlGetVersionFn>(::GetProcAddress(ntdll, "RtlGetVersion"));
  OSVERSIONINFOW version{};
  version.dwOSVersionInfoSize = sizeof(version);
  return rtlGetVersion != nullptr && rtlGetVersion(&version) == 0 &&
         (version.dwMajorVersion > 10 || (version.dwMajorVersion == 10 && version.dwBuildNumber >= 16299));
}

// Makes a refused connect of 'fd' fail at once: by default, Windows retries it for about 2 s, even on a loopback
// address, before the fallback from the ::1 of "localhost" to 127.0.0.1.
void DisableConnectRetries(NativeHandle fd) noexcept {
  // Earlier versions would retry for about 2 minutes instead.
  static const bool kIsSupported = IsWindows10Version1709OrLater();
  if (!kIsSupported) {
    return;
  }
  TCP_INITIAL_RTO_PARAMETERS params{};
  params.Rtt = TCP_INITIAL_RTO_DEFAULT_RTT;
  params.MaxSynRetransmissions = TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS;
  DWORD nbBytesReturned = 0;
  if (::WSAIoctl(fd, SIO_TCP_INITIAL_RTO, &params, sizeof(params), nullptr, 0, &nbBytesReturned, nullptr, nullptr) !=
      0) {
    const int err = LastSystemError();
    log::warn("ConnectTCP: unable to disable the connect retries of socket # {}: err={}, msg={}", fd, err,
              SystemErrorMessage(err));
  }
}
#endif

// Outcome of waiting for a single non-blocking connect() to resolve.
enum class ConnectWait : uint8_t { Connected, Failed, TimedOut };

// Block until a pending non-blocking connect on `fd` completes, fails, or the deadline elapses.
// SO_ERROR disambiguates a writable-but-refused socket (POLLOUT is also raised on connect failure).
ConnectWait WaitForConnectCompletion(NativeHandle fd, std::chrono::steady_clock::time_point deadline) {
  while (true) {
    const auto now = std::chrono::steady_clock::now();
    const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    if (remainingMs < 1) {
      return ConnectWait::TimedOut;
    }
    const int timeoutMs =
        static_cast<int>(std::min<decltype(remainingMs)>(std::numeric_limits<int>::max(), remainingMs));
    const int64_t events = PollSocket(fd, EventOut, timeoutMs);
    if (events < 0) {
      if (LastSystemError() == error::kInterrupted) {
        continue;  // signal interruption: re-arm with the remaining budget
      }
      return ConnectWait::Failed;
    }
    if (events == 0) {
      return ConnectWait::TimedOut;
    }
    return GetSocketError(fd) == 0 ? ConnectWait::Connected : ConnectWait::Failed;
  }
}

}  // namespace

void AddrInfoDeleter::operator()(addrinfo* addresses) const noexcept { ::freeaddrinfo(addresses); }

AddrInfoPtr ResolveTCP(std::span<char> host, uint16_t port, int family) {
#ifdef AERONET_WINDOWS
  EnsureWinsockInitialized();
#endif
  addrinfo* res = nullptr;

  char portStr[std::numeric_limits<uint16_t>::digits10 + 2];
  *WriteUInt(portStr, port, ndigits(port)) = '\0';

  addrinfo hints{};
  hints.ai_family = family;
  hints.ai_socktype = SOCK_STREAM;

  // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
  const int gai = ::getaddrinfo(TempCStr(host.data(), SafeCast<uint32_t>(host.size())).c_str(), portStr, &hints, &res);
  AddrInfoPtr addresses(res);
  if (gai != 0) [[unlikely]] {
    log::error("ResolveTCP: getaddrinfo('{}', '{}') failed: {}", std::string_view(host), portStr, ::gai_strerror(gai));
    addresses.reset();
  }
  return addresses;
}

bool IsNumericHost(std::string_view host) noexcept {
  sockaddr_storage addr;
  return ParseAddress(host, addr);
}

ConnectResult ConnectTCP(std::span<char> host, uint16_t port, int family, int connectTimeoutMs,
                         AddressSpace minAddressSpace) {
  const AddrInfoPtr addresses = ResolveTCP(host, port, family);
  if (!addresses) [[unlikely]] {
    return {};
  }
  return ConnectTCP(*addresses, connectTimeoutMs, minAddressSpace);
}

ConnectResult StartConnectTCP(const addrinfo*& pAddress, AddressSpace minAddressSpace) {
  ConnectResult connectResult;
  bool tried = false;
  for (; pAddress != nullptr; pAddress = pAddress->ai_next) {
    const addrinfo& address = *pAddress;
    connectResult.addressSpace = AddressSpaceOf(*address.ai_addr);
    if (connectResult.addressSpace < minAddressSpace) {
      log::debug("ConnectTCP: address of family {} skipped: less public than allowed", address.ai_family);
      continue;
    }
    tried = true;
    connectResult.cnx =
        Connection(CreateNonBlockingSocket(address.ai_family, address.ai_socktype, address.ai_protocol));
    if (!connectResult.cnx) [[unlikely]] {
      const int saved = LastSystemError();
      log::error("ConnectTCP: socket() failed for addrinfo entry (family={}, socktype={}, protocol={}): err={}, msg={}",
                 address.ai_family, address.ai_socktype, address.ai_protocol, saved, SystemErrorMessage(saved));
      if (saved == error::kTooManyFiles || saved == ENFILE) {
        pAddress = nullptr;  // no point in continuing
        break;
      }
      continue;
    }

#ifdef AERONET_WINDOWS
    if (connectResult.addressSpace == AddressSpace::Loopback) {
      DisableConnectRetries(connectResult.cnx.fd());
    }
    if (::connect(connectResult.cnx.fd(), address.ai_addr, static_cast<int>(address.ai_addrlen)) == 0) {
#else
    if (::connect(connectResult.cnx.fd(), address.ai_addr, address.ai_addrlen) == 0) {
#endif
      connectResult.status = ConnectResult::Status::Connected;  // immediately
      return connectResult;
    }

    const int connectErr = LastSystemError();
    switch (connectErr) {
      case error::kWouldBlock:
        // Windows returns WSAEWOULDBLOCK (10035) from connect() on a non-blocking socket;
        // Linux/macOS return EINPROGRESS instead. Both mean "connection in progress".
        [[fallthrough]];
      case error::kInProgress:
        [[fallthrough]];
      case error::kAlready:
        // EALREADY: a previous non-blocking connect is already in progress on this socket
        connectResult.status = ConnectResult::Status::Pending;
        return connectResult;  // completion signalled by the event loop or poll()
      case error::kInterrupted:
        // Interrupted system call; treat as transient and try next address
        break;
      default:
        log::error(
            "ConnectTCP: connect() failed for addrinfo entry (family={}, socktype={}, protocol={}): err={}, msg={}",
            address.ai_family, address.ai_socktype, address.ai_protocol, connectErr, SystemErrorMessage(connectErr));
        break;
    }
  }
  // No candidate connected: never hand back a half-open / last-attempted socket on failure.
  connectResult.cnx = {};
  connectResult.status = tried ? ConnectResult::Status::Failed : ConnectResult::Status::Blocked;
  return connectResult;
}

ConnectResult ConnectTCP(const addrinfo& addresses, int connectTimeoutMs, AddressSpace minAddressSpace) {
  // When connectTimeoutMs > 0 the caller wants a fully-established socket: each pending connect is driven
  // to completion here so a failed candidate (e.g. localhost's ::1 against an IPv4-only server) falls back
  // to the next one. The budget is shared across all candidates.
  const bool blockingFallback = connectTimeoutMs > 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(connectTimeoutMs);

  bool tried = false;
  for (const addrinfo* pAddress = &addresses;; pAddress = pAddress->ai_next) {
    ConnectResult connectResult = StartConnectTCP(pAddress, minAddressSpace);
    if (connectResult.failed()) {
      if (tried) {
        // Only the addresses that follow the last one tried are blocked.
        connectResult.status = ConnectResult::Status::Failed;
      }
      if (connectResult.status == ConnectResult::Status::Failed) {
        log::error("ConnectTCP: failed to connect to any addrinfo entry");
      } else {
        log::debug("ConnectTCP: every address is less public than allowed");
      }
      return connectResult;
    }
    tried = true;
    if (connectResult.status == ConnectResult::Status::Connected || !blockingFallback) {
      return connectResult;  // connected, or pending for the caller to drive via its own event loop
    }
    switch (WaitForConnectCompletion(connectResult.cnx.fd(), deadline)) {
      case ConnectWait::Connected:
        connectResult.status = ConnectResult::Status::Connected;
        return connectResult;
      case ConnectWait::TimedOut:
        log::error("ConnectTCP: connect() timed out for addrinfo entry (family={}, socktype={}, protocol={})",
                   pAddress->ai_family, pAddress->ai_socktype, pAddress->ai_protocol);
        connectResult.cnx = {};
        connectResult.status = ConnectResult::Status::Failed;
        return connectResult;
      default:
        break;  // close this socket and try the next candidate
    }
  }
}

}  // namespace aeronet
