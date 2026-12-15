#pragma once

#include <concepts>
#include <functional>
#include <initializer_list>
#include <memory>
#include <ranges>
#include <string_view>
#include <utility>

#include "aeronet/concatenated-strings.hpp"
#include "aeronet/websocket-config.hpp"
#include "aeronet/websocket-handler.hpp"

namespace aeronet {

class HttpRequestView;

/// Factory function that creates a WebSocketHandler for a new connection.
/// Receives the upgrade request (path parameters included) to allow per-connection customization, and the negotiated
/// subprotocol as written in WebSocketEndpoint::supportedProtocols (empty if none), valid during the call only.
/// The factory should configure callbacks before returning the handler. Returning nullptr refuses the upgrade, which
/// is answered with 403 Forbidden.
/// The factory is called for a valid upgrade request only. The configuration of its handler decides of the
/// permessage-deflate compression: negotiated if the handler enables it, within its limits.
using WebSocketHandlerFactory =
    std::function<std::unique_ptr<websocket::WebSocketHandler>(const HttpRequestView&, std::string_view subprotocol)>;

/// Simplified WebSocket endpoint that uses default configuration.
/// Receives callbacks that will be invoked for all connections on this endpoint.
struct WebSocketEndpoint {
  /// Configuration for WebSocket connections on this endpoint, validated by Router::setWebSocket().
  /// Used by the handlers of an endpoint without factory only: the handler created by a factory has its own
  /// configuration, which alone decides of the compression.
  websocket::WebSocketConfig config;

  /// Factory function to create handlers for new connections.
  /// If not set, each connection gets a handler with 'config' and no callbacks.
  WebSocketHandlerFactory factory;

  /// Subprotocols supported by this endpoint, in order of preference.
  /// If the client offers one of these, the first matching one is selected and given to the factory.
  /// Common examples: "graphql-ws", "graphql-transport-ws", "chat", "v1.json"
  ConcatenatedStrings supportedProtocols;

  /// Create an endpoint with a custom handler factory.
  static WebSocketEndpoint WithFactory(WebSocketHandlerFactory factory) {
    WebSocketEndpoint ep;
    ep.factory = std::move(factory);
    return ep;
  }

  /// Create an endpoint with callbacks shared across all connections: each connection gets a copy of them.
  /// This is the simplest way to create a WebSocket endpoint.
  static WebSocketEndpoint WithCallbacks(websocket::WebSocketCallbacks callbacks) {
    WebSocketEndpoint ep;
    ep.factory = [cb = std::move(callbacks)](const HttpRequestView& /*request*/, std::string_view /*subprotocol*/) {
      return std::make_unique<websocket::WebSocketHandler>(websocket::WebSocketConfig(), cb);
    };
    return ep;
  }

  /// Create an endpoint with config and callbacks.
  static WebSocketEndpoint WithConfigAndCallbacks(websocket::WebSocketConfig config,
                                                  websocket::WebSocketCallbacks callbacks) {
    WebSocketEndpoint ep;
    ep.config = config;
    ep.factory = [cfg = config, cb = std::move(callbacks)](const HttpRequestView& /*request*/,
                                                           std::string_view /*subprotocol*/) {
      return std::make_unique<websocket::WebSocketHandler>(cfg, cb);
    };
    return ep;
  }

  /// Create an endpoint with subprotocols and callbacks.
  /// @param protocols  Subprotocols supported by this endpoint, in preference order
  /// @param callbacks  Callbacks for WebSocket events
  template <std::ranges::input_range R = std::initializer_list<std::string_view>>
    requires std::convertible_to<std::ranges::range_reference_t<R>, std::string_view>
  static WebSocketEndpoint WithProtocolsAndCallbacks(R&& protocols, websocket::WebSocketCallbacks callbacks) {
    WebSocketEndpoint ep;
    for (auto&& proto : protocols) {
      ep.supportedProtocols.append(std::string_view(proto));
    }
    ep.factory = [cb = std::move(callbacks)](const HttpRequestView& /*request*/, std::string_view /*subprotocol*/) {
      return std::make_unique<websocket::WebSocketHandler>(websocket::WebSocketConfig(), cb);
    };
    return ep;
  }

  /// Create a fully configured endpoint.
  /// @param config     WebSocket configuration
  /// @param protocols  Subprotocols supported, in preference order
  /// @param callbacks  Callbacks for WebSocket events
  template <std::ranges::input_range R = std::initializer_list<std::string_view>>
    requires std::convertible_to<std::ranges::range_reference_t<R>, std::string_view>
  static WebSocketEndpoint WithFullConfig(websocket::WebSocketConfig config, R&& protocols,
                                          websocket::WebSocketCallbacks callbacks) {
    WebSocketEndpoint ep;
    ep.config = config;
    for (auto&& proto : protocols) {
      ep.supportedProtocols.append(std::string_view(proto));
    }
    ep.factory = [cfg = config, cb = std::move(callbacks)](const HttpRequestView& /*request*/,
                                                           std::string_view /*subprotocol*/) {
      return std::make_unique<websocket::WebSocketHandler>(cfg, cb);
    };
    return ep;
  }
};

}  // namespace aeronet
