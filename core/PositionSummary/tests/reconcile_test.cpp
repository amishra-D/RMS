#include "../engine/engine.hpp"

#include <cassert>
#include <cstdio>
#include <vector>

using namespace rms;

static const CurrencyId kINR = 0;
static const CurrencyId kUSD = 1;

static const DealerId kD1 = 101;
static const DealerId kD2 = 102;
static const BrokerId kB1 = 201;
static const BrokerId kB2 = 202;
static const GroupId  kG1 = 301;

static const SummaryRowView* findRow(const std::vector<SummaryRowView>& rows,
                                     EntityType type, uint32_t entity,
                                     ExchId exch, CurrencyId ccy) {
  for (const auto& r : rows) {
    const uint32_t e = (type == EntityType::Broker) ? r.brokerId : r.dealerId;
    if (r.entityType == type && e == entity && r.exch == exch && r.currency == ccy) {
      return &r;
    }
  }
  return nullptr;
}

static void testTradeDeltasAndTickIsolation() {
  Engine eng;
  Instrument in;
  in.exch = static_cast<ExchId>(ExchCode::NSEFO);
  in.symbolId = 1;
  in.currency = kINR;
  in.ltp = 1050000; // 105.0000
  in.multiplier = 1;
  InstrId id = eng.registerInstrument(in);

  // Open long 10 @ 100.0000
  TradeEvt t1;
  t1.sourceId = 1; t1.tradeId = 10; t1.seqNo = 1; t1.version = 1;
  t1.isOpenPos = true; t1.isBuy = true;
  t1.dealer = kD1; t1.broker = kB1; t1.instr = id;
  t1.qty = 10; t1.price4 = 1000000;
  assert(eng.onTrade(t1));

  // Day buy 5 @ 102.0000
  TradeEvt t2 = t1;
  t2.tradeId = 11; t2.seqNo = 2; t2.isOpenPos = false; t2.isBuy = true;
  t2.qty = 5; t2.price4 = 1020000;
  assert(eng.onTrade(t2));

  // Out-of-order older tradeId (9 < 11) must STILL apply (dedup is by (source, tradeId)).
  TradeEvt t0 = t1;
  t0.tradeId = 9; t0.seqNo = 3; t0.isOpenPos = false; t0.isBuy = false;
  t0.qty = 3; t0.price4 = 1050000;
  assert(eng.onTrade(t0));

  // Duplicate trade (same sourceId, tradeId, version) must be rejected.
  assert(!eng.onTrade(t2));

  // Different sourceId with same tradeId=11 must be accepted.
  TradeEvt tOtherSrc = t2;
  tOtherSrc.sourceId = 2; tOtherSrc.seqNo = 1;
  tOtherSrc.qty = 2; tOtherSrc.price4 = 1040000;
  assert(eng.onTrade(tOtherSrc));
  // Cancel tOtherSrc (version 2)
  tOtherSrc.version = 2; tOtherSrc.isCancel = true; tOtherSrc.seqNo = 2;
  assert(eng.onTrade(tOtherSrc));

  // Multiple LTP ticks must NOT corrupt qty/val/avg.
  assert(eng.onTick(id, 1100000)); // 110.0000
  assert(!eng.onTick(id, 1100000)); // unchanged skipped

  std::vector<PositionSnapshot> dpos;
  eng.buildPositionSnapshots(EntityType::Dealer, dpos);
  assert(dpos.size() == 1);
  const auto& p = dpos[0];
  assert(p.opQty == 10 && p.opPrice == 1000000 && p.opValue == 100000);     // 1000.00
  assert(p.buyQty == 5 && p.buyAvg == 1020000 && p.buyValue == 51000);      // 510.00
  assert(p.sellQty == 3 && p.sellAvg == 1050000 && p.sellValue == 31500);   // 315.00
  assert(p.netQty == 12);
  assert(p.clsValue == 132000);  // 12 * 110.00 = 1320.00
  assert(p.mtm == 12500);        // 1320 - (1000 + 510 - 315) = +125.00
  assert(p.exposure == 132000);
  assert(eng.stats().duplicateTrades == 1);
  assert(eng.stats().ticksSkipped == 1);

  // Amend t2 (version 2): buy 5 @ 100.0000 instead of 102.0000 -> MtM improves by +10.00
  t2.version = 2; t2.seqNo = 4; t2.price4 = 1000000;
  assert(eng.onTrade(t2));
  eng.buildPositionSnapshots(EntityType::Dealer, dpos);
  assert(dpos[0].buyAvg == 1000000);
  assert(dpos[0].mtm == 13500); // +135.00
  std::puts("[PASS] testTradeDeltasAndTickIsolation");
}

