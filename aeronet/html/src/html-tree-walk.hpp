#pragma once

#include <lexbor/core/str.h>
#include <lexbor/dom/interfaces/character_data.h>
#include <lexbor/dom/interfaces/node.h>

#include <cassert>
#include <string_view>

namespace aeronet::internal {

// Calls fn(lxb_dom_node_t*) for each node from pFirst to pEnd (excluded, null for after the last one), siblings, and
// for their descendants, in document order (pre-order depth-first), until it returns false. No node when pFirst is
// pEnd. Iterative, as scripts can nest elements at any depth.
template <class Fn>
void WalkSubtrees(lxb_dom_node_t* pFirst, const lxb_dom_node_t* pEnd, Fn fn) {
  if (pFirst == pEnd) {
    return;
  }
  const lxb_dom_node_t* pParent = pFirst->parent;  // null out of a tree
  for (lxb_dom_node_t* pNode = pFirst; pNode != pEnd && fn(pNode);) {
    if (pNode->first_child != nullptr) {
      pNode = pNode->first_child;
      continue;
    }
    while (pNode->next == nullptr) {
      pNode = pNode->parent;
      if (pNode == pParent) {
        return;
      }
    }
    pNode = pNode->next;
  }
}

// WalkSubtrees() of the children of pRoot: its descendants, without itself.
template <class Fn>
void WalkDescendants(lxb_dom_node_t* pRoot, Fn fn) {
  WalkSubtrees(pRoot->first_child, nullptr, fn);
}

// The root of the tree of pNode: itself out of a tree. The contents of a template are a tree of their own. Node is
// lxb_dom_node_t, const or not.
template <class Node>
Node* RootNodeOf(Node* pNode) noexcept {
  while (pNode->parent != nullptr) {
    pNode = pNode->parent;
  }
  return pNode;
}

// The first element among pNode (can be null) and its siblings in the direction of kNext, null if none.
template <lxb_dom_node_t* lxb_dom_node_t::* kNext>
lxb_dom_node_t* FirstElementNodeFrom(lxb_dom_node_t* pNode) noexcept {
  while (pNode != nullptr && pNode->type != LXB_DOM_NODE_TYPE_ELEMENT) {
    pNode = pNode->*kNext;
  }
  return pNode;
}

// Text and CDATA section nodes (the Text nodes of the DOM).
inline bool IsTextNode(const lxb_dom_node_t* pNode) noexcept {
  return pNode->type == LXB_DOM_NODE_TYPE_TEXT || pNode->type == LXB_DOM_NODE_TYPE_CDATA_SECTION;
}

// Text nodes and comments: the nodes with data that CharacterDataView() reads.
inline bool IsCharacterData(const lxb_dom_node_t* pNode) noexcept {
  return IsTextNode(pNode) || pNode->type == LXB_DOM_NODE_TYPE_COMMENT;
}

// The data of pNode, a character data node, valid until it changes.
inline std::string_view CharacterDataView(const lxb_dom_node_t* pNode) noexcept {
  assert(IsCharacterData(pNode));
  // The character data interfaces start with their node.
  const lexbor_str_t& data = reinterpret_cast<const lxb_dom_character_data_t*>(pNode)->data;
  return {reinterpret_cast<const char*>(data.data), data.length};
}

}  // namespace aeronet::internal
