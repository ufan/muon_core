#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace muon::daq {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

// Non-owning C++17 byte view (avoids C++20 std::span requirement on GCC 9/10 Buildroot).
struct ByteSpan {
  const std::byte* data{nullptr};
  std::size_t size{0};

  [[nodiscard]] constexpr bool empty() const noexcept { return size == 0; }
};

enum class Health {
  kOk,
  kDegraded,
  kFault,
};

enum class FaultSubstate {
  kNone,
  kRecovering,
  kLatched,
};

enum class LinkState {
  kOffline,
  kProbing,
  kOnline,
  kDegraded,
  kLost,
};

enum class StorageState {
  kDisabled,
  kReady,
  kRecording,
  kLowWatermark,
  kFull,
};

enum class ContinuityState {
  kClean,
  kGapsDetected,
};

struct ContinuityMetrics {
  ContinuityState state{ContinuityState::kClean};
  std::uint64_t valid_frames{0};
  std::uint64_t dropped_frames{0};
  std::uint64_t crc_errors{0};
  std::uint64_t validated_live_time_ns{0};
};

struct BoardCapabilities {
  bool requires_explicit_link_probe{true};
  bool preserves_volatile_on_stop{false};
  bool supports_state_reconciliation{false};
  bool has_command_correlation_ids{false};
  bool supports_hardware_pause{false};
  bool supports_dedicated_reset_opcode{false};
  std::size_t command_align_avoid_bytes{0};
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
