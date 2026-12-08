#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view-test-access.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/search-crlf.hpp"
#include "aeronet/url-char-class.hpp"
#include "aeronet/url-encode.hpp"
#include "http1-fuzz-dictionary.hpp"

namespace aeronet {
namespace {

using test::HttpRequestViewTestAccess;
using HeadParseState = HttpRequestViewTestAccess::HeadParseState;
using HeadSnapshot = HttpRequestViewTestAccess::HeadSnapshot;

constexpr http::StatusCode kNeedMoreData = HttpRequestViewTestAccess::kStatusNeedMoreData;

// HttpServerConfig::maxHeaderBytes by default.
constexpr uint32_t kDefaultMaxHeaderBytes = 8192;

// The status of the parsing of a head, and the head parsed once accepted.
struct HeadOutcome {
  http::StatusCode status{kNeedMoreData};
  HeadSnapshot head;
};

// Receives the bytes of a request in reads, and parses its head after each of them, as the server does with the input
// of a connection: in a new heap buffer of exactly the bytes received so far (those parsed already, modified in place,
// then the new ones), the previous buffer being freed. AddressSanitizer then reports a read past the bytes received, or
// through a view of the head not moved to the new buffer.
class HeadReceiver {
 public:
  HeadReceiver(HttpRequestView& request, uint32_t maxHeaderBytes, bool mergeUnknownHeaders)
      : _pRequest(&request), _maxHeaderBytes(maxHeaderBytes), _mergeUnknownHeaders(mergeUnknownHeaders) {}

  // Receives 'bytes' (not empty), then parses the head received so far. Returns kNeedMoreData until the head is
  // accepted or rejected.
  http::StatusCode receive(std::string_view bytes) {
    RawChars grown(_inBuffer.size() + bytes.size());
    grown.unchecked_append(std::string_view(_inBuffer));
    grown.unchecked_append(bytes);
    _inBuffer.swap(grown);
    grown = RawChars();

    // The server parses nothing before the minimal request line is received, but answers bytes that can no longer
    // start one.
    const char* pFirst = _inBuffer.data();
    if (_inBuffer.size() < http::kHttpReqLineMinLen) {
      return CanStillBeValidLines(pFirst, pFirst + _inBuffer.size()) ? kNeedMoreData : http::StatusCodeBadRequest;
    }
    // A new scratch buffer for each parsing, freed right after it: a view of the head left in it is reported.
    RawChars tmpBuffer;
    return HttpRequestViewTestAccess::InitTrySetHead(*_pRequest, _inBuffer, _headParseState, tmpBuffer, _maxHeaderBytes,
                                                     _mergeUnknownHeaders);
  }

  // Moves the parsed head alone to a new buffer of exactly its size, the previous one being freed, then resumes it, as
  // when the connection buffer moves while the body of the request is received.
  void moveHeadWaitingForBody() {
    const std::size_t headSize = _pRequest->headSpanSize();
    RawChars moved(headSize);
    moved.unchecked_append(std::string_view(_inBuffer.data(), headSize));
    _inBuffer.swap(moved);
    moved = RawChars();
    HttpRequestViewTestAccess::ResumeHeadWaitingForBody(*_pRequest, _inBuffer);
  }

