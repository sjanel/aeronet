#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include "aeronet/compiler-config.hpp"
#include "aeronet/hash-map.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-view.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/object-array-pool.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::http2 {

/// Get the HPACK static table (61 entries, 1-indexed in the spec but 0-indexed here).
/// Returns a span of 61 entries where index 0 corresponds to static table index 1.
[[nodiscard]] std::span<const http::HeaderView> GetHpackStaticTable() noexcept;

/// HPACK dynamic table with FIFO eviction (RFC 7541 §2.3.2).
///
/// The dynamic table is a FIFO queue where new entries are added at the front
/// and old entries are evicted from the back when the table size exceeds the limit.
///
/// Indexing follows RFC 7541 §2.3.3:
/// - Static table indices: 1-61
/// - Dynamic table indices: 62+ (62 = most recently added entry)
///
/// The names and values of the entries are kept in a circular buffer, allocated by the first ones and bounded by the
/// maximum size of the table: adding an entry to a full table does not allocate memory.
class HpackDynamicTable {
 public:
  /// An entry of the table. Its name and its value are only valid until the next change of the table.
  class Entry {
   public:
    [[nodiscard]] std::string_view name() const noexcept { return {_pStrings, _nameSize}; }

    [[nodiscard]] std::string_view value() const noexcept { return {_pStrings + _nameSize, _valueSize}; }

   private:
    friend class HpackDynamicTable;

    Entry(const char* pStrings, uint32_t nameSize, uint32_t valueSize, std::size_t tag) noexcept
        : _pStrings(pStrings), _nameSize(nameSize), _valueSize(valueSize), _tag(tag) {}

    [[nodiscard]] std::size_t stringsSize() const noexcept { return static_cast<std::size_t>(_nameSize) + _valueSize; }

    const char* _pStrings;  // The name, followed by the value. Never null, even if both are empty
    uint32_t _nameSize;
    uint32_t _valueSize;
    std::size_t _tag;
  };

  /// Create a dynamic table with the specified maximum size in bytes.
  explicit HpackDynamicTable(uint32_t maxSizeBytes) noexcept : _maxSizeBytes(maxSizeBytes) {}

  // HpackDynamicTable is non copyable because entries point to its internal buffer
  HpackDynamicTable(const HpackDynamicTable&) = delete;
  HpackDynamicTable(HpackDynamicTable&&) noexcept = default;
  HpackDynamicTable& operator=(const HpackDynamicTable&) = delete;
  HpackDynamicTable& operator=(HpackDynamicTable&&) noexcept = default;

  ~HpackDynamicTable() = default;

  /// Add a new entry to the front of the table.
  /// May trigger eviction of old entries if the new entry doesn't fit.
  /// Returns true if the entry was added, false if it's too large for the table.
  /// 'name' may be the name of an entry of the table, even of an evicted one, but 'value' must not point to the table.
  /// 'tag' is a value of the caller kept with the entry (see tag()).
  bool add(std::string_view name, std::string_view value, std::size_t tag = 0);

  /// Get entry at the specified dynamic table index (0 = most recent).
  /// Index must be lower than entryCount().
  [[nodiscard]] const Entry& operator[](uint32_t index) const noexcept {
    return _entries[_entries.size() - 1U - index];
  }

  /// Get the tag given to the entry at the specified dynamic table index (0 = most recent) when it was added.
  /// Index must be lower than entryCount().
  [[nodiscard]] std::size_t tag(uint32_t index) const noexcept { return (*this)[index]._tag; }

  /// Get the index of the first entry from 'index' to 'endIndex' (excluded, at most entryCount()), the most recent
  /// first, whose tag has the bits of 'tag' selected by 'mask', or 'endIndex' if there is none.
  [[nodiscard]] uint32_t findTag(uint32_t index, uint32_t endIndex, std::size_t tag, std::size_t mask) const noexcept;

  /// Get the number of entries in the dynamic table.
  [[nodiscard]] std::size_t entryCount() const noexcept { return _entries.size() - _firstLive; }

  /// Get the current size of the dynamic table in bytes.
  [[nodiscard]] std::size_t currentSizeBytes() const noexcept { return _currentSizeBytes; }

