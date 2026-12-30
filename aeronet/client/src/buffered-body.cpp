#include "buffered-body.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

#include "aeronet/decompression-config.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-codec-result.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/http-response-access.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/timedef.hpp"

namespace aeronet::internal {

namespace {

// Largest body copied next to the head of its response whatever its buffer: cheaper than an allocation of its own.
constexpr std::size_t kMaxCopiedBodySize = 4096;

}  // namespace

bool BodyPredecoder::decodePiece(const BodyDecodeContext& context, std::string_view encoded, bool finalPiece) {
  const DecompressionConfig& config = *context.pConfig;
  if (encoded.size() > config.maxCompressedBytes) {
    _disabled = true;
    return false;
  }
  const std::size_t maxDecodedBytes = config.computePlainBytesLimit(encoded.size());
  const auto decodedBytes = static_cast<std::size_t>(context.pOut->size());
  assert(decodedBytes <= maxDecodedBytes);  // the limit grows with the body
  uint32_t growth = config.decoderChunkSize;
  if (_declaredSize != 0 && decodedBytes <= _declaredSize && _declaredSize <= maxDecodedBytes) {
    // The exact room, as for a body decoded at once, plus the byte that a decoder always gets.
    const std::size_t room = static_cast<std::size_t>(_declaredSize) + 1U;
    context.pOut->reserve(room);
    growth = static_cast<uint32_t>(std::min<std::size_t>(growth, room - decodedBytes));
  }
  if (!context.pState->decompressChunk(_encoding, encoded.substr(_nbDecoded), finalPiece,
                                       maxDecodedBytes - decodedBytes, growth, *context.pOut)) {
    _disabled = true;
    return false;
  }
  _nbDecoded = encoded.size();
  return true;
}

bool BodyPredecoder::decode(const BodyDecodeContext& context, const HttpResponse& head, std::string_view received,
                            SteadyClock::time_point now) {
  if (_pieceStart == SteadyClock::time_point{}) {
    _pieceStart = now;
  }
  const std::size_t pieceBytes = received.size() - _nbDecoded;
  if (_disabled || pieceBytes < kMinPieceBytes ||
      now - _pieceStart > static_cast<int64_t>(pieceBytes) * kMaxTimePerByte) {
    return false;
  }
  _pieceStart = now;  // the next piece is received while this one is decoded
  if (_nbDecoded == 0) {
    _encoding = ParseSupportedContentCoding(head.headerValueOrEmpty(http::ContentEncoding));
    if (_encoding == Encoding::none || _encoding == kUnsupportedEncoding) {
      _disabled = true;  // stacked codings are decoded one after the other
      return false;
    }
    _declaredSize = DecompressionState::DeclaredSize(_encoding, received);
    context.pOut->clear();
    context.pState->startBody(_encoding);
  }
  decodePiece(context, received.substr(0, _nbDecoded + std::min(pieceBytes, kMaxPieceBytes)), false);
  return true;
}

bool BodyPredecoder::finish(const BodyDecodeContext& context, std::string_view encoded) {
  return !_disabled && _nbDecoded != 0 && decodePiece(context, encoded, true);
}

HttpClientErrc DecodeBufferedBody(const BodyDecodeContext& context, HttpResponse& head, BufferedBody& body,
                                  BodyPredecoder predecoder) {
  const std::string_view contentEncoding = head.headerValueOrEmpty(http::ContentEncoding);
  if (contentEncoding.empty()) {
    return HttpClientErrc::noError;
  }
  const std::string_view encoded = body.data;
  if (predecoder.finish(context, encoded)) {
    body = {.data = *context.pOut, .pOwner = context.pOut};
  } else if (!encoded.empty()) {
    const RequestDecompressionResult res = HttpCodec::DecompressFullBody(
        *context.pState, *context.pConfig, contentEncoding, encoded, *context.pOut, *context.pTmp, body.data);
    if (res.status != http::StatusCodeOK) {
      return res.status == http::StatusCodePayloadTooLarge ? HttpClientErrc::responseTooLarge
                                                           : HttpClientErrc::malformedResponse;
    }
    if (body.data.data() != encoded.data()) {
      // Decoded (identity codings return the body itself): the whole result is in pOut.
      assert(body.data.data() == context.pOut->data() && body.data.size() == context.pOut->size());
      body.pOwner = context.pOut;
    }
  }
  HttpCodec::RecordOriginalEncoding(head, contentEncoding, encoded.size());
  return HttpClientErrc::noError;
}

void InstallBufferedBody(HttpResponse& resp, const BufferedBody& body, std::string_view contentType) {
  if (contentType.empty()) {
    contentType = http::ContentTypeApplicationOctetStream;
  }
  RawChars* const pOwner = body.pOwner;
  if (pOwner == nullptr || body.data.empty()) {
    resp.body(body.data, contentType);
    return;
  }

  assert(body.data.data() >= pOwner->data());
  const std::size_t bodyOffset = static_cast<std::size_t>(body.data.data() - pOwner->data());
  assert(bodyOffset <= pOwner->size());
  assert(body.data.size() == pOwner->size() - bodyOffset);
  if (pOwner->capacity() - body.data.size() > body.data.size() || body.data.size() <= kMaxCopiedBodySize) {
    resp.body(body.data, contentType);
    pOwner->clear();
    return;
  }

  RawChars replacement(pOwner->capacity());
  HttpResponseAccess::SetCapturedBody(resp, contentType, std::move(*pOwner), bodyOffset);
  *pOwner = std::move(replacement);
}

}  // namespace aeronet::internal
