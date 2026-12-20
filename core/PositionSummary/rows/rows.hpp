#pragma once

#include "../types/types.hpp"

#include <cstdint>
#include <vector>

namespace rms {

// ---------------------------------------------------------------------------
// Reference / Market Data Entries
// ---------------------------------------------------------------------------
struct Instrument {                  // one per (exch, symbol, expiry, strike, opt)
  ExchId     exch       = 0;
  SymbolId   symbolId   = 0;
  int32_t    expiryDays = 0;
  Px4        strike4    = 0;
  OptType    optType    = OptType::None;
  CurrencyId currency   = 0;         // INR/USD (include in key if multi-ccy per contract)
  Px4        ltp        = 0;         // updated by market data ticks
  int64_t    multiplier = 1;         // Config_AssetParam multiplier
  bool       dirty      = false;     // true when awaiting coalesced flushDirty()
  std::vector<uint32_t> bases;       // BaseRow indices depending on this LTP
};

struct FxEntry {                     // one per CurrencyId (base currency rate = kRateOne)
  Rate6 rate6 = kRateOne;            // currency -> base currency x 10^6
  bool  dirty = false;
  std::vector<uint32_t> bases;       // BaseRow indices settled in this currency
};

// ---------------------------------------------------------------------------
// Core Position Rows (Hot Path)
// ---------------------------------------------------------------------------
struct BaseRow {                     // one per (dealer, broker, instrument)
  DealerId dealer = 0;
  BrokerId broker = 0;
  InstrId  instr  = 0;

  int32_t oBQty = 0;
  int32_t oSQty = 0;
  int32_t bQty  = 0;
  int32_t sQty  = 0;

  // Unmultiplied notional (qty * price4, scale 10^4, exact).
  // Multiplier is applied in calc::derive() so BuyAvg/SellAvg stay exact
  // and live Config_AssetParam multiplier updates take effect immediately.
  Val4 oBVal = 0;
  Val4 oSVal = 0;
  Val4 bVal  = 0;
  Val4 sVal  = 0;

  // Last contributed values (signed Cents) used for O(1) delta propagation
  Cents lastMtm     = 0;
  Cents lastExp     = 0;
  Cents lastMtmBase = 0;
  Cents lastExpBase = 0;

  int64_t lastUpdateTime = 0;

  // Pre-cached target row indexes (zero hashing during refresh)
  uint32_t dealerPos = kInvalidIdx;
  uint32_t brokerPos = kInvalidIdx;
  uint32_t dealerSum = kInvalidIdx;
  uint32_t brokerSum = kInvalidIdx;
};

// Used for DealerPosition and BrokerPosition (keyed by (entity, instr)).
// All monetary sums remain SIGNED; averages are computed lazily at snapshot time.
struct AggRow {
  uint32_t entity = 0;
  InstrId  instr  = 0;

  int32_t oQty = 0;
  int32_t bQty = 0;
  int32_t sQty = 0;
  int32_t nQty = 0;

  Val4 oVal = 0;                     // signed net opening value (scale 10^4, unmultiplied)
  Val4 bVal = 0;
  Val4 sVal = 0;

  Cents mtm      = 0;                // signed SUM(BaseRow.MtM)
  Cents exposure = 0;                // signed SUM(BaseRow.Exposure)
  Cents mtmBase  = 0;                // signed SUM(BaseRow.MtM_BaseCur)
  Cents expBase  = 0;                // signed SUM(BaseRow.Exp_BaseCur)

