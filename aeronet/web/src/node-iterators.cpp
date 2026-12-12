#include "node-iterators.hpp"

#include <lexbor/dom/interfaces/node.h>
#include <quickjs.h>

#include <cassert>

#include "js-dom.hpp"
#include "js-engine.hpp"
#include "page.hpp"

namespace aeronet::internal {

namespace {

// The node after the subtree of pNode in the tree of pRoot, null if none.
lxb_dom_node_t* FollowingSubtree(const lxb_dom_node_t* pNode, const lxb_dom_node_t* pRoot) noexcept {
  for (; pNode != pRoot; pNode = pNode->parent) {
    if (pNode->next != nullptr) {
      return pNode->next;
    }
  }
  return nullptr;
}

NodeIterators::Position& PositionOf(JSValueConst self) noexcept {
  JSClassID classId = 0;
  void* pPosition = JS_GetAnyOpaque(self, &classId);
  assert(pPosition != nullptr);  // only called by the prelude, which keeps the position to itself
  return *static_cast<NodeIterators::Position*>(pPosition);
}

void FreePosition(JSRuntime* pRuntime, JSValueConst object) noexcept {
  JSClassID classId = 0;
  auto* pPosition = static_cast<NodeIterators::Position*>(JS_GetAnyOpaque(object, &classId));
  if (pPosition != nullptr) {
    *pPosition->pLink = pPosition->pNext;
    if (pPosition->pNext != nullptr) {
      pPosition->pNext->pLink = pPosition->pLink;
    }
    js_free_rt(pRuntime, pPosition);
  }
}

JSValue GetNode(JSContext* pCtx, JSValueConst self) { return Page::Of(pCtx).wrap(PositionOf(self).pReference); }

JSValue GetBefore(JSContext* pCtx, JSValueConst self) { return JS_NewBool(pCtx, PositionOf(self).before); }

JSValue MovePosition(JSContext* pCtx, JSValueConst self, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc == 2);
  lxb_dom_node_t* pNode = NodeOf(pCtx, argv[0]);
  if (pNode == nullptr) {  // a script replaced the members of Node that the iterator walks the tree with
    return ThrowIllegalInvocation(pCtx);
  }
  NodeIterators::Position& position = PositionOf(self);
  position.pReference = pNode;
  position.before = JS_ToBool(pCtx, argv[1]) > 0;
  return JS_UNDEFINED;
}

constexpr JSCFunctionListEntry kPositionFunctions[]{
    JS_CGETSET_DEF("node", (&JsGetter<GetNode>), nullptr),
    JS_CGETSET_DEF("before", (&JsGetter<GetBefore>), nullptr),
    JS_CFUNC_DEF("move", 2, &JsMethod<MovePosition>),
};

}  // namespace

// DOM "NodeIterator pre-remove steps".
void NodeIterators::MoveOff(Position& position, const lxb_dom_node_t* pNode) noexcept {
  const lxb_dom_node_t* pAncestor = position.pReference;
  while (pAncestor != nullptr && pAncestor != position.pRoot && pAncestor != pNode) {
    pAncestor = pAncestor->parent;
  }
  if (pAncestor == nullptr || pAncestor == position.pRoot) {
    return;
  }
  if (position.before) {
    if (lxb_dom_node_t* pFollowing = FollowingSubtree(pNode, position.pRoot)) {
      position.pReference = pFollowing;
      return;
    }
    position.before = false;
  }
  position.pReference = pNode->parent;
  if (pNode->prev != nullptr) {
    position.pReference = pNode->prev;
    while (position.pReference->last_child != nullptr) {
      position.pReference = position.pReference->last_child;
    }
  }
}

// MoveOff() for each child in turn: none is left before the last one.
void NodeIterators::MoveOffChildren(Position& position, lxb_dom_node_t* pParent) noexcept {
  const lxb_dom_node_t* pAncestor = position.pReference;
  while (pAncestor != nullptr && pAncestor != position.pRoot && pAncestor->parent != pParent) {
    pAncestor = pAncestor->parent;
  }
  if (pAncestor == nullptr || pAncestor == position.pRoot) {
    return;
  }
  lxb_dom_node_t* pFollowing = position.before ? FollowingSubtree(pParent, position.pRoot) : nullptr;
  position.before = pFollowing != nullptr;
  position.pReference = position.before ? pFollowing : pParent;
}

JSValue NodeIterators::newPosition(JSContext* pCtx, lxb_dom_node_t* pRoot) {
  if (_classId == 0) {
    JsValue prototype(pCtx, JS_NewObject(pCtx));
    if (JS_IsException(prototype.get()) || !SetFunctions(pCtx, prototype.get(), kPositionFunctions)) {
      return JS_EXCEPTION;
    }
    _classId = NewClass(pCtx, "NodeIteratorPosition", nullptr, &FreePosition);
    if (_classId == 0) {
      return JS_EXCEPTION;
    }
    JS_SetClassProto(pCtx, _classId, prototype.release());
  }
  JsValue object(pCtx, JS_NewObjectClass(pCtx, _classId));
  if (JS_IsException(object.get())) {
    return JS_EXCEPTION;
  }
  auto* pPosition = static_cast<Position*>(js_malloc(pCtx, sizeof(Position)));
  if (pPosition == nullptr) {
    return JS_EXCEPTION;
  }
  *pPosition = {pRoot, pRoot, _pFirst, &_pFirst, true};
  if (_pFirst != nullptr) {
    _pFirst->pLink = &pPosition->pNext;
  }
  _pFirst = pPosition;
  SetOpaque(object.get(), pPosition);
  return object.release();
}

JSValue NewIteratorPosition(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc == 1);
  lxb_dom_node_t* pRoot = NodeOf(pCtx, argv[0]);
  return pRoot == nullptr ? ThrowIllegalInvocation(pCtx) : Page::Of(pCtx).nodeIterators().newPosition(pCtx, pRoot);
}

}  // namespace aeronet::internal
