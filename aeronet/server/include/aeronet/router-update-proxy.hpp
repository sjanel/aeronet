#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/router.hpp"

namespace aeronet {

/**
 * RouterUpdateProxy
 *
 * A small proxy object that lets callers post router-updating callbacks to the server's
 * event-loop dispatcher. It provides a fluent API mirroring parts of `Router` so callers
 * can register handlers or middleware from other threads safely. For full semantics of
 * each operation refer to the corresponding `Router::...` method linked in each member's
 * documentation.
 * The router of a MultiHttpServer is the one of each of its servers, which all apply their own copy of the updates.
 * Can be used from the event loop too (handler, middleware), even to remove the running handler: the updates are
 * applied after it.
 */
class RouterUpdateProxy {
  // Posts router updaters to the event loop of each server owning a router.
  struct Dispatcher {
    void operator()(std::function<void(Router&)> updater) const { pDispatch(pServer, std::move(updater)); }

    void (*pDispatch)(void* pServer, std::function<void(Router&)> updater);
    void* pServer;
  };

 public:
  /** Replace the entire router on the server thread. See Router::operator=(Router&&) */
  RouterUpdateProxy& operator=(Router router) {
    _dispatcher([router = std::move(router)](Router& target) mutable { target = std::move(router); });
    return *this;
  }

  /** Clear all handlers and middleware. See Router::clear() */
  RouterUpdateProxy& clear() {
    _dispatcher([](Router& router) { router.clear(); });
    return *this;
  }

  /** Set the default fixed-response handler. See Router::setDefault(RequestHandler) */
  RouterUpdateProxy& setDefault(RequestHandler handler) {
    _dispatcher([handler = std::move(handler)](Router& router) mutable { router.setDefault(std::move(handler)); });
    return *this;
  }

  /** Set the default streaming handler. See Router::setDefault(StreamingHandler) */
  RouterUpdateProxy& setDefault(StreamingHandler handler) {
    _dispatcher([handler = std::move(handler)](Router& router) mutable { router.setDefault(std::move(handler)); });
    return *this;
  }

  /** Set the default asynchronous handler. See Router::setDefault(AsyncRequestHandler) */
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  RouterUpdateProxy& setDefault(AsyncRequestHandler handler) {
    _dispatcher([handler = std::move(handler)](Router& router) mutable { router.setDefault(std::move(handler)); });
    return *this;
  }
#endif

  /** Add a global request middleware. See Router::addRequestMiddleware */
  RouterUpdateProxy& addRequestMiddleware(RequestMiddleware middleware) {
    _dispatcher([middleware = std::move(middleware)](Router& router) mutable {
      router.addRequestMiddleware(std::move(middleware));
    });
    return *this;
  }

  /** Add a global response middleware. See Router::addResponseMiddleware */
  RouterUpdateProxy& addResponseMiddleware(ResponseMiddleware middleware) {
    _dispatcher([middleware = std::move(middleware)](Router& router) mutable {
      router.addResponseMiddleware(std::move(middleware));
    });
    return *this;
  }

  /**
   * PathEntryProxy provides a handle to further configure the route registered with a path
   * (per-path middleware, CORS policy). All operations are dispatched to the server thread, which looks the route up
   * in its router: they fail with std::invalid_argument if it was removed in the meantime.
   */
  class PathEntryProxy {
   public:
    PathEntryProxy(Dispatcher dispatcher, RawChars32 path) noexcept : _dispatcher(dispatcher), _path(std::move(path)) {}

    /** Install per-path request middleware. See PathHandlerEntry::before */
    PathEntryProxy& before(RequestMiddleware middleware) {
      return configure([middleware = std::move(middleware)](PathHandlerEntry& entry) mutable {
        entry.before(std::move(middleware));
      });
    }

    /** Install per-path response middleware. See PathHandlerEntry::after */
    PathEntryProxy& after(ResponseMiddleware middleware) {
      return configure([middleware = std::move(middleware)](PathHandlerEntry& entry) mutable {
        entry.after(std::move(middleware));
      });
    }

    /** Set CORS policy for the registered path. See PathHandlerEntry::cors */
    PathEntryProxy& cors(CorsPolicy policy) {
      return configure(
          [policy = std::move(policy)](PathHandlerEntry& entry) mutable { entry.cors(std::move(policy)); });
    }

#ifdef AERONET_ENABLE_HTTP2
    /** Set HTTP/2 enable mode for the registered path. See PathHandlerEntry::http2Enable */
    PathEntryProxy& http2Enable(PathEntryConfig::Http2Enable mode) {
      return configure([mode](PathHandlerEntry& entry) { entry.http2Enable(mode); });
    }
#endif

    /** Set per-route maximum header size. See PathHandlerEntry::maxHeaderBytes */
    PathEntryProxy& maxHeaderBytes(uint32_t bytes) {
      return configure([bytes](PathHandlerEntry& entry) { entry.maxHeaderBytes(bytes); });
    }

