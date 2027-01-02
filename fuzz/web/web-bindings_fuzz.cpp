// Every binding and Web API of the pages, found by reflection, called by a script with any receiver, arguments and
// reentrancy, under any memory limit.
#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>
#include <lexbor/dom/interfaces/node.h>
#include <netdb.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "aeronet/address-space.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/web-session.hpp"
#include "aeronet/log.hpp"
#include "aeronet/web-client-config.hpp"
#include "aeronet/web-client.hpp"
#include "html-node-ops.hpp"
#include "html-tree-walk.hpp"
#include "page.hpp"
#include "web-url.hpp"
#include "web/web-fuzz-page.hpp"

namespace {

// The only host that the pages of the test may reach (see WebClientConfig::allowedOrigins).
constexpr std::string_view kAllowedHost = "example.com";

// The last host resolved that is not kAllowedHost, and whether kAllowedHost was resolved.
std::string gForbiddenHost;
bool gAllowedHostResolved = false;

}  // namespace

// The requests of the pages end here, before any socket: the host name is not found.
// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
extern "C" int getaddrinfo(const char* node, const char* /*service*/, const addrinfo* /*hints*/, addrinfo** /*res*/) {
  if (node != nullptr && node == kAllowedHost) {
    gAllowedHostResolved = true;
  } else {
    gForbiddenHost = node == nullptr ? "null" : node;
  }
  return EAI_NONAME;
}

