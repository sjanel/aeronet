#include "aeronet/sv-buffer.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <new>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "aeronet/raw-chars.hpp"
#include "aeronet/sys-test-support.hpp"

namespace aeronet {

// Same footprint as the RawChars32 it wraps.
static_assert(sizeof(StringViewBuffer) == sizeof(RawChars32));
static_assert(std::is_nothrow_move_constructible_v<StringViewBuffer>);
static_assert(std::is_nothrow_move_assignable_v<StringViewBuffer>);

// The span of views taken by Transport::write() is built from the buffer without any manual conversion.
static_assert(std::ranges::contiguous_range<StringViewBuffer>);
static_assert(std::ranges::sized_range<StringViewBuffer>);
static_assert(std::is_convertible_v<StringViewBuffer&, std::span<const std::string_view>>);
static_assert(std::is_convertible_v<const StringViewBuffer&, std::span<const std::string_view>>);

namespace {

constexpr std::size_t kTextSize = 4096;

const std::string& Text() {
  static const std::string kText = [] {
    std::string text(kTextSize, 'a');
    for (std::size_t pos = 0; pos < kTextSize; ++pos) {
      text[pos] = static_cast<char>('a' + (pos % 26));
    }
    return text;
  }();
  return kText;
}

// The view number 'pos' of the tests: refers to the storage of Text() (nothing is copied by the buffer), with a length
// of 0 to 49 chars (an empty view each 50 views).
std::string_view ViewAt(std::size_t pos) { return std::string_view(Text()).substr((pos * 7U) % 4000U, pos % 50U); }

// Checks that 'buf' holds the views ViewAt(0) .. ViewAt(nbViews - 1), pointing to the same chars.
void ExpectViews(const StringViewBuffer& buf, std::size_t nbViews) {
  ASSERT_EQ(buf.size(), nbViews);
  for (std::size_t pos = 0; pos < nbViews; ++pos) {
    const std::string_view expected = ViewAt(pos);
    const std::string_view actual = buf.data()[pos];
    if (actual.data() != expected.data() || actual.size() != expected.size()) {
      FAIL() << "view " << pos << " differs";
    }
  }
}

void FillWithViews(StringViewBuffer& buf, std::size_t nbViews) {
  for (std::size_t pos = 0; pos < nbViews; ++pos) {
    buf.push_back(ViewAt(pos));
  }
}

}  // namespace

TEST(StringViewBufferTest, DefaultConstructed) {
  StringViewBuffer buf;
  EXPECT_TRUE(buf.empty());
  EXPECT_EQ(buf.size(), 0U);
  EXPECT_EQ(buf.capacity(), 0U);
  EXPECT_EQ(buf.data(), nullptr);
  EXPECT_EQ(buf.begin(), buf.end());

  const StringViewBuffer& cbuf = buf;
  EXPECT_EQ(cbuf.data(), nullptr);
  EXPECT_EQ(cbuf.begin(), cbuf.end());
  EXPECT_TRUE(std::span<const std::string_view>(cbuf).empty());
}

TEST(StringViewBufferTest, PushBackAndEmplaceBack) {
  const std::string text = "abcdefgh";
  StringViewBuffer buf;

  buf.push_back(std::string_view(text).substr(0, 3));
  EXPECT_FALSE(buf.empty());
  EXPECT_EQ(buf.size(), 1U);
  EXPECT_GE(buf.capacity(), 1U);

  buf.emplace_back(text.data() + 3, 2);
  buf.push_back(std::string_view());
  buf.emplace_back(nullptr, 0);
  buf.push_back(std::string_view(text).substr(5));

  ASSERT_EQ(buf.size(), 5U);
  // The views are stored as they are: the chars are not copied.
  EXPECT_EQ(buf.data()[0], "abc");
  EXPECT_EQ(buf.data()[0].data(), text.data());
  EXPECT_EQ(buf.data()[1], "de");
  EXPECT_EQ(buf.data()[1].data(), text.data() + 3);
  EXPECT_TRUE(buf.data()[2].empty());
  EXPECT_TRUE(buf.data()[3].empty());
  EXPECT_EQ(buf.data()[4], "fgh");
  EXPECT_EQ(buf.data()[4].data(), text.data() + 5);

  EXPECT_EQ(buf.begin(), buf.data());
  EXPECT_EQ(buf.end(), buf.data() + 5);
  EXPECT_EQ(std::distance(buf.begin(), buf.end()), 5);

  const StringViewBuffer& cbuf = buf;
  EXPECT_EQ(cbuf.data(), buf.data());
  EXPECT_EQ(cbuf.begin(), buf.begin());
  EXPECT_EQ(cbuf.end(), buf.end());
  EXPECT_EQ(cbuf.size(), 5U);
  EXPECT_EQ(cbuf.capacity(), buf.capacity());
}

TEST(StringViewBufferTest, GrowthKeepsTheViews) {
  static constexpr std::size_t kNbViews = 1000;

  StringViewBuffer buf;
  uint32_t previousCapacity = 0;
  uint32_t nbCapacityChanges = 0;
  for (std::size_t pos = 0; pos < kNbViews; ++pos) {
    buf.push_back(ViewAt(pos));
    ASSERT_EQ(buf.size(), pos + 1U);
    ASSERT_GE(buf.capacity(), buf.size());
    if (buf.capacity() != previousCapacity) {
      previousCapacity = buf.capacity();
      ++nbCapacityChanges;
    }
  }
  ExpectViews(buf, kNbViews);
  EXPECT_EQ(buf.end(), buf.data() + kNbViews);
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(buf.data()) % alignof(std::string_view), 0U);

#ifndef AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS
  // Exponential growth: a logarithmic number of reallocations (the additional memory checks grow one view at a time).
  EXPECT_LE(nbCapacityChanges, 12U);
#else
  EXPECT_GE(nbCapacityChanges, 1U);
#endif
}

