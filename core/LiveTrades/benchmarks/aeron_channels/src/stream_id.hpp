#pragma once
// Maps a logical channel (kind + code) to an Aeron stream id.
//
// An Aeron "channel" is a URI (aeron:ipc, or aeron:udp?endpoint=...) plus a 32-bit stream id.
// One role channel = one stream id on the same URI. The mapping is a pure function, so the
// publisher and every subscriber compute the same id with no registry and no collisions:
//
//   bit 30       always 1   (keeps us far away from low ids used by Aeron tooling)
//   bits 28..29  kind       (All=0, Broker=1, Dealer=2, Group=3)
//   bits 0..27   code       (broker id / dealer id / group id; must be < 2^28)
#include <cstdint>

namespace bench {

enum class Kind : uint32_t { All = 0, Broker = 1, Dealer = 2, Group = 3 };

inline bool codeFits(uint32_t code) { return code < (1u << 28); }

inline int32_t streamIdFor(Kind kind, uint32_t code) {
  return static_cast<int32_t>((1u << 30) | (static_cast<uint32_t>(kind) << 28) | (code & 0x0FFFFFFFu));
}

inline Kind   kindOf(int32_t streamId) { return static_cast<Kind>((static_cast<uint32_t>(streamId) >> 28) & 0x3u); }
inline uint32_t codeOf(int32_t streamId) { return static_cast<uint32_t>(streamId) & 0x0FFFFFFFu; }

} // namespace bench
