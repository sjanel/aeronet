#include "aeronet/upgrade-handler.hpp"

#include <gtest/gtest.h>

#include <cctype>
#include <cstring>
#include <string_view>
#include <utility>

#include "aeronet/http-constants.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-chars.hpp"

#ifdef AERONET_ENABLE_WEBSOCKET
#include <algorithm>
#include <cstddef>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>

#include "aeronet/concatenated-strings.hpp"
#include "aeronet/http-request-view-test-access.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/websocket-config.hpp"
#include "aeronet/websocket-constants.hpp"
#include "aeronet/websocket-endpoint.hpp"
#include "aeronet/websocket-frame.hpp"
#include "aeronet/websocket-handler.hpp"
#include "aeronet/websocket-upgrade.hpp"
#endif

#ifdef AERONET_ENABLE_ZLIB
#include "aeronet/websocket-deflate.hpp"
#endif

namespace aeronet {
namespace {

#ifdef AERONET_ENABLE_WEBSOCKET
// Expected Sec-WebSocket-Accept for the above key (computed per RFC 6455)
constexpr std::string_view kExpectedWebSocketAccept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";
#endif

}  // namespace

// Test harness for parsing HTTP requests (outside anonymous namespace for friend access)
class UpgradeHandlerHarness : public ::testing::Test {
 protected:
  http::StatusCode parse(RawChars raw) {
    inBuffer = std::move(raw);
    RawChars tmp;
    HttpRequestView::HeadParseState headParseState = HttpRequestView::HeadParseState::None;  // a new request
    return request.initTrySetHead(inBuffer, headParseState, tmp, 4096U, true, nullptr);
  }

  upgrade::WebSocketAcceptResult acceptWebSocketUpgrade(const WebSocketEndpoint& endpoint) {
#ifdef AERONET_ENABLE_ZLIB
    websocket::SharedDeflateStreams sharedStreams;
    return upgrade::AcceptWebSocketUpgrade(request, request.headers(), endpoint, sharedStreams);
#else
    return upgrade::AcceptWebSocketUpgrade(request, request.headers(), endpoint);
#endif
  }

  RawChars inBuffer;
  HttpRequestView request;
};

// Tests for ConnectionContainsUpgrade
TEST(UpgradeHandlerTest, ConnectionContainsUpgrade_Simple) {
  EXPECT_TRUE(upgrade::ConnectionContainsUpgrade("upgrade"));
  EXPECT_TRUE(upgrade::ConnectionContainsUpgrade("Upgrade"));
  EXPECT_TRUE(upgrade::ConnectionContainsUpgrade("UPGRADE"));
}

TEST(UpgradeHandlerTest, ConnectionContainsUpgrade_WithOtherTokens) {
  EXPECT_TRUE(upgrade::ConnectionContainsUpgrade("keep-alive, upgrade"));
  EXPECT_TRUE(upgrade::ConnectionContainsUpgrade("keep-alive, Upgrade, close"));
  EXPECT_TRUE(upgrade::ConnectionContainsUpgrade("Upgrade, keep-alive"));
}

TEST(UpgradeHandlerTest, ConnectionContainsUpgrade_WithWhitespace) {
  EXPECT_TRUE(upgrade::ConnectionContainsUpgrade(" upgrade "));
  EXPECT_TRUE(upgrade::ConnectionContainsUpgrade("keep-alive , upgrade , close"));
}

TEST(UpgradeHandlerTest, ConnectionContainsUpgrade_NoUpgrade) {
  EXPECT_FALSE(upgrade::ConnectionContainsUpgrade(http::keepalive));
  EXPECT_FALSE(upgrade::ConnectionContainsUpgrade(http::close));
  EXPECT_FALSE(upgrade::ConnectionContainsUpgrade(""));
}

TEST(UpgradeHandlerTest, ConnectionContainsUpgrade_EmptyToken) {
  EXPECT_FALSE(upgrade::ConnectionContainsUpgrade(","));
  EXPECT_FALSE(upgrade::ConnectionContainsUpgrade(",,"));
  EXPECT_TRUE(upgrade::ConnectionContainsUpgrade(",upgrade,"));
}

TEST(UpgradeHandlerTest, ConnectionContainsUpgrade_SingleUpgrade) {
  EXPECT_TRUE(upgrade::ConnectionContainsUpgrade("upgrade"));
}

TEST(UpgradeHandlerTest, ConnectionContainsUpgrade_TrailingComma) {
  EXPECT_TRUE(upgrade::ConnectionContainsUpgrade("upgrade,"));
  EXPECT_TRUE(upgrade::ConnectionContainsUpgrade("keep-alive,upgrade,"));
}

// ============================================================================
// ValidateWebSocketUpgrade tests using real HttpRequestView parsing
// ============================================================================
#ifdef AERONET_ENABLE_WEBSOCKET

namespace {

const ConcatenatedStrings& NoProtocols() {
  static const ConcatenatedStrings kNoProtocols;
  return kNoProtocols;
}

// The configuration refers to serverProtocols, which must outlive it (not a temporary).
WebSocketUpgradeConfig NewWebSocketUpgradeConfig(const ConcatenatedStrings& serverProtocols = NoProtocols()) {
#ifdef AERONET_ENABLE_ZLIB
  return {serverProtocols, {}};
#else
  return {serverProtocols};
#endif
}

}  // namespace

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_ValidRequest) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());
  EXPECT_EQ(result.targetProtocol, ProtocolType::WebSocket);
  EXPECT_EQ(result.pErrorMessage, nullptr);
  EXPECT_EQ(result.secWebSocketAccept.view(), kExpectedWebSocketAccept);
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_MissingUpgradeHeader) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_FALSE(result.valid());
  EXPECT_TRUE(std::string_view(result.pErrorMessage).contains("Upgrade"));
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_WrongUpgradeValue) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: http2\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_FALSE(result.valid());
  EXPECT_TRUE(std::string_view(result.pErrorMessage).contains(websocket::UpgradeValue));
}

