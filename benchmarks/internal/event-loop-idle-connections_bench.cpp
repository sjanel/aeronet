// Cost of the event loop per ready connection, according to the connections registered besides them: on every platform,
// the idle ones should cost nothing.
//
// In each iteration, a byte is sent to some of the connections, then the loop polls until it was reported and read for
// each of them. The time includes these sends and reads.
#include <benchmark/benchmark.h>

#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>

#include "aeronet/adaptive-poll-timeout.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/event.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/socket.hpp"
#include "aeronet/tcp-connector.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_WINDOWS
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

namespace aeronet {
namespace {

struct Pairs {
  explicit Pairs(uint32_t nbPairs) {
    uint16_t port = 0;
    Socket listener(Socket::Type::Stream);
    listener.bindAndListen(false, port);
    watched.reserve(nbPairs);
    peers.reserve(nbPairs);
    for (uint32_t pos = 0; pos < nbPairs; ++pos) {
      char host[] = "127.0.0.1";
      ConnectResult connected = ConnectTCP(std::span<char>(host, sizeof(host) - 1U), port);
      sockaddr_storage peerAddress{};
      Connection accepted(listener, peerAddress);
      if (connected.failed() || !accepted) {
        throw std::runtime_error("unable to connect (limit of open descriptors?)");
      }
      SetTcpNoDelay(accepted.fd());
      loop.addOrThrow(EventLoop::EventFd{connected.cnx.fd(), EventIn});
      watched.push_back(std::move(connected.cnx));
      peers.push_back(std::move(accepted));
    }
  }

  EventLoop loop{PollTimeoutPolicy{.baseTimeout = std::chrono::seconds{1}}};
  vector<Connection> watched;
  vector<Connection> peers;
};

void BM_PollReadyAmongIdle(benchmark::State& state) {
  const auto nbReady = static_cast<uint32_t>(state.range(0));
  const auto nbConnections = nbReady + static_cast<uint32_t>(state.range(1));
  const auto pPairs = std::make_unique<Pairs>(nbConnections);
  // Spread among all the connections.
  const uint32_t step = nbConnections / nbReady;
  uint32_t first = 0;
  for ([[maybe_unused]] auto iteration : state) {
    for (uint32_t pos = 0; pos < nbReady; ++pos) {
      static constexpr char kByte = 'x';
      SafeSend(pPairs->peers[(first + (pos * step)) % nbConnections].fd(), &kByte, 1);
    }
    ++first;
    for (uint32_t nbRead = 0; nbRead < nbReady;) {
      for (const EventLoop::EventFd event : pPairs->loop.poll()) {
        char byte;
        nbRead += ::recv(event.fd, &byte, 1, 0) == 1 ? 1U : 0U;
      }
    }
  }
  state.SetItemsProcessed(state.iterations() * nbReady);
}

BENCHMARK(BM_PollReadyAmongIdle)
    ->ArgNames({"ready", "idle"})
    ->ArgsProduct({{1, 100}, {0, 100, 1000, 5000}})
    ->Unit(benchmark::kMicrosecond)
    ->UseRealTime();

}  // namespace
}  // namespace aeronet

BENCHMARK_MAIN();
