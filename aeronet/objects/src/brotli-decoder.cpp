#include "aeronet/brotli-decoder.hpp"

#include <brotli/decode.h>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <new>
#include <string_view>
#include <utility>

#include "aeronet/buffer-cache.hpp"
#include "aeronet/decoder-buffer-manager.hpp"
#include "aeronet/log.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet {

namespace {

void* BrotliAlloc(void* opaque, std::size_t size) {
  return static_cast<internal::BufferCache*>(opaque)->allocate(size);
}

void BrotliFree(void* opaque, void* address) noexcept {
  static_cast<internal::BufferCache*>(opaque)->deallocate(address);
}

}  // namespace

BrotliDecoderContext::BrotliDecoderContext(BrotliDecoderContext&& rhs) noexcept
    : _cache(std::move(rhs._cache)), _pState(std::exchange(rhs._pState, nullptr)) {}

BrotliDecoderContext& BrotliDecoderContext::operator=(BrotliDecoderContext&& rhs) noexcept {
  if (this != &rhs) [[likely]] {
    BrotliDecoderDestroyInstance(reinterpret_cast<BrotliDecoderState*>(_pState));
    _cache = std::move(rhs._cache);
    _pState = std::exchange(rhs._pState, nullptr);
  }
  return *this;
}

BrotliDecoderContext::~BrotliDecoderContext() {
  BrotliDecoderDestroyInstance(reinterpret_cast<BrotliDecoderState*>(_pState));
}

void BrotliDecoderContext::init() {
  // Destroy and recreate with custom allocator to reuse cached buffers
  BrotliDecoderDestroyInstance(reinterpret_cast<BrotliDecoderState*>(_pState));
  _pState = BrotliDecoderCreateInstance(BrotliAlloc, BrotliFree, &_cache);
  if (_pState == nullptr) [[unlikely]] {
    throw std::bad_alloc();
  }
}

bool BrotliDecoderContext::decompressChunk(std::string_view chunk, bool finalChunk, std::size_t maxDecompressedBytes,
                                           uint32_t decoderChunkSize, RawChars& out) {
  if (chunk.empty()) {
    return !finalChunk || BrotliDecoderIsFinished(reinterpret_cast<const BrotliDecoderState*>(_pState)) != BROTLI_FALSE;
  }

  const auto* nextIn = reinterpret_cast<const uint8_t*>(chunk.data());
  std::size_t availIn = chunk.size();

  DecoderBufferManager decoderBufferManager(out, decoderChunkSize, maxDecompressedBytes);

  auto* pState = reinterpret_cast<BrotliDecoderState*>(_pState);

  while (true) {
    const std::size_t room = decoderBufferManager.nextReserve();
    auto* nextOut = reinterpret_cast<uint8_t*>(out.data() + out.size());
    std::size_t availOut = room;

    const auto res = BrotliDecoderDecompressStream(pState, &availIn, &nextIn, &availOut, &nextOut, nullptr);
    if (res == BROTLI_DECODER_RESULT_ERROR) [[unlikely]] {
      log::debug("BrotliDecoderDecompressStream failed with error code {}",
                 static_cast<int>(BrotliDecoderGetErrorCode(pState)));
      return false;
    }
    out.addSize(room - availOut);
    if (decoderBufferManager.limitExceeded()) {
      log::debug("BrotliDecoderContext::decompressChunk - exceeded max decompressed size of {}", maxDecompressedBytes);
      return false;
    }
    if (res == BROTLI_DECODER_RESULT_SUCCESS) {
      return availIn == 0;
    }
    // More input is also asked for while decoded bytes that did not fit in the room are pending: the next iterations
    // flush them.
    if (res == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT && BrotliDecoderHasMoreOutput(pState) == BROTLI_FALSE) {
      return !finalChunk;
    }
    assert(availOut == 0);
  }
}

}  // namespace aeronet