// Upgrade is a list of protocols (RFC 9110 §7.8): the server picks websocket among the ones offered.
TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_UpgradeListingOtherProtocols) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: foo/2, WebSocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  ConcatenatedStrings serverProtocols;
  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig(serverProtocols);
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid()) << result.pErrorMessage;
  EXPECT_EQ(result.targetProtocol, ProtocolType::WebSocket);
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_MissingConnectionHeader) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  ConcatenatedStrings serverProtocols;
  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig(serverProtocols);
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_FALSE(result.valid());
  EXPECT_STREQ(result.pErrorMessage, "Connection header does not contain 'upgrade'");
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_MissingVersion) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  ConcatenatedStrings serverProtocols;
  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig(serverProtocols);
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_FALSE(result.valid());
  EXPECT_TRUE(std::string_view(result.pErrorMessage).contains("Version"));
  EXPECT_TRUE(result.unsupportedVersion);
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_WrongVersion) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 8\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  ConcatenatedStrings serverProtocols;
  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig(serverProtocols);
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_FALSE(result.valid());
  EXPECT_TRUE(std::string_view(result.pErrorMessage).contains("13"));
  EXPECT_TRUE(result.unsupportedVersion);
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_MissingKey) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);
  ConcatenatedStrings serverProtocols;
  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig(serverProtocols);
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_FALSE(result.valid());
  EXPECT_TRUE(std::string_view(result.pErrorMessage).contains("Key"));
  EXPECT_FALSE(result.unsupportedVersion);
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_InvalidKeyFormat) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: tooshort\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  ConcatenatedStrings serverProtocols;
  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig(serverProtocols);
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_FALSE(result.valid());
  EXPECT_TRUE(std::string_view(result.pErrorMessage).contains("Key"));
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_WithProtocol) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Protocol: graphql-ws, chat,,\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  ConcatenatedStrings serverProtocols;
  serverProtocols.append("");
  serverProtocols.append("chat");
  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig(serverProtocols);
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());

  // Offered tokens are parsed (empty ones ignored, even for an empty protocol of the server) so that the server's
  // "chat" is found among them
  EXPECT_EQ(result.selectedProtocol, "chat");
  EXPECT_EQ(result.supportedProtocol, "chat");
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_SubprotocolNegotiation) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Protocol: graphql-ws, chat, json\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  // Server supports "json" and "chat", prefers "json"
  ConcatenatedStrings serverProtocols;
  serverProtocols.append("json");
  serverProtocols.append("chat");
  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig(serverProtocols);

  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());

  // Should select "json" (server's first preference that client offers)
  EXPECT_EQ(result.selectedProtocol, "json");
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_SubprotocolNoMatch) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Protocol: graphql-ws, chat\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  // Server supports "binary" and "xml" - no match with client
  ConcatenatedStrings serverProtocols;
  serverProtocols.append("binary");
  serverProtocols.append("xml");
  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig(serverProtocols);

  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());  // Still valid, just no protocol selected
  EXPECT_TRUE(result.selectedProtocol.empty());
  EXPECT_TRUE(result.supportedProtocol.empty());
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_SubprotocolCaseInsensitive) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Protocol: GraphQL-WS\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  ConcatenatedStrings serverProtocols;
  serverProtocols.append("graphql-ws");
  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig(serverProtocols);

  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());
  // The client's spelling: browsers compare the response with their offer byte for byte (RFC 6455 §4.1).
  EXPECT_EQ(result.selectedProtocol, "GraphQL-WS");
  EXPECT_EQ(result.supportedProtocol, "graphql-ws");
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_WithExtensions) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());
#ifdef AERONET_ENABLE_ZLIB
  EXPECT_TRUE(result.deflateParams.hasValue());
#endif
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_WithExtensionsEmptyList) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Extensions: ,\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());
#ifdef AERONET_ENABLE_ZLIB
  // No usable token in the list: nothing to negotiate
  EXPECT_FALSE(result.deflateParams.hasValue());
#endif
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_PermessageDeflateNegotiation) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();

  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);

  EXPECT_TRUE(result.valid());
#ifdef AERONET_ENABLE_ZLIB
  // Compression should be negotiated
  ASSERT_TRUE(result.deflateParams.hasValue());
  EXPECT_EQ(result.deflateParams.serverMaxWindowBits, 15);
  EXPECT_EQ(result.deflateParams.clientMaxWindowBits, 15);
  EXPECT_FALSE(result.deflateParams.serverNoContextTakeover);
  EXPECT_FALSE(result.deflateParams.clientNoContextTakeover);
#endif
}