  /// Get the maximum size of the dynamic table in bytes.
  [[nodiscard]] std::size_t maxSizeBytes() const noexcept { return _maxSizeBytes; }

  /// Get the capacity in bytes of the buffer of the names and values: at most twice the maximum size, or four times
  /// once setMaxSize() reduced it.
  [[nodiscard]] std::size_t stringsCapacity() const noexcept { return _strings.capacity(); }

  /// Update the maximum size of the dynamic table.
  /// May trigger eviction if the new size is smaller than the current size.
  void setMaxSize(uint32_t maxSize);

  /// Clear all entries from the dynamic table.
  void clear() noexcept;

 private:
  static constexpr uint32_t kNoRoom = ~0U;

  void evict() noexcept;

  // The offset in _strings where the strings of a new entry of this size go, or kNoRoom.
  [[nodiscard]] uint32_t roomForStrings(std::size_t size) const noexcept;

  // Move the strings of the entries, in order, to the beginning of a buffer that has room behind them for a new entry
  // of this name (which may point to the current buffer) and this value size. Returns the name, copied to its place.
  AERONET_NOINLINE std::string_view relocateStrings(std::string_view name, std::size_t valueSize);

  // Move the strings of the entries, in order, to the beginning of a new buffer. Returns the previous one.
  RawChars32 moveStringsTo(RawChars32 strings) noexcept;

  // With AddressSanitizer, make the bytes of _strings that belong to no entry unaddressable, so that an access to an
  // evicted entry is reported.
  void poisonUnusedStrings() const noexcept;

  // Live entries occupy [_firstLive, _entries.size()) in chronological order: _entries[_firstLive] is the oldest, so
  // the next to be evicted, and _entries.back() is the newest. RFC 7541 numbers the dynamic table newest-first, which
  // is why operator[] reverses the index.
  //
  // Storing it this way makes add() an amortised push_back and evict() a cursor bump, and keeps the live entries
  // contiguous: the lookups of the encoder scan them. A circular buffer would only spare the relocation of 24 bytes per
  // add(), its scans being 10 to 20 % slower (see hpack_bench).
  vector<Entry> _entries;
  // The strings of the live entries, in the same order: the ones of an entry follow the ones of the previous entry, or
  // are at the beginning of the buffer if they do not fit between them and its end. Its size is the end of the newest
  // ones.
  RawChars32 _strings;
  uint32_t _currentSizeBytes{0};
  uint32_t _maxSizeBytes;
  decltype(_entries)::size_type _firstLive{0};
};

/// Result of looking up a header in the HPACK tables.
struct HpackLookupResult {
  enum class Match : std::uint8_t {
    None,      ///< No match found
    NameOnly,  ///< Name matched but value did not
    Full,      ///< Both name and value matched
  };

  Match match{Match::None};
  uint32_t index{0};  ///< Combined index (1-61 = static, 62+ = dynamic)
};

/// The pseudo-header fields (RFC 9113 §8.3) accepted by HpackDecoder.
enum class PseudoHeader : uint8_t { Method, Scheme, Authority, Path, Status, Protocol };

/// The names of the pseudo-header fields, indexed by PseudoHeader.
inline constexpr std::string_view kPseudoHeaderNames[]{
    http::PseudoHeaderMethod, http::PseudoHeaderScheme, http::PseudoHeaderAuthority,
    http::PseudoHeaderPath,   http::PseudoHeaderStatus, http::PseudoHeaderProtocol,
};

/// The regular fields recorded while decoding (see DecodedHeaders::field()): the ones that the server looks for in each
/// request. Their names are in the static table.
enum class RecordedField : uint8_t { AcceptEncoding, ContentLength, Expect, Host };

inline constexpr std::size_t kNbRecordedFields = 4;

/// A header block (headers or trailers of a message) decoded by HpackDecoder.
///
/// Its pseudo-header fields are kept apart from its regular fields, in a slot each. The names and values point either
/// to the HPACK static table or into 'storage', whose bytes never move: the owner of a message takes them over by
/// swapping 'headers' and 'storage' with its own (empty) ones, so that each decoded byte is written only once. The
/// values are writable, except the ones of the static table, which are never values of :path or of content-encoding.
struct DecodedHeaders {
  using Storage = ObjectArrayPool<char>;

