# Milestone 2: Lock-Free Queues and Memory Pools

## The big picture

**What we built:** two pieces that let threads hand data to each other without ever waiting on
each other and without touching the heap.

1. **`SpscQueue<T, N>`**: a lock-free ring buffer. One thread puts items in, one other thread
   takes them out.
2. **`ObjectPool<T, N>`**: a fixed set of N pre-reserved slots for objects. Any thread can borrow
   one and any thread can give it back, at the same time, without locks.

**Analogy:** Milestone 1 hired the crew (threads). Milestone 2 gives them a way to pass things to
each other: a conveyor belt between two stations (the queue) and a rack of numbered, reusable
containers to put things in (the pool). Nobody has to stop and wait for anybody else to finish.

**Why it matters:** the sensor thread reads the IMU at 1 kHz and the guidance thread consumes it
at 100 Hz. Telemetry gets built in one thread and sent from another. Every one of those handoffs
in later milestones (the software bus in Milestone 4, the GNC sim in Milestone 5) goes through
these two pieces.

```
   software bus, GNC sim          (later milestones)
          |
   SpscQueue, ObjectPool          <- this milestone
          |
   fc::core::Thread, ScopedTimer  (Milestone 1)
          |
   fc::osal                       (Milestone 1)
```

Files touched:

| File | What it is |
|---|---|
| `include/fc/core/cache_line.hpp` | the cache line size constant |
| `include/fc/core/spsc_queue.hpp` | the SPSC ring buffer (header only) |
| `include/fc/core/object_pool.hpp` | the lock-free pool (header only) |
| `tests/core/test_spsc_queue.cpp`, `tests/core/test_object_pool.cpp` | tests |
| `tests/CMakeLists.txt` | registers the two new test files |

Both are header only because they are templates: the compiler needs the full code to stamp out a
version for each `T` and `N`.

---

## 1. Why not just use a mutex?

**What it is:** a mutex (`std::mutex`) is a lock. One thread holds it; any other thread that wants
it goes to sleep until it is released.

**Analogy:** a single-occupancy bathroom with a key. Usually fine. But if the person inside is
slow, everyone in line waits, and you cannot say how long.

**Why that is a problem for flight software:** real-time code is judged by its *worst* case, not
its average. A lock has three bad worst cases:

- **Unbounded waiting.** If the holder gets preempted, you wait for as long as the OS feels like.
- **Priority inversion.** A low-priority thread holds the lock. A high-priority thread wants it
  and blocks. A medium-priority thread, which needs neither, runs instead of the low one, so the
  lock is never released and the high-priority thread starves. This is exactly what kept
  resetting the Mars Pathfinder lander in 1997: a low-priority meteorological task held a lock
  the high-priority bus management task needed. Engineers fixed it from the ground by turning on
  priority inheritance.
- **The OS gets involved.** Sleeping and waking means a system call, which has its own
  unpredictable cost.

**Lock-free** means: no thread ever waits for another thread. If one thread is paused forever in
the middle of an operation, the others still make progress. Our queue goes one step further and
is **wait-free**: every `try_push` and `try_pop` finishes in a fixed, small number of steps, no
loops at all. The pool is lock-free but not wait-free: a thread can lose a race and have to
retry, but only because some other thread won.

---

## 2. The ring buffer

**What it is:** a fixed array used in a circle. The producer writes at the **tail** and moves it
forward; the consumer reads at the **head** and moves it forward. When either reaches the end, it
wraps around to the start.

**Analogy:** a sushi conveyor belt with a fixed number of plates. The chef puts dishes on at one
spot, the customer takes them off at another. If every plate is full, the chef waits (our
`try_push` returns false). If every plate is empty, the customer waits (`try_pop` returns false).

```
  slots:   [ 0 ][ 1 ][ 2 ][ 3 ][ 4 ][ 5 ][ 6 ][ 7 ]
                  ^head            ^tail
                  next to read     next to write
  items in queue = tail - head = 3
```

### 2a. Counters that never wrap (in practice)

Our `head_` and `tail_` do not wrap at N. They count up forever and we turn them into a slot
number when we use them:

```cpp
out = std::move(slots_[head & kMask]);
```

This makes "full" and "empty" trivial to tell apart:

- empty: `tail - head == 0`
- full: `tail - head == Capacity`

The classic textbook ring buffer wraps the indices and has to waste one slot to tell full from
empty. Ours uses every slot. A 64-bit counter at a billion pushes per second takes over 500 years
to overflow, and even then unsigned subtraction still gives the right answer.

### 2b. Why the capacity must be a power of two

`head & kMask` with `kMask = Capacity - 1` gives the same result as `head % Capacity`, but only
when Capacity is a power of two. A bitwise AND is one CPU cycle; division is tens. We enforce the
rule at compile time with a C++20 `requires` clause:

```cpp
template <typename T, std::size_t Capacity>
  requires(Capacity > 0 && (Capacity & (Capacity - 1)) == 0 &&  // Power of two.
           std::is_default_constructible_v<T> && std::is_nothrow_move_assignable_v<T>)
class SpscQueue {
```

`SpscQueue<int, 100>` now fails to compile with an error that points at this line, instead of
silently being slow or wrong. The test file checks this with a concept:

```cpp
template <std::size_t N>
concept ValidCapacity = requires { typename SpscQueue<int, N>; };
static_assert(!ValidCapacity<3>);
```

The other two requirements exist because every slot is a real `T` that we assign into, and pop
must not throw (so it can be `noexcept`).

---

## 3. Atomics and memory ordering

This is the heart of the milestone and a favorite interview topic.

**The problem:** the producer does two things: write the data into the slot, then bump `tail_`.
You would expect the consumer to see them in that order. It might not. Both the compiler and the
CPU are allowed to reorder memory operations to go faster, as long as a *single* thread cannot
tell. Another thread can tell. ARM chips (your Mac, and most flight processors) reorder a lot.

**What `std::atomic` gives you:** a variable that two threads can read and write at the same
time without a data race, plus control over ordering through `std::memory_order`.

**Analogy:** loading a delivery truck. The loader puts the boxes in, *then* raises the flag
that says "ready". The driver sees the flag, *then* looks in the back. The rule that makes this
work is: nothing the loader did before raising the flag may happen after it, and nothing the
driver does after seeing the flag may happen before it.

- **release** is "raise the flag": all my earlier writes are done before this store is visible.
- **acquire** is "see the flag": none of my later reads happen before this load.
- A release store paired with an acquire load that reads its value creates a **happens-before**
  link between the two threads.

Here is the producer (inside `emplace_back`):

```cpp
const std::size_t tail = tail_.load(std::memory_order_relaxed);  // Only we write tail_.
...
write(slots_[tail & kMask]);
// Release: the slot write is visible before the consumer sees the new tail.
tail_.store(tail + 1, std::memory_order_release);
```

And the consumer:

```cpp
cached_tail_ = tail_.load(std::memory_order_acquire);
...
out = std::move(slots_[head & kMask]);
// Release: our read of the slot finishes before the producer may reuse it.
head_.store(head + 1, std::memory_order_release);
```

Two links, both directions:

1. Producer writes slot, **release** `tail_` -> consumer **acquire** `tail_`, reads slot. The
   consumer never sees a half-written message.
2. Consumer reads slot, **release** `head_` -> producer **acquire** `head_`, overwrites slot.
   The producer never overwrites a slot the consumer is still reading.

**Why `relaxed` for loading your own index:** only the producer ever writes `tail_`, so the
producer always knows its current value. No other thread's writes need to be ordered against
it. `relaxed` means "atomic, but no ordering promises", the cheapest kind.

**Why not use the default (`seq_cst`) everywhere?** It would be correct, just slower: on ARM a
sequentially consistent store needs a stronger barrier. Picking the weakest ordering that is
still correct, and being able to explain why, is the skill interviewers look for.

---

## 4. False sharing and cache lines

**What it is:** CPUs do not move single bytes between cores, they move whole **cache lines**
(64 bytes on most x86 and ARM chips, 128 on Apple Silicon). If two variables share a line and two
cores write to them, the line ping-pongs between the cores on every write, even though the
threads never touch each other's variable.