 private:
  HttpRequestView* _pRequest;
  RawChars _inBuffer;
  uint32_t _maxHeaderBytes;
  HeadParseState _headParseState{HeadParseState::None};
  bool _mergeUnknownHeaders;
};

// Receives 'input' in reads of 'readSizes' bytes (the rest of it in a last read) into 'request', until its head is
// accepted or rejected. An accepted head must stay the same once moved to another buffer.
HeadOutcome ParseInReads(HttpRequestView& request, std::string_view input, const std::vector<uint16_t>& readSizes,
                         uint32_t maxHeaderBytes, bool mergeUnknownHeaders) {
  HeadReceiver receiver(request, maxHeaderBytes, mergeUnknownHeaders);
  HeadOutcome outcome;
  auto readSizeIt = readSizes.begin();
  while (!input.empty() && outcome.status == kNeedMoreData) {
    const std::size_t readSize =
        readSizeIt == readSizes.end() ? input.size() : std::min<std::size_t>(*readSizeIt++, input.size());
    outcome.status = receiver.receive(input.substr(0, readSize));
    input.remove_prefix(readSize);
  }
  if (outcome.status == http::StatusCodeOK) {
    outcome.head = HttpRequestViewTestAccess::Snapshot(request);
    receiver.moveHeadWaitingForBody();
    EXPECT_EQ(HttpRequestViewTestAccess::Snapshot(request), outcome.head) << "head changed by the move of its buffer";
  }
  return outcome;
}

// A request that served a previous request of its connection, as the server reuses it: the views of that request point
// to a buffer freed since.
HttpRequestView MakeReusedRequest() {
  HttpRequestView request = HttpRequestViewTestAccess::Make();
  const HeadOutcome previous = ParseInReads(
      request,
      "POST http://user@previous.example:8080/p%20q?a=1&b HTTP/1.1\r\nHost: other\r\nCookie: c=1\r\nX-A: 1\r\n"
      "Cookie: d=2\r\nX-A: 2\r\nContent-Length: 3\r\n\r\nabc",
      {}, kDefaultMaxHeaderBytes, true);
  EXPECT_EQ(previous.status, http::StatusCodeOK);
  HttpRequestViewTestAccess::ShrinkAndMaybeClear(request);
  return request;
}

// A head is accepted or rejected with the same status, and parsed the same way, whatever the reads it is received in
// (each in a new buffer) and whatever the request it is parsed into (new or reused).
void SplitReadsParseLikeOneRead(const std::string& input, const std::vector<uint16_t>& readSizes,
                                uint32_t maxHeaderBytes, bool mergeUnknownHeaders) {
  HttpRequestView wholeRequest = HttpRequestViewTestAccess::Make();
  const HeadOutcome whole = ParseInReads(wholeRequest, input, {}, maxHeaderBytes, mergeUnknownHeaders);

  HttpRequestView splitRequest = MakeReusedRequest();
  const HeadOutcome split = ParseInReads(splitRequest, input, readSizes, maxHeaderBytes, mergeUnknownHeaders);

  ASSERT_EQ(split.status, whole.status);
  if (whole.status == http::StatusCodeOK) {
    EXPECT_EQ(split.head, whole.head);
  }
}

// The seeds of SplitReadsParseLikeOneRead: heads of the unit tests, received at once, byte by byte, and in two reads.
std::vector<std::tuple<std::string, std::vector<uint16_t>, uint32_t, bool>> SplitSeeds() {
  using namespace std::string_view_literals;
  static constexpr std::string_view kHeads[]{
      "GET / HTTP/1.1\r\nHost: h\r\n\r\n",
      "GET /a%20b?x=%41&y=+ HTTP/1.1\r\nHost: h\r\nX-A: 1\r\nX-A: 2\r\n\r\n",
      "GET http://user@example.com:8080/p?q=1 HTTP/1.1\r\nHost: other\r\nX-A:\r\nX-B: 1\r\nX-A: foo\r\nX-B: 2\r\n\r\n",
      "OPTIONS * HTTP/1.1\r\nHost: h\r\n\r\n",
      "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n",
      "POST /p HTTP/1.0\r\nContent-Length: 3\r\n\r\nabc",
      "GET /p HTTP/1.1\r\nHost: h\r\nCookie: a=1\r\nUser-Agent: x\r\nCookie: b=2\r\nUser-Agent: y\r\n\r\nGET /next",
      "PUT /up HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\nContent-Encoding: GZIP\r\nExpect: 100-continue\r\n"
      "Accept-Encoding: br;q=0.5, gzip\r\nRange: bytes=0-1\r\nRange: bytes=2-3\r\n\r\n",
      "GET /?k1=&k2&=v&a=1%00admin%1Ftrue HTTP/1.1\r\nHost: h\r\nAuthorization: Basic x\r\n\r\n",
      // malformed heads
      "GET  / HTTP/1.1\r\nHost: h\r\n\r\n",
      "GET /a\nb HTTP/1.1\r\nHost: h\r\n\r\n",
      "GET / HTTP/1.1\r\nHost: h\r\nX-A: a\rb\r\n\r\n",
      "GET / HTTP/1.1\r\nHost: h\r\n X-A: 1\r\n\r\n",
      "GET / HTTP/1.1\r\nHost: h\r\nHost: h\r\n\r\n",
      "GET / HTTP/1.1\r\nHost: h\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\n",
      "GET / HTTP/1.1\r\nX-A: 1\r\n\r\n",
      "UNKNOWNMETHOD / HTTP/1.1\r\nHost: h\r\n\r\n",
      "GET / HTTP/2.0\r\nHost: h\r\n\r\n",
      "GET /abcdefghijklmnop\r\nHost: h\r\n\r\n",
      // findings: empty query pairs, a method followed by a NUL byte, a bare LF in a line over the limit of the head
      // (128 bytes in the third seed)
      "GET /?&a=1&&b& HTTP/1.0\r\n\r\n",
      "GET\0 / HTTP/1.0\r\n\r\n"sv,
      "GET /a\nbcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz"
      "abcdefghijklmnopqrstuvwxyz HTTP/1.1\r\nHost: h\r\n\r\n",
  };
  std::vector<std::tuple<std::string, std::vector<uint16_t>, uint32_t, bool>> seeds;
  for (std::string_view head : kHeads) {
    seeds.emplace_back(head, std::vector<uint16_t>{}, kDefaultMaxHeaderBytes, true);
    seeds.emplace_back(head, std::vector<uint16_t>(head.size(), 1), kDefaultMaxHeaderBytes, false);
    seeds.emplace_back(head, std::vector<uint16_t>{static_cast<uint16_t>(head.size() / 2U)}, 128U, true);
  }
  return seeds;
}

FUZZ_TEST(Http1RequestHeadFuzz, SplitReadsParseLikeOneRead)
    .WithDomains(fuzztest::String().WithDictionary(fuzz::Http1Dictionary()),
                 fuzztest::VectorOf(fuzztest::InRange<uint16_t>(1, 1024)), fuzztest::InRange<uint32_t>(128U, 1U << 16U),
                 fuzztest::Arbitrary<bool>())
    .WithSeeds(SplitSeeds);

// Appends 'str' to 'out', percent-encoding its bytes not satisfying 'isKept'.
void AppendURLEncoded(std::string& out, std::string_view str, auto isKept) {
  const std::size_t oldSize = out.size();
  out.resize(oldSize + URLEncodedSize(str, isKept));
  URLEncode(str, isKept, out.data() + oldSize);
}

// A head whose parsing gives 'head' (but its size): the request line in origin-form (absolute-form with an authority),
// with the path and the query parameters encoded again, then one line per header field.
std::string Serialize(const HeadSnapshot& head) {
  std::string out(http::MethodToStr(head.method));
  out.push_back(' ');
  if (!head.authority.empty()) {
    out.append("http://").append(head.authority);
  }
  AppendURLEncoded(out, head.path, url::IsPathChar);
  for (std::size_t paramPos = 0; paramPos < head.queryParams.size(); ++paramPos) {
    out.push_back(paramPos == 0 ? '?' : '&');
    AppendURLEncoded(out, head.queryParams[paramPos].name, url::IsUnreserved);
    out.push_back('=');
    AppendURLEncoded(out, head.queryParams[paramPos].value, url::IsUnreserved);
  }
  out.push_back(' ');
  const auto version = head.version.str();
  out.append(version.data(), version.size());
  out.append(http::CRLF);
  for (const auto& [name, value] : head.headers) {
    out.append(name).append(": ").append(value).append(http::CRLF);
  }
  out.append(http::CRLF);
  return out;
}

// An accepted head, serialized again from what its parsing gave (its path and query decoded, its repeated header fields
// combined, its header names in lower case...), is accepted and parsed the same way: the parsing is idempotent.
void ParsedHeadSerializesBack(const std::string& input, bool mergeUnknownHeaders) {
  static constexpr uint32_t kNoLimit = std::numeric_limits<uint32_t>::max();
  HttpRequestView request = HttpRequestViewTestAccess::Make();
  const HeadOutcome first = ParseInReads(request, input, {}, kNoLimit, mergeUnknownHeaders);
  if (first.status != http::StatusCodeOK) {
    return;
  }
  const std::string serialized = Serialize(first.head);

  HttpRequestView reparsedRequest = HttpRequestViewTestAccess::Make();
  HeadOutcome reparsed = ParseInReads(reparsedRequest, serialized, {}, kNoLimit, mergeUnknownHeaders);
  ASSERT_EQ(reparsed.status, http::StatusCodeOK) << "serialized as:\n" << serialized;
  EXPECT_EQ(reparsed.head.headSpanSize, serialized.size());
  reparsed.head.headSpanSize = first.head.headSpanSize;
  EXPECT_EQ(reparsed.head, first.head) << "serialized as:\n" << serialized;
}

FUZZ_TEST(Http1RequestHeadFuzz, ParsedHeadSerializesBack)
    .WithDomains(fuzztest::String().WithDictionary(fuzz::Http1Dictionary()), fuzztest::Arbitrary<bool>())
    .WithSeeds([] {
      std::vector<std::tuple<std::string, bool>> seeds;
      for (auto& [head, readSizes, maxHeaderBytes, mergeUnknownHeaders] : SplitSeeds()) {
        if (readSizes.empty()) {
          seeds.emplace_back(std::move(head), mergeUnknownHeaders);
        }
      }
      return seeds;
    });

}  // namespace
}  // namespace aeronet
