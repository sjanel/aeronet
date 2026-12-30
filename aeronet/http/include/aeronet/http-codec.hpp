#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "aeronet/accept-encoding-negotiation.hpp"
#include "aeronet/compression-config.hpp"
#include "aeronet/decompression-config.hpp"
#include "aeronet/encoder-result.hpp"
#include "aeronet/encoder.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/http-codec-result.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-trim.hpp"
#include "aeronet/sv-to-sv-map.hpp"

#ifdef AERONET_ENABLE_BROTLI
#include "aeronet/brotli-decoder.hpp"
#include "aeronet/brotli-encoder.hpp"
#endif

#ifdef AERONET_ENABLE_ZLIB
#include "aeronet/zlib-decoder.hpp"
#include "aeronet/zlib-encoder.hpp"
#endif

#ifdef AERONET_ENABLE_ZSTD
#include "aeronet/zstd-decoder.hpp"
#include "aeronet/zstd-encoder.hpp"
#endif

namespace aeronet {

// All decoders / encoders use custom allocators (BufferCache or BrotliScratch) to reuse memory across sessions.

struct DecompressionState {
  // The decoded size that a body coded with 'encoding' declares at its 'start', 0 if unknown: only zstd declares one.
  static uint64_t DeclaredSize(Encoding encoding, std::string_view start) noexcept;

  // Starts a body decoded piece by piece with decompressChunk(). 'encoding' is a coding compiled in, not none.
  void startBody(Encoding encoding);

  // Decodes the next piece of the body started with 'encoding' (see decompressChunk() of the decoder contexts).
  bool decompressChunk(Encoding encoding, std::string_view chunk, bool finalChunk, std::size_t maxDecompressedBytes,
                       uint32_t decoderChunkSize, RawChars& out);

#ifdef AERONET_ENABLE_BROTLI
  BrotliDecoder brotliDecoder;
#endif

#ifdef AERONET_ENABLE_ZLIB
  ZlibDecoder zlibDecoder;
#endif

#ifdef AERONET_ENABLE_ZSTD
  ZstdDecoder zstdDecoder;
#endif
};

struct CompressionState {
  CompressionState() noexcept = default;

  explicit CompressionState(const CompressionConfig& cfg) noexcept;

  EncoderResult encodeFull(Encoding encoding, std::string_view data, std::size_t availableCapacity, char* buf);

  // Initializes a new internally-owned encoder context and returns a pointer to it (reused across calls).
  EncoderContext* makeContext(Encoding encoding);

  // returns a pointer to an internally-owned encoder context for the given encoding, or nullptr if the encoding is not
  // supported.
  EncoderContext* context(Encoding encoding);

  EncodingSelector selector;
  const CompressionConfig* pCompressionConfig{nullptr};

#ifdef AERONET_ENABLE_BROTLI
  BrotliEncoder brotliEncoder;
#endif

#ifdef AERONET_ENABLE_ZLIB
  ZlibEncoder zlibEncoder;
#endif

#ifdef AERONET_ENABLE_ZSTD
  ZstdEncoder zstdEncoder;
#endif
};

class HttpCodec {
 public:
  // Try to compress the response body with the given encoding. Returns true if compression was applied, false if not
  // (either because the encoding is not supported, or because compression failed or did not meet config thresholds). On
  // true return, the response is modified in-place with the compressed body and appropriate headers. On false return,
  // the response is left unmodified.
  static CompressResponseResult TryCompressBody(CompressionState& compressionState, Encoding encoding,
                                                HttpMessage& msg);

  // Whether the body of 'msg' is eligible for compression for its Content-Type (see
  // CompressionConfig::isContentTypeAllowed()), only looked up when the allowlist is not empty (the default).
  [[nodiscard]] static bool IsContentTypeAllowed(const CompressionConfig& compressionConfig,
                                                 const HttpMessage& msg) noexcept;

  // Whether a body of 'bodySize' bytes of type 'contentType', set when a response with status 'statusCode' is made, is
  // compressed for a peer accepting a coding when the response is finalized, provided that it shrinks enough: sent
  // uncompressed to a client accepting no coding, the response varies on Accept-Encoding too (RFC 9110 §12.5.5).
  [[nodiscard]] static bool IsCompressible(const CompressionConfig& compressionConfig, http::StatusCode statusCode,
                                           std::size_t bodySize, std::string_view contentType) noexcept {
    return bodySize != 0 && bodySize >= compressionConfig.minBytes && statusCode != http::StatusCodePartialContent &&
           compressionConfig.isContentTypeAllowed(TrimOws(contentType));
  }

