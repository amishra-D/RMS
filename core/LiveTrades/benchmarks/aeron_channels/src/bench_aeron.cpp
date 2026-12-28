// Benchmark for role channels over Aeron.
//
//   engine -> encode trade (SBE layout) -> offer to its channels (all, broker, dealer, group)
//          -> Aeron media driver (IPC or UDP) -> subscriber polls -> decode
//
// Modes
//   cost     one thread does publish then poll in turn. Measures the work per trade (encode,
//            offers, poll, decode). Meaningful on any machine, even with a single core.
//   threads  publisher and subscriber on separate threads at a fixed trade rate. Measures
//            end to end latency from the INTENDED send time (so a stalled publisher is not
//            hidden). Needs at least 3 free cores to mean anything; use --pin.
//
// Start the media driver first (see scripts/run_bench.sh), then run this with the same --dir.
#include "Aeron.h"

#include "histogram.hpp"
#include "spsc_queue.hpp"
#include "stream_id.hpp"
#include "trade_codec.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

using namespace aeron;
using namespace bench;

namespace {

inline uint64_t nowNs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline void cpuRelax() {
#if defined(__x86_64__) || defined(_M_X64)
  _mm_pause();
#endif
}

void pinThread(int cpu) {
#if defined(_WIN32)
  SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(1) << cpu);
#elif defined(__linux__)
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#else
  (void)cpu;
#endif
}

// ------------------------------------------------------------------ options
struct Opts {
  std::string mode    = "cost";
  std::string dir;                       // Aeron directory of the running media driver
  std::string channel = "aeron:ipc";     // or aeron:udp?endpoint=localhost:40123
  int  brokers = 50, dealers = 10, groups = 3;
  int  watched = 20;                     // extra user channels (besides "all") with a live subscriber
  long messages = 200000;                // cost mode: trades
  long rate = 100000;                    // threads mode: trades per second
  int  seconds = 5;                      // threads mode: duration
  int  strLen = 10;                      // average length of each of the 11 strings
  bool pubAll = false;                   // create publications for every channel (default: lazily, only watched ones)
  bool pin = false;
  std::string idle = "spin";             // threads mode subscriber idle: spin | yield
};

bool parseArgs(int argc, char** argv, Opts& o) {
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const size_t eq = a.find('=');
    const std::string k = a.substr(0, eq);
    const std::string v = eq == std::string::npos ? "1" : a.substr(eq + 1);
    if (k == "--mode") o.mode = v;
    else if (k == "--dir") o.dir = v;
    else if (k == "--channel") o.channel = v;
    else if (k == "--brokers") o.brokers = std::atoi(v.c_str());
    else if (k == "--dealers") o.dealers = std::atoi(v.c_str());
    else if (k == "--groups") o.groups = std::atoi(v.c_str());
    else if (k == "--watched") o.watched = std::atoi(v.c_str());
    else if (k == "--messages") o.messages = std::atol(v.c_str());
    else if (k == "--rate") o.rate = std::atol(v.c_str());
    else if (k == "--seconds") o.seconds = std::atoi(v.c_str());
    else if (k == "--str") o.strLen = std::atoi(v.c_str());
    else if (k == "--pub_all") o.pubAll = (v != "0");
    else if (k == "--pin") o.pin = (v != "0");
    else if (k == "--idle") o.idle = v;
    else { std::fprintf(stderr, "unknown option %s\n", k.c_str()); return false; }
  }
  if (o.brokers < 1 || o.dealers < 1 || o.groups < 1 || o.rate < 1 || o.seconds < 1) {
    std::fprintf(stderr, "brokers/dealers/groups/rate/seconds must be >= 1\n");
    return false;
  }
  return true;
}

// ------------------------------------------------------------------ the world
struct Chan {
  Kind kind;
  uint32_t code;
  int32_t streamId;
  int watchedIdx = -1;  // index into World::subs when someone subscribes to it, else -1
  std::shared_ptr<Publication> pub;
  std::shared_ptr<Subscription> sub;
};

struct PreTrade {
  TradeMsg msg;
  Publication* pubs[4] = {};
  int nPubs = 0;       // channels we offer to
  int expected = 0;    // of the trade's 4 channels, how many have a subscriber
  int watched[4] = {}; // their indexes in World::subs (for the in-process baseline)
};

