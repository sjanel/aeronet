#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "aeronet/http-constants.hpp"
#include "aeronet/http-request-view-test-access.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/toupperlower.hpp"
#include "aeronet/upgrade-handler.hpp"
#include "aeronet/websocket-client-handshake.hpp"
#include "aeronet/websocket-config.hpp"
#include "aeronet/websocket-constants.hpp"
#include "aeronet/websocket-deflate.hpp"
#include "aeronet/websocket-endpoint.hpp"
#include "aeronet/websocket-handler.hpp"
#include "websocket-fuzz-content.hpp"
#include "websocket-fuzz-reference.hpp"

namespace aeronet::websocket::fuzz {
namespace {

using AcceptStatus = upgrade::WebSocketAcceptResult::Status;

// The key and the accept value of RFC 6455 §1.3.
constexpr std::string_view kKey = "dGhlIHNhbXBsZSBub25jZQ==";
constexpr std::string_view kAccept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

constexpr std::string_view kDeflateName = "permessage-deflate";

// ---- The reference: the header field values read as their RFC define them, without quoted strings

std::string ToLower(std::string_view str) {
  std::string lower(str);
  std::ranges::transform(lower, lower.begin(), [](char ch) { return tolower(ch); });
  return lower;
}

std::string_view Trim(std::string_view str) {
  static constexpr std::string_view kWhitespace = " \t";
  const std::size_t first = str.find_first_not_of(kWhitespace);
  return first == std::string_view::npos ? std::string_view{}
                                         : str.substr(first, str.find_last_not_of(kWhitespace) + 1U - first);
}

// The trimmed elements of 'str' between the separators.
std::vector<std::string_view> Split(std::string_view str, char separator) {
  std::vector<std::string_view> elements;
  for (;;) {
    const std::size_t pos = str.find(separator);
    elements.emplace_back(Trim(str.substr(0, pos)));
    if (pos == std::string_view::npos) {
      return elements;
    }
    str.remove_prefix(pos + 1U);
  }
}

bool ListHas(std::string_view list, std::string_view lowerToken) {
  return std::ranges::any_of(Split(list, ','),
                             [lowerToken](std::string_view element) { return ToLower(element) == lowerToken; });
}

bool HasQuotes(std::string_view str) { return str.contains('"'); }

// The parameters of a permessage-deflate element (RFC 6455 §9.1): no value for a parameter without '='. Nothing for
// another extension, or a repeated parameter.
using ExtensionParams = std::map<std::string, std::optional<std::string>>;

std::optional<ExtensionParams> ReferenceDeflateParams(std::string_view extension, bool ignoreEmptyEnd) {
  std::vector<std::string_view> parts = Split(extension, ';');
  if (ToLower(parts.front()) != kDeflateName) {
    return std::nullopt;
  }
  if (ignoreEmptyEnd && parts.size() > 1U && parts.back().empty()) {
    parts.pop_back();
  }
  ExtensionParams params;
  for (std::string_view part : std::span(parts).subspan(1)) {
    const std::size_t equalPos = part.find('=');
    std::optional<std::string> value;
    if (equalPos != std::string_view::npos) {
      value = Trim(part.substr(equalPos + 1U));
    }
    if (!params.emplace(ToLower(Trim(part.substr(0, equalPos))), value).second) {
      return std::nullopt;
    }
  }
  return params;
}

// The window size of a parameter: a decimal integer from 8 to 15, without leading zero (RFC 7692 §7.1.2), or 0.
uint8_t ReferenceWindowBits(const std::optional<std::string>& value) {
  for (uint8_t bits = 8; bits <= 15; ++bits) {
    if (value == std::to_string(bits)) {
      return bits;
    }
  }
  return 0;
}

// What both sides do once the extension is negotiated.
struct Negotiated {
  bool operator==(const Negotiated&) const = default;

