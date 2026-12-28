#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "aeronet/hpack-model.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/mergeable-headers.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/reserved-headers.hpp"
#include "aeronet/vector.hpp"
#include "nghttp2-hpack.hpp"

namespace aeronet::http2 {
namespace {

using Error = HpackDecoder::DecodeResult::Error;
using Representation = ModelField::Representation;
using fuzz::Nghttp2Deflater;
using fuzz::Nghttp2Field;
using fuzz::Nghttp2Inflater;

constexpr uint32_t kNoLimitChange = std::numeric_limits<uint32_t>::max();
constexpr uint32_t kNoHeaderListLimit = std::numeric_limits<uint32_t>::max();

// ---- Header blocks built from their representations (RFC 7541 §6)

// A string literal (RFC 7541 §5.2).
struct HpackString {
  // 0: raw. 1: Huffman coded, from the table of the RFC. Otherwise: 'str' as is, with the Huffman flag (any bits).
  uint8_t coding;
  std::string str;
};

// A representation of a header block, or a dynamic table size update.
struct FieldRepresentation {
  // Modulo 5: indexed field, literal with incremental indexing, without indexing, never indexed, table size update.
  uint8_t kind;
  // The index of the field, or of its name (0 for a literal name), or the new size of the table.
  uint32_t index;
  HpackString name;
  HpackString value;
};

// A header block: its representations, then raw bytes, after a change of the limit of the table size (the
// acknowledgement of a SETTINGS_HEADER_TABLE_SIZE) unless kNoLimitChange.
struct Block {
  uint32_t tableLimit;
  std::vector<FieldRepresentation> representations;
  std::string rawBytes;
};

// An integer with a prefix of 'prefixBits' bits, the other bits of its first byte being 'firstByteBits' (RFC 7541
// §5.1).
void AppendInteger(std::string& out, uint64_t value, uint32_t prefixBits, uint8_t firstByteBits) {
  const uint64_t prefixMax = (uint64_t{1} << prefixBits) - 1U;
  if (value < prefixMax) {
    out.push_back(static_cast<char>(firstByteBits | value));
    return;
  }
  out.push_back(static_cast<char>(firstByteBits | prefixMax));
  for (value -= prefixMax; value >= 128U; value >>= 7U) {
    out.push_back(static_cast<char>(0x80U | (value & 0x7FU)));
  }
  out.push_back(static_cast<char>(value));
}

void AppendString(std::string& out, const HpackString& str) {
  switch (str.coding % 3U) {
    case 0:
      AppendInteger(out, str.str.size(), 7, 0x00);
      out.append(str.str);
      break;
    case 1: {
      const vector<uint8_t> huffman = RfcHuffmanString(str.str);
      AppendInteger(out, huffman.size(), 7, 0x80);
      out.append(reinterpret_cast<const char*>(huffman.data()), huffman.size());
      break;
    }
    default:
      AppendInteger(out, str.str.size(), 7, 0x80);
      out.append(str.str);
      break;
  }
}

std::string Serialize(const Block& block) {
  std::string out;
  for (const FieldRepresentation& rep : block.representations) {
    static constexpr struct {
      uint32_t prefixBits;
      uint8_t firstByteBits;
    } kKinds[]{{7, 0x80}, {6, 0x40}, {4, 0x00}, {4, 0x10}, {5, 0x20}};
    const auto kind = kKinds[rep.kind % std::size(kKinds)];
    AppendInteger(out, rep.index, kind.prefixBits, kind.firstByteBits);
    if (kind.firstByteBits == 0x80 || kind.firstByteBits == 0x20) {
      continue;  // indexed field, size update
    }
    if (rep.index == 0) {
      AppendString(out, rep.name);
    }
    AppendString(out, rep.value);
  }
  out.append(block.rawBytes);
  return out;
}

// A copy of 'bytes' in a heap buffer of exactly their size: AddressSanitizer reports any read past them.
struct ExactBytes {
  explicit ExactBytes(std::span<const std::byte> bytes)
      : data(std::make_unique<std::byte[]>(bytes.size())), size(bytes.size()) {
    if (!bytes.empty()) {
      std::memcpy(data.get(), bytes.data(), bytes.size());
    }
  }

  [[nodiscard]] std::span<const std::byte> span() const noexcept { return {data.get(), size}; }