struct World {
  std::shared_ptr<Aeron> aeron;
  std::vector<Chan> chans;
  std::vector<Subscription*> subs;
  std::vector<PreTrade> trades;  // size is a power of two
  std::vector<std::string> strPool;
  size_t msgLen = 0;
  double avgExpected = 0;
};

template <typename Pred>
bool waitFor(Pred p, int timeoutMs) {
  const uint64_t end = nowNs() + static_cast<uint64_t>(timeoutMs) * 1000000ull;
  while (!p()) {
    if (nowNs() > end) return false;
    std::this_thread::yield();
  }
  return true;
}

bool buildWorld(const Opts& o, World& w) {
  const uint32_t B = static_cast<uint32_t>(o.brokers), D = static_cast<uint32_t>(o.dealers), G = static_cast<uint32_t>(o.groups);
  if (!codeFits(100 + B) || !codeFits(10 + D) || !codeFits(G)) { std::fprintf(stderr, "ids too large\n"); return false; }

  w.chans.push_back({Kind::All, 0, streamIdFor(Kind::All, 0)});
  const size_t brokerBase = w.chans.size();
  for (uint32_t i = 0; i < B; ++i) w.chans.push_back({Kind::Broker, 100 + i, streamIdFor(Kind::Broker, 100 + i)});
  const size_t dealerBase = w.chans.size();
  for (uint32_t i = 0; i < D; ++i) w.chans.push_back({Kind::Dealer, 10 + i, streamIdFor(Kind::Dealer, 10 + i)});
  const size_t groupBase = w.chans.size();
  for (uint32_t i = 0; i < G; ++i) w.chans.push_back({Kind::Group, 1 + i, streamIdFor(Kind::Group, 1 + i)});

  // Who is listening: always "all" (an admin), plus `watched` random user channels
  std::vector<size_t> others;
  for (size_t i = 1; i < w.chans.size(); ++i) others.push_back(i);
  std::mt19937 rng(42);
  std::shuffle(others.begin(), others.end(), rng);
  std::vector<size_t> watchedChans{0};
  for (int i = 0; i < o.watched && i < static_cast<int>(others.size()); ++i) watchedChans.push_back(others[static_cast<size_t>(i)]);

  Context ctx;
  if (!o.dir.empty()) ctx.aeronDir(o.dir);
  w.aeron = Aeron::connect(ctx);

  // Publications: by default only for channels somebody is watching (created on first subscriber,
  // like the hub would). --pub_all creates one for every channel, to measure the cost of idle ones.
  std::vector<bool> needPub(w.chans.size(), o.pubAll);
  for (size_t ci : watchedChans) needPub[ci] = true;
  std::vector<int64_t> pubIds(w.chans.size(), -1);
  for (size_t i = 0; i < w.chans.size(); ++i) if (needPub[i]) pubIds[i] = w.aeron->addPublication(o.channel, w.chans[i].streamId);
  for (size_t i = 0; i < w.chans.size(); ++i) {
    if (!needPub[i]) continue;
    if (!waitFor([&] { w.chans[i].pub = w.aeron->findPublication(pubIds[i]); return w.chans[i].pub != nullptr; }, 20000)) {
      std::fprintf(stderr, "timed out creating publication %zu (is the media driver running with --dir=%s?)\n", i, o.dir.c_str());
      return false;
    }
  }
  // Subscriptions only for the watched channels (what the gateways of connected users hold)
  std::vector<int64_t> subIds;
  for (size_t ci : watchedChans) subIds.push_back(w.aeron->addSubscription(o.channel, w.chans[ci].streamId));
  for (size_t k = 0; k < watchedChans.size(); ++k) {
    Chan& c = w.chans[watchedChans[k]];
    if (!waitFor([&] { c.sub = w.aeron->findSubscription(subIds[k]); return c.sub != nullptr; }, 20000)) {
      std::fprintf(stderr, "timed out creating subscription\n");
      return false;
    }
    c.watchedIdx = static_cast<int>(k);
    w.subs.push_back(c.sub.get());
  }
  for (size_t ci : watchedChans) {
    Chan& c = w.chans[ci];
    if (!waitFor([&] { return c.pub->isConnected() && c.sub->isConnected(); }, 20000)) {
      std::fprintf(stderr, "channel %zu never connected\n", ci);
      return false;
    }
  }

  // 11 strings of the requested length, shared by all trades
  for (int i = 0; i < kStrCount; ++i) w.strPool.push_back(std::string(static_cast<size_t>(o.strLen), static_cast<char>('A' + i)));

  // Pre-generated trades so the benchmark loop does no random number work
  const size_t kTrades = 4096;
  w.trades.resize(kTrades);
  double sumExpected = 0;
  for (size_t i = 0; i < kTrades; ++i) {
    PreTrade& t = w.trades[i];
    const uint32_t b = static_cast<uint32_t>(rng() % B), d = static_cast<uint32_t>(rng() % D), g = d % G;
    t.msg.inId = static_cast<int64_t>(i) + 1;
    t.msg.sqlDateTime = 0;
    t.msg.dateTime = 0;
    t.msg.strikePrice = 250000; t.msg.tradePrice = 10000 * (1 + static_cast<int64_t>(rng() % 900));
    t.msg.userId = 10 + d; t.msg.accountCode = 100 + b; t.msg.scripCode = 1 + rng() % 5;
    t.msg.expiryDate = 20261231; t.msg.tradeQty = 1 + static_cast<int32_t>(rng() % 100); t.msg.pendingQty = 0;
    t.msg.exchange = 1 + rng() % 3; t.msg.buySellFlag = rng() % 2;
    for (int s = 0; s < kStrCount; ++s) { t.msg.str[s] = w.strPool[static_cast<size_t>(s)].data(); t.msg.strLen[s] = static_cast<uint32_t>(o.strLen); }

    const size_t route[4] = {0, brokerBase + b, dealerBase + d, groupBase + g};
    for (size_t r : route) {
      const Chan& c = w.chans[r];
      if (c.watchedIdx >= 0) t.watched[t.expected++] = c.watchedIdx;
      if (c.pub) t.pubs[t.nPubs++] = c.pub.get();
    }
    sumExpected += t.expected;
  }
  w.avgExpected = sumExpected / static_cast<double>(kTrades);
  w.msgLen = encodedLength(w.trades[0].msg);
  if (w.msgLen > static_cast<size_t>(w.chans[0].pub->maxPayloadLength())) {
    std::fprintf(stderr, "message (%zu bytes) exceeds max payload (%d): lower --str or raise the MTU\n", w.msgLen,
                 static_cast<int>(w.chans[0].pub->maxPayloadLength()));
    return false;
  }
  return true;
}

