# Routing

A `Router` maps a method and a path to a handler. Build it before creating the server, then hand it over:

```cpp
#include <utility>

Router router;
router.setPath(http::Method::GET, "/hello", [](const HttpRequestView&) { return HttpResponse(200).body("hello\n"); });
router.setPath(http::Method::GET | http::Method::POST, "/echo", [](const HttpRequestView& req) {
  return HttpResponse(200).body(req.body());
});

SingleHttpServer server(HttpServerConfig{}.withPort(8080), std::move(router));
server.run();
```

## Handlers

A route takes one of three kinds of handlers, all registered with `setPath()`:

| Handler | Signature | Use it when |
| --- | --- | --- |
| Synchronous | `HttpResponse(const HttpRequestView&)` | The response is computed quickly, without blocking. The common case. |
| Streaming | `void(const HttpRequestView&, HttpResponseWriter&)` | The body is too large to build in memory, and is written piece by piece. See [Streaming responses](streaming-responses.md). |
| Async | `RequestTask<HttpResponse>(HttpRequestView&)` | The handler waits for a database, another service, or any blocking call. See [Async handlers](async-handlers.md). |

All handlers of a server run on its event-loop thread: a handler that blocks delays every other connection of that thread.

## Registering routes

- `setPath(methods, path, handler)` registers a handler for one method or a set of methods, combined with `|`. Each method of a path has its own handler: registering `POST` on a path that has a `GET` handler keeps both, and registering the same method again replaces its handler.
- `setDefault(handler)` registers a fallback for requests that match no path. A streaming fallback can be registered next to a synchronous one; see [Dispatch precedence](#dispatch-precedence).
- A request whose path matches no route, without fallback, receives `404 Not Found`. A request whose path exists but not for its method receives `405 Method Not Allowed`, with an `Allow` header listing the methods registered on the path, like `Router::allowedMethods()`.
- `HEAD` requests use the `GET` handler when no `HEAD` handler is registered; the server sends the headers without the body.
- `OPTIONS` (CORS preflight, `OPTIONS *`), `TRACE`, and `CONNECT` are handled by the server, see [HTTP/1.1 conformance](../reference/http-conformance.md#configurable-behaviors). The `Allow` header of `OPTIONS *` lists the methods of `Router::supportedMethods()` (registered on at least one route, or all of them with a fallback), `TRACE` only when it is echoed.

`setPath()` returns the route entry, to attach per-route options (see [Per-route options](#per-route-options)).

## Path patterns

A path starts with `/` and is split into segments at each `/`. Empty segments (`//`) are not allowed. A segment is a literal, a pattern mixing literals and parameters, or a final wildcard.

| Pattern | Matches | Parameters |
| --- | --- | --- |
| `/users/{id}` | `/users/42` | `id` = `42` |
| `/users/{id}/posts/{post}` | `/users/42/posts/7` | `id` = `42`, `post` = `7` |
| `/api/v{}/search-{}` | `/api/v3/search-books` | `0` = `3`, `1` = `books` |
| `/users/{id:[0-9]+}` | `/users/42`, not `/users/me` | `id` = `42` |
| `/assets/*` | `/assets/app.js`, `/assets/css/site.css` | none |
| `/api/{{version}}/data` | `/api/{version}/data` | none |

**Parameters.** `{name}` captures part of a segment under `name`. `{}` captures it under a numeric key, `"0"`, `"1"`, and so on in order. A path uses either named or unnamed parameters, not both. A segment may mix literals and parameters (`foo{}bar`), but two parameters must be separated by a literal: a parameter stops at the first occurrence of the literal after it, or at the last one if this literal ends the segment (`{name}s` matches `classes`).

**Constraints.** `{name:pattern}` only matches values accepted as a whole by a regular expression (ECMAScript). Characters and character classes with repetitions, such as `[0-9]+`, `\d+`, or `[a-zA-Z0-9_-]{3,32}`, use a fast built-in matcher, in a time linear in the size of the value. The other expressions (groups, alternation, assertions, POSIX classes) fall back to `std::regex`, much slower. With libstdc++, neither takes an exponential time nor a stack growing with the value, except the expressions with back-references, which only match values of at most 128 bytes. A `{` that starts no repetition is a literal character. Constraints are compiled when the route is registered, and an invalid one throws `std::regex_error`. A value that fails a constraint lets matching continue with the other routes.

**Wildcard.** A final segment that is exactly `*` matches any remaining suffix, slashes included: `/assets/*` does not match `/assets-old`. It also matches the path without suffix (`/assets`). Elsewhere, and inside a longer segment (`seg*`), `*` is a literal asterisk. The suffix matched by the wildcard is not exposed as a parameter: read it from `req.path()`.

**Literal braces.** `{{` and `}}` stand for literal `{` and `}`.

`setPath()` throws `std::invalid_argument` on an invalid pattern: a path not starting with `/`, an empty segment, an unterminated `{`, two consecutive parameters, an invalid parameter name, mixed named and unnamed parameters, or a pattern conflicting with an existing one: at the same place of two paths, two different segments starting with a parameter need different constraints (`/users/{id}` conflicts with `/users/{name}/posts` and `/users/{id}.txt`). Registering a streaming handler for a method that already has a synchronous one, or the reverse, throws `std::logic_error`. When `setPath()` throws, it registers none of its methods.

### Matching order

When several routes match a path, the most specific wins:

1. a literal segment, over
2. a parameter with a constraint, over
3. a parameter without constraint, over
4. the final wildcard.

`/users/me` is thus served by a `/users/me` route even when `/users/{id}` exists. Segments are compared from left to right, among the routes that match the whole path: with `/users/me/posts` and `/users/{id}/files`, `/users/me/files` is served by the second one. When several constrained parameters accept the same segment, the first registered wins.

### Reading parameters

```cpp
#include <string_view>

Router router;
router.setPath(http::Method::GET, "/users/{id:[0-9]+}/posts/{post}", [](const HttpRequestView& req) {
  const std::string_view userId = req.pathParamValueOrEmpty("id");
  const auto postId = req.pathParamValue("post");  // std::optional, empty if absent
  return HttpResponse(200).body(userId);
});
```

`pathParams()` returns all of them as a map. Like every view of the request, parameter values point into the connection buffer and are valid until the handler returns: copy them to keep them longer (see [Request lifetime](requests.md#lifetime-of-request-data)).

## Trailing slashes

`RouterConfig::trailingSlashPolicy` decides how `/foo` and `/foo/` relate. An exact match is always served first; the policy only applies when the request differs from a registered route by a final slash. The root path `/` is never rewritten.

| Policy | Request `/foo/`, route `/foo` | Request `/foo`, route `/foo/` | Routes `/foo` and `/foo/` |
| --- | --- | --- | --- |
| `Normalize` (default) | served by `/foo` | served by `/foo/` | one canonical route: the first registration is kept |
| `Redirect` | `301` to `/foo` | `301` to `/foo/` | one canonical route: the first registration is kept |
| `Strict` | `404` | `404` | two distinct routes |

```cpp
RouterConfig routerConfig;
routerConfig.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict);
Router router(routerConfig);
```

Use `Strict` for APIs where the two forms mean different resources, `Redirect` to enforce canonical public URLs, and `Normalize` to accept both without duplicate registrations.

The `Location` of a redirect is the request path, percent-encoded. A path starting with `//` (`//evil.example/` matches a route starting with a parameter) would make it a reference to another host (RFC 3986 §4.2): it starts with `/.` instead (`Location: /.//evil.example`), which a client resolves to the same path on this origin (RFC 3986 §5.2.4).

## Dispatch precedence

A path can have synchronous and streaming handlers for different methods (for instance a streaming `GET` and a synchronous `POST`), but a given method of a path has only one handler: registering a streaming handler for a method that already has a synchronous one throws `std::logic_error`. For a request, the server picks, in this order:

1. the streaming handler of the matched path and method,
2. the synchronous or async handler of the matched path and method,
3. the streaming fallback (`setDefault(StreamingHandler)`),
4. the synchronous or async fallback.

## Route groups

`router.group(prefix)` registers routes under a common prefix, with shared options:

```cpp
#include <chrono>

Router router;
auto api = router.group("/api/v1");
api.withMaxBodyBytes(64 * 1024).withTimeout(std::chrono::seconds{5});
api.addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::Continue(); });
api.setPath(http::Method::GET, "/users", [](const HttpRequestView&) { return HttpResponse(200); });   // /api/v1/users
api.setPath(http::Method::POST, "/users", [](const HttpRequestView&) { return HttpResponse(201); });  // /api/v1/users

auto admin = api.group("/admin");  // /api/v1/admin/..., inherits the options and middleware of api
admin.setPath(http::Method::DELETE, "/cache", [](const HttpRequestView&) { return HttpResponse(204); });
```

A group applies its options when a route is registered through it, before its handler becomes reachable, so set them before registering routes. Options set on a route afterwards override the group's. A group does not own the router, which must outlive it.

## Per-route options

The entry returned by `setPath()` carries options for that route:

```cpp
#include <chrono>

Router router;
router.setPath(http::Method::POST, "/login", [](const HttpRequestView&) { return HttpResponse(204); })
    .maxBodyBytes(4096)  // a login form needs far less than the server-wide limit
    .timeout(std::chrono::seconds{5})
    .before([](HttpRequestView&) { return MiddlewareResult::Continue(); });
```

| Option | Effect |
| --- | --- |
| `maxHeaderBytes(n)`, `maxBodyBytes(n)` | Lower limits for this route. As for the server, `maxBodyBytes` applies to the body as received, [before its decompression](compression.md#request-body-decompression). A route can only tighten the server limits (`HttpServerConfig::maxHeaderBytes` and `maxBodyBytes`): a larger value is capped to the server limit, with a warning, also after a config update lowering it. A route without its own limit follows the server limit. Set the server limit to the largest value any route needs. |
| `timeout(duration)` | Deadline for the request, from the reception of its head, as over HTTP/2: when it expires, the server answers `408 Request Timeout` and closes the connection. The reception of its body does not push it back, and it ends with the response. Enforced while the body is received and for async and streaming handlers; a synchronous handler cannot be interrupted. |
| `before(middleware)`, `after(middleware)` | Middleware of this route only, see [Middleware](middleware.md). |
| `cors(policy)` | CORS policy of this route, see [CORS](cors.md). |
| `http2Enable(mode)` | Force HTTP/2 on or off for this route, regardless of the global setting. |

## Updating routes at runtime

A router passed to the server constructor is ready when the server starts, which is the simplest model. To change routes while the server runs, use `server.router()`, which returns a proxy forwarding each change to the event-loop thread, or `postRouterUpdate()` to apply several changes at once:

```cpp
SingleHttpServer server(HttpServerConfig{});
auto handle = server.startDetached();

// From any thread:
server.router().setPath(http::Method::GET, "/feature", [](const HttpRequestView&) { return HttpResponse(200); });
server.postRouterUpdate([](Router& router) {
  router.setPath(http::Method::GET, "/a", [](const HttpRequestView&) { return HttpResponse(200); });
  router.setPath(http::Method::GET, "/b", [](const HttpRequestView&) { return HttpResponse(200); });
});
```

An update is applied by the event loop at its next iteration (immediately when the server is not running). `SingleHttpServer::router()` waits for it, and rethrows its exception if it fails. `postRouterUpdate()` never waits, and an update that fails is logged. Requests that already started keep their handler: an async handler suspended during an update completes with the handler it started with. The updates still queued when the server stops are applied before it is stopped.

With a `MultiHttpServer`, each event loop applies its own copy of the update (handlers and middleware included) to its own router. `router()` does not wait for them: for a short time, some of them may still serve the previous routes. An update that fails is logged.

### From a handler or a middleware

A handler or a middleware can change the routes of its own server, and even remove itself. `router()` does not wait there, since the event loop that applies the update is the thread running the handler: the update is queued, and applied after the current iteration of the event loop. It is not applied right away because it could destroy the running handler, or the middleware and the CORS policy of its request. As a consequence:

- The previous routes may still serve the requests already received, and the next request of a client that sends it as soon as it gets the response.
- An update that fails is logged, `router()` does not throw.

To answer once the new routes are in place, or to handle the failure of an update, call `SingleHttpServer::router()` in the [deferred work](async-handlers.md) of an async handler. It waits there, as in any thread other than the event loop:

```cpp
SingleHttpServer server(HttpServerConfig{});
server.router().setPath(http::Method::POST, "/enable", [&server](HttpRequestView& req) -> RequestTask<HttpResponse> {
  co_await req.deferWork([&server] {
    server.router().setPath(http::Method::GET, "/feature", [](const HttpRequestView&) { return HttpResponse(200); });
  });
  co_return HttpResponse(200);  // the client can now use /feature
});
server.run();
```

## Tests

- Patterns, constraints, wildcard, escapes, trailing slashes, and precedence: [router_test.cpp](../../aeronet/http/test/router_test.cpp).
- Constraints, the same as with `std::regex` (`RouteConstraintTest.MatchesTheSameValuesAsStdRegex`), and long values (`RouteConstraintTest.LongValues*`): [route-constraint_test.cpp](../../aeronet/http/test/route-constraint_test.cpp).
- Route groups, and registrations that throw: [route-group_test.cpp](../../aeronet/http/test/route-group_test.cpp).
- Per-route timeouts, not pushed back by the body and ending with a streamed response: `HttpContentLength.PerRouteTimeout*` in [tests/http-additional_test.cpp](../../tests/http-additional_test.cpp), and the `HttpRouteTimeout` tests in [tests/http-core_test.cpp](../../tests/http-core_test.cpp).
- Per-route limits capped by the server limits, and following their changes: `ClampConfigs*` in [router_test.cpp](../../aeronet/http/test/router_test.cpp), `GlobalLimitsUpdateAppliesToRoutes` and `RouteLimitAboveGlobalLimitIsCapped` in [tests/http-routing_test.cpp](../../tests/http-routing_test.cpp).
- Updates at runtime: `RouterUpdateProxy.*` in [tests/http-routing_test.cpp](../../tests/http-routing_test.cpp) (`RouterUpdateProxy.From*` from handlers, middleware and deferred work), during a stop `HttpRouterUpdate.*` in [tests/http-server-lifecycle_test.cpp](../../tests/http-server-lifecycle_test.cpp), and with several event loops `MultiHttpServerRouterUpdate.*` in [tests/multi-http-server_test.cpp](../../tests/multi-http-server_test.cpp).
- End-to-end routing, `404` / `405`, and trailing slash redirects, their `Location` included (`HttpTrailingSlash.RedirectLocation*`): [tests/http-routing_test.cpp](../../tests/http-routing_test.cpp), and over HTTP/1.1 and HTTP/2: [tests/http-protocol-parity_test.cpp](../../tests/http-protocol-parity_test.cpp).
