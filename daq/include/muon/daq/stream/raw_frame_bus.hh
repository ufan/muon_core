#pragma once

#include <cstddef>
#include <functional>
#include <unordered_map>

#include "muon/daq/types/common.hh"

namespace muon::daq {

using RawFrameConsumer = std::function<void(const RawFrameChunk&)>;

class RawFrameBus {
 public:
  std::size_t Subscribe(RawFrameConsumer consumer);
  bool Unsubscribe(std::size_t subscription_id);
  void Publish(const RawFrameChunk& chunk) const;

 private:
  std::size_t next_subscription_id_{1};
  std::unordered_map<std::size_t, RawFrameConsumer> consumers_;
};

}  // namespace muon::daq
