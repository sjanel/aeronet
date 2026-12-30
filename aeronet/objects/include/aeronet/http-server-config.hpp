#pragma once

#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <ranges>
#include <string_view>

#include "aeronet/access-log-config.hpp"
#include "aeronet/builtin-probes-config.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/concatenated-strings.hpp"
#include "aeronet/http-header-view.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/tcp-no-delay-mode.hpp"
#include "aeronet/telemetry-config.hpp"
#include "aeronet/zerocopy-mode.hpp"
#include "compression-config.hpp"
#include "decompression-config.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/thread-pool-config.hpp"
#endif

#ifdef AERONET_ENABLE_HTTP2
#include "aeronet/http2-config.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include <utility>

#include "aeronet/tls-config.hpp"
#endif

namespace aeronet {

struct HttpServerConfig {
  // ============================
  // Threading parameters
  // ============================
  // Number of threads to use for the server event loops.
  // This setting is only meaningful for HttpServer (aka MultiHttpServer);
  // SingleHttpServer always uses one thread, and will throw in case nbThreads > 1.
  // If 0, the server will use std::thread::hardware_concurrency() for MultiHttpServer,
  // or 1 for SingleHttpServer.
  // Default: 0.
  std::uint16_t nbThreads{0};

  // ============================
  // Listener / socket parameters
  // ============================
  // TCP port to bind. 0 (default) lets the OS pick an ephemeral free port. After construction
  // you can retrieve the effective port via SingleHttpServer::port().
  std::uint16_t port{0};

  // If true, enables SO_REUSEPORT allowing multiple independent server instances to bind the same port
  // for load distribution by the kernel.
  // Note that for MultiHttpServer, if false it will check port availability only if given port is not ephemeral
  // and if the server is multi-threaded at construction time. Indeed, by design, MultiHttpServer will force reuse port
  // for all its internal servers when threadCount > 1. Default: false.
  bool reusePort{false};

  // TCP_NODELAY is a socket option that disables the Nagle algorithm, a TCP congestion control technique that buffers
  // small packets to combine them into a single larger segment. By setting TCP_NODELAY, applications can force the
  // kernel to send data immediately, reducing latency in applications that require low latency and send small packets
  // frequently, such as interactive services or request-response protocols. This favors lower latency over network
  // efficiency, which is good for some use cases but can lead to more network overhead if overused.
  // Default: Auto (enabled, see TcpNoDelayMode).
  TcpNoDelayMode tcpNoDelay{TcpNoDelayMode::Auto};

  // ===========================================
  // Keep-Alive / connection lifecycle controls
  // ===========================================

  // Whether HTTP/1.1 persistent connections (keep-alive) are enabled. When false, server always closes after
  // each response regardless of client headers. Does not apply to HTTP/2, whose connections are always persistent
  // (RFC 9113 §9.1) and close once idle for keepAliveTimeout. Default: true.
  bool enableKeepAlive{true};

  // ===========================================
  // Header merge behavior tuning
  // ===========================================
  // When merging repeated unknown (i.e. not in the curated table) request headers, the default policy (true)
  // assumes list semantics and joins with a comma. If set to false, unknown headers are treated as non-mergeable
  // (a repeated one is rejected with 400 Bad Request). This allows stricter deployments to avoid accidentally
  // merging custom singleton semantics.
  bool mergeUnknownRequestHeaders{true};

  enum class TraceMethodPolicy : std::uint8_t {
    Disabled,
    // Allow on both plaintext and TLS
    EnabledPlainAndTLS,
    // Allow only on plaintext connections (disable on TLS)
    EnabledPlainOnly,
  };

  // Enable TRACE method handling (echo) on the server. Disabled by default for safety.
  TraceMethodPolicy traceMethodPolicy{TraceMethodPolicy::Disabled};

  // When trailers are used in HttpResponse / HttpResponseWriter, whether to automatically add the "Trailer" header
  // listing the trailer fields before sending headers. Default: true.
  // Not yet supported by HttpResponseWriter (streaming mode), as we send headers before knowing trailer names.
  // Note that this setting only applies to HTTP/1.1 responses that use transfer encoding (ignored in HTTP/2).
  bool addTrailerHeader{true};

  // Linux MSG_ZEROCOPY mode for the large writes of the responses of plain connections (see ZerocopyMode).
  // Default: Opportunistic (enabled for non-loopback connections when supported by the kernel, until the kernel reports
  // that it copies the data anyway).
  ZerocopyMode zerocopyMode{ZerocopyMode::Opportunistic};

