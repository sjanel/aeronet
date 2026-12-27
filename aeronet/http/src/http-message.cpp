#include "aeronet/http-message.hpp"

#include <algorithm>
#include <bitset>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/char-hexadecimal-converter.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/compression-config.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/decimal-writer.hpp"
#include "aeronet/decompression-config.hpp"
#include "aeronet/direct-compression-mode.hpp"
#include "aeronet/embedded-payload.hpp"
#include "aeronet/encoder.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/file.hpp"
#include "aeronet/header-write.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/http-header-value-reverse-tokens-iterator.hpp"
#include "aeronet/http-header-view.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-message-common.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/memory-utils.hpp"
#include "aeronet/nchars.hpp"
#include "aeronet/ndigits.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/reserved-headers.hpp"
#include "aeronet/safe-cast.hpp"
#include "aeronet/search-crlf.hpp"
#include "aeronet/static-string-view-helpers.hpp"
#include "aeronet/string-trim.hpp"
#include "aeronet/string-view-size-only-sentinel.hpp"

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
#include "aeronet/encoder-result.hpp"
#endif

namespace aeronet {

namespace {

// Returns 'value' without its surrounding whitespace, throws std::invalid_argument if it is not a valid header value
// (in particular if it contains CR or LF, which would inject header lines).
constexpr std::string_view TrimmedValidHeaderValue(std::string_view value) {
  value = TrimOws(value);
  if (!http::IsValidHeaderValue(value)) [[unlikely]] {
    throw std::invalid_argument("HTTP header value is invalid");
  }
  return value;
}

[[noreturn]] void ThrowReservedResponseHeader(std::string_view headerName) {
  throw std::invalid_argument(
      std::string("reserved response header '").append(headerName).append("' cannot be set: aeronet manages it"));
}

// Refuses the header names that a request or a response sets through the library only: content-type (set with the
// body) and content-length, and for a response the other reserved headers (framing, connection management, date,
// http::IsReservedResponseHeader): a value set by the handler would contradict what the server writes (RFC 9112 §6.1,
// §9.6). Throws std::invalid_argument for them, and std::logic_error for a change of content-encoding once a body is
// set.
AERONET_ALWAYS_INLINE void CheckSettableHeader(LowerAsciiKey headerName, bool isRequest, bool hasBody) {
  // Fast path: most headers don't start with 'c'
  if (headerName.data()[0] == 'c') {
    if (hasBody && headerName == http::ContentEncoding) [[unlikely]] {
      throw std::logic_error("content-encoding cannot be changed with body already set");
    }
    if (headerName == http::ContentType) [[unlikely]] {
      throw std::invalid_argument("content-type header should be set with the body");
    }
    if (headerName == http::ContentLength) [[unlikely]] {
      throw std::invalid_argument("content-length header should be set with the body");
    }
  }
  if (!isRequest && http::IsReservedResponseHeader(headerName)) [[unlikely]] {
    ThrowReservedResponseHeader(headerName);
  }
}

// Refuses the header names that cannot be added to a message: an invalid or upper-case name, a reserved request header
// (http::IsReservedOrForbiddenRequestHeader) and the ones of CheckSettableHeader(). Throws std::invalid_argument for
// them, and std::logic_error for a change of content-encoding once a body is set.
AERONET_ALWAYS_INLINE void CheckAddableHeader(LowerAsciiKey headerName, bool isRequest, bool hasBody) {
  // In lower case too: an upper-case name, only asserted by LowerAsciiKey, would escape the reserved names checks.
  if (!http::IsValidLowerCaseHeaderName(headerName)) [[unlikely]] {
    throw std::invalid_argument("HTTP header name is invalid (a token, in lower case)");
  }
  if (isRequest && http::IsReservedOrForbiddenRequestHeader(headerName)) [[unlikely]] {
    throw std::invalid_argument("Cannot add reserved or forbidden header to HTTP request");
  }
  CheckSettableHeader(headerName, isRequest, hasBody);
}

}  // namespace

std::size_t HttpMessage::bodyLength() const noexcept {
  if (const auto* pFilePayload = filePayloadPtr(); pFilePayload != nullptr) {
    return static_cast<std::size_t>(pFilePayload->length);
  }
  return bodyInMemoryLength();
}

namespace {

struct HeaderSearchResult {
  // if nullptr, not found. It's different from valueBegin == valueEnd, which means found but empty value.
  const char* pValueBeg = nullptr;
  const char* pValueEnd = nullptr;
};

// Performs a linear search for the header 'key' in the headers block defined by flatHeaders.
// flatHeaders should start at the start of the first header, without any leading CRLF.
// flatHeaders should end immediately after the last header CRLF.
// flatHeaders is supposed to contain a valid (well-formed) flat array of header lines, with http::HeaderSep as key
// value separator, and http::CRLF as line separator. Returns {nullptr, nullptr} if the header is not found, or a value
// {valueFirst, valueLast} (may be empty) otherwise.
constexpr HeaderSearchResult HeadersLinearSearch(std::string_view flatHeaders, LowerAsciiKey key) noexcept {
  const auto* pEnd = flatHeaders.data() + flatHeaders.size();
  for (std::size_t headerNamePos = 0; headerNamePos < flatHeaders.size();) {
    if (flatHeaders.substr(headerNamePos).starts_with(key) &&
        flatHeaders.substr(headerNamePos + key.size()).starts_with(http::HeaderSep)) {
      const char* pValueBeg = flatHeaders.data() + headerNamePos + key.size() + http::HeaderSep.size();
      const char* pValueEnd = SearchCRLF(pValueBeg, pEnd);
      // well-formed buffer guarantees a real CRLF before end
      assert(pValueEnd != pEnd && pValueEnd[1] == '\n');
      return {pValueBeg, pValueEnd};
    }

    const char* pValueEnd = SearchCRLF(flatHeaders.data() + headerNamePos + http::HeaderSep.size(), pEnd);
    assert(pValueEnd != pEnd && pValueEnd[1] == '\n');

    headerNamePos = static_cast<decltype(headerNamePos)>(pValueEnd - flatHeaders.data()) + http::CRLF.size();
  }
  return {};
}

// Tells whether 'line', starting at the beginning of a header line, is a line of the header 'key'.
constexpr bool IsHeaderLineOf(std::string_view line, LowerAsciiKey key) noexcept {
  return line.starts_with(key) && line.substr(key.size()).starts_with(http::HeaderSep);
}

// Performs a linear search in reverse for the header 'key' in the headers block defined by flatHeaders.
// flatHeaders should start at the start of the first header, without any leading CRLF.
// flatHeaders should end immediately after the last header CRLF.
// Returns {nullptr, nullptr} if the header is not found, or a value {valueFirst, valueLast} (may be empty) otherwise.
constexpr HeaderSearchResult HeadersReverseLinearSearch(std::string_view flatHeaders, LowerAsciiKey key) noexcept {
  if (flatHeaders.empty()) {
    return {};
  }

  assert(flatHeaders.ends_with(http::CRLF));
  std::size_t lineEnd = flatHeaders.size() - http::CRLF.size();

  while (true) {
    const std::size_t previousEnd = flatHeaders.rfind(http::CRLF, lineEnd - 1U);
    const std::size_t lineStart = previousEnd == std::string_view::npos ? 0 : previousEnd + http::CRLF.size();
    const std::size_t valuePos = lineStart + key.size();

    if (flatHeaders.substr(lineStart).starts_with(key) && flatHeaders.substr(valuePos).starts_with(http::HeaderSep)) {
      const char* pValueBeg = flatHeaders.data() + valuePos + http::HeaderSep.size();
      return {pValueBeg, flatHeaders.data() + lineEnd};
    }

    if (previousEnd == std::string_view::npos) {
      return {};
    }
    lineEnd = previousEnd;
  }
}

}  // namespace

HttpMessage::HttpMessage(const HttpMessage& other) { copyFrom(other); }

HttpMessage& HttpMessage::operator=(const HttpMessage& other) {
  if (this != &other) [[likely]] {
    // Our payload lives in our buffer: it must go before the buffer is reused. From here, an allocation failure leaves
    // this message empty (as moved from), which is a valid state.
    destroyEmbeddedPayload();
    _data.clear();
    copyFrom(other);
  }
  return *this;
}

void HttpMessage::copyFrom(const HttpMessage& other) {
  assert(_data.empty() && !_opts.hasEmbeddedPayload());

  const std::size_t wireSize = other.wireDataSize();
  const bool hasPayload = other._opts.hasEmbeddedPayload();
  const std::size_t neededCapacity = wireSize + (hasPayload ? EmbeddedPayload::kMaxFootprint : 0UL);

  if (_data.capacity() < neededCapacity) {
    // No content to keep: a new block avoids the copy that a realloc would make. The old one is freed once allocated.
    _data = RawChars(neededCapacity);
  }

  if (hasPayload) {
    // The only step left that can throw, done before modifying anything.
    HttpPayload payloadCopy(*other.getHttpPayload());
    _data.unchecked_append(other._data.data(), wireSize);
    EmbeddedPayload::EmplaceNoRealloc(_data, std::move(payloadCopy));
  } else {
    _data.unchecked_append(other._data.data(), wireSize);
  }

  _posBitmap = other._posBitmap;
  _opts = other._opts;  // its embedded payload bit is set if and only if the payload was just installed
}

void HttpMessage::headerImpl(LowerAsciiKey key, std::string_view value) {
  const auto [first, last] = HeadersLinearSearch(headersFlatView(), key);
  if (first == nullptr) {
    headerAddLineImpl(key, value);
    return;
  }

  // The same checks as headerAddLineImpl(), but for the Host of a request, which may be replaced (another authority).
  if (!_opts.isHttpRequest() || key != http::Host) {
    CheckAddableHeader(key, _opts.isHttpRequest(), hasBodyHeaders());
  }

  overrideHeaderUnchecked(first, last, TrimmedValidHeaderValue(value));
}

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
struct HttpMessage::DirectCompressionPlan {
  enum class VaryAction : std::uint8_t { None, AddHeader, AppendValue };

  static constexpr std::string_view kVaryValueSep = ", ";

