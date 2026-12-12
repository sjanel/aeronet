#pragma once

#include <lexbor/css/selectors/selector.h>
#include <lexbor/dom/interfaces/attr.h>
#include <lexbor/dom/interfaces/node.h>

#include "html-node-ops.hpp"

namespace aeronet::internal {

// What the matches of a selector list of a page script depend on, that lexbor does not know.
struct PageSelectorUse {
  bool checked{};        // it has a :checked
  bool root{};           // it has a :root
  bool otherElements{};  // its matches depend on other elements than the tested one: a combinator, :has(), :nth-child()
};

// Reads what pList uses, and replaces its :checked by an attribute selector that only a PageSelectorScope makes match.
PageSelectorUse PreparePageSelector(lxb_css_selector_list_t* pList) noexcept;

// Makes the elements of the tree of pNode match the :checked and :root of a prepared selector list while it lives. The
// tree must not change meanwhile.
class PageSelectorScope {
 public:
  // pNode is the root of the search, or the tested element. Throws std::bad_alloc on memory exhaustion.
  PageSelectorScope(const PageSelectorUse& use, lxb_dom_node_t* pNode, const CheckedControls& checkedControls);

  PageSelectorScope(const PageSelectorScope&) = delete;
  PageSelectorScope& operator=(const PageSelectorScope&) = delete;
  PageSelectorScope(PageSelectorScope&&) = delete;
  PageSelectorScope& operator=(PageSelectorScope&&) = delete;

  ~PageSelectorScope();

 private:
  CheckedNodes _checked;               // the nodes given _mark
  lxb_dom_attr_t _mark{};              // the attribute of the checked controls, shared by them: the last of their list
  lxb_dom_node_t* _pPageDocument{};    // the document whose root is replaced by that of pNode, null if none
  lxb_dom_node_t* _pPageFirstChild{};  // its first child
};

}  // namespace aeronet::internal
