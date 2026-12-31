# Async handlers

An async handler is a C++20 coroutine returning `RequestTask<HttpResponse>`. It can suspend while it waits for the request body or for blocking work running on a background thread, and the event loop serves the other connections meanwhile. This guide explains when async handlers pay off, how they behave, which rules keep them safe, and what they cost.

!!! tip "In one sentence"
    Use a synchronous handler for anything fast and in memory, and an async handler with `co_await req.deferWork(...)` for anything that blocks: database calls, calls to other services, file system or CPU-heavy work. Never block inside the coroutine body itself.

## Why the event loop must never block

An aeronet server thread runs one event loop that serves all its connections. A synchronous handler runs on that thread: while it runs, no other request of the same thread progresses, whatever its connection.

That is the right model for short handlers, which is most of them: no thread switch, no allocation, no synchronization. It breaks down as soon as a handler waits: one millisecond of blocking per request caps the event loop at roughly 1,000 requests per second, and every other client waits in line (see [Performance](#performance)).

An async handler splits the request in two:

- the coroutine body, which still runs on the event loop thread, and must stay short;
- `deferWork()` calls, which run the blocking parts on a thread of the server's pool and resume the coroutine on the event loop once they complete.

## Choosing a handler type

| Workload | Handler | Why |
| --- | --- | --- |
| In-memory logic, cache hits, small computations (microseconds) | Synchronous | Cheapest path: no coroutine frame, no thread. |
| Large or slow uploads, early validation of the request head | Async (`bodyAwaitable()`, `readBodyAsync()`) | The handler is dispatched as soon as the head arrives. |
| Blocking I/O: database, other HTTP services, blocking SDKs, file system | Async + `deferWork()` | The event loop keeps serving other connections. |
| CPU-heavy work (hashing, image processing, compression) | Async + `deferWork()` if the machine has spare cores, otherwise synchronous on more server threads | A background thread only helps when it can run in parallel. |
| Large generated responses | Streaming (`HttpResponseWriter`) | Sends the response piece by piece; see [Streaming responses](streaming-responses.md). |
| Many clients waiting for server-side events | WebSocket | A pool thread held by each waiting client does not scale to thousands; see [WebSocket](../protocols/websocket.md). |

## Your first async handler

```cpp
#include <aeronet/aeronet-server.hpp>
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

using namespace aeronet;

namespace {

// Stands for any blocking call: a database client, a blocking SDK, a file read...
std::string LoadGreeting(std::string_view name) {
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  return "Hello, " + std::string(name) + "!\n";
}

}  // namespace

int main() {
  Router router;
  router.setPath(http::Method::GET, "/greet/{name}", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    // Runs on a background thread: the event loop serves the other connections meanwhile.
    std::string greeting =
        co_await req.deferWork([&req] { return LoadGreeting(req.pathParamValueOrEmpty("name")); });
    // Back on the event loop thread.
    co_return HttpResponse(200).body(std::move(greeting));
  });

  SingleHttpServer server(HttpServerConfig{}.withPort(8080), std::move(router));
  server.run();
}
```

Three things make this a coroutine handler:

- it takes a non-const `HttpRequestView&` (the request is not copied, and it stays valid until the coroutine completes);
- it returns `RequestTask<HttpResponse>`;
- it uses `co_await` / `co_return`.

`Router::setPath()` recognizes the signature, nothing else is needed. The work function captures the request by reference: this is safe, see [Lifetime and thread-safety rules](#lifetime-and-thread-safety-rules).

A runnable program with several endpoints is in [examples/async-handlers.cpp](../../examples/async-handlers.cpp) (binary `aeronet-async-handlers`).

## Registering async handlers

Every registration API accepts coroutine handlers: paths, route groups and the default handler. Route options (CORS, middleware, limits, timeouts) apply to them like to the other handler kinds.

```cpp
#include <string>
#include <string_view>

Router router;

// Several methods for the same handler.
router.setPath(http::Method::GET | http::Method::HEAD, "/status",
               [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(200).body("up\n"); });

// Route groups.
auto api = router.group("/api/v1");
api.setPath(http::Method::POST, "/jobs", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
  const std::string_view body = co_await req.bodyAwaitable();
  co_return HttpResponse(http::StatusCodeAccepted).body("queued " + std::to_string(body.size()) + " bytes\n");
});

// Fallback handler.
router.setDefault(
    [](HttpRequestView& req) -> RequestTask<HttpResponse> { co_return req.makeResponse(http::StatusCodeNotFound); });
```

A handler may also return immediately with `co_return`, without awaiting anything: it then completes during its dispatch, like a synchronous handler (at a slightly higher cost, see [Performance](#performance)).

An exception escaping the coroutine (from its body, or rethrown by `co_await`) produces a `500 Internal Server Error`, exactly like a throwing synchronous handler. So does a function returning a `RequestTask` that throws when called, through the response middleware and the metrics, even before its body arrived (test: `HandlerThrowingWhenCalledBeforeItsBodyGoesThroughThePipeline` in [http-async_test.cpp](../../tests/http-async_test.cpp)).

## How a request flows

### HTTP/1.1

1. The request head is parsed. The handler is dispatched **as soon as the head is complete**, even if the body is still being received: the coroutine can validate the head, start work, or decide to reject the request before the body has arrived.
2. Request middleware, CORS checks and `OPTIONS` / `TRACE` handling run first, like for any route. When one of them answers before the body was received, the server closes the connection after the response, which announces it (`Connection: close`): the rest of the body cannot be skipped reliably.
3. The coroutine runs on the event loop until its first suspension:
    - `co_await req.bodyAwaitable()` / `readBodyAsync()` suspends until the whole body is received (it completes right away if it already is);
    - `co_await req.deferWork(work)` suspends until `work` returns on its thread of the pool.
4. On `co_return`, the response middleware runs, then the response is sent. If the handler completed without reading the body, the response is sent once the body was fully received, to keep the connection in sync. Unless the client waits for `100 Continue` (`Expect: 100-continue`), only sent once the handler waits for the body: the response is then sent right away, and the connection closes after it.
5. The requests pipelined behind it on the same connection are then served, in order.

While a handler runs with its whole request received, the server does not read the next bytes of the connection: they stay in the socket until the handler completes. This keeps the request memory stable (its views stay valid), bounds what a client can make the server buffer, and lets TCP flow control push back on a client sending more than it should.

### HTTP/2

1. Each stream is independent: a suspended handler never delays the other streams of the connection.
2. The handler is dispatched **once the whole request body is received** (`END_STREAM`): `bodyAwaitable()` and `readBodyAsync()` complete right away, and the per-route body limit is checked before the dispatch.
3. A stream reset by the client (`RST_STREAM`) or answered by a route timeout does not interrupt the running work: the coroutine is destroyed once its work completes, without being resumed. Until then, it keeps counting against `maxConcurrentStreams`, like an open stream: above this limit, the new streams of the connection are refused with `REFUSED_STREAM`, whatever their route, so that opening then resetting streams cannot pile up work without limit.

Tests: `WorkOfResetStreamsCountsAgainstMaxConcurrentStreams`, `TimedOutHandlerIsCountedInTheRequestMetrics` and `LastDeferredResponseAfterGoAwayClosesTheConnectionRightAway` in [http-async_test.cpp](../../tests/http-async_test.cpp), `OrphanedAsyncTasksCountAgainstMaxConcurrentStreams` in [http2-protocol-handler-async_test.cpp](../../aeronet/server/test/http2-protocol-handler-async_test.cpp).

### Summary

| Behavior | HTTP/1.1 | HTTP/2 |
| --- | --- | --- |
| Dispatch | As soon as the head is parsed | Once the whole body is received |
| Concurrency on one connection | One request at a time (pipelined requests are served in order) | One handler per stream, all in parallel |
| Client disconnects while work runs | Noticed after the handler completes (or by the route timeout) | `RST_STREAM`, or a reset connection: the stream is closed, the work completes in the background. A client only ending its side still gets its response |
| Route timeout expires | `408 Request Timeout`, then the connection is closed | `408 Request Timeout`, which ends the stream |
| Keep-alive idle timeout | Does not apply while the handler works (deferred work included), applies while it only waits for the rest of its body | Does not apply to a connection with active streams |

## Awaitables

### Reading the request body

```cpp
#include <cstdint>
#include <string>
#include <string_view>

Router router;

// Aggregated: the whole body at once.
router.setPath(http::Method::POST, "/upload", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
  const std::string_view body = co_await req.bodyAwaitable();
  co_return HttpResponse(200).body("received " + std::to_string(body.size()) + " bytes\n");
});

// In chunks, for instance to feed an incremental parser or a hash.
router.setPath(http::Method::POST, "/checksum", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
  std::uint32_t checksum = 0;
  while (req.hasMoreBody()) {
    const std::string_view chunk = co_await req.readBodyAsync(16UL * 1024UL);
    for (const char ch : chunk) {
      checksum = (checksum * 31U) + static_cast<unsigned char>(ch);
    }
  }
  co_return HttpResponse(200).body(std::to_string(checksum) + "\n");
});
```

- The body is buffered by the server (decompressed if needed, de-chunked), within the `maxBodyBytes` limits of the server and of the route. `readBodyAsync()` gives a chunked access to it; it does not stream the upload from the socket. Tests: `CompressedBodyCanBeReadInChunks` in [http-async_test.cpp](../../tests/http-async_test.cpp), `AsyncHandlerReadsACompressedBodyInChunks` in [http-protocol-parity_test.cpp](../../tests/http-protocol-parity_test.cpp).
- A request is read either with `bodyAwaitable()` / `body()`, or with `readBodyAsync()` / `readBody()`: once one style was used, the other one throws `std::logic_error`.
- `readBody()` cannot wait: while the body is being received (over HTTP/1.1, the handler starts before it), `hasMoreBody()` is true and `readBody()` throws `std::logic_error`, which answers `500` if the handler does not catch it. `co_await req.readBodyAsync()` waits for the body. Tests: `ReadBodyBeforeTheBodyIsReceivedThrows` in [http-async_test.cpp](../../tests/http-async_test.cpp) and [http-request-view_test.cpp](../../aeronet/http/test/http-request-view_test.cpp).
- `body()` cannot wait either: until the body is received, it is empty, in the handler as in a request middleware. It selects no reading style then, so the body can still be awaited with `bodyAwaitable()` or `readBodyAsync()`. Tests: `BodyCalledBeforeTheBodyIsReceivedDoesNotLoseIt` in [http-async_test.cpp](../../tests/http-async_test.cpp), `BodyBeforeTheBodyIsReceivedSelectsNothing` in [http-request-view_test.cpp](../../aeronet/http/test/http-request-view_test.cpp).
- A client that stops sending its body is closed after `keepAliveTimeout` without receiving anything from it, as on a synchronous route, whether the handler awaits the body or already completed. With `bodyReadTimeout`, it is answered `408` instead when that timeout is the shorter one, also after its `100 Continue` or behind pipelined requests. Deferred work counts for neither: their timers stop while it runs, and a full window starts once it ends. Tests: `StalledUploadIsClosedByTheKeepAliveTimeout`, `StalledUploadBehindBatchedOutputIsAnsweredByTheBodyReadTimeout`, `UploadMakingProgressIsNotClosedByTheKeepAliveTimeout`, `UploadMakingProgressIsNotClosedByTheBodyReadTimeout`, `KeepAliveTimeoutDoesNotCountTheDeferredWork`, `BodyReadTimeoutDoesNotCountTheDeferredWork` and `CompletedZerocopySendDoesNotExposeDeferredWorkToTheKeepAliveTimeout` in [http-async_test.cpp](../../tests/http-async_test.cpp).
- Trailers (chunked requests, HTTP/2) are available through `req.trailers()` once the body was awaited.
- A handler answering without waiting for its body is answered once the body is received, without decompressing it: a corrupted body changes nothing. Response middleware and metrics then see no body. Test: `BodyOfAnAnsweredRequestIsNotDecompressed` in [http-async_test.cpp](../../tests/http-async_test.cpp).
- `Expect: 100-continue` is answered with `100 Continue` once the handler waits for the body, so that a handler answering from the head alone (after `deferWork()` for instance) does not make the client send it.

### Running blocking work with deferWork()

`req.deferWork(work)` hands `work` to the [thread pool](#size-the-thread-pool-and-shed-the-excess-load) of the server, suspends the coroutine, and resumes it on the event loop thread with the value returned by `work`.

```cpp
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>

struct Report {
  explicit Report(int lines) : lineCount(lines) {}

  int lineCount;
};

Router router;
router.setPath(http::Method::POST, "/reports", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
  // A work function may return nothing...
  co_await req.deferWork([] { /* warm a cache, write an audit record... */ });

  // ... be move-only...
  auto settings = std::make_unique<std::string>("compact");
  const std::size_t settingsSize = co_await req.deferWork([owned = std::move(settings)] { return owned->size(); });

  // ... and return a type that is not default constructible.
  const Report report = co_await req.deferWork([] { return Report(42); });

  // An exception thrown by the work function is rethrown by co_await.
  std::string error;
  try {
    co_await req.deferWork([] { throw std::runtime_error("database unavailable"); });
  } catch (const std::exception& ex) {
    error = ex.what();
  }
  if (!error.empty()) {
    co_return HttpResponse(http::StatusCodeServiceUnavailable).body(error);
  }

  co_return HttpResponse(200).body(std::to_string(report.lineCount + static_cast<int>(settingsSize)));
});
```

Key properties:

- **Return value**: `co_await` returns the value returned by the work function (a returned reference is copied, the work being over when the coroutine resumes).
- **Exceptions**: thrown by the work function, they are rethrown by `co_await`. When the thread pool rejects the work (its queue is full, or no thread can be started), `co_await` throws `std::system_error` with `std::errc::resource_unavailable_try_again`, without running it.
- **Thread pool**: the work runs on a thread of a pool owned by the server, which a `MultiHttpServer` shares among all its event loops. Threads start on demand up to `threadPool.maxThreads`, are reused from one call to the next, and stop after `threadPool.idleThreadTimeout` without work. Past `maxThreads` running work functions, the work waits for a free thread, in submission order. Group consecutive blocking calls in one `deferWork()` when they do not need the event loop in between.
- **Signals**: on Linux, the threads of the pool inherit the signal mask of the event loop, which blocks `SIGPIPE` (see [Performance](../operations/performance.md#settings)): a write to a closed pipe or socket from the work function fails with `EPIPE` instead of raising `SIGPIPE`.
- **Resumption**: the coroutine always resumes on the event loop thread of its connection. Everything between two `co_await` runs there, like a synchronous handler.
- **No cancellation**: a running work function cannot be interrupted. Bound its duration in the blocking call itself (database statement timeouts, client timeouts...).

### Supported awaitables

A `RequestTask` coroutine accepts exactly these awaitables (the `RequestTaskAwaitable` concept): `bodyAwaitable()`, `readBodyAsync()`, `deferWork()`, `std::suspend_always` and `std::suspend_never`. Any other awaitable fails to compile.

The reason: the server knows when its own awaitables complete. A coroutine suspended by an awaitable it does not know is resumed right away, and an awaitable resuming the coroutine by itself later (from another thread, typically) would resume it twice. To integrate an asynchronous library, call its blocking API (or wait for its future) inside `deferWork()`.

An awaitable that never suspends, or that resumes the coroutine before returning from `await_suspend()`, can opt in with an `AeronetAwaitableTag` member:

```cpp
#include <coroutine>

// Completes synchronously (await_ready() is always true): safe to await in a RequestTask.
struct CachedValue {
  using AeronetAwaitableTag = void;

  [[nodiscard]] bool await_ready() const noexcept { return true; }
  void await_suspend(std::coroutine_handle<> /*handle*/) const noexcept {}
  [[nodiscard]] int await_resume() const noexcept { return value; }

  int value;
};

static_assert(RequestTaskAwaitable<CachedValue>);

Router router;
router.setPath(http::Method::GET, "/cached", [](HttpRequestView&) -> RequestTask<HttpResponse> {
  const int value = co_await CachedValue{42};
  co_return HttpResponse(200).body(std::to_string(value));
});
```

A `RequestTask` is not awaitable itself: share code between handlers with regular functions, called from the coroutine or from a work function.

## Lifetime and thread-safety rules

### What stays valid

While a handler is running, including across suspensions:

- **The request** (method, path, headers, query and path parameters, body, trailers): all its views stay valid until the coroutine completes. The server copies the request head out of the connection buffer when the handler is dispatched, and does not touch the input buffer while the handler holds it.
- **The coroutine frame** (its local variables) and **the request** stay alive until the running work completes, **even if the connection is closed or the HTTP/2 stream reset meanwhile**. The coroutine is then destroyed without being resumed. A work function may therefore capture locals and the request by reference.
- **The handler object** (the lambda and its captures) stays alive until the coroutine completes, even if the router replaces or removes the route meanwhile.
- **The server**: destroying a server waits for the work functions still running for it.

### What a work function may do

A work function runs on its own thread, concurrently with the event loop and with other work functions.

| In a work function | Safe? |
| --- | --- |
| Read the request head: `path()`, `method()`, headers, query and path parameters | Yes: the server does not modify them while the work runs. A body received meanwhile is decompressed once the work ends, which then updates its `Content-Encoding` and `Content-Length` headers |
| Read the body obtained with `co_await req.bodyAwaitable()` **before** calling `deferWork()` | Yes |
| Read or write local variables of the coroutine (captured by reference) | Yes: the coroutine is suspended until the work completes |
| Call `req.body()`, `readBody()`, `hasMoreBody()`, `trailers()`, or await anything on the request | No: await the body in the coroutine first, then pass it to the work. The server does not modify the request while the work runs: a body received meanwhile only becomes readable once it ends |
| Call `req.makeResponse()` | No: the response uses the compression state and a recycled buffer of the event loop thread. Call it in the coroutine, after `co_await` |
| Build a plain `HttpResponse` | Yes: it uses no state of the event loop |
| Use application state shared with other requests | Only with synchronization (mutex, atomics, thread-safe pool) |
| Use the router, the server, or `HttpServerConfig` | No |
| Keep `string_view`s of the request after the handler completes | No: copy what must outlive the request |

Tests: `DeferredWorkReadsHeadersUnchangedByTheArrivalOfTheBody`, `RequestStaysUnchangedDuringDeferredWorkWhileItsBodyArrives` and `UndecodableBodyReceivedDuringDeferredWorkIsRejectedOnceItEnds` in [http-async_test.cpp](../../tests/http-async_test.cpp).

### Application state

Work functions of different requests run in parallel: any state they share must be thread-safe. Objects used by work functions must also outlive the server, since the server waits for running work in its destructor: declare them before the server. The captures of a work function are destroyed before its handler resumes, so they cannot outlive the response or the server (test: `WorkCapturesAreDestroyedBeforeTheHandlerResumes` in [http-async_test.cpp](../../tests/http-async_test.cpp)).

```cpp
#include <charconv>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

using namespace aeronet;

namespace {

// Stands for a blocking database client. Used by concurrent work functions: it must be thread-safe (here a mutex,
// typically a connection pool).
class UserRepository {
 public:
  std::optional<std::string> findName(int id) {
    std::scoped_lock lock(_mutex);
    const auto it = _names.find(id);
    if (it == _names.end()) {
      return std::nullopt;
    }
    return it->second;
  }

 private:
  std::mutex _mutex;
  std::unordered_map<int, std::string> _names{{1, "Alice"}, {2, "Bob"}};
};

int ParseId(std::string_view text) {
  int id = 0;
  std::from_chars(text.data(), text.data() + text.size(), id);
  return id;
}

}  // namespace

int main() {
  // Declared before the server: destroyed after it, once the running work completed.
  UserRepository repository;

  Router router;
  router.setPath(http::Method::GET, "/users/{id}", [&repository](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const int id = ParseId(req.pathParamValueOrEmpty("id"));
    const std::optional<std::string> name = co_await req.deferWork([&repository, id] { return repository.findName(id); });
    if (!name) {
      co_return req.makeResponse(http::StatusCodeNotFound);
    }
    co_return req.makeResponse("{\"name\":\"" + *name + "\"}", http::ContentTypeApplicationJson);
  });

  SingleHttpServer server(HttpServerConfig{}.withPort(8080), std::move(router));
  server.run();
}
```

!!! warning "Threads of the pool are reused"
    A `thread_local` value set by a work function is still there for the next work function of the same thread, whatever its request or its server: do not leave request data in it. A thread stops after `threadPool.idleThreadTimeout` without work, so a `thread_local` cache may be rebuilt at any time. Keep shared resources (database connections) in a thread-safe pool owned by the application.

## Use cases

### Process an upload off the event loop

The body stays valid while the coroutine is suspended, whether it was compressed or not: the work function can read it in place, without a copy.

Tests: `DecompressedBodySurvivesCompressedUploadsOfOtherConnections`, `PipelinedCompressedRequestsReadTheirOwnBodies` and `DecompressedBodyOfTimedOutHandlerStaysValidForItsDeferredWork` in [http-async_test.cpp](../../tests/http-async_test.cpp).

```cpp
#include <string>
#include <string_view>

Router router;
router.setPath(http::Method::POST, "/thumbnails", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
  const std::string_view image = co_await req.bodyAwaitable();
  std::string thumbnail = co_await req.deferWork([image] {
    // CPU-heavy processing of the uploaded bytes (decode, resize, encode...).
    return std::string(image.substr(0, image.size() / 4));
  });
  co_return req.makeResponse(thumbnail, "image/png");
});
```

### Reject a request before its upload

An async route is dispatched as soon as the request head arrives. Request middleware runs before the handler: a middleware answering before the body was received makes the server respond right away and close the connection, so a client is not kept uploading a body that will be refused.

```cpp
#include <string>
#include <string_view>

Router router;
auto& upload = router.setPath(http::Method::PUT, "/files/{name}", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
  const std::string_view content = co_await req.bodyAwaitable();
  co_return HttpResponse(http::StatusCodeCreated).body("stored " + std::to_string(content.size()) + " bytes\n");
});
upload.before([](HttpRequestView& req) {
  if (req.headerValueOrEmpty("authorization") != "Bearer secret-token") {
    return MiddlewareResult::ShortCircuit(HttpResponse(http::StatusCodeUnauthorized, "missing credentials\n"));
  }
  return MiddlewareResult::Continue();
});
upload.maxBodyBytes(64UL << 20U);
```

The same applies to CORS rejections. A coroutine that returns its response without awaiting the body is different: its response is only sent once the body was received, unless the client waits for `100 Continue` (`Expect: 100-continue`): it is then sent right away, without `100 Continue`, and the connection closes.

### Call another HTTP service

`HttpClient` is blocking: call it from a work function. An `HttpClient` instance is not thread-safe, so do not share one between concurrent work functions without a lock.

```cpp
#include <aeronet/http-client.hpp>
#include <string>
#include <utility>

Router router;
router.setPath(http::Method::GET, "/weather/{city}", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
  std::string url = "http://weather.internal/api/" + std::string(req.pathParamValueOrEmpty("city"));
  auto upstream = co_await req.deferWork([url = std::move(url)] {
    HttpClient client;
    return client.get(url);
  });
  if (!upstream) {
    co_return req.makeResponse(http::StatusCodeBadGateway, "weather service unreachable\n");
  }
  co_return req.makeResponse(upstream->bodyInMemory(), http::ContentTypeApplicationJson);
});
```

### Chain dependent calls, group independent ones

Each `deferWork()` costs a handoff to the thread pool and a round trip through the event loop (a few microseconds, see [Performance](#performance)). Chain calls when a step needs the event loop (to inspect a result, or to decide whether to continue); otherwise run them in a single work function.

```cpp
#include <future>
#include <string>

Router router;

// Dependent steps: the second call needs the first result.
router.setPath(http::Method::GET, "/orders/{id}/invoice", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
  const std::string customer = co_await req.deferWork([&req] {
    return "customer-of-" + std::string(req.pathParamValueOrEmpty("id"));  // first query
  });
  if (customer.empty()) {
    co_return req.makeResponse(http::StatusCodeNotFound);
  }
  std::string invoice = co_await req.deferWork([&customer] { return "invoice for " + customer; });  // second query
  co_return req.makeResponse(invoice);
});

// Independent calls: one work function, and std::async to run them in parallel.
router.setPath(http::Method::GET, "/dashboard", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
  std::string page = co_await req.deferWork([] {
    auto orders = std::async(std::launch::async, [] { return std::string("orders"); });
    auto invoices = std::async(std::launch::async, [] { return std::string("invoices"); });
    return orders.get() + "," + invoices.get();
  });
  co_return req.makeResponse(page);
});
```

### Size the thread pool and shed the excess load

The work functions of a server run on a thread pool, configured by `HttpServerConfig::threadPool` (`withThreadPool()`):

| Field | Default | Meaning |
| --- | --- | --- |
| `maxThreads` | 512 | Threads running work functions at once. A `MultiHttpServer` shares one pool among all its event loops: the limit holds for the whole server. Past it, the work waits for a free thread, in submission order. |
| `maxQueuedTasks` | no limit | Work functions waiting for a thread. Past it, the work is rejected. With 0, a work function is only accepted if a thread can take it right away. |
| `idleThreadTimeout` | 10 s | A thread without work for that long stops. `std::chrono::milliseconds::max()` keeps the idle threads. |

Threads start on demand, from the event loop: a server that never calls `deferWork()` starts none. Rejected work is not run: `co_await` throws `std::system_error` with `std::errc::resource_unavailable_try_again`, also when no thread of the pool runs and none can be started (system thread limit). A coroutine answering `503 Service Unavailable` then sheds the excess load under a traffic burst, or when a backend slows down.

Tests: [thread-pool_test.cpp](../../aeronet/sys/test/thread-pool_test.cpp), `DeferredWorkRunsOnTheThreadPoolOfItsRequest`, `DeferredWorkRejectedByAFullQueueIsRethrownByAwaitResume` and `DeferredWorkThreadCreationFailureIsRethrownByAwaitResume` in [http-request-view_test.cpp](../../aeronet/http/test/http-request-view_test.cpp), `EventLoopsOfAMultiHttpServerShareItsThreadPool` and `WorkRejectedByTheThreadPoolCanBeAnswered503` in [http-async_test.cpp](../../tests/http-async_test.cpp).

```cpp
#include <string>
#include <system_error>
#include <utility>

using namespace aeronet;

int main() {
  Router router;
  router.setPath(http::Method::GET, "/reports/{id}", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    std::string report;
    bool rejected = false;
    try {
      report = co_await req.deferWork([&req] { return "report " + std::string(req.pathParamValueOrEmpty("id")); });
    } catch (const std::system_error& ex) {
      if (ex.code() != std::errc::resource_unavailable_try_again) {
        throw;  // thrown by the work function: answered 500
      }
      rejected = true;  // too much work waiting for a thread
    }
    if (rejected) {
      HttpResponse response(http::StatusCodeServiceUnavailable, "busy, retry later\n");
      response.header(http::RetryAfter, "1");
      co_return response;
    }
    co_return req.makeResponse(report);
  });

  ThreadPoolConfig threadPool;
  threadPool.maxThreads = 64;        // at most 64 blocking calls at once, for the 4 event loops together
  threadPool.maxQueuedTasks = 1024;  // then up to 1024 waiting ones, and 503 beyond
  HttpServer server(HttpServerConfig{}.withPort(8080).withNbThreads(4).withThreadPool(threadPool), std::move(router));
  server.run();
}
```

`postConfigUpdate()` changes the pool of a running server: a lower `maxThreads` stops the threads beyond it once their work is over, a lower `maxQueuedTasks` keeps the work already waiting.

### Time out slow requests

A per-route timeout answers `408 Request Timeout` and closes the connection (HTTP/1.1) or ends the stream (HTTP/2) when the handler takes too long. The work function keeps running until it returns, and can still read the request and its body (its result is then discarded, the coroutine not being resumed): pair the route timeout with a timeout in the blocking call itself, so that a stuck backend does not hold the threads of the pool.

Over HTTP/2, when the output of the connection already holds `maxOutboundBufferBytes` (a client that stopped reading), the `408` does not fit: like any response in that case, it is replaced by `503 Service Unavailable`, which ends the stream as well.

Tests: `TimedOutHandlerIsAbandonedWhileItsClientStaysConnected`, `BodyOfTimedOutHandlerStaysValidForItsDeferredWork` and `TimeoutWhileWaitingForBodyReleasesTheCoroutine` in [http-async_test.cpp](../../tests/http-async_test.cpp), `SweepAsyncTimeoutAtPendingOutputLimitSends503` in [http2-protocol-handler-async_test.cpp](../../aeronet/server/test/http2-protocol-handler-async_test.cpp).

```cpp
#include <chrono>
#include <string>
#include <thread>

Router router;
auto& slowReport = router.setPath(http::Method::GET, "/slow-report", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
  std::string report = co_await req.deferWork([] {
    std::this_thread::sleep_for(std::chrono::seconds(1));  // e.g. a query with a 2 s statement timeout
    return std::string("report\n");
  });
  co_return req.makeResponse(report);
});
slowReport.timeout(std::chrono::seconds(3));

// The same timeout for a whole group of routes.
auto reports = router.group("/reports");
reports.withTimeout(std::chrono::seconds(3));
reports.setPath(http::Method::GET, "/daily",
                [](HttpRequestView& req) -> RequestTask<HttpResponse> { co_return req.makeResponse("daily\n"); });
```

There is no timeout by default: without one, a work function that never returns holds its connection (and a thread of the pool) forever, and blocks the destruction of the server.

### Wait for an event (long polling)

A work function can wait for an application event, with a deadline. Each waiting client holds a thread of the pool, which serves no other work meanwhile: count them in `threadPool.maxThreads`. This suits a moderate number of clients; prefer [WebSocket](../protocols/websocket.md) to push events to many of them.

```cpp
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

using namespace aeronet;

namespace {

struct EventBus {
  std::mutex mutex;
  std::condition_variable changed;
  std::uint64_t version{0};
  std::string lastEvent;
};

}  // namespace

int main() {
  // Declared before the server: work functions may still wait on it until the server is destroyed.
  EventBus bus;

  Router router;
  router
      .setPath(http::Method::GET, "/events/next",
               [&bus](HttpRequestView& req) -> RequestTask<HttpResponse> {
                 const auto since = req.queryParamInt<std::uint64_t>("since").value_or(0);
                 std::optional<std::string> event = co_await req.deferWork([&bus, since] -> std::optional<std::string> {
                   std::unique_lock lock(bus.mutex);
                   if (!bus.changed.wait_for(lock, std::chrono::seconds(25), [&] { return bus.version > since; })) {
                     return std::nullopt;
                   }
                   return bus.lastEvent;
                 });
                 if (!event) {
                   co_return req.makeResponse(http::StatusCodeNoContent);
                 }
                 co_return req.makeResponse(*event);
               })
      .timeout(std::chrono::seconds(30));

  SingleHttpServer server(HttpServerConfig{}.withPort(8080), std::move(router));
  server.run();
}
```

## Router updates, drain and shutdown

- **Router updates** (`server.router()`, `postRouterUpdate()`) can be applied while handlers are suspended. A suspended handler keeps its own handler object alive. The response middleware and the CORS policy applied to its response are the ones of the route matching its request when it completes (a removed route no longer contributes any).
- **Graceful drain** (`beginDrain()`): in-flight async requests complete normally (their responses close the connection) within the drain deadline; connections still open at the deadline are closed.
- **Stop**: `stop()` closes the connections; their work functions, running or waiting for a thread, complete in the background, without resuming their coroutines.
- **Destruction**: the destructor of a server waits for its work functions still running or waiting for a thread (it logs a warning every 5 seconds while waiting). Keep work functions bounded in time.
- **Memory exhaustion**: resuming or releasing a coroutine once its work completed takes no memory from the thread of the pool, so neither the response nor the destructor can wait for it forever. Tests: `Http1DeferredWorkEndingWithoutMemory`, `Http2DeferredWorkEndingWithoutMemory` and `ServerDestroyedWithDeferredWorkEndingWithoutMemory` in [allocation-failures_test.cpp](../../tests/allocation-failures_test.cpp).

## Performance

### Cost model

| Step | Cost |
| --- | --- |
| Dispatching an async handler | One allocation for the coroutine frame (its size depends on the local variables), a copy of the request head in a buffer reused by the next requests of the connection, and a reference count increment on the handler. A handler completing right away makes 3 allocations per request against 2 for a synchronous one |
| `co_await` of the body, already received | Nothing: it completes without suspending |
| `co_await req.deferWork(work)` | No allocation: the work, then the resumption of the coroutine, are queued in the coroutine frame. A handoff to an idle thread of the pool (or the start of a thread, while fewer than `maxThreads` run), one wake-up of the event loop, one resumption |
| Waiting | Nothing on the event loop: a suspended handler costs memory only (its frame and its connection buffers), and its work holds a thread of the pool while it runs |

### Measurements

Indicative measurements of a single event loop thread (one `SingleHttpServer`, release build), on a 12-core AMD Ryzen AI 9 HX PRO 370 under Linux. Load generated by `wrk -t4 -c64` over loopback, on 4 other cores. Each handler answers a 2-byte body.

| Endpoint | Handler | Server CPUs | Requests/s | Latency p50 | Latency p99 |
| --- | --- | --- | --- | --- | --- |
| Trivial | Synchronous | 1 | 274,000 | 0.23 ms | 0.27 ms |
| Trivial | Async, no suspension | 1 | 269,000 | 0.24 ms | 0.27 ms |
| Trivial | Async + `deferWork()` | 1 | 153,000 | 0.41 ms | 0.62 ms |
| Trivial | Async + `deferWork()` | 8 | 183,000 | 0.32 ms | 1.3 ms |
| 1 ms blocking call | Synchronous | 1 | 940 | 68 ms | 71 ms |
| 1 ms blocking call | Async + `deferWork()` | 1 | 58,000 | 1.08 ms | 1.4 ms |
| 1 ms blocking call | Async + `deferWork()` | 8 | 57,700 | 1.09 ms | 1.4 ms |
| 50 µs of CPU work | Synchronous | 1 | 18,600 | 3.4 ms | 3.6 ms |
| 50 µs of CPU work | Async + `deferWork()` | 1 | 17,600 | 3.4 ms | 6.7 ms |
| 50 µs of CPU work | Async + `deferWork()` | 8 | 83,000 | 0.75 ms | 1.6 ms |

"Server CPUs" is the set of cores the server process (its event loop and the threads of its pool, with the default configuration) may run on. Absolute numbers depend on the machine, the network and the handlers; the ratios between the rows are what matters.

### What the numbers mean

- **A coroutine without suspension costs a few percent** (2% here, on a handler that does nothing): the frame allocation and the head copy. For handlers doing real work, the difference vanishes; still, do not turn fast synchronous handlers into coroutines without a reason.
- **`deferWork()` costs about 2 µs of event loop time per call** in this setup (3 µs of CPU in all, with the pool thread, on a single core): the handoff to the pool, the wake-up of the event loop and the resumption. It pays off for any call blocking longer than that.
- **Over HTTP/2, the handlers of a connection resumed together share their write**: with 10 connections of 100 streams (h2c), a trivial `deferWork()` takes about 2 µs of event loop time per request instead of 5. A response waits at most 1 ms for the next handlers, besides the one running then, and less once 64 KiB are ready.
- **Blocking the event loop is the worst case**: with 1 ms of blocking per request, the synchronous handler serves 60 times fewer requests, and every client waits behind the others (68 ms median latency instead of 1.1 ms). With `deferWork()`, 64 connections each waiting 1 ms cap the load at 64,000 requests per second: the event loop is not the limit.
- **CPU-heavy work only benefits from `deferWork()` with spare cores**: on a single core, it is slightly slower than a synchronous handler, with a longer tail latency. Without spare cores, run more server threads (`HttpServerConfig::withNbThreads()`) instead.

### Guidelines

- Keep the coroutine body short: everything outside `deferWork()` runs on the event loop thread, blocking calls included.
- Group consecutive blocking calls in one work function; chain `deferWork()` calls only when a step needs the event loop.
- Size the thread pool for the blocking calls running at once, and bound the waiting ones (see [Size the thread pool and shed the excess load](#size-the-thread-pool-and-shed-the-excess-load)): each thread reserves 8 MiB of virtual memory for its stack on Linux by default (a few pages being actually used), and each waiting work holds a frame and a connection.
- Set route timeouts, and timeouts in the blocking calls themselves.
- For parallelism within one client, prefer HTTP/2 (independent streams) or several connections: an HTTP/1.1 connection serves its requests one at a time.
- Size the server threads (`withNbThreads()`) for the work done on the event loops, and `threadPool.maxThreads` for the work done in the background.

## Common pitfalls

- **Blocking in the coroutine body**: only the work function runs on a thread of the pool. A blocking call written directly in the coroutine blocks the event loop like a synchronous handler.
- **Reading the body from a work function before awaiting it**: on HTTP/1.1 the handler may start before the body is received. Await it in the coroutine, then pass it to the work function.
- **Unsynchronized shared state**: concurrent work functions run on different threads.
- **One slow backend delaying all the deferred work**: the pool serves every route of the server. Work blocked on a stuck backend holds its thread, and once `maxThreads` are held, the work of the other routes waits too. Set timeouts in the blocking calls.
- **Expecting cancellation**: a closed connection, a reset stream or a timeout does not stop a running work function.
- **Foreign awaitables**: only aeronet's awaitables (and `std::suspend_always` / `std::suspend_never`) compile in a `RequestTask`; wrap other asynchronous APIs in `deferWork()`.

## Limitations

- One thread pool per server (shared by the event loops of a `MultiHttpServer`): no per-route limit or priority.
- Running work cannot be cancelled.
- Request bodies are buffered (within `maxBodyBytes`) before `bodyAwaitable()` / `readBodyAsync()` complete: there is no incremental upload streaming.
- Coroutines cannot await other coroutines (`RequestTask` is not awaitable).

## Reference

- Request views and their lifetime: [Memory management and string_view safety](requests.md#lifetime-of-request-data).
- Route options (timeouts, limits): [Routing and requests](routing.md) and the [server configuration reference](../reference/server-configuration.md).
- Runnable example: [examples/async-handlers.cpp](../../examples/async-handlers.cpp).
- Tests: [http-async_test.cpp](../../tests/http-async_test.cpp) (`PipelinedRequestsCompletingRightAwayAroundADeferredOne` among them), [thread-pool_test.cpp](../../aeronet/sys/test/thread-pool_test.cpp), [http-protocol-parity_test.cpp](../../tests/http-protocol-parity_test.cpp), [http-routing_test.cpp](../../tests/http-routing_test.cpp), [request-task_test.cpp](../../aeronet/objects/test/request-task_test.cpp). The writes shared over HTTP/2: `Http2DeferredBatch.*` and `Http2FailedDeferredBatch.*` in [http2-core_test.cpp](../../tests/http2-core_test.cpp). Benchmarks: `PipelinedAsyncGet`, `PipelinedDeferredGet` and `MultiplexedDeferredGet` in [http1-pipeline_bench.cpp](../../benchmarks/internal/http1-pipeline_bench.cpp).