TEST(StringViewBufferTest, LargeNumberOfViews) {
  // 3.2 MB of views.
  static constexpr std::size_t kNbViews = 200'000;

  StringViewBuffer buf;
#ifdef AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS
  buf.ensureAvailableCapacityExponential(kNbViews);
#endif
  FillWithViews(buf, kNbViews);
  ExpectViews(buf, kNbViews);

  // Reused after a clear, with a smaller then a larger number of views than the capacity.
  const uint32_t capacity = buf.capacity();
  buf.clear();
  FillWithViews(buf, 10);
  ExpectViews(buf, 10);
  EXPECT_EQ(buf.capacity(), capacity);
  buf.clear();
  FillWithViews(buf, kNbViews + 1);
  ExpectViews(buf, kNbViews + 1);
  EXPECT_GE(buf.capacity(), capacity);
}

TEST(StringViewBufferTest, EnsureAvailableCapacityKeepsTheViews) {
  StringViewBuffer buf;
  buf.ensureAvailableCapacityExponential(0);
  EXPECT_EQ(buf.data(), nullptr);
  EXPECT_EQ(buf.capacity(), 0U);

  buf.ensureAvailableCapacityExponential(10);
  EXPECT_GE(buf.capacity(), 10U);
  EXPECT_TRUE(buf.empty());
  ASSERT_NE(buf.data(), nullptr);

  // Nothing moves while the views fit in the capacity.
  const std::string_view* pData = buf.data();
  const uint32_t capacity = buf.capacity();
  FillWithViews(buf, 6);
  buf.ensureAvailableCapacityExponential(capacity - 6U);
  EXPECT_EQ(buf.data(), pData);
  EXPECT_EQ(buf.capacity(), capacity);
  ExpectViews(buf, 6);

  // The room is counted after the current views.
  buf.ensureAvailableCapacityExponential(capacity - 5U);
  EXPECT_GT(buf.capacity(), capacity);
  ExpectViews(buf, 6);
}

