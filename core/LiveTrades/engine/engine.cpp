#include "engine.hpp"

#include <algorithm>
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
  const size_t neededSlabs = (expectedRows + kSlabSize - 1) / kSlabSize;
  if (slabs_.capacity() < neededSlabs) {
    slabs_.reserve(neededSlabs);
  }
  rowByInId_.reserve(expectedRows);
}

uint32_t Engine::allocateRowSlot() {
  const uint32_t idx     = rowCount_;
  const size_t   slabIdx = static_cast<size_t>(idx >> kSlabShift);
  if (slabIdx >= slabs_.size()) {
    slabs_.push_back(std::make_unique<TradeRow[]>(kSlabSize));
  }
  ++rowCount_;
  return idx;
}

void Engine::resetSession() {
  const uint64_t resets = stats_.sessionResets + 1;
  stats_ = EngineStats{};
  stats_.sessionResets = resets;

  slabs_.clear();
  rowCount_ = 0;
  arena_.clear();
  pool_ = StringPool{};
  rowByInId_.clear();
  byDealer_.clear();
  byBroker_.clear();
  byExch_.clear();
  byScrip_.clear();

  maxInId_           = -1;
  hotMinInId_        = 0;
  hotMinDateTime_    = 0;
  hasAnyRow_         = false;
  dateTimeMonotonic_ = true;
  lastDateTime_      = 0;
  nextAutoSeq_       = 1;

  publishedCount_.store(0, std::memory_order_release);
  publishedSeqNo_.store(0, std::memory_order_release);
  // Keep coldPersistedInId_ and groupDealersVec_/Set_ across session rollovers.
}

bool Engine::onTrade(const TradeInput& in) {
  // Fast duplicate rejection before interning strings or appending to arena.
  if (hasAnyRow_ && in.inId <= maxInId_) {
    if (rowByInId_.find(in.inId) != rowByInId_.end()) {
      ++stats_.duplicateTrades;
      return false;
    }
  }

  TradeRow r;
  r.inId         = in.inId;
  r.seqNo        = in.seqNo;
  r.sqlDateTime  = in.sqlDateTime;
  r.dateTime     = in.dateTime;
  r.tradeNum     = arena_.append(in.tradeNum);
  r.orderNum     = arena_.append(in.orderNum);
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
  // fast path can safely binary-search and skip scanning older pages.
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

  const uint64_t effectiveSeq = (row.seqNo != 0) ? row.seqNo : nextAutoSeq_++;
  if (effectiveSeq >= nextAutoSeq_) {
    nextAutoSeq_ = effectiveSeq + 1;
  }

  const uint32_t idx = allocateRowSlot();
  TradeRow& dst = mutableRow(idx);
  dst = row;
  dst.seqNo = effectiveSeq;
  rowByInId_.emplace(dst.inId, idx);

  if (!hasAnyRow_) {
    hotMinInId_     = dst.inId;
    hotMinDateTime_ = dst.dateTime;
    maxInId_        = dst.inId;
    lastDateTime_   = dst.dateTime;
    hasAnyRow_      = true;
  } else {
    if (dst.inId < hotMinInId_)          hotMinInId_ = dst.inId;
    if (dst.dateTime < hotMinDateTime_)  hotMinDateTime_ = dst.dateTime;
    if (dst.inId > maxInId_)             maxInId_ = dst.inId;
    if (dst.dateTime >= lastDateTime_)   lastDateTime_ = dst.dateTime;
  }

  // Append to secondary posting lists
  byDealer_[dst.userId].push_back(idx);
  byBroker_[dst.accountCode].push_back(idx);
  byExch_[dst.exchange].push_back(idx);
  byScrip_[dst.scripCode].push_back(idx);

  // Publish row count & sequence watermark after all indexes are updated.
  publishedSeqNo_.store(effectiveSeq, std::memory_order_release);
  publishedCount_.store(rowCount_, std::memory_order_release);

  ++stats_.appliedTrades;
  return true;
}

std::string_view Engine::resolveField(const TradeRow& r, FieldId f) const noexcept {
  if (isFieldNull(r, f)) return std::string_view();
  if (f == FieldId::TradeNum) return arena_.get(r.tradeNum);
  if (f == FieldId::OrderNum) return arena_.get(r.orderNum);
  if (isStringField(f)) {
    const StrId sid = static_cast<StrId>(getFieldI64(r, f));
    return pool_.get(sid);
  }
  return std::string_view();
}

size_t Engine::readSince(uint64_t lastSeqNo, std::vector<uint32_t>& out, size_t maxCount) const {
  out.clear();
  const uint32_t snap = publishedCount_.load(std::memory_order_acquire);
  if (snap == 0 || maxCount == 0) return 0;

  // Walk backward from newest row until seqNo <= lastSeqNo (or maxCount reached).
  for (uint32_t k = snap; k > 0 && out.size() < maxCount; --k) {
    const uint32_t idx = k - 1;
    if (row(idx).seqNo <= lastSeqNo) break;
    out.push_back(idx);
  }
  std::reverse(out.begin(), out.end());
  return out.size();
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
