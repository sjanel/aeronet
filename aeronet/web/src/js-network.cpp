// The requests of the scripts (fetch(), XMLHttpRequest, navigator.sendBeacon()), sent by the broker of the page, and
// the text and URL helpers of the prelude.

#include "js-network.hpp"

#include <quickjs.h>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "aeronet/http-client.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/web-client-config.hpp"
#include "cors.hpp"
#include "html-encoding.hpp"
#include "js-engine.hpp"
#include "page-broker.hpp"
#include "page-request.hpp"
#include "page.hpp"
#include "request-queue.hpp"
#include "web-url.hpp"

namespace aeronet::internal {

namespace {

// The arguments of request() and requestSync(), in this order (see the prelude): the method (normalized), the URL (to
// resolve), the header lines ("name:value\n", lower-case names sorted, values combined, Content-Type included), the
// body (null, a string or a Uint8Array), the mode and the credentials (RequestMode, RequestCredentials), and for
// request(), the callback of the response.
enum RequestArgument : uint8_t { kMethod, kUrl, kHeaders, kBody, kMode, kCredentials, kCallback };

constexpr int kRequestArgCount = kCallback;

// An ArrayBuffer of a copy of 'bytes', JS_EXCEPTION on memory exhaustion.
JSValue NewArrayBuffer(JSContext* pCtx, std::string_view bytes) noexcept {
  static constexpr uint8_t kNoByte = 0;
  return JS_NewArrayBufferCopy(pCtx, bytes.empty() ? &kNoByte : reinterpret_cast<const uint8_t*>(bytes.data()),
                               bytes.size());
}

// The prelude gives the arguments of the natives, but it reads them from objects that page scripts can replace: the
// getters of Request.prototype, Array.prototype.join(), the global Uint8Array... The natives check what they cannot
// convert, and convert all their arguments before they keep anything from the page: a conversion can run a script
// (toString()), which can resolve another URL or detach the buffer of a Uint8Array.

// Sets 'bytes' to the elements of 'array', a non-empty Uint8Array given by the prelude. Returns false, with a TypeError
// thrown, for another object or a Uint8Array whose buffer is detached (a QuickJS-ng buffer has a byte at least, so
// JS_GetUint8Array() returns null only on failure).
[[nodiscard]] bool Uint8ArrayView(JSContext* pCtx, JSValueConst array, std::string_view& bytes) noexcept {
  std::size_t size = 0;
  const uint8_t* pData = JS_GetUint8Array(pCtx, &size, array);
  bytes = {reinterpret_cast<const char*>(pData), size};
  return pData != nullptr;
}

// An id given by the prelude, from its own variables.
int32_t IdArgument(JSValueConst value) noexcept {
  assert(JS_VALUE_GET_TAG(value) == JS_TAG_INT);
  return JS_VALUE_GET_INT(value);
}

// The enumerators of RequestMode and RequestCredentials, given by the prelude as int32 values.
constexpr uint32_t kRequestModes = static_cast<uint32_t>(RequestMode::SameOrigin) + 1U;
constexpr uint32_t kRequestCredentials = static_cast<uint32_t>(RequestCredentials::Omit) + 1U;

// The enumerator 'value' below 'count', read by the prelude from the getters of a Request. -1, with a TypeError thrown,
// for another value.
int32_t EnumArgument(JSContext* pCtx, JSValueConst value, uint32_t count) noexcept {
  if (JS_VALUE_GET_TAG(value) == JS_TAG_INT) {
    const auto index = static_cast<uint32_t>(JS_VALUE_GET_INT(value));  // a negative value is above count
    if (index < count) {
      return static_cast<int32_t>(index);
    }
  }
  JS_ThrowTypeError(pCtx, "aeronet: invalid mode or credentials of a request");
  return -1;
}

// The bytes of the body argument of request(): none for null, the UTF-8 of a string, the elements of a non-empty
// Uint8Array (the prelude converts the other bodies). A local object, like JsString.
class BodyBytes {
 public:
  BodyBytes(JSContext* pCtx, JSValueConst body) noexcept {
    if (JS_IsString(body)) {
      _pCtx = pCtx;
      _pData = ToUtf8(pCtx, body, _size);  // a rope too
      _size = _pData == nullptr ? kFailed : _size;
    } else if (!JS_IsNull(body)) {
      std::string_view bytes;
      _size = Uint8ArrayView(pCtx, body, bytes) ? bytes.size() : kFailed;
      _pData = bytes.data();
    }
  }

  BodyBytes(const BodyBytes&) = delete;
  BodyBytes& operator=(const BodyBytes&) = delete;
  BodyBytes(BodyBytes&&) = delete;
  BodyBytes& operator=(BodyBytes&&) = delete;

