// Run:
//   ./init-try-set-head_bench --benchmark_counters_tabular=true
//   ./init-try-set-head_bench --benchmark_filter=New            # only the string_view::find variant
//   ./init-try-set-head_bench --benchmark_repetitions=5 --benchmark_report_aggregates_only=true
//
#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "aeronet/header-line-parse.hpp"
#include "aeronet/http-header-view.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/is-header-whitespace.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/search-crlf.hpp"

namespace aeronet {

class HttpRequestViewTest {
 public:
  static HttpRequestView MakeRequest() { return {}; }

  static http::StatusCode ParseHead(HttpRequestView& request, std::span<char> buffer, RawChars& tmpBuffer) {
    HttpRequestView::HeadParseState headParseState = HttpRequestView::HeadParseState::None;  // a new request
    return request.initTrySetHead(buffer, headParseState, tmpBuffer, 64U * 1024U, true, {});
  }
};

}  // namespace aeronet

namespace aeronet::http {

namespace {

// ---------------- V1: original scalar loop ----------------
HeaderView ParseHeaderLine_ScalarLoop(const char* lineStart, const char* lineLast) {
  const char* colonPtr = lineStart;
  while (colonPtr < lineLast && *colonPtr != ':') {
    ++colonPtr;
  }
  const char* valueFirst = colonPtr + 1;
  while (valueFirst < lineLast && IsHeaderWhitespace(*valueFirst)) {
    ++valueFirst;
  }
  const char* valueLast = lineLast;
  while (valueLast > valueFirst && IsHeaderWhitespace(*(valueLast - 1))) {
    --valueLast;
  }
  HeaderView ret{std::string_view(lineStart, colonPtr), std::string_view(valueFirst, valueLast)};
  if (colonPtr == lineLast) {
    ret.name = {};
  }
  return ret;
}

// ---------------- V3: colon via find(), name-whitespace check via find_first_of ----------------
// Cautionary example: DON'T do this. Kept only so the benchmark documents *why not*
// (see the writeup) -- find_first_of on a 2-char needle ends up calling traits::find
// once per haystack character in libstdc++, which is worse than the any_of it replaces.
HeaderView ParseHeaderLine_CombinedFindFirstOf(const char* lineStart, const char* lineLast) {
  const std::string_view line(lineStart, static_cast<size_t>(lineLast - lineStart));
  const size_t colonPos = line.find(':');
  if (colonPos == std::string_view::npos) {
    return HeaderView{};
  }
  const std::string_view name = line.substr(0, colonPos);
  if (name.find_first_of(" \t") != std::string_view::npos) {
    return HeaderView{};
  }
  std::string_view value = line.substr(colonPos + 1);
  size_t begin = 0;
  while (begin < value.size() && IsHeaderWhitespace(value[begin])) {
    ++begin;
  }
  size_t end = value.size();
  while (end > begin && IsHeaderWhitespace(value[end - 1])) {
    --end;
  }
  return HeaderView{name, value.substr(begin, end - begin)};
}

// ---------------- V4: colon via find(), name-whitespace check folded in via a hand loop ----------------
HeaderView ParseHeaderLine_CombinedHandLoop(const char* lineStart, const char* lineLast) {
  const std::string_view line(lineStart, static_cast<size_t>(lineLast - lineStart));
  const size_t colonPos = line.find(':');
  if (colonPos == std::string_view::npos) {
    return HeaderView{};
  }
  const std::string_view name = line.substr(0, colonPos);
  for (char ch : name) {
    if (IsHeaderWhitespace(ch)) [[unlikely]] {
      return HeaderView{};
    }
  }
  std::string_view value = line.substr(colonPos + 1);
  size_t begin = 0;
  while (begin < value.size() && IsHeaderWhitespace(value[begin])) {
    ++begin;
  }
  size_t end = value.size();
  while (end > begin && IsHeaderWhitespace(value[end - 1])) {
    --end;
  }
  return HeaderView{name, value.substr(begin, end - begin)};
}

// ---------------- V5: colon via find(), name-whitespace check folded in via std::any_of ----------------
HeaderView ParseHeaderLine_CombinedAnyOf(const char* lineStart, const char* lineLast) {
  const std::string_view line(lineStart, static_cast<size_t>(lineLast - lineStart));
  const size_t colonPos = line.find(':');
  if (colonPos == std::string_view::npos) {
    return HeaderView{};
  }
  const std::string_view name = line.substr(0, colonPos);
  if (std::ranges::any_of(name, IsHeaderWhitespace)) {
    return HeaderView{};
  }
  std::string_view value = line.substr(colonPos + 1);
  size_t begin = 0;
  while (begin < value.size() && IsHeaderWhitespace(value[begin])) {
    ++begin;
  }
  size_t end = value.size();
  while (end > begin && IsHeaderWhitespace(value[end - 1])) {
    --end;
  }
  return HeaderView{name, value.substr(begin, end - begin)};
}

// caller-side validation matching the real production code (used with V1/V2, which don't validate internally)
inline bool NameHasWhitespace_AnyOf(std::string_view name) { return std::ranges::any_of(name, IsHeaderWhitespace); }
inline bool NeverInvalid([[maybe_unused]] std::string_view name) {
  return false;
}  // V3/V4/V5 already validated internally

// ================= Test data =================

const std::vector<std::string>& TypicalBrowserHeaders() {
  static const std::vector<std::string> lines = {
      "Host: www.example.com",
      // NOLINTNEXTLINE(bugprone-suspicious-missing-comma)
      "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/125.0.0.0 "
      "Safari/537.36",
      "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,image/avif,image/webp,*/*;q=0.8",
      "Accept-Language: en-US,en;q=0.5",
      "Accept-Encoding: gzip, deflate, br",
      "Connection: keep-alive",
      "Cookie: sessionid=abc123def456; csrftoken=xyz789abcdef; _ga=GA1.2.123456789.1234567890",
      "Upgrade-Insecure-Requests: 1",
      "Sec-Fetch-Dest: document",
      "Sec-Fetch-Mode: navigate",
      "Sec-Fetch-Site: none",
      "Sec-Fetch-User: ?1",
      "Cache-Control: max-age=0",
  };
  return lines;
}

const std::vector<std::string>& ApiProxyHeaders() {
  static const std::vector<std::string> lines = {
      "Host: api.internal.example.com",
      "X-Forwarded-For: 10.0.12.44, 172.16.0.9, 203.0.113.55",
      "X-Forwarded-Proto: https",
      "X-Amzn-Trace-Id: Root=1-5e1b4151-5ac6c58f5e6a4f1e6d5f8a2b",
      "traceparent: 00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
      "tracestate: congo=t61rcWkgMzE",
      "X-Request-Id: 7f3e9c1a-2b4d-4e5f-8a9b-c0d1e2f3a4b5",
      "Authorization: Bearer eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIn0",
      "Content-Type: application/json",
      "Accept: application/json",
      "X-Client-Version: 3.14.159",
  };
  return lines;
}

const std::vector<std::string>& ShortNamesHeaders() {
  static const std::vector<std::string> lines = {
      "Age: 120", "ETag: \"abc123\"", "TE: trailers", "Via: 1.1 proxy", "P3P: CP=\"This is not a P3P policy\"",
  };
  return lines;
}

const std::vector<std::string>& MinimalRequestHeaders() {
  static const std::vector<std::string> lines = {
      "Host: example.com",
      "User-Agent: TestAgent/1.0",
  };
  return lines;
}

const std::vector<std::string>& MalformedNoColonHeaders() {
  static const std::vector<std::string> lines = {std::string(200, 'A')};
  return lines;
}

std::string JoinAsHeaderBlock(const std::vector<std::string>& lines) {
  std::string buf;
  for (auto& line : lines) {
    buf += line;
    buf += "\r\n";
  }
  buf += "\r\n";  // terminating empty line
  return buf;
}

std::string MakeRequestHead(std::string_view requestHeadLine, const std::vector<std::string>& lines) {
  std::string buf(requestHeadLine);
  for (const auto& line : lines) {
    buf += line;
    buf += "\r\n";
  }
  buf += "\r\n";
  return buf;
}
// ================= Isolated ParseHeaderLineTrimValue loop benchmark =================
//
// IMPORTANT: these are macro-generated, NOT templated on a function-pointer parameter.
// Each expansion calls its ParseFunc/ValidateFunc *by name*, exactly like the real call site
// in initTrySetHead does. A function-pointer-parameter template (ParseLoop<ParseFn,...>)
// forces a genuine indirect call (`call *%rax` in the disassembly) that the compiler cannot
// inline across, which understates the real gain -- ParseHeaderLineTrimValue is constexpr/inlinable
// at its direct production call sites. Verified via objdump: this macro form compiles
// down to the same inlined memchr/scalar-loop code as the plain chrono harness.

#define DEFINE_PARSE_LOOP_BENCH(BenchName, ParseFunc, ValidateFunc, HeaderSetFn)                            \
  void BenchName(benchmark::State& state) {                                                                 \
    const auto& lines = HeaderSetFn();                                                                      \
    std::vector<HeaderView> headers;                                                                        \
    headers.reserve(lines.size());                                                                          \
    uint64_t checksum = 0;                                                                                  \
    for (auto st : state) {                                                                                 \
      headers.clear();                                                                                      \
      for (const auto& line : lines) {                                                                      \
        HeaderView hv = ParseFunc(line.data(), line.data() + line.size());                                  \
        benchmark::DoNotOptimize(hv);                                                                       \
        if (hv.name.empty() || ValidateFunc(hv.name)) {                                                     \
          continue;                                                                                         \
        }                                                                                                   \
        checksum += hv.name.size() + hv.value.size();                                                       \
        headers.push_back(hv);                                                                              \
      }                                                                                                     \
      benchmark::DoNotOptimize(headers.data());                                                             \
      benchmark::ClobberMemory();                                                                           \
    }                                                                                                       \
    state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * static_cast<int64_t>(lines.size())); \
    state.counters["checksum"] = benchmark::Counter(static_cast<double>(checksum));                         \
  }                                                                                                         \
  BENCHMARK(BenchName)

DEFINE_PARSE_LOOP_BENCH(ParseLoop_Scalar_typical_browser, ParseHeaderLine_ScalarLoop, NameHasWhitespace_AnyOf,
                        TypicalBrowserHeaders);
DEFINE_PARSE_LOOP_BENCH(ParseLoop_Prod_typical_browser, ParseHeaderLineTrimValue, NameHasWhitespace_AnyOf,
                        TypicalBrowserHeaders);
DEFINE_PARSE_LOOP_BENCH(ParseLoop_CombinedFindFirstOf_typical_browser, ParseHeaderLine_CombinedFindFirstOf,
                        NeverInvalid, TypicalBrowserHeaders);
DEFINE_PARSE_LOOP_BENCH(ParseLoop_CombinedHandLoop_typical_browser, ParseHeaderLine_CombinedHandLoop, NeverInvalid,
                        TypicalBrowserHeaders);
DEFINE_PARSE_LOOP_BENCH(ParseLoop_CombinedAnyOf_typical_browser, ParseHeaderLine_CombinedAnyOf, NeverInvalid,
                        TypicalBrowserHeaders);

DEFINE_PARSE_LOOP_BENCH(ParseLoop_Scalar_api_proxy, ParseHeaderLine_ScalarLoop, NameHasWhitespace_AnyOf,
                        ApiProxyHeaders);
DEFINE_PARSE_LOOP_BENCH(ParseLoop_Prod_api_proxy, ParseHeaderLineTrimValue, NameHasWhitespace_AnyOf, ApiProxyHeaders);
DEFINE_PARSE_LOOP_BENCH(ParseLoop_CombinedFindFirstOf_api_proxy, ParseHeaderLine_CombinedFindFirstOf, NeverInvalid,
                        ApiProxyHeaders);
DEFINE_PARSE_LOOP_BENCH(ParseLoop_CombinedHandLoop_api_proxy, ParseHeaderLine_CombinedHandLoop, NeverInvalid,
                        ApiProxyHeaders);
DEFINE_PARSE_LOOP_BENCH(ParseLoop_CombinedAnyOf_api_proxy, ParseHeaderLine_CombinedAnyOf, NeverInvalid,
                        ApiProxyHeaders);

DEFINE_PARSE_LOOP_BENCH(ParseLoop_Scalar_short_names, ParseHeaderLine_ScalarLoop, NameHasWhitespace_AnyOf,
                        ShortNamesHeaders);
DEFINE_PARSE_LOOP_BENCH(ParseLoop_Prod_short_names, ParseHeaderLineTrimValue, NameHasWhitespace_AnyOf,
                        ShortNamesHeaders);

DEFINE_PARSE_LOOP_BENCH(ParseLoop_Scalar_malformed_no_colon, ParseHeaderLine_ScalarLoop, NameHasWhitespace_AnyOf,
                        MalformedNoColonHeaders);
DEFINE_PARSE_LOOP_BENCH(ParseLoop_Prod_malformed_no_colon, ParseHeaderLineTrimValue, NameHasWhitespace_AnyOf,
                        MalformedNoColonHeaders);

// ================= End-to-end: SearchCRLF + ParseHeaderLineTrimValue + validate =================
// Same rationale: macro-generated direct calls, not function-pointer parameters.

#define DEFINE_END_TO_END_BENCH(BenchName, ParseFunc, ValidateFunc, HeaderSetFn)    \
  void BenchName(benchmark::State& state) {                                         \
    static const std::string headerBlock = JoinAsHeaderBlock(HeaderSetFn());        \
    std::vector<HeaderView> headers;                                                \
    headers.reserve(16);                                                            \
    uint64_t checksum = 0;                                                          \
    for (auto st : state) {                                                         \
      headers.clear();                                                              \
      const char* first = headerBlock.data();                                       \
      const char* last = headerBlock.data() + headerBlock.size();                   \
      while (first < last) {                                                        \
        const char* lineLast = SearchCRLF(first, last);                             \
        if (lineLast == last) break;                                                \
        if (lineLast == first) break;                                               \
        HeaderView hv = ParseFunc(first, lineLast);                                 \
        if (!hv.name.empty() && !ValidateFunc(hv.name)) {                           \
          checksum += hv.name.size() + hv.value.size();                             \
          headers.push_back(hv);                                                    \
        }                                                                           \
        first = lineLast + 2;                                                       \
      }                                                                             \
      benchmark::DoNotOptimize(headers.data());                                     \
      benchmark::ClobberMemory();                                                   \
    }                                                                               \
    state.SetItemsProcessed(state.iterations());                                    \
    state.counters["checksum"] = benchmark::Counter(static_cast<double>(checksum)); \
  }                                                                                 \
  BENCHMARK(BenchName)

DEFINE_END_TO_END_BENCH(EndToEnd_Scalar_typical_browser, ParseHeaderLine_ScalarLoop, NameHasWhitespace_AnyOf,
                        TypicalBrowserHeaders);
DEFINE_END_TO_END_BENCH(EndToEnd_Prod_typical_browser, ParseHeaderLineTrimValue, NameHasWhitespace_AnyOf,
                        TypicalBrowserHeaders);
DEFINE_END_TO_END_BENCH(EndToEnd_CombinedAnyOf_typical_browser, ParseHeaderLine_CombinedAnyOf, NeverInvalid,
                        TypicalBrowserHeaders);

DEFINE_END_TO_END_BENCH(EndToEnd_Scalar_api_proxy, ParseHeaderLine_ScalarLoop, NameHasWhitespace_AnyOf,
                        ApiProxyHeaders);
DEFINE_END_TO_END_BENCH(EndToEnd_Prod_api_proxy, ParseHeaderLineTrimValue, NameHasWhitespace_AnyOf, ApiProxyHeaders);
DEFINE_END_TO_END_BENCH(EndToEnd_CombinedAnyOf_api_proxy, ParseHeaderLine_CombinedAnyOf, NeverInvalid, ApiProxyHeaders);

DEFINE_END_TO_END_BENCH(EndToEnd_Scalar_short_names, ParseHeaderLine_ScalarLoop, NameHasWhitespace_AnyOf,
                        ShortNamesHeaders);
DEFINE_END_TO_END_BENCH(EndToEnd_Prod_short_names, ParseHeaderLineTrimValue, NameHasWhitespace_AnyOf,
                        ShortNamesHeaders);

// ================= Production HttpRequestView::initTrySetHead benchmark =================

constexpr std::string_view kRequestLines[]{
    "GET / HTTP/1.1\r\n",
    "GET /some-path HTTP/1.1\r\n",
    "GET /some-path?query=param HTTP/1.1\r\n",
    "GET /some-path?query=param&another=one HTTP/1.1\r\n",

    "POST /some-path HTTP/1.1\r\n",
    "POST /this-is-a-very-long-path HTTP/1.1\r\n",

    "PUT /some-path HTTP/1.1\r\n",
    "DELETE /some-path HTTP/1.1\r\n",
    "PATCH /some-path HTTP/1.1\r\n",
    "HEAD /some-path HTTP/1.1\r\n",
    "OPTIONS /some-path HTTP/1.1\r\n",
    "TRACE /some-path HTTP/1.1\r\n",
    "CONNECT /some-path HTTP/1.1\r\n",

    "INVALID METHOD /some-path HTTP/1.1\r\n",
    "GET /some-path HTTP/2.0\r\n",
};

// Longer request-targets, as seen for REST APIs and fingerprinted static assets: the request-target scans dominate.
constexpr std::string_view kLongTargetRequestLines[]{
    "GET /api/v1/organizations/4f9c2a1e/projects/8812/builds/1234567/artifacts HTTP/1.1\r\n",
    "GET /api/v1/search?q=high+performance+http+server&page=3&per_page=50&sort=-updated_at HTTP/1.1\r\n",
    "GET /static/js/vendors-node_modules_react-dom_index_js.3f2a9c1b8e7d6f5a.chunk.js HTTP/1.1\r\n",
    "POST /graphql?operationName=GetRepositoryPullRequests&variables=%7B%22first%22%3A20%7D HTTP/1.1\r\n",
    "GET /images/products/2024/summer-collection/linen-shirt-white-front-1200x1600.webp HTTP/1.1\r\n",
};

// Absolute-form request-targets (RFC 9112 §3.2.2), and the same requests in origin-form to compare with: the authority
// is moved in front of the path, then the path and query are decoded, like the ones of an origin-form.
constexpr std::string_view kAbsoluteFormRequestLines[]{
    "GET http://example.com/ HTTP/1.1\r\n",
    "GET http://example.com HTTP/1.1\r\n",
    "GET http://example.com/some-path HTTP/1.1\r\n",
    "GET http://example.com/some-path?query=param&another=one HTTP/1.1\r\n",
    "POST http://user@api.example.com:8443/this-is-a-very-long-path HTTP/1.1\r\n",
};

constexpr std::string_view kOriginFormTwinRequestLines[]{
    "GET / HTTP/1.1\r\n",
    "GET / HTTP/1.1\r\n",
    "GET /some-path HTTP/1.1\r\n",
    "GET /some-path?query=param&another=one HTTP/1.1\r\n",
    "POST /this-is-a-very-long-path HTTP/1.1\r\n",
};

#define DEFINE_PRODUCTION_PARSE_BENCH(BenchName, RequestLines, HeaderSetFn)                                            \
  void BenchName(benchmark::State& state) {                                                                            \
    std::unique_ptr<std::string[]> requestLines =                                                                      \
        std::make_unique_for_overwrite<std::string[]>(std::size(RequestLines));                                        \
    for (uint32_t idx = 0; idx < std::size(RequestLines); ++idx) {                                                     \
      requestLines[idx] = MakeRequestHead((RequestLines)[idx], HeaderSetFn());                                         \
    }                                                                                                                  \
    /* initTrySetHead decodes the request-target in place: parse a fresh copy each time, like new socket bytes */      \
    std::string workBuffer(std::ranges::max(std::span<const std::string>(requestLines.get(), std::size(RequestLines)), \
                                            {}, &std::string::size)                                                    \
                               .size(),                                                                                \
                           '\0');                                                                                      \
    auto request = HttpRequestViewTest::MakeRequest();                                                                 \
    RawChars tmpBuffer;                                                                                                \
    uint64_t checksum = 0;                                                                                             \
    uint32_t requestLineIdx = 0;                                                                                       \
    for (auto st : state) {                                                                                            \
      const std::string& requestHead = requestLines[requestLineIdx];                                                   \
      std::memcpy(workBuffer.data(), requestHead.data(), requestHead.size());                                          \
      auto status =                                                                                                    \
          HttpRequestViewTest::ParseHead(request, std::span<char>(workBuffer.data(), requestHead.size()), tmpBuffer);  \
      benchmark::DoNotOptimize(status);                                                                                \
      checksum += static_cast<uint16_t>(status);                                                                       \
      benchmark::ClobberMemory();                                                                                      \
      if (++requestLineIdx >= std::size(RequestLines)) {                                                               \
        requestLineIdx = 0;                                                                                            \
      }                                                                                                                \
    }                                                                                                                  \
    state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * static_cast<int64_t>(HeaderSetFn().size()));    \
    state.counters["checksum"] = benchmark::Counter(static_cast<double>(checksum));                                    \
  }                                                                                                                    \
  BENCHMARK(BenchName)

DEFINE_PRODUCTION_PARSE_BENCH(ProductionParse_minimal_requests, kRequestLines, MinimalRequestHeaders);
DEFINE_PRODUCTION_PARSE_BENCH(ProductionParse_short_name_headers, kRequestLines, ShortNamesHeaders);
DEFINE_PRODUCTION_PARSE_BENCH(ProductionParse_typical_browser_headers, kRequestLines, TypicalBrowserHeaders);
DEFINE_PRODUCTION_PARSE_BENCH(ProductionParse_api_proxy_headers, kRequestLines, ApiProxyHeaders);
DEFINE_PRODUCTION_PARSE_BENCH(ProductionParse_long_targets_minimal_requests, kLongTargetRequestLines,
                              MinimalRequestHeaders);
DEFINE_PRODUCTION_PARSE_BENCH(ProductionParse_absolute_form_minimal_requests, kAbsoluteFormRequestLines,
                              MinimalRequestHeaders);
DEFINE_PRODUCTION_PARSE_BENCH(ProductionParse_origin_form_twin_minimal_requests, kOriginFormTwinRequestLines,
                              MinimalRequestHeaders);

}  // namespace

}  // namespace aeronet::http

BENCHMARK_MAIN();