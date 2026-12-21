#include "aeronet/path-handler-entry.hpp"

#include <bit>
#include <cassert>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include "aeronet/cors-policy.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/path-handlers.hpp"

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/websocket-endpoint.hpp"
#endif

namespace aeronet {

namespace {

[[noreturn]] void ThrowHandlerConflict(std::string_view newKind, std::string_view existingKind) {
  throw std::logic_error(
      Format("Cannot register {} handler: {} handler already present for path+method", newKind, existingKind));
}

template <class Fn>
void ForEachMethodIdx(http::MethodBmp methodBmp, const Fn& fn) noexcept(noexcept(fn(http::MethodIdx{}))) {
  for (http::MethodBmp remaining = static_cast<http::MethodBmp>(methodBmp & http::kAllMethods); remaining != 0U;
       remaining = static_cast<http::MethodBmp>(remaining & (remaining - 1U))) {
    fn(static_cast<http::MethodIdx>(std::countr_zero(remaining)));
  }
}

// Passes a copy of 'src' to 'sink' without returning a reference to a parameter (each async slot owns an independent
// AsyncRequestHandler clone, while normal/streaming handlers are passed by const reference to copy directly).
template <class StoredT, class Sink>
void WithCopiedHandler(const StoredT& src, const Sink& sink) {
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  if constexpr (std::is_same_v<StoredT, SharedAsyncRequestHandler>) {
    sink(CloneAsyncRequestHandler(src));
  } else
#endif
  {
    sink(src);
  }
}

#ifdef AERONET_ENABLE_WEBSOCKET
std::unique_ptr<WebSocketEndpoint> CloneWebSocketEndpoint(const std::unique_ptr<WebSocketEndpoint>& endpoint) {
  return endpoint ? std::make_unique<WebSocketEndpoint>(*endpoint) : nullptr;
}
#endif

}  // namespace

template <>
struct PathHandlerEntry::SlotTraits<RequestHandler> {
  static constexpr std::string_view kName = "normal";
  static constexpr http::MethodBmp PathHandlerEntry::* kBmp = &PathHandlerEntry::_normalMethodBmp;
};

template <>
struct PathHandlerEntry::SlotTraits<StreamingHandler> {
  static constexpr std::string_view kName = "streaming";
  static constexpr http::MethodBmp PathHandlerEntry::* kBmp = &PathHandlerEntry::_streamingMethodBmp;
};

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
template <>
struct PathHandlerEntry::SlotTraits<SharedAsyncRequestHandler> {
  static constexpr std::string_view kName = "async";
  static constexpr http::MethodBmp PathHandlerEntry::* kBmp = &PathHandlerEntry::_asyncMethodBmp;
};
#endif

template <class Self, class Fn>
bool PathHandlerEntry::VisitSlot(Self& entry, http::MethodIdx methodIdx, const Fn& fn) {
  if (http::IsMethodIdxSet(entry._normalMethodBmp, methodIdx)) {
    fn(entry.template slotAs<RequestHandler>(methodIdx));
    return true;
  }
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  if (http::IsMethodIdxSet(entry._asyncMethodBmp, methodIdx)) {
    fn(entry.template slotAs<SharedAsyncRequestHandler>(methodIdx));
    return true;
  }
#endif
  if (http::IsMethodIdxSet(entry._streamingMethodBmp, methodIdx)) {
    fn(entry.template slotAs<StreamingHandler>(methodIdx));
    return true;
  }
  return false;
}

template <class StoredT, class Value>
void PathHandlerEntry::putSlot(http::MethodIdx methodIdx, Value&& value) {
  http::MethodBmp& targetBmp = this->*SlotTraits<StoredT>::kBmp;
  const http::MethodBmp localMethodBmp = http::MethodBmpFromIdx(methodIdx);
  StoredT& slot = slotAs<StoredT>(methodIdx);
  if ((localMethodBmp & targetBmp) != 0U) {
    // Replacing an existing async slot decrements its shared_ptr, keeping any suspended coroutine alive.
    slot = std::forward<Value>(value);
  } else {
    std::construct_at(&slot, std::forward<Value>(value));
    targetBmp |= localMethodBmp;
  }
}

template <PathHandlerEntry::SlotTransferMode kTransfer, PathHandlerEntry::SlotInitMode kInit, class Rhs>
void PathHandlerEntry::transferSlotsFrom(Rhs& rhs) {
  constexpr bool kIsMove = kTransfer == SlotTransferMode::Move;
  constexpr bool kIsConstruct = kInit == SlotInitMode::Construct;
  const http::MethodBmp activeBmp =
      kIsConstruct ? rhs.handlerMethodBmp() : static_cast<http::MethodBmp>(handlerMethodBmp() | rhs.handlerMethodBmp());

  ForEachMethodIdx(activeBmp, [this, &rhs](http::MethodIdx methodIdx) {
    const auto handleSlot = [this, methodIdx](auto& rhsSlot) {
      using StoredT = std::remove_cvref_t<decltype(rhsSlot)>;
      const auto write = [this, methodIdx](auto&& value) {
        if constexpr (kIsConstruct) {
          std::construct_at(&this->slotAs<StoredT>(methodIdx), std::forward<decltype(value)>(value));
          this->*SlotTraits<StoredT>::kBmp |= http::MethodBmpFromIdx(methodIdx);
        } else {
          if (!http::IsMethodIdxSet(this->*SlotTraits<StoredT>::kBmp, methodIdx)) {
            this->destroyIdx(methodIdx);
          }
          this->putSlot<StoredT>(methodIdx, std::forward<decltype(value)>(value));
        }
      };

      if constexpr (kIsMove) {
        write(std::move(rhsSlot));
        std::destroy_at(&rhsSlot);
      } else {
        WithCopiedHandler(rhsSlot, write);
      }
    };

    if constexpr (kIsConstruct) {
      VisitSlot(rhs, methodIdx, handleSlot);
    } else if (!VisitSlot(rhs, methodIdx, handleSlot)) {
      destroyIdx(methodIdx);
    }
  });

  if constexpr (kIsMove) {
    rhs._normalMethodBmp = 0U;
    rhs._streamingMethodBmp = 0U;
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    rhs._asyncMethodBmp = 0U;
#endif
  }
}

template <class StoredT, class InputT>
void PathHandlerEntry::assignHandler(http::MethodBmp methodBmp, InputT handler) {
  const http::MethodBmp maskedBmp = static_cast<http::MethodBmp>(methodBmp & http::kAllMethods);
  if (maskedBmp == 0U) {
    return;
  }
  assert((handlerMethodBmp() & maskedBmp) == 0U);

  const http::MethodIdx firstIdx = static_cast<http::MethodIdx>(std::countr_zero(maskedBmp));
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  if constexpr (std::is_same_v<StoredT, SharedAsyncRequestHandler>) {
    putSlot<StoredT>(firstIdx, std::make_shared<AsyncRequestHandler>(std::move(handler)));
  } else
#endif
  {
    putSlot<StoredT>(firstIdx, std::move(handler));
  }

  const StoredT& firstHandler = slotAs<StoredT>(firstIdx);
  const http::MethodBmp remainingBmp = static_cast<http::MethodBmp>(maskedBmp & (maskedBmp - 1U));
  ForEachMethodIdx(remainingBmp, [this, &firstHandler](http::MethodIdx methodIdx) {
    // Each method owns its own handler copy (or independent AsyncRequestHandler clone).
    WithCopiedHandler(firstHandler, [this, methodIdx](auto&& value) {
      this->putSlot<StoredT>(methodIdx, std::forward<decltype(value)>(value));
    });
  });
}

void PathHandlerEntry::checkHandlerKinds(const PathHandlerEntry& staged) const {
  ForEachMethodIdx(staged.handlerMethodBmp(), [this, &staged](http::MethodIdx methodIdx) {
    VisitSlot(staged, methodIdx, [this, methodIdx](const auto& newSlot) {
      using NewT = std::remove_cvref_t<decltype(newSlot)>;
      VisitSlot(*this, methodIdx, [](const auto& existingSlot) {
        using ExistingT = std::remove_cvref_t<decltype(existingSlot)>;
        if constexpr (!std::is_same_v<ExistingT, NewT>) {
          ThrowHandlerConflict(SlotTraits<NewT>::kName, SlotTraits<ExistingT>::kName);
        }
      });
    });
  });
}

void PathHandlerEntry::takeHandlers(PathHandlerEntry& staged) noexcept {
  ForEachMethodIdx(staged.handlerMethodBmp(), [this, &staged](http::MethodIdx methodIdx) {
    VisitSlot(staged, methodIdx, [this, methodIdx](auto& slot) {
      this->putSlot<std::remove_cvref_t<decltype(slot)>>(methodIdx, std::move(slot));
    });
  });
#ifdef AERONET_ENABLE_WEBSOCKET
  if (staged._websocketEndpoint) {
    _websocketEndpoint = std::move(staged._websocketEndpoint);
  }
#endif
}

PathHandlerEntry::PathHandlerEntry(const PathHandlerEntry& rhs)
    :
#ifdef AERONET_ENABLE_WEBSOCKET
      _websocketEndpoint(CloneWebSocketEndpoint(rhs._websocketEndpoint)),
#endif
      _corsPolicy(rhs._corsPolicy),
      _preMiddleware(rhs._preMiddleware),
      _postMiddleware(rhs._postMiddleware),
      _pathConfig(rhs._pathConfig),
      _configuredLimits(rhs._configuredLimits) {
  try {
    transferSlotsFrom<SlotTransferMode::Copy, SlotInitMode::Construct>(rhs);
  } catch (...) {
    destroyAll();
    throw;
  }
}

PathHandlerEntry::PathHandlerEntry(PathHandlerEntry&& rhs) noexcept
    :
#ifdef AERONET_ENABLE_WEBSOCKET
      _websocketEndpoint(std::move(rhs._websocketEndpoint)),
#endif
      _corsPolicy(std::move(rhs._corsPolicy)),
      _preMiddleware(std::move(rhs._preMiddleware)),
      _postMiddleware(std::move(rhs._postMiddleware)),
      _pathConfig(rhs._pathConfig),
      _configuredLimits(rhs._configuredLimits) {
  transferSlotsFrom<SlotTransferMode::Move, SlotInitMode::Construct>(rhs);
}

PathHandlerEntry& PathHandlerEntry::operator=(const PathHandlerEntry& rhs) {
  if (&rhs != this) [[likely]] {
#ifdef AERONET_ENABLE_WEBSOCKET
    _websocketEndpoint = CloneWebSocketEndpoint(rhs._websocketEndpoint);
#endif
    _corsPolicy = rhs._corsPolicy;
    _preMiddleware = rhs._preMiddleware;
    _postMiddleware = rhs._postMiddleware;
    _pathConfig = rhs._pathConfig;
    _configuredLimits = rhs._configuredLimits;
    transferSlotsFrom<SlotTransferMode::Copy, SlotInitMode::Assign>(rhs);
  }
  return *this;
}

PathHandlerEntry& PathHandlerEntry::operator=(PathHandlerEntry&& rhs) noexcept {
  if (&rhs != this) [[likely]] {
#ifdef AERONET_ENABLE_WEBSOCKET
    _websocketEndpoint = std::move(rhs._websocketEndpoint);
#endif
    _corsPolicy = std::move(rhs._corsPolicy);
    _preMiddleware = std::move(rhs._preMiddleware);
    _postMiddleware = std::move(rhs._postMiddleware);
    _pathConfig = rhs._pathConfig;
    _configuredLimits = rhs._configuredLimits;
    transferSlotsFrom<SlotTransferMode::Move, SlotInitMode::Assign>(rhs);
  }
  return *this;
}

PathHandlerEntry::~PathHandlerEntry() { destroyAll(); }

PathHandlerEntry& PathHandlerEntry::cors(CorsPolicy corsPolicy) {
  this->_corsPolicy = std::move(corsPolicy);
  return *this;
}

PathHandlerEntry& PathHandlerEntry::before(RequestMiddleware middleware) {
  _preMiddleware.emplace_back(std::move(middleware));
  return *this;
}

PathHandlerEntry& PathHandlerEntry::after(ResponseMiddleware middleware) {
  _postMiddleware.emplace_back(std::move(middleware));
  return *this;
}

void PathHandlerEntry::assignNormalHandler(http::MethodBmp methodBmp, RequestHandler handler) {
  assignHandler<RequestHandler>(methodBmp, std::move(handler));
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
void PathHandlerEntry::assignAsyncHandler(http::MethodBmp methodBmp, AsyncRequestHandler handler) {
  assignHandler<SharedAsyncRequestHandler>(methodBmp, std::move(handler));
}
#endif

void PathHandlerEntry::assignStreamingHandler(http::MethodBmp methodBmp, StreamingHandler handler) {
  assignHandler<StreamingHandler>(methodBmp, std::move(handler));
}

void PathHandlerEntry::destroyAll() noexcept {
  ForEachMethodIdx(handlerMethodBmp(), [this](http::MethodIdx methodIdx) noexcept { destroyIdx(methodIdx); });
}

void PathHandlerEntry::destroyIdx(http::MethodIdx methodIdx) noexcept {
  VisitSlot(*this, methodIdx, [this, methodIdx](auto& slot) noexcept {
    using StoredT = std::remove_cvref_t<decltype(slot)>;
    std::destroy_at(&slot);
    this->*SlotTraits<StoredT>::kBmp ^= http::MethodBmpFromIdx(methodIdx);
  });
}

#ifdef AERONET_ENABLE_WEBSOCKET
void PathHandlerEntry::assignWebSocketEndpoint(WebSocketEndpoint endpoint) {
  _websocketEndpoint = std::make_unique<WebSocketEndpoint>(std::move(endpoint));
}
#endif

}  // namespace aeronet