// ------------------------------------------------------------------ publish / receive
struct PubStats {
  uint64_t offers = 0, notConnected = 0, backPressured = 0, adminAction = 0, dropped = 0;
  uint64_t waitNs = 0;  // time spent waiting for the media driver to re-open a full window
};

// Offers one encoded trade to each of its channels. Back-pressure (the stream window is full until
// the media driver's conductor advances it) is retried; the time spent doing so is tracked in
// st.waitNs so it can be reported separately.
inline void publishAll(const PreTrade& t, const concurrent::AtomicBuffer& buf, util::index_t len, PubStats& st, int maxTries,
                       bool yieldOnRetry) {
  for (int i = 0; i < t.nPubs; ++i) {
    Publication* p = t.pubs[i];
    int tries = 0;
    uint64_t waitStart = 0;
    for (;;) {
      const int64_t r = p->offer(buf, 0, len);
      if (r > 0) { ++st.offers; break; }
      if (r == NOT_CONNECTED) { ++st.notConnected; break; }  // nobody listens: Aeron drops it for free
      if (r == BACK_PRESSURED) ++st.backPressured;
      else if (r == ADMIN_ACTION) ++st.adminAction;
      else { ++st.dropped; break; }                          // closed / max position
      if (waitStart == 0) waitStart = nowNs();
      if (++tries > maxTries) { ++st.dropped; break; }       // the engine must never block for long
      if (yieldOnRetry) std::this_thread::yield(); else cpuRelax();
    }
    if (waitStart != 0) st.waitNs += nowNs() - waitStart;
  }
}

