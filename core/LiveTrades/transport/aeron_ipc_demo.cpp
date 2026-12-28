// First end-to-end LiveTrades transport prototype:
// Engine -> ChannelHub role/filter routing -> SBE -> Aeron IPC -> SBE decode.
// This is a self-contained demo harness. Replace the seeded TradeInput loop with the
// production adapter's Engine::onTrade calls when integrating the real feed.
#include "Aeron.h"
#include "FragmentAssembler.h"

#include "../channels/channel_hub.hpp"
#include "../sbe/trade_codec.hpp"
#include "aeron_stream_id.hpp"
#include "aeron_sbe_publisher.hpp"
#include "aeron_role_dispatcher.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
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

bool parseScope(int argc, char** argv, Scope& scope, std::string& aeronDir, int& messages) {
  scope.role = UserRole::Broker;
  scope.userCode = 42;
  messages = 100;
  for (int i = 1; i < argc; ++i) {
    const std::string arg(argv[i]);
    const size_t eq = arg.find('=');
    const std::string key = arg.substr(0, eq);
    const std::string value = (eq == std::string::npos) ? std::string() : arg.substr(eq + 1);
    if (key == "--dir" && !value.empty()) aeronDir = value;
    else if (key == "--messages" && !value.empty()) messages = std::atoi(value.c_str());
    else if (key == "--user-code" && !value.empty()) scope.userCode = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
    else if (key == "--role" && !value.empty()) {
      if (value == "admin") scope.role = UserRole::Admin;
      else if (value == "superadmin") scope.role = UserRole::SuperAdmin;
      else if (value == "broker") scope.role = UserRole::Broker;
      else if (value == "dealer") scope.role = UserRole::Dealer;
      else if (value == "group") scope.role = UserRole::Group;
      else {
        std::fprintf(stderr, "unknown role '%s' (use admin, superadmin, broker, dealer, group)\n", value.c_str());
        return false;
      }
    } else {
      std::fprintf(stderr, "unknown or malformed argument: %s\n", arg.c_str());
      return false;
    }
  }
  if (messages < 1 || messages > 1000000) {
    std::fprintf(stderr, "--messages must be between 1 and 1000000\n");
    return false;
  }
  int32_t ignoredStreamId = 0;
  if (!aeron_transport::streamIdForScope(scope, ignoredStreamId)) {
    std::fprintf(stderr, "--user-code must be less than 2^28 for this stream ID mapping\n");
    return false;
  }
  if (scope.role == UserRole::Group && scope.userCode != 7) {
    std::fprintf(stderr, "demo fixture defines group 7; use --role=group --user-code=7\n");
    return false;
  }
  return true;
}

bool isAuthorizedForScope(const TradeInput& trade, const Scope& scope,
                          const std::unordered_set<DealerId>& groupDealers) {
  switch (scope.role) {
    case UserRole::Broker: return trade.accountCode == scope.userCode;
    case UserRole::Dealer: return trade.userId == scope.userCode;
    case UserRole::Group: return groupDealers.find(trade.userId) != groupDealers.end();
    case UserRole::Admin:
    case UserRole::SuperAdmin:
    default: return true;
  }
}

struct ReceiveState {
  Scope scope;
  std::unordered_set<DealerId> groupDealers{100u, 101u};
  uint64_t received = 0;
  uint64_t malformed = 0;
  uint64_t unauthorized = 0;
  uint64_t checksum = 0;
  int64_t lastInId = 0;

  void onFragment(const concurrent::AtomicBuffer& buffer, util::index_t offset,
                  util::index_t length, const concurrent::logbuffer::Header&) {
    TradeInput trade;
    size_t consumed = 0;
    const uint8_t* bytes = buffer.buffer() + offset;
    if (!sbe::decodeTrade(bytes, static_cast<size_t>(length), trade, &consumed) ||
        consumed != static_cast<size_t>(length)) {
      ++malformed;
      return;
    }
    if (!isAuthorizedForScope(trade, scope, groupDealers)) ++unauthorized;
    checksum += static_cast<uint64_t>(trade.inId) + trade.accountCode + trade.userId +
                static_cast<uint64_t>(trade.tradePrice);
    lastInId = trade.inId;
    ++received;
  }
};

