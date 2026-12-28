#pragma once

#include "../channels/scope.hpp"

#include <cstdint>

namespace rms { namespace trades { namespace aeron_transport {

constexpr uint32_t kMaxScopeCode = 1u << 28;
constexpr int32_t kScopeStreamBase = static_cast<int32_t>(1u << 30);

// A role scope maps to a stable Aeron stream id. Admin and SuperAdmin share
// the unscoped stream; broker, dealer, and group codes occupy the low 28 bits.
inline bool streamIdForScope(const Scope& scope, int32_t& streamId) {
  const ChannelKind kind = channelKindOf(scope.role);
  if (kind != ChannelKind::All && scope.userCode >= kMaxScopeCode) return false;
  const uint32_t code = kind == ChannelKind::All ? 0u : scope.userCode;
  streamId = kScopeStreamBase | (static_cast<int32_t>(kind) << 28) |
             static_cast<int32_t>(code);
  return true;
}

}}} // namespace rms::trades::aeron_transport
