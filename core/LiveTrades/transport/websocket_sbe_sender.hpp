#pragma once

// Transport adapter from owned SBE frames to one WebSocket session.
// The concrete WebSocket library remains with the host service. Call pump()
// on that session's I/O thread; asynchronous writers must retain the FramePtr
// until the write completes.

#include "sbe_delivery_queue.hpp"

#include <cstddef>
#include <memory>

namespace rms { namespace trades {

class WebSocketBinarySink {
public:
  virtual ~WebSocketBinarySink() = default;

  // Return true only after accepting the frame for delivery. The sink must keep
  // its shared ownership while an asynchronous WebSocket write is in flight.
  // Return false to apply backpressure; the sender will retry this same frame.
  virtual bool sendBinary(const SbeDeliveryQueue::FramePtr& frame) = 0;
};

class WebSocketSbeSender {
public:
  WebSocketSbeSender(SbeDeliveryQueue& source, WebSocketBinarySink& sink)
      : source_(source), sink_(sink) {}

  WebSocketSbeSender(const WebSocketSbeSender&) = delete;
  WebSocketSbeSender& operator=(const WebSocketSbeSender&) = delete;

  // Call on the WebSocket session's I/O thread. Frames remain ordered. If the
  // sink is backpressured, pendingFrame_ is retained for the next pump call.
  size_t pump(size_t maxFrames = static_cast<size_t>(-1)) {
    size_t sent = 0;
    while (sent < maxFrames) {
      if (!pendingFrame_ && !source_.pop(pendingFrame_)) break;
      if (!sink_.sendBinary(pendingFrame_)) break;
      pendingFrame_.reset();
      ++sent;
    }
    return sent;
  }

  bool backpressured() const { return static_cast<bool>(pendingFrame_); }

private:
  SbeDeliveryQueue& source_;
  WebSocketBinarySink& sink_;
  SbeDeliveryQueue::FramePtr pendingFrame_;
};

}} // namespace rms::trades
