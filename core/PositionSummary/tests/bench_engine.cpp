#include "../engine/engine.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace rms;
using Clock = std::chrono::high_resolution_clock;

static uint64_t xorshift64(uint64_t& s) {
  s ^= s << 13;
  s ^= s >> 7;
  s ^= s << 17;
  return s;
}

static void printStats(const char* name, size_t n, double totalMs) {
  const double rate   = (static_cast<double>(n) * 1000.0) / totalMs;
  const double avgNs  = (totalMs * 1e6) / static_cast<double>(n);
  std::printf("%-28s n=%7llu  total=%8.2f ms  rate=%10.0f/s  avg=%8.1f ns/op\n",
              name, static_cast<unsigned long long>(n), totalMs, rate, avgNs);
}

static void runBenchmark(bool coalesceTicks) {
  const uint32_t kNumDealers = 50;
  const uint32_t kNumBrokers = 10;
  const uint32_t kNumInstrs  = 200;
  const size_t   kNumTrades  = 50000;
  const size_t   kNumTicks   = 200000;

  CalcConfig cfg;
  cfg.coalesceTicks = coalesceTicks;
  cfg.rates.expMarginNse  = 50000;
  cfg.rates.expMarginIfsc = 20000;
  Engine eng(cfg);
  eng.reserve(kNumDealers * kNumBrokers * 10, kNumDealers * kNumInstrs, (kNumDealers + kNumBrokers) * 4);

  for (uint32_t i = 0; i < kNumInstrs; ++i) {
    Instrument in;
    in.exch = static_cast<ExchId>((i % 5 == 0) ? ExchCode::NSEEQ : ExchCode::NSEFO);
    in.symbolId = i;
    in.currency = 0;
    in.ltp = 1000000 + static_cast<Px4>(i * 10000);
    in.multiplier = (i % 5 == 0) ? 1 : 25;
    eng.registerInstrument(in);
  }
  eng.onFxRate(0, kRateOne);

  uint64_t rng = 0x123456789ABCDEF0ULL;

  // 1) Measure onTrade()
  auto t0 = Clock::now();
  for (size_t i = 0; i < kNumTrades; ++i) {
    const uint64_t r = xorshift64(rng);
    TradeEvt t;
    t.sourceId  = 1;
    t.tradeId   = i + 1;
    t.seqNo     = i + 1;
    t.version   = 1;
    t.isOpenPos = (i < 5000);
    t.isBuy     = (r & 1ULL) != 0;
    t.dealer    = static_cast<DealerId>(r % kNumDealers);
    t.broker    = static_cast<BrokerId>((r >> 8) % kNumBrokers);
    t.instr     = static_cast<InstrId>((r >> 16) % kNumInstrs);
    t.qty       = static_cast<int32_t>(((r >> 24) % 10) + 1);
    t.price4    = 1000000 + static_cast<Px4>((r >> 32) % 50000);
    t.timestamp = static_cast<int64_t>(i);
    eng.onTrade(t);
  }
  auto t1 = Clock::now();
  const double tradeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

  // 2) Measure onTick() with hot-symbol burst (80% ticks on 5 symbols, 20% across rest)
  auto k0 = Clock::now();
  for (size_t i = 0; i < kNumTicks; ++i) {
    const uint64_t r = xorshift64(rng);
    const InstrId instr = ((r & 7ULL) < 6ULL)
                              ? static_cast<InstrId>(r % 5)
                              : static_cast<InstrId>(r % kNumInstrs);
    const Px4 ltp = 1000000 + static_cast<Px4>((r >> 16) % 100000);
    eng.onTick(instr, ltp, static_cast<int64_t>(kNumTrades + i));
    if (coalesceTicks && ((i & 255U) == 255U)) {
      eng.flushDirty();
    }
  }
  if (coalesceTicks) eng.flushDirty();
  auto k1 = Clock::now();
  const double tickMs = std::chrono::duration<double, std::milli>(k1 - k0).count();

  // 3) Measure publishSummarySnapshots()
  std::vector<SummaryRowView> bsum, dsum;
  auto p0 = Clock::now();
  const int kSnapIters = 1000;
  for (int i = 0; i < kSnapIters; ++i) {
    eng.publishSummarySnapshots(bsum, dsum);
  }
  auto p1 = Clock::now();
  const double snapUs = std::chrono::duration<double, std::micro>(p1 - p0).count() / kSnapIters;

  std::printf("\n=== Benchmark (coalesceTicks=%s) ===\n", coalesceTicks ? "true" : "false");
  std::printf("bases=%llu dealerPos=%llu brokerPos=%llu dealerSum=%llu brokerSum=%llu\n",
              static_cast<unsigned long long>(eng.bases().size()),
              static_cast<unsigned long long>(eng.dealerPos().size()),
              static_cast<unsigned long long>(eng.brokerPos().size()),
              static_cast<unsigned long long>(eng.dealerSums().size()),
              static_cast<unsigned long long>(eng.brokerSums().size()));
  printStats("onTrade", kNumTrades, tradeMs);
  printStats(coalesceTicks ? "onTick+flush/256" : "onTick(sync)", kNumTicks, tickMs);
  std::printf("publishSummarySnapshots      rows=%llu(B)+%llu(D)  avg=%.2f us/snapshot\n",
              static_cast<unsigned long long>(bsum.size()),
              static_cast<unsigned long long>(dsum.size()), snapUs);
}

int main() {
  runBenchmark(false);
  runBenchmark(true);
  return 0;
}
