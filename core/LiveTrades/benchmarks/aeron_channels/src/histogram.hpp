#pragma once
// Small latency histogram (no dependencies): values are bucketed with 5 bits of precision
// per power of two, so any percentile is accurate to about 3%. Record is O(1), no allocation.
#include <cstdint>
#include <cstring>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace bench {

class Histogram {
public:
  Histogram() { clear(); }

  void clear() {
    std::memset(counts_, 0, sizeof(counts_));
    total_ = 0; sum_ = 0; max_ = 0;
  }

  void record(uint64_t v) {
    ++counts_[indexOf(v)];
    ++total_;
    sum_ += v;
    if (v > max_) max_ = v;
  }

  uint64_t count() const { return total_; }
  uint64_t max() const { return max_; }
  double   mean() const { return total_ ? static_cast<double>(sum_) / static_cast<double>(total_) : 0.0; }

  // p in (0, 100]. Returns the upper edge of the bucket holding that rank, capped at max().
  uint64_t percentile(double p) const {
    if (total_ == 0) return 0;
    uint64_t target = static_cast<uint64_t>(p / 100.0 * static_cast<double>(total_) + 0.999999);
    if (target < 1) target = 1;
    if (target > total_) target = total_;
    uint64_t seen = 0;
    for (size_t i = 0; i < kSize; ++i) {
      seen += counts_[i];
      if (seen >= target) {
        const uint64_t ub = upperBound(i);
        return ub < max_ ? ub : max_;
      }
    }
    return max_;
  }

private:
  static constexpr size_t kSize = 60 * 32;

  static int msb(uint64_t v) {
#if defined(_MSC_VER)
    unsigned long i;
    _BitScanReverse64(&i, v);
    return static_cast<int>(i);
#else
    return 63 - __builtin_clzll(v);
#endif
  }
  static size_t indexOf(uint64_t v) {
    if (v < 32) return static_cast<size_t>(v);
    const int m = msb(v);
    return static_cast<size_t>(m - 4) * 32 + static_cast<size_t>((v >> (m - 5)) & 31);
  }
  static uint64_t upperBound(size_t idx) {
    const size_t group = idx / 32, sub = idx % 32;
    if (group == 0) return sub;
    const int m = static_cast<int>(group) + 4;
    return ((1ull << m) | (static_cast<uint64_t>(sub) << (m - 5))) + (1ull << (m - 5)) - 1;
  }

  uint64_t counts_[kSize];
  uint64_t total_, sum_, max_;
};

} // namespace bench
