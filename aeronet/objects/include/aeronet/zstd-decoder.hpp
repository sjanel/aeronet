#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "aeronet/buffer-cache.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet {

class ZstdDecoderContext {
 public:
  ZstdDecoderContext() noexcept = default;

  ZstdDecoderContext(const ZstdDecoderContext&) = delete;
  ZstdDecoderContext& operator=(const ZstdDecoderContext&) = delete;
  ZstdDecoderContext(ZstdDecoderContext&& rhs) noexcept;
  ZstdDecoderContext& operator=(ZstdDecoderContext&& rhs) noexcept;

  ~ZstdDecoderContext();

  // Feed a compressed chunk into the context.
  // When finalChunk is true, the caller does not provide any additional input: a frame left incomplete is an error.
  // An empty chunk decodes nothing: with finalChunk, it only tells whether the input given since init() ends with a
  // complete frame (so a caller not knowing which chunk is the last one can signal the end of its input afterwards).
  // Returns true on success, false on failure (e.g. decompression error or exceeding maxDecompressedBytes).
  // maxDecompressedBytes bounds the bytes this call appends to out (the caller passes what is left of its budget):
  // exceeding it fails with more than maxDecompressedBytes bytes appended.
  bool decompressChunk(std::string_view chunk, bool finalChunk, std::size_t maxDecompressedBytes,
                       uint32_t decoderChunkSize, RawChars& out);

  void init();

 private:
  internal::BufferCache _cache;
  void* _pState{};
  bool _frameComplete{false};  // the input decoded so far ends with a complete frame
};

class ZstdDecoder {
 public:
  // Attempts to fully decompress input into out (append). Returns true on success; false on error
  // or if decompressed size would exceed maxDecompressedBytes. Uses an adaptive growth strategy
  // since the uncompressed size may be unknown (no content size header present in frame).
  bool decompressFull(std::string_view input, std::size_t maxDecompressedBytes, uint32_t decoderChunkSize,
                      RawChars& out);

  // The decompressed size declared by the zstd frame starting `input`, 0 if none is.
  static uint64_t DeclaredSize(std::string_view input) noexcept;

  // Whether the zstd frame starting `input` declares a decompressed size above maxDecompressedBytes, which
  // decompressFull() rejects without decoding.
  static bool DeclaresMoreThan(std::string_view input, std::size_t maxDecompressedBytes) noexcept;

  ZstdDecoderContext* makeContext() {
    _ctx.init();
    return &_ctx;
  }

  // The context of the last makeContext().
  ZstdDecoderContext* context() noexcept { return &_ctx; }

 private:
  ZstdDecoderContext _ctx;
};

}  // namespace aeronet
