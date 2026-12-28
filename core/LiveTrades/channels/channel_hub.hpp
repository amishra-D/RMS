#pragma once

#include "../engine/engine.hpp"
#include "fanout.hpp"
#include "scope.hpp"
#include "subscription.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace rms {
namespace trades {

struct HubStats {
  uint64_t rowsPumped = 0;  // trades examined
  uint64_t deliveries = 0;  // (trade, subscriber) pairs queued
  uint64_t overflows  = 0;  // subscribers cut off for being too slow
};

// The live layer on top of the engine. It only READS the engine (const reference):
// it never appends, changes or deletes anything in it.
//
// Threading (current rule, see README): subscribe / unsubscribe / page / pump are all called
// from the SAME thread that calls Engine::onTrade. Only Subscription::pop() and
// Subscription::overflowed() are meant for other threads.
class ChannelHub {
public:
  // Trades already in the engine at this point are history, not live.
  explicit ChannelHub(const Engine& engine);

  ChannelHub(const ChannelHub&)            = delete;
  ChannelHub& operator=(const ChannelHub&) = delete;

  // Mirror of Engine::setGroupDealers: call it with the same arguments, same time.
  void setGroupDealers(GroupId groupId, const std::vector<DealerId>& dealers);

  struct SubscribeResult {
    std::shared_ptr<Subscription> sub;
    TradePage                     firstPage;  // snapshot from Engine::queryTrades
  };

  // Opens a view: runs the engine query for the first page, then registers the subscriber
  // so every later matching trade is queued for it.
  SubscribeResult subscribe(const SubscribeRequest& req);

  // Any further page (scroll, previous/next). Scope and filters come from the subscription,
  // so the client can change only the cursor, direction and size.
  TradePage page(const Subscription&             sub,
                 bool                            backward,
                 const std::vector<CursorValue>& cursor,
                 int32_t                         limit = 0) const;

  void unsubscribe(SubscriptionId id);

  // Call after the engine has appended new trades (for example after each batch from the
  // ring buffer). Sends each new trade to every matching subscriber. Returns trades processed.
  size_t pump();

  size_t          subscriberCount() const { return byId_.size(); }
  const HubStats& stats() const { return stats_; }

private:
  const Engine&  engine_;
  FanoutResolver fan_;
  size_t         pumped_;        // engine rows [0, pumped_) have been handled
  SubscriptionId nextId_ = 1;
  HubStats       stats_;

  std::unordered_map<ChannelKey, std::vector<std::shared_ptr<Subscription>>, IntHash64> channels_;
  std::unordered_map<SubscriptionId, std::shared_ptr<Subscription>, IntHash64>           byId_;
  std::vector<ChannelKey> keys_;  // scratch, reused for every trade
};

} // namespace trades
} // namespace rms
