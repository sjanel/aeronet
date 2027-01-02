// The mutations of the DOM by the scripts of a page, compared after each of them with a model of the DOM Standard.
#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "aeronet/address-space.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/web-session.hpp"
#include "page.hpp"
#include "web/web-fuzz-page.hpp"

namespace aeronet {
namespace {

// ---- The model: the trees of the DOM Standard, and its algorithms as they are written there
// (https://dom.spec.whatwg.org)

enum class Type : uint8_t { Element, Text, Comment, Doctype, Document, Fragment };

struct Attribute {
  std::string name;
  std::string value;
};

struct Node {
  [[nodiscard]] bool isCharacterData() const { return type == Type::Text || type == Type::Comment; }

  [[nodiscard]] std::size_t index() const {
    return static_cast<std::size_t>(std::ranges::find(pParent->children, this) - pParent->children.begin());
  }

  [[nodiscard]] Node* next() const {
    const std::size_t pos = index() + 1;
    return pos == pParent->children.size() ? nullptr : pParent->children[pos];
  }

  [[nodiscard]] Node* previous() const {
    const std::size_t pos = index();
    return pos == 0 ? nullptr : pParent->children[pos - 1];
  }

  Type type;
  std::string text;  // the tag of an element, the data of a text node or a comment
  std::vector<Attribute> attributes;
  std::vector<Node*> children;
  Node* pParent{nullptr};
};

// The names of the DOMExceptions, and of the error of a method that the node does not have.
constexpr std::string_view kOk = "ok";
constexpr std::string_view kHierarchy = "HierarchyRequestError";
constexpr std::string_view kNotFound = "NotFoundError";
constexpr std::string_view kInvalidCharacter = "InvalidCharacterError";
constexpr std::string_view kTypeError = "TypeError";

bool HasChild(const Node& parent, Type type, const Node* pExcluded = nullptr) {
  return std::ranges::any_of(parent.children,
                             [&](const Node* pChild) { return pChild->type == type && pChild != pExcluded; });
}

// Whether a node of 'type' is among the siblings before (or after) the child pChild.
bool HasSibling(const Node& child, Type type, bool before) {
  const auto& siblings = child.pParent->children;
  const auto pos = siblings.begin() + static_cast<std::ptrdiff_t>(child.index());
  const auto isOfType = [type](const Node* pNode) { return pNode->type == type; };
  return before ? std::any_of(siblings.begin(), pos, isOfType) : std::any_of(pos + 1, siblings.end(), isOfType);
}

// "ensure pre-insertion validity" of pNode into pParent before pChild (can be null), and with 'replace' the checks of
// "replace a child" pChild.
std::string_view InsertionValidity(const Node* pNode, const Node* pParent, const Node* pChild, bool replace = false) {
  if (pParent->type != Type::Document && pParent->type != Type::Fragment && pParent->type != Type::Element) {
    return kHierarchy;
  }
  for (const Node* pAncestor = pParent; pAncestor != nullptr; pAncestor = pAncestor->pParent) {
    if (pAncestor == pNode) {
      return kHierarchy;
    }
  }
  if (pChild != nullptr && pChild->pParent != pParent) {
    return kNotFound;
  }
  const bool intoDocument = pParent->type == Type::Document;
  if (pNode->type == Type::Document || (intoDocument && pNode->type == Type::Text) ||
      (!intoDocument && pNode->type == Type::Doctype)) {
    return kHierarchy;
  }
  if (!intoDocument || pNode->type == Type::Comment) {
    return kOk;
  }

  const Node* pReplaced = replace ? pChild : nullptr;
  if (pNode->type == Type::Doctype) {
    const bool elementBefore =
        pChild == nullptr ? HasChild(*pParent, Type::Element) : HasSibling(*pChild, Type::Element, true);
    return HasChild(*pParent, Type::Doctype, pReplaced) || elementBefore ? kHierarchy : kOk;
  }
  if (pNode->type == Type::Fragment) {
    const auto elements = std::ranges::count_if(
        pNode->children, [](const Node* pChildNode) { return pChildNode->type == Type::Element; });
    if (elements > 1 || HasChild(*pNode, Type::Text)) {
      return kHierarchy;
    }
    if (elements == 0) {
      return kOk;
    }
  }
  const bool doctypeAfter =
      pChild != nullptr && ((!replace && pChild->type == Type::Doctype) || HasSibling(*pChild, Type::Doctype, false));
  return HasChild(*pParent, Type::Element, pReplaced) || doctypeAfter ? kHierarchy : kOk;
}

void RemoveFromParent(Node* pNode) {
  if (pNode->pParent != nullptr) {
    pNode->pParent->children.erase(pNode->pParent->children.begin() + static_cast<std::ptrdiff_t>(pNode->index()));
    pNode->pParent = nullptr;
  }
}

// "insert" pNode into pParent before pChild.
void InsertInto(Node* pNode, Node* pParent, Node* pChild) {
  const std::vector<Node*> nodes = pNode->type == Type::Fragment ? pNode->children : std::vector<Node*>{pNode};
  for (Node* pInserted : nodes) {
    RemoveFromParent(pInserted);
    const auto pos = pChild == nullptr ? pParent->children.size() : pChild->index();
    pParent->children.insert(pParent->children.begin() + static_cast<std::ptrdiff_t>(pos), pInserted);
    pInserted->pParent = pParent;
  }
}

// "pre-insert"
std::string_view PreInsert(Node* pNode, Node* pParent, Node* pChild) {
  const std::string_view validity = InsertionValidity(pNode, pParent, pChild);
  if (validity == kOk) {
    InsertInto(pNode, pParent, pChild == pNode ? pNode->next() : pChild);
  }
  return validity;
}

// "replace" pChild with pNode within pParent
std::string_view Replace(Node* pChild, Node* pNode, Node* pParent) {
  const std::string_view validity = InsertionValidity(pNode, pParent, pChild, true);
  if (validity == kOk) {
    Node* pReference = pChild->next();
    if (pReference == pNode) {
      pReference = pNode->next();
    }
    RemoveFromParent(pChild);
    InsertInto(pNode, pParent, pReference);
  }
  return validity;
}

// "replace all" with pNode (can be null) within pParent
void ReplaceAllWith(Node* pNode, Node* pParent) {
  while (!pParent->children.empty()) {
    RemoveFromParent(pParent->children.front());
  }
  if (pNode != nullptr) {
    InsertInto(pNode, pParent, nullptr);
  }
}

// ---- The steps of a test

enum class Kind : uint8_t {
  CreateElement,
  CreateText,
  CreateComment,
  CreateFragment,
  AppendChild,
  InsertBefore,
  RemoveChild,
  ReplaceChild,
  Remove,
  Append,
  Prepend,
  Before,
  After,
  ReplaceWith,
  ReplaceChildren,
  SetTextContent,
  SetNodeValue,
  Clone,
  SetAttribute,
  RemoveAttribute,
  Compare,
};

constexpr std::string_view kTags[]{"div", "span", "p", "table", "br", "b"};

// Their last one contains a character reference, a surrogate pair in JavaScript and a null character.
constexpr std::string_view kTexts[]{"", "a", " \n", "<b>&amp;\"'", {"\xC2\xA0\xF0\x9F\x98\x80&nbsp;\0z", 14}};

constexpr std::string_view kAttributeNames[]{"id", "class", "data-x", "Title", "", "a b"};

constexpr uint8_t kNbSlots = 8;

struct Step {
  Kind kind;
  uint8_t slot;   // the node on which the method is called, or that is created
  uint8_t first;  // its arguments
  uint8_t second;
  uint8_t items;  // of the methods taking any number of nodes and strings: 0 to 2
  uint8_t text;   // index in one of the arrays above
};

// The nodes that the script has in its 'slots' array: the document, its doctype, its root element, its body, then
// detached ones.
class Model {
 public:
  Model() {
    Node* pDocument = create(Type::Document, {});
    Node* pDoctype = create(Type::Doctype, {});
    Node* pHtml = create(Type::Element, "html");
    Node* pBody = create(Type::Element, "body");
    InsertInto(pDoctype, pDocument, nullptr);
    InsertInto(pHtml, pDocument, nullptr);
    InsertInto(create(Type::Element, "head"), pHtml, nullptr);
    InsertInto(pBody, pHtml, nullptr);
    _slots = {pDocument, pDoctype, pHtml, pBody};
    while (_slots.size() < kNbSlots) {
      _slots.push_back(create(Type::Element, "div"));
    }
  }

