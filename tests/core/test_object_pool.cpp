#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "fc/core/object_pool.hpp"
#include "fc/core/spsc_queue.hpp"

namespace {

using fc::core::ObjectPool;

static_assert(!std::is_copy_constructible_v<ObjectPool<int, 4>>);
static_assert(!std::is_move_constructible_v<ObjectPool<int, 4>>);
// A handle is a pointer plus the pool pointer: cheap to move through a queue.
static_assert(sizeof(ObjectPool<int, 4>::Handle) == 2 * sizeof(void*));
static_assert(std::is_nothrow_move_assignable_v<ObjectPool<int, 4>::Handle>);

// Counts live instances so tests can see construction and destruction.
struct Tracked {
  static inline std::atomic<int> live{0};
  int value;
  explicit Tracked(int v) noexcept : value{v} { ++live; }
  ~Tracked() { --live; }
  Tracked(const Tracked&) = delete;
  Tracked& operator=(const Tracked&) = delete;
  Tracked(Tracked&&) = delete;
  Tracked& operator=(Tracked&&) = delete;
};

TEST(ObjectPool, StartsFull) {
  ObjectPool<int, 8> pool;
  EXPECT_EQ(pool.available(), 8U);
  EXPECT_EQ((ObjectPool<int, 8>::capacity()), 8U);
}

TEST(ObjectPool, AcquireConstructsAndReleaseDestroys) {
  Tracked::live = 0;
  ObjectPool<Tracked, 4> pool;
  {
    auto handle = pool.acquire(7);
    ASSERT_TRUE(handle);
    EXPECT_EQ(handle->value, 7);
    EXPECT_EQ(Tracked::live.load(), 1);
    EXPECT_EQ(pool.available(), 3U);
  }
  EXPECT_EQ(Tracked::live.load(), 0);
  EXPECT_EQ(pool.available(), 4U);
}

TEST(ObjectPool, ReturnsEmptyHandleWhenExhausted) {
  ObjectPool<int, 3> pool;
  std::vector<ObjectPool<int, 3>::Handle> held;
  for (int i = 0; i < 3; ++i) {
    held.push_back(pool.acquire(i));
    ASSERT_TRUE(held.back());
  }
  EXPECT_EQ(pool.available(), 0U);
  EXPECT_FALSE(pool.acquire(99));

  held.pop_back();  // Free one block.
  EXPECT_TRUE(pool.acquire(5));
}

TEST(ObjectPool, BlocksAreDistinctAndReused) {
  ObjectPool<int, 4> pool;
  std::set<int*> addresses;
  {
    std::vector<ObjectPool<int, 4>::Handle> held;
    for (int i = 0; i < 4; ++i) {
      held.push_back(pool.acquire(i));
      addresses.insert(held.back().get());
    }
  }
  EXPECT_EQ(addresses.size(), 4U);
  auto again = pool.acquire(0);
  EXPECT_TRUE(addresses.contains(again.get()));  // Same memory, no heap.
}

TEST(ObjectPool, HonoursOverAlignedTypes) {
  struct alignas(64) Wide {
    std::array<std::uint8_t, 10> bytes{};
  };
  ObjectPool<Wide, 4> pool;
  std::vector<ObjectPool<Wide, 4>::Handle> held;
  for (int i = 0; i < 4; ++i) {
    held.push_back(pool.acquire());
    const auto address = reinterpret_cast<std::uintptr_t>(held.back().get());  // NOLINT
    EXPECT_EQ(address % 64, 0U);
  }
}

TEST(ObjectPool, ThrowingConstructorReturnsBlock) {
  struct Picky {
    explicit Picky(bool ok) {
      if (!ok) {
        throw std::runtime_error{"bad"};
      }
    }
  };
  ObjectPool<Picky, 2> pool;
  EXPECT_THROW((void)pool.acquire(false), std::runtime_error);
  EXPECT_EQ(pool.available(), 2U);  // Nothing leaked.
  EXPECT_TRUE(pool.acquire(true));
}

// Stress test for TSan and for correctness: several threads acquire and
// release at once. Each block carries an "in use" flag; if the free list ever
// handed the same block to two threads (the ABA bug), the flag would catch it.
TEST(ObjectPool, StressConcurrentAcquireReleaseNeverDoubleHandsOut) {
  struct Slot {
    std::atomic<bool> in_use{false};
    std::uint64_t scribble = 0;
  };
  constexpr std::size_t kBlocks = 6;  // Fewer than 4 threads x 2 held: the pool runs dry often.
  constexpr int kThreads = 4;
  constexpr int kIterations = 100'000;
  auto pool = std::make_unique<ObjectPool<Slot, kBlocks>>();
  std::atomic<int> double_hand_outs{0};

  auto worker = [&](int id) {
    std::array<ObjectPool<Slot, kBlocks>::Handle, 2> held;
    for (int i = 0; i < kIterations; ++i) {
      auto& handle = held.at(static_cast<std::size_t>(i % 2));
      handle.reset();  // Release a block we held, if any.
      handle = pool->acquire();
      if (!handle) {
        continue;  // Pool momentarily empty: fine, try again.
      }
      if (handle->in_use.exchange(true)) {
        ++double_hand_outs;
      }
      handle->scribble = static_cast<std::uint64_t>(id);  // Plain write: TSan sees any overlap.
      handle->in_use.store(false);
    }
  };

  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back(worker, t);
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(double_hand_outs.load(), 0);
  EXPECT_EQ(pool->available(), kBlocks);
}

// The pattern the software bus will use in Milestone 4: the producer builds a
// message in a pool block and passes only the handle through the queue. The
// consumer drops the handle and the block goes back to the pool from the
// consumer's thread.
TEST(ObjectPool, StressHandlesFlowThroughSpscQueue) {
  struct Packet {
    std::uint64_t seq;
    std::uint64_t check;  // ~seq when whole.
  };
  constexpr std::uint64_t kCount = 200'000;
  using Pool = ObjectPool<Packet, 16>;
  auto pool = std::make_unique<Pool>();
  auto queue = std::make_unique<fc::core::SpscQueue<Pool::Handle, 8>>();

  std::thread producer{[&] {
    for (std::uint64_t i = 0; i < kCount; ++i) {
      Pool::Handle packet;
      while (!(packet = pool->acquire(Packet{.seq = i, .check = ~i}))) {
        std::this_thread::yield();
      }
      while (!queue->try_push(std::move(packet))) {
        std::this_thread::yield();
      }
    }
  }};

  bool all_good = true;
  for (std::uint64_t i = 0; i < kCount;) {
    Pool::Handle packet;
    if (!queue->try_pop(packet)) {
      std::this_thread::yield();
      continue;
    }
    all_good = all_good && packet->seq == i && packet->check == ~i;
    ++i;
  }  // Each popped handle is dropped here, returning its block.
  producer.join();

  EXPECT_TRUE(all_good);
  EXPECT_EQ(pool->available(), Pool::capacity());
}

}  // namespace
