#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "aeronet/http2-frame-types.hpp"

namespace aeronet::http2 {

struct DecodedHeaders;

/// Observer for connection-level events. At most one sink is attached per connection
/// (1:1 with the owning protocol handler or client engine).
/// A callback may send on, reset or finalize streams of the connection, but must not open a new one: the connection
/// keeps an iterator to the stream of the frame being processed across its callbacks.
class EventSink {
 public:
  virtual ~EventSink() = default;

  /// A header block was decoded on a stream. The sink may take its headers over (see DecodedHeaders): they are only
  /// valid until the next header block is decoded otherwise.
  virtual void onHeadersDecoded(uint32_t streamId, DecodedHeaders& decodedHeaders, bool endStream) = 0;

  virtual void onData(uint32_t streamId, std::span<const std::byte> data, bool endStream) = 0;

  /// A stream was reset, after its onStreamClosed: by the peer (`byPeer`, RST_STREAM received), or by this endpoint
  /// (sendRstStream(), a stream error of the peer such as a malformed field section or one above maxHeaderListSize).
  virtual void onStreamReset(uint32_t streamId, ErrorCode errorCode, bool byPeer) = 0;

  virtual void onStreamClosed(uint32_t streamId) = 0;

  virtual void onGoAway(uint32_t lastStreamId, ErrorCode errorCode, std::string_view debugData) = 0;

  /// Flow-control credit was granted: to the stream 'streamId' by a WINDOW_UPDATE, or to every stream (streamId 0) by a
  /// WINDOW_UPDATE of the connection or an increase of SETTINGS_INITIAL_WINDOW_SIZE (RFC 9113 §6.9.2).
  virtual void onWindowUpdate(uint32_t streamId, uint32_t increment) = 0;
};

}  // namespace aeronet::http2