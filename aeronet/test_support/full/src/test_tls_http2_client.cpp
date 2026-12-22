#include "aeronet/test_tls_http2_client.hpp"

#include <openssl/ssl.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/event.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-error-code-name.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/log.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/test_tls_client.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/toupperlower.hpp"

namespace aeronet::test {

namespace {
// The longest wait for the socket at once: processFrames() returns if the server sends nothing for that long.
constexpr std::chrono::milliseconds kMaxPollTime{100};
}  // namespace

std::string_view TlsHttp2Client::Response::header(std::string_view name) const noexcept {
  for (const auto& [hdrName, hdrValue] : headers) {
    if (CaseInsensitiveEqual(hdrName, name)) {
      return hdrValue;
    }
  }
  return {};
}

TlsHttp2Client::TlsHttp2Client(uint16_t port, Http2Config config, bool tcpNoDelay)
    : _port(port),
      _tlsClient(port,
                 TlsClient::Options{
                     .alpn = {"h2"},
                     .clientCertPem = {},
                     .clientKeyPem = {},
                     .trustedServerCertPem = {},
                     .serverName = {},
                 }),
      _http2Connection(std::make_unique<http2::Http2Connection>(config, false)),  // client side
      _connectionSink(*_http2Connection) {
  if (!_tlsClient.handshakeOk()) {
    log::error("TLS handshake failed for HTTP/2 client");
    return;
  }

  if (_tlsClient.negotiatedAlpn() != "h2") {
    log::error("ALPN negotiation failed: expected 'h2', got '{}'", _tlsClient.negotiatedAlpn());
    return;
  }

  // As most HTTP/2 clients: the preface, the acknowledgement of the SETTINGS and the requests are small writes, which
  // Nagle's algorithm would hold until the delayed acknowledgement of the previous one (about 40 ms on Linux).
  if (tcpNoDelay && !SetTcpNoDelay(_tlsClient.fd())) {
    log::error("setsockopt(TCP_NODELAY) failed for the HTTP/2 client");
  }

  // Set up callbacks for response handling
  _connectionSink.onHeadersDecodedFn = [this](uint32_t streamId, const SvToSvMap& headers, bool endStream) {
    auto& streamResp = _streamResponses[streamId];
    streamResp.headersReceived = true;

    for (const auto& [name, value] : headers) {
      if (name == ":status") {
        streamResp.response.statusCode = 0;
        for (char ch : value) {
          streamResp.response.statusCode = (streamResp.response.statusCode * 10) + (ch - '0');
        }
      } else {
        streamResp.response.headers.emplace_back(name, value);
      }
    }

    if (endStream) {
      streamResp.complete = true;
    }
  };

  _connectionSink.onDataFn = ([this](uint32_t streamId, std::span<const std::byte> data, bool endStream) {
    auto& streamResp = _streamResponses[streamId];
    streamResp.response.body.append(reinterpret_cast<const char*>(data.data()), data.size());
    if (endStream) {
      streamResp.complete = true;
    }
  });

  // A reset stream gets no (more) response: the one received so far is final, with a status code of 0 if it has none.
  _connectionSink.onStreamResetFn = ([this](uint32_t streamId, [[maybe_unused]] http2::ErrorCode errorCode) {
    _streamResponses[streamId].complete = true;
  });

  // Send client connection preface (magic string + SETTINGS)
  _http2Connection->sendClientPreface();
  if (!flushConnectionOutput()) {
    return;
  }

  // Process server's SETTINGS frame
  if (!processFrames(std::chrono::milliseconds{2000})) {
    return;
  }

  // Send SETTINGS ACK if needed
  if (!flushConnectionOutput()) {
    return;
  }

  _connected = _http2Connection->isOpen();
}

// Tests do not require graceful HTTP/2 session teardown. Avoiding any final
// GOAWAY write here prevents large-transfer teardown from re-entering the
// TLS write path after the test body has already completed.
TlsHttp2Client::~TlsHttp2Client() = default;

bool TlsHttp2Client::isConnected() const noexcept { return _connected; }

std::string_view TlsHttp2Client::negotiatedAlpn() const noexcept { return _tlsClient.negotiatedAlpn(); }

TlsHttp2Client::Response TlsHttp2Client::get(std::string_view path,
                                             const std::vector<std::pair<std::string, std::string>>& extraHeaders) {
  return request("GET", path, extraHeaders, {});
}

TlsHttp2Client::Response TlsHttp2Client::post(std::string_view path, std::string_view body,
                                              std::string_view contentType,
                                              const std::vector<std::pair<std::string, std::string>>& extraHeaders) {
  std::vector<std::pair<std::string, std::string>> headers = extraHeaders;
  headers.emplace_back(http::ContentType, std::string(contentType));
  return request("POST", path, headers, body);
}

uint32_t TlsHttp2Client::sendAsyncRequest(std::string_view method, std::string_view path,
                                          const std::vector<std::pair<std::string, std::string>>& headers,
                                          std::string_view body) {
  if (!_connected) {
    log::warn("HTTP/2 client not connected");
    return 0;
  }
  return sendRequest(method, path, headers, body);
}

uint32_t TlsHttp2Client::openRequestStream(std::string_view method, std::string_view path,
                                           const std::vector<std::pair<std::string, std::string>>& headers) {
  if (!_connected) {
    log::warn("HTTP/2 client not connected");
    return 0;
  }
  return sendRequestHeaders(method, path, headers, false);
}

std::optional<TlsHttp2Client::Response> TlsHttp2Client::waitAndGetResponse(uint32_t streamId,
                                                                           std::chrono::milliseconds timeout) {
  if (!waitForResponse(streamId, timeout)) {
    log::error("Timeout waiting for response on stream {}", streamId);
    return std::nullopt;
  }

  auto iter = _streamResponses.find(streamId);
  if (iter == _streamResponses.end()) {
    return std::nullopt;
  }

  // Copy or move the response. Since it might be multiple streams, we copy for safety or just return a copy.
  return iter->second.response;
}

std::optional<TlsHttp2Client::Response> TlsHttp2Client::waitForResponseHeaders(uint32_t streamId,
                                                                               std::chrono::milliseconds timeout) {
  if (!waitForResponse(streamId, timeout, false)) {
    return std::nullopt;
  }
  return _streamResponses.find(streamId)->second.response;
}

TlsHttp2Client::Response TlsHttp2Client::request(std::string_view method, std::string_view path,
                                                 const std::vector<std::pair<std::string, std::string>>& headers,
                                                 std::string_view body) {
  if (!_connected) {
    log::warn("HTTP/2 client not connected");
    return Response{};
  }

  uint32_t streamId = sendRequest(method, path, headers, body);
  if (streamId == 0) {
    log::error("HTTP/2 failed to send request");
    return Response{};
  }

  if (!waitForResponse(streamId, std::chrono::milliseconds{5000})) {
    log::error("Timeout waiting for response on stream {}", streamId);
    return Response{};
  }

  auto iter = _streamResponses.find(streamId);
  if (iter == _streamResponses.end()) {
    return Response{};
  }

  return std::move(iter->second.response);
}

bool TlsHttp2Client::writeAll(std::span<const std::byte> data) {
  bool ok = _tlsClient.writeAll(std::string_view(reinterpret_cast<const char*>(data.data()), data.size()));
  // Reclaim any bytes that TlsClient::writeAll SSL_read'd while waiting for
  // POLLOUT (TCP deadlock prevention) and queue them for HTTP/2 processing.
  auto& drained = _tlsClient.drainedDuringWrite();
  queueInput(drained);
  drained.clear();
  return ok;
}

bool TlsHttp2Client::flushConnectionOutput() {
  while (_http2Connection->hasPendingOutput()) {
    const auto output = _http2Connection->getPendingOutput();
    assert(!output.empty());
    if (!writeAll(output)) {
      return false;
    }
    _http2Connection->onOutputWritten(output.size());
  }
  return true;
}

void TlsHttp2Client::queueInput(std::string_view data) {
  const auto bytes = std::as_bytes(std::span<const char>(data));
  _pendingInput.insert(_pendingInput.end(), bytes.begin(), bytes.end());
}

void TlsHttp2Client::receiveFrames(std::chrono::steady_clock::time_point deadline) {
  // The socket does not tell about the bytes that OpenSSL already took from it.
  if (::SSL_pending(_tlsClient.sslHandle()) == 0) {
    const auto timeLeft = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (PollSocket(_tlsClient.fd(), EventIn, std::clamp(timeLeft, std::chrono::milliseconds{0}, kMaxPollTime)) == 0) {
      return;
    }
  }
  char buffer[16384]{};
  queueInput(_tlsClient.readSome(buffer));
  processPendingInput();
}

template <class Done>
bool TlsHttp2Client::pumpFramesUntil(std::chrono::steady_clock::time_point deadline, Done done) {
  // The frames received by writeAll(). Only the beginning of a frame can then be left, waiting for the socket.
  processPendingInput();
  while (!done()) {
    const bool lastRead = std::chrono::steady_clock::now() >= deadline;
    receiveFrames(deadline);
    if (lastRead) {
      return done();
    }
  }
  return true;
}

bool TlsHttp2Client::processFrames(std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  receiveFrames(deadline);  // at least once: the connection may be open already
  return pumpFramesUntil(deadline, [this] { return _http2Connection->state() == http2::ConnectionState::Open; });
}

bool TlsHttp2Client::waitForResponse(uint32_t streamId, std::chrono::milliseconds timeout, bool waitForComplete) {
  return pumpFramesUntil(std::chrono::steady_clock::now() + timeout, [this, streamId, waitForComplete] {
    const auto iter = _streamResponses.find(streamId);
    return iter != _streamResponses.end() && (waitForComplete ? iter->second.complete : iter->second.headersReceived);
  });
}

uint32_t TlsHttp2Client::sendRequest(std::string_view method, std::string_view path,
                                     const std::vector<std::pair<std::string, std::string>>& headers,
                                     std::string_view body) {
  const uint32_t streamId = sendRequestHeaders(method, path, headers, body.empty());
  if (streamId == 0 || body.empty()) {
    return streamId;
  }

  // Send DATA frame
  std::span<const std::byte> bodyData(reinterpret_cast<const std::byte*>(body.data()), body.size());
  const auto err = _http2Connection->sendData(streamId, bodyData, true);
  if (err != http2::ErrorCode::NoError) {
    log::error("Failed to send DATA: {}", http2::ErrorCodeName(err));
    return 0;
  }

  if (!flushConnectionOutput()) {
    return 0;
  }

  return streamId;
}

uint32_t TlsHttp2Client::sendRequestHeaders(std::string_view method, std::string_view path,
                                            const std::vector<std::pair<std::string, std::string>>& headers,
                                            bool endStream) {
  uint32_t streamId = _nextStreamId;
  _nextStreamId += 2;  // Client streams are odd-numbered

  // Send HEADERS frame
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", method));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", std::string("localhost:") + std::to_string(_port)));
  hdrs.append(MakeHttp1HeaderLine(":path", path));

  for (const auto& [name, value] : headers) {
    std::string lname = name;
    std::ranges::transform(lname, lname.begin(), [](char ch) { return tolower(ch); });
    hdrs.append(MakeHttp1HeaderLine(lname, value));
  }
  const auto err = _http2Connection->sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs), endStream);

  if (err != http2::ErrorCode::NoError) {
    log::error("Failed to send HEADERS: {}", http2::ErrorCodeName(err));
    return 0;
  }

  // Send pending output
  if (!flushConnectionOutput()) {
    return 0;
  }

  // Initialize response tracking
  _streamResponses[streamId] = StreamResponse{};

  return streamId;
}

