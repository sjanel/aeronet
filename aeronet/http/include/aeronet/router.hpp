#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <variant>

#include "aeronet/city-hash.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/concatenated-strings.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/hash-map.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/object-array-pool.hpp"
#include "aeronet/object-pool.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/path-param-capture.hpp"
#include "aeronet/route-constraint.hpp"
#include "aeronet/route-group.hpp"
#include "aeronet/router-config.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/vector.hpp"

namespace aeronet {

class Router {
 public:
  using RequestMiddlewareRange = std::span<const RequestMiddleware>;

  using ResponseMiddlewareRange = std::span<const ResponseMiddleware>;

  // Creates an empty Router with a 'Normalize' trailing policy.
  //
  // This default constructor intentionally creates a router with a sane default configuration
  // that normalizes trailing slashes. Use the explicit Router(RouterConfig) constructor
  // to change the trailing slash policy and other router-level options.
  Router() noexcept = default;

  // Creates an empty Router with the configuration taken from the provided object.
  //
  // The RouterConfig controls routing behavior such as trailing slash handling and
  // other matching policies. Constructing a Router with a custom RouterConfig allows
  // the caller to opt into strict trailing slash semantics or automatic normalization.
  explicit Router(RouterConfig config) : _config(std::move(config)) {}

  // Register a request middleware executed before any matched handler (including defaults).
  void addRequestMiddleware(RequestMiddleware middleware);

  // Register a response middleware executed after handlers (or short-circuited pre hooks).
  void addResponseMiddleware(ResponseMiddleware middleware);

  // Access the global pre middleware chain.
  // The items are ordered from first to last executed.
  [[nodiscard]] RequestMiddlewareRange globalRequestMiddleware() const noexcept { return _globalPreMiddleware; }

  // Access the global post middleware chain.
  // The items are ordered from first to last executed.
  [[nodiscard]] ResponseMiddlewareRange globalResponseMiddleware() const noexcept { return _globalPostMiddleware; }

  // Copy operations duplicate the router state including all registered handlers.
  Router(const Router& other);
  Router& operator=(const Router& other);

  // Move operations transfer ownership of the router state.
  // The Router being moved from should not be used except for destruction or assignment.
  Router(Router&&) noexcept = default;
  Router& operator=(Router&&) noexcept = default;

  ~Router();

  // Access the RouterConfig for this router (read-only).
  [[nodiscard]] const RouterConfig& config() const noexcept { return _config; }

  // Register a global (fallback) request handler invoked when no path-specific handler
  // matches. The handler receives a const HttpRequestView& and returns an HttpResponse by value.
  //
  // Behavior and precedence:
  //   - Per-path handlers win over global handlers. If a path has a streaming or normal
  //     handler registered for the request method, that handler will be invoked instead.
  //   - A global streaming handler can be installed separately via setDefault(StreamingHandler).
  //
  // Threading / lifetime:
  //   - Router and its handlers are expected to be used from the single-threaded event loop.
  //     Installing or replacing handlers from other threads is unsupported.
  //
  // Performance:
  //   - Keep handlers lightweight; long-running operations should be dispatched to worker
  //     threads to avoid blocking the event loop.
  void setDefault(RequestHandler handler);

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  void setDefault(AsyncRequestHandler handler) {
    _asyncHandler = handler ? std::make_shared<AsyncRequestHandler>(std::move(handler)) : nullptr;
  }
#endif

  // Register a global streaming handler that can produce responses incrementally via
  // HttpResponseWriter. Use streaming handlers for large or long-lived responses where
  // sending partial data before completion is beneficial.
  //
  // Lifetime and threading notes are identical to setDefault(RequestHandler).
  void setDefault(StreamingHandler handler);

