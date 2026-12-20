#pragma once

#include "../types/fixed_math.hpp"
#include "rows.hpp"

#include <cstdint>
#include <limits>

namespace rms {
namespace calc {

struct Derived {
  int32_t nQty    = 0;
  Cents   mtm     = 0;
  Cents   exp     = 0;
  Cents   mtmBase = 0;
  Cents   expBase = 0;
};

// Signed 128-bit safe ((nQty * ltp - costVal4) * mult) / 100 rounded half-away-from-zero.
inline Cents computePnlCents(int32_t nQty, Px4 ltp, Val4 costVal4, int64_t mult) {
#if defined(__SIZEOF_INT128__)
  const __int128    cls4  = static_cast<__int128>(nQty) * static_cast<__int128>(ltp);
  const __int128    prod  = (cls4 - static_cast<__int128>(costVal4)) * static_cast<__int128>(mult);
  const bool        neg   = prod < 0;
  const __uint128_t mag   = neg ? static_cast<__uint128_t>(-prod) : static_cast<__uint128_t>(prod);
  const __uint128_t q     = (mag + 50U) / 100U;
  const uint64_t    clamp = (q > static_cast<__uint128_t>(std::numeric_limits<int64_t>::max()))
                                ? static_cast<uint64_t>(std::numeric_limits<int64_t>::max())
                                : static_cast<uint64_t>(q);
  return detail::clampToI64(clamp, neg);
#else
  const bool         clsNeg = (nQty < 0) ^ (ltp < 0);
  const detail::U128 clsMag = detail::mulU64(detail::absToU64(nQty), detail::absToU64(ltp));
  const bool         subNeg = (costVal4 >= 0); // adding -costVal4
  const detail::U128 subU{0ULL, detail::absToU64(costVal4)};

  bool         diffNeg = false;
  detail::U128 diffMag{0ULL, 0ULL};
  if (clsNeg == subNeg) {
    diffNeg = clsNeg;
    diffMag = detail::addU128Full(clsMag, subU);
  } else if (detail::cmpU128(clsMag, subU) >= 0) {
    diffNeg = clsNeg;
    diffMag = detail::subU128(clsMag, subU);
  } else {
    diffNeg = subNeg;
    diffMag = detail::subU128(subU, clsMag);
  }

  const bool     outNeg = diffNeg ^ (mult < 0);
  const uint64_t uMult  = detail::absToU64(mult);
  if (diffMag.hi == 0) {
    const detail::U128 prod = detail::addU128(detail::mulU64(diffMag.lo, uMult), 50ULL);
    return detail::clampToI64(detail::divU128ByU64(prod, 100ULL), outNeg);
  }
  const uint64_t     scaled = detail::divU128ByU64(detail::addU128(diffMag, 50ULL), 100ULL);
  const detail::U128 prod   = detail::mulU64(scaled, uMult);
  return detail::clampToI64(prod.hi ? std::numeric_limits<uint64_t>::max() : prod.lo, outNeg);
#endif
}

inline Derived derive(const BaseRow& b, const Instrument& in, Rate6 fxRate6) {
  Derived d;
  d.nQty = (b.oBQty - b.oSQty) + b.bQty - b.sQty;

  const Val4 costVal4 = (b.oBVal - b.oSVal) + (b.bVal - b.sVal);
  d.mtm = computePnlCents(d.nQty, in.ltp, costVal4, in.multiplier);
  // Signed exposure (ABS is applied at summary level AFTER summing across rows).
  d.exp = mul3DivRoundHalfAway(d.nQty, in.ltp, in.multiplier, 100LL);

  d.mtmBase = applyRate(d.mtm, fxRate6);
  d.expBase = applyRate(d.exp, fxRate6);
  return d;
}

inline Cents clampNonNeg(Cents v) { return v < 0 ? 0 : v; }

inline Cents absCents(Cents v) {
  if (v >= 0) return v;
  return v == std::numeric_limits<Cents>::min()
             ? std::numeric_limits<Cents>::max()
             : -v;
}

inline Cents computeShortMargin(Cents deposits, Cents required) {
  return deposits >= required ? 0 : (deposits - required);
}

// Exact SQL-parity view computation for LivePosition_BrokerSummary_New2_V2
// and LivePosition_Summary_New2_V2.
inline SummaryRowView computeSummaryView(const SummaryAgg& s,
                                         int32_t           exchMaxTradeDate,
                                         const CalcConfig& cfg) {
  SummaryRowView out;
  out.entityType = s.entityType;
  if (s.entityType == EntityType::Broker) {
    out.brokerId = s.entity;
  } else {
    out.dealerId = s.entity;
  }
  out.exch     = s.exch;
  out.currency = s.currency;

  const Cents opngPL   = s.deposits.ledgerBalance;
  const Cents dayPL    = s.mtm;
  const Cents deposits = s.deposits.marginDeposits + s.deposits.collateralValue;

  out.opngPL         = opngPL;
  out.dayPL          = dayPL;
  out.netPL          = opngPL + dayPL;
  out.marginDeposits = deposits;

  const Cents absExp         = absCents(s.exposure);
  const Rate6 fallbackRate   = usesNseFitiskRate(s.exch)
                                   ? cfg.rates.expMarginNse
                                   : cfg.rates.expMarginIfsc;
  const Cents fallbackMargin = applyRate(absExp, fallbackRate);

  Cents t1ShortTot = 0;

  if (isMarginSummaryExch(s.exch)) {
    out.exposure = absExp;
    // Freshness gate: Margin.Margin_Summary row counts ONLY if on exchange's newest TradeDate.
    const bool fresh = s.marginSummary.hasRow &&
                       (s.marginSummary.tradeDate == exchMaxTradeDate);
    out.expMargin    = fresh ? clampNonNeg(s.marginSummary.exposureMargin)   : 0;
    out.spanMargin   = fresh ? clampNonNeg(s.marginSummary.totalReqMaint)    : 0;
    out.totMargin    = fresh ? clampNonNeg(s.marginSummary.totalMargin)      : 0;
    out.t1ExpMrgn    = fresh ? clampNonNeg(s.marginSummary.t1ExposureMargin) : 0;
    out.t1SpanMargin = fresh ? clampNonNeg(s.marginSummary.t1TotalReqMaint)  : 0;
    out.t1TotMrgn    = fresh ? clampNonNeg(s.marginSummary.t1TotalMargin)    : 0;
    t1ShortTot       = out.t1TotMrgn;
  } else if (isNseEqExch(s.exch)) {
    const Cents eqSpan  = clampNonNeg(s.spanMargin);
    const Cents expM    = s.eqExp.expMargin;
    const Cents eqT1Exp = (s.eqExp.expMarginT1 > 0) ? s.eqExp.expMarginT1 : expM;

    out.exposure     = s.eqExp.exposure;
    out.expMargin    = expM;
    out.spanMargin   = eqSpan;
    out.totMargin    = expM + eqSpan;
    out.t1ExpMrgn    = eqT1Exp;
    out.t1SpanMargin = eqSpan;
    out.t1TotMrgn    = eqT1Exp + eqSpan;

    t1ShortTot = cfg.strictSqlT1ShortFallback
                     ? ((s.eqExp.expMarginT1 > 0 ? s.eqExp.expMarginT1 : 0) + eqSpan)
                     : out.t1TotMrgn;
  } else {
    out.exposure     = absExp;
    out.expMargin    = fallbackMargin;
    out.spanMargin   = 0;
    out.totMargin    = fallbackMargin;
    out.t1ExpMrgn    = fallbackMargin;
    out.t1SpanMargin = 0;
    out.t1TotMrgn    = fallbackMargin;
    t1ShortTot       = fallbackMargin;
  }

  out.shortMargin   = computeShortMargin(deposits, out.totMargin);
  out.t1ShortMargin = computeShortMargin(deposits, t1ShortTot);
  return out;
}

inline PositionSnapshot makePositionSnapshot(const AggRow& row, const Instrument& in) {
  PositionSnapshot snap;
  snap.entity         = row.entity;
  snap.instr          = row.instr;
  snap.opQty          = row.oQty;
  snap.opPrice        = (row.oQty != 0) ? divRoundHalfAway(row.oVal, row.oQty) : 0;
  snap.opValue        = mulDivRoundHalfAway(row.oVal, in.multiplier, 100LL);
  snap.buyQty         = row.bQty;
  snap.buyValue       = mulDivRoundHalfAway(row.bVal, in.multiplier, 100LL);
  snap.buyAvg         = (row.bQty != 0) ? divRoundHalfAway(row.bVal, row.bQty) : 0;
  snap.sellQty        = row.sQty;
  snap.sellValue      = mulDivRoundHalfAway(row.sVal, in.multiplier, 100LL);
  snap.sellAvg        = (row.sQty != 0) ? divRoundHalfAway(row.sVal, row.sQty) : 0;
  snap.netQty         = row.nQty;
  snap.ltp            = in.ltp;
  snap.clsValue       = mul3DivRoundHalfAway(row.nQty, in.ltp, in.multiplier, 100LL);
  snap.mtm            = row.mtm;
  snap.mtmBase        = row.mtmBase;
  snap.exposure       = row.exposure;
  snap.expBase        = row.expBase;
  snap.lastUpdateTime = row.lastUpdateTime;
  return snap;
}

inline void addToTotals(SummaryTotals& t, const SummaryRowView& r) {
  t.totalRecords        += 1;
  t.totalOpngPL         += r.opngPL;
  t.totalDayPL          += r.dayPL;
  t.totalNetPL          += r.netPL;
  t.totalExposure       += r.exposure;
  t.totalExpMargin      += r.expMargin;
  t.totalSpanMargin     += r.spanMargin;
  t.totalTotMargin      += r.totMargin;
  t.totalMarginDeposits += r.marginDeposits;
  t.totalShortMargin    += r.shortMargin;
  t.totalT1ExpMrgn      += r.t1ExpMrgn;
  t.totalT1TotMrgn      += r.t1TotMrgn;
  t.totalT1ShortMargin  += r.t1ShortMargin;
  t.totalT1SpanMargin   += r.t1SpanMargin;
}

} // namespace calc
} // namespace rms
