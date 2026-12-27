#include "aeronet/internal/response-streamer.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <string_view>

#include "aeronet/decompression-config.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/http-client-codec.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-value-reverse-tokens-iterator.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/log-escape.hpp"
#include "aeronet/log.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/response-body-sink.hpp"

#ifdef AERONET_ENABLE_BROTLI
#include "aeronet/brotli-decoder.hpp"
#endif
#ifdef AERONET_ENABLE_ZLIB
#include "aeronet/zlib-decoder.hpp"
#include "aeronet/zlib-variant.hpp"
#endif
#ifdef AERONET_ENABLE_ZSTD
#include "aeronet/zstd-decoder.hpp"
#endif

namespace aeronet::internal {

void ResponseStreamer::beginRequest(ResponseBodySink* sink, const HttpClientConfig& config,
                                    HttpClientCodec& codec) noexcept {
  _pSink = sink;
  _headDelivered = false;
  if (sink != nullptr) {
    _pConfig = &config;
    _pCodec = &codec;
  }
}

void ResponseStreamer::beginExchange(bool redirectFollowed, bool statusRetried, bool expectationRetried) noexcept {
  _decoder = nullptr;
  _compressedBytes = 0;
  _decodedBytes = 0;
  _error = HttpClientErrc::noError;
  _encoding = Encoding::none;
  _encodedLengthAtEnd = false;
  _bufferedBody = {};
  _bufferRedirects = redirectFollowed;
  _bufferRetries = statusRetried;
  _bufferExpectationFailed = expectationRetried;
}

ResponseStreamer::Coding ResponseStreamer::selectDecoder(std::string_view contentEncoding) {
  // Codings are compared exactly: the response parsers lower-case received Content-Encoding values.
  assert(!LowerAsciiKey::ContainsUpperAscii(contentEncoding));
  if (contentEncoding.contains(',')) {
    // Stacked codings are decoded whole, once buffered: they must all be supported.
    for (http::HeaderValueReverseTokensIterator it(contentEncoding); it.hasNext();) {
      if (ParseSupportedContentCoding(it.next()) == kUnsupportedEncoding) {
        return Coding::Unsupported;
      }
    }
    return Coding::Buffered;
  }
  const Encoding encoding = ParseSupportedContentCoding(contentEncoding);
  if (encoding == kUnsupportedEncoding) {
    return Coding::Unsupported;
  }
  switch (encoding) {
#ifdef AERONET_ENABLE_ZLIB
    case Encoding::gzip:
      [[fallthrough]];
    case Encoding::deflate: {
      ZlibDecoder& decoder = _pCodec->decompressionState.zlibDecoder;
      decoder.setVariant(encoding == Encoding::gzip ? ZlibVariant::gzip : ZlibVariant::deflate);
      _decoder = decoder.makeContext();
      break;
    }
#endif
#ifdef AERONET_ENABLE_ZSTD
    case Encoding::zstd:
      _decoder = _pCodec->decompressionState.zstdDecoder.makeContext();
      break;
#endif
#ifdef AERONET_ENABLE_BROTLI
    case Encoding::br:
      _decoder = _pCodec->decompressionState.brotliDecoder.makeContext();
      break;
#endif
    default:
      assert(encoding == Encoding::none);
      break;
  }
  _encoding = encoding;
  return Coding::Streamed;
}

HttpClientErrc ResponseStreamer::startResponse(HttpResponse& head, ResponseBodyInfo body, bool hasContentEncoding,
                                               bool& stream) {
  assert(active());
  stream = false;
  const http::StatusCode status = head.status();
  if ((_bufferRedirects && IsRedirectStatus(status) && !head.headerValueOrEmpty(http::Location).empty()) ||
      (_bufferRetries && _pConfig->retry.retryStatuses.contains(status)) ||
      (_bufferExpectationFailed && status == http::StatusCodeExpectationFailed)) {
    return HttpClientErrc::noError;  // this response will be followed or retried, not delivered
  }
  assert(hasContentEncoding == head.hasHeader(http::ContentEncoding));
  const std::string_view contentEncoding = hasContentEncoding && _pConfig->decompression.enable
                                               ? head.headerValueOrEmpty(http::ContentEncoding)
                                               : std::string_view{};
  if (!contentEncoding.empty()) {
    switch (selectDecoder(contentEncoding)) {
      case Coding::Buffered:
        return HttpClientErrc::noError;
      case Coding::Unsupported:
        // Rejected like a buffered body would be, without receiving it first.
        log::error("HTTP client: unsupported Content-Encoding '{}' of a streamed response",
                   LogEscaped(contentEncoding));
        _error = HttpClientErrc::malformedResponse;
        return _error;
      default:
        break;
    }
    // The sink receives the decoded body, the head telling how it was received. Its Content-Length counts the coded
    // bytes, which are otherwise only known at the end (see finish()).
    const std::size_t encodedLength = body.sizeKnown() ? body.size : 0;
    _encodedLengthAtEnd = !body.sizeKnown();
    if (_encoding != Encoding::none) {
      body.size = ResponseBodyInfo::kUnknownSize;  // the size of the decoded body is not known in advance
    }
    HttpCodec::RecordOriginalEncoding(head, contentEncoding, encodedLength);
  }
  if (body.contentType.empty()) {
    body.contentType = http::ContentTypeApplicationOctetStream;
  }
  stream = true;
  _headDelivered = true;
  if (!_pSink->onHead(head, body)) {
    log::debug("HTTP client: transfer aborted by the response body sink at the head");
    _error = HttpClientErrc::aborted;
  }
  return _error;
}

bool ResponseStreamer::deliver(std::string_view data) {
  if (!_pSink->onBody(data)) {
    log::debug("HTTP client: transfer aborted by the response body sink");
    _error = HttpClientErrc::aborted;
    return false;
  }
  return true;
}

bool ResponseStreamer::decode(std::string_view chunk, bool finalChunk) {
  const DecompressionConfig& cfg = _pConfig->decompression;
  RawChars& out = _pCodec->decompressOut;
  // The expansion ratio is that of the whole body, as for a buffered one. While the body arrives, it is checked
  // against at least one decoder chunk of input, so that a very compressible start (zeroes) does not fail a body whose
  // overall ratio is fine.
  const std::size_t compressedBytes = _compressedBytes + chunk.size();
  const std::size_t ratioBase =
      finalChunk ? compressedBytes : std::max<std::size_t>(compressedBytes, cfg.decoderChunkSize);
  const std::size_t maxDecodedBytes = cfg.computePlainBytesLimit(ratioBase);
  // The decoders stop at the limit, so that a bomb is not inflated by a single call before being refused. The limit of
  // the final chunk may be below the bytes decoded already. Unused when no decoder is compiled in.
  [[maybe_unused]] const std::size_t budget = maxDecodedBytes - std::min(maxDecodedBytes, _decodedBytes);
  const std::size_t sizeBefore = out.size();
  bool decoded = false;
  switch (_encoding) {
#ifdef AERONET_ENABLE_ZLIB
    case Encoding::gzip:
      [[fallthrough]];
    case Encoding::deflate:
      decoded = static_cast<ZlibDecoderContext*>(_decoder)->decompressChunk(chunk, finalChunk, budget,
                                                                            cfg.decoderChunkSize, out);
      break;
#endif
#ifdef AERONET_ENABLE_ZSTD
    case Encoding::zstd:
      decoded = static_cast<ZstdDecoderContext*>(_decoder)->decompressChunk(chunk, finalChunk, budget,
                                                                            cfg.decoderChunkSize, out);
      break;
#endif
    default:
#ifdef AERONET_ENABLE_BROTLI
      // selectDecoder() only selects the compiled-in codings, and none is never decoded.
      assert(_encoding == Encoding::br);
      decoded = static_cast<BrotliDecoderContext*>(_decoder)->decompressChunk(chunk, finalChunk, budget,
                                                                              cfg.decoderChunkSize, out);
#endif
      break;
  }
  _compressedBytes = compressedBytes;
  _decodedBytes += out.size() - sizeBefore;
  // A decoder exceeding its budget fails with more bytes decoded, any other failure is a corrupt or truncated body.
  if (_decodedBytes > maxDecodedBytes) {
    log::error("HTTP client: streamed {} response body exceeds the decompression limits ({} bytes decoded from {})",
               GetEncodingStr(_encoding), _decodedBytes, _compressedBytes);
    _error = HttpClientErrc::responseTooLarge;
    return false;
  }
  if (!decoded) {
    log::error("HTTP client: cannot decode the streamed {} response body (after {} bytes decoded from {})",
               GetEncodingStr(_encoding), _decodedBytes, _compressedBytes);
    _error = HttpClientErrc::malformedResponse;
    return false;
  }
  return true;
}

bool ResponseStreamer::feed(std::string_view data) {
  assert(!data.empty());
  if (_encoding == Encoding::none) {
    _compressedBytes += data.size();
    return deliver(data);
  }
  RawChars& out = _pCodec->decompressOut;
  out.clear();
  return decode(data, false) && (out.empty() || deliver(out));
}

bool ResponseStreamer::finish(HttpResponse& head) {
  // Nothing to check for an identity body, or an empty content-coded one. Otherwise, all the received bytes are
  // decoded already: an empty final chunk checks that they complete the coded stream, and the expansion ratio of the
  // whole body.
  if (_encoding != Encoding::none && _compressedBytes != 0 && !decode({}, true)) {
    return false;
  }
  if (_encodedLengthAtEnd && _compressedBytes != 0) {
    // The head has no body: the line is appended cheaply.
    head.headerAddLine(http::OriginalEncodedLengthHeaderName, _compressedBytes);
  }
  return true;
}

void ResponseStreamer::setBufferedBody(std::string_view body, std::string_view contentType) {
  _bufferedBody = body;
  _bufferedContentType.assign(contentType);
}

HttpClientErrc ResponseStreamer::deliverBuffered(const HttpResponse& head) {
  assert(active() && !_headDelivered);
  _headDelivered = true;
  if (_bufferedBody.empty()) {
    return _pSink->onHead(head, ResponseBodyInfo{.contentType = {}, .size = 0}) ? HttpClientErrc::noError
                                                                                : HttpClientErrc::aborted;
  }
  // Only bodyless responses, redirects that are not followed and bodies with stacked codings are delivered this way.
  const std::string_view contentType =
      _bufferedContentType.empty() ? http::ContentTypeApplicationOctetStream : std::string_view(_bufferedContentType);
  if (!_pSink->onHead(head, ResponseBodyInfo{.contentType = contentType, .size = _bufferedBody.size()}) ||
      !_pSink->onBody(_bufferedBody)) {
    return HttpClientErrc::aborted;
  }
  return HttpClientErrc::noError;
}

}  // namespace aeronet::internal