  // Register a handler for a specific absolute path and a set of allowed HTTP methods.
  //
  // Path can have pattern elements (e.g. /items/{id}/details).
  // Pattern names are optional, and will be given 0-indexed names if omitted.
  // However, it's not possible to have both named and unnamed patterns in the same path.
  // If you want literal { or } match without patterns, use {{ and }} to escape them.
  // Examples:
  // - "/users/{userId}/posts/{post}" matches paths like "/users/42/posts/foo" with userId=42 and post=foo
  // - "/files/{{config}}/data" matches the literal path "/files/{config}/data"
  // - "/items/{}/details-{}" matches paths like "/items/123/details-foo" with "0"=123, "1"=foo
  //
  // You can then retrieve matched pattern values from HttpRequestView::pathParams().
  // Path patterns support literal fragments and parameter fragments inside the same
  // segment (for example: `/api/v{}/foo{}bar`).
  //
  // A terminal wildcard `*` is supported (for example: `/files/*`) but must be the
  // final segment of the pattern and does not produce path-parameter captures.
  // Returns the PathHandlerEntry allowing further configuration (e.g. per-route CORS policy).
  // The returned reference is valid until the next call to setPath.
  PathHandlerEntry& setPath(http::MethodBmp methods, std::string_view path, RequestHandler handler);

  // Register a handler for a specific absolute path and a unique allowed HTTP method.
  // See the multi-method overload for details on pattern syntax and capture semantics.
  // Returns the PathHandlerEntry allowing further configuration (e.g. per-route CORS policy).
  // The returned reference is valid until the next call to setPath.
  PathHandlerEntry& setPath(http::Method method, std::string_view path, RequestHandler handler);

  // Register a streaming handler for the provided path and methods. See setPath overloads
  // for general behavior notes. Streaming handlers receive an HttpResponseWriter and may
  // emit response bytes incrementally.
  // Returns the PathHandlerEntry allowing further configuration (e.g. per-route CORS policy).
  // The returned reference is valid until the next call to setPath.
  PathHandlerEntry& setPath(http::MethodBmp methods, std::string_view path, StreamingHandler handler);

  // Register a streaming handler for the provided path and single method. See the multi-method
  // overload for details on pattern syntax, parameter limits, and wildcard rules.
  // Returns the PathHandlerEntry allowing further configuration (e.g. per-route CORS policy).
  // The returned reference is valid until the next call to setPath.
  PathHandlerEntry& setPath(http::Method method, std::string_view path, StreamingHandler handler);

  // Register an async-friendly handler (produces a RequestTask) for the provided method bitmap.
  // The handler runs inside the event loop and may `co_await` I/O-friendly awaitables (e.g.
  // HttpRequestView::bodyAwaitable()).
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  PathHandlerEntry& setPath(http::MethodBmp methods, std::string_view path, AsyncRequestHandler handler);

  // Register an async-friendly handler for a single HTTP method. HEAD requests automatically fallback to the GET
  // async handler following the standard HEAD→GET semantics.
  PathHandlerEntry& setPath(http::Method method, std::string_view path, AsyncRequestHandler handler);
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
  // Register a WebSocket endpoint for the provided path (include <aeronet/websocket-endpoint.hpp> to create it).
  //
  // WebSocket endpoints handle upgrade requests (GET with Upgrade: websocket headers).
  // The endpoint's factory function creates a new WebSocketHandler for each connection.
  //
  // Path patterns work the same as other handlers (e.g. /chat/{room}).
  //
  // Throws std::invalid_argument if endpoint.config is invalid (see WebSocketConfig::validate()).
  //
  // Returns the PathHandlerEntry allowing further configuration (e.g. per-route CORS policy).
  // The returned reference is valid until the next call to setPath or setWebSocket.
  PathHandlerEntry& setWebSocket(std::string_view path, WebSocketEndpoint endpoint);
#endif

  struct RoutingResult {
    enum class RedirectSlashMode : int8_t {
      None,         // Indicates that no redirection is needed
      AddSlash,     // Indicates that a redirection to add a trailing slash is needed
      RemoveSlash,  // Indicates that a redirection to remove a trailing slash is needed
    };

    enum class HandlerKind : uint8_t {
      None,
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
      Async,
#endif
      Request,
      Streaming,
    };

    // Captured path parameters for the matched route, if any.
    // The span is valid until next call to match() on the same Router instance.
    [[nodiscard]] std::span<const PathParamCapture> pathParams() const noexcept {
      return {_pPathParams, _nbPathParams};
    }

    // The ordered range of RequestMiddleware to be applied.
    [[nodiscard]] RequestMiddlewareRange preMiddlewareRange() const noexcept {
      return _pPathEntry == nullptr ? RequestMiddlewareRange{} : _pPathEntry->preMiddlewareRange();
    }