  [[nodiscard]] static DirectCompressionPlan Compute(HttpMessage& message, std::string_view contentTypeValue,
                                                     std::size_t newBodySize, BodySetContext context,
                                                     bool setInlineBody) {
    DirectCompressionPlan plan;
    const bool hadDirectCompression = message._opts.isAutomaticDirectCompression();
    // We do NOT use direct compression for captured bodies - they will be compressed at finalization if needed.
    // A HEAD message stores no body, so there is nothing to compress: a response to a HEAD request is only made one
    // when no content coding was negotiated (see HttpRequestView::makeResponseOptions()).
    const bool tryCompression = setInlineBody && (!message.hasContentEncoding() || hadDirectCompression) &&
                                message._opts.directCompressionPossible(newBodySize, contentTypeValue) &&
                                !message.isPartialContentResponse();
    plan.addEncodingHeaders = tryCompression && !message.hasContentEncoding();

    // invariant: if we had direct compression, we must have had content encoding, because it's forbidden to remove
    // content encoding header when body is set.
    assert(!hadDirectCompression || message.hasContentEncoding());

    plan.removeEncodingHeaders = hadDirectCompression && !tryCompression;

    // A body that would be compressed for a client accepting a coding (never a file): the response to a client
    // accepting none is selected with Accept-Encoding too, and varies on it (RFC 9110 §12.5.5).
    plan.identityVaries =
        context != BodySetContext::File &&
        message._opts.identityVariantVaries(newBodySize, contentTypeValue, context == BodySetContext::Inline) &&
        !message._opts.isVaryAcceptEncodingListed() && !message.hasContentEncoding() &&
        !message.isPartialContentResponse();

    assert(!plan.removeEncodingHeaders || (!plan.addEncodingHeaders && !plan.identityVaries));

    if (plan.addEncodingHeaders) {
      plan.extraSize +=
          http::HeaderSize(http::ContentEncoding.size(), GetEncodingStr(message._opts._pickedEncoding).size());
    }
    if ((plan.addEncodingHeaders && message._opts.isAddVaryAcceptEncoding()) || plan.identityVaries) {
      const auto [varyFirst, varyLast] = HeadersLinearSearch(message.headersFlatView(), http::Vary);
      if (varyFirst == nullptr) {
        plan.varyAction = VaryAction::AddHeader;
        plan.extraSize += http::HeaderSize(http::Vary.size(), http::AcceptEncoding.size());
      } else if (!http::HeaderValueListContainsCIOrWildcard(std::string_view(varyFirst, varyLast),
                                                            http::AcceptEncoding)) {
        plan.varyAction = VaryAction::AppendValue;
        plan.extraSize += http::AcceptEncoding.size() + kVaryValueSep.size();
      }
    }
    // do not remove the space taken by content encoding and vary headers when removing content encoding to keep code
    // simple, but could be added if we want to be more aggressive on saving space when switching from compressed to
    // uncompressed response

    // only reserve body size if not captured (so inline) and not head
    if (setInlineBody) {
      if (tryCompression) {
        CompressionState& compressionState = *message._opts._pCompressionState;
        EncoderContext& encoderCtx = *compressionState.makeContext(message._opts._pickedEncoding);
        plan.extraSize += encoderCtx.minEncodeChunkCapacity(newBodySize);
      } else {
        plan.extraSize += newBodySize;
      }
    } else {
      // A payload (captured body, file or HEAD size-only) will be embedded right after the head: reserve its storage
      // now to avoid a second reallocation (and a possible bad_alloc once the headers are already written).
      plan.extraSize += EmbeddedPayload::kMaxFootprint;
    }

    return plan;
  }

  static void ApplyForNewBody(const DirectCompressionPlan& plan, HttpMessage& message) {
    // No body headers yet: the encoding headers are appended, before the body headers written below.
    assert(!plan.removeEncodingHeaders);  // only a previous direct compression has encoding headers to remove
    if (plan.varyAction == VaryAction::AddHeader) {
      message.headerAddLineUnchecked(http::Vary, http::AcceptEncoding);
    } else if (plan.varyAction == VaryAction::AppendValue) {
      message.headerAppendValueImpl(http::Vary, http::AcceptEncoding, kVaryValueSep);
    }
    if (plan.addEncodingHeaders) {
      message.headerAddLineUnchecked(http::ContentEncoding, GetEncodingStr(message._opts._pickedEncoding));
    }
  }

  static void PrepareExistingBody(const DirectCompressionPlan& plan, HttpMessage& message, uint64_t bodyStart) {
    if (plan.removeEncodingHeaders || plan.varyAction == VaryAction::AppendValue) {
      // Drop the old inline body (it is replaced) so that the header changes below do not move it around.
      message._data.setSize(bodyStart);
      if (plan.removeEncodingHeaders) {
        message.removeContentEncodingHeaders();
      } else {
        message.headerAppendValueImpl(http::Vary, http::AcceptEncoding, kVaryValueSep);
      }
    }
  }

  [[nodiscard]] static char* WriteReplacingHeaders(const DirectCompressionPlan& plan, const HttpMessage& message,
                                                   char* pData) {
    if (plan.varyAction == VaryAction::AddHeader) {
      pData = WriteCRLFHeader(http::Vary, http::AcceptEncoding, pData);
    }
    if (plan.addEncodingHeaders) {
      pData = WriteCRLFHeader(http::ContentEncoding, GetEncodingStr(message._opts._pickedEncoding), pData);
    }
    return pData;
  }

  static void CommitOptions(const DirectCompressionPlan& plan, HttpMessage& message) noexcept {
    if (plan.addEncodingHeaders) {
      message._opts.setHasContentEncoding();
      message._opts.setAutomaticDirectCompression();
    }
    if (plan.identityVaries) {
      message._opts.setVaryAcceptEncodingListed();
    }
  }

  std::size_t extraSize{0};
  VaryAction varyAction{VaryAction::None};
  bool addEncodingHeaders{false};
  bool removeEncodingHeaders{false};
  bool identityVaries{false};
};
#else
struct HttpMessage::DirectCompressionPlan {
  [[nodiscard]] static constexpr DirectCompressionPlan Compute(HttpMessage&, std::string_view, std::size_t newBodySize,
                                                               BodySetContext, bool setInlineBody) noexcept {
    // Only reserve body size if not captured (so inline) and not HEAD; otherwise reserve embedded payload storage right
    // after the head to avoid a second reallocation (and a possible bad_alloc once the headers are already written).
    return DirectCompressionPlan{setInlineBody ? newBodySize : EmbeddedPayload::kMaxFootprint};
  }

  static constexpr void ApplyForNewBody(const DirectCompressionPlan&, HttpMessage&) noexcept {}
  static constexpr void PrepareExistingBody(const DirectCompressionPlan&, HttpMessage&, uint64_t) noexcept {}
  [[nodiscard]] static constexpr char* WriteReplacingHeaders(const DirectCompressionPlan&, const HttpMessage&,
                                                             char* pData) noexcept {
    return pData;
  }
  static constexpr void CommitOptions(const DirectCompressionPlan&, HttpMessage&) noexcept {}

