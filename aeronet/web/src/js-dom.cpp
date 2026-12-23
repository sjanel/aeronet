// The DOM bindings of a page: wrappers of the lexbor nodes of its HtmlDocument, whose mutations go through HtmlElement
// and the node operations of aeronet_html (html-node-ops.hpp). Each node has one wrapper, cached in the user pointer of
// its lexbor node (the one of the document node holds the query engine of HtmlDocument: the document wrapper is the
// first one kept by the page) and kept until the page dies.

#include "js-dom.hpp"

#include <lexbor/core/base.h>
#include <lexbor/core/str.h>
#include <lexbor/dom/interfaces/character_data.h>
#include <lexbor/dom/interfaces/node.h>
#include <lexbor/ns/const.h>
#include <lexbor/tag/const.h>
#include <quickjs.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

#include "aeronet/ascii-whitespace-tokens-iterator.hpp"
#include "aeronet/cookie-jar.hpp"
#include "aeronet/html-document.hpp"
#include "aeronet/html-element.hpp"
#include "aeronet/small-vector.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "html-node-access.hpp"
#include "html-node-ops.hpp"
#include "html-tree-walk.hpp"
#include "js-dom-bindings.hpp"
#include "js-engine.hpp"
#include "js-form.hpp"
#include "js-prelude.hpp"
#include "page.hpp"