TEST(StringViewBufferTest, CapacityBeyondTheMaximumThrows) {
  StringViewBuffer buf;
  buf.push_back("abc");
  const uint32_t capacity = buf.capacity();

  // The capacity is held in bytes in 32 bits: 2^28 views of 16 bytes do not fit.
  EXPECT_THROW(buf.ensureAvailableCapacityExponential(1U << 28U), std::overflow_error);
  EXPECT_THROW(buf.ensureAvailableCapacityExponential(std::numeric_limits<uint32_t>::max()), std::overflow_error);

  EXPECT_EQ(buf.capacity(), capacity);
  ASSERT_EQ(buf.size(), 1U);
  EXPECT_EQ(buf.data()[0], "abc");
}

TEST(StringViewBufferTest, ClearKeepsTheCapacity) {
  StringViewBuffer empty;
  empty.clear();
  EXPECT_TRUE(empty.empty());
  EXPECT_EQ(empty.data(), nullptr);

  StringViewBuffer buf;
  FillWithViews(buf, 40);
  const std::string_view* pData = buf.data();
  const uint32_t capacity = buf.capacity();

  buf.clear();
  EXPECT_TRUE(buf.empty());
  EXPECT_EQ(buf.size(), 0U);
  EXPECT_EQ(buf.capacity(), capacity);
  EXPECT_EQ(buf.data(), pData);
  EXPECT_EQ(buf.begin(), buf.end());

  // The storage is reused.
  buf.push_back(ViewAt(1));
  EXPECT_EQ(buf.data(), pData);
  ASSERT_EQ(buf.size(), 1U);
  EXPECT_EQ(buf.data()[0].data(), ViewAt(1).data());
  EXPECT_EQ(buf.data()[0].size(), ViewAt(1).size());
}

TEST(StringViewBufferTest, ScratchReusedWithVaryingNumbersOfViews) {
  StringViewBuffer buf;
  uint32_t capacity = 0;
  for (std::size_t round = 0; round < 200; ++round) {
    const std::size_t nbViews = 2U + ((round * 37U) % 63U);
    buf.clear();
    FillWithViews(buf, nbViews);
    ExpectViews(buf, nbViews);
    // Never shrunk by its use.
    EXPECT_GE(buf.capacity(), capacity);
    capacity = buf.capacity();
  }
}

TEST(StringViewBufferTest, SetEndAfterWritingThroughData) {
  StringViewBuffer buf;
  buf.ensureAvailableCapacityExponential(8);
  const uint32_t capacity = buf.capacity();
  ASSERT_GE(capacity, 8U);

  // The way of the HTTP/2 fragments: views written in the capacity, then the end set once.
  std::string_view* pSv = buf.data();
  for (std::size_t pos = 0; pos < 5; ++pos) {
    *pSv++ = ViewAt(pos);
  }
  buf.setEnd(pSv);
  EXPECT_EQ(buf.end(), pSv);
  EXPECT_EQ(buf.capacity(), capacity);
  ExpectViews(buf, 5);

  // The next views are appended after the ones written.
  buf.push_back(ViewAt(5));
  ExpectViews(buf, 6);
  EXPECT_EQ(buf.capacity(), capacity);

  // The end can go back to drop views, to the start to empty the buffer.
  buf.setEnd(buf.data() + 2);
  ExpectViews(buf, 2);
  buf.setEnd(buf.data());
  EXPECT_TRUE(buf.empty());
  EXPECT_EQ(buf.begin(), buf.end());

  // Up to the capacity, then beyond it by growing.
  pSv = buf.data();
  for (std::size_t pos = 0; pos < capacity; ++pos) {
    *pSv++ = ViewAt(pos);
  }
  buf.setEnd(pSv);
  ASSERT_EQ(buf.size(), buf.capacity());
  ExpectViews(buf, capacity);
  buf.push_back(ViewAt(capacity));
  EXPECT_GT(buf.capacity(), capacity);
  ExpectViews(buf, capacity + 1U);

  StringViewBuffer empty;
  empty.setEnd(empty.data());
  EXPECT_TRUE(empty.empty());
}