  std::size_t extraSize;
};
#endif

void HttpMessage::setBodyHeaders(std::string_view contentTypeValue, std::size_t newBodySize, BodySetContext context) {
  if (trailersSize() != 0) [[unlikely]] {
    throw std::logic_error("Cannot set body after the first trailer");
  }

  // Not based on bodyLength(): an empty file payload has a zero length but its body headers must be replaced.
  const bool hadBody = hasBodyHeaders();
  if (newBodySize == 0) {
    if (hadBody) {
      removeBodyAndItsHeaders();
    }
    return;
  }

  contentTypeValue = CheckContentType(contentTypeValue);

  const bool setInlineBody = context == BodySetContext::Inline && !isHead();
  const DirectCompressionPlan plan =
      DirectCompressionPlan::Compute(*this, contentTypeValue, newBodySize, context, setInlineBody);

  std::size_t neededNewSize = http::HeaderSize(http::ContentType.size(), contentTypeValue.size()) + plan.extraSize;
  if (_opts.sendContentLengthHeader()) {
    neededNewSize += http::HeaderSize(http::ContentLength.size(), nchars(newBodySize));
  }

  char* pData;
  if (!hadBody) {
    _data.ensureAvailableCapacityExponential(neededNewSize);
    DirectCompressionPlan::ApplyForNewBody(plan, *this);
    pData = WriteHeader(http::ContentType, contentTypeValue, _data.data() + bodyStartPos() - http::CRLF.size());
  } else {
    const uint64_t bodyStart = bodyStartPos();
    const uint64_t oldContentTypeAndLengthSize =
        bodyStart - static_cast<uint64_t>(getContentTypeHeaderLinePtr() - _data.data()) - http::DoubleCRLF.size();
    const uint64_t oldBodyLenInlined = inlinedBodyAndTrailersLen();

    destroyEmbeddedPayload();

    if (neededNewSize > oldContentTypeAndLengthSize + oldBodyLenInlined) {
      _data.ensureAvailableCapacityExponential(neededNewSize - oldContentTypeAndLengthSize - oldBodyLenInlined);
    }
    DirectCompressionPlan::PrepareExistingBody(plan, *this, bodyStart);
    // Rewrite the body headers from the start of the old Content-Type line, preceded by the new encoding headers (body
    // headers stay last).
    pData = DirectCompressionPlan::WriteReplacingHeaders(plan, *this, getContentTypeHeaderLinePtr());
    pData = WriteCRLFHeader(http::ContentType, contentTypeValue, pData);
  }
  DirectCompressionPlan::CommitOptions(plan, *this);
  if (_opts.sendContentLengthHeader()) {
    pData = WriteCRLFHeader(http::ContentLength, newBodySize, pData);
  }
  pData = AppendFixed<http::DoubleCRLF>(pData);
  setBodyStartPosAndDataEnd(pData);
}

void HttpMessage::setBodyInternal(std::string_view newBody) {
  if (isHead()) {
    return;
  }

  const auto bodySz = inlinedBodyAndTrailersLen();

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
  if (_opts.isAutomaticDirectCompression()) {
    assert(!newBody.empty());

    _data.setSize(bodyStartPos());

    appendEncodedInlineOrThrow(newBody);
    if (_opts.compressesBodyAtOnce()) {
      finalizeInlineBody();
    }
    return;
  }
#endif

  const int64_t diff = static_cast<int64_t>(newBody.size()) - static_cast<int64_t>(bodySz);

  // Capacity should already have been ensured in setBodyHeaders
  assert(static_cast<int64_t>(_data.size()) + diff >= 0);
  assert(static_cast<uint64_t>(static_cast<int64_t>(_data.size()) + diff) <= _data.capacity());

  // should not point to internal memory
  assert(newBody.empty() || newBody.data() <= _data.data() || newBody.data() > _data.end());

  _data.adjustSize(diff);
  Copy(newBody, _data.data() + bodyStartPos());
}

void HttpMessage::bodyAppendImpl(std::string_view body, std::string_view contentType) {
  if (body.empty()) {
    return;
  }
  if (hasBodyFile()) [[unlikely]] {
    throw std::logic_error("Cannot append to a captured file body");
  }

  if (!hasBodyHeaders()) {
    if (contentType.empty()) {
      contentType = http::ContentTypeTextPlain;
    }
    if (_opts.compressesBodyAtOnce()) {
      // More may be appended: the body is compressed whole when the message is sent.
      setUncompressedBody(body, contentType);
    } else {
      bodyImpl(body, contentType);
    }
    return;
  }

  prepareBodyAppend(contentType);

  const std::size_t oldBodyLen = bodyLength();
  const std::size_t newBodyLen = oldBodyLen + body.size();
  const bool capturedBody = hasBodyCaptured();

  int64_t neededCapacity = bodyHeadersGrowth(oldBodyLen, newBodyLen, contentType);
  if (!capturedBody) {
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
    if (_opts.isAutomaticDirectCompression()) {
      assert(_opts._pCompressionState != nullptr);
      CompressionState& compressionState = *_opts._pCompressionState;
      EncoderContext& encoderCtx = *compressionState.context(_opts._pickedEncoding);

      neededCapacity += static_cast<int64_t>(encoderCtx.minEncodeChunkCapacity(body.size()));
    } else {
      neededCapacity += static_cast<int64_t>(body.size());
    }
#else
    neededCapacity += static_cast<int64_t>(body.size());
#endif
  }

  HeadGrowthManager headGrowthManager(*this, neededCapacity);

  if (!contentType.empty()) {
    replaceHeaderValueNoRealloc(getContentTypeValuePtr(), contentType);
  }
  replaceContentLengthValueNoRealloc(newBodyLen);

  if (isHead()) {
    // A HEAD body is never inlined: it is always the size-only payload, currently extracted by the guard.
    HttpPayload* pPayload = headGrowthManager.extractedPayload();
    assert(pPayload->isSizeOnly());
    *pPayload = HttpPayload(SvSizeOnlyView(newBodyLen));
  } else if (capturedBody) {
    headGrowthManager.extractedPayload()->append(body);
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
  } else if (_opts.isAutomaticDirectCompression()) {
    appendEncodedInlineOrThrow(body);
#endif
  } else {
    _data.unchecked_append(body);
  }
}

int64_t HttpMessage::bodyHeadersGrowth(std::size_t oldBodyLen, std::size_t newBodyLen,
                                       std::string_view newContentType) {
  int64_t growth = 0;
  if (_opts.sendContentLengthHeader()) {
    growth = static_cast<int64_t>(nchars(newBodyLen)) - static_cast<int64_t>(nchars(oldBodyLen));
  }
  if (!newContentType.empty()) {
    const std::size_t oldContentTypeValueSize =
        static_cast<std::size_t>(getContentTypeEndValuePtr() - getContentTypeValuePtr());

    growth += static_cast<int64_t>(newContentType.size()) - static_cast<int64_t>(oldContentTypeValueSize);
  }
  return growth;
}

void HttpMessage::bodyCapturedAppend(std::size_t maxLen, HttpPayload::WriterRef writer, std::string_view contentType) {
  if (hasBodyFile()) [[unlikely]] {
    throw std::logic_error("Cannot append to a captured file body");
  }
  bodyPrecheckContentType(contentType);

  // A captured payload is never empty, so its body headers are present. It is never directly compressed (only at
  // finalization), and a HEAD body is a size-only payload instead.
  assert(hasBodyCaptured() && !isHead() && !_opts.isAutomaticDirectCompression());

  const std::size_t oldBodyLen = bodyLength();
  HeadGrowthManager headGrowthManager(*this, bodyHeadersGrowth(oldBodyLen, oldBodyLen + maxLen, contentType));

  const std::size_t written = headGrowthManager.extractedPayload()->append(maxLen, writer);

  // Headers are only updated once the writer returned: if it throws, the message is left unchanged.
  if (!contentType.empty()) {
    replaceHeaderValueNoRealloc(getContentTypeValuePtr(), contentType);
  }
  replaceContentLengthValueNoRealloc(oldBodyLen + written);
}

void HttpMessage::fileImpl(File fileObj, std::size_t offset, std::size_t length, std::string_view contentType) {
  if (!fileObj) {
    throw std::invalid_argument("file requires an opened file");
  }
  const std::size_t fileSize = fileObj.size();
  if (fileSize < offset) {
    throw std::invalid_argument("file offset exceeds file size");
  }
  const std::size_t resolvedLength = length == 0 ? (fileSize - offset) : length;
  if (fileSize < offset + resolvedLength) {
    throw std::invalid_argument("file length exceeds file size");
  }
  if (contentType.empty()) {
    contentType = fileObj.detectedContentType();
  }

  // If file is empty, we emit on purpose Content-Length: 0 and no body.
  // This is to distinguish an empty file response from a response with no body at all.
  // This is valid per HTTP semantics.
  setBodyHeaders(contentType, std::max(static_cast<std::size_t>(1), resolvedLength), BodySetContext::File);
  if (resolvedLength == 0 && _opts.sendContentLengthHeader()) {
    // we need to reset the '1' char to the real 0 size of the empty file that was written above
    *getLastHeaderValuePtr() = '0';
  }

  setBodyInternal(std::string_view());
  setEmbeddedPayload(HttpPayload(FilePayload(std::move(fileObj), offset, resolvedLength)));
}

const File* HttpMessage::fileImpl() const noexcept {
  if (_opts.hasEmbeddedPayload()) {
    const HttpPayload* pPayload = getHttpPayload();
    const auto* pFilePayload = pPayload->getIfFilePayload();
    return pFilePayload == nullptr ? nullptr : &pFilePayload->file;
  }
  return nullptr;
}

std::string_view HttpMessage::bodyInMemory() const noexcept {
  if (_opts.hasEmbeddedPayload()) {
    const HttpPayload* pPayload = getHttpPayload();
    if (!pPayload->hasCapturedBody()) {
      return {};  // file payload: the bytes after the head are the payload object itself
    }
    std::string_view ret = pPayload->view();
    ret.remove_suffix(trailersSize());
    return ret;
  }
  std::string_view ret{_data.begin() + bodyStartPos(), _data.end()};
  ret.remove_suffix(trailersSize());
  return ret;
}

bool HttpMessage::hasTrailer(LowerAsciiKey key) const noexcept {
  return HeadersLinearSearch(trailersFlatView(), key).pValueBeg != nullptr;
}

std::optional<std::string_view> HttpMessage::trailerValue(LowerAsciiKey key) const noexcept {
  const auto [first, last] = HeadersLinearSearch(trailersFlatView(), key);
  if (first == nullptr) {
    return std::nullopt;
  }
  return std::string_view(first, last);
}

bool HttpMessage::hasHeader(LowerAsciiKey key) const noexcept {
  return HeadersLinearSearch(headersFlatView(), key).pValueBeg != nullptr;
}

std::optional<std::string_view> HttpMessage::headerValue(LowerAsciiKey key) const noexcept {
  const auto [first, last] = HeadersLinearSearch(headersFlatView(), key);
  if (first == nullptr) {
    return std::nullopt;
  }
  return std::string_view(first, last);
}

[[nodiscard]] std::string_view HttpMessage::headerValueOrEmpty(LowerAsciiKey key) const noexcept {
  const auto [first, last] = HeadersLinearSearch(headersFlatView(), key);
  return {first, last};
}

void HttpMessage::reserve(std::size_t capacity) {
  const std::size_t currentSize = wireDataSize();
  if (currentSize < capacity) {
    HeadGrowthManager headGrowthManager(*this, SafeCast<int64_t>(capacity - currentSize),
                                        HeadGrowthManager::GrowthStrategy::Exact);
  }
}

void HttpMessage::headerAddLineImpl(LowerAsciiKey key, std::string_view value) {
  CheckAddableHeader(key, _opts.isHttpRequest(), hasBodyHeaders());

  headerAddLineUnchecked(key, TrimmedValidHeaderValue(value));

  if (key == http::ContentEncoding) {
    _opts.setHasContentEncoding();
  }
}

void HttpMessage::headerInlineAddLineErased(LowerAsciiKey key, std::size_t maxValueLen, HttpPayload::WriterRef writer) {
  if (hasBodyHeaders()) [[unlikely]] {
    throw std::logic_error("headerInlineAddLine cannot be called once a body is set");
  }
  CheckAddableHeader(key, _opts.isHttpRequest(), false);

  // Without body headers, there is no body, trailers nor embedded payload: the head ends the buffer. The name replaces
  // its final CRLF, the CRLF before it starting the new line.
  assert(!_opts.hasEmbeddedPayload() && _data.size() == bodyStartPos());
  _data.ensureAvailableCapacityExponential(http::HeaderSize(key.size(), maxValueLen));

  // Past the end of the buffer: the message is only modified once the value is written and validated.
  char* pValue = _data.end() + key.size();
  const std::size_t written = writer(pValue);
  assert(written <= maxValueLen);

  const std::string_view value = TrimmedValidHeaderValue(std::string_view(pValue, written));
  if (value.data() != pValue) [[unlikely]] {
    std::memmove(pValue, value.data(), value.size());  // written with leading whitespace
  }

  CopyFixed<http::HeaderSep>(Append(key, _data.end() - http::CRLF.size()));
  CopyFixed<http::DoubleCRLF>(pValue + value.size());

  const std::size_t lineSize = http::HeaderSize(key.size(), value.size());
  _data.addSize(lineSize);
  adjustBodyStart(static_cast<int64_t>(lineSize));

  if (key == http::ContentEncoding) {
    _opts.setHasContentEncoding();
  }
}

void HttpMessage::headerAddLineUnchecked(LowerAsciiKey key, std::string_view value) {
  assert(IsOwsTrimmed(value));
  const std::size_t headerLineSize = http::HeaderSize(key.size(), value.size());

  // Must be evaluated before the guard, which temporarily extracts any embedded (e.g. file) payload.
  // Not based on bodyLength(): an empty file payload, or a direct compression that has not produced any output yet,
  // have a zero length but their body headers must stay last.
  const bool hasBodyHeaders = this->hasBodyHeaders();

  HeadGrowthManager headGrowthManager(*this, static_cast<int64_t>(headerLineSize));

  char* pData;
  if (hasBodyHeaders) {
    // We want to keep Content-Type and Content-Length together with the body (we use this property for optimization)
    // so we insert new headers before them. Of course, this code has a runtime cost, but it should be discouraged to
    // add headers after setting the body, so we can consider this as a 'slow' path.
    pData = getContentTypeHeaderLinePtr() + http::CRLF.size();
    std::memmove(pData + headerLineSize, pData, static_cast<std::size_t>(_data.end() - pData));
  } else {
    pData = _data.data() + bodyStartPos() - http::CRLF.size();
    CopyFixed<http::CRLF>(pData + headerLineSize);
  }
  WriteHeaderCRLF(key, value, pData);

  _data.addSize(headerLineSize);

  adjustBodyStart(static_cast<int64_t>(headerLineSize));
}

void HttpMessage::overrideHeaderUnchecked(const char* oldValueFirst, const char* oldValueLast,
                                          std::string_view newValue) {
  const std::size_t oldHeaderValueSz = static_cast<std::size_t>(oldValueLast - oldValueFirst);
  const int64_t diff = static_cast<int64_t>(newValue.size()) - static_cast<int64_t>(oldHeaderValueSz);
  const std::size_t valuePos = static_cast<std::size_t>(oldValueFirst - _data.data());

  HeadGrowthManager headGrowthManager(*this, diff);

  char* valueFirst = _data.data() + valuePos;

  std::memmove(valueFirst + newValue.size(), valueFirst + oldHeaderValueSz, _data.size() - valuePos - oldHeaderValueSz);
  Copy(newValue, valueFirst);

  _data.adjustSize(diff);

  adjustBodyStart(diff);
}

void HttpMessage::headerAppendValueImpl(LowerAsciiKey key, std::string_view value, std::string_view sep) {
  const auto [first, last] = HeadersLinearSearch(headersFlatView(), key);
  if (first == nullptr) {
    headerAddLineImpl(key, value);
    return;
  }

  // The same checks as headerAddLineImpl(): the Host of a request, which holds a single value, refuses one more.
  CheckAddableHeader(key, _opts.isHttpRequest(), hasBodyHeaders());

  value = TrimOws(value);
  if (value.empty()) {
    // nothing to append; avoids dangling/whitespace-terminated separator.
    // RFC 9113 §8.2.1: 'A field value MUST NOT start or end with an ASCII whitespace character'
    return;
  }

  if (!http::IsValidHeaderValue(value)) [[unlikely]] {
    throw std::invalid_argument("HTTP header value is invalid");
  }
  if (!http::IsValidHeaderValue(sep)) [[unlikely]] {
    throw std::invalid_argument("HTTP header value separator is invalid");
  }

  appendHeaderValueUnchecked(last, value, sep);
}

void HttpMessage::headerAppendValueIfAbsentImpl(LowerAsciiKey key, std::string_view value) {
  // A reserved or invalid header name throws even when the header already has the value.
  CheckAddableHeader(key, _opts.isHttpRequest(), hasBodyHeaders());
  value = TrimOws(value);
  if (!value.empty()) {
    const auto listContains =
        key == http::Vary ? http::HeaderValueListContainsCIOrWildcard : http::HeaderValueListContainsCI;
    // A list split over several lines is a single list (RFC 9110 §5.3).
    for (const http::HeaderView header : headers()) {
      if (header.name == key && listContains(header.value, value)) {
        return;
      }
    }
  }
  headerAppendValueImpl(key, value);
}

void HttpMessage::appendHeaderValueUnchecked(const char* valueLast, std::string_view value, std::string_view sep) {
  const std::size_t extraLen = sep.size() + value.size();
  const std::size_t insertOffset = static_cast<std::size_t>(valueLast - _data.data());

  HeadGrowthManager headGrowthManager(*this, static_cast<int64_t>(extraLen));

  const std::size_t tailLen = _data.size() - insertOffset;
  char* pData = _data.data() + insertOffset;

  std::memmove(pData + extraLen, pData, tailLen);

  pData = Append(sep, pData);
  Copy(value, pData);
  _data.addSize(extraLen);
  adjustBodyStart(static_cast<int64_t>(extraLen));
}

void HttpMessage::eraseHeaderLine(std::string_view key, const char* valueFirst, const char* valueLast) {
  const std::size_t lineSize = http::HeaderSize(key.size(), static_cast<std::size_t>(valueLast - valueFirst));
  const std::size_t lineEndPos = static_cast<std::size_t>(valueLast - _data.data()) + http::CRLF.size();
  const std::size_t destPos = static_cast<std::size_t>(valueFirst - _data.data()) - key.size() - http::HeaderSep.size();
  const int64_t bodyShift = -static_cast<int64_t>(lineSize);

  // Offsets are used after the guard, which may reallocate the buffer when an embedded payload is extracted.
  HeadGrowthManager headGrowthManager(*this, bodyShift);

  std::memmove(_data.data() + destPos, _data.data() + lineEndPos, _data.size() - lineEndPos);
  _data.setSize(_data.size() - lineSize);
  adjustBodyStartNoCheck(bodyShift);
}

void HttpMessage::weakenStrongETag() {
  const auto [first, last] = HeadersLinearSearch(headersFlatView(), http::ETag);
  // A strong entity-tag is an opaque-tag (a quoted string), a weak one starts with W/ (RFC 9110 §8.8.3).
  if (first != last && *first == '"') {
    appendHeaderValueUnchecked(first, http::WeakETagPrefix, {});
  }
}

bool HttpMessage::isPartialContentResponse() const noexcept {
  return !_opts.isHttpRequest() && std::memcmp(_data.data() + http::HTTP11SPSv.size(), "206", http::StatusCodeLen) == 0;
}

void HttpMessage::removeContentEncodingHeaders() {
  const auto [first, last] = HeadersReverseLinearSearch(headersFlatView(), http::ContentEncoding);
  assert(first != nullptr);
  eraseHeaderLine(http::ContentEncoding, first, last);
  _opts.resetHasContentEncoding();
  _opts.resetAutomaticDirectCompression();
  if (_opts.isAddVaryAcceptEncoding()) {
    headerRemoveValueImpl(http::Vary, http::AcceptEncoding);
  }
}

void HttpMessage::headerRemoveLineImpl(LowerAsciiKey key) {
  // Content-Type and Content-Length are managed with the body: they cannot be removed separately from it.
  if (key == http::ContentType || key == http::ContentLength) {
    return;
  }
  const auto [first, last] = HeadersReverseLinearSearch(headersFlatView(), key);
  if (first == nullptr) {
    return;
  }

  if (key == http::ContentEncoding) {
    if (hasBodyHeaders()) {
      throw std::logic_error("Cannot remove Content-Encoding header when message has body");
    }
    _opts.resetHasContentEncoding();
  }

  if (_opts.isHttpRequest() && key == http::Host) {
    throw std::invalid_argument("Cannot remove Host header from HTTP request");
  }

  eraseHeaderLine(key, first, last);
}

void HttpMessage::headerRemoveAllLinesImpl(LowerAsciiKey key) {
  // Same rules as headerRemoveLineImpl for the headers managed with the body.
  if (key == http::ContentType || key == http::ContentLength) {
    return;
  }
  const std::string_view flatHeaders = headersFlatView();
  const auto [first, last] = HeadersLinearSearch(flatHeaders, key);
  if (first == nullptr) {
    return;
  }

  if (key == http::ContentEncoding) {
    if (hasBodyHeaders()) {
      throw std::logic_error("Cannot remove Content-Encoding header when message has body");
    }
    _opts.resetHasContentEncoding();
  }

  if (_opts.isHttpRequest() && key == http::Host) {
    throw std::invalid_argument("Cannot remove Host header from HTTP request");
  }

  // Positions instead of pointers: the guard may relocate the buffer when an embedded payload is extracted.
  const std::size_t headersEndPos = static_cast<std::size_t>(flatHeaders.data() + flatHeaders.size() - _data.data());
  // The kept bytes are moved down to writePos. keepPos is the start of the kept bytes not moved yet.
  std::size_t writePos = static_cast<std::size_t>(first - _data.data()) - key.size() - http::HeaderSep.size();
  std::size_t keepPos = static_cast<std::size_t>(last - _data.data()) + http::CRLF.size();

  HeadGrowthManager headGrowthManager(*this, 0);

  char* pData = _data.data();
  for (std::size_t linePos = keepPos; linePos != headersEndPos;) {
    const char* pLineEnd = SearchCRLF(pData + linePos, pData + headersEndPos);
    assert(pLineEnd != pData + headersEndPos && pLineEnd[1] == '\n');
    const std::size_t nextLinePos = static_cast<std::size_t>(pLineEnd - pData) + http::CRLF.size();
    if (IsHeaderLineOf(std::string_view(pData + linePos, nextLinePos - linePos), key)) {
      // Move the lines kept since the previous removed line at once.
      std::memmove(pData + writePos, pData + keepPos, linePos - keepPos);
      writePos += linePos - keepPos;
      keepPos = nextLinePos;
    }
    linePos = nextLinePos;
  }

  // The last kept header lines, the end of the head and the inline body (with its trailers), in a single move.
  const std::size_t removedSize = keepPos - writePos;
  std::memmove(pData + writePos, pData + keepPos, _data.size() - keepPos);
  _data.setSize(_data.size() - removedSize);
  adjustBodyStartNoCheck(static_cast<uint64_t>(-static_cast<int64_t>(removedSize)));
}

void HttpMessage::headerRemoveValueImpl(LowerAsciiKey key, std::string_view value, std::string_view sep) {
  if (sep.empty()) [[unlikely]] {
    throw std::invalid_argument("Separator cannot be empty when removing a header value");
  }
  // Same rules as headerRemoveLineImpl for the headers managed with the body.
  if (key == http::ContentType || key == http::ContentLength) {
    return;
  }
  const auto [first, last] = HeadersReverseLinearSearch(headersFlatView(), key);
  if (first == nullptr) {
    return;
  }

  if (key == http::ContentEncoding && hasBodyHeaders()) {
    throw std::logic_error("Cannot remove Content-Encoding header value when message has body");
  }

  if (_opts.isHttpRequest() && key == http::Host) {
    throw std::invalid_argument("Cannot remove Host header value from HTTP request");
  }

  value = TrimOws(value);  // same normalization as headerAppendValueImpl

  const std::string_view headerValue(first, last);
  if (value == headerValue) {
    // value matches the whole header value, we remove the whole header line
    if (key == http::ContentEncoding) {
      _opts.resetHasContentEncoding();
    }
    eraseHeaderLine(key, first, last);
    return;
  }

  const char* removeFirst = nullptr;
  const char* removeLast = nullptr;

  if (value.empty()) {
    // Remove one separator adjacent to an empty token. A separator between two non-empty tokens is left alone.
    for (const char* it = std::search(first, last, sep.begin(), sep.end()); it != last;
         it = std::search(it + sep.size(), last, sep.begin(), sep.end())) {
      const char* after = it + sep.size();
      if (it == first || after == last ||
          (static_cast<std::size_t>(last - after) >= sep.size() && std::equal(sep.begin(), sep.end(), after))) {
        removeFirst = it;
        removeLast = after;
        break;
      }
    }
  } else {
    for (const char* it = std::search(first, last, value.begin(), value.end()); it != last;
         it = std::search(it + value.size(), last, value.begin(), value.end())) {
      const char* after = it + value.size();
      const bool startsToken = it == first || (static_cast<std::size_t>(it - first) >= sep.size() &&
                                               std::equal(sep.begin(), sep.end(), it - sep.size()));
      const bool endsToken = after == last || (static_cast<std::size_t>(last - after) >= sep.size() &&
                                               std::equal(sep.begin(), sep.end(), after));
      if (!startsToken || !endsToken) {
        continue;  // substring of a longer token
      }
      // whole-value match was handled above, so at least one neighbour separator exists
      removeFirst = it == first ? it : it - sep.size();
      removeLast = it == first ? after + sep.size() : after;
      break;
    }
  }

  if (removeFirst == nullptr) {
    return;
  }

  const std::size_t removeFirstPos = static_cast<std::size_t>(removeFirst - _data.data());
  const std::size_t removeLastPos = static_cast<std::size_t>(removeLast - _data.data());
  const int64_t bodyShift = -static_cast<int64_t>(removeLastPos - removeFirstPos);

  // Offsets are used after the guard, which may reallocate the buffer when an embedded payload is extracted.
  HeadGrowthManager headGrowthManager(*this, bodyShift);

  std::memmove(_data.data() + removeFirstPos, _data.data() + removeLastPos, _data.size() - removeLastPos);
  _data.setSize(_data.size() - (removeLastPos - removeFirstPos));
  adjustBodyStartNoCheck(bodyShift);
}

void HttpMessage::finalizeHeadersAndBody() {
  if (hasBodyToFinalize()) {
    finalizeInlineBody();
  }
}

[[nodiscard]] std::string_view HttpMessage::trailerValueOrEmpty(LowerAsciiKey key) const noexcept {
  const auto [first, last] = HeadersLinearSearch(trailersFlatView(), key);
  return {first, last};
}

void HttpMessage::trailerAddLineImpl(LowerAsciiKey name, std::string_view value) {
  if (!http::IsValidLowerCaseHeaderName(name)) [[unlikely]] {
    throw std::invalid_argument("Invalid trailer header name (a token, in lower case)");
  }
  // RFC 9110 §6.5.1: a sender MUST NOT generate a trailer field that framing, routing, authentication or the content
  // metadata need before the content.
  if (http::IsForbiddenTrailerHeader(name)) [[unlikely]] {
    throw std::invalid_argument("This field is not allowed in trailers");
  }
  value = TrimOws(value);
  if (!http::IsValidHeaderValue(value)) [[unlikely]] {
    throw std::invalid_argument("HTTP header value is invalid");
  }
  if (!hasBodyInMemory() && !_opts.isAutomaticDirectCompression()) [[unlikely]] {
    throw std::logic_error("Trailers must be added after a non empty body is set");
  }

  /*

  Example of a full HTTP/1.1 response with chunked transfer encoding and trailers:

  HTTP/1.1 200 OK\r\n
  Date: Tue, 12 Jan 2026 10:15:30 GMT\r\n
  Content-Type: text/plain\r\n
  Transfer-Encoding: chunked\r\n
  Trailer: Expires, Digest\r\n
  \r\n
  7\r\n
  Mozilla\r\n
  9\r\n
  Developer\r\n
  7\r\n
  Network\r\n
  0\r\n
  Expires: Wed, 13 Jan 2026 10:15:30 GMT\r\n
  Digest: SHA-256=47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU=\r\n
  \r\n

  */

  // Important note - trailers are stored in the same payload as the body, at the end of it, not separated by a CRLF.
  // It is the responsibility of the finalization code to ensure that the body is in chunked format if trailers are
  // present.

  if (isHead()) {
    // If there are trailers in a HEAD response, we can keep content-length header as is, no need to convert to chunked
    // transfer-encoding. We add the Trailer header if the option is set. Indeed, if isHead is true here, then
    // necessarily the isAddTrailerHeader option is known as well.
    if (_opts.isAddTrailerHeader()) {
      // Not headerAppendValueImpl(), which refuses the reserved headers: the name is already validated.
      const auto [first, last] = HeadersLinearSearch(headersFlatView(), http::Trailer);
      if (first == nullptr) {
        headerAddLineUnchecked(http::Trailer, name);
      } else {
        appendHeaderValueUnchecked(last, name, kTrailerValueSep);
      }
    }
    return;
  }

  const std::size_t lineSize = http::HeaderSize(name.size(), value.size());
  const auto newTrailerLen = SafeCast<decltype(_opts._trailerLen)>(lineSize + trailersSize());

  // Optim - if we know that option is not set, no need to pre-reserve additional capacity for Trailer header
  const bool addTrailerHeader = !_opts.isPrepared() || _opts.isAddTrailerHeader();

  // Add an extra CRLF space for the last CRLF that will terminate trailers in finalize
  int64_t neededCapacity = static_cast<int64_t>(lineSize + http::CRLF.size());
  if (trailersSize() == 0) {
    if (addTrailerHeader) {
      neededCapacity += static_cast<int64_t>(http::HeaderSize(http::Trailer.size(), name.size()));
    }
    neededCapacity += TransferEncodingHeaderSizeDiff(nchars(bodyInMemoryLength()));

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
    if (_opts.hasOpenDirectCompression()) {
      // At this point, for an enormous body size and a tiny trailer line (more than 17 digits size), neededCapacity
      // can theoretically be negative (minimum value of -3).
      finalizeInlineBody(static_cast<std::size_t>(std::max<int64_t>(0, neededCapacity)));
    }
#endif
  } else if (addTrailerHeader) {
    neededCapacity += static_cast<int64_t>(name.size() + kTrailerValueSep.size());
  }

  char* pData;
  if (hasBodyCaptured()) {
    HttpPayload* pPayload = getHttpPayload();
    assert(!pPayload->isFilePayload());
    pPayload->ensureAvailableCapacityExponential(neededCapacity);
    pData = pPayload->data() + pPayload->size();
    pPayload->addSize(lineSize);
  } else {
    _data.ensureAvailableCapacityExponential(neededCapacity);
    pData = _data.end();
    _data.addSize(lineSize);
  }

  _opts._trailerLen = newTrailerLen;

  WriteHeaderCRLF(name, value, pData);
}

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)