  // ===========================================
  // Automatic HTTP -> HTTPS redirect
  // ===========================================
  // When enabled (targetPort != 0), this (plaintext) listener becomes a redirector: every incoming request is
  // answered with a 3xx redirect to the equivalent https:// URL instead of being routed to handlers. The redirect
  // host is derived from the request Host header (its port, if any, is replaced by `targetPort`), preserving the
  // path and query. Typical deployment: run one plaintext listener on port 80 with `withHttpsRedirect(443)`
  // pointing at a second TLS listener on port 443 (see MultiHttpServer / SingleHttpServer). Connections are closed
  // after the redirect (the client reconnects over TLS).
  // It is invalid to enable httpsRedirect together with `tls.enabled` (a TLS listener cannot redirect to itself).
  struct HttpsRedirectConfig {
    // Whether the redirect is enabled for this listener.
    [[nodiscard]] bool enabled() const noexcept { return targetPort != 0; }

    // Target HTTPS port advertised in the redirect URL, and the enable switch: 0 (default) disables the redirect
    // entirely. When non-zero, the standard port 443 is omitted from the URL (https://host/path) while any other
    // value is appended (https://host:8443/path).
    std::uint16_t targetPort{0};

    // Redirect status code. Must be one of 301 (Moved Permanently, default), 302 (Found), 307 (Temporary Redirect),
    // or 308 (Permanent Redirect). Use 308 to preserve the request method and body on non-GET/HEAD requests.
    http::StatusCode statusCode{http::StatusCodeMovedPermanently};
  };

  HttpsRedirectConfig httpsRedirect;

  // Minimum response payload size (in bytes) for which to use zerocopy when enabled.
  // Smaller responses are sent via regular `send` to avoid the overhead of pinning and
  // DMA-mapping user pages. Has effect only when 'zerocopyMode' is not Disabled.
  //
  // Expected gains by payload size (rough guidance):
  // - < ~1 KB:        Slower - overhead dominates; net loss of ~10–30%.
  // - 1 KB – 10 KB:   Roughly neutral to marginal gain; barely worth it.
  // - 10 KB – 100 KB: Small gains, ~5–15% throughput improvement.
  // - 100 KB – 1 MB:  More meaningful gains, ~10–25%.
  // - > 1 MB:         Best case scenario; gains of 20–40%+ on CPU cycles spent copying.
  //
  // Recommended minimum payload threshold:
  // - ~10 KB: rough minimum to break even; ~100 KB+ to see meaningful benefit.
  // - Benchmarks vary by NIC capabilities (scatter/gather, IOMMU), CPU/cache, and whether
  //   the NIC supports true zerocopy DMA (no bounce buffers). Willem de Bruijn's results
  //   suggested a crossover around ~10 KB for TCP on modern hardware; in production, some
  //   guidance recommends not expecting guaranteed wins below ~1 MB.
  //
  // Linux kernel docs suggest ~10KB as a minimum; we use 128KB as a reasonable default with expected gains.
  // 0 is an invalid value.
  std::uint32_t zerocopyMinBytes{128U << 10U};

  // Maximum number of HTTP requests to serve over a single persistent connection before forcing close.
  // A high value improves connection reuse at the cost of potential resource exhaustion from slow clients.
  // A low value limits resource usage but may increase latency due to more frequent connection establishment.
  // Default: 100,000 requests.
  std::uint32_t maxRequestsPerConnection{100000};

  // Maximum number of closed ConnectionState objects to cache for reuse to reduce allocations.
  // When the limit is reached, closed connections are fully destroyed. Default: 10.
  std::uint32_t maxCachedConnections{10};

  // Maximum number of new connections to accept per event-loop iteration.
  // Caps the accept burst to avoid starving existing connections when many clients connect
  // simultaneously (e.g. benchmark tools opening hundreds of connections at once).
  // Remaining connections stay in the kernel backlog and will be accepted on subsequent iterations.
  // Should be > 0. Use std::numeric_limits<uint32_t>::max() to approximate unlimited behavior. Default: 64.
  std::uint32_t maxAcceptBatchSize{64};

  // Size (bytes) of the kernel send buffer (SO_SNDBUF) of each accepted connection, or 0 (default) to keep the system
  // default, which Linux grows as needed (net.ipv4.tcp_wmem). A fixed size disables this automatic tuning and bounds
  // the bytes the kernel takes from a connection before the server keeps the rest in its own output buffer (see
  // maxOutboundBufferBytes): a client reading slowly then holds less kernel memory. Linux doubles the value for its
  // bookkeeping and caps it to net.core.wmem_max. A configuration update applies to the connections accepted after it.
  // Must be at most std::numeric_limits<int>::max().
  std::uint32_t socketSendBufferBytes{0};

  // ============================
  // Request parsing & body limits
  // ============================