  // Appends to 'script' the call of 'step', with its outcome and the trees that the DOM Standard gives: nothing for a
  // step that a node does not support.
  void run(const Step& step, std::string& script) {
    std::string code;
    const std::string_view outcome = apply(step, code);
    if (!code.empty()) {
      script.append("step(() => ").append(code).append(", ").append(fuzz::JsString(outcome)).append(", ");
      script.append(fuzz::JsString(dump())).append(");\n");
    }
  }

 private:
  Node* create(Type type, std::string_view text) {
    return _nodes.emplace_back(std::make_unique<Node>(Node{.type = type, .text = std::string(text)})).get();
  }

  static std::string Slot(uint8_t slot) { return "slots[" + std::to_string(slot) + "]"; }

  // The nodes of a tree, bounded: each deep copy can double them.
  static std::size_t Size(const Node& node) {
    std::size_t size = 1;
    for (const Node* pChild : node.children) {
      size += Size(*pChild);
    }
    return size;
  }

  Node* copy(const Node& node, bool deep) {
    Node* pCopy = create(node.type, node.text);
    pCopy->attributes = node.attributes;
    if (deep) {
      for (const Node* pChild : node.children) {
        InsertInto(copy(*pChild, true), pCopy, nullptr);
      }
    }
    return pCopy;
  }