    // The ordered range of ResponseMiddleware to be applied.
    [[nodiscard]] ResponseMiddlewareRange postMiddlewareRange() const noexcept {
      return _pPathEntry == nullptr ? ResponseMiddlewareRange{} : _pPathEntry->postMiddlewareRange();
    }

    // Access the effective per-path configuration. Unmatched and redirect results expose
    // the default sentinel configuration unless the router installed its clamped defaults.
    [[nodiscard]] const PathEntryConfig& pathConfig() const noexcept {
      return _pPathConfig == nullptr ? kDefaultPathConfig : *_pPathConfig;
    }

    // Access the active CORS policy, if any.
    [[nodiscard]] const CorsPolicy* corsPolicy() const noexcept { return _pCorsPolicy; }

#ifdef AERONET_ENABLE_WEBSOCKET
    // Access the matched route's WebSocket endpoint, if any.
    [[nodiscard]] const WebSocketEndpoint* webSocketEndpoint() const noexcept {
      return _pPathEntry == nullptr ? nullptr : _pPathEntry->webSocketEndpoint();
    }
#endif

    [[nodiscard]] const RequestHandler* requestHandler() const noexcept {
      return _handlerKind == HandlerKind::Request ? _handler.request : nullptr;
    }
    [[nodiscard]] const StreamingHandler* streamingHandler() const noexcept {
      return _handlerKind == HandlerKind::Streaming ? _handler.streaming : nullptr;
    }
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    [[nodiscard]] const AsyncRequestHandler* asyncRequestHandler() const noexcept {
      return _handlerKind == HandlerKind::Async ? _handler.async->get() : nullptr;
    }

    // Shared ownership of the async handler: holding it keeps the handler alive while a request runs in it, even if the
    // router is updated meanwhile. PRECONDITION: asyncRequestHandler() != nullptr.
    [[nodiscard]] const SharedAsyncRequestHandler& sharedAsyncRequestHandler() const noexcept {
      assert(_handlerKind == HandlerKind::Async);
      return *_handler.async;
    }
#endif
    [[nodiscard]] bool hasHandler() const noexcept { return _handlerKind != HandlerKind::None; }
    [[nodiscard]] HandlerKind handlerKind() const noexcept { return _handlerKind; }
    [[nodiscard]] RedirectSlashMode redirectSlashMode() const noexcept { return _redirectSlashMode; }
    [[nodiscard]] bool methodNotAllowed() const noexcept { return _methodNotAllowed; }

    // The methods of the matched route, as reported by Router::allowedMethods(): the Allow header of its 405.
    // PRECONDITION: methodNotAllowed().
    [[nodiscard]] http::MethodBmp allowedMethods() const noexcept {
      assert(_pPathEntry != nullptr);
      return _pPathEntry->handlerMethodBmp();
    }

    void resetHandler() noexcept {
      _handlerKind = HandlerKind::None;
      _handler.request = nullptr;
    }

   private:
    friend class Router;

    union Handler {
      const RequestHandler* request;
      const StreamingHandler* streaming;
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
      const SharedAsyncRequestHandler* async;
#endif
    };

    // A path without handlers, redirected unless redirectSlashMode is None.
    explicit RoutingResult(RedirectSlashMode redirectSlashMode) noexcept : _redirectSlashMode(redirectSlashMode) {}

    RoutingResult(Handler handler, HandlerKind handlerKind, bool methodNotAllowed, const PathHandlerEntry* pPathEntry,
                  const PathEntryConfig* pPathConfig, std::span<const PathParamCapture> pathParams,
                  const CorsPolicy* pCorsPolicy) noexcept;

    static constexpr PathEntryConfig kDefaultPathConfig{};

    Handler _handler{};
    const PathHandlerEntry* _pPathEntry{nullptr};
    const PathEntryConfig* _pPathConfig{nullptr};
    const PathParamCapture* _pPathParams{nullptr};
    const CorsPolicy* _pCorsPolicy{nullptr};
    uint32_t _nbPathParams{0};
    HandlerKind _handlerKind{HandlerKind::None};
    RedirectSlashMode _redirectSlashMode{RedirectSlashMode::None};
    bool _methodNotAllowed{false};
  };

