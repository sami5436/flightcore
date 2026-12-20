#pragma once

// Fixed-capacity, lock-free object pool.
//
// All memory for N objects is reserved inside the pool when it is built, so
// acquiring and releasing never touch the heap. Any thread may acquire and any
// thread may release, at the same time, without locks.
//
// acquire() hands back an owning handle (a std::unique_ptr with a deleter that
// returns the block to the pool). Drop the handle and the object is destroyed
// and its block is free again, from whichever thread drops it.
//
//   fc::core::ObjectPool<Telemetry, 32> pool;
//   auto tlm = pool.acquire(apid, timestamp);  // Empty handle if the pool is out.
//   if (tlm) { fill(*tlm); queue.try_push(std::move(tlm)); }
//
// The pool must outlive every handle it gave out.

#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace fc::core {

template <typename T, std::size_t N>
  requires(N > 0 && N < std::numeric_limits<std::uint32_t>::max())
class ObjectPool {
 public:
  // Returns blocks to the pool. Stateless apart from the pool pointer, so a
  // Handle is two words and moving one never allocates.
  class Deleter {
   public:
    Deleter() noexcept = default;
    explicit Deleter(ObjectPool* pool) noexcept : pool_{pool} {}
    void operator()(T* object) const noexcept { pool_->release(object); }

   private:
    ObjectPool* pool_{nullptr};
  };

  using Handle = std::unique_ptr<T, Deleter>;

  // Every block starts on the free list: 0 -> 1 -> ... -> N-1 -> nil.
  ObjectPool() noexcept {
    for (std::uint32_t i = 0; i < N; ++i) {
      next_[i].store(i + 1 < N ? i + 1 : kNil, std::memory_order_relaxed);
    }
  }

  // Every handle must be gone by now; a live one would point into freed memory.
  ~ObjectPool() { assert(available() == N && "ObjectPool destroyed with handles still out"); }

  // Handles point into this object, so it can never move.
  ObjectPool(const ObjectPool&) = delete;
  ObjectPool& operator=(const ObjectPool&) = delete;
  ObjectPool(ObjectPool&&) = delete;
  ObjectPool& operator=(ObjectPool&&) = delete;

  // Builds a T from args in a free block. Returns an empty handle if every
  // block is in use. noexcept whenever T's constructor is.
  template <typename... Args>
  [[nodiscard]] Handle acquire(Args&&... args) noexcept(
      std::is_nothrow_constructible_v<T, Args...>) {
    const std::optional<std::uint32_t> index = pop_free();
    if (!index) {
      return Handle{nullptr, Deleter{this}};
    }
    if constexpr (std::is_nothrow_constructible_v<T, Args...>) {
      return Handle{construct(*index, std::forward<Args>(args)...), Deleter{this}};
    } else {
      try {
        return Handle{construct(*index, std::forward<Args>(args)...), Deleter{this}};
      } catch (...) {
        push_free(*index);  // The constructor threw: the block was never used.
        throw;
      }
    }
  }

  // Free blocks at the moment of the call. A snapshot while other threads run.
  [[nodiscard]] std::size_t available() const noexcept {
    return available_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static constexpr std::size_t capacity() noexcept { return N; }

 private:
  // Raw, correctly aligned bytes for one T. No T lives here until acquire().
  struct alignas(T) Block {
    std::array<std::byte, sizeof(T)> bytes;
  };

  static constexpr std::uint32_t kNil = std::numeric_limits<std::uint32_t>::max();

  // The free-list head packs two 32-bit fields into one 64-bit atomic:
  //   high half: a tag that goes up on every change (defeats ABA, see pop_free)
  //   low half:  index of the first free block, or kNil when the list is empty
  static constexpr std::uint64_t pack(std::uint32_t index, std::uint32_t tag) noexcept {
    return (std::uint64_t{tag} << 32U) | index;
  }
  static constexpr std::uint32_t index_of(std::uint64_t word) noexcept {
    return static_cast<std::uint32_t>(word);
  }
  static constexpr std::uint32_t tag_of(std::uint64_t word) noexcept {
    return static_cast<std::uint32_t>(word >> 32U);
  }

  template <typename... Args>
  T* construct(std::uint32_t index, Args&&... args) {
    // Placement construction into raw storage is the one place a
    // reinterpret_cast is the correct tool.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    T* where = reinterpret_cast<T*>(blocks_[index].bytes.data());
    return std::construct_at(where, std::forward<Args>(args)...);
  }

  void release(T* object) noexcept {
    // Work out which block the object lives in from its address.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto* block = reinterpret_cast<const Block*>(object);
    assert(block >= blocks_.data() && block < blocks_.data() + N && "not from this pool");
    const auto index = static_cast<std::uint32_t>(block - blocks_.data());

    std::destroy_at(object);
    push_free(index);
  }

  // Treiber stack pop. Lock-free: if our compare-exchange fails, some other
  // thread's succeeded, so the system as a whole always makes progress.
  //
  // The ABA problem, and why the tag exists: we read head = A and next = B.
  // Before our CAS, another thread pops A, pops B, then pushes A back. The
  // head is A again, but B is in use. A bare index CAS would succeed and put
  // the in-use B on the free list. The tag changed twice in the meantime, so
  // our CAS on the full 64-bit word fails and we retry with fresh values.
  std::optional<std::uint32_t> pop_free() noexcept {
    std::uint64_t old_head = head_.load(std::memory_order_acquire);
    while (true) {
      const std::uint32_t index = index_of(old_head);
      if (index == kNil) {
        return std::nullopt;
      }
      // May be stale if another thread grabs this block first. That is
      // harmless: the CAS below then fails and we never use the stale value.
      const std::uint32_t next = next_[index].load(std::memory_order_relaxed);
      const std::uint64_t new_head = pack(next, tag_of(old_head) + 1);
      // Acquire on success: we see the previous owner's writes to this block
      // (its destructor ran before it pushed the block back with release).
      if (head_.compare_exchange_weak(old_head, new_head, std::memory_order_acquire,
                                      std::memory_order_acquire)) {
        available_.fetch_sub(1, std::memory_order_relaxed);
        return index;
      }
      // old_head now holds the current value. Loop and try again.
    }
  }

  // Treiber stack push.
  void push_free(std::uint32_t index) noexcept {
    available_.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t old_head = head_.load(std::memory_order_relaxed);
    while (true) {
      next_[index].store(index_of(old_head), std::memory_order_relaxed);
      const std::uint64_t new_head = pack(index, tag_of(old_head) + 1);
      // Release on success: everything we did to this block (including
      // destroying the object) happens before the next acquirer sees it.
      if (head_.compare_exchange_weak(old_head, new_head, std::memory_order_release,
                                      std::memory_order_relaxed)) {
        return;
      }
    }
  }

  static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                "ObjectPool needs a lock-free 64-bit atomic");

  std::array<Block, N> blocks_{};
  // next_[i] is the free block after block i. Atomic because a thread in
  // pop_free may read it while the block's new owner is pushing it back.
  std::array<std::atomic<std::uint32_t>, N> next_;
  std::atomic<std::uint64_t> head_{pack(0, 0)};  // Block 0, tag 0.
  std::atomic<std::size_t> available_{N};
};

}  // namespace fc::core