  /// First block of a storage: enough for the decoded headers of most requests.
  static constexpr Storage::size_type kStorageInitialCapacity = 512U;

  /// Tell whether the block has the given pseudo-header field.
  [[nodiscard]] bool hasPseudoHeader(PseudoHeader pseudoHeader) const noexcept {
    return (pseudoHeadersMask & PseudoHeaderBit(pseudoHeader)) != 0;
  }

  /// Tell whether the block has any pseudo-header field.
  [[nodiscard]] bool hasPseudoHeaders() const noexcept { return pseudoHeadersMask != 0; }

  /// The value of the given pseudo-header field, empty if absent (see hasPseudoHeader()).
  [[nodiscard]] std::string_view pseudoHeader(PseudoHeader pseudoHeader) const noexcept {
    return pseudoHeaders[static_cast<std::size_t>(pseudoHeader)];
  }

  /// Tell whether the block has the given regular field, without looking for it in 'headers'.
  [[nodiscard]] bool hasField(RecordedField recordedField) const noexcept {
    return field(recordedField).data() != nullptr;
  }

  /// The value of the given regular field, null if absent, without looking for it in 'headers'.
  [[nodiscard]] std::string_view field(RecordedField recordedField) const noexcept {
    return recordedFields[static_cast<std::size_t>(recordedField)];
  }

  /// Forget the decoded fields, keeping the capacity of the map, of the lines and of the storage.
  void clear() noexcept;

  [[nodiscard]] static constexpr uint8_t PseudoHeaderBit(PseudoHeader pseudoHeader) noexcept {
    return static_cast<uint8_t>(1U << static_cast<uint8_t>(pseudoHeader));
  }

  SvToSvMap headers;  // Regular fields of a request, the duplicates merged (see HpackDecoder())
  // Regular fields of a response, as received: repeated ones are not merged, as commas cannot join all of them, such as
  // the Set-Cookie fields, whose Expires dates have some (RFC 9110 §5.3).
  vector<http::HeaderView> fieldLines;
  Storage storage{kStorageInitialCapacity};
  std::string_view pseudoHeaders[std::size(kPseudoHeaderNames)];
  // Indexed by RecordedField. The last one is written, but not read, for the fields with another name.
  std::string_view recordedFields[kNbRecordedFields + 1U];
  // Total size of the names and values of the fields as received (duplicates not merged), pseudo-headers included.
  std::size_t namesAndValuesSize{0};
  uint8_t pseudoHeadersMask{0};
  // Whether the block of a response holds a connection-specific field (RFC 9113 §8.2.2).
  bool hasConnectionSpecificField{false};
  bool hasContentEncoding{false};
};

/// HPACK decoder for decompressing HTTP/2 header blocks (RFC 7541).
///
/// Thread safety: NOT thread-safe. Each HTTP/2 connection should have its own decoder.
/// The decoder maintains state (dynamic table) that persists across header blocks.
class HpackDecoder {
 public:
  /// The messages whose header blocks a decoder reads: requests on the server side, responses on the client side.
  enum class Messages : uint8_t { Requests, Responses };