  // Match the provided `path` for `method` and return the matching handlers (or a
  // redirect indication or a method-not-allowed result).
  //
  // HEAD semantics: if no explicit HEAD handler is registered for a matching path,
  // the router will automatically fall back to the corresponding GET handler.
  //
  // Capture lifetime: `RoutingResult::pathParams` elements contain `string_view`s that
  // point into the caller-supplied path buffer and into the router's internal
  // transient storage. Callers must copy values if they need them to outlive the
  // original request buffer or a subsequent `match()` call which may mutate internal
  // buffers.
  //
  // Metadata lifetime: the returned configuration, middleware, CORS policy, and
  // WebSocket endpoint reference immutable route metadata owned by this Router. They
  // remain valid until the Router is mutated or destroyed.
  [[nodiscard]] RoutingResult match(http::Method method, std::string_view path);

  // Return a bitmap of allowed HTTP methods for `path`.
  //
  // Semantics:
  //  - The path is normalized according to the router's trailing-slash policy before lookup
  //    (for example, `Normalize` will accept a trailing slash and prefer the variant that
  //    actually has registered handlers).
  //  - If a route node matches the provided path, the method bitmap is constructed from
  //    the registered normal and streaming handlers for the variant of the route that is
  //    appropriate for the requested trailing-slash form (see `RouterConfig::TrailingSlashPolicy`).
  //  - HEAD fallback: `allowedMethods` reports methods exactly as registered; it does not
  //    synthesize HEAD from GET. (A call to `match()` applies the HEAD->GET fallback when
  //    dispatching handlers.)
  //  - If no path-specific handlers match but a global handler (normal or streaming) is
  //    installed via `setDefault`, all methods are considered allowed (returns a bitmap with
  //    all method bits set).
  //  - If no match and no global handler, returns an empty bitmap (0).
  [[nodiscard]] http::MethodBmp allowedMethods(std::string_view path);

  // Return a bitmap of the methods of the router as a whole, which the Allow header of `OPTIONS *` lists: all the
  // methods with a global handler, otherwise the methods registered on at least one route, and GET for a WebSocket
  // endpoint. Like `allowedMethods`, it does not synthesize HEAD from GET. Constant time: it is kept up to date by the
  // registrations.
  [[nodiscard]] http::MethodBmp supportedMethods() const noexcept {
    return hasDefaultHandler() ? http::kAllMethods : _routesMethodBmp;
  }

  // Clear all registered routes and handlers from the router.
  // The configuration stays unchanged.
  void clear() noexcept;

  // Clamp all per-route PathEntryConfig limits (maxHeaderBytes, maxBodyBytes) against the
  // provided global server limits. After this call, every route's effective limits are
  // min(per-route, global) so the hot path only needs a single comparison.
  // They are computed from the per-route limits as configured: calling it again with other global limits (a config
  // update) gives the routes without their own limit the new global ones. A per-route limit larger than the global one
  // is capped, with a warning.
  void clampConfigs(uint32_t globalMaxHeaderBytes, std::size_t globalMaxBodyBytes);

  // Create a RouteGroup with the given prefix for scoped route registration.
  // Routes registered through the group are prepended with the prefix and inherit
  // any shared configuration (CORS, middleware, per-route limits) set on the group.
  [[nodiscard]] RouteGroup group(std::string_view prefix) { return {*this, prefix}; }

  // Prints in given ostream a representation of the path hold by the Router.
  void printTree(std::ostream& os) const;

 private:
  friend class RouteGroup;
  friend class RouterUpdateProxy;

  // Part of a segment pattern (either literal text or a parameter placeholder)
  struct SegmentPart {
    enum class Kind : std::uint8_t { Literal, Param };

    [[nodiscard]] Kind kind() const noexcept { return literal.empty() ? Kind::Param : Kind::Literal; }

    std::string_view literal;  // non empty when Kind::Literal
  };

  // Metadata about a compiled route pattern
  struct Route {
    ConcatenatedStrings32 paramNames;
    bool hasWildcard{false};
  };

  // The trailing slash variants (without, with) under which a route is registered.
  struct SlashVariants {
    void add(bool withSlash) noexcept { registered[static_cast<uint8_t>(withSlash)] = true; }

