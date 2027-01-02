#include "html-node-ops.hpp"

#include <lexbor/core/base.h>
#include <lexbor/core/str.h>
#include <lexbor/core/types.h>
#include <lexbor/dom/interfaces/attr.h>
#include <lexbor/dom/interfaces/character_data.h>
#include <lexbor/dom/interfaces/comment.h>
#include <lexbor/dom/interfaces/document.h>
#include <lexbor/dom/interfaces/document_fragment.h>
#include <lexbor/dom/interfaces/document_type.h>
#include <lexbor/dom/interfaces/element.h>
#include <lexbor/dom/interfaces/node.h>
#include <lexbor/dom/interfaces/text.h>
#include <lexbor/html/interfaces/template_element.h>
#include <lexbor/ns/ns.h>
#include <lexbor/url/url.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <initializer_list>
#include <string_view>

#include "aeronet/html-element.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/tolower-str.hpp"
#include "aeronet/vector.hpp"
#include "html-node-access.hpp"
#include "html-tree-walk.hpp"
#include "lexbor-utils.hpp"

namespace aeronet::internal {

namespace {

// Parses 'input' against pBase (can be null). Null when it is not a valid URL, which is also how lexbor reports most
// allocation failures of its URL parser.
lxb_url_t* ParseUrl(lxb_url_parser_t* pParser, const lxb_url_t* pBase, std::string_view input) {
  lxb_url_parser_clean(pParser);
  lxb_url_t* pUrl = lxb_url_parse(pParser, pBase, Chars(input), input.size());
  // lexbor leaves the case of a host with a percent-encoded character: "http://%45xample.com" has another origin.
  if (pUrl != nullptr && pUrl->host.type == LXB_URL_HOST_TYPE_DOMAIN && input.contains('%')) {
    lexbor_str_t& domain = pUrl->host.u.domain;
    tolower(reinterpret_cast<char*>(domain.data), domain.length);
  }
  return pUrl;
}

// Whether pNode is the contents of a template (a document fragment out of the tree, whose host is the template).
bool IsTemplateContents(const lxb_dom_node_t* pNode) noexcept {
  return pNode != nullptr && pNode->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT &&
         reinterpret_cast<const lxb_dom_document_fragment_t*>(pNode)->host != nullptr;
}

// Whether pNode is the ancestor of another node: it has children, or it is a template whose contents have some.
bool HasDescendants(const lxb_dom_node_t* pNode) noexcept {
  return pNode->first_child != nullptr ||
         (IsHtmlTemplate(pNode) &&
          reinterpret_cast<const lxb_html_template_element_t*>(pNode)->content->node.first_child != nullptr);
}

// The node after pNode in the walk of the subtree of pTop, in pre-order, the contents of its templates included: those
// of a template come before its children. Null after the last one. Iterative: the templates can be nested at any
// depth by the scripts.
lxb_dom_node_t* NextInSubtree(lxb_dom_node_t* pNode, const lxb_dom_node_t* pTop) noexcept {
  if (const lxb_dom_node_t* pContents = ChildrenParent(pNode);
      pContents != pNode && pContents->first_child != nullptr) {
    return pContents->first_child;
  }
  if (pNode->first_child != nullptr) {
    return pNode->first_child;
  }
  while (pNode != pTop) {
    if (pNode->next != nullptr) {
      return pNode->next;
    }
    if (IsTemplateContents(pNode->parent)) {
      // The contents of a template are walked: then its children.
      pNode = &reinterpret_cast<lxb_dom_document_fragment_t*>(pNode->parent)->host->node;
      if (pNode->first_child != nullptr) {
        return pNode->first_child;
      }
    } else {
      pNode = pNode->parent;
    }
  }
  return nullptr;
}

}  // namespace

std::size_t NodeMemory(const lxb_dom_node_t* pNode) noexcept {
  std::size_t memory = kNodeMemory;
  if (pNode->type == LXB_DOM_NODE_TYPE_ELEMENT) {
    for (const lxb_dom_attr_t* pAttr = reinterpret_cast<const lxb_dom_element_t*>(pNode)->first_attr; pAttr != nullptr;
         pAttr = pAttr->next) {
      memory += kNodeMemory + (pAttr->value != nullptr ? pAttr->value->length : 0);
    }
  } else {
    memory += CharacterDataView(pNode).size();
  }
  return memory;
}

std::size_t NodesMemory(lxb_dom_node_t* pFirst, const lxb_dom_node_t* pEnd) noexcept {
  std::size_t memory = 0;
  for (lxb_dom_node_t* pTop = pFirst; pTop != pEnd; pTop = pTop->next) {
    lxb_dom_node_t* pNode = pTop;
    do {
      memory += NodeMemory(pNode);
      pNode = NextInSubtree(pNode, pTop);
    } while (pNode != nullptr);
  }
  return memory;
}

lxb_dom_node_t* NewTextNode(lxb_dom_node_t* pNode, std::string_view text) {
  return &CheckCreated(lxb_dom_document_create_text_node(pNode->owner_document, Chars(text), text.size()))
              ->char_data.node;
}

lxb_dom_node_t* NewCommentNode(lxb_dom_node_t* pNode, std::string_view text) {
  return &CheckCreated(lxb_dom_document_create_comment(pNode->owner_document, Chars(text), text.size()))
              ->char_data.node;
}

lxb_dom_node_t* NewDocumentFragment(lxb_dom_node_t* pNode) {
  return &CheckCreated(lxb_dom_document_create_document_fragment(pNode->owner_document))->node;
}

lxb_dom_node_t* CreatedDocumentOf(lxb_dom_node_t* pNode) noexcept {
  const lxb_dom_node_t* pPageDocument = &pNode->owner_document->node;
  while (true) {
    if (IsTemplateContents(pNode)) {
      pNode = &reinterpret_cast<lxb_dom_document_fragment_t*>(pNode)->host->node;
    } else if (pNode->parent != nullptr) {
      pNode = pNode->parent;
    } else {
      return pNode->type == LXB_DOM_NODE_TYPE_DOCUMENT && pNode != pPageDocument ? pNode : nullptr;
    }
  }
}

lxb_dom_node_t* NewElementNs(lxb_dom_node_t* pNode, std::string_view namespaceUri, std::string_view qualifiedName) {
  const std::size_t colon = qualifiedName.find(':');
  const std::string_view localName = colon == std::string_view::npos ? qualifiedName : qualifiedName.substr(colon + 1);
  const std::string_view prefix = colon == std::string_view::npos ? std::string_view{} : qualifiedName.substr(0, colon);

  // A null namespace or prefix is a null pointer for lexbor.
  return &CheckCreated(lxb_dom_element_create(pNode->owner_document, Chars(localName), localName.size(),
                                              namespaceUri.empty() ? nullptr : Chars(namespaceUri), namespaceUri.size(),
                                              prefix.empty() ? nullptr : Chars(prefix), prefix.size(), nullptr, 0,
                                              false))
              ->node;
}

std::string_view NamespaceUri(const lxb_dom_node_t* pElement) noexcept {
  std::size_t size = 0;
  // Null with a size of 0 for an unknown namespace.
  const lxb_char_t* pUri = lxb_ns_by_id(pElement->owner_document->ns, pElement->ns, &size);
  return {reinterpret_cast<const char*>(pUri), size};
}

namespace {

// A copy of pNode alone (with its attributes for an element), without user pointer, reported to onCloned (can be null).
lxb_dom_node_t* CloneOne(lxb_dom_node_t* pNode, ClonedFn onCloned, void* pData) {
  lxb_dom_node_t* pCopy = nullptr;
  if (pNode->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) {
    // lexbor 3.0.1 copies a fragment into a plain node, smaller than a fragment (lxb_html_interface_clone): reading its
    // host would overflow it.
    pCopy = NewDocumentFragment(pNode);
  } else {
    lxb_dom_document_t* pDocument = pNode->owner_document;
    pCopy = static_cast<lxb_dom_node_t*>(CheckCreated(pDocument->clone_interface(pDocument, pNode)));
    pCopy->user = nullptr;
    if (pNode->type == LXB_DOM_NODE_TYPE_ELEMENT) {
      // lexbor 3.0.1 copies the local name and the prefix, not the qualified name: the names of its document, shared.
      lxb_dom_element_t* pElementCopy = AsElement(pCopy);
      pElementCopy->qualified_name = AsElement(pNode)->qualified_name;
      pElementCopy->upper_name = AsElement(pNode)->upper_name;
    }
  }
  if (onCloned != nullptr) {
    onCloned(pNode, pCopy, pData);
  }
  return pCopy;
}

// A node whose children are copied into its copy.
struct CopiedParent {
  lxb_dom_node_t* pSource;
  lxb_dom_node_t* pCopy;
};

}  // namespace

lxb_dom_node_t* CloneNode(lxb_dom_node_t* pNode, bool deep, ClonedFn onCloned, void* pData) {
  lxb_dom_node_t* pCopy = CloneOne(pNode, onCloned, pData);
  if (!deep) {
    return pCopy;
  }
  // The parents whose children are left to copy: each copy is a child of its parent copy, in order.
  vector<CopiedParent> parents(1U, CopiedParent(pNode, pCopy));
  while (!parents.empty()) {
    const CopiedParent parent = parents.pop_back_val();
    if (lxb_dom_node_t* pContents = ChildrenParent(parent.pSource); pContents != parent.pSource) {
      // A template, whose copy has its own empty contents (HTML "cloning steps" of a template).
      parents.emplace_back(pContents, ChildrenParent(parent.pCopy));
    }
    for (lxb_dom_node_t* pChild = parent.pSource->first_child; pChild != nullptr; pChild = pChild->next) {
      lxb_dom_node_t* pChildCopy = CloneOne(pChild, onCloned, pData);
      InsertNode(parent.pCopy, pChildCopy, nullptr);
      if (pChild->first_child != nullptr || ChildrenParent(pChild) != pChild) {
        parents.emplace_back(pChild, pChildCopy);
      }
    }
  }
  return pCopy;
}

namespace {

// The text of pStr, empty when null.
std::string_view View(const lexbor_str_t* pStr) noexcept {
  return pStr == nullptr ? std::string_view{}
                         : std::string_view(reinterpret_cast<const char*>(pStr->data), pStr->length);
}

// Names are compared by their identifiers, those of their document.
bool SameName(const lxb_dom_node_t& lhs, const lxb_dom_node_t& rhs) noexcept {
  return lhs.local_name == rhs.local_name && lhs.ns == rhs.ns;
}

bool SameAttribute(const lxb_dom_attr_t& lhs, const lxb_dom_attr_t& rhs) noexcept {
  return SameName(lhs.node, rhs.node) && View(lhs.value) == View(rhs.value);
}

bool HaveSameAttributes(const lxb_dom_element_t& lhs, const lxb_dom_element_t& rhs) noexcept {
  // Most often in the same order.
  const lxb_dom_attr_t* pLhs = lhs.first_attr;
  const lxb_dom_attr_t* pRhs = rhs.first_attr;
  while (pLhs != nullptr && pRhs != nullptr && SameAttribute(*pLhs, *pRhs)) {
    pLhs = pLhs->next;
    pRhs = pRhs->next;
  }
  // The names of an element are distinct: with as many attributes left in both, each one needs its equal in the other.
  const lxb_dom_attr_t* pFirstRhs = pRhs;
  for (; pLhs != nullptr && pRhs != nullptr; pLhs = pLhs->next, pRhs = pRhs->next) {
    const lxb_dom_attr_t* pEqual = pFirstRhs;
    while (pEqual != nullptr && !SameAttribute(*pLhs, *pEqual)) {
      pEqual = pEqual->next;
    }
    if (pEqual == nullptr) {
      return false;
    }
  }
  return pLhs == nullptr && pRhs == nullptr;
}

// Whether lhs and rhs are equal without their children.
bool SameNode(const lxb_dom_node_t& lhs, const lxb_dom_node_t& rhs) noexcept {
  if (lhs.type != rhs.type) {
    return false;
  }
  switch (lhs.type) {
    case LXB_DOM_NODE_TYPE_ELEMENT:
      return SameName(lhs, rhs) && lhs.prefix == rhs.prefix &&
             HaveSameAttributes(reinterpret_cast<const lxb_dom_element_t&>(lhs),
                                reinterpret_cast<const lxb_dom_element_t&>(rhs));
    case LXB_DOM_NODE_TYPE_TEXT:
    case LXB_DOM_NODE_TYPE_CDATA_SECTION:
    case LXB_DOM_NODE_TYPE_COMMENT:
      return CharacterDataView(&lhs) == CharacterDataView(&rhs);
    case LXB_DOM_NODE_TYPE_DOCUMENT_TYPE: {
      const auto& lhsType = reinterpret_cast<const lxb_dom_document_type_t&>(lhs);
      const auto& rhsType = reinterpret_cast<const lxb_dom_document_type_t&>(rhs);
      return lhsType.name == rhsType.name && View(&lhsType.public_id) == View(&rhsType.public_id) &&
             View(&lhsType.system_id) == View(&rhsType.system_id);
    }
    default:
      return true;  // documents and document fragments: their children
  }
}

}  // namespace

bool NodesEqual(const lxb_dom_node_t* pNode, const lxb_dom_node_t* pOther) noexcept {
  // The two subtrees are walked together, in pre-order.
  const lxb_dom_node_t* pTop = pNode;
  while (SameNode(*pNode, *pOther)) {
    if ((pNode->first_child == nullptr) != (pOther->first_child == nullptr)) {
      return false;
    }
    if (pNode->first_child != nullptr) {
      pNode = pNode->first_child;
      pOther = pOther->first_child;
      continue;
    }
    while (pNode != pTop && pNode->next == nullptr) {
      if (pOther->next != nullptr) {
        return false;
      }
      pNode = pNode->parent;
      pOther = pOther->parent;
    }
    if (pNode == pTop) {
      return true;
    }
    if (pOther->next == nullptr) {
      return false;
    }
    pNode = pNode->next;
    pOther = pOther->next;
  }
  return false;
}

void SetNodeData(lxb_dom_node_t* pNode, std::string_view data) {
  assert(IsCharacterData(pNode));
  // The character data interfaces start with their node.
  auto* pCharacterData = reinterpret_cast<lxb_dom_character_data_t*>(pNode);
  lexbor_str_t& str = pCharacterData->data;
  if (str.data != nullptr && lexbor_str_size(&str) == data.size()) {
    // lexbor 3.0.1 does not count the null terminator that it writes: it would overflow a buffer of the size of 'data'.
    CheckCreated(lexbor_str_realloc(&str, pNode->owner_document->text, data.size() + 1U));
  }
  // The whole data is replaced: lexbor ignores the range.
  CheckStatus(lxb_dom_character_data_replace(pCharacterData, Chars(data), data.size(), 0, 0));
}

bool IsHostIncludingInclusiveAncestor(const lxb_dom_node_t* pNode, const lxb_dom_node_t* pParent) noexcept {
  // A node without descendants (an element just created, a text node) is only its own ancestor: no walk up the tree,
  // which would make the insertions of new nodes at a growing depth quadratic.
  if (!HasDescendants(pNode)) {
    return pNode == pParent;
  }
  const lxb_dom_node_t* pAncestor = pParent;
  while (pAncestor != nullptr && pAncestor != pNode) {
    // The contents of a template have no parent: the walk goes on with the template.
    pAncestor = IsTemplateContents(pAncestor)
                    ? &reinterpret_cast<const lxb_dom_document_fragment_t*>(pAncestor)->host->node
                    : pAncestor->parent;
  }
  return pAncestor != nullptr;
}

void InsertNode(lxb_dom_node_t* pParent, lxb_dom_node_t* pNode, lxb_dom_node_t* pReference) noexcept {
  assert(pNode->parent == nullptr);
  if (pReference != nullptr) {
    assert(pReference->parent == pParent);
    lxb_dom_node_insert_before(pReference, pNode);
  } else {
    lxb_dom_node_insert_child(pParent, pNode);
  }
}

void RemoveNode(lxb_dom_node_t* pNode) noexcept { lxb_dom_node_remove(pNode); }

InsertionPoint AdjacentInsertionPoint(lxb_dom_node_t* pElement, HtmlInsertPosition position) noexcept {
  switch (position) {
    case HtmlInsertPosition::BeforeBegin:
      return {pElement->parent, pElement};
    case HtmlInsertPosition::AfterBegin:
      return {pElement, pElement->first_child};
    case HtmlInsertPosition::BeforeEnd:
      return {pElement, nullptr};
    default:
      assert(position == HtmlInsertPosition::AfterEnd);
      return {pElement->parent, pElement->next};
  }
}

bool CanInsertAdjacent(const InsertionPoint& point) noexcept {
  return point.pParent != nullptr && point.pParent->type != LXB_DOM_NODE_TYPE_DOCUMENT;
}

std::string_view DomTagName(lxb_dom_node_t* pElement) {
  std::size_t size = 0;
  // The upper-case name of an HTML element is added to the names of its document by the first call.
  const lxb_char_t* pName = CheckCreated(lxb_dom_element_tag_name(AsElement(pElement), &size));
  return {reinterpret_cast<const char*>(pName), size};
}

UrlResolver::UrlResolver() {
  // The memory of the URLs is created by the initialization, and destroyed with them by the destructor.
  CheckStatus(lxb_url_parser_init(&_parser, nullptr));
}

UrlResolver::~UrlResolver() {
  lxb_url_parser_memory_destroy(&_parser);
  lxb_url_parser_destroy(&_parser, false);
}

std::string_view UrlResolver::resolve(std::string_view base, std::string_view input) {
  if (std::string_view(_base) != base) {
    _pBase = lxb_url_destroy(_pBase);
    _base.clear();
    if (!base.empty()) {
      _base.reserve(base.size());  // before the parsing: nothing fails once the base is parsed
      _pBase = ParseUrl(&_parser, nullptr, base);
      if (_pBase == nullptr) {
        return {};  // not kept: the failure can be an allocation failure
      }
      _base.unchecked_append(base);
    }
  }
  lxb_url_t* pUrl = ParseUrl(&_parser, _pBase, input);
  _url.clear();
  if (pUrl == nullptr) {
    return {};
  }
  SerializationAppender<RawChars> appender(_url);
  const lxb_status_t status = lxb_url_serialize(pUrl, &SerializationAppender<RawChars>::Append, &appender, false);
  lxb_url_destroy(pUrl);
  appender.finish(status);
  _url.push_back('\0');
  _url.setSize(_url.size() - 1U);
  return _url;
}

std::string_view UrlResolver::resolve(std::string_view base, std::initializer_list<std::string_view> inputParts) {
  _input.clear();
  _input.reserve(std::ranges::fold_left(inputParts, std::size_t{0},
                                        [](std::size_t sum, std::string_view part) { return sum + part.size(); }));
  char* pData = _input.data();
  for (const std::string_view part : inputParts) {
    pData = Append(part, pData);
  }
  _input.setEnd(pData);
  return resolve(base, std::string_view(_input));
}

}  // namespace aeronet::internal