  /// Create a decoder with the specified maximum dynamic table size, also the limit of the Dynamic Table Size Updates
  /// of the encoder (see setMaxDynamicTableSize()).
  /// The fields of a header list larger than maxHeaderListSize (sum of the sizes of the names and values of its fields,
  /// plus 32 bytes per field, RFC 7541 §4.1) are not stored: its decoding fails with HeaderListTooLarge, without taking
  /// more memory than this limit, whatever the number of references to the dynamic table in its block, besides the
  /// Huffman string being decoded (8/5 of its encoded size at most), and leaving the storage of the decoded headers no
  /// larger than it found it.
  /// The repeated fields of Messages::Requests are merged by the rules of http::ReqHeaderValueSeparator(), the cookie
  /// fields joined with "; " (RFC 9113 §8.2.3), a repeated unknown field failing the decoding unless
  /// mergeAllowedForUnknownRequestHeaders. The fields of Messages::Responses are not merged (see
  /// DecodedHeaders::fieldLines), a repeated content-length failing the decoding with DuplicateHeaderForbiddenToMerge
  /// (RFC 9110 §8.6).
  /// A connection-specific field (RFC 9113 §8.2.2) fails the decoding of Messages::Requests with
  /// ConnectionSpecificField. In Messages::Responses, it sets DecodedHeaders::hasConnectionSpecificField: the client
  /// reports the response as malformed itself, the failure of a stream being its own to tell.
  /// The decoded headers are written to pDecodedHeaders, that the decoders of a thread can share, or to the ones of
  /// this decoder if null, allocated by the first decode().
  HpackDecoder(uint32_t maxDynamicTableSize, uint32_t maxHeaderListSize, bool mergeAllowedForUnknownRequestHeaders,
               Messages messages = Messages::Requests, DecodedHeaders* pDecodedHeaders = nullptr) noexcept;

  /// Decode result for a single header block.
  struct DecodeResult {
    enum class Error : uint8_t {
      None,

      // Malformed field section errors (RFC 7540 §)
      PseudoHeaderFieldAfterRegularField,
      UndefinedPseudoHeaderField,
      DuplicatePseudoHeaderField,
      MalformedFieldName,
      MalformedFieldValue,
      DuplicateHeaderForbiddenToMerge,
      ConnectionSpecificField,
      HeaderListTooLarge,

      // Compression errors (RFC 7541 §6.1, §6.2, §6.3)
      FailedToDecodeIndexedHeaderFieldIndex,
      InvalidIndexZeroInIndexedHeaderField,
      IndexOutOfBoundsInIndexedHeaderField,
      FailedToDecodeDynamicTableSizeUpdate,
      DynamicTableSizeUpdateAboveLimit,
      DynamicTableSizeUpdateAfterField,
      FailedToDecodeLiteralHeaderIndex,
      FailedToDecodeLiteralHeaderName,
      IndexOutOfBoundsForHeaderName,
      FailedToDecodeLiteralHeaderValue,

    };

    [[nodiscard]] bool isSuccess() const noexcept { return error == Error::None; }
    [[nodiscard]] bool isCompressionError() const noexcept {
      return error >= Error::FailedToDecodeIndexedHeaderFieldIndex;
    }

    DecodedHeaders& decodedHeaders;
    uint64_t headerListSize;
    Error error{Error::None};
  };

  /// Decode a complete header block.
  /// The decoded headers are valid until the next decode() call (of any decoder sharing them), unless they were taken
  /// over (see DecodedHeaders).
  ///
  /// @param data The compressed header block
  /// @return DecodeResult indicating success or failure with the decoded headers
  DecodeResult decode(std::span<const std::byte> data);

  /// Set the limit of the dynamic table size (SETTINGS_HEADER_TABLE_SIZE for HTTP/2, once acknowledged by the peer):
  /// a Dynamic Table Size Update above it is a decoding error (RFC 7541 §6.3). The table is reduced to it if larger,
  /// while a larger limit is only reached by a size update of the encoder.
  void setMaxDynamicTableSize(uint32_t maxSize);

  /// Get the current dynamic table for inspection.
  [[nodiscard]] const HpackDynamicTable& dynamicTable() const noexcept { return _dynamicTable; }

 private:
  /// Where the bytes of a decoded name or value are.
  enum class Source : uint8_t {
    StaticTable,  // The static table: valid, and never freed
    Storage,      // The storage of the decoded headers (a decoded Huffman string)
    Transient,    // The input or the dynamic table: copied to the storage when stored
  };

  struct DecodedString {
    static constexpr std::size_t kInvalidConsumed = static_cast<std::size_t>(~0ULL);

    std::string_view str;
    std::size_t consumed{kInvalidConsumed};
    Source source{Source::Transient};
  };

  struct IndexedField {
    // A null name if the index is out of bounds. An entry of the dynamic table may have an empty name (a malformed
    // field, added all the same, RFC 9113 §4.3), but never a null one.
    http::HeaderView header;
    std::size_t tag{0};  // See storeTaggedField()
    Source source{Source::Transient};
  };

