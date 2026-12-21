#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_ENABLE_WEBSOCKET
#include <memory>
#endif

namespace aeronet {

#ifdef AERONET_ENABLE_WEBSOCKET
// Only stored behind a pointer: its definition (aeronet/websocket-endpoint.hpp) pulls the whole WebSocket handler.
struct WebSocketEndpoint;
#endif

/// Per-path configuration options for route handlers.
///
/// This struct allows fine-grained control over routing behavior on a per-path basis.
/// Pass an instance to Router::setPath() or Router::setDefault() to configure specific
/// options for that route.
struct PathEntryConfig {
  /// Longest timeout of the internal uint32_t millisecond storage (~49.7 days, the maximum being reserved as a
  /// sentinel): a longer per-route timeout is capped to it.
  static constexpr auto kMaxRequestTimeout = std::chrono::milliseconds(std::numeric_limits<uint32_t>::max() - 1);

#ifdef AERONET_ENABLE_HTTP2
  /// HTTP/2 enable mode for this specific path.
  ///
  /// - Default: Use the global Http2Config.enable setting from HttpServerConfig
  /// - Enable: Force HTTP/2 support for this path (if client supports it)
  /// - Disable: Force HTTP/1.1 only for this path even if HTTP/2 is globally enabled
  enum class Http2Enable : uint8_t { Default, Enable, Disable };

  Http2Enable http2Enable{Http2Enable::Default};
#endif

  /// Per-route maximum header size in bytes, capped by HttpServerConfig::maxHeaderBytes.
  /// Default (sentinel) means "use the global limit".
  uint32_t maxHeaderBytes = static_cast<uint32_t>(-1);

  /// Per-route maximum body size in bytes, capped by HttpServerConfig::maxBodyBytes.
  /// Default (sentinel) means "use the global limit".
  std::size_t maxBodyBytes = static_cast<std::size_t>(-1);

  /// Per-route handler deadline. std::chrono::milliseconds::max() means use the global timeout (or no limit).
  std::chrono::milliseconds requestTimeout = std::chrono::milliseconds::max();
};

// Object that stores handlers and options for a specific group of paths.
class PathHandlerEntry {
 public:
  PathHandlerEntry(const PathHandlerEntry& rhs);
  PathHandlerEntry(PathHandlerEntry&& rhs) noexcept;

  PathHandlerEntry& operator=(const PathHandlerEntry& rhs);
  PathHandlerEntry& operator=(PathHandlerEntry&& rhs) noexcept;

  ~PathHandlerEntry();

  // Attach given corsPolicy to the path handler entry.
  PathHandlerEntry& cors(CorsPolicy corsPolicy);

  // Register middleware executed before the route handler. The middleware may mutate
  // the request and short-circuit the chain by returning a response.
  PathHandlerEntry& before(RequestMiddleware middleware);

  // Register middleware executed after the route handler produces a response. The middleware
  // can amend headers or body before the response is finalized.
  PathHandlerEntry& after(ResponseMiddleware middleware);

#ifdef AERONET_ENABLE_HTTP2
  /// Configure whether HTTP/2 is allowed for this route.
  ///
  /// Default: follow global HTTP/2 setting.
  /// Enable: force HTTP/2 support for this route.
  /// Disable: force HTTP/1.1 only for this route.
  PathHandlerEntry& http2Enable(PathEntryConfig::Http2Enable mode) noexcept {
    _pathConfig.http2Enable = mode;
    return *this;
  }
#endif

  /// Set a per-route maximum header size in bytes. Lowers the global maxHeaderBytes for this route: a larger value is
  /// capped by the global limit.
  PathHandlerEntry& maxHeaderBytes(uint32_t bytes) noexcept {
    _configuredLimits.maxHeaderBytes = bytes;
    _pathConfig.maxHeaderBytes = bytes;
    return *this;
  }

  /// Set a per-route maximum body size in bytes. Lowers the global maxBodyBytes for this route: a larger value is
  /// capped by the global limit.
  PathHandlerEntry& maxBodyBytes(std::size_t bytes) noexcept {
    _configuredLimits.maxBodyBytes = bytes;
    _pathConfig.maxBodyBytes = bytes;
    return *this;
  }

  /// Set a per-route handler deadline. Overrides the global timeout for this route. Capped to
  /// PathEntryConfig::kMaxRequestTimeout (~49.7 days).
  PathHandlerEntry& timeout(std::chrono::milliseconds ms) noexcept {
    _pathConfig.requestTimeout = ms;
    return *this;
  }

  /// Access this route's effective configuration.
  [[nodiscard]] const PathEntryConfig& pathConfig() const noexcept { return _pathConfig; }

  /// Access middleware executed before this route's handler.
  [[nodiscard]] std::span<const RequestMiddleware> preMiddlewareRange() const noexcept { return _preMiddleware; }

  /// Access middleware executed after this route's handler.
  [[nodiscard]] std::span<const ResponseMiddleware> postMiddlewareRange() const noexcept { return _postMiddleware; }

#ifdef AERONET_ENABLE_WEBSOCKET
  /// Access this route's WebSocket endpoint, if any.
  [[nodiscard]] const WebSocketEndpoint* webSocketEndpoint() const noexcept { return _websocketEndpoint.get(); }
#endif

 private:
  friend class Router;
  friend class PathHandlerEntryTest;

  struct HandlerStorage {
    static_assert(sizeof(RequestHandler) == sizeof(StreamingHandler));

    static_assert(std::alignment_of_v<RequestHandler> == std::alignment_of_v<StreamingHandler>);
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    static_assert(sizeof(SharedAsyncRequestHandler) <= sizeof(RequestHandler));
    static_assert(std::alignment_of_v<SharedAsyncRequestHandler> <= std::alignment_of_v<RequestHandler>);
#endif

