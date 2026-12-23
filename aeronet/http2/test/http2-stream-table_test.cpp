#include "aeronet/http2-stream-table.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <random>

#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::http2 {

namespace {

constexpr uint32_t kSendWindow = 1000;
constexpr uint32_t kRecvWindow = 2000;

vector<uint32_t> SortedIds(Http2StreamTable& table) {
  vector<uint32_t> ids;
  table.forEach([&ids](const Http2Stream& stream) { ids.push_back(stream.id()); });
  std::ranges::sort(ids);
  return ids;
}

// Checks that the table holds exactly the streams 'ids' (sorted).
void ExpectStreams(Http2StreamTable& table, const vector<uint32_t>& ids) {
  // Neither the connection itself nor the id of the free slots is a stream.
  EXPECT_EQ(table.find(0), nullptr);
  EXPECT_EQ(table.find(Http2Stream::kNoStreamId), nullptr);
  EXPECT_EQ(table.size(), ids.size());
  EXPECT_EQ(SortedIds(table), ids);
  for (const uint32_t streamId : ids) {
    const Http2Stream* pStream = table.find(streamId);
    ASSERT_NE(pStream, nullptr) << streamId;
    EXPECT_EQ(pStream->id(), streamId);
  }
}

}  // namespace

TEST(Http2StreamTableTest, Empty) {
  Http2StreamTable table;
  EXPECT_EQ(table.size(), 0U);
  EXPECT_EQ(table.find(0), nullptr);
  EXPECT_EQ(table.find(1), nullptr);
  ExpectStreams(table, {});
}

TEST(Http2StreamTableTest, OpenFindErase) {
  Http2StreamTable table;
  Http2Stream& stream = table.open(1, kSendWindow, kRecvWindow);
  EXPECT_EQ(stream.id(), 1U);
  EXPECT_EQ(stream.sendWindow(), static_cast<int32_t>(kSendWindow));
  EXPECT_EQ(stream.recvWindow(), static_cast<int32_t>(kRecvWindow));
  EXPECT_EQ(stream.state(), StreamState::Idle);
  EXPECT_EQ(table.find(1), &stream);

  // No stream has these ids: the connection itself, a stream of the same slot, and one of the other endpoint.
  EXPECT_EQ(table.find(0), nullptr);
  EXPECT_EQ(table.find(17), nullptr);
  EXPECT_EQ(table.find(2), nullptr);

  table.erase(stream);
  EXPECT_EQ(table.find(1), nullptr);
  ExpectStreams(table, {});
}

// The streams of a client are most of the time in distinct slots, whatever their number.
TEST(Http2StreamTableTest, ConsecutiveStreams) {
  Http2StreamTable table;
  vector<uint32_t> ids;
  for (uint32_t streamId = 1; streamId < 2000; streamId += 2) {
    table.open(streamId, kSendWindow, kRecvWindow);
    ids.push_back(streamId);
  }
  ExpectStreams(table, ids);

  // They are closed out of order.
  for (uint32_t streamId = 1999; streamId > 1000; streamId -= 4) {
    table.erase(*table.find(streamId));
    ids.erase(std::ranges::find(ids, streamId));
  }
  ExpectStreams(table, ids);
}

// A stream that lives for long, while the next ones are opened then closed: their ids go through all the slots, the one
// of this stream included.
TEST(Http2StreamTableTest, LongLivedStream) {
  static constexpr uint32_t kNbOpenStreams = 5;
  Http2StreamTable table;
  table.open(1, kSendWindow, kRecvWindow);
  for (uint32_t streamId = 3; streamId < 1000; streamId += 2) {
    table.open(streamId, streamId, streamId);
    if (streamId > 2U * kNbOpenStreams) {
      table.erase(*table.find(streamId - (2U * (kNbOpenStreams - 1U))));
      EXPECT_EQ(table.size(), kNbOpenStreams);
    }
    ASSERT_NE(table.find(1), nullptr);
    EXPECT_EQ(table.find(1)->sendWindow(), static_cast<int32_t>(kSendWindow));
    ASSERT_NE(table.find(streamId), nullptr);
    EXPECT_EQ(table.find(streamId)->sendWindow(), static_cast<int32_t>(streamId));
  }
  ExpectStreams(table, {1, 993, 995, 997, 999});
}

