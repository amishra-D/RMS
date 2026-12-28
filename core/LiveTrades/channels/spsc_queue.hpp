#pragma once

#include <atomic>
#include <cstddef>
#include <vector>

namespace rms {
namespace trades {

// Fixed-size single-producer / single-consumer queue. Lock-free, never allocates after construction.
//   push(): called by ONE thread only (the engine thread, via ChannelHub)
//   pop():  called by ONE thread only (the thread that sends to the client)
// Capacity is rounded up to a power of two. push() returns false when full (never blocks).
template <typename T>
class SpscQueue {
public:
  explicit SpscQueue(size_t capacity) : mask_(roundUp(capacity) - 1), buf_(mask_ + 1) {}

  SpscQueue(const SpscQueue&)            = delete;
  SpscQueue& operator=(const SpscQueue&) = delete;

  size_t capacity() const { return mask_ + 1; }

  bool push(const T& v) {
    const size_t tail = tail_.load(std::memory_order_relaxed);
    const size_t head = head_.load(std::memory_order_acquire);
    if (tail - head == capacity()) return false;  // full
    buf_[tail & mask_] = v;
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  bool pop(T& out) {
    const size_t head = head_.load(std::memory_order_relaxed);
    const size_t tail = tail_.load(std::memory_order_acquire);
    if (head == tail) return false;  // empty
    out = buf_[head & mask_];
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

private:
  static size_t roundUp(size_t n) {
    size_t c = 1;
    while (c < n) c <<= 1;
    return c;
  }

  const size_t        mask_;
  std::vector<T>      buf_;
  std::atomic<size_t> head_{0};
  char                pad_[64];  // keeps head_ and tail_ on separate cache lines
  std::atomic<size_t> tail_{0};
};

} // namespace trades
} // namespace rms
