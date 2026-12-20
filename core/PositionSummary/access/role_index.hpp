#pragma once

#include "../types/types.hpp"

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rms {

// Result of resolving [Friskit].[Get_PositionSummary_V2] role visibility.
struct RoleFilter {
  enum class Mode : uint8_t { All, Single, Set, None };

  Mode                                mode           = Mode::None;
  uint32_t                            singleEntity   = 0;
  const std::unordered_set<BrokerId>* allowedBrokers = nullptr;
  const std::unordered_set<DealerId>* allowedDealers = nullptr;

  bool allows(uint32_t entity, bool isBrokerView) const {
    switch (mode) {
      case Mode::All:    return true;
      case Mode::Single: return entity == singleEntity;
      case Mode::Set:
        if (isBrokerView) {
          return allowedBrokers && allowedBrokers->find(entity) != allowedBrokers->end();
        }
        return allowedDealers && allowedDealers->find(entity) != allowedDealers->end();
      case Mode::None:
      default:
        return false;
    }
  }
};

// Maintains dynamic visibility derived from Config_DealerMap + tbTradeBook:
//   GROUP  -> Dealers (Config_DealerMap), Brokers (traded by those dealers)
//   BROKER -> Dealers (traded on that broker)
class RoleIndex {
public:
  void setGroupDealers(GroupId groupId, const std::vector<DealerId>& dealers);
  void recordTrade(DealerId dealer, BrokerId broker);
  RoleFilter resolve(UserRole role, uint32_t userCode, EntityType userType) const;

private:
  std::unordered_map<GroupId,  std::unordered_set<DealerId>> groupDealers_;
  std::unordered_map<DealerId, std::vector<GroupId>>         dealerGroups_;
  std::unordered_map<GroupId,  std::unordered_set<BrokerId>> groupBrokers_;
  std::unordered_map<BrokerId, std::unordered_set<DealerId>> brokerDealers_;
};

} // namespace rms
