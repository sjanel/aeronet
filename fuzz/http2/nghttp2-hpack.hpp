#pragma once

// The HPACK decoder and encoder of nghttp2, a second oracle of the HPACK fuzz tests next to the model of
// aeronet/hpack-model.hpp: an implementation that HTTP/2 peers really use, and that aeronet does not share code with.

#include <nghttp2/nghttp2.h>

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "aeronet/format-lite.hpp"
#include "aeronet/hpack-model.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::http2::fuzz {

// A field given to the encoder of nghttp2.
struct Nghttp2Field {
  std::string_view name;
  std::string_view value;
  bool neverIndexed;
};

// The first difference between the dynamic table of an inflater or deflater of nghttp2, read by its functions given,
// and the one of 'model', empty when there is none.
template <class Context>
std::string Nghttp2TableDifference(Context* pContext, std::size_t (*nbEntriesOf)(Context*),
                                   const nghttp2_nv* (*entryOf)(Context*, std::size_t), std::size_t (*sizeOf)(Context*),
                                   std::size_t (*maxSizeOf)(Context*), const ModelHpackDecoder& model) {
  // The entries of the static table come first, from index 1.
  static constexpr std::size_t kNbStaticEntries = std::size(kRfcStaticTable);
  const std::size_t nbEntries = nbEntriesOf(pContext) - kNbStaticEntries;
  if (nbEntries != model.entries().size() || sizeOf(pContext) != model.tableSize() ||
      maxSizeOf(pContext) != model.maxTableSize()) {
    return Format("nghttp2 has {} entries of {} bytes (at most {}), the model {} entries of {} bytes (at most {})",
                  nbEntries, sizeOf(pContext), maxSizeOf(pContext), model.entries().size(), model.tableSize(),
                  model.maxTableSize());
  }
  for (std::size_t idx = 0; idx < nbEntries; ++idx) {
    const nghttp2_nv& entry = *entryOf(pContext, kNbStaticEntries + 1U + idx);
    const std::string_view entryName(reinterpret_cast<const char*>(entry.name), entry.namelen);
    const std::string_view entryValue(reinterpret_cast<const char*>(entry.value), entry.valuelen);
    const auto& [name, value] = model.entries()[idx];
    if (entryName != name || entryValue != value) {
      return Format("entry {} of nghttp2 is '{}: {}', the one of the model '{}: {}'", idx, entryName, entryValue, name,
                    value);
    }
  }
  return {};
}

class Nghttp2Inflater {
 public:
  // The most continuation bytes of an integer (RFC 7541 §5.1) that nghttp2 decodes, enough for the values of 32 bits:
  // it refuses a longer encoding, which each implementation may.
  static constexpr uint32_t kMaxContinuationBytes = 5;

  Nghttp2Inflater() {
    nghttp2_hd_inflater* pInflater;
    if (nghttp2_hd_inflate_new(&pInflater) != 0) {
      throw std::bad_alloc();
    }
    _inflater.reset(pInflater);
  }

  // A new SETTINGS_HEADER_TABLE_SIZE was acknowledged: when it reduces the table, the next block must start with a size
  // update (RFC 7541 §4.2).
  void setLimit(uint32_t limit) { (void)nghttp2_hd_inflate_change_table_size(_inflater.get(), limit); }

  // The peer sent the size update of a block without field.
  [[nodiscard]] bool updateTableSize(uint32_t size) {
    static constexpr uint32_t kPrefixMax = 31;
    RawBytes block;
    block.push_back(static_cast<std::byte>(0x20U | (size < kPrefixMax ? size : kPrefixMax)));
    if (size >= kPrefixMax) {
      for (size -= kPrefixMax; size >= 128U; size >>= 7U) {
        block.push_back(static_cast<std::byte>(0x80U | (size & 0x7FU)));
      }
      block.push_back(static_cast<std::byte>(size));
    }
    vector<ModelField> fields;
    return decode(block, fields) && fields.empty();
  }

