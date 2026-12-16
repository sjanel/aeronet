#include "aeronet/upgrade-handler.hpp"

#include <cstddef>
#include <exception>
#include <memory>
#include <string_view>
#include <utility>

#include "aeronet/concatenated-strings.hpp"
#include "aeronet/header-write.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-value-reverse-tokens-iterator.hpp"
#include "aeronet/log.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/websocket-config.hpp"
#include "aeronet/websocket-constants.hpp"
#include "aeronet/websocket-endpoint.hpp"
#include "aeronet/websocket-handler.hpp"
#include "aeronet/websocket-upgrade.hpp"

#ifdef AERONET_ENABLE_ZLIB
#include "aeronet/ndigits.hpp"
#include "aeronet/websocket-deflate.hpp"
#endif

namespace aeronet {

namespace {

// The element of a comma-separated list (RFC 9110 §5.6.1) equal to 'token', compared case-insensitively: a view of the
// list, trimmed of whitespace, empty if there is none.
[[nodiscard]] std::string_view FindListElement(std::string_view list, std::string_view token) {
  for (http::HeaderValueReverseTokensIterator it(list); it.hasNext();) {
    const std::string_view element = it.next();
    if (CaseInsensitiveEqual(element, token)) {
      return element;
    }
  }
  return {};
}

[[nodiscard]] bool ListContains(std::string_view list, std::string_view token) {
  return !FindListElement(list, token).empty();
}

// Select the first subprotocol of the server (in its preference order) that the client offers, compared
// case-insensitively, in both spellings: the client's one, a view of 'offered', is the one of the response, which the
// client compares with its offer byte for byte (RFC 6455 §4.1).
void NegotiateSubprotocol(std::string_view offered, const ConcatenatedStrings& supported,
                          UpgradeValidationResult& result) {
  for (const std::string_view serverProto : supported) {
    if (const std::string_view clientProto = FindListElement(offered, serverProto); !clientProto.empty()) {
      result.selectedProtocol = clientProto;
      result.supportedProtocol = serverProto;
      return;
    }
  }
}

#ifdef AERONET_ENABLE_ZLIB
// Negotiate permessage-deflate: the first acceptable offer of the Sec-WebSocket-Extensions header, in the client's
// order of preference (RFC 7692 §5), empty if there is none. Read from the end of the list, it is the last one found (a
// client sends a few offers at most).
[[nodiscard]] websocket::DeflateNegotiatedParams NegotiateDeflate(const SvToSvMap& headers,
                                                                  const websocket::DeflateConfig& deflateConfig) {
  websocket::DeflateNegotiatedParams negotiated;
  if (const auto it = headers.find(websocket::SecWebSocketExtensions); it != headers.end()) {
    for (http::HeaderValueReverseTokensIterator offers(it->second); offers.hasNext();) {
      const websocket::DeflateNegotiatedParams params = websocket::ParseDeflateOffer(offers.next(), deflateConfig);
      if (params.hasValue()) {
        negotiated = params;
      }
    }
  }
  return negotiated;
}
#endif

}  // namespace

namespace upgrade {

bool ConnectionContainsUpgrade(std::string_view connectionValue) {
  return ListContains(connectionValue, http::Upgrade);
}

UpgradeValidationResult ValidateWebSocketUpgrade(const SvToSvMap& headers, const WebSocketUpgradeConfig& config) {
  UpgradeValidationResult result;

  // Check Upgrade header
  auto it = headers.find(http::Upgrade);
  if (it == headers.end()) {
    result.pErrorMessage = "Missing Upgrade header";
    return result;
  }

  // A list of protocols, in the client's order of preference (RFC 9110 §7.8): the server picks websocket among them.
  if (!ListContains(it->second, websocket::UpgradeValue)) {
    result.pErrorMessage = "Upgrade header does not contain 'websocket'";
    return result;
  }

  // Check Connection header contains "upgrade"
  it = headers.find(http::Connection);
  if (it == headers.end() || !ConnectionContainsUpgrade(it->second)) {
    result.pErrorMessage = "Connection header does not contain 'upgrade'";
    return result;
  }

  // Check Sec-WebSocket-Version
  it = headers.find(websocket::SecWebSocketVersion);
  if (it == headers.end()) {
    result.pErrorMessage = "Missing Sec-WebSocket-Version header";
    result.unsupportedVersion = true;
    return result;
  }

  if (it->second != websocket::kWebSocketVersion) {
    result.pErrorMessage = "Unsupported Sec-WebSocket-Version (expected 13)";
    result.unsupportedVersion = true;
    return result;
  }

  // Check Sec-WebSocket-Key
  it = headers.find(websocket::SecWebSocketKey);
  if (it == headers.end()) {
    result.pErrorMessage = "Missing Sec-WebSocket-Key header";
    return result;
  }

  const auto key = it->second;
  if (!IsValidWebSocketKey(key)) {
    result.pErrorMessage = "Invalid Sec-WebSocket-Key format";
    return result;
  }

  // Compute Sec-WebSocket-Accept
  result.secWebSocketAccept = ComputeWebSocketAccept(key);

  // Parse and negotiate Sec-WebSocket-Protocol
  it = headers.find(websocket::SecWebSocketProtocol);
  if (it != headers.end() && !it->second.empty()) {
    // Negotiate subprotocol if server supports any
    NegotiateSubprotocol(it->second, config.supportedProtocols, result);
  }

#ifdef AERONET_ENABLE_ZLIB
  // Negotiate permessage-deflate if compression is enabled
  if (config.deflateConfig.enabled) {
    result.deflateParams = NegotiateDeflate(headers, config.deflateConfig);
  }
#endif

  result.targetProtocol = ProtocolType::WebSocket;
  return result;
}

ProtocolType DetectUpgradeTarget(std::string_view upgradeHeaderValue) {
  // "h2c" is intentionally not an upgrade target (RFC 9113 §3.1 deprecated it): such requests stay on HTTP/1.1.
  if (ListContains(upgradeHeaderValue, websocket::UpgradeValue)) {
    return ProtocolType::WebSocket;
  }

  return ProtocolType::Http11;
}

namespace {

constexpr std::string_view kSwitchingProtocolsHttp11HeaderLine = "HTTP/1.1 101 Switching Protocols\r\n";

}  // namespace

bool IsSameOriginRequest(std::string_view origin, std::string_view host, bool secureConnection) {
  if (origin.empty()) {
    return true;
  }
  static constexpr std::string_view kSchemeSep = "://";
  const auto schemeEnd = origin.find(kSchemeSep);
  if (schemeEnd == std::string_view::npos) {
    return false;  // "null" (opaque origin) or malformed
  }
  const std::string_view scheme = origin.substr(0, schemeEnd);
  std::string_view defaultPort;
  if (CaseInsensitiveEqual(scheme, "https")) {
    // Over a plain connection, the scheme of the pages served by a reverse proxy terminating TLS: browsers do not let
    // an https page open a ws:// connection itself.
    defaultPort = ":443";
  } else if (!secureConnection && CaseInsensitiveEqual(scheme, "http")) {
    // Not over TLS: a page served over plain HTTP, whose content a network attacker can alter, is another origin than
    // the TLS endpoint, whose cookies the browser would attach.
    defaultPort = ":80";
  } else {
    return false;
  }
  const auto withoutDefaultPort = [defaultPort](std::string_view authority) {
    if (authority.ends_with(defaultPort)) {
      authority.remove_suffix(defaultPort.size());
    }
    return authority;
  };
  return CaseInsensitiveEqual(withoutDefaultPort(origin.substr(schemeEnd + kSchemeSep.size())),
                              withoutDefaultPort(host));
}

namespace {
std::size_t ComputeWebSocketUpgradeResponseSize(const UpgradeValidationResult& validationResult) {
  std::size_t responseSz = kSwitchingProtocolsHttp11HeaderLine.size() +
                           http::HeaderSize(http::Upgrade.size(), websocket::UpgradeValue.size()) +
                           http::HeaderSize(http::Connection.size(), http::Upgrade.size()) +
                           http::HeaderSize(websocket::SecWebSocketAccept.size(), aeronet::B64EncodedSha1::size());

  if (!validationResult.selectedProtocol.empty()) {
    responseSz += http::HeaderSize(websocket::SecWebSocketProtocol.size(), validationResult.selectedProtocol.size());
  }
#ifdef AERONET_ENABLE_ZLIB
  if (validationResult.deflateParams.hasValue()) {
    const auto& params = validationResult.deflateParams;
    const auto valueSize =
        ComputeDeflateResponseSize(params, ndigits(params.serverMaxWindowBits), ndigits(params.clientMaxWindowBits));

    responseSz += websocket::SecWebSocketExtensions.size() + http::HeaderSep.size() + valueSize + http::CRLF.size();
  }
#endif
  return responseSz + http::CRLF.size();
}

// Build raw HTTP response: "HTTP/1.1 101 Switching Protocols\r\n" + headers + "\r\n"
char* BuildWebSocketUpgradeResponse(const UpgradeValidationResult& validationResult, char* pData) {
  // Status line
  pData = AppendFixed<kSwitchingProtocolsHttp11HeaderLine>(pData);

  // Headers
  pData = WriteHeaderCRLF(http::Upgrade, websocket::UpgradeValue, pData);
  pData = WriteHeaderCRLF(http::Connection, http::Upgrade, pData);
  pData = WriteHeaderCRLF(websocket::SecWebSocketAccept, validationResult.secWebSocketAccept.view(), pData);

  if (!validationResult.selectedProtocol.empty()) {
    pData = WriteHeaderCRLF(websocket::SecWebSocketProtocol, validationResult.selectedProtocol, pData);
  }

#ifdef AERONET_ENABLE_ZLIB
  // Include negotiated extensions
  if (validationResult.deflateParams.hasValue()) {
    pData = AppendFixed<websocket::SecWebSocketExtensions>(pData);
    pData = AppendFixed<http::HeaderSep>(pData);
    pData = websocket::BuildDeflateResponse(validationResult.deflateParams, pData);
    pData = AppendFixed<http::CRLF>(pData);
  }
#endif

  return AppendFixed<http::CRLF>(pData);
}

}  // namespace

WebSocketAcceptResult AcceptWebSocketUpgrade(const HttpRequestView& request, const SvToSvMap& requestHeaders,
                                             const WebSocketEndpoint& endpoint
#ifdef AERONET_ENABLE_ZLIB
                                             ,
                                             websocket::SharedDeflateStreams& sharedStreams
#endif
) {
  WebSocketAcceptResult result;
#ifdef AERONET_ENABLE_ZLIB
  WebSocketUpgradeConfig upgradeConfig{endpoint.supportedProtocols, endpoint.config.deflateConfig};
  if (endpoint.factory) {
    // The handler of the factory, created once the request is known to be valid, decides of the compression.
    upgradeConfig.deflateConfig.enabled = false;
  }
#else
  const WebSocketUpgradeConfig upgradeConfig{endpoint.supportedProtocols};
#endif
  UpgradeValidationResult validation = ValidateWebSocketUpgrade(requestHeaders, upgradeConfig);
  if (!validation.valid()) {
    result.pErrorMessage = validation.pErrorMessage;
    result.status = validation.unsupportedVersion ? WebSocketAcceptResult::Status::UnsupportedVersion
                                                  : WebSocketAcceptResult::Status::Invalid;
    return result;
  }

  if (endpoint.factory) {
    try {
      result.handler = endpoint.factory(request, validation.supportedProtocol);
    } catch (const std::exception& ex) {
      log::error("Exception in WebSocket handler factory: {}", ex.what());
      result.status = WebSocketAcceptResult::Status::Failed;
      return result;
    } catch (...) {
      log::error("Unknown exception in WebSocket handler factory");
      result.status = WebSocketAcceptResult::Status::Failed;
      return result;
    }
    if (!result.handler) {
      result.status = WebSocketAcceptResult::Status::Refused;
      return result;
    }
#ifdef AERONET_ENABLE_ZLIB
    // The extension is offered in the response only if the handler supports it: its configuration, not the one of the
    // endpoint, is the one it was made with.
    const websocket::DeflateConfig& handlerDeflateConfig = result.handler->config().deflateConfig;
    if (handlerDeflateConfig.enabled) {
      validation.deflateParams = NegotiateDeflate(requestHeaders, handlerDeflateConfig);
      if (validation.deflateParams.hasValue() && !result.handler->hasCompression()) {
        // Compression was negotiated but the handler was created without it.
        result.handler->enableCompression(validation.deflateParams, &sharedStreams);
      }
    }
#endif
  } else {
    websocket::WebSocketConfig config = endpoint.config;
    config.isServerSide = true;
#ifdef AERONET_ENABLE_ZLIB
    result.handler = std::make_unique<websocket::WebSocketHandler>(std::move(config), websocket::WebSocketCallbacks(),
                                                                   validation.deflateParams, &sharedStreams);
#else
    result.handler = std::make_unique<websocket::WebSocketHandler>(std::move(config));
#endif
  }

  result.response.ensureAvailableCapacity(ComputeWebSocketUpgradeResponseSize(validation));
  result.response.setEnd(BuildWebSocketUpgradeResponse(validation, result.response.data()));
  return result;
}

}  // namespace upgrade

}  // namespace aeronet