TradeInput makeDemoTrade(int i) {
  TradeInput t;
  t.inId = static_cast<int64_t>(i) + 1;
  t.sqlDateTime = 1800000000000000LL + i;
  t.dateTime = 1800000000000000LL + i;
  t.tradeNum = "TRD-" + std::to_string(i + 1);
  t.orderNum = "ORD-" + std::to_string((i % 250) + 1);
  t.mainTradeId = "MAIN-" + std::to_string((i % 50) + 1);
  t.customId = "CUST-" + std::to_string((i % 25) + 1);
  t.userId = static_cast<DealerId>(100 + (i % 3));
  t.accountCode = static_cast<BrokerId>((i % 2) == 0 ? 42 : 43);
  t.terminalId = "TERM-01";
  t.ctclId = "CTCL-01";
  t.algoId = (i % 4 == 0) ? "ALGO-A" : "";
  t.memberCode = "MEM-01";
  t.scripCode = static_cast<ScripId>((i % 5) + 1);
  t.exchange = static_cast<ExchId>((i % 3) + 1);
  t.optType = static_cast<uint8_t>(i % 3);
  t.buySellFlag = static_cast<uint8_t>(i % 2);
  t.expiryDate = 20261231;
  t.strikePrice = 2500000 + static_cast<int64_t>(i % 20) * 10000;
  t.scripDesc = "DEMO-SCRIP";
  t.securityType = "OPT";
  t.tradeQty = (i % 100) + 1;
  t.pendingQty = i % 4;
  t.tradePrice = 1250000 + static_cast<int64_t>(i % 100) * 100;
  t.refText = "IPC-DEMO";
  return t;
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
  Scope scope;
  std::string aeronDir;
  int messages = 100;
  if (!parseScope(argc, argv, scope, aeronDir, messages)) {
    std::fprintf(stderr, "usage: live_trades_aeron_ipc [--dir=PATH] [--messages=N] [--role=admin|superadmin|broker|dealer|group] [--user-code=N]\n");
    return 2;
  }

  try {
    Engine engine;
    engine.reserve(static_cast<size_t>(messages));
    ChannelHub hub(engine);
    const std::vector<DealerId> groupMembers{100u, 101u};
    hub.setGroupDealers(7u, groupMembers);

    Context context;
    if (!aeronDir.empty()) context.aeronDir(aeronDir);
    std::shared_ptr<Aeron> client = Aeron::connect(context);
    const std::string channel = "aeron:ipc";
    int32_t streamId = 0;
    if (!aeron_transport::streamIdForScope(scope, streamId)) {
      std::fprintf(stderr, "scope code does not fit Aeron stream mapping\n");
      return 2;
    }
    const int64_t pubRegistration = client->addPublication(channel, streamId);
    const int64_t subRegistration = client->addSubscription(channel, streamId);
    std::shared_ptr<Publication> publication;
    std::shared_ptr<aeron::Subscription> aeronSubscription;

    if (!waitFor([&] {
          // Aeron removes a registration from its pending map once resolved, so only
          // ask for each handle until the first successful resolution.
          if (!publication) publication = client->findPublication(pubRegistration);
          if (!aeronSubscription) aeronSubscription = client->findSubscription(subRegistration);
          return publication && aeronSubscription;
        }, 10000)) {
      std::fprintf(stderr, "timed out creating Aeron IPC publication/subscription; is aeronmd running with the same --dir?\n");
      return 4;
    }
    if (!waitFor([&] { return publication->isConnected() && aeronSubscription->isConnected(); }, 10000)) {
      std::fprintf(stderr, "Aeron IPC publication/subscription did not connect\n");
      return 5;
    }

    ReceiveState receive;
    receive.scope = scope;
    FragmentAssembler assembler([&receive](const concurrent::AtomicBuffer& buffer,
                                           util::index_t offset, util::index_t length,
                                           const concurrent::logbuffer::Header& header) {
      receive.onFragment(buffer, offset, length, header);
    });
    auto pollConsumer = [&] { return aeronSubscription->poll(assembler.handler(), 10); };
    AeronRoleChannelDispatcher dispatcher(engine, hub);
    RoleChannelRegistration registration;
    std::shared_ptr<FramePublisher> publisher = std::make_shared<aeron_transport::SbePublisher>(publication);
    if (!dispatcher.addScope(scope, publisher, static_cast<size_t>(messages) + 16, registration)) {
      std::fprintf(stderr, "could not register the role scope with the Aeron dispatcher\n");
      return 3;
    }
    if (!registration.firstPage.rowIndices.empty()) {
      std::fprintf(stderr, "expected an empty initial snapshot in the demo\n");
      return 3;
    }

    uint64_t published = 0;
    uint64_t expectedPublished = 0;
    uint64_t filtered = 0;

    for (int i = 0; i < messages; ++i) {
      const TradeInput input = makeDemoTrade(i);
      if (!engine.onTrade(input)) {
        std::fprintf(stderr, "engine rejected duplicate demo inId=%lld\n", static_cast<long long>(input.inId));
        return 6;
      }
      dispatcher.pumpEngine();
      published += dispatcher.pumpTransport();
      RoleChannelStats channelStats;
      if (!dispatcher.stats(scope, channelStats) || channelStats.failed) {
        std::fprintf(stderr, "Aeron role channel failed during the demo (reason=%u)\n",
                     static_cast<unsigned>(channelStats.failure));
        return 7;
      }
      // Count all engine rows not routed to this subscriber for a clear filtering report.
      if (isAuthorizedForScope(input, scope, std::unordered_set<DealerId>{100u, 101u})) ++expectedPublished;
      else ++filtered;
      pollConsumer();
    }

    const bool drained = waitFor([&] {
      published += dispatcher.pumpTransport();
      pollConsumer();
      RoleChannelStats channelStats;
      if (!dispatcher.stats(scope, channelStats) || channelStats.failed) return true;
      return published >= expectedPublished && receive.received >= published;
    }, 10000);
    RoleChannelStats finalStats;
    if (!drained || !dispatcher.stats(scope, finalStats) || finalStats.failed || published != expectedPublished ||
        receive.received != published) {
      std::fprintf(stderr, "timed out or failed draining IPC messages: expected=%llu published=%llu received=%llu\n",
                   static_cast<unsigned long long>(expectedPublished),
                   static_cast<unsigned long long>(published), static_cast<unsigned long long>(receive.received));
      return 8;
    }

    const uint64_t backPressureCount = finalStats.backPressureRetries;

    std::printf("LiveTrades Aeron IPC round-trip\n");
    std::printf("  channel: aeron:ipc\n  streamId: %d\n  role: %s (userCode=%u)\n",
                registration.streamId, roleName(scope.role), scope.userCode);
    std::printf("  engine rows: %d\n  published to scope: %llu\n  filtered out by ChannelHub: %llu\n",
                messages, static_cast<unsigned long long>(published), static_cast<unsigned long long>(filtered));
    std::printf("  decoded: %llu\n  malformed: %llu\n  unauthorized decoded: %llu\n",
                static_cast<unsigned long long>(receive.received),
                static_cast<unsigned long long>(receive.malformed),
                static_cast<unsigned long long>(receive.unauthorized));
    std::printf("  offer backpressure/admin retries: %llu\n  checksum: %llu\n  last inId: %lld\n",
                static_cast<unsigned long long>(backPressureCount),
                static_cast<unsigned long long>(receive.checksum),
                static_cast<long long>(receive.lastInId));

    if (receive.received != published || receive.malformed != 0 || receive.unauthorized != 0) return 9;
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "Aeron IPC demo failed: %s\n", e.what());
    return 10;
  }
}
