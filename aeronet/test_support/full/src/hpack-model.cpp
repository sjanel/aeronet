#include "aeronet/hpack-model.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/format-lite.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::http2 {

vector<uint8_t> FromHex(std::string_view hex) {
  const auto nibble = [](char ch) { return static_cast<uint32_t>(ch <= '9' ? ch - '0' : ch - 'a' + 10); };
  vector<uint8_t> bytes;
  for (std::size_t pos = 0; pos + 1U < hex.size(); pos += 2U) {
    bytes.push_back(static_cast<uint8_t>((nibble(hex[pos]) << 4U) | nibble(hex[pos + 1U])));
  }
  return bytes;
}

void HuffmanBitWriter::append(uint32_t code, uint32_t nbBits) {
  for (uint32_t bit = nbBits; bit != 0; --bit) {
    appendBit(((code >> (bit - 1U)) & 1U) != 0);
  }
}

vector<uint8_t> HuffmanBitWriter::finish() {
  append(0xFFU, nbMissingBits());
  return _bytes;
}

void HuffmanBitWriter::appendBit(bool set) {
  if (_nbBits % 8U == 0) {
    _bytes.push_back(0);
  }
  if (set) {
    _bytes.back() = static_cast<uint8_t>(_bytes.back() | (0x80U >> (_nbBits % 8U)));
  }
  ++_nbBits;
}

vector<uint8_t> RfcHuffmanString(std::string_view str) {
  HuffmanBitWriter writer;
  for (const char ch : str) {
    const RfcHuffmanCode code = kRfcHuffmanCodes[static_cast<uint8_t>(ch)];
    writer.append(code.code, code.nbBits);
  }
  return writer.finish();
}

ModelHpackDecoder::ModelHpackDecoder(std::size_t maxTableSize, SizeUpdates sizeUpdates)
    : _maxTableSize(maxTableSize), _limit(maxTableSize), _sizeUpdates(sizeUpdates) {
  // The code as a binary tree: a node per prefix of a code, the symbol at its leaf.
  _nodes.emplace_back();
  for (std::size_t symbol = 0; symbol < std::size(kRfcHuffmanCodes); ++symbol) {
    uint32_t node = 0;
    for (uint32_t bit = kRfcHuffmanCodes[symbol].nbBits; bit != 0; --bit) {
      const std::size_t side = (kRfcHuffmanCodes[symbol].code >> (bit - 1U)) & 1U;
      if (_nodes[node].next[side] == 0) {
        _nodes[node].next[side] = static_cast<uint32_t>(_nodes.size());
        _nodes.emplace_back();
      }
      node = _nodes[node].next[side];
    }
    _nodes[node].symbol = static_cast<int32_t>(symbol);
  }
}

void ModelHpackDecoder::setLimit(std::size_t limit) {
  _limit = limit;
  _smallestLimit = std::min(_smallestLimit, limit);
  if (_sizeUpdates == SizeUpdates::Optional && limit < _maxTableSize) {
    _maxTableSize = limit;
    evict(0);
  }
}

bool ModelHpackDecoder::decode(std::span<const std::byte> block, vector<ModelField>& fields) {
  _data = block;
  _pos = 0;
  _longestInteger = 0;
  fields.clear();
  bool fieldSeen = false;
  std::size_t smallestUpdate = std::numeric_limits<std::size_t>::max();
  while (_pos < _data.size()) {
    const uint8_t firstByte = byteAt(_pos);
    if ((firstByte & 0xE0U) == 0x20U) {
      uint64_t size;
      if (fieldSeen || !readInteger(5, size) || size > _limit) {
        return false;
      }
      smallestUpdate = std::min(smallestUpdate, static_cast<std::size_t>(size));
      _maxTableSize = static_cast<std::size_t>(size);
      evict(0);
      continue;
    }
    if (!fieldSeen) {
      fieldSeen = true;
      if (_sizeUpdates == SizeUpdates::Required) {
        // §4.2: a table size reduced since the last block must have been signaled by now, with its smallest value.
        if (_smallestLimit < _maxTableSizeAtLastBlock && smallestUpdate > _smallestLimit) {
          return false;
        }
        if (_maxTableSize > _limit) {
          return false;
        }
      }
    }
    ModelField field;
    if ((firstByte & 0x80U) != 0) {
      uint64_t index;
      if (!readInteger(7, index) || index == 0 || !lookup(index, field.name, &field.value)) {
        return false;
      }
      field.representation = ModelField::Representation::Indexed;
      field.nameIndex = index;
    } else {
      const bool withIndexing = (firstByte & 0xC0U) == 0x40U;
      if (withIndexing) {
        field.representation = ModelField::Representation::WithIndexing;
      } else if ((firstByte & 0xF0U) == 0x10U) {
        field.representation = ModelField::Representation::NeverIndexed;
      } else {
        field.representation = ModelField::Representation::WithoutIndexing;
      }
      if (!readInteger(withIndexing ? 6 : 4, field.nameIndex)) {
        return false;
      }
      if (field.nameIndex == 0 ? !readString(field.name) : !lookup(field.nameIndex, field.name, nullptr)) {
        return false;
      }
      if (!readString(field.value)) {
        return false;
      }
      if (withIndexing) {
        // §4.4: evict until the entry fits, an entry larger than the table emptying it.
        const std::size_t entrySize = field.name.size() + field.value.size() + 32U;
        evict(entrySize);
        if (entrySize <= _maxTableSize) {
          _entries.emplace_front(field.name, field.value);
          _tableSize += entrySize;
        }
      }
    }
    fields.push_back(std::move(field));
  }
  if (fieldSeen) {
    _maxTableSizeAtLastBlock = _maxTableSize;
    _smallestLimit = _limit;
  }
  return true;
}