    [[nodiscard]] bool has(bool withSlash) const noexcept { return registered[static_cast<uint8_t>(withSlash)]; }

    bool registered[2]{};
  };

  // A pattern being registered. The constraints refer to its text: the radix nodes keep their own copies.
  struct ParsedPattern {
    Route route;
    vector<RouteConstraint> paramConstraints;  // one per param (empty = unconstrained)
  };

  // Type of a radix tree node
  enum class NodeType : std::uint8_t {
    Static,    // default - static path fragment
    Param,     // parameter node (matches until next '/')
    CatchAll,  // catch-all wildcard (matches everything)
  };

  struct RadixNode;

  struct LiteralRouteEntry {
    PathHandlerEntry handlers;
    SlashVariants slashVariants;
  };

  using LiteralRouteEntries = vector<LiteralRouteEntry>;
  using LiteralRouteMap = HashMap<std::string_view, LiteralRouteEntries::size_type, CityHash, std::equal_to<>>;

  // A radix tree node using common prefix compression
  struct RadixNode {
    // Increment child priority and reorder if needed, returns new position
    std::size_t incrementChildPrio(std::size_t pos);

    // The static child whose path starts remainingPath (not empty), null if none
    [[nodiscard]] const RadixNode* findStaticChild(std::string_view remainingPath) const noexcept;

    // The Param child holding the first segment of the pattern, null if none
    [[nodiscard]] RadixNode* findParamChild(std::string_view pattern) const noexcept;

    // The path fragment stored at this node (common prefix or param name)
    std::string_view path;

    // First character of each static child's path for O(1) lookup
    // indices[i] corresponds to children[i]
    std::span<char> indices;

    // Static children (ordered by priority, highest first), followed by wildcard children
    vector<RadixNode*> children;

    // Route metadata (param names, wildcard flag, etc.) - near children for cache locality during matching
    Route* pRoute{nullptr};

    // Priority for this subtree (number of handlers in children + self)
    // Used to order children for faster lookups of common routes
    uint32_t priority{0};

    // Type of this node
    NodeType nodeType{NodeType::Static};

    // True if this node has a param/wildcard child (for quick check during lookup)
    bool hasWildChild{false};

    // Variants of the route of this node, whose handlers are the same
    SlashVariants slashVariants;

    // Pattern info for param nodes (the parts within a segment like "prefix{id}suffix")
    vector<SegmentPart> paramParts;

    // Constraints for each parameter part in this segment (empty = unconstrained). Only for param nodes.
    vector<RouteConstraint> segmentConstraints;

    // Handlers registered at this node
    PathHandlerEntry handlers;
  };

#ifdef AERONET_ENABLE_WEBSOCKET
  using HandlerVariant = std::variant<RequestHandler, StreamingHandler
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
                                      ,
                                      AsyncRequestHandler
#endif
                                      ,
                                      WebSocketEndpoint>;
#else
  using HandlerVariant = std::variant<RequestHandler, StreamingHandler
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
                                      ,
                                      AsyncRequestHandler
#endif
                                      >;
#endif

  // Registers the handler with the options of pGroup, if any. If it throws, none of the methods is registered.
  PathHandlerEntry& setPathInternal(http::MethodBmp methods, std::string_view path, HandlerVariant handlerVariant,
                                    const RouteGroup* pGroup = nullptr);

  // The entry of the route registered with this path pattern. Throws std::invalid_argument if there is none.
  PathHandlerEntry& registeredEntry(std::string_view path);

  // The node ending the path pattern (without its catch-all suffix), null if none
  [[nodiscard]] RadixNode* findPatternNode(std::string_view path) const noexcept;

  // Compile a route pattern and extract param names, wildcard flag, etc.
  // Returns information needed to build the radix tree.
  static ParsedPattern ParsePattern(std::string_view path);

  // Insert a route into the radix tree, splitting edges as needed
  RadixNode* insertRoute(std::string_view path, ParsedPattern&& parsed, bool pathHasTrailingSlash);

  // Return the node ending the path (without its catch-all suffix), created if needed.
  // constraints: those of the parameters of path, in order (same for insertChild).
  RadixNode* insertPath(std::string_view path, std::span<const RouteConstraint> constraints);

