#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

namespace rms {
namespace trades {

// Compact reference into ByteArena (6 bytes payload, 8 bytes aligned).
// offset == kInvalidOffset or len == 0 denotes empty string.
struct ArenaSlice {
  uint32_t offset = 0;
  uint16_t len    = 0;
};

// Append-only, non-reallocating slab arena for high-cardinality unique strings
// (TradeNum, OrderNum). Stores ONE exact copy with zero lowercased mirror and
// zero unordered_map node overhead — cutting 5M-row RAM by ~1-2 GB vs StringPool.
//
// Because slabs never move once allocated, std::string_view values returned by
// get() remain valid for the lifetime of the arena (until clear()).
class ByteArena {
public:
  static constexpr uint32_t kSlabShift = 22;                 // 4 MiB per slab
  static constexpr uint32_t kSlabSize  = 1u << kSlabShift;
  static constexpr uint32_t kSlabMask  = kSlabSize - 1u;

  ByteArena() {
    slabs_.push_back(std::make_unique<char[]>(kSlabSize));
  }

  ArenaSlice append(std::string_view s) {
    if (s.empty()) return ArenaSlice{0, 0};
    const size_t n = s.size() > 65535 ? 65535 : s.size();

    // Keep each string contiguous inside a single slab so get() is zero-copy.
    if (writePos_ + n > kSlabSize) {
      slabs_.push_back(std::make_unique<char[]>(kSlabSize));
      writePos_ = 0;
    }

    const uint32_t slabIdx = static_cast<uint32_t>(slabs_.size() - 1);
    const uint32_t offInSlab = writePos_;
    std::memcpy(slabs_[slabIdx].get() + offInSlab, s.data(), n);
    writePos_ += static_cast<uint32_t>(n);
    totalBytes_ += n;

    // Encode (slabIdx, offInSlab) directly into a 32-bit offset for up to 1024 slabs (4 GiB).
    return ArenaSlice{(slabIdx << kSlabShift) | offInSlab, static_cast<uint16_t>(n)};
  }

  std::string_view get(ArenaSlice sl) const noexcept {
    if (sl.len == 0) return std::string_view();
    const uint32_t slabIdx = sl.offset >> kSlabShift;
    const uint32_t off     = sl.offset & kSlabMask;
    if (slabIdx >= slabs_.size() || off + sl.len > kSlabSize) {
      return std::string_view();
    }
    return std::string_view(slabs_[slabIdx].get() + off, sl.len);
  }

  void clear() {
    slabs_.clear();
    slabs_.push_back(std::make_unique<char[]>(kSlabSize));
    writePos_   = 0;
    totalBytes_ = 0;
  }

  size_t bytesUsed() const noexcept { return totalBytes_; }
  size_t bytesAllocated() const noexcept { return slabs_.size() * kSlabSize; }

private:
  std::vector<std::unique_ptr<char[]>> slabs_;
  uint32_t writePos_   = 0;
  size_t   totalBytes_ = 0;
};

// Zero-allocation ASCII case-insensitive helpers for ArenaSlice strings.
inline unsigned char asciiLowerChar(unsigned char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
}

inline int compareAsciiCI(std::string_view a, std::string_view b) noexcept {
  const size_t n = a.size() < b.size() ? a.size() : b.size();
  for (size_t i = 0; i < n; ++i) {
    const unsigned char ca = asciiLowerChar(static_cast<unsigned char>(a[i]));
    const unsigned char cb = asciiLowerChar(static_cast<unsigned char>(b[i]));
    if (ca < cb) return -1;
    if (ca > cb) return 1;
  }
  if (a.size() < b.size()) return -1;
  if (a.size() > b.size()) return 1;
  return 0;
}

inline bool equalsAsciiCI(std::string_view a, std::string_view bLower) noexcept {
  if (a.size() != bLower.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (asciiLowerChar(static_cast<unsigned char>(a[i])) !=
        static_cast<unsigned char>(bLower[i])) {
      return false;
    }
  }
  return true;
}

inline bool startsWithAsciiCI(std::string_view hay, std::string_view prefixLower) noexcept {
  if (hay.size() < prefixLower.size()) return false;
  for (size_t i = 0; i < prefixLower.size(); ++i) {
    if (asciiLowerChar(static_cast<unsigned char>(hay[i])) !=
        static_cast<unsigned char>(prefixLower[i])) {
      return false;
    }
  }
  return true;
}

inline bool containsAsciiCI(std::string_view hay, std::string_view needleLower) noexcept {
  if (needleLower.empty()) return true;
  if (hay.size() < needleLower.size()) return false;
  const size_t last = hay.size() - needleLower.size();
  for (size_t i = 0; i <= last; ++i) {
    bool match = true;
    for (size_t j = 0; j < needleLower.size(); ++j) {
      if (asciiLowerChar(static_cast<unsigned char>(hay[i + j])) 
          static_cast<unsigned char>(needleLower[j])) {
        match = false;
        break;
      }
    }
    if (match) return true;
  }
  return false;
}

} // namespace trades
} // namespace rms
