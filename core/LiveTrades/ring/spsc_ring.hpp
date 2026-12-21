#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // structure padded due to alignas(64)
#endif

namespace rms {
namespace trades {

// Lock-free, cache-line-padded SPSC ring buffer (C++14/17 compatible).
// Uses free-running uint64_t head/tail with acquire/release ordering and cached
// peer indices to avoid cross-core cache-line bouncing.
// Backed by a pre-allocated heap vector so large capacities never overflow the stack.
template <typename T, std::size_t Capacity>
class SPSCRingBuffer {
  static_assert(Capacity >= 2, "Capacity must be at least 2");
  static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of 2");
  static_assert(std::is_trivially_copyable<T>::value, "T must be trivially copyable");
  static_assert(std::is_default_constructible<T>::value, "T must be default constructible");
  static_assert(std::is_copy_assignable<T>::value, "T must be copy assignable");

#if defined(ATOMIC_LLONG_LOCK_FREE) && ATOMIC_LLONG_LOCK_FREE != 2
  static_assert(false, "64-bit atomics must be always lock-free on this platform");
#endif

  static constexpr std::size_t kMask = Capacity - 1;

  // Shared counters published across threads.
  alignas(64) std::atomic<std::uint64_t> head_{0};
  alignas(64) std::atomic<std::uint64_t> tail_{0};

  // Producer-owned cache line.
  alignas(64) std::uint64_t producer_head_{0};
  std::uint64_t cached_tail_{0};

  // Consumer-owned cache line.
  alignas(64) std::uint64_t consumer_tail_{0};
  std::uint64_t cached_head_{0};

  // Pre-allocated contiguous storage (aligned away from consumer_tail_ / cached_head_).
  alignas(64) std::vector<T> buffer_;

public:
  SPSCRingBuffer() : buffer_(Capacity) {}

  SPSCRingBuffer(const SPSCRingBuffer&) = delete;
  SPSCRingBuffer& operator=(const SPSCRingBuffer&) = delete;
  SPSCRingBuffer(SPSCRingBuffer&&) = delete;
  SPSCRingBuffer& operator=(SPSCRingBuffer&&) = delete;

  bool try_push(const T& item) noexcept {
    return try_push_bulk(&item, 1) == 1;
  }

  bool try_pop(T& item) noexcept {
    return try_pop_bulk(&item, 1) == 1;
  }

  // Inserts up to `count` items. Returns the actual count inserted.
  std::size_t try_push_bulk(const T* items, std::size_t count) noexcept {
    if (items == nullptr || count == 0) {
      return 0;
    }

    const std::uint64_t head = producer_head_;
    std::uint64_t available =
        static_cast<std::uint64_t>(Capacity) - (head - cached_tail_);

    if (available < count) {
      cached_tail_ = tail_.load(std::memory_order_acquire);
      available =
          static_cast<std::uint64_t>(Capacity) - (head - cached_tail_);
    }

    const std::size_t write_count =
        available < count ? static_cast<std::size_t>(available) : count;
    if (write_count == 0) {
      return 0; // avoid dirtying head_ cache line when full
    }

    for (std::size_t i = 0; i < write_count; ++i) {
      buffer_[(head + i) & kMask] = items[i];
    }

    producer_head_ = head + write_count;
    head_.store(producer_head_, std::memory_order_release);
    return write_count;
  }

  // Removes up to `count` items. Returns the actual count removed.
  std::size_t try_pop_bulk(T* output, std::size_t count) noexcept {
    if (output == nullptr || count == 0) {
      return 0;
    }

    const std::uint64_t tail = consumer_tail_;
    std::uint64_t available = cached_head_ - tail;

    if (available == 0) {
      cached_head_ = head_.load(std::memory_order_acquire);
      available = cached_head_ - tail;
    }

    const std::size_t read_count =
        available < count ? static_cast<std::size_t>(available) : count;
    if (read_count == 0) {
      return 0; // avoid dirtying tail_ cache line when empty
    }

    for (std::size_t i = 0; i < read_count; ++i) {
      output[i] = buffer_[(tail + i) & kMask];
    }

    consumer_tail_ = tail + read_count;
    tail_.store(consumer_tail_, std::memory_order_release);
    return read_count;
  }

  std::size_t approx_size() const noexcept {
    const std::uint64_t h = head_.load(std::memory_order_acquire);
    const std::uint64_t t = tail_.load(std::memory_order_acquire);
    return static_cast<std::size_t>(h - t);
  }

  static constexpr std::size_t capacity() noexcept { return Capacity; }
};

} // namespace trades
} // namespace rms

#ifdef _MSC_VER
#pragma warning(pop)
#endif