  uint8_t serverMaxWindowBits;
  uint8_t clientMaxWindowBits;
  bool serverNoContextTakeover;
  bool clientNoContextTakeover;
};

Negotiated ToNegotiated(const DeflateNegotiatedParams& params) {
  return {
      params.serverMaxWindowBits,
      params.clientMaxWindowBits,
      params.serverNoContextTakeover,
      params.clientNoContextTakeover,
  };
}

// Reads the parameters of an offer or of a response: nothing if one is unknown or has an invalid value.
std::optional<Negotiated> ReferenceReadParams(const ExtensionParams& params, Negotiated negotiated, bool isOffer) {
  for (const auto& [name, value] : params) {
    if (name == "server_no_context_takeover" || name == "client_no_context_takeover") {
      if (value.has_value()) {
        return std::nullopt;
      }
      (name.starts_with("server") ? negotiated.serverNoContextTakeover : negotiated.clientNoContextTakeover) = true;
    } else if (name == "server_max_window_bits" || name == "client_max_window_bits") {
      const bool isServer = name.starts_with("server");
      uint8_t& maxWindowBits = isServer ? negotiated.serverMaxWindowBits : negotiated.clientMaxWindowBits;
      const bool mayLackValue = isOffer && !isServer;
      const uint8_t bits = mayLackValue && !value.has_value() ? uint8_t{15} : ReferenceWindowBits(value);
      if (bits == 0 || (!isOffer && isServer && bits > maxWindowBits)) {
        return std::nullopt;
      }
      maxWindowBits = std::min(maxWindowBits, bits);
    } else {
      return std::nullopt;
    }
  }
  return negotiated;
}

// The answer of a server to the offers of a client: the first acceptable one (RFC 7692 §5, §7.1).
std::optional<Negotiated> ReferenceAcceptOffer(std::string_view extensions, const DeflateConfig& config) {
  for (std::string_view offer : Split(extensions, ',')) {
    const std::optional<ExtensionParams> params = ReferenceDeflateParams(offer, false);
    if (!params.has_value()) {
      continue;
    }
    const Negotiated limits{
        config.serverMaxWindowBits,
        // Only for a client that accepts a limit on its window
        params->contains("client_max_window_bits") ? config.clientMaxWindowBits : uint8_t{15},
        config.serverNoContextTakeover,
        config.clientNoContextTakeover,
    };
    if (const std::optional<Negotiated> negotiated = ReferenceReadParams(*params, limits, true);
        negotiated.has_value()) {
      return negotiated;
    }
  }
  return std::nullopt;
}

// ---- The fuzzed configurations

struct DeflateSetup {
  bool enabled;
  int8_t compressionLevel;
  uint8_t serverMaxWindowBits;
  uint8_t clientMaxWindowBits;
  bool serverNoContextTakeover;
  bool clientNoContextTakeover;
  uint16_t minCompressSize;
};

DeflateConfig MakeDeflateConfig(const DeflateSetup& setup) {
  DeflateConfig config;
  config.enabled = setup.enabled;
  config.compressionLevel = setup.compressionLevel;
  config.serverMaxWindowBits = setup.serverMaxWindowBits;
  config.clientMaxWindowBits = setup.clientMaxWindowBits;
  config.serverNoContextTakeover = setup.serverNoContextTakeover;
  config.clientNoContextTakeover = setup.clientNoContextTakeover;
  config.minCompressSize = setup.minCompressSize;
  return config;
}

constexpr DeflateSetup kDefaultDeflate{true, 6, 15, 15, false, false, 16};

auto DeflateSetupDomain() {
  return fuzztest::StructOf<DeflateSetup>(fuzztest::Arbitrary<bool>(), fuzztest::InRange<int8_t>(0, 9),
                                          fuzztest::InRange<uint8_t>(8, 15), fuzztest::InRange<uint8_t>(8, 15),
                                          fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(),
                                          fuzztest::InRange<uint16_t>(16, 1000));
}

// ---- The 101 response of a server

using ResponseFields = std::map<std::string, std::string>;

// The header fields of a 101 response made of its status line and of its fields once each, alone.
ResponseFields ParseSwitchingProtocols(std::string_view response) {
  static constexpr std::string_view kStatusLine = "HTTP/1.1 101 Switching Protocols\r\n";
  ResponseFields fields;
  EXPECT_TRUE(response.starts_with(kStatusLine));
  response.remove_prefix(std::min(kStatusLine.size(), response.size()));
  while (!response.starts_with(http::CRLF)) {
    const std::size_t lineEnd = response.find(http::CRLF);
    const std::size_t colonPos = response.find(": ");
    if (lineEnd == std::string_view::npos || colonPos > lineEnd) {
      ADD_FAILURE() << "invalid line in " << ::testing::PrintToString(response);
      return fields;
    }
    EXPECT_TRUE(fields
                    .emplace(ToLower(response.substr(0, colonPos)),
                             std::string(response.substr(colonPos + 2U, lineEnd - colonPos - 2U)))
                    .second);
    response.remove_prefix(lineEnd + http::CRLF.size());
  }
  EXPECT_EQ(response, http::CRLF) << "bytes after the response";
  return fields;
}

std::string_view FieldOrEmpty(const ResponseFields& fields, const std::string& name) {
  const auto it = fields.find(name);
  return it == fields.end() ? std::string_view{} : it->second;
}

UpgradeResponseHeaders ToUpgradeHeaders(const ResponseFields& fields) {
  return {
      .upgrade = FieldOrEmpty(fields, "upgrade"),
      .connection = FieldOrEmpty(fields, "connection"),
      .accept = FieldOrEmpty(fields, "sec-websocket-accept"),
      .protocol = FieldOrEmpty(fields, "sec-websocket-protocol"),
      .extensions = FieldOrEmpty(fields, "sec-websocket-extensions"),
  };
}

// ---- The server side

// The header fields of an upgrade request, absent when not set.
struct UpgradeRequest {
  std::optional<std::string> upgrade;
  std::optional<std::string> connection;
  std::optional<std::string> version;
  std::optional<std::string> key;
  std::optional<std::string> protocols;
  std::optional<std::string> extensions;
};

// The value of a header field as the request parser gives it: without line end nor surrounding whitespace.
void MakeFieldValue(std::optional<std::string>& value) {
  if (value.has_value()) {
    std::erase_if(*value, [](char ch) { return ch == '\r' || ch == '\n' || ch == '\0'; });
    value = std::string(Trim(*value));
  }
}

bool IsValidKey(std::string_view key) {
  // The base64 encoding of 16 bytes (RFC 6455 §4.2.1).
  return key.size() == 24U && key.ends_with("==") && std::ranges::all_of(key.substr(0, 22), [](char ch) {
           return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '+' ||
                  ch == '/';
         });
}

// A version other than 13 is reported before an invalid key: the client learns the version to retry with (RFC 6455
// §4.4).
AcceptStatus ReferenceAcceptStatus(std::string_view upgradeValue, std::string_view connectionValue,
                                   const UpgradeRequest& request) {
  if (!ListHas(upgradeValue, "websocket") || !ListHas(connectionValue, "upgrade")) {
    return AcceptStatus::Invalid;
  }
  if (request.version != "13") {
    return AcceptStatus::UnsupportedVersion;
  }
  return IsValidKey(request.key.value_or("")) ? AcceptStatus::Accepted : AcceptStatus::Invalid;
}

// A server accepts the upgrade requests that RFC 6455 §4.2.1 allows, and only them, with a response selecting the
// subprotocol and the permessage-deflate parameters that its configuration allows, and the handler it makes uses them.
void ServerFollowsTheRfc(UpgradeRequest request, const DeflateSetup& deflateSetup,
                         const std::vector<std::string>& supportedProtocols, bool withFactory) {
  SvToSvMap headers;
  for (const auto& [name, pValue] : std::initializer_list<std::pair<std::string_view, std::optional<std::string>*>>{
           {http::Upgrade, &request.upgrade},
           {http::Connection, &request.connection},
           {SecWebSocketVersion, &request.version},
           {SecWebSocketKey, &request.key},
           {SecWebSocketProtocol, &request.protocols},
           {SecWebSocketExtensions, &request.extensions},
       }) {
    MakeFieldValue(*pValue);
    if (pValue->has_value()) {
      headers.emplace(name, **pValue);
    }
  }
  WebSocketEndpoint endpoint;
  endpoint.config.deflateConfig = MakeDeflateConfig(deflateSetup);
  for (const std::string& protocol : supportedProtocols) {
    endpoint.supportedProtocols.append(protocol);
  }
  bool factoryCalled = false;
  std::string factorySubprotocol;
  if (withFactory) {
    endpoint.factory = [&endpoint, &factoryCalled, &factorySubprotocol](const HttpRequestView&,
                                                                        std::string_view subprotocol) {
      factoryCalled = true;
      factorySubprotocol = subprotocol;
      return std::make_unique<WebSocketHandler>(endpoint.config);
    };
  }
  SharedDeflateStreams sharedStreams;
  const HttpRequestView view = test::HttpRequestViewTestAccess::Make();
  const upgrade::WebSocketAcceptResult result = upgrade::AcceptWebSocketUpgrade(view, headers, endpoint, sharedStreams);

  const std::string upgradeValue = request.upgrade.value_or("");
  const std::string connectionValue = request.connection.value_or("");
  if (HasQuotes(upgradeValue) || HasQuotes(connectionValue)) {
    return;
  }
  EXPECT_EQ(upgrade::DetectUpgradeTarget(upgradeValue) == ProtocolType::WebSocket, ListHas(upgradeValue, "websocket"));
  const AcceptStatus expectedStatus = ReferenceAcceptStatus(upgradeValue, connectionValue, request);
  ASSERT_EQ(result.status, expectedStatus) << (result.pErrorMessage == nullptr ? "" : result.pErrorMessage);
  EXPECT_EQ(result.pErrorMessage == nullptr, expectedStatus == AcceptStatus::Accepted);
  EXPECT_EQ(factoryCalled, withFactory && expectedStatus == AcceptStatus::Accepted);
  if (expectedStatus != AcceptStatus::Accepted) {
    EXPECT_EQ(result.handler, nullptr);
    EXPECT_TRUE(result.response.empty());
    return;
  }
  ASSERT_NE(result.handler, nullptr);
  const ResponseFields fields = ParseSwitchingProtocols(result.response);
  if (request.key == kKey) {
    EXPECT_EQ(FieldOrEmpty(fields, "sec-websocket-accept"), kAccept);
  }

  // The first supported subprotocol that the client offers, as the client spells it.
  const std::string protocolsValue = request.protocols.value_or("");
  const std::string_view selectedProtocol = FieldOrEmpty(fields, "sec-websocket-protocol");
  if (!HasQuotes(protocolsValue)) {
    const std::vector<std::string_view> offered = Split(protocolsValue, ',');
    const auto isOffered = [&offered](std::string_view protocol) {
      return std::ranges::any_of(
          offered, [protocol](std::string_view element) { return ToLower(element) == ToLower(protocol); });
    };
    const auto it = std::ranges::find_if(supportedProtocols, isOffered);
    EXPECT_EQ(ToLower(selectedProtocol), it == supportedProtocols.end() ? "" : ToLower(*it));
    EXPECT_TRUE(selectedProtocol.empty() || std::ranges::contains(offered, selectedProtocol));
    if (withFactory) {  // the factory gets it as the endpoint spells it
      EXPECT_EQ(factorySubprotocol, it == supportedProtocols.end() ? "" : *it);
    }
  }

  const std::string extensionsValue = request.extensions.value_or("");
  const std::string_view acceptedExtension = FieldOrEmpty(fields, "sec-websocket-extensions");
  EXPECT_EQ(result.handler->hasCompression(), !acceptedExtension.empty());
  EXPECT_TRUE(deflateSetup.enabled || acceptedExtension.empty());
  if (deflateSetup.enabled && !HasQuotes(extensionsValue)) {
    const std::optional<Negotiated> expected = ReferenceAcceptOffer(extensionsValue, endpoint.config.deflateConfig);
    ASSERT_EQ(acceptedExtension.empty(), !expected.has_value());
    if (expected.has_value()) {
      // What the response tells the client (a window of 32 KiB for the parameters left out).
      const std::optional<ExtensionParams> params = ReferenceDeflateParams(acceptedExtension, false);
      ASSERT_TRUE(params.has_value());
      EXPECT_EQ(ReferenceReadParams(*params, {15, 15, false, false}, false), expected);
    }
  }

  // The same response is valid for a client that made this offer.
  WebSocketConfig clientConfig;
  clientConfig.deflateConfig.enabled = deflateSetup.enabled;
  const UpgradeResponseValidation validation =
      ValidateUpgradeResponse(ToUpgradeHeaders(fields), *request.key, protocolsValue, clientConfig);
  EXPECT_TRUE(validation.valid()) << validation.pErrorMessage;
}

std::vector<std::string> HandshakeDictionary() {
  return {
      "websocket",
      "WebSocket",
      "upgrade",
      "Upgrade",
      "keep-alive",
      "h2c",
      "13",
      "chat",
      "graphql-ws",
      std::string(kKey),
      std::string(kAccept),
      std::string(kDeflateName),
      "server_no_context_takeover",
      "client_no_context_takeover",
      "server_max_window_bits",
      "client_max_window_bits",
      "=",
      "=8",
      "=15",
      "=\"10\"",
      "=08",
      "=16",
      "=256",
      "=264",
      ";",
      "; ",
      ",",
      ", ",
      " ",
      "\t",
  };
}

auto FieldValueDomain() { return fuzztest::String().WithDictionary(HandshakeDictionary()); }

auto ProtocolsDomain() {
  // Tokens (RFC 9110 §5.6.2)
  return fuzztest::VectorOf(fuzztest::OneOf(fuzztest::ElementOf<std::string>({"chat", "graphql-ws", "CHAT", "v1.json"}),
                                            fuzztest::StringOf(fuzztest::AlphaNumericChar()).WithMinSize(1)))
      .WithMaxSize(4);
}

UpgradeRequest ValidRequest(std::optional<std::string> protocols = {}, std::optional<std::string> extensions = {}) {
  return {"websocket", "Upgrade", "13", std::string(kKey), std::move(protocols), std::move(extensions)};
}

FUZZ_TEST(WebSocketHandshakeFuzz, ServerFollowsTheRfc)
    .WithDomains(fuzztest::StructOf<UpgradeRequest>(
                     fuzztest::OptionalOf(fuzztest::OneOf(fuzztest::Just(std::string("websocket")),
                                                          FieldValueDomain())),
                     fuzztest::OptionalOf(fuzztest::OneOf(fuzztest::Just(std::string("Upgrade")), FieldValueDomain())),
                     fuzztest::OptionalOf(fuzztest::OneOf(fuzztest::Just(std::string("13")), FieldValueDomain())),
                     fuzztest::OptionalOf(fuzztest::OneOf(fuzztest::Just(std::string(kKey)), FieldValueDomain())),
                     fuzztest::OptionalOf(FieldValueDomain()), fuzztest::OptionalOf(FieldValueDomain())),
                 DeflateSetupDomain(), ProtocolsDomain(), fuzztest::Arbitrary<bool>())
    .WithSeeds([] {
      const DeflateSetup smallWindows{true, 6, 9, 8, true, false, 16};
      const std::vector<std::string> protocols{"chat", "graphql-ws"};
      UpgradeRequest lists = ValidRequest(" , Graphql-WS,CHAT ,",
                                          "x-webkit, permessage-deflate; unknown, "
                                          "permessage-deflate; client_max_window_bits=10");
      lists.upgrade = "h2c, WebSocket";
      lists.connection = "keep-alive , upgrade";
      UpgradeRequest oldVersion = ValidRequest();
      oldVersion.version = "8";
      return std::vector<std::tuple<UpgradeRequest, DeflateSetup, std::vector<std::string>, bool>>{
          {ValidRequest("chat", "permessage-deflate"), kDefaultDeflate, protocols, false},
          {lists, smallWindows, protocols, true},
          {
              ValidRequest({},
                           "permessage-deflate; server_max_window_bits=8; client_max_window_bits; "
                           "server_no_context_takeover; client_no_context_takeover"),
              kDefaultDeflate,
              {},
              true,
          },
          {ValidRequest({}, "permessage-deflate; server_max_window_bits=\"10\""), smallWindows, {}, false},
          {ValidRequest({}, "permessage-deflate;"), smallWindows, {}, false},
          {oldVersion, kDefaultDeflate, {}, false},
          {UpgradeRequest{}, kDefaultDeflate, {}, false},
      };
    });

struct Authority {
  [[nodiscard]] std::string str() const { return port.has_value() ? host + ':' + std::to_string(*port) : host; }