// Of several acceptable offers, the first one of the client, its preferred one (RFC 7692 §5), is negotiated.
TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_FirstAcceptableDeflateOfferIsNegotiated) {
  const auto status =
      parse(BuildRawHttp11("GET", "/ws",
                           "Upgrade: websocket\r\n"
                           "Connection: Upgrade\r\n"
                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                           "Sec-WebSocket-Version: 13\r\n"
                           "Sec-WebSocket-Extensions: x-unknown, permessage-deflate; server_max_window_bits=10, "
                           "permessage-deflate; server_max_window_bits=12, permessage-deflate\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());

#ifdef AERONET_ENABLE_ZLIB
  ASSERT_TRUE(result.deflateParams.hasValue());
  EXPECT_EQ(result.deflateParams.serverMaxWindowBits, 10);
#endif
}

// An invalid offer is declined (RFC 7692 §7): the next offer of the client is negotiated instead.
TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_InvalidDeflateOfferFallsBackToTheNextOne) {
  const auto status =
      parse(BuildRawHttp11("GET", "/ws",
                           "Upgrade: websocket\r\n"
                           "Connection: Upgrade\r\n"
                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                           "Sec-WebSocket-Version: 13\r\n"
                           "Sec-WebSocket-Extensions: permessage-deflate; server_no_context_takeover=1, "
                           "permessage-deflate; foo, permessage-deflate; server_max_window_bits=10\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);

  EXPECT_TRUE(result.valid());
#ifdef AERONET_ENABLE_ZLIB
  ASSERT_TRUE(result.deflateParams.hasValue());
  EXPECT_EQ(result.deflateParams.serverMaxWindowBits, 10);
  EXPECT_FALSE(result.deflateParams.serverNoContextTakeover);
#endif
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_PermessageDeflateWithParams) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=10; "
                                           "client_no_context_takeover\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();

  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);

  EXPECT_TRUE(result.valid());
#ifdef AERONET_ENABLE_ZLIB
  ASSERT_TRUE(result.deflateParams.hasValue());
  EXPECT_EQ(result.deflateParams.serverMaxWindowBits, 10);
  EXPECT_TRUE(result.deflateParams.clientNoContextTakeover);
#endif
}

#ifdef AERONET_ENABLE_ZLIB
TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_PermessageDeflateDisabled) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Extensions: permessage-deflate\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  config.deflateConfig.enabled = false;

  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());

  // Compression should NOT be negotiated
  EXPECT_FALSE(result.deflateParams.hasValue());
}
#endif

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_ConnectionWithMultipleTokens) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: keep-alive, Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());
}
#endif

// ============================================================================
// DetectUpgradeTarget tests
// ============================================================================

