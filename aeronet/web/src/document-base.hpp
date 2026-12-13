#pragma once

#include <lexbor/dom/interfaces/node.h>
#include <lexbor/tag/const.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "aeronet/amc-type-traits.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/vector.hpp"
#include "html-node-ops.hpp"
#include "js-dom-bindings.hpp"
#include "memory-budget.hpp"

namespace aeronet::internal {

// The URL of the first <base href> of the document of a page, resolved against the URL of the document when the element
// became the first one, or when its href was set (HTML "set the frozen base URL"). The page reports the changes of its
// tree: the element is looked for again only after one that can change it.
class BaseElement {
 public:
  // Any element can have changed: the document was parsed, or C++ code had access to it.
  void documentChanged() noexcept {
    _expected = true;
    _changed = true;
  }

  // 'html' is about to be parsed into elements, inserted in the document at once (innerHTML) or not (see inserted()).
  void parsingHtml(std::string_view html) noexcept;

  // A script created pElement.
  void elementCreated(const lxb_dom_node_t* pElement) noexcept {
    _expected = _expected || IsHtmlTag<LXB_TAG_BASE>(pElement);
  }

  // A script set or removed the attribute 'name' of pElement.
  void attributeChanged(const lxb_dom_node_t* pElement, std::string_view name) noexcept {
    if (IsHtmlTag<LXB_TAG_BASE>(pElement) && CaseInsensitiveEqual(name, "href")) {
      if (pElement == _pElement) {
        forget();
      }
      _changed = true;
    }
  }

  // Whether the insertions in the document have to be reported to inserted().
  [[nodiscard]] bool watchesInsertions() const noexcept { return _expected && !_changed; }

  // A script inserted the siblings from pFirst to pEnd (excluded, null for after the last one) in the document.
  void inserted(lxb_dom_node_t* pFirst, const lxb_dom_node_t* pEnd) noexcept;

  // A script is about to remove pNode from its parent.
  void removing(const lxb_dom_node_t* pNode) noexcept { forgetUnder(pNode, _pElement); }

  // A script is about to remove all the children of pParent.
  void removingChildren(const lxb_dom_node_t* pParent) noexcept {
    forgetUnder(pParent, _pElement == nullptr ? nullptr : _pElement->parent);
  }

  // Whether the next url() looks for the element again.
  [[nodiscard]] bool changed() const noexcept { return _changed; }

  // The URL of the element in the document pDocumentNode, whose URL is 'documentUrl', empty without one. Valid until
  // the next call after a change.
  [[nodiscard]] std::string_view url(lxb_dom_node_t* pDocumentNode, std::string_view documentUrl,
                                     UrlResolver& resolver) {
    if (_changed) {
      update(pDocumentNode, documentUrl, resolver);
    }
    return _url;
  }

 private:
  // The element is resolved again, also when the same one is found.
  void forget() noexcept {
    _pElement = nullptr;
    _url.clear();
    _href.clear();
    _changed = true;
  }

  // forget() when pRoot is pNode (can be null) or one of its ancestors.
  void forgetUnder(const lxb_dom_node_t* pRoot, const lxb_dom_node_t* pNode) noexcept {
    while (pNode != nullptr && pNode != pRoot) {
      pNode = pNode->parent;
    }
    if (pNode != nullptr) {
      forget();
    }
  }

  void update(lxb_dom_node_t* pDocumentNode, std::string_view documentUrl, UrlResolver& resolver);

  RawChars32 _url;                    // _href resolved
  RawChars32 _href;                   // of _pElement, which C++ code can change unnoticed
  const lxb_dom_node_t* _pElement{};  // null for none
  bool _expected{false};              // there can be a <base> somewhere: else the insertions are not looked into
  bool _changed{false};
};

// The names of the scripts of a document (inline ones, string timers), by which QuickJS-ng tells which one calls
// import(): its specifier resolves against the base URL that the document had when the script was prepared.
class ScriptNames {
 public:
  explicit ScriptNames(MemoryBudget& memory) noexcept : _pMemory(&memory) {}

  // The name of a script prepared in a document of URL 'url' and base URL 'baseUrl', null-terminated and valid as long
  // as this object: 'url', followed by a number when it already names scripts with another base URL. The names after
  // the first one are counted in the memory of the page, also beyond its limit. Throws std::bad_alloc on memory
  // exhaustion.
  [[nodiscard]] const char* nameOf(std::string_view url, std::string_view baseUrl);

  // The base URL of the scripts named 'name', empty when it names none.
  [[nodiscard]] std::string_view baseUrl(std::string_view name) const noexcept;

 private:
  struct Name {
    using trivially_relocatable = amc::is_trivially_relocatable<RawChars>::type;

    [[nodiscard]] std::string_view url() const noexcept { return {chars.data(), urlSize}; }
    [[nodiscard]] std::string_view name() const noexcept { return {chars.data(), nameSize}; }
    [[nodiscard]] std::string_view baseUrl() const noexcept {
      return std::string_view(chars).substr(std::size_t{nameSize} + 1U);
    }

    RawChars chars;     // the name, its null terminator, then the base URL
    uint32_t urlSize;   // the name starts with the URL
    uint32_t nameSize;  // without its null terminator
  };

  vector<Name> _names;
  MemoryBudget* _pMemory;
};

}  // namespace aeronet::internal