  std::string host;
  std::optional<uint16_t> port;
};

// An origin is the one of the request when their scheme, host and port are the same (RFC 6454 §5), without case, the
// port being by default the one of the scheme. An https page may come through a proxy terminating TLS, but not a http
// one to a TLS connection.
void SameOriginFollowsTheRfc(const std::string& scheme, const Authority& origin, const Authority& host,
                             bool secureConnection) {
  const bool isHttps = ToLower(scheme) == "https";
  const uint16_t defaultPort = isHttps ? 443 : 80;
  const bool allowedScheme = isHttps || (!secureConnection && ToLower(scheme) == "http");
  const bool sameAuthority = ToLower(origin.host) == ToLower(host.host) &&
                             origin.port.value_or(defaultPort) == host.port.value_or(defaultPort);
  EXPECT_EQ(upgrade::IsSameOriginRequest(scheme + "://" + origin.str(), host.str(), secureConnection),
            allowedScheme && sameAuthority);
}

auto AuthorityDomain() {
  return fuzztest::StructOf<Authority>(
      fuzztest::OneOf(fuzztest::ElementOf<std::string>({
                          "example.com",
                          "Example.COM",
                          "example.com.evil.example",
                          "evil.example",
                          "[::1]",
                          "[::443]",
                      }),
                      fuzztest::StringOf(fuzztest::OneOf(fuzztest::AlphaNumericChar(), fuzztest::ElementOf({'.', '-'})))
                          .WithMinSize(1)),
      fuzztest::OptionalOf(
          fuzztest::OneOf(fuzztest::ElementOf<uint16_t>({80, 443, 8080, 8443}), fuzztest::Arbitrary<uint16_t>())));
}

FUZZ_TEST(WebSocketHandshakeFuzz, SameOriginFollowsTheRfc)
    .WithDomains(fuzztest::ElementOf<std::string>({"http", "https", "HTTPS", "ws", "chrome-extension", ""}),
                 AuthorityDomain(), AuthorityDomain(), fuzztest::Arbitrary<bool>());

// ---- The client side

// A client accepts the 101 responses that RFC 6455 §4.1 allows for its request, and only them, and compresses within
// the limits of the server and of its configuration.
void ClientFollowsTheRfc(UpgradeRequest response, const DeflateSetup& deflateSetup,
                         const std::string& offeredProtocols) {
  for (std::optional<std::string>* pValue :
       {&response.upgrade, &response.connection, &response.key, &response.protocols, &response.extensions}) {
    MakeFieldValue(*pValue);
  }
  const UpgradeResponseHeaders headers{
      .upgrade = response.upgrade.has_value() ? std::string_view(*response.upgrade) : std::string_view{},
      .connection = response.connection.has_value() ? std::string_view(*response.connection) : std::string_view{},
      .accept = response.key.has_value() ? std::string_view(*response.key) : std::string_view{},
      .protocol = response.protocols.has_value() ? std::string_view(*response.protocols) : std::string_view{},
      .extensions = response.extensions.has_value() ? std::string_view(*response.extensions) : std::string_view{},
  };
  WebSocketConfig config;
  config.deflateConfig = MakeDeflateConfig(deflateSetup);
  const UpgradeResponseValidation validation = ValidateUpgradeResponse(headers, kKey, offeredProtocols, config);
  if (validation.deflateParams.hasValue() && validation.valid()) {
    // As the zlib streams of the client expect them.
    EXPECT_TRUE(deflateSetup.enabled);
    for (const uint8_t bits :
         {validation.deflateParams.serverMaxWindowBits, validation.deflateParams.clientMaxWindowBits}) {
      EXPECT_TRUE(8 <= bits && bits <= 15);
    }
  }
  if (HasQuotes(headers.connection) || HasQuotes(headers.extensions) || HasQuotes(offeredProtocols)) {
    return;
  }

  bool expectedValid =
      ToLower(headers.upgrade) == "websocket" && ListHas(headers.connection, "upgrade") && headers.accept == kAccept &&
      (headers.protocol.empty() || std::ranges::contains(Split(offeredProtocols, ','), headers.protocol));
  std::optional<Negotiated> negotiated;
  for (std::string_view extension : Split(headers.extensions, ',')) {
    if (extension.empty() || !expectedValid) {
      continue;
    }
    const std::optional<ExtensionParams> params =
        deflateSetup.enabled && !negotiated.has_value() ? ReferenceDeflateParams(extension, true) : std::nullopt;
    if (params.has_value()) {
      // Without server_max_window_bits, the window of the server is of 32 KiB, whatever the client requested.
      const uint8_t serverMaxWindowBits =
          params->contains("server_max_window_bits") ? deflateSetup.serverMaxWindowBits : uint8_t{15};
      negotiated =
          ReferenceReadParams(*params, {serverMaxWindowBits, deflateSetup.clientMaxWindowBits, false, false}, false);
    }
    expectedValid = params.has_value() && negotiated.has_value();
  }
  ASSERT_EQ(validation.valid(), expectedValid) << (validation.valid() ? "" : validation.pErrorMessage);
  if (expectedValid) {
    ASSERT_EQ(validation.deflateParams.hasValue(), negotiated.has_value());
    if (negotiated.has_value()) {
      EXPECT_EQ(ToNegotiated(validation.deflateParams), *negotiated);
    }
  }
}

FUZZ_TEST(WebSocketHandshakeFuzz, ClientFollowsTheRfc)
    .WithDomains(fuzztest::StructOf<UpgradeRequest>(
                     fuzztest::OptionalOf(fuzztest::OneOf(fuzztest::Just(std::string("websocket")),
                                                          FieldValueDomain())),
                     fuzztest::OptionalOf(fuzztest::OneOf(fuzztest::Just(std::string("Upgrade")), FieldValueDomain())),
                     fuzztest::NullOpt<std::string>(),
                     fuzztest::OptionalOf(fuzztest::OneOf(fuzztest::Just(std::string(kAccept)), FieldValueDomain())),
                     fuzztest::OptionalOf(FieldValueDomain()), fuzztest::OptionalOf(FieldValueDomain())),
                 DeflateSetupDomain(), FieldValueDomain())
    .WithSeeds([] {
      const auto response = [](std::optional<std::string> protocol, std::optional<std::string> extensions) {
        return UpgradeRequest{
            "websocket", "Upgrade", {}, std::string(kAccept), std::move(protocol), std::move(extensions),
        };
      };
      const DeflateSetup smallWindows{true, 6, 9, 10, false, false, 16};
      return std::vector<std::tuple<UpgradeRequest, DeflateSetup, std::string>>{
          {response({}, {}), kDefaultDeflate, ""},
          {response("chat", "permessage-deflate"), kDefaultDeflate, "graphql-ws, chat"},
          {response("CHAT", {}), kDefaultDeflate, "chat"},
          {
              response({},
                       ", permessage-deflate; server_max_window_bits=9; client_max_window_bits=12; "
                       "server_no_context_takeover; client_no_context_takeover"),
              smallWindows,
              "",
          },
          {response({}, "permessage-deflate; server_max_window_bits=10"), smallWindows, ""},
          {response({}, "permessage-deflate; client_max_window_bits"), smallWindows, ""},
          {response({}, "permessage-deflate, permessage-deflate"), kDefaultDeflate, ""},
      };
    });

// ---- Both sides together

enum class ExchangeAction : uint8_t {
  SendText,
  SendBinary,
  SendPing,
  SendClose,  // with the code 'value'
  Transfer,   // the other endpoint receives 'value' bytes of the output of this one
};

constexpr uint8_t kNbExchangeActions = 5;

struct ExchangeStep {
  bool byClient;
  uint8_t action;
  uint16_t value;
  std::vector<Chunk> chunks;
};

struct ExchangeSetup {
  DeflateSetup client;
  DeflateSetup server;
  uint32_t maxMessageSize;  // of both
  bool withFactory;
};

// An endpoint of the exchange: what its application sent and received.
struct Endpoint {
  void setCallbacks() {
    WebSocketCallbacks callbacks;
    callbacks.onMessage = [this](std::span<const std::byte> payload, bool isBinary) {
      received.push_back(std::string(isBinary ? "binary " : "text ").append(AsStr(payload)));
    };
    callbacks.onPing = [this](std::span<const std::byte> payload) {
      received.push_back(std::string("ping ").append(AsStr(payload)));
    };
    callbacks.onPong = [this](std::span<const std::byte> payload) { pongs.emplace_back(AsStr(payload)); };
    callbacks.onClose = [this](CloseCode code, std::string_view reason) {
      const std::string close = CloseEntry(static_cast<uint16_t>(code), reason);
      received.push_back(close);
      if (!closeSent) {
        sent.push_back(close);  // the answer of the handler
        closeSent = true;
      }
    };
    callbacks.onError = [](CloseCode code, std::string_view message) {
      ADD_FAILURE() << "error " << static_cast<uint16_t>(code) << ' ' << message;
    };
    pHandler->setCallbacks(std::move(callbacks));
  }