    alignas(RequestHandler) std::byte normalHandlerStorage[sizeof(RequestHandler)];
  };

  // The limits set on this route (sentinel: none), from which Router::clampConfigs() computes the applied ones.
  struct ConfiguredLimits {
    std::size_t maxBodyBytes{static_cast<std::size_t>(-1)};
    uint32_t maxHeaderBytes{static_cast<uint32_t>(-1)};
  };

  enum class SlotTransferMode : uint8_t { Copy, Move };
  enum class SlotInitMode : uint8_t { Construct, Assign };

  PathHandlerEntry() noexcept = default;

  // Build the handler of each method of methodBmp, which must have none in this entry. If a copy throws, the handlers
  // already built remain: registered routes only get them through takeHandlers().
  void assignNormalHandler(http::MethodBmp methodBmp, RequestHandler handler);
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  void assignAsyncHandler(http::MethodBmp methodBmp, AsyncRequestHandler handler);
#endif
  void assignStreamingHandler(http::MethodBmp methodBmp, StreamingHandler handler);

  [[nodiscard]] bool hasNormalHandler(http::MethodIdx methodIdx) const {
    return http::IsMethodIdxSet(_normalMethodBmp, methodIdx);
  }

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  [[nodiscard]] bool hasAsyncHandler(http::MethodIdx methodIdx) const {
    return http::IsMethodIdxSet(_asyncMethodBmp, methodIdx);
  }
#endif

  [[nodiscard]] bool hasStreamingHandler(http::MethodIdx methodIdx) const {
    return http::IsMethodIdxSet(_streamingMethodBmp, methodIdx);
  }

  // The methods with a handler, of any kind.
  [[nodiscard]] http::MethodBmp handlerMethodBmp() const noexcept {
    return static_cast<http::MethodBmp>(static_cast<http::MethodBmp>(_normalMethodBmp | _streamingMethodBmp)
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
                                        | _asyncMethodBmp
#endif
    );
  }

  template <class StoredT>
  [[nodiscard]] StoredT& slotAs(http::MethodIdx methodIdx) noexcept {
    return reinterpret_cast<StoredT&>(_handlers[methodIdx]);
  }

  template <class StoredT>
  [[nodiscard]] const StoredT& slotAs(http::MethodIdx methodIdx) const noexcept {
    return reinterpret_cast<const StoredT&>(_handlers[methodIdx]);
  }

  [[nodiscard]] const RequestHandler* requestHandlerPtr(http::MethodIdx methodIdx) const {
    return &slotAs<RequestHandler>(methodIdx);
  }

  [[nodiscard]] const StreamingHandler* streamingHandlerPtr(http::MethodIdx methodIdx) const {
    return &slotAs<StreamingHandler>(methodIdx);
  }

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  [[nodiscard]] const SharedAsyncRequestHandler* asyncHandlerPtr(http::MethodIdx methodIdx) const {
    return &slotAs<SharedAsyncRequestHandler>(methodIdx);
  }
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
  void assignWebSocketEndpoint(WebSocketEndpoint endpoint);

  [[nodiscard]] bool hasWebSocketEndpoint() const { return webSocketEndpointPtr() != nullptr; }

  [[nodiscard]] const WebSocketEndpoint* webSocketEndpointPtr() const { return _websocketEndpoint.get(); }
#endif

  /// Check if this entry has any handlers (HTTP or WebSocket).
  [[nodiscard]] bool hasAnyHandler() const noexcept {
#ifdef AERONET_ENABLE_WEBSOCKET
    return handlerMethodBmp() != 0U || hasWebSocketEndpoint();
#else
    return handlerMethodBmp() != 0U;
#endif
  }

  // Throws std::logic_error if a method of staged has a handler of another kind in this entry.
  void checkHandlerKinds(const PathHandlerEntry& staged) const;

  // Moves the handlers and the WebSocket endpoint of staged, accepted by checkHandlerKinds(), into this entry.
  void takeHandlers(PathHandlerEntry& staged) noexcept;

  template <class StoredT>
  struct SlotTraits;

  template <class Self, class Fn>
  static bool VisitSlot(Self& entry, http::MethodIdx methodIdx, const Fn& fn);

  template <class StoredT, class InputT>
  void assignHandler(http::MethodBmp methodBmp, InputT handler);

  template <class StoredT, class Value>
  void putSlot(http::MethodIdx methodIdx, Value&& value);

  template <SlotTransferMode kTransfer, SlotInitMode kInit, class Rhs>
  void transferSlotsFrom(Rhs& rhs);

  void destroyAll() noexcept;

  void destroyIdx(http::MethodIdx methodIdx) noexcept;

  http::MethodBmp _normalMethodBmp{};
  http::MethodBmp _streamingMethodBmp{};
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  http::MethodBmp _asyncMethodBmp{};
#endif
  HandlerStorage _handlers[http::kNbMethods];
#ifdef AERONET_ENABLE_WEBSOCKET
  // Optional WebSocket endpoint for this route. If set, upgrade requests are handled here.
  std::unique_ptr<WebSocketEndpoint> _websocketEndpoint;
#endif
  // Optional per-route CorsPolicy stored by value. If set, match() will return a pointer to it.
  CorsPolicy _corsPolicy;
  vector<RequestMiddleware> _preMiddleware;
  vector<ResponseMiddleware> _postMiddleware;
  // Per-path configuration for HTTP/2 and other options. Its limits are the applied ones: the configured ones, capped
  // by the global limits of the server using this route.
  PathEntryConfig _pathConfig;
  ConfiguredLimits _configuredLimits;
};

}  // namespace aeronet
