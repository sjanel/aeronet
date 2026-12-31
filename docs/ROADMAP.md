# aeronet Roadmap - Planned / Not Implemented

Sorted by category, then by priority.

- [Features](#features)
- [Performance](#performance)
- [Security and robustness](#security-and-robustness)
- [Technical debt](#technical-debt)
- [Tests and CI](#tests-and-ci)
- [Upstream dependencies](#upstream-dependencies)
- [Design notes](#design-notes)

## Features

### High priority

- **Coroutine client API** (`co_await client.get(...)`) on a running server event loop, so that handlers call upstreams without blocking. It also unlocks HTTP/2 multiplexing in the client (one stream at a time per connection today), parallel page subresources and the reverse proxy.
- **Inbound request body streaming** to handlers, to process uploads in bounded memory (a [documented limitation](guides/requests.md#limits-and-timeouts)).
- **Streaming multipart parsing**, part by part (also a [documented limitation](guides/requests.md#forms-and-file-uploads)).

### Medium priority

#### Server

- **Server-Sent Events**: an `SseWriter` over `HttpResponseWriter` (`text/event-stream` framing with `id`, `event`, `data`, `retry`). No compile flag.
- **Authentication middleware** (Basic / Bearer) wiring the [JWT verifier](modules/jwt.md) to a pluggable validator, and a client-side JWKS fetch + cache helper.
- **Cookies and sessions** (`AERONET_ENABLE_SESSIONS`): a `Set-Cookie` builder with all attributes, and an in-memory session store (TTL, pluggable backend, HMAC-signed cookie).
- **Request ID**: adopt or generate `X-Request-Id`, set it on the response and on the OpenTelemetry spans.
- **Tracing**, in order ([Spans](operations/observability.md#spans)):
  1. middleware spans as children of their request span (each is a sampled root span of its own today);
  2. incoming trace context (`traceparent`, `tracestate`), with parent-based sampling.
- **Pluggable logging sink API** for non-access logs (only the spdlog backend has custom sinks today).
- **Parser diagnostics**: byte offset in parse errors.
- **Protocol Buffers**, after the [delivered](modules/protobuf.md) bodies and `Accept` negotiation:
  - ProtoJSON options and deterministic serialization, in an aeronet `ProtobufConfig` (their names differ between protobuf versions);
  - length-delimited message streams over `HttpResponseWriter` and `readBody()`;
  - Connect unary, then gRPC unary over HTTP/2.

#### HTTP and WebSocket clients

- **`TE: trailers`**: a client config flag to send it (`TE` is reserved today), with `Connection: TE` in HTTP/1.1, and the trailers of the responses kept apart from their headers (`trailers()` of the `HttpResponse`), discarded today.
- **Cancel an exchange from another thread** (today only a `ResponseBodySink` or `inactivityTimeout` stop one).
- **Client telemetry**: pool hits and misses, retries, cache hits, redirects, decompression, through `TelemetryContext`.
- **Cookie jar** ([today](modules/http-client.md#cookies) in memory only): Netscape `cookies.txt` import and export; the public suffix list (optional libpsl) behind `RegistrableDomain()`, and same-site checks on registrable domains.
- **Happy Eyeballs** (RFC 8305) for `HttpClient` and `WebSocketClient`: a black-holed first address fails after `connectTimeout` today.

### Low priority

#### Server

- **Reverse proxy** on top of the client: `X-Forwarded-*` / `Via` rewriting, round-robin and least-connections balancing.
- **Response caching middleware** (`AERONET_ENABLE_RESPONSE_CACHE`): in-memory LRU keyed by method, path and `Vary`, honoring `Cache-Control` and `If-None-Match`, with a memory budget.
- **ETag for dynamic responses** (`304 Not Modified`), as static files have.
- **`Accept` content negotiation**: q-values, `406 Not Acceptable`.
- **IP access control**: per-route CIDR allow and deny lists, `403`.
- **Per-route metrics**: request counts and latency.
- **Config reload on `SIGHUP`**, applying the mutable fields through `postConfigUpdate()`.
- **WebSocket pub/sub**: topics that connections subscribe to, with broadcast.
- **Per-SNI mTLS policies**.
- **Encoded slash option**: `%2F` in a path is always a `400`, but some APIs put one in identifiers. A `Keep` parsing mode in `HttpServerConfig` (the path is decoded before routing) would leave it encoded in `req.path()`, and must then keep `%25` encoded too.

#### WebSocket client

- Per-connection reconnection policies.
- WebSocket over HTTP/2 (RFC 8441).
- Delivery of large messages in pieces.

#### HTML and JavaScript pages ([#738](https://github.com/sjanel/aeronet/issues/738))

- **Next.js sites**, in order of impact:
  1. `ReadableStream`: the app router hydrates from one (seen on nextjs.org), without it the page stays as rendered by the server. Its prefetches have their own header, `Next-Router-Prefetch`;
  2. locale data in `Intl` (a CLDR subset, optional): the en-US formats cause hydration mismatches;
  3. `document.scripts`, `forms`, `images`, `links`, `createTreeWalker()`, `window.getSelection()`, the content operations of `Range`;
  4. `childNodes` returning the same list while the node does not change: DOMPurify removes the forms without it.
- **Web APIs**:
  - `MutationObserver` records (it never calls back), `WebPage::waitForSelector()`;
  - default actions of clicks and form input (links, checkboxes, submission), which need `POST` navigations;
  - import maps, JSON modules, `crossorigin` credentials of `import()`;
  - `redirect: 'manual'` and `'error'`, a preflight cache;
  - `Blob`, `FormData`, the other streams (`Response.body`).
- **JavaScript in the Conan package**: contribute a QuickJS-ng recipe to Conan Center, or support Bellard's QuickJS.
- **Initial GC threshold**: a larger one saves 30 µs on the first use of the network APIs, but lets garbage grow near `maxScriptMemory`.
- **CDP driver** (optional): drive Chrome or Lightpanda over the [WebSocket client](protocols/websocket-client.md).

#### Long-term

- **HTTP/3 / QUIC**: not recommended in the near term. It replaces the transport (UDP, own loss recovery, QPACK), so it means wrapping an existing stack, a heavy dependency. If it becomes strategic, start with a time-boxed spike giving a go / no-go: dependency (`ngtcp2` + `nghttp3`, `quiche`, `lsquic`), integration of UDP and timers in the event loop, and reuse of the handler API.

## Performance

None of these gains is proven: measure before changing code. An optimization must be worth the code it adds.

### Medium priority

- **HTTP/1.1 client: no staleness check of a connection used just before**: `acquireConnection()` calls `recv(MSG_PEEK)` for each pooled request, about 0.34 µs of the 5.3 µs of client CPU of a small `GET`. Skip it below some idle time for idempotent requests, which `performExchange()` already sends again when the connection was closed without an answer.
- **HTTP/2 client: decode a compressed body while it is received**, as over HTTP/1.1 (`BodyPredecoder`, called before each wait), where it takes 11 to 33% less time for 1 to 8 MiB decoded at 1 Gb/s. `exchangeForHttp2()` still decodes it after `END_STREAM`. Decoding each `DATA` frame as it arrives is not the way: pieces of 16 KiB take up to 14% more CPU than a whole body, and the copy to the staging buffer costs nothing measurable.

### Low priority

#### CPU and memory

- **Files still read from the disk by the event loop** (see [Files read from the disk](operations/performance.md#files-read-from-the-disk)): their bytes on macOS, where `File::loadState()` could be `Unknown` as on Windows, and their opening on Windows (3.8 ms for the first one of a new file, most likely scanned by the antivirus) and on the network file systems asking their server each time (NFS), which `RESOLVE_CACHED` does not always detect. Measure them first.
- **Content cache of the static file handler**: an opt-in, bounded in-memory cache of the hot small files, validated by a `stat()`. A prototype served 45% more requests per second for files of 1 KiB on one core, 25% more for 64 KiB. It costs memory in each event loop (the handler is copied in each of them) on top of the page cache, and must not keep a file modified within the clock tick of its modification time.
- **`Content-Length` getting shorter** moves the body (`bodyInlineSet()`, `bodyInlineAppend()`, direct compression). Measure how often, then consider leading zeroes or trailing spaces.
- **Missing benchmark**: fragmented and compressed WebSocket messages, end to end.
- **Tracing**: measure the HTTP/2 and middleware spans in [tracing-span_bench.cpp](../benchmarks/internal/tracing-span_bench.cpp). Baseline of the HTTP/1.1 request span: about 90 ns and no allocation on the event loop, against 1.65 µs and 35 allocations through the opentelemetry-cpp SDK.

#### Network and platform

- **HTTPS client: `SigpipeBlocker` system calls** (Linux): 3 per exchange, about 0.7 µs, also for file uploads. An OpenSSL socket `BIO` sending with `MSG_NOSIGNAL` would need none, and `sigtimedwait()` is only useful after a write error.
- **HTTP/2 client without keep-alive**: skip the flush of `Http2Exchange::finalizeStream()` when the connection is closed right after it, a system call per request.
- **HTTP/2 client idle-reuse vetting syscalls (`prepareForReuse`)**: `Http2ClientEngine::prepareForReuse()` runs `IsConnectionStale(fd)` (`recv(MSG_PEEK | MSG_DONTWAIT)`) on every pooled HTTP/2 request - even microseconds after the previous exchange - and after draining idle control frames (such as the server's `SETTINGS ACK` arriving after Request 1) runs a second trailing `IsConnectionStale(fd)` after `ReadAppend()` returned `ReadReady` (`EAGAIN`). Skip the trailing `MSG_PEEK` on `PlainTransport` (where `ReadReady` already proves `EAGAIN`, unlike `TlsTransport`'s unclean-EOF mapping), and benchmark gating the pre-send `MSG_PEEK` on idle age for idempotent requests (which `performExchange()` already retries transparently on an unanswered close).
- **Linux `io_uring` backend**: stopped after its measurements, no gain on keep-alive on cloud CPUs ([design notes](#linux-io_uring-backend-design-study)).
- **Client reconnection latency**: a bounded DNS cache and TLS session reuse, once resolver, TCP and handshake times are measured apart.
- **PGO / BOLT**: evaluate against Release + IPO, as an opt-in build recipe.

## Security and robustness

### Medium priority

- **On Windows, a `CONNECT` tunnel keeps its event loop busy while one side sends and the other does not read**: 56,000 polls in 400 ms over HTTP/1.1, instead of about 15. `TunnelManager` stops reading the sender (`relayPausedByBacklog`), but the poller, level-triggered, reports its input at each poll. `ConnectionIo::unwatchInput()`, already used for the other connections that are not read, should be enough. The tunnels over HTTP/2 stop reading their target the same way, also without flow-control credit: measure them too.
- **OSS-Fuzz**: fuzz continuously on the infrastructure of Google, once the project meets its [acceptance criteria](https://google.github.io/oss-fuzz/getting-started/accepting-new-projects/). The [fuzz tests](development/testing.md#fuzzing) build as libFuzzer targets (`FUZZTEST_COMPATIBILITY_MODE=libfuzzer`).
- **Proxy-based fault injection** (Toxiproxy or a small harness): latency, connection cuts, truncation and partial writes on full binaries, without privileges. Nightly, non-blocking for PRs.
- **Web pages**: a list of allowed origins, fuzzing of the bindings, an out-of-process sandbox (seccomp, landlock).

### Low priority

- **`tc netem` between network namespaces** (`tests/e2e/`): retransmits, delayed ACKs, zero windows. Privileged, so nightly only, keeping pcap and logs to reproduce failures.

Known limit of the existing `FaultInjectingTransport` tests: a simulated read `EAGAIN` hangs an integration test (no new edge with `EPOLLET`), so it is tested at unit level only.

## Technical debt

Goals: reduce duplicated code, split oversized multi-responsibility functions, and simplify tangled control flow without regressing hot-path performance. Keep zero-copy / single-allocation `RawChars` appends, SIMD kernels, tight wire parsers and flat switch tables intact; prefer outlining cold paths (`AERONET_NOINLINE`), compile-time templates / CRTP, and `inline` / `static` helpers. Respect module boundaries and compile-time feature flags.

No open item.

## Tests and CI

Goals: every test binary well under 10 s in Debug, each behaviour tested once at the cheapest layer plus one integration scenario, no loss of coverage or assertions.

### Medium priority

#### Slow tests

The slowest binaries, run alone in Debug, are `http2-core_test` (11.7 s), `http-async_test` (8.1 s), `http-backpressure_test` (7.3 s), run in 4 shards each, then `http-client-core_test`, `allocation-failures_test` and `http-core_test` (5 to 6 s): mostly timeout tests (keep-alive, body read, ping), which take real time.

- **Next candidates**: the timeout tests that wait for the clock alone. `test::TimeSkip` (`clock-test-support.hpp`) moves the clocks of the process forward, on Linux (it sleeps elsewhere): the event loop sees the timeout elapsed at its next poll. Already used for the slow synchronous handlers, the `Date` header, the refill of the handshake rate limit and the expiry of the client cache. It does not shorten what the kernel times (socket timeouts, `epoll_wait()` in progress), and lengthens the timed waits of condition variables.
- **Too much work**: `WebSocketUtf8.*` (2.5 s, SIMD kernels at `-O0`: a smaller sample in Debug would cut the coverage of the Debug CI legs too), the memory sweeps of `web-module_test` (about 1 s each), `AllocationFailuresTest.*`.
- **Debug on Windows**: brotli, QuickJS-ng, zlib and zstd are optimized in Debug except with MSVC, whose `/RTC1` excludes `/O2`. Removing it from the flags of these dependencies should speed up the web and codec tests there too (30 to 80 % on Linux).
- **Leave alone** without deterministic hooks: `ZerocopyMode.*`, `HttpBackpressure.*`, the slow readers (`SteadySlowReader*`, 2 to 2.6 s: a response must last many timeouts), `WebSocketTimeouts.*`, the tunnel backpressure tests of `Http2ConnectTest` (300 ms without credit or progress), the inactivity and ping timeout tests.
- **What worked before**: one RSA key per process (`test::SharedEphemeralCertKey()`: its generation takes 50 to 200 ms, ECDSA for the other certificates), waiting on `/proc/net/tcp` states instead of sleeping (`WaitForConnectionInProgress`, `WaitForPeerToLeaveEstablished`), a simultaneous open instead of the retransmission of a SYN after 1 s (`StalledListener::release()`), `GetAddrInfoHold` instead of delays, `TestServer::waitForReceivedInput()` instead of a sleep before checking that nothing was answered, a short timeout for the only connection that must reach it, the `use_count()` of a `shared_ptr` to tell that a component dropped it, a short `pollInterval` for the private servers stopped by a predicate, a half-close ending a check that nothing is answered, `TCP_NODELAY` on test clients (set by `test::ClientConnection`; look for tests all at 40-45 ms), the waits listed by the gtest logs (`timeout reached in recvWithTimeout`), faster readers where the pace is not asserted, a few allocation failures per call of OpenSSL instead of all of them, no standard algorithm per byte at `-O0`.

### Low priority

#### Remaining duplicated tests

Rules for a reduction pass:

- Merge into tables rather than delete: only literal repeats and assertion subsets can go.
- Compare line and branch coverage per file before and after (rvalue overloads are the usual loss).
- Search `docs/` for each removed test name, and run the whole binary after a merge.

| Test file | What to merge |
| --- | --- |
| `http2-protocol-handler*_test.cpp` | Same route feature repeated per handler kind (keep `AsyncHandler*DeferWork*`) |
| `tests/http-core_test.cpp` | `HttpResponseWriterFailures`, `SendFile*`, CORS preflight and streaming, HEAD `Content-Length`, 408, rate limit pairs |
| `router_test.cpp` | `CatchAll*`, `Overwrite*`, `AllowedMethods*`, constraint fallbacks, patterns that throw |
| `http-client-core_test.cpp` | Redirects, `StatusRetry*`, trailers |
| `upgrade-handler_test.cpp` | `ValidateWebSocketUpgrade_*` tables |
| `hpack_test.cpp` | Invalid field decoding, never / without indexing |
| `http2-connection_test.cpp` | Frame validation errors, `PriorityChain*` |
| `http-request-view_test.cpp` | Header merging, rejected requests, `MakeResponse*` |
| `static-file-handler_test.cpp` | `MultiRange*`, `Conditional*` |
| `multipart-form-data_test.cpp` | Accepted and rejected bodies |
| `server-config-loader_test.cpp` | CORS policies, save formats, duration round trips |
| `tls-ticket-key-store_test.cpp`, `route-constraint_test.cpp` | Failure cases, regex and malformed patterns |
| `tests/http-compression_test.cpp` | `DirectCompression_*`, negotiation results |
| `websocket-handler_test.cpp`, `websocket-frame_test.cpp`, `websocket-deflate_test.cpp` | UTF-8, rejected frames, header sizes, deflate offers and responses |
| `http-request_test.cpp` (client), `http1-response-parser_test.cpp` | Redirect resolution, rejected responses, `Connection` tokens |
| `http-response_test.cpp` | File payload offsets, HEAD, compression bypass |
| `tests/http2-core_test.cpp`, `tests/http-routing_test.cpp` | `Http2Streaming.*`, async body not ready |
| `tests/http-additional_test.cpp`, `tests/http-errors_test.cpp` | Epoll error cases, shared table drivers |
| `timestring_test.cpp` and other value tables | Tables, without dropping values |

Also:

- Per-codec encoder / decoder tests: typed tests. HTTP/1.1 and HTTP/2 client scenarios: parameterize on the protocol.
- Header validation and "default config is valid" tests repeated per config object.
- Range, conditional, CORS, HTTPS redirect and parsing errors are tested in full at both unit and integration level.
- HTTP/1.1 and HTTP/2 pairs can move to `tests/http-protocol-parity_test.cpp`.
- Boilerplate helpers: parsed response from a request, `test::sendAndCollect`, the `StaticFileHandlerTest` request sequence; one convention for table tests.
- Split by theme the largest files (`tests/http-core_test.cpp`, `http-response_test.cpp`, `http-client-core_test.cpp`, `http2-connection_test.cpp`).
- Commit in `scripts/` the tools finding candidates (body similarity clustering, per-test edge coverage).

## Upstream dependencies

### QuickJS-ng

Pinned to `332a0b77`: master `d06a85c1` plus [quickjs-ng#1949](https://github.com/quickjs-ng/quickjs/pull/1949) (parser crashes on memory exhaustion). Module use-after-free fixes are on master only, so `AERONET_QJS_MODULES` disables modules with an installed version older than 0.19.0.

- When #1949 merges, pin its merge commit. When a release has all the fixes, download it, adjust the module gate and check the vcpkg port. Recheck `kToCStringLeaksOnFailure` whenever the pin moves.
- To propose upstream:
  - a native method whose lazy creation runs out of memory is dropped for good (`JS_AutoInitProperty()`);
  - `JS_ToCStringLen2()` leaks the string when its allocation fails (still leaks in the `JSON.parse()` of page scripts).

### lexbor

v3.0.1 is the latest tag. Fixed on master only: decoders dropping a byte on a full buffer, and crashes, use-after-free and leaks on allocation failures.

To propose upstream (aeronet works around them):

- `lxb_css_parser_init` leaks its tokenizer on a later failure;
- attribute lookup is linear per element, and name tables never grow and hash without a seed ([parsing limits](modules/html.md#parsing-limits));
- `lxb_html_interface_clone()` truncates fragments and CDATA sections, copies `user` pointers and loses qualified names;
- `lxb_dom_character_data_replace()` writes its null terminator past the buffer when the new data has exactly its capacity.

When a release has the master fixes:

1. bump the URL and `AERONET_LEXBOR_MIN_VERSION`, update [HTML parsing](modules/html.md), run the html tests in Debug;
2. remove the decoder workaround of `html-encoding.cpp`, rerun the encoding tests;
3. fail every allocation of document construction and parsing in the tests, also through `lexbor_memory_setup()` for the ASAN legs;
4. check the vcpkg and Conan Center versions (3.0.0 has a heap overflow): older ones keep needing the workarounds.

## Design notes

Summaries of the studies of 2026-11. The full text (measurements, probes, ownership rules, kernel feature tables) is in the git history: `git show 82402d2d:docs/ROADMAP.md`.

### Linux `io_uring` backend - design study

Not implemented. **Stopped after stage 0** (2026-12-24): the gate fails on 9 GitHub-hosted runners out of 10.

**Measured ceiling** (probe on a Zen 5 laptop, not aeronet): +3.2 to +3.6% on HTTP/1.1 keep-alive, +7% on connection churn, about -3% at 8 connections, about nothing for multiplexed h2c and TLS. Ring sends lose (-3 to -4%). Measured again on 2026-12-24 against epoll without `epoll_ctl(DEL)`, in requests per second of server CPU: +2.7% on keep-alive, +11% on churn (with multishot accept), and +4.7% and +5.9% with 500 ns of work per request. The estimated cost is 1,500 to 2,000 lines and a second input path to keep correct.

**On GitHub-hosted runners** (kernel 7.0, wrk on other physical cores), requests per second of server CPU against epoll, median of the jobs:

| CPU | Jobs | Keep-alive, 100 connections | Churn, 100 connections | Keep-alive, 8 connections |
| --- | ---: | ---: | ---: | ---: |
| AMD EPYC 7763 | 5 | -3.2% | +11.9% | -4.0% |
| AMD EPYC 9V74 | 1 | +0.6% | +12.2% | -0.8% |
| Intel Xeon 6975P-C | 2 | -1.1% | +6.5% | -0.7% |
| Arm Neoverse-N2 | 1 | -1.3% | +8.5% | -5.7% |
| Arm Neoverse-V3 | 1 | +1.3% | +10.4% | -4.7% |

- Half of the churn gain or more comes from multishot accept (stage 2): with `accept4()`, as in stage 1, it is +3 to +6%. Stage 1 could not reach its own +5% on both scenarios.
- Multishot `recv` does better on keep-alive (+1 to +10%), but loses 4 to 10% on churn on Arm. It is the variant to measure first if the study is reopened.
- `io_uring` is available on the runners, but not in a container: the default seccomp profile of Docker refuses it (`EPERM`).

**Design, if pursued** (hybrid):

- The ring is the loop's wait and the input of plain connections (single-shot `recv` with provided buffers, copied into `inBuffer`). Epoll is nested in the ring; output, TLS, files, timers, tunnels and `HttpClient` stay as they are.
- `user_data` carries a per-fd generation: an armed `recv` outlives `close()` and can deliver the old peer's bytes under a reused fd. `recv`s are armed only right before submission.
- Kernel 6.1 minimum, raw UAPI (no liburing), one ring per loop thread, no SQPOLL, restricted operations.
- Off by default at both levels (`AERONET_ENABLE_IO_URING`, `HttpServerConfig::ioBackend`), falling back to epoll with one log line.
- AddressSanitizer does not see kernel writes: buffer lifetime must hold by construction.

**Stages**:

0. Measure only (done, with the epoll quick wins: no `epoll_ctl(DEL)` before `close()`, one read per timer tick). **Go** only at +8% requests per second of server CPU on plain keep-alive (100 connections) or +12% on churn, with 8 connections not below -2%. wrk must not share the physical core of the server: the ring then gains 15% on keep-alive, only because wrk sleeps less.
1. Ring wait and input. Merged only with at least +5% on both scenarios, no other scripted scenario more than 1% below epoll and no p99 more than 5% above.
2. Multishot accept (+5% more on churn).
3. Each gated by its own measurement: registered files, `SEND_ZC`, TLS memory BIO (measure it on epoll first).

**Open questions**: buffer pool size at 10k connections, delayed socket release on close, and visibility of ring operations to security tools.
