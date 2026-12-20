#pragma once

#include "../rows/events.hpp"
#include "../types/types.hpp"

#include <cstdint>
#include <unordered_map>

namespace rms {

// Tracks per-source monotonic feed sequence gaps and per-(sourceId, tradeId)
// versioned trade history for exact idempotency, amends, and cancels.
class TradeDeduplicator {
public:
  struct AppliedTrade {
    uint32_t version   = 0;
    bool     isCancel  = false;
    bool     isOpenPos = false;
    bool     isBuy     = true;
    uint32_t baseIdx   = kInvalidIdx;
    int32_t  qty       = 0;
    Val4     val4      = 0;
  };

  // Returns number of missing sequence numbers detected (0 if contiguous or first seen).
  uint64_t trackSeq(SourceId sourceId, uint64_t seqNo) {
    if (seqNo == 0) return 0;
    uint64_t gap = 0;
    auto it = lastSeqBySource_.find(sourceId);
    if (it != lastSeqBySource_.end()) {
      if (seqNo > it->second + 1) gap = seqNo - it->second - 1;
      if (seqNo > it->second) it->second = seqNo;
    } else {
      lastSeqBySource_.emplace(sourceId, seqNo);
    }
    return gap;
  }

  // Returns pointer to previously applied version if any (nullptr if brand new).
  const AppliedTrade* find(SourceId sourceId, uint64_t tradeId) const {
    auto it = seen_.find(TradeKey{sourceId, tradeId});
    return it != seen_.end() ? &it->second : nullptr;
  }

  void record(SourceId sourceId, uint64_t tradeId, const AppliedTrade& rec) {
    seen_[TradeKey{sourceId, tradeId}] = rec;
  }

private:
  struct TradeKey {
    SourceId sourceId;
    uint64_t tradeId;
    bool operator==(const TradeKey& o) const {
      return sourceId == o.sourceId && tradeId == o.tradeId;
    }
  };
  struct TradeKeyHash {
    size_t operator()(const TradeKey& k) const {
      return static_cast<size_t>(KeyHash::mix(k.sourceId) ^ KeyHash::mix(k.tradeId));
    }
  };

  std::unordered_map<TradeKey, AppliedTrade, TradeKeyHash> seen_;
  std::unordered_map<SourceId, uint64_t>                   lastSeqBySource_;
};

} // namespace rms