uint32_t TlsHttp2Client::connect(std::string_view authority,
                                 const std::vector<std::pair<std::string, std::string>>& headers) {
  const uint32_t streamId = sendConnect(authority, headers);
  if (streamId == 0) {
    return 0;
  }

  // Wait for 200 OK response
  if (!waitForResponse(streamId, std::chrono::milliseconds{5000}, false)) {
    log::error("Timeout waiting for CONNECT response on stream {}", streamId);
    return 0;
  }

  auto iter = _streamResponses.find(streamId);
  if (iter == _streamResponses.end() || iter->second.response.statusCode != 200) {
    log::error("CONNECT failed with status {}", iter != _streamResponses.end() ? iter->second.response.statusCode : 0);
    return 0;
  }

  return streamId;
}

uint32_t TlsHttp2Client::sendConnect(std::string_view authority,
                                     const std::vector<std::pair<std::string, std::string>>& headers, bool endStream) {
  if (!_connected) {
    log::warn("HTTP/2 client not connected");
    return 0;
  }

  uint32_t streamId = _nextStreamId;
  _nextStreamId += 2;

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  hdrs.append(MakeHttp1HeaderLine(":authority", authority));

  for (const auto& [name, value] : headers) {
    std::string lname = name;
    std::ranges::transform(lname, lname.begin(), [](char ch) { return tolower(ch); });
    hdrs.append(MakeHttp1HeaderLine(lname, value));
  }

  auto err = _http2Connection->sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs), endStream);
  if (err != http2::ErrorCode::NoError) {
    log::error("Failed to send CONNECT HEADERS: {}", http2::ErrorCodeName(err));
    return 0;
  }

  if (!flushConnectionOutput()) {
    return 0;
  }

  _streamResponses[streamId] = StreamResponse{};
  return streamId;
}