**Analogy:** two people filling in different boxes on the same paper form. They do not need each
other's answers, but there is only one sheet, so they keep snatching it back and forth.

**Our fix:** give each side its own line with `alignas`:

```cpp
// Consumer's line: head_ is written by the consumer, read by the producer.
alignas(kCacheLineSize) std::atomic<std::size_t> head_{0};
std::size_t cached_tail_{0};  // Consumer's last view of tail_. Consumer only.

// Producer's line: tail_ is written by the producer, read by the consumer.
alignas(kCacheLineSize) std::atomic<std::size_t> tail_{0};
std::size_t cached_head_{0};  // Producer's last view of head_. Producer only.

// Slot data starts on a fresh line so it cannot share with either index.
alignas(kCacheLineSize) std::array<T, Capacity> slots_{};
```

**Why a constant and not `std::hardware_destructive_interference_size`?** That standard constant
exists for exactly this, but GCC warns when it is used in a header because its value can change
with compiler flags, which would silently change the layout of our class between two files. A
fixed constant in `cache_line.hpp` (128 on Apple ARM, 64 elsewhere) avoids that.

**Why it matters:** false sharing does not break correctness, so no test catches it. It just
makes the queue several times slower. You only find it by knowing to look.

---

## 5. Cached indices: do not check the mailbox every time

**What it is:** the producer only needs to read the consumer's `head_` when the queue *looks*
full. So it keeps its own plain copy, `cached_head_`, and refreshes it only then:

```cpp
if (tail - cached_head_ == Capacity) {
  // Looks full. Refresh our copy of the consumer's index before giving up.
  cached_head_ = head_.load(std::memory_order_acquire);
  if (tail - cached_head_ == Capacity) {
    return false;
  }
}
```

**Analogy:** you know the mailbox had 5 free slots last time you checked. You can post 5 letters
without walking over to look again. You only walk over when your count says it is full.

**Why it is safe:** the cached value can only be stale in the *safe* direction. The consumer only
ever moves `head_` forward, so the real free space is always at least what we think it is.

**Why it matters:** every read of the other side's atomic pulls its cache line across cores.
Cached indices cut that traffic to almost nothing when the queue is neither full nor empty.

---

## 6. Why a memory pool instead of `new`

**What it is:** a pool reserves memory for N objects up front, inside the pool object itself.
`acquire()` hands out a free slot, and dropping the handle returns it.

**Analogy:** an armory with 32 numbered rifles on a rack. Soldiers sign one out and return it.
Nobody manufactures a new rifle at the moment it is needed, and you always know the maximum
number in use.

**Why not the heap on a real-time path:**

- **Timing:** `malloc` may search free lists, take a lock, or ask the OS for more memory. Its
  worst case is unknown.
- **Fragmentation:** after months of allocating and freeing different sizes, there may be plenty
  of free memory in total but no single block big enough. A spacecraft can run for decades.
- **Failure at the worst moment:** running out of memory during a burn is far worse than running
  out during startup.