bool ModelHpackDecoder::readInteger(uint32_t prefixBits, uint64_t& value) {
  const uint64_t prefixMax = (uint64_t{1} << prefixBits) - 1U;
  value = byteAt(_pos++) & prefixMax;
  if (value < prefixMax) {
    return true;
  }
  for (uint32_t shift = 0; shift < 56U; shift += 7U) {
    if (_pos == _data.size()) {
      return false;
    }
    const uint8_t byte = byteAt(_pos++);
    value += static_cast<uint64_t>(byte & 0x7FU) << shift;
    _longestInteger = std::max(_longestInteger, (shift / 7U) + 1U);
    if ((byte & 0x80U) == 0) {
      return true;
    }
  }
  return false;
}

bool ModelHpackDecoder::readString(std::string& str) {
  if (_pos == _data.size()) {
    return false;
  }
  const bool huffman = (byteAt(_pos) & 0x80U) != 0;
  uint64_t length;
  if (!readInteger(7, length) || length > _data.size() - _pos) {
    return false;
  }
  const std::size_t end = _pos + static_cast<std::size_t>(length);
  if (!huffman) {
    str.assign(reinterpret_cast<const char*>(_data.data()) + _pos, static_cast<std::size_t>(length));
    _pos = end;
    return true;
  }
  uint32_t node = 0;
  uint32_t nbBits = 0;  // of the symbol being read
  bool onlyOnes = true;
  for (; _pos < end; ++_pos) {
    for (uint32_t bit = 8; bit != 0; --bit) {
      const std::size_t side = (static_cast<uint32_t>(byteAt(_pos)) >> (bit - 1U)) & 1U;
      node = _nodes[node].next[side];
      if (node == 0) {
        return false;  // not a code
      }
      ++nbBits;
      onlyOnes = onlyOnes && side == 1U;
      if (_nodes[node].symbol >= 0) {
        if (_nodes[node].symbol == 256) {
          return false;  // EOS in the string
        }
        str.push_back(static_cast<char>(_nodes[node].symbol));
        node = 0;
        nbBits = 0;
        onlyOnes = true;
      }
    }
  }
  // A padding of less than 8 bits, the most significant bits of EOS (1s).
  return nbBits < 8U && onlyOnes;
}

bool ModelHpackDecoder::lookup(uint64_t index, std::string& name, std::string* pValue) const {
  if (index <= std::size(kRfcStaticTable)) {
    name = kRfcStaticTable[index - 1U].name;
    if (pValue != nullptr) {
      *pValue = kRfcStaticTable[index - 1U].value;
    }
    return true;
  }
  index -= std::size(kRfcStaticTable) + 1U;
  if (index >= _entries.size()) {
    return false;
  }
  name = _entries[static_cast<std::size_t>(index)].first;
  if (pValue != nullptr) {
    *pValue = _entries[static_cast<std::size_t>(index)].second;
  }
  return true;
}

void ModelHpackDecoder::evict(std::size_t room) {
  while (!_entries.empty() && _tableSize + room > _maxTableSize) {
    _tableSize -= _entries.back().first.size() + _entries.back().second.size() + 32U;
    _entries.pop_back();
  }
}

std::string TableDifference(const HpackDynamicTable& table, const ModelHpackDecoder& model) {
  if (table.entryCount() != model.entries().size() || table.currentSizeBytes() != model.tableSize() ||
      table.maxSizeBytes() != model.maxTableSize()) {
    return Format("{} entries of {} bytes (at most {}) instead of {} entries of {} bytes (at most {})",
                  table.entryCount(), table.currentSizeBytes(), table.maxSizeBytes(), model.entries().size(),
                  model.tableSize(), model.maxTableSize());
  }
  for (std::size_t idx = 0; idx < model.entries().size(); ++idx) {
    const HpackDynamicTable::Entry& entry = table[static_cast<uint32_t>(idx)];
    const auto& [name, value] = model.entries()[idx];
    if (entry.name() != name || entry.value() != value) {
      return Format("entry {} is '{}: {}' instead of '{}: {}'", idx, entry.name(), entry.value(), name, value);
    }
  }
  return {};
}

}  // namespace aeronet::http2