struct Receiver {
  Histogram* hist = nullptr;
  uint64_t warmupSeq = 0;
  std::atomic<uint64_t> received{0};
  uint64_t checksum = 0;
  uint64_t bad = 0;

  void operator()(const concurrent::AtomicBuffer& b, util::index_t off, util::index_t len, const concurrent::logbuffer::Header&) {
    TradeView v;
    if (!decodeTrade(b.buffer() + off, static_cast<size_t>(len), v)) { ++bad; return; }
    checksum += static_cast<uint64_t>(v.inId) + v.strLen[0] + static_cast<uint64_t>(v.tradePrice);
    if (hist && static_cast<uint64_t>(v.sqlDateTime) >= warmupSeq) {
      const uint64_t now = nowNs(), sent = static_cast<uint64_t>(v.dateTime);
      hist->record(now > sent ? now - sent : 0);
    }
    received.fetch_add(1, std::memory_order_relaxed);
  }
};

inline int pollAll(const std::vector<Subscription*>& subs, Receiver& rx) {
  int n = 0;
  for (Subscription* s : subs) n += s->poll(rx, 16);
  return n;
}

void printHist(const char* name, const Histogram& h, double unitDiv, const char* unit) {
  std::printf("  %-26s n=%-9llu mean=%8.2f p50=%8.2f p90=%8.2f p99=%8.2f p99.9=%9.2f p99.99=%9.2f max=%9.2f %s\n", name,
              static_cast<unsigned long long>(h.count()), h.mean() / unitDiv, static_cast<double>(h.percentile(50)) / unitDiv,
              static_cast<double>(h.percentile(90)) / unitDiv, static_cast<double>(h.percentile(99)) / unitDiv,
              static_cast<double>(h.percentile(99.9)) / unitDiv, static_cast<double>(h.percentile(99.99)) / unitDiv,
              static_cast<double>(h.max()) / unitDiv, unit);
}

// ------------------------------------------------------------------ cost mode
constexpr int kCostRetries = 2000000;