  // "convert nodes into a node": null when an item cannot be in a fragment.
  Node* convert(const std::vector<Node*>& items) {
    if (items.size() == 1) {
      return items.front();
    }
    Node* pFragment = create(Type::Fragment, {});
    for (Node* pItem : items) {
      if (PreInsert(pItem, pFragment, nullptr) != kOk) {
        return nullptr;
      }
    }
    return pFragment;
  }

  // The first sibling of 'node' after (or before) it that is not an item.
  static Node* ViableSibling(const Node& node, const std::vector<Node*>& items, bool after) {
    Node* pSibling = after ? node.next() : node.previous();
    while (pSibling != nullptr && std::ranges::contains(items, pSibling)) {
      pSibling = after ? pSibling->next() : pSibling->previous();
    }
    return pSibling;
  }

  // The methods of the ParentNode and ChildNode mixins.
  std::string_view applyMixin(Kind kind, Node* pNode, const std::vector<Node*>& items) {
    const bool parentNode = kind == Kind::Append || kind == Kind::Prepend || kind == Kind::ReplaceChildren;
    if (parentNode) {
      if (pNode->type != Type::Element && pNode->type != Type::Document && pNode->type != Type::Fragment) {
        return kTypeError;
      }
      Node* pInserted = convert(items);
      if (pInserted == nullptr) {
        return kHierarchy;
      }
      if (kind == Kind::ReplaceChildren) {
        const std::string_view validity = InsertionValidity(pInserted, pNode, nullptr);
        if (validity == kOk) {
          ReplaceAllWith(pInserted, pNode);
        }
        return validity;
      }
      return PreInsert(pInserted, pNode,
                       kind == Kind::Append || pNode->children.empty() ? nullptr : pNode->children.front());
    }

    // The doctype of a page has none of these methods (the DOM gives it them).
    if (pNode->type != Type::Element && !pNode->isCharacterData()) {
      return kTypeError;
    }
    Node* pParent = pNode->pParent;
    if (pParent == nullptr) {
      return kOk;
    }
    Node* pViable = ViableSibling(*pNode, items, kind != Kind::Before);
    Node* pInserted = convert(items);
    if (pInserted == nullptr) {
      return kHierarchy;
    }
    if (kind == Kind::Before) {
      Node* pFirst = pParent->children.empty() ? nullptr : pParent->children.front();
      return PreInsert(pInserted, pParent, pViable == nullptr ? pFirst : pViable->next());
    }
    return kind == Kind::ReplaceWith && pNode->pParent == pParent ? Replace(pNode, pInserted, pParent)
                                                                  : PreInsert(pInserted, pParent, pViable);
  }

  // A step creating a node, in its slot.
  void applyCreation(const Step& step, std::string& code) {
    static constexpr std::string_view kMethods[]{
        "createElement",
        "createTextNode",
        "createComment",
        "createDocumentFragment",
    };
    static constexpr Type kTypes[]{Type::Element, Type::Text, Type::Comment, Type::Fragment};
    const auto index = static_cast<std::size_t>(step.kind);
    std::string_view text;
    if (step.kind == Kind::CreateElement) {
      text = kTags[step.text % std::size(kTags)];
    } else if (step.kind != Kind::CreateFragment) {
      text = kTexts[step.text % std::size(kTexts)];
    }
    _slots[step.slot] = create(kTypes[index], text);
    code = Slot(step.slot) + " = document." + std::string(kMethods[index]) + '(' +
           (step.kind == Kind::CreateFragment ? "" : fuzz::JsString(text)) + ')';
  }