  // Maximum allowed size (in bytes) of the aggregate HTTP request head (request line + all headers + CRLFCRLF).
  // If exceeded while parsing, the server replies 431/400 and closes the connection. The request line alone is
  // bounded by it too (414). Default: 8 KiB.
  std::uint32_t maxHeaderBytes{8192};

  // Maximum allowed size (in bytes) of a request body (after decoding any chunked framing). Requests exceeding this
  // limit result in a 413 (Payload Too Large) HTTP error and closure. Default: 256 MiB.
  std::size_t maxBodyBytes{1UL << 28U};  // 256 MiB

  // For responses with captured bodies smaller than this threshold, HttpResponse will concatenate the captured body
  // contents with the head in the same buffer. This can be efficient for small bodies because it improves cache
  // locality. Only used in HTTP/1.1. Larger bodies will be kept separate. Default: 1 KiB.
  std::size_t minCapturedBodySize{1024};  // 1 KiB

  // HTTP/1.x responses with a file (HttpResponse::file(), HttpResponseWriter::file()) of at most this size read it into
  // the buffer of their head, written with it at once. A larger file is sent after its head with sendfile(): more
  // system calls, but no copy of the file. TLS without kTLS always copies it, in chunks: the files of at most 64 KiB
  // are then read with their head, even with a lower threshold. 0 never reads a file with its head. The bytes read
  // count in the output of the connection, like an in-memory body: a file that would take it over
  // maxOutboundBufferBytes is sent as a larger one, the server not reading files into memory beyond that limit. HTTP/2
  // always reads files to frame them. Default: 16 KiB.
  std::size_t inlineFileThresholdBytes{16UL << 10U};  // 16 KiB

  // Most background threads of each event loop loading in the page cache the files to send that it does not hold: the
  // event loop then serves its other connections instead of waiting for the disk. They start on demand, and stop once
  // idle for 10 s: a server whose files are cached has none. 0 reads all the files on the event loop, as on the systems
  // that cannot tell whether a file is cached (macOS, Windows, some file systems). Default: 4.
  std::uint16_t maxFileLoadThreads{4};

  // =============================================
  // Outbound buffering & backpressure management
  // =============================================
  // Upper bound (bytes) for data queued but not yet written to the client socket for a single connection.
  // Includes HTTP/1 headers + body and HTTP/2 queued + flow-control-deferred payloads. HTTP/1 stops reading a
  // connection while its output waits for the socket, so a buffered response larger than this limit, already in memory,
  // is written whole and keeps its persistent connection. A streamed response (HttpResponseWriter) exceeding it while
  // it waits for the socket has its further writes rejected, its connection closing after flushing what is already
  // queued. HTTP/2 reads frames while its output waits for the socket, pausing while its wire-output queue is at the
  // limit, which a single response may exceed. It rejects a response larger than the limit, and new response work when
  // the retained output has exhausted the connection budget, and reads files ahead of the socket up to half of it.
  // Default: 4 MiB per connection.
  uint32_t maxOutboundBufferBytes{4U << 20U};  // 4 MiB

  // Upper bound (bytes) for the response buffers of a connection retained until the completion of their Linux
  // MSG_ZEROCOPY sends (the peer acknowledged them), each retained buffer counting for at least 'zerocopyMinBytes'. A
  // write that would retain more is copied instead: zerocopy resumes once completions release retained buffers. A
  // single larger payload still uses zerocopy while less than 'zerocopyMinBytes' is retained.
  // Default: 8 MiB per connection, twice the largest socket send buffer of Linux by default (net.ipv4.tcp_wmem): with
  // less, a connection sending several large payloads at once copies most of them, into that buffer.
  uint32_t maxZerocopyPendingBytes{8U << 20U};  // 8 MiB

  // ===========================================
  // Event loop polling / responsiveness tuning
  // ===========================================
  // Maximum duration the event loop will block waiting for I/O in a single epoll_wait() when idle before it wakes to
  // check for external stop conditions (stop() call or runUntil predicate).
  //
  // Note: periodic timeout enforcement (keep-alive idle timeout, header/body read timeouts, TLS handshake timeout)
  // is driven by an internal timerfd registered in epoll. This decouples timeout enforcement from whether
  // epoll_wait() happens to hit its timeout under load.
  // Lower values:
  //   + Faster responsiveness to external stop() calls.
  //   - More wake‑ups -> higher baseline CPU usage.
  // Higher values:
  //   + Fewer wake‑ups (reduced idle CPU) when the server is mostly idle.
  //   - May delay detection of: (a) stop() requests, (b) keep‑alive timeout expiry, (c) Date header second rollover
  //     by up to the specified duration.
  // Epoll will still return early when I/O events arrive, so this is only a cap on maximum latency when *idle*.
  // Typical practical ranges:
  //   - High throughput / low latency tuning:   5–50 ms
  //   - General purpose / balanced default:     50–250 ms
  //   - Extremely low churn / power sensitive:  250–1000 ms (at the cost of slower shutdown & timeout precision)
  // Default (500 ms) favors low idle CPU over sub‑100 ms shutdown responsiveness.
  std::chrono::milliseconds pollInterval{std::chrono::milliseconds{500}};