// A peer may skip ids: those of all its streams are in the same slot, whatever the number of slots.
TEST(Http2StreamTableTest, CollidingStreams) {
  static constexpr uint32_t kStep = 1U << 20U;
  Http2StreamTable table;
  vector<uint32_t> ids;
  for (uint32_t streamId = 1; streamId < 200U * kStep; streamId += kStep) {
    table.open(streamId, streamId, kRecvWindow);
    ids.push_back(streamId);
  }
  ExpectStreams(table, ids);

  // The first one leaves the slot to a next one.
  table.erase(*table.find(1));
  ids.erase(ids.begin());
  EXPECT_EQ(table.find(1), nullptr);
  ids.push_back(1U + (200U * kStep));
  table.open(ids.back(), kSendWindow, kRecvWindow);
  ExpectStreams(table, ids);

  for (const uint32_t streamId : ids) {
    Http2Stream* pStream = table.find(streamId);
    ASSERT_NE(pStream, nullptr);
    table.erase(*pStream);
    EXPECT_EQ(table.find(streamId), nullptr);
  }
  ExpectStreams(table, {});
}

// Erasing streams, in a slot or not, does not move the other ones.
TEST(Http2StreamTableTest, ErasureKeepsTheOtherStreamsInPlace) {
  static constexpr uint32_t kStep = 1U << 20U;
  Http2StreamTable table;
  for (const uint32_t streamId : {1U, 3U, 5U, 1U + kStep, 3U + kStep, 5U + kStep}) {
    table.open(streamId, kSendWindow, kRecvWindow);
  }
  const Http2Stream* pInSlot = table.find(3);
  const Http2Stream* pOther = table.find(3U + kStep);
  for (const uint32_t streamId : {1U, 5U, 1U + kStep, 5U + kStep}) {
    table.erase(*table.find(streamId));
  }
  EXPECT_EQ(table.find(3), pInSlot);
  EXPECT_EQ(table.find(3U + kStep), pOther);
  ExpectStreams(table, {3, 3U + kStep});
}

// Same content as a sorted array, for random operations on increasing ids, some of them skipped.
TEST(Http2StreamTableTest, SameAsReference) {
  std::mt19937 gen(42);  // NOLINT(bugprone-random-generator-seed) - reproducible
  for (const uint32_t maxStreams : {1U, 10U, 300U}) {
    for (const uint32_t maxSkipped : {0U, 3U, 5000U}) {
      Http2StreamTable table;
      vector<uint32_t> ids;
      uint32_t nextId = 1;
      for (uint32_t step = 0; step < 3000; ++step) {
        const bool open = ids.empty() || (ids.size() < maxStreams && gen() % 2U == 0);
        if (open) {
          nextId += 2U * (maxSkipped == 0 ? 1U : 1U + static_cast<uint32_t>(gen() % maxSkipped));
          EXPECT_EQ(table.open(nextId, nextId, kRecvWindow).id(), nextId);
          ids.push_back(nextId);
        } else {
          const auto pos = static_cast<uint32_t>(gen() % ids.size());
          Http2Stream* pStream = table.find(ids[pos]);
          ASSERT_NE(pStream, nullptr);
          EXPECT_EQ(pStream->sendWindow(), static_cast<int32_t>(ids[pos]));
          table.erase(*pStream);
          EXPECT_EQ(table.find(ids[pos]), nullptr);
          ids.erase(ids.begin() + pos);
        }
        ASSERT_EQ(table.size(), ids.size());
      }
      ExpectStreams(table, ids);
    }
  }
}

}  // namespace aeronet::http2