int runCost(const Opts& o, World& w) {
  alignas(64) static uint8_t scratch[4096];
  concurrent::AtomicBuffer ab(scratch, sizeof(scratch));
  const size_t mask = w.trades.size() - 1;
  const long N = o.messages;
  volatile uint64_t sink = 0;

  Receiver rx;
  PubStats ps;
  auto drainExpected = [&](int expected) -> bool {
    int got = 0;
    for (long spin = 0; got < expected; ++spin) {
      got += pollAll(w.subs, rx);
      if (spin > 2000000) return false;
    }
    return true;
  };

  // Clock overhead, so per-trade timings can be corrected
  uint64_t overhead = ~0ull;
  for (int i = 0; i < 100000; ++i) { const uint64_t a = nowNs(), b = nowNs(); if (b - a < overhead) overhead = b - a; }

  // 1) encode only
  uint64_t t0 = nowNs();
  for (long i = 0; i < N; ++i) { sink += encodeTrade(scratch, w.trades[static_cast<size_t>(i) & mask].msg) + scratch[40]; }
  const double encodeNs = static_cast<double>(nowNs() - t0) / static_cast<double>(N);

  // warmup
  for (long i = 0; i < 20000; ++i) {
    const PreTrade& t = w.trades[static_cast<size_t>(i) & mask];
    const size_t len = encodeTrade(scratch, t.msg);
    publishAll(t, ab, static_cast<util::index_t>(len), ps, kCostRetries, true);
    if (!drainExpected(t.expected)) {
      std::fprintf(stderr, "no deliveries: expected=%d nPubs=%d offers=%llu notConnected=%llu backPressured=%llu admin=%llu dropped=%llu received=%llu\n", t.expected,
                   t.nPubs, (unsigned long long)ps.offers, (unsigned long long)ps.notConnected, (unsigned long long)ps.backPressured,
                   (unsigned long long)ps.adminAction, (unsigned long long)ps.dropped, (unsigned long long)rx.received.load());
      return 1;
    }
  }
  ps = PubStats();
  rx.received = 0;

  // 2) encode + offers + poll + decode, bulk timing: accurate means
  t0 = nowNs();
  for (long i = 0; i < N; ++i) {
    const PreTrade& t = w.trades[static_cast<size_t>(i) & mask];
    const size_t len = encodeTrade(scratch, t.msg);
    publishAll(t, ab, static_cast<util::index_t>(len), ps, kCostRetries, true);
    if (!drainExpected(t.expected)) { std::fprintf(stderr, "lost deliveries\n"); return 1; }
  }
  const double rawNs = static_cast<double>(nowNs() - t0);
  const double waitedNs = static_cast<double>(ps.waitNs);
  const double totalNs = rawNs - waitedNs;  // work only: time blocked on the driver is reported apart
  const PubStats bulk = ps;
  const uint64_t deliveries = rx.received.load();

  // 3) per-trade timing of the publish step and the poll+decode step: tails
  Histogram pubH, pollH;
  for (long i = 0; i < N; ++i) {
    const PreTrade& t = w.trades[static_cast<size_t>(i) & mask];
    const size_t len = encodeTrade(scratch, t.msg);
    const uint64_t waitBefore = ps.waitNs;
    const uint64_t a = nowNs();
    publishAll(t, ab, static_cast<util::index_t>(len), ps, kCostRetries, true);
    const uint64_t b = nowNs();
    drainExpected(t.expected);
    const uint64_t c = nowNs();
    const uint64_t waited = ps.waitNs - waitBefore + overhead;
    pubH.record(b - a > waited ? b - a - waited : 0);
    pollH.record(c - b > overhead ? c - b - overhead : 0);
  }

  // 4) baseline: same routing through in-process SPSC queues of row indexes (no serialization)
  std::vector<std::unique_ptr<SpscQueue<uint32_t>>> qs;
  for (size_t k = 0; k < w.subs.size(); ++k) qs.emplace_back(new SpscQueue<uint32_t>(1024));
  uint64_t qsum = 0;
  t0 = nowNs();
  for (long i = 0; i < N; ++i) {
    const size_t idx = static_cast<size_t>(i) & mask;
    const PreTrade& t = w.trades[idx];
    for (int k = 0; k < t.expected; ++k) qs[static_cast<size_t>(t.watched[k])]->push(static_cast<uint32_t>(idx));
    for (int k = 0; k < t.expected; ++k) { uint32_t r; qs[static_cast<size_t>(t.watched[k])]->pop(r); qsum += static_cast<uint64_t>(w.trades[r].msg.inId); }
  }
  const double queueNs = static_cast<double>(nowNs() - t0) / static_cast<double>(N);
  sink += qsum;

  const double perTrade = totalNs / static_cast<double>(N);
  std::printf("\nRESULTS (cost mode, %ld trades, single thread)\n", N);
  std::printf("  message size                 %zu bytes (SBE layout, 11 strings of %d chars)\n", w.msgLen, o.strLen);
  std::printf("  channels / subscribed        %zu / %zu   publications %s, offers per trade %d, deliveries per trade %.2f\n", w.chans.size(),
              w.subs.size(), o.pubAll ? "for all channels" : "only for watched ones", w.trades[0].nPubs, w.avgExpected);
  std::printf("  encode only                  %8.0f ns/trade\n", encodeNs);
  std::printf("  encode+offer+poll+decode     %8.0f ns/trade   %8.0f ns/delivery   %.2f M trades/s\n", perTrade,
              perTrade / (static_cast<double>(deliveries) / static_cast<double>(N)), 1000.0 / perTrade);
  printHist("publish step (all offers)", pubH, 1.0, "ns");
  printHist("poll + decode step", pollH, 1.0, "ns");
  std::printf("  in-process queue baseline    %8.0f ns/trade   (push+pop of a row index, no serialization)\n", queueNs);
  std::printf("  offers=%llu notConnected=%llu backPressured=%llu adminAction=%llu dropped=%llu bad=%llu\n",
              static_cast<unsigned long long>(bulk.offers), static_cast<unsigned long long>(bulk.notConnected),
              static_cast<unsigned long long>(bulk.backPressured), static_cast<unsigned long long>(bulk.adminAction),
              static_cast<unsigned long long>(bulk.dropped), static_cast<unsigned long long>(rx.bad));
  std::printf("  waited on the media driver   %.1f ms of %.1f ms (excluded above; near zero when the driver has its own core)\n", waitedNs / 1e6,
              rawNs / 1e6);
  (void)sink;
  return 0;
}

