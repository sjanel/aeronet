#include "aeronet/http-request-view.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include "aeronet/compiler-config.hpp"
#include "aeronet/compression-config.hpp"
#include "aeronet/connection-info.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/find-char.hpp"
#include "aeronet/header-line-parse.hpp"
#include "aeronet/header-merge.hpp"
#include "aeronet/http-codec-result.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/http-header-value-reverse-tokens-iterator.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/internal/city.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/lower-header-name.hpp"
#include "aeronet/major-minor-version.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/path-param-capture.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/safe-cast.hpp"
#include "aeronet/search-crlf.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/string-view-size-only-sentinel.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/swar.hpp"
#include "aeronet/tchars.hpp"
#include "aeronet/template-constants.hpp"
#include "aeronet/tolower-str.hpp"
#include "aeronet/tracing/tracer.hpp"
#include "aeronet/uri-host.hpp"
#include "aeronet/url-char-class.hpp"
#include "aeronet/url-decode.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <exception>
#include <system_error>

#include "aeronet/async-await-state.hpp"
#include "aeronet/thread-pool-task.hpp"
#include "aeronet/thread-pool.hpp"
#endif

namespace aeronet {

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
bool HttpRequestView::deferToThreadPool(ThreadPoolTask& task, std::exception_ptr& error) const noexcept {
  assert(_pAsyncAwait != nullptr && _pAsyncAwait->pThreadPool != nullptr);
  const ThreadPool::SubmitStatus status = _pAsyncAwait->pThreadPool->submit(task);
  if (status == ThreadPool::SubmitStatus::Queued) {
    // Once queued only: the event loop running this coroutine cannot process the completion of the work before the
    // coroutine suspended.
    markAwaitingCallback();
    return true;
  }
  const char* what = status == ThreadPool::SubmitStatus::QueueFull
                         ? "deferred work rejected: the thread pool queue is full"
                         : "deferred work rejected: no thread can be started";
  try {
    error = std::make_exception_ptr(
        std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again), what));
  } catch (...) {
    // std::bad_alloc building the error.
    error = std::current_exception();
  }
  return false;
}
#endif

void HttpRequestView::QueryParamRange::iterator::advance() {
  _begKey = std::find(_begKey, _endFullQuery, url::kNewPairSep);
  skipEmptyPairs();
}

HttpRequestView::QueryParam HttpRequestView::QueryParamRange::iterator::operator*() const {
  const char* pComma = std::find(_begKey, _endFullQuery, url::kNewPairSep);
  const char* pEqual = std::find(_begKey, pComma, url::kNewKeyValueSep);
  const char* pKeyEnd = (pEqual == pComma) ? pComma : pEqual;

  QueryParam ret(std::string_view{_begKey, pKeyEnd}, {});
  if (pEqual != pComma) {
    ret.value = std::string_view(pEqual + 1, pComma);
  }
  return ret;
}

std::string_view HttpRequestView::body() const {
  if (_bodyAccessMode == BodyAccessMode::Streaming) {
    throw std::logic_error("Cannot call body() after readBody() on the same request");
  }
  // Without a bridge, the body of an async handler is still being received: nothing is selected, it stays awaitable.
  // Its view then only holds its Content-Length (a size-only view, not readable), still needed to receive it.
  if (_pBodyAccessBridge == nullptr) {
    return IsSvSizeOnlyView(_body) ? std::string_view{} : _body;
  }
  // Not the cleanest, but it should appear as const from the caller.
  HttpRequestView& self = *const_cast<HttpRequestView*>(this);
  self._bodyAccessMode = BodyAccessMode::Aggregated;
  if (self._pBodyAccessBridge->aggregate != nullptr) {
    self._body = self._pBodyAccessBridge->aggregate(self, self._pBodyAccessContext);
  }
  return _body;
}

std::string_view HttpRequestView::readBody(std::size_t maxBytes) {
  if (_bodyAccessMode == BodyAccessMode::Aggregated) {
    throw std::logic_error("Cannot call readBody() after body() on the same request");
  }
  // An async handler can run before its body is received: only the awaitables can wait for it. Checked first so that
  // the handler can still choose how to read the body after catching this.
  if (_pBodyAccessBridge == nullptr) {
    throw std::logic_error("Cannot call readBody() before the body is received: co_await readBodyAsync() instead");
  }
  _bodyAccessMode = BodyAccessMode::Streaming;
  _activeStreamingChunk = _pBodyAccessBridge->readChunk(*this, _pBodyAccessContext, maxBytes);
  return _activeStreamingChunk;
}

HttpResponse HttpRequestView::makeResponse(std::size_t additionalCapacity, http::StatusCode statusCode) const {
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
  if (additionalCapacity != 0 && _addVaryAcceptEncoding && _responsePossibleEncoding == Encoding::none &&
      _pCompressionState->pCompressionConfig->addVaryAcceptEncodingToUncompressed) {
    // Room reserved for a body: its body headers may start with a Vary line for a client accepting no coding (see
    // HttpMessage::Options::identityVariantVaries()), which the capacity given for HttpResponse::BodySize() lacks.
    additionalCapacity += http::HeaderSize(http::Vary.size(), http::AcceptEncoding.size());
  }
#endif
  return {_pRecycledBuffer,     additionalCapacity,
          statusCode,           _pGlobalHeaders->fullStringWithLastSep(),
          std::string_view{},   {},
          makeResponseOptions()};
}

HttpResponse HttpRequestView::makeResponse(std::string_view body, std::string_view contentType) const {
  return {_pRecycledBuffer,
          0UL,
          http::StatusCodeOK,
          _pGlobalHeaders->fullStringWithLastSep(),
          body,
          contentType,
          makeResponseOptions(http::StatusCodeOK, body.size(), contentType)};
}

HttpResponse HttpRequestView::makeResponse(http::StatusCode statusCode, std::string_view body,
                                           std::string_view contentType) const {
  return {_pRecycledBuffer,
          0UL,
          statusCode,
          _pGlobalHeaders->fullStringWithLastSep(),
          body,
          contentType,
          makeResponseOptions(statusCode, body.size(), contentType)};
}

HttpResponse HttpRequestView::makeResponse(std::span<const std::byte> body, std::string_view contentType) const {
  std::string_view asBody(reinterpret_cast<const char*>(body.data()), body.size());
  return {_pRecycledBuffer,
          0UL,
          http::StatusCodeOK,
          _pGlobalHeaders->fullStringWithLastSep(),
          asBody,
          contentType,
          makeResponseOptions(http::StatusCodeOK, asBody.size(), contentType)};
}