  /// Decode a string literal (RFC 7541 §5.2).
  /// Returns the decoded string and number of bytes consumed, or kInvalidConsumed on error.
  [[nodiscard]] DecodedString decodeString(std::span<const std::byte> data);

  /// Decode a Huffman-encoded string into the storage of the decoded headers.
  /// Returns a null string_view on error.
  [[nodiscard]] std::string_view decodeHuffman(std::span<const std::byte> data);

  /// Look up a header by combined index (1-61 = static, 62+ = dynamic).
  [[nodiscard]] IndexedField lookupIndex(uint32_t index) const;

  /// The decoded string, copied to the storage of the decoded headers unless it is already there or in the static
  /// table.
  [[nodiscard]] std::string_view stableString(std::string_view str, Source source);

  // Store a decoded header field into the decoded headers.
  // 'tag' is the one of an entry with this name, 0 if there is none. It is set to the tag of the field (see
  // storeTaggedField()), 0 if it is not a valid field to be stored as received.
  DecodeResult::Error storeField(std::string_view name, Source nameSource, std::string_view value, Source valueSource,
                                 bool& seenRegularHeader, std::size_t& tag);

  // Store a field of the static table, or of an entry of the dynamic table that storeField() gave a tag, not 0, when it
  // was added: what storeField() checks on a field only depends on its name and on its value, so that these checks are
  // not made again each time the field is referenced. The tag also tells what is needed to store it: the entry of its
  // name in the static table, or else the hash of its name.
  DecodeResult::Error storeTaggedField(const IndexedField& field, bool& seenRegularHeader);

  // Store a pseudo-header field whose value is valid or, if checkValue, to be checked.
  DecodeResult::Error storePseudoHeader(PseudoHeader pseudoHeader, std::string_view value, Source valueSource,
                                        bool checkValue, bool seenRegularHeader);

  // Store a regular field whose name and value are in the static table or in the storage of the decoded headers.
  // recordedField is its RecordedField, or kNbRecordedFields.
  AERONET_ALWAYS_INLINE DecodeResult::Error storeStableField(std::string_view name, std::size_t nameHash,
                                                             std::string_view value, std::size_t recordedField);

  // Same as storeStableField(), for a response.
  DecodeResult::Error storeFieldLine(std::string_view name, std::string_view value, std::size_t recordedField);

  // Merge a value of a field of a request with the ones already decoded for it (see HpackDecoder()).
  DecodeResult::Error mergeRepeatedField(SvToSvMap::iterator it, std::string_view storedValue);

  // Join the values of the repeated fields kept in _deferredJoins to their first one, once the block is decoded.
  void joinRepeatedFields();

  // Record the value of a repeated field, if it is a RecordedField, once merged.
  void recordMergedField(std::string_view name, std::string_view value) noexcept;

  // The rare steps of decode(), out of its loop. They return their outcome rather than writing it through references,
  // which would keep the state of the loop in memory.

  struct TableSizeUpdate {
    DecodeResult::Error error{DecodeResult::Error::None};
    uint8_t consumed{0};
  };

  // Apply the Dynamic Table Size Update that 'data' starts with (RFC 7541 §6.3).
  [[nodiscard]] AERONET_NOINLINE TableSizeUpdate applyTableSizeUpdate(std::span<const std::byte> data);

  // Give the decoded Huffman strings of a literal field that is not stored back to the storage.
  AERONET_NOINLINE void reclaimSkippedStrings(std::string_view name, Source nameSource, const DecodedString& value);

  // Release the storage if a refused block made it grow beyond 'initialCapacity', its capacity before the block.
  AERONET_NOINLINE void releaseGrownStorage(DecodedHeaders::Storage::size_type initialCapacity);

  /// A value to append to a repeated field, after its separator.
  struct DeferredJoin {
    std::string_view name;  // The name of the field in the decoded headers (the same view for all its values)
    std::string_view value;
    uint32_t order;  // Position among the deferred joins: the order of the values of a field
    char separator;  // A policy indicator of http::ReqHeaderValueSeparator()
  };

  HpackDynamicTable _dynamicTable;