  // Split a static radix edge at commonPrefixLen, moving its suffix and metadata to a new child
  void splitRadixEdge(RadixNode& node, std::size_t commonPrefixLen);

  // Reuse a matching Param child or throw if a sibling Param has the same constraint
  static RadixNode* TryReuseOrValidateParam(RadixNode& node, std::string_view path);

  // Attach route metadata (if absent) and mark the registered trailing-slash variant on node
  RadixNode* attachRoute(RadixNode& node, Route&& route, bool pathHasTrailingSlash);

  // Insert a child node at the appropriate position based on priority
  RadixNode* insertChild(RadixNode& node, std::string_view path, std::span<const RouteConstraint> constraints);

  // Insert the child of parent holding a segment with parameters, whose constraints are removed from the front of
  // constraints
  RadixNode& insertParamNode(RadixNode& parent, std::string_view segment,
                             std::span<const RouteConstraint>& constraints);

  // Match a parameter pattern against a path segment, applying per-param constraints.
  bool matchParamParts(std::span<const SegmentPart> parts, std::string_view segment,
                       std::span<const RouteConstraint> constraints);

  // Main matching implementation using radix tree traversal
  const RadixNode* matchImpl(std::string_view path, bool requestHasTrailingSlash);

  // Match the path after pNode, trying its children from the most to the least specific.
  const RadixNode* matchChildren(const RadixNode* pNode, std::string_view path, bool allowCatchAll);

  // The route without parameters of a path, without its trailing slash unless the policy is Strict, null if none
  [[nodiscard]] const LiteralRouteEntry* findLiteral(std::string_view path) const;

  // The handlers of a matched route for the slash variant of the path. Null if it has none, or if only the other
  // variant is registered with the Redirect policy, which sets redirectSlashMode.
  const PathHandlerEntry* resolveSlashVariant(const PathHandlerEntry& handlers, SlashVariants registered,
                                              bool pathHasTrailingSlash,
                                              RoutingResult::RedirectSlashMode& redirectSlashMode) const;

  [[nodiscard]] RoutingResult makeMatchedResult(http::Method method, const PathHandlerEntry& entry,
                                                std::span<const PathParamCapture> pathParams = {}) const;

  [[nodiscard]] RoutingResult makeDefaultResult() const;

  [[nodiscard]] bool hasDefaultHandler() const noexcept {
    return _handler || _streamingHandler
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
           || _asyncHandler
#endif
        ;
  }

  AERONET_NOINLINE RoutingResult matchNonLiteral(http::Method method, std::string_view path, bool pathHasTrailingSlash);

  void cloneNodesFrom(const Router& other);

  static const char* nodeTypeToString(NodeType nodeType);

  void printNode(std::ostream& os, const RadixNode& node, int depth) const;

  std::string_view unescapeAndAllocate(std::string_view input);
  std::string_view allocatePath(std::string_view pathFragment);
  std::span<char> allocateIndices(std::string_view ind);
  void pushBackIndex(RadixNode& node, char indexChar);

  RouterConfig _config;

  RequestHandler _handler;
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  SharedAsyncRequestHandler _asyncHandler;
#endif
  StreamingHandler _streamingHandler;

  PathEntryConfig _defaultPathConfig;

  vector<RequestMiddleware> _globalPreMiddleware;
  vector<ResponseMiddleware> _globalPostMiddleware;

  ObjectPool<RadixNode> _nodePool;
  ObjectPool<Route> _compiledRoutePool;
  RadixNode* _pRootNode{nullptr};
  ObjectArrayPool<char> _charStorage;

  // Literal-only routes are managed exclusively by this map (no radix insertion).
  // Keys are normalized paths (trailing slash handled according to policy).
  LiteralRouteEntries _literalRouteEntries;
  LiteralRouteMap _literalOnlyRoutes;

  // Temporary buffers used during matching; reused across match() calls to minimize allocations.
  vector<PathParamCapture> _pathParamCaptureBuffer;
  StringViewBuffer _matchStateBuffer;
  vector<uint32_t> _uint32VectorBuffer;  // for passing to RouteConstraint matching without per-call allocations

  // The union of the methods registered on the routes (see supportedMethods()). Methods are never unregistered, only
  // all of them by clear().
  http::MethodBmp _routesMethodBmp{};
};

}  // namespace aeronet
