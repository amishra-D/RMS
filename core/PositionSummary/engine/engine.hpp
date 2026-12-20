#pragma once

#include "../access/role_index.hpp"
#include "../margin/margin_store.hpp"
#include "../rows/calc.hpp"
#include "../rows/events.hpp"
#include "../rows/rows.hpp"
#include "trade_dedup.hpp"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace rms {

struct SummaryQuery {
  UserRole   role     = UserRole::Admin;
  uint32_t   userCode = 0;                  // BrokerId / GroupId / DealerId depending on role
  EntityType userType = EntityType::Dealer; // 'B' -> BrokerSummary, 'D' -> DealerSummary
  Segment    segment  = Segment::All;
};

struct EngineStats {
  uint64_t appliedTrades   = 0;
  uint64_t duplicateTrades = 0;
  uint64_t seqGaps         = 0;
  uint64_t ticksApplied    = 0;
  uint64_t ticksSkipped    = 0;
};

// Lean single-writer coordinator. Delegates:
//   - idempotency/seq tracking  -> TradeDeduplicator (engine/trade_dedup.hpp)
//   - role visibility           -> RoleIndex         (access/role_index.hpp)
//   - Margin_Summary / Span     -> MarginOverlayStore(margin/margin_store.hpp)
//   - read/snapshot queries     -> engine/query_service.cpp
//   - external overlay updates  -> engine/overlay_dispatch.cpp
class Engine {
public:
  explicit Engine(const CalcConfig& cfg = CalcConfig{});

  // --- Warmup / Configuration ---
  InstrId registerInstrument(const Instrument& instr);
  void    setCalcConfig(const CalcConfig& cfg);
  void    setFitiskRates(const FitiskRates& rates);
  void    setAssetMultiplier(InstrId instr, int64_t multiplier, int64_t timestamp = 0);
  void    setGroupDealers(GroupId groupId, const std::vector<DealerId>& dealers);
  void    reserve(size_t baseCount, size_t posCount, size_t sumCount);

  // --- Hot-Path Events (engine/engine.cpp) ---
  bool onTrade(const TradeEvt& t);
  bool onTick(InstrId instr, Px4 ltp, int64_t timestamp = 0);
  bool onFxRate(CurrencyId currency, Rate6 rate6, int64_t timestamp = 0);
  void flushDirty();

  // --- External Margin / Deposit Overlays (engine/overlay_dispatch.cpp) ---
  void onMarginSummary(const MarginSummaryEvt& evt);
  void onSpanMarginSnapshot(const std::vector<SpanMarginEntry>& entries);
  void onEqExpMarginSnapshot(const std::vector<EqExpMarginEvt>& entries);
  void onDeposit(const DepositEvt& evt);
  void onDepositsSnapshot(const std::vector<DepositEvt>& entries);

  // --- Read / Snapshot API (engine/query_service.cpp) ---
  void publishSummarySnapshots(std::vector<SummaryRowView>& brokerOut,
                               std::vector<SummaryRowView>& dealerOut) const;
  void buildPositionSnapshots(EntityType entityType,
                              std::vector<PositionSnapshot>& out) const;
  void querySummary(const SummaryQuery& q,
                    std::vector<SummaryRowView>& outRows,
                    SummaryTotals& outTotals) const;

  // --- Accessors / Diagnostics ---
  const EngineStats&             stats()      const { return stats_; }
  int32_t                        exchangeMaxTradeDate(ExchId exch) const;
  const std::vector<BaseRow>&    bases()      const { return bases_; }
  const std::vector<AggRow>&     dealerPos()  const { return dealerPos_; }
  const std::vector<AggRow>&     brokerPos()  const { return brokerPos_; }
  const std::vector<SummaryAgg>& dealerSums() const { return dealerSum_; }
  const std::vector<SummaryAgg>& brokerSums() const { return brokerSum_; }

private:
  struct BaseKey {
    DealerId dealer; BrokerId broker; InstrId instr;
    bool operator==(const BaseKey& o) const {
      return dealer == o.dealer && broker == o.broker && instr == o.instr;
    }
  };
  struct PosKey {
    uint32_t entity; InstrId instr;
    bool operator==(const PosKey& o) const { return entity == o.entity && instr == o.instr; }
  };
  struct SumKey {
    uint32_t entity; ExchId exch; CurrencyId currency;
    bool operator==(const SumKey& o) const {
      return entity == o.entity && exch == o.exch && currency == o.currency;
    }
  };
  struct RowKeyHash {
    size_t operator()(const BaseKey& k) const {
      return static_cast<size_t>(KeyHash::mix(k.dealer) ^
                                 KeyHash::mix(static_cast<uint64_t>(k.broker) << 1) ^
                                 KeyHash::mix(static_cast<uint64_t>(k.instr) << 2));
    }
    size_t operator()(const PosKey& k) const {
      return static_cast<size_t>(KeyHash::mix(k.entity) ^
                                 KeyHash::mix(static_cast<uint64_t>(k.instr) << 1));
    }
    size_t operator()(const SumKey& k) const {
      return static_cast<size_t>(KeyHash::mix(k.entity) ^
                                 KeyHash::mix((static_cast<uint64_t>(k.exch) << 8) | k.currency));
    }
  };

  uint32_t getOrCreateBase(DealerId dealer, BrokerId broker, InstrId instr);
  uint32_t getOrCreatePos(EntityType type, uint32_t entity, InstrId instr);
  uint32_t getOrCreateSum(EntityType type, uint32_t entity, ExchId exch, CurrencyId ccy,
                          bool markPosition);
  FxEntry& ensureFx(CurrencyId ccy);

  void applyTradeLeg(uint32_t baseIdx, bool isOpenPos, bool isBuy,
                     int32_t dQty, Val4 dVal4, int64_t ts);
  void refreshPrice(uint32_t baseIdx, int64_t ts);
  void refreshFxOnly(uint32_t baseIdx, int64_t ts);

  CalcConfig         cfg_;
  EngineStats        stats_;
  TradeDeduplicator  dedup_;
  RoleIndex          roles_;
  MarginOverlayStore margins_;

  // Contiguous row stores (indexed by uint32_t IDs)
  std::vector<Instrument> instr_;
  std::vector<FxEntry>    fx_;
  std::vector<BaseRow>    bases_;
  std::vector<AggRow>     dealerPos_;
  std::vector<AggRow>     brokerPos_;
  std::vector<SummaryAgg> dealerSum_;
  std::vector<SummaryAgg> brokerSum_;
  std::vector<uint8_t>    dealerSumHasPos_;
  std::vector<uint8_t>    brokerSumHasPos_;

  // Dirty queues for coalesced tick / FX flush
  std::vector<InstrId>    dirtyInstrs_;
  std::vector<CurrencyId> dirtyFx_;

  // Cold-path lookup maps (never hit during onTick / refreshPrice)
  std::unordered_map<BaseKey, uint32_t, RowKeyHash> baseIdx_;
  std::unordered_map<PosKey,  uint32_t, RowKeyHash> dealerPosIdx_;
  std::unordered_map<PosKey,  uint32_t, RowKeyHash> brokerPosIdx_;
  std::unordered_map<SumKey,  uint32_t, RowKeyHash> dealerSumIdx_;
  std::unordered_map<SumKey,  uint32_t, RowKeyHash> brokerSumIdx_;
};

} // namespace rms