static void testSignedExposureAndMarginSummaryStaleness() {
  CalcConfig cfg;
  cfg.rates.expMarginNse  = 50000;  // 5%
  cfg.rates.expMarginIfsc = 20000;  // 2%
  Engine eng(cfg);

  Instrument f1;
  f1.exch = static_cast<ExchId>(ExchCode::MCX);
  f1.symbolId = 1; f1.currency = kINR; f1.ltp = 1000000; f1.multiplier = 1;
  Instrument f2 = f1; f2.symbolId = 2;
  InstrId i1 = eng.registerInstrument(f1);
  InstrId i2 = eng.registerInstrument(f2);

  // Long 10 @ 100 (+1000 exposure), Short 6 @ 100 (-600 exposure) => ABS(SUM) = 400.00 (NOT 1600.00!)
  TradeEvt a{1, 1, 1, 1, false, false, true,  kD1, kB1, i1, 10, 1000000, 1};
  TradeEvt b{1, 2, 2, 1, false, false, false, kD1, kB1, i2,  6, 1000000, 2};
  assert(eng.onTrade(a));
  assert(eng.onTrade(b));

  // Margin arrives using canonical MCXCO (mapped from MCX).
  // B1 gets TradeDate 20261218, negative Span clamped to 0.
  MarginSummaryEvt m1;
  m1.entityType = EntityType::Broker; m1.entity = kB1;
  m1.exch = static_cast<ExchId>(ExchCode::MCXCO);
  m1.tradeDate = 20261218; m1.snapshotId = 1;
  m1.exposureMargin = 10000; m1.totalReqMaint = -500; m1.totalMargin = 10000;
  m1.t1ExposureMargin = 12000; m1.t1TotalReqMaint = 3000; m1.t1TotalMargin = 15000;
  eng.onMarginSummary(m1);

  // Deposit arrives for B1 MCX INR
  DepositEvt dep{EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::MCX), kINR, 5000, 4000, 2000};
  eng.onDeposit(dep); // opngPL=50.00, deposits=60.00

  std::vector<SummaryRowView> bsum, dsum;
  eng.publishSummarySnapshots(bsum, dsum);
  const auto* r1 = findRow(bsum, EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::MCX), kINR);
  assert(r1 != nullptr);
  assert(r1->exposure == 40000);       // ABS(1000 - 600) = 400.00
  assert(r1->expMargin == 10000);
  assert(r1->spanMargin == 0);         // negative clamped to 0
  assert(r1->totMargin == 10000);
  assert(r1->marginDeposits == 6000);
  assert(r1->shortMargin == -4000);    // 60 - 100 = -40.00
  assert(r1->t1ShortMargin == -9000);  // 60 - 150 = -90.00
  assert(r1->t1SpanMargin == 3000);

  // Another broker B2 gets a NEWER TradeDate (20261219) on MCXCO -> B1's 20261218 row becomes STALE => 0!
  MarginSummaryEvt m2 = m1;
  m2.entity = kB2; m2.tradeDate = 20261219; m2.snapshotId = 1;
  eng.onMarginSummary(m2);

  eng.publishSummarySnapshots(bsum, dsum);
  r1 = findRow(bsum, EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::MCX), kINR);
  assert(r1->expMargin == 0 && r1->totMargin == 0 && r1->shortMargin == 0 && r1->t1TotMrgn == 0);
  std::puts("[PASS] testSignedExposureAndMarginSummaryStaleness");
}