  int64_t lastUpdateTime = 0;
  bool    dirty          = false;
};

// Read-side materialized row for DealerPosition / BrokerPosition
struct PositionSnapshot {
  uint32_t entity         = 0;
  InstrId  instr          = 0;
  int32_t  opQty          = 0;
  Px4      opPrice        = 0;
  Cents    opValue        = 0;
  int32_t  buyQty         = 0;
  Cents    buyValue       = 0;
  Px4      buyAvg         = 0;
  int32_t  sellQty        = 0;
  Cents    sellValue      = 0;
  Px4      sellAvg        = 0;
  int32_t  netQty         = 0;
  Px4      ltp            = 0;
  Cents    clsValue       = 0;
  Cents    mtm            = 0;
  Cents    mtmBase        = 0;
  Cents    exposure       = 0;
  Cents    expBase        = 0;
  int64_t  lastUpdateTime = 0;
};

// ---------------------------------------------------------------------------
// Margin & Deposit Overlays for LivePosition_*Summary_New2_V2
// ---------------------------------------------------------------------------
struct MarginSummaryRec {            // Margin.Margin_Summary (latest per entity, MsExch)
  bool    hasRow           = false;
  int32_t tradeDate        = 0;      // YYYYMMDD
  int64_t snapshotId       = 0;
  Cents   exposureMargin   = 0;
  Cents   totalReqMaint    = 0;      // mapped to SpanMargin
  Cents   totalMargin      = 0;
  Cents   t1ExposureMargin = 0;
  Cents   t1TotalReqMaint  = 0;      // mapped to T1_SpanMargin
  Cents   t1TotalMargin    = 0;
};

struct EqExpMarginRec {              // Trans_ExpMarginCO (used by NSEEQ)
  Cents exposure    = 0;
  Cents expMargin   = 0;             // SUM(TotalMargin)
  Cents expMarginT1 = 0;             // SUM(ExpMargin_ExpMarginT1)
};

struct DepositRec {                  // Friskit.ExposureLimitFile
  Cents ledgerBalance   = 0;         // OpngPL
  Cents marginDeposits  = 0;         // MarginDeposits
  Cents collateralValue = 0;         // CollateralValue
};

struct SummaryAgg {                  // one per (EntityType, EntityId, ExchId, CurrencyId)
  EntityType entityType = EntityType::Dealer;
  uint32_t   entity     = 0;
  ExchId     exch       = 0;
  CurrencyId currency   = 0;

  // PositionSummary aggregates (SIGNED!) — ABS(SUM(Exposure)) is applied in calc.hpp.
  Cents mtm      = 0;
  Cents exposure = 0;
  Cents mtmBase  = 0;
  Cents expBase  = 0;

  // External overlays joined by LivePosition_*Summary_New2_V2
  MarginSummaryRec marginSummary;    // used when isMarginSummaryExch(exch)
  Cents            spanMargin = 0;   // Trans_SpanMargin (used by NSEEQ)
  EqExpMarginRec   eqExp;            // Trans_ExpMarginCO (used by NSEEQ)
  DepositRec       deposits;         // Friskit.ExposureLimitFile

  int64_t lastUpdateTime = 0;
  bool    dirty          = false;
};

// Exact output schema of LivePosition_BrokerSummary_New2_V2 / LivePosition_Summary_New2_V2
// (and Result Set 1 of [Friskit].[Get_PositionSummary_V2] plus T1_SpanMargin).
struct SummaryRowView {
  EntityType entityType     = EntityType::Dealer;
  BrokerId   brokerId       = 0;
  DealerId   dealerId       = 0;
  ExchId     exch           = 0;
  CurrencyId currency       = 0;

  Cents opngPL         = 0;
  Cents dayPL          = 0;
  Cents netPL          = 0;
  Cents exposure       = 0;
  Cents expMargin      = 0;
  Cents spanMargin     = 0;
  Cents totMargin      = 0;
  Cents marginDeposits = 0;
  Cents shortMargin    = 0;
  Cents t1ExpMrgn      = 0;
  Cents t1TotMrgn      = 0;
  Cents t1ShortMargin  = 0;
  Cents t1SpanMargin   = 0;
};

struct SummaryTotals {               // Result Set 3 of [Friskit].[Get_PositionSummary_V2]
  int64_t totalRecords        = 0;
  Cents   totalOpngPL         = 0;
  Cents   totalDayPL          = 0;
  Cents   totalNetPL          = 0;
  Cents   totalExposure       = 0;
  Cents   totalExpMargin      = 0;
  Cents   totalSpanMargin     = 0;
  Cents   totalTotMargin      = 0;
  Cents   totalMarginDeposits = 0;
  Cents   totalShortMargin    = 0;
  Cents   totalT1ExpMrgn      = 0;
  Cents   totalT1TotMrgn      = 0;
  Cents   totalT1ShortMargin  = 0;
  Cents   totalT1SpanMargin   = 0;
};

} // namespace rms
