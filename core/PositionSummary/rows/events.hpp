#pragma once

#include "../types/types.hpp"

#include <cstdint>

namespace rms {

// ---------------------------------------------------------------------------
// Inbound Event Contracts (Ingress -> Single-Writer Engine)
// ---------------------------------------------------------------------------
struct TradeEvt {
  SourceId sourceId  = 0;            // exchange/feed namespace for tradeId uniqueness
  uint64_t tradeId   = 0;            // unique within sourceId
  uint64_t seqNo     = 0;            // monotonic feed sequence for gap detection
  uint32_t version   = 1;            // incremented on amend/cancel (higher wins)
  bool     isCancel  = false;        // true = negate previous version contribution
  bool     isOpenPos = false;        // true = opening/BOD leg, false = intraday leg
  bool     isBuy     = true;
  DealerId dealer    = 0;
  BrokerId broker    = 0;
  InstrId  instr     = 0;
  int32_t  qty       = 0;            // positive quantity
  Px4      price4    = 0;            // price x 10^4
  int64_t  timestamp = 0;
};

struct MarginSummaryEvt {
  EntityType entityType       = EntityType::Broker;
  uint32_t   entity           = 0;
  ExchId     exch             = 0;   // canonical Margin_Summary name (MCXCO, NSEFO, ...)
  int32_t    tradeDate        = 0;   // YYYYMMDD
  int64_t    snapshotId       = 0;
  Cents      exposureMargin   = 0;
  Cents      totalReqMaint    = 0;   // mapped to SpanMargin
  Cents      totalMargin      = 0;
  Cents      t1ExposureMargin = 0;
  Cents      t1TotalReqMaint  = 0;   // mapped to T1_SpanMargin
  Cents      t1TotalMargin    = 0;
};

struct SpanMarginEntry {
  EntityType entityType   = EntityType::Broker;
  uint32_t   entity       = 0;
  ExchId     exch         = 0;       // normalized (MCXFO -> MCX, NSE-FO -> NSEFO, etc.)
  Cents      totalReqInit = 0;       // negative entries clamped to 0 per SQL
};

struct EqExpMarginEvt {
  EntityType entityType  = EntityType::Broker;
  uint32_t   entity      = 0;
  ExchId     exch        = 0;
  CurrencyId currency    = 0;
  Cents      exposure    = 0;
  Cents      expMargin   = 0;
  Cents      expMarginT1 = 0;
};

struct DepositEvt {
  EntityType entityType      = EntityType::Broker;
  uint32_t   entity          = 0;
  ExchId     exch            = 0;
  CurrencyId currency        = 0;
  Cents      ledgerBalance   = 0;
  Cents      marginDeposits  = 0;
  Cents      collateralValue = 0;
};

} // namespace rms
