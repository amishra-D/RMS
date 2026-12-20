#pragma once

#include "types.hpp"

#include <cstdint>
#include <limits>

namespace rms {

// ---------------------------------------------------------------------------
// Portable Exact 128-bit Multiply-Divide (Half Away From Zero)
// Zero-overhead native __int128 on 64-bit GCC/Clang; exact software fallback
// on 32-bit MinGW / MSVC so every target builds cleanly with zero drift.
// ---------------------------------------------------------------------------
namespace detail {

struct U128 {
  uint64_t hi;
  uint64_t lo;
};

inline U128 mulU64(uint64_t a, uint64_t b) {
  const uint64_t aLo = a & 0xFFFFFFFFULL;
  const uint64_t aHi = a >> 32;
  const uint64_t bLo = b & 0xFFFFFFFFULL;
  const uint64_t bHi = b >> 32;

  const uint64_t p0 = aLo * bLo;
  const uint64_t p1 = aLo * bHi;
  const uint64_t p2 = aHi * bLo;
  const uint64_t p3 = aHi * bHi;

  const uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
  const uint64_t lo  = (p0 & 0xFFFFFFFFULL) | (mid << 32);
  const uint64_t hi  = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
  return {hi, lo};
}

inline U128 addU128(U128 x, uint64_t y) {
  const uint64_t lo    = x.lo + y;
  const uint64_t carry = (lo < x.lo) ? 1ULL : 0ULL;
  return {x.hi + carry, lo};
}

inline U128 addU128Full(U128 a, U128 b) {
  const uint64_t lo    = a.lo + b.lo;
  const uint64_t carry = (lo < a.lo) ? 1ULL : 0ULL;
  return {a.hi + b.hi + carry, lo};
}

inline U128 subU128(U128 a, U128 b) {
  const uint64_t lo     = a.lo - b.lo;
  const uint64_t borrow = (a.lo < b.lo) ? 1ULL : 0ULL;
  return {a.hi - b.hi - borrow, lo};
}

inline int cmpU128(U128 a, U128 b) {
  if (a.hi != b.hi) return a.hi < b.hi ? -1 : 1;
  if (a.lo != b.lo) return a.lo < b.lo ? -1 : 1;
  return 0;
}

inline uint64_t divU128ByU64(U128 x, uint64_t d) {
  if (x.hi == 0) return x.lo / d;
  if (x.hi >= d) return std::numeric_limits<uint64_t>::max();
  uint64_t rem = x.hi;
  uint64_t q   = 0;
  for (int i = 63; i >= 0; --i) {
    const bool remCarry = (rem >> 63) != 0;
    rem = (rem << 1) | ((x.lo >> i) & 1ULL);
    if (remCarry || rem >= d) {
      rem -= d;
      q |= (1ULL << i);
    }
  }
  return q;
}

inline uint64_t absToU64(int64_t v) {
  return v >= 0 ? static_cast<uint64_t>(v)
                : static_cast<uint64_t>(-(v + 1)) + 1ULL;
}

inline int64_t clampToI64(uint64_t mag, bool neg) {
  if (!neg) {
    const uint64_t mx = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    return mag >= mx ? std::numeric_limits<int64_t>::max()
                     : static_cast<int64_t>(mag);
  }
  const uint64_t mxNeg = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1ULL;
  if (mag >= mxNeg) return std::numeric_limits<int64_t>::min();
  return -static_cast<int64_t>(mag);
}

} // namespace detail

inline int64_t divRoundHalfAway(int64_t v, int64_t denom) {
  const bool     neg = (v < 0) ^ (denom < 0);
  const uint64_t uv  = detail::absToU64(v);
  const uint64_t ud  = detail::absToU64(denom);
  const uint64_t q   = (uv / ud) + ((uv % ud) * 2ULL >= ud ? 1ULL : 0ULL);
  return detail::clampToI64(q, neg);
}

inline int64_t mulDivRoundHalfAway(int64_t a, int64_t b, int64_t denom) {
  if (a == 0 || b == 0) return 0;
  const bool neg = (a < 0) ^ (b < 0) ^ (denom < 0);
#if defined(__SIZEOF_INT128__)
  const __uint128_t ua   = detail::absToU64(a);
  const __uint128_t ub   = detail::absToU64(b);
  const __uint128_t ud   = detail::absToU64(denom);
  const __uint128_t q    = (ua * ub + (ud >> 1)) / ud;
  const uint64_t    mag  = (q > static_cast<__uint128_t>(std::numeric_limits<uint64_t>::max()))
                               ? std::numeric_limits<uint64_t>::max()
                               : static_cast<uint64_t>(q);
  return detail::clampToI64(mag, neg);
#else
  const uint64_t     ua   = detail::absToU64(a);
  const uint64_t     ub   = detail::absToU64(b);
  const uint64_t     ud   = detail::absToU64(denom);
  const detail::U128 prod = detail::addU128(detail::mulU64(ua, ub), ud >> 1);
  return detail::clampToI64(detail::divU128ByU64(prod, ud), neg);
#endif
}

inline int64_t mul3DivRoundHalfAway(int64_t a, int64_t b, int64_t c, int64_t denom) {
  if (a == 0 || b == 0 || c == 0) return 0;
  if (c == 1) return mulDivRoundHalfAway(a, b, denom);
  const bool     neg = (a < 0) ^ (b < 0) ^ (c < 0) ^ (denom < 0);
  const uint64_t ua  = detail::absToU64(a);
  const uint64_t ub  = detail::absToU64(b);
  const uint64_t uc  = detail::absToU64(c);
  const uint64_t ud  = detail::absToU64(denom);
#if defined(__SIZEOF_INT128__)
  const __uint128_t q   = (static_cast<__uint128_t>(ua) * ub * uc + (ud >> 1)) / ud;
  const uint64_t    mag = (q > static_cast<__uint128_t>(std::numeric_limits<uint64_t>::max()))
                              ? std::numeric_limits<uint64_t>::max()
                              : static_cast<uint64_t>(q);
  return detail::clampToI64(mag, neg);
#else
  if (ua <= std::numeric_limits<uint64_t>::max() / uc) {
    const detail::U128 prod = detail::addU128(detail::mulU64(ua * uc, ub), ud >> 1);
    return detail::clampToI64(detail::divU128ByU64(prod, ud), neg);
  }
  const int64_t      ab   = mulDivRoundHalfAway(static_cast<int64_t>(ua),
                                                static_cast<int64_t>(ub),
                                                static_cast<int64_t>(ud));
  const detail::U128 prod = detail::mulU64(detail::absToU64(ab), uc);
  return detail::clampToI64(prod.hi ? std::numeric_limits<uint64_t>::max() : prod.lo, neg);
#endif
}

inline Cents toCents(Val4 v4) {
  return divRoundHalfAway(v4, 100LL);
}

inline Cents applyRate(Cents v, Rate6 rate) {
  if (rate == kRateOne) return v;
  return mulDivRoundHalfAway(v, rate, kRateOne);
}

} // namespace rms