HttpMessage::Options::Options(CompressionState& compressionState, Encoding expectedEncoding)
    : _pCompressionState(&compressionState),
      _pickedEncoding(expectedEncoding),
      _directCompressionMode(compressionState.pCompressionConfig->defaultDirectCompressionMode) {}

bool HttpMessage::Options::wouldCompress(std::size_t bodySize, std::string_view contentType,
                                         bool inlineBody) const noexcept {
  if (inlineBody && _directCompressionMode == DirectCompressionMode::On) {
    return true;
  }
  assert(_pCompressionState != nullptr);
  const CompressionConfig& compressionConfig = *_pCompressionState->pCompressionConfig;
  if (bodySize < compressionConfig.minBytes) {
    return false;
  }

  assert(!contentType.empty());

  return compressionConfig.isContentTypeAllowed(contentType);
}

#endif

void HttpMessage::bodyAppendUpdateHeaders(std::string_view givenContentType, std::string_view defaultContentType,
                                          std::size_t totalBodyLen, bool hadBody) {
  assert(trailersSize() == 0);
  assert(!_opts.hasEmbeddedPayload());
  if (!hadBody && !_opts.isAutomaticDirectCompression()) {
    if (givenContentType.empty()) {
      givenContentType = defaultContentType;
    }
#ifdef AERONET_ENABLE_HTTP2
    if (_opts.sendContentLengthHeader()) {
#endif
      addContentTypeAndContentLengthHeaders(givenContentType, totalBodyLen, ndigits(totalBodyLen));
#ifdef AERONET_ENABLE_HTTP2
    } else {
      addContentTypeHeader(givenContentType);
    }
#endif
  } else {
    if (!givenContentType.empty()) {
      replaceHeaderValueNoRealloc(getContentTypeValuePtr(), givenContentType);
    }
    replaceContentLengthValueNoRealloc(totalBodyLen);
  }
}