  std::string_view applyAttribute(const Step& step, std::string& code) {
    Node& node = *_slots[step.slot];
    if (node.type != Type::Element) {
      return kOk;  // no step
    }
    const std::string_view name = kAttributeNames[step.first % std::size(kAttributeNames)];
    const std::string_view value = kTexts[step.text % std::size(kTexts)];
    std::string lowerName(name);
    std::ranges::transform(lowerName, lowerName.begin(),
                           [](char ch) { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch | 0x20) : ch; });
    const auto found = std::ranges::find(node.attributes, lowerName, &Attribute::name);
    if (step.kind == Kind::RemoveAttribute) {
      code = Slot(step.slot) + ".removeAttribute(" + fuzz::JsString(name) + ')';
      if (found != node.attributes.end()) {
        node.attributes.erase(found);
      }
      return kOk;
    }
    code = Slot(step.slot) + ".setAttribute(" + fuzz::JsString(name) + ", " + fuzz::JsString(value) + ')';
    if (name.empty() || name.contains(' ')) {
      return kInvalidCharacter;
    }
    if (found == node.attributes.end()) {
      node.attributes.push_back({lowerName, std::string(value)});
    } else {
      found->value = value;
    }
    return kOk;
  }

  // The position of 'other' relative to 'node', without the order of the nodes of two trees, that of the
  // implementation.
  static int Position(const Node& node, const Node& other) {
    const auto pathOf = [](const Node* pNode) {
      std::vector<const Node*> path;
      for (; pNode != nullptr; pNode = pNode->pParent) {
        path.insert(path.begin(), pNode);
      }
      return path;
    };
    const std::vector<const Node*> path = pathOf(&node);
    const std::vector<const Node*> otherPath = pathOf(&other);
    if (path.front() != otherPath.front()) {
      return 1;  // disconnected
    }
    const auto [it, otherIt] = std::ranges::mismatch(path, otherPath);
    if (it == path.end()) {
      return otherIt == otherPath.end() ? 0 : 16 | 4;  // contained by, following
    }
    if (otherIt == otherPath.end()) {
      return 8 | 2;  // contains, preceding
    }
    return (*it)->index() < (*otherIt)->index() ? 4 : 2;
  }

