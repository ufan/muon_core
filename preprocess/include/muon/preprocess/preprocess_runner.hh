#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/stream/raw_stream_source.hh"
#include "muon/preprocess/decoded_board_frame.hh"

namespace muon::preprocess {

inline constexpr std::size_t kMaxPreprocessAdms = muon::daq::kFx3MaxAdms;
inline constexpr std::size_t kMaxPreprocessChipsPerAdm = 8;
inline constexpr std::size_t kChannelsPerChip = 128;

// Numerically stable online Welford accumulator for mean, variance, min, and max.
struct WelfordStats {
  std::uint64_t count{0};
  double mean{0.0};
  double m2{0.0};
  double min_val{0.0};
  double max_val{0.0};

  void Add(double value) noexcept {
    if (count == 0U) {
      min_val = value;
      max_val = value;
    } else {
      if (value < min_val) {
        min_val = value;
      }
      if (value > max_val) {
        max_val = value;
      }
    }
    ++count;
    const double delta = value - mean;
    mean += delta / static_cast<double>(count);
    const double delta2 = value - mean;
    m2 += delta * delta2;
  }

  [[nodiscard]] double variance() const noexcept {
    return (count > 1U) ? (m2 / static_cast<double>(count - 1U)) : 0.0;
  }

  [[nodiscard]] double stddev() const noexcept {
    const double v = variance();
    return (v > 0.0) ? std::sqrt(v) : 0.0;
  }
};

struct ChipTelemetryStats {
  std::uint64_t frames{0};
  std::uint64_t hits{0};
  std::uint64_t underflow_hits{0};
  std::uint64_t error_frames{0};
  WelfordStats temp{};
  WelfordStats vt{};
  std::array<std::uint64_t, kChannelsPerChip> channel_hit_counts{};
};

struct TriggerRateBin {
  std::uint64_t device_sec{0};
  std::uint64_t triggers{0};
};

struct PreprocessSummary {
  std::string mode;
  std::string run_id;
  std::string source_id;
  std::string clock_policy;

  std::uint64_t chunks_read{0};
  std::uint64_t raw_bytes_read{0};
  std::uint64_t dropped_chunks_reported{0};
  std::uint64_t status_frames_skipped{0};

  std::uint64_t decoded_frames{0};
  std::uint64_t valid_frames{0};
  std::uint64_t invalid_frames{0};
  std::uint64_t total_chips{0};
  std::uint64_t total_hits{0};
  std::uint64_t underflow_hits{0};

  std::uint64_t crc_errors{0};
  std::uint64_t sync_mismatches{0};
  std::uint64_t index_gaps{0};
  std::uint64_t chip_errors{0};
  std::uint64_t channel_errors{0};
  std::uint64_t demux_framing_errors{0};
  std::uint64_t demux_truncated_tail_errors{0};
  std::uint64_t timestamp_wraps{0};

  // Trigger coincidence counts grouped by event_key (trigger_id on fx3/gen1).
  // coincidence_Np counts triggers with N distinct ADM planes containing >= 1 hit.
  std::uint64_t triggers{0};
  std::uint64_t coincidence_0p{0};
  std::uint64_t coincidence_1p{0};
  std::uint64_t coincidence_2p{0};
  std::uint64_t coincidence_3p{0};
  std::uint64_t complete_frame_triggers{0};

  std::uint64_t peak_trigger_rate_hz{0};
  std::uint64_t burst_count{0};
  std::vector<TriggerRateBin> trigger_rate_history_1s;

  std::array<std::uint64_t, kMaxPreprocessAdms> adm_frame_counts{};
  std::array<std::array<ChipTelemetryStats, kMaxPreprocessChipsPerAdm>, kMaxPreprocessAdms>
      chip_stats{};

  std::string canonical_sha256;
  double elapsed_seconds{0.0};
  double decode_rate_khz{0.0};
  bool stopped_by_request{false};
  bool stopped_by_limit{false};
  bool had_source_error{false};
  std::string last_error;
};

struct PreprocessRunnerConfig {
  int read_timeout_ms{250};
  std::uint64_t max_frames{0};        // 0 = unlimited
  double max_seconds{0.0};            // <= 0 = unlimited
  std::string telemetry_jsonl_path{}; // empty = disabled
  double telemetry_interval_s{10.0};  // periodic telemetry interval in seconds
  std::uint64_t burst_rate_threshold_hz{100};
  std::size_t max_active_triggers{2048};
  std::size_t max_rate_history_bins{3600};
  std::size_t expected_adms_for_complete{3};
  // Optional async-signal-safe external stop flag (e.g. from SIGINT/SIGTERM handler).
  const volatile std::sig_atomic_t* external_stop_flag{nullptr};
};

// Optional downstream consumer callback receiving each decoded Level-2 board frame.
class IDecodedFrameSink {
 public:
  virtual ~IDecodedFrameSink() = default;
  virtual void OnDecodedFrame(const DecodedBoardFrame& frame) = 0;
};

// Unified live/replay Level-2 preprocess pipeline runner (daq:FR-005, daq:FR-011, daq:FR-012).
// Consumes any muon::daq::IRawStreamSource without branching on live vs replay inside decode.
class PreprocessRunner {
 public:
  explicit PreprocessRunner(PreprocessRunnerConfig config = {});

  void RequestStop() noexcept { stop_requested_.store(true, std::memory_order_release); }
  [[nodiscard]] bool stop_requested() const noexcept {
    if (stop_requested_.load(std::memory_order_acquire)) {
      return true;
    }
    return config_.external_stop_flag != nullptr && (*config_.external_stop_flag != 0);
  }

  // Runs the streaming demux + Level-2 decode + DQM telemetry + canonical parity digest loop.
  // If `manage_source_lifecycle` is true (default), calls `source.Open()` at start and
  // `source.Close()` before returning; pass false if the caller already opened `source`.
  [[nodiscard]] PreprocessSummary Run(muon::daq::IRawStreamSource& source,
                                      IDecodedFrameSink* sink = nullptr,
                                      bool manage_source_lifecycle = true);

 private:
  PreprocessRunnerConfig config_;
  std::atomic<bool> stop_requested_{false};
};

// Serializes a PreprocessSummary to JSON (pretty-printed when `pretty` is true).
[[nodiscard]] std::string PreprocessSummaryToJson(const PreprocessSummary& summary,
                                                  bool pretty = true);

}  // namespace muon::preprocess