  // Whether the body in memory of 'msg' is compressed for a peer accepting a coding, provided that it shrinks enough
  // (see TryCompressBody()): 'msg' has no Content-Encoding, and a body of at least minBytes of an allowed Content-Type.
  // Inline: checked for every response sent uncompressed, which is usually too small (see
  // HttpRequestView::prefinalizeHttpResponse()).
  [[nodiscard]] static bool IsCompressible(const CompressionConfig& compressionConfig,
                                           const HttpMessage& msg) noexcept {
    return !msg.hasContentEncoding() && msg.bodyInMemoryLength() >= compressionConfig.minBytes &&
           IsContentTypeAllowed(compressionConfig, msg);
  }

  /// Decompress request body for fixed-length requests (so they cannot contain any trailers).
  /// As for DecompressChunkedBody, maxCompressedBytes is not checked here: the protocols bound a body to decompress
  /// (WillDecompress) by it while it is received, from its declared length when known.
  static RequestDecompressionResult MaybeDecompressRequestBody(DecompressionState& decompressionState,
                                                               const DecompressionConfig& decompressionConfig,
                                                               HttpRequestView& request,
                                                               RawChars& bodyAndTrailersBuffer, RawChars& tmpBuffer);

  /// Check if decompression will be applied for the given request based on config and headers.
  /// This can be called before body decoding to determine the optimal path.
  /// As for the other decompression functions, the Content-Encoding value must be lower-case (as normalized by the
  /// request parsers).
  /// Returns true if decompression will be applied: its Content-Encoding has a coding other than identity (empty
  /// elements are ignored).
  static bool WillDecompress(const DecompressionConfig& decompressionConfig, const SvToSvMap& headersMap);

  /// Decompress chunked body directly from source chunks (avoids intermediate copy).
  /// The chunks span points to non-contiguous compressed data (from chunked transfer).
  /// Decompressed output goes to bodyAndTrailersBuffer.
  /// For a body for which WillDecompress was true when it started to be received: decompressionConfig may have been
  /// updated since, only its limits are used.
  /// Returns error result on failure, or empty result on success.
  static RequestDecompressionResult DecompressChunkedBody(DecompressionState& decompressionState,
                                                          const DecompressionConfig& decompressionConfig,
                                                          HttpRequestView& request,
                                                          std::span<const std::string_view> compressedChunks,
                                                          std::size_t compressedSize, RawChars& bodyAndTrailersBuffer,
                                                          RawChars& tmpBuffer);

  /// Decompress a fully-contiguous compressed body according to the given Content-Encoding header
  /// value, which must be lower-case (as normalized by the parsers). Supports stacked encodings (e.g.
  /// "gzip, br") and identity codings. The decompressed bytes
  /// are written into outBuffer (tmpBuffer is scratch for the multi-stage ping-pong) and `outDecompressed`
  /// is set to a view of the result (a view into one of the two buffers, or `compressedBody` itself when
  /// only identity codings were present so nothing was decoded). No header mutation is performed: callers
  /// own the message and adjust headers themselves. Reuses the exact same decoders/codepath as the
  /// server's inbound request decompression. Returns http::StatusCodeOK on success, and
  /// http::StatusCodePayloadTooLarge when a size limit (maxCompressedBytes, maxDecompressedBytes,
  /// maxExpansionRatio) is exceeded. compressedBody must not be empty: callers skip empty bodies, which have nothing to
  /// decode.
  static RequestDecompressionResult DecompressFullBody(DecompressionState& decompressionState,
                                                       const DecompressionConfig& decompressionConfig,
                                                       std::string_view contentEncoding,
                                                       std::string_view compressedBody, RawChars& outBuffer,
                                                       RawChars& tmpBuffer, std::string_view& outDecompressed);

  /// Tells, in the head of a message whose body is delivered decoded, how it was received, as
  /// MaybeDecompressRequestBody() does for a request: its Content-Encoding line becomes an
  /// x-aeronet-original-encoding line with the same value, at the same place, followed by
  /// x-aeronet-original-encoded-length: `encodedLength` (the body bytes before decoding) unless it is 0 (an empty body,
  /// or a coded size not known yet). `contentEncoding` is the value of the Content-Encoding line, a non-empty view into
  /// `msg`. Only before a body is set: the head grows at most once, by the bytes of the new header lines.
  static void RecordOriginalEncoding(HttpMessage& msg, std::string_view contentEncoding, std::size_t encodedLength);
};

}  // namespace aeronet
