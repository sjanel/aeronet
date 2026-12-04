#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "aeronet/native-handle.hpp"

namespace aeronet {

/// Pure-virtual interface for CONNECT tunnel integration between the HTTP/2 protocol handler and the server's event
/// loop / connection manager.
///
/// The server implements a concrete bridge (TunnelManager::H2Bridge), which the HTTP/2 handler creates at its first
/// CONNECT request and owns. The handler only uses this interface, so that its tests can give it a fake bridge.
///
/// Thread safety: NOT thread-safe - called on the single-threaded event loop.
class ITunnelBridge {
 public:
  virtual ~ITunnelBridge() = default;

  /// Outcome of setupTunnel().
  struct TunnelSetup {
    enum class Status : uint8_t {
      Established,  // upstreamFd is the connection to the target, connected
      // The target host name is resolved, or the connection to the target is in progress, in the background: see
      // Http2ProtocolHandler::onTunnelResolved().
      Pending,
      Failed,      // the target could not be reached
      Overloaded,  // too many target host names are being resolved
    };

    NativeHandle upstreamFd{kInvalidHandle};
    Status status{Status::Failed};
  };

  /// Set up a TCP connection to the given target host:port.
  [[nodiscard]] virtual TunnelSetup setupTunnel(uint32_t streamId, std::string_view host, uint16_t port) = 0;

  /// Write data to an upstream tunnel fd. The server handles buffering and EPOLLOUT.
  /// Returns false when bytes wait for the upstream to be writable: the handler then stops granting flow-control credit
  /// to the client stream until onTunnelUpstreamDrained() is called on it, so that a slow upstream bounds what is
  /// buffered for it.
  [[nodiscard]] virtual bool writeTunnel(NativeHandle upstreamFd, std::span<const std::byte> data) = 0;

  /// Half-close the upstream tunnel fd (shutdown write side).
  virtual void shutdownTunnelWrite(NativeHandle upstreamFd) = 0;

  /// Close the upstream tunnel fd of a stream that closed. A tunnel ended by both sides (the end of the upstream
  /// relayed, then the stream closed without error) closes once the upstream wrote the last bytes of the client, and
  /// the end of its input: returns false then, Http2ProtocolHandler::closeTunnelByUpstreamFd() being called when it
  /// closes. A stream failed (reset with an error) or closed before the end of the upstream resets the connection to
  /// the target (RFC 9113 §8.5). Returns whether the upstream closed.
  [[nodiscard]] virtual bool closeTunnel(NativeHandle upstreamFd, bool streamFailed) = 0;

  /// Notify the server that a WINDOW_UPDATE was received for a tunnel stream,
  /// allowing the server to resume forwarding buffered upstream data.
  virtual void onTunnelWindowUpdate(NativeHandle upstreamFd) = 0;

  /// The stream of a pending CONNECT request (TunnelSetup::Status::Pending) closed before its tunnel was established:
  /// forget the resolution of its target, or close the connection to it in progress.
  virtual void abandonTunnel(uint32_t streamId) = 0;
};

}  // namespace aeronet