static void testNseEqAndFallbackRules() {
  CalcConfig cfg;
  cfg.rates.expMarginNse  = 50000;  // 5%
  cfg.rates.expMarginIfsc = 20000;  // 2%
  cfg.strictSqlT1ShortFallback = true;
  Engine eng(cfg);

  Instrument eq, ifsc, bseeq;
  eq.exch    = static_cast<ExchId>(ExchCode::NSEEQ);   eq.currency = kINR; eq.ltp = 1000000;
  ifsc.exch  = static_cast<ExchId>(ExchCode::NSEIFSC); ifsc.currency = kUSD; ifsc.ltp = 1000000;
  bseeq.exch = static_cast<ExchId>(ExchCode::BSEEQ);   bseeq.currency = kINR; bseeq.ltp = 1000000;
  InstrId iEq   = eng.registerInstrument(eq);
  InstrId iIfsc = eng.registerInstrument(ifsc);
  InstrId iBse  = eng.registerInstrument(bseeq);

  // Pre-arrival overlays (before first trade!) must be preserved.
  eng.onEqExpMarginSnapshot({
    {EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::NSEEQ), kINR, 99900, 8000, 0} // T1=0!
  });
  eng.onSpanMarginSnapshot({
    {EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::NSEEQ), 2000},
    {EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::NSEEQ), -999} // ignored
  });
  eng.onDeposit({EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::NSEEQ), kINR, 0, 5000, 0});

  assert(eng.onTrade({1, 1, 1, 1, false, false, true, kD1, kB1, iEq,   10, 1000000, 1}));
  assert(eng.onTrade({1, 2, 2, 1, false, false, true, kD1, kB1, iIfsc, 10, 1000000, 2}));
  assert(eng.onTrade({1, 3, 3, 1, false, false, true, kD1, kB1, iBse,  10, 1000000, 3}));

  std::vector<SummaryRowView> bsum, dsum;
  eng.publishSummarySnapshots(bsum, dsum);

  const auto* rEq = findRow(bsum, EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::NSEEQ), kINR);
  assert(rEq != nullptr);
  assert(rEq->exposure == 99900);     // overridden by Trans_ExpMarginCO
  assert(rEq->expMargin == 8000);
  assert(rEq->spanMargin == 2000);
  assert(rEq->totMargin == 10000);
  assert(rEq->t1ExpMrgn == 8000);     // fallback to expMrgn
  assert(rEq->t1TotMrgn == 10000);    // 8000 + 2000
  assert(rEq->shortMargin == -5000);  // 5000 - 10000
  // strictSqlT1ShortFallback=true: compares deposits (5000) against (0 + 2000) => 0!
  assert(rEq->t1ShortMargin == 0);

  // Flip strict flag -> compares 5000 against 10000 => -5000
  cfg.strictSqlT1ShortFallback = false;
  eng.setCalcConfig(cfg);
  eng.publishSummarySnapshots(bsum, dsum);
  rEq = findRow(bsum, EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::NSEEQ), kINR);
  assert(rEq->t1ShortMargin == -5000);

  // ELSE fallback: NSEIFSC & BSEEQ both use IFSC rate (2%) per current SQL view
  const auto* rIfsc = findRow(bsum, EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::NSEIFSC), kUSD);
  const auto* rBse  = findRow(bsum, EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::BSEEQ), kINR);
  assert(rIfsc->expMargin == 2000 && rIfsc->spanMargin == 0 && rIfsc->totMargin == 2000);
  assert(rBse->expMargin == 2000 && rBse->spanMargin == 0 && rBse->totMargin == 2000);
  std::puts("[PASS] testNseEqAndFallbackRules");
}

static void testFxCoalesceRoleAndOverflow() {
  CalcConfig cfg;
  cfg.coalesceTicks = true;
  Engine eng(cfg);
  eng.setGroupDealers(kG1, {kD1});

  Instrument usd;
  usd.exch = static_cast<ExchId>(ExchCode::NSEIFSC);
  usd.currency = kUSD; usd.ltp = 1000000; usd.multiplier = 100;
  InstrId iUsd = eng.registerInstrument(usd);
  eng.onFxRate(kUSD, 84000000); // 84.000000 INR/USD

  // Large notional: qty=1,000,000 * ltp=100.0000 * mult=100 => 10,000,000,000.00 = 1e12 cents.
  // In INR (x84): 8.4e13 cents (intermediate * 84e6 = 8.4e19, overflows int64_t!).
  assert(eng.onTrade({1, 1, 1, 1, false, false, true, kD1, kB1, iUsd, 1000000, 1000000, 1}));

  // Burst ticks coalesced
  eng.onTick(iUsd, 1010000);
  eng.onTick(iUsd, 1020000);
  eng.onFxRate(kUSD, 85000000); // 85.00
  eng.flushDirty();

  std::vector<PositionSnapshot> dpos;
  eng.buildPositionSnapshots(EntityType::Dealer, dpos);
  assert(dpos[0].mtm == 20000000000LL);         // 200,000,000.00 USD
  assert(dpos[0].mtmBase == 1700000000000LL);   // x85 = 17,000,000,000.00 INR
  assert(dpos[0].exposure == 1020000000000LL);  // 10,200,000,000.00 USD
  assert(dpos[0].expBase == 86700000000000LL);  // x85 = 867,000,000,000.00 INR (no overflow!)

  // Dynamic role query: Group kG1 -> Broker view sees kB1 via kD1's trade, filtered to FO segment.
  SummaryQuery q;
  q.role = UserRole::Group; q.userCode = kG1;
  q.userType = EntityType::Broker; q.segment = Segment::FO;
  std::vector<SummaryRowView> qrows;
  SummaryTotals totals;
  eng.querySummary(q, qrows, totals);
  assert(qrows.size() == 1 && qrows[0].brokerId == kB1);
  assert(totals.totalRecords == 1 && totals.totalDayPL == 20000000000LL);

  // EQ segment returns 0 rows
  q.segment = Segment::EQ;
  eng.querySummary(q, qrows, totals);
  assert(qrows.empty() && totals.totalRecords == 0);
  std::puts("[PASS] testFxCoalesceRoleAndOverflow");
}

