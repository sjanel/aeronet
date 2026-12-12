#include "aeronet/html-document.hpp"

#include <lexbor/core/types.h>
#include <lexbor/dom/interfaces/character_data.h>
#include <lexbor/dom/interfaces/document.h>
#include <lexbor/dom/interfaces/node.h>
#include <lexbor/encoding/base.h>
#include <lexbor/html/interfaces/document.h>
#include <lexbor/ns/const.h>
#include <lexbor/tag/const.h>

#include <memory>
#include <string_view>
#include <utility>

#include "aeronet/html-element.hpp"
#include "aeronet/raw-chars.hpp"
#include "assigned-json.hpp"
#include "html-encoding.hpp"
#include "html-node-access.hpp"
#include "html-node-ops.hpp"
#include "html-parse.hpp"
#include "html-query-engine.hpp"
#include "html-tree-walk.hpp"
#include "lexbor-utils.hpp"

namespace aeronet {

namespace {

using internal::HtmlNodeAccess;

lxb_dom_node_t* Parse(std::string_view html, std::string_view contentType, bool scripting,
                      const lxb_encoding_data_t*& pEncoding) {
  RawChars buffer;
  const internal::Utf8Html utf8 = internal::DecodeHtml(html, contentType, buffer);
  std::unique_ptr<lxb_html_document_t, decltype(&lxb_html_document_destroy)> pDocument(
      internal::CheckCreated(lxb_html_document_create()), &lxb_html_document_destroy);
  // Read by the tree builder for <noscript>, and inherited by the documents of the fragments parsed later.
  lxb_html_document_scripting_set(pDocument.get(), scripting);
  // The nodes copy their data: the input can be released after parsing.
  internal::ParseHtml(pDocument.get(), utf8.html);
  pEncoding = utf8.pEncoding;
  return &pDocument.release()->dom_document.node;
}

// The document node is the first member of the HTML document.
lxb_html_document_t* AsHtmlDocument(lxb_dom_node_t* pNode) noexcept {
  return reinterpret_cast<lxb_html_document_t*>(pNode);
}

// The first child element of pParent (can be null) for which pred(child) is true, or null.
template <class Pred>
lxb_dom_node_t* FirstChildElement(lxb_dom_node_t* pParent, Pred pred) noexcept {
  for (lxb_dom_node_t* pChild = pParent == nullptr ? nullptr : pParent->first_child; pChild != nullptr;
       pChild = pChild->next) {
    if (pChild->type == LXB_DOM_NODE_TYPE_ELEMENT && pred(*pChild)) {
      return pChild;
    }
  }
  return nullptr;
}

void Destroy(lxb_dom_node_t* pNode) noexcept {
  if (pNode != nullptr) {
    internal::HtmlQueryEngine::Destroy(pNode);
    lxb_html_document_destroy(AsHtmlDocument(pNode));
  }
}

}  // namespace

HtmlDocument::HtmlDocument(std::string_view html, std::string_view contentType)
    : HtmlDocument(html, contentType, false) {}

HtmlDocument::HtmlDocument(std::string_view html, std::string_view contentType, bool scripting) {
  _pNode = Parse(html, contentType, scripting, _pEncoding);
}

HtmlDocument::HtmlDocument(HtmlDocument&& other) noexcept
    : HtmlParentNode(std::exchange(other._pNode, nullptr)), _pEncoding(other._pEncoding) {}

HtmlDocument& HtmlDocument::operator=(HtmlDocument&& other) noexcept {
  if (this != &other) {
    Destroy(_pNode);
    _pNode = std::exchange(other._pNode, nullptr);
    _pEncoding = other._pEncoding;
  }
  return *this;
}

HtmlDocument::~HtmlDocument() { Destroy(_pNode); }

std::string_view HtmlDocument::encoding() const noexcept { return reinterpret_cast<const char*>(_pEncoding->name); }

namespace internal {

// The root, head and body elements are searched as the DOM defines them: the pointers that lexbor keeps in the
// document are set by the parser only (and its body is null in a frameset document, the removed <body> when a
// <frameset> replaced it).
lxb_dom_node_t* DocumentElementOf(lxb_dom_node_t* pDocument) noexcept {
  return FirstChildElement(pDocument, [](const lxb_dom_node_t&) { return true; });
}

// <head> and <body> are always HTML elements: their start tags leave foreign content (SVG, MathML), in fragments too.
// <frameset> does not.
lxb_dom_node_t* HeadOf(lxb_dom_node_t* pDocument) noexcept {
  return FirstChildElement(DocumentElementOf(pDocument),
                           [](const lxb_dom_node_t& child) { return child.local_name == LXB_TAG_HEAD; });
}

lxb_dom_node_t* BodyOf(lxb_dom_node_t* pDocument) noexcept {
  return FirstChildElement(DocumentElementOf(pDocument), [](const lxb_dom_node_t& child) {
    return (child.local_name == LXB_TAG_BODY || child.local_name == LXB_TAG_FRAMESET) && child.ns == LXB_NS_HTML;
  });
}

}  // namespace internal

HtmlElement HtmlDocument::documentElement() const noexcept {
  return HtmlNodeAccess::Element(internal::DocumentElementOf(_pNode));
}

HtmlElement HtmlDocument::head() const noexcept { return HtmlNodeAccess::Element(internal::HeadOf(_pNode)); }

HtmlElement HtmlDocument::body() const noexcept { return HtmlNodeAccess::Element(internal::BodyOf(_pNode)); }

std::string_view HtmlDocument::assignedJson(std::string_view variable) const noexcept {
  std::string_view json;
  internal::WalkDescendants(_pNode, [variable, &json](lxb_dom_node_t* pNode) {
    // The text of a <script> element is a single text node: the parser appends adjacent characters to it.
    if (internal::IsTextNode(pNode) && pNode->parent->local_name == LXB_TAG_SCRIPT) {
      const lexbor_str_t& data = reinterpret_cast<lxb_dom_character_data_t*>(pNode)->data;
      json =
          internal::FindAssignedJson(std::string_view(reinterpret_cast<const char*>(data.data), data.length), variable);
    }
    return json.empty();
  });
  return json;
}

}  // namespace aeronet
