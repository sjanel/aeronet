// The page loop: the scripts of a document in the order of a browser, its events, microtasks and timers, between
// which the stop conditions of navigate() are checked.

#include "page.hpp"

#include <lexbor/dom/interfaces/node.h>
#include <lexbor/tag/const.h>
#include <quickjs.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/address-space.hpp"
#include "aeronet/cctype.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/client-connection.hpp"
#include "aeronet/html-document.hpp"
#include "aeronet/html-element.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/web-session.hpp"
#include "aeronet/log.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/small-vector.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/web-client-config.hpp"
#include "aeronet/web-client.hpp"
#include "aeronet/web-page.hpp"
#include "cors.hpp"
#include "html-encoding.hpp"
#include "html-node-access.hpp"
#include "html-node-ops.hpp"
#include "html-tree-walk.hpp"
#include "js-dom-bindings.hpp"
#include "js-dom.hpp"
#include "js-engine.hpp"
#include "js-module.hpp"
#include "js-network.hpp"
#include "js-prelude.hpp"
#include "js-window.hpp"
#include "memory-budget.hpp"
#include "rejection-tracker.hpp"
#include "request-queue.hpp"
#include "script-queue.hpp"
#include "timer-queue.hpp"
#include "uncaught-errors.hpp"
#include "web-url.hpp"

namespace aeronet::internal {

namespace {

std::string_view SkipWhitespace(std::string_view str) noexcept {
  return str.substr(
      std::min(str.size(), static_cast<std::size_t>(std::ranges::find_if_not(str, IsAsciiWhitespace) - str.begin())));
}

// Parses the content of a <meta http-equiv="refresh"> (HTML "shared declarative refresh steps"): "5",
// "0; url=/next", "3, URL='/x'". Returns false when it is not valid.
bool ParseRefresh(std::string_view content, int64_t& seconds, std::string_view& url) noexcept {
  content = SkipWhitespace(content);
  std::size_t pos = 0;
  seconds = 0;
  for (; pos < content.size() && content[pos] >= '0' && content[pos] <= '9'; ++pos) {
    seconds = std::min<int64_t>((seconds * 10) + (content[pos] - '0'), std::numeric_limits<int32_t>::max());
  }
  if (pos == 0 && !content.starts_with('.')) {
    return false;
  }
  while (pos < content.size() && ((content[pos] >= '0' && content[pos] <= '9') || content[pos] == '.')) {
    ++pos;  // the fraction is ignored
  }
  content = SkipWhitespace(content.substr(pos));
  if (content.starts_with(';') || content.starts_with(',')) {
    content = SkipWhitespace(content.substr(1));
  }
  if (content.size() >= 3 && CaseInsensitiveEqual(content.substr(0, 3), "url")) {
    const std::string_view afterUrl = SkipWhitespace(content.substr(3));
    if (afterUrl.starts_with('=')) {
      content = SkipWhitespace(afterUrl.substr(1));
    }
  }
  if (content.starts_with('"') || content.starts_with('\'')) {
    const char quote = content.front();
    content.remove_prefix(1);
    content = content.substr(0, content.find(quote));
  }
  url = content;
  return true;
}

// Throws in pCtx the SyntaxError of 'input', a URL that cannot be parsed.
void ThrowInvalidUrl(JSContext* pCtx, std::string_view input) noexcept {
  JS_ThrowDOMException(pCtx, "SyntaxError", "Invalid URL '%.*s'", static_cast<int>(input.size()), input.data());
}

// The size of the Accept and Referer headers of the request of a script, besides the value of its Referer.
constexpr std::size_t kScriptHeadersSize = 32;

// The credentials of the request of a script whose crossorigin attribute is 'crossOrigin' (HTML "CORS settings
// attribute"): those of a no-cors request without the attribute, "use-credentials" includes them too, any other value
// (anonymous) only for its own origin.
RequestCredentials ScriptCredentials(const HtmlElement& script) noexcept {
  if (!script.hasAttribute("crossorigin")) {
    return RequestCredentials::Include;
  }
  return CaseInsensitiveEqual(script.attribute("crossorigin"), "use-credentials") ? RequestCredentials::Include
                                                                                  : RequestCredentials::SameOrigin;
}

// The credentials of the graph of a module script, fetched in the cors mode: only for its own origin, unless its
// crossorigin attribute is "use-credentials".
RequestCredentials ModuleCredentials(const HtmlElement& script) noexcept {
  return CaseInsensitiveEqual(script.attribute("crossorigin"), "use-credentials") ? RequestCredentials::Include
                                                                                  : RequestCredentials::SameOrigin;
}

// The running script of 'scripts' (document.currentScript) for its lifetime, and the writer when parser-inserted, the
// previous ones restored after.
class RunningScript {
 public:
  RunningScript(ScriptQueue& scripts, lxb_dom_node_t* pScript, bool parserInserted) noexcept
      : _scripts(scripts), _pCurrent(scripts.current()), _pWriter(scripts.writer()) {
    scripts.setCurrent(pScript);
    if (parserInserted) {
      scripts.setWriter(pScript);
    }
  }