static void testMultiplierSeqGapAndMarginTieBreak() {
  CalcConfig cfg;
  Engine eng(cfg);

  Instrument in;
  in.exch = static_cast<ExchId>(ExchCode::NSEFO);
  in.symbolId = 5; in.currency = kINR; in.ltp = 1100000; in.multiplier = 1;
  InstrId id = eng.registerInstrument(in);

  // Trade 1 at seq 1, Trade 2 at seq 5 => 3 sequence gaps detected.
  assert(eng.onTrade({1, 100, 1, 1, false, false, true, kD1, kB1, id, 10, 1000000, 1}));
  assert(eng.onTrade({1, 101, 5, 1, false, false, true, kD1, kB1, id,  5, 1000000, 2}));
  assert(eng.stats().seqGaps == 3);

  std::vector<PositionSnapshot> dpos;
  eng.buildPositionSnapshots(EntityType::Dealer, dpos);
  assert(dpos[0].mtm == 15000);      // 15 * (110 - 100) * 1 = 150.00
  assert(dpos[0].buyAvg == 1000000); // 100.0000

  // Live Config_AssetParam multiplier update (1 -> 50): MtM & Exposure scale, BuyAvg stays 100.0000!
  eng.setAssetMultiplier(id, 50, 3);
  eng.buildPositionSnapshots(EntityType::Dealer, dpos);
  assert(dpos[0].mtm == 750000);      // 150.00 * 50 = 7500.00
  assert(dpos[0].exposure == 8250000); // 15 * 110 * 50 = 82500.00
  assert(dpos[0].buyAvg == 1000000);  // unmultiplied trade avg preserved

  // Margin_Summary SnapshotId tie-break: same TradeDate, higher SnapshotId wins; older ignored.
  MarginSummaryEvt m1{EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::NSEFO), 20261219, 10, 1000, 2000, 3000, 1100, 2100, 3200};
  MarginSummaryEvt m2{EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::NSEFO), 20261219, 12, 4000, 5000, 9000, 4100, 5100, 9200};
  MarginSummaryEvt mOld{EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::NSEFO), 20261219, 11, 999, 999, 999, 999, 999, 999};
  eng.onMarginSummary(m1);
  eng.onMarginSummary(m2);
  eng.onMarginSummary(mOld);

  std::vector<SummaryRowView> bsum, dsum;
  eng.publishSummarySnapshots(bsum, dsum);
  const auto* r = findRow(bsum, EntityType::Broker, kB1, static_cast<ExchId>(ExchCode::NSEFO), kINR);
  assert(r != nullptr && r->totMargin == 9000 && r->t1TotMrgn == 9200);
  std::puts("[PASS] testMultiplierSeqGapAndMarginTieBreak");
}

int main() {
  testTradeDeltasAndTickIsolation();
  testSignedExposureAndMarginSummaryStaleness();
  testNseEqAndFallbackRules();
  testFxCoalesceRoleAndOverflow();
  testMultiplierSeqGapAndMarginTieBreak();
  std::puts("ALL RECONCILIATION TESTS PASSED.");
  return 0;
}
