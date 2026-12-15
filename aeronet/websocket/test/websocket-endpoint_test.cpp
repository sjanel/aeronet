#include "aeronet/websocket-endpoint.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <span>
#include <string_view>
#include <utility>

#include "aeronet/http-request-view-test-access.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/websocket-config.hpp"
#include "aeronet/websocket-constants.hpp"
#include "aeronet/websocket-frame.hpp"
#include "aeronet/websocket-handler.hpp"

namespace aeronet {

// ============================================================================
// WebSocketEndpoint construction tests
// ============================================================================

TEST(WebSocketEndpointTest, DefaultConstruction) {
  WebSocketEndpoint endpoint;

  EXPECT_TRUE(endpoint.supportedProtocols.empty());
  EXPECT_FALSE(endpoint.factory);  // No factory set by default
}

// ============================================================================
// WithFactory tests
// ============================================================================

TEST(WebSocketEndpointTest, WithFactory_CreatesEndpointWithFactory) {
  WebSocketEndpoint endpoint = WebSocketEndpoint::WithFactory([](const HttpRequestView& /*request*/,
                                                                 std::string_view /*subprotocol*/) {
    return std::make_unique<websocket::WebSocketHandler>(websocket::WebSocketConfig(), websocket::WebSocketCallbacks());
  });

  EXPECT_TRUE(static_cast<bool>(endpoint.factory));
}

// ============================================================================
// WithCallbacks tests
// ============================================================================

TEST(WebSocketEndpointTest, WithCallbacks_CreatesEndpointWithFactory) {
  websocket::WebSocketCallbacks callbacks;
  callbacks.onMessage = [](std::span<const std::byte> /*payload*/, bool /*isBinary*/) {};

  WebSocketEndpoint endpoint = WebSocketEndpoint::WithCallbacks(std::move(callbacks));

  EXPECT_TRUE(static_cast<bool>(endpoint.factory));
}

TEST(WebSocketEndpointTest, WithCallbacks_FactoryCreatesHandler) {
  websocket::WebSocketCallbacks callbacks;
  callbacks.onMessage = [](std::span<const std::byte> /*payload*/, bool /*isBinary*/) {};

  WebSocketEndpoint endpoint = WebSocketEndpoint::WithCallbacks(std::move(callbacks));
  const HttpRequestView request = test::HttpRequestViewTestAccess::Make();
  auto handler = endpoint.factory(request, {});
  ASSERT_NE(handler, nullptr);
  EXPECT_TRUE(handler->config().isServerSide);
}

// ============================================================================
// WithConfigAndCallbacks tests
// ============================================================================

TEST(WebSocketEndpointTest, WithConfigAndCallbacks_SetsConfig) {
  websocket::WebSocketConfig config;
  config.isServerSide = true;
  config.maxMessageSize = 12345;

  websocket::WebSocketCallbacks callbacks;
  callbacks.onMessage = [](std::span<const std::byte> /*payload*/, bool /*isBinary*/) {};

  WebSocketEndpoint endpoint = WebSocketEndpoint::WithConfigAndCallbacks(config, std::move(callbacks));

  EXPECT_TRUE(static_cast<bool>(endpoint.factory));
  EXPECT_TRUE(endpoint.config.isServerSide);
  EXPECT_EQ(endpoint.config.maxMessageSize, 12345);
}

// ============================================================================
// WithProtocolsAndCallbacks tests
// ============================================================================

TEST(WebSocketEndpointTest, WithProtocolsAndCallbacks_SetsProtocols) {
  websocket::WebSocketCallbacks callbacks;

  WebSocketEndpoint endpoint =
      WebSocketEndpoint::WithProtocolsAndCallbacks({"graphql-ws", "chat"}, std::move(callbacks));

  EXPECT_TRUE(static_cast<bool>(endpoint.factory));
  EXPECT_EQ(endpoint.supportedProtocols.nbConcatenatedStrings(), 2);
  EXPECT_TRUE(endpoint.supportedProtocols.contains("graphql-ws"));
  EXPECT_TRUE(endpoint.supportedProtocols.contains("chat"));
}

TEST(WebSocketEndpointTest, WithProtocolsAndCallbacks_FactoryCreatesHandler) {
  websocket::WebSocketCallbacks callbacks;

  WebSocketEndpoint endpoint =
      WebSocketEndpoint::WithProtocolsAndCallbacks({"graphql-ws", "chat"}, std::move(callbacks));
  const HttpRequestView request = test::HttpRequestViewTestAccess::Make();
  auto handler = endpoint.factory(request, {});
  ASSERT_NE(handler, nullptr);
  EXPECT_TRUE(handler->config().isServerSide);
}

TEST(WebSocketEndpointTest, WithProtocolsAndCallbacks_EmptyProtocols) {
  websocket::WebSocketCallbacks callbacks;

  WebSocketEndpoint endpoint = WebSocketEndpoint::WithProtocolsAndCallbacks({}, std::move(callbacks));

  EXPECT_TRUE(static_cast<bool>(endpoint.factory));
  EXPECT_TRUE(endpoint.supportedProtocols.empty());
}

// ============================================================================
// WithFullConfig tests
// ============================================================================

TEST(WebSocketEndpointTest, WithFullConfig_SetsAllFields) {
  websocket::WebSocketConfig config;
  config.isServerSide = true;
  config.maxMessageSize = 5000;
  config.maxFrameSize = 1000;

  websocket::WebSocketCallbacks callbacks;
  callbacks.onPing = [](std::span<const std::byte> /*payload*/) {};

  WebSocketEndpoint endpoint =
      WebSocketEndpoint::WithFullConfig(config, {"proto1", "proto2", "proto3"}, std::move(callbacks));

  // Verify config
  EXPECT_TRUE(endpoint.config.isServerSide);
  EXPECT_EQ(endpoint.config.maxMessageSize, 5000);
  EXPECT_EQ(endpoint.config.maxFrameSize, 1000);

  // Verify protocols
  EXPECT_EQ(endpoint.supportedProtocols.nbConcatenatedStrings(), 3);
  EXPECT_TRUE(endpoint.supportedProtocols.contains("proto1"));
  EXPECT_TRUE(endpoint.supportedProtocols.contains("proto2"));
  EXPECT_TRUE(endpoint.supportedProtocols.contains("proto3"));

  // Verify factory is set
  EXPECT_TRUE(static_cast<bool>(endpoint.factory));
}

TEST(WebSocketEndpointTest, WithFullConfig_FactoryCreatesHandler) {
  websocket::WebSocketConfig config;
  config.isServerSide = false;  // test non-default
  config.maxMessageSize = 7777;

  websocket::WebSocketCallbacks callbacks;

  WebSocketEndpoint endpoint = WebSocketEndpoint::WithFullConfig(config, {"protoA", "protoB"}, std::move(callbacks));
  const HttpRequestView request = test::HttpRequestViewTestAccess::Make();
  auto handler = endpoint.factory(request, {});
  ASSERT_NE(handler, nullptr);
  EXPECT_FALSE(handler->config().isServerSide);
  EXPECT_EQ(handler->config().maxMessageSize, 7777);
}

TEST(WebSocketEndpointTest, WithFullConfig_EmptyProtocols) {
  websocket::WebSocketConfig config;
  websocket::WebSocketCallbacks callbacks;

  WebSocketEndpoint endpoint = WebSocketEndpoint::WithFullConfig(config, {}, std::move(callbacks));

  EXPECT_TRUE(static_cast<bool>(endpoint.factory));
  EXPECT_TRUE(endpoint.supportedProtocols.empty());
}

// ============================================================================
// Callbacks shared by all the connections
// ============================================================================

namespace {
// Creates three handlers with the factory of 'endpoint' (three connections), each receiving a message: all of them must
// deliver it to the callbacks of the endpoint, not only the first one.
void ReceiveOneMessagePerConnection(const WebSocketEndpoint& endpoint) {
  const HttpRequestView request = test::HttpRequestViewTestAccess::Make();
  static constexpr std::string_view kMessage = "message";
  for (int connection = 0; connection < 3; ++connection) {
    auto handler = endpoint.factory(request, {});
    ASSERT_NE(handler, nullptr);
    RawBytes frame;
    websocket::BuildFrame(frame, websocket::Opcode::Binary, std::as_bytes(std::span(kMessage)), true, true,
                          websocket::MaskingKey{0x01020304U});
    EXPECT_EQ(handler->processInput(std::span<const std::byte>(frame.data(), frame.size())).bytesConsumed,
              frame.size());
  }
}
}  // namespace

TEST(WebSocketEndpointTest, EveryConnectionGetsTheCallbacks) {
  int nbMessages = 0;
  websocket::WebSocketCallbacks callbacks;
  callbacks.onMessage = [&nbMessages](std::span<const std::byte> /*payload*/, bool /*isBinary*/) { ++nbMessages; };
  static constexpr std::string_view protocols[]{"chat"};

  ReceiveOneMessagePerConnection(WebSocketEndpoint::WithCallbacks(callbacks));
  EXPECT_EQ(nbMessages, 3);
  ReceiveOneMessagePerConnection(WebSocketEndpoint::WithConfigAndCallbacks(websocket::WebSocketConfig(), callbacks));
  EXPECT_EQ(nbMessages, 6);
  ReceiveOneMessagePerConnection(WebSocketEndpoint::WithProtocolsAndCallbacks(protocols, callbacks));
  EXPECT_EQ(nbMessages, 9);
  ReceiveOneMessagePerConnection(WebSocketEndpoint::WithFullConfig(websocket::WebSocketConfig(), protocols, callbacks));
  EXPECT_EQ(nbMessages, 12);
}

// ============================================================================
// Combined usage tests
// ============================================================================

#ifdef AERONET_ENABLE_ZLIB
TEST(WebSocketEndpointTest, CombinedUsage_WithCompressionEnabled) {
  websocket::WebSocketConfig config;

  config.deflateConfig.enabled = true;
  config.isServerSide = true;

  WebSocketEndpoint endpoint = WebSocketEndpoint::WithFullConfig(config, {"graphql-ws"}, {});

  EXPECT_TRUE(endpoint.config.deflateConfig.enabled);
  EXPECT_EQ(endpoint.supportedProtocols.nbConcatenatedStrings(), 1);
  EXPECT_TRUE(static_cast<bool>(endpoint.factory));
}
#endif

}  // namespace aeronet