  // Poll timeout scaling factors (min and max bounds relative to pollInterval).
  // Defaults of 1.0 / 1.0 preserve fixed pollInterval behavior.
  // Example: 0.0 / 2.0 lets saturated polls spin once and idle polls back off up to 2x pollInterval.
  float pollIntervalMinFactor{1.0F};
  float pollIntervalMaxFactor{1.0F};

  // ===========================================
  // Slowloris / header read timeout mitigation
  // ===========================================

  // Idle timeout of a connection: duration to wait for its next request after the previous response is fully sent, for
  // its first one after the accept, or for the next bytes of a partially received request. Once exceeded the server
  // proactively closes the connection, keep-alive enabled or not. It also bounds the time a response (buffered or a
  // file) waits for a client that stopped reading it: the connection is closed after keepAliveTimeout without any write
  // progress. A client reading slowly but steadily is never closed. The open streams of an HTTP/2 connection have their
  // own timeout instead (Http2Config::streamIdleTimeout). At least 1 ms. Default: 5000 ms.
  std::chrono::milliseconds keepAliveTimeout{std::chrono::milliseconds{5000}};

  // Maximum duration allowed to fully receive the HTTP/1.1 request headers (request line + headers + CRLFCRLF),
  // from the accept for the first request of a connection (TLS handshake included), from the moment its first byte is
  // read for the next ones (from the answer of the previous one for a request received with it, pipelined). If exceeded
  // before the header terminator is observed the server closes the connection and emits a 408 Request Timeout. HTTP/2
  // and WebSocket connections and CONNECT tunnels are not concerned. Must be positive, std::chrono::milliseconds::max()
  // disables this protective timeout. Default: disabled.
  std::chrono::milliseconds headerReadTimeout{std::chrono::milliseconds::max()};

  // Maximum time without receiving body bytes while the body of an HTTP/1.1 request is awaited: by the server before
  // calling a synchronous handler, or by an async handler (its deferred work does not count). If exceeded, the server
  // answers 408 Request Timeout and closes the connection: this guards against slowloris-style uploads. The timer
  // resets whenever body bytes are received. Must be positive, std::chrono::milliseconds::max() disables the timeout.
  // Default: disabled.
  std::chrono::milliseconds bodyReadTimeout{std::chrono::milliseconds::max()};

  // Maximum duration of the lingering close of a connection closed while its client may still be sending (an HTTP/1.1
  // response answering a request before its body was read, or with requests pipelined behind it, and any HTTP/2
  // connection closed by the server, its client sending frames while it reads): the server shuts its side down and
  // discards the input until the client closes the connection, at most for this duration. Closing it right away would
  // reset it, the client losing the end of the output if it had not read it yet (RFC 9112 §9.6). A value of 0 disables
  // the lingering close. Default: 5000 ms.
  std::chrono::milliseconds lingeringCloseTimeout{std::chrono::milliseconds{5000}};

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // ===========================================
  // Threads of the deferred work (deferWork())
  // ===========================================
  // Shared by all the event loops of a MultiHttpServer.
  ThreadPoolConfig threadPool;
#endif

#ifdef AERONET_ENABLE_OPENSSL
  // =================
  // TLS configuration
  // =================
  TLSConfig tls;
#endif

#ifdef AERONET_ENABLE_HTTP2
  // ===========================================
  // HTTP/2 protocol configuration
  // ===========================================
  /// HTTP/2 settings including frame sizes, flow control, and feature toggles.
  /// Use `http2.enable` to control whether HTTP/2 is globally enabled.
  /// When enabled and a client supports HTTP/2:
  /// - TLS connections negotiating "h2" via ALPN will use HTTP/2
  /// - Cleartext connections sending the HTTP/2 preface use h2c with prior knowledge (if http2.enableH2c is true).
  ///   `Upgrade: h2c` requests are answered over HTTP/1.1 (that mechanism is deprecated by RFC 9113 §3.1).
  /// The same handlers (RequestHandler, StreamingHandler, AsyncRequestHandler)
  /// work transparently for both HTTP/1.1 and HTTP/2.
  Http2Config http2;
#endif

  // Telemetry configuration (OpenTelemetry tracing + DogStatsD metrics)
  TelemetryConfig telemetry;