  std::unique_ptr<std::byte[]> data;
  std::size_t size;
};

// ---- The decoding expected from HpackDecoder: the fields read by the model, checked by the rules of RFC 9113 §8.2

struct DecoderConfig {
  uint32_t initialTableSize;
  uint32_t maxHeaderListSize;
  bool responses;
  bool mergeUnknownRequestHeaders;
};

struct ExpectedHeaders {
  Error error{Error::None};
  uint64_t headerListSize{0};
  // On success:
  std::size_t namesAndValuesSize{0};
  std::string pseudoHeaders[std::size(kPseudoHeaderNames)];
  uint8_t pseudoHeadersMask{0};
  std::map<std::string, std::string, std::less<>> headers;      // of a request, the values of a repeated field joined
  std::vector<std::pair<std::string, std::string>> fieldLines;  // of a response
  bool hasConnectionSpecificField{false};
};

// RFC 9110 §5.6.2.
bool IsTokenChar(char ch) {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
         std::string_view("!#$%&'*+-.^_`|~").contains(ch);
}

// RFC 9113 §8.2.1: a lower case token, or a pseudo-header field name (checked apart).
bool IsFieldName(std::string_view name) {
  return !name.empty() && (name.front() == ':' || std::ranges::all_of(name, [](char ch) {
                             return IsTokenChar(ch) && (ch < 'A' || ch > 'Z');
                           }));
}

// RFC 9113 §8.2.1: no NUL, CR or LF, and no leading or trailing whitespace.
bool IsFieldValue(std::string_view value) {
  if (value.find_first_of(std::string_view("\0\r\n", 3)) != std::string_view::npos) {
    return false;
  }
  return value.empty() ||
         (value.front() != ' ' && value.front() != '\t' && value.back() != ' ' && value.back() != '\t');
}

// Store a field in 'expected', as HpackDecoder does, returning the error that it makes.
Error StoreField(ExpectedHeaders& expected, bool& seenRegularField, std::string_view name, std::string_view value,
                 const DecoderConfig& config) {
  if (!IsFieldName(name)) {
    return Error::MalformedFieldName;
  }
  if (name.front() == ':') {
    if (seenRegularField) {
      return Error::PseudoHeaderFieldAfterRegularField;
    }
    const auto idx = static_cast<std::size_t>(std::ranges::find(kPseudoHeaderNames, name) - kPseudoHeaderNames);
    if (idx == std::size(kPseudoHeaderNames)) {
      return Error::UndefinedPseudoHeaderField;
    }
    const auto bit = static_cast<uint8_t>(1U << idx);
    if ((expected.pseudoHeadersMask & bit) != 0) {
      return Error::DuplicatePseudoHeaderField;
    }
    if (!IsFieldValue(value)) {
      return Error::MalformedFieldValue;
    }
    expected.pseudoHeaders[idx] = value;
    expected.pseudoHeadersMask |= bit;
    expected.namesAndValuesSize += name.size() + value.size();
    return Error::None;
  }
  seenRegularField = true;
  if (!IsFieldValue(value)) {
    return Error::MalformedFieldValue;
  }
  if (http::IsConnectionSpecificField(name, value)) {
    if (!config.responses) {
      return Error::ConnectionSpecificField;
    }
    expected.hasConnectionSpecificField = true;
  }
  std::string stored(value);
  if (name == "content-encoding") {
    std::ranges::transform(stored, stored.begin(), [](char ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch; });
  }
  if (config.responses) {
    if (name == "content-length" &&
        std::ranges::any_of(expected.fieldLines, [](const auto& line) { return line.first == "content-length"; })) {
      return Error::DuplicateHeaderForbiddenToMerge;
    }
    expected.fieldLines.emplace_back(name, stored);
    expected.namesAndValuesSize += name.size() + value.size();
    return Error::None;
  }
  const auto [it, inserted] = expected.headers.try_emplace(std::string(name), stored);
  if (!inserted) {
    const char separator = http::ReqHeaderValueSeparator(name, config.mergeUnknownRequestHeaders);
    if (separator == '\0') {
      return Error::DuplicateHeaderForbiddenToMerge;
    }
    if (it->second.empty()) {
      it->second = stored;  // the empty values are dropped
    } else if (!stored.empty()) {
      it->second.append(separator == ';' ? "; " : std::string(1, separator)).append(stored);
    }
  }
  expected.namesAndValuesSize += name.size() + value.size();
  return Error::None;
}

// The fields of a block beyond maxHeaderListSize are not stored nor checked, the block failing with HeaderListTooLarge
// unless a field before them made it fail first.
ExpectedHeaders ExpectedDecoding(const vector<ModelField>& fields, const DecoderConfig& config) {
  ExpectedHeaders expected;
  bool seenRegularField = false;
  for (const ModelField& field : fields) {
    expected.headerListSize += field.name.size() + field.value.size() + 32U;
    if (expected.headerListSize <= config.maxHeaderListSize && expected.error == Error::None) {
      expected.error = StoreField(expected, seenRegularField, field.name, field.value, config);
    }
  }
  if (expected.headerListSize > config.maxHeaderListSize && expected.error == Error::None) {
    expected.error = Error::HeaderListTooLarge;
  }
  return expected;
}

void ExpectDecodedAsExpected(const HpackDecoder::DecodeResult& result, const ExpectedHeaders& expected) {
  ASSERT_EQ(result.headerListSize, expected.headerListSize);
  ASSERT_EQ(static_cast<int>(result.error), static_cast<int>(expected.error));
  if (!result.isSuccess()) {
    return;
  }
  const DecodedHeaders& decoded = result.decodedHeaders;
  EXPECT_EQ(decoded.pseudoHeadersMask, expected.pseudoHeadersMask);
  for (std::size_t idx = 0; idx < std::size(kPseudoHeaderNames); ++idx) {
    EXPECT_EQ(decoded.pseudoHeaders[idx], expected.pseudoHeaders[idx]) << kPseudoHeaderNames[idx];
  }
  EXPECT_EQ(decoded.headers.size(), expected.headers.size());
  for (const auto& [name, value] : expected.headers) {
    const auto it = decoded.headers.find(name);
    ASSERT_NE(it, decoded.headers.end()) << name;
    EXPECT_EQ(it->second, value) << name;
  }
  ASSERT_EQ(decoded.fieldLines.size(), expected.fieldLines.size());
  for (uint32_t idx = 0; idx < expected.fieldLines.size(); ++idx) {
    EXPECT_EQ(decoded.fieldLines[idx].name, expected.fieldLines[idx].first);
    EXPECT_EQ(decoded.fieldLines[idx].value, expected.fieldLines[idx].second);
  }
  EXPECT_EQ(decoded.namesAndValuesSize, expected.namesAndValuesSize);
  EXPECT_EQ(decoded.hasConnectionSpecificField, expected.hasConnectionSpecificField);
}

// nghttp2 decoded the fields of the model, never indexed for the same ones.
void ExpectSameFields(const vector<ModelField>& nghttp2Fields, const vector<ModelField>& modelFields) {
  ASSERT_EQ(nghttp2Fields.size(), modelFields.size());
  for (uint32_t idx = 0; idx < modelFields.size(); ++idx) {
    ASSERT_EQ(nghttp2Fields[idx].name, modelFields[idx].name) << idx;
    ASSERT_EQ(nghttp2Fields[idx].value, modelFields[idx].value) << idx;
    ASSERT_EQ(nghttp2Fields[idx].representation == Representation::NeverIndexed,
              modelFields[idx].representation == Representation::NeverIndexed)
        << idx;
  }
}

HpackDecoder::Messages MessagesOf(const DecoderConfig& config) {
  return config.responses ? HpackDecoder::Messages::Responses : HpackDecoder::Messages::Requests;
}

// ---- Decoder: any header blocks

// Sets the limit of the table of nghttp2 as HpackDecoder does: reduced at once by a smaller one, without waiting for
// the size update of the encoder that nghttp2 then requires.
void SetLimit(Nghttp2Inflater& nghttp2, uint32_t limit, std::size_t maxTableSize) {
  nghttp2.setLimit(limit);
  if (limit < maxTableSize) {
    ASSERT_TRUE(nghttp2.updateTableSize(limit));
  }
}

// Each block is decoded like the model and nghttp2 decode it, then checked by the rules of RFC 9113 §8.2: a compression
// error for the blocks the model refuses (the connection then fails), otherwise the same fields, merged, or the same
// first error, and the same dynamic table. A block beyond maxHeaderListSize leaves the storage of the decoded fields no
// larger than it found it.
void DecodesLikeTheModel(const std::vector<Block>& blocks, const DecoderConfig& config) {
  HpackDecoder decoder(config.initialTableSize, config.maxHeaderListSize, config.mergeUnknownRequestHeaders,
                       MessagesOf(config));
  ModelHpackDecoder model(config.initialTableSize, ModelHpackDecoder::SizeUpdates::Optional);
  Nghttp2Inflater nghttp2;
  nghttp2.setLimit(config.initialTableSize);
  ASSERT_TRUE(nghttp2.updateTableSize(config.initialTableSize));
  bool nghttp2Decodes = true;  // until an integer longer than it accepts
  vector<ModelField> fields;
  vector<ModelField> nghttp2Fields;
  auto storageCapacity = DecodedHeaders::kStorageInitialCapacity;
  for (const Block& block : blocks) {
    if (block.tableLimit != kNoLimitChange) {
      if (nghttp2Decodes) {
        ASSERT_NO_FATAL_FAILURE(SetLimit(nghttp2, block.tableLimit, model.maxTableSize()));
      }
      decoder.setMaxDynamicTableSize(block.tableLimit);
      model.setLimit(block.tableLimit);
    }
    const std::string bytes = Serialize(block);
    const ExactBytes input(std::as_bytes(std::span<const char>(bytes)));

    const bool modelDecoded = model.decode(input.span(), fields);
    const HpackDecoder::DecodeResult result = decoder.decode(input.span());
    nghttp2Decodes = nghttp2Decodes && model.longestInteger() <= Nghttp2Inflater::kMaxContinuationBytes;
    if (nghttp2Decodes) {
      ASSERT_EQ(nghttp2.decode(input.span(), nghttp2Fields), modelDecoded) << "nghttp2 differs from the model";
    }
    if (!modelDecoded) {
      EXPECT_TRUE(result.isCompressionError()) << static_cast<int>(result.error);
      return;
    }
    if (nghttp2Decodes) {
      ASSERT_NO_FATAL_FAILURE(ExpectSameFields(nghttp2Fields, fields));
      ASSERT_EQ(nghttp2.tableDifference(model), "");
    }
    ASSERT_FALSE(result.isCompressionError()) << static_cast<int>(result.error);
    ASSERT_NO_FATAL_FAILURE(ExpectDecodedAsExpected(result, ExpectedDecoding(fields, config)));
    if (result.headerListSize > config.maxHeaderListSize) {
      EXPECT_LE(result.decodedHeaders.storage.capacity(),
                std::max(storageCapacity, DecodedHeaders::kStorageInitialCapacity));
    }
    storageCapacity = result.decodedHeaders.storage.capacity();
    ASSERT_EQ(TableDifference(decoder.dynamicTable(), model), "");
  }
}

// Names and values of HTTP/2 messages, for the mutations of the field strings.
std::vector<std::string> FieldDictionary() {
  std::vector<std::string> dictionary;
  for (const http::HeaderView& entry : kRfcStaticTable) {
    dictionary.emplace_back(entry.name);
    if (!entry.value.empty()) {
      dictionary.emplace_back(entry.value);
    }
  }
  static constexpr std::string_view kTokens[]{":protocol",  ":Path",
                                              ":unknown",   "connection",
                                              "keep-alive", "proxy-connection",
                                              "te",         "trailers",
                                              "upgrade",    "Content-Type",
                                              "x-custom",   "GZIP",
                                              "a, b",       "a=1; b=2",
                                              "\r\n",       std::string_view("\0", 1),
                                              " ",          "\t"};
  for (const std::string_view token : kTokens) {
    dictionary.emplace_back(token);
  }
  return dictionary;
}

auto StringDomain() {
  return fuzztest::StructOf<HpackString>(fuzztest::Arbitrary<uint8_t>(),
                                         fuzztest::String().WithMaxSize(1024).WithDictionary(FieldDictionary()));
}

// Small indexes mostly: the static table, and the first entries of the dynamic one.
auto IndexDomain() {
  return fuzztest::OneOf(fuzztest::InRange<uint32_t>(0, 100), fuzztest::InRange<uint32_t>(0, 9000),
                         fuzztest::Arbitrary<uint32_t>());
}

auto BlockDomain() {
  return fuzztest::StructOf<Block>(
      fuzztest::OneOf(fuzztest::Just(kNoLimitChange), fuzztest::InRange<uint32_t>(0, 9000)),
      fuzztest::VectorOf(fuzztest::StructOf<FieldRepresentation>(fuzztest::Arbitrary<uint8_t>(), IndexDomain(),
                                                                 StringDomain(), StringDomain()))
          .WithMaxSize(64),
      fuzztest::String().WithMaxSize(256));
}

auto DecoderConfigDomain() {
  return fuzztest::StructOf<DecoderConfig>(
      fuzztest::InRange<uint32_t>(0, 9000),
      fuzztest::OneOf(fuzztest::InRange<uint32_t>(0, 4096), fuzztest::Just(kNoHeaderListLimit)),
      fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>());
}

// A block of raw bytes.
Block RawBlock(std::span<const uint8_t> bytes, uint32_t tableLimit = kNoLimitChange) {
  return {tableLimit, {}, std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size())};
}

std::vector<Block> RawBlocks(std::span<const std::string_view> hexBlocks) {
  std::vector<Block> blocks;
  for (const std::string_view hex : hexBlocks) {
    blocks.push_back(RawBlock(FromHex(hex)));
  }
  return blocks;
}

FieldRepresentation Literal(uint8_t kind, std::string name, std::string value, uint8_t coding = 0) {
  return {kind, 0, {coding, std::move(name)}, {coding, std::move(value)}};
}

FieldRepresentation Indexed(uint32_t index) { return {0, index, {}, {}}; }

FieldRepresentation SizeUpdate(uint32_t size) { return {4, size, {}, {}}; }

std::vector<std::tuple<std::vector<Block>, DecoderConfig>> DecoderSeeds() {
  std::vector<std::tuple<std::vector<Block>, DecoderConfig>> seeds;
  // RFC 7541 Appendix C.
  seeds.emplace_back(RawBlocks(kRequestsWithHuffmanHex), DecoderConfig{4096, kNoHeaderListLimit, false, true});
  seeds.emplace_back(RawBlocks(kResponsesWithoutHuffmanHex), DecoderConfig{256, kNoHeaderListLimit, true, true});
  seeds.emplace_back(RawBlocks(kResponsesWithHuffmanHex), DecoderConfig{256, 300, true, false});
  // Evictions, references to the entries, repeated fields, a reduced table, the header list limit.
  const std::string large(200, 'v');
  seeds.emplace_back(
      std::vector<Block>{
          {kNoLimitChange,
           {Indexed(2), Literal(1, ":path", "/a?b", 1), Literal(1, "cookie", "a=1"), Literal(1, "cookie", "b=2", 1),
            Literal(1, "x-large", large), Indexed(62), Indexed(63), Literal(2, "content-encoding", "GZIP"),
            Literal(3, "authorization", "secret", 1)},
           {}},
          {300, {SizeUpdate(200), Literal(1, "x-a", large), Indexed(62), Indexed(62)}, {}},
          {kNoLimitChange, {Indexed(62), Literal(1, "te", "trailers"), Literal(1, "connection", "close")}, {}},
          {0, {Literal(1, "set-cookie", "a=1"), Literal(1, "set-cookie", "b=2"), Indexed(8)}, {}},
      },
      DecoderConfig{4096, 400, true, true});
  return seeds;
}

FUZZ_TEST(HpackDecoderFuzz, DecodesLikeTheModel)
    .WithDomains(fuzztest::VectorOf(BlockDomain()).WithMaxSize(16), DecoderConfigDomain())
    .WithSeeds(DecoderSeeds);

// ---- Encoders: any fields, encoded by HpackEncoder or by nghttp2, read by the model, HpackDecoder and nghttp2

// A field to encode, with a mode modulo 4: the one of the connection (HpackEncoder::IndexingModeOf()), then each of
// HpackEncoder::IndexingMode.
struct EncodedField {
  std::string name;
  std::string value;
  uint8_t mode;
};

// The fields of a message, encoded in a block once the peer acknowledged its new SETTINGS_HEADER_TABLE_SIZE values.
struct Message {
  std::vector<uint32_t> peerTableSizes;
  std::vector<EncodedField> fields;
};

// The blocks of the encoder decode to its fields in the model and in nghttp2 (which check that the encoder signals the
// table sizes set by the peer), each field in a representation of its indexing mode, and the encoder, the model,
// nghttp2 and HpackDecoder keep the same dynamic table.
void BlocksDecodeToTheEncodedFields(const std::vector<Message>& messages, uint32_t localTableSize, bool responses) {
  using Mode = HpackEncoder::IndexingMode;
  // Like Http2Connection: both tables start with the initial size, localTableSize capping the one of the encoder.
  HpackEncoder encoder(std::min(localTableSize, kDefaultHeaderTableSize), kDefaultHeaderTableSize);
  const DecoderConfig config{kDefaultHeaderTableSize, kNoHeaderListLimit, responses, true};
  HpackDecoder decoder(kDefaultHeaderTableSize, kNoHeaderListLimit, true, MessagesOf(config));
  ModelHpackDecoder model(kDefaultHeaderTableSize);
  Nghttp2Inflater nghttp2;
  vector<ModelField> fields;
  vector<ModelField> nghttp2Fields;
  RawBytes block;
  for (const Message& message : messages) {
    for (const uint32_t tableSize : message.peerTableSizes) {
      encoder.setMaxDynamicTableSize(std::min(tableSize, localTableSize));
      decoder.setMaxDynamicTableSize(tableSize);
      model.setLimit(tableSize);
      nghttp2.setLimit(tableSize);
    }
    if (message.fields.empty()) {
      // No block: the encoder signals the new table sizes in its next one, HpackDecoder reduces its table at once.
      continue;
    }
    block.clear();
    std::vector<Mode> modes;
    for (const EncodedField& field : message.fields) {
      const Mode mode = field.mode % 4U == 0 ? HpackEncoder::IndexingModeOf(field.name, field.value)
                                             : static_cast<Mode>((field.mode % 4U) - 1U);
      modes.push_back(mode);
      EXPECT_EQ(encoder.encode(block, field.name, field.value, mode), field.name.size() + field.value.size() + 32U);
    }
    const ExactBytes input(block);

    ASSERT_TRUE(model.decode(input.span(), fields));
    ASSERT_EQ(fields.size(), message.fields.size());
    for (uint32_t idx = 0; idx < fields.size(); ++idx) {
      ASSERT_EQ(fields[idx].name, message.fields[idx].name) << idx;
      ASSERT_EQ(fields[idx].value, message.fields[idx].value) << idx;
      // Only a field found whole in a table is an index.
      if (fields[idx].representation != Representation::Indexed) {
        ASSERT_EQ(static_cast<int>(fields[idx].representation), 1 + static_cast<int>(modes[idx])) << idx;
      }
    }
    ASSERT_EQ(TableDifference(encoder.dynamicTable(), model), "");

    ASSERT_TRUE(nghttp2.decode(input.span(), nghttp2Fields)) << "block that nghttp2 cannot decode";
    ASSERT_NO_FATAL_FAILURE(ExpectSameFields(nghttp2Fields, fields));
    ASSERT_EQ(nghttp2.tableDifference(model), "");

    const HpackDecoder::DecodeResult result = decoder.decode(input.span());
    ASSERT_NO_FATAL_FAILURE(ExpectDecodedAsExpected(result, ExpectedDecoding(fields, config)));
    ASSERT_EQ(TableDifference(decoder.dynamicTable(), model), "");
  }
}

// The blocks of nghttp2 decode to its fields in HpackDecoder and in the model, which keep its dynamic table.
void DecodesTheBlocksOfNghttp2(const std::vector<Message>& messages, uint32_t nghttp2TableSize, bool responses) {
  Nghttp2Deflater nghttp2(nghttp2TableSize);
  const DecoderConfig config{kDefaultHeaderTableSize, kNoHeaderListLimit, responses, true};
  HpackDecoder decoder(kDefaultHeaderTableSize, kNoHeaderListLimit, true, MessagesOf(config));
  ModelHpackDecoder model(kDefaultHeaderTableSize);
  vector<ModelField> fields;
  std::vector<Nghttp2Field> nghttp2Fields;
  for (const Message& message : messages) {
    for (const uint32_t tableSize : message.peerTableSizes) {
      nghttp2.setLimit(tableSize);
      decoder.setMaxDynamicTableSize(tableSize);
      model.setLimit(tableSize);
    }
    if (message.fields.empty()) {
      continue;
    }
    nghttp2Fields.clear();
    for (const EncodedField& field : message.fields) {
      nghttp2Fields.emplace_back(field.name, field.value, field.mode % 4U == 3U);
    }
    const ExactBytes input(nghttp2.encode(nghttp2Fields));

    ASSERT_TRUE(model.decode(input.span(), fields));
    ASSERT_EQ(fields.size(), message.fields.size());
    for (uint32_t idx = 0; idx < fields.size(); ++idx) {
      ASSERT_EQ(fields[idx].name, message.fields[idx].name) << idx;
      ASSERT_EQ(fields[idx].value, message.fields[idx].value) << idx;
    }
    ASSERT_EQ(nghttp2.tableDifference(model), "");

    const HpackDecoder::DecodeResult result = decoder.decode(input.span());
    ASSERT_NO_FATAL_FAILURE(ExpectDecodedAsExpected(result, ExpectedDecoding(fields, config)));
    ASSERT_EQ(TableDifference(decoder.dynamicTable(), model), "");
  }
}

constexpr std::string_view kFieldNames[]{
    ":status", ":path",      "accept",     "cache-control", "content-type",  "content-length",
    "cookie",  "etag",       "set-cookie", "authorization", "date",          "location",
    "x-a",     "y",          "via",        "age",           "last-modified", "x-request-id",
    "te",      "user-agent",
};

// Lower case names: the encoder writes them as given.
auto EncodedNameDomain() {
  std::vector<std::string> names(std::begin(kFieldNames), std::end(kFieldNames));
  return fuzztest::OneOf(fuzztest::ElementOf(std::move(names)),
                         fuzztest::StringOf(fuzztest::OneOf(fuzztest::LowerChar(), fuzztest::NumericChar(),
                                                            fuzztest::ElementOf({'-', '_', '.', '~', '!'})))
                             .WithMinSize(1)
                             .WithMaxSize(64));
}

auto MessageDomain() {
  return fuzztest::StructOf<Message>(
      fuzztest::VectorOf(fuzztest::InRange<uint32_t>(0, 9000)).WithMaxSize(3),
      fuzztest::VectorOf(
          fuzztest::StructOf<EncodedField>(EncodedNameDomain(),
                                           fuzztest::String().WithMaxSize(2048).WithDictionary(FieldDictionary()),
                                           fuzztest::Arbitrary<uint8_t>()))
          .WithMaxSize(32));
}

std::vector<std::tuple<std::vector<Message>, uint32_t, bool>> EncoderSeeds() {
  const std::vector<EncodedField> response{{":status", "200", 0},       {"content-type", "text/html", 0},
                                           {"content-length", "42", 0}, {"set-cookie", "a=1", 0},
                                           {"set-cookie", "b=2", 0},    {"x-a", std::string(300, 'a'), 1}};
  const std::vector<EncodedField> request{{":path", "/", 0},
                                          {"authorization", "secret", 0},
                                          {"cookie", "short", 0},
                                          {"cookie", "a-cookie-longer-than-20-bytes", 0},
                                          {"user-agent", "fuzz", 2}};
  return {
      {{{{}, response}, {{100}, response}, {{0, 4096}, response}, {{}, response}}, 4096, true},
      {{{{}, request}, {{9000}, request}, {{200, 50}, request}}, 9000, false},
  };
}

FUZZ_TEST(HpackEncoderFuzz, BlocksDecodeToTheEncodedFields)
    .WithDomains(fuzztest::VectorOf(MessageDomain()).WithMaxSize(16),
                 fuzztest::OneOf(fuzztest::InRange<uint32_t>(0, 9000), fuzztest::Just(kDefaultHeaderTableSize)),
                 fuzztest::Arbitrary<bool>())
    .WithSeeds(EncoderSeeds);

FUZZ_TEST(HpackDecoderFuzz, DecodesTheBlocksOfNghttp2)
    .WithDomains(fuzztest::VectorOf(MessageDomain()).WithMaxSize(16),
                 fuzztest::OneOf(fuzztest::InRange<uint32_t>(0, 9000), fuzztest::Just(kDefaultHeaderTableSize)),
                 fuzztest::Arbitrary<bool>())
    .WithSeeds(EncoderSeeds);

}  // namespace
}  // namespace aeronet::http2
