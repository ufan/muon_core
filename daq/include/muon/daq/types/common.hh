#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace muon::daq {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

enum class Health {
  kOk,
  kDegraded,
  kFault,
};

struct CommandContext {
  std::string name;
  std::optional<std::uint8_t> op_type;
  std::vector<std::uint8_t> payload;
  TimePoint issued_at{};
};

struct StatusFrame {
  std::uint8_t return_op_type{0};
  std::uint8_t value{0};
  bool decode_ok{false};
};

struct RawFrameChunk {
  std::vector<std::byte> bytes;
  std::string source_id;
  TimePoint observed_at{};
};

}  // namespace muon::daq