HttpResponse HttpRequestView::makeResponse(http::StatusCode statusCode, std::span<const std::byte> body,
                                           std::string_view contentType) const {
  std::string_view asBody(reinterpret_cast<const char*>(body.data()), body.size());
  return {_pRecycledBuffer,
          0UL,
          statusCode,
          _pGlobalHeaders->fullStringWithLastSep(),
          asBody,
          contentType,
          makeResponseOptions(statusCode, asBody.size(), contentType)};
}

HttpResponse HttpRequestView::makeCapturedResponse(http::StatusCode statusCode, HttpPayload body,
                                                   std::string_view contentType) const {
  const std::size_t bodySize = body.size();
  return {_pRecycledBuffer,
          0UL,
          statusCode,
          _pGlobalHeaders->fullStringWithLastSep(),
          std::move(body),
          contentType,
          makeResponseOptions(statusCode, bodySize, contentType)};
}

bool HttpRequestView::hasExpectContinue() const noexcept {
  return version() != http::HTTP_1_0 &&
         http::HeaderValueListContainsCI(headerValueOrEmpty(http::Expect), http::h100_continue);
}

bool HttpRequestView::clientKeepsAliveForHttp1() const {
  // Connection is a list of connection options (RFC 9110 §7.6.1): the close option wins wherever it is.
  bool keepAliveSeen = false;
  for (http::HeaderValueReverseTokensIterator it(
           framingFieldValue(FramingField::Connection).value_or(std::string_view{}));
       it.hasNext();) {
    const std::string_view option = it.next();
    if (CaseInsensitiveEqual(option, http::close)) {
      return false;
    }
    if (CaseInsensitiveEqual(option, http::keepalive)) {
      keepAliveSeen = true;
    }
  }
  // HTTP/1.1 defaults to persistent connections, HTTP/1.0 requires the keep-alive option (RFC 9112 §9.3).
  return keepAliveSeen || version() == http::HTTP_1_1;
}

void HttpRequestView::init(const HttpServerConfig& config, CompressionState& compressionState,
                           RawChars* pRecycledBuffer) {
  _pRecycledBuffer = pRecycledBuffer;
  _pGlobalHeaders = &config.globalHeaders;
  _addTrailerHeader = config.addTrailerHeader;
  _addVaryAcceptEncoding = config.compression.addVaryAcceptEncodingHeader;
#ifdef AERONET_ENABLE_HTTP2
  _doNotSendContentLengthHeader = !config.http2.sendContentLengthHeader;
#endif
  _pCompressionState = &compressionState;
}

namespace {

// Remaps the views of a request head whose bytes [oldBase, oldBase + size) moved to newBase, leaving the views that
// point elsewhere unchanged. The previous storage may be freed already: only the addresses of the views are compared.
class HeadViewsRemapper {
 public:
  HeadViewsRemapper(std::uintptr_t oldBase, std::size_t size, const char* newBase) noexcept
      : _oldBase(oldBase), _size(size), _newBase(newBase) {}

  [[nodiscard]] const char* operator()(const char* ptr) const noexcept {
    const std::uintptr_t offset = reinterpret_cast<std::uintptr_t>(ptr) - _oldBase;
    return offset < _size ? _newBase + offset : ptr;
  }

  void operator()(SvToSvMap& map) const noexcept {
    for (auto& [key, val] : map) {
      const_cast<std::string_view&>(key) = {(*this)(key.data()), key.size()};
      val = {(*this)(val.data()), val.size()};
    }
  }

 private:
  std::uintptr_t _oldBase;
  std::size_t _size;
  const char* _newBase;
};

constexpr bool kLE = std::endian::native == std::endian::little;

// Byte index (0 == first[0]) of the lowest-memory-address lane whose 0x80
// marker bit is set in `mask` (must be a non-zero SwarFindByte result).
constexpr uint8_t LeadingMatchIndex(uint64_t mask) noexcept {
  if constexpr (kLE) {
    return static_cast<uint8_t>(static_cast<uint8_t>(std::countr_zero(mask)) >> 3U);
  } else {
    return static_cast<uint8_t>(static_cast<uint8_t>(std::countl_zero(mask)) >> 3U);
  }
}

// Mask keeping only the first `sz` memory bytes (first[0..sz)) of a memcpy-loaded word, for 0 < sz <= 8.
constexpr uint64_t FirstNBytesMask(uint8_t sz) noexcept {
  assert(sz > 0 && sz <= 8);
  if constexpr (kLE) {
    return ~uint64_t{0} >> ((8U - sz) * 8U);
  } else {
    return ~uint64_t{0} << ((8U - sz) * 8U);
  }
}

using swar::kHiBits;
using swar::kLoBits;

// 0x80 set in every byte lane of `word` that equals `needle`, 0 elsewhere. A lane never carries into the next one: the
// sum of its low 7 bits and 0x7F sets its high bit when they are not all 0.
constexpr uint64_t SwarFindByteExact(uint64_t word, uint8_t needle) {
  constexpr uint64_t kLow7Bits = ~kHiBits;
  const uint64_t diff = word ^ (kLoBits * needle);
  return ~(((diff & kLow7Bits) + kLow7Bits) | diff | kLow7Bits);
}

// Like SwarFindByteExact(), in 3 operations instead of 5, but only its least significant marked lane is exact: the
// borrow of a matching lane also marks the lanes of 'needle ^ 0x01' right above it ('!' for a space).
constexpr uint64_t SwarFindByteBorrowing(uint64_t word, uint8_t needle) {
  const uint64_t diff = word ^ (kLoBits * needle);
  return (diff - kLoBits) & ~diff & kHiBits;
}

// A '!' in the lane above a space: marked by the borrowing variant only.
static_assert(SwarFindByteBorrowing(0x2120U, ' ') == 0x8080U);
static_assert(SwarFindByteExact(0x2120U, ' ') == 0x80U);
static_assert(SwarFindByteExact(0x2021202120212021U, ' ') == 0x8000800080008000U);

// 0x80 set in the byte lane of the first byte of `word` in memory that equals `needle` (see LeadingMatchIndex()), and
// possibly in later ones. On little-endian, the first byte is the least significant lane: the borrowing variant is
// exact there. On big-endian, it is the most significant one, that the borrowing variant could mark wrongly.
constexpr uint64_t SwarFindByte(uint64_t word, uint8_t needle) {
  if constexpr (kLE) {
    return SwarFindByteBorrowing(word, needle);
  } else {
    return SwarFindByteExact(word, needle);
  }
}

// Skips the bytes that a path keeps as is: returns, at the latest, the first space, '?', '%', '#' or control character
// of [first, last), or last. A few other bytes stop it too ('!', '"', '$'), for decodePath() to look at them.
char* SkipPlainPath(char* first, char* last) noexcept {
  static constexpr unsigned char kLastStop = '%';  // the controls, the space, '!', '"', '#', '$' and '%' come first
  static constexpr unsigned char kDel = 0x7F;
  for (; last - first >= static_cast<std::ptrdiff_t>(sizeof(uint64_t)); first += sizeof(uint64_t)) {
    const uint64_t word = swar::Load<uint64_t>(first);
    // Setting 0x40 turns '?' into DEL, to which adding 1 sets the high bit.
    const uint64_t stops =
        swar::BelowMask(word, kLastStop + 1U) | (((word | (kLoBits * 0x40U)) + kLoBits) & ~word & kHiBits);
    if (stops != 0) {
      return first + LeadingMatchIndex(stops);
    }
  }
  return std::find_if(first, last, [](char ch) {
    const auto byte = static_cast<unsigned char>(ch);
    return byte <= kLastStop || byte == '?' || byte == kDel;
  });
}

// The hash and the bit of the field of HttpRequestView::FramingField whose name has a given size: they all differ.
template <std::size_t N>
struct FramingFieldsBySize {
  static constexpr std::size_t kMaxNameSize = 17;