  std::string_view apply(const Step& step, std::string& code) {
    Node* pNode = _slots[step.slot];
    Node* pFirst = _slots[step.first];
    Node* pSecond = _slots[step.second];
    const std::string slot = Slot(step.slot);
    const std::string first = Slot(step.first);
    const std::string_view text = kTexts[step.text % std::size(kTexts)];
    switch (step.kind) {
      case Kind::CreateElement:
      case Kind::CreateText:
      case Kind::CreateComment:
      case Kind::CreateFragment:
        applyCreation(step, code);
        return kOk;
      case Kind::AppendChild:
        code = slot + ".appendChild(" + first + ')';
        return PreInsert(pFirst, pNode, nullptr);
      case Kind::InsertBefore:
        code = slot + ".insertBefore(" + first + ", " + Slot(step.second) + ')';
        return PreInsert(pFirst, pNode, pSecond);
      case Kind::ReplaceChild:
        code = slot + ".replaceChild(" + first + ", " + Slot(step.second) + ')';
        return Replace(pSecond, pFirst, pNode);
      case Kind::RemoveChild:
        code = slot + ".removeChild(" + first + ')';
        if (pFirst->pParent != pNode) {
          return kNotFound;
        }
        RemoveFromParent(pFirst);
        return kOk;
      case Kind::Remove:
        code = slot + ".remove()";
        if (pNode->type != Type::Element && !pNode->isCharacterData()) {
          return kTypeError;
        }
        RemoveFromParent(pNode);
        return kOk;
      case Kind::Append:
      case Kind::Prepend:
      case Kind::Before:
      case Kind::After:
      case Kind::ReplaceWith:
      case Kind::ReplaceChildren: {
        static constexpr std::string_view kMethods[]{
            "append", "prepend", "before", "after", "replaceWith", "replaceChildren",
        };
        code = slot + '.' +
               std::string(kMethods[static_cast<std::size_t>(step.kind) - static_cast<std::size_t>(Kind::Append)]) +
               '(';
        std::vector<Node*> items;
        if (step.items > 0) {
          items.push_back(pFirst);
          code += first;
        }
        if (step.items > 1) {
          // A string after the node, or another node.
          const bool string = (step.text & 1U) != 0;
          items.push_back(string ? create(Type::Text, text) : pSecond);
          code += ", " + (string ? fuzz::JsString(text) : Slot(step.second));
        }
        code += ')';
        return applyMixin(step.kind, pNode, items);
      }
      case Kind::SetTextContent:
        code = slot + ".textContent = " + fuzz::JsString(text);
        if (pNode->isCharacterData()) {
          pNode->text = text;
        } else if (pNode->type == Type::Element || pNode->type == Type::Fragment) {
          ReplaceAllWith(text.empty() ? nullptr : create(Type::Text, text), pNode);
        }
        return kOk;
      case Kind::SetNodeValue:
        code = slot + ".nodeValue = " + fuzz::JsString(text);
        if (pNode->isCharacterData()) {
          pNode->text = text;
        }
        return kOk;
      case Kind::Clone: {
        static constexpr std::size_t kMaxCopied = 32;
        const bool deep = (step.text & 1U) != 0;
        // A page does not clone its document.
        if (pFirst->type == Type::Document || (deep && Size(*pFirst) > kMaxCopied)) {
          return kOk;
        }
        // Equal to its original, before one of them changes.
        code = slot + " = equalCopy(" + first + (deep ? ", true)" : ", false)");
        _slots[step.slot] = copy(*pFirst, deep);
        return kOk;
      }
      case Kind::SetAttribute:
      case Kind::RemoveAttribute:
        return applyAttribute(step, code);
      case Kind::Compare: {
        const int position = Position(*pNode, *pFirst);
        code = "compare(" + slot + ", " + first + ", " + std::to_string(position) + ')';
        return kOk;
      }
    }
    return kOk;
  }

  // ---- What the script reads of the trees (see kHarness)

  static void AppendText(const Node& node, std::string& out) {
    if (node.type == Type::Text) {
      out += node.text;
    }
    for (const Node* pChild : node.children) {
      AppendText(*pChild, out);
    }
  }

  static void AppendEscaped(std::string_view text, bool attribute, std::string& out) {
    for (std::size_t pos = 0; pos < text.size(); ++pos) {
      const char ch = text[pos];
      if (ch == '&') {
        out += "&amp;";
      } else if (text.substr(pos).starts_with("\xC2\xA0")) {
        out += "&nbsp;";
        ++pos;
      } else if (attribute && ch == '"') {
        out += "&quot;";
      } else if (ch == '<') {
        out += "&lt;";
      } else if (ch == '>') {
        out += "&gt;";
      } else {
        out += ch;
      }
    }
  }

  // HTML "serializing HTML fragments"
  static void AppendOuterHtml(const Node& node, std::string& out) {
    if (node.type == Type::Text) {
      AppendEscaped(node.text, false, out);
      return;
    }
    if (node.type == Type::Comment) {
      out.append("<!--").append(node.text).append("-->");
      return;
    }
    out.append(1, '<').append(node.text);
    for (const Attribute& attribute : node.attributes) {
      out.append(1, ' ').append(attribute.name).append("=\"");
      AppendEscaped(attribute.value, true, out);
      out.append(1, '"');
    }
    out.append(1, '>');
    if (node.text != "br") {
      for (const Node* pChild : node.children) {
        AppendOuterHtml(*pChild, out);
      }
      out.append("</").append(node.text).append(1, '>');
    }
  }

  void appendDump(const Node& node, std::string& out) const {
    const auto slot = std::ranges::find(_slots, &node);
    if (slot != _slots.end()) {
      out += std::to_string(slot - _slots.begin());
    }
    switch (node.type) {
      case Type::Element:
        out.append(1, '<').append(node.text);
        for (const Attribute& attribute : node.attributes) {
          out.append(1, ' ').append(attribute.name).append(1, '=').append(attribute.value);
        }
        out.append(1, '>');
        break;
      case Type::Text:
        out.append("T:").append(node.text);
        break;
      case Type::Comment:
        out.append("C:").append(node.text);
        break;
      case Type::Doctype:
        out.append("doctype");
        break;
      case Type::Document:
        out.append("document");
        break;
      default:
        out.append("fragment");
        break;
    }
    out.append(1, '[');
    for (const Node* pChild : node.children) {
      appendDump(*pChild, out);
    }
    out.append(1, ']');
  }