namespace aeronet::internal {

namespace {

// The classes of the node wrappers, consecutive from Page::firstNodeClass(), each with the prototype of its interface.
// The HTML elements all have the prototype of HTMLElement: the interface of a tag (HTMLDivElement...) recognizes its
// elements by Symbol.hasInstance (see InstallHtmlInterface()), rather than by a prototype of its own that each property
// lookup on its elements would cross (3 ns each).
enum class NodeClass : uint8_t {
  Node,
  Element,
  HtmlElement,
  Text,
  Comment,
  Document,
  DocumentFragment,
  SvgElement,
  Count,
};

constexpr unsigned kNbNodeClasses = static_cast<unsigned>(NodeClass::Count);

// The HTML element interfaces of InstallHtmlInterface(), in the order of kHtmlInterfaces.
enum class HtmlInterfaceId : uint8_t {
  Media,  // HTMLMediaElement, the parent of the audio and video ones
  Anchor,
  Audio,
  Body,
  Button,
  Canvas,
  Div,
  Form,
  Head,
  Heading,
  Html,
  IFrame,
  Image,
  Input,
  Label,
  Li,
  Link,
  Meta,
  OList,
  Option,
  Paragraph,
  Pre,
  Script,
  Select,
  Span,
  Style,
  Table,
  TableCell,
  TableRow,
  TableSection,
  Template,
  TextArea,
  Title,
  UList,
  Video,
  None,
};

static_assert(static_cast<std::size_t>(HtmlInterfaceId::None) == kNbHtmlInterfaces);

// The interface of the HTML elements of tag 'tag', None for HTMLElement itself.
constexpr HtmlInterfaceId HtmlInterfaceOfTag(uintptr_t tag) noexcept {
  switch (tag) {
    case LXB_TAG_A:
      return HtmlInterfaceId::Anchor;
    case LXB_TAG_AUDIO:
      return HtmlInterfaceId::Audio;
    case LXB_TAG_BODY:
      return HtmlInterfaceId::Body;
    case LXB_TAG_BUTTON:
      return HtmlInterfaceId::Button;
    case LXB_TAG_CANVAS:
      return HtmlInterfaceId::Canvas;
    case LXB_TAG_DIV:
      return HtmlInterfaceId::Div;
    case LXB_TAG_FORM:
      return HtmlInterfaceId::Form;
    case LXB_TAG_HEAD:
      return HtmlInterfaceId::Head;
    case LXB_TAG_H1:
    case LXB_TAG_H2:
    case LXB_TAG_H3:
    case LXB_TAG_H4:
    case LXB_TAG_H5:
    case LXB_TAG_H6:
      return HtmlInterfaceId::Heading;
    case LXB_TAG_HTML:
      return HtmlInterfaceId::Html;
    case LXB_TAG_IFRAME:
      return HtmlInterfaceId::IFrame;
    case LXB_TAG_IMG:
      return HtmlInterfaceId::Image;
    case LXB_TAG_INPUT:
      return HtmlInterfaceId::Input;
    case LXB_TAG_LABEL:
      return HtmlInterfaceId::Label;
    case LXB_TAG_LI:
      return HtmlInterfaceId::Li;
    case LXB_TAG_LINK:
      return HtmlInterfaceId::Link;
    case LXB_TAG_META:
      return HtmlInterfaceId::Meta;
    case LXB_TAG_OL:
      return HtmlInterfaceId::OList;
    case LXB_TAG_OPTION:
      return HtmlInterfaceId::Option;
    case LXB_TAG_P:
      return HtmlInterfaceId::Paragraph;
    case LXB_TAG_PRE:
      return HtmlInterfaceId::Pre;
    case LXB_TAG_SCRIPT:
      return HtmlInterfaceId::Script;
    case LXB_TAG_SELECT:
      return HtmlInterfaceId::Select;
    case LXB_TAG_SPAN:
      return HtmlInterfaceId::Span;
    case LXB_TAG_STYLE:
      return HtmlInterfaceId::Style;
    case LXB_TAG_TABLE:
      return HtmlInterfaceId::Table;
    case LXB_TAG_TD:
    case LXB_TAG_TH:
      return HtmlInterfaceId::TableCell;
    case LXB_TAG_TR:
      return HtmlInterfaceId::TableRow;
    case LXB_TAG_THEAD:
    case LXB_TAG_TBODY:
    case LXB_TAG_TFOOT:
      return HtmlInterfaceId::TableSection;
    case LXB_TAG_TEMPLATE:
      return HtmlInterfaceId::Template;
    case LXB_TAG_TEXTAREA:
      return HtmlInterfaceId::TextArea;
    case LXB_TAG_TITLE:
      return HtmlInterfaceId::Title;
    case LXB_TAG_UL:
      return HtmlInterfaceId::UList;
    case LXB_TAG_VIDEO:
      return HtmlInterfaceId::Video;
    default:
      return HtmlInterfaceId::None;
  }
}

// The class of the wrapper of pNode, not the document node (its wrapper is created by InstallDom()).
NodeClass NodeClassOf(const lxb_dom_node_t* pNode) noexcept {
  switch (pNode->type) {
    case LXB_DOM_NODE_TYPE_ELEMENT:
      if (pNode->ns == LXB_NS_HTML) {
        return NodeClass::HtmlElement;
      }
      return pNode->ns == LXB_NS_SVG ? NodeClass::SvgElement : NodeClass::Element;
    case LXB_DOM_NODE_TYPE_TEXT:
    case LXB_DOM_NODE_TYPE_CDATA_SECTION:
      return NodeClass::Text;
    case LXB_DOM_NODE_TYPE_COMMENT:
      return NodeClass::Comment;
    case LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT:
      return NodeClass::DocumentFragment;
    case LXB_DOM_NODE_TYPE_DOCUMENT:
      return NodeClass::Document;  // one created by a script
    default:
      return NodeClass::Node;  // the doctype
  }
}

HtmlElement Element(lxb_dom_node_t* pNode) noexcept { return HtmlNodeAccess::Element(pNode); }

std::string_view Data(const lxb_dom_node_t* pNode) noexcept {
  // The character data interfaces start with their node.
  const lexbor_str_t& data = reinterpret_cast<const lxb_dom_character_data_t*>(pNode)->data;
  return {reinterpret_cast<const char*>(data.data), data.length};
}

// The node argument argv[index] of 'function': null, with a TypeError thrown, when it is missing or not a node.
lxb_dom_node_t* NodeArgument(JSContext* pCtx, int argc, JSValueConst* argv, int index, const char* function) noexcept {
  if (index >= argc) {
    ThrowMissingArguments(pCtx, function, index + 1);
    return nullptr;
  }
  lxb_dom_node_t* pNode = NodeOf(pCtx, argv[index]);
  if (pNode == nullptr) {
    JS_ThrowTypeError(pCtx, "%s: parameter %d is not of type 'Node'", function, index + 1);
  }
  return pNode;
}

// Whether the nullable node argument argv[index] (Node? in WebIDL) is null: undefined converts to null. A missing
// argument is not null: NodeArgument() then throws, as the argument is required.
bool IsNullNodeArgument(int argc, JSValueConst* argv, int index) noexcept {
  return index < argc && (JS_IsNull(argv[index]) || JS_IsUndefined(argv[index]));
}

// Upper-case for the HTML elements of an HTML document.
JSValue TagName(JSContext* pCtx, lxb_dom_node_t* pNode) { return NewString(pCtx, DomTagName(pNode)); }

// The number of UTF-16 code units of the UTF-8 'str' (the length of a JavaScript string): one per code point, two for a
// code point beyond U+FFFF, which takes 4 bytes.
uint32_t Utf16Length(std::string_view str) noexcept {
  uint32_t length = 0;
  for (const char ch : str) {
    const auto byte = static_cast<unsigned char>(ch);
    length += static_cast<uint32_t>((byte & 0xC0U) != 0x80U) + static_cast<uint32_t>(byte >= 0xF0U);
  }
  return length;
}

// --- Node ---

JSValue IllegalConstructor(JSContext* pCtx, JSValueConst /*self*/, int /*argc*/, JSValueConst* /*argv*/) noexcept {
  return JS_ThrowTypeError(pCtx, "Illegal constructor");
}

JSValue GetNodeType(JSContext* pCtx, lxb_dom_node_t* pNode) {
  return JS_NewInt32(pCtx, static_cast<int32_t>(pNode->type));
}

JSValue GetNodeName(JSContext* pCtx, lxb_dom_node_t* pNode) {
  switch (pNode->type) {
    case LXB_DOM_NODE_TYPE_ELEMENT:
      return TagName(pCtx, pNode);
    case LXB_DOM_NODE_TYPE_TEXT:
      return NewString(pCtx, "#text");
    case LXB_DOM_NODE_TYPE_COMMENT:
      return NewString(pCtx, "#comment");
    case LXB_DOM_NODE_TYPE_DOCUMENT:
      return NewString(pCtx, "#document");
    case LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT:
      return NewString(pCtx, "#document-fragment");
    default:
      // The doctype of an HTML document. The HTML parser makes no CDATA section nodes (text in foreign content).
      assert(pNode->type == LXB_DOM_NODE_TYPE_DOCUMENT_TYPE);
      return NewString(pCtx, "html");
  }
}

JSValue GetParentNode(JSContext* pCtx, lxb_dom_node_t* pNode) { return Page::Of(pCtx).wrap(pNode->parent); }

JSValue GetParentElement(JSContext* pCtx, lxb_dom_node_t* pNode) {
  lxb_dom_node_t* pParent = pNode->parent;
  return pParent != nullptr && IsElement(pParent) ? Page::Of(pCtx).wrap(pParent) : JS_NULL;
}

JSValue GetChildNodes(JSContext* pCtx, lxb_dom_node_t* pNode) {
  Page& page = Page::Of(pCtx);
  JsArray children(pCtx);
  for (lxb_dom_node_t* pChild = pNode->first_child; pChild != nullptr; pChild = pChild->next) {
    if (!children.push(page.wrap(pChild))) {
      break;
    }
  }
  return children.release();
}

template <lxb_dom_node_t* lxb_dom_node_t::* kLink>
JSValue GetLinkedNode(JSContext* pCtx, lxb_dom_node_t* pNode) {
  return Page::Of(pCtx).wrap(pNode->*kLink);
}

lxb_dom_node_t* RootOf(lxb_dom_node_t* pNode) noexcept {
  while (pNode->parent != nullptr) {
    pNode = pNode->parent;
  }
  return pNode;
}

// The document whose tree has the node. That of the page for a node out of a tree, whichever document created it.
JSValue GetOwnerDocument(JSContext* pCtx, lxb_dom_node_t* pNode) {
  if (IsDocument(pNode)) {
    return JS_NULL;
  }
  Page& page = Page::Of(pCtx);
  if (page.hasInertDocuments()) {
    if (lxb_dom_node_t* pRoot = RootOf(pNode); IsDocument(pRoot)) {
      return page.wrap(pRoot);
    }
  }
  return page.wrap(page.documentNode());
}

JSValue GetIsConnected(JSContext* pCtx, lxb_dom_node_t* pNode) { return JS_NewBool(pCtx, IsDocument(RootOf(pNode))); }

// Replaces the data of pNode, a character data node, counting its size change in the native memory of the page: the
// text of a script created empty, which then starts (see Page::scriptChanged()). Returns JS_UNDEFINED, or JS_EXCEPTION
// with the error pending: out of memory when the page cannot hold it, or the uncatchable error of the script started.
JSValue SetCharacterData(JSContext* pCtx, lxb_dom_node_t* pNode, std::string_view data) {
  Page& page = Page::Of(pCtx);
  const std::size_t size = Data(pNode).size();
  const std::size_t growth = data.size() > size ? data.size() - size : 0;
  if (!page.memory().canHold(growth)) {
    return JS_ThrowOutOfMemory(pCtx);
  }

  SetNodeData(pNode, data);

  page.touchDom();
  page.memory().charge(growth);
  if (data.size() < size) {
    page.memory().release(size - data.size());
  }
  // The DOM "replace data" runs the "children changed steps" of the parent.
  return pNode->parent == nullptr || page.scriptChanged(pNode->parent) ? JS_UNDEFINED : JS_EXCEPTION;
}

}  // namespace

JSValue GetTextContent(JSContext* pCtx, lxb_dom_node_t* pNode) {
  if (IsCharacterData(pNode)) {
    return NewString(pCtx, Data(pNode));
  }
  if (!IsElement(pNode) && pNode->type != LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) {
    return JS_NULL;
  }
  // HtmlElement reads the text of the descendants of any node.
  return NewString(pCtx, Element(pNode).textContent(Page::Of(pCtx).htmlBuffer()));
}

JSValue SetTextContent(JSContext* pCtx, lxb_dom_node_t* pNode, JSValueConst value) {
  const NullableString text(pCtx, value);
  if (text.failed()) {
    return JS_EXCEPTION;
  }
  // No effect on the document and the doctype.
  if (IsCharacterData(pNode)) {
    return SetCharacterData(pCtx, pNode, text.view());
  }
  if (IsElement(pNode) || pNode->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) {
    // The former children stay in the document (see HtmlElement): the text node is new memory.
    const std::size_t memory = text.view().empty() ? 0 : kNodeMemory + text.view().size();
    Page& page = Page::Of(pCtx);
    if (!page.memory().canHold(memory)) {
      return JS_ThrowOutOfMemory(pCtx);
    }
    page.removingChildren(pNode);
    Element(pNode).setTextContent(text.view());
    page.touchDom();
    page.memory().charge(memory);
    if (!page.scriptChanged(pNode)) {  // the text of a script inserted empty
      return JS_EXCEPTION;
    }
  }
  return JS_UNDEFINED;
}

namespace {

JSValue GetNodeValue(JSContext* pCtx, lxb_dom_node_t* pNode) {
  return IsCharacterData(pNode) ? NewString(pCtx, Data(pNode)) : JS_NULL;
}

JSValue SetNodeValue(JSContext* pCtx, lxb_dom_node_t* pNode, JSValueConst value) {
  const NullableString data(pCtx, value);
  if (data.failed()) {
    return JS_EXCEPTION;
  }
  return IsCharacterData(pNode) ? SetCharacterData(pCtx, pNode, data.view()) : JS_UNDEFINED;
}

// Whether a child of pParent other than pExcluded (can be null) is of 'type'.
bool HasChildOfType(const lxb_dom_node_t* pParent, lxb_dom_node_type_t type, const lxb_dom_node_t* pExcluded) noexcept {
  for (const lxb_dom_node_t* pChild = pParent->first_child; pChild != nullptr; pChild = pChild->next) {
    if (pChild->type == type && pChild != pExcluded) {
      return true;
    }
  }
  return false;
}

// Whether pNode (can be null) or one of its siblings in the direction of kNext is of 'type'.
template <lxb_dom_node_t* lxb_dom_node_t::* kNext>
bool IsOrHasSiblingOfType(const lxb_dom_node_t* pNode, lxb_dom_node_type_t type) noexcept {
  for (; pNode != nullptr; pNode = pNode->*kNext) {
    if (pNode->type == type) {
      return true;
    }
  }
  return false;
}

// The reason why a doctype cannot become a child of the document pDocument before pChild (null: after its last child),
// or in place of pReplaced, which is then pChild (null: none), null if it can.
const char* DoctypeInsertionError(const lxb_dom_node_t* pDocument, const lxb_dom_node_t* pChild,
                                  const lxb_dom_node_t* pReplaced) noexcept {
  const bool elementBefore = pChild != nullptr
                                 ? IsOrHasSiblingOfType<&lxb_dom_node_t::prev>(pChild->prev, LXB_DOM_NODE_TYPE_ELEMENT)
                                 : HasChildOfType(pDocument, LXB_DOM_NODE_TYPE_ELEMENT, nullptr);
  return HasChildOfType(pDocument, LXB_DOM_NODE_TYPE_DOCUMENT_TYPE, pReplaced) || elementBefore
             ? "A document has one doctype, before its element"
             : nullptr;
}

// The same for an element, or the one of a document fragment.
const char* DocumentElementInsertionError(const lxb_dom_node_t* pDocument, const lxb_dom_node_t* pChild,
                                          const lxb_dom_node_t* pReplaced) noexcept {
  // The doctype must stay before the insertion point.
  const lxb_dom_node_t* pAfter = pReplaced != nullptr ? pReplaced->next : pChild;
  return HasChildOfType(pDocument, LXB_DOM_NODE_TYPE_ELEMENT, pReplaced) ||
                 IsOrHasSiblingOfType<&lxb_dom_node_t::next>(pAfter, LXB_DOM_NODE_TYPE_DOCUMENT_TYPE)
             ? "A document has one element, after its doctype"
             : nullptr;
}

// The reason why pNode, an element, a document fragment or a doctype, cannot become a child of the document pDocument
// before pChild (null: after its last child), or in place of pChild when 'replace', null if it can: a document has at
// most one element and one doctype, the doctype first (step 6 of the DOM "ensure pre-insertion validity", and of
// "replace a child").
const char* DocumentChildError(const lxb_dom_node_t* pDocument, const lxb_dom_node_t* pNode,
                               const lxb_dom_node_t* pChild, bool replace) noexcept {
  const lxb_dom_node_t* pReplaced = replace ? pChild : nullptr;
  if (pNode->type == LXB_DOM_NODE_TYPE_DOCUMENT_TYPE) {
    return DoctypeInsertionError(pDocument, pChild, pReplaced);
  }
  if (pNode->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) {
    unsigned elements = 0;
    for (const lxb_dom_node_t* pFragmentChild = pNode->first_child; pFragmentChild != nullptr;
         pFragmentChild = pFragmentChild->next) {
      if (IsTextNode(pFragmentChild)) {
        return "A document cannot have a text child";
      }
      elements += static_cast<unsigned>(IsElement(pFragmentChild));
    }
    if (elements == 0) {
      return nullptr;
    }
    if (elements > 1) {
      return "A document has one element";
    }
  }
  return DocumentElementInsertionError(pDocument, pChild, pReplaced);
}

// The reason why pNode cannot be inserted among the children of pParent before pChild (null: after the last one), or
// in place of pChild when 'replace', null if it can: the DOM "ensure pre-insertion validity" (and its variant of
// "replace a child") for an HTML document, the parent of pChild being checked by the callers.
const char* InsertionError(const lxb_dom_node_t* pParent, const lxb_dom_node_t* pNode, const lxb_dom_node_t* pChild,
                           bool replace) noexcept {
  const bool intoDocument = IsDocument(pParent);
  if (!IsElement(pParent) && !intoDocument && pParent->type != LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) {
    return "This node type cannot have children";
  }
  if (IsHostIncludingInclusiveAncestor(pNode, pParent)) {
    return "The new child is an inclusive ancestor of the parent";
  }
  const bool doctype = pNode->type == LXB_DOM_NODE_TYPE_DOCUMENT_TYPE;
  if (IsDocument(pNode) || (intoDocument && IsTextNode(pNode)) || (!intoDocument && doctype)) {
    return "This node cannot be inserted here";
  }
  if (intoDocument && (doctype || IsElement(pNode) || pNode->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT)) {
    return DocumentChildError(pParent, pNode, pChild, replace);
  }
  return nullptr;
}

// Whether pNode can be inserted among the children of pParent before pChild, or in place of pChild when 'replace' (see
// InsertionError()): if not, throws the HierarchyRequestError of the reason.
bool CheckInsertion(JSContext* pCtx, const lxb_dom_node_t* pParent, const lxb_dom_node_t* pNode,
                    const lxb_dom_node_t* pChild, bool replace) noexcept {
  const char* pError = InsertionError(pParent, pNode, pChild, replace);
  if (pError != nullptr) {
    JS_ThrowDOMException(pCtx, "HierarchyRequestError", "%s", pError);
  }
  return pError == nullptr;
}

// Page::nodesInserted() of the siblings from pFirst to pEnd (excluded, null for after the last one), none when pFirst
// is pEnd.
bool NodesInserted(Page& page, lxb_dom_node_t* pFirst, lxb_dom_node_t* pEnd) {
  return pFirst == pEnd || page.nodesInserted(pFirst, pEnd);
}

// Moves pNode (the children of a document fragment), which can be inserted there, before pReference among the children
// of pParent, after the last one if pReference is null. The scripts that scripts created among them run once connected
// (see Page::nodesInserted()): returns false when one stopped with an uncatchable error, pending.
bool Move(Page& page, lxb_dom_node_t* pParent, lxb_dom_node_t* pNode, lxb_dom_node_t* pReference) {
  lxb_dom_node_t* pFirst = pNode;
  if (pNode->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) {
    pFirst = pNode->first_child;
    while (lxb_dom_node_t* pChild = pNode->first_child) {
      page.removeNode(pChild);
      InsertNode(pParent, pChild, pReference);
    }
  } else {
    if (pReference == pNode) {
      pReference = pNode->next;  // inserted before itself: before its next sibling once removed
    }
    if (pNode->parent != nullptr) {
      page.removeNode(pNode);
    }
    InsertNode(pParent, pNode, pReference);
  }
  return pFirst == nullptr || NodesInserted(page, pFirst, pReference);
}

// Move() after CheckInsertion() (DOM "pre-insert"). Returns false, the error pending, when pNode cannot be inserted
// there (nothing moved), or as Move().
bool Insert(JSContext* pCtx, lxb_dom_node_t* pParent, lxb_dom_node_t* pNode, lxb_dom_node_t* pReference) {
  return CheckInsertion(pCtx, pParent, pNode, pReference, false) && Move(Page::Of(pCtx), pParent, pNode, pReference);
}

// The node argument argv[index] of 'function', a child of pParent: null, with the error thrown, when it is not one.
lxb_dom_node_t* ChildArgument(JSContext* pCtx, int argc, JSValueConst* argv, int index, const lxb_dom_node_t* pParent,
                              const char* function) noexcept {
  lxb_dom_node_t* pChild = NodeArgument(pCtx, argc, argv, index, function);
  if (pChild != nullptr && pChild->parent != pParent) {
    JS_ThrowDOMException(pCtx, "NotFoundError", "%s: the node is not a child of this node", function);
    return nullptr;
  }
  return pChild;
}

JSValue AppendChild(JSContext* pCtx, lxb_dom_node_t* pParent, int argc, JSValueConst* argv) {
  lxb_dom_node_t* pNode = NodeArgument(pCtx, argc, argv, 0, "appendChild");
  return pNode != nullptr && Insert(pCtx, pParent, pNode, nullptr) ? JS_DupValue(pCtx, argv[0]) : JS_EXCEPTION;
}

JSValue InsertBefore(JSContext* pCtx, lxb_dom_node_t* pParent, int argc, JSValueConst* argv) {
  lxb_dom_node_t* pNode = NodeArgument(pCtx, argc, argv, 0, "insertBefore");
  if (pNode == nullptr) {
    return JS_EXCEPTION;
  }
  if (argc < 2) {
    return ThrowMissingArguments(pCtx, "insertBefore", 2);
  }
  lxb_dom_node_t* pReference = nullptr;
  if (!IsNullNodeArgument(argc, argv, 1)) {
    pReference = ChildArgument(pCtx, argc, argv, 1, pParent, "insertBefore");
    if (pReference == nullptr) {
      return JS_EXCEPTION;
    }
  }
  return Insert(pCtx, pParent, pNode, pReference) ? JS_DupValue(pCtx, argv[0]) : JS_EXCEPTION;
}

JSValue RemoveChild(JSContext* pCtx, lxb_dom_node_t* pParent, int argc, JSValueConst* argv) {
  lxb_dom_node_t* pChild = ChildArgument(pCtx, argc, argv, 0, pParent, "removeChild");
  if (pChild == nullptr) {
    return JS_EXCEPTION;
  }
  Page& page = Page::Of(pCtx);
  page.removeNode(pChild);
  page.touchDom();
  return JS_DupValue(pCtx, argv[0]);
}

JSValue ReplaceChild(JSContext* pCtx, lxb_dom_node_t* pParent, int argc, JSValueConst* argv) {
  lxb_dom_node_t* pNode = NodeArgument(pCtx, argc, argv, 0, "replaceChild");
  if (pNode == nullptr) {
    return JS_EXCEPTION;
  }
  lxb_dom_node_t* pChild = ChildArgument(pCtx, argc, argv, 1, pParent, "replaceChild");
  if (pChild == nullptr || !CheckInsertion(pCtx, pParent, pNode, pChild, true)) {
    return JS_EXCEPTION;
  }
  if (pNode != pChild) {
    // Removing a child of pParent keeps the insertion valid: it is not an ancestor of pParent.
    lxb_dom_node_t* pReference = pChild->next == pNode ? pNode->next : pChild->next;
    Page& page = Page::Of(pCtx);
    page.removeNode(pChild);
    page.touchDom();  // also by an empty fragment, which inserts nothing
    if (!Move(page, pParent, pNode, pReference)) {
      return JS_EXCEPTION;
    }
  }
  return JS_DupValue(pCtx, argv[1]);
}

JSValue HasChildNodes(JSContext* pCtx, lxb_dom_node_t* pNode, int /*argc*/, JSValueConst* /*argv*/) {
  return JS_NewBool(pCtx, pNode->first_child != nullptr);
}

JSValue Contains(JSContext* pCtx, lxb_dom_node_t* pNode, int argc, JSValueConst* argv) {
  if (IsNullNodeArgument(argc, argv, 0)) {
    return JS_FALSE;
  }
  const lxb_dom_node_t* pOther = NodeArgument(pCtx, argc, argv, 0, "contains");
  if (pOther == nullptr) {
    return JS_EXCEPTION;
  }
  for (; pOther != nullptr; pOther = pOther->parent) {
    if (pOther == pNode) {
      return JS_TRUE;
    }
  }
  return JS_FALSE;
}

// For a script about to have 'html' parsed into elements: announces it to the page (see Page::parsingHtml()). Returns
// false, with an out of memory error thrown, when the page cannot hold an estimate of their nodes.
bool AdmitHtml(Page& page, std::string_view html) noexcept {
  if (!page.memory().canHold(html.size() * kHtmlMemoryPerByte)) {
    JS_ThrowOutOfMemory(page.context());
    return false;
  }
  page.parsingHtml(html);
  return true;
}

// Counts 'memory', that of new nodes, in the native memory of the page. Returns false, with an out of memory error
// thrown, when the page then exceeds its budget: HTML denser than the estimate of AdmitHtml(), the state of copies.
bool ChargeNodes(Page& page, std::size_t memory) noexcept {
  page.memory().charge(memory);
  if (page.memory().exceeded()) {
    JS_ThrowOutOfMemory(page.context());
    return false;
  }
  return true;
}

// The memory of a copy of pNode, with its descendants for 'deep'.
std::size_t CloneMemory(lxb_dom_node_t* pNode, bool deep) noexcept {
  switch (pNode->type) {
    case LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT:
      return kNodeMemory + (deep ? NodesMemory(pNode->first_child, nullptr) : 0);
    case LXB_DOM_NODE_TYPE_DOCUMENT_TYPE:
      return kNodeMemory;
    default:
      return deep ? NodesMemory(pNode, pNode->next) : NodeMemory(pNode);
  }
}

// The copy of pNode, with its descendants for 'deep': cloneNode() and importNode().
JSValue Clone(JSContext* pCtx, lxb_dom_node_t* pNode, bool deep) {
  Page& page = Page::Of(pCtx);
  if (IsDocument(pNode)) {
    return JS_ThrowDOMException(pCtx, "NotSupportedError", "A document cannot be cloned");
  }
  const std::size_t memory = CloneMemory(pNode, deep);
  if (!page.memory().canHold(memory)) {
    return JS_ThrowOutOfMemory(pCtx);
  }
  // The state of some nodes goes with their copies: reported only while there are some.
  const ClonedFn onCloned = [](const lxb_dom_node_t* pSource, lxb_dom_node_t* pCopy, void* pPage) {
    static_cast<Page*>(pPage)->nodeCloned(pSource, pCopy);
  };
  lxb_dom_node_t* pCopy = CloneNode(pNode, deep, page.copiesNodeStates() ? onCloned : nullptr, &page);
  return ChargeNodes(page, memory) ? page.wrap(pCopy) : JS_EXCEPTION;
}

JSValue CloneNodeMethod(JSContext* pCtx, lxb_dom_node_t* pNode, int argc, JSValueConst* argv) {
  return Clone(pCtx, pNode, argc > 0 && JS_ToBool(pCtx, argv[0]) > 0);
}

// remove() of Element and CharacterData (the ChildNode mixin).
JSValue Remove(JSContext* pCtx, lxb_dom_node_t* pNode, int /*argc*/, JSValueConst* /*argv*/) {
  if (pNode->parent != nullptr) {
    Page& page = Page::Of(pCtx);
    page.removeNode(pNode);
    page.touchDom();
  }
  return JS_UNDEFINED;
}

// --- ParentNode (Element and Document) ---

// The first element among pNode and its siblings in the direction of kNext.
template <lxb_dom_node_t* lxb_dom_node_t::* kNext>
lxb_dom_node_t* ElementFrom(lxb_dom_node_t* pNode) noexcept {
  while (pNode != nullptr && !IsElement(pNode)) {
    pNode = pNode->*kNext;
  }
  return pNode;
}

template <lxb_dom_node_t* lxb_dom_node_t::* kNext>
JSValue GetLinkedElement(JSContext* pCtx, lxb_dom_node_t* pNode) {
  return Page::Of(pCtx).wrap(ElementFrom<kNext>(pNode->*kNext));
}

JSValue GetChildren(JSContext* pCtx, lxb_dom_node_t* pNode) {
  Page& page = Page::Of(pCtx);
  JsArray children(pCtx);
  for (lxb_dom_node_t* pChild = ElementFrom<&lxb_dom_node_t::next>(pNode->first_child); pChild != nullptr;
       pChild = ElementFrom<&lxb_dom_node_t::next>(pChild->next)) {
    if (!children.push(page.wrap(pChild))) {
      break;
    }
  }
  return children.release();
}

JSValue GetFirstElementChild(JSContext* pCtx, lxb_dom_node_t* pNode) {
  return Page::Of(pCtx).wrap(ElementFrom<&lxb_dom_node_t::next>(pNode->first_child));
}

JSValue GetLastElementChild(JSContext* pCtx, lxb_dom_node_t* pNode) {
  return Page::Of(pCtx).wrap(ElementFrom<&lxb_dom_node_t::prev>(pNode->last_child));
}

JSValue GetChildElementCount(JSContext* pCtx, lxb_dom_node_t* pNode) {
  int32_t count = 0;
  for (const lxb_dom_node_t* pChild = pNode->first_child; pChild != nullptr; pChild = pChild->next) {
    count += static_cast<int32_t>(IsElement(pChild));
  }
  return JS_NewInt32(pCtx, count);
}

// The SyntaxError of 'selector' given to 'function', not a valid selector list. Returns JS_EXCEPTION.
JSValue ThrowSelectorSyntaxError(JSContext* pCtx, const char* function, std::string_view selector) noexcept {
  // A view of a JavaScript string: shorter than 2^30.
  return JS_ThrowDOMException(pCtx, "SyntaxError", "%s: '%.*s' is not a valid selector", function,
                              static_cast<int>(selector.size()), selector.data());
}

JSValue QuerySelector(JSContext* pCtx, lxb_dom_node_t* pRoot, int argc, JSValueConst* argv) {
  const StringArgument selector(pCtx, argc, argv, 0, "querySelector");
  if (selector.failed()) {
    return JS_EXCEPTION;
  }
  lxb_dom_node_t* pFound = nullptr;
  const auto storeFirst = [](HtmlElement element, void* pFirst) {
    *static_cast<lxb_dom_node_t**>(pFirst) = HtmlNodeAccess::Node(element);
    return false;
  };
  Page& page = Page::Of(pCtx);
  if (!VisitMatches(pRoot, selector.view(), page.formControls().checkedControls(), storeFirst,
                    static_cast<void*>(&pFound))) {
    return ThrowSelectorSyntaxError(pCtx, "querySelector", selector.view());
  }
  return page.wrap(pFound);
}

JSValue QuerySelectorAll(JSContext* pCtx, lxb_dom_node_t* pRoot, int argc, JSValueConst* argv) {
  const StringArgument selector(pCtx, argc, argv, 0, "querySelectorAll");
  if (selector.failed()) {
    return JS_EXCEPTION;
  }
  JsArray elements(pCtx);
  // The wrappers are added during the search: no script runs, the tree does not change.
  const auto push = [](HtmlElement element, void* pElements) {
    JsArray& array = *static_cast<JsArray*>(pElements);
    return array.push(Page::Of(array.context()).wrap(HtmlNodeAccess::Node(element)));
  };
  if (!VisitMatches(pRoot, selector.view(), Page::Of(pCtx).formControls().checkedControls(), push, &elements)) {
    return ThrowSelectorSyntaxError(pCtx, "querySelectorAll", selector.view());
  }
  return elements.release();
}

// The descendant elements of pRoot (an element or the document) for which pred(lxb_dom_node_t*) is true.
template <class Pred>
JSValue DescendantElements(JSContext* pCtx, lxb_dom_node_t* pRoot, Pred pred) {
  Page& page = Page::Of(pCtx);
  JsArray elements(pCtx);
  WalkDescendants(pRoot, [&](lxb_dom_node_t* pNode) {
    return !IsElement(pNode) || !pred(pNode) || elements.push(page.wrap(pNode));
  });
  return elements.release();
}

JSValue GetElementsByTagName(JSContext* pCtx, lxb_dom_node_t* pRoot, int argc, JSValueConst* argv) {
  const StringArgument name(pCtx, argc, argv, 0, "getElementsByTagName");
  if (name.failed()) {
    return JS_EXCEPTION;
  }
  const std::string_view wanted = name.view();
  return DescendantElements(pCtx, pRoot, [wanted](lxb_dom_node_t* pNode) {
    // The name of the HTML elements, in lower case, is matched with the name in lower case.
    const std::string_view tagName = Element(pNode).tagName();
    return wanted == "*" || (pNode->ns == LXB_NS_HTML ? CaseInsensitiveEqual(tagName, wanted) : tagName == wanted);
  });
}

// The distinct tokens of the argument of getElementsByClassName(), sorted: an element is matched in O(n log k) for
// the n tokens of its class attribute and the k wanted ones, instead of O(n k).
class ClassNameMatcher {
 public:
  explicit ClassNameMatcher(std::string_view names) {
    for (AsciiWhitespaceTokensIterator it(names); it.hasNext();) {
      _wanted.push_back(Wanted{it.next(), 0});
    }
    std::ranges::sort(_wanted, {}, &Wanted::token);
    const auto duplicates = std::ranges::unique(_wanted, {}, &Wanted::token);
    _wanted.erase(duplicates.begin(), duplicates.end());
  }