That is why JPL's "Power of 10" coding rules for flight software say: no dynamic memory
allocation after initialization. Our project rule ("no heap allocation on real-time paths after
init") is the same idea.

A pool fixes all three: the memory is set aside once, acquiring is a few instructions, and the
only way to "run out" is to have N objects in use, which you can size for and test.

---

## 7. The free list: a lock-free stack (Treiber stack)

The pool keeps the free blocks in a linked list used as a stack. Instead of pointers it uses
block numbers: `next_[i]` is the free block after block `i`.

```
  head_ -> 2 -> 5 -> 0 -> nil      (blocks 2, 5, 0 are free)
```

**Analogy:** a stack of cafeteria trays. Take from the top, put back on the top.

**Making it lock-free with compare-and-swap (CAS).** `compare_exchange_weak(expected, desired)`
is one atomic CPU instruction that says: "if the value is still `expected`, set it to `desired`
and return true; otherwise put the current value into `expected` and return false." Pop:

```cpp
std::uint64_t old_head = head_.load(std::memory_order_acquire);
while (true) {
  const std::uint32_t index = index_of(old_head);
  if (index == kNil) {
    return std::nullopt;                     // Pool is empty.
  }
  const std::uint32_t next = next_[index].load(std::memory_order_relaxed);
  const std::uint64_t new_head = pack(next, tag_of(old_head) + 1);
  if (head_.compare_exchange_weak(old_head, new_head, std::memory_order_acquire,
                                  std::memory_order_acquire)) {
    available_.fetch_sub(1, std::memory_order_relaxed);
    return index;
  }
  // old_head now holds the current value. Loop and try again.
}
```

Read it as: "I think the top is block 2 and the one under it is 5. Make 5 the top, *but only if
2 is still the top*." If another thread changed the top in the meantime, the CAS fails, hands us
the new top, and we try again. A failed CAS always means some other thread succeeded, which is
what makes this lock-free.

`compare_exchange_weak` (as opposed to `_strong`) may fail even when the value matches, on some
CPUs. Inside a retry loop that does not matter, and `weak` is cheaper on ARM.

The memory orders follow the same truck-flag logic as the queue: `push_free` uses **release** so
everything the previous owner did to the block (including running the destructor) is finished
before anyone can grab it; `pop_free` uses **acquire** so the new owner sees all of that.

`next_` is an array of atomics even though it is only a block number. While thread A is in the
middle of a pop and reads `next_[2]`, thread B may already own block 2 and be pushing it back,
writing `next_[2]`. A's value is stale, but its CAS will fail so it never uses it. Making it
atomic turns that harmless race into a defined one. TSan would flag it otherwise.

---

## 8. The ABA problem, and the tag that fixes it

**What it is:** CAS checks that the value is the same, not that *nothing happened*. Walk through
it with the free list `2 -> 5 -> 0`:

1. Thread A starts a pop. It reads top = 2 and next = 5. Then it gets paused.
2. Thread B pops 2. Thread B pops 5 (now in use). Thread B pushes 2 back. List: `2 -> 0`.
3. Thread A wakes up. It CASes "if top is still 2, make it 5". Top *is* 2. The CAS succeeds.
4. The list is now `5 -> ...`, but block 5 is in use by thread B. The next acquire hands block 5
   out a second time. Two threads now write the same memory.

**Analogy:** you leave your car in a spot, come back and find a car of the same make in the same
spot, and drive off. It is the same spot and the same model, but it is not your car anymore.

**The fix:** every change to `head_` also bumps a counter (the tag). We pack the 32-bit block
number and the 32-bit tag into one 64-bit atomic, so a single CAS compares both:

```cpp
// high half: a tag that goes up on every change (defeats ABA)
// low half:  index of the first free block, or kNil when the list is empty
static constexpr std::uint64_t pack(std::uint32_t index, std::uint32_t tag) noexcept {
  return (std::uint64_t{tag} << 32U) | index;
}
```

In the story above, thread B changed the head three times, so the tag moved from, say, 7 to 10.
Thread A's CAS expects (2, tag 7), sees (2, tag 10), and fails. It retries with fresh values.

The tag would have to wrap through all 4 billion values while one thread is paused mid-pop for
ABA to come back. That is the standard accepted risk for this technique.

We also check that a 64-bit atomic really is lock-free on the target, or the whole design is
pointless:

```cpp
static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
              "ObjectPool needs a lock-free 64-bit atomic");
```

**Why it matters:** ABA bugs pass every normal test and then corrupt memory once a month in the
field. The stress test `StressConcurrentAcquireReleaseNeverDoubleHandsOut` gives each block an
"in use" flag so a double hand-out would be caught immediately.

---

## 9. Raw storage and placement construction

**What it is:** the pool does not hold N `T` objects. It holds N chunks of raw bytes that are the
right size and alignment for a `T`. An object only exists in a chunk between `acquire` and
release.

```cpp
struct alignas(T) Block {
  std::array<std::byte, sizeof(T)> bytes;
};
```

`acquire` builds the object in place, and release destroys it in place:

```cpp
T* where = reinterpret_cast<T*>(blocks_[index].bytes.data());
return std::construct_at(where, std::forward<Args>(args)...);
...
std::destroy_at(object);
```

**Analogy:** a reserved, empty parking spot versus a parked car. The spot exists from day one; a
car is only there while someone is using it.

**Why it matters:** this way `T` does not need a default constructor, the constructor and
destructor run exactly when you would expect, and a `T` holding resources releases them as soon
as the handle is dropped. `alignas(T)` matters: a type that needs 64-byte alignment would crash
or run slowly from a misaligned address (the `HonoursOverAlignedTypes` test checks this).

`reinterpret_cast` is normally a red flag, and clang-tidy rejects it. Turning raw storage into an
object is the one place it is the right tool, so those two lines carry a `NOLINTNEXTLINE`
comment that says why.

If the constructor throws, `acquire` puts the block back on the free list before passing the
exception on, so a bad constructor can never leak a block.

---

## 10. RAII handles: the book returns itself

`acquire()` does not return a raw pointer. It returns `std::unique_ptr<T, Deleter>`:

```cpp
class Deleter {
 public:
  Deleter() noexcept = default;
  explicit Deleter(ObjectPool* pool) noexcept : pool_{pool} {}
  void operator()(T* object) const noexcept { pool_->release(object); }
 private:
  ObjectPool* pool_{nullptr};
};

using Handle = std::unique_ptr<T, Deleter>;
```

**Analogy:** a library book that walks itself back to the shelf when you put it down. You cannot
forget to return it.

When the handle is destroyed, `unique_ptr` calls our deleter instead of `delete`, and the deleter
gives the block back to the pool. This is Milestone 1's RAII idea applied to pool blocks. The
handle is two pointers (checked by a `static_assert`), moves without allocating, and can be
dropped on any thread.

The pool itself can never move or be copied (those are deleted): every handle holds a pointer to
it. The destructor asserts that all blocks came back, because a handle that outlives its pool
points into freed memory.

---

## 11. Putting them together

The test `StressHandlesFlowThroughSpscQueue` is a preview of the Milestone 4 software bus:

```cpp
// Producer thread: build the message in a pool block, send only the handle.
packet = pool->acquire(Packet{.seq = i, .check = ~i});
queue->try_push(std::move(packet));

// Consumer thread: take the handle, read the message, drop the handle.
Pool::Handle packet;
queue->try_pop(packet);
all_good = all_good && packet->seq == i;
// packet goes out of scope: block returns to the pool, from this thread.
```

Big messages never get copied through the queue; only a 16-byte handle does. No heap, no locks,
anywhere on the path.

---

## 12. Proving it: tests and TSan

| Test | What it proves |
|---|---|
| `SpscQueue.RejectsPushWhenFull` | full is detected, and freeing one slot lets one push in |
| `SpscQueue.WrapsAroundManyTimes` | the mask and counters work past the end of the array |
| `SpscQueue.FailedMovePushKeepsValue` | a failed push does not steal a move-only value |
| `SpscQueue.StressProducerConsumerKeepsOrder` | 1,000,000 items arrive once each, in order |
| `SpscQueue.StressMultiWordMessagesArriveWhole` | 64-byte messages never arrive half written |
| `ObjectPool.ReturnsEmptyHandleWhenExhausted` | running out is reported, not a crash |
| `ObjectPool.ThrowingConstructorReturnsBlock` | a throwing constructor leaks nothing |
| `ObjectPool.StressConcurrentAcquireReleaseNeverDoubleHandsOut` | 4 threads, no block ever handed out twice |
| `ObjectPool.StressHandlesFlowThroughSpscQueue` | the two pieces work together across threads |

The stress tests use deliberately tiny capacities (64, 16, 8, and a 6-block pool shared by 4
threads that each hold up to 2) so the full and empty paths run constantly. That is where the
bugs live.

All 43 tests pass under the `debug`, `asan` and `tsan` presets, and the lock-free tests ran 30
times in a row under TSan with no reports:

```
ctest --preset tsan -R 'Spsc|ObjectPool' --repeat until-fail:30
```

---

## Try it yourself (5 minutes each)

1. **Break the ordering:** in `spsc_queue.hpp`, change `tail_.store(tail + 1,
   std::memory_order_release)` to `memory_order_relaxed`. Run
   `ctest --preset tsan -R Spsc`. Read the TSan report: which two accesses does it say race, and
   why does the missing release explain it? Put it back.
2. **Pick a bad capacity:** declare `fc::core::SpscQueue<int, 100> q;` in a test and build. Find
   the line in the error that names the `requires` clause. Then try `SpscQueue<std::mutex, 4>`.
   Which requirement fails and why?
3. **Measure false sharing:** write a quick test that pushes and pops 10 million `int`s across two
   threads and prints the time with Milestone 1's `ScopedTimer`. Run it in the `release` preset.
   Then remove all three `alignas(kCacheLineSize)` and run again. How much slower is it?
4. **Remove the tag:** in `object_pool.hpp`, make `pack` ignore the tag (`return index;`). Run the
   pool stress test under TSan several times. It may well still pass. Explain why that makes ABA
   bugs so dangerous, and why the test cannot prove their absence. Put it back.
5. **Leak a handle:** in a test, `release()` a handle into a raw pointer (`auto* p =
   pool.acquire(1).release();`) and let the pool be destroyed. Run under the `debug` preset and
   read the assert message. Why is crashing loudly here better than carrying on?
6. **Watch the cache:** add `std::printf("%zu\n", sizeof(fc::core::SpscQueue<int, 4>));` to a
   test. Predict the size on your Mac before running it (hint: three groups, each on its own
   128-byte line).

---

## Be ready to explain (with short answers)

1. **Why avoid mutexes on real-time paths?**
   Waiting time is unbounded, the OS gets involved, and they cause priority inversion.
2. **What is priority inversion? Name a real case.**
   A high-priority task waits on a lock held by a low-priority task, which a medium-priority
   task keeps preempting. Mars Pathfinder, 1997; fixed by enabling priority inheritance.
3. **Lock-free vs wait-free?**
   Lock-free: some thread always makes progress. Wait-free: every thread finishes in a bounded
   number of steps. Our queue is wait-free, our pool is lock-free.
4. **Why must the capacity be a power of two?**
   So `index & (N - 1)` replaces `index % N`: one cycle instead of a division.
5. **How do you tell full from empty without wasting a slot?**
   Let head and tail count forever and compare `tail - head` against 0 and N.
6. **What do acquire and release mean?**
   A release store makes all earlier writes visible before it; an acquire load that reads that
   value sees all of them. Together they create happens-before between two threads.
7. **Why is `relaxed` safe when loading your own index?**
   Only one thread writes it, so that thread already knows its value; no cross-thread ordering is
   needed.
8. **What is false sharing and how do you prevent it?**
   Two threads writing different variables on the same cache line, forcing it to bounce between
   cores. Prevent it by aligning each thread's data to its own cache line.
9. **What do the cached indices buy you?**
   The producer and consumer read each other's atomic only when the queue looks full or empty,
   which cuts cross-core cache traffic.
10. **Why a pool instead of `new` in flight code?**
    Deterministic timing, no fragmentation, and running out is bounded and testable.
11. **What does compare-and-swap do?**
    Atomically: if the value equals expected, write desired and return true; otherwise load the
    current value into expected and return false.
12. **What is the ABA problem?**
    A value changes from A to B and back to A, so a CAS wrongly assumes nothing changed. In a
    free list it hands the same block to two owners.
13. **How does the pool defeat ABA?**
    It packs a 32-bit tag next to the 32-bit index in one 64-bit atomic and bumps the tag on every
    change, so a stale CAS fails.
14. **Why does the pool return a `unique_ptr` with a custom deleter?**
    RAII: dropping the handle destroys the object and returns its block automatically, from any
    thread, so blocks cannot leak.
15. **Why can neither the queue nor the pool be moved?**
    Other threads and handles hold references or pointers to them; moving would leave those
    dangling.
16. **What can TSan not prove?**
    It only sees races in the interleavings that actually ran. Passing TSan is strong evidence,
    not proof, which is why the stress tests are built to hit the edge cases constantly.