  static std::string CloseEntry(uint16_t code, std::string_view reason) {
    return std::string("close ").append(std::to_string(code)).append(" ").append(reason);
  }

  // At most 'maxBytes' of the pending output, written.
  [[nodiscard]] RawChars write(std::size_t maxBytes) const {
    StringViewBuffer fragments;
    pHandler->getPendingOutputFragments(fragments);
    RawChars output;
    for (const std::string_view fragment : fragments) {
      output.append(fragment.substr(0, maxBytes - output.size()));
    }
    if (!output.empty()) {
      pHandler->onOutputWritten(output.size());
    }
    return output;
  }

  void read(std::string_view bytes) {
    input.append(bytes);
    const ExactBuffer buffer(input);
    const ProtocolProcessResult result = pHandler->processInput(buffer.bytes());
    input.erase(0, result.bytesConsumed);
    pHandler->releaseInput();
  }

  std::unique_ptr<WebSocketHandler> pHandler;
  std::string input;
  std::vector<std::string> sent;      // messages, Ping and Close frames
  std::vector<std::string> received;  // the ones of the other endpoint
  std::vector<std::string> pings;
  std::vector<std::string> pongs;
  bool closeSent{false};
};

// A client and a server agree on the compression whatever their configurations, then each one receives unchanged all
// that the other one sends, as long as the messages are not larger than maxMessageSize, and they close together.
void EndpointsAgree(const std::vector<ExchangeStep>& steps, const ExchangeSetup& setup) {
  WebSocketConfig clientConfig;
  clientConfig.isServerSide = false;
  clientConfig.maxMessageSize = setup.maxMessageSize;
  clientConfig.deflateConfig = MakeDeflateConfig(setup.client);
  WebSocketEndpoint serverEndpoint;
  serverEndpoint.config.maxMessageSize = setup.maxMessageSize;
  serverEndpoint.config.deflateConfig = MakeDeflateConfig(setup.server);
  if (setup.withFactory) {
    serverEndpoint.factory = [&serverEndpoint](const HttpRequestView&, std::string_view) {
      return std::make_unique<WebSocketHandler>(serverEndpoint.config);
    };
  }

  SvToSvMap headers;
  headers.emplace(http::Upgrade, UpgradeValue);
  headers.emplace(http::Connection, http::Upgrade);
  headers.emplace(SecWebSocketVersion, kWebSocketVersion);
  headers.emplace(SecWebSocketKey, kKey);
  char offer[kMaxDeflateOfferSize];
  if (setup.client.enabled) {
    const char* const pEnd = BuildDeflateOffer(clientConfig.deflateConfig, offer);
    headers.emplace(SecWebSocketExtensions, std::string_view(offer, pEnd));
  }
  SharedDeflateStreams sharedStreams;
  upgrade::WebSocketAcceptResult accepted =
      upgrade::AcceptWebSocketUpgrade(test::HttpRequestViewTestAccess::Make(), headers, serverEndpoint, sharedStreams);
  ASSERT_EQ(accepted.status, AcceptStatus::Accepted);
  const ResponseFields fields = ParseSwitchingProtocols(accepted.response);
  const UpgradeResponseValidation validation =
      ValidateUpgradeResponse(ToUpgradeHeaders(fields), kKey, {}, clientConfig);
  ASSERT_TRUE(validation.valid()) << validation.pErrorMessage;
  ASSERT_EQ(validation.deflateParams.hasValue(), accepted.handler->hasCompression());
  ASSERT_EQ(validation.deflateParams.hasValue(), setup.client.enabled && setup.server.enabled);

  Endpoint client;
  client.pHandler = std::make_unique<WebSocketHandler>(clientConfig, WebSocketCallbacks(), validation.deflateParams);
  Endpoint server;
  server.pHandler = std::move(accepted.handler);
  client.setCallbacks();
  server.setCallbacks();

  ContentGenerator generator;
  for (const ExchangeStep& step : steps) {
    Endpoint& sender = step.byClient ? client : server;
    Endpoint& receiver = step.byClient ? server : client;
    const auto action = static_cast<ExchangeAction>(step.action % kNbExchangeActions);
    if (action == ExchangeAction::Transfer) {
      receiver.read(sender.write(step.value));
      continue;
    }
    std::string content = generator.make(step.chunks, action != ExchangeAction::SendBinary);
    switch (action) {
      case ExchangeAction::SendText:
        if (content.size() <= setup.maxMessageSize && sender.pHandler->sendText(content)) {
          sender.sent.push_back("text " + content);
        }
        break;
      case ExchangeAction::SendBinary:
        if (content.size() <= setup.maxMessageSize && sender.pHandler->sendBinary(AsBytes(content))) {
          sender.sent.push_back("binary " + content);
        }
        break;
      case ExchangeAction::SendPing:
        content.resize(std::min(content.size(), kMaxControlFramePayload));
        if (sender.pHandler->sendPing(AsBytes(content))) {
          sender.sent.push_back("ping " + content);
          sender.pings.push_back(content);
        }
        break;
      default:
        if (sender.pHandler->sendClose(static_cast<CloseCode>(step.value), content)) {
          const ReferenceClose close = ReferenceParseClose(ReferenceClosePayload(step.value, content));
          sender.sent.push_back(Endpoint::CloseEntry(close.code, close.reason));
          sender.closeSent = true;
        }
        break;
    }
  }
  while (client.pHandler->hasPendingOutput() || server.pHandler->hasPendingOutput()) {
    server.read(client.write(std::numeric_limits<std::size_t>::max()));
    client.read(server.write(std::numeric_limits<std::size_t>::max()));
  }

  EXPECT_EQ(server.received, client.sent);
  EXPECT_EQ(client.received, server.sent);
  EXPECT_EQ(client.closeSent, server.closeSent);
  EXPECT_EQ(client.pHandler->isCloseComplete(), client.closeSent);
  EXPECT_EQ(server.pHandler->isCloseComplete(), server.closeSent);
  for (const Endpoint* pEndpoint : {&client, &server}) {
    EXPECT_TRUE(pEndpoint->input.empty());
    // Every Ping is answered, until the other endpoint closes.
    ASSERT_LE(pEndpoint->pongs.size(), pEndpoint->pings.size());
    EXPECT_TRUE(std::ranges::equal(pEndpoint->pongs, std::span(pEndpoint->pings).first(pEndpoint->pongs.size())));
    EXPECT_TRUE(pEndpoint->closeSent || pEndpoint->pongs.size() == pEndpoint->pings.size());
  }
}

FUZZ_TEST(WebSocketHandshakeFuzz, EndpointsAgree)
    .WithDomains(
        fuzztest::VectorOf(fuzztest::StructOf<ExchangeStep>(
                               fuzztest::Arbitrary<bool>(), fuzztest::InRange<uint8_t>(0, kNbExchangeActions - 1U),
                               fuzztest::OneOf(fuzztest::InRange<uint16_t>(0, 1100), fuzztest::Arbitrary<uint16_t>()),
                               ChunksDomain()))
            .WithMaxSize(16),
        fuzztest::StructOf<ExchangeSetup>(DeflateSetupDomain(), DeflateSetupDomain(),
                                          fuzztest::OneOf(fuzztest::Just(1U << 20U),
                                                          fuzztest::InRange<uint32_t>(1, 10000)),
                                          fuzztest::Arbitrary<bool>()))
    .WithSeeds([] {
      const auto step = [](bool byClient, ExchangeAction action, uint16_t value, std::vector<Chunk> chunks) {
        return ExchangeStep{byClient, static_cast<uint8_t>(action), value, std::move(chunks)};
      };
      const std::vector<ExchangeStep> steps{
          step(true, ExchangeAction::SendText, 0, {{"Hello", 5, 300}}),
          step(true, ExchangeAction::SendBinary, 0, {{"", 0, 5000}}),
          step(false, ExchangeAction::SendText, 0, {{"World", 250, 600}}),
          step(true, ExchangeAction::Transfer, 1000, {}),
          step(true, ExchangeAction::SendPing, 0, {{"ping", 0, 0}}),
          step(false, ExchangeAction::Transfer, 10, {}),
          step(true, ExchangeAction::Transfer, 10000, {}),
          step(false, ExchangeAction::SendBinary, 0, {{"", 32768, 34000}}),
          step(false, ExchangeAction::SendClose, 1001, {{"bye", 0, 0}}),
          step(true, ExchangeAction::SendText, 0, {{"late", 0, 0}}),
          step(true, ExchangeAction::SendClose, 1000, {}),
      };
      const DeflateSetup smallWindows{true, 1, 8, 8, false, false, 16};
      const DeflateSetup noContext{true, 9, 10, 12, true, true, 100};
      DeflateSetup disabled = kDefaultDeflate;
      disabled.enabled = false;
      return std::vector<std::tuple<std::vector<ExchangeStep>, ExchangeSetup>>{
          {steps, {kDefaultDeflate, kDefaultDeflate, 1U << 20U, false}},
          {steps, {kDefaultDeflate, smallWindows, 1U << 20U, true}},
          {steps, {smallWindows, kDefaultDeflate, 1U << 20U, false}},
          {steps, {noContext, kDefaultDeflate, 1U << 20U, true}},
          {steps, {kDefaultDeflate, noContext, 1U << 20U, false}},
          {steps, {disabled, kDefaultDeflate, 1U << 20U, true}},
          // An incompressible message of at most maxMessageSize, larger than that once compressed
          {{step(false, ExchangeAction::SendBinary, 0, {{"", 0, 4095}})}, {smallWindows, smallWindows, 4097, false}},
      };
    });

}  // namespace
}  // namespace aeronet::websocket::fuzz
