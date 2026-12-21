#pragma once

#include "../rows/rows.hpp"
#include "../rows/string_pool.hpp"
#include "../types/types.hpp"
#include "query_service.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rms {
namespace trades {

struct EngineStats {
  uint64_t appliedTrades   = 0;
  uint64_t duplicateTrades = 0;
  uint64_t outOfOrderDates = 0;
};

// Single-writer, append-only trade blotter engine backing [Friskit].[GetAllTrades_V3].
//
// Design:
//   - Rows live contiguously in rows_ with variable-length strings interned in pool_.
//   - Secondary posting lists (byDealer_, byBroker_, byExch_, byScrip_) store rowIdx
//     values naturally ordered by ingestion (inID ASC when replayed in order).
//   - queryTrades() picks the smallest candidate list, counts TotalRecords before the
//     cursor seek, uses an O(1) count / reverse-scan fast path when possible, and falls
//     back to an O(N log Limit) bounded heap for arbitrary filters/sorts.
class Engine {
public:
  Engine() = default;

  // --- Warmup / Configuration ---
  void setGroupDealers(GroupId groupId, const std::vector<DealerId>& dealers);
  void reserve(size_t expectedRows);

  // --- Write Path (engine/engine.cpp) ---
  // Appends a pre-interned row. Returns false if duplicate inID.
  bool onTrade(const TradeRow& row);
  // Convenience overload: interns string columns into pool_ and appends.
  bool onTrade(const TradeInput& in);

  StrId internString(const std::string& s) { return pool_.intern(s); }

  // --- Read Path (engine/query_service.cpp) ---
  TradePage queryTrades(const TradeQuery& q) const;

  // --- Accessors / Output Hydration ---
  const TradeRow&              row(uint32_t idx) const { return rows_[idx]; }
  const std::string&           resolveString(StrId id) const { return pool_.get(id); }
  const StringPool&            strings() const { return pool_; }
  const std::vector<TradeRow>& rows() const { return rows_; }
  size_t                       size() const { return rows_.size(); }
  const EngineStats&           stats() const { return stats_; }
  bool                         isDateTimeMonotonic() const { return dateTimeMonotonic_; }

private:
  using PostingList = std::vector<uint32_t>;

  bool allowRole(const TradeRow& r,
                 UserRole role,
                 uint32_t userCode,
                 const std::unordered_set<DealerId>* groupSet) const;

  EngineStats stats_;
  StringPool  pool_;

  // Main contiguous append-only row store
  std::vector<TradeRow> rows_;

  // Idempotency by inID (fast monotonic check + map fallback for out-of-order replay)
  int64_t                                             maxInId_          = -1;
  bool                                                hasAnyRow_        = false;
  bool                                                dateTimeMonotonic_= true;
  int64_t                                             lastDateTime_     = 0;
  std::unordered_map<int64_t, uint32_t, IntHash64>    rowByInId_;

  // Secondary posting lists (row indices)
  std::unordered_map<DealerId, PostingList, IntHash64> byDealer_;
  std::unordered_map<BrokerId, PostingList, IntHash64> byBroker_;
  std::unordered_map<ExchId,   PostingList, IntHash64> byExch_;
  std::unordered_map<ScripId,  PostingList, IntHash64> byScrip_;

  // Role scope: Config_DealerMap (GroupCode -> distinct DealerCodes)
  std::unordered_map<GroupId, std::vector<DealerId>, IntHash64>        groupDealersVec_;
  std::unordered_map<GroupId, std::unordered_set<DealerId>, IntHash64> groupDealersSet_;
};

} // namespace trades
} // namespace rms
