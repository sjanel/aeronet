#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <span>
#include <string_view>

#include "aeronet/hpack.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-event-sink.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/sv-to-sv-map.hpp"

namespace aeronet::http2 {

/// Test-only EventSink: each event forwards to an optional std::function, defaulting to no-op. Binds itself to the
/// connection on construction and detaches on destruction, so lifetime bugs (sink outliving/outlived-by the connection)
/// fail loudly instead of dangling. Field names use the "Fn" suffix to avoid clashing with the virtual methods they
/// implement (onStreamClosed the method vs. onStreamClosedFn the assignable hook).
class RecordingEventSink final : public EventSink {
 public:
  explicit RecordingEventSink(http2::Http2Connection& conn) noexcept : _conn(conn) { _conn.setEventSink(this); }

  RecordingEventSink(const RecordingEventSink&) = delete;
  RecordingEventSink(RecordingEventSink&&) noexcept = delete;
  RecordingEventSink& operator=(const RecordingEventSink&) = delete;
  RecordingEventSink& operator=(RecordingEventSink&&) noexcept = delete;

  ~RecordingEventSink() override { _conn.setEventSink(nullptr); }

  void onHeadersDecoded(uint32_t sid, DecodedHeaders& decodedHeaders, bool es) override {
    if (onHeadersDecodedFn) {
      // The hooks see the pseudo-header fields among the regular ones, as in the header block, and the first line of
      // the repeated fields of a response.
      SvToSvMap headers = decodedHeaders.headers;
      for (const auto& [name, value] : decodedHeaders.fieldLines) {
        headers.emplace(name, value);
      }
      for (std::size_t idx = 0; idx < std::size(kPseudoHeaderNames); ++idx) {
        if (decodedHeaders.hasPseudoHeader(static_cast<PseudoHeader>(idx))) {
          headers.emplace(kPseudoHeaderNames[idx], decodedHeaders.pseudoHeaders[idx]);
        }
      }
      onHeadersDecodedFn(sid, headers, es);
    }
  }
  void onData(uint32_t sid, std::span<const std::byte> data, bool es) override {
    if (onDataFn) {
      onDataFn(sid, data, es);
    }
  }
  void onStreamReset(uint32_t sid, http2::ErrorCode ec, bool byPeer) override {
    lastResetByPeer = byPeer;
    if (onStreamResetFn) {
      onStreamResetFn(sid, ec);
    }
  }
  void onStreamClosed(uint32_t sid) override {
    if (onStreamClosedFn) {
      onStreamClosedFn(sid);
    }
  }
  void onGoAway(uint32_t last, http2::ErrorCode ec, std::string_view dbg) override {
    if (onGoAwayFn) {
      onGoAwayFn(last, ec, dbg);
    }
  }
  void onWindowUpdate(uint32_t sid, uint32_t inc) override {
    if (onWindowUpdateFn) {
      onWindowUpdateFn(sid, inc);
    }
  }

  std::function<void(uint32_t, const SvToSvMap&, bool)> onHeadersDecodedFn;
  std::function<void(uint32_t, std::span<const std::byte>, bool)> onDataFn;
  std::function<void(uint32_t, http2::ErrorCode)> onStreamResetFn;
  std::function<void(uint32_t)> onStreamClosedFn;
  std::function<void(uint32_t, http2::ErrorCode, std::string_view)> onGoAwayFn;
  std::function<void(uint32_t, uint32_t)> onWindowUpdateFn;
  bool lastResetByPeer{false};  // byPeer of the last onStreamReset

 private:
  http2::Http2Connection& _conn;
};

/// Append a field to an HPACK block as a "Literal Header Field without Indexing - New Name" (RFC 7541 §6.2.2), without
/// Huffman coding. Unlike HpackEncoder, it encodes any name, an invalid one (with upper-case letters) included. The
/// dynamic table of the decoder is left untouched.
inline void AppendLiteralField(RawBytes& block, std::string_view name, std::string_view value) {
  block.push_back(std::byte{0});
  for (const std::string_view str : {name, value}) {
    // H = 0, then the length as an integer on a 7-bit prefix (RFC 7541 §5.1).
    std::size_t length = str.size();
    if (length < 0x7FU) {
      block.push_back(static_cast<std::byte>(length));
    } else {
      block.push_back(std::byte{0x7F});
      for (length -= 0x7FU; length >= 0x80U; length >>= 7U) {
        block.push_back(static_cast<std::byte>((length & 0x7FU) | 0x80U));
      }
      block.push_back(static_cast<std::byte>(length));
    }
    block.append(reinterpret_cast<const std::byte*>(str.data()), str.size());
  }
}

}  // namespace aeronet::http2