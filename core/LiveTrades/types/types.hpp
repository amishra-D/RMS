#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace rms {
namespace trades {

// ---------------------------------------------------------------------------
// Interned IDs & Fixed-Point Unit Types
// ---------------------------------------------------------------------------
using StrId    = uint32_t;  // 0 reserved for empty / NULL string
using DealerId = uint32_t;  // tbTradeBook.UserID
using BrokerId = uint32_t;  // tbTradeBook.AccountCode
using GroupId  = uint32_t;  // Config_DealerMap.GroupCode
using ScripId  = uint32_t;  // tbTradeBook.ScripCode
using ExchId   = uint16_t;  // tbTradeBook.Exchange
using Px4      = int64_t;   // StrikePrice / TradePrice x 10^4 (exact comparison)

static constexpr StrId    kEmptyStrId = 0;
static constexpr uint32_t kInvalidIdx = std::numeric_limits<uint32_t>::max();

// ---------------------------------------------------------------------------
// Role & Option Enums
// ---------------------------------------------------------------------------
enum class UserRole : uint8_t {
  Admin      = 0,
  SuperAdmin = 1,
  Broker     = 2,
  Group      = 3,
  Dealer     = 4
};

enum class OptType : uint8_t {
  None = 0,
  CE   = 1,
  PE   = 2
};

// ---------------------------------------------------------------------------
// Exact 25 Columns of [Friskit].[GetAllTrades_V3] (maps to TradeRow::nullMask)
// ---------------------------------------------------------------------------
enum class FieldId : uint8_t {
  InId         = 0,
  SqlDateTime  = 1,
  DateTime     = 2,
  TradeNum     = 3,
  OrderNum     = 4,
  UserId       = 5,
  TerminalId   = 6,
  CtclId       = 7,
  AlgoId       = 8,
  AccountCode  = 9,
  MemberCode   = 10,
  ScripCode    = 11,
  Exchange     = 12,
  OptType      = 13,
  ExpiryDate   = 14,
  StrikePrice  = 15,
  ScripDesc    = 16,
  BuySellFlag  = 17,
  TradeQty     = 18,
  TradePrice   = 19,
  MainTradeId  = 20,
  SecurityType = 21,
  RefText      = 22,
  PendingQty   = 23,
  CustomId     = 24
};

inline uint32_t nullBit(FieldId f) {
  return uint32_t(1) << static_cast<uint8_t>(f);
}

inline bool isStringField(FieldId f) {
  switch (f) {
    case FieldId::TradeNum:
    case FieldId::OrderNum:
    case FieldId::TerminalId:
    case FieldId::CtclId:
    case FieldId::AlgoId:
    case FieldId::MemberCode:
    case FieldId::ScripDesc:
    case FieldId::MainTradeId:
    case FieldId::SecurityType:
    case FieldId::RefText:
    case FieldId::CustomId:
      return true;
    default:
      return false;
  }
}

// ---------------------------------------------------------------------------
// Query Predicates, Sort Keys, and Keyset Cursor Values
// ---------------------------------------------------------------------------
enum class FilterOp : uint8_t {
  Eq         = 0,
  Neq        = 1,
  In         = 2,
  Gt         = 3,
  Gte        = 4,
  Lt         = 5,
  Lte        = 6,
  Contains   = 7,  // case-insensitive substring (string fields)
  StartsWith = 8,  // case-insensitive prefix (string fields)
  IsNull     = 9,
  IsNotNull  = 10
};

struct FilterPred {
  FieldId              field = FieldId::InId;
  FilterOp             op    = FilterOp::Eq;
  int64_t              i64   = 0;  // numeric / timestamp / Px4 / enum value
  std::vector<int64_t> inI64;      // used when op == FilterOp::In (numeric fields)
  std::string          str;        // used for string Eq/Neq/Contains/StartsWith/Gt/Lt
  std::vector<std::string> inStr;  // used when op == FilterOp::In (string fields)
};

enum class SortDir : uint8_t {
  Asc  = 0,
  Desc = 1
};

struct SortKey {
  FieldId field = FieldId::DateTime;
  SortDir dir   = SortDir::Desc;
};

struct CursorValue {
  FieldId     field  = FieldId::InId;
  bool        isNull = false;
  int64_t     i64    = 0;  // numeric / timestamp / Px4 / StrId
  std::string str;         // optional textual form for string-field cursors
};

// ---------------------------------------------------------------------------
// Fast 64-bit Integer Hasher (SplitMix64) for sparse ID maps
// ---------------------------------------------------------------------------
struct IntHash64 {
  static uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
  }
  size_t operator()(int64_t v) const {
    return static_cast<size_t>(mix(static_cast<uint64_t>(v)));
  }
  size_t operator()(uint64_t v) const {
    return static_cast<size_t>(mix(v));
  }
  size_t operator()(uint32_t v) const {
    return static_cast<size_t>(mix(static_cast<uint64_t>(v)));
  }
  size_t operator()(uint16_t v) const {
    return static_cast<size_t>(mix(static_cast<uint64_t>(v)));
  }
};

} // namespace trades
} // namespace rms