  consteval explicit FramingFieldsBySize(const LowerAsciiKey (&names)[N]) {
    static_assert(N <= 8U);
    for (std::size_t idx = 0; idx < N; ++idx) {
      const std::size_t size = names[idx].size();
      if (size > kMaxNameSize || bits[size] != 0U) {
        throw std::invalid_argument("The names of the framing fields need different sizes, up to kMaxNameSize");
      }
      hashes[size] =
          size <= 16U ? City::HashLen0to16(names[idx].data(), size) : City::HashLen17to32(names[idx].data(), size);
      bits[size] = static_cast<uint8_t>(1U << idx);
    }
  }

  // The bit of the field of this name, 0 if it is not one of them (or, with the hash of one of them, that bit: see
  // HttpRequestView::mayHaveFramingField()).
  [[nodiscard]] uint8_t bitOf(std::size_t nameSize, uint64_t nameHash) const noexcept {
    return nameSize <= kMaxNameSize && hashes[nameSize] == nameHash ? bits[nameSize] : uint8_t{0};
  }

  uint64_t hashes[kMaxNameSize + 1U]{};
  uint8_t bits[kMaxNameSize + 1U]{};
};

struct MethodCodes {
  uint64_t codes[http::kNbMethods];
};

constexpr MethodCodes kMethodCodes = [] {
  MethodCodes codes{};

  // Packs a method followed by its space (<= 8 chars) into a uint64_t, as a memcpy of its bytes would on this platform.
  // With the space, a method token only matches the method itself, not one of its prefixes followed by NUL bytes:
  // "GET\0 /" would otherwise match the zero bytes packed after GET.
  constexpr auto pack = [](http::MethodIdx methodIdx) {
    uint64_t word = 0;

    // Bit-shift for the i-th memory byte (i=0 == first[0]) inside a uint64_t
    // built via memcpy on this platform's native endianness.
    constexpr auto byteShift = [](std::size_t idx) {
      if constexpr (kLE) {
        return 8U * idx;
      } else {
        return 8U * (7U - idx);
      }
    };

    const std::string_view method = http::MethodIdxToStr(methodIdx);
    for (std::size_t idx = 0; idx < method.size(); ++idx) {
      word |= uint64_t{static_cast<uint8_t>(method[idx])} << byteShift(idx);
    }
    return word | (uint64_t{' '} << byteShift(static_cast<uint8_t>(method.size())));
  };

  for (http::MethodIdx methodIdx = 0; methodIdx < http::kNbMethods; ++methodIdx) {
    codes.codes[methodIdx] = pack(methodIdx);
  }
  return codes;
}();

static_assert([] {
  for (http::MethodIdx methodIdx = 0; methodIdx < http::kNbMethods; ++methodIdx) {
    if (http::MethodIdxToStr(methodIdx).size() > sizeof(uint64_t) - 1U) {
      return false;
    }
  }
  return true;
}());

constexpr bool IsAsciiAlpha(char ch) noexcept {
  const auto lower = static_cast<unsigned char>(static_cast<unsigned char>(ch) | 0x20U);
  return lower >= 'a' && lower <= 'z';
}

// RFC 9112 §3.2: request-target = origin-form / absolute-form / authority-form / asterisk-form.
enum class RequestTargetForm : uint8_t {
  Invalid,
  AsPath,    // origin-form, authority-form (CONNECT) or asterisk-form (OPTIONS): the target is kept as the path
  Absolute,  // absolute-form: the host of the request is its authority
};

// Only the form is checked here; the content is validated later (path decoding, CONNECT target parsing,
// MoveAuthorityFirst).
constexpr RequestTargetForm ClassifyRequestTarget(const char* pTargetBeg, const char* pTargetEnd,
                                                  http::Method method) noexcept {
  if (pTargetBeg == pTargetEnd) {
    return RequestTargetForm::Invalid;
  }
  if (*pTargetBeg == '/') {
    return RequestTargetForm::AsPath;  // origin-form
  }
  if (method == http::Method::CONNECT) {
    return RequestTargetForm::AsPath;  // authority-form
  }
  if (*pTargetBeg == '*' && pTargetEnd - pTargetBeg == 1) {
    // asterisk-form
    return method == http::Method::OPTIONS ? RequestTargetForm::AsPath : RequestTargetForm::Invalid;
  }
  // absolute-form, starting with scheme ":" where scheme = ALPHA *( ALPHA / DIGIT / "+" / "-" / "." )
  if (!IsAsciiAlpha(*pTargetBeg)) {
    return RequestTargetForm::Invalid;
  }
  const auto pSchemeEnd = std::find_if_not(pTargetBeg + 1, pTargetEnd, url::IsSchemeChar);
  return pSchemeEnd != pTargetEnd && *pSchemeEnd == ':' ? RequestTargetForm::Absolute : RequestTargetForm::Invalid;
}

// Where MoveAuthorityFirst() left the parts of an absolute-form request-target.
struct MovedAbsoluteTarget {
  char* pPathBeg;  // the authority is just before it, at the start of the request-target
  char* pPathEnd;
  std::size_t authorityLength;
};

// Rewrites in place the absolute-form request-target [pFirst, pLast), "scheme://[userinfo@]host[:port][/path][?query]"
// (RFC 9112 §3.2.2), as "host[:port]/path[?query]": the authority moves over the scheme and the userinfo preceding it,
// and an empty path becomes "/" (RFC 9110 §4.2.3). The path and the query are then decoded like the ones of an
// origin-form, and the head of the request is still located from the start of its request-target.
// Returns false if the target is malformed, in which case the request line is left in an unspecified state.
// Out of line: rare in practice, it would otherwise be inlined in the parsing of every request head.
AERONET_NOINLINE bool MoveAuthorityFirst(char* pFirst, char* pLast, MovedAbsoluteTarget& moved) {
  const std::string_view target(pFirst, pLast);
  const std::size_t schemeEnd = target.find(':');
  assert(schemeEnd != std::string_view::npos);  // see ClassifyRequestTarget()

  // Without "//", the target has no authority: the server cannot know which host is requested.
  if (!target.substr(schemeEnd + 1).starts_with("//")) {
    return false;
  }
  const std::size_t authorityBeg = schemeEnd + 3;
  const std::size_t authorityEnd = std::min(target.find_first_of("/?#", authorityBeg), target.size());
  if (authorityEnd != target.size() && target[authorityEnd] == '#') {
    return false;  // a request-target has no fragment
  }
  std::string_view authority = target.substr(authorityBeg, authorityEnd - authorityBeg);
  // The userinfo (RFC 3986 §3.2.1) is not part of the host, which allows no '@': with several, parsers disagree on
  // which one ends the userinfo, so the host they pick differs.
  if (const std::size_t atPos = authority.find('@'); atPos != std::string_view::npos) {
    if (std::ranges::any_of(authority.substr(0, atPos), url::IsControlChar)) {
      return false;
    }
    authority.remove_prefix(atPos + 1);
  }
  // The rest becomes the Host of the request: same syntax, but the host cannot be empty (RFC 9110 §4.2.1).
  if (!http::IsValidHostAndPort(authority)) {
    return false;
  }

  // Both moves go towards the start of the target (the scheme and "://" take at least 4 bytes): the first one does not
  // overwrite the rest of the target, and the second one has room for the "/" of an empty path.
  const char* pRest = pFirst + authorityEnd;
  const std::size_t restLength = target.size() - authorityEnd;
  const bool emptyPath = restLength == 0 || *pRest == '?';
  const std::size_t authorityLength = authority.size();

  std::memmove(pFirst, authority.data(), authorityLength);
  char* pPathBeg = pFirst + authorityLength;
  char* pRestDest = pPathBeg;
  if (emptyPath) {
    *pRestDest++ = '/';
  }
  std::memmove(pRestDest, pRest, restLength);

  moved = {pPathBeg, pRestDest + restLength, authorityLength};
  return true;
}

// Sets the host of the request to the authority of its absolute-form request-target, whatever its Host header field.
// Out of line: rare, and an insertion in the map of headers would be inlined in the parsing of every request head.
AERONET_NOINLINE SvToSvMap::iterator SetHost(SvToSvMap& headers, std::string_view authority) {
  return headers.insert_or_assign(http::Host, authority).first;
}

// Status of the head starting at pHeadFirst whose line [pLineFirst, pLineEnd) cannot be waited for: incomplete
// (pLineEnd is then the end of the input) with a bare CR or LF, or in a head longer than maxHeadersBytes. The bytes
// count in their order, as when the head is received in several reads: a bare CR or LF in the first maxHeadersBytes + 1
// bytes of the head makes it malformed (400), the input reaching the limit first, it is too large (tooLargeStatus: 414
// for the request line, 431 for a header line). The status then does not depend on the reads. Out of line: rare, it
// would otherwise be inlined in the parsing of every request head.
AERONET_NOINLINE http::StatusCode HeadLineErrorStatus(const char* pHeadFirst, const char* pLineFirst,
                                                      const char* pLineEnd, uint32_t maxHeadersBytes,
                                                      http::StatusCode tooLargeStatus) noexcept {
  return HasBareLineEndBeforeLimit(pHeadFirst, pLineFirst, pLineEnd, maxHeadersBytes) ? http::StatusCodeBadRequest
                                                                                      : tooLargeStatus;
}

// Status for a request line whose method is not one we implement.
// 501 only if the method is a valid token AND the rest of the line has no control byte
// (bare LF/CR, NUL, HT...), so the answer matches what a split read would give.
AERONET_NOINLINE http::StatusCode UnknownMethodStatus(const char* pFirst, const char* pSep,
                                                      const char* pLineLast) noexcept {
  assert(pFirst != pSep);
  const bool validToken = std::all_of(pFirst, pSep, [](char ch) { return is_tchar(ch); });
  if (!validToken || std::any_of(pSep, pLineLast, url::IsControlChar)) {
    return http::StatusCodeBadRequest;
  }
  return http::StatusCodeNotImplemented;
}

}  // namespace

