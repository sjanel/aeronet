#pragma once

#include <quickjs.h>

struct lxb_dom_node;

namespace aeronet::internal {

// The positions of the NodeIterator objects of a page, moved off the nodes that scripts remove. Each one is owned by a
// JavaScript object that its NodeIterator keeps: an iterator no longer used costs nothing.
class NodeIterators {
 public:
  struct Position {
    lxb_dom_node* pRoot;
    lxb_dom_node* pReference;
    Position* pNext;   // in the list of the positions of the page
    Position** pLink;  // the pointer of this list to this position
    bool before;       // whether the iterator is before its reference, after it otherwise
  };

  NodeIterators() noexcept = default;

  NodeIterators(const NodeIterators&) = delete;
  NodeIterators& operator=(const NodeIterators&) = delete;
  NodeIterators(NodeIterators&&) = delete;
  NodeIterators& operator=(NodeIterators&&) = delete;

  ~NodeIterators() = default;

  // A script is about to remove pNode from its parent.
  void removing(const lxb_dom_node* pNode) noexcept {
    for (Position* pPosition = _pFirst; pPosition != nullptr; pPosition = pPosition->pNext) {
      MoveOff(*pPosition, pNode);
    }
  }

  // A script is about to remove all the children of pParent.
  void removingChildren(lxb_dom_node* pParent) noexcept {
    for (Position* pPosition = _pFirst; pPosition != nullptr; pPosition = pPosition->pNext) {
      MoveOffChildren(*pPosition, pParent);
    }
  }

  // A new position before pRoot, the root of an iterator: an object with the fields 'node' and 'before', and
  // move(node, before). JS_EXCEPTION, the exception pending, on memory exhaustion.
  [[nodiscard]] JSValue newPosition(JSContext* pCtx, lxb_dom_node* pRoot);

 private:
  static void MoveOff(Position& position, const lxb_dom_node* pNode) noexcept;
  static void MoveOffChildren(Position& position, lxb_dom_node* pParent) noexcept;

  Position* _pFirst{};
  JSClassID _classId{};  // of the position objects, registered with the first one
};

// newIteratorPosition(root), a native helper of the prelude for NodeIterator (see NodeIterators::newPosition()). Throws
// a TypeError when 'root' is not a node.
JSValue NewIteratorPosition(JSContext* pCtx, JSValueConst self, int argc, JSValueConst* argv);

}  // namespace aeronet::internal