char* HttpMessage::resizeHeaderValue(char* first, std::size_t newValueLen) {
  assert(first > _data.data() && first < _data.end());
  char* end = _data.end();
  char* last = static_cast<char*>(std::memchr(first, '\r', static_cast<std::size_t>(end - first)));
  assert(last != nullptr);
  const auto oldValueLen = static_cast<std::size_t>(last - first);
  if (newValueLen != oldValueLen) {
    const auto diff = static_cast<int64_t>(newValueLen) - static_cast<int64_t>(oldValueLen);
    std::memmove(last + diff, last, static_cast<std::size_t>(end - last));
    _data.adjustSize(diff);
    adjustBodyStart(diff);
  }
  return first;
}

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)

namespace {

std::size_t GetWrittenOrThrow(const EncoderResult& result, const char* pMsg) {
  if (result.hasError()) [[unlikely]] {
    // this cannot happen for lack of space, so it would indicate a real underlying issue (lack of memory, or other
    // encoder error)
    throw std::runtime_error(pMsg);
  }
  return result.writtenIfNoError();
}

}  // namespace

std::size_t HttpMessage::appendEncodedInlineOrThrow(std::string_view sv) {
  assert(_opts.isAutomaticDirectCompression() && _opts._pCompressionState != nullptr);
  EncoderContext& encoderCtx = *_opts._pCompressionState->context(_opts._pickedEncoding);
  const std::size_t oldSize = _data.size();
  while (true) {
    const EncoderResult result = encoderCtx.encodeChunk(sv, _data.availableCapacity(), _data.end());
    _data.addSize(GetWrittenOrThrow(result, "HttpMessage::appendEncodedInlineOrThrow compression failed"));
    if (sv.empty()) {
      return _data.size() - oldSize;
    }
    // The output did not fit (brotli and zstd write theirs in bursts).
    _data.ensureAvailableCapacityExponential(encoderCtx.minEncodeChunkCapacity(sv.size()));
  }
}