  RunningScript(const RunningScript&) = delete;
  RunningScript& operator=(const RunningScript&) = delete;
  RunningScript(RunningScript&&) = delete;
  RunningScript& operator=(RunningScript&&) = delete;

  ~RunningScript() {
    _scripts.setCurrent(_pCurrent);
    _scripts.setWriter(_pWriter);
  }

 private:
  ScriptQueue& _scripts;
  lxb_dom_node_t* _pCurrent;
  lxb_dom_node_t* _pWriter;
};

}  // namespace

std::string_view RequestUrl(UrlResolver& resolver, const HttpRequest& request, std::string_view fragment) {
  const std::string_view target = request.target();
  assert(!target.contains('#'));  // the HTTP client strips the fragments, of the redirects too
  if (target.starts_with('/')) {  // origin-form, "/" for an empty path
    return resolver.resolve({}, {request.scheme(), "://", request.hostHeaderValue(), target, fragment});
  }
  return resolver.resolve({}, {target, fragment});  // absolute-form, sent to a forward proxy
}

bool AllowsRedirect(const WebSession& session, const HttpRequest& req, std::string_view url) noexcept {
  if (session.config.allowedOrigins.empty()) {
    return true;
  }
  std::string_view host = SplitUrl(url).hostname;
  if (host.starts_with('[')) {
    host = host.substr(1, host.size() - 2U);
  }
  return CaseInsensitiveEqual(req.host(), host) && session.allows(url);
}

bool RedirectFilter::OnRedirect(void* pFilter, HttpRequest& req, const HttpResponse& /*redirect*/,
                                HttpRequest::RedirectOutcome /*outcome*/) {
  RedirectFilter& filter = *static_cast<RedirectFilter*>(pFilter);
  if (filter.session.config.allowedOrigins.empty()) {
    return true;
  }
  // Its own resolver: the URL of a script being fetched can view the buffer of the one of its page.
  UrlResolver resolver;
  const std::string_view url = RequestUrl(resolver, req, {});
  filter.refused = !AllowsRedirect(filter.session, req, url);
  if (filter.refused) {
    log::warn("Redirect to {} not followed: its origin is not in WebClientConfig::allowedOrigins", url);
  }
  return !filter.refused;
}

SteadyClock::time_point DeadlineIn(std::chrono::milliseconds timeout) noexcept {
  const SteadyClock::time_point now = SteadyClock::now();
  if (timeout <= std::chrono::milliseconds::zero()) {
    return now;
  }
  return DeadlineAfter(now, timeout);
}

bool SelectorWatch::matches(lxb_dom_node_t* pDocumentNode, const CheckedControls& checkedControls) const {
  bool found = false;
  const auto setFound = [](HtmlElement /*element*/, void* pFound) {
    *static_cast<bool*>(pFound) = true;
    return false;
  };
  [[maybe_unused]] const bool valid = VisitMatches(pDocumentNode, _selector, checkedControls, setFound, &found);
  assert(valid);
  return found;
}

bool SelectorWatch::changedAndMatches(lxb_dom_node_t* pDocumentNode, const CheckedControls& checkedControls) {
  if (_selector.empty() || _version == _checkedVersion) {
    return false;
  }
  _checkedVersion = _version;
  return matches(pDocumentNode, checkedControls);
}

Page::Page(WebSession& session, std::string_view url, http::StatusCode status, std::string_view html,
           std::string_view contentType, AddressSpace addressSpace)
    : _session(session),
      _document(HtmlNodeAccess::ParseWithScripting(html, contentType)),
      _url(url),
      _memory(session.config.maxScriptMemory),
      _pDocumentNode(HtmlNodeAccess::Node(_document)),
      _status(status),
      _addressSpace(addressSpace),
      _engine(JsLimits{session.config.maxScriptMemory, session.config.maxScriptStackSize}),
      _timers(_engine.context(), _memory, session.config.maxTimerDelay.count(), session.config.maxIntervalRuns) {
  std::ranges::fill(_lazyParts, JS_UNDEFINED);
  if (_document.encoding().starts_with("UTF-16")) {
    _base.documentChanged();  // its tags do not show in its bytes
  } else {
    _base.parsingHtml(html);
  }
  JS_SetContextOpaque(context(), this);
  JS_SetHostPromiseRejectionTracker(_engine.runtime(), &TrackRejection, this);
  if (ModulesEnabled()) {
    InstallModuleLoader(*this);
  }
  installBindings();
}

Page::~Page() = default;

void Page::elementCreated(lxb_dom_node_t* pElement) {
  _base.elementCreated(pElement);
  _scripts.elementCreated(pElement);
}

void Page::setUrl(std::string_view url) {
  // A <base href> set before is resolved against the former URL: 'url' was resolved against its URL.
  assert(!_base.changed());
  _url.assign(url);
}

void Page::installBindings() {
  // The setup runs the code of aeronet only: no deadline.
  _engine.enter(SteadyClock::time_point::max());
  if (!tryInstallBindings()) {
    // Only on memory or stack exhaustion: the limit is too low for the page setup.
    throw std::runtime_error("Cannot set up the JavaScript runtime of a page: " + _engine.takeException());
  }
}

bool Page::tryInstallBindings() {
  JSContext* pCtx = context();
  {
    // Before any script of the page can replace Symbol: the HTML element interfaces use it later.
    const JsValue global(pCtx, JS_GetGlobalObject(pCtx));
    const JsValue symbol(pCtx, JS_GetPropertyStr(pCtx, global.get(), "Symbol"));
    const JsValue hasInstance(pCtx, JS_GetPropertyStr(pCtx, symbol.get(), "hasInstance"));
    _hasInstanceAtom = JS_IsException(hasInstance.get()) ? JS_ATOM_NULL : JS_ValueToAtom(pCtx, hasInstance.get());
  }
  if (_hasInstanceAtom == JS_ATOM_NULL || !InstallDom(*this)) {
    return false;
  }
  _natives = JsValue(pCtx, InstallWindow(*this));
  if (JS_IsException(_natives.get()) || !InstallNetwork(pCtx, _natives.get())) {
    return false;
  }
  const WebClientConfig& config = session().config;
  const JsValue prelude(pCtx, PreludeFunction(pCtx, PreludeSource(), "aeronet:prelude", session().preludeBytecode,
                                              JsLimits{config.maxScriptMemory, config.maxScriptStackSize}));
  if (JS_IsException(prelude.get())) {
    return false;
  }
  JSValueConst argument = _natives.get();
  const JsValue internals(pCtx, JS_Call(pCtx, prelude.get(), JS_UNDEFINED, 1, &argument));
  if (JS_IsException(internals.get())) {
    return false;
  }
  _dispatch = JsValue(pCtx, JS_GetPropertyStr(pCtx, internals.get(), "dispatch"));
  if (JS_IsException(_dispatch.get())) {
    return false;
  }
  _shared = JsValue(pCtx, JS_GetPropertyStr(pCtx, internals.get(), "shared"));
  return !JS_IsException(_shared.get());
}

JSValue Page::lazyMember(LazyPrelude part, const char* name) {
  const JSValue globals = lazyPart(part);
  return JS_IsException(globals) ? JS_EXCEPTION : JS_GetPropertyStr(context(), globals, name);
}

JSValueConst Page::lazyPart(LazyPrelude part) {
  const auto index = static_cast<std::size_t>(part);
  if (!JS_IsUndefined(_lazyParts[index])) {
    return _lazyParts[index];
  }
  JSContext* pCtx = context();
  const WebClientConfig& config = session().config;
  const JsValue function(
      pCtx, PreludeFunction(pCtx, LazyPreludeSource(part), LazyPreludeName(part), session().lazyPreludeBytecode[index],
                            JsLimits{config.maxScriptMemory, config.maxScriptStackSize}));
  if (JS_IsException(function.get())) {
    return JS_EXCEPTION;
  }
  JSValueConst args[]{_natives.get(), _shared.get()};
  const JsValue globals(pCtx, JS_Call(pCtx, function.get(), JS_UNDEFINED, 2, args));
  if (JS_IsException(globals.get())) {
    return JS_EXCEPTION;
  }
  keep(globals.get());
  _lazyParts[index] = globals.get();
  return _lazyParts[index];
}

void Page::reportError(std::string_view text) {
  log::debug("[js {}] uncaught error: {}", url(), text.substr(0, UncaughtErrors::kMaxSize));
  _errors.add(text);
}

void Page::reportPendingException(const char* context) {
  const std::string error = _engine.takeException();
  // The deadline stops the scripts with an uncatchable error: the page reports it as its stop reason.
  if (!_engine.interrupted()) {
    reportError(error);
  } else {
    log::debug("[js {}] {} stopped by the deadline", url(), context);
  }
}

bool Page::documentWrite(std::string_view html, bool newLine) {
  if (_scripts.writer() == nullptr) {
    log::debug("[js {}] document.write() outside of a script of the parser ignored", url());
    return true;
  }
  const std::size_t size = html.size() + static_cast<std::size_t>(newLine);
  // Counted as the nodes it can become, until it is parsed.
  const std::size_t memory = size * kHtmlMemoryPerByte;
  if (!_memory.canHold(memory)) {
    return false;
  }
  RawChars& written = _scripts.written();
  written.ensureAvailableCapacityExponential(size);
  written.unchecked_append(html);
  if (newLine) {
    written.unchecked_push_back('\n');
  }
  _memory.charge(memory);
  return true;
}

bool Page::navigateTo(std::initializer_list<std::string_view> inputParts) {
  const std::string_view url = _urlResolver.resolve(baseUrl(), inputParts);
  return startNavigation(url, _urlResolver.concatenatedInput());
}

bool Page::startNavigation(std::string_view url, std::string_view input) {
  if (url.empty()) {
    ThrowInvalidUrl(context(), input);
    return false;
  }

  if (!IsHttpUrl(url)) {
    log::debug("[js {}] navigation to {} ignored: not an http or https URL", this->url(), url);
  } else if (url.contains('#') && WithoutFragment(url) == WithoutFragment(this->url())) {
    // A navigation to a fragment of the document only changes the URL (HTML "navigate to a fragment").
    setUrl(url);
  } else {
    _pendingNavigation.assign(url);
  }

  return true;
}

bool Page::replaceUrl(std::string_view input) {
  const std::string_view url = resolveUrl(input);
  if (url.empty()) {
    ThrowInvalidUrl(context(), input);
    return false;
  }

  if (!_url.isSameOrigin(url)) {
    JS_ThrowDOMException(context(), "SecurityError", "The URL '%.*s' is not of the origin of the document",
                         static_cast<int>(url.size()), url.data());
    return false;
  }

  setUrl(url);
  return true;
}

bool Page::runNextTimer() {
  JSContext* pCtx = context();
  TimerTask task(pCtx);

  if (!_timers.takeNext(task)) {
    return false;
  }

  JsValue result;
  if (JS_IsString(task.callback)) {
    const JsString code(pCtx, task.callback);
    result = code.failed() ? JsValue(pCtx, JS_EXCEPTION) : _engine.eval(code.view(), newScriptName());
  } else {
    const JsValue global(pCtx, JS_GetGlobalObject(pCtx));
    result =
        JsValue(pCtx, JS_Call(pCtx, task.callback, global.get(), static_cast<int>(task.args.size()), task.args.data()));
  }

  if (JS_IsException(result.get())) {
    reportPendingException("timer");
  }

  // The nesting level stays until the microtasks of the task have run (see endTask()): a timer set by them is nested.
  return true;
}

void Page::dispatchEvent(lxb_dom_node_t* pNode, const char* type, bool bubbles) {
  JSContext* pCtx = context();

  const JsValue target(pCtx, pNode == nullptr ? JS_GetGlobalObject(pCtx) : wrap(pNode));
  const JsValue typeValue(pCtx, JS_NewString(pCtx, type));

  if (!JS_IsException(target.get()) && !JS_IsException(typeValue.get())) {
    JSValueConst args[]{target.get(), typeValue.get(), JS_NewBool(pCtx, bubbles), JS_FALSE};
    const JsValue result(pCtx, JS_Call(pCtx, _dispatch.get(), JS_UNDEFINED, 4, args));
    if (!JS_IsException(result.get())) {
      return;
    }
  }

  reportPendingException(type);
}

void Page::TrackRejection([[maybe_unused]] JSContext* pCtx, JSValueConst promise, JSValueConst reason, bool isHandled,
                          void* pPage) noexcept {
  static_cast<Page*>(pPage)->_rejections.track(promise, reason, isHandled);
}

void Page::runMicrotasks() {
  _engine.runMicrotasks([this](std::string_view error) { reportError(error); });
  _rejections.flush([](void* pPage, std::string_view text) { static_cast<Page*>(pPage)->reportError(text); }, this);
}

Page::TaskEnd Page::endTask() {
  runMicrotasks();
  _timers.resetNesting();
  if (_engine.expired()) {
    _stopReason = StopReason::TimedOut;
    return TaskEnd::Stop;
  }
  if (!_pendingNavigation.empty()) {
    return TaskEnd::Navigate;
  }
  if (_selector.changedAndMatches(_pDocumentNode, _formControls.checkedControls())) {
    _stopReason = StopReason::SelectorMatched;
    return TaskEnd::Stop;
  }
  return TaskEnd::Continue;
}

Page::TaskEnd Page::finishTask() {
  const TaskEnd end = endTask();
  return end == TaskEnd::Continue ? runDueTasks() : end;
}

// The clock does not advance while the document loads, and a request takes no time on it: a 0 ms timer runs before the
// response of a request made before it, as it would with any network.
Page::TaskEnd Page::runDueTasks() {
  for (;;) {
    if (!_timers.empty() && _timers.nextDue() <= _timers.clock()) {
      if (!runNextTimer()) {
        continue;
      }
    } else if (const ScriptQueue::InsertedScript inserted = _scripts.nextInserted(); inserted.pScript != nullptr) {
      runInsertedScript(inserted);
    } else if (!_requests.empty()) {
      if (!RunNextRequest(*this)) {
        reportPendingException("request");
      }
    } else {
      return TaskEnd::Continue;
    }
    if (const TaskEnd end = endTask(); end != TaskEnd::Continue) {
      return end;
    }
  }
}

void Page::setCode(std::string_view code) {
  if (code.data() != _code.data()) {
    _code.clear();
    _code.reserve(code.size() + 1U);
    _code.unchecked_append(code);
  }
  assert(code.size() == _code.size());
  _code.push_back('\0');
  _code.setSize(_code.size() - 1U);
}

std::string_view Page::setCodeFilename(std::string_view filename) {
  const auto codeSize = _code.size();

  _code.ensureAvailableCapacity(1U + filename.size() + 1U);
  _code.unchecked_push_back('\0');
  _code.unchecked_append(filename);
  _code.unchecked_push_back('\0');
  _code.setSize(codeSize);

  return {_code.data() + codeSize + 1U, filename.size()};
}

bool Page::fetchScript(std::string_view url, std::string_view charset, RequestCredentials credentials) {
  // A valid URL that the HTTP client cannot request: not http or https, with user info, port 0, a too long target...
  if (!HttpRequest::IsValidUrl(url)) {
    log::debug("[js {}] script {} not fetched: the HTTP client does not support its URL", this->url(), url);
    return false;
  }
  if (!session().allows(url)) {
    log::debug("[js {}] script {} not fetched: its origin is not in WebClientConfig::allowedOrigins", this->url(), url);
    return false;
  }
  HttpClient& http = session().http;
  const std::string_view referrer = ReferrerOf(this->url(), origin(), url);
  // With room for its headers: no reallocation.
  HttpRequest request =
      http.makeRequest(referrer.size() + kScriptHeadersSize, http::Method::GET, url).header(http::Accept, "*/*");
  if (!referrer.empty()) {
    request.headerAddLine("referer", referrer);
  }
  // A subresource of the document: the SameSite cookies are those of its site.
  RedirectFilter filter{session()};
  const PageRequestContext context{
      .documentUrl = this->url(),
      .onRedirect = &RedirectFilter::OnRedirect,
      .pRedirectData = &filter,
      .credentials = credentials,
      .addressSpace = _addressSpace,
      .allowLessPublicRedirects = session().config.allowLessPublicRedirects,
  };
  const HttpClientResult result = http.requestUpdating(request, context);
  if (!result) {
    log::debug("[js {}] script {} not fetched: {}", this->url(), url, ErrcToStr(result.error()));
    return false;
  }
  if (result->status() < 200 || result->status() >= 300) {
    log::debug("[js {}] script {} not run: status {}", this->url(), url, result->status());
    return false;
  }
  // Decoded as browsers decode classic scripts: QuickJS-ng only reads UTF-8.
  setCode(DecodeScript(result->bodyInMemory(), result->headerValueOrEmpty(http::ContentType), charset,
                       _document.encoding(), _code));
  return true;
}

bool Page::connected(const lxb_dom_node_t* pNode) const noexcept { return RootNodeOf(pNode) == _pDocumentNode; }

void Page::nodeCloned(const lxb_dom_node_t* pSource, lxb_dom_node_t* pCopy) {
  _scripts.cloned(pSource, pCopy);
  // Not the options: their copies follow their attributes.
  if (IsHtmlTag<LXB_TAG_INPUT, LXB_TAG_TEXTAREA>(pSource)) {
    _formControls.cloned(pSource, pCopy);
  }
}

bool Page::startInsertedScripts(lxb_dom_node_t* pFirst, lxb_dom_node_t* pEnd) {
  lxb_dom_node_t* pParent = pFirst->parent;
  if (!connected(pParent)) {
    return true;
  }
  // Collected first: a script that runs can change the tree. Each one is checked again when its turn comes.
  static constexpr std::size_t kInlineScripts = 4;
  SmallVector<lxb_dom_node_t*, kInlineScripts> scripts;
  const auto visit = [this, &scripts](lxb_dom_node_t* pNode) {
    if (_scripts.isCreated(pNode)) {
      scripts.push_back(pNode);
    }
    return true;
  };
  WalkSubtrees(pFirst, pEnd, visit);

  visit(pParent);  // a node inserted into a script that was empty

  // Each startScript() takes the time of the depth of its script: stopped by the deadline.
  return std::ranges::all_of(
      scripts, [this](lxb_dom_node_t* pScript) { return _engine.checkDeadline() && startScript(pScript); });
}

bool Page::startScript(lxb_dom_node_t* pScript) {
  // An earlier script of the same insertion can have removed it.
  if (!connected(pScript)) {
    return true;
  }
  const ScriptQueue::Start start = _scripts.start(pScript, url());
  const HtmlElement script = HtmlNodeAccess::Element(pScript);
  switch (start) {
    case ScriptQueue::Start::Inline:
      // It runs inside the native function that inserted it.
      setCode(script.textContent(_htmlBuffer));
      return !admitCode("inline") || runCode(pScript, newScriptName(), false, true);
    // What their preparation reads: a later change of their attributes or text does not change what runs.
    case ScriptQueue::Start::External:
      return queueInsertedScript({
          .url = scriptUrl(script),
          .text = script.attribute("charset"),
          .pScript = pScript,
          .credentials = ScriptCredentials(script),
          .kind = ScriptQueue::Inserted::Classic,
      });
    case ScriptQueue::Start::Module:
      return queueInsertedScript({
          .url = script.hasAttribute("src") ? scriptUrl(script) : std::string_view(newScriptName()),
          .text = script.hasAttribute("src") ? std::string_view{} : script.textContent(_htmlBuffer),
          .pScript = pScript,
          .credentials = ModuleCredentials(script),
          .kind =
              script.hasAttribute("src") ? ScriptQueue::Inserted::ExternalModule : ScriptQueue::Inserted::InlineModule,
      });
    case ScriptQueue::Start::No:
      break;
  }
  return true;
}

bool Page::queueInsertedScript(const ScriptQueue::InsertedScript& script) {
  // Its copy waits for the end of the task: counted, as the task can insert any number of scripts.
  const std::size_t memory = script.url.size() + script.text.size();
  if (!_memory.canHold(memory)) {
    JS_ThrowOutOfMemory(context());
    return false;
  }
  _scripts.queueInserted(script);
  _memory.charge(memory);
  return true;
}

std::string_view Page::scriptUrl(const HtmlElement& script) {
  const std::string_view src = script.attribute("src");
  return src.empty() ? std::string_view{} : resolveUrl(src);
}

void Page::runParserScript(const ScriptQueue::ParserScript& parserScript) {
  lxb_dom_node_t* pScript = parserScript.pScript;
  const HtmlElement script = HtmlNodeAccess::Element(pScript);
  if (parserScript.module) {
    if (script.hasAttribute("src")) {
      runExternalModule(pScript, scriptUrl(script), ModuleCredentials(script));
    } else {
      setCode(script.textContent(_htmlBuffer));
      runInlineModule(pScript, newScriptName(), ModuleCredentials(script));
    }
    return;
  }
  if (script.hasAttribute("src")) {
    runExternalScript(pScript, scriptUrl(script), script.attribute("charset"), ScriptCredentials(script), true);
    return;
  }
  setCode(script.textContent(_htmlBuffer));
  if (admitCode("inline")) {
    static_cast<void>(runCode(pScript, newScriptName(), true, false));
    flushDocumentWrite(pScript);
  }
}

void Page::runInsertedScript(const ScriptQueue::InsertedScript& script) {
  _memory.release(script.url.size() + script.text.size());
  if (script.kind == ScriptQueue::Inserted::InlineModule) {
    setCode(script.text);
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
    runInlineModule(script.pScript, setCodeFilename(script.url).data(), script.credentials);
    return;
  }
  // Checked before it counts, as the requests refused before they are sent do not.
  if (!session().allows(script.url)) {
    log::debug("[js {}] inserted script {} not fetched: its origin is not in WebClientConfig::allowedOrigins", url(),
               script.url);
    dispatchEvent(script.pScript, "error", false);
    return;
  }
  if (!_requests.admit(session().config.maxRequests)) {
    log::debug("[js {}] inserted script not fetched: the document made WebClientConfig::maxRequests requests", url());
    dispatchEvent(script.pScript, "error", false);
    return;
  }
  if (script.kind == ScriptQueue::Inserted::ExternalModule) {
    runExternalModule(script.pScript, script.url, script.credentials);
  } else {
    runExternalScript(script.pScript, script.url, script.text, script.credentials, false);
  }
}

void Page::runExternalModule(lxb_dom_node_t* pScript, std::string_view url, RequestCredentials credentials) {
  if (url.empty()) {
    dispatchEvent(pScript, "error", false);
    return;
  }
  // No document.currentScript in a module, and no document.write() after the parsing.
  const RunningScript running(_scripts, nullptr, false);
  const ModuleRun run = RunExternalModule(*this, url, credentials);
  dispatchEvent(pScript, run == ModuleRun::FetchFailed ? "error" : "load", false);
}

void Page::runInlineModule(lxb_dom_node_t* pScript, const char* name, RequestCredentials credentials) {
  if (!admitCode("inline module")) {
    return;
  }
  const RunningScript running(_scripts, nullptr, false);
  if (RunInlineModule(*this, name, std::string_view(_code), credentials) == ModuleRun::FetchFailed) {
    dispatchEvent(pScript, "error", false);
  }
}

void Page::runExternalScript(lxb_dom_node_t* pScript, std::string_view url, std::string_view charset,
                             RequestCredentials credentials, bool parserInserted) {
  if (url.empty() || !fetchScript(url, charset, credentials)) {
    dispatchEvent(pScript, "error", false);
    return;
  }

  // Null-terminated, after the code in _code: 'url' can be in the buffer of the URL resolver, which the script uses.
  const std::string_view filename = setCodeFilename(url);
  if (!admitCode(filename)) {
    return;
  }

  // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
  static_cast<void>(runCode(pScript, filename.data(), parserInserted, false));
  if (parserInserted) {
    flushDocumentWrite(pScript);
  }
  dispatchEvent(pScript, "load", false);
}

bool Page::admitCode(std::string_view name) {
  if (_scripts.admit(_code.size(), session().config.maxScriptBytes)) {
    return true;
  }
  reportError(std::string("aeronet: script ")
                  .append(name)
                  .append(" not run: the scripts of the document exceed WebClientConfig::maxScriptBytes"));
  return false;
}

bool Page::runCode(lxb_dom_node_t* pScript, const char* filename, bool parserInserted, bool nested) {
  // A nested script runs inside the one that inserted it: the running scripts are restored after it.
  const RunningScript running(_scripts, pScript, parserInserted);
  const JsValue result = evalScript(std::string_view(_code), filename);
  if (!JS_IsException(result.get())) {
    return true;
  }
  if (nested) {
    JSContext* pCtx = context();
    const JSValue error = JS_GetException(pCtx);
    const bool uncatchable = JS_IsUncatchableError(error);
    JS_Throw(pCtx, error);
    if (uncatchable) {
      // Taken, the error of the deadline would let the script that inserted this one run on past it.
      return false;
    }
  }
  reportPendingException("script");
  return true;
}

JsValue Page::evalScript(std::string_view code, const char* filename) {
  if (!session().scripts.caches(code.size())) {
    return _engine.eval(code, filename);
  }
  JsValue compiled = compileScript(code, filename, false);
  if (JS_IsException(compiled.get())) {
    return compiled;
  }
  return {context(), JS_EvalFunction(context(), compiled.release())};
}

JsValue Page::compileScript(std::string_view code, const char* filename, bool module) const {
  JSContext* pCtx = context();
  // The JS_EVAL_* flags are distinct bits of signed int macros: added rather than or-ed (bugprone-signed-bitwise).
  const int flags = (module ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL) + JS_EVAL_FLAG_COMPILE_ONLY;
  ScriptCache& cache = session().scripts;
  if (!cache.caches(code.size())) {
    return {pCtx, JS_Eval(pCtx, code.data(), code.size(), filename, flags)};
  }

  // Its hash first: the code of a module is in a buffer that its imports reuse (see ModuleMap::code()).
  const ScriptCache::Script script(filename, code, module);
  if (const std::span<const std::byte> bytecode = cache.find(script); !bytecode.empty()) {
    // The read of a module resolves its imports, which can store their bytecode: its entry stays until the read ends.
    const ScriptCache::Reading reading(cache);
    return {pCtx, JS_ReadObject(pCtx, reinterpret_cast<const uint8_t*>(bytecode.data()), bytecode.size(),
                                JS_READ_OBJ_BYTECODE)};
  }

  JsValue compiled(pCtx, JS_Eval(pCtx, code.data(), code.size(), filename, flags));
  if (JS_IsException(compiled.get())) {
    return compiled;
  }

  std::size_t size = 0;
  const std::unique_ptr<uint8_t, JsFreeDeleter> pBytecode(
      JS_WriteObject(pCtx, &size, compiled.get(), JS_WRITE_OBJ_BYTECODE), JsFreeDeleter{pCtx});
  if (pBytecode) {
    cache.store(script, std::span<const std::byte>(reinterpret_cast<const std::byte*>(pBytecode.get()), size));
  } else {
    // Out of memory of the JavaScript heap: the script still runs, its bytecode not cached.
    JS_FreeValue(pCtx, JS_GetException(pCtx));
  }
  return compiled;
}

void Page::flushDocumentWrite(lxb_dom_node_t* pScript) {
  RawChars& written = _scripts.written();
  if (written.empty()) {
    return;
  }

  _memory.release(written.size() * kHtmlMemoryPerByte);

  // Parsed as a fragment in the context of the parent of the script, inserted after it, before point.pReference.
  const InsertionPoint point = AdjacentInsertionPoint(pScript, HtmlInsertPosition::AfterEnd);
  if (!CanInsertAdjacent(point)) {
    written.clear();
    log::debug("[js {}] document.write() output dropped: its script is not in an element", url());
    return;
  }

  // A failed allocation ends the navigation, and the page with its output: it is only cleared on the other paths.
  parsingHtml(written);
  HtmlNodeAccess::Element(pScript).insertAdjacentHtml(HtmlInsertPosition::AfterEnd, written);

  written.clear();

  _memory.charge(NodesMemory(pScript->next, point.pReference));
  touchDom();
  if (_memory.exceeded()) {
    reportError("aeronet: the output of document.write() exceeds WebClientConfig::maxScriptMemory");
    return;
  }
  _scripts.collect(pScript->next, point.pReference, url());
}

Page::Refresh Page::findRefresh() {
  Refresh refresh{{}, -1};

  WalkDescendants(_pDocumentNode, [&](lxb_dom_node_t* pNode) {
    if (pNode->type != LXB_DOM_NODE_TYPE_ELEMENT || pNode->local_name != LXB_TAG_META) {
      return true;
    }
    const HtmlElement meta = HtmlNodeAccess::Element(pNode);
    int64_t seconds = 0;
    std::string_view target;
    if (!CaseInsensitiveEqual(meta.attribute("http-equiv"), "refresh") ||
        !ParseRefresh(meta.attribute("content"), seconds, target)) {
      return true;
    }
    // Without URL, the document itself (HTML "shared declarative refresh steps"), not its base URL.
    refresh.url.assign(target.empty() ? url() : resolveUrl(target));
    refresh.delay = seconds * 1000;
    return false;  // the first one only
  });

  // A refresh of the page itself (auto-refreshing pages) is not followed: the page would load again and again.
  if (refresh.delay >= 0 && (!IsHttpUrl(refresh.url) || std::string_view(refresh.url) == url())) {
    refresh.delay = -1;
  }
  return refresh;
}

Page::TaskEnd Page::runScripts(ScriptQueue::Kind kind) {
  for (ScriptQueue::ParserScript script = _scripts.next(kind); script.pScript != nullptr;
       script = _scripts.next(kind)) {
    runParserScript(script);
    if (const TaskEnd end = finishTask(); end != TaskEnd::Continue) {
      return end;
    }
  }
  return TaskEnd::Continue;
}

Page::TaskEnd Page::changeReadyState(ReadyState readyState) {
  _readyState = readyState;
  dispatchEvent(_pDocumentNode, "readystatechange", false);
  return finishTask();
}

Page::TaskEnd Page::drainTimers(int64_t refreshDelay) {
  while (!_timers.empty() && (refreshDelay < 0 || _timers.nextDue() < refreshDelay)) {
    if (!runNextTimer()) {
      continue;
    }
    if (const TaskEnd end = finishTask(); end != TaskEnd::Continue) {
      return end;
    }
  }
  return TaskEnd::Continue;
}

Page::Outcome Page::run(std::string_view selector, LoadState until, SteadyClock::time_point deadline) {
  _engine.enter(deadline);
  _selector.watch(selector);
  // Data served in the HTML costs no script run.
  if (!selector.empty() && _selector.matches(_pDocumentNode, _formControls.checkedControls())) {
    _stopReason = StopReason::SelectorMatched;
    return outcome(TaskEnd::Stop);
  }

  _scripts.collect(_pDocumentNode->first_child, nullptr, url());

  TaskEnd end = runScripts(ScriptQueue::Kind::Blocking);
  if (end == TaskEnd::Continue) {
    end = changeReadyState(ReadyState::Interactive);
  }
  if (end == TaskEnd::Continue) {
    end = runScripts(ScriptQueue::Kind::Defer);
  }
  if (end == TaskEnd::Continue) {
    dispatchEvent(_pDocumentNode, "DOMContentLoaded", true);
    end = finishTask();
  }
  if (end != TaskEnd::Continue || until == LoadState::DomContentLoaded) {
    return outcome(end);
  }

  end = runScripts(ScriptQueue::Kind::Async);
  if (end == TaskEnd::Continue) {
    end = changeReadyState(ReadyState::Complete);
  }
  if (end == TaskEnd::Continue) {
    dispatchEvent(nullptr, "load", false);
    end = finishTask();
  }
  if (end != TaskEnd::Continue) {
    return outcome(end);
  }

  Refresh refresh = findRefresh();
  if (refresh.delay == 0) {
    _pendingNavigation = std::move(refresh.url);
    return outcome(TaskEnd::Navigate);
  }
  if (until == LoadState::Load) {
    return outcome(TaskEnd::Stop);
  }

  end = drainTimers(refresh.delay);
  if (end == TaskEnd::Continue && refresh.delay > 0 && refresh.delay <= session().config.maxTimerDelay.count()) {
    _pendingNavigation = std::move(refresh.url);
    return outcome(TaskEnd::Navigate);
  }
  return outcome(end);
}

std::expected<std::string, std::string> Page::evaluate(std::string_view script, std::chrono::milliseconds timeout) {
  _engine.enter(DeadlineIn(timeout));
  _base.documentChanged();  // the C++ code had access to it since the last script

  JSContext* pCtx = context();

  setCode(script);

  std::expected<std::string, std::string> ret;
  // The JSON of the completion value of the script into 'ret'. Returns false, the exception pending, if it throws.
  const auto run = [this, pCtx, &ret] {
    const JsValue result(_engine.eval(std::string_view(_code), "aeronet:evaluate"));
    if (JS_IsException(result.get())) {
      return false;
    }
    const JsValue json(pCtx, JS_JSONStringify(pCtx, result.get(), JS_UNDEFINED, JS_UNDEFINED));
    if (JS_IsException(json.get())) {
      return false;
    }
    if (!JS_IsUndefined(json.get())) {
      const JsString text(pCtx, json.get());
      if (text.failed()) {
        return false;
      }
      ret.value() = text.view();
    }
    return true;
  };

  if (!run()) {
    std::string error = _engine.takeException();
    ret = std::unexpected(_engine.interrupted()
                              ? "The script ran longer than its timeout of " + std::to_string(timeout.count()) + " ms"
                              : std::move(error));
  }

  runMicrotasks();

  if (!_pendingNavigation.empty()) {
    log::debug("[js {}] navigation to {} started by evaluate() ignored", url(), std::string_view(_pendingNavigation));
    _pendingNavigation.clear();
  }
  return ret;
}

}  // namespace aeronet::internal
