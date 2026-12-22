#include "aeronet/rate-limit.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "aeronet/chrono-lite.hpp"

namespace aeronet {
namespace {

std::vector<std::string> FindKeysInSameRateLimitShard(std::size_t count) {
  std::vector<std::string> keysByShard[64];

  for (std::size_t candidateIndex = 0;; ++candidateIndex) {
    std::string candidate = "same-shard-" + std::to_string(candidateIndex);
    auto& shardKeys = keysByShard[CityHash{}(candidate) % std::size(keysByShard)];
    shardKeys.emplace_back(std::move(candidate));
    if (shardKeys.size() == count) {
      return shardKeys;
    }
  }
}

TEST(RateLimitConfigTest, InvalidValuesThrow) {
  RateLimitConfig cfg;
  cfg.requestsPerSecond = 0;
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  cfg = {};
  cfg.burst = 1;
  cfg.requestsPerSecond = 2;
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  cfg = {};
  cfg.maxKeys = 0;
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  cfg = {};
  cfg.idleTtl = std::chrono::seconds{0};
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  cfg = {};
  cfg.nbShards = 0;
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  cfg = {};
  EXPECT_NO_THROW(cfg.validate());
}

TEST(RateLimitStoreTest, AllowsWithinBurstAndRejectsAfter) {
  RateLimitConfig cfg;
  cfg.requestsPerSecond = 2;
  cfg.burst = 2;
  cfg.maxKeys = 64;
  cfg.idleTtl = std::chrono::seconds{10};

  InMemoryTokenBucketRateLimitStore store(cfg.nbShards);
  const auto t0 = std::chrono::steady_clock::time_point{};

  EXPECT_TRUE(store.consume("ip-a", t0, cfg).allowed());
  EXPECT_TRUE(store.consume("ip-a", t0, cfg).allowed());

  const auto denied = store.consume("ip-a", t0, cfg);
  EXPECT_FALSE(denied.allowed());
  EXPECT_GE(denied.retryAfterSeconds, 1U);
}

TEST(RateLimitStoreTest, RefillsOverTime) {
  RateLimitConfig cfg;
  cfg.requestsPerSecond = 2;
  cfg.burst = 2;
  cfg.maxKeys = 64;

  InMemoryTokenBucketRateLimitStore store(cfg.nbShards);
  const auto t0 = std::chrono::steady_clock::time_point{};

  EXPECT_TRUE(store.consume("ip-a", t0, cfg).allowed());
  EXPECT_TRUE(store.consume("ip-a", t0, cfg).allowed());
  EXPECT_FALSE(store.consume("ip-a", t0, cfg).allowed());

  const auto t1 = t0 + std::chrono::milliseconds{500};
  EXPECT_TRUE(store.consume("ip-a", t1, cfg).allowed());

  const auto t2 = t0 + std::chrono::seconds{1};
  EXPECT_TRUE(store.consume("ip-a", t2, cfg).allowed());
}

TEST(RateLimitStoreTest, DifferentKeysAreIndependent) {
  RateLimitConfig cfg;
  cfg.requestsPerSecond = 1;
  cfg.burst = 1;

  InMemoryTokenBucketRateLimitStore store(cfg.nbShards);
  const auto t0 = std::chrono::steady_clock::time_point{};

  EXPECT_TRUE(store.consume("ip-a", t0, cfg).allowed());
  EXPECT_FALSE(store.consume("ip-a", t0, cfg).allowed());
  EXPECT_TRUE(store.consume("ip-b", t0, cfg).allowed());
}

TEST(RateLimitStoreTest, EmptyKeyBypassesLimits) {
  RateLimitConfig cfg;
  cfg.requestsPerSecond = 1;
  cfg.burst = 1;
  cfg.maxKeys = 0;

  InMemoryTokenBucketRateLimitStore store(cfg.nbShards);
  const auto t0 = std::chrono::steady_clock::time_point{};

  EXPECT_TRUE(store.consume({}, t0, cfg).allowed());
}

TEST(RateLimitStoreTest, MaxKeysZeroEvictionPathKeepsNewKeyUsable) {
  RateLimitConfig cfg;
  cfg.requestsPerSecond = 1;
  cfg.burst = 1;
  cfg.maxKeys = 0;

  InMemoryTokenBucketRateLimitStore store(cfg.nbShards);
  const auto t0 = std::chrono::steady_clock::time_point{};

  EXPECT_TRUE(store.consume("ip-a", t0, cfg).allowed());
  EXPECT_FALSE(store.consume("ip-a", t0, cfg).allowed());
}

TEST(RateLimitStoreTest, EvictsIdleKeyWhenCapacityReached) {
  RateLimitConfig cfg;
  cfg.requestsPerSecond = 1;
  cfg.burst = 1;
  cfg.maxKeys = 1;
  cfg.idleTtl = std::chrono::seconds{1};

  InMemoryTokenBucketRateLimitStore store(cfg.nbShards);
  const auto t0 = std::chrono::steady_clock::time_point{};

  EXPECT_TRUE(store.consume("ip-old", t0, cfg).allowed());
  EXPECT_TRUE(store.consume("ip-new", t0 + std::chrono::seconds{1}, cfg).allowed());
  EXPECT_FALSE(store.consume("ip-new", t0 + std::chrono::seconds{1}, cfg).allowed());
}

TEST(RateLimitStoreTest, EvictsFirstKeyWhenNoIdleKeyExists) {
  RateLimitConfig cfg;
  cfg.requestsPerSecond = 1;
  cfg.burst = 1;
  cfg.maxKeys = 1;
  cfg.idleTtl = std::chrono::seconds{10};

  InMemoryTokenBucketRateLimitStore store(cfg.nbShards);
  const auto t0 = std::chrono::steady_clock::time_point{};

  EXPECT_TRUE(store.consume("ip-a", t0, cfg).allowed());
  EXPECT_TRUE(store.consume("ip-b", t0, cfg).allowed());
  EXPECT_FALSE(store.consume("ip-b", t0, cfg).allowed());
}

TEST(RateLimitStoreTest, NeverEvictsNewKeyWhenNoIdleKeyExists) {
  constexpr std::string_view keys[]{"ip-a", "ip-b", "ip-c", "ip-d", "ip-e", "ip-f", "ip-g", "ip-h"};

  RateLimitConfig cfg;
  cfg.requestsPerSecond = 1;
  cfg.burst = 1;
  cfg.maxKeys = 1;
  cfg.idleTtl = std::chrono::seconds{10};

  const auto t0 = std::chrono::steady_clock::time_point{};
  for (const std::string_view oldKey : keys) {
    for (const std::string_view newKey : keys) {
      if (oldKey == newKey) {
        continue;
      }

      InMemoryTokenBucketRateLimitStore store(cfg.nbShards);
      EXPECT_TRUE(store.consume(oldKey, t0, cfg).allowed());
      EXPECT_TRUE(store.consume(newKey, t0, cfg).allowed());
      EXPECT_FALSE(store.consume(newKey, t0, cfg).allowed()) << "old=" << oldKey << ", new=" << newKey;
    }
  }
}

TEST(RateLimitStoreTest, SerializesConcurrentConsumptionOfOneKey) {
  constexpr std::size_t threadCount = 8;
  constexpr std::size_t requestsPerThread = 8;

  RateLimitConfig cfg;
  cfg.requestsPerSecond = 1;
  cfg.burst = 32;
  cfg.maxKeys = 64;

  InMemoryTokenBucketRateLimitStore store(cfg.nbShards);
  const auto t0 = std::chrono::steady_clock::time_point{};
  std::barrier startLine{static_cast<std::ptrdiff_t>(threadCount)};
  std::atomic<std::size_t> allowedCount{};
  std::vector<std::thread> threads;
  threads.reserve(threadCount);

  for (std::size_t threadIndex = 0; threadIndex < threadCount; ++threadIndex) {
    threads.emplace_back([&] {
      startLine.arrive_and_wait();
      for (std::size_t requestIndex = 0; requestIndex < requestsPerThread; ++requestIndex) {
        if (store.consume("shared-key", t0, cfg).allowed()) {
          allowedCount.fetch_add(1U, std::memory_order_relaxed);
        }
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }

  EXPECT_EQ(allowedCount.load(std::memory_order_relaxed), cfg.burst);
}

TEST(RateLimitStoreTest, ConcurrentDistinctInsertionsRemainUsableDuringEviction) {
  constexpr std::string_view keys[]{"ip-a", "ip-b", "ip-c", "ip-d", "ip-e", "ip-f", "ip-g", "ip-h"};

  RateLimitConfig cfg;
  cfg.requestsPerSecond = 1;
  cfg.burst = 1;
  cfg.maxKeys = 1;
  cfg.idleTtl = std::chrono::seconds{10};

  InMemoryTokenBucketRateLimitStore store(cfg.nbShards);
  const auto t0 = std::chrono::steady_clock::time_point{};
  std::barrier startLine{static_cast<std::ptrdiff_t>(std::size(keys))};
  std::atomic<std::size_t> allowedCount{};
  std::vector<std::thread> threads;
  threads.reserve(std::size(keys));

  for (const std::string_view key : keys) {
    threads.emplace_back([&, key] {
      startLine.arrive_and_wait();
      if (store.consume(key, t0, cfg).allowed()) {
        allowedCount.fetch_add(1U, std::memory_order_relaxed);
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }

  EXPECT_EQ(allowedCount.load(std::memory_order_relaxed), std::size(keys));
}

// No key is idle: the first one is evicted although it was seen last, as with a shorter TTL.
TEST(RateLimitStoreTest, VeryLongIdleTtlNeverExpires) {
  RateLimitConfig cfg;
  cfg.requestsPerSecond = 1;
  cfg.burst = 1;
  cfg.maxKeys = 2;
  cfg.nbShards = 1;

  const auto t0 = std::chrono::steady_clock::time_point{};
  const auto t1 = t0 + std::chrono::seconds{1};
  // The second one is 8 ms modulo 2^64 nanoseconds.
  for (const std::chrono::seconds idleTtl :
       {std::chrono::seconds{3600}, std::chrono::seconds{2066035336255469781}, std::chrono::seconds::max()}) {
    cfg.idleTtl = idleTtl;
    InMemoryTokenBucketRateLimitStore store(cfg.nbShards);
    EXPECT_TRUE(store.consume("ip-a", t0, cfg).allowed());
    EXPECT_TRUE(store.consume("ip-b", t0, cfg).allowed());
    EXPECT_TRUE(store.consume("ip-a", t1, cfg).allowed());
    EXPECT_TRUE(store.consume("ip-c", t1, cfg).allowed());
    EXPECT_TRUE(store.consume("ip-a", t1, cfg).allowed()) << idleTtl.count();  // a new bucket
  }
}

TEST(RateLimitStoreTest, EvictsMultipleIdleKeysAfterLimitIsLowered) {
  RateLimitConfig cfg;
  cfg.requestsPerSecond = 1;
  cfg.burst = 1;
  cfg.maxKeys = 8;
  cfg.idleTtl = std::chrono::seconds{1};

  InMemoryTokenBucketRateLimitStore store(cfg.nbShards);
  const auto t0 = std::chrono::steady_clock::time_point{};

  EXPECT_TRUE(store.consume("ip-a", t0, cfg).allowed());
  EXPECT_TRUE(store.consume("ip-b", t0, cfg).allowed());
  EXPECT_TRUE(store.consume("ip-c", t0, cfg).allowed());

  RateLimitConfig tightCfg = cfg;
  tightCfg.maxKeys = 1;
  EXPECT_TRUE(store.consume("ip-d", t0 + std::chrono::seconds{1}, tightCfg).allowed());
}

TEST(RateLimitStoreTest, EvictsSeveralKeysFromProtectedShard) {
  const std::vector<std::string> keys = FindKeysInSameRateLimitShard(4);
  const auto t0 = std::chrono::steady_clock::time_point{};

  RateLimitConfig cfg;
  cfg.requestsPerSecond = 1;
  cfg.burst = 1;
  cfg.maxKeys = 4;
  cfg.idleTtl = std::chrono::seconds{1};

  InMemoryTokenBucketRateLimitStore idleStore(cfg.nbShards);
  EXPECT_TRUE(idleStore.consume(keys[0], t0, cfg).allowed());
  EXPECT_TRUE(idleStore.consume(keys[1], t0, cfg).allowed());
  EXPECT_TRUE(idleStore.consume(keys[2], t0, cfg).allowed());

  RateLimitConfig tightCfg = cfg;
  tightCfg.maxKeys = 3;
  const auto idleTime = t0 + cfg.idleTtl;
  EXPECT_TRUE(idleStore.consume(keys[3], idleTime, tightCfg).allowed());
  EXPECT_TRUE(idleStore.consume(keys[3], idleTime, tightCfg).rejected());

  InMemoryTokenBucketRateLimitStore fallbackStore(cfg.nbShards);
  EXPECT_TRUE(fallbackStore.consume(keys[0], t0, cfg).allowed());
  EXPECT_TRUE(fallbackStore.consume(keys[1], t0, cfg).allowed());
  EXPECT_TRUE(fallbackStore.consume(keys[2], t0, cfg).allowed());

  cfg.idleTtl = std::chrono::seconds{10};
  tightCfg = cfg;
  tightCfg.maxKeys = 3;
  EXPECT_TRUE(fallbackStore.consume(keys[3], t0, tightCfg).allowed());
  EXPECT_TRUE(fallbackStore.consume(keys[3], t0, tightCfg).rejected());
}

TEST(RateLimitRedisContractTest, BuildsKeyWithHashTagByDefault) {
  RedisSlidingWindowConfig config;
  config.namespacePrefix = "aeronet:rl";
  config.useHashTag = true;
  RedisSlidingWindowRateLimitStore store({}, std::move(config));
  const auto key = store.buildRedisKey("client-1");
  EXPECT_EQ(key, "aeronet:rl:{client-1}");
}

TEST(RateLimitRedisContractTest, BuildsKeyWithoutHashTagWhenDisabled) {
  RedisSlidingWindowConfig config;
  config.namespacePrefix = "rl";
  config.useHashTag = false;
  RedisSlidingWindowRateLimitStore store({}, std::move(config));

  const auto key = store.buildRedisKey("client-1");

  EXPECT_EQ(key, "rl:client-1");
}

TEST(RateLimitRedisContractTest, BuildsConsumeEvalRequestShape) {
  RedisSlidingWindowConfig redisConfig;
  redisConfig.preferEvalSha = true;
  RedisSlidingWindowRateLimitStore store({}, std::move(redisConfig));
  RateLimitConfig cfg;
  cfg.requestsPerSecond = 5;
  cfg.burst = 10;

  const auto req = store.buildConsumeRequest(
      "client-42", std::chrono::steady_clock::time_point{} + std::chrono::seconds{20000000}, cfg);

  EXPECT_EQ(req.key, "aeronet:rl:{client-42}");
  EXPECT_EQ(req.script, RedisSlidingWindowRateLimitStore::luaSlidingWindowScript());
  EXPECT_EQ(req.scriptSha, RedisSlidingWindowRateLimitStore::luaSlidingWindowScriptSha1());
  EXPECT_TRUE(req.preferEvalSha);
  EXPECT_EQ(req.args[0], "20000000000");
  EXPECT_EQ(req.args[1], "1000");  // window seconds
  EXPECT_EQ(req.args[2], "5");     // tokens to add (1000ms * 5 rps / 1000ms)
}

TEST(RateLimitRedisContractTest, BuildsConsumeEvalRequestWithCustomWindow) {
  RedisSlidingWindowConfig redisConfig;
  redisConfig.namespacePrefix = "rl";
  redisConfig.windowSeconds = 60;
  redisConfig.useHashTag = false;
  RedisSlidingWindowRateLimitStore store({}, std::move(redisConfig));
  RateLimitConfig cfg;
  cfg.requestsPerSecond = 7;

  const auto req = store.buildConsumeRequest(
      "client-42", std::chrono::steady_clock::time_point{} + std::chrono::milliseconds{2000}, cfg);

  EXPECT_EQ(req.key, "rl:client-42");
  EXPECT_FALSE(req.preferEvalSha);
  EXPECT_EQ(req.args[0], "2000");
  EXPECT_EQ(req.args[1], "60000");
  EXPECT_EQ(req.args[2], "420");
}

TEST(RateLimitRedisContractTest, ParsesBackendErrorUsingFailPolicy) {
  RateLimitConfig cfg;
  RedisEvalResponse resp;
  resp.allowed = -1;

  cfg.failOpen = true;
  auto decision = RedisSlidingWindowRateLimitStore::parseConsumeResponse(resp, cfg);
  EXPECT_TRUE(decision.allowed());

  cfg.failOpen = false;
  decision = RedisSlidingWindowRateLimitStore::parseConsumeResponse(resp, cfg);
  EXPECT_FALSE(decision.invalid());
  EXPECT_FALSE(decision.allowed());
  EXPECT_EQ(decision.retryAfterSeconds, 1U);
}

TEST(RateLimitRedisContractTest, ParsesAllowedResponse) {
  RateLimitConfig cfg;
  RedisEvalResponse resp;
  resp.allowed = 1;

  const auto decision = RedisSlidingWindowRateLimitStore::parseConsumeResponse(resp, cfg);

  EXPECT_TRUE(decision.allowed());
  EXPECT_EQ(decision.retryAfterSeconds, 0U);
}

TEST(RateLimitRedisContractTest, ParsesDeniedResponse) {
  RateLimitConfig cfg;
  RedisEvalResponse resp;
  resp.allowed = 0;
  resp.retryAfterSeconds = 3;

  const auto decision = RedisSlidingWindowRateLimitStore::parseConsumeResponse(resp, cfg);
  EXPECT_TRUE(decision.rejected());
  EXPECT_EQ(decision.retryAfterSeconds, 3U);
}

TEST(RateLimitRedisContractTest, ParsesDeniedResponseClampsRetryAfter) {
  RateLimitConfig cfg;
  RedisEvalResponse resp;
  resp.allowed = 0;

  resp.retryAfterSeconds = 0;
  auto decision = RedisSlidingWindowRateLimitStore::parseConsumeResponse(resp, cfg);
  EXPECT_TRUE(decision.rejected());
  EXPECT_EQ(decision.retryAfterSeconds, 1U);

  resp.retryAfterSeconds = static_cast<int64_t>(std::numeric_limits<uint32_t>::max()) + 1;
  decision = RedisSlidingWindowRateLimitStore::parseConsumeResponse(resp, cfg);
  EXPECT_TRUE(decision.rejected());
  EXPECT_EQ(decision.retryAfterSeconds, std::numeric_limits<uint32_t>::max());
}

TEST(RateLimitRedisContractTest, MalformedAllowedValueReturnsNoDecision) {
  RateLimitConfig cfg;
  RedisEvalResponse resp;
  resp.allowed = 2;

  EXPECT_TRUE(RedisSlidingWindowRateLimitStore::parseConsumeResponse(resp, cfg).invalid());
}

TEST(RateLimitRedisStoreTest, EmptyKeyBypassesCallback) {
  bool called = false;
  RedisSlidingWindowRateLimitStore store([&called](const RedisEvalRequest&) {
    called = true;
    return RedisEvalResponse{};
  });
  RateLimitConfig cfg;

  const auto decision = store.consume({}, std::chrono::steady_clock::time_point{}, cfg);

  EXPECT_TRUE(decision.allowed());
  EXPECT_FALSE(called);
}

TEST(RateLimitRedisStoreTest, MissingCallbackUsesFailPolicy) {
  RedisSlidingWindowRateLimitStore store;
  RateLimitConfig cfg;
  const auto now = std::chrono::steady_clock::time_point{};

  cfg.failOpen = true;
  EXPECT_TRUE(store.consume("client", now, cfg).allowed());

  cfg.failOpen = false;
  const auto denied = store.consume("client", now, cfg);
  EXPECT_TRUE(denied.rejected());
  EXPECT_EQ(denied.retryAfterSeconds, 1U);
}

TEST(RateLimitRedisStoreTest, EmptyCallbackResultUsesFailPolicy) {
  RedisSlidingWindowRateLimitStore store([](const RedisEvalRequest&) { return RedisEvalResponse{}; });
  RateLimitConfig cfg;
  const auto now = std::chrono::steady_clock::time_point{};

  cfg.failOpen = true;
  EXPECT_TRUE(store.consume("client", now, cfg).allowed());

  cfg.failOpen = false;
  const auto denied = store.consume("client", now, cfg);
  EXPECT_TRUE(denied.rejected());
  EXPECT_EQ(denied.retryAfterSeconds, 1U);
}

TEST(RateLimitRedisStoreTest, CallbackAllowedResponseAllowsRequest) {
  bool inspected = false;
  RedisSlidingWindowRateLimitStore store([&inspected](const RedisEvalRequest& req) {
    inspected = true;
    EXPECT_EQ(req.key, "aeronet:rl:{client}");
    RedisEvalResponse resp;
    resp.allowed = 1;
    return resp;
  });
  RateLimitConfig cfg;

  const auto decision = store.consume("client", std::chrono::steady_clock::time_point{}, cfg);

  EXPECT_TRUE(decision.allowed());
  EXPECT_TRUE(inspected);
}

TEST(RateLimitRedisStoreTest, CallbackDeniedResponseRejectsRequest) {
  RedisSlidingWindowRateLimitStore store([](const RedisEvalRequest&) {
    RedisEvalResponse resp;
    resp.allowed = 0;
    resp.retryAfterSeconds = 4;
    return resp;
  });
  RateLimitConfig cfg;

  const auto decision = store.consume("client", std::chrono::steady_clock::time_point{}, cfg);

  EXPECT_TRUE(decision.rejected());
  EXPECT_EQ(decision.retryAfterSeconds, 4U);
}

TEST(RateLimitRedisStoreTest, MalformedCallbackResponseUsesFailPolicy) {
  RedisSlidingWindowRateLimitStore store([](const RedisEvalRequest&) {
    RedisEvalResponse resp;
    resp.allowed = 2;
    return resp;
  });
  RateLimitConfig cfg;
  const auto now = std::chrono::steady_clock::time_point{};

  cfg.failOpen = true;
  EXPECT_TRUE(store.consume("client", now, cfg).allowed());

  cfg.failOpen = false;
  const auto denied = store.consume("client", now, cfg);
  EXPECT_TRUE(denied.rejected());
  EXPECT_EQ(denied.retryAfterSeconds, 1U);
}

}  // namespace
}  // namespace aeronet