  // ===========================================
  // Response compression configuration
  // ===========================================
  // Attempt negotiation according to configured formats / thresholds.
  // Actual encoder availability also depends on build flags
  // (e.g. AERONET_ENABLE_ZLIB).
  CompressionConfig compression;

  // ===========================================
  // Request body decompression configuration
  // ===========================================
  DecompressionConfig decompression;

  // ===========================================
  // Adaptive inbound read chunk sizing
  // ===========================================

  // Initial and smallest read size of a connection (must be > 0). The read size of a connection adapts to its input: it
  // doubles after a read filling it, up to kMaxReadChunkBytes, and halves after a read filling less than a quarter of
  // the requested size. Connections receiving small requests thus keep small input buffers, while large uploads are
  // read in large reads. A read close to the end of the fairness budget still reads this much, to avoid tiny reads.
  std::uint32_t minReadChunkBytes{4096};

  // Fairness budget of one readable event of a connection (must be > 0): the bytes read from the connection plus the
  // bytes written while serving them. Once it is reached, the rest of the input of the connection is read after the
  // other ready connections have been served, so that neither large uploads nor many small requests answered with large
  // responses can keep the event loop on one connection.
  // Each read of an event attempts to consume the remaining budget, within the read size of the connection (see
  // minReadChunkBytes): a large budget is read in several reads, so it does not enlarge the input buffers.
  // If you expect large request bodies or responses and low number of connections, you can favor high values to improve
  // throughput. For workloads with many concurrent connections, lower values can improve fairness and latency at the
  // cost of throughput. To approximate unlimited behavior, set this to std::numeric_limits<uint32_t>::max().
  std::uint32_t maxPerEventReadBytes{128U << 10U};

  // Largest read size of a connection, unless minReadChunkBytes is larger. A read never returns more than the receive
  // queue of the socket, while its whole size is reserved in the input buffer of the connection beforehand. Larger
  // reads are also slower: the data lands beyond the CPU caches.
  static constexpr std::uint32_t kMaxReadChunkBytes = 256U << 10U;

  // Hard limit to avoid pathological cases with excessive global headers, which would bloat response size
  // and waste CPU serializing them.
  static constexpr uint32_t kMaxGlobalHeaders = 256;

  // Will add all the headers defined here in all server responses, if not explicitly set by the user for a given
  // response. Defaults to a list of one entry "server: aeronet".
  // Each added header MUST have their key and value separated by (exactly one) aeronet::http::HeaderSep.
  // The maximum number of server global headers is kMaxGlobalHeaders.
  ConcatenatedHeaders globalHeaders{{"server: aeronet"}};

  // Allowlist for CONNECT targets (hostnames or IP strings). When empty (default), CONNECT is disabled. {"*"} allows
  // every target; otherwise, the target host must exactly match one of these entries. Matching is case-insensitive for
  // hostnames. "*" cannot be combined with other entries.
  ConcatenatedStrings32 connectAllowlist;

  // ===========================================
  // Builtin Kubernetes-style probes configuration
  // ===========================================
  BuiltinProbesConfig builtinProbes;

  // ===========================================
  // Structured access logging configuration
  // ===========================================
  AccessLogConfig accessLog;

  // Validates and (possibly) finalize config. Throws std::invalid_argument if it is not valid.
  void validate();

#ifdef AERONET_ENABLE_HTTP2
  // The global headers of the HTTP/2 responses: globalHeaders without its connection-specific fields, which would make
  // a response malformed (RFC 9113 §8.2.2). Computed by validate(), once instead of for each response.
  [[nodiscard]] const ConcatenatedHeaders& http2GlobalHeaders() const noexcept { return _http2GlobalHeaders; }
#endif

  // Check whether the per-event fairness budget has been reached, given the bytes read during the event (plus the bytes
  // written while serving them, when the event serves its input between reads).
  [[nodiscard]] bool fairnessBudgetExhausted(std::size_t bytesThisEvent) const {
    return bytesThisEvent >= maxPerEventReadBytes;
  }

  // Read size of a connection whose read size was doubled readSizeShift times (see minReadChunkBytes).
  [[nodiscard]] std::size_t readSize(std::uint8_t readSizeShift) const {
    const std::size_t size = static_cast<std::size_t>(minReadChunkBytes) << readSizeShift;
    // A minReadChunkBytes that is not a power of 2 does not double exactly into kMaxReadChunkBytes.
    return size <= kMaxReadChunkBytes || readSizeShift == 0 ? size : kMaxReadChunkBytes;
  }

