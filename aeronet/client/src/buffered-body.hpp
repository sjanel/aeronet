#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/decompression-config.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/http-client-codec.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/timedef.hpp"

namespace aeronet {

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

// The decoders of `codec` with the limits of `config`, or none (null state) when the decompression is disabled.
[[nodiscard]] inline BodyDecodeContext MakeDecodeContext(HttpClientCodec& codec,
                                                         const DecompressionConfig& config) noexcept {
  if (!config.enable) {
    return {};
  }
  return {
      .pState = &codec.decompressionState,
      .pConfig = &config,
      .pOut = &codec.decompressOut,
      .pTmp = &codec.decompressTmp,
  };
}

// Decodes a body with a single content coding while the rest of it is awaited, instead of waiting idle. After a
// failure, DecodeBufferedBody() decodes the whole body: its result does not depend on how the body is received.
class BodyPredecoder {
 public:
  // Smallest piece decoded: the decoders copy their window after each one, and a smaller one saves no noticeable time.
  static constexpr std::size_t kMinPieceBytes = 32UL << 10U;

  // Largest piece decoded at once, so that the reception does not wait for long: its deadline is still running.
  static constexpr std::size_t kMaxPieceBytes = 128UL << 10U;

  // Slowest reception (about 270 Mb/s) of a body decoded ahead. Below, the decoding is short compared to the reception,
  // and costs up to twice its CPU: the window of the decoder leaves the caches between two pieces.
  static constexpr std::chrono::nanoseconds kMaxTimePerByte{30};

  // Decodes the next piece of `received`, the start of the coded body of `head` received at `now`, if at least
  // kMinPieceBytes came fast enough. To call before each wait for the rest of the body: returns whether it took the
  // time of a decoding, after which the next bytes may be there.
  bool decode(const BodyDecodeContext& context, const HttpResponse& head, std::string_view received,
              SteadyClock::time_point now);

  // Decodes the rest of `encoded`, the whole coded body. Returns whether the output buffer of `context` holds the
  // decoded one: false when nothing was decoded ahead, or after a failure.
  [[nodiscard]] bool finish(const BodyDecodeContext& context, std::string_view encoded);

 private:
  bool decodePiece(const BodyDecodeContext& context, std::string_view encoded, bool finalPiece);

  SteadyClock::time_point _pieceStart;  // when the reception of the next piece started
  std::size_t _nbDecoded{0};            // bytes of the coded body given to the decoder
  uint64_t _declaredSize{0};            // decoded size declared by the start of the body, 0 if unknown
  Encoding _encoding{Encoding::none};
  bool _disabled{false};  // after a failure, or for other codings than a single supported one
};

// Decodes `body` when `head` has a Content-Encoding, which is replaced by the x-aeronet-original-* headers (see
// HttpCodec::RecordOriginalEncoding()). An empty body, or one with identity codings only, has nothing to decode: it is
// left as is. Returns responseTooLarge beyond the decompression limits, malformedResponse for any other failure.
// `head` must not have its body yet, so that its headers change cheaply. `predecoder` may have decoded the start of
// `body` in the output buffer of `context`.
[[nodiscard]] HttpClientErrc DecodeBufferedBody(const BodyDecodeContext& context, HttpResponse& head,
                                                BufferedBody& body, BodyPredecoder predecoder = {});

// Sets `body` as the body of `resp`, of type application/octet-stream when `contentType` is empty. The allocation of a
// suitably-sized owner moves to the response, without copy, and is replaced by an empty one of the same capacity. A
// body without owner, small, or whose owner is over twice its size, is copied: the response does not pin a large
// scratch buffer, which the client keeps for the next ones.
void InstallBufferedBody(HttpResponse& resp, const BufferedBody& body, std::string_view contentType);

}  // namespace internal
}  // namespace aeronet
