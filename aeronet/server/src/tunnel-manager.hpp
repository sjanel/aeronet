#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/host-resolver.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/connection-io.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/internal/http1-pipeline.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/tcp-connector.hpp"
#include "aeronet/tunnel-bridge.hpp"
#include "aeronet/vector.hpp"
#include "pending-tunnel.hpp"

#ifdef AERONET_ENABLE_HTTP2
#include "aeronet/connection-state.hpp"
#endif

namespace aeronet::internal {

struct ServerContext;

// CONNECT tunnels of a SingleHttpServer (see docs/protocols/connect.md): their setup, with the background resolution
// of the target host names, the relay of their bytes in both directions, and their teardown. An HTTP/1.1 tunnel takes
// over its client connection, an HTTP/2 tunnel is a stream of its client connection: both relay to an upstream
// connection.
// Created for the first CONNECT request of a run of the server event loop, and destroyed when the loop stops: a
// server that does not tunnel pays nothing for them.
class TunnelManager {
 public:
  using ConnectionIt = ConnectionStorage::ConnectionIt;
  using LoopAction = Http1Pipeline::LoopAction;

  // Maximum number of CONNECT requests waiting for the resolution of their target: the next ones are answered 503.
  static constexpr std::size_t kMaxPendingTunnels = 256;

  explicit TunnelManager(ServerContext& ctx);

  // The tunnel manager of the server of 'ctx', created on first use.
  static TunnelManager& Of(ServerContext& ctx);

#ifdef AERONET_ENABLE_HTTP2
  // The bridge between the HTTP/2 handler of the client connection 'clientFd' and the tunnels of its streams.
  static std::unique_ptr<ITunnelBridge> MakeH2Bridge(ServerContext& ctx, NativeHandle clientFd);
#endif

  // Answer the HTTP/1.1 CONNECT request of the connection, ending at consumedBytes in its input buffer (the requests
  // served before it may precede it): the bytes erased from the input buffer once it is answered, when it waits for the
  // resolution of its target or for the connection to it (tunnelPending).
  LoopAction startHttp1Tunnel(ConnectionIt& cnxIt, std::size_t consumedBytes);

  // Tells whether target host names were resolved: completeResolvedTunnels() then completes their tunnels.
  [[nodiscard]] bool hasResolvedTargets() const noexcept { return _resolver.hasResolved(); }

  // Connect to the resolved targets, then answer their CONNECT requests.
  void completeResolvedTunnels();

  // Answer 504 to the CONNECT requests whose target is still not resolved at their deadline (keepAliveTimeout after
  // the request), forgetting their resolution.
  void expirePendingTunnels(std::chrono::steady_clock::time_point now);

  // Readable event on a tunnel endpoint (isTunneling()), or on an HTTP/1.1 client connection whose CONNECT tunnel is
  // pending (tunnelPending). stopOnShortRead: see SingleHttpServer::handleReadableClient() - false when the end of the
  // input may be pending, unreported (an event with a hang-up, coalesced with the last bytes).
  CloseStatus handleReadable(ConnectionIt cnxIt, bool stopOnShortRead);

  // Relay the input of an endpoint of an HTTP/1.1 tunnel (client or upstream) to its peer.
  CloseStatus relayInput(ConnectionIt cnxIt, bool stopOnShortRead);

  // Writable event on a tunnel endpoint: completes the connection to an upstream (answering the CONNECT request of an
  // HTTP/1.1 client), and writes the bytes buffered for the endpoint.
  CloseStatus handleWritable(ConnectionIt cnxIt);

  // The connection of a tunnel endpoint failed, no read telling it if its input ended before. What it sent until then
  // is still relayed (RFC 9110 §9.3.6): returns Close if it closes now, its HTTP/1.1 peer then writing these bytes
  // first (see closeTunnelsOf()), Keep for the upstream of an HTTP/2 tunnel still holding some for its stream.
  CloseStatus handleFailure(ConnectionIt cnxIt);

