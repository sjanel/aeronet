#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <ostream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/decompression-config.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/timedef.hpp"
#include "http1-fuzz-dictionary.hpp"
#include "http1-response-parser.hpp"

namespace aeronet {
namespace {

using Status = Http1ResponseParser::Status;

// How the client parses a response (see Http1ResponseParser::reset()).
struct ParseMode {
  bool headRequest;
  bool upgradeRequest;
  bool streamHead;  // the response goes to a sink: parse() returns HeadComplete
  bool stream;      // after HeadComplete, the body is streamed (Http1ResponseParser::startStreaming())
  bool decode;      // automatic decompression of the body
};

// The bound of the decompressed size of a body: a decompression bomb is TooLarge.
constexpr std::size_t kMaxDecompressedBytes = 64U << 10U;

// A header field of a response, in its order.
struct HeaderField {
  bool operator==(const HeaderField&) const = default;

  std::string name;
  std::string value;
};

// The result of the parsing of a response by the client.
struct ResponseOutcome {
  bool operator==(const ResponseOutcome&) const = default;

  Status status{Status::NeedMore};
  // Once Complete:
  http::StatusCode statusCode{};
  std::string reason;
  std::vector<HeaderField> headers;
  std::string body;        // installed in the response, left in the parser (streamHead) or streamed
  std::size_t consumed{};  // bytes of the input parsed as the response
  bool keepAlive{};        // compared only when no byte follows the response
};

void PrintTo(const ResponseOutcome& outcome, std::ostream* os) {
  *os << "status " << static_cast<int>(outcome.status) << ", " << outcome.statusCode << ' '
      << ::testing::PrintToString(outcome.reason) << ", headers";
  for (const auto& [name, value] : outcome.headers) {
    *os << ' ' << ::testing::PrintToString(name) << ':' << ::testing::PrintToString(value);
  }
  *os << ", body " << ::testing::PrintToString(outcome.body) << ", consumed " << outcome.consumed << ", keep-alive "
      << outcome.keepAlive;
}

// The decompression context of the client (see HttpClient), bounded to kMaxDecompressedBytes.
struct DecodeBuffers {
  DecompressionState state;
  DecompressionConfig config{.maxDecompressedBytes = kMaxDecompressedBytes};
  RawChars out;
  RawChars tmp;
};

// Parses 'input' received in reads of 'readSizes' bytes (the rest in a last read), then the end of the connection, as
// the HTTP/1.1 engine of the client does (see Http11Connection): after each read, in a new heap buffer of exactly the
// bytes received and not discarded yet (the previous buffer freed, so that AddressSanitizer reports any read past the
// bytes received or through a stale view), the streamed body being discarded from it.
ResponseOutcome ParseInReads(std::string_view input, const std::vector<uint16_t>& readSizes, const ParseMode& mode,
                             std::size_t maxResponseBytes) {
  RawChars bodyBuf;
  Http1ResponseParser parser(bodyBuf);
  parser.reset(mode.headRequest, mode.streamHead, mode.upgradeRequest);
  DecodeBuffers decodeBuffers;
  if (mode.decode) {
    parser.setDecodeContext({
        .pState = &decodeBuffers.state,
        .pConfig = &decodeBuffers.config,
        .pOut = &decodeBuffers.out,
        .pTmp = &decodeBuffers.tmp,
    });
  }

  ResponseOutcome outcome;
  HttpResponse resp;
  // Allocated, as the client grows its receive buffer before each read: parse() never gets a null buffer, even when
  // the server closes the connection without answering.
  RawChars receive(1);
  std::size_t discardedBytes = 0;
  std::string streamedBody;
  auto readSizeIt = readSizes.begin();
  for (bool eof = false;;) {
    if (input.empty()) {
      eof = true;  // the read after the last bytes returns 0: the server closed the connection
    } else {
      const std::size_t readSize =
          readSizeIt == readSizes.end() ? input.size() : std::min<std::size_t>(*readSizeIt++, input.size());
      RawChars grown(receive.size() + readSize);
      grown.unchecked_append(std::string_view(receive));
      grown.unchecked_append(input.substr(0, readSize));
      receive.swap(grown);
      grown = RawChars();
      input.remove_prefix(readSize);
    }

    const std::size_t receivedBytes = receive.size();
    outcome.status = parser.parse(receive, eof, resp, maxResponseBytes);
    if (outcome.status == Status::HeadComplete) {
      if (mode.stream) {
        parser.startStreaming();
      }
      outcome.status = parser.parse(receive, eof, resp, maxResponseBytes);
    }
    while (outcome.status == Status::BodyPiece) {
      const std::string_view piece = parser.streamedBody(receive);
      EXPECT_FALSE(piece.empty());
      streamedBody.append(piece);
      outcome.status = parser.parse(receive, eof, resp, maxResponseBytes);
    }
    if (parser.streaming()) {
      discardedBytes += parser.consumed();
      parser.discardStreamed(receive);
    }
    if (outcome.status != Status::NeedMore) {
      break;
    }
    if (!parser.streaming()) {
      discardedBytes += receivedBytes - receive.size();  // the parsed chunks of a buffered body
    }
    while (parser.decodeAhead(receive, resp, SteadyClock::time_point{})) {
    }
    if (eof) {
      ADD_FAILURE() << "NeedMore after the end of the connection";
      break;
    }
  }
  if (outcome.status != Status::Complete) {
    return outcome;
  }

  outcome.statusCode = resp.status();
  outcome.reason = resp.reason();
  for (const auto& [name, value] : resp.headers()) {
    outcome.headers.emplace_back(std::string(name), std::string(value));
  }
  if (parser.streaming()) {
    outcome.body = std::move(streamedBody);
  } else if (mode.streamHead) {
    EXPECT_TRUE(resp.bodyInMemory().empty()) << "body installed in the response of a sink";
    outcome.body = parser.bufferedBody();
  } else {
    outcome.body = resp.bodyInMemory();
  }
  if (mode.decode && !parser.streaming()) {
    EXPECT_LE(outcome.body.size(), kMaxDecompressedBytes);
  }
  outcome.consumed = discardedBytes + parser.consumed();
  outcome.keepAlive = parser.keepAlive();
  return outcome;
}

// Whether 'outcomeA' and 'outcomeB', parsings of the same input, are the same, their keepAlive compared only when no
// byte follows the response: received in one read, the following bytes tell that the connection cannot be reused, not
// yet received in another one.
void ExpectSameOutcome(ResponseOutcome outcomeA, ResponseOutcome outcomeB, std::size_t inputSize) {
  if (outcomeA.status == Status::Complete && outcomeA.consumed != inputSize) {
    outcomeA.keepAlive = outcomeB.keepAlive;
  }
  EXPECT_EQ(outcomeA, outcomeB);
}

// A response is parsed the same way (status, head, body, end, reuse of the connection) whatever the reads it is
// received in, its body bounded when decompressed.
void SplitReadsParseLikeOneRead(const std::string& input, const std::vector<uint16_t>& readSizes, ParseMode mode,
                                uint32_t maxResponseBytes) {
  const ResponseOutcome whole = ParseInReads(input, {}, mode, maxResponseBytes);
  const ResponseOutcome split = ParseInReads(input, readSizes, mode, maxResponseBytes);
  ASSERT_EQ(split.status, whole.status);
  ExpectSameOutcome(split, whole, input.size());
}

// A response with a body of 'body' bytes, its framing and codings given by 'fields' (header lines, without the empty
// line ending the head).
std::string MakeResponse(std::string_view fields, std::string_view body) {
  std::string out("HTTP/1.1 200 OK\r\n");
  out.append(fields).append("\r\n").append(body);
  return out;
}

// The seeds of the fuzz tests: responses of the unit tests, and compressed bodies (a decompression bomb included).
std::vector<std::string> ResponseSeeds() {
  std::vector<std::string> seeds{
      "HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\nhello",
      "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n5;ext=1\r\nhello\r\n6\r\n world\r\n0\r\nx-checksum: "
      "abc\r\n\r\n",
      "HTTP/1.0 200 OK\r\ncontent-type: text/plain\r\n\r\nbody delimited by the end of the connection",
      "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nlink: </a>\r\n\r\nHTTP/1.1 204 No Content\r\n\r\n",
      "HTTP/1.1 101 Switching Protocols\r\nupgrade: websocket\r\nconnection: Upgrade\r\n\r\n\x81\x05hello",
      "HTTP/1.1 304 Not Modified\r\netag: \"x\"\r\ncontent-length: 10\r\n\r\n",
      "HTTP/1.1 200 OK\r\ncontent-length: 3\r\n\r\nabcHTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n",
      "HTTP/1.1 200 OK\r\ntransfer-encoding: gzip, chunked\r\ncontent-length: 4\r\n\r\n4\r\nabcd\r\n0\r\n\r\n",
      "HTTP/1.1 200 OK\r\nConnection: close, keep-alive\r\nContent-Type: text/plain\r\nX-A: 1\r\nX-A: 2\r\n"
      "Content-Length: 0\r\n\r\n",
      "HTTP/1.0 200 OK\r\nconnection: keep-alive\r\ncontent-length: 2\r\n\r\nok",
      "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\nFFFFFFFFFFFFFFFFF\r\n",
      "HTTP/1.1 200\r\ncontent-length: 1\r\n\r\nx",
      "HTTP/1.1 200 OK\r\nX-Bad\r\n\r\n",
      "HTTP/1.1 200 OK\r\nx-a: a\rb\r\n\r\n",
      "HTTP/2.0 200 OK\r\n\r\n",
      "HTTP/1.9 999 Weird\r\n\r\n",
      "HTTP/1.1 200 OK\r\ncontent-type: a\r\ncontent-length: 1\r\n\r\nx",  // finding: invalid Content-Type threw
  };
  const std::string payload = test::MakePatternedPayload(4096);
  const std::string zeros(2U * kMaxDecompressedBytes, '\0');
  for (const Encoding encoding : test::SupportedEncodings()) {
    const std::string_view coding = GetEncodingStr(encoding);
    const RawChars compressed = test::Compress(encoding, payload);
    seeds.push_back(MakeResponse(std::string("content-encoding: ")
                                     .append(coding)
                                     .append("\r\ncontent-length: ")
                                     .append(std::to_string(compressed.size()))
                                     .append("\r\n"),
                                 std::string_view(compressed)));
    std::string chunked = std::to_string(compressed.size());  // a decimal size read in hexadecimal: malformed or short
    seeds.push_back(MakeResponse(
        std::string("content-encoding: identity, ").append(coding).append("\r\ntransfer-encoding: chunked\r\n"),
        chunked.append("\r\n").append(std::string_view(compressed)).append("\r\n0\r\n\r\n")));
    const RawChars bomb = test::Compress(encoding, zeros);
    seeds.push_back(
        MakeResponse(std::string("content-encoding: ").append(coding).append("\r\n"), std::string_view(bomb)));
  }
  return seeds;
}

std::vector<std::tuple<std::string, std::vector<uint16_t>, ParseMode, uint32_t>> SplitSeeds() {
  std::vector<std::tuple<std::string, std::vector<uint16_t>, ParseMode, uint32_t>> seeds;
  for (std::string& response : ResponseSeeds()) {
    const auto half = static_cast<uint16_t>(std::min<std::size_t>(response.size() / 2U, 1024U));
    seeds.emplace_back(response, std::vector<uint16_t>{half}, ParseMode{.decode = true}, 1U << 22U);
    seeds.emplace_back(response, std::vector<uint16_t>(std::min<std::size_t>(response.size(), 512U), 1),
                       ParseMode{.streamHead = true, .stream = true}, 64U);
    seeds.emplace_back(std::move(response), std::vector<uint16_t>{}, ParseMode{.headRequest = true}, 128U);
  }
  // Finding: a bare CR at maxResponseBytes was Error received whole, TooLarge received byte by byte.
  seeds.emplace_back(std::string(16, '\0').append("\r\0"), std::vector<uint16_t>(18, 1), ParseMode{}, 16U);
  // Finding: a trailer line (or chunk-size line) ended beyond maxResponseBytes was parsed received whole, TooLarge
  // received byte by byte.
  std::string longTrailer("HTTP/1.1 200\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n");
  longTrailer.append(47, '\0').append("\r\0");
  seeds.emplace_back(longTrailer, std::vector<uint16_t>(longTrailer.size(), 1), ParseMode{}, 43U);
  return seeds;
}

FUZZ_TEST(Http1ResponseParserFuzz, SplitReadsParseLikeOneRead)
    .WithDomains(fuzztest::String().WithDictionary(fuzz::Http1Dictionary()),
                 fuzztest::VectorOf(fuzztest::InRange<uint16_t>(1, 1024)), fuzztest::Arbitrary<ParseMode>(),
                 fuzztest::InRange<uint32_t>(16U, 1U << 22U))
    .WithSeeds(SplitSeeds);

// A body large enough to be decoded while it is received (see BodyPredecoder) gives the same response as received in
// one read, then decoded whole: 'nbZeroes' zeroes then 'nbRandom' random bytes, coded with one of the supported
// codings, 'corruption' being applied to one of the coded bytes (0: none).
void BodyDecodedAheadIsTheBodyDecodedWhole(uint32_t encodingIdx, uint32_t nbZeroes, uint32_t nbRandom,
                                           uint32_t corruptedPos, uint8_t corruption,
                                           const std::vector<uint16_t>& readSizes, bool streamHead) {
  const auto encodings = test::SupportedEncodings();
  if (encodings.empty()) {
    return;
  }
  const Encoding encoding = encodings[static_cast<decltype(encodings)::size_type>(encodingIdx % encodings.size())];
  RawChars payload;
  payload.append(std::string(nbZeroes, '\0'));
  payload.append(test::MakeRandomPayload(nbRandom));
  std::string body(std::string_view(test::Compress(encoding, std::string_view(payload))));
  body[corruptedPos % body.size()] ^= static_cast<char>(corruption);
  const std::string fields = std::string("content-encoding: ")
                                 .append(GetEncodingStr(encoding))
                                 .append("\r\ncontent-length: ")
                                 .append(std::to_string(body.size()))
                                 .append("\r\n");
  SplitReadsParseLikeOneRead(MakeResponse(fields, body), readSizes, {.streamHead = streamHead, .decode = true},
                             1U << 22U);
}

FUZZ_TEST(Http1ResponseParserFuzz, BodyDecodedAheadIsTheBodyDecodedWhole)
    .WithDomains(fuzztest::Arbitrary<uint32_t>(), fuzztest::InRange<uint32_t>(0, kMaxDecompressedBytes),
                 fuzztest::InRange<uint32_t>(1, kMaxDecompressedBytes), fuzztest::Arbitrary<uint32_t>(),
                 fuzztest::Arbitrary<uint8_t>(), fuzztest::VectorOf(fuzztest::InRange<uint16_t>(1, 50000)),
                 fuzztest::Arbitrary<bool>())
    .WithSeeds({{0U, 0U, 60000U, 0U, uint8_t{0}, {40000, 10000}, false},
                {1U, 10000U, 50000U, 45000U, uint8_t{1}, {35000}, true}});

// A body streamed to a sink is the body that the response would have: its pieces, put together, are the body installed
// in the response, and the parsing ends the same way.
void StreamedBodyIsTheBufferedBody(const std::string& input, const std::vector<uint16_t>& readSizes, bool headRequest,
                                   bool upgradeRequest) {
  // Streamed bytes are not counted against maxResponseBytes.
  static constexpr std::size_t kNoLimit = std::numeric_limits<std::size_t>::max();
  ResponseOutcome buffered =
      ParseInReads(input, readSizes, {.headRequest = headRequest, .upgradeRequest = upgradeRequest}, kNoLimit);
  const ResponseOutcome streamed = ParseInReads(
      input, readSizes,
      {.headRequest = headRequest, .upgradeRequest = upgradeRequest, .streamHead = true, .stream = true}, kNoLimit);
  ASSERT_EQ(streamed.status, buffered.status);
  // The response gets the Content-Type and Content-Length of its body when it is installed (see HttpResponse::body()),
  // not when it is streamed. A response without content keeps its own in both cases.
  if (!buffered.body.empty()) {
    std::erase_if(buffered.headers, [](const HeaderField& header) {
      return header.name == std::string_view(http::ContentType) || header.name == std::string_view(http::ContentLength);
    });
  }
  ExpectSameOutcome(streamed, buffered, input.size());
}

FUZZ_TEST(Http1ResponseParserFuzz, StreamedBodyIsTheBufferedBody)
    .WithDomains(fuzztest::String().WithDictionary(fuzz::Http1Dictionary()),
                 fuzztest::VectorOf(fuzztest::InRange<uint16_t>(1, 1024)), fuzztest::Arbitrary<bool>(),
                 fuzztest::Arbitrary<bool>())
    .WithSeeds([] {
      std::vector<std::tuple<std::string, std::vector<uint16_t>, bool, bool>> seeds;
      for (std::string& response : ResponseSeeds()) {
        seeds.emplace_back(std::move(response), std::vector<uint16_t>{7, 100, 1}, false, true);
      }
      return seeds;
    });

}  // namespace
}  // namespace aeronet