  // The shared decoded headers, or _ownDecodedHeaders.
  DecodedHeaders* _pDecodedHeaders;
  std::unique_ptr<DecodedHeaders> _ownDecodedHeaders;
  vector<DeferredJoin> _deferredJoins;
  uint32_t _maxHeaderListSize;
  uint32_t _dynamicTableSizeLimit;
  bool _mergeAllowedForUnknownRequestHeaders{true};
  Messages _messages{Messages::Requests};
};

/// HPACK encoder for compressing HTTP/2 header blocks (RFC 7541).
///
/// Thread safety: NOT thread-safe. Each HTTP/2 connection should have its own encoder.
/// The encoder maintains state (dynamic table) that persists across header blocks.
class HpackEncoder {
 public:
  /// Create an encoder with the specified maximum dynamic table size, signaled at the beginning of the first header
  /// block if it differs from the size the decoder starts with (the initial 4096 bytes in HTTP/2).
  HpackEncoder(uint32_t maxDynamicTableSize, uint32_t decoderTableSize) noexcept
      : _dynamicTable(maxDynamicTableSize),
        _smallestPendingTableSize(maxDynamicTableSize == decoderTableSize ? kNoPendingTableSize : maxDynamicTableSize),
        _lastPendingTableSize(maxDynamicTableSize == decoderTableSize ? 0 : maxDynamicTableSize) {}

  /// Encoding options for a header field.
  enum class IndexingMode : std::uint8_t {
    Indexed,          ///< Add to dynamic table (default)
    WithoutIndexing,  ///< Don't add to dynamic table
    NeverIndexed,     ///< Never index (sensitive values)
  };

  /// The indexing mode of a field of a message (request, response or trailers):
  ///  - never indexed for the credentials (authorization, proxy-authorization, and cookie values shorter than 20
  ///    bytes), which a guessing attack on the compressed size could recover (RFC 7541 §7.1.3).
  ///  - without indexing for the fields whose value most likely differs from one message to the next (content-length,
  ///    etag, last-modified, location, set-cookie...), like nghttp2 does. Each of them would otherwise be a dynamic
  ///    table insertion, evicting the fields that do repeat (content-type, the global headers...).
  ///  - indexed for the others.
  [[nodiscard]] static IndexingMode IndexingModeOf(std::string_view name, std::string_view value) noexcept;

  /// Encode a header field and append to the output buffer.
  /// @param output The buffer to append the encoded header field to.
  /// @param name The header field name.
  /// @param value The header field value (should be trimmed from OWS).
  /// @param mode The indexing mode for the header field (default is Indexed).
  /// @return The size of the encoded header field in bytes.
  uint64_t encode(RawBytes& output, std::string_view name, std::string_view value,
                  IndexingMode mode = IndexingMode::Indexed);

  /// Same as encode(), for the :status pseudo-header field of a response: the most frequent ones take a single byte,
  /// without any lookup.
  uint64_t encodeStatus(RawBytes& output, http::StatusCode statusCode);

  /// Same as encode(), for the date field of a response: the value of the previous one, once a second excepted, whose
  /// entry in the dynamic table is found again without any lookup.
  uint64_t encodeDate(RawBytes& output, std::string_view date);

  /// Encode a dynamic table size update.
  void encodeDynamicTableSizeUpdate(RawBytes& output, uint32_t newSize);

  /// Set the maximum dynamic table size (at most the SETTINGS_HEADER_TABLE_SIZE of the peer for HTTP/2), signaled by
  /// Dynamic Table Size Updates at the beginning of the next header block, unless it does not change: the smallest size
  /// set since the previous block if it differs from the last one (RFC 7541 §4.2), then the last one.
  void setMaxDynamicTableSize(uint32_t maxSize);

  /// Get the current dynamic table for inspection.
  [[nodiscard]] const HpackDynamicTable& dynamicTable() const noexcept { return _dynamicTable; }

  /// Find a header in the static and dynamic tables, for a field encoded with the given indexing mode.
  /// Prerequisites: name should be lower cased, non-empty and value already trimmed.
  [[nodiscard]] HpackLookupResult findHeader(std::string_view name, std::string_view value,
                                             IndexingMode mode = IndexingMode::Indexed) {
    return lookUpField(name, value, mode).result;
  }

