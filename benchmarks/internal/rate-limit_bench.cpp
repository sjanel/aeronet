#include <benchmark/benchmark.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "aeronet/decimal-writer.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/nchars.hpp"
#include "aeronet/ndigits.hpp"
#include "aeronet/rate-limit.hpp"

namespace aeronet {
namespace {

using Clock = std::chrono::steady_clock;

RateLimitConfig MakeConfig(std::uint32_t maxKeys) {
  RateLimitConfig config;
  config.requestsPerSecond = 1;
  config.burst = std::numeric_limits<std::uint32_t>::max();
  config.maxKeys = maxKeys;
  return config;
}

void BM_RateLimitConstruct(benchmark::State& state) {
  const auto shardCount = static_cast<uint8_t>(state.range(0));
  for ([[maybe_unused]] auto iteration : state) {
    InMemoryTokenBucketRateLimitStore store(shardCount);
    benchmark::DoNotOptimize(&store);
  }
}

void BM_RateLimitExistingKey(benchmark::State& state) {
  InMemoryTokenBucketRateLimitStore store(64U);
  const RateLimitConfig config = MakeConfig(1024);
  const auto now = Clock::time_point{};
  benchmark::DoNotOptimize(store.consume("client", now, config));

  for ([[maybe_unused]] auto iteration : state) {
    benchmark::DoNotOptimize(store.consume("client", now, config));
  }
}

void BM_RateLimitInsertKeys(benchmark::State& state) {
  const auto keyCount = static_cast<uint32_t>(state.range(0));
  std::unique_ptr<std::string[]> keys = std::make_unique_for_overwrite<std::string[]>(keyCount);
  std::string* pArr = keys.get();
  for (uint32_t keyIndex = 0; keyIndex < keyCount; ++keyIndex) {
    pArr[keyIndex] = "client-" + std::to_string(keyIndex);
  }

  const RateLimitConfig config = MakeConfig(static_cast<std::uint32_t>(keyCount));
  const auto now = Clock::time_point{};
  for ([[maybe_unused]] auto iteration : state) {
    state.PauseTiming();
    InMemoryTokenBucketRateLimitStore store(64U);
    state.ResumeTiming();

    for (const std::string& key : std::span<const std::string>(pArr, keyCount)) {
      benchmark::DoNotOptimize(store.consume(key, now, config));
    }
  }
  state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(keyCount));
}

// Each iteration consumes a token of a key never seen, as a client rotating its address, in a store tracking maxKeys
// other ones, none of them idle.
void BM_RateLimitInsertAtCapacity(benchmark::State& state) {
  const RateLimitConfig config = MakeConfig(static_cast<uint32_t>(state.range(0)));
  InMemoryTokenBucketRateLimitStore store(64U);
  const auto now = Clock::time_point{};

  static constexpr std::string_view kPrefix = "2001:db8::";
  char key[kPrefix.size() + nchars(std::numeric_limits<uint64_t>::max())];
  char* const pKeyNumber = Append(kPrefix, key);
  uint64_t keyNumber = 0;
  const auto consumeNewKey = [&] {
    ++keyNumber;
    const char* const pEnd = WriteInt(pKeyNumber, keyNumber, ndigits(keyNumber));
    return store.consume(std::string_view(key, pEnd), now, config);
  };
  while (keyNumber < config.maxKeys) {
    benchmark::DoNotOptimize(consumeNewKey());
  }

  for ([[maybe_unused]] auto iteration : state) {
    benchmark::DoNotOptimize(consumeNewKey());
  }
}

void BM_RateLimitContended(benchmark::State& state) {
  static InMemoryTokenBucketRateLimitStore store(64U);
  static const RateLimitConfig config = MakeConfig(1024);
  static constexpr std::string_view keys[]{
      "client-0", "client-1", "client-2", "client-3", "client-4", "client-5", "client-6", "client-7",
  };
  const auto now = Clock::time_point{};
  const auto key = keys[static_cast<std::size_t>(state.thread_index())];
  benchmark::DoNotOptimize(store.consume(key, now, config));

  for ([[maybe_unused]] auto iteration : state) {
    benchmark::DoNotOptimize(store.consume(key, now, config));
  }
}

BENCHMARK(BM_RateLimitConstruct)->Arg(16)->Arg(32)->Arg(64);
BENCHMARK(BM_RateLimitExistingKey);
BENCHMARK(BM_RateLimitInsertKeys)->Arg(64)->Arg(1024)->Arg(65536);
BENCHMARK(BM_RateLimitInsertAtCapacity)->Arg(1024)->Arg(8192)->Arg(65536)->Arg(524288);
BENCHMARK(BM_RateLimitContended)->Threads(1)->Threads(2)->Threads(4)->Threads(8);

}  // namespace
}  // namespace aeronet

BENCHMARK_MAIN();
