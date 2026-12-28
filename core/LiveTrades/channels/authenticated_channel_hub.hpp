#pragma once

// Authorization boundary for channel subscriptions. A request's Scope is never
// trusted; it is replaced by the Scope returned from the configured verifier.

#include "auth.hpp"
#include "channel_hub.hpp"

#include <string>

namespace rms { namespace trades {

class AuthenticatedChannelHub {
public:
  AuthenticatedChannelHub(ChannelHub& hub, const TokenVerifier& verifier)
      : hub_(hub), verifier_(verifier) {}

  // Must be called on the engine writer thread, like ChannelHub::subscribe().
  // Returns false for invalid/expired credentials. On success, `request.scope`
  // is overwritten from the verified identity before it reaches the hub.
  bool subscribe(const std::string& token, SubscribeRequest request,
                 ChannelHub::SubscribeResult& result) {
    Scope verifiedScope;
    if (!verifier_.verify(token, verifiedScope)) return false;
    request.scope = verifiedScope;
    result = hub_.subscribe(request);
    return true;
  }

private:
  ChannelHub& hub_;
  const TokenVerifier& verifier_;
};

}} // namespace rms::trades
