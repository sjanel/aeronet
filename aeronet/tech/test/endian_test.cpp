#include "aeronet/endian.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace aeronet {

namespace {

// Bytes with their high bit set, to catch a sign extension of char. Their values are read from kBytes + 1, an
// unaligned address.
constexpr unsigned char kBytes[]{0x00, 0xF1, 0x82, 0xE3, 0x94, 0xD5, 0xA6, 0xC7, 0xB8};

constexpr unsigned char kGuard = 0x5A;

// Calls write(pDest) at an unaligned address of a buffer of guard bytes, and checks it stored the 'size' bytes of
// kBytes + 1 there, and nothing around them.
void ExpectStoresBytes(std::size_t size, auto write) {
  std::array<unsigned char, sizeof(uint64_t) + 2> buf;
  buf.fill(kGuard);
  write(buf.data() + 1);
  EXPECT_EQ(std::memcmp(buf.data() + 1, kBytes + 1, size), 0);
  EXPECT_EQ(buf[0], kGuard);
  EXPECT_EQ(buf[1 + size], kGuard);
}

// Whether WriteBE and AppendLE store the bytes of kBytes + 1, in a constant expression or at runtime.
constexpr bool WritesBytes() {
  std::array<std::byte, sizeof(uint64_t)> big{};
  std::array<std::byte, sizeof(uint64_t)> little{};
  WriteBE(uint64_t{0xF182E394D5A6C7B8ULL}, big.data());
  AppendLE(uint64_t{0xB8C7A6D594E382F1ULL}, little.data());
  for (std::size_t idx = 0; idx < sizeof(uint64_t); ++idx) {
    if (big[idx] != std::byte{kBytes[1 + idx]} || little[idx] != std::byte{kBytes[1 + idx]}) {
      return false;
    }
  }
  return true;
}

template <class T>
concept Readable = requires(const unsigned char* pSrc) { ReadBE<T>(pSrc); };

template <class T>
concept Writable = requires(T value, unsigned char* pDest) { AppendLE(value, pDest); };

}  // namespace

TEST(EndianTest, OnlyStandardUnsignedIntegers) {
  static_assert(Readable<uint8_t> && Readable<uint16_t> && Readable<uint32_t> && Readable<uint64_t> &&
                Readable<std::size_t>);
  static_assert(Writable<uint8_t> && Writable<uint64_t> && Writable<std::size_t>);
  // A byte other than 0 and 1 is not a bool, and char is unsigned on some platforms only.
  static_assert(!Readable<bool> && !Readable<char> && !Readable<char8_t> && !Readable<char16_t> &&
                !Readable<char32_t> && !Readable<wchar_t> && !Readable<int>);
  static_assert(!Writable<bool> && !Writable<char> && !Writable<char8_t> && !Writable<char32_t> && !Writable<int>);
}

TEST(EndianTest, ReadAtUnalignedAddress) {
  const unsigned char* pSrc = kBytes + 1;
  EXPECT_EQ(ReadBE<uint16_t>(pSrc), 0xF182U);
  EXPECT_EQ(ReadLE<uint16_t>(pSrc), 0x82F1U);
  EXPECT_EQ(ReadBE<uint32_t>(pSrc), 0xF182E394U);
  EXPECT_EQ(ReadLE<uint32_t>(pSrc), 0x94E382F1U);
  EXPECT_EQ(ReadBE<uint64_t>(pSrc), 0xF182E394D5A6C7B8ULL);
  EXPECT_EQ(ReadLE<uint64_t>(pSrc), 0xB8C7A6D594E382F1ULL);
}

TEST(EndianTest, ReadFromCharAndStdBytePointers) {
  const auto* pChars = reinterpret_cast<const char*>(kBytes + 1);
  const auto* pStdBytes = reinterpret_cast<const std::byte*>(kBytes + 1);
  EXPECT_EQ(ReadBE<uint32_t>(pChars), 0xF182E394U);
  EXPECT_EQ(ReadLE<uint64_t>(pChars), 0xB8C7A6D594E382F1ULL);
  EXPECT_EQ(ReadBE<uint16_t>(pStdBytes), 0xF182U);
  EXPECT_EQ(ReadLE<uint32_t>(pStdBytes), 0x94E382F1U);
}

TEST(EndianTest, WriteStoresExactlyTheBytesOfTheValue) {
  ExpectStoresBytes(2, [](unsigned char* pDest) { WriteBE(uint16_t{0xF182U}, pDest); });
  ExpectStoresBytes(2, [](unsigned char* pDest) { WriteLE(uint16_t{0x82F1U}, pDest); });
  ExpectStoresBytes(4, [](unsigned char* pDest) { WriteBE(uint32_t{0xF182E394U}, pDest); });
  ExpectStoresBytes(4, [](unsigned char* pDest) { WriteLE(uint32_t{0x94E382F1U}, pDest); });
  ExpectStoresBytes(8, [](unsigned char* pDest) { WriteBE(uint64_t{0xF182E394D5A6C7B8ULL}, pDest); });
  ExpectStoresBytes(8, [](unsigned char* pDest) { WriteLE(uint64_t{0xB8C7A6D594E382F1ULL}, pDest); });
}

TEST(EndianTest, AppendReturnsTheEndOfTheWrittenBytes) {
  std::array<char, 1 + sizeof(uint16_t) + sizeof(uint32_t) + sizeof(uint64_t)> buf{};
  char* pData = AppendBE(uint16_t{0xF182U}, buf.data() + 1);
  pData = AppendLE(uint32_t{0x94E382F1U}, pData);
  pData = AppendBE(uint64_t{0xF182E394D5A6C7B8ULL}, pData);
  EXPECT_EQ(pData, buf.data() + buf.size());
  EXPECT_EQ(ReadBE<uint16_t>(buf.data() + 1), 0xF182U);
  EXPECT_EQ(ReadBE<uint32_t>(buf.data() + 3), 0xF182E394U);
  EXPECT_EQ(ReadLE<uint64_t>(buf.data() + 7), 0xB8C7A6D594E382F1ULL);
}

TEST(EndianTest, SameBytesInConstantExpressionsAndAtRuntime) {
  static_assert(ReadBE<uint32_t>(kBytes + 1) == 0xF182E394U);
  static_assert(ReadLE<uint16_t>(kBytes + 1) == 0x82F1U);
  static_assert(ReadBE<uint64_t>(kBytes + 1) == 0xF182E394D5A6C7B8ULL);
  static_assert(WritesBytes());
  EXPECT_TRUE(WritesBytes());
}

}  // namespace aeronet
