#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <utility>

#include "aeronet/char-hexadecimal-converter.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/decimal-writer.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-dispatch.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/log.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/ndigits.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/system-error-message.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/writer-transport.hpp"

namespace aeronet {

/// HTTP/1.x transport backend for HttpResponseWriter.
/// Emits chunked transfer-encoding, fixed-length or (HTTP/1.0) close-delimited data over a TCP connection.
class Http1WriterTransport final : public IWriterTransport {
 public:
  Http1WriterTransport(internal::ServerContext& ctx, NativeHandle fd, const CorsPolicy* pCorsPolicy,
                       std::span<const ResponseMiddleware> routeResponseMiddleware)
      : _ctx(ctx), _fd(fd), _pCorsPolicy(pCorsPolicy), _routeResponseMiddleware(routeResponseMiddleware) {}

  void prepareHead(HttpResponse& response, const HttpRequestView& request) override {
    _ctx.requestPipeline().prepareStreamingHead(request, response, _routeResponseMiddleware, _pCorsPolicy);
  }

  bool emitHeaders(HttpResponse& response, const HttpRequestView& request, std::size_t declaredLength,
                   bool isHead) override {
    // 1xx, 204 and 304 responses end at the empty line after their headers: neither Transfer-Encoding nor
    // Content-Length may frame a body (RFC 9112 §6.1 and §6.3, RFC 9110 §8.6). A 205 has no content either, framed by a
    // Content-Length of 0 below.
    const bool bodyAllowed = http::StatusCodeAllowsBody(response.status());
    const bool hasDeclaredLength = declaredLength != kNoDeclaredLength;
    const bool unknownLength = bodyAllowed && !isHead && !hasDeclaredLength && !response.hasBodyFile();
    // An HTTP/1.0 client does not understand chunked encoding (RFC 9112 §6.1): a body of unknown length is delimited by
    // the close of the connection instead (RFC 9112 §6.3), and its trailers are dropped.
    const bool closeDelimited = unknownLength && request.version() == http::HTTP_1_0;
    const bool chunked = unknownLength && !closeDelimited;
    _chunked = chunked;

    // The head announces the close of the connection after this response, whatever its reason (RFC 9112 §9.6). It is
    // decided when the head is sent, so that it also announces a drain that began while the handler ran.
    if (closeDelimited || !_ctx.http1.isKeepAlive(request)) {
      response._opts.setClose();
      _closeAnnounced = true;
    }

    // Transfer-Encoding or Content-Length header. Without a declared length, the GET response is chunked: the HEAD one
    // has no Content-Length, as the length is not known (RFC 9110 §8.6). A declared length of 0 is an empty body with
    // a Content-Length of 0.
    if (chunked) {
      const std::size_t needed = http::HeaderSize(http::TransferEncoding.size(), http::chunked.size());

      response.reserve(response.sizeInlined() + needed);
      response.headerAddLineUnchecked(http::TransferEncoding, http::chunked);
    } else if (bodyAllowed && !response.hasBodyFile() && hasDeclaredLength) {
      const auto declaredLengthIntegralLen = ndigits(declaredLength);
      const std::size_t needed = http::HeaderSize(http::ContentLength.size(), declaredLengthIntegralLen);

      response.reserve(response.sizeInlined() + needed);
      char declaredLenBuf[std::numeric_limits<decltype(declaredLength)>::digits10 + 1];
      std::string_view declaredLenStr(declaredLenBuf,
                                      WriteUInt(declaredLenBuf, declaredLength, declaredLengthIntegralLen));
      response.headerAddLineUnchecked(http::ContentLength, declaredLenStr);
    } else if (response.status() == http::StatusCodeResetContent && request.method() != http::Method::HEAD) {
      // Unlike a 204, a 205 does not end at its headers: the empty body is framed (RFC 9110 §15.3.6), as for a buffered
      // response. The writer has dropped what the handler wrote.
      response.reserve(response.sizeInlined() + http::HeaderSize(http::ContentLength.size(), 1U));
      response.headerAddLineUnchecked(http::ContentLength, "0");
    }

    // The body is streamed separately (chunked framing, a fixed Content-Length declared above, or the close of the
    // connection), so the buffer finalized here is header-only: tell finalizeForHttp1 not to synthesize a
    // Content-Length: 0.
    response._opts.setStreamingBody();

    if (!queue(_ctx.connections.iterator(_fd),
               response.finalizeForHttp1(_ctx.dateHeader.current(), request.version(), response._opts, nullptr,
                                         _ctx.config.minCapturedBodySize))) {
      log::error("Http1WriterTransport: failed to enqueue headers fd # {} err={} msg={}", _fd, LastSystemError(),
                 SystemErrorMessage(LastSystemError()));
      return false;
    }
    return true;
  }

