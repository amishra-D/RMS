#include "role_index.hpp"

#include <algorithm>

namespace rms {

void RoleIndex::setGroupDealers(GroupId groupId, const std::vector<DealerId>& dealers) {
  auto& dealerSet = groupDealers_[groupId];
  for (DealerId d : dealerSet) {
    auto it = dealerGroups_.find(d);
    if (it != dealerGroups_.end()) {
      auto& vec = it->second;
      vec.erase(std::remove(vec.begin(), vec.end(), groupId), vec.end());
    }
  }
  dealerSet.clear();

  for (DealerId d : dealers) {
    dealerSet.insert(d);
    dealerGroups_[d].push_back(groupId);
    // Backfill brokers already traded by this dealer
    for (const auto& kv : brokerDealers_) {
      if (kv.second.find(d) != kv.second.end()) {
        groupBrokers_[groupId].insert(kv.first);
      }
    }
  }
}

void RoleIndex::recordTrade(DealerId dealer, BrokerId broker) {
  brokerDealers_[broker].insert(dealer);
  auto it = dealerGroups_.find(dealer);
  if (it != dealerGroups_.end()) {
    for (GroupId g : it->second) {
      groupBrokers_[g].insert(broker);
    }
  }
}

RoleFilter RoleIndex::resolve(UserRole role, uint32_t userCode, EntityType userType) const {
  RoleFilter f;
  const bool isBrokerView = (userType == EntityType::Broker);

  if (role == UserRole::Admin || role == UserRole::SuperAdmin) {
    f.mode = RoleFilter::Mode::All;
  } else if (role == UserRole::Broker && isBrokerView) {
    f.mode = RoleFilter::Mode::Single;
    f.singleEntity = userCode;
  } else if (role == UserRole::Broker && !isBrokerView) {
    auto it = brokerDealers_.find(userCode);
    if (it != brokerDealers_.end()) {
      f.mode = RoleFilter::Mode::Set;
      f.allowedDealers = &it->second;
    }
  } else if (role == UserRole::Group && isBrokerView) {
    auto it = groupBrokers_.find(userCode);
    if (it != groupBrokers_.end()) {
      f.mode = RoleFilter::Mode::Set;
      f.allowedBrokers = &it->second;
    }
  } else if (role == UserRole::Group && !isBrokerView) {
    auto it = groupDealers_.find(userCode);
    if (it != groupDealers_.end()) {
      f.mode = RoleFilter::Mode::Set;
      f.allowedDealers = &it->second;
    }
  } else if (role == UserRole::Dealer && !isBrokerView) {
    f.mode = RoleFilter::Mode::Single;
    f.singleEntity = userCode;
  }
  return f;
}

} // namespace rms
