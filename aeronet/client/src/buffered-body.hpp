#pragma once

#include <string_view>

#include "aeronet/http-client-error.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet {

struct DecompressionConfig;
struct DecompressionState;
class HttpResponse;

namespace internal {

// The body of a response received whole, over any HTTP version: a view into a scratch buffer of the client.
struct BufferedBody {
  std::string_view data;
  RawChars* pOwner{nullptr};  // the buffer ending with `data`, whose allocation a response can take over, if any
};

// The decoders of the client and their scratch buffers, all borrowed.
struct BodyDecodeContext {
  DecompressionState* pState{nullptr};
  const DecompressionConfig* pConfig{nullptr};
  RawChars* pOut{nullptr};  // receives the decoded body
  RawChars* pTmp{nullptr};  // scratch of the stacked codings
};

// Decodes `body` when `head` has a Content-Encoding, which is replaced by the x-aeronet-original-* headers (see
// HttpCodec::RecordOriginalEncoding()). An empty body, or one with identity codings only, has nothing to decode: it is
// left as is. Returns responseTooLarge beyond the decompression limits, malformedResponse for any other failure.
// `head` must not have its body yet, so that its headers change cheaply.
[[nodiscard]] HttpClientErrc DecodeBufferedBody(const BodyDecodeContext& context, HttpResponse& head,
                                                BufferedBody& body);

// Sets `body` as the body of `resp`, of type application/octet-stream when `contentType` is empty. The allocation of a
// suitably-sized owner moves to the response, without copy, and is replaced by an empty one of the same capacity. A
// body without owner, or whose owner is over twice its size, is copied: the response does not pin a large scratch
// buffer, which the client keeps for the next ones.
void InstallBufferedBody(HttpResponse& resp, const BufferedBody& body, std::string_view contentType);

}  // namespace internal
}  // namespace aeronet
