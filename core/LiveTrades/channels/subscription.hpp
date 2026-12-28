#pragma once

#include "../types/types.hpp"
#include "row_filter.hpp"
#include "scope.hpp"
#include "spsc_queue.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace rms {
namespace trades {

using SubscriptionId = uint64_t;

// What a client asks for when it opens a view.
struct SubscribeRequest {
  Scope                   scope;                  // from the verified token, never from the client
  std::vector<FilterPred> filters;                // optional: narrow what the user sees
  std::vector<SortKey>    orderBy;                // empty = engine default (DateTime DESC, InId DESC)
  int32_t                 limit         = 100;    // page size
  size_t                  queueCapacity = 4096;   // live trades that can wait for a slow client
};

class ChannelHub;

// One open view of one client. The hub fills it from the engine thread;
// the sending thread drains it with pop().
class Subscription {
public:
  Subscription(SubscriptionId id, const SubscribeRequest& req, uint32_t liveFromRow)
      : id_(id),
        scope_(req.scope),
        key_(channelKeyFor(req.scope)),
        filters_(req.filters),
        orderBy_(req.orderBy),
        limit_(req.limit),
        filter_(req.filters),
        liveFromRow_(liveFromRow),
        queue_(req.queueCapacity) {}

  SubscriptionId                 id() const { return id_; }
  const Scope&                   scope() const { return scope_; }
  ChannelKey                     key() const { return key_; }
  const std::vector<FilterPred>& filters() const { return filters_; }
  const std::vector<SortKey>&    orderBy() const { return orderBy_; }
  int32_t                        limit() const { return limit_; }
  const LiveFilter&              filter() const { return filter_; }
  size_t                         queueCapacity() const { return queue_.capacity(); }

  // Trades with row index >= this are "live". Older ones were already in the first page.
  uint32_t liveFromRow() const { return liveFromRow_; }

  // ---- Sending thread ----
  // Next live trade for this client, as an engine row index. False when nothing is waiting.
  bool pop(uint32_t& rowIdx) { return queue_.pop(rowIdx); }
  // True if the client fell too far behind and live delivery stopped. The client must
  // unsubscribe and subscribe again to get a fresh first page.
  bool overflowed() const { return overflowed_.load(std::memory_order_acquire); }

private:
  friend class ChannelHub;
  bool push(uint32_t rowIdx) { return queue_.push(rowIdx); }
  void markOverflowed() { overflowed_.store(true, std::memory_order_release); }

  SubscriptionId          id_;
  Scope                   scope_;
  ChannelKey              key_;
  std::vector<FilterPred> filters_;
  std::vector<SortKey>    orderBy_;
  int32_t                 limit_;
  LiveFilter              filter_;
  uint32_t                liveFromRow_;
  SpscQueue<uint32_t>     queue_;
  std::atomic<bool>       overflowed_{false};
};

} // namespace trades
} // namespace rms