  // The bytes that 'cnxIt' had to write toward the other end of its tunnels (relayPausedByBacklog) are written: resume
  // the relays that stopped because of them. The HTTP/1.1 peer, or the upstreams of an HTTP/2 client connection, are
  // read again from the next event-loop iteration, and an HTTP/2 tunnel stream gets flow-control credit again.
  void resumeRelaysTowards(ConnectionIt cnxIt);

  // Close the other end of the tunnels of a closing connection (its peer endpoint, or the upstreams of its HTTP/2
  // streams), and forget the resolution of its CONNECT target. The peer of an HTTP/1.1 endpoint that ended its input
  // only closes once it wrote it.
  void closeTunnelsOf(ConnectionIt cnxIt);

  // Cancels the pending tunnel of an HTTP/1.1 client connection: the resolution of its target, or its upstream.
  void cancelHttp1Tunnel(ConnectionIt cnxIt);

  // Releases the upstreams still pointing to the client connection 'clientFd', closing on an exception: possibly not
  // linked to its tunnel yet, closeTunnelsOf() then ignores them.
  void releaseUpstreamsOf(NativeHandle clientFd);

 private:
#ifdef AERONET_ENABLE_HTTP2
  class H2Bridge;
#endif

  // A CONNECT request waiting for the connection to its target: answered once the connection completes (see
  // completeConnection()).
  struct ConnectingTunnel {
    // End of the HTTP/1.1 request in the input buffer of the client connection (see PendingTunnel::consumedBytes).
    std::size_t consumedBytes;
    NativeHandle clientFd;
    NativeHandle upstreamFd;
    // The stream of the HTTP/2 request, 0 for an HTTP/1.1 one.
    uint32_t streamId;
  };

  void establishHttp1Tunnel(ConnectionIt cnxIt, NativeHandle upstreamFd);
  void completeHttp1Tunnel(const PendingTunnel& pending);
  // Answers 504 to a CONNECT request (see expirePendingTunnels()).
  void expirePendingTunnel(const PendingTunnel& pending);
  // Marks the tunnel of the HTTP/1.1 client connection 'cnxIt' pending (until it is established or refused) or not.
  // Nothing is read from the connection meanwhile: its input is not watched either, which a level-triggered poller
  // (Windows) would report at each poll. Its hang-up is still reported (see handleReadable()).
  void setHttp1TunnelPending(ConnectionIt cnxIt, bool pending);
  // When the connection to the upstream of the HTTP/1.1 CONNECT request of 'cnxIt' (ending at consumedBytes in its
  // input buffer) is in progress, records it and returns true: the request is answered once it completes, the client
  // connection reading nothing meanwhile. Linked to its upstream, the client connection closes it if it closes first.
  bool waitForUpstreamConnect(ConnectionIt cnxIt, NativeHandle upstreamFd, std::size_t consumedBytes);
  // Answer 200 to the pending HTTP/1.1 CONNECT request of 'cnxIt', whose upstream is connected, then relay the tunnel
  // bytes received with it or since, from the end of this event-loop iteration.
  void acceptHttp1Tunnel(ConnectionIt cnxIt, NativeHandle upstreamFd, std::size_t consumedBytes);
  // Answer the pending HTTP/1.1 CONNECT request of the client connection 'clientFd' with an error. The connection
  // closes once the response is written, from the end of this event-loop iteration.
  void refuseHttp1Tunnel(NativeHandle clientFd, std::size_t consumedBytes, http::StatusCode statusCode,
                         std::string_view reason);
  // The non-blocking connection of the upstream 'cnxIt' completed (its writable event): answers the CONNECT request
  // waiting for it, 200 if it succeeded (its HTTP/2 stream then taking the bytes its client sent meanwhile, written by
  // the caller), 502 otherwise. Returns Close if it failed. Does nothing if it is still in progress (connectPending).
  CloseStatus completeConnection(ConnectionIt cnxIt);

  // Connect to a numeric host: getaddrinfo answers without any query (host names are resolved by resolveTarget()).
  NativeHandle connectUpstream(NativeHandle clientFd, std::string_view host, uint16_t port);
  // Connect to the resolved addresses of a target.
  NativeHandle connectUpstream(const PendingTunnel& pending);
  // Register the upstream connection of a tunnel of the client connection 'clientFd'. Inserting a connection may
  // invalidate the connection iterators. Returns kInvalidHandle on failure.
  NativeHandle registerUpstream(NativeHandle clientFd, ConnectResult&& cres);

