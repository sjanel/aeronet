#include "page-selector.hpp"

#include <lexbor/core/types.h>
#include <lexbor/css/selectors/pseudo_const.h>
#include <lexbor/css/selectors/selector.h>
#include <lexbor/dom/interfaces/attr.h>
#include <lexbor/dom/interfaces/document.h>
#include <lexbor/dom/interfaces/element.h>
#include <lexbor/dom/interfaces/node.h>

#include <string_view>

#include "html-node-access.hpp"
#include "html-node-ops.hpp"
#include "lexbor-utils.hpp"

namespace aeronet::internal {

namespace {

// The name of the attribute of the checked controls. With a space, no element can have it.
constexpr std::string_view kCheckedMark = " checked";

// The selector list given as argument to 'selector', null if none.
const lxb_css_selector_list_t* ArgumentOf(const lxb_css_selector_t& selector) noexcept {
  if (selector.type != LXB_CSS_SELECTOR_TYPE_PSEUDO_CLASS_FUNCTION) {
    return nullptr;
  }
  switch (selector.u.pseudo.type) {
    case LXB_CSS_SELECTOR_PSEUDO_CLASS_FUNCTION_HAS:
    case LXB_CSS_SELECTOR_PSEUDO_CLASS_FUNCTION_IS:
    case LXB_CSS_SELECTOR_PSEUDO_CLASS_FUNCTION_NOT:
    case LXB_CSS_SELECTOR_PSEUDO_CLASS_FUNCTION_WHERE:
      return static_cast<const lxb_css_selector_list_t*>(selector.u.pseudo.data);
    case LXB_CSS_SELECTOR_PSEUDO_CLASS_FUNCTION_NTH_CHILD:
    case LXB_CSS_SELECTOR_PSEUDO_CLASS_FUNCTION_NTH_LAST_CHILD:
      return static_cast<const lxb_css_selector_anb_of_t*>(selector.u.pseudo.data)->of;
    default:
      return nullptr;
  }
}

// The selector after 'selector' and its argument: in its list, the next lists, then after the function they are given
// to. Null after the last one. Iterative, as the scripts can nest the functions at any depth.
lxb_css_selector_t* NextSelector(lxb_css_selector_t* pSelector) noexcept {
  while (pSelector != nullptr && pSelector->next == nullptr) {
    const lxb_css_selector_list_t* pList = pSelector->list;
    if (pList->next != nullptr) {
      return pList->next->first;
    }
    pSelector = pList->parent;
  }
  return pSelector == nullptr ? nullptr : pSelector->next;
}

bool IsFunctionOfTheElement(const lxb_css_selector_t& selector) noexcept {
  return selector.u.pseudo.type == LXB_CSS_SELECTOR_PSEUDO_CLASS_FUNCTION_IS ||
         selector.u.pseudo.type == LXB_CSS_SELECTOR_PSEUDO_CLASS_FUNCTION_NOT ||
         selector.u.pseudo.type == LXB_CSS_SELECTOR_PSEUDO_CLASS_FUNCTION_WHERE;
}

// Links 'pAttr' after the last attribute of pElement, or unlinks it when null: lexbor walks the list from its first
// one.
void SetAfterLastAttribute(lxb_dom_node_t* pElement, lxb_dom_attr_t* pAttr) noexcept {
  lxb_dom_element_t* pTarget = AsElement(pElement);
  (pTarget->last_attr == nullptr ? pTarget->first_attr : pTarget->last_attr->next) = pAttr;
}

lxb_dom_node_t* TreeRootOf(lxb_dom_node_t* pNode) noexcept {
  while (pNode->parent != nullptr) {
    pNode = pNode->parent;
  }
  return pNode;
}

}  // namespace

PageSelectorUse PreparePageSelector(lxb_css_selector_list_t* pList) noexcept {
  PageSelectorUse use;
  for (lxb_css_selector_t* pSelector = pList->first; pSelector != nullptr;) {
    use.otherElements |= pSelector->prev != nullptr && pSelector->combinator != LXB_CSS_SELECTOR_COMBINATOR_CLOSE;
    if (pSelector->type == LXB_CSS_SELECTOR_TYPE_PSEUDO_CLASS) {
      if (pSelector->u.pseudo.type == LXB_CSS_SELECTOR_PSEUDO_CLASS_ROOT) {
        use.root = true;
      } else if (pSelector->u.pseudo.type == LXB_CSS_SELECTOR_PSEUDO_CLASS_CHECKED) {
        use.checked = true;
        pSelector->type = LXB_CSS_SELECTOR_TYPE_ATTRIBUTE;
        // Only read by the matching, freed with the memory of the list.
        pSelector->name = {const_cast<lxb_char_t*>(Chars(kCheckedMark)), kCheckedMark.size()};
        pSelector->u.attribute = {};  // without value: whether the attribute is present
      }
    } else if (pSelector->type == LXB_CSS_SELECTOR_TYPE_PSEUDO_CLASS_FUNCTION) {
      use.otherElements |= !IsFunctionOfTheElement(*pSelector);
    }
    const lxb_css_selector_list_t* pArgument = ArgumentOf(*pSelector);
    pSelector = pArgument == nullptr ? NextSelector(pSelector) : pArgument->first;
  }
  return use;
}

PageSelectorScope::PageSelectorScope(const PageSelectorUse& use, lxb_dom_node_t* pNode,
                                     const CheckedControls& checkedControls) {
  if (use.checked) {
    checkedControls.add(use.otherElements ? TreeRootOf(pNode) : pNode, checkedControls.pData, _checked);
    _mark.node.owner_document = pNode->owner_document;
    CheckStatus(lxb_dom_attr_set_name(&_mark, Chars(kCheckedMark), kCheckedMark.size(), true));
  }
  // Nothing throws from here.
  for (lxb_dom_node_t* pChecked : _checked) {
    SetAfterLastAttribute(pChecked, &_mark);
  }
  if (use.root) {
    // lexbor takes the root from the document of the page, which owns all the nodes.
    if (const lxb_dom_node_t* pDocument = CreatedDocumentOf(pNode); pDocument != nullptr) {
      _pPageDocument = &pNode->owner_document->node;
      _pPageFirstChild = _pPageDocument->first_child;
      _pPageDocument->first_child = pDocument->first_child;
    }
  }
}

PageSelectorScope::~PageSelectorScope() {
  for (lxb_dom_node_t* pChecked : _checked) {
    SetAfterLastAttribute(pChecked, nullptr);
  }
  if (_pPageDocument != nullptr) {
    _pPageDocument->first_child = _pPageFirstChild;
  }
}

}  // namespace aeronet::internal
