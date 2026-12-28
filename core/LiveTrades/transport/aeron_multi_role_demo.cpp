// Real Aeron integration check for the reusable multi-scope dispatcher.
#include "Aeron.h"
#include "FragmentAssembler.h"

#include "../channels/channel_hub.hpp"
#include "../sbe/trade_codec.hpp"
#include "aeron_role_dispatcher.hpp"
#include "aeron_sbe_publisher.hpp"
#include "../benchmarks/aeron_channels/src/histogram.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace aeron;
using namespace rms::trades;
using namespace rms::trades::aeron_transport;

namespace {

uint64_t nowNs() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}

template <typename Pred>
bool waitFor(Pred pred, int timeoutMs) {
  const uint64_t deadline = nowNs() + static_cast<uint64_t>(timeoutMs) * 1000000ULL;
  while (!pred()) {
    if (nowNs() >= deadline) return false;
    std::this_thread::yield();
  }
  return true;
}

bool parseArgs(int argc, char** argv, std::string& dir, int& messages, int& rate) {
  messages = 5000;
  rate = 25000;
  for (int i = 1; i < argc; ++i) {
    const std::string arg(argv[i]);
    const size_t eq = arg.find('=');
    const std::string key = arg.substr(0, eq);
    const std::string value = eq == std::string::npos ? std::string() : arg.substr(eq + 1);
    if (key == "--dir" && !value.empty()) dir = value;
    else if (key == "--messages" && !value.empty()) messages = std::atoi(value.c_str());
    else if (key == "--rate" && !value.empty()) rate = std::atoi(value.c_str());
    else return false;
  }
  return messages > 0 && messages <= 1000000 && rate > 0 && rate <= 10000000;
}

TradeInput makeTrade(int i, uint64_t intendedNs) {
  TradeInput t;
  t.inId = static_cast<int64_t>(i) + 1;
  t.sqlDateTime = 1800000000000000LL + i;
  // Benchmark-only timestamp: latency is measured from the intended send time.
  t.dateTime = static_cast<int64_t>(intendedNs);
  t.tradeNum = "MR-" + std::to_string(i + 1);
  t.userId = static_cast<DealerId>(100 + (i % 3));
  t.accountCode = static_cast<BrokerId>((i % 2) == 0 ? 42 : 43);
  t.scripCode = static_cast<ScripId>((i % 5) + 1);
  t.exchange = static_cast<ExchId>((i % 3) + 1);
  t.tradeQty = (i % 100) + 1;
  t.tradePrice = 1250000 + static_cast<int64_t>(i % 100) * 100;
  return t;
}

bool authorized(const TradeInput& trade, const Scope& scope) {
  switch (scope.role) {
    case UserRole::Broker: return trade.accountCode == scope.userCode;
    case UserRole::Dealer: return trade.userId == scope.userCode;
    case UserRole::Group: return trade.userId == 100 || trade.userId == 101;
    default: return true;
  }
}

struct Flow;

struct ReceiveState {
  explicit ReceiveState(const Scope& value) : scope(value) {}
  Scope scope;
  std::atomic<uint64_t> received{0};
  std::atomic<uint64_t> malformed{0};
  std::atomic<uint64_t> unauthorized{0};
  bench::Histogram latencyNs;

  void onFragment(const concurrent::AtomicBuffer& buffer, util::index_t offset,
                  util::index_t length, const concurrent::logbuffer::Header&) {
    TradeInput trade;
    size_t consumed = 0;
    const uint8_t* bytes = buffer.buffer() + offset;
    if (!sbe::decodeTrade(bytes, static_cast<size_t>(length), trade, &consumed) ||
        consumed != static_cast<size_t>(length)) {
      malformed.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    if (!authorized(trade, scope)) {
      unauthorized.fetch_add(1, std::memory_order_relaxed);
    } else {
      const uint64_t now = nowNs();
      const uint64_t intended = trade.dateTime > 0 ? static_cast<uint64_t>(trade.dateTime) : now;
      latencyNs.record(now > intended ? now - intended : 0);
    }
    received.fetch_add(1, std::memory_order_relaxed);
  }
};

struct Flow {
  explicit Flow(const Scope& value) : scope(value), receive(value),
      assembler([this](const concurrent::AtomicBuffer& buffer, util::index_t offset,
                       util::index_t length, const concurrent::logbuffer::Header& header) {
        receive.onFragment(buffer, offset, length, header);
      }) {}

  Scope scope;
  ReceiveState receive;
  FragmentAssembler assembler;
  int64_t pubRegistration = 0;
  int64_t subRegistration = 0;
  std::shared_ptr<Publication> publication;
  std::shared_ptr<aeron::Subscription> subscription;
  RoleChannelRegistration registration;
  uint64_t expected = 0;
};

void printLatency(const bench::Histogram& h) {
  std::printf("latency intended->decoded: mean=%.2f us p50=%.2f us p90=%.2f us p99=%.2f us p99.9=%.2f us max=%.2f us\n",
              h.mean() / 1000.0, h.percentile(50) / 1000.0, h.percentile(90) / 1000.0,
              h.percentile(99) / 1000.0, h.percentile(99.9) / 1000.0, h.max() / 1000.0);
}

const char* roleName(UserRole role) {
  switch (role) {
    case UserRole::Broker: return "broker";
    case UserRole::Dealer: return "dealer";
    case UserRole::Group: return "group";
    case UserRole::SuperAdmin: return "superadmin";
    default: return "admin";
  }
}

} // namespace

