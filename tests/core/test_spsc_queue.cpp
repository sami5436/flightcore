#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>

#include "fc/core/cache_line.hpp"
#include "fc/core/spsc_queue.hpp"

namespace {

using fc::core::SpscQueue;

// Capacity must be a power of two, so the slot index is a cheap bit mask.
template <std::size_t N>
concept ValidCapacity = requires { typename SpscQueue<int, N>; };
static_assert(ValidCapacity<1>);
static_assert(ValidCapacity<64>);
static_assert(!ValidCapacity<0>);
static_assert(!ValidCapacity<3>);
static_assert(!ValidCapacity<100>);

static_assert(!std::is_copy_constructible_v<SpscQueue<int, 4>>);
static_assert(!std::is_move_constructible_v<SpscQueue<int, 4>>);
static_assert(alignof(SpscQueue<int, 4>) == fc::core::kCacheLineSize);

TEST(SpscQueue, StartsEmpty) {
  SpscQueue<int, 4> queue;
  int out = -1;
  EXPECT_TRUE(queue.empty());
  EXPECT_EQ(queue.size(), 0U);
  EXPECT_FALSE(queue.try_pop(out));
  EXPECT_EQ(out, -1);  // Untouched on failure.
  EXPECT_EQ((SpscQueue<int, 4>::capacity()), 4U);
}

TEST(SpscQueue, PopsInFifoOrder) {
  SpscQueue<int, 4> queue;
  ASSERT_TRUE(queue.try_push(1));
  ASSERT_TRUE(queue.try_push(2));
  ASSERT_TRUE(queue.try_push(3));
  EXPECT_EQ(queue.size(), 3U);

  int out = 0;
  ASSERT_TRUE(queue.try_pop(out));
  EXPECT_EQ(out, 1);
  ASSERT_TRUE(queue.try_pop(out));
  EXPECT_EQ(out, 2);
  ASSERT_TRUE(queue.try_pop(out));
  EXPECT_EQ(out, 3);
  EXPECT_TRUE(queue.empty());
}

TEST(SpscQueue, RejectsPushWhenFull) {
  SpscQueue<int, 2> queue;
  ASSERT_TRUE(queue.try_push(1));
  ASSERT_TRUE(queue.try_push(2));
  EXPECT_FALSE(queue.try_push(3));
  EXPECT_EQ(queue.size(), 2U);

  int out = 0;
  ASSERT_TRUE(queue.try_pop(out));
  EXPECT_TRUE(queue.try_push(3));  // One slot freed, one push fits again.
}

TEST(SpscQueue, CapacityOneWorks) {
  SpscQueue<int, 1> queue;
  int out = 0;
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(queue.try_push(i));
    ASSERT_FALSE(queue.try_push(i));
    ASSERT_TRUE(queue.try_pop(out));
    ASSERT_EQ(out, i);
  }
}

TEST(SpscQueue, WrapsAroundManyTimes) {
  SpscQueue<int, 4> queue;
  int out = 0;
  for (int i = 0; i < 1000; ++i) {
    ASSERT_TRUE(queue.try_push(i));
    ASSERT_TRUE(queue.try_push(i + 1));
    ASSERT_TRUE(queue.try_pop(out));
    ASSERT_EQ(out, i);
    ASSERT_TRUE(queue.try_pop(out));
    ASSERT_EQ(out, i + 1);
  }
  EXPECT_TRUE(queue.empty());
}

TEST(SpscQueue, HoldsMoveOnlyTypes) {
  SpscQueue<std::unique_ptr<int>, 2> queue;
  auto value = std::make_unique<int>(42);
  ASSERT_TRUE(queue.try_push(std::move(value)));
  EXPECT_EQ(value, nullptr);  // NOLINT(bugprone-use-after-move): checking the move happened.

  std::unique_ptr<int> out;
  ASSERT_TRUE(queue.try_pop(out));
  ASSERT_NE(out, nullptr);
  EXPECT_EQ(*out, 42);
}

TEST(SpscQueue, FailedMovePushKeepsValue) {
  SpscQueue<std::unique_ptr<int>, 1> queue;
  ASSERT_TRUE(queue.try_push(std::make_unique<int>(1)));
  auto value = std::make_unique<int>(2);
  EXPECT_FALSE(queue.try_push(std::move(value)));
  ASSERT_NE(value, nullptr);  // NOLINT(bugprone-use-after-move): a failed push must not steal.
  EXPECT_EQ(*value, 2);
}

// Stress test for TSan: one producer and one consumer race through a small
// queue so it is full and empty constantly. Every value must arrive exactly
// once and in order.
TEST(SpscQueue, StressProducerConsumerKeepsOrder) {
  constexpr std::uint64_t kCount = 1'000'000;
  auto queue = std::make_unique<SpscQueue<std::uint64_t, 64>>();

  std::thread producer{[&] {
    for (std::uint64_t i = 1; i <= kCount; ++i) {
      while (!queue->try_push(i)) {
        std::this_thread::yield();
      }
    }
  }};

  std::uint64_t expected = 1;
  std::uint64_t sum = 0;
  bool in_order = true;
  while (expected <= kCount) {
    std::uint64_t value = 0;
    if (!queue->try_pop(value)) {
      std::this_thread::yield();
      continue;
    }
    in_order = in_order && (value == expected);
    sum += value;
    ++expected;
  }
  producer.join();

  EXPECT_TRUE(in_order);
  EXPECT_EQ(sum, kCount * (kCount + 1) / 2);
  EXPECT_TRUE(queue->empty());
}

// Messages bigger than one word must arrive whole, never half written.
TEST(SpscQueue, StressMultiWordMessagesArriveWhole) {
  struct Message {
    std::uint64_t seq = 0;
    std::uint64_t check = 0;  // Always ~seq when the message is whole.
    std::array<std::uint8_t, 48> payload{};
  };
  constexpr std::uint64_t kCount = 200'000;
  auto queue = std::make_unique<SpscQueue<Message, 16>>();

  std::thread producer{[&] {
    for (std::uint64_t i = 0; i < kCount; ++i) {
      Message msg{.seq = i, .check = ~i, .payload = {}};
      msg.payload.fill(static_cast<std::uint8_t>(i));
      while (!queue->try_push(msg)) {
        std::this_thread::yield();
      }
    }
  }};

  bool all_whole = true;
  for (std::uint64_t i = 0; i < kCount;) {
    Message msg;
    if (!queue->try_pop(msg)) {
      std::this_thread::yield();
      continue;
    }
    const auto fill = static_cast<std::uint8_t>(i);
    all_whole = all_whole && msg.seq == i && msg.check == ~i && msg.payload.front() == fill &&
                msg.payload.back() == fill;
    ++i;
  }
  producer.join();
  EXPECT_TRUE(all_whole);
}

}  // namespace
