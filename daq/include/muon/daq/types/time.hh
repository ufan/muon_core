#pragma once

#include <cstdint>
#include <string>

namespace muon::daq {

// Matches core/contracts/system/time/timestamp.schema.json.
enum class SyncState : std::uint32_t {
  kSyncedNtp = 0,
  kSyncedPtp = 1,
  kSyncedGnss = 2,
  kHoldover = 3,
  kUnsynced = 4,
};

struct HostTimestamp {
  std::uint64_t utc_ns{0};
  std::uint64_t mono_ns{0};
  std::string boot_id{};
  std::uint32_t uncertainty_ns{0};
  SyncState sync_state{SyncState::kUnsynced};
};

// Matches core/contracts/system/time/clock_correlation.schema.json and
// raw_segment_format.yaml record_type=4 (40-byte binary payload).
struct ClockCorrelationRecord {
  std::uint64_t source_ticks{0};
  std::uint32_t tick_period_ns{8};
  std::uint32_t wrap_bits{32};
  std::uint64_t utc_ns{0};
  std::uint64_t mono_ns{0};
  std::uint32_t uncertainty_ns{0};
  SyncState sync_state{SyncState::kUnsynced};
};

// Stateful unwrapper for 32-bit wrapping hardware tick counters (DAQ-5: fx3/gen1 8 ns counter
// wraps every 2^32 * 8 ns ~= 34.3597 s).
class WrappingTickUnwrapper32 {
 public:
  void Reset() noexcept {
    has_prev_ = false;
    prev_raw_ = 0;
    epoch_offset_ = 0;
  }

  [[nodiscard]] std::uint64_t Unwrap(std::uint32_t raw_ticks) noexcept {
    if (!has_prev_) {
      has_prev_ = true;
      prev_raw_ = raw_ticks;
      return static_cast<std::uint64_t>(raw_ticks);
    }
    if (raw_ticks < prev_raw_ && (prev_raw_ - raw_ticks) > 0x80000000U) {
      epoch_offset_ += (std::uint64_t{1} << 32U);
    }
    prev_raw_ = raw_ticks;
    return epoch_offset_ + static_cast<std::uint64_t>(raw_ticks);
  }

  [[nodiscard]] std::uint64_t wrap_count() const noexcept { return epoch_offset_ >> 32U; }

 private:
  bool has_prev_{false};
  std::uint32_t prev_raw_{0};
  std::uint64_t epoch_offset_{0};
};

}  // namespace muon::daq
