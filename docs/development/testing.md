# Testing

aeronet's tests use GoogleTest and run with CTest. Unit tests live next to their module, in `aeronet/<module>/test/`, and cross-module integration tests, which start real servers on loopback sockets, live in `tests/`. Shared helpers (test clients, temporary files, TLS certificates, fault injection) are in `aeronet/test_support/`.

```bash
cmake -S . -B build -G Ninja -D CMAKE_BUILD_TYPE=Debug -D AERONET_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure --timeout 300
```

With GCC and Clang, the test executables reuse one precompiled `<gtest/gtest.h>`, included in front of each of their sources ([`AERONET_PRECOMPILED_HEADERS`](../reference/configuration.md#build-products-and-developer-tools)). A test source still includes `<gtest/gtest.h>` itself: MSVC and the clang-tidy builds compile it without the precompiled header.

CI also runs the tests under AddressSanitizer and ThreadSanitizer, most jobs with `AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS`: buffers then grow to exactly the requested capacity, so that AddressSanitizer reports any access past it, and a loop growing a buffer by small steps copies the whole buffer at each step. Such a loop must ask for room in proportion to what it already wrote, as `HttpMessage::finalizeInlineBody()` does for the end of a compressed body. A CPU-bound single-threaded test, which has no data race for ThreadSanitizer to find, skips itself under it with `GTEST_SKIP() << test::kSkippedUnderThreadSanitizer` when `test::kThreadSanitizer` is set (`aeronet/sanitizer-test-support.hpp`): the other builds run it.

## Isolation

A test passes whatever the tests run before it: `--gtest_shuffle` and `--gtest_repeat` are supported by all the executables.

- Tests sharing a server declare a `test::ResetBeforeEachTest` (`aeronet/reset-before-each-test.hpp`) after it. Before each test, the server gets back the configuration and the routes it had at this declaration, without callback, and is restarted if a test stopped it. A test only sets what it needs, and restores nothing.
- The statistics of the server are kept: compare them with those read at the beginning of the test.
- The files go to a `test::ScopedTempDir`: two runs of an executable can overlap.
- An injected failure that may not be consumed is dropped by a guard: `test::QueueResetGuard` for system calls, `test::AllocationFailuresResetGuard` for allocations.
- The hooks of `epoll_wait` are shared by all the event loops of the process: to inject an event into another server than the shared one, set `test::g_epoll_wait_thread` to the thread of its event loop.

## Duration

The slowest executables are split in GoogleTest shards, run in parallel by `ctest`: `aeronet_http_test(http-core SHARDS 4)` in [tests/CMakeLists.txt](../../tests/CMakeLists.txt) registers `http-core_test_shard0` to `http-core_test_shard3`. `ctest -R http-core` still runs them all.

[scripts/check-test-durations.py](../../scripts/check-test-durations.py) warns about the executables that take more than 10 s, their shards added up, with their slowest tests. CI runs it on its ARM Debug job, which has no sanitizer. Locally:

```bash
ctest --test-dir build --timeout 30 --output-junit junit.xml --test-output-size-passed 1048576
scripts/check-test-durations.py build/junit.xml
```

## Test coverage matrix

Summary of the automated test coverage; the files named are in [tests/](../../tests/) unless a module path is given. Legend: ✅ covered by explicit tests, ⚠ partial or indirect.

| Area | Feature | Status | Representative test files |
| --- | --- | --- | --- |
| Parsing | Request line (method, target, version), header parsing and lookup | ✅ | `http-core_test.cpp`, `aeronet/server/test/http-parser_test.cpp` |
| Parsing | Percent-decoding of the path | ✅ | `http-core_test.cpp`, `aeronet/tech/test/url-encode-decode_test.cpp` |
| Parsing | Unsupported HTTP version (505), unsupported method (501), malformed request line (400), bare LF line endings (400, answered without waiting for a timeout) | ✅ | `http-errors_test.cpp`, `http-core_test.cpp`, `aeronet/server/test/http-parser_test.cpp` |
| Limits | Maximum header size (431), request line too long (414) | ✅ | `http-core_test.cpp`, `http-additional_test.cpp` |
| Limits | Maximum body size (413), `Content-Length` and chunked growth | ✅ | `http-additional_test.cpp`, `http-request-decompression_test.cpp` |
| Bodies | `Content-Length` bodies, chunked decoding | ✅ | `http-core_test.cpp`, `http-errors_test.cpp`, `aeronet/server/test/http-parser_test.cpp` |
| Bodies | Trailers (incoming and outgoing) | ✅ | `http-core_test.cpp`, `aeronet/http/test/http-response_test.cpp` |
| Expect | `100-continue` only for a body needed and not received yet: none for an empty body, a body received with its head, or a final status known from the head (`404`, `405`, CORS, middleware, async handler not waiting for the body), no `1xx` to an HTTP/1.0 client, over HTTP/1.1 and HTTP/2 | ✅ | `http-errors_test.cpp`, `http-additional_test.cpp`, `http-async_test.cpp`, `http-protocol-parity_test.cpp`, `aeronet/server/test/http-parser_test.cpp`, `aeronet/server/test/http2-protocol-handler-request_test.cpp` |
| Keep-alive | Persistence, maximum requests per connection | ✅ | `http-core_test.cpp`, `http-server-lifecycle_test.cpp` |
| Keep-alive | Idle timeout close, active connections outliving the timeout | ✅ | `http-core_test.cpp` |
| Connection close | Lingering close after an early response or before pipelined requests (client close, reset, timeout, configuration update, TLS `close_notify`, shutdown failure), and of HTTP/2 connections closed by the server (drain, `maxStreamsPerConnection`, connection error with tunnels) | ✅ | `http-core_test.cpp`, `http-tls-io_test.cpp`, `http-errors_test.cpp`, `http2-core_test.cpp`, `http2-connect_test.cpp` |
| Pipelining | Sequential pipelines, malformed second request, bodies and split requests behind served ones, TRACE, CONNECT, `Expect`, async handlers and WebSocket upgrades (with coalesced frames) behind served requests, batched responses | ✅ | `http-core_test.cpp`, `http-errors_test.cpp`, `http-additional_test.cpp`, `http-connect_test.cpp`, `http-async_test.cpp`, `websocket-integration_test.cpp` |
| Methods | `HEAD` semantics (no body) | ✅ | `http-core_test.cpp`, `aeronet/http/test/router_test.cpp` |
| Date | RFC 9110 format, same-second caching, second-boundary refresh, second of generation after a slow handler (buffered, pipelined, streamed, HTTP/1.1 and HTTP/2) | ✅ | `aeronet/server/test/date-header-cache_test.cpp`, `http-core_test.cpp`, `http-protocol-parity_test.cpp` |
| Diagnostics | Parser error callback (version, bad line, limits) | ✅ | `http-errors_test.cpp` |
| Errors | Failure of each allocation of the event loop serving a connection, and of the ones of a thread completing deferred work: the server goes on, no corrupted nor missing answer on a connection left open | ✅ | `allocation-failures_test.cpp` (glibc only, without sanitizers), `aeronet/server/test/connection-io_test.cpp` |
| Concurrency | `SO_REUSEPORT` distribution | ✅ | `multi-http-server_test.cpp`, `http-server-lifecycle_test.cpp` |
| Lifecycle | Move and copy semantics, restart, graceful stop and drain, `start()` | ✅ | `http-server-lifecycle_test.cpp` |
| Performance | `writev` header and body path | ⚠ | Exercised indirectly (`http-errors_test.cpp`), no direct assertion |
| TLS | Handshake, rejection behavior, I/O, OCSP stapling | ✅ | `http-tls-handshake_test.cpp`, `http-tls-io_test.cpp`, `aeronet/tls/test/tls-components_test.cpp` |
| Streaming | Streaming responses and incremental flush | ✅ | `http-core_test.cpp` |
| Routing | Path and method matching | ✅ | `http-routing_test.cpp`, `aeronet/http/test/router_test.cpp` |
| Protocol parity | Request pipeline over HTTP/1.1 and h2c: middleware and its metrics, CORS, trailing slash and HTTPS redirects, handler errors, streaming and async handlers | ✅ | `http-protocol-parity_test.cpp` |
| Compression | Negotiation, outbound insertion, inbound decompression | ✅ | `http-compression_test.cpp`, `http-request-decompression_test.cpp` |
| OpenTelemetry | Integration and end-to-end export | ✅ | `opentelemetry-e2e_test.cpp`, `aeronet/objects/test/opentelemetry-integration_test.cpp` |
| Probes and statistics | Built-in probes, server statistics | ✅ | `http-server-lifecycle_test.cpp`, `http-core_test.cpp` |
| Network | `MSG_ZEROCOPY` sends to another host, Nagle's algorithm with real segments, kTLS on a network device | ⚠ | `lan/lan_test.cpp`, run by hand between two hosts ([LAN tests](#lan-tests)) |

## Code coverage

[scripts/coverage.sh](../../scripts/coverage.sh) configures the `coverage` preset of [CMakePresets.json](../../CMakePresets.json) (Clang 23 source-based coverage, set `VERSION` for another LLVM), runs `ctest` and writes an HTML report to `build-coverage/coverage-report/index.html`. On Linux the build tree lives in a private tmpfs (user namespace) with a ccache in `/dev/shm`, so nothing but the report is written to the disk; where the namespace is refused it falls back to an incremental `build-coverage/`. The CI `coverage` job uses the same flags.

## Protocol parity

HTTP/1.1 and HTTP/2 share the steps of the request pipeline that follow the parsing of a request (`RequestPipeline`, in `aeronet/http-request-dispatch.hpp`): the request middleware, the CORS origin check, the handler call, the fallback responses, and the response middleware. Each protocol still drives them from its own code, around its protocol-specific parts (HTTP/1.1 `Expect`, body framing, WebSocket upgrades; HTTP/2 streams and flow control). A behavior of the pipeline is tested once for both protocols in [tests/http-protocol-parity_test.cpp](../../tests/http-protocol-parity_test.cpp), whose tests run with an `HttpClient` speaking HTTP/1.1, then cleartext HTTP/2 with prior knowledge: add the scenario there when changing the pipeline.

## Network fault injection

Real networks deliver partial reads and writes, return `EAGAIN` at arbitrary points, and reset connections. Loopback tests rarely exercise these paths, so aeronet provides deterministic fault injection at the transport layer.

The hooks are compiled when `AERONET_ENABLE_TEST_HOOKS` is `ON`, which is the default for test builds that are not `Release`. They cost nothing when disabled.

| Component | Header | Role |
| --- | --- | --- |
| `FaultPolicy` | `aeronet/fault-policy.hpp` | Describes the faults: maximum bytes per read or write, periodic `EAGAIN` every N reads or writes, connection reset after a byte count or on the next operation, and an optional seed to randomize partial sizes. |
| `TestPipe` | `aeronet/test-pipe.hpp` | In-memory bidirectional byte channel, for tests without sockets or event loop. |
| `TestTransport` | `aeronet/test-transport.hpp` | In-memory `Transport` over a `TestPipe`, with a `FaultPolicy` applied, for unit tests of protocol handlers. |
| `FaultInjectingTransport` | `aeronet/fault-injecting-transport.hpp` | Decorator applying a `FaultPolicy` to a real transport, such as a plain socket. |
| `FaultPolicyTracker` | `aeronet/fault-policy-tracker.hpp` | Base class of the two transports above: applies the `FaultPolicy` to their reads and writes, and counts their calls and bytes. |
| `ScopedTransportDecorator` | `aeronet/transport-test-hook.hpp` | Installs a decorator that the server applies to every transport it accepts, for integration tests with real sockets and the full event loop. |

Unit tests of the components are in [test-transport_test.cpp](../../aeronet/sys/test/test-transport_test.cpp). Integration tests in [tests/network-fault-injection_test.cpp](../../tests/network-fault-injection_test.cpp) exercise partial reads and writes, simulated `EAGAIN`, connection resets, combined faults, TLS read-ahead, and pipelining under faults, against the full server.

Simulated `EAGAIN` on reads does not combine with edge-triggered `epoll` in integration tests: when the transport reports no data although the socket still holds some, no new edge arrives to wake the server. Use it in unit tests without event loop, or simulate `EAGAIN` on writes, which works in both.

## LAN tests

Some behaviors need a client on another host, which neither loopback nor fault injection reproduce:

- The kernel copies the data of every `MSG_ZEROCOPY` send to a local peer, the own LAN address of the host included, and reports it in the completions. Only a send to another host, through a network device doing scatter-gather, uses the pages of the response: a buffer released or reused before the completion of its send then corrupts the bytes on the wire, which no loopback test sees.
- The completions arrive with the acknowledgments of the client, after a real round trip, which decides how many buffers a connection retains (`maxZerocopyPendingBytes`).
- TCP segments of about 1.4 KiB instead of 64 KiB: Nagle's algorithm and delayed acknowledgments act on other writes, and the requests, frames and WebSocket messages arrive in many reads.
- kTLS encrypting what `sendfile()` sends to a network device.

The tests of [tests/lan/](../../tests/lan/) run between two Linux hosts: `aeronet-lan-server` on one, `lan_test` (GoogleTest) on the other. They are built with [`AERONET_BUILD_LAN_TESTS`](../reference/configuration.md#build-products-and-developer-tools), which requires `AERONET_BUILD_TESTS`. Without `AERONET_LAN_HOST`, `lan_test` starts the server in its own process and runs the same scenarios on loopback, with the expectations of a local peer (the kernel copies the zerocopy sends): `ctest` runs it this way, which checks the scenarios themselves, and so does CI on a Clang AddressSanitizer leg and on the GCC Release one (`lan` in the matrix of [ci.yml](../../.github/workflows/ci.yml)). Skipped tests then tell what loopback cannot check (an exhausted locked memory, kTLS missing on the runner...).

[scripts/lan-tests.sh](../../scripts/lan-tests.sh) runs them from the client host, whose `build/` tree (configured with `AERONET_BUILD_LAN_TESTS=ON`) builds `lan_test`. It copies the source tree to the server host with `rsync` over `ssh` (tracked and untracked files, not the ignored ones), builds `aeronet-lan-server` there with the `lan-server` preset (Release, in `build-lan/`), starts it, runs `lan_test` here against it, then stops it and prints the end of its log:

```bash
cmake --preset debug -D AERONET_BUILD_LAN_TESTS=ON  # once, on the client host
scripts/lan-tests.sh fedora-laptop                  # an ssh host, by key
scripts/lan-tests.sh --require-zerocopy fedora-laptop -- --gtest_filter='LanTest.Zerocopy*'
scripts/lan-tests.sh --netem "delay 20ms 5ms" fedora-laptop
```

`--target` gives the address of the server for the client, when the `HostName` of the ssh host is not it. `--build-type Debug` builds the server with its assertions, instead of the Release of the preset, which also leaves out the features that the LAN tests do not use (OpenTelemetry, protobuf, glaze, HTML, JavaScript): only OpenSSL comes from the system. `--netem` delays (or drops) the output of the server towards the client with `tc netem` while the tests run, which needs `sudo -n tc` on the server (Fedora package `iproute-tc`), for instance with `<user> ALL=(root) NOPASSWD: /usr/sbin/tc` in `/etc/sudoers.d/`. Without the script, start `aeronet-lan-server` (`--port`, `--tls-port`, `--no-tls`, `--file-dir`) on the server host, then run `AERONET_LAN_HOST=<address> lan_test` on the client host.

| Variable of `lan_test` | Default | Meaning |
| --- | --- | --- |
| `AERONET_LAN_HOST` | unset | Address of the server. Unset or empty: a server in process, on loopback. |
| `AERONET_LAN_PORT`, `AERONET_LAN_TLS_PORT` | 18080, 18443 | Its cleartext and TLS ports, 0 for the TLS one without TLS listener. |
| `AERONET_LAN_REQUIRE_ZEROCOPY` | unset | `1`: the tests needing sends that the kernel does not copy fail instead of being skipped when it copies them. |

The server host needs:

- **A network device doing scatter-gather towards the client**: `ethtool -k <interface> | grep scatter-gather`. Most Wi-Fi devices do not (`scatter-gather: off [fixed]`): the kernel then copies the zerocopy sends, the test that needs sends without copy is skipped, and `OpportunisticZerocopyStopsOnlyOnceTheKernelCopies` checks that the server stops using `MSG_ZEROCOPY` on the connection. The other tests run as well over Wi-Fi.
- **Its listening ports open to the client**. The default zone of Fedora Workstation (`FedoraWorkstation`) accepts the ports above 1024. Otherwise: `sudo firewall-cmd --add-port=18080/tcp --add-port=18443/tcp` (until the next reload). The client only opens connections.
- **A locked memory limit of at least 64 MiB** (`ulimit -l`, often 8 MiB): the pages of the zerocopy sends count against it, and beyond it the sends fail with `ENOBUFS`. The server prints it at startup, and warns when it is lower. Raise it in `/etc/security/limits.d/` (`<user> - memlock 1048576`), then open a new session.
- For the script, `sshd`, `rsync`, CMake, Ninja, a C++23 compiler and the development packages of OpenSSL and of the other dependencies (Fedora: `sudo dnf install gcc-c++ cmake ninja-build rsync openssl-devel`).
- For kTLS, the `tls` kernel module and an OpenSSL built with kTLS: otherwise `KtlsSendsTheFiles` is skipped.

The routes of the server are listed in [lan-server.hpp](../../tests/lan/lan-server.hpp): payloads generated from a seed (in memory, files, streamed), whose every byte the client checks ([lan-payload.hpp](../../tests/lan/lan-payload.hpp)), the `ServerStats` of each listener, and a configuration route that replaces the configuration of a listener by its initial one with given fields (zerocopy mode and limits, `tcpNoDelay`, `socketSendBufferBytes`, `keepAliveTimeout`, kTLS mode...) for the connections opened next. A test compares the statistics before and after its exchanges.

| Test | Checks | On loopback |
| --- | --- | --- |
| `LanTest.ZerocopySendsAreNotCopiedByTheKernel` | Every zerocopy send completes, none copied by the kernel. | All copied. |
| `LanTest.OpportunisticZerocopyStopsOnlyOnceTheKernelCopies` | `Opportunistic` keeps `MSG_ZEROCOPY` for a remote client, or stops after the first response that the kernel copied. | Not used. |
| `SendBuffer/LanPipelinedZerocopyTest.ResponsesKeepTheirBytes` | 4 connections of 24 pipelined responses (in memory, files, streamed, 16 KiB to 3 MiB), each byte checked, with the send buffer tuned by the kernel or of 64 KiB (partial writes). No buffer left retained. | Same. |
| `LanTest.ZerocopyRetainLimitCopiesUntilCompletionsReleaseBuffers` | Writes copied beyond `maxZerocopyPendingBytes`, then sent with `MSG_ZEROCOPY` again once completions released buffers. | Same. |
| `LanTest.Http2ZerocopyBodiesKeepTheirBytes` | Every zerocopy send of HTTP/2 bodies completes, none copied by the kernel. | All copied. |
| `LanTest.ZerocopyReaderThatStopsReadingIsReset` | A client that stops reading is reset once its zerocopy sends made no progress during `keepAliveTimeout`, the server serving on. | Same. |
| `LanTest.NoResponseWaitsForAnAcknowledgment` | With the default `tcpNoDelay`, bodies, files (around `inlineFileThresholdBytes`) and streamed responses take less than 20 ms more than a small body: none waits for a delayed acknowledgment. | Same, with 64 KiB segments. |
| `LanTest.TlsBodiesAndFilesKeepTheirBytes`, `LanTest.KtlsSendsTheFiles` | Bodies and files over TLS, the files encrypted by kTLS. | Same. |
| `Transport/LanUploadTest.BodiesKeepTheirBytes` | Request bodies up to 8 MiB, cleartext and TLS. | Same. |
| `Transport/LanHttp2Test.ResponsesAndUploadsKeepTheirBytes` | h2c and h2: responses (in memory, file, streamed) and an upload larger than the flow control windows. | Same. |
| `LanTest.WebSocketMessagesAreEchoedWhole` | Echoed messages of every frame length encoding, up to 8 MiB. | Same. |

## In-memory protocol loopbacks

Two loopbacks of `aeronet/server/test/` (object library `aeronet_protocol_loopback`) serve a connection of a server context in memory, without server thread nor network, deterministically:

- `test::ConnectionLoopback` ([connection-loopback.hpp](../../aeronet/server/test/connection-loopback.hpp)): the bytes fed by the test reach the server through a `TestTransport`, read and served as by the event loop of a `SingleHttpServer` (input deferred by the fairness budget and lingering close included), which gives them to the protocol of the connection (`ProtocolDispatch`): the HTTP/1.1 pipeline (`Http1Pipeline`), or HTTP/2 when they start with the connection preface (h2c), and `takeOutput()` returns what the server wrote. `startHttp2()` serves HTTP/2 from the first byte, as after ALPN. The time does not move and the responses are written at once: no timeout, no HTTP/1.1 file response, no WebSocket nor `CONNECT` tunnel. Feeding a request in every possible reads takes milliseconds: tests in [http1-pipeline_test.cpp](../../aeronet/server/test/http1-pipeline_test.cpp), [connection-loopback_test.cpp](../../aeronet/server/test/connection-loopback_test.cpp) and [protocol-dispatch_test.cpp](../../aeronet/server/test/protocol-dispatch_test.cpp).
- `http2::Http2ProtocolLoopback` ([http2-protocol-loopback.hpp](../../aeronet/server/test/http2-protocol-loopback.hpp)): an `Http2ProtocolHandler` connected to an HTTP/2 client connection, for the `http2-protocol-handler*_test` executables.

Their server context (`test::TestServerContext`) is that of a started server (per-route limits clamped to the global ones) answering with a fixed `Date` header (`test::kCachedDate`).

## Fuzzing

The fuzz tests of [fuzz/](../../fuzz/) use [FuzzTest](https://github.com/google/fuzztest): a `FUZZ_TEST` is a GoogleTest test whose arguments FuzzTest generates, and its body checks properties of the code for each of them. FuzzTest supports Clang on Linux only, and downloads abseil, re2 and nghttp2 (an oracle of the HPACK fuzz tests): the fuzz tests are built only with [`AERONET_BUILD_FUZZ_TESTS`](../reference/configuration.md#build-products-and-developer-tools), which requires `AERONET_BUILD_TESTS` (they share its googletest). The assertions stay enabled whatever the build type: they are part of what the fuzz tests check.

They run in two modes:

- **Unit-test mode**, the default: `ctest` runs each fuzz executable (label `fuzz`), whose `FUZZ_TEST`s check their seeds, then random inputs for about a second each. CI runs them on its Clang AddressSanitizer leg.
- **Fuzzing mode**, with `-D FUZZTEST_FUZZING_MODE=ON`: the aeronet libraries and the fuzz tests get coverage instrumentation and AddressSanitizer, and a `FUZZ_TEST` runs as long as asked, keeping the inputs that reach new code. It requires static libraries (`AERONET_BUILD_SHARED=OFF`): FuzzTest collects the coverage of a single module. The [nightly workflow](../../.github/workflows/fuzzing.yml) fuzzes each `FUZZ_TEST` for 10 minutes with [scripts/run-fuzz-tests.sh](../../scripts/run-fuzz-tests.sh), resuming from the corpus of the previous night (kept in the Actions cache), and uploads the failing inputs.

```bash
cmake -S . -B build-fuzz -G Ninja -D CMAKE_BUILD_TYPE=RelWithDebInfo \
  -D CMAKE_C_COMPILER=clang -D CMAKE_CXX_COMPILER=clang++ \
  -D AERONET_BUILD_FUZZ_TESTS=ON -D FUZZTEST_FUZZING_MODE=ON \
  -D AERONET_ENABLE_ASAN=ON -D AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS=ON
cmake --build build-fuzz --target aeronet-fuzz-tests
build-fuzz/fuzz/http2-frame_fuzz --list_fuzz_tests
build-fuzz/fuzz/http2-frame_fuzz --fuzz=Http2FrameHeaderFuzz.ParseThenWriteGivesSameBytes --fuzz_for=5m
# All of them, 10 minutes each, the corpus in fuzz-corpus/ and the failing inputs in fuzz-crashes/
scripts/run-fuzz-tests.sh build-fuzz 10m fuzz-corpus fuzz-crashes
```

A failing input is written to a file, which replays it: `FUZZTEST_REPLAY=<file> build-fuzz/fuzz/<executable> --gtest_filter=<Suite.Test>`. Its fix comes with a regular `TEST` of the module reproducing it, and the input as a seed of the `FUZZ_TEST` (`.WithSeeds()`).

A fuzz test:

- Runs in memory and deterministically: no network I/O, thread, clock or logging, so that an input always gives the same result.
- Checks properties, not only the absence of crashes: a round trip (parse then serialize, build then parse), the same result for any split of the input into reads, an independent implementation as oracle, a bounded memory use.
- Passes its input in a buffer of exactly its size, allocated on the heap, so that AddressSanitizer reports a read past its end.
- Starts from seeds taken from the unit tests, within its domains (FuzzTest skips the others, which fails `ctest`; its strings and containers have at most 5000 elements by default), mutated with the tokens of its protocol (`fuzz::Http1Dictionary()` in [http1-fuzz-dictionary.hpp](../../fuzz/http1/http1-fuzz-dictionary.hpp)), and is added to [fuzz/CMakeLists.txt](../../fuzz/CMakeLists.txt) with `aeronet_add_fuzz_test()`.
- Shares its helpers: the routes of the pipeline fuzz tests in [fuzz-router.hpp](../../fuzz/fuzz-router.hpp), the HTTP/2 peer (its frames as structured steps, its HPACK encoder, the checks of the frames it receives, their domains) in [http2-fuzz-peer.hpp](../../fuzz/http2/http2-fuzz-peer.hpp), the WebSocket oracles in [websocket-fuzz-reference.hpp](../../fuzz/websocket/websocket-fuzz-reference.hpp) and its messages, large from small inputs, in [websocket-fuzz-content.hpp](../../fuzz/websocket/websocket-fuzz-content.hpp), the sockets, `epoll` and the clock of a server running without network nor real time in [simulated-kernel.hpp](../../fuzz/server/simulated-kernel.hpp).

| Fuzz test | Code | Properties |
| --- | --- | --- |
| [http2-frame_fuzz.cpp](../../fuzz/http2/http2-frame_fuzz.cpp) | HTTP/2 frame header, payload parsers and frame writers | Same as a byte by byte decoding, written back to the same bytes. Payloads read as RFC 9113 §6 lays them out, written frames parsed back to their fields. |
| [hpack_fuzz.cpp](../../fuzz/http2/hpack_fuzz.cpp) | `HpackDecoder` and `HpackEncoder`, any table sizes and limits | Field blocks of any representations (Huffman or not, table size updates) decoded as by the RFC 7541 model of the unit tests ([hpack-model.hpp](../../aeronet/test_support/full/include/aeronet/hpack-model.hpp)) and by nghttp2 ([nghttp2-hpack.hpp](../../fuzz/http2/nghttp2-hpack.hpp)), with the same dynamic table, the fields checked as RFC 9113 §8.2 requires. The blocks of the encoder decode to its fields in both, with its table, and the blocks of the encoder of nghttp2 in `HpackDecoder`. |
| [http2-connection_fuzz.cpp](../../fuzz/http2/http2-connection_fuzz.cpp) | `Http2Connection` as server and as client: sequences of frames (field blocks, settings, flow control, resets, raw frames) and of local actions (partial writes, resets, GOAWAY, timeouts, held windows), under random settings | Only frames that RFC 9113 allows, field blocks decoded by the HPACK model with the acknowledged table sizes, DATA within the windows of the peer, every PING and SETTINGS acknowledged, a GOAWAY last on a connection error, never a compression error on blocks encoded right. The first 16 KiB of the pending output never change. A few control frames per input frame at most. |
| [http2-pipeline_fuzz.cpp](../../fuzz/http2/http2-pipeline_fuzz.cpp) | The whole HTTP/2 server: `Http2ProtocolHandler` and the request pipeline, with the routes of the HTTP/1.1 pipeline fuzz test and a file larger than the windows | Same responses for any reads of a connection, but where a response is cut: by a reset (the DATA waiting for credit leaves the server after the next frames of the read) or by the end of the connection, which a connection error can follow. The output checks of the connection fuzz test, and a response or a reset for each request that the client ended. |
| [h2c-prior-knowledge_fuzz.cpp](../../fuzz/http2/h2c-prior-knowledge_fuzz.cpp) | The protocol of a plaintext connection, told by its first bytes (`ProtocolDispatch`), through `ConnectionLoopback`: the connection preface, its beginnings and bytes diverging from it, before or after HTTP/1.1 requests and empty lines, followed by HTTP/2 frames or HTTP/1.1 requests, under random read budgets and limits | HTTP/2 exactly when the connection starts with the preface, whatever its reads: then the same output as a connection speaking HTTP/2 from its first byte (as after ALPN), otherwise the same as a server without h2c, but for a beginning of the preface, waiting for its end. |
| [protocol-parity_fuzz.cpp](../../fuzz/server/protocol-parity_fuzz.cpp) | The same requests over HTTP/1.1 and over HTTP/2, on two servers with the same configuration, through `ConnectionLoopback`: any paths, fields, bodies (compressed or not) and trailers, `Expect: 100-continue`, buffered, streaming and async handlers answering anything or throwing, CORS, middleware, redirects and body limits | The middleware and the handlers see the same requests, the client gets the same responses (but for their framing), and the metrics record the same. |
| [text-kernels_fuzz.cpp](../../fuzz/tech/text-kernels_fuzz.cpp) | The functions reading text with SIMD instructions or 8 bytes at a time: lower case, comparisons ignoring case, header names and values, line ends, log escapes, request targets | Same results as loops reading a byte at a time, for any alignment, without any access out of the text. |
| [http1-request-head_fuzz.cpp](../../fuzz/http1/http1-request-head_fuzz.cpp) | `HttpRequestView::initTrySetHead()`, any `maxHeaderBytes` | Same status and request for any reads of the head, also once moved to another buffer while waiting for its body. A parsed head serialized back is parsed to the same request. |
| [http1-pipeline_fuzz.cpp](../../fuzz/http1/http1-pipeline_fuzz.cpp) | The whole HTTP/1.1 pipeline through `ConnectionLoopback`: framing, pipelining, trailers, decompression bombs, streaming and async handlers, under random limits | Same responses for any reads of a connection, unless a request waits for `100 Continue`. Every response parsed back by the client parser, with the status recorded by the server, none after a `Connection: close`. |
| [http1-response-parser_fuzz.cpp](../../fuzz/http1/http1-response-parser_fuzz.cpp) | The client `Http1ResponseParser` | Same result for any reads of a response, a streamed body equal to the buffered one, decoded bodies bounded, a body decoded while it is received equal to one decoded whole. |
| [websocket-frame_fuzz.cpp](../../fuzz/websocket/websocket-frame_fuzz.cpp) | WebSocket frame parser and writers, Close payloads, UTF-8 kernels | Frames, Close payloads and UTF-8 read as by an implementation of RFC 6455 and RFC 3629 reading one byte at a time, written frames parsed back to their fields. Every kernel gives the same result as that reference. |
| [websocket-handler_fuzz.cpp](../../fuzz/websocket/websocket-handler_fuzz.cpp) | `WebSocketHandler` as server and as client: sequences of messages, frames, raw bytes and local actions (sends, partial writes, drains, timeouts, throwing callbacks), under random limits, compressed or not | Same callbacks, frames sent and close codes as a model of an RFC 6455 endpoint, whatever the reads. |
| [websocket-deflate_fuzz.cpp](../../fuzz/websocket/websocket-deflate_fuzz.cpp) | permessage-deflate compressor and decompressor, any window sizes and context takeover, streams shared by two connections or not | Messages decompressed to the same bytes by the library and by a zlib stream refusing any reference beyond the negotiated window. Any data decompressed the same way in one or several slices, within the size limit. |
| [websocket-handshake_fuzz.cpp](../../fuzz/websocket/websocket-handshake_fuzz.cpp) | Upgrade request on the server, `101` response on the client, extension negotiation, same-origin check | Same decisions as the rules of RFC 6455 §4, RFC 7692 §7 and RFC 6454 §5. Endpoints of any two configurations agree on the compression, then exchange their messages, each delivered up to `maxMessageSize`. |
| [multipart-form-data_fuzz.cpp](../../fuzz/server/multipart-form-data_fuzz.cpp) | `MultipartFormData`, any boundary and limits | Parts framed as by an RFC 2046 reference, a body refused only for its `Content-Disposition`. Limits refuse only what exceeds them. Built forms parsed back to their parts, kept by copies and moves. |
| [zerocopy_fuzz.cpp](../../fuzz/server/zerocopy_fuzz.cpp) | The whole server, its event loop included, sending responses of any size with `MSG_ZEROCOPY` over HTTP/1.1 and HTTP/2, on [simulated system calls](../../fuzz/server/simulated-kernel.hpp): partial writes, late, unordered or copied completions, exhausted locked memory, slow, stalled or resetting clients, tunnels, configuration updates, time | Every client receives its bytes, and every request is answered. The memory of a send is neither released nor modified while the kernel may read it. A client acknowledging nothing loses its connection after the documented time, never before, whatever it sends. |
| [static-file-range_fuzz.cpp](../../fuzz/server/static-file-range_fuzz.cpp) | `StaticFileHandler` with `Range`, `If-Range` and the preconditions, under random limits | Status, headers and bytes (`multipart/byteranges` included) of a model of RFC 9110 §13.2.2 and §14. |
| [jwt_fuzz.cpp](../../fuzz/jwt/jwt_fuzz.cpp) | `Jwt::tryDecode()` and `Jwks::tryDecode()`: tokens of every algorithm, claims and verify options | Same result as a model of RFC 7515, 7518 and 7519. An edited token never verifies, nor a token of another algorithm (an HMAC keyed by a public key, an ECDSA curve that is not the key's). |
| [proxy-tunnel_fuzz.cpp](../../fuzz/client/proxy-tunnel_fuzz.cpp) | The client reading the response of a proxy to `CONNECT` | Same decision as an RFC 9110 reference (interim responses skipped, heads within 8 KiB), for any reads. |
| [request-url_fuzz.cpp](../../fuzz/client/request-url_fuzz.cpp) | `HttpRequest` of any URL, through a forward proxy or not | Valid exactly when an RFC 3986 reference accepts the URL, with the same host, port and target. Its head parsed by the server gives the same target and `Host`. |
| [cookie-jar_fuzz.cpp](../../fuzz/client/cookie-jar_fuzz.cpp) | `CookieJar`: sequences of `Set-Cookie` values, `document.cookie` assignments and reads, time, copies and moves, under random limits | Same results and cookies as a model of the RFC 6265bis store: parsing, dates, domains, paths, prefixes, replacements, expiry and eviction. The URLs that `HttpClient` refuses throw. |
| [web-dom_fuzz.cpp](../../fuzz/web/web-dom_fuzz.cpp) | The mutations of the DOM by the scripts of a page: sequences of `insertBefore()`, `replaceWith()`, `cloneNode()`, `textContent`..., on elements, texts, comments, fragments, the document and its doctype | Same trees, errors, text and HTML as a model of the DOM Standard after each step, the links of the nodes consistent in each direction. |
| [web-bindings_fuzz.cpp](../../fuzz/web/web-bindings_fuzz.cpp) | Every binding and Web API that a page script finds by reflection, called with any receiver and arguments, members redefined or deleted, callbacks and conversions calling them again, under any memory limit | No crash nor invalid memory access, a consistent tree. No host name out of `WebClientConfig::allowedOrigins` is resolved. |
| [web-url_fuzz.cpp](../../fuzz/web/web-url_fuzz.cpp) | The URLs of the pages and the entries of `allowedOrigins` | The HTTP client requests the scheme, host and port of the origin that the rules of the pages check. An entry allows the origins that its labels describe, and no other. |

The randomized tests of the unit tests (HPACK, request parsing, responses) stay: they run on every platform and compiler.