TEST(StringViewBufferTest, RangeForAndSpanConversion) {
  StringViewBuffer buf;
  FillWithViews(buf, 5);

  std::size_t pos = 0;
  for (const std::string_view view : buf) {
    EXPECT_EQ(view.data(), ViewAt(pos).data());
    EXPECT_EQ(view.size(), ViewAt(pos).size());
    ++pos;
  }
  EXPECT_EQ(pos, 5U);

  const StringViewBuffer& cbuf = buf;
  pos = 0;
  for (const std::string_view view : cbuf) {
    EXPECT_EQ(view.data(), ViewAt(pos).data());
    ++pos;
  }
  EXPECT_EQ(pos, 5U);

  const std::span<const std::string_view> constSpan = cbuf;
  EXPECT_EQ(constSpan.size(), 5U);
  EXPECT_EQ(constSpan.data(), cbuf.data());

  const std::span<const std::string_view> span = buf;
  EXPECT_EQ(span.size(), 5U);
  EXPECT_EQ(span.data(), buf.data());

  // The views can be modified through the iterators.
  for (std::string_view& view : buf) {
    view.remove_suffix(view.size());
  }
  for (const std::string_view view : cbuf) {
    EXPECT_TRUE(view.empty());
  }
  EXPECT_EQ(cbuf.size(), 5U);
}

TEST(StringViewBufferTest, ShrinkToFitOfAnEmptyBuffer) {
  StringViewBuffer buf;
  buf.shrink_to_fit();
  EXPECT_EQ(buf.capacity(), 0U);
  EXPECT_EQ(buf.data(), nullptr);
}

TEST(StringViewBufferTest, ShrinkToFitKeepsSmallBuffers) {
  // Up to 1 KiB (64 views), a buffer is kept whatever its use.
  StringViewBuffer buf;
  buf.ensureAvailableCapacityExponential(64);
  buf.shrink_to_fit();
  EXPECT_EQ(buf.capacity(), 64U);

  FillWithViews(buf, 1);
  buf.shrink_to_fit();
  EXPECT_EQ(buf.capacity(), 64U);
  ExpectViews(buf, 1);
}

TEST(StringViewBufferTest, ShrinkToFitHalvesAMostlyUnusedBuffer) {
  StringViewBuffer buf;
  buf.ensureAvailableCapacityExponential(128);
  FillWithViews(buf, 31);

  // Less than a quarter used: halved, the views are kept.
  buf.shrink_to_fit();
  EXPECT_EQ(buf.capacity(), 64U);
  ExpectViews(buf, 31);

  // 1 KiB is the lower bound.
  buf.shrink_to_fit();
  EXPECT_EQ(buf.capacity(), 64U);
  ExpectViews(buf, 31);

  // A quarter used is kept.
  StringViewBuffer quarter;
  quarter.ensureAvailableCapacityExponential(128);
  FillWithViews(quarter, 32);
  quarter.shrink_to_fit();
  EXPECT_EQ(quarter.capacity(), 128U);
  ExpectViews(quarter, 32);

  // An unused large buffer is halved at each call, down to 1 KiB.
  StringViewBuffer large;
  large.ensureAvailableCapacityExponential(1024);
  for (const uint32_t expectedCapacity : {512U, 256U, 128U, 64U, 64U}) {
    large.shrink_to_fit();
    EXPECT_EQ(large.capacity(), expectedCapacity);
  }
}

TEST(StringViewBufferTest, ShrinkToFitSurvivesAnAllocationFailure) {
  if (!AERONET_WANT_MALLOC_OVERRIDES) {
    GTEST_SKIP() << "malloc overrides disabled on this toolchain; skipping";
  }
  StringViewBuffer buf;
  buf.ensureAvailableCapacityExponential(128);
  FillWithViews(buf, 3);

#ifdef AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS
  test::FailNextMalloc();
#else
  test::FailNextRealloc();
#endif
  EXPECT_NO_THROW(buf.shrink_to_fit());
  EXPECT_EQ(buf.capacity(), 128U);
  ExpectViews(buf, 3);

  buf.shrink_to_fit();
  EXPECT_EQ(buf.capacity(), 64U);
  ExpectViews(buf, 3);
}

