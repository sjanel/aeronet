// Cost of the in-place percent-decoding of a request target, run for each request by the HTTP parsers: the path, then
// the query parameters. BM_QueryParamsEscapedPairs must stay linear in the number of pairs.
#include <benchmark/benchmark.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include "aeronet/raw-chars.hpp"
#include "aeronet/url-decode.hpp"

namespace aeronet {

namespace {

// The decoding modifies its input: each iteration also copies it, which is included in the measure.
template <class Decode>
void Run(benchmark::State& state, std::string_view input, Decode decode) {
  RawChars buf(input.size());
  buf.setSize(input.size());
  for (auto st : state) {
    std::memcpy(buf.data(), input.data(), input.size());
    benchmark::ClobberMemory();
    benchmark::DoNotOptimize(decode(buf.begin(), buf.end()));
  }
  state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(input.size()));
}

void BM_Path(benchmark::State& state, std::string_view path) {
  Run(state, path, [](char* first, const char* last) { return url::DecodeInPlace(first, last); });
}

void BM_QueryParams(benchmark::State& state, std::string_view query) {
  Run(state, query, [](char* first, char* last) { return url::DecodeQueryParamsInPlace(first, last); });
}

void BM_QueryParamsEscapedPairs(benchmark::State& state) {
  std::string query;
  for (int64_t pairPos = 0; pairPos < state.range(0); ++pairPos) {
    query.append("key%5B").append(std::to_string(pairPos)).append("%5D=some+value%21&");
  }
  BM_QueryParams(state, query);
  state.SetComplexityN(state.range(0));
}

}  // namespace

BENCHMARK_CAPTURE(BM_Path, short, "/ping");
BENCHMARK_CAPTURE(BM_Path, plain, "/api/v1/users/12345/profiles");
BENCHMARK_CAPTURE(BM_Path, escaped, "/files/my%20document%20v2.pdf");

BENCHMARK_CAPTURE(BM_QueryParams, single, "id=12345");
BENCHMARK_CAPTURE(BM_QueryParams, plain, "page=2&limit=50&sort=created_at&order=desc");
BENCHMARK_CAPTURE(BM_QueryParams, escaped, "q=hello%20world+foo&tags=a%2Cb%2Cc&source=news%26letter&lang=fr");
BENCHMARK(BM_QueryParamsEscapedPairs)->RangeMultiplier(4)->Range(1, 4096)->Complexity(benchmark::oN);

}  // namespace aeronet

BENCHMARK_MAIN();
