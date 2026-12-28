#pragma once

// Small Aeron adapter for one role-scoped Publication. The caller retains the
// frame and retries offer() after BACK_PRESSURED / ADMIN_ACTION. A single
// publisher instance should be offered from one transport thread.

#include "aeron_role_dispatcher.hpp"

#include "Aeron.h"

#include <cstdint>
#include <limits>
#include <memory>

namespace rms { namespace trades { namespace aeron_transport {

class SbePublisher : public FramePublisher {
public:
  explicit SbePublisher(const std::shared_ptr<aeron::Publication>& publication)
      : publication_(publication) {}

  OfferResult offer(const SbeDeliveryQueue::FramePtr& frame) override {
    if (!publication_ || !frame || frame->empty() ||
        frame->size() > static_cast<size_t>(std::numeric_limits<aeron::util::index_t>::max())) {
      return OfferResult::Failed;
    }
    aeron::concurrent::AtomicBuffer buffer(const_cast<uint8_t*>(frame->data()), frame->size());
    const int64_t result = publication_->offer(buffer, 0, static_cast<aeron::util::index_t>(frame->size()));
    if (result > 0) return OfferResult::Accepted;
    if (result == aeron::BACK_PRESSURED || result == aeron::ADMIN_ACTION) return OfferResult::BackPressured;
    if (result == aeron::NOT_CONNECTED) return OfferResult::Disconnected;
    return OfferResult::Failed;
  }

private:
  std::shared_ptr<aeron::Publication> publication_;
};

}}} // namespace rms::trades::aeron_transport
