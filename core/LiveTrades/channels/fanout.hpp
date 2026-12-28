#pragma once

#include "../rows/rows.hpp"
#include "../types/types.hpp"
#include "scope.hpp"

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rms {
namespace trades {

// Answers: "a new trade just arrived, which channels should it be sent to?"
//
// The rule is exactly the engine's role scoping (Engine::allowRole):
//   Admin/SuperAdmin -> every trade              (ChannelKind::All)
//   Broker           -> accountCode == code      (ChannelKind::Broker)
//   Dealer           -> userId == code           (ChannelKind::Dealer)
//   Group            -> userId is in the group   (ChannelKind::Group, one per group)
//
// The engine only stores group -> dealers. A trade needs the opposite direction
// (dealer -> groups), so this class keeps that reverse map.
class FanoutResolver {
public:
  // Mirror of Engine::setGroupDealers. Call both whenever Config_DealerMap changes.
  // Replaces the group's previous membership.
  void setGroupDealers(GroupId groupId, const std::vector<DealerId>& dealers) {
    auto old = dealersOfGroup_.find(groupId);
    if (old != dealersOfGroup_.end()) {
      for (DealerId d : old->second) {
        auto it = groupsOfDealer_.find(d);
        if (it == groupsOfDealer_.end()) continue;
        std::vector<GroupId>& v = it->second;
        v.erase(std::remove(v.begin(), v.end(), groupId), v.end());
        if (v.empty()) groupsOfDealer_.erase(it);
      }
    }

    std::vector<DealerId>        uniqueVec;
    std::unordered_set<DealerId> seen;
    uniqueVec.reserve(dealers.size());
    for (DealerId d : dealers) {
      if (seen.insert(d).second) {
        uniqueVec.push_back(d);
        groupsOfDealer_[d].push_back(groupId);
      }
    }
    dealersOfGroup_[groupId] = std::move(uniqueVec);
  }

  // Appends the key of every channel that should receive this trade. Does not clear
  // `out`. Reserve a few slots once and reuse it: no allocation per trade.
  void resolve(const TradeRow& row, std::vector<ChannelKey>& out) const {
    out.push_back(makeChannelKey(ChannelKind::All, 0u));
    out.push_back(makeChannelKey(ChannelKind::Broker, row.accountCode));
    out.push_back(makeChannelKey(ChannelKind::Dealer, row.userId));
    auto it = groupsOfDealer_.find(row.userId);
    if (it != groupsOfDealer_.end()) {
      for (GroupId g : it->second) {
        out.push_back(makeChannelKey(ChannelKind::Group, g));
      }
    }
  }

private:
  std::unordered_map<GroupId, std::vector<DealerId>, IntHash64>  dealersOfGroup_;
  std::unordered_map<DealerId, std::vector<GroupId>, IntHash64>  groupsOfDealer_;
};

} // namespace trades
} // namespace rms
