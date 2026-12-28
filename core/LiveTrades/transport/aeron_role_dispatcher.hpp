#pragma once

#include "../channels/channel_hub.hpp"
#include "../channels/auth.hpp"
#include "aeron_stream_id.hpp"
#include "sbe_delivery_queue.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace rms { namespace trades { namespace aeron_transport {

enum class OfferResult : uint8_t { Accepted, BackPressured, Disconnected, Failed };
enum class ChannelFailure : uint8_t { None, HubOverflow, EncodeFailure, AeronDisconnected, AeronFailure };

class FramePublisher {
public:
  virtual ~FramePublisher() = default;
  virtual OfferResult offer(const SbeDeliveryQueue::FramePtr& frame) = 0;
};

struct RoleChannelRegistration {
  int32_t streamId = 0;
  std::shared_ptr<Subscription> subscription;
  TradePage firstPage;
};

struct RoleChannelStats {
  uint64_t framesPublished = 0;
  uint64_t backPressureRetries = 0;
  bool failed = false;
  ChannelFailure failure = ChannelFailure::None;
};

// Bridges ChannelHub's per-scope live queue to one Aeron stream per logical
// role scope. Register/remove scopes on the engine writer thread. Call
// pumpEngine() on that same thread after ingestion, and pumpTransport() from
// one dedicated sender thread. Multiple clients of the same scope should share
// one registered role channel and fan out from the trusted gateway.
class AeronRoleChannelDispatcher {
public:
  AeronRoleChannelDispatcher(const Engine& engine, ChannelHub& hub)
      : engine_(engine), hub_(hub), states_(std::make_shared<const StateList>()) {}

  AeronRoleChannelDispatcher(const AeronRoleChannelDispatcher&) = delete;
  AeronRoleChannelDispatcher& operator=(const AeronRoleChannelDispatcher&) = delete;

  // The scope must already be verified. The shared role stream intentionally
  // has no per-connection filter; apply user-specific filters at the gateway.
  // Returns false for an invalid stream mapping, duplicate scope, or null publisher.
  bool addScope(const Scope& verifiedScope, const std::shared_ptr<FramePublisher>& publisher,
                size_t queueCapacity, RoleChannelRegistration& out) {
    int32_t streamId = 0;
    if (!publisher || queueCapacity == 0 || !streamIdForScope(verifiedScope, streamId)) return false;
    const ChannelKey key = channelKeyFor(verifiedScope);
    std::shared_ptr<const StateList> before = std::atomic_load(&states_);
    // Remove a failed registration explicitly before replacing it so an old
    // sender snapshot cannot race a fresh stream registration.
    for (const auto& state : *before) if (state->key == key) return false;

    SubscribeRequest request;
    request.scope = verifiedScope;
    request.queueCapacity = queueCapacity;
    ChannelHub::SubscribeResult subscribed = hub_.subscribe(request);

    std::shared_ptr<State> state = std::make_shared<State>(key, streamId, publisher, subscribed.sub);
    StateList next(*before);
    next.push_back(state);
    std::atomic_store(&states_, std::shared_ptr<const StateList>(new StateList(std::move(next))));

    out.streamId = streamId;
    out.subscription = subscribed.sub;
    out.firstPage = std::move(subscribed.firstPage);
    return true;
  }

  // Authenticated entry point for the service boundary. The token is verified
  // before any ChannelHub subscription or Aeron stream registration is created.
  // For lower writer-thread latency, a gateway may verify on its I/O thread and
  // submit only the resulting trusted Scope to addScope().
  bool addAuthenticatedScope(const std::string& token, const TokenVerifier& verifier,
                             const std::shared_ptr<FramePublisher>& publisher,
                             size_t queueCapacity, RoleChannelRegistration& out) {
    Scope verifiedScope;
    if (!verifier.verify(token, verifiedScope)) return false;
    return addScope(verifiedScope, publisher, queueCapacity, out);
  }

  // Call only on the engine writer thread. Removes the Hub subscription and
  // publishes a new immutable state snapshot for the transport thread.
  bool removeScope(const Scope& scope) {
    const ChannelKey key = channelKeyFor(scope);
    std::shared_ptr<const StateList> before = std::atomic_load(&states_);
    StateList next;
    next.reserve(before->size());
    bool removed = false;
    for (const auto& state : *before) {
      if (state->key == key) {
        if (state->active.exchange(false, std::memory_order_acq_rel))
          hub_.unsubscribe(state->subscription->id());
        removed = true;
      } else if (state->active.load(std::memory_order_acquire)) {
        next.push_back(state);
      }
    }
    if (removed) std::atomic_store(&states_, std::shared_ptr<const StateList>(new StateList(std::move(next))));
    return removed;
  }