 private:
  friend struct HpackEncoderTestAccess;

  static constexpr uint32_t kNoPendingTableSize = ~0U;

  struct FieldLookup {
    HpackLookupResult result;
    // The fingerprint of the field (see FieldFingerprint() in hpack.cpp), if the dynamic table was looked up: it always
    // is for a field to add to it, which keeps it as the tag of its entry.
    std::size_t fingerprint;
  };

  [[nodiscard]] FieldLookup lookUpField(std::string_view name, std::string_view value, IndexingMode mode);

  [[nodiscard]] bool hasPendingTableSizeUpdate() const noexcept {
    return _smallestPendingTableSize <= _lastPendingTableSize;
  }

  // Signal the table sizes set since the previous header block.
  AERONET_NOINLINE void signalPendingTableSizes(RawBytes& output);

  void addToDynamicIndex(std::string_view name, std::string_view value);
  [[nodiscard]] static std::size_t dynamicFullHash(std::size_t nameHash, std::string_view value) noexcept;
  [[nodiscard]] static std::size_t dynamicNameHash(std::size_t nameHash) noexcept;
  void resizeDynamicIndex();
  [[nodiscard]] HpackLookupResult findDynamicHeaderIndexed(std::string_view name, std::string_view value) const;
  [[nodiscard]] std::size_t dynamicLiveIndex(uint64_t serial) const noexcept;
  void indexDynamicHeader(std::string_view name, std::string_view value, uint64_t serial);
  void rebuildDynamicIndex();
  void resetDynamicIndex();

  // Number of slots (16) of the memo of the fields last found in the dynamic table, as a number of bits.
  static constexpr uint32_t kFoundMemoBits = 4;

  // The two slots of the memo where a field may be: the same slot twice for 1 field out of 16.
  struct FoundMemoSlots {
    uint32_t first;
    uint32_t second;
  };

  // The slots of a field: cheap to compute, from what differs most between the fields of a message.
  [[nodiscard]] static FoundMemoSlots FoundMemoSlotsOf(std::string_view name, std::string_view value) noexcept;

  // The index in the dynamic table of the entry of a slot of the memo if it holds this field, its entry count if not.
  [[nodiscard]] uint32_t foundMemoIndex(uint32_t slot, std::string_view name, std::string_view value) const noexcept;

  // Remember that a field is at this index of the dynamic table, in one of its two slots: one whose entry was evicted
  // if any, so that two fields sharing a slot do not replace each other in turn.
  void rememberFound(FoundMemoSlots slots, uint32_t idx) noexcept;

  // The end of the lookup of a field found neither in the newest entries of the dynamic table nor in the memo: the
  // older entries, 'result' being its match so far. Out of line, the fields that repeat taking the short path.
  [[nodiscard]] AERONET_NOINLINE FieldLookup lookUpOlderEntries(std::string_view name, std::string_view value,
                                                                HpackLookupResult result);

  HpackDynamicTable _dynamicTable;
  FlatHashMap<std::size_t, uint64_t> _dynamicIndex;
  // The table sizes set since the previous header block. Any size being possible, none is pending while the smallest
  // one is above the last one: encode() resets both, to kNoPendingTableSize and 0, once they are signaled.
  uint32_t _smallestPendingTableSize{kNoPendingTableSize};
  uint32_t _lastPendingTableSize{0};
  uint64_t _newestDynamicSerial{0U};
  // Where the fields last found in the dynamic table are: the messages of a connection repeat the same fields, which
  // are found again without scanning the table (it holds, before them, the values that changed since they were added,
  // as the date of each second). Each slot is the value of _nbAdded when its entry was the newest one of the table
  // (the entry is checked before use: a slot may refer to an evicted or to another entry).
  uint32_t _foundMemo[1U << kFoundMemoBits]{};
  uint32_t _nbAdded{0};   // Number of entries added to the dynamic table, modulo 2^32
  uint32_t _dateMemo{0};  // Same as a slot of _foundMemo, for the last field of encodeDate()
};

}  // namespace aeronet::http2
