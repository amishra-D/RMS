#pragma once

// Converts a ChannelHub row-index subscription into an owned SBE byte-frame queue.
// encodePending() must run on the engine writer thread; pop() may run on the
// transport thread and never reads Engine storage.

#include "../channels/subscription.hpp"
#include "../engine/engine.hpp"
#include "../sbe/trade_codec.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace rms { namespace trades {

class SbeDeliveryQueue {
public:
  using Frame = std::vector<uint8_t>;
  using FramePtr = std::shared_ptr<const Frame>;

  explicit SbeDeliveryQueue(const std::shared_ptr<Subscription>& subscription)
      : subscription_(subscription), frames_(subscription ? subscription->queueCapacity() : 1) {}

  SbeDeliveryQueue(const SbeDeliveryQueue&) = delete;
  SbeDeliveryQueue& operator=(const SbeDeliveryQueue&) = delete;

  // Call after ChannelHub::pump(), on the same thread that mutates Engine.
  // Returns false permanently if encoding fails or the transport queue fills.
  bool encodePending(const Engine& engine) {
    if (!subscription_ || failed_.load(std::memory_order_acquire)) return false;

    uint32_t rowIndex = 0;
    while (subscription_->pop(rowIndex)) {
      const TradeRow& row = engine.row(rowIndex);
      const StringPool& strings = engine.strings();
      const size_t length = sbe::encodedLength(row, strings);
      if (length == 0) return fail("invalid or oversized SBE trade length");

      Frame frame(length);
      size_t written = 0;
      if (!sbe::encodeTrade(row, strings, frame.data(), frame.size(), written) || written != length) {
        return fail("SBE encoding failed");
      }

      FramePtr owned = std::make_shared<const Frame>(std::move(frame));
      if (!frames_.push(owned)) return fail("SBE delivery queue is full");
    }
    return true;
  }

  // Transport thread only. The returned bytes own their storage and remain valid
  // after the queue slot is reused.
  bool pop(FramePtr& frame) { return frames_.pop(frame); }
  bool failed() const { return failed_.load(std::memory_order_acquire); }
  const std::string& error() const { return error_; } // read on the engine writer thread

private:
  bool fail(const char* reason) {
    error_ = reason;
    failed_.store(true, std::memory_order_release);
    return false;
  }

  std::shared_ptr<Subscription> subscription_;
  SpscQueue<FramePtr> frames_;
  std::atomic<bool> failed_{false};
  std::string error_;
};

}} // namespace rms::trades