http::StatusCode HttpRequestView::initTrySetHead(std::span<char> inBuffer, HeadParseState& headParseState,
                                                 RawChars& tmpBuffer, uint32_t maxHeadersBytes,
                                                 bool mergeAllowedForUnknownRequestHeaders,
                                                 const tracing::TelemetryContext* pTelemetry) {
  char* pFirst = inBuffer.data();
  char* pLast = pFirst + inBuffer.size();

  assert(inBuffer.size() >= http::kHttpReqLineMinLen);

  // The bytes parsed so far, modified in place, must not be parsed again: an incomplete head is resumed at its
  // first header line not parsed yet. The state is saved again below if the head is still incomplete.
  assert(headParseState != HeadParseState::WaitingForBody);  // see resumeHeadWaitingForBody()
  const bool resume = headParseState == HeadParseState::Partial;
  headParseState = HeadParseState::None;
  const auto needMoreData = [this, &headParseState, base = inBuffer.data()](const char* pResumePos) {
    _headSpanSize = static_cast<std::size_t>(pResumePos - base);
    headParseState = HeadParseState::Partial;
    return kStatusNeedMoreData;
  };

  if (resume) {
    rebaseHeadViews(pFirst);
    pFirst += _headSpanSize;
  } else {
    char* pLineLast = SearchCRLF(pFirst, pLast);
    if (pLineLast == pLast || pLineLast[1] != '\n') {
      // Not complete yet, or with a bare CR: waited for only if more input can still make it valid, within the limit.
      if (inBuffer.size() <= maxHeadersBytes && CanStillBeValidLines(pFirst, pLast)) {
        return kStatusNeedMoreData;
      }
      return HeadLineErrorStatus(pFirst, pFirst, pLast, maxHeadersBytes, http::StatusCodeURITooLong);
    }
    if (static_cast<std::size_t>(pLineLast - pFirst) < http::kHttpReqLineMinLen - http::CRLF.size()) [[unlikely]] {
      return http::StatusCodeBadRequest;
    }
    // RFC 9112 §3: a request-target longer than the server wishes to parse is answered 414. The request line, made
    // almost only of the request-target, is bounded by the size limit of the head, with the empty line that ends it:
    // no head with a longer request line fits. The header lines are bounded by the same limit (431).
    if (maxHeadersBytes < static_cast<uint64_t>(pLineLast - pFirst) + http::DoubleCRLF.size()) [[unlikely]] {
      return HeadLineErrorStatus(pFirst, pFirst, pLineLast, maxHeadersBytes, http::StatusCodeURITooLong);
    }

    uint64_t start;

    static_assert(http::kHttpReqLineMinLen - http::CRLF.size() >= sizeof(start));

    std::memcpy(&start, pFirst, sizeof(start));

    const uint64_t spaceMask = SwarFindByte(start, ' ');
    if (spaceMask == 0) [[unlikely]] {
      const char* pSep = std::find(pFirst + 8, pLineLast, ' ');
      if (pSep == pLineLast) {
        return http::StatusCodeBadRequest;
      }
      return UnknownMethodStatus(pFirst, pSep, pLineLast);
    }

    const auto methodLen = LeadingMatchIndex(spaceMask);
    if (methodLen == 0) {
      // request line starting with a space: empty method token
      return http::StatusCodeBadRequest;
    }
    // RFC 9110 §9.1: the method token is case-sensitive. It is compared with its space.
    const uint64_t candidate = start & FirstNBytesMask(static_cast<uint8_t>(methodLen + 1U));

    const auto methodIt = std::ranges::find(kMethodCodes.codes, candidate);
    if (methodIt == std::end(kMethodCodes.codes)) [[unlikely]] {
      return UnknownMethodStatus(pFirst, pFirst + methodLen, pLineLast);
    }
    _method = http::MethodFromIdx(static_cast<http::MethodIdx>(methodIt - std::begin(kMethodCodes.codes)));

    char* pNextSep = pFirst + methodLen;

    // Path
    pFirst = pNextSep + 1;
    char* pPlainEnd = SkipPlainPath(pFirst, pLineLast);
    pNextSep = *pPlainEnd == ' ' ? pPlainEnd : FindChar(pPlainEnd, pLineLast, ' ');

    const RequestTargetForm targetForm = ClassifyRequestTarget(pFirst, pNextSep, _method);
    if (targetForm == RequestTargetForm::Invalid) {
      return http::StatusCodeBadRequest;
    }
    char* pPathBeg = pFirst;
    char* pPathEnd = pNextSep;
    _authorityLength = 0;
    if (targetForm == RequestTargetForm::Absolute) {
      MovedAbsoluteTarget moved;
      if (!MoveAuthorityFirst(pFirst, pNextSep, moved)) {
        return http::StatusCodeBadRequest;
      }
      _pAuthority = pFirst;
      _authorityLength = SafeCast<uint32_t>(moved.authorityLength);
      pPathBeg = moved.pPathBeg;
      pPathEnd = moved.pPathEnd;
      pPlainEnd = SkipPlainPath(pPathBeg, pPathEnd);
    }
    if (!decodePath(pPathBeg, pPlainEnd, pPathEnd)) {
      return http::StatusCodeBadRequest;
    }

    // rebaseHeadViews() locates the head from the path, decoded in place where the request-target starts, or just after
    // the authority of an absolute-form one.
    assert(_pPath == inBuffer.data() + pathOffsetInHead());

    pFirst = pNextSep + 1;

    // Version
    // RFC 9110 §2.5 - "The first digit (major version) indicates the messaging syntax, whereas the second digit
    // (minor version) indicates the highest minor version within that major version to which the sender is conformant
    // (able to understand for future communication)."
    // In other words, we accept something like HTTP/1.9
    const std::size_t versionLen = static_cast<std::size_t>(pLineLast - pFirst);
    _version = http::Version::OfMajor<1>(pFirst, versionLen);
    if (!_version.isValid()) [[unlikely]] {
      // A well-formed version of another major version is not supported, anything else is a malformed version token.
      return http::Version{pFirst, versionLen}.isValid() ? http::StatusCodeHTTPVersionNotSupported
                                                         : http::StatusCodeBadRequest;
    }
    // RFC 9110 §6.2 - a higher minor version is processed, and answered, as the highest version we conform to.
    _version = std::min(_version, http::HTTP_1_1);

    // Headers
    _headers.clear();
    _framingFields = 0;
    pFirst = pLineLast + http::CRLF.size();
    if (pFirst == pLast) {
      // need more data - the headers are not complete yet (the request line fits the limit with the empty line)
      assert(inBuffer.size() <= maxHeadersBytes);
      return needMoreData(pFirst);
    }
  }
  static constexpr FramingFieldsBySize kFramingFields(kFramingFieldNames);
  bool foundEmptyLine = false;
  while (pFirst < pLast) {
    char* pLineLast = SearchCRLF(pFirst, pLast);
    if (pLineLast == pLast || pLineLast[1] != '\n') {
      if (inBuffer.size() <= maxHeadersBytes && CanStillBeValidLines(pFirst, pLast)) {
        return needMoreData(pFirst);
      }
      return HeadLineErrorStatus(inBuffer.data(), pFirst, pLast, maxHeadersBytes,
                                 http::StatusCodeRequestHeaderFieldsTooLarge);
    }
    if (pLineLast == pFirst) {
      // we are pointing to a CRLF (empty line) - end of headers
      foundEmptyLine = true;
      break;
    }
    // The head, with the empty line ending it, must fit the limit, as for the request line.
    if (maxHeadersBytes < static_cast<uint64_t>(pLineLast - inBuffer.data()) + http::DoubleCRLF.size()) {
      return HeadLineErrorStatus(inBuffer.data(), pFirst, pLineLast, maxHeadersBytes,
                                 http::StatusCodeRequestHeaderFieldsTooLarge);
    }

    const auto [nameView, valueView] = http::ParseHeaderLineTrimValue(pFirst, pLineLast);
    // Lower-cased in place, to avoid having to compare strings case-insensitively later.
    const auto [nameHash, isValidName] = http::LowerHeaderName(pFirst, nameView.size());
    if (!isValidName || !http::IsValidReceivedHeaderValue(valueView)) {
      return http::StatusCodeBadRequest;
    }
    _framingFields |= kFramingFields.bitOf(nameView.size(), nameHash);

    if (nameView == http::ContentEncoding) {
      // Content codings are case-insensitive (RFC 9110 §8.4.1): lower-case them in place too.
      tolower(pFirst + (valueView.data() - pFirst), valueView.size());
    }

    const auto [insertedIt, inserted] = _headers.try_emplace_hashed(nameHash, nameView, valueView);
    // Store header using in-place merge helper (headers live inside connection buffer).
    if (!inserted && !http::MergeHeaderInPlace(_headers, insertedIt, valueView, tmpBuffer, inBuffer.data(), pFirst,
                                               mergeAllowedForUnknownRequestHeaders)) {
      return http::StatusCodeBadRequest;
    }
    pFirst = pLineLast + http::CRLF.size();
  }

  if (!foundEmptyLine) {
    // The loop exited because first >= last after advancing past the last header's CRLF,
    // without finding the empty line that terminates the header section. The lines fitted the limit with the empty line
    // when parsed, but a head parsed in part is parsed again from its next line: maxHeaderBytes may have been lowered
    // since (a configuration update), with no new line to check it against.
    if (maxHeadersBytes < inBuffer.size() + http::CRLF.size()) [[unlikely]] {
      return http::StatusCodeRequestHeaderFieldsTooLarge;
    }
    return needMoreData(pFirst);
  }

  // RFC 9112 §3.2 : "A server MUST respond with 400 (Bad Request) to any HTTP/1.1 request message that lacks a Host
  // header field and to any request message that contains more than one Host header field line or a Host header field
  // with an invalid field value." Several Host lines are refused when merged above.
  auto hostIt = _headers.find(http::Host);
  if (hostIt == _headers.end()) {
    if (_version.minor() == 1) {
      return http::StatusCodeBadRequest;
    }
  } else if (!http::IsValidHostFieldValue(hostIt->second)) {
    return http::StatusCodeBadRequest;
  }
  if (_authorityLength != 0) [[unlikely]] {
    // RFC 9112 §3.3: the host of an absolute-form request-target is the one of the request, its Host header field (that
    // was required above for HTTP/1.1) is ignored.
    hostIt = SetHost(_headers, authority());
  }

  // At this point, we have a complete request head, and we point to a CRLF.

  // The span is created once the head is complete: not for each read of a head received in several parts (an
  // OpenTelemetry span is exported when destroyed, even if never ended), nor for a rejected head.
  if (pTelemetry != nullptr) {
    _traceSpan = pTelemetry->createSpan("http.request");
  }
  if (_traceSpan) {
    _traceSpan->setAttribute("http.method", http::MethodToStr(_method));
    _traceSpan->setAttribute("http.target", path());
    // The scheme of the connection: an HTTP/1 request has no scheme of its own (an absolute-form target is the one of
    // a client talking to a proxy).
    _traceSpan->setAttribute("http.scheme",
                             tlsVersion().empty() ? std::string_view{"http"} : std::string_view{"https"});

    if (hostIt != _headers.end()) {
      _traceSpan->setAttribute("http.host", hostIt->second);
    }
  }
  _headSpanSize = static_cast<std::size_t>(pFirst + http::CRLF.size() - inBuffer.data());

  resetBodyState();

  return http::StatusCodeOK;
}