  // Compute the size of the next read of a connection: the remaining fairness budget of the event, within the read size
  // of the connection, but at least minReadChunkBytes. The budget must not be exhausted yet.
  [[nodiscard]] std::size_t computeReadChunkSize(std::size_t bytesReadThisEvent, std::uint8_t readSizeShift) const {
    assert(bytesReadThisEvent < maxPerEventReadBytes);
    const std::size_t remainingBudget = maxPerEventReadBytes - bytesReadThisEvent;
    const std::size_t connectionReadSize = readSize(readSizeShift);
    const std::size_t chunkSize = remainingBudget < connectionReadSize ? remainingBudget : connectionReadSize;
    // An almost exhausted budget still reads minReadChunkBytes, to avoid tiny reads.
    return chunkSize < minReadChunkBytes ? minReadChunkBytes : chunkSize;
  }

  // Adapts the read size of a connection (see minReadChunkBytes) to a read of bytesRead > 0 bytes out of chunkSize.
  // Returns the new readSizeShift.
  [[nodiscard]] std::uint8_t adaptReadSizeShift(std::uint8_t readSizeShift, std::size_t chunkSize,
                                                std::size_t bytesRead) const {
    assert(bytesRead > 0 && bytesRead <= chunkSize);
    if (bytesRead == chunkSize) {
      // Doubled when the read filled the whole read size: a read cut by the budget tells nothing about it.
      const std::size_t connectionReadSize = readSize(readSizeShift);
      return chunkSize == connectionReadSize && connectionReadSize < kMaxReadChunkBytes
                 ? static_cast<std::uint8_t>(readSizeShift + 1U)
                 : readSizeShift;
    }
    return bytesRead < chunkSize / 4U && readSizeShift != 0 ? static_cast<std::uint8_t>(readSizeShift - 1U)
                                                            : readSizeShift;
  }

  // Check whether a CONNECT target host is allowed by the configured allowlist.
  [[nodiscard]] bool connectTargetAllowed(std::string_view host) const {
    return connectAllowlist.fullString() == "*" || connectAllowlist.containsCI(host);
  }

  // Set number of threads to use for the server event loops.
  // This setting is only meaningful for HttpServer (aka MultiHttpServer);
  HttpServerConfig& withNbThreads(uint32_t threads);

  // Set explicit listening port (0 = ephemeral)
  HttpServerConfig& withPort(uint16_t serverPort);

  // Enable/disable SO_REUSEPORT
  HttpServerConfig& withReusePort(bool on = true);

  // Toggle HTTP/1.1 persistent connections (no effect on HTTP/2)
  HttpServerConfig& withKeepAliveMode(bool on = true);

  // Toggle TcpNoDelay mode (enabled / disabled).
  HttpServerConfig& withTcpNoDelay(bool on = true);

  // Set TcpNoDelayMode. Default: Auto.
  HttpServerConfig& withTcpNoDelayMode(TcpNoDelayMode tcpNoDelayMode = TcpNoDelayMode::Auto);

  // Toggle addition of Trailer header for responses with trailers. Default: true.
  // Not yet supported by HttpResponseWriter (streaming mode), as we send headers before knowing trailers exist.
  HttpServerConfig& withTrailerHeader(bool on = true);

  // Adjust header size ceiling
  HttpServerConfig& withMaxHeaderBytes(std::uint32_t bytes);

  // Adjust body size limit
  HttpServerConfig& withMaxBodyBytes(std::size_t bytes);

  // Adjust threshold (bytes) under which captured body contents are appended inline with the head.
  HttpServerConfig& withMinCapturedBodySize(std::size_t bytes);

  // Adjust the size (bytes) up to which the file of an HTTP/1.x response is read into the buffer of its head.
  HttpServerConfig& withInlineFileThresholdBytes(std::size_t bytes);

  // Set the most background threads of each event loop loading files from the disk (see maxFileLoadThreads).
  HttpServerConfig& withMaxFileLoadThreads(std::uint16_t maxThreads);

  // Adjust per-connection outbound queue cap
  HttpServerConfig& withMaxOutboundBufferBytes(uint32_t maxOutbound);

  // Adjust per-connection MSG_ZEROCOPY retained-payload cap.
  HttpServerConfig& withMaxZerocopyPendingBytes(uint32_t maxPending);

  // Adjust min payload size for zerocopy responses (when enabled).
  HttpServerConfig& withZerocopyMinBytes(std::uint32_t minBytes);

  // Adjust request-per-connection cap
  HttpServerConfig& withMaxRequestsPerConnection(uint32_t maxRequests);

  // Adjust idle keep-alive timeout
  HttpServerConfig& withKeepAliveTimeout(std::chrono::milliseconds timeout);

  // Maximum number of closed connection objects to cache for reuse to reduce allocations.
  HttpServerConfig& withMaxCachedConnections(uint32_t nbCachedConnections);

  // Set maximum accept batch size per event-loop iteration (> 0, std::numeric_limits<uint32_t>::max() for no limit).
  HttpServerConfig& withMaxAcceptBatchSize(uint32_t batchSize);

