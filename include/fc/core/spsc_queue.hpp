#pragma once

// Lock-free single-producer, single-consumer ring buffer.
//
// One thread calls try_push, one other thread calls try_pop. Neither ever
// blocks, allocates or throws (as long as T's move assignment does not), so
// both ends are safe on real-time paths. All storage lives inside the object.
//
//   fc::core::SpscQueue<ImuSample, 64> imu_queue;
//   imu_queue.try_push(sample);        // sensor thread
//   ImuSample out;
//   if (imu_queue.try_pop(out)) { ... } // GNC thread

#include <array>
#include <atomic>
#include <cstddef>
#include <type_traits>
#include <utility>

#include "fc/core/cache_line.hpp"

namespace fc::core {

template <typename T, std::size_t Capacity>
  requires(Capacity > 0 && (Capacity & (Capacity - 1)) == 0 &&  // Power of two.
           std::is_default_constructible_v<T> && std::is_nothrow_move_assignable_v<T>)
class SpscQueue {
 public:
  SpscQueue() = default;

  // Pinned in memory: the two threads hold references to the same object.
  SpscQueue(const SpscQueue&) = delete;
  SpscQueue& operator=(const SpscQueue&) = delete;
  SpscQueue(SpscQueue&&) = delete;
  SpscQueue& operator=(SpscQueue&&) = delete;
  ~SpscQueue() = default;

  // Producer only. Returns false, and leaves value untouched, if the queue is full.
  [[nodiscard]] bool try_push(const T& value) noexcept(std::is_nothrow_copy_assignable_v<T>) {
    return emplace_back([&](T& slot) { slot = value; });
  }

  // Producer only. Moves from value only if the push succeeds.
  [[nodiscard]] bool try_push(T&& value) noexcept {
    return emplace_back([&](T& slot) { slot = std::move(value); });
  }

  // Consumer only. Returns false, and leaves out untouched, if the queue is empty.
  [[nodiscard]] bool try_pop(T& out) noexcept {
    const std::size_t head = head_.load(std::memory_order_relaxed);  // Only we write head_.
    if (head == cached_tail_) {
      // Looks empty. Refresh our copy of the producer's index before giving up.
      // Acquire pairs with the producer's release: the slot data is visible.
      cached_tail_ = tail_.load(std::memory_order_acquire);
      if (head == cached_tail_) {
        return false;
      }
    }
    out = std::move(slots_[head & kMask]);
    // Release: our read of the slot finishes before the producer may reuse it.
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

  // Number of items at the moment of the call. Exact only when called from
  // one end while the other end is idle; otherwise a snapshot that may be stale.
  [[nodiscard]] std::size_t size() const noexcept {
    const std::size_t head = head_.load(std::memory_order_acquire);
    const std::size_t tail = tail_.load(std::memory_order_acquire);
    return tail - head;
  }

  [[nodiscard]] bool empty() const noexcept { return size() == 0; }

  [[nodiscard]] static constexpr std::size_t capacity() noexcept { return Capacity; }

 private:
  static constexpr std::size_t kMask = Capacity - 1;

  template <typename Write>
  bool emplace_back(Write write) {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);  // Only we write tail_.
    if (tail - cached_head_ == Capacity) {
      // Looks full. Refresh our copy of the consumer's index before giving up.
      cached_head_ = head_.load(std::memory_order_acquire);
      if (tail - cached_head_ == Capacity) {
        return false;
      }
    }
    write(slots_[tail & kMask]);
    // Release: the slot write is visible before the consumer sees the new tail.
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  // head_ and tail_ count forever and are masked into a slot index. A 64-bit
  // counter at a billion pushes a second takes over 500 years to wrap, and
  // unsigned wrap still gives the right tail - head anyway.
  //
  // Each group sits on its own cache line so the producer and consumer never
  // fight over a line they do not both need (false sharing).

  // Consumer's line: head_ is written by the consumer, read by the producer.
  alignas(kCacheLineSize) std::atomic<std::size_t> head_{0};
  std::size_t cached_tail_{0};  // Consumer's last view of tail_. Consumer only.

  // Producer's line: tail_ is written by the producer, read by the consumer.
  alignas(kCacheLineSize) std::atomic<std::size_t> tail_{0};
  std::size_t cached_head_{0};  // Producer's last view of head_. Producer only.

  // Slot data starts on a fresh line so it cannot share with either index.
  alignas(kCacheLineSize) std::array<T, Capacity> slots_{};
};

}  // namespace fc::core