void HttpRequestView::resumeHeadWaitingForBody(std::span<char> inBuffer) noexcept {
  assert(_headSpanSize <= inBuffer.size());
  rebaseHeadViews(inBuffer.data());
  resetBodyState();
}

void HttpRequestView::rebaseHeadViews(const char* newBase) noexcept {
  // The previous storage may be freed already: only addresses are computed.
  const std::uintptr_t oldBase = reinterpret_cast<std::uintptr_t>(_pPath) - pathOffsetInHead();
  if (oldBase == reinterpret_cast<std::uintptr_t>(newBase)) {
    return;
  }
  const HeadViewsRemapper remap(oldBase, _headSpanSize, newBase);
  _pPath = remap(_pPath);
  _pAuthority = remap(_pAuthority);
  _pDecodedQueryParams = remap(_pDecodedQueryParams);
  remap(_headers);
}

void HttpRequestView::prefinalizeHttpResponse(HttpResponse& response, tracing::TelemetryContext& telemetryContext) {
  const http::StatusCode status = response.status();
  if (response.hasBodyHeaders() && !http::StatusCodeAllowsBody(status)) {
    // 1xx, 204 and 304 responses end at the empty line after their headers: a body set by the handler would be read by
    // the client as the start of the next response, and its Content-Length is forbidden (RFC 9110 §8.6). This also
    // holds for HEAD, whose Content-Length would otherwise announce the body of the dropped GET. A 205 has no content
    // either (RFC 9110 §15.3.6): its HTTP/1.1 finalization gives it a Content-Length of 0.
    response.removeBodyAndItsHeaders();
    return;
  }
  // A HEAD response goes through the same steps as the GET one, compression included: it carries the same headers (RFC
  // 9110 §9.3.2), its body being dropped when it is sent.
  if (status == http::StatusCodeNotFound && !response.hasBody()) {
    response.bodyStatic(k404NotFoundTemplate2, http::ContentTypeTextHtml);
  }

  const Encoding encoding = responsePossibleEncoding();

  if (response._opts.isAutomaticDirectCompression()) {
    // Compressed while the handler set it: the ETag may have been set after the body.
    response.weakenStrongETag();
    return;
  }
  // The Content-Range of a 206 describes the bytes of the content sent (RFC 9110 §14.4): it is never encoded.
  if (!response.hasBodyInMemory() || status == http::StatusCodePartialContent) {
    return;
  }
  if (encoding != Encoding::none) {
    const CompressResponseResult result = HttpCodec::TryCompressBody(*_pCompressionState, encoding, response);

    switch (result) {
      case CompressResponseResult::Uncompressed:
        return;
      case CompressResponseResult::Compressed:
        telemetryContext.counterAdd("aeronet.http_responses.compression.total", 1);
        return;
      case CompressResponseResult::ExceedsMaxRatio:
        telemetryContext.counterAdd("aeronet.http_responses.compression.exceeds_max_ratio_total", 1);
        break;
      default:
        assert(result == CompressResponseResult::Error);
        telemetryContext.counterAdd("aeronet.http_responses.compression.errors_total", 1);
        break;
    }
  }
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
  if (!_addVaryAcceptEncoding || !_pCompressionState->pCompressionConfig->addVaryAcceptEncodingToUncompressed) {
    return;
  }
  // Sent uncompressed (compression not shrinking it enough or failing, or no coding accepted), but compressed for a
  // client accepting a coding: the response is selected with Accept-Encoding too (RFC 9110 §12.5.5). The responses made
  // with makeResponse() for a client accepting no coding usually have the Vary line already, written with their body
  // headers.
  if (encoding != Encoding::none || (!response._opts.isVaryAcceptEncodingListed() &&
                                     HttpCodec::IsCompressible(*_pCompressionState->pCompressionConfig, response))) {
    response.headerAppendValueIfAbsent(http::Vary, http::AcceptEncoding);
  }
#endif
}