  // Engine writer thread: routes new rows through ChannelHub, then serializes
  // each active scope into its bounded SBE frame queue.
  size_t pumpEngine() {
    const size_t rows = hub_.pump();
    std::shared_ptr<const StateList> states = std::atomic_load(&states_);
    for (const auto& state : *states) {
      if (!state->active.load(std::memory_order_acquire)) continue;
      if (state->failed.load(std::memory_order_acquire)) {
        detachFailed(state);
        continue;
      }
      if (state->subscription->overflowed()) {
        state->setFailure(ChannelFailure::HubOverflow);
        detachFailed(state);
        continue;
      }
      if (!state->delivery.encodePending(engine_)) {
        state->setFailure(ChannelFailure::EncodeFailure);
        detachFailed(state);
      }
    }
    return rows;
  }

  // Sender thread: attempts up to maxOffersPerScope frames for each active
  // channel. Backpressure retains the exact pending frame for the next call.
  // Disconnection or a hard Aeron error fails that scope; no later frame is sent.
  size_t pumpTransport(size_t maxOffersPerScope = 64) {
    size_t published = 0;
    std::shared_ptr<const StateList> states = std::atomic_load(&states_);
    for (const auto& state : *states) {
      if (!state->active.load(std::memory_order_acquire) || state->failed.load(std::memory_order_acquire)) continue;
      size_t attempted = 0;
      while (attempted < maxOffersPerScope) {
        if (!state->pending && !state->delivery.pop(state->pending)) break;
        ++attempted;
        switch (state->publisher->offer(state->pending)) {
          case OfferResult::Accepted:
            state->pending.reset();
            state->framesPublished.fetch_add(1, std::memory_order_relaxed);
            ++published;
            break;
          case OfferResult::BackPressured:
            state->backPressureRetries.fetch_add(1, std::memory_order_relaxed);
            attempted = maxOffersPerScope; // retain pending and retry on next call
            break;
          case OfferResult::Disconnected:
            state->setFailure(ChannelFailure::AeronDisconnected);
            attempted = maxOffersPerScope;
            break;
          case OfferResult::Failed:
            state->setFailure(ChannelFailure::AeronFailure);
            attempted = maxOffersPerScope;
            break;
        }
      }
    }
    return published;
  }

  bool stats(const Scope& scope, RoleChannelStats& out) const {
    const ChannelKey key = channelKeyFor(scope);
    std::shared_ptr<const StateList> states = std::atomic_load(&states_);
    for (const auto& state : *states) {
      if (state->key != key) continue;
      out.framesPublished = state->framesPublished.load(std::memory_order_relaxed);
      out.backPressureRetries = state->backPressureRetries.load(std::memory_order_relaxed);
      out.failed = state->failed.load(std::memory_order_acquire);
      out.failure = state->failure.load(std::memory_order_acquire);
      return true;
    }
    return false;
  }

private:
  struct State {
    State(ChannelKey channelKey, int32_t id, std::shared_ptr<FramePublisher> out,
          const std::shared_ptr<Subscription>& sub)
        : key(channelKey), streamId(id), publisher(std::move(out)), subscription(sub), delivery(sub) {}

    void setFailure(ChannelFailure value) {
      failure.store(value, std::memory_order_relaxed);
      failed.store(true, std::memory_order_release);
    }

    ChannelKey key;
    int32_t streamId;
    std::shared_ptr<FramePublisher> publisher;
    std::shared_ptr<Subscription> subscription;
    SbeDeliveryQueue delivery;
    std::atomic<bool> active{true};
    std::atomic<bool> failed{false};
    std::atomic<ChannelFailure> failure{ChannelFailure::None};
    std::atomic<uint64_t> framesPublished{0};
    std::atomic<uint64_t> backPressureRetries{0};
    // Accessed only by pumpTransport's single sender thread.
    SbeDeliveryQueue::FramePtr pending;
  };
  using StateList = std::vector<std::shared_ptr<State>>;

  void detachFailed(const std::shared_ptr<State>& state) {
    if (state->active.exchange(false, std::memory_order_acq_rel)) hub_.unsubscribe(state->subscription->id());
  }

  const Engine& engine_;
  ChannelHub& hub_;
  std::shared_ptr<const StateList> states_;
};

}}} // namespace rms::trades::aeron_transport
