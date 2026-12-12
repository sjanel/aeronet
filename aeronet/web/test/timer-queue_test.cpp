#include "../src/timer-queue.hpp"

#include <gtest/gtest.h>
#include <quickjs.h>

#include <cstddef>
#include <cstdint>
#include <limits>

#include "../src/js-engine.hpp"
#include "../src/memory-budget.hpp"

namespace aeronet::internal {

struct TimerQueueTestAccess {
  static void SetNextId(TimerQueue& queue, int32_t id) { queue._nextId = id; }
};

namespace {

constexpr std::size_t kUnlimited = std::numeric_limits<std::size_t>::max();
constexpr int32_t kLastId = std::numeric_limits<int32_t>::max();

TEST(TimerQueueTest, WrapDropsPreviouslyClearedSlotsBeforeReusingIds) {
  JsEngine engine({kUnlimited, kUnlimited});
  JSContext* pCtx = engine.context();
  MemoryBudget memory(kUnlimited);
  TimerQueue queue(pCtx, memory, 100, 1);
  ASSERT_EQ(queue.add(JS_NewInt32(pCtx, 1), {}, 30, false), 1);
  ASSERT_EQ(queue.add(JS_NewInt32(pCtx, 2), {}, 1, false), 2);
  ASSERT_EQ(queue.add(JS_NewInt32(pCtx, 3), {}, 40, false), 3);
  queue.clear(2);

  TimerQueueTestAccess::SetNextId(queue, kLastId);
  ASSERT_EQ(queue.add(JS_NewInt32(pCtx, 4), {}, 50, false), kLastId);
  ASSERT_EQ(queue.add(JS_NewInt32(pCtx, 5), {}, 20, false), 2);

  EXPECT_EQ(queue.nextDue(), 20);
  TimerTask task(pCtx);
  ASSERT_TRUE(queue.takeNext(task));
  int32_t value = 0;
  ASSERT_EQ(JS_ToInt32(pCtx, &value, task.callback), 0);
  EXPECT_EQ(value, 5);
  EXPECT_EQ(queue.nextDue(), 30);
}

TEST(TimerQueueTest, ClearingAnOldTimerAfterWrapCannotLeaveAStaleSlot) {
  JsEngine engine({kUnlimited, kUnlimited});
  JSContext* pCtx = engine.context();
  MemoryBudget memory(kUnlimited);
  TimerQueue queue(pCtx, memory, 100, 1);
  ASSERT_EQ(queue.add(JS_NewInt32(pCtx, 1), {}, 30, false), 1);
  ASSERT_EQ(queue.add(JS_NewInt32(pCtx, 2), {}, 1, false), 2);

  TimerQueueTestAccess::SetNextId(queue, kLastId);
  ASSERT_EQ(queue.add(JS_NewInt32(pCtx, 3), {}, 50, false), kLastId);
  queue.clear(2);
  ASSERT_EQ(queue.add(JS_NewInt32(pCtx, 4), {}, 20, false), 2);

  EXPECT_EQ(queue.nextDue(), 20);
  TimerTask task(pCtx);
  ASSERT_TRUE(queue.takeNext(task));
  int32_t value = 0;
  ASSERT_EQ(JS_ToInt32(pCtx, &value, task.callback), 0);
  EXPECT_EQ(value, 4);
  EXPECT_EQ(queue.nextDue(), 30);
}

}  // namespace
}  // namespace aeronet::internal
