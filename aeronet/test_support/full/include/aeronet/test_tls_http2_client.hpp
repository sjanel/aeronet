#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-test-helpers.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/test_tls_client.hpp"

namespace aeronet::test {

/// Lightweight HTTP/2 over TLS client for end-to-end testing.
///
/// Features:
///  * Automatic TLS connection with ALPN "h2"
///  * HTTP/2 connection preface and SETTINGS exchange
///  * Simple request/response helpers
///  * Support for multiple concurrent streams
///
/// Usage:
///   TlsHttp2Client client(server.port());
///   ASSERT_TRUE(client.isConnected());
///   auto response = client.get("/hello");
///   EXPECT_EQ(response.statusCode, 200);
///
/// Not intended for production usage; simplified for testing.
class TlsHttp2Client {
 public:
  /// HTTP/2 response for test assertions.
  struct Response {
    int statusCode{0};
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    /// Find a header value by name (case-insensitive).
    [[nodiscard]] std::string_view header(std::string_view name) const noexcept;
  };

  /// Constructor - connects to server and completes HTTP/2 handshake.
  /// @param port Server port
  /// @param config Optional HTTP/2 configuration
  /// @param tcpNoDelay Keep the TCP_NODELAY of the connection, as HTTP/2 clients usually do. Without it, the small
  ///        writes of the client wait for the delayed acknowledgement of the server (about 40 ms each on Linux).
  explicit TlsHttp2Client(uint16_t port, Http2Config config = {}, bool tcpNoDelay = true);

  TlsHttp2Client(const TlsHttp2Client&) = delete;
  TlsHttp2Client(TlsHttp2Client&&) noexcept = delete;
  TlsHttp2Client& operator=(const TlsHttp2Client&) = delete;
  TlsHttp2Client& operator=(TlsHttp2Client&&) noexcept = delete;

  ~TlsHttp2Client();

  /// Check if HTTP/2 connection is established.
  [[nodiscard]] bool isConnected() const noexcept;

  /// Get the negotiated ALPN protocol (should be "h2").
  [[nodiscard]] std::string_view negotiatedAlpn() const noexcept;

  /// Perform a simple GET request.
  /// @param path Request path (e.g., "/hello")
  /// @param extraHeaders Additional headers to send
  /// @return Response with status code, headers, and body
  Response get(std::string_view path, const std::vector<std::pair<std::string, std::string>>& extraHeaders = {});

  /// Perform a POST request with body.
  /// @param path Request path
  /// @param body Request body
  /// @param contentType Content-Type header value
  /// @param extraHeaders Additional headers
  /// @return Response with status code, headers, and body
  Response post(std::string_view path, std::string_view body, std::string_view contentType = "application/octet-stream",
                const std::vector<std::pair<std::string, std::string>>& extraHeaders = {});

  /// Send a custom request.
  /// @param method HTTP method (GET, POST, etc.)
  /// @param path Request path
  /// @param headers Request headers (pseudo-headers :method, :path, :scheme, :authority are added automatically)
  /// @param body Optional request body
  /// @return Response with status code, headers, and body
  Response request(std::string_view method, std::string_view path,
                   const std::vector<std::pair<std::string, std::string>>& headers = {}, std::string_view body = {});

  /// Perform a CONNECT request to establish a tunnel.
  /// @param authority Target host:port
  /// @param headers Additional headers
  /// @return Stream ID of the established tunnel, or 0 on failure
  uint32_t connect(std::string_view authority, const std::vector<std::pair<std::string, std::string>>& headers = {});

  /// Send a CONNECT request without waiting for its response (see waitAndGetResponse()).
  /// @param endStream Whether its HEADERS end the stream: the client has nothing to send in the tunnel
  /// @return Stream ID, or 0 on failure
  uint32_t sendConnect(std::string_view authority, const std::vector<std::pair<std::string, std::string>>& headers = {},
                       bool endStream = false);

  /// Send data on an open stream: an established tunnel, or a request opened by openRequestStream().
  /// @param streamId Stream ID returned by connect() or openRequestStream()
  /// @param data Data to send
  /// @param endStream Whether this is the last data frame
  /// @return True if successful
  bool sendTunnelData(uint32_t streamId, std::span<const std::byte> data, bool endStream = false);