  // Set the kernel send buffer size (SO_SNDBUF) of accepted connections (0 = system default, automatically tuned).
  HttpServerConfig& withSocketSendBufferBytes(uint32_t bytes);

  // Adjust event loop max idle wait
  HttpServerConfig& withPollInterval(std::chrono::milliseconds interval);

  // Configure poll-timeout scaling factors relative to pollInterval.
  //   minFactor: lower bound in [0, 1]. After a poll returns max events, timeout drops to
  //              pollInterval * minFactor (set to 0 to spin).
  //   maxFactor: upper bound in [1, +inf). After consecutive idle polls, timeout grows up to
  //              pollInterval * maxFactor.
  //   The default {1.0F, 1.0F} disables adaptation and keeps a fixed pollInterval.
  HttpServerConfig& withPollIntervalFactors(float minFactor, float maxFactor);

  // Set slow header read timeout (std::chrono::milliseconds::max() = off)
  HttpServerConfig& withHeaderReadTimeout(std::chrono::milliseconds timeout);

  // Set blocking body read timeout (std::chrono::milliseconds::max() = off)
  HttpServerConfig& withBodyReadTimeout(std::chrono::milliseconds timeout);

  // Set the maximum duration of the lingering close of a connection (0=off)
  HttpServerConfig& withLingeringCloseTimeout(std::chrono::milliseconds timeout);

  // Set the CONNECT target allowlist (hostnames or IP strings), replacing existing entries. Empty disables CONNECT;
  // "*" allows every host and port; otherwise, the target host must exactly match an entry (case-insensitive).
  template <std::ranges::input_range R = std::initializer_list<std::string_view>>
    requires std::convertible_to<std::ranges::range_reference_t<R>, std::string_view>
  HttpServerConfig& withConnectAllowlist(R&& protos) {
    connectAllowlist.assign(protos);
    return *this;
  }

  // Set the CONNECT target allowlist (hostnames or IP strings), replacing existing entries. Empty disables CONNECT;
  // "*" allows every host and port; otherwise, the target host must exactly match an entry (case-insensitive).
  template <class InputIt>
  HttpServerConfig& withConnectAllowlist(InputIt first, InputIt last) {
    return withConnectAllowlist(std::ranges::subrange(first, last));
  }

#ifdef AERONET_ENABLE_OPENSSL
  HttpServerConfig& withTlsCertKey(std::string_view certFile, std::string_view keyFile);

  HttpServerConfig& withTlsCipherList(std::string_view cipherList);

  HttpServerConfig& withTlsMinVersion(std::string_view ver);

  HttpServerConfig& withTlsMaxVersion(std::string_view ver);

  // Provide in-memory PEM certificate & key instead of file paths. Overwrites any previously set file-based values.
  HttpServerConfig& withTlsCertKeyMemory(std::string_view certPem, std::string_view keyPem);

  HttpServerConfig& withTlsRequestClientCert(bool on = true);

  // Enforce mutual TLS: handshake fails if client does not present *and* validate a certificate.
  HttpServerConfig& withTlsRequireClientCert(bool on = true);

  HttpServerConfig& withTlsKtlsMode(TLSConfig::KtlsMode mode);

  // Set (overwrite) ALPN protocol preference list. Order matters; first matching protocol is selected.
  template <std::ranges::input_range R = std::initializer_list<std::string_view>>
    requires std::convertible_to<std::ranges::range_reference_t<R>, std::string_view>
  HttpServerConfig& withTlsAlpnProtocols(R&& protos) {
    TLSConfig& tlsCfg = ensureTls();
    tlsCfg.withTlsAlpnProtocols(std::forward<R>(protos));
    return *this;
  }

  // Set (overwrite) ALPN protocol preference list. Order matters; first matching protocol is selected.
  template <class InputIt>
  HttpServerConfig& withTlsAlpnProtocols(InputIt first, InputIt last) {
    return withTlsAlpnProtocols(std::ranges::subrange(first, last));
  }

  // Require ALPN negotiation success (handshake aborts if client and server share no protocol).
  HttpServerConfig& withTlsAlpnMustMatch(bool on = true);

  // Enable/disable verbose one-line handshake logging (ALPN, cipher suite, TLS version, peer subject if present)
  HttpServerConfig& withTlsHandshakeLogging(bool on = true);

  HttpServerConfig& withTlsHandshakeTimeout(std::chrono::milliseconds timeout);

  // Time without activity after which a TLS connection releases the buffers of OpenSSL (see
  // TLSConfig::idleBufferReleaseDelay).
  HttpServerConfig& withTlsIdleBufferReleaseDelay(std::chrono::milliseconds delay);