void TlsHttp2Client::processPendingInput() {
  for (;;) {
    std::span<const std::byte> inputData(_pendingInput.data() + _pendingOffset, _pendingInput.size() - _pendingOffset);
    if (inputData.empty()) {
      break;
    }

    auto result = _http2Connection->processInput(inputData);

    if (result.bytesConsumed > 0) {
      _pendingOffset += result.bytesConsumed;
      if (_pendingOffset == _pendingInput.size()) {
        _pendingInput.clear();
        _pendingOffset = 0;
      } else if (_pendingOffset > (64UL * 1024UL)) {
        _pendingInput.erase(_pendingInput.begin(), _pendingInput.begin() + static_cast<std::ptrdiff_t>(_pendingOffset));
        _pendingOffset = 0;
      }
    }

    if (!flushConnectionOutput()) {
      return;
    }

    if (result.action == http2::Http2Connection::ProcessResult::Action::Error ||
        result.action == http2::Http2Connection::ProcessResult::Action::Closed ||
        result.action == http2::Http2Connection::ProcessResult::Action::GoAway) {
      return;
    }

    if (result.bytesConsumed == 0) {
      break;
    }
  }
}

bool TlsHttp2Client::resetStream(uint32_t streamId) {
  if (!_connected) {
    return false;
  }
  _http2Connection->sendRstStream(streamId, http2::ErrorCode::Cancel);
  return flushConnectionOutput();
}