  ~BodyBytes() {
    if (_pCtx != nullptr) {
      JS_FreeCString(_pCtx, _pData);  // nothing for a null pointer
    }
  }

  // Whether the conversion failed (memory exhaustion, not a Uint8Array), its exception pending.
  [[nodiscard]] bool failed() const noexcept { return _size == kFailed; }

  // Not for a failed conversion.
  [[nodiscard]] std::string_view view() const noexcept {
    assert(!failed());
    return {_pData, _size};
  }

 private:
  static constexpr std::size_t kFailed = std::numeric_limits<std::size_t>::max();

  JSContext* _pCtx{};  // set for a string body: its C string is freed with this object
  const char* _pData{};
  std::size_t _size{};
};

// What request() and requestSync() do with the request of their arguments: queue it with its callback, or send it.
using RequestUse = JSValue (*)(Page& page, const PageRequest& request, JSValueConst callback);

// Whether the header lines 'lines' (see HeaderLines) are those of a prefetch: a request of 'Purpose' or 'Sec-Purpose'
// "prefetch" (with parameters for a prerender), a hint that browsers may ignore too.
[[nodiscard]] bool IsPrefetch(std::string_view lines) noexcept {
  static constexpr std::string_view kPrefetch = "prefetch";
  std::string_view name;
  std::string_view value;
  HeaderLines headers(lines);
  while (headers.next(name, value)) {
    if ((name == "purpose" || name == "sec-purpose") &&
        CaseInsensitiveEqual(value.substr(0, kPrefetch.size()), kPrefetch)) {
      return true;
    }
  }
  return false;
}

// The request of the arguments of request() or requestSync(), given to use(page, request, callback) whose result is
// returned. JS_EXCEPTION, with a TypeError thrown, for a request that fetch() refuses (see PageBroker::refusal()).
JSValue MakeRequest(JSContext* pCtx, JSValueConst* argv, RequestUse use, JSValueConst callback) {
  const JsString methodArg(pCtx, argv[kMethod]);
  if (methodArg.failed()) {
    return JS_EXCEPTION;
  }
  const JsString urlArg(pCtx, argv[kUrl]);
  if (urlArg.failed()) {
    return JS_EXCEPTION;
  }
  const JsString lines(pCtx, argv[kHeaders]);
  if (lines.failed()) {
    return JS_EXCEPTION;
  }
  if (IsPrefetch(lines.view())) {
    // Refused at once, without counting in WebClientConfig::maxRequests: a page prefetches its visible links, here all
    // of them (see IntersectionObserver), and their responses would fill the memory of its scripts for nothing.
    return JS_ThrowTypeError(pCtx, "aeronet: prefetches are not sent");
  }
  const BodyBytes bodyBytes(pCtx, argv[kBody]);  // runs no script
  if (bodyBytes.failed()) {
    return JS_EXCEPTION;
  }
  const int32_t mode = EnumArgument(pCtx, argv[kMode], kRequestModes);
  if (mode < 0) {
    return JS_EXCEPTION;
  }
  const int32_t credentials = EnumArgument(pCtx, argv[kCredentials], kRequestCredentials);
  if (credentials < 0) {
    return JS_EXCEPTION;
  }

  Page& page = Page::Of(pCtx);
  const PageRequest request{
      // In the buffer of the URL resolver, until the next resolution: none before the request is queued or sent.
      // Absolute, as resolved by the prelude (Request, XMLHttpRequest.open()).
      .url = WithoutFragment(page.resolveUrl(urlArg.view())),
      .referrerUrl = page.url(),
      .headers = lines.view(),
      .body = bodyBytes.view(),
      .method = http::ParseMethodStr(methodArg.view()),
      .mode = static_cast<RequestMode>(mode),
      .credentials = static_cast<RequestCredentials>(credentials),
  };
  if (request.method == http::kMethodInvalid) {
    return JS_ThrowTypeError(pCtx, "aeronet: the HTTP method '%.*s' is not supported",
                             static_cast<int>(methodArg.view().size()), methodArg.view().data());
  }
  if (const std::string refusal = page.broker().refusal(request); !refusal.empty()) {
    return JS_ThrowTypeError(pCtx, "%s", refusal.c_str());
  }
  return use(page, request, callback);
}

// The response of the scripts for 'response', the response of a request to 'url': [status, statusText, url, redirected,
// type, headers (names and values in turn), body (ArrayBuffer)]. JS_EXCEPTION on memory exhaustion.
JSValue ResponseRecord(JSContext* pCtx, std::string_view url, const PageResponse& response) {
  if (response.type() == PageResponse::Type::Opaque) {
    // Nothing of it is readable.
    JsArray record(pCtx);
    record.append({
        JS_NewInt32(pCtx, 0),
        NewString(pCtx, {}),
        NewString(pCtx, {}),
        JS_FALSE,
        NewString(pCtx, "opaque"),
        JS_NewArray(pCtx),
        NewArrayBuffer(pCtx, {}),
    });
    return record.release();
  }

  // On memory exhaustion, the next values are still created, and freed: an error path, the record is small.
  JsArray headers(pCtx);
  response.forEachHeader([pCtx, &headers](std::string_view name, std::string_view value) {
    headers.append({NewString(pCtx, name), NewString(pCtx, value)});
  });
  const bool redirected = !response.redirectedUrl().empty();
  JsArray record(pCtx);
  record.append({
      JS_NewInt32(pCtx, response.status()),
      NewString(pCtx, response.reason()),
      NewString(pCtx, redirected ? response.redirectedUrl() : url),
      JS_NewBool(pCtx, redirected),
      NewString(pCtx, response.type() == PageResponse::Type::Cors ? "cors" : "basic"),
      headers.release(),
      NewArrayBuffer(pCtx, response.body()),
  });
  return record.release();
}

// Sends 'request' of 'page'. Returns its response record (see ResponseRecord()), JS_NULL for a network error with its
// reason in 'error'.
JSValue Send(Page& page, const PageRequest& request, const char*& error) {
  const PageFetchResult response = page.broker().fetch(request);
  if (!response) {
    error = response.error();
    return JS_NULL;
  }
  return ResponseRecord(page.context(), request.url, *response);
}

JSValue Queue(Page& page, const PageRequest& request, JSValueConst callback) {
  if (!page.requests().admit(page.config().maxRequests)) {
    return JS_ThrowTypeError(page.context(),
                             "aeronet: the scripts of the document exceed WebClientConfig::maxRequests");
  }
  const int32_t id = page.requests().add(request, callback);
  return id == 0 ? JS_ThrowOutOfMemory(page.context()) : JS_NewInt32(page.context(), id);
}

JSValue SendNow(Page& page, const PageRequest& request, JSValueConst /*callback*/) {
  if (!page.requests().admit(page.config().maxRequests)) {
    return JS_ThrowDOMException(page.context(), "NetworkError",
                                "aeronet: the scripts of the document exceed WebClientConfig::maxRequests");
  }
  const char* error = nullptr;
  const JSValue record = Send(page, request, error);
  return JS_IsNull(record) ? JS_ThrowDOMException(page.context(), "NetworkError", "%s", error) : record;
}

// request(method, url, headers, body, mode, credentials, callback): queues the request, whose callback receives the
// response record, or null and the reason of a network error. Returns its id, for cancelRequest().
JSValue Request(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc > kRequestArgCount);
  return MakeRequest(pCtx, argv, &Queue, argv[kCallback]);
}

// requestSync(method, url, headers, body, mode, credentials): sends the request at once (synchronous
// XMLHttpRequest) and returns its response record. Throws a NetworkError for a network error.
JSValue RequestSync(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc >= kRequestArgCount);
  return MakeRequest(pCtx, argv, &SendNow, JS_UNDEFINED);
}

