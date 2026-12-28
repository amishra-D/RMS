#pragma once

#include "../types/types.hpp"
#include "byte_arena.hpp"

#include <cstdint>
#include <string>

namespace rms {
namespace trades {

// Exact 25-column compact row matching [Friskit].[GetAllTrades_V3].
// - Low-cardinality repeating strings live in StringPool (StrId, 0 = empty/NULL).
// - High-cardinality unique strings (TradeNum, OrderNum) live in ByteArena
//   (ArenaSlice, 1 exact copy, zero lowercased mirror, zero hash node).
// - Prices (StrikePrice, TradePrice) use fixed-point Px4 (int64_t, x 10^4).
struct TradeRow {
  int64_t    inId         = 0;  // unique identity + mandatory ORDER BY tiebreaker
  uint64_t   seqNo        = 0;  // monotonic journal / Redpanda sequence number
  int64_t    sqlDateTime  = 0;  // epoch ticks / YYYYMMDDHHMMSS
  int64_t    dateTime     = 0;  // default primary sort key

  ArenaSlice tradeNum;          // unique per trade -> ByteArena
  ArenaSlice orderNum;          // unique per order -> ByteArena
  StrId      mainTradeId  = 0;
  StrId      customId     = 0;

  DealerId   userId       = 0;  // UserID (DEALER / GROUP role scope)
  BrokerId   accountCode  = 0;  // AccountCode (BROKER role scope)
  StrId      terminalId   = 0;
  StrId      ctclId       = 0;
  StrId      algoId       = 0;
  StrId      memberCode   = 0;

  ScripId    scripCode    = 0;
  ExchId     exchange     = 0;
  uint8_t    optType      = 0;  // OptType
  uint8_t    buySellFlag  = 0;  // 0 = Sell, 1 = Buy
  int32_t    expiryDate   = 0;  // YYYYMMDD (0 = NULL)
  Px4        strikePrice  = 0;  // scaled x 10^4
  StrId      scripDesc    = 0;  // ScripDescription
  StrId      securityType = 0;

  int32_t    tradeQty     = 0;
  int32_t    pendingQty   = 0;
  Px4        tradePrice   = 0;  // scaled x 10^4
  StrId      refText      = 0;  // ReferenceText

  // Bit i corresponds to static_cast<uint8_t>(FieldId::...). 1 = SQL NULL.
  uint32_t   nullMask     = 0;
};

// Ergonomic ingress event before interning / arena append.
struct TradeInput {
  int64_t     inId         = 0;
  uint64_t    seqNo        = 0;
  int64_t     sqlDateTime  = 0;
  int64_t     dateTime     = 0;

  std::string tradeNum;
  std::string orderNum;
  std::string mainTradeId;
  std::string customId;

  DealerId    userId       = 0;
  BrokerId    accountCode  = 0;
  std::string terminalId;
  std::string ctclId;
  std::string algoId;
  std::string memberCode;

  ScripId     scripCode    = 0;
  ExchId      exchange     = 0;
  uint8_t     optType      = 0;
  uint8_t     buySellFlag  = 0;
  int32_t     expiryDate   = 0;
  Px4         strikePrice  = 0;
  std::string scripDesc;
  std::string securityType;

  int32_t     tradeQty     = 0;
  int32_t     pendingQty   = 0;
  Px4         tradePrice   = 0;
  std::string refText;

  uint32_t    nullMask     = 0;
};

inline bool isArenaStringField(FieldId f) noexcept {
  return f == FieldId::TradeNum || f == FieldId::OrderNum;
}

inline bool isFieldNull(const TradeRow& r, FieldId f) noexcept {
  return (r.nullMask & nullBit(f)) != 0;
}

inline void setFieldNull(TradeRow& r, FieldId f, bool isNull = true) noexcept {
  if (isNull) r.nullMask |= nullBit(f);
  else        r.nullMask &= ~nullBit(f);
}

// Returns the numeric representation (or StrId for StringPool fields) of a column.
// Returns 0 for ByteArena fields (use Engine::resolveField() instead).
inline int64_t getFieldI64(const TradeRow& r, FieldId f) noexcept {
  switch (f) {
    case FieldId::InId:         return r.inId;
    case FieldId::SqlDateTime:  return r.sqlDateTime;
    case FieldId::DateTime:     return r.dateTime;
    case FieldId::TradeNum:     return 0; // stored in ByteArena
    case FieldId::OrderNum:     return 0; // stored in ByteArena
    case FieldId::UserId:       return static_cast<int64_t>(r.userId);
    case FieldId::TerminalId:   return static_cast<int64_t>(r.terminalId);
    case FieldId::CtclId:       return static_cast<int64_t>(r.ctclId);
    case FieldId::AlgoId:       return static_cast<int64_t>(r.algoId);
    case FieldId::AccountCode:  return static_cast<int64_t>(r.accountCode);
    case FieldId::MemberCode:   return static_cast<int64_t>(r.memberCode);
    case FieldId::ScripCode:    return static_cast<int64_t>(r.scripCode);
    case FieldId::Exchange:     return static_cast<int64_t>(r.exchange);
    case FieldId::OptType:      return static_cast<int64_t>(r.optType);
    case FieldId::ExpiryDate:   return static_cast<int64_t>(r.expiryDate);
    case FieldId::StrikePrice:  return r.strikePrice;
    case FieldId::ScripDesc:    return static_cast<int64_t>(r.scripDesc);
    case FieldId::BuySellFlag:  return static_cast<int64_t>(r.buySellFlag);
    case FieldId::TradeQty:     return static_cast<int64_t>(r.tradeQty);
    case FieldId::TradePrice:   return r.tradePrice;
    case FieldId::MainTradeId:  return static_cast<int64_t>(r.mainTradeId);
    case FieldId::SecurityType: return static_cast<int64_t>(r.securityType);
    case FieldId::RefText:      return static_cast<int64_t>(r.refText);
    case FieldId::PendingQty:   return static_cast<int64_t>(r.pendingQty);
    case FieldId::CustomId:     return static_cast<int64_t>(r.customId);
    default:                    return 0;
  }
}

} // namespace trades
} // namespace rms
