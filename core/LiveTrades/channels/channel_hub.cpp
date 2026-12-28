#include "channel_hub.hpp"

#include <algorithm>

namespace rms {
namespace trades {

namespace {

TradeQuery makeQuery(const Subscription& sub) {
  TradeQuery q;
  q.role     = sub.scope().role;
  q.userCode = sub.scope().userCode;
  q.limit    = sub.limit();
  q.filters  = sub.filters();
  q.orderBy  = sub.orderBy();
  return q;
}

} // namespace

ChannelHub::ChannelHub(const Engine& engine) : engine_(engine), pumped_(engine.size()) {
  keys_.reserve(16);
}

void ChannelHub::setGroupDealers(GroupId groupId, const std::vector<DealerId>& dealers) {
  fan_.setGroupDealers(groupId, dealers);
}

ChannelHub::SubscribeResult ChannelHub::subscribe(const SubscribeRequest& req) {
  SubscribeResult res;
  // Everything the engine holds right now goes into the first page; only later rows are live.
  const uint32_t liveFrom = static_cast<uint32_t>(engine_.size());
  res.sub                 = std::make_shared<Subscription>(nextId_++, req, liveFrom);
  res.firstPage           = engine_.queryTrades(makeQuery(*res.sub));

  byId_[res.sub->id()] = res.sub;
  channels_[res.sub->key()].push_back(res.sub);
  return res;
}

TradePage ChannelHub::page(const Subscription&             sub,
                           bool                            backward,
                           const std::vector<CursorValue>& cursor,
                           int32_t                         limit) const {
  TradeQuery q = makeQuery(sub);
  if (limit > 0) q.limit = limit;
  q.backward   = backward;
  q.hasCursor  = !cursor.empty();
  q.seekCursor = cursor;
  return engine_.queryTrades(q);
}

void ChannelHub::unsubscribe(SubscriptionId id) {
  auto it = byId_.find(id);
  if (it == byId_.end()) return;

  auto cit = channels_.find(it->second->key());
  if (cit != channels_.end()) {
    std::vector<std::shared_ptr<Subscription>>& v = cit->second;
    v.erase(std::remove(v.begin(), v.end(), it->second), v.end());
    if (v.empty()) channels_.erase(cit);
  }
  byId_.erase(it);
}

size_t ChannelHub::pump() {
  const size_t begin = pumped_;
  const size_t end   = engine_.size();

  if (!channels_.empty()) {
    for (size_t i = begin; i < end; ++i) {
      const uint32_t  idx = static_cast<uint32_t>(i);
      const TradeRow& row = engine_.row(idx);

      keys_.clear();
      fan_.resolve(row, keys_);

      for (ChannelKey k : keys_) {
        auto it = channels_.find(k);
        if (it == channels_.end()) continue;  // nobody is watching this channel

        for (const std::shared_ptr<Subscription>& s : it->second) {
          if (idx < s->liveFromRow()) continue;                        // already in its first page
          if (s->overflowed()) continue;                               // cut off, waiting to resubscribe
          if (!s->filter().matches(row, engine_.strings())) continue;  // user's own filters

          if (s->push(idx)) {
            ++stats_.deliveries;
          } else {
            s->markOverflowed();
            ++stats_.overflows;
          }
        }
      }
    }
  }

  pumped_ = end;
  stats_.rowsPumped += end - begin;
  return end - begin;
}

} // namespace trades
} // namespace rms
