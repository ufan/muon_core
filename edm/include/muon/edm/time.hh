#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace muon::edm {

struct ByteSpan {
  const std::byte* data{nullptr};
  std::size_t size{0};

  [[nodiscard]] constexpr bool empty() const noexcept { return size == 0U; }
};

struct MutableByteSpan {
  std::byte* data{nullptr};
  std::size_t size{0};

  [[nodiscard]] constexpr bool empty() const noexcept { return size == 0U; }
};

// Matches core/contracts/system/time/timestamp.schema.json.
enum class SyncState : std::uint32_t {
  kSyncedNtp = 0,
  kSyncedPtp = 1,
  kSyncedGnss = 2,
  kHoldover = 3,
  kUnsynced = 4,
};

[[nodiscard]] inline const char* ToString(SyncState state) noexcept {
  switch (state) {
    case SyncState::kSyncedNtp:
      return "synced_ntp";
    case SyncState::kSyncedPtp:
      return "synced_ptp";
    case SyncState::kSyncedGnss:
      return "synced_gnss";
    case SyncState::kHoldover:
      return "holdover";
    case SyncState::kUnsynced:
      return "unsynced";
  }
  return "unsynced";
}

[[nodiscard]] inline bool ParseSyncState(const std::string& text, SyncState& out) noexcept {
  if (text == "synced_ntp") {
    out = SyncState::kSyncedNtp;
    return true;
  }
  if (text == "synced_ptp") {
    out = SyncState::kSyncedPtp;
    return true;
  }
  if (text == "synced_gnss") {
    out = SyncState::kSyncedGnss;
    return true;
  }
  if (text == "holdover") {
    out = SyncState::kHoldover;
    return true;
  }
  if (text == "unsynced") {
    out = SyncState::kUnsynced;
    return true;
  }
  return false;
}

struct HostTimestamp {
  std::uint64_t utc_ns{0};
  std::uint64_t mono_ns{0};
  std::string boot_id{};
  std::uint32_t uncertainty_ns{0};
  SyncState sync_state{SyncState::kUnsynced};
};

// Matches core/contracts/system/time/clock_correlation.schema.json.
struct ClockCorrelationRecord {
  std::uint64_t source_ticks{0};
  std::uint32_t tick_period_ns{8};
  std::uint32_t wrap_bits{32};
  std::uint64_t utc_ns{0};
  std::uint64_t mono_ns{0};
  std::uint32_t uncertainty_ns{0};
  SyncState sync_state{SyncState::kUnsynced};
};

enum class RawClockPolicy : std::uint8_t {
  kLiveEdge = 0,
  kReplayHostNow = 1,
  kReplayRecordedTime = 2,
};

[[nodiscard]] inline const char* RawClockPolicyName(RawClockPolicy policy) noexcept {
  switch (policy) {
    case RawClockPolicy::kLiveEdge:
      return "live_edge";
    case RawClockPolicy::kReplayHostNow:
      return "replay_host_now";
    case RawClockPolicy::kReplayRecordedTime:
      return "replay_recorded_time";
  }
  return "live_edge";
}

enum class ReplayPacingMode : std::uint8_t {
  kMaxThroughput = 0,
  kOriginalTime = 1,
  kScaledTime = 2,
};

[[nodiscard]] inline const char* ReplayPacingModeName(ReplayPacingMode mode) noexcept {
  switch (mode) {
    case ReplayPacingMode::kMaxThroughput:
      return "max_throughput";
    case ReplayPacingMode::kOriginalTime:
      return "original_time";
    case ReplayPacingMode::kScaledTime:
      return "scaled_time";
  }
  return "max_throughput";
}

[[nodiscard]] HostTimestamp CaptureHostTimestamp();

}  // namespace muon::edm
