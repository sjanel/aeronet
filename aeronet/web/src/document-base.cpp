#include "document-base.hpp"

#include <lexbor/dom/interfaces/node.h>
#include <lexbor/tag/const.h>

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

#include "aeronet/cctype.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "html-node-ops.hpp"
#include "html-tree-walk.hpp"
#include "js-dom-bindings.hpp"

namespace aeronet::internal {

namespace {

// Whether parsing 'html' can create a <base> element: only its start tag does.
bool HasBaseStartTag(std::string_view html) noexcept {
  static constexpr std::string_view kTagName = "base";
  for (auto pos = html.find('<'); pos != std::string_view::npos; pos = html.find('<', pos + 1)) {
    const std::string_view tag = html.substr(pos + 1);
    if (tag.size() > kTagName.size() && CaseInsensitiveEqual(tag.substr(0, kTagName.size()), kTagName)) {
      const char end = tag[kTagName.size()];
      if (end == '>' || end == '/' || IsAsciiWhitespace(end)) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

void BaseElement::parsingHtml(std::string_view html) noexcept {
  if (!_changed && HasBaseStartTag(html)) {
    documentChanged();
  }
}

void BaseElement::inserted(lxb_dom_node_t* pFirst, const lxb_dom_node_t* pEnd) noexcept {
  const auto visit = [this](const lxb_dom_node_t* pNode) {
    _changed = IsHtmlTag<LXB_TAG_BASE>(pNode);
    return !_changed;
  };
  for (lxb_dom_node_t* pNode = pFirst; pNode != pEnd && visit(pNode); pNode = pNode->next) {
    WalkDescendants(pNode, visit);
    if (_changed) {
      return;
    }
  }
}

void BaseElement::update(lxb_dom_node_t* pDocumentNode, std::string_view documentUrl, UrlResolver& resolver) {
  const lxb_dom_node_t* pElement = nullptr;
  std::string_view href;
  WalkDescendants(pDocumentNode, [&pElement, &href](lxb_dom_node_t* pNode) {
    if (!IsHtmlTag<LXB_TAG_BASE>(pNode) || !HasAttributeNamed(pNode, "href")) {
      return true;
    }
    pElement = pNode;
    href = AttributeOf(pNode, "href");
    return false;
  });
  // A change of the URL of the document does not move the element found again.
  if (pElement != _pElement || href != std::string_view(_href)) {
    _url.assign(pElement == nullptr ? std::string_view{} : resolver.resolve(documentUrl, href));
    _href.assign(href);
    _pElement = pElement;
  }
  _changed = false;
}

const char* ScriptNames::nameOf(std::string_view url, std::string_view baseUrl) {
  uint32_t namesOfUrl = 0;
  // The last one first: most documents have a single one.
  for (auto it = _names.end(); it != _names.begin();) {
    --it;
    if (it->url() == url) {
      if (it->baseUrl() == baseUrl) {
        return it->chars.data();
      }
      ++namesOfUrl;
    }
  }

  static constexpr std::size_t kMaxSuffixSize = std::string_view(" (4294967295)").size();
  RawChars chars(url.size() + kMaxSuffixSize + 1U + baseUrl.size());
  chars.unchecked_append(url);
  if (namesOfUrl != 0) {
    // Unique: a serialized URL has no space.
    FormatTo(chars, " ({})", namesOfUrl + 1U);
  }
  const auto nameSize = static_cast<uint32_t>(chars.size());
  chars.unchecked_push_back('\0');
  chars.unchecked_append(baseUrl);

  if (!_names.empty()) {
    _pMemory->charge(sizeof(Name) + chars.capacity());
  }
  return _names.emplace_back(std::move(chars), static_cast<uint32_t>(url.size()), nameSize).chars.data();
}

std::string_view ScriptNames::baseUrl(std::string_view name) const noexcept {
  for (const Name& scriptName : _names) {
    if (scriptName.name() == name) {
      return scriptName.baseUrl();
    }
  }
  return {};
}

}  // namespace aeronet::internal