TEST_F(UpgradeHandlerHarness, DetectUpgradeTarget_WebSocket) {
  const auto status = parse(BuildRawHttp11("GET", "/ws", "Upgrade: websocket\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

#ifdef AERONET_ENABLE_WEBSOCKET
  EXPECT_EQ(upgrade::DetectUpgradeTarget(request.headerValueOrEmpty(http::Upgrade)), ProtocolType::WebSocket);
#else
  EXPECT_EQ(upgrade::DetectUpgradeTarget(request.headerValueOrEmpty(http::Upgrade)), ProtocolType::Http11);
#endif
}

TEST_F(UpgradeHandlerHarness, DetectUpgradeTarget_WebSocketCaseInsensitive) {
  const auto status = parse(BuildRawHttp11("GET", "/ws", "Upgrade: WEBSOCKET\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

#ifdef AERONET_ENABLE_WEBSOCKET
  EXPECT_EQ(upgrade::DetectUpgradeTarget(request.headerValueOrEmpty(http::Upgrade)), ProtocolType::WebSocket);
#else
  EXPECT_EQ(upgrade::DetectUpgradeTarget(request.headerValueOrEmpty(http::Upgrade)), ProtocolType::Http11);
#endif
}

// The deprecated HTTP/1.1 -> h2c Upgrade (RFC 9113 §3.1) is never a target: such requests stay on HTTP/1.1.
TEST_F(UpgradeHandlerHarness, DetectUpgradeTarget_H2cIsIgnored) {
  const auto status = parse(BuildRawHttp11("GET", "/", "Upgrade: h2c\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  EXPECT_EQ(upgrade::DetectUpgradeTarget(request.headerValueOrEmpty(http::Upgrade)), ProtocolType::Http11);
  EXPECT_EQ(upgrade::DetectUpgradeTarget("H2C"), ProtocolType::Http11);
}

TEST_F(UpgradeHandlerHarness, DetectUpgradeTarget_NoUpgrade) {
  const auto status = parse(BuildRawHttp11("GET", "/"));
  ASSERT_EQ(status, http::StatusCodeOK);

  EXPECT_EQ(upgrade::DetectUpgradeTarget(request.headerValueOrEmpty(http::Upgrade)), ProtocolType::Http11);
}

TEST_F(UpgradeHandlerHarness, DetectUpgradeTarget_UnknownProtocol) {
  const auto status = parse(BuildRawHttp11("GET", "/", "Upgrade: unknown-protocol\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  EXPECT_EQ(upgrade::DetectUpgradeTarget(request.headerValueOrEmpty(http::Upgrade)), ProtocolType::Http11);
}

TEST_F(UpgradeHandlerHarness, DetectUpgradeTarget_WithWhitespace) {
  const auto status = parse(BuildRawHttp11("GET", "/ws", "Upgrade:  websocket \r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

#ifdef AERONET_ENABLE_WEBSOCKET
  EXPECT_EQ(upgrade::DetectUpgradeTarget(request.headerValueOrEmpty(http::Upgrade)), ProtocolType::WebSocket);
#else
  EXPECT_EQ(upgrade::DetectUpgradeTarget(request.headerValueOrEmpty(http::Upgrade)), ProtocolType::Http11);
#endif
}

// websocket among other protocols of the list, in any position, but not as a part of another protocol name.
TEST(UpgradeHandlerTest, DetectUpgradeTarget_ListOfProtocols) {
  EXPECT_EQ(upgrade::DetectUpgradeTarget("websocket, foo"), ProtocolType::WebSocket);
  EXPECT_EQ(upgrade::DetectUpgradeTarget("foo/2, WebSocket"), ProtocolType::WebSocket);
  EXPECT_EQ(upgrade::DetectUpgradeTarget("h2c,websocket,"), ProtocolType::WebSocket);
  EXPECT_EQ(upgrade::DetectUpgradeTarget("websocketx, foo"), ProtocolType::Http11);
  EXPECT_EQ(upgrade::DetectUpgradeTarget("web socket"), ProtocolType::Http11);
  EXPECT_EQ(upgrade::DetectUpgradeTarget(", ,"), ProtocolType::Http11);
}

#ifdef AERONET_ENABLE_WEBSOCKET

namespace {

// Valid WebSocket key (24 base64 chars representing 16 bytes)
constexpr std::string_view kValidWebSocketKey = "dGhlIHNhbXBsZSBub25jZQ==";

RawChars BuildWebSocketUpgradeResponse(const UpgradeValidationResult& validationResult) {
  HttpRequestView request = test::HttpRequestViewTestAccess::Make();

  SvToSvMap headers;
  WebSocketEndpoint endpoint;

  headers.insert({http::Upgrade, websocket::UpgradeValue});
  headers.insert({http::Connection, http::Upgrade});
  headers.insert({websocket::SecWebSocketVersion, websocket::kWebSocketVersion});
  headers.insert({websocket::SecWebSocketKey, kValidWebSocketKey});

  if (!validationResult.selectedProtocol.empty()) {
    endpoint.supportedProtocols.append(validationResult.selectedProtocol);
    headers.insert({websocket::SecWebSocketProtocol, validationResult.selectedProtocol});
  }

#ifdef AERONET_ENABLE_ZLIB
  websocket::SharedDeflateStreams sharedStreams;

  // The headers view it: it must outlive the call to AcceptWebSocketUpgrade.
  std::string permessageDeflate;

  if (validationResult.deflateParams.hasValue()) {
    const websocket::DeflateNegotiatedParams& deflateParams = validationResult.deflateParams;
    endpoint.config.deflateConfig.enabled = true;

    permessageDeflate = "permessage-deflate";
    if (deflateParams.clientNoContextTakeover) {
      permessageDeflate += "; client_no_context_takeover";
    }
    if (deflateParams.serverNoContextTakeover) {
      permessageDeflate += "; server_no_context_takeover";
    }
    if (deflateParams.clientMaxWindowBits != 15) {
      // 15 is the default - only make it appear if set not to its default value.
      permessageDeflate += "; client_max_window_bits=";
      permessageDeflate += std::to_string(deflateParams.clientMaxWindowBits);
    }
    permessageDeflate += "; server_max_window_bits=";
    permessageDeflate += std::to_string(deflateParams.serverMaxWindowBits);

    headers.insert({websocket::SecWebSocketExtensions, permessageDeflate});
  }
#endif

  upgrade::WebSocketAcceptResult accept = upgrade::AcceptWebSocketUpgrade(request, headers, endpoint
#ifdef AERONET_ENABLE_ZLIB
                                                                          ,
                                                                          sharedStreams
#endif
  );

  if (accept.pErrorMessage != nullptr) {
    EXPECT_STREQ(accept.pErrorMessage, "");
  }

  return std::move(accept.response);
}

}  // namespace

// Tests for BuildWebSocketUpgradeResponse
TEST(UpgradeHandlerTest, BuildWebSocketUpgradeResponse_Basic) {
  UpgradeValidationResult validationResult;
  validationResult.targetProtocol = ProtocolType::WebSocket;

  std::ranges::copy(kExpectedWebSocketAccept, validationResult.secWebSocketAccept.data());

  const auto response = BuildWebSocketUpgradeResponse(validationResult);

  const std::string_view responseView(response);

  // Check status line
  EXPECT_TRUE(responseView.starts_with("HTTP/1.1 101 Switching Protocols\r\n"));

  // Check required headers are present
  EXPECT_TRUE(responseView.contains(MakeHttp1HeaderLine(http::Upgrade, websocket::UpgradeValue)));
  EXPECT_TRUE(responseView.contains(MakeHttp1HeaderLine(http::Connection, http::Upgrade)));
  EXPECT_TRUE(
      responseView.contains(MakeHttp1HeaderLine(websocket::SecWebSocketAccept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=")));

  // Check response ends with double CRLF
  EXPECT_TRUE(responseView.ends_with(http::DoubleCRLF));
}

TEST(UpgradeHandlerTest, BuildWebSocketUpgradeResponse_WithProtocol) {
  UpgradeValidationResult validationResult;
  validationResult.targetProtocol = ProtocolType::WebSocket;
  std::ranges::copy(kExpectedWebSocketAccept, validationResult.secWebSocketAccept.data());
  validationResult.selectedProtocol = "graphql-ws";

  const auto response = BuildWebSocketUpgradeResponse(validationResult);
  const std::string_view responseView(response);

  EXPECT_TRUE(
      responseView.contains(MakeHttp1HeaderLine(websocket::SecWebSocketProtocol, validationResult.selectedProtocol)));
  EXPECT_TRUE(responseView.ends_with(http::DoubleCRLF));
}

#ifdef AERONET_ENABLE_ZLIB
TEST(UpgradeHandlerTest, BuildWebSocketUpgradeResponse_WithDeflate) {
  UpgradeValidationResult validationResult;
  validationResult.targetProtocol = ProtocolType::WebSocket;
  std::ranges::copy(kExpectedWebSocketAccept, validationResult.secWebSocketAccept.data());
  validationResult.deflateParams = websocket::DeflateNegotiatedParams{
      .serverMaxWindowBits = 12,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = true,
      .clientNoContextTakeover = false,
  };

  const auto response = BuildWebSocketUpgradeResponse(validationResult);
  const std::string_view responseView(response);

  // Check extension header is present
  std::string expectedExtensions(websocket::SecWebSocketExtensions);
  expectedExtensions += http::HeaderSep;
  expectedExtensions += "permessage-deflate; server_no_context_takeover; server_max_window_bits=12";
  EXPECT_TRUE(responseView.contains(expectedExtensions));
  // client_max_window_bits=15 is default, should not appear
  EXPECT_FALSE(responseView.contains("client_max_window_bits"));
  EXPECT_TRUE(responseView.ends_with(http::DoubleCRLF));
}
#endif

// ============================================================================
// Additional ValidateWebSocketUpgrade tests
// ============================================================================

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_UpgradeHeaderWithWhitespace) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade:  websocket  \r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_ConnectionUpgradeWithExtraTokens) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: keep-alive, Upgrade, HTTP2-Settings\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_VersionWithWhitespace) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version:  13  \r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_KeyWithWhitespace) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key:  dGhlIHNhbXBsZSBub25jZQ==  \r\n"
                                           "Sec-WebSocket-Version: 13\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_ConnectionNoUpgradeToken) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: keep-alive, close\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_FALSE(result.valid());
  EXPECT_TRUE(std::string_view(result.pErrorMessage).contains(http::Upgrade));
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_MultipleExtensions) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Extensions: x-webkit-deflate-frame, permessage-deflate\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();

  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);

  EXPECT_TRUE(result.valid());

// Should pick the first acceptable extension (permessage-deflate)
// x-webkit-deflate-frame is not supported
#ifdef AERONET_ENABLE_ZLIB
  EXPECT_TRUE(result.deflateParams.hasValue());
#endif
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_EmptyProtocolHeader) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Protocol: \r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();
  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());
  EXPECT_TRUE(result.selectedProtocol.empty());
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_EmptyExtensionsHeader) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Extensions: \r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();

  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());
#ifdef AERONET_ENABLE_ZLIB
  EXPECT_FALSE(result.deflateParams.hasValue());
#endif
}

TEST_F(UpgradeHandlerHarness, ValidateWebSocketUpgrade_NoSupportedProtocols) {
  const auto status = parse(BuildRawHttp11("GET", "/ws",
                                           "Upgrade: websocket\r\n"
                                           "Connection: Upgrade\r\n"
                                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                           "Sec-WebSocket-Version: 13\r\n"
                                           "Sec-WebSocket-Protocol: graphql-ws, chat\r\n"));
  ASSERT_EQ(status, http::StatusCodeOK);

  WebSocketUpgradeConfig config = NewWebSocketUpgradeConfig();

  const auto result = upgrade::ValidateWebSocketUpgrade(request.headers(), config);
  EXPECT_TRUE(result.valid());
  // Client offers protocols but the server supports none: none selected
  EXPECT_TRUE(result.selectedProtocol.empty());
}

// ============================================================================
// BuildWebSocketUpgradeResponse additional tests
// ============================================================================

TEST(UpgradeHandlerTest, BuildWebSocketUpgradeResponse_NoProtocolNoDeflate) {
  UpgradeValidationResult validationResult;
  validationResult.targetProtocol = ProtocolType::WebSocket;
  std::copy_n("testaccept", std::min<size_t>(std::strlen("testaccept"), B64EncodedSha1::size()),
              validationResult.secWebSocketAccept.data());

  const auto response = BuildWebSocketUpgradeResponse(validationResult);
  const std::string_view responseView(response);

  // Should not contain protocol or extensions headers
  EXPECT_FALSE(responseView.contains(websocket::SecWebSocketProtocol)) << responseView;
  EXPECT_FALSE(responseView.contains(websocket::SecWebSocketExtensions)) << responseView;
  EXPECT_TRUE(responseView.ends_with(http::DoubleCRLF)) << responseView;
}

#ifdef AERONET_ENABLE_ZLIB
TEST(UpgradeHandlerTest, BuildWebSocketUpgradeResponse_WithDeflateNoContextTakeover) {
  UpgradeValidationResult validationResult;
  validationResult.targetProtocol = ProtocolType::WebSocket;
  std::copy_n("testaccept", std::min<size_t>(std::strlen("testaccept"), B64EncodedSha1::size()),
              validationResult.secWebSocketAccept.data());
  validationResult.deflateParams = websocket::DeflateNegotiatedParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = true,
      .clientNoContextTakeover = true,
  };

  const auto response = BuildWebSocketUpgradeResponse(validationResult);
  const std::string_view responseView(response);

  EXPECT_TRUE(responseView.contains("server_no_context_takeover"));
  EXPECT_TRUE(responseView.contains("client_no_context_takeover"));
  EXPECT_TRUE(responseView.ends_with(http::DoubleCRLF));
}
#endif

TEST(UpgradeHandlerTest, IsSameOriginRequest) {
  using upgrade::IsSameOriginRequest;
  for (const bool secure : {false, true}) {
    SCOPED_TRACE(testing::Message() << "secure=" << secure);
    // No Origin: the client is not a browser.
    EXPECT_TRUE(IsSameOriginRequest("", "example.com", secure));
    EXPECT_TRUE(IsSameOriginRequest("", "", secure));

    EXPECT_TRUE(IsSameOriginRequest("https://example.com", "example.com", secure));
    EXPECT_TRUE(IsSameOriginRequest("HTTPS://Example.COM", "example.com", secure));
    EXPECT_TRUE(IsSameOriginRequest("https://example.com:8443", "example.com:8443", secure));
    // Default or empty port of the Origin scheme, on either side.
    EXPECT_TRUE(IsSameOriginRequest("https://example.com:443", "example.com", secure));
    EXPECT_TRUE(IsSameOriginRequest("https://example.com", "example.com:443", secure));
    EXPECT_TRUE(IsSameOriginRequest("https://example.com", "example.com:", secure));
    EXPECT_TRUE(IsSameOriginRequest("https://example.com:443", "example.com:", secure));
    EXPECT_TRUE(IsSameOriginRequest("https://example.com:", "example.com", secure));
    EXPECT_TRUE(IsSameOriginRequest("https://[::1]", "[::1]:443", secure));

    EXPECT_FALSE(IsSameOriginRequest("https://evil.example", "example.com", secure));
    EXPECT_FALSE(IsSameOriginRequest("https://example.com.evil.example", "example.com", secure));
    EXPECT_FALSE(IsSameOriginRequest("https://example.com:8443", "example.com", secure));
    EXPECT_FALSE(IsSameOriginRequest("http://example.com", "example.com:443", secure));
    EXPECT_FALSE(IsSameOriginRequest("https://example.com", "example.com:8443", secure));
    // Opaque origin, malformed or empty authority, and other schemes, whatever their authority.
    EXPECT_FALSE(IsSameOriginRequest("null", "example.com", secure));
    EXPECT_FALSE(IsSameOriginRequest("example.com", "example.com", secure));
    EXPECT_FALSE(IsSameOriginRequest("https://", "", secure));
    EXPECT_FALSE(IsSameOriginRequest("https://:443", "", secure));
    EXPECT_FALSE(IsSameOriginRequest("https://:", "", secure));
    EXPECT_FALSE(IsSameOriginRequest("https://example.com", "", secure));
    EXPECT_FALSE(IsSameOriginRequest("https://example.com:8080:", "example.com:8080", secure));
    EXPECT_FALSE(IsSameOriginRequest("https://example.com:8080", "example.com:8080:", secure));
    EXPECT_FALSE(IsSameOriginRequest("chrome-extension://example.com", "example.com", secure));
    EXPECT_FALSE(IsSameOriginRequest("chrome-extension://example.com:443", "example.com", secure));
  }
  // A page served over plain HTTP is another origin than a TLS endpoint, of the same host.
  EXPECT_TRUE(IsSameOriginRequest("http://example.com:8080", "example.com:8080", false));
  EXPECT_TRUE(IsSameOriginRequest("http://example.com", "example.com:80", false));
  EXPECT_TRUE(IsSameOriginRequest("http://example.com:80", "example.com", false));
  EXPECT_TRUE(IsSameOriginRequest("http://example.com:80", "example.com:", false));
  EXPECT_FALSE(IsSameOriginRequest("http://example.com:8080", "example.com:8080", true));
  EXPECT_FALSE(IsSameOriginRequest("http://example.com", "example.com", true));
}

// ============================================================================
// AcceptWebSocketUpgrade tests
// ============================================================================

namespace {

constexpr std::string_view kUpgradeHeaders =
    "Upgrade: websocket\r\n"
    "Connection: Upgrade\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    "Sec-WebSocket-Version: 13\r\n";

}  // namespace

TEST_F(UpgradeHandlerHarness, AcceptWebSocketUpgrade_InvalidRequest) {
  ASSERT_EQ(parse(BuildRawHttp11("GET", "/ws",
                                 "Upgrade: websocket\r\n"
                                 "Connection: Upgrade\r\n"
                                 "Sec-WebSocket-Version: 13\r\n")),
            http::StatusCodeOK);
  // The factory is not called for an invalid request: nothing would report the end of the handler it created.
  bool factoryCalled = false;
  const auto endpoint = WebSocketEndpoint::WithFactory([&factoryCalled](const HttpRequestView&, std::string_view) {
    factoryCalled = true;
    return std::make_unique<websocket::WebSocketHandler>();
  });
  const auto result = acceptWebSocketUpgrade(endpoint);
  EXPECT_EQ(result.status, upgrade::WebSocketAcceptResult::Status::Invalid);
  EXPECT_NE(result.pErrorMessage, nullptr);
  EXPECT_EQ(result.handler, nullptr);
  EXPECT_TRUE(result.response.empty());
  EXPECT_FALSE(factoryCalled);
}

TEST_F(UpgradeHandlerHarness, AcceptWebSocketUpgrade_UnsupportedVersion) {
  for (const std::string_view versionHeader : {std::string_view("Sec-WebSocket-Version: 8\r\n"), std::string_view()}) {
    std::string headers(
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n");
    headers.append(versionHeader);
    ASSERT_EQ(parse(BuildRawHttp11("GET", "/ws", headers)), http::StatusCodeOK);
    const auto endpoint = WebSocketEndpoint::WithCallbacks(websocket::WebSocketCallbacks{});

    const auto result = acceptWebSocketUpgrade(endpoint);
    EXPECT_EQ(result.status, upgrade::WebSocketAcceptResult::Status::UnsupportedVersion) << versionHeader;
    EXPECT_NE(result.pErrorMessage, nullptr);
    EXPECT_EQ(result.handler, nullptr);
  }
}

TEST_F(UpgradeHandlerHarness, AcceptWebSocketUpgrade_DefaultHandlerWithoutFactory) {
  ASSERT_EQ(parse(BuildRawHttp11("GET", "/ws",
                                 std::string(kUpgradeHeaders) +
                                     "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n")),
            http::StatusCodeOK);
  WebSocketEndpoint endpoint;
  endpoint.config.isServerSide = false;  // the handshake makes it a server handler anyway
  endpoint.supportedProtocols.append("chat");

  const upgrade::WebSocketAcceptResult result = acceptWebSocketUpgrade(endpoint);
  ASSERT_EQ(result.status, upgrade::WebSocketAcceptResult::Status::Accepted);
  EXPECT_EQ(result.pErrorMessage, nullptr);
  ASSERT_NE(result.handler, nullptr);
  EXPECT_TRUE(result.handler->config().isServerSide);
  const std::string_view response(result.response);
  EXPECT_TRUE(response.starts_with("HTTP/1.1 101 Switching Protocols\r\n"));
  EXPECT_TRUE(response.ends_with(http::DoubleCRLF));
  EXPECT_TRUE(response.contains(kExpectedWebSocketAccept));
#ifdef AERONET_ENABLE_ZLIB
  EXPECT_TRUE(result.handler->hasCompression());
  EXPECT_TRUE(response.contains("permessage-deflate"));
#else
  // Without zlib, the offer is ignored: the handshake succeeds without the extension.
  EXPECT_FALSE(response.contains(websocket::SecWebSocketExtensions));
#endif
}

// The callbacks of an endpoint made with callbacks are given to the handler of each connection: all of them deliver
// their messages, not only the first one.
TEST_F(UpgradeHandlerHarness, AcceptWebSocketUpgrade_EveryConnectionGetsTheCallbacksOfTheEndpoint) {
  ASSERT_EQ(parse(BuildRawHttp11("GET", "/ws", kUpgradeHeaders)), http::StatusCodeOK);
  std::string received;
  websocket::WebSocketCallbacks callbacks;
  callbacks.onMessage = [&received](std::span<const std::byte> payload, bool) {
    received.assign(reinterpret_cast<const char*>(payload.data()), payload.size());
  };
  websocket::WebSocketConfig config;
  config.maxMessageSize = 1000;
  const auto endpoint = WebSocketEndpoint::WithConfigAndCallbacks(config, std::move(callbacks));

  for (int connection = 0; connection < 3; ++connection) {
    const auto result = acceptWebSocketUpgrade(endpoint);
    ASSERT_EQ(result.status, upgrade::WebSocketAcceptResult::Status::Accepted);
    ASSERT_NE(result.handler, nullptr);
    EXPECT_TRUE(result.handler->config().isServerSide);
    EXPECT_EQ(result.handler->config().maxMessageSize, 1000U);
    const std::string text = "message " + std::to_string(connection);
    RawBytes frame;
    websocket::BuildFrame(frame, websocket::Opcode::Text, std::as_bytes(std::span(text)), true, true,
                          websocket::MaskingKey{0x01020304U});
    EXPECT_EQ(result.handler->processInput(std::span<const std::byte>(frame.data(), frame.size())).bytesConsumed,
              frame.size());
    EXPECT_EQ(received, text) << "connection " << connection;
  }
}

// The compression follows the configuration of the handler returned by the factory, not the one of the endpoint (made
// to disagree with it here): negotiated and enabled by the handshake on a handler that supports it, whether or not the
// factory already gave it the parameters, and neither negotiated nor enabled on one that does not.
TEST_F(UpgradeHandlerHarness, AcceptWebSocketUpgrade_FactoryGetsRequestAndNegotiatedCompression) {
  ASSERT_EQ(parse(BuildRawHttp11("GET", "/ws/room",
                                 std::string(kUpgradeHeaders) + "Sec-WebSocket-Extensions: permessage-deflate\r\n")),
            http::StatusCodeOK);
#ifdef AERONET_ENABLE_ZLIB
  for (const bool deflateEnabled : {false, true}) {
    for (const bool paramsGivenByFactory : {false, true}) {
#endif
      std::string_view seenPath;
      WebSocketEndpoint endpoint =
          WebSocketEndpoint::WithFactory([=, &seenPath](const HttpRequestView& req, std::string_view) {
            seenPath = req.path();
            websocket::WebSocketConfig websocketConfig;
#ifdef AERONET_ENABLE_ZLIB
            websocketConfig.deflateConfig.enabled = deflateEnabled;
            websocket::DeflateNegotiatedParams deflateParams;
            if (paramsGivenByFactory) {
              deflateParams.serverMaxWindowBits = 15;
            }
            return std::make_unique<websocket::WebSocketHandler>(websocketConfig, websocket::WebSocketCallbacks(),
                                                                 deflateParams);
#else
        return std::make_unique<websocket::WebSocketHandler>(websocketConfig);
#endif
          });
#ifdef AERONET_ENABLE_ZLIB
      endpoint.config.deflateConfig.enabled = !deflateEnabled;
#endif
      const auto result = acceptWebSocketUpgrade(endpoint);
      ASSERT_EQ(result.status, upgrade::WebSocketAcceptResult::Status::Accepted);
      ASSERT_NE(result.handler, nullptr);
      EXPECT_EQ(seenPath, "/ws/room");
      EXPECT_FALSE(result.response.empty());
#ifdef AERONET_ENABLE_ZLIB
      // The 101 response advertises the extension if and only if the handler supports it (a client sends compressed
      // frames once it was negotiated, which a handler without compression fails with a protocol error).
      EXPECT_EQ(result.handler->hasCompression(), deflateEnabled) << "paramsGivenByFactory " << paramsGivenByFactory;
      EXPECT_EQ(std::string_view(result.response).contains(websocket::SecWebSocketExtensions), deflateEnabled)
          << "paramsGivenByFactory " << paramsGivenByFactory;
    }
  }
#endif
}

// The factory gets the selected subprotocol as the endpoint spells it, the response the client's spelling.
TEST_F(UpgradeHandlerHarness, AcceptWebSocketUpgrade_FactoryGetsTheSelectedSubprotocol) {
  struct Case {
    std::string_view protocolHeader;
    std::string_view expectedSubprotocol;
  };
  for (const auto& [protocolHeader, expectedSubprotocol] : {
           Case{"Sec-WebSocket-Protocol: xml, GraphQL-WS, chat\r\n", "graphql-ws"},
           Case{"Sec-WebSocket-Protocol: xml\r\n", ""},
           Case{"", ""},
       }) {
    ASSERT_EQ(parse(BuildRawHttp11("GET", "/ws", std::string(kUpgradeHeaders) + std::string(protocolHeader))),
              http::StatusCodeOK);
    std::string seenSubprotocol = "not called";
    WebSocketEndpoint endpoint =
        WebSocketEndpoint::WithFactory([&seenSubprotocol](const HttpRequestView&, std::string_view subprotocol) {
          seenSubprotocol = subprotocol;
          return std::make_unique<websocket::WebSocketHandler>();
        });
    endpoint.supportedProtocols.append("graphql-ws");
    endpoint.supportedProtocols.append("chat");

    const auto result = acceptWebSocketUpgrade(endpoint);
    ASSERT_EQ(result.status, upgrade::WebSocketAcceptResult::Status::Accepted) << protocolHeader;
    EXPECT_EQ(seenSubprotocol, expectedSubprotocol) << protocolHeader;
    EXPECT_EQ(std::string_view(result.response).contains("GraphQL-WS"), !expectedSubprotocol.empty()) << protocolHeader;
  }
}

TEST_F(UpgradeHandlerHarness, AcceptWebSocketUpgrade_FactoryRefuses) {
  ASSERT_EQ(parse(BuildRawHttp11("GET", "/ws", kUpgradeHeaders)), http::StatusCodeOK);
  const auto endpoint = WebSocketEndpoint::WithFactory(
      [](const HttpRequestView&, std::string_view) -> std::unique_ptr<websocket::WebSocketHandler> { return nullptr; });

  const auto result = acceptWebSocketUpgrade(endpoint);
  EXPECT_EQ(result.status, upgrade::WebSocketAcceptResult::Status::Refused);
  EXPECT_EQ(result.handler, nullptr);
  EXPECT_TRUE(result.response.empty());
}

TEST_F(UpgradeHandlerHarness, AcceptWebSocketUpgrade_FactoryThrows) {
  ASSERT_EQ(parse(BuildRawHttp11("GET", "/ws", kUpgradeHeaders)), http::StatusCodeOK);

  const auto stdException = WebSocketEndpoint::WithFactory(
      [](const HttpRequestView&, std::string_view) -> std::unique_ptr<websocket::WebSocketHandler> {
        throw std::runtime_error("factory failure");
      });
  auto result = acceptWebSocketUpgrade(stdException);
  EXPECT_EQ(result.status, upgrade::WebSocketAcceptResult::Status::Failed);
  EXPECT_EQ(result.handler, nullptr);
  EXPECT_TRUE(result.response.empty());

  const WebSocketEndpoint otherException = WebSocketEndpoint::WithFactory(
      // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
      [](const HttpRequestView&, std::string_view) -> std::unique_ptr<websocket::WebSocketHandler> { throw 42; });
  result = acceptWebSocketUpgrade(otherException);
  EXPECT_EQ(result.status, upgrade::WebSocketAcceptResult::Status::Failed);
  EXPECT_EQ(result.handler, nullptr);
}
#endif

}  // namespace aeronet
