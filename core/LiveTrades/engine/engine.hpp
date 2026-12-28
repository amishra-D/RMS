#pragma once

#include "../rows/byte_arena.hpp"
#include "../rows/rows.hpp"
#include "../rows/string_pool.hpp"
#include "../types/types.hpp"
#include "query_service.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rms {
namespace trades {

struct EngineStats {
  uint64_t appliedTrades   = 0;
  uint64_t duplicateTrades = 0;
  uint64_t outOfOrderDates = 0;
  uint64_t sessionResets   = 0;
};

// Single-writer, append-only trade blotter engine backing [Friskit].[GetAllTrades_V3]
// (maps to Ophix c-query in the Services Zone).
//
// Design:
//   - Rows live in non-reallocating 256k-row slabs (old rows never move on append).
//   - Repeating strings live in StringPool (pool_); unique TradeNum/OrderNum live in
//     ByteArena (arena_) — cutting 5M-row RAM by ~1-2 GB.
//   - publishedCount_ / publishedSeqNo_ provide consistent snapshot watermarks for
//     queryTrades() and WS/terminal Snapshot+Delta sync.
//   - queryTrades() uses O(log N) binary search on the monotonic fast path (both FWD
//     and BWD) and O(N log Limit) bounded heap on arbitrary filters/sorts.
class Engine {
public:
  static constexpr uint32_t kSlabShift = 18;                 // 262,144 rows per slab
  static constexpr uint32_t kSlabSize  = 1u << kSlabShift;
  static constexpr uint32_t kSlabMask  = kSlabSize - 1u;

  Engine() = default;

  // --- Warmup / Configuration ---
  void setGroupDealers(GroupId groupId, const std::vector<DealerId>& dealers);
  void reserve(size_t expectedRows);

  // --- Write Path (engine/engine.cpp) ---
  // Appends a pre-interned row. Returns false if duplicate inID.
  bool onTrade(const TradeRow& row);
  // Convenience overload: interns repeating strings into pool_, stores
  // TradeNum/OrderNum in arena_, and appends.
  bool onTrade(const TradeInput& in);

  StrId      internString(const std::string& s) { return pool_.intern(s); }
  ArenaSlice appendArena(std::string_view s) { return arena_.append(s); }

  // --- Lifecycle / Cold-Path Coordination ---
  void    setColdPersistedInId(int64_t inId) noexcept { coldPersistedInId_.store(inId, std::memory_order_release); }
  int64_t coldPersistedInId() const noexcept { return coldPersistedInId_.load(std::memory_order_acquire); }

  // EOD session reset: clears all rows, arena, string pool, and indexes.
  // Caller must ensure no readers are executing and cold persistence has committed.
  void resetSession();

  // --- Read Path (engine/query_service.cpp) ---
  TradePage queryTrades(const TradeQuery& q) const;

  // Collects row indices with seqNo > lastSeqNo in ascending order (for live WS delta push).
  size_t readSince(uint64_t lastSeqNo, std::vector<uint32_t>& out, size_t maxCount = 1000) const;

  // --- Accessors / Output Hydration ---
  const TradeRow& row(uint32_t idx) const noexcept {
    return slabs_[idx >> kSlabShift][idx & kSlabMask];
  }
  const std::string& resolveString(StrId id) const { return pool_.get(id); }
  std::string_view   resolveField(const TradeRow& r, FieldId f) const noexcept;

  const StringPool&  strings() const noexcept { return pool_; }
  const ByteArena&   arena() const noexcept { return arena_; }
  size_t             size() const noexcept { return static_cast<size_t>(rowCount_); }
  uint32_t           publishedCount() const noexcept { return publishedCount_.load(std::memory_order_acquire); }
  uint64_t           publishedSeqNo() const noexcept { return publishedSeqNo_.load(std::memory_order_acquire); }
  int64_t            hotMinDateTime() const noexcept { return hasAnyRow_ ? hotMinDateTime_ : 0; }
  int64_t            hotMinInId() const noexcept { return hasAnyRow_ ? hotMinInId_ : 0; }
  int64_t            maxInId() const noexcept { return maxInId_; }
  const EngineStats& stats() const noexcept { return stats_; }
  bool               isDateTimeMonotonic() const noexcept { return dateTimeMonotonic_; }

private:
  using PostingList = std::vector<uint32_t>;

  TradeRow& mutableRow(uint32_t idx) noexcept {
    return slabs_[idx >> kSlabShift][idx & kSlabMask];
  }
  uint32_t allocateRowSlot();

  bool allowRole(const TradeRow& r,
                 UserRole role,
                 uint32_t userCode,
                 const std::unordered_set<DealerId>* groupSet) const;

  EngineStats stats_;
  StringPool  pool_;
  ByteArena   arena_;

  // Main non-reallocating append-only row store (262,144 rows per slab).
  std::vector<std::unique_ptr<TradeRow[]>> slabs_;
  uint32_t rowCount_ = 0;

  // Snapshot publication watermarks (updated with release semantics after index append).
  std::atomic<uint32_t> publishedCount_{0};
  std::atomic<uint64_t> publishedSeqNo_{0};
  std::atomic<int64_t>  coldPersistedInId_{0};

  // Idempotency & hot-window bounds
  int64_t  maxInId_           = -1;
  int64_t  hotMinInId_        = 0;
  int64_t  hotMinDateTime_    = 0;
  bool     hasAnyRow_         = false;
  bool     dateTimeMonotonic_ = true;
  int64_t  lastDateTime_      = 0;
  uint64_t nextAutoSeq_       = 1;
  std::unordered_map<int64_t, uint32_t, IntHash64> rowByInId_;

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
