#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/city-hash.hpp"
#include "aeronet/hash-map.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet {

struct RateLimitConfig {
  void validate() const;

  // Once 'maxKeys' is reached, the keys not seen for this duration are evicted first.
  std::chrono::seconds idleTtl{std::chrono::seconds{300}};
  // Sustained token refill rate in requests per second. Must be > 0.
  uint32_t requestsPerSecond{10};
  // Maximum bucket size in tokens. Must be >= requestsPerSecond.
  uint32_t burst{10};
  // Upper bound for in-memory key count, to within one key per shard.
  uint32_t maxKeys{65536};
  // When store/backing callback errors, fail-open continues request processing.
  bool failOpen{true};
  // Number of shards of the in-memory store created by the middleware, which uses fewer if 'maxKeys' is small.
  uint8_t nbShards{64};
};

struct RateLimitDecision {
  enum class Status : uint8_t { Allowed, Rejected, Invalid };

  [[nodiscard]] static RateLimitDecision Allow() noexcept { return {Status::Allowed, 0}; }

  [[nodiscard]] static RateLimitDecision Reject(uint32_t retryAfterSeconds) noexcept {
    return {Status::Rejected, retryAfterSeconds};
  }

  [[nodiscard]] static RateLimitDecision Invalid() noexcept { return {Status::Invalid, 0}; }

  [[nodiscard]] bool allowed() const noexcept { return status == Status::Allowed; }
  [[nodiscard]] bool rejected() const noexcept { return status == Status::Rejected; }
  [[nodiscard]] bool invalid() const noexcept { return status == Status::Invalid; }

  Status status{Status::Allowed};
  uint32_t retryAfterSeconds{0};
};

class IRateLimitStore {
 public:
  virtual ~IRateLimitStore() = default;

  virtual RateLimitDecision consume(std::string_view key, std::chrono::steady_clock::time_point now,
                                    const RateLimitConfig& config) = 0;
};

class InMemoryTokenBucketRateLimitStore final : public IRateLimitStore {
 public:
  // Constructs an empty sharded token-bucket store.
  explicit InMemoryTokenBucketRateLimitStore(uint8_t nbShards);

  RateLimitDecision consume(std::string_view key, std::chrono::steady_clock::time_point now,
                            const RateLimitConfig& config) override;

 private:
  struct Bucket {
    Bucket(double initialTokens, std::chrono::steady_clock::time_point now) noexcept
        : tokens(initialTokens), lastRefill(now), lastSeen(now) {}

    double tokens{};
    std::chrono::steady_clock::time_point lastRefill;
    std::chrono::steady_clock::time_point lastSeen;
  };

  using BucketMap = HashMap<RawChars32, Bucket, CityHash, std::equal_to<>>;

  struct Shard {
    // Evicts the idle buckets among the next ones, or the least recently seen of them if none is idle.
    // Returns the number of evicted buckets (0 only if the shard is empty).
    uint32_t evict(std::chrono::steady_clock::time_point now, std::chrono::milliseconds idleTtl);

    BucketMap buckets;
    // Next bucket considered for eviction, end() to start again from the first one. Invalidated when 'buckets' grows.
    BucketMap::iterator evictionHand;
    std::mutex lock;
    // 'buckets' does not grow by itself below this size.
    uint32_t nbReserved{0};
  };

  // Adds a full bucket for the new 'key' to its locked shard, after making room for it if the store is full.
  BucketMap::iterator addBucket(Shard& shard, std::string_view key, std::chrono::steady_clock::time_point now,
                                const RateLimitConfig& config);

  std::unique_ptr<Shard[]> _shards;
  std::atomic<std::size_t> _size;
  uint8_t _nbShards;
};

// Optional Redis-backed sliding-window contract.
//
// This does not link any Redis client implementation directly. Instead it exposes a concrete
// eval request/response boundary that can be adapted to hiredis, redis-plus-plus, etc.
//
// Script contract:
//   KEYS[1] = rate-limit key (single key for hash-slot affinity)
//   ARGV[1] = now_millis
//   ARGV[2] = window_millis
//   ARGV[3] = limit (max requests allowed in window)
// Returns:
//   [allowed(0|1), retry_after_seconds]
struct RedisEvalRequest {
  std::string_view script;
  std::string_view scriptSha;
  std::string_view key;
  std::string_view args[3U];
  bool preferEvalSha{};
};

struct RedisEvalResponse {
  // < 0: backend/adapter error, 0: rejected, 1: allowed.
  int64_t allowed{-1};
  int64_t retryAfterSeconds{0};
};

struct RedisSlidingWindowConfig {
  // Namespace prefix for keys (for example "aeronet:rl").
  std::string_view namespacePrefix{"aeronet:rl"};
  // Fixed sliding-window size in seconds.
  uint32_t windowSeconds{1};
  // If true, key uses Redis hash tag format to keep a client's key in one slot.
  bool useHashTag{true};
  // Prefer EVALSHA over EVAL when scriptSha is set.
  bool preferEvalSha{false};
};

// consume() can be called by several threads at once: it holds no lock, so the callback must be thread-safe.
class RedisSlidingWindowRateLimitStore final : public IRateLimitStore {
 public:
  using EvalCallback = std::function<RedisEvalResponse(const RedisEvalRequest&)>;

  RedisSlidingWindowRateLimitStore() noexcept = default;

  explicit RedisSlidingWindowRateLimitStore(EvalCallback callback, RedisSlidingWindowConfig config = {})
      : _callback(std::move(callback)), _redisConfig(std::move(config)) {}

  // Boundary helpers for adapters.
  // The key and the arguments of the request are written in 'storage' (cleared first), which must outlive it.
  [[nodiscard]] RedisEvalRequest buildConsumeRequest(std::string_view key, std::chrono::steady_clock::time_point now,
                                                     const RateLimitConfig& config, RawChars& storage) const;

  [[nodiscard]] static RateLimitDecision parseConsumeResponse(const RedisEvalResponse& response,
                                                              const RateLimitConfig& config);

  [[nodiscard]] static std::string_view luaSlidingWindowScript() noexcept;
  [[nodiscard]] static std::string_view luaSlidingWindowScriptSha1() noexcept;

  RateLimitDecision consume(std::string_view key, std::chrono::steady_clock::time_point now,
                            const RateLimitConfig& config) override;

 private:
  EvalCallback _callback;
  RedisSlidingWindowConfig _redisConfig;
};

using RateLimitStorePtr = std::shared_ptr<IRateLimitStore>;

}  // namespace aeronet