  // Releases the upstream of a tunnel of a closing client connection, without notifying it: a TCP reset tells the
  // target that its tunnel failed (RFC 9113 §8.5).
  void releaseUpstream(NativeHandle upstreamFd);

  // Resolve the target host name of a CONNECT request (HTTP/2 stream, or HTTP/1.1 when streamId is 0) in the
  // background: getaddrinfo can block for seconds.
  void resolveTarget(NativeHandle clientFd, uint32_t streamId, std::size_t consumedBytes, std::string_view host,
                     uint16_t port);

  // Forward data to a tunnel endpoint, buffering what cannot be written yet. Returns false on a fatal transport error.
  bool forward(ConnectionIt targetIt, std::string_view data);
  // Same, moving the data out of sourceBuffer (swapped when possible, to avoid a copy).
  bool forward(ConnectionIt targetIt, RawChars& sourceBuffer);

  // Half-close the write side of a tunnel endpoint, once the bytes buffered for it are written. Closes the endpoint
  // (with its peer) on failure.
  void shutdownWrite(ConnectionIt peerIt);

  // Unlinks an endpoint of an HTTP/1.1 tunnel that is over from its peer. It closes once the bytes it still holds are
  // written, like a connection after its last response: keepAliveTimeout bounds their wait without progress. Returns
  // Close if it holds none.
  CloseStatus unlinkEndpoint(ConnectionIt cnxIt);

  // Reads the input of a tunnel endpoint into its input buffer, which is not watched anymore once its end is read. A
  // short read ends it only with stopOnShortRead.
  CloseStatus readInput(ConnectionIt cnxIt, std::size_t& bytesReadThisEvent, bool& hitEagain, bool stopOnShortRead);

#ifdef AERONET_ENABLE_HTTP2
  ITunnelBridge::TunnelSetup startH2Tunnel(NativeHandle clientFd, uint32_t streamId, std::string_view host,
                                           uint16_t port);
  void completeH2Tunnel(const PendingTunnel& pending);
  // Links the upstream of the CONNECT request of an HTTP/2 stream to it. When its connection is in progress, records it
  // and returns true: the request is answered once it completes (see completeConnection()).
  bool linkH2Upstream(NativeHandle clientFd, NativeHandle upstreamFd, uint32_t streamId);
  // The stream of a pending HTTP/2 CONNECT request closed: forgets the resolution of its target, or closes the
  // connection to it in progress.
  void abandonH2Tunnel(NativeHandle clientFd, uint32_t streamId);

  // Relay the input of the upstream of an HTTP/2 tunnel to its stream, within the flow-control windows. Its end ends
  // the stream, the upstream staying open for the bytes of the client until it ends its side too.
  CloseStatus relayToStream(ConnectionIt cnxIt, bool stopOnShortRead);

  // Tells whether the tunnel of the upstream of an HTTP/2 stream ended on both sides: its end relayed to the stream,
  // and the stream closed. It then closes once it wrote the last bytes of its client, and the end of its input.
  bool h2TunnelEnded(const ConnectionState& upState);

  // Operations of the HTTP/2 handler on the upstream of one of its tunnels.
  // Returns false when bytes wait for the upstream to be writable (see ITunnelBridge::writeTunnel()).
  bool writeToUpstream(NativeHandle upstreamFd, std::span<const std::byte> data);
  void shutdownUpstreamWrite(NativeHandle upstreamFd);
  // See ITunnelBridge::closeTunnel().
  bool closeUpstream(NativeHandle upstreamFd, bool streamFailed);
  void resumeRelayToStream(NativeHandle upstreamFd);
#endif

  ServerContext& _ctx;
  HostResolver _resolver;
  // CONNECT tunnels whose target host name is being resolved.
  vector<std::shared_ptr<PendingTunnel>> _pendingTunnels;
  // CONNECT tunnels whose connection to the target is in progress.
  vector<ConnectingTunnel> _connectingTunnels;
};

}  // namespace aeronet::internal