  bool emitData(std::string_view data) override {
    assert(!data.empty());

    if (_chunked) {
      // Format: hex-size\r\ndata\r\n
      const auto nbDigitsHex = HexDigits(data.size());
      const auto totalSize = nbDigitsHex + http::CRLF.size() + data.size() + http::CRLF.size();

      RawChars chunkBuffer(totalSize);
      char* pData = ToLowerHex(data.size(), chunkBuffer.data());

      pData = AppendFixed<http::CRLF>(pData);

      pData = Append(data, pData);

      CopyFixed<http::CRLF>(pData);
      chunkBuffer.setSize(totalSize);

      return enqueue(HttpMessageData(std::move(chunkBuffer)));
    }
    return enqueue(HttpMessageData(RawChars(data)));
  }

  bool emitEnd(RawChars trailers) override {
    if (!_chunked) {
      return true;  // Fixed-length or close-delimited: no end marker needed (trailers are dropped)
    }

    // Emit final chunk with optional trailers (RFC 7230 §4.1.2):
    //   0\r\n
    //   [trailer-name: value\r\n]*
    //   \r\n
    trailers.ensureAvailableCapacity(http::EndChunk.size());
    if (trailers.empty()) {
      trailers.unchecked_append(http::EndChunk);
    } else {
      // trailers already contain header lines; prepend "0\r\n" and append final "\r\n"
      // shift right to make space for "0\r\n"
      std::memmove(trailers.data() + 1UL + http::CRLF.size(), trailers.data(), trailers.size());

      static constexpr std::string_view kEndChunkPrefix = "0\r\n";

      char* pData = trailers.data();

      pData = AppendFixed<kEndChunkPrefix>(pData);
      pData += trailers.size();
      pData = AppendFixed<http::CRLF>(pData);

      trailers.setEnd(pData);
    }

    return enqueue(HttpMessageData(std::move(trailers)));
  }

  [[nodiscard]] uint32_t logId() const override { return static_cast<uint32_t>(_fd); }

  // Whether the head of the response announced the close of the connection after it.
  [[nodiscard]] bool closeAnnounced() const noexcept { return _closeAnnounced; }

 private:
  bool enqueue(HttpMessageData responseData) {
    auto cnxIt = _ctx.connections.iterator(_fd);
#ifdef AERONET_WINDOWS
    if (cnxIt == _ctx.connections.end()) {
#else
    if (!*cnxIt) {
#endif
      return false;
    }
    return queue(cnxIt, std::move(responseData));
  }

  // Queues `data` of the response, returning false once the connection closes. Unlike a buffered response, a streamed
  // one grows while it waits for the socket, its handler writing on: beyond maxOutboundBufferBytes, the connection
  // closes once its output is written, and the next writes fail.
  bool queue(internal::ConnectionStorage::ConnectionIt cnxIt, HttpMessageData data) {
    _ctx.io.queueData(cnxIt, std::move(data));
    ConnectionState& state = _ctx.connections.connectionState(cnxIt);
    if (state.bufferedOutputBytes() > _ctx.config.maxOutboundBufferBytes) {
      state.requestDrainAndClose();
    }
    return !state.isAnyCloseRequested();
  }

  internal::ServerContext& _ctx;
  NativeHandle _fd;
  bool _closeAnnounced{false};
  bool _chunked{false};
  const CorsPolicy* _pCorsPolicy;
  std::span<const ResponseMiddleware> _routeResponseMiddleware;
};

}  // namespace aeronet