void HttpRequestView::finalizeBeforeHandlerCall(std::span<const PathParamCapture> pathParams) {
  // Populate path params map view from router captures
  ClearIfUsed(_pathParams);
  for (const auto& capture : pathParams) {
    _pathParams.emplace(capture.key, capture.value);
  }
  ClearIfUsed(_queryParams);
  for (const auto& [key, value] : queryParamsRange()) {
    _queryParams.insert_or_assign(key, value);
  }
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
namespace {

std::size_t PathParamKeysSize(const SvToSvMap& pathParams) noexcept {
  std::size_t keysSize = 0;
  for (const auto& [key, value] : pathParams) {
    keysSize += key.size();
  }
  return keysSize;
}

// Appends the path parameter names to 'storage' and makes them point there.
// PRECONDITION: the capacity of 'storage' is large enough for all of them, so that it is not reallocated meanwhile.
void UncheckedPinPathParamKeys(SvToSvMap& pathParams, RawChars& storage) {
  char* insertPtr = storage.data() + storage.size();
  for (auto& [key, value] : pathParams) {
    const char* keyBeg = insertPtr;
    insertPtr = Append(key, insertPtr);
    const_cast<std::string_view&>(key) = {keyBeg, key.size()};
  }
  storage.setEnd(insertPtr);
}

}  // namespace

void HttpRequestView::pinHeadStorage(RawChars& headBuffer) {
  if (_headPinned || _headSpanSize == 0) {
    return;
  }
  // The head is in the input buffer, not necessarily at its start (the requests pipelined before it may precede it).
  const char* oldBase = _pPath - pathOffsetInHead();
  headBuffer.clear();
  // A single allocation: the views remapped below must not be invalidated by a later reallocation.
  headBuffer.reserve(_headSpanSize + PathParamKeysSize(_pathParams));
  headBuffer.assign(oldBase, _headSpanSize);

  rebaseHeadViews(headBuffer.data());

  // The views set after the parsing of the head.
  const HeadViewsRemapper remap(reinterpret_cast<std::uintptr_t>(oldBase), _headSpanSize, headBuffer.data());
  remap(_trailers);
  remap(_pathParams);
  remap(_queryParams);

  // The path parameter names are owned by the router, that may be updated while the handler is suspended.
  UncheckedPinPathParamKeys(_pathParams, headBuffer);

  _headPinned = true;
}

void HttpRequestView::pinPathParamKeys(RawChars& storage) {
  storage.ensureAvailableCapacity(PathParamKeysSize(_pathParams));
  UncheckedPinPathParamKeys(_pathParams, storage);
}
#endif

void HttpRequestView::installAggregatedBodyBridge(AggregatedBodyContext& ctx) noexcept {
  if (_pBodyAccessBridge != nullptr) {
    return;
  }
  static constexpr BodyAccessBridge kAggregatedBodyBridge{
      [](HttpRequestView&, void* context) -> std::string_view {
        assert(context != nullptr);
        return static_cast<const AggregatedBodyContext*>(context)->body;
      },
      [](HttpRequestView&, void* context, std::size_t maxBytes) -> std::string_view {
        assert(context != nullptr);
        auto* bodyCtx = static_cast<AggregatedBodyContext*>(context);
        const std::size_t len = std::min(maxBytes, bodyCtx->body.size() - bodyCtx->offset);
        const std::string_view chunk(bodyCtx->body.data() + bodyCtx->offset, len);
        bodyCtx->offset += len;
        return chunk;
      },
      [](const HttpRequestView&, void* context) -> bool {
        assert(context != nullptr);
        const auto* bodyCtx = static_cast<const AggregatedBodyContext*>(context);
        return bodyCtx->offset < bodyCtx->body.size();
      },
  };
  ctx.body = _body;
  ctx.offset = 0;
  _pBodyAccessBridge = &kAggregatedBodyBridge;
  _pBodyAccessContext = &ctx;
}

void HttpRequestView::shrinkAndMaybeClear() {
  // we cannot simply rehash(0) for std::string_view maps because if the maps are not empty,
  // rehashing would call the hash function on the string_views, which may point to
  // deallocated memory if the connection buffer was shrunk. So we check the load factor and if it's low,
  // we clear the map to free memory.
  auto shrinkMap = [](auto& map) {
    if (!map.empty()) {
      if (map.load_factor() < 0.25F) {
        // Not '= {}', which would assign an empty initializer list and keep the memory.
        map = std::remove_reference_t<decltype(map)>{};
      }
    }
  };

  shrinkMap(_headers);
  shrinkMap(_trailers);
  shrinkMap(_pathParams);
}

#ifdef AERONET_ENABLE_HTTP2
void HttpRequestView::reset(std::size_t maxKeptBuckets) noexcept {
  for (SvToSvMap* pMap : {&_headers, &_trailers, &_pathParams, &_queryParams}) {
    if (pMap->bucket_count() > maxKeptBuckets) {
      *pMap = SvToSvMap{};
    }
  }
  _headers.clear();
  resetBodyState();

  _pPath = nullptr;
  _pAuthority = nullptr;
  _pScheme = nullptr;
  _pDecodedQueryParams = nullptr;
  _pGlobalHeaders = nullptr;
  _pRecycledBuffer = nullptr;
  _pConnectionInfo = nullptr;
  _pCompressionState = nullptr;
  _reqStart = {};
  _headSpanSize = 0;
  _traceSpan.reset();
  _pathLength = 0;
  _authorityLength = 0;
  _streamId = 0;
  _schemeLength = 0;
  _decodedQueryParamsLength = 0;
  _method = http::kMethodInvalid;
  _version = {};
  _responsePossibleEncoding = Encoding::none;
  _framingFields = 0;
  _addTrailerHeader = false;
  _addVaryAcceptEncoding = false;
  _connectionPersists = true;
  _doNotSendContentLengthHeader = false;
}
#endif

void HttpRequestView::end(http::StatusCode respStatusCode) noexcept {
  // End the span after response is finalized. Its duration is the one of the span: no attribute repeats it.
  if (_traceSpan) {
    _traceSpan->setAttribute("http.status_code", respStatusCode);
    _traceSpan->end();
    _traceSpan.reset();
  }
}

#ifdef AERONET_ENABLE_OPENSSL
std::string_view HttpRequestView::alpnProtocol() const noexcept {
  assert(_pConnectionInfo != nullptr);
  return _pConnectionInfo->tlsInfo.selectedAlpn();
}

std::string_view HttpRequestView::tlsCipher() const noexcept {
  assert(_pConnectionInfo != nullptr);
  return _pConnectionInfo->tlsInfo.negotiatedCipher();
}

std::string_view HttpRequestView::tlsVersion() const noexcept {
  assert(_pConnectionInfo != nullptr);
  return _pConnectionInfo->tlsInfo.negotiatedVersion();
}

std::string_view HttpRequestView::tlsPeerSubject() const noexcept {
  assert(_pConnectionInfo != nullptr);
  return _pConnectionInfo->tlsInfo.peerSubject();
}
#else
// Without OpenSSL, no connection is TLS.
std::string_view HttpRequestView::alpnProtocol() const noexcept { return {}; }

std::string_view HttpRequestView::tlsCipher() const noexcept { return {}; }

std::string_view HttpRequestView::tlsVersion() const noexcept { return {}; }

std::string_view HttpRequestView::tlsPeerSubject() const noexcept { return {}; }
#endif

std::string_view HttpRequestView::clientAddress() const noexcept {
  assert(_pConnectionInfo != nullptr);
  return _pConnectionInfo->clientAddress();
}

bool HttpRequestView::hasMoreBody() const {
  if (_bodyAccessMode == BodyAccessMode::Aggregated) {
    return false;
  }
  if (_pBodyAccessBridge == nullptr) {
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    // An async handler started before its body was readable: the server installs the aggregated bridge once it is.
    // Meanwhile, the request has more body, so that loops using hasMoreBody() and readBodyAsync() suspend correctly.
    return _pAsyncAwait != nullptr && _pAsyncAwait->needsBody;
#else
    return false;
#endif
  }
  return _pBodyAccessBridge->hasMore(*this, _pBodyAccessContext);
}

HttpResponse::Options HttpRequestView::makeResponseOptions(
    [[maybe_unused]] http::StatusCode statusCode, [[maybe_unused]] std::size_t bodySize,
    [[maybe_unused]] std::string_view contentType) const noexcept {
  HttpResponse::Options opts = makeResponseOptions();
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
  // For a client accepting no coding, a body compressed for a client accepting one: its Vary line is written with its
  // body headers (see addVaryAcceptEncodingToUncompressed, which the AddVaryAcceptEncoding option includes then).
  if (opts.isAddVaryAcceptEncoding() && _responsePossibleEncoding == Encoding::none &&
      HttpCodec::IsCompressible(*_pCompressionState->pCompressionConfig, statusCode, bodySize, contentType)) {
    opts.setVaryAcceptEncodingListed();
  }
#endif
  return opts;
}

HttpRequestView::BodyCompressionOutlook HttpRequestView::bodyCompressionOutlook(
    [[maybe_unused]] std::size_t bodySize, [[maybe_unused]] std::string_view contentType) const noexcept {
  BodyCompressionOutlook outlook;
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
  // The decisions of prefinalizeHttpResponse() for a 200 with this body in memory.
  const CompressionConfig& compressionConfig = *_pCompressionState->pCompressionConfig;
  if (HttpCodec::IsCompressible(compressionConfig, http::StatusCodeOK, bodySize, contentType)) {
    outlook.compressed = _responsePossibleEncoding != Encoding::none;
    outlook.varyAcceptEncoding =
        _addVaryAcceptEncoding && (outlook.compressed || compressionConfig.addVaryAcceptEncodingToUncompressed);
  }
#endif
  return outlook;
}

HttpResponse::Options HttpRequestView::makeResponseOptions() const noexcept {
  assert(_pCompressionState != nullptr);
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
  HttpResponse::Options opts(*_pCompressionState, _responsePossibleEncoding);
  // The event loop may build other responses with the same encoder while an async handler is suspended.
  if (_asyncHandler) {
    opts.setCompressBodyAtOnce();
  }
  // For a client accepting no coding, only used for the bodies that would be compressed for a client accepting one.
  if (_addVaryAcceptEncoding && (_responsePossibleEncoding != Encoding::none ||
                                 _pCompressionState->pCompressionConfig->addVaryAcceptEncodingToUncompressed)) {
    opts.addVaryAcceptEncoding();
  }
#else
  HttpResponse::Options opts;
#endif
  const bool isHttp10 = version() == http::HTTP_1_0;
  // The trailers of an HTTP/1.0 response are dropped (it cannot be chunked): none to announce, even for HEAD.
  if (_addTrailerHeader && !isHttp10) {
    opts.addTrailerHeader();
  }
  if (isHttp10 || !_connectionPersists) {
    opts.reserveConnectionLine(!_connectionPersists);
  }
  // The body of a HEAD response is dropped as soon as it is set, unless a content coding was negotiated: it is then
  // built like the GET one, as its Content-Length must be the length of the compressed body (RFC 9110 §8.6).
  if (method() == http::Method::HEAD && _responsePossibleEncoding == Encoding::none) {
    opts.setHeadMethod();
  }
#ifdef AERONET_ENABLE_HTTP2
  if (isHttp2() && _doNotSendContentLengthHeader) {
    opts.setDoNotSendContentLengthHeader();
  }
#endif
  opts.setPrepared();
  return opts;
}

bool HttpRequestView::decodePath(char* pathStart, char* pathEnd) {
  return decodePath(pathStart, SkipPlainPath(pathStart, pathEnd), pathEnd);
}

bool HttpRequestView::decodePath(char* pathStart, char* pPlainEnd, char* pathEnd) {
  const char* pathLast = pathEnd;
  _decodedQueryParamsLength = 0;
  if (pPlainEnd != pathEnd) {
    if (std::any_of(pPlainEnd, pathEnd, url::IsControlOrHash)) {
      return false;
    }
    char* questionMark = FindChar(pPlainEnd, pathEnd, '?');
    if (questionMark != pathEnd) {
      const char* paramsEnd = url::DecodeQueryParamsInPlace(questionMark + 1, pathEnd);
      _pDecodedQueryParams = questionMark + 1;
      _decodedQueryParamsLength = SafeCast<uint32_t>(paramsEnd - _pDecodedQueryParams);
    }
    // Strict decoding also rejects a decoded NUL (%00): C APIs (file system...) would truncate the path there, while
    // checks made on the full path (by middleware for instance) would see something else. A raw NUL has already been
    // rejected above with the other control characters. An encoded slash (%2F) is rejected too: decoded, it would be
    // routed as a path separator ("/a%2Fb" as "/a/b").
    pathLast = url::DecodeInPlace(pPlainEnd, questionMark);
  }
  if (pathLast == nullptr || pathStart == pathLast) {
    return false;
  }
  _pPath = pathStart;
  _pathLength = SafeCast<uint32_t>(pathLast - pathStart);
  return true;
}

}  // namespace aeronet
