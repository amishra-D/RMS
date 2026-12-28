#pragma once

#include "../types/types.hpp"
#include "events.hpp"
#include "rows.hpp"

#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace rms {
namespace trades {

// Maps real SQL string codes (UserID, AccountCode, ScripCode, Exchange, GroupCode)
// to compact integer IDs required by Engine. ID 0 is reserved for empty/NULL.
// Owned exclusively by the consumer / Engine thread (no internal locks).
class CodeMapper {
public:
  uint32_t getOrAdd(const std::string& code) {
    if (code.empty()) return 0;
    auto it = toId_.find(code);
    if (it != toId_.end()) return it->second;
    const uint32_t id = static_cast<uint32_t>(names_.size());
    names_.push_back(code);
    toId_.emplace(names_.back(), id);
    return id;
  }

  uint32_t find(const std::string& code) const {
    auto it = toId_.find(code);
    return it != toId_.end() ? it->second : 0;
  }

  const std::string& name(uint32_t id) const {
    return id < names_.size() ? names_[id] : names_[0];
  }

  size_t size() const { return names_.size() - 1; }

private:
  std::vector<std::string>                  names_{""};
  std::unordered_map<std::string, uint32_t> toId_;
};

// Raw string-coded group -> dealers entry (Config_DealerMap).
// Shared across transport adapters (ODBC, Redpanda, etc.).
struct RawGroupDealers {
  std::string              groupCode;
  std::vector<std::string> dealers;
};

// Converts a self-contained TradeEvent (raw SQL codes + Px6 prices) into
// Engine's TradeInput (integer IDs + Px4 prices) on the consumer thread.
// Lives outside sql_poller.hpp so Redpanda / Aeron adapters reuse it with zero ODBC deps.
inline TradeInput tradeEventToInput(const TradeEvent& ev,
                                    CodeMapper& dealers,
                                    CodeMapper& brokers,
                                    CodeMapper& exchanges,
                                    CodeMapper& scrips) {
  TradeInput in;
  in.inId         = ev.inId;
  in.seqNo        = ev.seqNo;
  in.sqlDateTime  = ev.sqlDateTime;
  in.dateTime     = ev.dateTime;
  in.nullMask     = ev.nullMask;
  in.optType      = ev.optType;
  in.buySellFlag  = ev.buySellFlag;
  in.expiryDate   = ev.expiryDate;
  in.strikePrice  = px6ToPx4(ev.strikePrice);
  in.tradePrice   = px6ToPx4(ev.tradePrice);
  in.tradeQty     = ev.tradeQty;
  in.pendingQty   = ev.pendingQty;

  in.userId       = (ev.nullMask & nullBit(FieldId::UserId))      ? 0 : dealers.getOrAdd(ev.userId);
  in.accountCode  = (ev.nullMask & nullBit(FieldId::AccountCode)) ? 0 : brokers.getOrAdd(ev.accountCode);
  in.scripCode    = (ev.nullMask & nullBit(FieldId::ScripCode))   ? 0 : scrips.getOrAdd(ev.scripCode);
  in.exchange     = (ev.nullMask & nullBit(FieldId::Exchange))    ? 0 : static_cast<ExchId>(exchanges.getOrAdd(ev.exchange));

  in.tradeNum     = ev.tradeNum;
  in.orderNum     = ev.orderNum;
  in.terminalId   = ev.terminalId;
  in.ctclId       = ev.ctclId;
  in.algoId       = ev.algoId;
  in.memberCode   = ev.memberCode;
  in.scripDesc    = ev.scripDesc;
  in.securityType = ev.securityType;
  in.refText      = ev.refText;

  if (!(ev.nullMask & nullBit(FieldId::MainTradeId))) {
    in.mainTradeId = std::to_string(ev.mainTradeId);
  }
  if (!(ev.nullMask & nullBit(FieldId::CustomId))) {
    in.customId = std::to_string(ev.customId);
  }
  return in;
}

} // namespace trades
} // namespace rms