  /// Reset a stream with RST_STREAM CANCEL.
  /// @return True if successful
  bool resetStream(uint32_t streamId);

  /// Wait for data on a tunnel stream, or for its end. The data already received is taken even with a zero timeout.
  /// @param streamId Stream ID
  /// @param out Output buffer to fill with received data
  /// @param timeout Maximum time to wait
  void receiveTunnelData(RawChars& out, uint32_t streamId,
                         std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

  /// Get the underlying HTTP/2 connection for advanced testing.
  [[nodiscard]] http2::Http2Connection& connection() noexcept { return *_http2Connection; }
  [[nodiscard]] const http2::Http2Connection& connection() const noexcept { return *_http2Connection; }

  /// Get the underlying socket file descriptor.
  [[nodiscard]] int fd() const noexcept { return _tlsClient.fd(); }

  /// Build and send a request on a new stream asynchronously, returning the stream ID.
  uint32_t sendAsyncRequest(std::string_view method, std::string_view path,
                            const std::vector<std::pair<std::string, std::string>>& headers = {},
                            std::string_view body = {});

  /// Send the HEADERS of a request on a new stream without ending it: the stream stays open until its body is sent with
  /// sendTunnelData(), whose call with endStream ends it (see waitAndGetResponse()).
  /// @return Stream ID, or 0 on failure
  uint32_t openRequestStream(std::string_view method, std::string_view path,
                             const std::vector<std::pair<std::string, std::string>>& headers = {});

  /// Wait for a response on a specific stream.
  std::optional<Response> waitAndGetResponse(uint32_t streamId,
                                             std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

  /// Wait for the headers of the response on a stream, not for its end (a CONNECT response opening a tunnel does not
  /// end its stream).
  std::optional<Response> waitForResponseHeaders(uint32_t streamId,
                                                 std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

  /// Write data to TLS connection, as is: also frames that the HTTP/2 connection does not send, a second SETTINGS
  /// frame for instance.
  bool writeAll(std::span<const std::byte> data);

 private:
  /// Write and consume every queued HTTP/2 output fragment.
  bool flushConnectionOutput();

 public:
  /// Read and process the next HTTP/2 frames, waiting for them for 100 ms at most once the connection is open.
  /// @param timeout Maximum time to wait
  /// @return Whether the connection is open
  bool processFrames(std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

 private:
  /// Wait for a specific stream to receive a complete response.
  bool waitForResponse(uint32_t streamId, std::chrono::milliseconds timeout = std::chrono::milliseconds{5000},
                       bool waitForComplete = true);

  /// Build and send a request on a new stream.
  uint32_t sendRequest(std::string_view method, std::string_view path,
                       const std::vector<std::pair<std::string, std::string>>& headers, std::string_view body);

  /// Send the HEADERS of a request on a new stream.
  uint32_t sendRequestHeaders(std::string_view method, std::string_view path,
                              const std::vector<std::pair<std::string, std::string>>& headers, bool endStream);

  /// Queue bytes received from the server, for processPendingInput().
  void queueInput(std::string_view data);

  /// Read once from the server and process the frames received, waiting for them until 'deadline' or 100 ms at most.
  void receiveFrames(std::chrono::steady_clock::time_point deadline);

  /// Read and process frames until 'done()' is true. After 'deadline', only what the server already sent is read, once.
  /// @return The last value of 'done()'
  template <class Done>
  bool pumpFramesUntil(std::chrono::steady_clock::time_point deadline, Done done);

  /// Process all data currently in _pendingInput through the HTTP/2 layer,
  /// sending any resulting output frames (SETTINGS ACK, WINDOW_UPDATE, etc.).
  void processPendingInput();

  /// Per-stream response data accumulator.
  struct StreamResponse {
    Response response;
    bool headersReceived{false};
    bool complete{false};
  };

  uint16_t _port;
  TlsClient _tlsClient;
  std::unique_ptr<http2::Http2Connection> _http2Connection;
  http2::RecordingEventSink _connectionSink;
  bool _connected{false};
  uint32_t _nextStreamId{1};  // Client streams are odd-numbered

  std::vector<std::byte> _pendingInput;
  std::size_t _pendingOffset{0};

  // Responses indexed by stream ID
  std::map<uint32_t, StreamResponse> _streamResponses;
};

}  // namespace aeronet::test