int main(int argc, char** argv) {
  std::string dir;
  int messages = 5000;
  int rate = 25000;
  if (!parseArgs(argc, argv, dir, messages, rate)) {
    std::fprintf(stderr, "usage: live_trades_aeron_multi_role [--dir=PATH] [--messages=N] [--rate=TRADES_PER_SEC]\n");
    return 2;
  }

  try {
    const std::vector<Scope> scopes{
      Scope{UserRole::Admin, 0}, Scope{UserRole::Broker, 42},
      Scope{UserRole::Dealer, 100}, Scope{UserRole::Group, 7}
    };
    std::vector<std::unique_ptr<Flow>> flows;
    for (const Scope& scope : scopes) flows.emplace_back(new Flow(scope));

    Context context;
    if (!dir.empty()) context.aeronDir(dir);
    std::shared_ptr<Aeron> client = Aeron::connect(context);
    const std::string channel = "aeron:ipc";
    for (const auto& flow : flows) {
      int32_t streamId = 0;
      if (!streamIdForScope(flow->scope, streamId)) return 3;
      flow->pubRegistration = client->addPublication(channel, streamId);
      flow->subRegistration = client->addSubscription(channel, streamId);
    }

    if (!waitFor([&] {
          bool ready = true;
          for (const auto& flow : flows) {
            if (!flow->publication) flow->publication = client->findPublication(flow->pubRegistration);
            if (!flow->subscription) flow->subscription = client->findSubscription(flow->subRegistration);
            ready = ready && flow->publication && flow->subscription;
          }
          return ready;
        }, 10000)) {
      std::fprintf(stderr, "timed out creating Aeron role publications/subscriptions; is aeronmd running?\n");
      return 4;
    }
    if (!waitFor([&] {
          for (const auto& flow : flows)
            if (!flow->publication->isConnected() || !flow->subscription->isConnected()) return false;
          return true;
        }, 10000)) {
      std::fprintf(stderr, "one or more Aeron role channels did not connect\n");
      return 5;
    }

    Engine engine;
    engine.reserve(static_cast<size_t>(messages));
    engine.setGroupDealers(7, {100, 101});
    ChannelHub hub(engine);
    hub.setGroupDealers(7, {100, 101});
    AeronRoleChannelDispatcher dispatcher(engine, hub);

    for (const auto& flow : flows) {
      std::shared_ptr<FramePublisher> publisher = std::make_shared<SbePublisher>(flow->publication);
      if (!dispatcher.addScope(flow->scope, publisher, static_cast<size_t>(messages) + 16,
                               flow->registration) || !flow->registration.firstPage.rowIndices.empty()) {
        std::fprintf(stderr, "failed to register role scope with an empty initial snapshot\n");
        return 6;
      }
    }

    std::atomic<bool> stop{false};
    std::thread sender([&] {
      while (!stop.load(std::memory_order_acquire)) {
        if (dispatcher.pumpTransport() == 0) std::this_thread::yield();
      }
    });
    std::thread receiver([&] {
      while (!stop.load(std::memory_order_acquire)) {
        size_t work = 0;
        for (const auto& flow : flows) work += static_cast<size_t>(flow->subscription->poll(flow->assembler.handler(), 10));
        if (work == 0) std::this_thread::yield();
      }
    });

    bool runOkay = true;
    const uint64_t interval = 1000000000ULL / static_cast<uint64_t>(rate);
    const uint64_t start = nowNs() + 50000000ULL;
    for (int i = 0; i < messages; ++i) {
      const uint64_t intended = start + static_cast<uint64_t>(i) * interval;
      while (nowNs() < intended) std::this_thread::yield();
      const TradeInput input = makeTrade(i, intended);
      if (!engine.onTrade(input)) { runOkay = false; break; }
      for (auto& flow : flows) if (authorized(input, flow->scope)) ++flow->expected;

      dispatcher.pumpEngine();
      for (const auto& flow : flows) {
        RoleChannelStats stats;
        if (!dispatcher.stats(flow->scope, stats) || stats.failed) runOkay = false;
      }
      if (!runOkay) break;
    }

    const bool drained = runOkay && waitFor([&] {
      bool complete = true;
      for (const auto& flow : flows) {
        RoleChannelStats stats;
        if (!dispatcher.stats(flow->scope, stats) || stats.failed ||
            stats.framesPublished < flow->expected ||
            flow->receive.received.load(std::memory_order_relaxed) < flow->expected) return false;
        complete = complete && flow->receive.received.load(std::memory_order_relaxed) == flow->expected;
      }
      return complete;
    }, 10000);
    stop.store(true, std::memory_order_release);
    sender.join();
    receiver.join();
    if (!drained) {
      std::fprintf(stderr, "role channel failed or timed out draining all Aeron channels\n");
      return 7;
    }

    std::printf("LiveTrades Aeron multi-role latency check: %d trades at %d trades/s\n", messages, rate);
    for (const auto& flow : flows) {
      RoleChannelStats stats;
      dispatcher.stats(flow->scope, stats);
      std::printf("  %-10s code=%u stream=%d expected=%llu decoded=%llu backpressure=%llu unauthorized=%llu malformed=%llu\n    ",
                  roleName(flow->scope.role), flow->scope.userCode, flow->registration.streamId,
                  static_cast<unsigned long long>(flow->expected),
                  static_cast<unsigned long long>(flow->receive.received.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(stats.backPressureRetries),
                  static_cast<unsigned long long>(flow->receive.unauthorized.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(flow->receive.malformed.load(std::memory_order_relaxed)));
      printLatency(flow->receive.latencyNs);
      if (flow->receive.received.load(std::memory_order_relaxed) != flow->expected ||
          flow->receive.unauthorized.load(std::memory_order_relaxed) != 0 ||
          flow->receive.malformed.load(std::memory_order_relaxed) != 0) return 8;
    }
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "Aeron multi-role demo failed: %s\n", e.what());
    return 11;
  }
}
