#include <lexbor/core/base.h>
#include <lexbor/css/selectors/selector.h>
#include <lexbor/dom/interfaces/node.h>

#include <cassert>
#include <exception>
#include <string_view>

#include "aeronet/css-selector.hpp"
#include "aeronet/html-element.hpp"
#include "aeronet/vector.hpp"
#include "html-node-access.hpp"
#include "html-node-ops.hpp"
#include "html-query-engine.hpp"
#include "lexbor-utils.hpp"
#include "page-selector.hpp"

namespace aeronet {

namespace {

using internal::HtmlNodeAccess;
using internal::HtmlQueryEngine;

lxb_status_t StoreFirstMatch(lxb_dom_node_t* pNode, [[maybe_unused]] lxb_css_selector_specificity_t specificity,
                             void* pFirst) noexcept {
  *static_cast<lxb_dom_node_t**>(pFirst) = pNode;
  return LXB_STATUS_STOP;
}

// lxb_selectors_match_node() returns the status of its callback, unlike lxb_selectors_find(): OK, not STOP.
lxb_status_t StoreMatch(lxb_dom_node_t* pNode, [[maybe_unused]] lxb_css_selector_specificity_t specificity,
                        void* pMatch) noexcept {
  *static_cast<lxb_dom_node_t**>(pMatch) = pNode;
  return LXB_STATUS_OK;
}

// An exception cannot cross the C frames of lexbor: the one thrown by the callback stops the search, and is rethrown
// after it. The callback also stops it by returning false.
struct VisitContext {
  internal::HtmlElementCallback callback;
  void* pCallback;
  std::exception_ptr exception;
};

lxb_status_t VisitMatch(lxb_dom_node_t* pNode, [[maybe_unused]] lxb_css_selector_specificity_t specificity,
                        void* pContext) noexcept {
  VisitContext& context = *static_cast<VisitContext*>(pContext);
  try {
    return context.callback(HtmlNodeAccess::Element(pNode), context.pCallback) ? LXB_STATUS_OK : LXB_STATUS_STOP;
  } catch (...) {
    context.exception = std::current_exception();
    return LXB_STATUS_STOP;
  }
}

const lxb_css_selector_list_t* ParseOrThrow(HtmlQueryEngine::Query& query, std::string_view selector) {
  const lxb_css_selector_list_t* pList = query.parse(selector);
  if (pList == nullptr) {
    internal::ThrowInvalidSelector(selector);
  }
  return pList;
}

HtmlElement FindFirst(HtmlQueryEngine::Query& query, lxb_dom_node_t* pRoot, const lxb_css_selector_list_t* pList) {
  lxb_dom_node_t* pFirst = nullptr;
  internal::CheckStatus(query.find(pRoot, pList, StoreFirstMatch, static_cast<void*>(&pFirst)));
  return HtmlNodeAccess::Element(pFirst);
}

void Visit(HtmlQueryEngine::Query& query, lxb_dom_node_t* pRoot, const lxb_css_selector_list_t* pList,
           internal::HtmlElementCallback callback, void* pCallback) {
  VisitContext context{callback, pCallback, {}};
  const lxb_status_t status = query.find(pRoot, pList, VisitMatch, &context);
  if (context.exception) {
    std::rethrow_exception(context.exception);
  }
  internal::CheckStatus(status);
}

bool AppendElement(HtmlElement element, void* pElements) {
  static_cast<vector<HtmlElement>*>(pElements)->push_back(element);
  return true;
}

lxb_dom_node_t* RootNode(const HtmlParentNode& node) noexcept {
  lxb_dom_node_t* pRoot = HtmlNodeAccess::Node(node);
  assert(pRoot != nullptr && "query on an invalid element or a moved-from document");
  return pRoot;
}

// Calls search(), which uses pList (the parsed 'selector'), with the :checked and the :root of a page script. It tests
// pNode or its descendants, and its ancestors too for 'ancestors'.
template <class Search>
void SearchInPage(std::string_view selector, lxb_css_selector_list_t* pList, lxb_dom_node_t* pNode,
                  const internal::CheckedControls& checkedControls, bool ancestors, Search search) {
  internal::PageSelectorUse use;
  if (selector.contains(':')) {  // most selectors have no pseudo-class
    use = internal::PreparePageSelector(pList);
  }
  if (!use.checked && !use.root) {
    search();
    return;
  }
  use.otherElements |= ancestors;
  const internal::PageSelectorScope scope(use, pNode, checkedControls);
  search();
}

}  // namespace

bool internal::VisitMatches(lxb_dom_node_t* pRoot, std::string_view selector, const CheckedControls& checkedControls,
                            HtmlElementCallback callback, void* pCallback) {
  HtmlQueryEngine::Query query = HtmlQueryEngine::StartQuery(pRoot);
  lxb_css_selector_list_t* pList = query.parse(selector);
  if (pList == nullptr) {
    return false;
  }
  SearchInPage(selector, pList, pRoot, checkedControls, false,
               [&] { Visit(query, pRoot, pList, callback, pCallback); });
  return true;
}

internal::SelectorMatch internal::MatchSelector(lxb_dom_node_t* pElement, std::string_view selector,
                                                const CheckedControls& checkedControls, bool ancestors) {
  HtmlQueryEngine::Query query = HtmlQueryEngine::StartQuery(pElement);
  lxb_css_selector_list_t* pList = query.parse(selector);
  if (pList == nullptr) {
    return {nullptr, false};
  }
  lxb_dom_node_t* pMatch = nullptr;
  SearchInPage(selector, pList, pElement, checkedControls, ancestors, [&] {
    for (lxb_dom_node_t* pNode = pElement;
         pMatch == nullptr && pNode != nullptr && pNode->type == LXB_DOM_NODE_TYPE_ELEMENT;
         pNode = ancestors ? pNode->parent : nullptr) {
      internal::CheckStatus(query.match(pNode, pList, StoreMatch, static_cast<void*>(&pMatch)));
    }
  });
  return {pMatch, true};
}

HtmlElement HtmlParentNode::querySelector(std::string_view selector) const {
  lxb_dom_node_t* pRoot = RootNode(*this);
  HtmlQueryEngine::Query query = HtmlQueryEngine::StartQuery(pRoot);
  return FindFirst(query, pRoot, ParseOrThrow(query, selector));
}

HtmlElement HtmlParentNode::querySelector(const CssSelector& selector) const {
  lxb_dom_node_t* pRoot = RootNode(*this);
  HtmlQueryEngine::Query query = HtmlQueryEngine::StartQuery(pRoot);
  return FindFirst(query, pRoot, HtmlNodeAccess::List(selector));
}

vector<HtmlElement> HtmlParentNode::querySelectorAll(std::string_view selector) const {
  vector<HtmlElement> elements;
  forEachMatch(selector, AppendElement, &elements);
  return elements;
}

vector<HtmlElement> HtmlParentNode::querySelectorAll(const CssSelector& selector) const {
  vector<HtmlElement> elements;
  forEachMatch(selector, AppendElement, &elements);
  return elements;
}

void HtmlParentNode::forEachMatch(std::string_view selector, internal::HtmlElementCallback callback,
                                  void* pCallback) const {
  lxb_dom_node_t* pRoot = RootNode(*this);
  HtmlQueryEngine::Query query = HtmlQueryEngine::StartQuery(pRoot);
  Visit(query, pRoot, ParseOrThrow(query, selector), callback, pCallback);
}

void HtmlParentNode::forEachMatch(const CssSelector& selector, internal::HtmlElementCallback callback,
                                  void* pCallback) const {
  lxb_dom_node_t* pRoot = RootNode(*this);
  HtmlQueryEngine::Query query = HtmlQueryEngine::StartQuery(pRoot);
  Visit(query, pRoot, HtmlNodeAccess::List(selector), callback, pCallback);
}

}  // namespace aeronet