bool TlsHttp2Client::sendTunnelData(uint32_t streamId, std::span<const std::byte> data, bool endStream) {
  if (!_connected) {
    return false;
  }

  auto err = _http2Connection->sendData(streamId, data, endStream);
  if (err != http2::ErrorCode::NoError) {
    log::error("Failed to send tunnel DATA: {}", http2::ErrorCodeName(err));
    return false;
  }

  if (!flushConnectionOutput()) {
    return false;
  }

  // Process any data that TlsClient::writeAll drained from the socket while
  // waiting for POLLOUT (TCP deadlock prevention).  Doing this here ensures
  // that WINDOW_UPDATE frames sent by the remote end are consumed immediately,
  // which keeps H2 flow-control windows open and prevents a secondary deadlock.
  if (_pendingInput.size() > _pendingOffset) {
    processPendingInput();
  }

  return true;
}

void TlsHttp2Client::receiveTunnelData(RawChars& out, uint32_t streamId, std::chrono::milliseconds timeout) {
  pumpFramesUntil(std::chrono::steady_clock::now() + timeout, [this, streamId] {
    const auto iter = _streamResponses.find(streamId);
    return iter != _streamResponses.end() && (iter->second.complete || !iter->second.response.body.empty());
  });
  const auto iter = _streamResponses.find(streamId);
  if (iter != _streamResponses.end()) {
    std::string& body = iter->second.response.body;
    out.append(body);
    body.clear();
  }
}

}  // namespace aeronet::test