std::size_t HttpMessage::appendEncodedFromScratchOrThrow(std::size_t gap, std::size_t written) {
  assert(_opts.isAutomaticDirectCompression() && _opts._pCompressionState != nullptr);
  assert(gap != 0 && _data.size() + gap + written <= _data.capacity());
  EncoderContext& encoderCtx = *_opts._pCompressionState->context(_opts._pickedEncoding);
  const std::size_t oldSize = _data.size();
  std::size_t inPos = oldSize + gap;
  while (written != 0) {
    if (inPos == _data.size()) {
      // The output reached the input not consumed yet: move it to the end of a larger buffer. A reallocation only keeps
      // [0, size()), so the size covers the input meanwhile.
      const std::size_t outSize = _data.size();
      _data.setSize(inPos + written);
      _data.ensureAvailableCapacityExponential(encoderCtx.minEncodeChunkCapacity(written));
      _data.setSize(outSize);
      const std::size_t newInPos = _data.capacity() - written;
      std::memmove(_data.data() + newInPos, _data.data() + inPos, written);
      inPos = newInPos;
    }
    // The output room stops where the input starts, so that no output overwrites it.
    std::string_view in(_data.data() + inPos, written);
    const EncoderResult result = encoderCtx.encodeChunk(in, inPos - _data.size(), _data.end());
    _data.addSize(GetWrittenOrThrow(result, "HttpMessage::appendEncodedFromScratchOrThrow compression failed"));
    inPos += written - in.size();
    written = in.size();
  }
  return _data.size() - oldSize;
}

void HttpMessage::finalizeInlineBody(std::size_t additionalCapacity) {
  assert(_opts.isAutomaticDirectCompression() && !isHead() && !hasBodyCaptured() && !hasBodyFile());
  std::size_t bodyLen = inlinedBodyAndTrailersLen();
  auto& encoder = *_opts._pCompressionState->context(_opts._pickedEncoding);
  // The first end() call takes the room left in the buffer (endChunkSize() at least), enough for most encoders. A call
  // filling its room may leave much more in the encoder (the last metablock of brotli: up to several MiB of
  // incompressible data): the next one gets as much room as the body has, so that the buffer grows once or twice, not
  // by small steps that would each copy the whole body (endChunkSize() is a few hundred bytes at most, and the growth
  // exact with AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS).
  std::size_t room = encoder.endChunkSize();
  while (true) {
    std::size_t reservedCapacity = additionalCapacity;

    if (_opts.sendContentLengthHeader()) {
      // This difference is positive because adding a chunk to the body cannot decrease the number of digits needed
      // for the content-length header.
      reservedCapacity += static_cast<std::size_t>(nchars(bodyLen + room) - nchars(bodyLen));
    }

    _data.ensureAvailableCapacityExponential(room + reservedCapacity);

    const std::size_t givenRoom = _data.availableCapacity() - reservedCapacity;
    const auto result = encoder.end(givenRoom, _data.end());
    const auto written = GetWrittenOrThrow(result, "HttpMessage::finalizeInlineBody compression failed");
    if (written == 0) {
      break;
    }

    _data.addSize(written);
    bodyLen += written;
    if (written == givenRoom) {
      room = std::max(room, bodyLen);
    }
  }

  replaceContentLengthValueNoRealloc(bodyLen);
}

void HttpMessage::restoreUncompressedBody() {
  assert(_opts.isAutomaticDirectCompression() && _opts.compressesBodyAtOnce() && trailersSize() == 0);
  // The limits protect from the bodies of a peer: this one was given by the caller.
  static constexpr DecompressionConfig kUnlimited{
      .maxCompressedBytes = std::numeric_limits<std::size_t>::max(),
      .maxDecompressedBytes = std::numeric_limits<std::size_t>::max(),
      .maxExpansionRatio = std::numeric_limits<double>::infinity(),
  };
  DecompressionState decompressionState;
  RawChars out;
  RawChars tmp;
  std::string_view decoded;
  const auto result = HttpCodec::DecompressFullBody(
      decompressionState, kUnlimited, GetEncodingStr(_opts._pickedEncoding), bodyInMemory(), out, tmp, decoded);
  if (result.status != http::StatusCodeOK) [[unlikely]] {
    // Compressed by this message: only for lack of memory.
    throw std::runtime_error("HttpMessage: unable to decode the compressed body to append to it");
  }

  // Reserved first: nothing throws once the message is modified. The Content-Type line stays in place.
  _data.ensureAvailableCapacityExponential(decoded.size() + nchars(decoded.size()));
  _data.setSize(bodyStartPos());

  removeContentEncodingHeaders();
  replaceContentLengthValueNoRealloc(decoded.size());

  _data.unchecked_append(decoded);
}

#endif

void HttpMessage::setUncompressedBody(std::string_view body, std::string_view contentType) {
  // Restored if setting the body throws too.
  struct ModeRestorer {
    ~ModeRestorer() { opts.setDirectCompressionMode(mode); }

    Options& opts;
    DirectCompressionMode mode;
  } restorer{_opts, _opts._directCompressionMode};
  _opts.setDirectCompressionMode(DirectCompressionMode::Off);
  bodyImpl(body, contentType);
}

void HttpMessage::removeBodyAndItsHeaders() {
  // Clear any payload variant
  destroyEmbeddedPayload();
  // The trailers (if any) were stored with the body: they go with it.
  _opts._trailerLen = 0;

  // Remove all body, Content-Length and Content-Encoding headers at once.
  char* pContentTypeHeaderLine = getContentTypeHeaderLinePtr();
  assert(std::string_view(pContentTypeHeaderLine + http::CRLF.size(), http::ContentType.size()) == http::ContentType);
  _data.setSize(static_cast<std::size_t>(pContentTypeHeaderLine - _data.data()) + http::DoubleCRLF.size());
  CopyFixed<http::CRLF>(_data.end() - http::CRLF.size());
  setBodyStartPosNoCheck(_data.size());

  // Also remove vary and content-encoding headers if present
  if (hasContentEncoding()) {
    removeContentEncodingHeaders();
  }
}

char* HttpMessage::addContentTypeAndContentLengthHeaders(std::string_view contentType, std::size_t bodySize,
                                                         uint8_t nbDigitsBodySize) {
  char* pData = _data.data() + bodyStartPos() - http::CRLF.size();

  pData = AppendFixed<http::ContentTypeHeaderSep>(pData);
  pData = Append(contentType, pData);
  pData = AppendFixed<http::CRLFContentLengthHeaderSep>(pData);
  pData = WriteUInt(pData, bodySize, nbDigitsBodySize);
  pData = AppendFixed<http::DoubleCRLF>(pData);

  setBodyStartPosAndDataEnd(pData);
  return pData;
}

#ifdef AERONET_ENABLE_HTTP2
char* HttpMessage::addContentTypeHeader(std::string_view contentType) {
  char* pData = _data.data() + bodyStartPos() - http::CRLF.size();

  pData = AppendFixed<http::ContentTypeHeaderSep>(pData);
  pData = Append(contentType, pData);
  pData = AppendFixed<http::DoubleCRLF>(pData);

  setBodyStartPosAndDataEnd(pData);
  return pData;
}
#endif

namespace {

// Whether an empty-body response with the given status code may carry a synthesized `Content-Length: 0`.
// Per RFC 7230 §3.3.2 / §3.3.3, 1xx, 204 and 304 responses are always terminated by the first empty line
// after the header fields and either MUST NOT (1xx, 204) or cannot reliably (304, whose Content-Length must
// equal the octet count a 200 response would have sent) carry one; every other empty-body response gets it,
// so keep-alive clients can frame the zero-length body immediately instead of waiting for connection close.
inline bool StatusAllowsSynthesizedContentLengthZero(bool isHttpRequest, const char* pData) noexcept {
  if (isHttpRequest) {
    return false;
  }
  pData += http::HTTP11SPSv.size();
  return pData[0] >= '2' && std::memcmp(pData, "204", http::StatusCodeLen) != 0 &&
         std::memcmp(pData, "304", http::StatusCodeLen) != 0;
}

constexpr std::string_view kTrailerHeaderAndSep = JoinStringView_v<http::Trailer, http::HeaderSep>;

constexpr std::string_view kEndChunkedBody = "\r\n0\r\n";

std::string_view PayloadTrailers(const HttpPayload& payload, std::size_t trailersLen) noexcept {
  const std::string_view payloadView = payload.view();
  return payloadView.substr(payloadView.size() - trailersLen);
}

constexpr std::size_t TrailerHeaderValueSize(std::string_view flatTrailersView) noexcept {
  std::size_t size = 0;
  for (const auto& [name, value] : HeadersView(flatTrailersView)) {
    size += name.size() + kTrailerValueSep.size();
  }
  assert(size > kTrailerValueSep.size());
  return size - kTrailerValueSep.size();
}

constexpr char* WriteTrailerHeader(char* pData, std::string_view flatTrailersView) {
  pData = AppendFixed<kTrailerHeaderAndSep>(pData);
  bool isFirst = true;
  for (const auto& [name, value] : HeadersView(flatTrailersView)) {
    if (isFirst) {
      isFirst = false;
    } else {
      pData = AppendFixed<kTrailerValueSep>(pData);
    }
    pData = Append(name, pData);
  }
  return pData;
}

constexpr char* ReplaceContentLengthWithTransferEncoding(char* pData, std::string_view newTrailersFlatView,
                                                         bool addTrailerHeader) {
  pData = pData + http::CRLF.size();

  // If adding Trailer header, write it now
  if (addTrailerHeader) {
    pData = WriteTrailerHeader(pData, newTrailersFlatView);
    pData = AppendFixed<http::CRLF>(pData);
  }

  // Write Transfer-Encoding: chunked header
  pData = AppendFixed<kTransferEncodingChunkedCRLF>(pData);

  return pData - http::CRLF.size();
}

}  // namespace

void HttpMessage::dropTrailersForHttp10() {
  // Trailers need the chunked transfer coding, which an HTTP/1.0 recipient does not understand (RFC 9112 §6.1): they
  // are dropped (RFC 9110 §6.5.1), and the body keeps its Content-Length.
  if (hasBodyCaptured()) {
    HttpPayload* pPayload = getHttpPayload();
    pPayload->truncate(pPayload->size() - trailersSize());
  } else {
    _data.setSize(_data.size() - trailersSize());
  }
  _opts._trailerLen = 0;
  // A direct compression ended with the first trailer (see trailerAddLineImpl): its body is complete.
  _opts.resetAutomaticDirectCompression();
}