// ------------------------------------------------------------------ threads mode
int runThreads(const Opts& o, World& w) {
  alignas(64) static uint8_t scratch[4096];
  concurrent::AtomicBuffer ab(scratch, sizeof(scratch));
  const size_t mask = w.trades.size() - 1;
  const uint64_t total = static_cast<uint64_t>(o.rate) * static_cast<uint64_t>(o.seconds);
  const uint64_t interval = 1000000000ull / static_cast<uint64_t>(o.rate);
  const uint64_t warmupTrades = total / 10;

  Histogram hist;
  Receiver rx;
  rx.hist = &hist;
  rx.warmupSeq = warmupTrades;
  std::atomic<bool> stop{false};
  const bool yieldIdle = (o.idle == "yield");

  std::thread subscriber([&] {
    if (o.pin) pinThread(2);
    while (!stop.load(std::memory_order_acquire)) {
      if (pollAll(w.subs, rx) == 0) { if (yieldIdle) std::this_thread::yield(); else cpuRelax(); }
    }
  });
  if (o.pin) pinThread(1);

  PubStats ps;
  uint64_t expectedDeliveries = 0;
  const uint64_t start = nowNs() + 50000000ull;
  for (uint64_t seq = 0; seq < total; ++seq) {
    const uint64_t intended = start + seq * interval;
    while (nowNs() < intended) { if (yieldIdle) std::this_thread::yield(); else cpuRelax(); }
    const PreTrade& t = w.trades[static_cast<size_t>(seq) & mask];
    const size_t len = encodeTrade(scratch, t.msg);
    detail::put<int64_t>(scratch + kSqlDateTimeOffset, static_cast<int64_t>(seq));
    detail::put<int64_t>(scratch + kDateTimeOffset, static_cast<int64_t>(intended));  // latency counts from the plan
    publishAll(t, ab, static_cast<util::index_t>(len), ps, 64, yieldIdle);
    expectedDeliveries += static_cast<uint64_t>(t.expected);
  }
  const uint64_t sendEnd = nowNs();
  const uint64_t want = expectedDeliveries > ps.dropped ? expectedDeliveries - ps.dropped : 0;
  waitFor([&] { return rx.received.load() >= want; }, 3000);
  stop.store(true, std::memory_order_release);
  subscriber.join();

  const double elapsedS = static_cast<double>(sendEnd - start) / 1e9;
  std::printf("\nRESULTS (threads mode, target %ld trades/s for %d s)\n", o.rate, o.seconds);
  std::printf("  message size                 %zu bytes, channels %zu, subscribed %zu, deliveries per trade %.2f\n", w.msgLen, w.chans.size(),
              w.subs.size(), w.avgExpected);
  std::printf("  achieved publish rate        %.0f trades/s   delivered %llu of %llu\n", static_cast<double>(total) / elapsedS,
              static_cast<unsigned long long>(rx.received.load()), static_cast<unsigned long long>(expectedDeliveries));
  printHist("latency (intended->decoded)", hist, 1000.0, "us");
  std::printf("  offers=%llu notConnected=%llu backPressured=%llu adminAction=%llu dropped=%llu bad=%llu\n",
              static_cast<unsigned long long>(ps.offers), static_cast<unsigned long long>(ps.notConnected),
              static_cast<unsigned long long>(ps.backPressured), static_cast<unsigned long long>(ps.adminAction),
              static_cast<unsigned long long>(ps.dropped), static_cast<unsigned long long>(rx.bad));
  return 0;
}

} // namespace

int main(int argc, char** argv) {
  Opts o;
  if (!parseArgs(argc, argv, o)) return 2;
  try {
    World w;
    if (!buildWorld(o, w)) return 1;
    std::printf("connected: %zu channels (%d brokers, %d dealers, %d groups, 1 all), %zu subscribed, uri %s\n", w.chans.size(), o.brokers,
                o.dealers, o.groups, w.subs.size(), o.channel.c_str());
    if (o.mode == "cost") return runCost(o, w);
    if (o.mode == "threads") return runThreads(o, w);
    std::fprintf(stderr, "--mode must be cost or threads\n");
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
}