  // The trees of the slots, with the text and the HTML of their root.
  [[nodiscard]] std::string dump() const {
    std::string out;
    std::vector<const Node*> roots;
    for (const Node* pNode : _slots) {
      while (pNode->pParent != nullptr) {
        pNode = pNode->pParent;
      }
      if (std::ranges::contains(roots, pNode)) {
        continue;
      }
      roots.push_back(pNode);
      appendDump(*pNode, out);
      if (pNode->type == Type::Element || pNode->type == Type::Fragment) {
        AppendText(*pNode, out.append(1, '|'));
      }
      if (pNode->type == Type::Element) {
        AppendOuterHtml(*pNode, out.append(1, '|'));
      }
      out.append(1, '\n');
    }
    return out;
  }

  std::vector<std::unique_ptr<Node>> _nodes;
  std::vector<Node*> _slots;
};

// ---- The script

// step(call, outcome, trees) throws unless the call has this outcome and leaves these trees, whose links are consistent
// in each direction.
constexpr std::string_view kHarness = R"js(
const slots = [document, document.firstChild, document.documentElement, document.body];
while (slots.length < 8) slots.push(document.createElement('div'));
const check = (condition, what) => { if (!condition) throw new Error('inconsistent ' + what); };
const nameOf = node => {
  switch (node.nodeType) {
    case 1:
      return '<' + node.tagName.toLowerCase() +
             node.getAttributeNames().map(name => ' ' + name + '=' + node.getAttribute(name)).join('') + '>';
    case 3: return 'T:' + node.data;
    case 8: return 'C:' + node.data;
    case 9: return 'document';
    case 10: return 'doctype';
    default: return 'fragment';
  }
};
const dump = (node, root) => {
  const slot = slots.indexOf(node);
  const children = node.childNodes;
  check(node.firstChild === (children[0] ?? null), 'firstChild');
  check(node.lastChild === (children.at(-1) ?? null), 'lastChild');
  check(node.hasChildNodes() === children.length > 0, 'hasChildNodes()');
  check(node.isConnected === (root.nodeType === 9), 'isConnected');
  check(node.getRootNode() === root && root.contains(node), 'root');
  if (node.children !== undefined) {
    const elements = children.filter(child => child.nodeType === 1);
    check(node.childElementCount === elements.length, 'childElementCount');
    check(node.children.length === elements.length && node.children.every((child, i) => child === elements[i]), 'children');
    check(node.firstElementChild === (elements[0] ?? null), 'firstElementChild');
    check(node.lastElementChild === (elements.at(-1) ?? null), 'lastElementChild');
  }
  return (slot < 0 ? '' : slot) + nameOf(node) + '[' + children.map((child, i) => {
    check(child.parentNode === node, 'parentNode');
    check(child.parentElement === (node.nodeType === 1 ? node : null), 'parentElement');
    check(child.previousSibling === (children[i - 1] ?? null), 'previousSibling');
    check(child.nextSibling === (children[i + 1] ?? null), 'nextSibling');
    return dump(child, root);
  }).join('') + ']';
};
const trees = () => {
  let out = '';
  for (const root of new Set(slots.map(node => node.getRootNode()))) {
    check(root.parentNode === null && root.previousSibling === null && root.nextSibling === null, 'links of a root');
    out += dump(root, root);
    if (root.nodeType === 1 || root.nodeType === 11) out += '|' + root.textContent;
    if (root.nodeType === 1) out += '|' + root.outerHTML;
    out += '\n';
  }
  return out;
};
const equalCopy = (node, deep) => {
  const copy = node.cloneNode(deep);
  check(copy !== node && copy.parentNode === null, 'copy');
  check(copy.isEqualNode(node) === (deep || !node.hasChildNodes()), 'isEqualNode()');
  return copy;
};
const compare = (node, other, expected) => {
  const position = node.compareDocumentPosition(other);
  check((expected === 1 ? position & 1 : position) === expected, 'compareDocumentPosition(): ' + position);
  check(node.contains(other) === (node === other || (expected & 16) !== 0), 'contains()');
};
const step = (call, outcome, expected) => {
  let actual = 'ok';
  try { call(); } catch (error) { actual = error.name === 'Error' ? error.message : error.name; }
  if (actual !== outcome) throw new Error(call + ': ' + actual + ' instead of ' + outcome);
  const after = trees();
  if (after !== expected) throw new Error(call + ':\n' + after + 'instead of:\n' + expected);
};
)js";

