// The documents that the scripts of a page create (DOMParser, createHTMLDocument()), the ranges and their contextual
// fragments, and the node iterators, through WebPage::evaluate().
#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

#include "aeronet/reset-before-each-test.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/web-client-config.hpp"
#include "aeronet/web-client.hpp"
#include "aeronet/web-page.hpp"
#include "web-test-util.hpp"

namespace aeronet {
namespace {

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
test::TestServer gServer = test::MakePageServer();
const test::ResetBeforeEachTest resetServer(gServer);

constexpr std::string_view kPage =
    "<!DOCTYPE html><html><head><title>Page</title></head><body><div id=\"root\"><p id=\"one\">first<b>bold</b></p>"
    "<!--note--><p id=\"two\">second</p></div><script>ran = [];</script></body></html>";

class WebDocumentsTest : public test::PageTest {
 protected:
  WebDocumentsTest() : PageTest(test::PageUrl(gServer, kPage)) {
    eval(
        "const root = document.getElementById('root'), one = document.getElementById('one'),"
        "two = document.getElementById('two'); const parse = html => new DOMParser().parseFromString(html, "
        "'text/html');"
        "0");
  }
};

TEST_F(WebDocumentsTest, ParsedDocument) {
  EXPECT_EQ(eval("const doc = parse('<!DOCTYPE html><html lang=fr><head><title> T </title></head><body class=c><p>x</p>"
                 "<noscript><i>no</i></noscript></body></html>'); doc.documentElement.outerHTML"),
            R"("<html lang=\"fr\"><head><title> T </title></head><body class=\"c\"><p>x</p>)"
            R"(<noscript><i>no</i></noscript></body></html>")");
  // Without scripting, the contents of <noscript> are elements, unlike those of the page parsed after it.
  EXPECT_EQ(eval("root.insertAdjacentHTML('beforeend', '<noscript><i>no</i></noscript>');"
                 "[doc.querySelectorAll('noscript i').length, root.querySelectorAll('noscript i').length]"),
            "[1,0]");
  EXPECT_EQ(
      eval("[doc instanceof Document, doc.nodeType, doc.nodeName, doc.title, doc.head.tagName, doc.body.className,"
           "doc.childNodes.length, doc.readyState, doc.defaultView, doc.location, doc.currentScript]"),
      R"([true,9,"#document","T","HEAD","c",1,"complete",null,null,null])");
  // Its nodes know it, those of the page theirs.
  EXPECT_EQ(eval("[doc.body.ownerDocument === doc, doc.ownerDocument, doc.body.isConnected, doc.body.getRootNode() === "
                 "doc, document.body.ownerDocument === document, doc.createElement('p').ownerDocument === document]"),
            "[true,null,true,true,true,true]");
  // The missing parts are created.
  EXPECT_EQ(eval("[parse('').documentElement.outerHTML, parse('a<p>b').body.innerHTML]"),
            R"(["<html><head></head><body></body></html>","a<p>b</p>"])");
  EXPECT_EQ(errorName("new DOMParser().parseFromString('<a/>')"), R"("TypeError")");
  EXPECT_EQ(errorName("new DOMParser().parseFromString('<a/>', 'text/plain')"), R"("TypeError")");
  EXPECT_EQ(errorName("new DOMParser().parseFromString('<a/>', 'image/svg+xml')"), R"("NotSupportedError")");
  EXPECT_EQ(errorName("new DOMParser().parseFromString(Symbol(), 'text/html')"), R"("TypeError")");
}

TEST_F(WebDocumentsTest, CreatedDocument) {
  EXPECT_EQ(eval("const created = document.implementation.createHTMLDocument('A <b>');"
                 "[created.documentElement.outerHTML, created.title, document.title]"),
            R"(["<html><head><title>A &lt;b&gt;</title></head><body></body></html>","A <b>","Page"])");
  EXPECT_EQ(eval("[document.implementation.createHTMLDocument().head.innerHTML, document.implementation.hasFeature(),"
                 "document.implementation === document.implementation, document.implementation instanceof "
                 "DOMImplementation]"),
            R"(["",true,true,true])");
  // As jQuery detects it.
  EXPECT_EQ(eval("created.body.innerHTML = '<form></form><form></form>'; created.body.childNodes.length"), "2");
  // No cookie, window nor output.
  EXPECT_EQ(eval("created.cookie = 'a=b'; created.location = '/other'; created.write('x'); created.writeln('x');"
                 "[created.cookie, document.cookie, created.body.childNodes.length, location.pathname]"),
            R"(["","",2,"/html"])");
  EXPECT_EQ(errorName("created.cookie = Symbol()"), R"("TypeError")");
  // An event of a node of the document stops at it.
  EXPECT_EQ(eval("const path = []; created.addEventListener('e', () => path.push('document'));"
                 "addEventListener('e', () => path.push('window'));"
                 "created.body.dispatchEvent(new Event('e', {bubbles: true}));"
                 "document.body.dispatchEvent(new Event('e', {bubbles: true})); path"),
            R"(["document","window"])");
}

TEST_F(WebDocumentsTest, NodesMoveBetweenDocuments) {
  EXPECT_EQ(eval("const doc = parse('<p id=moved>x</p><p id=copied>y</p>'); const moved = doc.getElementById('moved');"
                 "const copy = document.importNode(doc.getElementById('copied'), true);"
                 "root.append(copy, moved);"
                 "[doc.body.innerHTML, root.lastChild === moved, moved.ownerDocument === document, copy.outerHTML]"),
            R"(["<p id=\"copied\">y</p>",true,true,"<p id=\"copied\">y</p>"])");
  EXPECT_EQ(eval("[document.importNode(one).outerHTML, doc.adoptNode(one) === one, one.parentNode, one.isConnected]"),
            R"(["<p id=\"one\"></p>",true,null,false])");
  EXPECT_EQ(eval("doc.body.append(one); [one.isConnected, one.ownerDocument === doc, root.contains(one)]"),
            "[true,true,false]");
  for (const std::string_view call : {"document.importNode(doc)", "document.adoptNode(doc)", "doc.cloneNode()"}) {
    EXPECT_EQ(errorName(call), R"("NotSupportedError")") << call;
  }
  for (const std::string_view call : {"document.importNode()", "document.adoptNode(1)"}) {
    EXPECT_EQ(errorName(call), R"("TypeError")") << call;
  }
  // The rules of the children of a document.
  for (const std::string_view call :
       {"doc.append('text')", "doc.append(document.createElement('p'))", "root.append(doc)", "doc.append(document)"}) {
    EXPECT_EQ(errorName(call), R"("HierarchyRequestError")") << call;
  }
  EXPECT_EQ(eval("doc.documentElement.remove(); [doc.documentElement, doc.head, doc.body]"), "[null,null,null]");
}

TEST_F(WebDocumentsTest, ScriptsOfTheDocumentsDoNotRun) {
  EXPECT_EQ(
      eval("const doc = parse('<script>ran.push(1)<\\/script>'); const created = document.createElement('script');"
           "created.text = 'ran.push(2)'; doc.body.append(created); const before = ran.length;"
           "root.append(doc.querySelector('script')); document.body.append(created); [before, ran]"),
      "[0,[2]]");
}

TEST_F(WebDocumentsTest, ContextualFragments) {
  EXPECT_EQ(eval("const range = document.createRange(); const fragment = range.createContextualFragment("
                 "'<p>a</p>b<tr><td>c</td></tr>'); [fragment instanceof DocumentFragment, fragment.childNodes.length,"
                 "fragment.parentNode, fragment.textContent]"),
            R"([true,2,null,"abc"])");
  // In the context of the start of the range: a text has that of its parent.
  EXPECT_EQ(eval("const body = document.createElement('tbody'); range.selectNodeContents(body);"
                 "const row = range.createContextualFragment('<tr><td>c</td></tr>').firstChild.tagName;"
                 "body.append('text'); range.setStart(body.firstChild, 2);"
                 "[row, range.createContextualFragment('<tr>').firstChild.tagName]"),
            R"(["TR","TR"])");
  EXPECT_EQ(
      eval("range.setStart(document.documentElement, 0); range.createContextualFragment('<p>x').firstChild.tagName"),
      R"("P")");
  EXPECT_EQ(eval("range.setStart(document.createTextNode('alone'), 0);"
                 "range.createContextualFragment('<p>x').firstChild.tagName"),
            R"("P")");
  // A script that replaces what the prelude uses breaks it for its page alone.
  EXPECT_EQ(errorName("const parent = Object.getOwnPropertyDescriptor(Node.prototype, 'parentElement');"
                      "Object.defineProperty(Node.prototype, 'parentElement', {get: () => ({}), configurable: true});"
                      "try { range.createContextualFragment('<p>'); } finally {"
                      "Object.defineProperty(Node.prototype, 'parentElement', parent); }"),
            R"("TypeError")");
  // Its scripts run once inserted, in order.
  EXPECT_EQ(
      eval("const scripts = document.createRange().createContextualFragment('<div><script>ran.push(1)<\\/script>"
           "</div><script>ran.push(2)<\\/script>'); const before = ran.length; root.append(scripts); [before, ran]"),
      "[0,[1,2]]");
  EXPECT_EQ(errorName("range.createContextualFragment()"), R"("TypeError")");
  EXPECT_EQ(errorName("range.createContextualFragment(Symbol())"), R"("TypeError")");
}

TEST_F(WebDocumentsTest, BoundaryPointsOfARange) {
  eval(
      "const at = range => [range.startContainer, range.startOffset, range.endContainer, range.endOffset].map(x => "
      "typeof x === 'number' ? x : x.id || x.nodeName); const range = new Range(); 0");
  EXPECT_EQ(eval("[at(range), range.collapsed, range.commonAncestorContainer === document]"),
            R"([["#document",0,"#document",0],true,true])");
  EXPECT_EQ(eval("range.selectNode(two); [at(range), range.collapsed]"), R"([["root",2,"root",3],false])");
  EXPECT_EQ(eval("range.selectNodeContents(one); at(range)"), R"(["one",0,"one",2])");
  EXPECT_EQ(eval("range.selectNodeContents(one.firstChild); at(range)"), R"(["#text",0,"#text",5])");
  EXPECT_EQ(eval("range.setEnd(two.firstChild, 3); [at(range), range.commonAncestorContainer.id]"),
            R"([["#text",0,"#text",3],"root"])");
  // A copy has its own points.
  EXPECT_EQ(eval("const copy = range.cloneRange(); range.collapse(); [at(range), at(copy), copy.startContainer === "
                 "one.firstChild]"),
            R"([["#text",3,"#text",3],["#text",0,"#text",3],true])");
  EXPECT_EQ(eval("copy.collapse(true); copy.detach(); at(copy)"), R"(["#text",0,"#text",0])");
  EXPECT_EQ(eval("range.setStartBefore(one); range.setEndAfter(one); at(range)"), R"(["root",0,"root",1])");
  EXPECT_EQ(eval("range.setEndBefore(two); range.setStartAfter(one); at(range)"), R"(["root",1,"root",2])");

  // A start after the end, or in another tree, moves the end, and the other way around.
  EXPECT_EQ(eval("range.setStart(two, 1); at(range)"), R"(["two",1,"two",1])");
  EXPECT_EQ(eval("range.setEnd(one, 1); at(range)"), R"(["one",1,"one",1])");
  EXPECT_EQ(eval("range.setStart(root, 0); at(range)"), R"(["root",0,"one",1])");   // one is after the point 0
  EXPECT_EQ(eval("range.setStart(root, 1); at(range)"), R"(["root",1,"root",1])");  // and before the point 1
  EXPECT_EQ(eval("range.setStart(one.lastChild.firstChild, 1); range.setEnd(root, 1); at(range)"),
            R"(["#text",1,"root",1])");
  EXPECT_EQ(eval("range.setEnd(root, 0); at(range)"), R"(["root",0,"root",0])");
  EXPECT_EQ(eval("range.setEnd(document.createElement('i'), 0); at(range)"), R"(["I",0,"I",0])");

  // The root of the start, once a script moved the end out of its tree.
  EXPECT_EQ(eval("root.innerHTML = '<a></a><b>t</b>'; range.setStart(root.firstChild, 0);"
                 "range.setEnd(root.lastChild.firstChild, 0); const both = range.commonAncestorContainer;"
                 "root.lastChild.remove(); const first = root.firstChild; const end = range.commonAncestorContainer;"
                 "first.remove(); [both === root, end === document, range.commonAncestorContainer === first]"),
            "[true,true,true]");

  EXPECT_EQ(eval("[range.getBoundingClientRect().width, range.getClientRects().length, Range.END_TO_END]"), "[0,0,2]");
  EXPECT_EQ(errorName("range.setStart(one, 3)"), R"("IndexSizeError")");
  EXPECT_EQ(errorName("range.setStart(document.firstChild, 0)"), R"("InvalidNodeTypeError")");
  EXPECT_EQ(errorName("range.selectNode(document)"), R"("InvalidNodeTypeError")");
  EXPECT_EQ(errorName("range.setEnd({}, 0)"), R"("TypeError")");
  EXPECT_EQ(errorName("range.selectNode(null)"), R"("TypeError")");
  // That of another document starts there.
  EXPECT_EQ(eval("const other = parse(''); other.createRange().startContainer === other"), "true");
}

TEST_F(WebDocumentsTest, NodeIterators) {
  eval(
      "const names = (iterator, move = 'nextNode') => { const list = []; for (let node; (node = iterator[move]()) !== "
      "null;) list.push(node.id || node.nodeName); return list; }; 0");
  EXPECT_EQ(eval("const all = document.createNodeIterator(root); [names(all), names(all, 'previousNode'), names(all)]"),
            R"([["root","one","#text","B","#text","#comment","two","#text"],)"
            R"(["#text","two","#comment","#text","B","#text","one","root"],)"
            R"(["root","one","#text","B","#text","#comment","two","#text"]])");
  EXPECT_EQ(eval("[all instanceof NodeIterator, all.root === root, all.whatToShow, all.filter, all.referenceNode === "
                 "two.firstChild, all.pointerBeforeReferenceNode, all.detach()]"),
            "[true,true,4294967295,null,true,false,null]");
  EXPECT_EQ(eval("names(document.createNodeIterator(root, NodeFilter.SHOW_TEXT | NodeFilter.SHOW_COMMENT))"),
            R"(["#text","#text","#comment","#text"])");
  // A function or an object; FILTER_REJECT skips the node only, as FILTER_SKIP.
  EXPECT_EQ(eval("[names(document.createNodeIterator(root, NodeFilter.SHOW_ELEMENT, node => node.id ? "
                 "NodeFilter.FILTER_ACCEPT : NodeFilter.FILTER_SKIP)), names(document.createNodeIterator(root, 1, "
                 "{acceptNode: node => node === one ? NodeFilter.FILTER_REJECT : NodeFilter.FILTER_ACCEPT}))]"),
            R"([["root","one","two"],["root","B","two"]])");
  // The result of the filter is converted to a number.
  EXPECT_EQ(eval("[() => true, () => '1', () => false, () => undefined, () => 1 << 16, () => ({})].map(filter => "
                 "names(document.createNodeIterator(one, 1, filter)).length)"),
            "[2,2,0,0,0,0]");
  EXPECT_EQ(errorName("document.createNodeIterator(root, 1, () => Symbol()).nextNode()"), R"("TypeError")");
  EXPECT_EQ(errorName("const loop = document.createNodeIterator(root, 1, () => loop.nextNode()); loop.nextNode()"),
            R"("InvalidStateError")");
  EXPECT_EQ(errorName("new NodeIterator()"), R"("TypeError")");
  EXPECT_EQ(errorName("document.createNodeIterator()"), R"("TypeError")");
}

// A sanitizer removes the node that it just read, after moving its children out of it, and goes on.
TEST_F(WebDocumentsTest, NodesRemovedWhileIterating) {
  eval(
      "const clean = (html, pick) => { root.innerHTML = html; const seen = []; const iterator = "
      "document.createNodeIterator(root, NodeFilter.SHOW_ELEMENT); for (let node; (node = iterator.nextNode()) !== "
      "null;) { seen.push(node.tagName); if (pick(node)) node.remove(); } return [seen, root.innerHTML]; }; 0");
  EXPECT_EQ(eval("clean('<i></i><b><u></u></b><i><s></s></i><p></p>', node => node.tagName === 'I')"),
            R"([["DIV","I","B","U","I","P"],"<b><u></u></b><p></p>"])");
  EXPECT_EQ(eval("clean('<i></i>', node => node.tagName === 'I')"), R"([["DIV","I"],""])");
  // Its children moved after it are visited, those before it are not: it leaves the pointer after the node before it.
  for (const std::string_view place : {"after", "before"}) {
    EXPECT_EQ(eval("{ root.innerHTML = '<a></a><i><b></b></i><u></u>';"
                   "const iterator = document.createNodeIterator(root, 1);"
                   "const steps = [iterator.nextNode(), iterator.nextNode(), iterator.nextNode()]; steps[2]." +
                   std::string(place) + "(steps[2].firstChild); steps[2].remove(); iterator.nextNode().tagName }"),
              place == "after" ? R"("B")" : R"("U")");
  }
  // Backwards, the pointer before the removed node: the iteration goes on from the node after it.
  EXPECT_EQ(eval("root.innerHTML = '<a></a><b></b><i></i>'; const back = document.createNodeIterator(root, 1);"
                 "while (back.nextNode() !== null); back.previousNode(); back.previousNode().remove();"
                 "const after = back.referenceNode.tagName; [after, back.pointerBeforeReferenceNode,"
                 "back.previousNode().tagName, back.nextNode().tagName, back.nextNode().tagName]"),
            R"(["I",true,"A","A","I"])");
  // The last node, removed: the pointer is after the one before it.
  EXPECT_EQ(eval("root.innerHTML = '<a><u></u></a><b></b>'; const last = document.createNodeIterator(root, 1);"
                 "while (last.nextNode() !== null); last.previousNode().remove();"
                 "[last.referenceNode.tagName, last.pointerBeforeReferenceNode, last.nextNode(),"
                 "last.previousNode().tagName]"),
            R"(["U",false,null,"U"])");
  EXPECT_EQ(eval("root.innerHTML = '<b></b><i></i>'; const first = document.createNodeIterator(root, 1);"
                 "first.nextNode(); first.nextNode(); first.previousNode().remove(); first.nextNode().tagName"),
            R"("I")");
}

// Whatever takes nodes out of the tree moves the iterators off them (DOM "NodeIterator pre-remove steps").
TEST_F(WebDocumentsTest, AncestorsRemovedWhileIterating) {
  // The iterator of the elements of 'html' under root stands after its node #at, or before it. 'change' runs, then:
  // its position, and what it visits forwards, at most 9 nodes.
  eval(
      "const after = (html, before, change) => { root.innerHTML = html; const iterator = "
      "document.createNodeIterator(root, 1); while (iterator.nextNode().id !== 'at'); if (before) "
      "iterator.previousNode(); const at = document.getElementById('at'); change(at); const seen = ["
      "iterator.referenceNode.tagName, iterator.pointerBeforeReferenceNode]; for (let node; seen.length < 9 && (node = "
      "iterator.nextNode()) !== null;) seen.push(node.tagName); return seen.join(' '); }; 0");
  const auto check = [this](std::string_view html, std::string_view change, std::string_view pointerAfter,
                            std::string_view pointerBefore) {
    const auto script = [&](std::string_view before) {
      return "after('" + std::string(html) + "', " + std::string(before) + ", at => " + std::string(change) + ")";
    };
    EXPECT_EQ(eval(script("false")), '"' + std::string(pointerAfter) + '"') << html << ' ' << change;
    EXPECT_EQ(eval(script("true")), '"' + std::string(pointerBefore) + '"') << html << ' ' << change;
  };
  const std::string_view nested = "<a><u></u></a><b><i id=at><s></s></i></b><p></p>";
  for (const std::string_view change : {
           "at.parentNode.remove()",
           "root.removeChild(at.parentNode)",
           "document.createElement('q').append(at.parentNode)",
           "document.createDocumentFragment().append(at.parentNode)",
           "document.adoptNode(at.parentNode)",
       }) {
    check(nested, change, "U false P", "P true P");
  }
  check(nested, "at.parentNode.replaceWith(document.createElement('q'))", "U false Q P", "P true P");
  check(nested, "root.replaceChild(document.createElement('q'), at.parentNode)", "U false Q P", "P true P");
  for (const std::string_view change : {
           "at.parentNode.innerHTML = ''",
           "at.parentNode.textContent = ''",
           "at.parentNode.replaceChildren()",
           "at.remove()",
       }) {
    check(nested, change, "B false P", "P true P");
  }
  check(nested, "at.parentNode.innerHTML = '<q></q>'", "B false Q P", "P true P");
  for (const std::string_view change : {"root.innerHTML = ''", "root.textContent = 't'", "root.replaceChildren()"}) {
    check(nested, change, "DIV false", "DIV false");
  }
  // The siblings before the reference, then it.
  check("<a></a><b></b><i id=at></i><p></p>", "{ at.previousSibling.remove(); at.remove(); }", "A false P", "P true P");
  check("<b></b><i id=at></i>", "{ at.previousSibling.remove(); at.remove(); }", "DIV false", "DIV false");
  // What does not have the reference, or has the root, does not move them.
  for (const std::string_view change : {
           "root.firstChild.remove()",
           "root.lastChild.remove()",
           "at.replaceChildren()",
           "root.remove()",
           "root.parentNode.textContent = ''",
       }) {
    EXPECT_EQ(
        eval("after('" + std::string(nested) + "', false, at => " + std::string(change) + ").startsWith('I false')"),
        "true")
        << change;
    eval("document.body.append(root); 0");
  }
  // Several iterators at once, those of a dropped object no longer counting.
  EXPECT_EQ(
      eval("root.innerHTML = '<a></a><b></b><i></i>'; const iterators = [];"
           "for (let nb = 0; nb < 30; ++nb) { const iterator = document.createNodeIterator(root, 1);"
           "for (let step = 0; step < 1 + nb % 4; ++step) iterator.nextNode(); if (nb % 3) iterators.push(iterator); }"
           "root.childNodes[1].remove(); [...new Set(iterators.map(it => it.referenceNode.tagName))]"),
      R"(["A","DIV","I"])");
}

// A script that replaces the members that the iterators use breaks them for its page alone.
TEST_F(WebDocumentsTest, NodeIteratorOfAModifiedPrototype) {
  EXPECT_EQ(errorName("const child = Object.getOwnPropertyDescriptor(Node.prototype, 'firstChild');"
                      "const iterator = document.createNodeIterator(root); iterator.nextNode();"
                      "Object.defineProperty(Node.prototype, 'firstChild', {get: () => ({nodeType: 1}), configurable: "
                      "true}); try { iterator.nextNode(); } finally {"
                      "Object.defineProperty(Node.prototype, 'firstChild', child); }"),
            R"("TypeError")");
  for (const std::string_view root : {"{}", "{nodeType: 1}", "null", "1"}) {
    EXPECT_EQ(errorName("document.createNodeIterator(" + std::string(root) + ")"), R"("TypeError")") << root;
  }
}

TEST_F(WebDocumentsTest, SelectorsOfACreatedDocument) {
  EXPECT_EQ(eval("const doc = parse('<html id=other><p>x</p></html>'); document.documentElement.id = 'page';"
                 "[doc.querySelector(':root').id, doc.documentElement.matches(':root'), doc.querySelectorAll(':root > "
                 "body > p').length, doc.querySelector('p').closest(':root').id, document.querySelector(':root').id,"
                 "document.documentElement.matches(':root'), doc.documentElement.cloneNode().matches(':root')]"),
            R"(["other",true,1,"other","page",true,false])");
}

TEST_F(WebDocumentsTest, ModeOfTheParsedMarkup) {
  const std::string script =
      "['<!DOCTYPE html>', '<!doctype html><!--x-->', ''].map(doctype => { const doc = parse(doctype + "
      "'<p>a<table></table>'); const parsed = doc.body.innerHTML; doc.body.innerHTML = '<p>b<table></table>';"
      "return parsed + doc.body.innerHTML; })";
  const std::string_view modes =
      R"(["<p>a</p><table></table><p>b</p><table></table>","<p>a</p><table></table><p>b</p><table></table>",)"
      R"("<p>a<table></table></p><p>b<table></table></p>"])";
  EXPECT_EQ(eval(script), modes);
  WebPage quirks = test::Navigate(client, test::PageUrl(gServer, "<p id=p>"));
  EXPECT_EQ(test::Eval(quirks, "const parse = html => new DOMParser().parseFromString(html, 'text/html'); " + script),
            modes);
  // A document created by its title has no quirks. Without scripting, <noscript> has elements.
  EXPECT_EQ(test::Eval(quirks,
                       "const {body} = document.implementation.createHTMLDocument(); body.innerHTML = "
                       "'<p>a<table></table>'; const parsed = body.innerHTML; body.innerHTML = "
                       "'<noscript><i></i></noscript>'; body.insertAdjacentHTML('beforeend', '<noscript><i></i>');"
                       "document.body.innerHTML = '<p>a<table></table><noscript><i></i></noscript>';"
                       "[parsed, body.querySelectorAll('i').length, document.body.innerHTML,"
                       "document.querySelectorAll('i').length]"),
            R"(["<p>a</p><table></table>",2,"<p>a<table></table><noscript><i></i></noscript></p>",0])");
}

TEST_F(WebDocumentsTest, Attributes) {
  eval(
      "root.innerHTML = '<p id=p a=1 b=2></p><svg viewBox=\"0 0 1 1\" xlink:href=x></svg>'; const para = "
      "root.firstChild;"
      "const svg = root.lastChild; const attrs = para.attributes;");
  EXPECT_EQ(eval("[attrs === para.attributes, attrs instanceof NamedNodeMap, attrs.length, attrs[1].name, attrs[3],"
                 "attrs.item(2).value, attrs.item(3), attrs.b.value, attrs.missing, attrs.getNamedItem('A').value,"
                 "attrs.getNamedItem('missing'), 1 in attrs, 3 in attrs, 'a' in attrs, Symbol() in attrs]"),
            R"([true,true,3,"a",null,"2",null,"2",null,"1",null,true,false,true,false])");
  EXPECT_EQ(
      eval("[[...attrs].map(attr => attr.name), Object.keys(attrs),"
           "Array.prototype.map.call(attrs, attr => attr.value), Object.getOwnPropertyDescriptor(attrs, '9') ?? 0]"),
      R"([["id","a","b"],["0","1","2"],["p","1","2"],0])");

  EXPECT_EQ(
      eval("const attr = para.getAttributeNode('A'); [attr instanceof Attr, attr.name, attr.localName,"
           "attr.nodeName, attr.nodeType, attr.namespaceURI, attr.prefix, attr.specified, attr.ownerElement === para,"
           "para.getAttributeNode('missing')]"),
      R"([true,"a","a","a",2,null,null,true,true,null])");
  EXPECT_EQ(eval("attr.value = 5; const before = para.getAttribute('a'); para.setAttribute('a', '6');"
                 "[before, attr.value, para.removeAttributeNode(attr) === attr, attr.value, attr.ownerElement,"
                 "para.hasAttribute('a'), attrs.length]"),
            R"(["5","6",true,"6",null,false,2])");
  EXPECT_EQ(
      eval("attr.value = 'x'; [attr.value, para.hasAttribute('a'), attrs.removeNamedItem('b').value, attrs.length]"),
      R"(["x",false,"2",1])");
  EXPECT_EQ(errorName("para.removeAttributeNode(attr)"), R"("NotFoundError")");
  EXPECT_EQ(errorName("svg.removeAttributeNode(para.getAttributeNode('id'))"), R"("NotFoundError")");
  EXPECT_EQ(errorName("para.removeAttributeNode('id')"), R"("TypeError")");
  EXPECT_EQ(errorName("attrs.removeNamedItem('b')"), R"("NotFoundError")");
  EXPECT_EQ(errorName("new NamedNodeMap()"), R"("TypeError")");
  EXPECT_EQ(errorName("new Attr()"), R"("TypeError")");

  // The names of the SVG attributes keep their case. The loop is that of React on <html>, <head> and <body>.
  EXPECT_EQ(eval("const names = Array.from(svg.attributes, attr => attr.name); const all = svg.attributes;"
                 "while (all.length) svg.removeAttributeNode(all[0]); [names, svg.outerHTML]"),
            R"([["viewBox","xlink:href"],"<svg></svg>"])");
}

// The nodes of the fragments and documents count in the native memory of the page.
TEST(WebDocumentsMemoryTest, ParsedNodesCountInTheMemoryOfThePage) {
  WebClientConfig config;
  config.maxScriptMemory = std::size_t{8} << 20U;
  WebClient client(config);
  for (const std::string_view parse : {
           "new DOMParser().parseFromString(html, 'text/html')",
           "document.createRange().createContextualFragment(html)",
       }) {
    // A new page: the nodes of a document parsed beyond the estimate fill the former one.
    WebPage page = test::Navigate(client, test::PageUrl(gServer, kPage));
    // Refused before its parsing, the page still has room, or after it when its markup is denser than the estimate (a
    // node every 3 bytes), whose nodes fill the page.
    EXPECT_FALSE(page.evaluate("{ const html = 'x'.repeat(1 << 20); " + std::string(parse) + "; }")) << parse;
    EXPECT_TRUE(page.evaluate("document.createElement('p'); 0")) << parse;
    EXPECT_FALSE(page.evaluate("{ const html = '<b>'.repeat(60000); " + std::string(parse) + "; }")) << parse;
    EXPECT_FALSE(page.evaluate("document.createElement('p'); 0")) << parse;
  }
}

// The heap full but for a size that grows: each step of the creation of the first iterator of a page fails in turn.
// Its limit moves, not the size of what fills it, that allocators round up to whole pages (16 KiB on macOS).
TEST(WebDocumentsMemoryTest, FirstNodeIteratorRunsOutOfMemory) {
  // Whether 'run' succeeds in a new page, its heap limited to 'memory' bytes, 4 MiB of them used.
  const auto runs = [](std::size_t memory, std::string_view run) {
    WebClientConfig config;
    config.maxScriptMemory = memory;
    WebClient client(config);
    WebPage page = test::Navigate(client, test::PageUrl(gServer, kPage));
    test::Eval(page,
               "const make = () => document.createNodeIterator(document.body).nextNode().nodeName;"
               "const runFilled = run => { const fill = new ArrayBuffer(4 << 20); return run(); }; typeof Range");
    if (!page.evaluate("runFilled(" + std::string(run) + ")")) {
      return false;
    }
    EXPECT_EQ(test::Eval(page, "make()"), R"("BODY")");
    return true;
  };
  // The largest heap, of less than 8 MiB, without room for an object after the fill: QuickJS checks the size asked for,
  // then counts the rounded one, so that the fill alone can exceed the limit by a page.
  std::size_t memory = std::size_t{4} << 20U;
  for (std::size_t step = memory / 2; step != 0; step /= 2) {
    memory += runs(memory + step, "() => ({})") ? 0 : step;
  }
  int failures = 0;
  for (; !runs(memory, "make"); memory += 32) {
    ASSERT_LT(++failures, 200);
  }
  EXPECT_GT(failures, 10);
}

}  // namespace
}  // namespace aeronet
