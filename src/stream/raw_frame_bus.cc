#include "muon/daq/stream/raw_frame_bus.hh"

namespace muon::daq {

std::size_t RawFrameBus::Subscribe(RawFrameConsumer consumer) {
  const std::size_t id = next_subscription_id_++;
  consumers_.emplace(id, std::move(consumer));
  return id;
}

bool RawFrameBus::Unsubscribe(std::size_t subscription_id) {
  return consumers_.erase(subscription_id) > 0;
}

void RawFrameBus::Publish(const RawFrameChunk& chunk) const {
  for (const auto& [_, consumer] : consumers_) {
    consumer(chunk);
  }
}

}  // namespace muon::daq
