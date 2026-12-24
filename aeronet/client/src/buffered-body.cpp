#include "buffered-body.hpp"

#include <cassert>
#include <cstddef>
#include <string_view>
#include <utility>

#include "aeronet/http-client-error.hpp"
#include "aeronet/http-codec-result.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/http-response-access.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet::internal {

namespace {

// Largest body copied next to the head of its response whatever its buffer: cheaper than an allocation of its own.
constexpr std::size_t kMaxCopiedBodySize = 4096;

}  // namespace

HttpClientErrc DecodeBufferedBody(const BodyDecodeContext& context, HttpResponse& head, BufferedBody& body) {
  const std::string_view contentEncoding = head.headerValueOrEmpty(http::ContentEncoding);
  if (contentEncoding.empty()) {
    return HttpClientErrc::noError;
  }
  const std::string_view encoded = body.data;
  if (!encoded.empty()) {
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