TEST(StringViewBufferTest, AllocationFailuresLeaveTheBufferUsable) {
  if (!AERONET_WANT_MALLOC_OVERRIDES) {
    GTEST_SKIP() << "malloc overrides disabled on this toolchain; skipping";
  }
  // The first block.
  StringViewBuffer buf;
  test::FailNextMalloc();
  EXPECT_THROW(buf.push_back(ViewAt(0)), std::bad_alloc);
  EXPECT_TRUE(buf.empty());
  EXPECT_EQ(buf.capacity(), 0U);
  EXPECT_EQ(buf.data(), nullptr);

  buf.push_back(ViewAt(0));
  ExpectViews(buf, 1);

  // A block of more than 1 KiB is grown with a realloc (always into a new block with the additional memory checks).
  buf.ensureAvailableCapacityExponential(99);
  while (buf.size() < 100) {
    buf.push_back(ViewAt(buf.size()));
  }
  ASSERT_EQ(buf.capacity(), 100U);

#ifdef AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS
  test::FailNextMalloc();
#else
  test::FailNextRealloc();
#endif
  EXPECT_THROW(buf.push_back(ViewAt(100)), std::bad_alloc);
  EXPECT_EQ(buf.capacity(), 100U);
  ExpectViews(buf, 100);

  buf.push_back(ViewAt(100));
  EXPECT_GT(buf.capacity(), 100U);
  ExpectViews(buf, 101);

  // A reservation.
  StringViewBuffer other;
  test::FailNextMalloc();
  EXPECT_THROW(other.ensureAvailableCapacityExponential(10), std::bad_alloc);
  EXPECT_EQ(other.capacity(), 0U);
  EXPECT_EQ(other.data(), nullptr);
  other.ensureAvailableCapacityExponential(10);
  EXPECT_EQ(other.capacity(), 10U);
}

TEST(StringViewBufferTest, CopyAndMove) {
  StringViewBuffer buf;
  FillWithViews(buf, 20);

  // A copy has its own storage, its views refer to the same chars.
  StringViewBuffer copy(buf);
  EXPECT_NE(copy.data(), buf.data());
  ExpectViews(copy, 20);
  ExpectViews(buf, 20);

  StringViewBuffer assigned;
  assigned.push_back(ViewAt(99));
  assigned = buf;
  EXPECT_NE(assigned.data(), buf.data());
  ExpectViews(assigned, 20);
  ExpectViews(buf, 20);

  // A move takes over the storage, and leaves the source empty.
  const std::string_view* pData = buf.data();
  StringViewBuffer moved(std::move(buf));
  EXPECT_EQ(moved.data(), pData);
  ExpectViews(moved, 20);
  EXPECT_TRUE(buf.empty());        // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(buf.capacity(), 0U);   // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(buf.data(), nullptr);  // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

  StringViewBuffer moveAssigned;
  moveAssigned.push_back(ViewAt(98));
  moveAssigned = std::move(moved);
  EXPECT_EQ(moveAssigned.data(), pData);
  ExpectViews(moveAssigned, 20);
  EXPECT_TRUE(moved.empty());  // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

  // The moved-from buffers can be used again.
  buf.push_back(ViewAt(0));
  ExpectViews(buf, 1);

  const std::string_view* pCopyData = copy.data();
  std::swap(moveAssigned, copy);
  EXPECT_EQ(moveAssigned.data(), pCopyData);
  EXPECT_EQ(copy.data(), pData);
  ExpectViews(moveAssigned, 20);
  ExpectViews(copy, 20);
}

}  // namespace aeronet
