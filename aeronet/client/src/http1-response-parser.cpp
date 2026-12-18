#include "http1-response-parser.hpp"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <limits>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

#include "aeronet/chunk-size-line.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/http-header-value-reverse-tokens-iterator.hpp"
#include "aeronet/http-message-common.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/internal/http-response-access.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/search-crlf.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/string-trim.hpp"
#include "aeronet/tolower-str.hpp"
#include "aeronet/transfer-coding.hpp"
#include "status-line.hpp"

namespace aeronet {

namespace {

// Scan a (possibly comma-separated) Connection token list, flagging the close / keep-alive directives.
// Connection is defined as a list of options (e.g. "close, foo" / "keep-alive, Upgrade"), so each token
// must be matched individually rather than comparing the whole value. Flags are only ever set, never
// cleared, so directives accumulate across repeated Connection header lines (and the tokens can be visited in any
// order). The value must be trimmed on its extremities.
void ScanConnectionTokens(std::string_view trimmedValue, bool& closeSeen, bool& keepAliveSeen) {
  for (http::HeaderValueReverseTokensIterator it(trimmedValue); it.hasNext();) {
    const std::string_view token = it.next();
    if (CaseInsensitiveEqual(token, http::close)) {
      closeSeen = true;
    } else if (CaseInsensitiveEqual(token, http::keepalive)) {
      keepAliveSeen = true;
    }
  }
}

}  // namespace

void Http1ResponseParser::AppendContentCodings(HttpResponse& resp, std::string_view codings) {
  if (codings.empty()) {
    return;  // an empty list element is ignored (RFC 9110 §5.6.1.2)
  }
  const std::string_view stored = resp.headerValueOrEmpty(http::ContentEncoding);
  static constexpr std::string_view kListSep = ", ";
  resp.appendHeaderValueUnchecked(stored.data() + stored.size(), codings,
                                  stored.empty() ? std::string_view{} : kListSep);
}

void Http1ResponseParser::InstallBodyStorage(HttpResponse& resp, std::string_view body, std::string_view contentType,
                                             RawChars* owner) {
  if (owner == nullptr || body.empty()) {
    resp.body(body, contentType);
    return;
  }

  assert(body.data() >= owner->data());
  const std::size_t bodyOffset = static_cast<std::size_t>(body.data() - owner->data());
  assert(bodyOffset <= owner->size());
  assert(body.size() == owner->size() - bodyOffset);
  if (owner->capacity() - body.size() > body.size()) {
    resp.body(body, contentType);
    owner->clear();
    return;
  }

  RawChars replacement(owner->capacity());
  resp.setBodyHeaders(contentType, body.size(), HttpMessage::BodySetContext::Captured);
  resp.setBodyInternal({});
  if (bodyOffset == 0) {
    resp.setCapturedPayload(std::move(*owner));
  } else {
    resp.setCapturedPayload(std::move(*owner), bodyOffset);
  }
  *owner = std::move(replacement);
}

void Http1ResponseParser::reset(bool headRequest, bool streamHead, bool upgradeRequest) noexcept {
  _bodyBuf.clear();
  _pos = 0;
  _bodyStart = 0;
  _contentTypeOff = 0;
  _contentTypeLen = 0;
  _bodyRemaining = 0;
  _receiveBuf = nullptr;
  _statusCode = 0;
  _framing = Framing::None;
  _state = State::StatusLine;
  _headRequest = headRequest;
  _upgradeRequest = upgradeRequest;
  _streamHead = streamHead;
  _streaming = false;
  _gatheredPiece = false;
  _bufferedBody = {};
  _keepAlive = false;
  _http11 = false;
  _headerFlags = {};
}

Http1ResponseParser::Status Http1ResponseParser::installBody(HttpResponse& resp, std::string_view buffer) {
  if (_framing == Framing::None) {
    return Status::Complete;  // bodyless response (HEAD / 204 / 304 / 1xx)
  }
  // Chunked bodies are reassembled in _bodyBuf; Length / UntilClose bodies are contiguous suffixes of the
  // receive buffer. Either allocation can become the response's owner when it is suitably sized.
  const std::string_view body =
      _framing == Framing::Chunked ? std::string_view(_bodyBuf) : buffer.substr(_bodyStart, _pos - _bodyStart);

  // Automatic decompression: decode straight from `body` (receive buffer / de-framed chunks) into the
  // borrowed scratch buffer and replace the now-stale Content-Encoding header by the x-aeronet-original-* ones (the
  // body is not installed yet, so the head changes cheaply). No intermediate copy of the compressed body.
  std::string_view decoded = body;
  if (_decode.pState != nullptr) {
    const std::string_view contentEncoding = resp.headerValueOrEmpty(http::ContentEncoding);
    if (!contentEncoding.empty()) {
      // An empty body has nothing to decode: it is delivered like a decoded one, without its coding.
      if (!body.empty()) {
        const auto res = HttpCodec::DecompressFullBody(*_decode.pState, *_decode.pConfig, contentEncoding, body,
                                                       *_decode.pOut, *_decode.pTmp, decoded);
        if (res.status != http::StatusCodeOK) {
          return res.status == http::StatusCodePayloadTooLarge ? Status::TooLarge : Status::Error;
        }
      }
      HttpCodec::RecordOriginalEncoding(resp, contentEncoding, body.size());
    }
  }

  if (_streamHead) {
    // Response to a sink request received whole: it stays in the scratch buffers, from where HttpClient delivers it to
    // the sink once known to be the final response, without copy.
    _bufferedBody = decoded;
    return Status::Complete;
  }

  // Transfer a suitably-sized scratch allocation into the response and preserve an equal-capacity empty replacement.
  // If the scratch is over twice the body size, retain it and copy the small body instead of making both the response
  // and client pin that high-water allocation. The common stable-size path keeps the same allocation count and retained
  // capacity as before, but removes the large final memcpy.
  RawChars* pOwner = nullptr;
  if (decoded.data() != body.data()) {
    // Decoded (an identity coding returns the body itself): DecompressFullBody leaves the whole result in pOut.
    pOwner = _decode.pOut;
    assert(WholeBufferOwner(decoded, *pOwner) == pOwner);
  } else if (_framing == Framing::Chunked) {
    pOwner = &_bodyBuf;
  } else if (_receiveBuf != nullptr && _pos == buffer.size()) {
    // parse(RawChars&) parses its whole receive buffer: the body is a suffix of it when no bytes follow the response.
    assert(buffer.data() == _receiveBuf->data() && buffer.size() == _receiveBuf->size());
    pOwner = _receiveBuf;
  }
  const std::string_view contentType =
      _contentTypeLen == 0 ? http::ContentTypeApplicationOctetStream : buffer.substr(_contentTypeOff, _contentTypeLen);
  InstallBodyStorage(resp, decoded, contentType, pOwner);
  return Status::Complete;
}

Http1ResponseParser::Status Http1ResponseParser::parse(RawChars& buffer, bool eof, HttpResponse& resp,
                                                       std::size_t maxResponseBytes) {
  _receiveBuf = &buffer;
  const Status status = parse(std::span<char>(buffer.data(), buffer.size()), eof, resp, maxResponseBytes);
  _receiveBuf = nullptr;
  return status;
}

Http1ResponseParser::Status Http1ResponseParser::parse(std::span<char> buffer, bool eof, HttpResponse& resp,
                                                       std::size_t maxResponseBytes) {
  const Status status = parseResponse(buffer, eof, resp, maxResponseBytes);
  if (status == Status::Complete && _pos != buffer.size()) {
    // Bytes received after the end of the response cannot be a response of their own, as no other request was sent:
    // they betray a framing error (a wrong Content-Length, a body sent with a bodyless response), whose next bytes may
    // still be on their way. The connection is not reused, so that they are never taken for the response to the next
    // request (RFC 9112 §6.3).
    _keepAlive = false;
  }
  return status;
}

Http1ResponseParser::Status Http1ResponseParser::decideFraming() {
  // Connection persistence: HTTP/1.1 defaults to keep-alive, HTTP/1.0 defaults to close.
  bool keepAlive = _http11;
  if (_headerFlags.connectionCloseSeen) {
    keepAlive = false;
  } else if (_headerFlags.connectionKeepAliveSeen) {
    keepAlive = true;
  }

  // The cursor sits on the first body byte (just past the blank line ending the header block).
  _bodyStart = _pos;

  // 1xx interim responses are discarded (and the parser restarted) in parse() before decideFraming() runs,
  // so the status is always a final one (>= 200) here, or the 101 ending an upgrade request: only 204/304 (and a HEAD
  // request) are bodyless, and the 101, after which the connection speaks another protocol.
  assert(_statusCode >= 200 || isSwitchingProtocols());
  if (isBodyless()) {
    _framing = Framing::None;
    _keepAlive = keepAlive;
    _state = State::Done;
    return Status::Complete;
  }

  if (_headerFlags.hasTransferEncoding) {
    // Transfer-Encoding overrides Content-Length (RFC 9112 §6.3). It frames the body when its final coding is chunked,
    // except in an HTTP/1.0 response, whose framing is then faulty (§6.1): its body ends with the connection, like
    // the one of a response whose final coding is not chunked.
    if (_headerFlags.chunked && _http11) {
      _framing = Framing::Chunked;
      _state = State::BodyChunkSize;
      // Both framing headers may be an attempt at response splitting (§11.1): the connection is not reused.
      _keepAlive = keepAlive && !_headerFlags.hasContentLength;
      return Status::NeedMore;
    }
  } else if (_headerFlags.hasContentLength) {
    _framing = Framing::Length;
    _keepAlive = keepAlive;
    _state = _bodyRemaining == 0 ? State::Done : State::BodyLength;
    return _bodyRemaining == 0 ? Status::Complete : Status::NeedMore;
  }

  // No usable framing: body runs until the server closes the connection.
  _framing = Framing::UntilClose;
  _keepAlive = false;  // cannot reuse a connection whose body end is signalled by close
  _state = State::BodyUntilClose;
  return Status::NeedMore;
}

Http1ResponseParser::Status Http1ResponseParser::parseBody(std::string_view buffer, bool eof,
                                                           std::size_t maxResponseBytes) {
  // A streamed body is delivered piece by piece as it arrives: only the buffered one is bounded by maxResponseBytes.
  switch (_framing) {
    case Framing::Length: {
      const std::size_t available = buffer.size() - _pos;
      const std::size_t take = available < _bodyRemaining ? available : _bodyRemaining;
      if (_streaming) {
        if (take == 0) {
          return eof ? Status::Truncated : Status::NeedMore;
        }
        _bodyRemaining -= take;
        if (_bodyRemaining == 0) {
          _state = State::Done;  // the next parse() call completes
        }
        return bodyPiece(take);
      }
      // The body stays in place in the receive buffer; only the cursor advances (zero-copy until install).
      if ((_pos - _bodyStart) + take > maxResponseBytes) {
        return Status::TooLarge;
      }
      _pos += take;
      _bodyRemaining -= take;
      if (_bodyRemaining == 0) {
        _state = State::Done;
        return Status::Complete;
      }
      return eof ? Status::Truncated : Status::NeedMore;
    }

    case Framing::UntilClose: {
      const std::size_t available = buffer.size() - _pos;
      if (_streaming) {
        if (available != 0) {
          return bodyPiece(available);
        }
      } else {
        if ((_pos - _bodyStart) + available > maxResponseBytes) {
          return Status::TooLarge;
        }
        _pos += available;
      }
      if (eof) {
        _state = State::Done;
        return Status::Complete;
      }
      return Status::NeedMore;
    }

    default: {
      // parse() resolves bodyless / zero-length framings (None) to Complete before any body parsing, so
      // parseBody() is only ever entered for Length / UntilClose / Chunked. None / default is unreachable.
      assert(_framing == Framing::Chunked);
      const Status status = parseChunkedBody(buffer, eof, maxResponseBytes);
      if (_streaming && status != Status::BodyPiece && !_bodyBuf.empty()) {
        // Deliver the small chunks gathered so far before the status ending them, which the next call finds again
        // (it only depends on the received bytes from the current position).
        _gatheredPiece = true;
        return Status::BodyPiece;
      }
      return status;
    }
  }
}

Http1ResponseParser::Status Http1ResponseParser::parseChunkedBody(std::string_view buffer, bool eof,
                                                                  std::size_t maxResponseBytes) {
  // Chunk-size and trailer lines are never part of the body: an endless one must not grow the receive buffer forever.
  // A line starting at _pos is too large when its first lineLimit() + 1 bytes do not hold its end, and only these bytes
  // are parsed: whether received at once or not, a line has the same status.
  const auto lineLimit = [this, maxResponseBytes] -> std::size_t {
    if (_streaming) {
      return maxResponseBytes;  // the framing parsed is discarded with the delivered pieces (see discardStreamed())
    }
    // Buffered, the framing stays in the receive buffer with the data until the end of the response. As on the server,
    // it may take up to maxResponseBytes plus kMaxChunkFramingBytesPerDataByte bytes per byte of data: endless short
    // trailer lines, or chunk extensions, cannot grow the receive buffer without limit either.
    static constexpr std::size_t kNoLimit = std::numeric_limits<std::size_t>::max();
    static constexpr std::size_t kPerDataByte = http::kMaxChunkFramingBytesPerDataByte;
    const auto dataBytes = static_cast<std::size_t>(_bodyBuf.size());
    const std::size_t framingBytes = _pos - _bodyStart - dataBytes;
    const std::size_t framingLimit = dataBytes > (kNoLimit - maxResponseBytes) / kPerDataByte
                                         ? kNoLimit
                                         : maxResponseBytes + (kPerDataByte * dataBytes);
    return framingBytes < framingLimit ? std::min(maxResponseBytes, framingLimit - framingBytes) : 0;
  };
  const auto lineLast = [&buffer, this](std::size_t limit) {
    const std::size_t available = buffer.size() - _pos;
    return buffer.data() + _pos + (available <= limit ? available : limit + 1U);
  };
  const auto incompleteLine = [&buffer, this, eof](std::size_t limit) {
    if (buffer.size() - _pos > limit) {
      return Status::TooLarge;
    }
    return eof ? EofInLine(buffer.substr(_pos)) : Status::NeedMore;
  };
  for (;;) {
    if (_state == State::BodyChunkSize) {
      const std::size_t limit = lineLimit();
      const http::ChunkSizeLine chunkLine =
          http::ParseChunkSizeLine(buffer.data() + _pos, lineLast(limit), http::kNoChunkSizeLineLimit,
                                   http::kNoChunkSizeLineLimit, http::ChunkSizeSyntax::Lenient);
      if (chunkLine.state == http::ChunkSizeLine::State::Rejected) {
        return Status::Error;
      }
      if (chunkLine.state == http::ChunkSizeLine::State::Incomplete) {
        return incompleteLine(limit);
      }
      _pos += chunkLine.size;
      if (chunkLine.chunkSize == 0) {
        _state = State::BodyChunkTrailers;
      } else {
        _bodyRemaining = chunkLine.chunkSize;
        _state = State::BodyChunkData;
      }
      continue;
    }

    if (_state == State::BodyChunkData) {
      // A chunk being received always has data left (a zero-size chunk is the last-chunk marker).
      assert(_bodyRemaining != 0);
      const std::size_t available = buffer.size() - _pos;
      const std::size_t take = available < _bodyRemaining ? available : _bodyRemaining;
      if (_streaming) {
        if (take == 0) {
          return eof ? Status::Truncated : Status::NeedMore;
        }
        if (take >= kMinDirectPieceBytes && !_bodyBuf.empty()) {
          // The small chunks gathered before this one are delivered first: the next call comes back here.
          _gatheredPiece = true;
          return Status::BodyPiece;
        }
        _bodyRemaining -= take;
        if (_bodyRemaining == 0) {
          _state = State::BodyChunkCrlf;
        }
        if (take >= kMinDirectPieceBytes) {
          return bodyPiece(take);  // delivered from the receive buffer, without copy
        }
        // A small piece is gathered with the next ones, to be delivered with them (see kMinDirectPieceBytes).
        _bodyBuf.append(buffer.data() + _pos, take);
        _pos += take;
        continue;
      }
      const std::size_t bodySize = static_cast<std::size_t>(_bodyBuf.size());
      if (bodySize > maxResponseBytes || take > maxResponseBytes - bodySize) {
        return Status::TooLarge;
      }
      GrowForAppend(_bodyBuf, take, maxResponseBytes - bodySize - take);
      _bodyBuf.append(buffer.data() + _pos, take);
      _pos += take;
      _bodyRemaining -= take;
      if (_bodyRemaining != 0) {
        return eof ? Status::Truncated : Status::NeedMore;
      }
      _state = State::BodyChunkCrlf;
      continue;
    }

    if (_state == State::BodyChunkCrlf) {
      const std::size_t available = buffer.size() - _pos;
      if (available == 0) {
        return eof ? Status::Truncated : Status::NeedMore;
      }
      if (buffer[_pos] != '\r') {
        return Status::Error;
      }
      if (available == 1) {
        return eof ? Status::Truncated : Status::NeedMore;
      }
      if (buffer[_pos + 1] != '\n') {
        return Status::Error;
      }
      _pos += http::CRLF.size();
      _state = State::BodyChunkSize;
      continue;
    }

    // The three sub-states above each return or `continue`, so the only state left here is the trailer
    // block. Consume trailer lines until an empty line. Trailers are not surfaced.
    assert(_state == State::BodyChunkTrailers);
    for (const char* const base = buffer.data();;) {
      const std::size_t limit = lineLimit();
      const char* const first = base + _pos;
      const char* const last = lineLast(limit);
      const char* const lineEnd = SearchCRLF(first, last);
      if (lineEnd == last) {
        return incompleteLine(limit);
      }
      if (lineEnd[1] != '\n') {
        return Status::Error;
      }
      _pos = static_cast<std::size_t>(lineEnd - base) + http::CRLF.size();
      if (lineEnd == first) {
        _state = State::Done;
        return Status::Complete;
      }
    }
  }
}

Http1ResponseParser::Status Http1ResponseParser::parseResponse(std::span<char> buffer, bool eof, HttpResponse& resp,
                                                               std::size_t maxResponseBytes) {
  if (_gatheredPiece) {
    // Delivered by the previous call.
    _bodyBuf.clear();
    _gatheredPiece = false;
  }
  // --- Status line + headers ---
  const char* const bufferBegin = buffer.data();
  const char* const bufferEnd = bufferBegin + buffer.size();
  while (_state == State::StatusLine || _state == State::Headers) {
    const char* const lineBegin = bufferBegin + _pos;
    const char* const lineEnd = SearchCRLF(lineBegin, bufferEnd);
    if (lineEnd == bufferEnd) {
      // No complete line yet. Everything buffered so far is head bytes (the body can only begin after the
      // empty line we have not seen), so bound the buffer itself: otherwise a peer streaming an endless
      // header line keeps `_pos` pinned at the line start and grows the receive buffer without limit.
      if (maxResponseBytes < buffer.size()) {
        return Status::TooLarge;
      }
      return eof ? EofInLine(std::string_view(lineBegin, bufferEnd)) : Status::NeedMore;
    }
    if (lineEnd[1] != '\n') {
      // A bare CR. Received in several reads, the response would be too large before the byte after it is received if
      // that byte is beyond maxResponseBytes: the status does not depend on the reads.
      // NOLINTNEXTLINE(modernize-use-integer-sign-comparison)
      return static_cast<std::size_t>(lineEnd - bufferBegin) < maxResponseBytes ? Status::Error : Status::TooLarge;
    }
    const std::string_view line(lineBegin, lineEnd);
    _pos = static_cast<std::size_t>(lineEnd - bufferBegin) + http::CRLF.size();
    // Every consumed head line (status line, a header, or the terminating empty line) counts against the
    // total response budget. Checking the post-advance position here -- before the line is acted on -- also
    // rejects a single oversized (but newline-terminated) header, which the per-header check below missed
    // because the empty-line / status-line branches return or `continue` before reaching it.
    if (_pos > maxResponseBytes) {
      return Status::TooLarge;
    }

    if (_state == State::StatusLine) {
      const http::StatusLine statusLine = http::ParseStatusLine(line);
      if (!statusLine.valid()) {
        return Status::Error;
      }
      // HTTP/1.1 defaults to keep-alive; HTTP/1.0 defaults to close. RFC 9110 §6.2 - a higher minor version is
      // processed as the highest version we conform to, HTTP/1.1.
      _http11 = statusLine.version >= http::HTTP_1_1;
      _statusCode = statusLine.code;
      resp.status(_statusCode);
      // The reason phrase of a discarded interim response is replaced, even by an absent one.
      if (!statusLine.reason.empty() || resp.hasReason()) {
        // HttpResponse only holds the characters aeronet sends: a reason phrase with obs-text is ignored, as a client
        // SHOULD ignore any (RFC 9112 §4).
        resp.reason(http::IsValidHeaderValue(statusLine.reason) ? statusLine.reason : std::string_view{});
      }
      _state = State::Headers;
      continue;
    }

    // Headers state.
    if (line.empty()) {
      // End of header block. 1xx interim responses are discarded; restart for the final response. The 101 answering an
      // upgrade request is the final one.
      // status code should have been parsed already.
      assert(_statusCode >= 100 && _statusCode <= 599);
      if (isInterim()) {
        _headerFlags = {};
        _contentTypeLen = 0;
        _state = State::StatusLine;
        continue;
      }
      // decideFraming() only ever yields Complete (bodyless / zero-length) or NeedMore (a body follows).
      if (decideFraming() == Status::Complete) {
        return installBody(resp, std::string_view(buffer.data(), buffer.size()));
      }
      if (_streamHead) {
        return Status::HeadComplete;  // the next parse() call goes straight to the body
      }
      break;  // proceed to body parsing below
    }

    const auto colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) {
      return Status::Error;
    }
    char* const lineFirst = buffer.data() + static_cast<std::size_t>(line.data() - bufferBegin);
    tolower(lineFirst, colon);
    const LowerAsciiKey name(line.substr(0, colon));
    const std::string_view value = TrimOws(line.substr(colon + 1));

    if (!http::IsValidReceivedHeaderValue(value)) {
      return Status::Error;
    }

    // Content-Type / Content-Length / Transfer-Encoding are normalized by HttpResponse::body()
    // (Content-Type + decoded Content-Length) and by de-framing (chunked), so they are consumed
    // locally rather than stored, except the Content-Type and Content-Length of a response without content, which
    // describe the content of another response (RFC 9110 §8.6, §9.3.2) and are kept as received. Every other header,
    // including otherwise-reserved ones such as Connection, Date, Trailer and Upgrade, keeps its value. Names have
    // already been normalized to lower-case above.
    if (name == http::ContentType) {
      // Remember where the value sits in the buffer instead of copying it; it is resolved at install time. HttpResponse
      // only holds the values aeronet could send: an invalid one (obs-text, shorter than a media type) is ignored, the
      // body then being application/octet-stream as without Content-Type (RFC 9110 §8.3).
      if (IsValidContentType(value)) {
        _contentTypeOff = static_cast<std::size_t>(value.data() - buffer.data());
        _contentTypeLen = value.size();
        if (isBodyless()) {
          internal::HttpResponseAccess::HeaderAddLineUnchecked(resp, name, value);
        }
      }
    } else if (name == http::ContentLength) {
      if (_headerFlags.hasContentLength) {
        // Repeated header keys are equivalent to a single header with comma-separated values (RFC 9110 §5.3),
        // and Content-Length should be digits only - so multiple Content-Length headers are not allowed.
        return Status::Error;
      }
      const char* pBeg = value.data();
      const char* pEnd = pBeg + value.size();
      const auto [pActualEnd, ec] = std::from_chars(pBeg, pEnd, _bodyRemaining);
      if (ec != std::errc{} || pActualEnd != pEnd) {
        return Status::Error;
      }
      _headerFlags.hasContentLength = true;
      if (isBodyless()) {
        internal::HttpResponseAccess::HeaderAddLineUnchecked(resp, name, value);
      }
    } else if (name == http::TransferEncoding) {
      // A repeated field continues the list of codings (RFC 9110 §5.3): the last one decides the framing.
      _headerFlags.hasTransferEncoding = true;
      _headerFlags.chunked = http::LastTransferCodingIsChunked(value);
    } else {
      if (name == http::Connection) {
        ScanConnectionTokens(value, _headerFlags.connectionCloseSeen, _headerFlags.connectionKeepAliveSeen);
      } else if (name == http::ContentEncoding) {
        // Content codings are case-insensitive (RFC 9110 §8.4.1): lower-case them in place before storing.
        tolower(lineFirst + (value.data() - line.data()), value.size());
        if (_headerFlags.hasContentEncoding) {
          // A repeated field continues the list of codings (RFC 9110 §5.3): the line of the response holds them all, in
          // their order, so that the body is decoded with each of them.
          AppendContentCodings(resp, value);
          continue;
        }
        _headerFlags.hasContentEncoding = !isInterim();
      } else if (!http::IsValidHeaderName(name)) {
        return Status::Error;
      }

      if (!isInterim()) {
        internal::HttpResponseAccess::HeaderAddLineUnchecked(resp, name, value);
      }
    }
  }