  // Staple a pre-fetched DER OCSP response. It is cached at TLS-context creation; aeronet never fetches it on demand.
  HttpServerConfig& withTlsOcspStapleFile(std::string_view derFile);

  // Verify inbound client certificates against a PEM or DER CRL. checkAll also requires CRLs for intermediate CAs.
  HttpServerConfig& withTlsCrlFile(std::string_view file, bool checkAll = false);

  // Add an application revocation decision hook for verified inbound client certificates.
  HttpServerConfig& withTlsRevocationCallback(TlsRevocationCallback callback, void* userContext = nullptr);

  // Write NSS-compatible TLS secrets for packet decryption. Rejected by release builds.
  HttpServerConfig& withTlsKeyLogFile(std::string_view file);

  // Add a single trusted client certificate (PEM) to verification store (useful for tests / pinning). Multiple allowed.
  HttpServerConfig& withTlsTrustedClientCert(std::string_view certPem);

  // Disable TLS entirely
  HttpServerConfig& withoutTls();
#endif

  // Enable automatic HTTP -> HTTPS redirect on this (plaintext) listener.
  //   targetHttpsPort: HTTPS port advertised in the redirect URL (443 is omitted from the URL). 0 disables it.
  //   statusCode:      redirect status (301 default, 302, 307 or 308).
  // It is invalid to combine this with TLS on the same listener (validate() throws).
  HttpServerConfig& withHttpsRedirect(std::uint16_t targetHttpsPort = 443,
                                      http::StatusCode statusCode = http::StatusCodeMovedPermanently);

  // Enable / configure response compression. Passing by value allows caller to move.
  HttpServerConfig& withCompression(CompressionConfig cfg);

  HttpServerConfig& withRequestDecompression(DecompressionConfig cfg);

  HttpServerConfig& withMergeUnknownRequestHeaders(bool on = true);

  // Set the telemetry configuration for this server instance
  HttpServerConfig& withTelemetryConfig(TelemetryConfig cfg);

  // Configure the minimum read chunk size when receiving request data. Returns *this.
  HttpServerConfig& withMinReadChunkBytes(std::size_t bytes);

  // Configure the per-event fairness budget: bytes read plus bytes written while serving them (must be > 0).
  // To approximate unlimited behavior, use std::numeric_limits<uint32_t>::max().
  HttpServerConfig& withMaxPerEventReadBytes(std::size_t capBytes);

  // Replace the global response headers list with the headers of any range whose elements convert to
  // http::HeaderView (http::Header, http::HeaderView, ...), without intermediate copy. The maximum number of headers
  // (kMaxGlobalHeaders) is checked by validate().
  template <std::ranges::input_range R = std::initializer_list<http::HeaderView>>
    requires std::convertible_to<std::ranges::range_reference_t<R>, http::HeaderView>
  HttpServerConfig& withGlobalHeaders(R&& headers) {
    AssignHttp1Headers(globalHeaders, headers);
    return *this;
  }

  // Replace the global response headers list with the headers of the iterator range [first, last).
  template <class InputIt>
  HttpServerConfig& withGlobalHeaders(InputIt first, InputIt last) {
    return withGlobalHeaders(std::ranges::subrange(first, last));
  }

  // Convenience: add a single global header entry (appended)
  HttpServerConfig& addGlobalHeader(const http::HeaderView& header);

  // Set TRACE handling policy. Default: Disabled.
  HttpServerConfig& withTracePolicy(TraceMethodPolicy policy);

  // Set MSG_ZEROCOPY mode for large outbound writes. Default: Opportunistic.
  HttpServerConfig& withZerocopyMode(ZerocopyMode mode);

  // Enable and configure builtin probes
  HttpServerConfig& withBuiltinProbes(BuiltinProbesConfig cfg);

  // Enable (or disable) builtin probes with default configuration.
  HttpServerConfig& enableBuiltinProbes(bool on = true);

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Configure the threads running the deferred work of the async handlers.
  HttpServerConfig& withThreadPool(ThreadPoolConfig cfg);
#endif

#ifdef AERONET_ENABLE_HTTP2
  // Configure HTTP/2 protocol settings
  HttpServerConfig& withHttp2(Http2Config cfg);

  // Enable or disable HTTP/2 globally (shorthand for http2.enable = on)
  HttpServerConfig& enableHttp2(bool on = true);

  // Internal storage of http2GlobalHeaders(). Public only so that HttpServerConfig stays an aggregate, whose members
  // glaze reflects (see glaze-internal-members.hpp).
  ConcatenatedHeaders _http2GlobalHeaders;
#endif

#ifdef AERONET_ENABLE_OPENSSL
 private:
  TLSConfig& ensureTls();
#endif
};

}  // namespace aeronet