// cancelRequest(id): drops the request 'id' if not sent yet.
JSValue CancelRequest(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc == 1);
  Page::Of(pCtx).requests().cancel(IdArgument(argv[0]));
  return JS_UNDEFINED;
}

// decode(bytes, contentType): the text of 'bytes' (a non-empty Uint8Array), decoded from the encoding of its byte order
// mark, else of the charset of 'contentType', else UTF-8, invalid sequences replaced by U+FFFD (XMLHttpRequest).
JSValue Decode(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc == 2);
  const JsString contentType(pCtx, argv[1]);
  std::string_view bytes;
  if (contentType.failed() || !Uint8ArrayView(pCtx, argv[0], bytes)) {
    return JS_EXCEPTION;
  }
  return NewString(pCtx, DecodeScript(bytes, contentType.view(), {}, {}, Page::Of(pCtx).textBuffer()));
}

// decodeUtf8(bytes, fatal): the text of 'bytes' (a non-empty Uint8Array) decoded as UTF-8, a byte order mark included,
// invalid sequences replaced by U+FFFD, or null for one when 'fatal' is true (TextDecoder, the bodies of fetch()).
JSValue DecodeUtf8Bytes(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc == 2);
  std::string_view bytes;
  if (!Uint8ArrayView(pCtx, argv[0], bytes)) {
    return JS_EXCEPTION;
  }
  RawChars& buffer = Page::Of(pCtx).textBuffer();
  const std::string_view text = DecodeUtf8(bytes, buffer);
  // DecodeUtf8() returns 'bytes' itself exactly when they are valid.
  if (text.data() != bytes.data() && JS_ToBool(pCtx, argv[1]) != 0) {
    return JS_NULL;
  }
  return NewString(pCtx, text);
}