void HttpMessage::stripHeadBodyForHttp1(std::size_t bodySz, std::size_t totalNewHeadersSize, bool addTrailerHeader,
                                        bool hasBodyInlined, HttpPayload& embeddedPayload) {
  // For HEAD responses we must not transmit the body, but keep file payloads intact so ownership can be transferred
  // by finalizeForHttp1. For inline bodies we still erase the inline bytes.
  if (embeddedPayload.isFilePayload()) {
    // The file of a HEAD response is never sent, its length has only been needed for its Content-Length header.
    embeddedPayload.getIfFilePayload()->length = 0;
    return;
  }

  if (trailersSize() != 0 && addTrailerHeader) {
    // Strategy: we will override Content-Length header with Trailer header, so that we know we will not override
    // trailers themselves during the append. At the end, we will append the Content-Length header back.
    std::string_view flatTrailersView =
        embeddedPayload.hasCapturedBody() ? PayloadTrailers(embeddedPayload, trailersSize()) : internalTrailers();
    const std::size_t trailerHeaderValueSize = TrailerHeaderValueSize(flatTrailersView);

    const std::size_t neededCapacity =
        totalNewHeadersSize + http::HeaderSize(http::Trailer.size(), trailerHeaderValueSize);
    _data.ensureAvailableCapacity(neededCapacity);

    if (hasBodyInlined) {
      flatTrailersView = internalTrailers();  // may have been reallocated
      char* newTrailersDataPtr = _data.data() + (flatTrailersView.data() - _data.data()) + neededCapacity;
      std::memmove(newTrailersDataPtr, flatTrailersView.data(), flatTrailersView.size());
      flatTrailersView = std::string_view(newTrailersDataPtr, flatTrailersView.size());
    }

    char* pData = WriteTrailerHeader(getLastHeaderLinePtr() + http::CRLF.size(), flatTrailersView);
    pData = AppendFixed<http::CRLFContentLengthHeaderSep>(pData);
    pData = WriteUInt(pData, bodySz, ndigits(bodySz));
    pData = AppendFixed<http::DoubleCRLF>(pData);

    setBodyStartPosAndDataEnd(pData);
  } else if (hasBodyInlined) {
    _data.setSize(_data.size() - bodySz - trailersSize());
  }
  _opts._trailerLen = 0;
  embeddedPayload = {};
}

char* HttpMessage::finalizeChunkedTrailersForHttp1(std::size_t bodySz, std::size_t totalNewHeadersSize,
                                                   bool addTrailerHeader, bool moveBodyInline,
                                                   HttpPayload& embeddedPayload) {
  // RFC 7230 §4.1.2: Trailers require chunked transfer encoding.
  // Convert response to chunked format before proceeding with finalization.
  // Note: HEAD responses don't transmit body/trailers.

  // Calculate size difference between Content-Length header and Transfer-Encoding: chunked header
  // Content-Length: N -> Transfer-Encoding: chunked
  // Old header size: CRLF + "content-length" + ": " + value
  // New header size: CRLF + "transfer-encoding" + ": " + "chunked"
  // The value may be longer than nchars(bodySz): the compression of the body pads it with leading zeros.
  const auto contentLengthValueLen = static_cast<std::uint8_t>(getLastHeaderValueEndPtr() - getLastHeaderValuePtr());
  int64_t headerSizeDiff = TransferEncodingHeaderSizeDiff(contentLengthValueLen);

  const bool hasBodyCaptured = embeddedPayload.hasCapturedBody();
  const std::string_view trailersView =
      hasBodyCaptured ? PayloadTrailers(embeddedPayload, trailersSize()) : internalTrailers();

  if (addTrailerHeader) {
    headerSizeDiff +=
        static_cast<int64_t>(http::HeaderSize(http::Trailer.size(), TrailerHeaderValueSize(trailersView)));
  }

  // Calculate extra space needed for chunked framing:
  // Before body: hex(len)\r\n
  // After body (before trailers): \r\n0\r\n
  const auto hexDigits = HexDigits(bodySz);

  if (hasBodyCaptured) {
    // External payload case: body is in captured buffer, trailers are also there.
    // We need to:
    // 1. Replace Content-Length header with Transfer-Encoding: chunked in _data
    // 2. Wrap external body with chunked framing
    const std::size_t headAndChunkLineDiff = http::CRLF.size() + hexDigits + static_cast<std::size_t>(headerSizeDiff);
    std::size_t neededSize = headAndChunkLineDiff;
    if (moveBodyInline) {
      neededSize += embeddedPayload.size() + kEndChunkedBody.size() + http::CRLF.size();
    }

    _data.ensureAvailableCapacity(totalNewHeadersSize + neededSize +
                                  (moveBodyInline ? 0UL : EmbeddedPayload::kMaxFootprint));

    char* pHeadersInsert =
        ReplaceContentLengthWithTransferEncoding(getLastHeaderLinePtr(), trailersView, addTrailerHeader);
    char* pDoubleCRLF = pHeadersInsert + totalNewHeadersSize;
    char* pData = ToLowerHex(bodySz, pDoubleCRLF + http::DoubleCRLF.size());
    pData = AppendFixed<http::CRLF>(pData);

    CopyFixed<http::DoubleCRLF>(pDoubleCRLF);

    if (moveBodyInline) {
      const std::string_view bodyAndTrailersView = embeddedPayload.view();

      // Body only without trailers
      // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
      pData = Append(bodyAndTrailersView.data(), bodySz, pData);
      pData = AppendFixed<kEndChunkedBody>(pData);
      pData = Append(bodyAndTrailersView.data() + bodySz, trailersSize(), pData);
      CopyFixed<http::CRLF>(pData);

      embeddedPayload = {};
    } else {
      // Now, the rest will be done in the external payload. The body does not move, only the chunk footers are added.
      embeddedPayload.ensureAvailableCapacity(kEndChunkedBody.size() + http::CRLF.size());
      embeddedPayload.insert(bodySz, kEndChunkedBody);
      embeddedPayload.append(http::CRLF);
    }
    // The chunk size line and the updated headers are part of the head (before the embedded payload or inline body).
    adjustBodyStart(static_cast<int64_t>(headAndChunkLineDiff));
    _data.addSize(neededSize);
    return pHeadersInsert;
  }

  // Inline body case: body and trailers are in _data.
  // For up to 64 bits size (actually, 375 bits, see below), diffSz cannot be negative.
  // In fact, to be negative, the size must be so large that the decimal representation size minus the hex
  // representation size is greater than constantDiff. This happens for sizes that are larger than 2^375 (approx
  // 10^113), which is way beyond any practical HTTP body size.
  // with constantDiff = len("transfer-encoding") - len("content-length") + len(endChunkedBody) + len(\r\n\r\n)
  //                   = 19
  static constexpr std::size_t kMaxTheoreticalBodySize = std::numeric_limits<std::size_t>::max();
  static constexpr int64_t kMinHeaderSizeDiff = TransferEncodingHeaderSizeDiff(nchars(kMaxTheoreticalBodySize));
  static constexpr uint8_t kMaxHexDigits = HexDigits(kMaxTheoreticalBodySize);
  static constexpr int64_t kMinAddedSizeForChunked =
      static_cast<int64_t>(kMaxHexDigits + kEndChunkedBody.size() + http::DoubleCRLF.size());

  static_assert(kMinHeaderSizeDiff + kMinAddedSizeForChunked >= 0, "Need to care for overflows otherwise");

  const std::size_t diffSz =
      hexDigits + kEndChunkedBody.size() + http::DoubleCRLF.size() + static_cast<std::size_t>(headerSizeDiff);
  _data.ensureAvailableCapacity(totalNewHeadersSize + diffSz);

  const auto oldBodyPos = bodyStartPos();
  const auto oldTrailerPos = oldBodyPos + bodySz;

  // Strategy: work from back to front to avoid overwriting data we need.
  // Final layout: [headers with TE:chunked][DoubleCRLF][chunk-header][body][chunk-end][last-chunk][trailers][CRLF]
  const auto newHexPos = oldBodyPos + totalNewHeadersSize + static_cast<std::size_t>(headerSizeDiff);
  const auto newBodyDataPos = newHexPos + hexDigits + http::CRLF.size();
  const auto newLastChunkPos = newBodyDataPos + bodySz + http::CRLF.size();
  const auto newTrailersPos = newLastChunkPos + 1UL + http::CRLF.size();  // "0\r\n"
  const std::string_view newTrailersFlatView(_data.data() + newTrailersPos, trailersSize());

  // Write final CRLF first (at the very end), then move trailers, write "\r\n0\r\n", move body, write chunk header.
  CopyFixed<http::CRLF>(_data.data() + newTrailersPos + trailersSize());
  std::memmove(_data.data() + newTrailersPos, _data.data() + oldTrailerPos, trailersSize());
  CopyFixed<kEndChunkedBody>(_data.data() + newLastChunkPos - http::CRLF.size());
  std::memmove(_data.data() + newBodyDataPos, _data.data() + oldBodyPos, bodySz);
  CopyFixed<http::CRLF>(ToLowerHex(bodySz, _data.data() + newHexPos));

  // Move and update headers: replace Content-Length with Transfer-Encoding: chunked.
  char* pHeadersInsert =
      ReplaceContentLengthWithTransferEncoding(getLastHeaderLinePtr(), newTrailersFlatView, addTrailerHeader);
  CopyFixed<http::DoubleCRLF>(pHeadersInsert + totalNewHeadersSize);

  _data.addSize(diffSz);
  // Leave totalNewHeadersSize to be added by the shared tail of finalizeForHttp1().
  setBodyStartPosNoCheck(newBodyDataPos - totalNewHeadersSize);
  _opts._trailerLen += static_cast<decltype(_opts._trailerLen)>(kEndChunkedBody.size() + http::CRLF.size());
  return pHeadersInsert;
}

