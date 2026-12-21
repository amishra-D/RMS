#include "engine.hpp"

#include <unordered_set>

namespace rms {
namespace trades {

void Engine::setGroupDealers(GroupId groupId, const std::vector<DealerId>& dealers) {
  std::vector<DealerId>        uniqueVec;
  std::unordered_set<DealerId> uniqueSet;
  uniqueVec.reserve(dealers.size());
  for (DealerId d : dealers) {
    if (uniqueSet.insert(d).second) {
      uniqueVec.push_back(d);
    }
  }
  groupDealersVec_[groupId] = std::move(uniqueVec);
  groupDealersSet_[groupId] = std::move(uniqueSet);
}

void Engine::reserve(size_t expectedRows) {
  rows_.reserve(expectedRows);
  rowByInId_.reserve(expectedRows);
}

bool Engine::onTrade(const TradeInput& in) {
  // Fast duplicate rejection before interning strings.
  if (hasAnyRow_ && in.inId <= maxInId_) {
    if (rowByInId_.find(in.inId) != rowByInId_.end()) {
      ++stats_.duplicateTrades;
      return false;
    }
  }

  TradeRow r;
  r.inId         = in.inId;
  r.sqlDateTime  = in.sqlDateTime;
  r.dateTime     = in.dateTime;
  r.tradeNum     = pool_.intern(in.tradeNum);
  r.orderNum     = pool_.intern(in.orderNum);
  r.mainTradeId  = pool_.intern(in.mainTradeId);
  r.customId     = pool_.intern(in.customId);
  r.userId       = in.userId;
  r.accountCode  = in.accountCode;
  r.terminalId   = pool_.intern(in.terminalId);
  r.ctclId       = pool_.intern(in.ctclId);
  r.algoId       = pool_.intern(in.algoId);
  r.memberCode   = pool_.intern(in.memberCode);
  r.scripCode    = in.scripCode;
  r.exchange     = in.exchange;
  r.optType      = in.optType;
  r.buySellFlag  = in.buySellFlag;
  r.expiryDate   = in.expiryDate;
  r.strikePrice  = in.strikePrice;
  r.scripDesc    = pool_.intern(in.scripDesc);
  r.securityType = pool_.intern(in.securityType);
  r.tradeQty     = in.tradeQty;
  r.pendingQty   = in.pendingQty;
  r.tradePrice   = in.tradePrice;
  r.refText      = pool_.intern(in.refText);
  r.nullMask     = in.nullMask;

  return onTrade(r);
}

bool Engine::onTrade(const TradeRow& row) {
  if (hasAnyRow_ && row.inId <= maxInId_) {
    if (rowByInId_.find(row.inId) != rowByInId_.end()) {
      ++stats_.duplicateTrades;
      return false;
    }
  }

  // Track whether (dateTime, inId) stays non-decreasing so the default-sort
  // fast path can safely skip scanning older pages.
  if (hasAnyRow_) {
    if (row.dateTime < lastDateTime_ ||
        (row.dateTime == lastDateTime_ && row.inId < maxInId_) ||
        isFieldNull(row, FieldId::DateTime)) {
      dateTimeMonotonic_ = false;
      ++stats_.outOfOrderDates;
    }
  } else if (isFieldNull(row, FieldId::DateTime)) {
    dateTimeMonotonic_ = false;
  }

  const uint32_t idx = static_cast<uint32_t>(rows_.size());
  rows_.push_back(row);
  rowByInId_.emplace(row.inId, idx);

  if (!hasAnyRow_ || row.inId > maxInId_) {
    maxInId_ = row.inId;
  }
  if (!hasAnyRow_ || row.dateTime >= lastDateTime_) {
    lastDateTime_ = row.dateTime;
  }
  hasAnyRow_ = true;

  // Append to secondary posting lists
  byDealer_[row.userId].push_back(idx);
  byBroker_[row.accountCode].push_back(idx);
  byExch_[row.exchange].push_back(idx);
  byScrip_[row.scripCode].push_back(idx);

  ++stats_.appliedTrades;
  return true;
}

bool Engine::allowRole(const TradeRow& r,
                       UserRole role,
                       uint32_t userCode,
                       const std::unordered_set<DealerId>* groupSet) const {
  switch (role) {
    case UserRole::Broker:
      return r.accountCode == userCode;
    case UserRole::Dealer:
      return r.userId == userCode;
    case UserRole::Group:
      return groupSet != nullptr && groupSet->find(r.userId) != groupSet->end();
    default:
      // Admin / SuperAdmin / any other role is unscoped (matches GetAllTrades_V3)
      return true;
  }
}

} // namespace trades
} // namespace rms
