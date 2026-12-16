# WebSocket

aeronet implements the WebSocket protocol ([RFC 6455](https://www.rfc-editor.org/rfc/rfc6455)) on top of its HTTP/1.1 server: a route accepts the `Upgrade: websocket` handshake, then the connection carries full-duplex text and binary messages, ping/pong heartbeats, and a close handshake. The optional `permessage-deflate` extension ([RFC 7692](https://www.rfc-editor.org/rfc/rfc7692)) compresses messages.

WebSocket support is enabled by the `AERONET_ENABLE_WEBSOCKET` CMake option, `ON` by default. This page covers the server endpoints; to connect to WebSocket servers, see [WebSocket client](websocket-client.md). Compression additionally requires zlib (`AERONET_ENABLE_ZLIB`): without it, the compression API is not compiled (see [Compression](#compression-permessage-deflate)).

## A first endpoint

`Router::setWebSocket()` registers an endpoint on a path. The simplest endpoint shares one set of callbacks between all its connections:

```cpp
#include <span>

Router router;
router.setWebSocket("/log", WebSocketEndpoint::WithCallbacks(websocket::WebSocketCallbacks{
                                .onMessage = [](std::span<const std::byte> payload, bool isBinary) {
                                  // Process one complete message (fragments already reassembled).
                                },
                            }));
```

Shared callbacks cannot answer a message, because they do not know which connection it came from. To send data, create one handler per connection with a factory. The factory receives the upgrade request and returns the handler that will own the connection:

```cpp
#include <memory>
#include <span>
#include <string_view>

Router router;
router.setWebSocket("/echo", WebSocketEndpoint::WithFactory([](const HttpRequestView& /*upgradeRequest*/,
                                                               std::string_view /*subprotocol*/) {
  auto handler = std::make_unique<websocket::WebSocketHandler>();
  websocket::WebSocketHandler* connection = handler.get();  // valid as long as the connection lives

  handler->setCallbacks(websocket::WebSocketCallbacks{
      .onMessage =
          [connection](std::span<const std::byte> payload, bool isBinary) {
            if (isBinary) {
              connection->sendBinary(payload);
            } else {
              connection->sendText(std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()));
            }
          },
      .onClose = [](websocket::CloseCode code, std::string_view reason) {
        // The close handshake is answered automatically.
      },
  });
  return handler;
}));

SingleHttpServer server(HttpServerConfig{}.withPort(8080), std::move(router));
server.run();
```

The handler is destroyed with its connection, so the pointer captured by its own callbacks never dangles. The [WebSocket echo example](../../examples/websocket-echo.cpp) serves a small browser client on top of this pattern, and answers the [command-line client example](websocket-client.md#command-line-client-example) too.

## Defining endpoints

`WebSocketEndpoint` holds the configuration, the supported subprotocols, and the handler factory of a path. Its static helpers cover the common combinations:

| Helper | Use it when |
| --- | --- |
| `WithCallbacks(callbacks)` | All connections share stateless callbacks and use the default configuration. Each connection gets its own copy of the callbacks: what they capture by value is copied, state shared by the connections is captured by pointer or reference. |
| `WithConfigAndCallbacks(config, callbacks)` | Same, with custom limits or compression settings. |
| `WithProtocolsAndCallbacks(protocols, callbacks)` | The endpoint negotiates a subprotocol. |
| `WithFullConfig(config, protocols, callbacks)` | Both of the above. |
| `WithFactory(factory)` | Each connection needs its own state, its subprotocol, or must send messages. |

The factory receives the upgrade request after the request middleware ran and the handshake headers were validated (an invalid handshake never calls it), with its path parameters. It can refuse the connection by returning `nullptr`: the server then answers `403 Forbidden`. An exception escaping the factory is logged and answered `500 Internal Server Error`. The factory runs on the event-loop thread, so keep it fast. The configuration of the handler it returns decides of the [compression](#compression-permessage-deflate) of its connection: `WebSocketEndpoint::config` only applies to an endpoint without factory, whose connections get a handler without callbacks. `RouteGroup::setWebSocket()` registers an endpoint under a group prefix like `setPath()` does.

A path may carry both a WebSocket endpoint and ordinary handlers: a `GET` request with `Upgrade: websocket` goes to the endpoint, and other requests are routed to the handlers registered for their method. Without a `GET` handler, a `GET` request that is not an upgrade is answered `426 Upgrade Required` with `Upgrade: websocket` (RFC 9110 §15.5.22), over HTTP/1.x. Over HTTP/2, which does not carry WebSocket here and forbids the `Upgrade` header, it is answered `404 Not Found`.

## Callbacks

All callbacks run on the event-loop thread of the connection.

| Callback | Invoked when |
| --- | --- |
| `onMessage(payload, isBinary)` | A complete message arrived. Fragments are reassembled and decompressed, and a text message is guaranteed to be valid UTF-8. |
| `onPing(payload)` | A ping arrived. The pong is sent automatically, the callback is informational. |
| `onPong(payload)` | A pong arrived, typically in answer to `sendPing()`. |
| `onClose(code, reason)` | The connection ended: the peer sent a Close frame, which the server answers automatically, or the connection closed without closing handshake, reported with `AbnormalClosure` (1006): lost, closed for its idle or close timeout, or by the server stopping. |
| `onError(code, message)` | The peer violated the protocol or exceeded a limit. The server then sends a Close frame with `code` and closes the connection. |

The payload span is valid only during the callback: copy it to keep it.

Each connection ends with exactly one call of `onClose` or `onError`, the place to release what the application keeps for it. As `onClose` may run until the server stops, the state its callbacks refer to must outlive the connections of the server.

An exception escaping a callback is logged, like one of an HTTP handler, and does not stop the server. Thrown while the input is processed, it fails its connection: the frames already queued are sent, followed by a Close frame with `InternalError` (1011), the rest of the input is ignored, and once the connection is closed `onClose` reports its end with `AbnormalClosure` (`ThrowingCallbackFailsItsConnectionWithInternalError`). Thrown by the `onClose` of a connection being closed, it is only logged.

Text messages are validated before `onMessage` with SIMD instructions, AVX2 or SSSE3 on x86 (detected at runtime) and NEON on ARM, at the same speed whatever their script: about 25 GB/s with AVX2. The text messages of a client are unmasked in the same pass. A message that is not valid UTF-8 (RFC 3629: no overlong encoding, surrogate, code point above U+10FFFF or truncated sequence) closes the connection with `InvalidPayloadData` (1007). A fragmented message is validated fragment by fragment, a code point split between two fragments being validated with the second one: invalid UTF-8 fails the connection with the fragment that holds it, without waiting for the rest of the message (fail fast, RFC 6455 §8.1). A compressed message is validated once decompressed.

## Sending messages

`WebSocketHandler` sends with `sendText()`, `sendBinary()`, `sendPing()`, `sendPong()`, and `sendClose(code, reason)`. Each call queues a frame on the connection and returns `false` once the close handshake has started. The text given to `sendText()` must be valid UTF-8, which its peer checks (RFC 6455 §8.1): an assert checks it in debug builds only, so send any other data with `sendBinary()`. A message is sent as a single frame. When compression was negotiated, a message of at least `DeflateConfig::minCompressSize` bytes is sent compressed. It is sent uncompressed when compression does not make it smaller, but only without context takeover: with it, the message went through the compression stream that the next messages refer to, whose copy on the peer side must hold it, so it is sent compressed anyway, a few bytes larger.

Sending from `onMessage` a payload of at least 4 KiB that it received (an echo, or a part of the message) does not copy it: only the frame header is queued, and the server writes the payload from its receive buffer right after the callbacks of this input, copying only what the socket did not accept. Likewise, a message compressed to at least 4 KiB is written from the buffer it was compressed into, and only copied if another message is queued (or a compressed message received) before the socket accepted all of it.

These buffers keep their capacity for the next messages. Once written, an output that used less than a quarter of a capacity above 64 KiB halves it: a series of large messages keeps the memory it needs, and the smaller frames after a large one, automatic pings included, give it back (`WebSocketOutputBufferTest`).

These methods are not thread-safe: call them from a callback of the same connection. There is currently no way to push a message to a connection from another thread.

## Upgrade handshake

The server accepts an upgrade when the request:

1. uses the `GET` method and HTTP/1.1 - the `Upgrade` header of an HTTP/1.0 request is ignored (RFC 9110 §7.8), and the request is served like any `GET`: by the `GET` handler of the path if any, otherwise with a `426`,
2. carries `Upgrade: websocket` and `Connection: Upgrade` - `Upgrade` lists the protocols the client offers, in its order of preference, and `websocket` may come among others (`Upgrade: foo/2, websocket`),
3. carries `Sec-WebSocket-Version: 13`,
4. carries a valid `Sec-WebSocket-Key`: 16 random bytes in base64, so 22 characters of the base64 alphabet followed by `==`.

A `GET` request on the endpoint's path with an `Upgrade: websocket` header goes through the same steps as other requests before it is upgraded:

1. The global and route [request middleware](../guides/middleware.md) run: a middleware can authenticate the request, and refuse it by answering it (`401 Unauthorized`, for instance).
2. The `Origin` header is checked, see below. A refused origin receives `403 Forbidden`.
3. The handshake headers are validated: when they fail the checks above, the answer is `400 Bad Request`, and the connection is closed. A missing `Sec-WebSocket-Version`, or another version than 13, is answered `400 Bad Request` with `Sec-WebSocket-Version: 13`, and the connection stays open, so that the client may repeat the handshake with this version (RFC 6455 §4.4).
4. The endpoint's factory creates the connection's handler, and may refuse the connection.

On success, the server answers `101 Switching Protocols` with the computed `Sec-WebSocket-Accept`, and the connection switches to the WebSocket protocol. Frames received along with the upgrade request (from a client that did not wait for the `101` response) are processed right away. Response middleware does not apply to the `101` response. The upgrade request is recorded like other requests once answered (request metrics, access log, `http.request` span), with `101` when accepted (see [Request metrics callback](../operations/observability.md#request-metrics-callback)). Any other request is routed like a normal HTTP request.

**Origin checks.** Browsers do not apply CORS to WebSocket connections: a page of any site can open one to the server, and the browser attaches the server's cookies to the upgrade request. To prevent this cross-site WebSocket hijacking, the server checks the `Origin` header that browsers always send:

- Without [CORS policy](../guides/cors.md) for the route, only the server's own pages may connect: the host and port of `Origin` must be those of the `Host` header (the default port of the scheme may be omitted on either side), and its scheme `https` over TLS. A page served over plain HTTP, whose content a network attacker can alter, is another origin than the TLS endpoint. Over a plain connection, `http` and `https` are accepted: browsers do not let an `https` page open a `ws://` connection, so that such an origin comes through a reverse proxy terminating TLS. An opaque origin (`null`) and the other schemes are refused.
- With a CORS policy (the route's or the router's default), the policy decides: an origin it does not allow is refused, and an allowed origin is accepted even from another site.
- A request without `Origin` comes from a client that is not a browser, and is accepted.

```cpp
CorsPolicy cors;
cors.allowOrigin("https://app.example.com");  // the site hosting the pages that open the connection

Router router;
router.setWebSocket("/ws", WebSocketEndpoint::WithCallbacks(websocket::WebSocketCallbacks{})).cors(std::move(cors));
```

!!! warning "Behind a reverse proxy"
    A proxy that sets the `Host` header of the requests it forwards to the address of the upstream, as nginx does by default (`proxy_set_header Host $proxy_host`), makes the same-origin check fail for every browser: `Origin` names the public site, while `Host` names the upstream. Every browser upgrade is then answered `403`. Either attach a CORS policy listing the allowed origins to the route, or have the proxy forward the `Host` header sent by the browser (`proxy_set_header Host $http_host;` with nginx, which keeps its port).

**Subprotocols.** When the client sends `Sec-WebSocket-Protocol`, the server selects the first of the endpoint's `supportedProtocols` (in the endpoint's preference order) that the client offered, compared case-insensitively, and answers with the client's spelling of it: browsers compare the answer with their offer byte for byte (RFC 6455 §4.1). When none matches, the handshake succeeds without a subprotocol, and the client decides whether to continue. The factory receives the selected subprotocol as written in `supportedProtocols`, empty if none, valid during its call only (`AcceptWebSocketUpgrade_FactoryGetsTheSelectedSubprotocol`).

## Configuration

`websocket::WebSocketConfig` sets the limits of an endpoint's connections:

| Field | Default | Effect |
| --- | --- | --- |
| `maxMessageSize` | 64 MiB | Maximum size of a reassembled message, decompressed. Must be greater than 0 (set `std::numeric_limits<std::size_t>::max()` to approximate no limit). A larger message closes the connection with `MessageTooBig` (1009), compressed or not, as soon as the header of a frame announces more than the message may hold: the payload of that frame is not buffered. |
| `maxFrameSize` | 16 MiB | Maximum payload of a single frame. Must be greater than 0 (same as above for no limit). A larger frame closes the connection with `MessageTooBig`. |
| `idleTimeout` | 60 s | A connection on which nothing was received for this long is closed. Positive, `std::chrono::milliseconds::max()` disables it. See [Idle connections](#idle-connections). |
| `autoPing` | `true` | Send a Ping after half of `idleTimeout` without received data, so that live peers are never closed. |
| `closeTimeout` | 5 s | Time to wait for the peer's Close frame after sending one, or for ours, answering the peer's, to be written, before closing the connection. Not negative: 0 closes the connection once the Close frame is sent, `std::chrono::milliseconds::max()` waits for the peer forever. See [Closing connections](#closing-connections). |
| `deflateConfig` | see below | `permessage-deflate` settings, with zlib only. |

`Router::setWebSocket()` validates `WebSocketEndpoint::config` and throws `std::invalid_argument` for an invalid one (a zero `maxMessageSize`, for instance), so that the mistake shows when the route is registered. A handler created by a factory validates its own configuration when it is constructed: an exception escaping the factory is answered `500`.

```cpp
#include <chrono>

websocket::WebSocketConfig config;
config.maxMessageSize = 1024 * 1024;
config.maxFrameSize = 256 * 1024;

Router router;
router.setWebSocket("/ws", WebSocketEndpoint::WithConfigAndCallbacks(config, websocket::WebSocketCallbacks{}));
```

Frames may arrive split across any number of reads, or several in one read: the handler consumes complete frames only, and keeps the bytes of an incomplete trailing frame in the connection buffer without copying them. A connection without such pending bytes reads into the input buffer of the previous read of its server thread, still in the CPU caches, rather than into its own: with many connections exchanging large messages, they would otherwise be received into cold memory. Client frames must be masked; an unmasked frame is a protocol error. In client mode (`WebSocketConfig::isServerSide` false, `CreateClientWebSocketHandler()`), the handler masks its frames with unpredictable keys, as RFC 6455 §5.3 requires: they come from the secure generator of the system (`getrandom()`, `arc4random_buf()`, `BCryptGenRandom()`), 64 keys per call. Unmasking uses SIMD instructions (AVX2 or SSE2 on x86, NEON on ARM) with a scalar fallback, in the same pass as the UTF-8 validation of a text message, or as the copy of a fragment to the reassembly buffer.

A message received in one frame and not compressed is delivered from the receive buffer. The others go through the buffers of the connection: the reassembly buffer of the fragments, and the buffer of the decompressed message. These keep at most 64 KiB between messages: a larger one is freed once its message is delivered (`LargeFragmentedMessageBufferIsReleased`, `DecompressedMessageBuffersAreReleased`). Otherwise a peer could leave `maxMessageSize` bytes allocated per connection, which compression lets it do with a few kilobytes of data (a compression bomb).

## Compression (permessage-deflate)

When the client offers `permessage-deflate` and the configuration of the connection enables it (`deflateConfig.enabled`, `true` by default), the server negotiates the extension and compresses and decompresses messages transparently: callbacks always see uncompressed payloads.

```cpp
websocket::WebSocketConfig config;
config.deflateConfig.compressionLevel = 3;  // faster than the default 6
config.deflateConfig.minCompressSize = 1024;
config.deflateConfig.serverNoContextTakeover = true;  // less memory per connection, lower ratio

Router router;
router.setWebSocket("/feed", WebSocketEndpoint::WithConfigAndCallbacks(config, websocket::WebSocketCallbacks{}));
```

| `DeflateConfig` field | Default | Meaning |
| --- | --- | --- |
| `enabled` | `true` | Negotiate the extension when the client offers it. |
| `compressionLevel` | 6 | zlib level, 0 to 9. |
| `serverMaxWindowBits` | 15 | LZ77 window of the server's compressor, 8 to 15 (2^N bytes). |
| `clientMaxWindowBits` | 15 | LZ77 window of the client's compressor, 8 to 15. Only applied to clients offering `client_max_window_bits`. |
| `serverNoContextTakeover` | `false` | Reset the server's compression context after each message: lower ratio, but no compression stream per connection (see below). |
| `clientNoContextTakeover` | `false` | Ask the client to reset its context after each message: no decompression stream per connection (see below). |
| `minCompressSize` | 256 bytes | Smaller messages are sent uncompressed. |

The server accepts the first acceptable offer of the client, and each side compresses with the window negotiated for it. As RFC 7692 §7 requires, an offer is declined, the next one being considered, when it has a parameter that is unknown or repeated, or an invalid value: `server_no_context_takeover` or `client_no_context_takeover` with a value, `server_max_window_bits` without value, a window size outside 8 - 15 or with leading zeros. zlib cannot produce raw DEFLATE data with a 256-byte window: when 8 is negotiated, aeronet compresses with 9 bits, whose matches never refer more than 250 bytes back, so the peer decodes them with its 256-byte window. A client that does not offer `client_max_window_bits` keeps a 32 KiB window: RFC 7692 forbids limiting it. Messages are raw DEFLATE data, with no zlib header nor checksum and with the trailing `00 00 ff ff` removed (RFC 7692 §7.2.1), and interoperate with browsers and standard WebSocket libraries.

A direction negotiated with context takeover (the default) continues the same DEFLATE stream from message to message, so that a message can refer to the previous ones: its connection keeps a zlib stream for it, allocated by its first message (about 300 KB to compress, 40 KB to decompress). A direction negotiated without context takeover (`server_no_context_takeover` and `client_no_context_takeover`, requested by either side) starts each message afresh: its connections share a single stream per server thread, which uses no memory per connection and stays in the CPU caches. This is much faster for many connections exchanging small messages, the compression stream being reset for each one.

A peer may end a message with a final DEFLATE block (RFC 7692 §7.2.3.4), which ends its DEFLATE stream: the server then starts a new one for the next message, keeping the sliding window with context takeover so that this message can still refer to the previous ones. Data after the final block fails the connection with `InvalidPayloadData` (1007), like any message that fails to decompress, and so does truncated data: with the 4 trailing bytes appended, the data of a message must end on a block boundary (RFC 7692 §7.2.2), and a message cut in the middle of a block is rejected instead of being delivered in part. An empty payload with RSV1 is an empty message, which zlib otherwise compresses to the byte `0x00`. RSV1, which marks a compressed message, is only allowed on its first fragment: set on a continuation frame, it fails the connection with `ProtocolError` (1002), as on a control frame (RFC 7692 §6.1).

With a factory, the offer is negotiated against the `deflateConfig` of the handler it returns, not against the one of `WebSocketEndpoint::config`: a handler with `deflateConfig.enabled` set to `false` gets no compression, and the `101` response does not offer the extension, whatever the configuration of the endpoint (`WithConfigAndCallbacks()` and the other helpers give the same configuration to both). When the client negotiated compression for a handler created without it, the server enables it on that handler (`WebSocketHandler::enableCompression()`), keeps its callbacks, and gives it the streams shared by its server thread. A factory should leave this to the server: a handler built with `DeflateNegotiatedParams` keeps them whatever the client negotiated, and the constructor ignores them when `deflateConfig.enabled` is `false`.

Compression requires `AERONET_ENABLE_ZLIB`. Without it, `WebSocketConfig::deflateConfig`, `DeflateConfig`, `SharedDeflateStreams`, `WebSocketHandler::enableCompression()`, `hasCompression()` and the `DeflateNegotiatedParams` and `SharedDeflateStreams*` arguments of its constructor are not declared, each connection is 40 bytes smaller, and the server ignores the `permessage-deflate` offers of the clients: the handshake succeeds without the extension, and the messages are exchanged uncompressed ([DeflateOfferIsIgnoredWithoutZlib](../../tests/websocket-integration_test.cpp)). A frame with RSV1 then fails the connection with `ProtocolError` (1002).

## Closing connections

When the peer sends a Close frame, the server invokes `onClose()`, answers with its own Close frame, echoing the peer's status code and reason, then closes the TCP connection. Closing first leaves the `TIME_WAIT` state on the server rather than on the client, as RFC 6455 §7.1.1 recommends. Nothing the peer sends after its Close frame is processed, nor after a failure of the connection (RFC 6455 §7.1.7): no callback runs for it. A connection closed without closing handshake gets `onClose()` with `AbnormalClosure` (1006), the code that RFC 6455 §7.1.5 reports when no Close frame was received.

The server initiates the close itself when the peer violates the protocol:

| Close code | Sent when |
| --- | --- |
| `ProtocolError` (1002) | Malformed frame (RSV1 on a control or continuation frame for instance), unmasked client frame, unexpected or missing continuation frame, Close frame with a 1-byte payload or a status code that may not be sent (see below). |
| `InvalidPayloadData` (1007) | Text message (or fragment of one) or Close frame reason that is not valid UTF-8, or a compressed message that fails to decompress, truncated ones included. |
| `MessageTooBig` (1009) | Frame larger than `maxFrameSize`, or message larger than `maxMessageSize` (decompressed). |
| `InternalError` (1011) | A callback threw while the input was processed (see [Callbacks](#callbacks)). |

An invalid Close frame is not echoed, and `onError()` is invoked instead of `onClose()`.

An application closes a connection with `sendClose(code, reason)`. `websocket::CloseCode` lists the standard codes, from `Normal` (1000) to `TLSHandshake` (1015). A Close frame may carry the codes 1000 to 1003, 1007 to 1014 and 3000 to 4999 (RFC 6455 §7.4 and the IANA registry, `websocket::IsValidWireCloseCode()`). `sendClose()` with another code sends a Close frame without status code nor reason: `Reserved` (1004) and unassigned codes, and `NoStatusReceived` (1005), `AbnormalClosure` (1006) and `TLSHandshake` (1015), which are reserved for reporting. A reason longer than 123 bytes is truncated before the UTF-8 code point that does not fit.

After sending a Close frame, from `sendClose()` or after a protocol error, the server waits `closeTimeout` (5 seconds by default) for the peer's Close frame, then closes the connection. The Close frame answering the peer's has the same time to be written, for a peer that no longer reads (`CloseTimeoutBoundsTheAnswerToAPeerNotReadingIt`). A connection closed before the peer's Close frame, after a failure or a `closeTimeout`, lingers like an HTTP/1.1 one: the server shuts its side down and discards the input, so that the frames the peer still sends do not reset the connection before it reads the Close frame (`CloseFrameReachesAClientStillSending`).

A [drain](../guides/server-lifecycle.md#stopping) (`beginDrain()`, or a signal) closes every WebSocket connection with `GoingAway` (1001) at the next maintenance tick, instead of the abnormal closure (1006, seen by the client) of its deadline. Each connection is closed once its peer answered, or `closeTimeout` later: the drain then ends without waiting for its deadline.

## Idle connections

`HttpServerConfig::keepAliveTimeout` bounds the idleness between HTTP requests: it does not apply to an upgraded connection, which has its own `idleTimeout` (60 seconds by default). A connection on which nothing was received for `idleTimeout` is closed, without Close frame: the peer is most likely gone (a closed laptop, a lost network).

Browsers do not send pings on their own, and an application may legitimately exchange no message for minutes. With `autoPing` (the default), the server sends a Ping once the connection has been idle for half of `idleTimeout`. Browsers and WebSocket libraries answer it with a Pong, which restarts the idle period: live connections stay open, while dead ones are closed after `idleTimeout`. These Pings also keep the connection alive through proxies and NATs that drop idle connections (nginx closes a proxied connection idle for 60 seconds by default).

```cpp
#include <chrono>

websocket::WebSocketConfig config;
config.idleTimeout = std::chrono::minutes{5};  // close a connection that stays silent for 5 minutes
config.autoPing = false;                       // the application sends its own heartbeats

Router router;
router.setWebSocket("/feed", WebSocketEndpoint::WithConfigAndCallbacks(config, websocket::WebSocketCallbacks{}));
```

The timeouts are checked by the server's maintenance timer, so they are accurate to `HttpServerConfig::pollInterval`. Each connection has a single entry in the deadline queue that also drives the keep-alive timeout, updated only when its next check comes closer: a busy connection costs nothing per message.

## Limitations

- WebSocket runs over HTTP/1.1 only. WebSocket over HTTP/2 (RFC 8441, extended CONNECT) is not supported.
- Messages can only be sent from the event-loop thread of their connection, from a callback.
- Messages are delivered whole: there is no streaming API for large messages, which are buffered up to `maxMessageSize`.
- The client side is a separate object, [WebSocketClient](websocket-client.md).

## Tests

- Handshake (ignored in HTTP/1.0: `UpgradeIgnoredInHttp10`, `Upgrade` listing other protocols: `UpgradeListingOtherProtocols`), `426` to a `GET` without upgrade (`GetWithoutUpgradeIsAnsweredUpgradeRequired`, and `404` over HTTP/2: `WebSocketEndpointWithoutUpgrade` in [tests/http-protocol-parity_test.cpp](../../tests/http-protocol-parity_test.cpp)), middleware, origin checks, factory refusal, messaging, large echoes (also when the client does not read), compression interoperability and connections sharing the streams of a server thread, offers ignored without zlib (`DeflateOfferIsIgnoredWithoutZlib`), close handshake, idle and close timeouts, the lingering close after a failure (`CloseFrameReachesAClientStillSending`), drains (`WebSocketDrain`), the callbacks of an endpoint serving all its connections (`EveryConnectionOfACallbacksEndpointGetsTheCallbacks`), and connections ending without closing handshake (`ConnectionLostWithoutCloseFrameReportsAbnormalClosure`, `ThrowingOnCloseOfALostConnectionIsLogged`, `ServerStopReportsAbnormalClosure`), callbacks throwing (`ThrowingCallbackFailsItsConnectionWithInternalError`), the request metrics of an accepted upgrade (`AcceptedUpgradeIsRecordedInTheRequestMetrics`) against a real socket: [tests/websocket-integration_test.cpp](../../tests/websocket-integration_test.cpp).
- Compression following the handler of a factory, whatever the configuration of the endpoint, the subprotocol given to the factory, and no factory call for an invalid handshake (`AcceptWebSocketUpgrade_FactoryGetsRequestAndNegotiatedCompression`, `AcceptWebSocketUpgrade_FactoryGetsTheSelectedSubprotocol`, `AcceptWebSocketUpgrade_InvalidRequest` in [upgrade-handler_test.cpp](../../aeronet/websocket/test/upgrade-handler_test.cpp)), invalid endpoint configuration refused at registration (`SetWebSocketRejectsAnInvalidConfig` in [router_test.cpp](../../aeronet/http/test/router_test.cpp)).
- Endpoint helpers giving their callbacks to every connection: `EveryConnectionGetsTheCallbacks` in [websocket-endpoint_test.cpp](../../aeronet/websocket/test/websocket-endpoint_test.cpp), `AcceptWebSocketUpgrade_EveryConnectionGetsTheCallbacksOfTheEndpoint` in [upgrade-handler_test.cpp](../../aeronet/websocket/test/upgrade-handler_test.cpp).
- Frame parsing, masking, SIMD unmasking and masked copies of every size, Close frame payloads (codes that may be sent, reasons truncated on a code point boundary): [websocket-frame_test.cpp](../../aeronet/websocket/test/websocket-frame_test.cpp).
- Message reassembly, control frames, close handshake, validation of received Close frames (`WebSocketReceivedCloseTest`, `WebSocketInvalidCloseCodeTest`, `WebSocketValidCloseCodeTest`), split frames, payloads sent from the input or the compression buffer (`WebSocketInputPayloadTest`), masked messages and fragments of every size (`WebSocketMaskedPayloadTest`), UTF-8 validated fragment by fragment (`InvalidUtf8FailsWithItsFragment`, `CodePointsSplitBetweenFragments`), compressed messages beyond `maxMessageSize` (`CompressedMessageDecompressingBeyondMaxMessageSize`, `CompressedDataBeyondMaxMessageSizeFails`) or of that size and incompressible (`IncompressibleMessageOfMaxMessageSize`), messages that compression does not shrink, with and without context takeover (`WebSocketIncompressibleMessageTest`), frames announcing more than their message may hold failed at their header (`MessageTooLargeFailsAtTheFrameHeader`, `ContinuationBeyondTheRestOfItsMessageFailsAtItsHeader`, `CompressedFrameBeyondItsMessageFailsAtItsHeader`, `OutOfSequenceFrameTooLargeForItsMessageIsAProtocolError`), input ignored once the connection ended (`ClientSideIgnoresFramesAfterTheCloseFrame`, `FailedConnectionIgnoresTheRestOfTheInput`), `AbnormalClosure` reported once (`TransportClosingReportsAbnormalClosure`), callbacks throwing (`WebSocketInputProcessingExceptionTest`), buffers released after large messages, output buffers dropping their written bytes while output still waits, and halved by the smaller outputs after a large message (`WebSocketOutputBufferTest`), timeout computation (also of the answer to the peer's Close frame: `CloseTimeoutBoundsTheAnswerToTheCloseFrameOfThePeer`), the end of the input (`InputEndsWithTheCloseFrameOfThePeer`), input paused after a message (`PausedInputStopsAfterTheMessage`), the Going Away of a drain, and client masking keys (`ClientMaskingKeysAreRandom`): [websocket-handler_test.cpp](../../aeronet/websocket/test/websocket-handler_test.cpp).
- UTF-8 validation by each kernel (scalar, SSSE3, AVX2, NEON) and its variant unmasking the data in the same pass, against a reference validator, for every byte pair and every sample at every block offset, and the validation of fragments ending in the middle of a code point (`WebSocketUtf8Prefix`): [websocket-utf8_test.cpp](../../aeronet/websocket/test/websocket-utf8_test.cpp).
- Upgrade validation (every byte value at every position of `Sec-WebSocket-Key`, unsupported versions, declined permessage-deflate offers falling back to the next one) and subprotocol negotiation: [websocket-upgrade_test.cpp](../../aeronet/websocket/test/websocket-upgrade_test.cpp).
- permessage-deflate negotiation (offers declined for unknown, repeated or invalid parameters: `ParseDeflateOffer_InvalidOffersDeclined`) and interoperability, context takeover across messages, messages ending with a final block (`WebSocketCompressFinalBlock`), RSV1 on a continuation frame (`CompressedFragmentedMessageWithRsv1OnContinuation`), streams shared without context takeover (`WebSocketSharedDeflateStreamsTest`), truncated data (`DecompressTruncatedDataFails`) and empty payloads (`EmptyPayloadBetweenMessagesWithContextTakeover`): [websocket-deflate_test.cpp](../../aeronet/websocket/test/websocket-deflate_test.cpp) and [websocket-compress_test.cpp](../../aeronet/websocket/test/websocket-compress_test.cpp).