    /** Set per-route maximum body size. See PathHandlerEntry::maxBodyBytes */
    PathEntryProxy& maxBodyBytes(std::size_t bytes) {
      return configure([bytes](PathHandlerEntry& entry) { entry.maxBodyBytes(bytes); });
    }

    /** Set per-route handler deadline. See PathHandlerEntry::timeout */
    PathEntryProxy& timeout(std::chrono::milliseconds ms) {
      return configure([ms](PathHandlerEntry& entry) { entry.timeout(ms); });
    }

   private:
    // Posts a call of 'configurer' with the entry of the path.
    template <class Configurer>
    PathEntryProxy& configure(Configurer configurer) {
      _dispatcher([path = _path, configurer = std::move(configurer)](Router& router) mutable {
        configurer(router.registeredEntry(path));
      });
      return *this;
    }

    Dispatcher _dispatcher;
    RawChars32 _path;
  };

  /**
   * Register a fixed (non-streaming) handler for a single HTTP method and path.
   * This operation is dispatched to the server event-loop and applied there.
   * Returns a PathEntryProxy for further per-path configuration.
   *
   * See also: Router::setPath(http::Method, std::string_view, Router::RequestHandler)
   */
  PathEntryProxy setPath(http::Method method, std::string_view path, RequestHandler handler) {
    return setPathImpl(method, path, std::move(handler));
  }

  /**
   * Register a fixed (non-streaming) handler for a bitmap of methods and a path.
   * This operation is dispatched to the server event-loop and applied there.
   * Returns a PathEntryProxy for further per-path configuration.
   *
   * See also: Router::setPath(http::MethodBmp, std::string_view, RequestHandler)
   */
  PathEntryProxy setPath(http::MethodBmp methods, std::string_view path, RequestHandler handler) {
    return setPathImpl(methods, path, std::move(handler));
  }

  /**
   * Register a streaming handler for a single HTTP method and path.
   * This operation is dispatched to the server event-loop and applied there.
   * Returns a PathEntryProxy for further per-path configuration.
   *
   * See also: Router::setPath(http::Method, std::string_view, StreamingHandler)
   */
  PathEntryProxy setPath(http::Method method, std::string_view path, StreamingHandler handler) {
    return setPathImpl(method, path, std::move(handler));
  }

  /**
   * Register a streaming handler for a bitmap of methods and a path.
   * This operation is dispatched to the server event-loop and applied there.
   * Returns a PathEntryProxy for further per-path configuration.
   *
   * See also: Router::setPath(http::MethodBmp, std::string_view, StreamingHandler)
   */
  PathEntryProxy setPath(http::MethodBmp methods, std::string_view path, StreamingHandler handler) {
    return setPathImpl(methods, path, std::move(handler));
  }

  /**
   * Register an async handler for a single HTTP method and path.
   * This operation is dispatched to the server event-loop and applied there.
   * Returns a PathEntryProxy for further per-path configuration.
   *
   * See also: Router::setPath(http::Method, std::string_view, AsyncRequestHandler)
   */
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  PathEntryProxy setPath(http::Method method, std::string_view path, AsyncRequestHandler handler) {
    return setPathImpl(method, path, std::move(handler));
  }
#endif

  /**
   * Register an async handler for a bitmap of HTTP methods and a path.
   * This operation is dispatched to the server event-loop and applied there.
   * Returns a PathEntryProxy for further per-path configuration.
   *
   * See also: Router::setPath(http::MethodBmp, std::string_view, AsyncRequestHandler)
   */
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  PathEntryProxy setPath(http::MethodBmp methods, std::string_view path, AsyncRequestHandler handler) {
    return setPathImpl(methods, path, std::move(handler));
  }
#endif

 private:
  friend class SingleHttpServer;
  friend class MultiHttpServer;

  /**
   * Construct a RouterUpdateProxy.
   *
   * @param pDispatch Posts an updater callback to the event loop of the server 'pServer'.
   * @param pServer The server owning the router.
   */
  RouterUpdateProxy(void (*pDispatch)(void* pServer, std::function<void(Router&)> updater), void* pServer) noexcept
      : _dispatcher{pDispatch, pServer} {}

  /**
   * Internal helper that posts a setPath call to the dispatcher and returns
   * a PathEntryProxy configuring the registered route. The method parameter
   * is forwarded to Router::setPath.
   */
  template <typename MethodTag, typename Handler>
  PathEntryProxy setPathImpl(MethodTag method, std::string_view path, Handler handler) {
    // Make an owning copy of `path` for the posted callback. The dispatcher may
    // execute the lambda asynchronously on the server thread, so a
    // std::string_view would dangle if the caller's storage is destroyed.
    RawChars32 ownedPath(path);
    _dispatcher([method, ownedPath, handler = std::move(handler)](Router& router) mutable {
      router.setPath(method, ownedPath, std::move(handler));
    });
    return {_dispatcher, std::move(ownedPath)};
  }

  Dispatcher _dispatcher;
};

}  // namespace aeronet