// parseJson(text): JSON.parse(text), without a reviver, for Response.json() and the json responses of XMLHttpRequest.
// JSON.parse() keeps the string it parses when its UTF-8 cannot be allocated, up to QuickJS-ng 0.18 (see
// StringToUtf8()): the string would outlive the page.
JSValue ParseJson(JSContext* pCtx, JSValueConst /*self*/, int argc, JSValueConst* argv) {
  const JsArgument text(pCtx, argc, argv, 0);
  if (text.failed()) {
    return JS_EXCEPTION;
  }
  return JS_ParseJSON(pCtx, text.view().data(), text.view().size(), "<input>");
}

// encodeUtf8(text): a Uint8Array of the UTF-8 of 'text', lone surrogates replaced by U+FFFD.
JSValue EncodeUtf8(JSContext* pCtx, JSValueConst /*self*/, int argc, JSValueConst* argv) {
  const JsArgument text(pCtx, argc, argv, 0);
  if (text.failed()) {
    return JS_EXCEPTION;
  }
  return JS_NewUint8ArrayCopy(pCtx, reinterpret_cast<const uint8_t*>(text.view().data()), text.view().size());
}

// parseUrl(input, base): the serialization of the URL parsed from 'input' against 'base' (null for none), '' when it
// is not a valid URL.
JSValue ParseUrl(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc == 2);
  const JsString input(pCtx, argv[0]);
  if (input.failed()) {
    return JS_EXCEPTION;
  }

  if (JS_IsNull(argv[1])) {
    return NewString(pCtx, Page::Of(pCtx).urlResolver().resolve({}, input.view()));
  }

  const JsString base(pCtx, argv[1]);
  if (base.failed()) {
    return JS_EXCEPTION;
  }

  // An invalid base fails the parsing, as does an empty one ("" is not a URL).
  if (base.view().empty()) {
    return NewString(pCtx, {});
  }

  return NewString(pCtx, Page::Of(pCtx).urlResolver().resolve(base.view(), input.view()));
}

const JSCFunctionListEntry kNetworkNatives[]{
    JS_CFUNC_DEF("request", kRequestArgCount + 1, &JsMethod<Request>),
    JS_CFUNC_DEF("requestSync", kRequestArgCount, &JsMethod<RequestSync>),
    JS_CFUNC_DEF("cancelRequest", 1, &JsMethod<CancelRequest>),
    JS_CFUNC_DEF("decode", 2, &JsMethod<Decode>),
    JS_CFUNC_DEF("decodeUtf8", 2, &JsMethod<DecodeUtf8Bytes>),
    JS_CFUNC_DEF("encodeUtf8", 1, &JsMethod<EncodeUtf8>),
    JS_CFUNC_DEF("parseJson", 1, &JsMethod<ParseJson>),
    JS_CFUNC_DEF("parseUrl", 2, &JsMethod<ParseUrl>),
};

}  // namespace

bool InstallNetwork(JSContext* pCtx, JSValueConst natives) noexcept {
  return SetFunctions(pCtx, natives, kNetworkNatives);
}

bool RunNextRequest(Page& page) {
  JSContext* pCtx = page.context();
  const RequestQueue::Request request = page.requests().takeNext();
  const JsValue callback(pCtx, request.callback);
  const char* error = nullptr;

  JsValue record(pCtx, Send(page, request.view(), error));
  if (JS_IsException(record.get())) {
    // The JavaScript heap cannot hold the response: a network error for the script. Its callback runs, so that the
    // prelude forgets the request.
    JS_FreeValue(pCtx, JS_GetException(pCtx));
    record = JsValue(pCtx, JS_NULL);
    error = "the response does not fit in the memory of the scripts (WebClientConfig::maxScriptMemory)";
  }

  JsValue reason;
  JSValueConst args[]{record.get(), JS_UNDEFINED};

  if (JS_IsNull(record.get())) {
    reason = JsValue(pCtx, JS_NewString(pCtx, error));
    if (JS_IsException(reason.get())) {
      return false;
    }
    args[1] = reason.get();
  }

  const JsValue result(pCtx, JS_Call(pCtx, callback.get(), JS_UNDEFINED, 2, args));
  return !JS_IsException(result.get());
}

}  // namespace aeronet::internal