  if (_state == State::Done) {
    return Status::Complete;
  }

  const Status bodyStatus = parseBody(std::string_view(buffer.data(), buffer.size()), eof, maxResponseBytes);
  if (bodyStatus == Status::Complete && !_streaming) {
    return installBody(resp, std::string_view(buffer.data(), buffer.size()));
  }
  return bodyStatus;
}

void Http1ResponseParser::discardStreamed(RawChars& buffer) noexcept {
  // Gathered chunks are always delivered before the status following them.
  assert(_streaming && !_gatheredPiece && _bodyBuf.empty());
  buffer.erase_front(_pos);
  _pos = 0;
  _bodyStart = 0;
}

Http1ResponseParser::EarlyResponse Http1ResponseParser::PeekEarlyResponse(std::string_view received) noexcept {
  EarlyResponse early = EarlyResponse::None;
  while (received.size() >= http::kStatusLineMinLen) {
    // The status line, or the part of it received so far: parse() would reject it if this part is not one.
    const std::string_view line = received.substr(0, received.find('\r'));
    const http::StatusLine statusLine = http::ParseStatusLine(line);
    if (!statusLine.valid()) {
      return EarlyResponse::Rejection;
    }
    if (statusLine.code >= http::StatusCodeOK) {
      return statusLine.code < http::StatusCodeMultipleChoices ? EarlyResponse::Success : EarlyResponse::Rejection;
    }
    const std::size_t headEnd = received.find(http::DoubleCRLF, line.size());
    if (headEnd == std::string_view::npos) {
      break;
    }
    if (statusLine.code == http::StatusCodeContinue) {
      early = EarlyResponse::Continue;
    }
    received.remove_prefix(headEnd + http::DoubleCRLF.size());
  }
  return early;
}

}  // namespace aeronet
