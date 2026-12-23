#pragma once

#include <lexbor/dom/interfaces/node.h>
#include <lexbor/ns/const.h>
#include <quickjs.h>

#include <cstdint>
#include <string_view>

#include "aeronet/html-element.hpp"
#include "html-node-access.hpp"
#include "html-tree-walk.hpp"
#include "js-dom.hpp"
#include "js-engine.hpp"

namespace aeronet::internal {

// The helpers shared by the bindings of the DOM interfaces (js-dom.cpp, js-form.cpp).

inline bool IsElement(const lxb_dom_node_t* pNode) noexcept { return pNode->type == LXB_DOM_NODE_TYPE_ELEMENT; }

inline bool IsHtmlElement(const lxb_dom_node_t* pNode) noexcept { return IsElement(pNode) && pNode->ns == LXB_NS_HTML; }

// Whether pNode is an HTML element of one of 'kTags'.
template <uintptr_t... kTags>
bool IsHtmlTag(const lxb_dom_node_t* pNode) noexcept {
  return IsHtmlElement(pNode) && ((pNode->local_name == kTags) || ...);
}

// Whether the element pElement has the attribute 'name', and its value, empty without it.
inline bool HasAttributeNamed(lxb_dom_node_t* pElement, std::string_view name) noexcept {
  return HtmlNodeAccess::Element(pElement).hasAttribute(name);
}

inline std::string_view AttributeOf(lxb_dom_node_t* pElement, std::string_view name) noexcept {
  return HtmlNodeAccess::Element(pElement).attribute(name);
}

inline bool IsCharacterData(const lxb_dom_node_t* pNode) noexcept {
  return IsTextNode(pNode) || pNode->type == LXB_DOM_NODE_TYPE_COMMENT;
}

// The document of the page, or one that a script created (see NewInertDocument()).
inline bool IsDocument(const lxb_dom_node_t* pNode) noexcept { return pNode->type == LXB_DOM_NODE_TYPE_DOCUMENT; }

// The interfaces whose bindings run on a node: the nodes they accept as 'this'.
enum class On : uint8_t { Node, Element, CharacterData, ParentNode, Document };

// Whether pNode implements the interface kOn.
template <On kOn>
bool Implements(const lxb_dom_node_t* pNode) noexcept {
  if constexpr (kOn == On::Element) {
    return IsElement(pNode);
  } else if constexpr (kOn == On::CharacterData) {
    return IsCharacterData(pNode);
  } else if constexpr (kOn == On::ParentNode) {
    return IsElement(pNode) || pNode->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT || IsDocument(pNode);
  } else if constexpr (kOn == On::Document) {
    return IsDocument(pNode);
  } else {
    return true;
  }
}

// The node of 'self' when it implements kOn, else null with the TypeError of an illegal invocation thrown.
template <On kOn>
lxb_dom_node_t* NodeOn(JSContext* pCtx, JSValueConst self) noexcept {
  lxb_dom_node_t* pNode = NodeOf(pCtx, self);
  if (pNode == nullptr || !Implements<kOn>(pNode)) [[unlikely]] {
    ThrowIllegalInvocation(pCtx);
    return nullptr;
  }
  return pNode;
}

// The bindings of an interface take the node of 'this', checked by the native functions that run them.
using NodeGetterFn = JSValue (*)(JSContext*, lxb_dom_node_t*);
using NodeSetterFn = JSValue (*)(JSContext*, lxb_dom_node_t*, JSValueConst);
using NodeMethodFn = JSValue (*)(JSContext*, lxb_dom_node_t*, int, JSValueConst*);

template <On kOn, NodeGetterFn Fn>
JSValue NodeGetter(JSContext* pCtx, JSValueConst self) {
  lxb_dom_node_t* pNode = NodeOn<kOn>(pCtx, self);
  return pNode == nullptr ? JS_EXCEPTION : Fn(pCtx, pNode);
}

template <On kOn, NodeSetterFn Fn>
JSValue NodeSetter(JSContext* pCtx, JSValueConst self, JSValueConst value) {
  lxb_dom_node_t* pNode = NodeOn<kOn>(pCtx, self);
  return pNode == nullptr ? JS_EXCEPTION : Fn(pCtx, pNode, value);
}

template <On kOn, NodeMethodFn Fn>
JSValue NodeMethod(JSContext* pCtx, JSValueConst self, int argc, JSValueConst* argv) {
  lxb_dom_node_t* pNode = NodeOn<kOn>(pCtx, self);
  return pNode == nullptr ? JS_EXCEPTION : Fn(pCtx, pNode, argc, argv);
}

// The entries of the function lists of the interfaces.
template <On kOn, NodeGetterFn Get>
consteval JSCFunctionListEntry Getter(const char* name) noexcept {
  return JS_CGETSET_DEF(name, (&JsGetter<NodeGetter<kOn, Get>>), nullptr);
}

template <On kOn, NodeGetterFn Get, NodeSetterFn Set>
consteval JSCFunctionListEntry Accessor(const char* name) noexcept {
  return JS_CGETSET_DEF(name, (&JsGetter<NodeGetter<kOn, Get>>), (&JsSetter<NodeSetter<kOn, Set>>));
}

template <On kOn, NodeMethodFn Fn>
consteval JSCFunctionListEntry Method(const char* name, uint8_t length) noexcept {
  return JS_CFUNC_DEF(name, length, (&JsMethod<NodeMethod<kOn, Fn>>));
}

// The accessors of the interfaces of some tags, on the prototype shared by all the HTML elements (see NodeClass in
// js-dom.cpp). The elements for which 'Has' is false do not have them: they read as undefined, and what a script
// assigns becomes a property of the element, as in browsers.
using HasMemberFn = bool (*)(const lxb_dom_node_t*) noexcept;

template <HasMemberFn Has, NodeGetterFn Get>
JSValue GetTagMember(JSContext* pCtx, lxb_dom_node_t* pElement) {
  return Has(pElement) ? Get(pCtx, pElement) : JS_UNDEFINED;
}

template <HasMemberFn Has, NodeSetterFn Set, const char* kName>
JSValue SetTagMember(JSContext* pCtx, JSValueConst self, JSValueConst value) {
  lxb_dom_node_t* pElement = NodeOn<On::Element>(pCtx, self);
  if (pElement == nullptr) {
    return JS_EXCEPTION;
  }
  if (Has(pElement)) {
    return Set(pCtx, pElement, value);
  }
  return JS_DefinePropertyValueStr(pCtx, self, kName, JS_DupValue(pCtx, value), kOrdinaryProperty) < 0 ? JS_EXCEPTION
                                                                                                       : JS_UNDEFINED;
}

template <HasMemberFn Has, NodeGetterFn Get, NodeSetterFn Set, const char* kName>
consteval JSCFunctionListEntry TagAccessor() noexcept {
  return JS_CGETSET_DEF(kName, (&JsGetter<NodeGetter<On::Element, GetTagMember<Has, Get>>>),
                        (&JsSetter<SetTagMember<Has, Set, kName>>));
}

// The setter of a read-only member: ignored, as in the non-strict code of classic scripts (a setter cannot tell the
// mode of its caller).
inline JSValue IgnoreValue(JSContext* /*pCtx*/, lxb_dom_node_t* /*pElement*/, JSValueConst /*value*/) {
  return JS_UNDEFINED;
}

// The TypeError of a call of 'function' with fewer than 'count' arguments. Returns JS_EXCEPTION.
inline JSValue ThrowMissingArguments(JSContext* pCtx, const char* function, int count) noexcept {
  return JS_ThrowTypeError(pCtx, "%s: %d argument(s) required", function, count);
}

// argv[index], a required argument of 'function': JS_EXCEPTION, with a TypeError thrown, when it is missing.
inline JSValueConst RequiredArgument(JSContext* pCtx, int argc, JSValueConst* argv, int index,
                                     const char* function) noexcept {
  return index < argc ? argv[index] : ThrowMissingArguments(pCtx, function, index + 1);
}

// A DOMString argument: null converts to "null", as in the DOM. Fails with a TypeError when it is missing.
class StringArgument : public JsString {
 public:
  StringArgument(JSContext* pCtx, int argc, JSValueConst* argv, int index, const char* function) noexcept
      : JsString(pCtx, RequiredArgument(pCtx, argc, argv, index, function)) {}
};

// The text of a nullable DOMString setter: null is the empty string (textContent, innerHTML...).
class NullableString : public JsString {
 public:
  NullableString(JSContext* pCtx, JSValueConst value) noexcept : JsString(pCtx, value, NullIsEmpty{}) {}
};

// --- Bindings of js-dom.cpp that others build on ---

// Sets the attribute 'name' of pElement, counting its memory in that of the page. Returns JS_UNDEFINED, or
// JS_EXCEPTION with the error pending: an InvalidCharacterError, or out of memory.
JSValue SetAttribute(JSContext* pCtx, lxb_dom_node_t* pElement, std::string_view name, std::string_view value);

// Removes the attribute 'name' of pElement, if it has it.
void RemoveAttribute(JSContext* pCtx, lxb_dom_node_t* pElement, std::string_view name);

// The accessors of the attribute kName reflected as a string (empty without it).
template <const char* kName>
JSValue GetReflectedAttribute(JSContext* pCtx, lxb_dom_node_t* pElement) {
  return NewString(pCtx, AttributeOf(pElement, kName));
}

template <const char* kName>
JSValue SetReflectedAttribute(JSContext* pCtx, lxb_dom_node_t* pElement, JSValueConst value) {
  const JsString converted(pCtx, value);
  return converted.failed() ? JS_EXCEPTION : SetAttribute(pCtx, pElement, kName, converted.view());
}

// The textContent accessors of the nodes.
JSValue GetTextContent(JSContext* pCtx, lxb_dom_node_t* pNode);
JSValue SetTextContent(JSContext* pCtx, lxb_dom_node_t* pNode, JSValueConst value);

}  // namespace aeronet::internal