namespace aeronet {
namespace {

// One operation of the script: what it does with a member of an object, and its arguments, all of them indexes reduced
// modulo the size of what they select (see kHarness).
struct Op {
  uint8_t action;
  uint8_t object;
  uint16_t member;
  std::array<uint16_t, 3> args;
};

// The document holds one element of each kind with bindings of its own.
constexpr std::string_view kHtml =
    "<!DOCTYPE html><html><head><title>t</title><base href='/base/'></head><body onload='op(1)'><div id=a class='x y' "
    "data-k=v style='color: red'>text<!--comment--><span>b</span></div><form><input name=i value=v><input "
    "type=checkbox "
    "checked><input type=radio name=r checked><input type=radio name=r><select><option>1<option selected>2</select>"
    "<select multiple><optgroup><option>1</optgroup></select><textarea>t</textarea></form><a href='?q#h'>l</a>"
    "<template><p>t</p></template><svg viewBox='0 0 1 1'><g/></svg><table><tr><td>c</table>";

// op(index) runs the operation 'index' of 'ops'. The objects that the operations read are those of 'pool', which their
// results join. The members of the ECMAScript objects are left out: the engine is not what this test checks, and a loop
// of a built-in function is only stopped by the deadline once it returns to the script.
constexpr std::string_view kHarness = R"js(
const { getPrototypeOf, getOwnPropertyDescriptor, ownKeys, apply, construct, defineProperty, deleteProperty, get, set } = Reflect;
const {
  Object, Function, Array, String, Number, Boolean, Symbol, BigInt, Promise, Error, TypeError, Map, Set, WeakMap,
  WeakSet, RegExp, Date, ArrayBuffer, DataView, Uint8Array, Proxy, WeakRef
} = globalThis;
const kBuiltins = new Set([
  Object, Function, Array, String, Number, Boolean, Symbol, BigInt, Promise, Error, Map, Set, WeakMap, WeakSet, RegExp,
  Date, ArrayBuffer, DataView, Proxy, WeakRef, FinalizationRegistry, getPrototypeOf(Uint8Array), eval, parseInt,
  parseFloat, isNaN, isFinite, decodeURI, decodeURIComponent, encodeURI, encodeURIComponent, escape, unescape, Math,
  JSON, Reflect, DOMException, Uint8Array
]);
const kBuiltinPrototypes = new Set([...kBuiltins].map(builtin => builtin.prototype).filter(Boolean));
const kLazyGlobals = [
  'AbortController', 'AbortSignal', 'Attr', 'DOMImplementation', 'DOMParser', 'DOMRect', 'DOMRectReadOnly',
  'HTMLCollection', 'Headers', 'IntersectionObserver', 'Intl', 'MutationObserver', 'NamedNodeMap', 'NodeFilter',
  'NodeIterator', 'NodeList', 'ProgressEvent', 'Range', 'Request', 'ResizeObserver', 'Response', 'TextDecoder',
  'TextEncoder', 'URL', 'URLSearchParams', 'XMLHttpRequest', 'fetch', 'getComputedStyle', 'matchMedia',
  'HTMLInputElement', 'HTMLVideoElement'
];
const kStrings = [
  '', 'a', 'x y', 'div', 'input', 'option', 'script', 'template', 'svg:g', 'type', 'value', 'checked', 'src', 'href',
  'click', 'load', 'abort', 'on', 'text/html', 'application/json', 'POST', 'PUT', 'beforeend', 'same-origin', 'no-cors',
  '#a, div > :not(span)', ':checked', ':root *', '[', '*', '{"a":[1]}', 'op(3)', 'color: red; top: 1px', '/path?q=1#h',
  'https://example.com/a', 'http://example.com:0/', 'https://other.example/b', 'https://u:p@example.com/', '//[::1]/',
  'https://127.0.0.1/', 'data:text/javascript,op(4)', 'name=value; Path=/', '<p>1<script>op(2)</'+'script><select><option>2',
  '<base href=//other.example/><svg><g/></svg>&amp;\0', '\ud83d\ude00\ud800', '\u00e9', 'x-test', 'a'.repeat(3000),
  'en-US', 'UTC', '(min-width: 1px)', 'GET', 'utf-8'
];
const kNumbers = [0, 1, 2, -1, 1.5, 10, 255, 70000, 2 ** 31, 2 ** 32, 2 ** 53, -0, NaN, Infinity];
const kOptions = [
  'method', 'headers', 'body', 'mode', 'credentials', 'signal', 'redirect', 'bubbles', 'cancelable', 'detail', 'once',
  'capture', 'childList', 'attributes', 'subtree', 'threshold', 'root', 'style', 'currency', 'timeZone', 'status',
  'fatal', 'ignoreBOM', 'acceptNode', 'handleEvent', 'then', 'length', 'dateStyle', 'type'
];
const ops = [];
let left = 400;  // operations, those of the callbacks included
let depth = 0;
const at = (array, index) => array[index % array.length];
// An object of 'pool' created by its first use: the APIs that an input does not use are not set up.
class Lazy { constructor(make) { this.make = make; } }
const lazy = make => new Lazy(make);
const objectAt = index => {
  const slot = index % pool.length;
  if (pool[slot] instanceof Lazy) pool[slot] = pool[slot].make();
  return pool[slot];
};
const pool = [
  window, document, document.body, document.documentElement, document.head, location, history, navigator, localStorage,
  sessionStorage, screen, performance, console, document.createTextNode('t'), document.createComment('c'),
  document.createDocumentFragment(), document.createElement('script'), document.firstChild, new Event('click'),
  window, window, lazy(() => new URL('https://example.com/a?b=c#d')), lazy(() => new URLSearchParams('a=b')),
  lazy(() => new Headers({ a: 'b' })), lazy(() => new Request('/r', { method: 'POST', body: 'b' })),
  lazy(() => new Response('{"a":1}')), lazy(() => new AbortController()), lazy(() => new XMLHttpRequest()),
  lazy(() => new TextDecoder()), lazy(() => new DOMParser().parseFromString('<p>1<p>2', 'text/html')),
  lazy(() => document.createRange()), lazy(() => document.createNodeIterator(document)),
  lazy(() => document.body.attributes), lazy(() => document.implementation), lazy(() => matchMedia('print')),
  lazy(() => getComputedStyle(document.body)), lazy(() => new IntersectionObserver(() => {})),
  lazy(() => new Intl.NumberFormat('en')),
  ...document.querySelectorAll('*'), ...document.querySelector('#a').childNodes
];
const callback = code => function (...args) {
  for (const arg of args) keep(arg);
  return op(code);
};
const keep = value => {
  if ((typeof value === 'object' && value !== null) || typeof value === 'function') {
    if (pool.length < 250) pool.push(value);
    if (typeof value.then === 'function' && value instanceof Promise) value.then(keep, keep);
  }
  return value;
};
const valueOf = code => {
  const index = code >> 3;
  switch (code & 7) {
    case 0: case 1: return objectAt(index);
    case 2: case 3: return at(kStrings, index);
    case 4: return at(kNumbers, index);
    case 5: return at([null, undefined, true, false, [], 1n, Symbol.iterator, new Uint8Array(4)], index);
    case 6: {
      const run = callback(index);
      return at([run, { toString: run, valueOf: run }, { toString: () => { op(index); return at(kStrings, index); } },
                 new Proxy([], { get: (target, name) => (op(index), target[name]) }), [valueOf(index)]], index);
    }
    default: {
      const options = {};
      for (let i = 0; i < 3; ++i) options[at(kOptions, index * (i + 1) + i)] = valueOf((index >> i) & ~7 | (index + i) % 6);
      return options;
    }
  }
};
const membersOf = object => {
  const names = object === window ? [...kLazyGlobals, ...kLazyGlobals, ...kLazyGlobals] : [];
  for (let target = object; target !== null && !kBuiltinPrototypes.has(target); target = getPrototypeOf(target)) {
    names.push(...ownKeys(target));
  }
  return names;
};
// Whether the member is a method, without calling the getters.
const isMethod = (object, name) => {
  for (let target = object; target !== null; target = getPrototypeOf(target)) {
    const descriptor = getOwnPropertyDescriptor(target, name);
    if (descriptor !== undefined) return descriptor.get !== undefined ? target === object : typeof descriptor.value === 'function' && !kBuiltins.has(descriptor.value);
  }
  return kLazyGlobals.includes(name);
};
globalThis.op = index => {
  if (left <= 0 || depth > 5) return undefined;
  --left;
  ++depth;
  try {
    const [action, objectIndex, memberIndex, ...codes] = at(ops, index);
    const object = objectAt(objectIndex);
    let names = membersOf(object);
    if (action > 7) names = names.filter(name => isMethod(object, name));
    if (names.length === 0) return undefined;
    const name = at(names, memberIndex);
    if (action === 1) return set(object, name, valueOf(codes[0]));
    if (action === 2) return deleteProperty(object, name);
    if (action === 3) {
      const run = callback(codes[0]);
      return defineProperty(object, name, codes[1] & 1 ? { get: run, set: run, configurable: true } : { value: valueOf(codes[1]) });
    }
    const member = get(object, name);
    if (action === 0 || typeof member !== 'function' || kBuiltins.has(member)) return keep(member);
    // Mostly as many arguments as the function requires, and 'new' for the interfaces.
    const count = action === 6 ? codes[2] % 4 : Math.max(member.length, codes[2] % 4);
    const args = Array.from({ length: Math.min(count, 8) }, (_, i) => valueOf(codes[i % 3] + 977 * (i / 3 | 0)));
    const isInterface = typeof name === 'string' && name >= 'A' && name < '[';
    if (isInterface !== (action === 4)) return keep(construct(member, args));
    return keep(apply(member, action === 5 ? valueOf(codes[2]) : object, args));
  } catch (error) {
    return undefined;
  } finally {
    --depth;
  }
};
)js";

// The document of 'ops', run by a parser-blocking script: what they queue (scripts, timers, requests, events,
// document.write()) runs in the page loop.
std::string PageHtml(const std::vector<Op>& ops) {
  std::string html(kHtml);
  html.append("<script>").append(kHarness);
  for (const Op& op : ops) {
    html.append("ops.push([");
    for (const unsigned value : {
             unsigned{op.action},
             unsigned{op.object},
             unsigned{op.member},
             unsigned{op.args[0]},
             unsigned{op.args[1]},
             unsigned{op.args[2]},
         }) {
      html.append(std::to_string(value)).append(1, ',');
    }
    html.append("]);");
  }
  html.append("for (let i = 0; i < ops.length; ++i) op(i);</script><p>last</p>");
  return html;
}

// The memory limits without exhaustion on purpose: only the documents that a script doubles reach it.
constexpr std::size_t kLargeMemory = std::size_t{32} << 20U;

// Runs the page of 'html' until nothing is left to run. The selector, that no element matches at first, is checked
// after each change of the document.
void RunPage(internal::Page& page) {
  static_cast<void>(page.run("#b :checked", LoadState::NetworkIdle, internal::DeadlineIn(std::chrono::seconds{5})));
}

// The lowest memory limit, to within 4 KiB, under which a page sets up and defines op().
std::size_t SetupMemory() {
  static const std::size_t setup = [] {
    const std::string html = PageHtml({});
    std::size_t tooLow = 0;
    std::size_t limit = kLargeMemory;
    while (limit - tooLow > 4096) {
      const std::size_t middle = tooLow + ((limit - tooLow) / 2);
      WebClientConfig config = fuzz::PageConfig();
      config.maxScriptMemory = middle;
      internal::WebSession session(config);
      fuzz::UseCompiledPrelude(session);
      try {
        internal::Page page(session, fuzz::kPageUrl, http::StatusCodeOK, html, "text/html", AddressSpace::Public);
        RunPage(page);
        (page.evaluate("op(0)", std::chrono::seconds{5}) ? limit : tooLow) = middle;
      } catch (const std::exception&) {
        tooLow = middle;
      }
    }
    return limit;
  }();
  return setup;
}

// The links of the nodes of the document agree in each direction.
void CheckTree(const internal::Page& page) {
  lxb_dom_node_t* pDocument = page.documentNode();
  ASSERT_EQ(pDocument->parent, nullptr);
  const auto checkChildren = [](const lxb_dom_node_t* pParent) {
    const lxb_dom_node_t* pPrevious = nullptr;
    for (const lxb_dom_node_t* pChild = pParent->first_child; pChild != nullptr; pChild = pChild->next) {
      ASSERT_EQ(pChild->parent, pParent);
      ASSERT_EQ(pChild->prev, pPrevious);
      pPrevious = pChild;
    }
    ASSERT_EQ(pParent->last_child, pPrevious);
  };
  checkChildren(pDocument);
  internal::WalkDescendants(pDocument, [&checkChildren](const lxb_dom_node_t* pNode) {
    checkChildren(pNode);
    return !::testing::Test::HasFatalFailure();
  });
}

// 'extraMemory' is the memory of the scripts beyond what the setup of the page takes, none for no exhaustion on
// purpose.
void AnyCallsAreSafe(const std::vector<Op>& ops, std::optional<uint32_t> extraMemory) {
  log::set_level(log::level::off);  // each request logs its failure
  gForbiddenHost.clear();

  WebClientConfig config = fuzz::PageConfig();
  config.allowedOrigins = {"https://example.com"};
  config.maxScriptMemory = extraMemory ? SetupMemory() + *extraMemory : kLargeMemory;
  config.maxIntervalRuns = 3;
  internal::WebSession session(config);
  fuzz::UseCompiledPrelude(session);

  try {
    internal::Page page(session, fuzz::kPageUrl, http::StatusCodeOK, PageHtml(ops), "text/html", AddressSpace::Public);
    RunPage(page);
    CheckTree(page);
    static_cast<void>(page.evaluate("for (let i = 0; i < ops.length; ++i) op(i); document.documentElement.outerHTML",
                                    std::chrono::seconds{2}));
    CheckTree(page);
  } catch (const std::runtime_error&) {
    EXPECT_TRUE(extraMemory);  // too low for the setup of a page with the bytecode of its scripts
  }
  EXPECT_EQ(gForbiddenHost, "");
}

// The script runs the operations: a harness that does not would find nothing.
TEST(WebBindingsFuzz, TheOperationsRun) {
  internal::WebSession session(fuzz::PageConfig());
  internal::Page page(session, fuzz::kPageUrl, http::StatusCodeOK, PageHtml({Op{}, Op{}, Op{}}), "text/html",
                      AddressSpace::Public);
  RunPage(page);
  EXPECT_EQ(page.evaluate("[left < 400, ops.length, pool.length > 50]", std::chrono::seconds{10}), "[true,3,true]");
  EXPECT_TRUE(page.uncaughtErrors().empty());
}

auto OpDomain() {
  return fuzztest::StructOf<Op>(
      // Calls mostly (see op()).
      fuzztest::InRange<uint8_t>(0, 12), fuzztest::Arbitrary<uint8_t>(), fuzztest::Arbitrary<uint16_t>(),
      fuzztest::ArrayOf<3>(fuzztest::Arbitrary<uint16_t>()));
}

FUZZ_TEST(WebBindingsFuzz, AnyCallsAreSafe)
    .WithDomains(fuzztest::VectorOf(OpDomain()).WithMinSize(1).WithMaxSize(40),
                 fuzztest::OptionalOf(fuzztest::InRange<uint32_t>(0, 1U << 19U)));

// The ways by which a page requests a URL.
enum class Request : uint8_t {
  Fetch,
  FetchWithPreflight,
  FetchNoCors,
  SyncXmlHttpRequest,
  XmlHttpRequest,
  Beacon,
  ParserScript,
  ParserModule,
  InsertedScript,
  InsertedModule,
  StaticImport,
  DynamicImport,
};

struct RequestedUrl {
  Request request;
  std::string url;
};

// The markup of a document requesting 'url' by 'request'.
std::string MarkupOf(Request request, std::string_view url) {
  // In an attribute, whose value is the URL once its character references are decoded.
  std::string attribute;
  for (const char ch : url) {
    attribute.append("&#").append(std::to_string(static_cast<unsigned char>(ch))).append(1, ';');
  }
  const std::string literal = fuzz::JsString(url);
  const auto script = [](const std::string& code) { return "<script>try { " + code + " } catch {}</script>"; };
  const auto inserted = [&](std::string_view type) {
    return script("const s = document.createElement('script'); s.type = '" + std::string(type) +
                  "'; s.src = " + literal + "; document.head.append(s);");
  };
  switch (request) {
    case Request::Fetch:
      return script("fetch(" + literal + ").catch(() => {});");
    case Request::FetchWithPreflight:
      return script("fetch(" + literal + ", { method: 'PUT', headers: { 'x-a': '1' } }).catch(() => {});");
    case Request::FetchNoCors:
      return script("fetch(" + literal + ", { mode: 'no-cors', credentials: 'include' }).catch(() => {});");
    case Request::SyncXmlHttpRequest:
      return script("const x = new XMLHttpRequest(); x.open('GET', " + literal + ", false); x.send();");
    case Request::XmlHttpRequest:
      return script("const x = new XMLHttpRequest(); x.open('POST', " + literal + "); x.send('b');");
    case Request::Beacon:
      return script("navigator.sendBeacon(" + literal + ", 'b');");
    case Request::ParserScript:
      return "<script src=\"" + attribute + "\"></script>";
    case Request::ParserModule:
      return "<script type=module src=\"" + attribute + "\"></script>";
    case Request::InsertedScript:
      return inserted("");
    case Request::InsertedModule:
      return inserted("module");
    case Request::StaticImport:
      return "<script type=module>import " + literal + ";</script>";
    default:
      return script("import(" + literal + ").catch(() => {});");
  }
}

// A page requests a URL exactly when its origin is allowed, and no other host is resolved.
void RequestsTheAllowedOrigins(const RequestedUrl& requested, const std::string& base) {
  log::set_level(log::level::off);
  gForbiddenHost.clear();
  gAllowedHostResolved = false;

  WebClientConfig config = fuzz::PageConfig();
  config.allowedOrigins = {"https://example.com"};
  internal::WebSession session(config);
  fuzz::UseCompiledPrelude(session);
  std::string html = "<!DOCTYPE html><base href=\"" + base + "\">" + MarkupOf(requested.request, requested.url);
  internal::Page page(session, fuzz::kPageUrl, http::StatusCodeOK, html, "text/html; charset=utf-8",
                      AddressSpace::Public);
  RunPage(page);
  EXPECT_EQ(gForbiddenHost, "") << html;

  // The specifier of an import is a URL, or a path that starts with '/', './' or '../'.
  internal::UrlResolver resolver;
  const bool import = requested.request == Request::StaticImport || requested.request == Request::DynamicImport;
  const bool relative =
      requested.url.starts_with('/') || requested.url.starts_with("./") || requested.url.starts_with("../");
  const std::string baseUrl(resolver.resolve(fuzz::kPageUrl, base));
  std::string url(import && !relative ? resolver.resolve({}, requested.url) : resolver.resolve(baseUrl, requested.url));
  url.resize(std::min(url.find('#'), url.size()));
  const bool allowed =
      internal::IsHttpUrl(url) && HttpRequest::IsValidUrl(url) && internal::OriginOf(url) == "https://example.com";
  const bool emptySource = requested.url.empty() && (requested.request >= Request::ParserScript) && !import;
  EXPECT_EQ(gAllowedHostResolved, allowed && !emptySource) << html << "\nURL: " << url;
}

FUZZ_TEST(WebBindingsFuzz, RequestsTheAllowedOrigins)
    .WithDomains(
        fuzztest::StructOf<RequestedUrl>(
            fuzztest::ReversibleMap([](uint8_t request) { return static_cast<Request>(request); },
                                    [](Request request) {
                                      return std::optional(std::tuple(static_cast<uint8_t>(request)));
                                    },
                                    fuzztest::InRange<uint8_t>(0, static_cast<uint8_t>(Request::DynamicImport))),
            fuzztest::PrintableAsciiString().WithMaxSize(40).WithDictionary(std::vector<std::string>{
                "https://",
                "http://",
                "HTTPS:",
                "//",
                "\\\\",
                "/",
                "../",
                "./",
                "@",
                ":",
                ":443",
                ":80",
                ":8443",
                "?",
                "#",
                "example.com",
                "Example.com",
                "%45xample.com",
                "www.example.com",
                "example.com.",
                "example.com.evil.org",
                "evil.org",
                "user",
                "127.0.0.1",
                "[::1]",
                "localhost",
                "data:,",
                " ",
                "\t",
            })),
        fuzztest::ElementOf<std::string>({"", "/dir/", "https://example.com/other/", "//evil.org/", "data:,x"}))
    .WithSeeds([] {
      std::vector<std::tuple<RequestedUrl, std::string>> seeds;
      for (uint8_t request = 0; request <= static_cast<uint8_t>(Request::DynamicImport); ++request) {
        for (const std::string_view url : {
                 "https://example.com/a",
                 "https://evil.org/a",
                 "/a",
                 "https://example.com@evil.org/",
                 "https://example.com.evil.org/",
                 "https://www.example.com/",
             }) {
          seeds.push_back({{static_cast<Request>(request), std::string(url)}, ""});
        }
        seeds.push_back({{static_cast<Request>(request), "/a"}, "//evil.org/"});
      }
      return seeds;
    });

}  // namespace
}  // namespace aeronet
