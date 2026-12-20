// aeronet-lan-server: the server of the LAN tests, run on another host than their client (lan_test). See
// docs/development/testing.md#lan-tests.
#include <sys/resource.h>

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string_view>
#include <system_error>

#include "aeronet/signal-handler.hpp"
#include "lan-server.hpp"

namespace {

constexpr uint16_t kDefaultPort = 18080;
constexpr uint16_t kDefaultTlsPort = 18443;
// Below this locked memory limit, the MSG_ZEROCOPY sends of a few connections at once fail with ENOBUFS.
constexpr rlim_t kMinRecommendedMemlock = 64UL << 20U;

void PrintUsage(const char* program) {
  std::cout << "Usage: " << program << " [--port N] [--tls-port N] [--no-tls] [--file-dir DIR]\n"
            << "  --port N        cleartext listener (HTTP/1.1, h2c, WebSocket), default " << kDefaultPort << "\n"
            << "  --tls-port N    TLS listener (HTTP/1.1, h2, self-signed certificate), default " << kDefaultTlsPort
            << "\n"
            << "  --no-tls        no TLS listener\n"
            << "  --file-dir DIR  where to create the directory of the served files, default /dev/shm\n";
}

bool ParsePort(std::string_view text, uint16_t& port) {
  const char* pBeg = text.data();
  const char* pEnd = pBeg + text.size();
  const auto [ptr, errc] = std::from_chars(pBeg, pEnd, port);
  return !text.empty() && errc == std::errc{} && ptr == pEnd;
}

void WarnOnLowLockedMemoryLimit() {
  rlimit memlock{};
  if (::getrlimit(RLIMIT_MEMLOCK, &memlock) == 0 && memlock.rlim_cur != RLIM_INFINITY &&
      memlock.rlim_cur < kMinRecommendedMemlock) {
    std::cout << "Warning: the locked memory limit (RLIMIT_MEMLOCK) is " << (memlock.rlim_cur >> 10U)
              << " KiB: the MSG_ZEROCOPY sends of a few connections at once fail with ENOBUFS (the server then copies "
                 "for a second). Raise it, to 1 GiB for instance ('ulimit -l 1048576' with a hard limit allowing it, "
                 "set in /etc/security/limits.d/ or by LimitMEMLOCK= of systemd).\n";
  }
}

}  // namespace

int main(int argc, char** argv) {
  aeronet::lan::LanServerOptions options;
  options.port = kDefaultPort;
  options.tlsPort = kDefaultTlsPort;
  for (int idx = 1; idx < argc; ++idx) {
    const std::string_view arg(argv[idx]);
    const bool hasValue = idx + 1 < argc;
    // NOLINTNEXTLINE(bugprone-branch-clone)
    if (arg == "--port" && hasValue && ParsePort(argv[idx + 1], options.port)) {
      ++idx;
    } else if (arg == "--tls-port" && hasValue && ParsePort(argv[idx + 1], options.tlsPort)) {
      ++idx;
    } else if (arg == "--no-tls") {
      options.enableTls = false;
    } else if (arg == "--file-dir" && hasValue) {
      options.fileBaseDir = argv[++idx];
    } else {
      PrintUsage(argv[0]);
      return arg == "--help" || arg == "-h" ? EXIT_SUCCESS : EXIT_FAILURE;
    }
  }

  // SIGINT and SIGTERM drain the listeners, then run() returns.
  aeronet::SignalHandler::Enable();
  try {
    aeronet::lan::LanServer server(options);
    std::cout << "aeronet LAN test server: cleartext port " << server.port();
    if (server.tlsPort() != 0) {
      std::cout << ", TLS port " << server.tlsPort();
    }
    std::cout << ", files in " << server.fileDir().string() << '\n' << std::flush;
    WarnOnLowLockedMemoryLimit();
    server.run();
  } catch (const std::exception& ex) {
    std::cerr << "Error: " << ex.what() << '\n';
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