void MutatesAsTheStandard(const std::vector<Step>& steps) {
  Model model;
  std::string script = "{";
  script += kHarness;
  for (const Step& step : steps) {
    model.run(step, script);
  }
  script += '}';

  internal::WebSession session(fuzz::PageConfig());
  fuzz::UseCompiledPrelude(session);
  internal::Page page(session, fuzz::kPageUrl, http::StatusCodeOK, "<!DOCTYPE html>", "text/html",
                      AddressSpace::Public);
  const auto result = page.evaluate(script, std::chrono::seconds{10});
  ASSERT_TRUE(result) << result.error() << "\nScript:\n" << script.substr(kHarness.size() + 1U);
}

auto SlotDomain() { return fuzztest::InRange<uint8_t>(0, kNbSlots - 1); }

auto StepDomain() {
  return fuzztest::StructOf<Step>(
      fuzztest::ReversibleMap([](uint8_t kind) { return static_cast<Kind>(kind); },
                              [](Kind kind) { return std::optional(std::tuple(static_cast<uint8_t>(kind))); },
                              fuzztest::InRange<uint8_t>(0, static_cast<uint8_t>(Kind::Compare))),
      SlotDomain(), SlotDomain(), SlotDomain(), fuzztest::InRange<uint8_t>(0, 2), fuzztest::InRange<uint8_t>(0, 11));
}

FUZZ_TEST(WebDomFuzz, MutatesAsTheStandard).WithDomains(fuzztest::VectorOf(StepDomain()).WithMaxSize(24)).WithSeeds([] {
  constexpr uint8_t kDocument = 0;
  constexpr uint8_t kDoctype = 1;
  constexpr uint8_t kHtml = 2;
  constexpr uint8_t kBody = 3;
  constexpr uint8_t kDiv = 4;
  constexpr uint8_t kOther = 5;
  return std::vector<std::tuple<std::vector<Step>>>{
      // The ancestors are checked before the parent of the reference child, the kind of the node after it.
      {
          {
              {Kind::InsertBefore, kBody, kHtml, kDiv, 0, 0},
              {Kind::CreateText, kDiv, 0, 0, 0, 1},
              {Kind::ReplaceChild, kDiv, kOther, kBody, 0, 0},
              {Kind::ReplaceChild, kBody, kDoctype, kDiv, 0, 0},
          },
      },
      // A document has one element, after its doctype.
      {
          {
              {Kind::InsertBefore, kDocument, kDiv, kDoctype, 0, 0},
              {Kind::ReplaceChild, kDocument, kDiv, kHtml, 0, 0},
              {Kind::CreateComment, kOther, 0, 0, 0, 3},
              {Kind::InsertBefore, kDocument, kOther, kDoctype, 0, 0},
              {Kind::AppendChild, kDocument, kDoctype, 0, 0, 0},
          },
      },
      // The siblings given as arguments of before(), after() and replaceWith() move.
      {
          {
              {Kind::Append, kBody, kDiv, kOther, 2, 0},
              {Kind::Before, kDiv, kOther, kDiv, 2, 0},
              {Kind::After, kOther, kDiv, 0, 2, 1},
              {Kind::ReplaceWith, kDiv, kOther, kDiv, 2, 0},
              {Kind::ReplaceChildren, kBody, kOther, 0, 2, 3},
          },
      },
      // Copies, attributes and characters that the serialization escapes.
      {
          {
              {Kind::SetAttribute, kDiv, 3, 0, 0, 3},
              {Kind::SetTextContent, kDiv, 0, 0, 0, 4},
              {Kind::Clone, kOther, kDiv, 0, 0, 1},
              {Kind::AppendChild, kDiv, kOther, 0, 0, 0},
              {Kind::Compare, kDiv, kOther, 0, 0, 0},
              {Kind::SetAttribute, kOther, 5, 0, 0, 1},
              {Kind::RemoveAttribute, kOther, 3, 0, 0, 0},
          },
      },
  };
});

}  // namespace
}  // namespace aeronet