  // Decodes a block, telling only whether a field is never indexed in its representation. Returns false on an error,
  // after which the inflater decodes nothing more.
  [[nodiscard]] bool decode(std::span<const std::byte> block, vector<ModelField>& fields) {
    fields.clear();
    const auto* pBlock = reinterpret_cast<const uint8_t*>(block.data());
    for (std::size_t pos = 0;;) {
      nghttp2_nv field;
      int flags = NGHTTP2_HD_INFLATE_NONE;
      const nghttp2_ssize nbRead =
          nghttp2_hd_inflate_hd3(_inflater.get(), &field, &flags, pBlock + pos, block.size() - pos, /*in_final=*/1);
      if (nbRead < 0) {
        return false;
      }
      pos += static_cast<std::size_t>(nbRead);
      if ((flags & NGHTTP2_HD_INFLATE_EMIT) != 0) {
        ModelField& decoded = fields.emplace_back();
        decoded.name.assign(reinterpret_cast<const char*>(field.name), field.namelen);
        decoded.value.assign(reinterpret_cast<const char*>(field.value), field.valuelen);
        decoded.representation = (field.flags & NGHTTP2_NV_FLAG_NO_INDEX) != 0
                                     ? ModelField::Representation::NeverIndexed
                                     : ModelField::Representation::WithoutIndexing;
      }
      if ((flags & NGHTTP2_HD_INFLATE_FINAL) != 0) {
        return nghttp2_hd_inflate_end_headers(_inflater.get()) == 0;
      }
    }
  }

  [[nodiscard]] std::string tableDifference(const ModelHpackDecoder& model) const {
    return Nghttp2TableDifference(_inflater.get(), &nghttp2_hd_inflate_get_num_table_entries,
                                  &nghttp2_hd_inflate_get_table_entry, &nghttp2_hd_inflate_get_dynamic_table_size,
                                  &nghttp2_hd_inflate_get_max_dynamic_table_size, model);
  }

 private:
  struct Deleter {
    void operator()(nghttp2_hd_inflater* pInflater) const noexcept { nghttp2_hd_inflate_del(pInflater); }
  };

  std::unique_ptr<nghttp2_hd_inflater, Deleter> _inflater;
};

class Nghttp2Deflater {
 public:
  // An encoder using a table of maxTableSize bytes at most, whatever the limit of its peer.
  explicit Nghttp2Deflater(uint32_t maxTableSize) {
    nghttp2_hd_deflater* pDeflater;
    if (nghttp2_hd_deflate_new(&pDeflater, maxTableSize) != 0) {
      throw std::bad_alloc();
    }
    _deflater.reset(pDeflater);
  }

  // The peer set its SETTINGS_HEADER_TABLE_SIZE.
  void setLimit(uint32_t limit) { (void)nghttp2_hd_deflate_change_table_size(_deflater.get(), limit); }

  // Encodes the fields of a message, whose names are in lower case, in a block.
  [[nodiscard]] RawBytes encode(std::span<const Nghttp2Field> fields) {
    std::vector<nghttp2_nv> nghttp2Fields;
    nghttp2Fields.reserve(fields.size());
    for (const Nghttp2Field& field : fields) {
      // nghttp2 only reads them.
      nghttp2Fields.push_back({
          .name = const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(field.name.data())),
          .value = const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(field.value.data())),
          .namelen = field.name.size(),
          .valuelen = field.value.size(),
          .flags = static_cast<uint8_t>(field.neverIndexed ? NGHTTP2_NV_FLAG_NO_INDEX : NGHTTP2_NV_FLAG_NONE),
      });
    }
    RawBytes block(nghttp2_hd_deflate_bound(_deflater.get(), nghttp2Fields.data(), nghttp2Fields.size()));
    const nghttp2_ssize blockSize =
        nghttp2_hd_deflate_hd2(_deflater.get(), reinterpret_cast<uint8_t*>(block.data()), block.capacity(),
                               nghttp2Fields.data(), nghttp2Fields.size());
    if (blockSize < 0) {
      throw std::bad_alloc();
    }
    block.setSize(static_cast<std::size_t>(blockSize));
    return block;
  }

  [[nodiscard]] std::string tableDifference(const ModelHpackDecoder& model) const {
    return Nghttp2TableDifference(_deflater.get(), &nghttp2_hd_deflate_get_num_table_entries,
                                  &nghttp2_hd_deflate_get_table_entry, &nghttp2_hd_deflate_get_dynamic_table_size,
                                  &nghttp2_hd_deflate_get_max_dynamic_table_size, model);
  }

 private:
  struct Deleter {
    void operator()(nghttp2_hd_deflater* pDeflater) const noexcept { nghttp2_hd_deflate_del(pDeflater); }
  };

  std::unique_ptr<nghttp2_hd_deflater, Deleter> _deflater;
};

}  // namespace aeronet::http2::fuzz
