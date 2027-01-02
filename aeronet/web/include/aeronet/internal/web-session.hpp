#pragma once

#include <amc/type_traits.hpp>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

#include "aeronet/amc-type-traits.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/vector.hpp"
#include "aeronet/web-client-config.hpp"
#include "aeronet/web-constants.hpp"

namespace aeronet::internal {

// The localStorage or the sessionStorage of an origin: its items, sorted by key.
class StorageArea {
 public:
  // An item: its key followed by its value, in one buffer.
  class Item {
   public:
    using trivially_relocatable = amc::is_trivially_relocatable<RawChars32>::type;

    Item(std::string_view key, std::string_view value);

    [[nodiscard]] std::string_view key() const noexcept { return std::string_view(_chars).substr(0, _keySize); }
    [[nodiscard]] std::string_view value() const noexcept { return std::string_view(_chars).substr(_keySize); }

    void setValue(std::string_view value);

   private:
    RawChars32 _chars;
    uint32_t _keySize;
  };

  using trivially_relocatable = std::bool_constant<amc::is_trivially_relocatable_v<RawChars32> &&
                                                   amc::is_trivially_relocatable_v<vector<Item>>>::type;

  // The quota of the browsers, for the keys and values.
  static constexpr uint32_t kMaxBytes = uint32_t{5} << 20U;

  explicit StorageArea(std::string_view origin) : _origin(origin) {}

  [[nodiscard]] std::string_view origin() const noexcept { return _origin; }

  [[nodiscard]] std::span<const Item> items() const noexcept { return {_items.data(), _items.size()}; }

  // The item of 'key', null if absent.
  [[nodiscard]] const Item* find(std::string_view key) const noexcept;

  // Sets the item of 'key' to 'value'. Returns false, nothing changed, beyond the quota.
  [[nodiscard]] bool set(std::string_view key, std::string_view value);

  // Removes the item of 'key' ('key' can be a view of it), if any.
  void remove(std::string_view key);

  void clear() noexcept;

 private:
  // The position of the first item whose key is not less than 'key'.
  [[nodiscard]] vector<Item>::size_type lowerBound(std::string_view key) const noexcept;

  RawChars32 _origin;
  vector<Item> _items;
  uint32_t _bytes{};  // of the keys and values
};

enum class StorageType : uint8_t { Local, Session };

// The localStorage or the sessionStorage of the origins visited by a WebClient, in memory.
class StorageAreas {
 public:
  using trivially_relocatable = amc::is_trivially_relocatable<vector<StorageArea>>::type;

  // The area of 'origin', created empty on first use.
  StorageArea& area(std::string_view origin);

 private:
  vector<StorageArea> _areas;
};

// The bytecode of the scripts compiled by the pages of a WebClient, read back by the next pages that run the same
// script: reading is 15 to 70 times faster than compiling. An entry is keyed by the URL of the script (that of its
// document for an inline script), by its content, through its size and a 64-bit hash, and by its kind (a classic
// script or a module): a changed script is compiled again. The least recently used entries are dropped beyond a total
// size. The bytecode is written by the process itself, so it is safe to read back (QuickJS-ng does not validate it).
class ScriptCache {
  struct Entry {
    using trivially_relocatable = std::bool_constant<amc::is_trivially_relocatable_v<RawBytes> &&
                                                     amc::is_trivially_relocatable_v<RawChars32>>::type;

    RawChars32 url;
    RawBytes bytecode;
    uint64_t hash;     // of the code
    uint64_t lastUse;  // sequence number of the last find() or store()
    std::size_t size;  // of the code
  };

 public:
  using trivially_relocatable = amc::is_trivially_relocatable<vector<Entry>>::type;

  // The scripts smaller than this are compiled each time: their compilation is short, their entry not worth it.
  static constexpr std::size_t kMinScriptSize = 1024;

  // A script to look up: its URL, its code, and the hash of its code and of its kind ('module' for the code of a
  // module), computed once for find() and store(), which only read the size of the code: it can change in between.
  struct Script {
    Script(std::string_view url, std::string_view code, bool module = false) noexcept;

    std::string_view url;
    std::string_view code;
    uint64_t hash;
  };

  // Keeps every entry while a bytecode that find() returned is read: the read of a module resolves its imports, which
  // compile and store their own bytecode. The entries beyond the size limit are dropped when the last read ends.
  class Reading {
   public:
    explicit Reading(ScriptCache& cache) noexcept : _cache(cache) { ++cache._readings; }

    Reading(const Reading&) = delete;
    Reading& operator=(const Reading&) = delete;
    Reading(Reading&&) = delete;
    Reading& operator=(Reading&&) = delete;

    ~Reading() {
      if (--_cache._readings == 0) {
        _cache.trim();
      }
    }

   private:
    ScriptCache& _cache;
  };

  // A cache of at most 'maxBytes' of bytecode, none for 0.
  explicit ScriptCache(std::size_t maxBytes) noexcept : _maxBytes(maxBytes) {}

  // Whether the scripts of 'size' bytes are cached.
  [[nodiscard]] bool caches(std::size_t size) const noexcept { return size >= kMinScriptSize && _maxBytes != 0; }

  // The bytecode of 'script', empty if not cached.
  [[nodiscard]] std::span<const std::byte> find(const Script& script) noexcept;

  // Stores the bytecode 'bytecode' of 'script', replacing its entry, then drops the least recently used entries beyond
  // the size limit, unless a read is in progress (see Reading). A bytecode larger than the limit is not stored. Never
  // the entry being read: a module is compiled once per page, and the read of a classic script stores nothing.
  void store(const Script& script, std::span<const std::byte> bytecode);

  // The total size of the bytecode of the entries.
  [[nodiscard]] std::size_t bytes() const noexcept { return _bytes; }

  [[nodiscard]] std::size_t size() const noexcept { return _entries.size(); }

 private:
  // The entry of 'script', null if absent. A linear scan: a few thousand entries at most, read in a few microseconds,
  // much less than the read of a bytecode.
  [[nodiscard]] Entry* entryOf(const Script& script) noexcept;

  // Drops the least recently used entries beyond the size limit.
  void trim() noexcept;

  vector<Entry> _entries;
  std::size_t _bytes{};
  std::size_t _maxBytes;
  uint64_t _sequence{};
  uint32_t _readings{};  // the reads in progress (see Reading)
};

// What the pages of a WebClient compiled, read back by the next ones. Written by the process, so safe to read.
struct CompiledScripts {
  // The prelude compiled by the first page (see PreludeSource()): its compilation took 3/4 of the setup of a page
  // (180 us instead of 760 us for a small document, Release).
  RawBytes prelude;
  // Its lazy parts (network, view, Intl), each compiled by the first page that uses one of its globals (see
  // LazyPreludeSource()).
  RawBytes lazyPreludes[kNbLazyPreludes];
  ScriptCache scripts;
};

// The state of a WebClient that its pages share. The pages point to it: the client cannot move while it has some.
struct WebSession {
  explicit WebSession(WebClientConfig cfg);

  // Whether the pages can request the origin of 'url', a serialized URL (see WebClientConfig::allowedOrigins): false
  // for one that is not of an http or https URL, or that has user information, unless every origin is allowed.
  [[nodiscard]] bool allows(std::string_view url) const noexcept;

  WebClientConfig config;
  HttpClient http;
  CompiledScripts compiled;
  StorageAreas localStorage;
  StorageAreas sessionStorage;
  uint32_t livePages{};  // the pages of the session not destroyed yet
};

}  // namespace aeronet::internal