  // Whether the tokens of 'classNames' include all the wanted ones, false when there is none.
  [[nodiscard]] bool matches(std::string_view classNames) noexcept {
    ++_element;
    auto missing = _wanted.size();
    for (AsciiWhitespaceTokensIterator it(classNames); it.hasNext();) {
      const std::string_view token = it.next();
      const auto pos = std::ranges::lower_bound(_wanted, token, {}, &Wanted::token);
      if (pos != _wanted.end() && pos->token == token && pos->element != _element) {
        pos->element = _element;
        if (--missing == 0) {
          return true;
        }
      }
    }
    return false;
  }

 private:
  struct Wanted {
    std::string_view token;
    uint32_t element;  // the last one that had it
  };

  SmallVector<Wanted, 4> _wanted;
  uint32_t _element{};
};

JSValue GetElementsByClassName(JSContext* pCtx, lxb_dom_node_t* pRoot, int argc, JSValueConst* argv) {
  const StringArgument names(pCtx, argc, argv, 0, "getElementsByClassName");
  if (names.failed()) {
    return JS_EXCEPTION;
  }
  ClassNameMatcher matcher(names.view());
  return DescendantElements(
      pCtx, pRoot, [&matcher](lxb_dom_node_t* pNode) { return matcher.matches(Element(pNode).attribute("class")); });
}

// --- Element ---

// The qualified name without its prefix: only createElementNS() makes prefixed elements, the HTML parser keeps the
// colons of "a:b" in the local name.
JSValue GetLocalName(JSContext* pCtx, lxb_dom_node_t* pElement) {
  const std::string_view name = Element(pElement).tagName();
  return NewString(pCtx, pElement->prefix == 0 ? name : name.substr(name.find(':') + 1));
}

// The memory of the attribute 'name' of 'value'.
constexpr std::size_t AttributeMemory(std::string_view name, std::string_view value) noexcept {
  return kNodeMemory + name.size() + value.size();
}

}  // namespace

JSValue SetAttribute(JSContext* pCtx, lxb_dom_node_t* pElement, std::string_view name, std::string_view value) {
  if (!HtmlElement::IsValidAttributeName(name)) {
    return JS_ThrowDOMException(pCtx, "InvalidCharacterError", "Invalid attribute name '%.*s'",
                                static_cast<int>(name.size()), name.data());
  }
  HtmlElement element = Element(pElement);

  // A replaced value only counts its size change.
  const bool replaced = element.hasAttribute(name);
  const std::size_t former = replaced ? element.attribute(name).size() : 0;
  const std::size_t growth = replaced ? value.size() - std::min(value.size(), former) : AttributeMemory(name, value);

  Page& page = Page::Of(pCtx);
  if (!page.memory().canHold(growth)) {
    return JS_ThrowOutOfMemory(pCtx);
  }
  element.setAttribute(name, value);
  page.attributeChanged(pElement, name);
  page.memory().charge(growth);
  if (replaced && value.size() < former) {
    page.memory().release(former - value.size());
  }
  if (!replaced && !page.formControls().attributeAdded(pElement, name)) {
    return JS_ThrowOutOfMemory(pCtx);
  }
  // The src of a script inserted empty: it is queued, to run as a task, if the page can hold the copy of what it runs.
  return !CaseInsensitiveEqual(name, "src") || page.scriptChanged(pElement) ? JS_UNDEFINED : JS_EXCEPTION;
}

void RemoveAttribute(JSContext* pCtx, lxb_dom_node_t* pElement, std::string_view name) {
  HtmlElement element = Element(pElement);
  if (element.hasAttribute(name)) {
    const std::size_t memory = AttributeMemory(name, element.attribute(name));
    element.removeAttribute(name);
    Page& page = Page::Of(pCtx);
    page.attributeChanged(pElement, name);
    page.memory().release(memory);  // lexbor reuses the memory of a removed attribute
  }
}

namespace {

constexpr char kId[] = "id";
constexpr char kClass[] = "class";
constexpr char kCreateTextNode[] = "createTextNode";
constexpr char kCreateComment[] = "createComment";

JSValue GetAttribute(JSContext* pCtx, lxb_dom_node_t* pElement, int argc, JSValueConst* argv) {
  const StringArgument name(pCtx, argc, argv, 0, "getAttribute");
  if (name.failed()) {
    return JS_EXCEPTION;
  }
  const HtmlElement element = Element(pElement);
  return element.hasAttribute(name.view()) ? NewString(pCtx, element.attribute(name.view())) : JS_NULL;
}

JSValue SetAttributeMethod(JSContext* pCtx, lxb_dom_node_t* pElement, int argc, JSValueConst* argv) {
  const StringArgument name(pCtx, argc, argv, 0, "setAttribute");
  if (name.failed()) {
    return JS_EXCEPTION;
  }
  const StringArgument value(pCtx, argc, argv, 1, "setAttribute");
  return value.failed() ? JS_EXCEPTION : SetAttribute(pCtx, pElement, name.view(), value.view());
}

JSValue RemoveAttributeMethod(JSContext* pCtx, lxb_dom_node_t* pElement, int argc, JSValueConst* argv) {
  const StringArgument name(pCtx, argc, argv, 0, "removeAttribute");
  if (name.failed()) {
    return JS_EXCEPTION;
  }
  RemoveAttribute(pCtx, pElement, name.view());
  return JS_UNDEFINED;
}

JSValue HasAttribute(JSContext* pCtx, lxb_dom_node_t* pElement, int argc, JSValueConst* argv) {
  const StringArgument name(pCtx, argc, argv, 0, "hasAttribute");
  return name.failed() ? JS_EXCEPTION : JS_NewBool(pCtx, Element(pElement).hasAttribute(name.view()));
}

JSValue GetAttributeNames(JSContext* pCtx, lxb_dom_node_t* pElement, int /*argc*/, JSValueConst* /*argv*/) {
  JsArray names(pCtx);
  for (const HtmlAttribute attribute : Element(pElement).attributes()) {
    if (!names.push(NewString(pCtx, attribute.name))) {
      break;
    }
  }
  return names.release();
}

// The serialization by 'append' (HtmlElement::appendInnerHtml / appendOuterHtml) of pElement.
template <void (HtmlElement::*kAppend)(std::string&) const>
JSValue GetSerialization(JSContext* pCtx, lxb_dom_node_t* pElement) {
  std::string& html = Page::Of(pCtx).htmlBuffer();
  html.clear();
  (Element(pElement).*kAppend)(html);
  return NewString(pCtx, html);
}

JSValue SetInnerHtml(JSContext* pCtx, lxb_dom_node_t* pElement, JSValueConst value) {
  const NullableString html(pCtx, value);
  if (html.failed()) {
    return JS_EXCEPTION;
  }

  Page& page = Page::Of(pCtx);
  if (!AdmitHtml(page, html.view())) {
    return JS_EXCEPTION;
  }

  lxb_dom_node_t* pParent = ChildrenParent(pElement);
  page.removingChildren(pParent);
  Element(pElement).setInnerHtml(html.view());

  page.touchDom();

  // The former children stay in the document (see HtmlElement): the new ones are new memory.
  if (!ChargeNodes(page, NodesMemory(pParent->first_child, nullptr))) {
    return JS_EXCEPTION;
  }

  // The text of a script inserted empty.
  return page.controlsInserted(pParent->first_child, nullptr) && page.scriptChanged(pElement) ? JS_UNDEFINED
                                                                                              : JS_EXCEPTION;
}

// The position argument argv[0] of 'function', into 'position'. Returns false, with the error thrown, when it is not
// one.
bool PositionArgument(JSContext* pCtx, int argc, JSValueConst* argv, const char* function,
                      HtmlInsertPosition& position) noexcept {
  const StringArgument name(pCtx, argc, argv, 0, function);
  if (name.failed()) {
    return false;
  }

  struct NamedPosition {
    std::string_view name;
    HtmlInsertPosition position;
  };

  static constexpr NamedPosition kPositions[]{
      {"beforebegin", HtmlInsertPosition::BeforeBegin},
      {"afterbegin", HtmlInsertPosition::AfterBegin},
      {"beforeend", HtmlInsertPosition::BeforeEnd},
      {"afterend", HtmlInsertPosition::AfterEnd},
  };

  for (const NamedPosition& named : kPositions) {
    if (CaseInsensitiveEqual(name.view(), named.name)) {
      position = named.position;
      return true;
    }
  }

  const std::string_view invalid = name.view();
  JS_ThrowDOMException(pCtx, "SyntaxError", "%s: invalid position '%.*s'", function, static_cast<int>(invalid.size()),
                       invalid.data());
  return false;
}

// The node before the insertion point, after which the inserted nodes go: null for the first children of its parent.
const lxb_dom_node_t* NodeBefore(const InsertionPoint& point) noexcept {
  return point.pReference != nullptr ? point.pReference->prev : point.pParent->last_child;
}

// The first node inserted at 'point' after pBefore (see NodeBefore()), point.pReference when none was.
lxb_dom_node_t* NodeAfter(const lxb_dom_node_t* pBefore, const InsertionPoint& point) noexcept {
  return pBefore != nullptr ? pBefore->next : point.pParent->first_child;
}

JSValue InsertAdjacentHtml(JSContext* pCtx, lxb_dom_node_t* pElement, int argc, JSValueConst* argv) {
  HtmlInsertPosition position{};
  if (!PositionArgument(pCtx, argc, argv, "insertAdjacentHTML", position)) {
    return JS_EXCEPTION;
  }
  const StringArgument html(pCtx, argc, argv, 1, "insertAdjacentHTML");
  if (html.failed()) {
    return JS_EXCEPTION;
  }
  // HTML insertAdjacentHTML(): beside an element without parent or beside the root element is an error.
  const InsertionPoint point = AdjacentInsertionPoint(pElement, position);
  if (!CanInsertAdjacent(point)) {
    return JS_ThrowDOMException(pCtx, "NoModificationAllowedError",
                                "insertAdjacentHTML: the element has no parent, or is the root element");
  }
  Page& page = Page::Of(pCtx);
  if (!AdmitHtml(page, html.view())) {
    return JS_EXCEPTION;
  }
  const lxb_dom_node_t* pBefore = NodeBefore(point);
  Element(pElement).insertAdjacentHtml(position, html.view());
  lxb_dom_node_t* pFirst = NodeAfter(pBefore, point);
  if (!ChargeNodes(page, NodesMemory(pFirst, point.pReference))) {
    page.touchDom();
    return JS_EXCEPTION;
  }
  // The scripts of the fragment never run, but its text can be that of a script parent inserted empty.
  return NodesInserted(page, pFirst, point.pReference) ? JS_UNDEFINED : JS_EXCEPTION;
}

JSValue InsertAdjacentElement(JSContext* pCtx, lxb_dom_node_t* pElement, int argc, JSValueConst* argv) {
  HtmlInsertPosition position{};
  if (!PositionArgument(pCtx, argc, argv, "insertAdjacentElement", position)) {
    return JS_EXCEPTION;
  }

  lxb_dom_node_t* pOther = NodeArgument(pCtx, argc, argv, 1, "insertAdjacentElement");
  if (pOther == nullptr) {
    return JS_EXCEPTION;
  }

  if (!IsElement(pOther)) {
    return JS_ThrowTypeError(pCtx, "insertAdjacentElement: parameter 2 is not of type 'Element'");
  }

  // DOM "insert adjacent": nothing beside an element without parent, a pre-insertion otherwise (an error beside the
  // root element: the document has it as element).
  const InsertionPoint point = AdjacentInsertionPoint(pElement, position);
  if (point.pParent == nullptr) {
    return JS_NULL;
  }
  return Insert(pCtx, point.pParent, pOther, point.pReference) ? JS_DupValue(pCtx, argv[1]) : JS_EXCEPTION;
}

JSValue InsertAdjacentText(JSContext* pCtx, lxb_dom_node_t* pElement, int argc, JSValueConst* argv) {
  HtmlInsertPosition position{};
  if (!PositionArgument(pCtx, argc, argv, "insertAdjacentText", position)) {
    return JS_EXCEPTION;
  }

  const StringArgument text(pCtx, argc, argv, 1, "insertAdjacentText");
  if (text.failed()) {
    return JS_EXCEPTION;
  }

  // DOM "insert adjacent": nothing beside an element without parent, an error beside the root element (a text node
  // cannot be a child of the document).
  const InsertionPoint point = AdjacentInsertionPoint(pElement, position);
  if (point.pParent == nullptr) {
    return JS_UNDEFINED;
  }

  if (!CanInsertAdjacent(point)) {
    return JS_ThrowDOMException(pCtx, "HierarchyRequestError",
                                "insertAdjacentText: a document cannot have a text child");
  }

  const std::size_t memory = text.view().empty() ? 0 : kNodeMemory + text.view().size();

  Page& page = Page::Of(pCtx);
  if (!page.memory().canHold(memory)) {
    return JS_ThrowOutOfMemory(pCtx);
  }
  const lxb_dom_node_t* pBefore = NodeBefore(point);
  Element(pElement).insertAdjacentText(position, text.view());
  page.memory().charge(memory);
  // The text of a script parent inserted empty.
  return NodesInserted(page, NodeAfter(pBefore, point), point.pReference) ? JS_UNDEFINED : JS_EXCEPTION;
}

constexpr char kContent[] = "content";

// The contents of a <template> (a document fragment), read-only, or the reflected attribute of a <meta>.
JSValue GetContent(JSContext* pCtx, lxb_dom_node_t* pElement) {
  return pElement->local_name == LXB_TAG_TEMPLATE ? Page::Of(pCtx).wrap(ChildrenParent(pElement))
                                                  : GetReflectedAttribute<kContent>(pCtx, pElement);
}

JSValue SetContent(JSContext* pCtx, lxb_dom_node_t* pElement, JSValueConst value) {
  return pElement->local_name == LXB_TAG_TEMPLATE ? IgnoreValue(pCtx, pElement, value)
                                                  : SetReflectedAttribute<kContent>(pCtx, pElement, value);
}

JSValue GetNamespaceUri(JSContext* pCtx, lxb_dom_node_t* pElement) {
  const std::string_view uri = NamespaceUri(pElement);
  return uri.empty() ? JS_NULL : NewString(pCtx, uri);
}

constexpr char kMatches[] = "matches";
constexpr char kClosest[] = "closest";

// matches() (kAncestors false) and closest() (true).
template <bool kAncestors, const char* kFunction>
JSValue MatchSelectorMethod(JSContext* pCtx, lxb_dom_node_t* pElement, int argc, JSValueConst* argv) {
  const StringArgument selector(pCtx, argc, argv, 0, kFunction);
  if (selector.failed()) {
    return JS_EXCEPTION;
  }
  Page& page = Page::Of(pCtx);
  const SelectorMatch match =
      MatchSelector(pElement, selector.view(), page.formControls().checkedControls(), kAncestors);
  if (!match.valid) {
    return ThrowSelectorSyntaxError(pCtx, kFunction, selector.view());
  }
  if constexpr (kAncestors) {
    return page.wrap(match.pElement);
  } else {
    return JS_NewBool(pCtx, match.pElement != nullptr);
  }
}

// --- CharacterData ---

JSValue GetData(JSContext* pCtx, lxb_dom_node_t* pNode) { return NewString(pCtx, Data(pNode)); }

JSValue SetData(JSContext* pCtx, lxb_dom_node_t* pNode, JSValueConst value) {
  const NullableString data(pCtx, value);
  return data.failed() ? JS_EXCEPTION : SetCharacterData(pCtx, pNode, data.view());
}

JSValue GetLength(JSContext* pCtx, lxb_dom_node_t* pNode) { return JS_NewUint32(pCtx, Utf16Length(Data(pNode))); }

// --- Document ---

// The documents that scripts create (DOMParser, createHTMLDocument()) are of no page: complete, without cookies, nor
// scripts that run.
bool IsPageDocument(JSContext* pCtx, const lxb_dom_node_t* pDocument) noexcept {
  return pDocument == Page::Of(pCtx).documentNode();
}

template <lxb_dom_node_t* (*kFind)(lxb_dom_node_t*) noexcept>
JSValue GetElementOf(JSContext* pCtx, lxb_dom_node_t* pDocument) {
  return Page::Of(pCtx).wrap(kFind(pDocument));
}

// The document nodes all belong to the document of the page: a node moves between their trees as within one.
JSValue ImportNode(JSContext* pCtx, lxb_dom_node_t* /*pDocument*/, int argc, JSValueConst* argv) {
  lxb_dom_node_t* pNode = NodeArgument(pCtx, argc, argv, 0, "importNode");
  return pNode == nullptr ? JS_EXCEPTION : Clone(pCtx, pNode, argc > 1 && JS_ToBool(pCtx, argv[1]) > 0);
}

JSValue AdoptNode(JSContext* pCtx, lxb_dom_node_t* /*pDocument*/, int argc, JSValueConst* argv) {
  lxb_dom_node_t* pNode = NodeArgument(pCtx, argc, argv, 0, "adoptNode");
  if (pNode == nullptr) {
    return JS_EXCEPTION;
  }
  if (IsDocument(pNode)) {
    return JS_ThrowDOMException(pCtx, "NotSupportedError", "adoptNode: a document cannot be adopted");
  }
  Remove(pCtx, pNode, 0, nullptr);
  return JS_DupValue(pCtx, argv[0]);
}

constexpr char kAttributes[] = "attributes";
constexpr char kGetAttributeNode[] = "getAttributeNode";
constexpr char kRemoveAttributeNode[] = "removeAttributeNode";

// The member kName of the documents part of the prelude.
template <const char* kName>
JSValue GetDocumentsMember(JSContext* pCtx, lxb_dom_node_t* /*pNode*/) {
  return Page::Of(pCtx).lazyMember(LazyPrelude::Documents, kName);
}

// A method of pNode that is the function kName of the documents part of the prelude.
template <const char* kName>
JSValue CallDocumentsMember(JSContext* pCtx, lxb_dom_node_t* pNode, int argc, JSValueConst* argv) {
  const JsValue function(pCtx, GetDocumentsMember<kName>(pCtx, pNode));
  const JsValue self(pCtx, Page::Of(pCtx).wrap(pNode));
  return JS_IsException(function.get()) ? JS_EXCEPTION : JS_Call(pCtx, function.get(), self.get(), argc, argv);
}

JSValue GetAttributes(JSContext* pCtx, lxb_dom_node_t* pElement) {
  return CallDocumentsMember<kAttributes>(pCtx, pElement, 0, nullptr);
}

constexpr char kCreateNodeIterator[] = "createNodeIterator";
constexpr char kCreateRange[] = "createRange";
constexpr char kImplementation[] = "implementation";

JSValue GetElementById(JSContext* pCtx, lxb_dom_node_t* pDocument, int argc, JSValueConst* argv) {
  const StringArgument id(pCtx, argc, argv, 0, "getElementById");
  if (id.failed()) {
    return JS_EXCEPTION;
  }
  lxb_dom_node_t* pFound = nullptr;
  if (!id.view().empty()) {
    WalkDescendants(pDocument, [&](lxb_dom_node_t* pNode) {
      if (IsElement(pNode) && Element(pNode).attribute("id") == id.view()) {
        pFound = pNode;
      }
      return pFound == nullptr;
    });
  }
  return Page::Of(pCtx).wrap(pFound);
}

JSValue CreateElement(JSContext* pCtx, lxb_dom_node_t* /*pDocument*/, int argc, JSValueConst* argv) {
  const StringArgument name(pCtx, argc, argv, 0, "createElement");
  if (name.failed()) {
    return JS_EXCEPTION;
  }
  if (!HtmlDocument::IsValidElementName(name.view())) {
    const std::string_view invalid = name.view();
    return JS_ThrowDOMException(pCtx, "InvalidCharacterError", "Invalid element name '%.*s'",
                                static_cast<int>(invalid.size()), invalid.data());
  }
  Page& page = Page::Of(pCtx);
  const std::size_t memory = kNodeMemory + name.view().size();
  if (!page.memory().canHold(memory)) {
    return JS_ThrowOutOfMemory(pCtx);
  }
  lxb_dom_node_t* pElement = HtmlNodeAccess::Node(page.document().createElement(name.view()));
  page.memory().charge(memory);
  page.elementCreated(pElement);
  return page.wrap(pElement);
}

constexpr char kCreateElementNs[] = "createElementNS";

// Whether 'qualifiedName' is a valid qualified name: a valid element name, or two separated by a colon (the prefix and
// the local name).
bool IsValidQualifiedName(std::string_view qualifiedName) noexcept {
  const std::size_t colon = qualifiedName.find(':');
  if (colon == std::string_view::npos) {
    return HtmlDocument::IsValidElementName(qualifiedName);
  }
  const std::string_view localName = qualifiedName.substr(colon + 1);
  return HtmlDocument::IsValidElementName(qualifiedName.substr(0, colon)) && !localName.contains(':') &&
         HtmlDocument::IsValidElementName(localName);
}

JSValue CreateElementNs(JSContext* pCtx, lxb_dom_node_t* pDocument, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return ThrowMissingArguments(pCtx, kCreateElementNs, 2);
  }
  // A nullable namespace: null, undefined and "" are none.
  const NullableString namespaceUri(pCtx, JS_IsUndefined(argv[0]) ? JS_NULL : argv[0]);
  if (namespaceUri.failed()) {
    return JS_EXCEPTION;
  }
  const StringArgument qualifiedName(pCtx, argc, argv, 1, kCreateElementNs);
  if (qualifiedName.failed()) {
    return JS_EXCEPTION;
  }
  const std::string_view name = qualifiedName.view();
  if (!IsValidQualifiedName(name)) {
    return JS_ThrowDOMException(pCtx, "InvalidCharacterError", "Invalid qualified name '%.*s'",
                                static_cast<int>(name.size()), name.data());
  }
  if (namespaceUri.view().empty() && name.contains(':')) {
    return JS_ThrowDOMException(pCtx, "NamespaceError", "A prefix needs a namespace");
  }
  Page& page = Page::Of(pCtx);
  const std::size_t memory = kNodeMemory + name.size();
  if (!page.memory().canHold(memory)) {
    return JS_ThrowOutOfMemory(pCtx);
  }
  lxb_dom_node_t* pElement = NewElementNs(pDocument, namespaceUri.view(), name);
  page.memory().charge(memory);
  page.elementCreated(pElement);
  return page.wrap(pElement);
}

JSValue CreateDocumentFragment(JSContext* pCtx, lxb_dom_node_t* pDocument, int /*argc*/, JSValueConst* /*argv*/) {
  Page& page = Page::Of(pCtx);
  if (!page.memory().canHold(kNodeMemory)) {
    return JS_ThrowOutOfMemory(pCtx);
  }
  lxb_dom_node_t* pFragment = NewDocumentFragment(pDocument);
  page.memory().charge(kNodeMemory);
  return page.wrap(pFragment);
}

template <lxb_dom_node_t* (*kCreate)(lxb_dom_node_t*, std::string_view), const char* kFunction>
JSValue CreateCharacterData(JSContext* pCtx, lxb_dom_node_t* pDocument, int argc, JSValueConst* argv) {
  const StringArgument data(pCtx, argc, argv, 0, kFunction);
  if (data.failed()) {
    return JS_EXCEPTION;
  }
  Page& page = Page::Of(pCtx);
  const std::size_t memory = kNodeMemory + data.view().size();
  if (!page.memory().canHold(memory)) {
    return JS_ThrowOutOfMemory(pCtx);
  }
  lxb_dom_node_t* pNode = kCreate(pDocument, data.view());
  page.memory().charge(memory);
  return page.wrap(pNode);
}

JSValue GetReadyState(JSContext* pCtx, lxb_dom_node_t* pDocument) {
  switch (IsPageDocument(pCtx, pDocument) ? Page::Of(pCtx).readyState() : Page::ReadyState::Complete) {
    case Page::ReadyState::Loading:
      return NewString(pCtx, "loading");
    case Page::ReadyState::Interactive:
      return NewString(pCtx, "interactive");
    default:
      return NewString(pCtx, "complete");
  }
}

JSValue GetCookie(JSContext* pCtx, lxb_dom_node_t* pDocument) {
  if (!IsPageDocument(pCtx, pDocument)) {
    return NewString(pCtx, {});
  }
  const Page& page = Page::Of(pCtx);
  return NewString(pCtx, page.session().http.cookieJar().documentCookie(page.url()));
}

JSValue SetCookie(JSContext* pCtx, lxb_dom_node_t* pDocument, JSValueConst value) {
  const JsString cookie(pCtx, value);
  if (cookie.failed()) {
    return JS_EXCEPTION;
  }
  if (!IsPageDocument(pCtx, pDocument)) {
    return JS_UNDEFINED;
  }
  const Page& page = Page::Of(pCtx);
  // A refused cookie is ignored, as browsers do.
  static_cast<void>(page.session().http.cookieJar().setDocumentCookie(page.url(), cookie.view()));
  return JS_UNDEFINED;
}

JSValue GetCurrentScript(JSContext* pCtx, lxb_dom_node_t* pDocument) {
  Page& page = Page::Of(pCtx);
  return page.wrap(IsPageDocument(pCtx, pDocument) ? page.currentScript() : nullptr);
}

JSValue GetCharacterSet(JSContext* pCtx, lxb_dom_node_t* /*pDocument*/) {
  return NewString(pCtx, Page::Of(pCtx).document().encoding());
}

// Ignored outside of a script of the parser (see Page::documentWrite()), and by the documents of no page.
template <bool kNewLine>
JSValue Write(JSContext* pCtx, lxb_dom_node_t* pDocument, int argc, JSValueConst* argv) {
  if (!IsPageDocument(pCtx, pDocument)) {
    return JS_UNDEFINED;
  }
  Page& page = Page::Of(pCtx);
  if (argc == 1) {
    const JsString text(pCtx, argv[0]);
    if (text.failed()) {
      return JS_EXCEPTION;
    }
    return page.documentWrite(text.view(), kNewLine) ? JS_UNDEFINED : JS_ThrowOutOfMemory(pCtx);
  }
  // The arguments are converted first: a conversion can write too (toString()). Short writes stay on the stack.
  static constexpr std::size_t kInlineChars = 256;
  SmallVector<char, kInlineChars> html;
  for (int index = 0; index < argc; ++index) {
    const JsString text(pCtx, argv[index]);
    if (text.failed()) {
      return JS_EXCEPTION;
    }
    html.insert(html.end(), text.view().begin(), text.view().end());
  }
  return page.documentWrite(std::string_view(html.data(), html.size()), kNewLine) ? JS_UNDEFINED
                                                                                  : JS_ThrowOutOfMemory(pCtx);
}

// --- Layout: none, the elements are empty boxes ---

JSValue GetZero(JSContext* pCtx, lxb_dom_node_t* /*pElement*/) { return JS_NewInt32(pCtx, 0); }

JSValue GetNull(JSContext* /*pCtx*/, lxb_dom_node_t* /*pElement*/) { return JS_NULL; }

JSValue Noop(JSContext* /*pCtx*/, lxb_dom_node_t* /*pNode*/, int /*argc*/, JSValueConst* /*argv*/) {
  return JS_UNDEFINED;
}

JSValue GetClientRects(JSContext* pCtx, lxb_dom_node_t* /*pElement*/, int /*argc*/, JSValueConst* /*argv*/) {
  return JS_NewArray(pCtx);
}

// An empty DOMRect at the origin, of the view part of the prelude.
JSValue GetBoundingClientRect(JSContext* pCtx, lxb_dom_node_t* /*pElement*/, int /*argc*/, JSValueConst* /*argv*/) {
  const JsValue rect(pCtx, Page::Of(pCtx).lazyMember(LazyPrelude::View, "DOMRect"));
  return JS_IsException(rect.get()) ? JS_EXCEPTION : JS_CallConstructor(pCtx, rect.get(), 0, nullptr);
}

// --- Positions of the nodes ---

JSValue GetRootNode(JSContext* pCtx, lxb_dom_node_t* pNode, int /*argc*/, JSValueConst* /*argv*/) {
  return Page::Of(pCtx).wrap(RootOf(pNode));
}

JSValue IsSameNode(JSContext* pCtx, lxb_dom_node_t* pNode, int argc, JSValueConst* argv) {
  if (IsNullNodeArgument(argc, argv, 0)) {
    return JS_FALSE;
  }
  const lxb_dom_node_t* pOther = NodeArgument(pCtx, argc, argv, 0, "isSameNode");
  return pOther == nullptr ? JS_EXCEPTION : JS_NewBool(pCtx, pOther == pNode);
}

JSValue IsEqualNode(JSContext* pCtx, lxb_dom_node_t* pNode, int argc, JSValueConst* argv) {
  if (IsNullNodeArgument(argc, argv, 0)) {
    return JS_FALSE;
  }
  const lxb_dom_node_t* pOther = NodeArgument(pCtx, argc, argv, 0, "isEqualNode");
  return pOther == nullptr ? JS_EXCEPTION : JS_NewBool(pCtx, NodesEqual(pNode, pOther));
}

// The bits of Node.compareDocumentPosition().
constexpr int32_t kDisconnected = 1;
constexpr int32_t kPreceding = 2;
constexpr int32_t kFollowing = 4;
constexpr int32_t kContains = 8;
constexpr int32_t kContainedBy = 16;
constexpr int32_t kImplementationSpecific = 32;

unsigned DepthOf(const lxb_dom_node_t* pNode) noexcept {
  unsigned depth = 0;
  for (; pNode->parent != nullptr; pNode = pNode->parent) {
    ++depth;
  }
  return depth;
}

// The position of pOther relative to pNode (DOM "compareDocumentPosition"): the nodes of two trees are ordered by
// address, a consistent order.
int32_t DocumentPosition(const lxb_dom_node_t* pNode, const lxb_dom_node_t* pOther) noexcept {
  if (pOther == pNode) {
    return 0;
  }
  const unsigned depth = DepthOf(pNode);
  const unsigned otherDepth = DepthOf(pOther);

  // The ancestors of both nodes at the same depth: when one of them is the other node, it contains the first one.
  const lxb_dom_node_t* pAncestor = pNode;
  for (unsigned level = depth; level > otherDepth; --level) {
    pAncestor = pAncestor->parent;
  }

  const lxb_dom_node_t* pOtherAncestor = pOther;

  for (unsigned level = otherDepth; level > depth; --level) {
    pOtherAncestor = pOtherAncestor->parent;
  }

  if (pAncestor == pOther) {
    return kContains + kPreceding;
  }
  if (pOtherAncestor == pNode) {
    return kContainedBy + kFollowing;
  }
  while (pAncestor->parent != pOtherAncestor->parent) {
    pAncestor = pAncestor->parent;
    pOtherAncestor = pOtherAncestor->parent;
  }
  if (pAncestor->parent == nullptr) {
    return kDisconnected + kImplementationSpecific +
           (std::less<const lxb_dom_node_t*>{}(pOther, pNode) ? kPreceding : kFollowing);
  }
  // Siblings under the closest common ancestor.
  for (const lxb_dom_node_t* pSibling = pAncestor->next; pSibling != nullptr; pSibling = pSibling->next) {
    if (pSibling == pOtherAncestor) {
      return kFollowing;
    }
  }
  return kPreceding;
}

JSValue CompareDocumentPosition(JSContext* pCtx, lxb_dom_node_t* pNode, int argc, JSValueConst* argv) {
  const lxb_dom_node_t* pOther = NodeArgument(pCtx, argc, argv, 0, "compareDocumentPosition");
  return pOther == nullptr ? JS_EXCEPTION : JS_NewInt32(pCtx, DocumentPosition(pNode, pOther));
}

// --- Function lists of the interfaces ---

constexpr JSCFunctionListEntry kNodeFunctions[]{
    Getter<On::Node, GetNodeType>("nodeType"),
    Getter<On::Node, GetNodeName>("nodeName"),
    Getter<On::Node, GetParentNode>("parentNode"),
    Getter<On::Node, GetParentElement>("parentElement"),
    Getter<On::Node, GetChildNodes>("childNodes"),
    Getter<On::Node, GetLinkedNode<&lxb_dom_node_t::first_child>>("firstChild"),
    Getter<On::Node, GetLinkedNode<&lxb_dom_node_t::last_child>>("lastChild"),
    Getter<On::Node, GetLinkedNode<&lxb_dom_node_t::prev>>("previousSibling"),
    Getter<On::Node, GetLinkedNode<&lxb_dom_node_t::next>>("nextSibling"),
    Getter<On::Node, GetOwnerDocument>("ownerDocument"),
    Getter<On::Node, GetIsConnected>("isConnected"),
    Accessor<On::Node, GetTextContent, SetTextContent>("textContent"),
    Accessor<On::Node, GetNodeValue, SetNodeValue>("nodeValue"),
    Method<On::Node, AppendChild>("appendChild", 1),
    Method<On::Node, InsertBefore>("insertBefore", 2),
    Method<On::Node, RemoveChild>("removeChild", 1),
    Method<On::Node, ReplaceChild>("replaceChild", 2),
    Method<On::Node, HasChildNodes>("hasChildNodes", 0),
    Method<On::Node, Contains>("contains", 1),
    Method<On::Node, CloneNodeMethod>("cloneNode", 0),
    Method<On::Node, GetRootNode>("getRootNode", 0),
    Method<On::Node, IsSameNode>("isSameNode", 1),
    Method<On::Node, IsEqualNode>("isEqualNode", 1),
    Method<On::Node, CompareDocumentPosition>("compareDocumentPosition", 1),
};

// The constants of Node, on its constructor and its prototype: plain values, nothing to create.
constexpr JSCFunctionListEntry kNodeConstants[]{
    JS_PROP_INT32_DEF("ELEMENT_NODE", LXB_DOM_NODE_TYPE_ELEMENT, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("ATTRIBUTE_NODE", LXB_DOM_NODE_TYPE_ATTRIBUTE, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("TEXT_NODE", LXB_DOM_NODE_TYPE_TEXT, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("CDATA_SECTION_NODE", LXB_DOM_NODE_TYPE_CDATA_SECTION, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("PROCESSING_INSTRUCTION_NODE", LXB_DOM_NODE_TYPE_PROCESSING_INSTRUCTION, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("COMMENT_NODE", LXB_DOM_NODE_TYPE_COMMENT, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("DOCUMENT_NODE", LXB_DOM_NODE_TYPE_DOCUMENT, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("DOCUMENT_TYPE_NODE", LXB_DOM_NODE_TYPE_DOCUMENT_TYPE, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("DOCUMENT_FRAGMENT_NODE", LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("DOCUMENT_POSITION_DISCONNECTED", kDisconnected, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("DOCUMENT_POSITION_PRECEDING", kPreceding, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("DOCUMENT_POSITION_FOLLOWING", kFollowing, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("DOCUMENT_POSITION_CONTAINS", kContains, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("DOCUMENT_POSITION_CONTAINED_BY", kContainedBy, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("DOCUMENT_POSITION_IMPLEMENTATION_SPECIFIC", kImplementationSpecific, JS_PROP_ENUMERABLE),
};

// The ParentNode mixin, on Element, Document and DocumentFragment.
constexpr JSCFunctionListEntry kParentNodeFunctions[]{
    Getter<On::ParentNode, GetChildren>("children"),
    Getter<On::ParentNode, GetFirstElementChild>("firstElementChild"),
    Getter<On::ParentNode, GetLastElementChild>("lastElementChild"),
    Getter<On::ParentNode, GetChildElementCount>("childElementCount"),
    Method<On::ParentNode, QuerySelector>("querySelector", 1),
    Method<On::ParentNode, QuerySelectorAll>("querySelectorAll", 1),
    Method<On::ParentNode, GetElementsByTagName>("getElementsByTagName", 1),
    Method<On::ParentNode, GetElementsByClassName>("getElementsByClassName", 1),
};

constexpr JSCFunctionListEntry kElementFunctions[]{
    Getter<On::Element, TagName>("tagName"),
    Getter<On::Element, GetLocalName>("localName"),
    Accessor<On::Element, GetReflectedAttribute<kId>, SetReflectedAttribute<kId>>("id"),
    Accessor<On::Element, GetReflectedAttribute<kClass>, SetReflectedAttribute<kClass>>("className"),
    Accessor<On::Element, GetSerialization<&HtmlElement::appendInnerHtml>, SetInnerHtml>("innerHTML"),
    Getter<On::Element, GetSerialization<&HtmlElement::appendOuterHtml>>("outerHTML"),
    TagAccessor<IsHtmlTag<LXB_TAG_META, LXB_TAG_TEMPLATE>, GetContent, SetContent, kContent>(),
    Getter<On::Node, GetLinkedElement<&lxb_dom_node_t::prev>>("previousElementSibling"),
    Getter<On::Node, GetLinkedElement<&lxb_dom_node_t::next>>("nextElementSibling"),
    Getter<On::Element, GetNamespaceUri>("namespaceURI"),
    Method<On::Element, GetAttribute>("getAttribute", 1),
    Method<On::Element, SetAttributeMethod>("setAttribute", 2),
    Method<On::Element, RemoveAttributeMethod>("removeAttribute", 1),
    Method<On::Element, HasAttribute>("hasAttribute", 1),
    Method<On::Element, GetAttributeNames>("getAttributeNames", 0),
    Getter<On::Element, GetAttributes>(kAttributes),
    Method<On::Element, CallDocumentsMember<kGetAttributeNode>>(kGetAttributeNode, 1),
    Method<On::Element, CallDocumentsMember<kRemoveAttributeNode>>(kRemoveAttributeNode, 1),
    Method<On::Element, InsertAdjacentHtml>("insertAdjacentHTML", 2),
    Method<On::Element, InsertAdjacentElement>("insertAdjacentElement", 2),
    Method<On::Element, InsertAdjacentText>("insertAdjacentText", 2),
    Method<On::Element, MatchSelectorMethod<false, kMatches>>("matches", 1),
    Method<On::Element, MatchSelectorMethod<false, kMatches>>("webkitMatchesSelector", 1),
    Method<On::Element, MatchSelectorMethod<true, kClosest>>("closest", 1),
    Method<On::Node, Remove>("remove", 0),
    // No layout: empty boxes at the origin.
    Getter<On::Element, GetZero>("clientWidth"),
    Getter<On::Element, GetZero>("clientHeight"),
    Getter<On::Element, GetZero>("clientTop"),
    Getter<On::Element, GetZero>("clientLeft"),
    Getter<On::Element, GetZero>("scrollWidth"),
    Getter<On::Element, GetZero>("scrollHeight"),
    Accessor<On::Element, GetZero, IgnoreValue>("scrollTop"),
    Accessor<On::Element, GetZero, IgnoreValue>("scrollLeft"),
    Method<On::Element, GetBoundingClientRect>("getBoundingClientRect", 0),
    Method<On::Element, GetClientRects>("getClientRects", 0),
    Method<On::Element, Noop>("scrollIntoView", 0),
    Method<On::Element, Noop>("scroll", 0),
    Method<On::Element, Noop>("scrollTo", 0),
    Method<On::Element, Noop>("scrollBy", 0),
};

constexpr char kText[] = "text";

constexpr JSCFunctionListEntry kHtmlElementFunctions[]{
    Getter<On::Element, GetZero>("offsetWidth"),
    Getter<On::Element, GetZero>("offsetHeight"),
    Getter<On::Element, GetZero>("offsetTop"),
    Getter<On::Element, GetZero>("offsetLeft"),
    Getter<On::Element, GetNull>("offsetParent"),
    TagAccessor<IsHtmlTag<LXB_TAG_A, LXB_TAG_OPTION, LXB_TAG_SCRIPT, LXB_TAG_TITLE>, GetTextContent, SetTextContent,
                kText>(),
    Method<On::Element, Noop>("focus", 0),
    Method<On::Element, Noop>("blur", 0),
};

constexpr JSCFunctionListEntry kCharacterDataFunctions[]{
    Accessor<On::CharacterData, GetData, SetData>("data"),
    Getter<On::Node, GetLinkedElement<&lxb_dom_node_t::prev>>("previousElementSibling"),
    Getter<On::Node, GetLinkedElement<&lxb_dom_node_t::next>>("nextElementSibling"),
    Getter<On::CharacterData, GetLength>("length"),
    Method<On::Node, Remove>("remove", 0),
};

constexpr JSCFunctionListEntry kDocumentFunctions[]{
    Getter<On::Document, GetElementOf<&DocumentElementOf>>("documentElement"),
    Getter<On::Document, GetElementOf<&HeadOf>>("head"),
    Getter<On::Document, GetElementOf<&BodyOf>>("body"),
    Getter<On::Document, GetReadyState>("readyState"),
    Accessor<On::Document, GetCookie, SetCookie>("cookie"),
    Getter<On::Document, GetCurrentScript>("currentScript"),
    Getter<On::Document, GetCharacterSet>("characterSet"),
    Method<On::Document, GetElementById>("getElementById", 1),
    Method<On::Document, CreateElement>("createElement", 1),
    Method<On::Document, CreateElementNs>(kCreateElementNs, 2),
    Method<On::Document, CreateDocumentFragment>("createDocumentFragment", 0),
    Method<On::Document, CreateCharacterData<&NewTextNode, kCreateTextNode>>("createTextNode", 1),
    Method<On::Document, CreateCharacterData<&NewCommentNode, kCreateComment>>("createComment", 1),
    Method<On::Document, ImportNode>("importNode", 1),
    Method<On::Document, AdoptNode>("adoptNode", 1),
    Getter<On::Document, GetDocumentsMember<kImplementation>>(kImplementation),
    Method<On::Document, CallDocumentsMember<kCreateRange>>(kCreateRange, 0),
    Method<On::Document, CallDocumentsMember<kCreateNodeIterator>>(kCreateNodeIterator, 1),
    Method<On::Document, Write<false>>("write", 1),
    Method<On::Document, Write<true>>("writeln", 1),
};

// The interfaces installed with the page.
struct Interface {
  const char* name;
  int parent;     // index of the parent interface, -1 for none
  int nodeClass;  // NodeClass of the wrappers whose prototype it is, -1 for none
  std::span<const JSCFunctionListEntry> functions;
  std::span<const JSCFunctionListEntry> mixin;
  std::span<const JSCFunctionListEntry> constants;  // also on the constructor
};

constexpr int kNodeInterface = 0;
constexpr int kElementInterface = 1;
constexpr int kCharacterDataInterface = 3;

consteval int ClassIndex(NodeClass nodeClass) noexcept { return static_cast<int>(nodeClass); }

// In order of inheritance.
constexpr Interface kInterfaces[]{
    {"Node", -1, ClassIndex(NodeClass::Node), kNodeFunctions, {}, kNodeConstants},
    {"Element", kNodeInterface, ClassIndex(NodeClass::Element), kElementFunctions, kParentNodeFunctions, {}},
    {
        "HTMLElement",
        kElementInterface,
        ClassIndex(NodeClass::HtmlElement),
        kHtmlElementFunctions,
        kFormControlFunctions,
        {},
    },
    {"CharacterData", kNodeInterface, -1, kCharacterDataFunctions, {}, {}},
    {"Text", kCharacterDataInterface, ClassIndex(NodeClass::Text), {}, {}, {}},
    {"Comment", kCharacterDataInterface, ClassIndex(NodeClass::Comment), {}, {}, {}},
    {"Document", kNodeInterface, ClassIndex(NodeClass::Document), kDocumentFunctions, kParentNodeFunctions, {}},
    {"DocumentFragment", kNodeInterface, ClassIndex(NodeClass::DocumentFragment), {}, kParentNodeFunctions, {}},
    {"SVGElement", kElementInterface, ClassIndex(NodeClass::SvgElement), {}, {}, {}},
};

// An HTML element interface, created on the first lookup of its name: its elements are the HTML elements of its tags
// (and those of its children for HTMLMediaElement), all of the HTMLElement class.
struct HtmlInterface {
  const char* name;
  HtmlInterfaceId parent;  // None for HTMLElement
};

// Indexed by HtmlInterfaceId.
constexpr HtmlInterface kHtmlInterfaces[]{
    {"HTMLMediaElement", HtmlInterfaceId::None},     {"HTMLAnchorElement", HtmlInterfaceId::None},
    {"HTMLAudioElement", HtmlInterfaceId::Media},    {"HTMLBodyElement", HtmlInterfaceId::None},
    {"HTMLButtonElement", HtmlInterfaceId::None},    {"HTMLCanvasElement", HtmlInterfaceId::None},
    {"HTMLDivElement", HtmlInterfaceId::None},       {"HTMLFormElement", HtmlInterfaceId::None},
    {"HTMLHeadElement", HtmlInterfaceId::None},      {"HTMLHeadingElement", HtmlInterfaceId::None},
    {"HTMLHtmlElement", HtmlInterfaceId::None},      {"HTMLIFrameElement", HtmlInterfaceId::None},
    {"HTMLImageElement", HtmlInterfaceId::None},     {"HTMLInputElement", HtmlInterfaceId::None},
    {"HTMLLabelElement", HtmlInterfaceId::None},     {"HTMLLIElement", HtmlInterfaceId::None},
    {"HTMLLinkElement", HtmlInterfaceId::None},      {"HTMLMetaElement", HtmlInterfaceId::None},
    {"HTMLOListElement", HtmlInterfaceId::None},     {"HTMLOptionElement", HtmlInterfaceId::None},
    {"HTMLParagraphElement", HtmlInterfaceId::None}, {"HTMLPreElement", HtmlInterfaceId::None},
    {"HTMLScriptElement", HtmlInterfaceId::None},    {"HTMLSelectElement", HtmlInterfaceId::None},
    {"HTMLSpanElement", HtmlInterfaceId::None},      {"HTMLStyleElement", HtmlInterfaceId::None},
    {"HTMLTableElement", HtmlInterfaceId::None},     {"HTMLTableCellElement", HtmlInterfaceId::None},
    {"HTMLTableRowElement", HtmlInterfaceId::None},  {"HTMLTableSectionElement", HtmlInterfaceId::None},
    {"HTMLTemplateElement", HtmlInterfaceId::None},  {"HTMLTextAreaElement", HtmlInterfaceId::None},
    {"HTMLTitleElement", HtmlInterfaceId::None},     {"HTMLUListElement", HtmlInterfaceId::None},
    {"HTMLVideoElement", HtmlInterfaceId::Media},
};

static_assert(std::size(kHtmlInterfaces) == kNbHtmlInterfaces);
static_assert(std::string_view(kHtmlInterfaces[static_cast<std::size_t>(HtmlInterfaceId::Video)].name) ==
              "HTMLVideoElement");

struct ClassNames {
  const char* data[kNbNodeClasses];
};

// The name of the class of each NodeClass: that of its interface, but for the document.
constexpr ClassNames kClassNames = [] {
  ClassNames names{};
  for (const Interface& domInterface : kInterfaces) {
    if (domInterface.nodeClass >= 0) {
      names.data[static_cast<std::size_t>(domInterface.nodeClass)] = domInterface.name;
    }
  }
  names.data[static_cast<std::size_t>(NodeClass::Document)] = "HTMLDocument";
  return names;
}();

// A constructor 'name' that throws, whose prototype is 'prototype'. Returns it, owned, or JS_EXCEPTION on memory
// exhaustion.
JSValue NewConstructor(JSContext* pCtx, const char* name, JSValueConst prototype) {
  JsValue constructor(pCtx, JS_NewCFunction2(pCtx, &IllegalConstructor, name, 0, JS_CFUNC_constructor, 0));
  if (JS_IsException(constructor.get()) || JS_SetConstructor(pCtx, constructor.get(), prototype) < 0) {
    return JS_EXCEPTION;
  }
  return constructor.release();
}

// [Symbol.hasInstance](value) of the HTML element interface 'id': whether 'value' is an HTML element of its tags.
JSValue HasHtmlInstance(JSContext* pCtx, JSValueConst /*self*/, int argc, JSValueConst* argv, int id) noexcept {
  const lxb_dom_node_t* pNode = argc > 0 ? NodeOf(pCtx, argv[0]) : nullptr;
  if (pNode == nullptr || !IsHtmlElement(pNode)) {
    return JS_FALSE;
  }
  const HtmlInterfaceId tagInterface = HtmlInterfaceOfTag(pNode->local_name);
  return JS_NewBool(pCtx, tagInterface != HtmlInterfaceId::None &&
                              (static_cast<int>(tagInterface) == id ||
                               static_cast<int>(kHtmlInterfaces[static_cast<std::size_t>(tagInterface)].parent) == id));
}

}  // namespace

lxb_dom_node_t* NodeOf(JSContext* pCtx, JSValueConst value) noexcept {
  JSClassID classId = 0;
  void* pNode = JS_GetAnyOpaque(value, &classId);
  return pNode != nullptr && classId - Page::Of(pCtx).firstNodeClass() < kNbNodeClasses
             ? static_cast<lxb_dom_node_t*>(pNode)
             : nullptr;
}

JSValue ReplaceAll(JSContext* pCtx, JSValueConst /*self*/, int argc, JSValueConst* argv) {
  lxb_dom_node_t* pParent = NodeArgument(pCtx, argc, argv, 0, "replaceChildren");
  if (pParent == nullptr) {
    return JS_EXCEPTION;
  }
  lxb_dom_node_t* pNode = NodeArgument(pCtx, argc, argv, 1, "replaceChildren");
  if (pNode == nullptr || !CheckInsertion(pCtx, pParent, pNode, nullptr, false)) {
    return JS_EXCEPTION;
  }
  Page& page = Page::Of(pCtx);
  page.removingChildren(pParent);
  while (pParent->first_child != nullptr) {
    RemoveNode(pParent->first_child);
  }
  page.touchDom();  // also when nothing is inserted
  return Move(page, pParent, pNode, nullptr) ? JS_UNDEFINED : JS_EXCEPTION;
}

JSValue TitleOf(JSContext* pCtx, JSValueConst /*self*/, int argc, JSValueConst* argv) {
  lxb_dom_node_t* pDocument = NodeArgument(pCtx, argc, argv, 0, "title");
  if (pDocument == nullptr) {
    return JS_EXCEPTION;
  }
  lxb_dom_node_t* pTitle = nullptr;
  WalkDescendants(pDocument, [&pTitle](lxb_dom_node_t* pNode) {
    if (IsHtmlTag<LXB_TAG_TITLE>(pNode)) {
      pTitle = pNode;
    }
    return pTitle == nullptr;
  });
  return Page::Of(pCtx).wrap(pTitle);
}

JSValue ParseFragment(JSContext* pCtx, JSValueConst /*self*/, int argc, JSValueConst* argv) {
  lxb_dom_node_t* pContext = NodeArgument(pCtx, argc, argv, 0, "parseFragment");
  if (pContext == nullptr) {
    return JS_EXCEPTION;
  }
  const JsArgument html(pCtx, argc, argv, 1);
  if (html.failed()) {
    return JS_EXCEPTION;
  }
  Page& page = Page::Of(pCtx);
  if (!AdmitHtml(page, html.view())) {
    return JS_EXCEPTION;
  }
  lxb_dom_node_t* pFragment = NewParsedFragment(pContext, html.view());
  if (!ChargeNodes(page, kNodeMemory + NodesMemory(pFragment->first_child, nullptr))) {
    return JS_EXCEPTION;
  }
  // Unlike those of innerHTML, the scripts run once inserted.
  WalkDescendants(pFragment, [&page](lxb_dom_node_t* pNode) {
    if (IsElement(pNode)) {
      page.elementCreated(pNode);
    }
    return true;
  });
  return page.wrap(pFragment);
}

JSValue ParseDocument(JSContext* pCtx, JSValueConst /*self*/, int argc, JSValueConst* argv) {
  const JsArgument html(pCtx, argc, argv, 0);
  if (html.failed()) {
    return JS_EXCEPTION;
  }
  Page& page = Page::Of(pCtx);
  if (!AdmitHtml(page, html.view())) {  // its elements can be imported
    return JS_EXCEPTION;
  }
  lxb_dom_node_t* pDocument = NewInertDocument(page.documentNode(), html.view());
  page.setHasInertDocuments();
  return ChargeNodes(page, kNodeMemory + NodesMemory(pDocument->first_child, nullptr)) ? page.wrap(pDocument)
                                                                                       : JS_EXCEPTION;
}

std::size_t FindHtmlInterface(std::string_view name) noexcept {
  for (std::size_t index = 0; index < kNbHtmlInterfaces; ++index) {
    if (name == kHtmlInterfaces[index].name) {
      return index;
    }
  }
  return kNbHtmlInterfaces;
}

const char* HtmlInterfaceName(std::size_t index) noexcept {
  assert(index < kNbHtmlInterfaces);
  return kHtmlInterfaces[index].name;
}

JSValue InstallHtmlInterface(Page& page, std::size_t index) {
  assert(index < kNbHtmlInterfaces);
  JSContext* pCtx = page.context();
  const HtmlInterface& domInterface = kHtmlInterfaces[index];
  JSValueConst lazyGlobals = page.lazyGlobals();
  // The prototype of its parent: HTMLElement.prototype, or HTMLMediaElement.prototype, installed first by its lookup.
  JsValue parent(pCtx, JS_GetClassProto(pCtx, page.firstNodeClass() + static_cast<JSClassID>(NodeClass::HtmlElement)));
  if (domInterface.parent != HtmlInterfaceId::None) {
    const JsValue media(pCtx, JS_GetPropertyStr(pCtx, lazyGlobals,
                                                kHtmlInterfaces[static_cast<std::size_t>(domInterface.parent)].name));
    if (JS_IsException(media.get())) {
      return JS_EXCEPTION;
    }
    parent = JsValue(pCtx, JS_GetPropertyStr(pCtx, media.get(), "prototype"));
    if (JS_IsException(parent.get())) {
      return JS_EXCEPTION;
    }
  }
  const JsValue prototype(pCtx, JS_NewObjectProto(pCtx, parent.get()));
  if (JS_IsException(prototype.get())) {
    return JS_EXCEPTION;
  }
  JsValue constructor(pCtx, NewConstructor(pCtx, domInterface.name, prototype.get()));
  if (JS_IsException(constructor.get())) {
    return JS_EXCEPTION;
  }
  // JS_DefinePropertyValue() would define a failed creation (JS_EXCEPTION) as the value.
  const JSValue hasInstance = JS_NewCFunctionMagic(pCtx, &HasHtmlInstance, "[Symbol.hasInstance]", 1,
                                                   JS_CFUNC_generic_magic, static_cast<int>(index));
  if (JS_IsException(hasInstance) ||
      JS_DefinePropertyValue(pCtx, constructor.get(), page.hasInstanceAtom(), hasInstance, 0) < 0) {
    return JS_EXCEPTION;
  }
  return constructor.release();
}

JSValue Page::wrap(lxb_dom_node_t* pNode) {
  JSContext* pCtx = context();
  if (pNode == nullptr) {
    return JS_NULL;
  }
  if (pNode == _pDocumentNode) {
    return JS_DupValue(pCtx, _kept.front());
  }
  if (pNode->user != nullptr) {
    return JS_DupValue(pCtx, JS_MKPTR(JS_TAG_OBJECT, pNode->user));
  }
  JsValue wrapper(pCtx, JS_NewObjectClass(pCtx, (_firstNodeClass + static_cast<JSClassID>(NodeClassOf(pNode)))));
  if (JS_IsException(wrapper.get())) {
    return JS_EXCEPTION;
  }
  SetOpaque(wrapper.get(), pNode);
  keep(wrapper.get());
  pNode->user = JS_VALUE_GET_PTR(wrapper.get());
  return wrapper.release();
}

bool InstallDom(Page& page) {
  JSContext* pCtx = page.context();

  for (unsigned index = 0; index < kNbNodeClasses; ++index) {
    const JSClassID classId = NewClass(pCtx, kClassNames.data[index]);
    if (classId == 0) {
      return false;
    }
    if (index == 0) {
      page.setFirstNodeClass(classId);
    }
    assert(classId == page.firstNodeClass() + index);  // allocated in sequence by the runtime
  }

  const JsValue global(pCtx, JS_GetGlobalObject(pCtx));
  JsValue prototypes[std::size(kInterfaces)];
  for (std::size_t index = 0; index < std::size(kInterfaces); ++index) {
    const Interface& domInterface = kInterfaces[index];
    prototypes[index] =
        JsValue(pCtx, domInterface.parent < 0 ? JS_NewObject(pCtx)
                                              : JS_NewObjectProto(pCtx, prototypes[domInterface.parent].get()));
    const JSValue prototype = prototypes[index].get();
    if (JS_IsException(prototype) || !SetFunctions(pCtx, prototype, domInterface.functions) ||
        !SetFunctions(pCtx, prototype, domInterface.mixin) || !SetFunctions(pCtx, prototype, domInterface.constants)) {
      return false;
    }
    const JsValue constructor(pCtx, NewConstructor(pCtx, domInterface.name, prototype));
    if (JS_IsException(constructor.get()) || !SetFunctions(pCtx, constructor.get(), domInterface.constants) ||
        !Define(pCtx, global.get(), domInterface.name, JS_DupValue(pCtx, constructor.get()), kWritableConfigurable)) {
      return false;
    }
    if (domInterface.nodeClass >= 0) {
      JS_SetClassProto(pCtx, page.firstNodeClass() + static_cast<JSClassID>(domInterface.nodeClass),
                       JS_DupValue(pCtx, prototype));
    }
  }

  // The document wrapper is the first one kept: the user pointer of its node is taken (see Page::wrap()).
  JsValue document(pCtx,
                   JS_NewObjectClass(pCtx, (page.firstNodeClass() + static_cast<JSClassID>(NodeClass::Document))));
  if (JS_IsException(document.get())) {
    return false;
  }
  SetOpaque(document.get(), page.documentNode());
  page.keep(document.get());
  return Define(pCtx, global.get(), "document", document.release(), JS_PROP_ENUMERABLE);
}

}  // namespace aeronet::internal
