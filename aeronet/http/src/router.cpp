#include "aeronet/router.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <ostream>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "aeronet/compiler-config.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/hash-map.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/log.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/memory-utils.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/path-param-capture.hpp"
#include "aeronet/route-constraint.hpp"
#include "aeronet/route-group.hpp"
#include "aeronet/router-config.hpp"

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/websocket-endpoint.hpp"
#endif

namespace aeronet {
namespace {

constexpr std::string_view kEscapedOpenBrace = "{{";
constexpr std::string_view kEscapedCloseBrace = "}}";
constexpr std::string_view kCatchAllSuffix = "/*";

[[noreturn]] void ThrowEmptyPath() { throw std::invalid_argument("Path cannot be empty"); }

AERONET_ALWAYS_INLINE bool MayNormalizeHasTrailingSlash(RouterConfig::TrailingSlashPolicy policy,
                                                        std::string_view& path) {
  const auto sz = path.size();
  if (sz == 0) [[unlikely]] {
    ThrowEmptyPath();
  }
  const bool pathHasTrailingSlash = sz > 1U && path.back() == '/';
  if (policy == RouterConfig::TrailingSlashPolicy::Strict) {
    return pathHasTrailingSlash;
  }
  path.remove_suffix(static_cast<std::string_view::size_type>(pathHasTrailingSlash));
  return pathHasTrailingSlash;
}

void Indent(std::ostream& os, int depth) {
  for (int i = 0; i < depth; ++i) {
    os << "│   ";
  }
}

}  // namespace

Router::Router(const Router& other)
    : _config(other._config),
      _handler(other._handler),
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
      _asyncHandler(CloneAsyncRequestHandler(other._asyncHandler)),
#endif
      _streamingHandler(other._streamingHandler),
      _globalPreMiddleware(other._globalPreMiddleware),
      _globalPostMiddleware(other._globalPostMiddleware),
      _routesMethodBmp(other._routesMethodBmp) {
  cloneNodesFrom(other);
}

Router& Router::operator=(const Router& other) {
  if (this != &other) [[likely]] {
    _config = other._config;
    _handler = other._handler;
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    _asyncHandler = CloneAsyncRequestHandler(other._asyncHandler);
#endif
    _streamingHandler = other._streamingHandler;
    _globalPreMiddleware = other._globalPreMiddleware;
    _globalPostMiddleware = other._globalPostMiddleware;
    _routesMethodBmp = other._routesMethodBmp;

    cloneNodesFrom(other);
  }
  return *this;
}

Router::~Router() = default;

Router::RoutingResult::RoutingResult(Handler handler, HandlerKind handlerKind, bool methodNotAllowed,
                                     const PathHandlerEntry* pPathEntry, const PathEntryConfig* pPathConfig,
                                     std::span<const PathParamCapture> pathParams,
                                     const CorsPolicy* pCorsPolicy) noexcept
    : _handler(handler),
      _pPathEntry(pPathEntry),
      _pPathConfig(pPathConfig),
      _pPathParams(pathParams.data()),
      _pCorsPolicy(pCorsPolicy),
      _nbPathParams(static_cast<uint32_t>(pathParams.size())),
      _handlerKind(handlerKind),
      _methodNotAllowed(methodNotAllowed) {}

void Router::addRequestMiddleware(RequestMiddleware middleware) {
  _globalPreMiddleware.emplace_back(std::move(middleware));
}

void Router::addResponseMiddleware(ResponseMiddleware middleware) {
  _globalPostMiddleware.emplace_back(std::move(middleware));
}

void Router::setDefault(RequestHandler handler) {
  _handler = std::move(handler);
  if (_streamingHandler) {
    log::warn("Overwriting existing default streaming handler with normal handler");
    _streamingHandler = {};
  }
}

void Router::setDefault(StreamingHandler handler) {
  _streamingHandler = std::move(handler);
  if (_handler) {
    log::warn("Overwriting existing default handler with streaming handler");
    _handler = {};
  }
}

PathHandlerEntry& Router::setPath(http::MethodBmp methods, std::string_view path, RequestHandler handler) {
  return setPathInternal(methods, path, std::move(handler));
}

PathHandlerEntry& Router::setPath(http::Method method, std::string_view path, RequestHandler handler) {
  return setPathInternal(static_cast<http::MethodBmp>(method), path, std::move(handler));
}

PathHandlerEntry& Router::setPath(http::MethodBmp methods, std::string_view path, StreamingHandler handler) {
  return setPathInternal(methods, path, std::move(handler));
}

PathHandlerEntry& Router::setPath(http::Method method, std::string_view path, StreamingHandler handler) {
  return setPathInternal(static_cast<http::MethodBmp>(method), path, std::move(handler));
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
PathHandlerEntry& Router::setPath(http::MethodBmp methods, std::string_view path, AsyncRequestHandler handler) {
  return setPathInternal(methods, path, std::move(handler));
}

PathHandlerEntry& Router::setPath(http::Method method, std::string_view path, AsyncRequestHandler handler) {
  return setPathInternal(static_cast<http::MethodBmp>(method), path, std::move(handler));
}
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
PathHandlerEntry& Router::setWebSocket(std::string_view path, WebSocketEndpoint endpoint) {
  // An endpoint is reached by its upgrade request, a GET, which only supportedMethods() reports (no handler).
  return setPathInternal(static_cast<http::MethodBmp>(http::Method::GET), path, std::move(endpoint));
}
#endif

// ============================================================================
// Radix Tree Helper Functions
// ============================================================================

namespace {

struct EscapedPrefixMatch {
  std::size_t patternLen;
  std::size_t textLen;
};

// Longest common prefix of a raw route pattern and the unescaped text of a static radix node.
// An escaped '{{' or '}}' of the pattern matches a single brace of the text, and a parameter matches nothing,
// so the pattern is never cut inside an escape and its remainder starts with an intact parameter.
EscapedPrefixMatch EscapedCommonPrefix(std::string_view pattern, std::string_view text) noexcept {
  std::size_t patternPos = 0;
  std::size_t textPos = 0;
  for (; patternPos < pattern.size() && textPos < text.size(); ++textPos) {
    const char ch = pattern[patternPos];
    if (ch != text[textPos]) {
      break;
    }
    const bool escaped = (ch == '{' || ch == '}') && patternPos + 1U < pattern.size() && pattern[patternPos + 1U] == ch;
    if (ch == '{' && !escaped) {
      break;
    }
    patternPos += escaped ? 2U : 1U;
  }
  return {.patternLen = patternPos, .textLen = textPos};
}

// Tells whether the raw pattern starts with a parameter placeholder (and not with an escaped '{{').
bool StartsWithParam(std::string_view pattern) noexcept {
  return pattern.starts_with('{') && !pattern.starts_with(kEscapedOpenBrace);
}

struct ParamBraceMatch {
  std::size_t closePos{std::string_view::npos};
  std::size_t colonPos{std::string_view::npos};
};

// Locate the closing '}' (and optional constraint separator ':') for a parameter placeholder
// starting at openPos (where text[openPos] == '{').
// Before ':', '}}' is treated as an escaped '}' inside the parameter name.
// After ':', brace depth is tracked so regex quantifiers such as {n} or {m,n} stay balanced.
ParamBraceMatch FindClosingParamBrace(std::string_view text, std::size_t openPos) noexcept {
  assert(openPos < text.size());
  assert(text[openPos] == '{');

  for (std::size_t pos = openPos + 1U; pos < text.size(); ++pos) {
    const char ch = text[pos];
    if (ch == ':') {
      int depth = 1;
      for (std::size_t constraintPos = pos + 1U; constraintPos < text.size(); ++constraintPos) {
        if (text[constraintPos] == '{') {
          ++depth;
        } else if (text[constraintPos] == '}') {
          --depth;
          if (depth == 0) {
            return {.closePos = constraintPos, .colonPos = pos};
          }
        }
      }
      return {};
    }
    if (ch == '}') {
      if (pos + 1U < text.size() && text[pos + 1U] == '}') {
        ++pos;
        continue;
      }
      return {.closePos = pos, .colonPos = std::string_view::npos};
    }
  }
  return {};
}

// Extract the constraint pattern from a segment path like "{name:pattern}..." or "{name}..."
// Returns the constraint pattern text (empty if unconstrained).
std::string_view ExtractConstraintPattern(std::string_view segPath) noexcept {
  const auto [closePos, colonPos] = FindClosingParamBrace(segPath, 0U);
  assert(closePos != std::string_view::npos);
  if (colonPos == std::string_view::npos) {
    return {};
  }
  assert(colonPos < closePos);
  return segPath.substr(colonPos + 1U, closePos - colonPos - 1U);
}

// Position of the first parameter placeholder of the raw pattern (escaped '{{' skipped), or npos.
std::size_t FindParam(std::string_view path) noexcept {
  for (std::size_t pos = 0; pos + 1U < path.size(); ++pos) {
    if (path[pos] == '{') {
      if (path[pos + 1U] != '{') {
        return pos;
      }
      ++pos;
    }
  }
  return std::string_view::npos;
}

}  // namespace

Router::ParsedPattern Router::ParsePattern(std::string_view path) {
  assert(!path.empty());
  if (path.front() != '/') {
    throw std::invalid_argument("Router paths must begin with '/'");
  }

  ParsedPattern parsed;
  bool sawNamed = false;
  bool sawUnnamed = false;
  uint32_t paramIdx = 0;

  for (std::size_t pos = 1U; pos < path.size();) {
    const std::size_t nextSlash = path.find('/', pos);
    const std::string_view segment =
        nextSlash == std::string_view::npos ? path.substr(pos) : path.substr(pos, nextSlash - pos);

    if (segment.empty()) {
      throw std::invalid_argument("Router path contains empty segment");
    }

    if (segment == "*") {
      if (nextSlash != std::string_view::npos) {
        // * alone in a non-terminal segment: treat as literal, not a wildcard.
        // This is consistent with the new behavior where * is a wildcard only if
        // it's the sole character of a terminal segment.
        // Continue processing as a normal literal segment.
      } else {
        // * alone in a terminal segment: this is a wildcard
        parsed.route.hasWildcard = true;
        break;
      }
    }

    // Check for params in this segment
    bool previousWasParam = false;
    for (std::size_t idx = 0; idx < segment.size();) {
      // Handle escaped braces
      if (segment.compare(idx, kEscapedOpenBrace.size(), kEscapedOpenBrace) == 0) {
        idx += kEscapedOpenBrace.size();
        previousWasParam = false;
        continue;
      }
      if (segment.compare(idx, kEscapedCloseBrace.size(), kEscapedCloseBrace) == 0) {
        idx += kEscapedCloseBrace.size();
        continue;
      }

      if (segment[idx] != '{') {
        ++idx;
        previousWasParam = false;
        continue;
      }

      const auto [closePos, colonPos] = FindClosingParamBrace(segment, idx);
      if (closePos == std::string_view::npos) {
        throw std::invalid_argument("Unterminated '{' in router pattern");
      }

      if (previousWasParam) {
        throw std::invalid_argument("Consecutive parameters without separator are not allowed");
      }
      previousWasParam = true;

      std::string_view paramName;
      std::string_view constraintPattern;
      if (colonPos != std::string_view::npos) {
        paramName = segment.substr(idx + 1U, colonPos - idx - 1U);
        constraintPattern = segment.substr(colonPos + 1U, closePos - colonPos - 1U);
      } else {
        paramName = segment.substr(idx + 1U, closePos - idx - 1U);
      }

      // Reject nested braces in param names (only allowed in constraint patterns).
      // Delimiter scanning above guarantees no unescaped '}' can appear in paramName:
      // any '}' before closePos is either part of an escaped '}}' pair or the delimiter itself.
      if (paramName.contains('{')) {
        throw std::invalid_argument("Invalid character in parameter name");
      }

      if (paramName.empty()) {
        sawUnnamed = true;
        parsed.route.paramNames.append(paramIdx);
      } else {
        sawNamed = true;
        parsed.route.paramNames.append(paramName);
      }

      // Compile constraint (empty pattern = unconstrained)
      parsed.paramConstraints.emplace_back(constraintPattern);

      ++paramIdx;
      idx = closePos + 1U;
    }

    if (nextSlash == std::string_view::npos) {
      break;
    }
    pos = nextSlash + 1U;
  }

  if (sawNamed && sawUnnamed) {
    throw std::invalid_argument("Cannot mix named and unnamed parameters in a single path pattern");
  }

  return parsed;
}

// Increment child priority and reorder if needed, returns new position
std::size_t Router::RadixNode::incrementChildPrio(std::size_t pos) {
  assert(pos < indices.size());

  ++children[static_cast<uint32_t>(pos)]->priority;
  const uint32_t prio = children[static_cast<uint32_t>(pos)]->priority;

  // Move to front while priority is higher than predecessor
  std::size_t newPos = pos;
  while (newPos > 0 && children[static_cast<uint32_t>(newPos - 1)]->priority < prio) {
    std::swap(children[static_cast<uint32_t>(newPos - 1)], children[static_cast<uint32_t>(newPos)]);
    --newPos;
  }

  // Update indices string if position changed
  if (newPos < pos) {
    // Move element at pos to newPos (shift right)
    std::rotate(indices.begin() + static_cast<std::ptrdiff_t>(newPos),
                indices.begin() + static_cast<std::ptrdiff_t>(pos),
                indices.begin() + static_cast<std::ptrdiff_t>(pos + 1));
  }

  return newPos;
}

Router::RadixNode& Router::insertParamNode(RadixNode& parent, std::string_view segment,
                                           std::span<const RouteConstraint>& constraints) {
  RadixNode* pChild = _nodePool.allocateAndConstruct();
  pChild->nodeType = NodeType::Param;
  // The raw segment: insertPath() prefix matching and constraint extraction need its intact braces.
  pChild->path = allocatePath(segment);

  // Alternate the literals and the parameters of the segment
  while (!segment.empty()) {
    const std::size_t literalSize = std::min(FindParam(segment), segment.size());
    if (literalSize != 0) {
      pChild->paramParts.push_back({.literal = unescapeAndAllocate(segment.substr(0, literalSize))});
      segment.remove_prefix(literalSize);
      continue;
    }

    const std::size_t closePos = FindClosingParamBrace(segment, 0U).closePos;
    assert(closePos != std::string_view::npos);  // Already validated by ParsePattern

    pChild->paramParts.emplace_back();
    assert(!constraints.empty());
    pChild->segmentConstraints.emplace_back(constraints.front().pattern(), _charStorage);
    constraints = constraints.subspan(1);
    segment.remove_prefix(closePos + 1U);
  }

  // Constrained params stay before the unconstrained one, itself before the catch-all.
  const bool constrained = !pChild->segmentConstraints.front().empty();
  const auto insertPos = std::ranges::find_if(parent.children.begin() + static_cast<ptrdiff_t>(parent.indices.size()),
                                              parent.children.end(), [constrained](const RadixNode* pSibling) {
                                                return pSibling->nodeType == NodeType::CatchAll ||
                                                       (constrained && pSibling->segmentConstraints.front().empty());
                                              });
  parent.children.insert(insertPos, pChild);
  parent.hasWildChild = true;
  ++pChild->priority;
  return *pChild;
}

Router::RadixNode* Router::insertChild(RadixNode& node, std::string_view path,
                                       std::span<const RouteConstraint> constraints) {
  RadixNode* pNode = &node;

  while (true) {
    const std::size_t paramPos = FindParam(path);
    if (paramPos == std::string_view::npos) {
      // No parameter found, simply store the path
      pNode->path = unescapeAndAllocate(path);
      return pNode;
    }

    // Handle param: {name} or {name}literal or prefix{name}
    if (paramPos > 0) {
      // Insert prefix before the parameter
      pNode->path = unescapeAndAllocate(path.substr(0, paramPos));
      path = path.substr(paramPos);
    }

    // Find the end of the segment containing the param
    const std::size_t segEnd = path.find('/');
    const std::string_view paramSegment = segEnd == std::string_view::npos ? path : path.substr(0, segEnd);

    pNode = &insertParamNode(*pNode, paramSegment, constraints);

    // If path doesn't end with the param segment, continue with remaining path
    if (segEnd != std::string_view::npos) {
      path = path.substr(segEnd);
      RadixNode* pNextChild = _nodePool.allocateAndConstruct();
      pNextChild->priority = 1;
      pNode->children.push_back(pNextChild);
      pushBackIndex(*pNode, '/');
      pNode = pNextChild;
      continue;
    }
    return pNode;
  }
}

void Router::splitRadixEdge(RadixNode& node, std::size_t commonPrefixLen) {
  const std::string_view currentPath = node.path;
  assert(node.nodeType == NodeType::Static);
  assert(commonPrefixLen < currentPath.size());  // 0 for the root only, split by the catch-all "/*"

  // Create a child node with the remainder of the current node's path
  RadixNode& child = *_nodePool.allocateAndConstruct();
  child.path = currentPath.substr(commonPrefixLen);
  child.indices = node.indices;
  child.priority = node.priority - 1;
  child.hasWildChild = node.hasWildChild;
  child.paramParts = std::move(node.paramParts);
  child.children = std::move(node.children);
  child.handlers = std::move(node.handlers);
  child.pRoute = node.pRoute;
  child.slashVariants = node.slashVariants;

  // Current node becomes the common prefix
  node.children = {&child};
  node.indices = {};
  pushBackIndex(node, currentPath[commonPrefixLen]);
  node.path = currentPath.substr(0, commonPrefixLen);
  node.hasWildChild = false;
  node.handlers = {};
  node.pRoute = nullptr;
  node.slashVariants = {};
  node.paramParts.clear();
}

Router::RadixNode* Router::RadixNode::findParamChild(std::string_view pattern) const noexcept {
  // Wildcard children are at the end of children array (after static children)
  const auto it = std::find_if(children.begin() + static_cast<ptrdiff_t>(indices.size()), children.end(),
                               [pattern](const RadixNode* pChild) {
                                 // Param node paths are whole-segment patterns: any remaining text starts at the next
                                 // segment boundary. Otherwise, this is a different param shape.
                                 const std::string_view childPath = pChild->path;
                                 return pChild->nodeType == NodeType::Param && pattern.starts_with(childPath) &&
                                        (childPath.size() == pattern.size() || pattern[childPath.size()] == '/');
                               });
  return it == children.end() ? nullptr : *it;
}

Router::RadixNode* Router::TryReuseOrValidateParam(RadixNode& node, std::string_view path) {
  if (RadixNode* pReused = node.findParamChild(path); pReused != nullptr) {
    ++pReused->priority;
    return pReused;
  }

  // No existing parameter child matches by path prefix.
  // Check if this is a true conflict (same constraint, different param names) vs
  // a legitimate alternative (different constraint).
  const std::size_t staticCount = node.indices.size();
  const std::size_t totalChildren = node.children.size();
  const std::string_view newConstraintPattern = ExtractConstraintPattern(path);
  for (std::size_t wildIdx = staticCount; wildIdx < totalChildren; ++wildIdx) {
    const RadixNode* pWildcardChild = node.children[static_cast<uint32_t>(wildIdx)];
    if (pWildcardChild->nodeType == NodeType::Param &&
        ExtractConstraintPattern(pWildcardChild->path) == newConstraintPattern) {
      throw std::invalid_argument("Path conflicts with existing wildcard route");
    }
  }

  return nullptr;
}

Router::RadixNode* Router::attachRoute(RadixNode& node, Route&& route, bool pathHasTrailingSlash) {
  if (node.pRoute == nullptr) {
    node.pRoute = _compiledRoutePool.allocateAndConstruct(std::move(route));
  }
  node.slashVariants.add(pathHasTrailingSlash);
  return &node;
}

Router::RadixNode* Router::insertRoute(std::string_view path, ParsedPattern&& parsed, bool pathHasTrailingSlash) {
  if (!parsed.route.hasWildcard) {
    return attachRoute(*insertPath(path, parsed.paramConstraints), std::move(parsed.route), pathHasTrailingSlash);
  }

  // A catch-all is always the last child of the node ending its prefix ("/files" for "/files/*"), whatever the
  // registration order.
  assert(path.ends_with(kCatchAllSuffix));
  path.remove_suffix(kCatchAllSuffix.size());
  RadixNode& prefixNode = *insertPath(path, parsed.paramConstraints);
  if (!prefixNode.hasWildChild || prefixNode.children.back()->nodeType != NodeType::CatchAll) {
    RadixNode* pCatchAllNode = _nodePool.allocateAndConstruct();
    pCatchAllNode->nodeType = NodeType::CatchAll;
    pCatchAllNode->path = kCatchAllSuffix;
    prefixNode.children.push_back(pCatchAllNode);
    prefixNode.hasWildChild = true;
  }
  return attachRoute(*prefixNode.children.back(), std::move(parsed.route), pathHasTrailingSlash);
}

Router::RadixNode* Router::insertPath(std::string_view path, std::span<const RouteConstraint> constraints) {
  if (_pRootNode == nullptr) {
    _pRootNode = _nodePool.allocateAndConstruct();
    ++_pRootNode->priority;
    return path.empty() ? _pRootNode : insertChild(*_pRootNode, path, constraints);
  }

  RadixNode* pNode = _pRootNode;
  ++pNode->priority;

  // Walk the tree
  while (true) {
    const std::string_view currentPath = pNode->path;
    // Static nodes hold unescaped text, Param nodes their raw pattern segment, already matched
    // against path by TryReuseOrValidateParam().
    std::size_t matchedPatternLen = currentPath.size();
    if (pNode->nodeType == NodeType::Static) {
      const auto [patternLen, textLen] = EscapedCommonPrefix(path, currentPath);
      // Split edge if common prefix is shorter than current node's path
      if (textLen < currentPath.size()) {
        splitRadixEdge(*pNode, textLen);
      }
      matchedPatternLen = patternLen;
    } else {
      assert(pNode->nodeType == NodeType::Param);
      assert(path.starts_with(currentPath));
    }

    // We've reached the end of the path
    if (matchedPatternLen == path.size()) {
      return pNode;
    }

    path = path.substr(matchedPatternLen);

    if (StartsWithParam(path)) {
      // Reuse an existing parameter child, or validate against conflicts.
      if (pNode->hasWildChild) {
        if (RadixNode* pReused = TryReuseOrValidateParam(*pNode, path); pReused != nullptr) {
          constraints = constraints.subspan(pReused->segmentConstraints.size());
          pNode = pReused;
          continue;
        }
      }
      return insertChild(*pNode, path, constraints);
    }

    // An escaped '{{' or '}}' is a single brace in the indices.
    const char firstChar = path[0];
    const std::string_view indices(pNode->indices.data(), pNode->indices.size());
    if (const std::size_t foundPos = indices.find(firstChar); foundPos != std::string_view::npos) {
      pNode = pNode->children[static_cast<uint32_t>(pNode->incrementChildPrio(foundPos))];
      continue;
    }

    // The path continues after a Param node with '/': its single static child would have been found.
    assert(pNode->nodeType != NodeType::Param || pNode->indices.empty());

    // No matching child found, insert a new static one, before the wildcard children which must stay at the end.
    pushBackIndex(*pNode, firstChar);
    RadixNode* pChild = _nodePool.allocateAndConstruct();
    pNode->children.insert(pNode->children.begin() + static_cast<ptrdiff_t>(pNode->indices.size() - 1), pChild);
    pNode->incrementChildPrio(pNode->indices.size() - 1);
    return insertChild(*pChild, path, constraints);
  }
}

Router::RadixNode* Router::findPatternNode(std::string_view path) const noexcept {
  RadixNode* pNode = _pRootNode;
  while (pNode != nullptr) {
    std::size_t matchedPatternLen = pNode->path.size();
    if (pNode->nodeType == NodeType::Static) {
      const auto [patternLen, textLen] = EscapedCommonPrefix(path, pNode->path);
      if (textLen < pNode->path.size()) {
        return nullptr;
      }
      matchedPatternLen = patternLen;
    }
    path.remove_prefix(matchedPatternLen);
    if (path.empty()) {
      break;
    }

    if (StartsWithParam(path)) {
      pNode = pNode->findParamChild(path);
    } else {
      const auto childPos = std::string_view(pNode->indices.data(), pNode->indices.size()).find(path[0]);
      pNode = childPos == std::string_view::npos ? nullptr : pNode->children[static_cast<uint32_t>(childPos)];
    }
  }
  return pNode;
}

PathHandlerEntry& Router::registeredEntry(std::string_view path) {
  MayNormalizeHasTrailingSlash(_config.trailingSlashPolicy, path);

  if (path.ends_with(kCatchAllSuffix)) {
    const RadixNode* pPrefixNode = findPatternNode(path.substr(0, path.size() - kCatchAllSuffix.size()));
    if (pPrefixNode != nullptr && pPrefixNode->hasWildChild &&
        pPrefixNode->children.back()->nodeType == NodeType::CatchAll) {
      return pPrefixNode->children.back()->handlers;
    }
  } else if (FindParam(path) != std::string_view::npos) {
    if (RadixNode* pNode = findPatternNode(path); pNode != nullptr && pNode->pRoute != nullptr) {
      return pNode->handlers;
    }
  } else {
    const std::string_view literalKey = unescapeAndAllocate(path);
    const auto it = _literalOnlyRoutes.find(literalKey);
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
    _charStorage.shrinkLastAllocated(literalKey.data(), 0);
    if (it != _literalOnlyRoutes.end()) {
      return _literalRouteEntries[it->second].handlers;
    }
  }
  throw std::invalid_argument("No route registered with this path");
}

PathHandlerEntry& Router::setPathInternal(http::MethodBmp methods, std::string_view path, HandlerVariant handlerVariant,
                                          const RouteGroup* pGroup) {
  const bool pathHasTrailingSlash = MayNormalizeHasTrailingSlash(_config.trailingSlashPolicy, path);

  ParsedPattern parsed = ParsePattern(path);
  const bool isLiteralOnly = parsed.route.paramNames.empty() && !parsed.route.hasWildcard;

  // The handlers are built apart and taken last: if anything throws, none of them is reachable.
  PathHandlerEntry staged;
  std::visit(
      [&staged, methods](auto&& handler) {
        using T = std::decay_t<decltype(handler)>;
        if constexpr (std::is_same_v<T, RequestHandler>) {
          if (!handler) {
            throw std::invalid_argument("Cannot set empty RequestHandler");
          }
          staged.assignNormalHandler(methods, std::forward<decltype(handler)>(handler));
        } else if constexpr (std::is_same_v<T, StreamingHandler>) {
          if (!handler) {
            throw std::invalid_argument("Cannot set empty StreamingHandler");
          }
          staged.assignStreamingHandler(methods, std::forward<decltype(handler)>(handler));
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
        } else if constexpr (std::is_same_v<T, AsyncRequestHandler>) {
          if (!handler) {
            throw std::invalid_argument("Cannot set empty AsyncRequestHandler");
          }
          staged.assignAsyncHandler(methods, std::forward<decltype(handler)>(handler));
#endif
#ifdef AERONET_ENABLE_WEBSOCKET
        } else if constexpr (std::is_same_v<T, WebSocketEndpoint>) {
          handler.config.validate();
          staged.assignWebSocketEndpoint(std::forward<decltype(handler)>(handler));
#endif
        } else {
          static_assert(false, "Non-exhaustive visitor!");
        }
      },
      std::move(handlerVariant));

  PathHandlerEntry* pEntry;
  if (isLiteralOnly) {
    const std::string_view literalKey = unescapeAndAllocate(path);
    const auto [it, inserted] = _literalOnlyRoutes.try_emplace(literalKey, _literalRouteEntries.size());
    if (inserted) {
      _literalRouteEntries.emplace_back();
    } else {
      // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
      _charStorage.shrinkLastAllocated(literalKey.data(), 0);
    }
    LiteralRouteEntry& literalEntry = _literalRouteEntries[it->second];
    literalEntry.slashVariants.add(pathHasTrailingSlash);
    pEntry = &literalEntry.handlers;
  } else {
    RadixNode* pNode = insertRoute(path, std::move(parsed), pathHasTrailingSlash);
    pEntry = &pNode->handlers;
  }

  pEntry->checkHandlerKinds(staged);
  if ((pEntry->handlerMethodBmp() & staged.handlerMethodBmp()) != 0) {
    log::warn("Overwriting existing path handler for {}", path);
  }
  if (pGroup != nullptr) {
    pGroup->applyGroupConfig(*pEntry);
  }
  pEntry->takeHandlers(staged);

  _routesMethodBmp |= methods;
  return *pEntry;
}

// ============================================================================
// Matching Implementation
// ============================================================================

bool Router::matchParamParts(std::span<const SegmentPart> parts, std::string_view segment,
                             std::span<const RouteConstraint> constraints) {
  std::size_t pos = 0;
  uint32_t constraintIdx = 0;

  for (uint32_t idx = 0; idx < parts.size(); ++idx) {
    if (parts[idx].kind() == SegmentPart::Kind::Literal) {
      // Its position was found with the parameter before it
      assert(segment.substr(pos).starts_with(parts[idx].literal));
      pos += parts[idx].literal.size();
      continue;
    }

    // A parameter stops at the first occurrence of the next literal, which ends the segment if it is the last part.
    std::size_t captureEnd = segment.size();
    if (idx + 1U < parts.size()) {
      const std::string_view nextLiteral = parts[idx + 1U].literal;
      assert(!nextLiteral.empty());
      if (idx + 2U < parts.size()) {
        captureEnd = segment.find(nextLiteral, pos);
        if (captureEnd == std::string_view::npos) {
          return false;
        }
      } else {
        if (!segment.substr(pos).ends_with(nextLiteral)) {
          return false;
        }
        captureEnd -= nextLiteral.size();
      }
    }

    const std::string_view captured = segment.substr(pos, captureEnd - pos);
    pos = captureEnd;

    assert(constraintIdx < constraints.size());
    const RouteConstraint& constraint = constraints[constraintIdx];
    if (!constraint.empty() && !constraint.matches(captured, _uint32VectorBuffer)) {
      return false;
    }
    ++constraintIdx;

    _matchStateBuffer.push_back(captured);
  }

  assert(pos == segment.size());
  return true;
}

AERONET_ALWAYS_INLINE const Router::RadixNode* Router::RadixNode::findStaticChild(
    std::string_view remainingPath) const noexcept {
  const char firstChar = remainingPath[0];
  const auto nbStaticChildren = static_cast<uint32_t>(indices.size());
  // A plain loop: faster than a call to memchr() for these few characters
  for (uint32_t childIdx = 0; childIdx < nbStaticChildren; ++childIdx) {
    if (indices[childIdx] == firstChar) {
      const RadixNode* pChild = children[childIdx];
      return remainingPath.starts_with(pChild->path) ? pChild : nullptr;
    }
  }
  return nullptr;
}

const Router::RadixNode* Router::matchImpl(std::string_view path, bool requestHasTrailingSlash) {
  assert(_pRootNode != nullptr);

  _matchStateBuffer.clear();
  if (!path.starts_with(_pRootNode->path)) {
    return nullptr;
  }
  // A catch-all pattern never ends with a slash: in Strict mode, neither do the paths that it matches.
  const bool allowCatchAll =
      _config.trailingSlashPolicy != RouterConfig::TrailingSlashPolicy::Strict || !requestHasTrailingSlash;
  return matchChildren(_pRootNode, path.substr(_pRootNode->path.size()), allowCatchAll);
}

// NOLINTNEXTLINE(misc-no-recursion) - its depth is bounded by the registered patterns
const Router::RadixNode* Router::matchChildren(const RadixNode* pNode, std::string_view path, bool allowCatchAll) {
  // The last candidate of a node is followed by this loop, the others by a recursive call.
  while (true) {
    if (path.empty()) {
      if (pNode->pRoute != nullptr) {
        return pNode;
      }
      // "/files/*" also matches "/files"
      if (allowCatchAll && pNode->hasWildChild && pNode->children.back()->nodeType == NodeType::CatchAll) {
        return pNode->children.back();
      }
      return nullptr;
    }

    const RadixNode* pStaticChild = pNode->findStaticChild(path);

    if (!pNode->hasWildChild) {
      if (pStaticChild == nullptr) {
        return nullptr;
      }
      path.remove_prefix(pStaticChild->path.size());
      pNode = pStaticChild;
      continue;
    }

    const auto nbCaptures = _matchStateBuffer.size();
    // Drops the views captured by the candidates which do not match the whole path
    const auto dropCaptures = [this, nbCaptures] { _matchStateBuffer.setEnd(_matchStateBuffer.data() + nbCaptures); };

    if (pStaticChild != nullptr) {
      const RadixNode* pMatched = matchChildren(pStaticChild, path.substr(pStaticChild->path.size()), allowCatchAll);
      if (pMatched != nullptr) {
        return pMatched;
      }
      dropCaptures();
    }

    // Then the wildcard children, after the static ones: constrained params, unconstrained param, catch-all.
    const std::string_view segment = path.substr(0, path.find('/'));
    const RadixNode* pLastChild = pNode->children.back();
    for (auto childIdx = static_cast<uint32_t>(pNode->indices.size());; ++childIdx) {
      const RadixNode* pChild = pNode->children[childIdx];

      if (pChild->nodeType == NodeType::CatchAll) {
        // It starts at a segment boundary: "/admin/*" does not match "/administrator".
        assert(pChild == pLastChild);
        return allowCatchAll && segment.empty() ? pChild : nullptr;
      }

      const bool matched = matchParamParts(pChild->paramParts, segment, pChild->segmentConstraints);
      if (pChild == pLastChild) {
        if (!matched) {
          return nullptr;
        }
        path.remove_prefix(segment.size());
        pNode = pChild;
        break;
      }
      if (matched) {
        const RadixNode* pMatched = matchChildren(pChild, path.substr(segment.size()), allowCatchAll);
        if (pMatched != nullptr) {
          return pMatched;
        }
      }
      dropCaptures();
    }
  }
}

AERONET_ALWAYS_INLINE const Router::LiteralRouteEntry* Router::findLiteral(std::string_view path) const {
  if (_literalOnlyRoutes.empty()) {
    return nullptr;
  }
  const auto it = _literalOnlyRoutes.find(path);
  return it == _literalOnlyRoutes.end() ? nullptr : &_literalRouteEntries[it->second];
}

AERONET_ALWAYS_INLINE const PathHandlerEntry* Router::resolveSlashVariant(
    const PathHandlerEntry& handlers, SlashVariants registered, bool pathHasTrailingSlash,
    RoutingResult::RedirectSlashMode& redirectSlashMode) const {
  switch (_config.trailingSlashPolicy) {
    case RouterConfig::TrailingSlashPolicy::Normalize:
      // None if the registration threw once the route was created.
      return handlers.hasAnyHandler() ? &handlers : nullptr;
    case RouterConfig::TrailingSlashPolicy::Redirect:
      if (!registered.has(pathHasTrailingSlash)) {
        assert(registered.has(!pathHasTrailingSlash));
        redirectSlashMode = pathHasTrailingSlash ? RoutingResult::RedirectSlashMode::RemoveSlash
                                                 : RoutingResult::RedirectSlashMode::AddSlash;
        return nullptr;
      }
      return &handlers;
    case RouterConfig::TrailingSlashPolicy::Strict:
      // The variants are different routes: only the one of the path matches.
      assert(registered.has(pathHasTrailingSlash));
      return &handlers;
  }
  return nullptr;
}

Router::RoutingResult Router::match(http::Method method, std::string_view path) {
  const bool pathHasTrailingSlash = MayNormalizeHasTrailingSlash(_config.trailingSlashPolicy, path);

  const LiteralRouteEntry* pLiteral = findLiteral(path);
  if (pLiteral == nullptr) {
    return matchNonLiteral(method, path, pathHasTrailingSlash);
  }

  auto redirectSlashMode = RoutingResult::RedirectSlashMode::None;
  const PathHandlerEntry* pEntry =
      resolveSlashVariant(pLiteral->handlers, pLiteral->slashVariants, pathHasTrailingSlash, redirectSlashMode);
  return pEntry == nullptr ? RoutingResult(redirectSlashMode, _defaultPathConfig) : makeMatchedResult(method, *pEntry);
}

Router::RoutingResult Router::matchNonLiteral(http::Method method, std::string_view path, bool pathHasTrailingSlash) {
  const RadixNode* pMatchedNode = _pRootNode == nullptr ? nullptr : matchImpl(path, pathHasTrailingSlash);

  if (pMatchedNode == nullptr) {
    return makeDefaultResult();
  }

  auto redirectSlashMode = RoutingResult::RedirectSlashMode::None;
  const PathHandlerEntry* pEntry =
      resolveSlashVariant(pMatchedNode->handlers, pMatchedNode->slashVariants, pathHasTrailingSlash, redirectSlashMode);
  if (pEntry == nullptr) {
    return {redirectSlashMode, _defaultPathConfig};
  }

  // Build path params from match state
  const Route* pRoute = pMatchedNode->pRoute;
  assert(pRoute != nullptr);
  assert(pRoute->paramNames.nbConcatenatedStrings() == _matchStateBuffer.size());

  _pathParamCaptureBuffer.clear();
  for (auto [paramPos, param] : std::views::enumerate(pRoute->paramNames)) {
    _pathParamCaptureBuffer.emplace_back(param, _matchStateBuffer.data()[paramPos]);
  }

  return makeMatchedResult(method, *pEntry, _pathParamCaptureBuffer);
}

http::MethodBmp Router::allowedMethods(std::string_view path) {
  const bool pathHasTrailingSlash = MayNormalizeHasTrailingSlash(_config.trailingSlashPolicy, path);

  const PathHandlerEntry* pEntry;
  auto redirectSlashMode = RoutingResult::RedirectSlashMode::None;
  if (const LiteralRouteEntry* pLiteral = findLiteral(path); pLiteral != nullptr) {
    pEntry = resolveSlashVariant(pLiteral->handlers, pLiteral->slashVariants, pathHasTrailingSlash, redirectSlashMode);
  } else {
    const RadixNode* pMatchedNode = _pRootNode == nullptr ? nullptr : matchImpl(path, pathHasTrailingSlash);
    if (pMatchedNode == nullptr) {
      return hasDefaultHandler() ? http::kAllMethods : http::MethodBmp{};
    }
    pEntry = resolveSlashVariant(pMatchedNode->handlers, pMatchedNode->slashVariants, pathHasTrailingSlash,
                                 redirectSlashMode);
  }
  return pEntry == nullptr ? http::MethodBmp{} : pEntry->handlerMethodBmp();
}

Router::RoutingResult Router::makeMatchedResult(http::Method method, const PathHandlerEntry& entry,
                                                std::span<const PathParamCapture> pathParams) const {
  auto methodIdx = MethodToIdx(method);

  if (method == http::Method::HEAD) {
    static constexpr http::MethodIdx kGetIdx = MethodToIdx(http::Method::GET);
    static constexpr http::MethodIdx kHeadIdx = MethodToIdx(http::Method::HEAD);
    if (!entry.hasNormalHandler(kHeadIdx) && !entry.hasStreamingHandler(kHeadIdx)
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
        && !entry.hasAsyncHandler(kHeadIdx)
#endif
    ) {
      if (entry.hasNormalHandler(kGetIdx) || entry.hasStreamingHandler(kGetIdx)
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
          || entry.hasAsyncHandler(kGetIdx)
#endif
      ) {
        method = http::Method::GET;
        methodIdx = kGetIdx;
      }
    }
  }

  RoutingResult::Handler handler{};
  auto handlerKind = RoutingResult::HandlerKind::None;
  bool methodNotAllowed = false;
  if (entry.hasNormalHandler(methodIdx)) {
    assert(http::IsMethodSet(entry._normalMethodBmp, method));
    handler.request = entry.requestHandlerPtr(methodIdx);
    handlerKind = RoutingResult::HandlerKind::Request;
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  } else if (entry.hasAsyncHandler(methodIdx)) {
    assert(http::IsMethodSet(entry._asyncMethodBmp, method));
    handler.async = entry.asyncHandlerPtr(methodIdx);
    handlerKind = RoutingResult::HandlerKind::Async;
#endif
  } else if (entry.hasStreamingHandler(methodIdx)) {
    assert(http::IsMethodSet(entry._streamingMethodBmp, method));
    handler.streaming = entry.streamingHandlerPtr(methodIdx);
    handlerKind = RoutingResult::HandlerKind::Streaming;
#ifdef AERONET_ENABLE_WEBSOCKET
  } else if (entry.hasWebSocketEndpoint() && method == http::Method::GET) {
// WebSocket endpoint on GET - handler will be determined by upgrade validation
#endif
  } else {
    methodNotAllowed = true;
  }

  const CorsPolicy* pCorsPolicy = nullptr;
  if (entry._corsPolicy.active()) {
    pCorsPolicy = &entry._corsPolicy;
  } else if (_config.defaultCorsPolicy.active()) {
    pCorsPolicy = &_config.defaultCorsPolicy;
  }

  return {handler, handlerKind, methodNotAllowed, &entry, &entry.pathConfig(), pathParams, pCorsPolicy};
}

Router::RoutingResult Router::makeDefaultResult() const {
  RoutingResult::Handler handler{};
  auto handlerKind = RoutingResult::HandlerKind::None;
  if (_streamingHandler) {
    handler.streaming = &_streamingHandler;
    handlerKind = RoutingResult::HandlerKind::Streaming;
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  } else if (_asyncHandler) {
    handler.async = &_asyncHandler;
    handlerKind = RoutingResult::HandlerKind::Async;
#endif
  } else if (_handler) {
    handler.request = &_handler;
    handlerKind = RoutingResult::HandlerKind::Request;
  }
  return {handler, handlerKind, false, nullptr, &_defaultPathConfig, {}, nullptr};
}

// ============================================================================
// Clone and Clear
// ============================================================================

void Router::cloneNodesFrom(const Router& other) {
  _nodePool.clear();
  _compiledRoutePool.clear();
  _literalOnlyRoutes.clear();
  _literalRouteEntries.clear();
  _charStorage.clear();

  HashMap<const Route*, Route*> routeMap;
  HashMap<const RadixNode*, RadixNode*> nodeMap;

  // Clone strategy using BFS
  vector<std::pair<const RadixNode*, RadixNode*>> workQueue;

  if (other._pRootNode != nullptr) {
    _pRootNode = _nodePool.allocateAndConstruct();
    workQueue.emplace_back(other._pRootNode, _pRootNode);
  } else {
    _pRootNode = nullptr;
  }

  while (!workQueue.empty()) {
    auto [src, dst] = workQueue.back();
    workQueue.pop_back();

    nodeMap.emplace(src, dst);

    dst->priority = src->priority;
    dst->nodeType = src->nodeType;
    dst->hasWildChild = src->hasWildChild;
    dst->slashVariants = src->slashVariants;
    dst->handlers = src->handlers;
    dst->path = src->path.empty() ? std::string_view{} : allocatePath(src->path);
    dst->indices = allocateIndices(std::string_view(src->indices.data(), src->indices.size()));
    dst->paramParts = src->paramParts;
    for (auto& part : dst->paramParts) {
      if (part.kind() == SegmentPart::Kind::Literal) {
        part.literal = allocatePath(part.literal);
      }
    }
    dst->segmentConstraints.clear();
    dst->segmentConstraints.reserve(src->segmentConstraints.size());
    for (const auto& constraint : src->segmentConstraints) {
      dst->segmentConstraints.emplace_back(constraint.pattern(), _charStorage);
    }

    // Each radix node owns its compiled route. Splits move ownership to the child,
    // so the source tree must not contain two nodes sharing the same Route*.
    if (src->pRoute != nullptr) {
      assert(!routeMap.contains(src->pRoute));
      Route* cloned = _compiledRoutePool.allocateAndConstruct(*src->pRoute);
      routeMap.emplace(src->pRoute, cloned);
      dst->pRoute = cloned;
    } else {
      dst->pRoute = nullptr;
    }

    // Clone children
    dst->children.clear();
    dst->children.reserve(src->children.size());
    for (const RadixNode* srcChild : src->children) {
      RadixNode* dstChild = _nodePool.allocateAndConstruct();
      dst->children.push_back(dstChild);
      workQueue.emplace_back(srcChild, dstChild);
    }
  }

  // Clone literal-only routes, keeping the compact map indices unchanged.
  _literalRouteEntries = other._literalRouteEntries;
  _literalOnlyRoutes.reserve(other._literalOnlyRoutes.size());
  for (const auto& [key, entryIdx] : other._literalOnlyRoutes) {
    _literalOnlyRoutes.emplace(allocatePath(key), entryIdx);
  }
}

void Router::clear() noexcept {
  _handler = {};
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  _asyncHandler = {};
#endif
  _streamingHandler = {};
  _globalPreMiddleware.clear();
  _globalPostMiddleware.clear();
  _nodePool.clear();
  _compiledRoutePool.clear();
  _literalOnlyRoutes.clear();
  _literalRouteEntries.clear();
  _charStorage.clear();
  _pRootNode = nullptr;
  _routesMethodBmp = {};
}

std::string_view Router::unescapeAndAllocate(std::string_view input) {
  assert(!input.empty());
  char* dst = _charStorage.allocateAndDefaultConstruct(input.size());
  char* pDst = dst;
  for (std::size_t charIdx = 0; charIdx < input.size(); ++charIdx, ++pDst) {
    const char ch = input[charIdx];
    *pDst = ch;
    if ((ch == '{' || ch == '}') && charIdx + 1 < input.size() && input[charIdx + 1] == ch) {
      ++charIdx;
    }
  }
  const auto finalSize = static_cast<std::size_t>(pDst - dst);
  _charStorage.shrinkLastAllocated(dst, finalSize);
  return {dst, finalSize};
}

std::string_view Router::allocatePath(std::string_view pathFragment) {
  assert(!pathFragment.empty());
  char* dst = _charStorage.allocateAndDefaultConstruct(pathFragment.size());
  Copy(pathFragment, dst);
  return {dst, pathFragment.size()};
}

std::span<char> Router::allocateIndices(std::string_view ind) {
  if (ind.empty()) {
    return {};
  }
  char* dst = _charStorage.allocateAndDefaultConstruct(ind.size());
  Copy(ind, dst);
  return {dst, ind.size()};
}

void Router::pushBackIndex(RadixNode& node, char indexChar) {
  const auto oldSize = node.indices.size();
  char* newBuf = _charStorage.allocateAndDefaultConstruct(oldSize + 1);
  Copy(node.indices.data(), oldSize, newBuf);
  newBuf[oldSize] = indexChar;
  node.indices = std::span<char>(newBuf, oldSize + 1);
}

namespace {

// The limit applied to a route: its configured one (the sentinel, the largest value, standing for none), capped by the
// global one. A configured limit newly capped (not already by this global limit) is logged.
template <typename T>
T AppliedLimit(T configured, T global, T previouslyApplied, std::string_view limitName, std::string_view routePath) {
  if (configured != static_cast<T>(-1) && configured > global && previouslyApplied != global) {
    log::warn("Per-route {} ({}) for '{}' exceeds the global limit ({}): capped to it", limitName, configured,
              routePath, global);
  }
  return std::min(configured, global);
}

}  // namespace

void Router::clampConfigs(uint32_t globalMaxHeaderBytes, std::size_t globalMaxBodyBytes) {
  // Computed from the configured limits, never from the applied ones: they follow every change of the global limits.
  const auto clampEntry = [globalMaxHeaderBytes, globalMaxBodyBytes](PathHandlerEntry& entry,
                                                                     std::string_view routePath) {
    PathEntryConfig& applied = entry._pathConfig;
    applied.maxHeaderBytes = AppliedLimit(entry._configuredLimits.maxHeaderBytes, globalMaxHeaderBytes,
                                          applied.maxHeaderBytes, "maxHeaderBytes", routePath);
    applied.maxBodyBytes = AppliedLimit(entry._configuredLimits.maxBodyBytes, globalMaxBodyBytes, applied.maxBodyBytes,
                                        "maxBodyBytes", routePath);
  };

  // Radix tree nodes, iteratively.
  if (_pRootNode != nullptr) {
    for (vector<RadixNode*> stack(1U, _pRootNode); !stack.empty();) {
      auto* node = stack.back();
      stack.pop_back();

      clampEntry(node->handlers, node->path);

      std::ranges::copy(node->children, std::back_inserter(stack));
    }
  }

  // Literal routes.
  for (const auto& [key, entryIdx] : _literalOnlyRoutes) {
    clampEntry(_literalRouteEntries[entryIdx].handlers, key);
  }

  // _defaultPathConfig represents "no per-route override" so always equals the global values.
  _defaultPathConfig.maxHeaderBytes = globalMaxHeaderBytes;
  _defaultPathConfig.maxBodyBytes = globalMaxBodyBytes;
}

void Router::printTree(std::ostream& os) const {
  if (_pRootNode == nullptr) {
    os << "<empty router>\n";
    return;
  }

  os << "Radix tree\n";
  os << "==========\n";
  printNode(os, *_pRootNode, 0);
}

const char* Router::nodeTypeToString(NodeType nodeType) {
  switch (nodeType) {
    case NodeType::Param:
      return "PARAM";
    case NodeType::CatchAll:
      return "CATCHALL";
    default:
      assert(nodeType == NodeType::Static);
      return "STATIC";
  }
}

// NOLINTNEXTLINE(misc-no-recursion) - this is OK for a debugging function
void Router::printNode(std::ostream& os, const RadixNode& node, int depth) const {
  Indent(os, depth);

  os << "└─ ";

  // Node header
  os << "[" << nodeTypeToString(node.nodeType) << "] ";
  os << '"' << std::string_view(node.path) << '"';

  if (node.hasWildChild) {
    os << "  (hasWildChild)";
  }

  if (node.pRoute != nullptr) {
    os << "  [ROUTE";
    if (node.slashVariants.has(false)) {
      os << " no-slash";
    }
    if (node.slashVariants.has(true)) {
      os << " with-slash";
    }
    if (node.pRoute->hasWildcard) {
      os << " wildcard";
    }
    os << "]";
  }

  if (node.handlers.hasAnyHandler()) {
    os << "  [handlers]";
  }

  os << '\n';

  // Children
  const std::size_t staticCount = node.indices.size();

  for (uint32_t childPos = 0; childPos < node.children.size(); ++childPos) {
    Indent(os, depth + 1);

    if (childPos < staticCount) {
      os << "edge '" << node.indices[childPos] << "'\n";
    } else {
      os << "edge <wildcard>\n";
    }

    printNode(os, *node.children[childPos], depth + 2);
  }
}

}  // namespace aeronet
