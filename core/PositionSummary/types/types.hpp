#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace rms {

// ---------------------------------------------------------------------------
// Interned IDs & Fixed-Point Unit Types
// ---------------------------------------------------------------------------
using DealerId   = uint32_t;
using BrokerId   = uint32_t;
using GroupId    = uint32_t;
using InstrId    = uint32_t;
using SymbolId   = uint32_t;
using ExchId     = uint16_t;
using CurrencyId = uint8_t;
using SourceId   = uint16_t;

using Px4   = int64_t;  // price        x 10^4 (SQL numeric(15,4))
using Val4  = int64_t;  // qty * price  x 10^4 (exact internal notional)
using Cents = int64_t;  // money        x 10^2 (SQL numeric(20,2) / numeric(30,2))
using Rate6 = int64_t;  // FX/margin    x 10^6 (e.g. 1.0 = 1'000'000, 84.50 = 84'500'000)

static constexpr uint32_t kInvalidIdx = std::numeric_limits<uint32_t>::max();
static constexpr Rate6    kRateOne    = 1000000LL;

// ---------------------------------------------------------------------------
// Exchange / Entity / Segment / Role Enums
// ---------------------------------------------------------------------------
enum class EntityType : uint8_t {
  Broker = 0, // 'B'
  Dealer = 1  // 'D'
};

enum class OptType : uint8_t {
  None = 0,
  CE   = 1,
  PE   = 2
};

// Matches SQL exchange branching in LivePosition_*Summary_New2_V2
// and segment filters in [Friskit].[Get_PositionSummary_V2].
enum class ExchCode : ExchId {
  Unknown = 0,
  NSEFO   = 1,
  BSEFO   = 2,
  NSEIFSC = 3,
  NSEEQ   = 4,
  BSEEQ   = 5,
  MCX     = 6, // mapped to MCXCO when joining Margin.Margin_Summary
  NSECO   = 7,
  MCXCO   = 8  // Margin_Summary canonical name for MCX
};

enum class Segment : uint8_t {
  All = 0,
  FO  = 1, // NSEFO, BSEFO, NSEIFSC
  EQ  = 2, // NSEEQ, BSEEQ
  CO  = 3  // everything not in FO or EQ
};

enum class UserRole : uint8_t {
  Admin      = 0,
  SuperAdmin = 1,
  Broker     = 2,
  Group      = 3,
  Dealer     = 4
};

// ---------------------------------------------------------------------------
// Shared Key Types & Hasher (used by Engine, MarginOverlayStore, TradeDedup)
// ---------------------------------------------------------------------------
struct EntityExchKey {
  EntityType entityType;
  uint32_t   entity;
  ExchId     exch;
  bool operator==(const EntityExchKey& o) const {
    return entityType == o.entityType && entity == o.entity && exch == o.exch;
  }
};

struct KeyHash {
  static uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
  }
  size_t operator()(const EntityExchKey& k) const {
    return static_cast<size_t>(mix(k.entity) ^
                               mix((static_cast<uint64_t>(k.exch) << 1) |
                                   static_cast<uint64_t>(k.entityType)));
  }
};

// ---------------------------------------------------------------------------
// Exchange Classification Helpers (SQL Parity)
// ---------------------------------------------------------------------------
inline ExchId marginSummaryExch(ExchId exch) {
  return exch == static_cast<ExchId>(ExchCode::MCX)
             ? static_cast<ExchId>(ExchCode::MCXCO)
             : exch;
}

inline bool isMarginSummaryExch(ExchId exch) {
  switch (static_cast<ExchCode>(exch)) {
    case ExchCode::NSEFO:
    case ExchCode::BSEFO:
    case ExchCode::MCX:
    case ExchCode::NSECO:
      return true;
    default:
      return false;
  }
}

inline bool isNseEqExch(ExchId exch) {
  return exch == static_cast<ExchId>(ExchCode::NSEEQ);
}

// SQL Master_FitiskRates IN list: ('NSEFO','NSEEQ','BSEFO','MCX','NSECO') -> NSE rate.
// Everything else (including NSEIFSC, and currently BSEEQ in the SQL view) -> IFSC rate.
inline bool usesNseFitiskRate(ExchId exch) {
  switch (static_cast<ExchCode>(exch)) {
    case ExchCode::NSEFO:
    case ExchCode::NSEEQ:
    case ExchCode::BSEFO:
    case ExchCode::MCX:
    case ExchCode::NSECO:
      return true;
    default:
      return false;
  }
}

inline bool matchesSegment(ExchId exch, Segment seg) {
  if (seg == Segment::All) return true;
  const ExchCode c = static_cast<ExchCode>(exch);
  const bool isFO = (c == ExchCode::NSEFO || c == ExchCode::BSEFO || c == ExchCode::NSEIFSC);
  const bool isEQ = (c == ExchCode::NSEEQ || c == ExchCode::BSEEQ);
  if (seg == Segment::FO) return isFO;
  if (seg == Segment::EQ) return isEQ;
  return !isFO && !isEQ; // CO
}

// ---------------------------------------------------------------------------
// Configuration & Rates (Master_FitiskRates)
// ---------------------------------------------------------------------------
struct FitiskRates {
  Rate6 expMarginNse  = 0; // FitiskRates_ExpMarginNSE  (x 10^6)
  Rate6 expMarginIfsc = 0; // FitiskRates_ExpMarginIFSC (x 10^6)
};

struct CalcConfig {
  FitiskRates rates;
  // Keeps exact SQL parity for NSEEQ T1_ShortMargin (falls back to 0 when expMrgnT1 == 0).
  // Set false once business confirms unifying with T1_TotMrgn.
  bool strictSqlT1ShortFallback = true;
  // If true, onTick() / onFxRate() only mark entries dirty and wait for flushDirty().
  bool coalesceTicks = false;
};

} // namespace rms
