#pragma once

#include "../types/types.hpp"

#include <cstdint>

namespace rms {
namespace trades {

// Which slice of the blotter a connected user may see.
// Comes from the verified token, never from anything the client sends.
struct Scope {
  UserRole role     = UserRole::Admin;
  uint32_t userCode = 0;  // BrokerId / GroupId / DealerId depending on role; ignored for Admin
};

// Admin and SuperAdmin share one channel: the engine treats both as unscoped.
enum class ChannelKind : uint8_t {
  All    = 0,
  Broker = 1,
  Dealer = 2,
  Group  = 3
};

inline ChannelKind channelKindOf(UserRole role) {
  switch (role) {
    case UserRole::Broker: return ChannelKind::Broker;
    case UserRole::Dealer: return ChannelKind::Dealer;
    case UserRole::Group:  return ChannelKind::Group;
    default:               return ChannelKind::All;
  }
}

// One integer per channel: kind in the top 32 bits, code in the bottom 32.
// Used directly as the hash-map key, so no strings on the hot path.
using ChannelKey = uint64_t;

inline ChannelKey makeChannelKey(ChannelKind kind, uint32_t code) {
  return (static_cast<uint64_t>(kind) << 32) | static_cast<uint64_t>(code);
}

inline ChannelKey channelKeyFor(const Scope& s) {
  const ChannelKind k = channelKindOf(s.role);
  return makeChannelKey(k, k == ChannelKind::All ? 0u : s.userCode);
}

} // namespace trades
} // namespace rms
