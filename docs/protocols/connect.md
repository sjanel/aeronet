# CONNECT tunneling

The `CONNECT` method ([RFC 9110 §9.3.6](https://www.rfc-editor.org/rfc/rfc9110#section-9.3.6)) asks the server to open a TCP connection to another host and relay bytes in both directions. It is how a client reaches an HTTPS origin through a forward proxy. aeronet supports it over HTTP/1.1, where the tunnel takes over the whole connection, and over HTTP/2, where each tunnel is one stream.

CONNECT is **disabled by default**. A server that relays connections to arbitrary hosts is an open proxy, so the allowed targets must be listed explicitly.

## Enable CONNECT

`HttpServerConfig::withConnectAllowlist()` sets the hosts a client may connect to:

```cpp
HttpServerConfig config;
config.withPort(3128).withConnectAllowlist({"api.internal.example", "10.0.0.12"});
```

| Allowlist | Effect |
| --- | --- |
| Empty (default) | CONNECT is refused with `403 Forbidden`. |
| Host names or IP addresses | The target host must match an entry exactly, case-insensitively. A listed host can be reached on any port. List IPv6 addresses without brackets (`::1`). |
| `"*"` | Every host and port is allowed. |

The allowlist is also available in JSON and YAML configuration files as `connectAllowlist`.

!!! danger
    `"*"` lets clients reach loopback, private network, link-local, and cloud metadata addresses (such as `169.254.169.254`) from the server's network position. Use it only when unrestricted proxying is intended and access to the listener is controlled by other means.

## HTTP/1.1 tunnels

The request target of a CONNECT request is in authority form, `host:port`, with an IPv6 address enclosed in brackets (`[2001:db8::7]:443`):

```http
CONNECT api.internal.example:443 HTTP/1.1
Host: api.internal.example:443
```

The server then:

1. validates the target: the host must be a name or an IPv4 address (an RFC 3986 reg-name, see [Host header field](../guides/requests.md#host-header-field)), or an IPv6 address in brackets, and the port must be numeric, between 1 and 65535 (RFC 3986 `port = *DIGIT`). An invalid host (`evil.example/x`), a missing port, a service name such as `host:https`, or an out-of-range value is answered `400 Bad Request`, before any name resolution;
2. checks the allowlist, and answers `403 Forbidden` for a target that is not allowed;
3. resolves the host name, see [Name resolution](#name-resolution), and starts a non-blocking TCP connection. A resolution failure, or a connection that fails, is answered `502 Bad Gateway`;
4. once the connection to the target is established, answers `200 OK` and relays bytes between the client and the target until either side closes. As required for a successful CONNECT response (RFC 9110 §9.3.6), the `200` has neither content nor `Content-Length`: the tunneled bytes directly follow its head.

Until the request is answered, the server reads nothing more from the client connection, and does not watch its input either. The connection to the target is bounded by the connect timeout of the operating system (about two minutes on Linux, see `net.ipv4.tcp_syn_retries`), not by `keepAliveTimeout`. A client closing its connection meanwhile closes the connection to the target too. A client that sent tunnel bytes before closing is the exception: as RFC 9110 §9.3.6 asks for the data of a closed side, they are forwarded once the tunnel is established, the end of its input then half-closing the connection to the target. A refused request (`502`, `504`) closes its connection once its response is written, `keepAliveTimeout` bounding the wait for a client that stops reading, as for any response.

From that point, the connection no longer carries HTTP: the server forwards bytes without parsing them. Bytes the client sends right after the CONNECT head, even in the same packet, before the `200` response, or while it is being written, are forwarded too. The bytes of the target follow the responses to the requests pipelined before the CONNECT request, and its `200`: they are read once these are written. Each side keeps its own buffer for the bytes forwarded to it, separate from HTTP response buffering. When one side ends its input, the server half-closes the other side, which may still send (`TargetEndingItsSideHalfClosesTheClient`). Once both sides ended, the server closes the tunnel, after it wrote their last bytes, even to a slow client (`EndingOnBothSidesWritesTheLastBytesOfTheTarget`). When one side fails, the server closes the other side. A client that closes its connection only ends its input for the server, which learns that it left with the next bytes of the target (`FailureOfTheEndedSideClosesTheTunnel`), and so does a target. The bytes that a side sent before it closed are still written to the other side first (`FailureOfTheEndedSideWritesItsLastBytes`), as RFC 9110 §9.3.6 asks. Tunnels are not subject to the keep-alive idle timeout, but the last bytes of a tunnel that is over are: `keepAliveTimeout` bounds the wait for a side that stops reading them, as for any response (`LastBytesNotReadAreDroppedAfterKeepAliveTimeout`).

### Backpressure

A tunnel never buffers more than it can write. When one side reads more slowly than the other sends (a client that stops reading a download, or a target slower than an upload), the bytes waiting for that side are bounded by `maxOutboundBufferBytes` (4 MiB by default): once they reach it, the server stops reading the sending side, until the slow side has received them. The bytes then wait in the kernel socket buffers, and TCP flow control slows the sender down. Below that bound, the server relays a burst whole: it reads at most `maxOutboundBufferBytes` at a time, forwards them, and reads again until the socket is empty or the read budget of the event (`maxPerEventReadBytes`) is spent. Over HTTP/2, the same applies in both directions, see [CONNECT over HTTP/2](#connect-over-http2).

## Name resolution

Resolving a host name with `getaddrinfo` can take seconds when the DNS server is slow or unreachable, and it cannot be interrupted. It thus never runs on the event-loop thread: each server thread resolves CONNECT targets on background threads, started on demand (at most 4 resolve concurrently, the next ones wait), while the event loop keeps serving its other connections.

- An IP address (`10.0.0.12`, `[::1]`) needs no resolution: the server connects to it right away.
- While the host name of an HTTP/1.1 CONNECT request is resolved, the server reads nothing more from its connection: the request is answered (`200` or `502`) once `getaddrinfo` returns and the connection to the target completes. The bytes the client sent meanwhile are forwarded once the tunnel is established.
- Over HTTP/2, the stream waits for the resolution the same way, and the DATA frames received meanwhile are forwarded once the tunnel is established. The server grants no flow-control credit to the stream until then, so they are bounded by its initial window (`http2.initialWindowSize`, 1 MiB by default). A value below 65,535 bytes only applies once the client has acknowledged the `SETTINGS` of the server: the bound is 65,535 bytes until then. The other streams of the connection are not delayed.
- The wait is bounded by `keepAliveTimeout` (5 s by default): a request whose target is not resolved by then is answered `504 Gateway Timeout`, and its resolution is dropped (a resolution already running completes on its thread, and its result is ignored). The time spent by a synchronous handler before the server processes the request does not count.
- At most 256 CONNECT requests per server thread wait for their resolution. The next ones are answered `503 Service Unavailable` right away, until some resolutions complete or time out, so that a slow or unreachable DNS server cannot make clients hold connections indefinitely.
- When the client closes its connection, or resets the stream, before the resolution completes, its result is discarded, and the request no longer takes one of the 256 places. Stopping the server does not wait for resolutions in progress either.

The resolver of the operating system applies its own timeouts and retries (`options timeout` and `attempts` in `/etc/resolv.conf` on Linux), and its own cache, if any.

## CONNECT over HTTP/2

Over HTTP/2 ([RFC 9113 §8.5](https://www.rfc-editor.org/rfc/rfc9113#section-8.5)), a tunnel occupies a single stream, so several tunnels and ordinary requests can share one connection.

- The request carries `:method CONNECT` and `:authority host:port`, and neither `:scheme` nor `:path`. The host must be valid and the port numeric and in range (`400` otherwise), and the allowlist applies (`403`). Host names are [resolved in the background](#name-resolution), and a target that cannot be resolved or reached is answered `502`. These answers end the stream: a client that has not ended its side is then sent `RST_STREAM` `NO_ERROR`, and the tunnel bytes it sent meanwhile are discarded.
- A CONNECT request has no trailers: a header block on its stream, while its target is resolved or on its established tunnel, resets the stream with `PROTOCOL_ERROR`.
- Once the connection to the target is established, the server answers `200` without ending the stream, as over HTTP/1.1: a target refusing the connection is answered `502`. Until then, the stream waits as for a [resolution](#name-resolution): the DATA frames it receives are forwarded once the tunnel is established, within the credit the client has left. DATA frames on the stream then carry the tunneled bytes in both directions.
- Flow control applies to the tunneled bytes. Toward the target, the server stops granting credit to the stream (`WINDOW_UPDATE`) while bytes wait for the target to be writable: what it holds for a slow target is bounded by the stream window. Toward the client, it sends within the windows granted by the client (`WINDOW_UPDATE`, or a larger `SETTINGS_INITIAL_WINDOW_SIZE`: `InitialWindowSizeIncreaseResumesTheTunnel`), and stops reading the target while the output of the connection reaches `maxOutboundBufferBytes`, in case the client grants credit without reading.
- `END_STREAM` is the TCP FIN, in both directions. From the client, it half-closes the connection to the target, whose bytes are still relayed. It ends its last DATA frame, or the `HEADERS` of the request for a client with nothing to send (`ConnectEndingTheStreamHalfClosesTheTarget`), and is forwarded once the tunnel is established. The end of the input of the target, once its bytes are relayed, ends the stream, and the client may still send until it ends its side too (`TargetEndingItsSideStillReceivesTheClient`).
- The tunnel ends once both sides ended, whichever first: the connection to the target closes once the last bytes of the client, and the end of its input, are written to it (`TunnelEndingOnBothSidesWritesTheLastBytesOfTheClient`). An HTTP/2 connection that sent or received a `GOAWAY` waits for these writes before closing.
- A failure of the connection to the target (a TCP reset, a failed read or write) resets the stream with `CONNECT_ERROR` (`TargetResetResetsTheStreamWithConnectError`), after the last bytes of a target that had ended its side, and its `END_STREAM`, once the client grants credit for them (`FailureOfTheEndedTargetRelaysItsLastBytes`). Conversely, `RST_STREAM` from the client resets the connection to the target (TCP RST), so that it does not take the bytes it received for the whole of them (`StreamResetResetsTheTarget`), and so does the closing of the HTTP/2 connection for all its tunnels, when its [lingering close](../guides/server-lifecycle.md#lingering-close) starts (`LingeringCloseClosesTheTunnelsOfTheConnection`), or at once when the connection fails, on an error of its client or a timer, its `GOAWAY` being its last frame: no byte of a target is relayed behind it (`ConnectionTimeoutResetsTheTargetsOfItsTunnels`, and `ConnectionErrorFailsTheTunnels` in [http2-protocol-handler_test.cpp](../../aeronet/server/test/http2-protocol-handler_test.cpp)). A connection to the target that cannot be reset (`setsockopt(SO_LINGER)` failing) is closed all the same, with a FIN (`TargetThatCannotBeResetIsClosed`). A stream reset before its tunnel is established forgets the resolution of its target, or closes the connection to it in progress.

Extended CONNECT (RFC 8441, the `:protocol` pseudo-header used for WebSocket over HTTP/2) is not supported.

## Limitations

- The allowlist matches hosts, not ports. Restrict ports with a firewall when needed.
- The server does not authenticate CONNECT requests (no `Proxy-Authorization` support), and HTTP/1.1 CONNECT requests are handled before request middleware runs. Restrict who can reach a listener that allows CONNECT.

## Tests

- HTTP/1.1 tunnels, target validation, allowlist, background resolution and its limits (`504`, `503`), DNS failure, backpressure in both directions, and cleanup: [tests/http-connect_test.cpp](../../tests/http-connect_test.cpp), also run on macOS (kqueue). Half-closed tunnels, on every platform: [tests/http-connect-half-close_test.cpp](../../tests/http-connect-half-close_test.cpp). The resolution behind a slow handler: `SlowSynchronousHandlerDoesNotShortenTheResolution` (same name in the HTTP/2 tests). The `200` answered once the connection to the target succeeds: `ConnectResponseWaitsForTheConnectionToTheTarget`, `RefusingTargetIsOnlyAnswered502`, `TargetReadableBeforeItsConnectionCompletesIsNotReadUntilThen`, `ClientClosingWhileItsTargetConnectsCancelsTheTunnel`, `ClientClosingWithItsRequestToAConnectingTargetIsClosedRightAway` and `ClientHalfClosingWhileItsTargetIsResolvedAndRefused`. The requests pipelined before the CONNECT request: `RefusedTunnelIsClosedAfterKeepAliveTimeout` and `TargetBytesFollowTheResponsesBeforeTheTunnel`. A burst above `maxOutboundBufferBytes`: `BurstAboveTheOutboundLimitIsRelayedWhole`.
- HTTP/2 tunnels, flow control and backpressure, resolution limits: [tests/http2-connect_test.cpp](../../tests/http2-connect_test.cpp), with the `200` answered once the connection to the target succeeds (`ConnectResponseWaitsForTheConnectionToTheTarget`, `RefusingTargetIsAnswered502`, `ConnectionInProgressClosesWithItsStreamOrItsClient`) and the streams reset while their target is resolved (`StreamsResetWhileTheirTargetIsResolvedFreeTheirPlace`). A relay during which a response of another stream completes, as the output is written, staying within the credit of its stream: `TunnelRelayFollowsItsStreamMovedByTheEndOfAnotherResponse` in [tests/http2-core_test.cpp](../../tests/http2-core_test.cpp) (Linux). Refused tunnels, header blocks on a CONNECT stream (`HeaderBlockOnAConnectStreamIsMalformed`), a CONNECT ending its stream (`ConnectEndingTheStreamHalfClosesTheUpstream`), the end of a target (`ConnectTunnelEndedByUpstreamStillReceivesTheClient`, `ConnectTunnelUpstreamOutlivesItsStreamUntilItCloses`) and its failure (`ConnectTunnelUpstreamFailureResetsTheStreamWithConnectError`), tunnels resumed by a larger initial window (`InitialWindowSizeIncreaseNotifiesEachTunnel`), streams waiting for their resolution or for a slow target: [http2-protocol-handler-connect_test.cpp](../../aeronet/server/test/http2-protocol-handler-connect_test.cpp). Stream window hold, and the credit of a larger initial window (`SettingsInitialWindowSizeIncreaseIsNotifiedAsCreditForEveryStream`): [http2-connection_test.cpp](../../aeronet/http2/test/http2-connection_test.cpp).
- Target parsing: [connect-target_test.cpp](../../aeronet/objects/test/connect-target_test.cpp). Background resolution: [host-resolver_test.cpp](../../aeronet/sys/test/host-resolver_test.cpp).