void HttpMessage::finalizeForHttp1(http::Version version, Options opts, const ConcatenatedHeaders* pGlobalHeaders,
                                   std::size_t minCapturedBodySize) {
  assert(_opts.sendContentLengthHeader());  // This method is called in HTTP/1.x where Content-Length header is expected
  const bool isHttp10 = version == http::HTTP_1_0;
  if (isHttp10 && _opts._trailerLen != 0) [[unlikely]] {
    dropTrailersForHttp10();
  }
  const bool isHeadMethod = opts.isHeadMethod();
  if (isHeadMethod) [[unlikely]] {
    // The body of a HEAD response is dropped below, but its Content-Length is the length of the complete compressed
    // body of a direct compression.
    finalizeHeadersAndBody();
  }
  std::size_t bodySz = bodyLength();

  const bool isClose = opts.isClose();
  const std::string_view connectionValue = isClose ? http::close : http::keepalive;
  // A response carries an HTTP/1.1 status line, whose connection persists by default (RFC 9112 §9.3): its close is
  // always announced. An HTTP/1.0 recipient closes the connection by default: its persistence is announced too.
  const bool addConnectionHeader = (isClose || isHttp10) && !_opts.isConnectionLineReserved();
  const bool hasBodyInlined = this->hasBodyInlined();

  // We need to release the embedded payload before overwriting new headers on its storage.
  HttpPayload embeddedPayload = releaseEmbeddedPayload();
  const bool hasBodyFile = embeddedPayload.isFilePayload();
  const bool hasBodyCaptured = embeddedPayload.hasCapturedBody();

  // Synthesize a `Content-Length: 0` for empty-body responses that don't already frame their (absent) body,
  // so keep-alive clients can reuse the connection immediately instead of waiting for connection close.
  // Excluded: HEAD responses (RFC 7230 §3.3.3: they never carry a body regardless), file payloads (an empty
  // file already emits its own `Content-Length: 0`), and streaming responses (the body is streamed separately
  // with its framing header - chunked or fixed Content-Length - already declared). The direct-compression
  // guard is likewise essential (not merely defensive): a compression-armed response whose encoder has
  // buffered its input without yet flushing output has bodyLength() == 0 here, but its real (compressed) body
  // is emitted by the body branch below, which writes the actual Content-Length - so we must not add one here.
  const bool addContentLengthZero = bodySz == 0 && !isHeadMethod && !hasBodyFile && !opts.isStreamingBody() &&
                                    !_opts.isAutomaticDirectCompression() &&
                                    StatusAllowsSynthesizedContentLengthZero(opts.isHttpRequest(), _data.data());

  std::size_t totalNewHeadersSize =
      (addConnectionHeader ? http::HeaderSize(http::Connection.size(), connectionValue.size()) : 0) +
      (addContentLengthZero ? http::HeaderSize(http::ContentLength.size(), 1) : 0);

  // Extra capacity needed to put the embedded payload back at the end of _data (0 once the payload is dropped).
  const auto embeddedPayloadReserve = [&embeddedPayload] -> std::size_t {
    return embeddedPayload.empty() ? 0UL : EmbeddedPayload::kMaxFootprint;
  };

  assert(_opts.isPrepared() || pGlobalHeaders != nullptr);
  const bool applyGlobalHeaders = !_opts.isPrepared() && !pGlobalHeaders->empty();
  std::bitset<HttpServerConfig::kMaxGlobalHeaders> globalHeadersToSkipBmp;
  bool writeAllGlobalHeaders = true;
  if (applyGlobalHeaders) {
    const bool hasHeaders = !headersFlatView().empty();
    std::size_t pos = 0;
    for (std::string_view headerKeyVal : *pGlobalHeaders) {
      const std::string_view key = headerKeyVal.substr(0, headerKeyVal.find(':'));
      if (hasHeaders && hasHeader(LowerAsciiKey{key})) {
        // Header already present, skip it
        globalHeadersToSkipBmp.set(pos);
        writeAllGlobalHeaders = false;
      } else {
        totalNewHeadersSize += headerKeyVal.size() + http::CRLF.size();
      }
      ++pos;
    }
  }

  assert(totalNewHeadersSize + bodyStartPos() <= kBodyStartMask);

  char* pHeadersInsert = nullptr;

  if ((bodySz == 0 && !_opts.isAutomaticDirectCompression()) || isHeadMethod || hasBodyFile) {
    if (isHeadMethod) [[unlikely]] {
      stripHeadBodyForHttp1(bodySz, totalNewHeadersSize, opts.isAddTrailerHeader(), hasBodyInlined, embeddedPayload);
    }

    if (totalNewHeadersSize != 0) {
      _data.ensureAvailableCapacity(totalNewHeadersSize + embeddedPayloadReserve());
      pHeadersInsert = _data.data() + bodyStartPos() - http::DoubleCRLF.size();
      // Copy \r\n\r\n to its final place
      CopyFixed<http::DoubleCRLF>(pHeadersInsert + totalNewHeadersSize);
    } else {
      // Head untouched since the release: bodyStartPos() and the buffer are unchanged, so the payload goes back at
      // its original offset, where the capacity already sufficed (the old size was offset + sizeof(HttpPayload)).
      assert(embeddedPayload.empty() ||
             _data.capacity() >= EmbeddedPayload::Offset(bodyStartPos()) + sizeof(HttpPayload));
    }
  } else {  // body > 0 && !isHeadMethod && !hasFileBody()
    const bool moveBodyInline = hasBodyCaptured && bodySz + trailersSize() <= minCapturedBodySize;
    if (trailersSize() == 0) [[likely]] {
      if (_opts.hasOpenDirectCompression()) [[unlikely]] {
        finalizeInlineBody(totalNewHeadersSize);
        bodySz = bodyInlinedSize();
      } else {
        _data.ensureAvailableCapacity(totalNewHeadersSize + (moveBodyInline ? bodySz : embeddedPayloadReserve()));
      }
      char* pOldBody = _data.data() + bodyStartPos();
      pHeadersInsert = pOldBody - http::DoubleCRLF.size();
      if (moveBodyInline) {
        if (totalNewHeadersSize != 0) {
          // Copy \r\n\r\n to its final place
          CopyFixed<http::DoubleCRLF>(pHeadersInsert + totalNewHeadersSize);
        }
        Copy(embeddedPayload.view(), pOldBody + totalNewHeadersSize);
        _data.addSize(bodySz);
        embeddedPayload = {};
      } else if (totalNewHeadersSize != 0) {
        if (!hasBodyCaptured) {
          // Move inline body to its final place
          std::memmove(pOldBody + totalNewHeadersSize, pOldBody, bodySz);
        }
        // Copy \r\n\r\n to its final place
        CopyFixed<http::DoubleCRLF>(pHeadersInsert + totalNewHeadersSize);
      }
    } else {
      pHeadersInsert = finalizeChunkedTrailersForHttp1(bodySz, totalNewHeadersSize, opts.isAddTrailerHeader(),
                                                       moveBodyInline, embeddedPayload);
    }
  }

  if (applyGlobalHeaders) {
    // The global headers to write are counted in totalNewHeadersSize: the head branches above have set pHeadersInsert.
    if (writeAllGlobalHeaders) {
      assert(pHeadersInsert != nullptr);
      // Optim: single copy for all global headers
      pHeadersInsert = AppendFixed<http::CRLF>(pHeadersInsert);
      pHeadersInsert = Append(pGlobalHeaders->fullString(), pHeadersInsert);
    } else {
      std::size_t pos = 0;
      for (std::string_view headerKeyVal : *pGlobalHeaders) {
        if (!globalHeadersToSkipBmp.test(pos)) {
          assert(pHeadersInsert != nullptr);
          pHeadersInsert = AppendFixed<http::CRLF>(pHeadersInsert);
          pHeadersInsert = Append(headerKeyVal, pHeadersInsert);
        }
        ++pos;
      }
    }
  }

  // The headers below are counted in totalNewHeadersSize (then != 0): the head branches above have set pHeadersInsert.
  if (addConnectionHeader) {
    assert(pHeadersInsert != nullptr);
    pHeadersInsert = WriteCRLFHeader(http::Connection, connectionValue, pHeadersInsert);
  }

  if (addContentLengthZero) {
    static constexpr std::string_view kContentLengthZero = "\r\ncontent-length: 0";
    assert(pHeadersInsert != nullptr);
    CopyFixed<kContentLengthZero>(pHeadersInsert);
  }

  adjustBodyStart(static_cast<int64_t>(totalNewHeadersSize));
  if (embeddedPayload.empty()) {
    _data.addSize(totalNewHeadersSize);
  } else {
    _data.setSize(bodyStartPos());
    EmbeddedPayload::EmplaceNoRealloc(_data, std::move(embeddedPayload));
    _opts.setHasEmbeddedPayload();  // last: the bit means "object constructed"
  }

  assert(!_opts.hasEmbeddedPayload() || !getHttpPayload()->isSizeOnly());
}

void HttpMessage::HeadGrowthManager::extractPayloadAndGrow(HttpMessage& message, int64_t maxHeadGrowth,
                                                           GrowthStrategy growthStrategy) {
  assert(message._opts.hasEmbeddedPayload());
  _pMessage = &message;

  // Extract the payload out of _data
  EmbeddedPayload::Relocate(*message.getHttpPayload(), _storage);

  message._opts.resetHasEmbeddedPayload();
  message._data.setSize(static_cast<std::size_t>(message.bodyStartPos()));

  try {
    Grow(message._data, maxHeadGrowth + static_cast<int64_t>(EmbeddedPayload::kMaxFootprint), growthStrategy);
  } catch (...) {
    reinstallPayload();
    throw;
  }
}

void HttpMessage::destroyEmbeddedPayloadUnchecked() noexcept {
  assert(_opts.hasEmbeddedPayload());
  EmbeddedPayload::Destroy(_data, bodyStartPos());
  _opts.resetHasEmbeddedPayload();
}

HttpPayload HttpMessage::releaseEmbeddedPayload() noexcept {
  if (!_opts.hasEmbeddedPayload()) {
    return {};
  }
  _opts.resetHasEmbeddedPayload();
  return EmbeddedPayload::Release(_data, bodyStartPos());
}

void HttpMessage::setEmbeddedPayload(HttpPayload&& newVal) {
  // Callers always drop the previous payload (if any) before installing a new one.
  assert(!_opts.hasEmbeddedPayload());
  assert(_data.size() == bodyStartPos());

  // Callers reserve EmbeddedPayload::kMaxFootprint in advance (setBodyHeaders, bodyInlineSet...), so that this normally
  // does not reallocate. If it does, no payload is alive at this point, so a plain bitwise realloc is fine, and nothing
  // has been modified yet if this throws.
  EmbeddedPayload::Emplace(_data, std::move(newVal));
  _opts.setHasEmbeddedPayload();  // last: the bit means "object constructed"
}

HttpMessageData HttpMessage::releaseMessageData() noexcept {
  const std::size_t msgSize = wireDataSize();
  // The payload object (if any) is owned by the HttpMessageData from now on.
  _opts.resetHasEmbeddedPayload();
  return {std::move(_data), msgSize};
}

void HttpMessage::HeadGrowthManager::reinstallPayload() noexcept {
  assert(_pMessage != nullptr);
  HttpMessage& message = *_pMessage;
  assert(message._data.size() == message.bodyStartPos());
  // Relocated at the aligned position following the NEW bodyStartPos()
  EmbeddedPayload::RelocateNoRealloc(message._data, *extractedPayload());
  message._opts.setHasEmbeddedPayload();  // last: the bit means "object constructed"
  _pMessage = nullptr;
}

}  // namespace aeronet
