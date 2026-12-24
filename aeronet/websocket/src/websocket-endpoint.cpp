#include "aeronet/websocket-endpoint.hpp"

#include <memory>
#include <string_view>
#include <utility>

#include "aeronet/websocket-config.hpp"
#include "aeronet/websocket-handler.hpp"

namespace aeronet {

WebSocketEndpoint WebSocketEndpoint::WithConfigAndCallbacks(websocket::WebSocketConfig config,
                                                            websocket::WebSocketCallbacks callbacks) {
  WebSocketEndpoint ep;
  ep.config = config;
  ep.factory = [cfg = std::move(config), cb = std::move(callbacks)](const HttpRequestView& /*request*/,
                                                                    std::string_view /*subprotocol*/) {
    return std::make_unique<websocket::WebSocketHandler>(cfg, cb);
  };
  return ep;
}

}  // namespace aeronet
