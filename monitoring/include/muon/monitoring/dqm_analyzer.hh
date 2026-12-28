#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/monitoring/dqm_server.hh"
#include "muon/monitoring/metrics_registry.hh"
#include "muon/preprocess/decoded_board_frame.hh"
#include "muon/preprocess/preprocess_runner.hh"

namespace muon::monitoring {

struct DqmRateBandsConfig {
  double abs_min_hz{0.5};
  double abs_max_hz{200.0};
  std::uint32_t canary_duration_seconds{20};
  double relative_warn_ratio{3.0};
  double runaway_hz{500.0};
  std::uint32_t runaway_hold_seconds{30};
};

struct DqmMicrophonicsConfig {
  std::uint32_t coherent_strip_threshold{48};
  double excavating_burst_rate_hz{5.0};
  std::uint32_t excavating_enter_seconds{10};
  std::uint32_t quiet_exit_seconds{60};
};

struct DqmAnalyzerConfig {
  std::string instance_id{"muon-dqm-0"};
  std::string mode{"live"};
  std::string campaign_id{"default"};
  DqmRateBandsConfig rate_bands{};
  DqmMicrophonicsConfig microphonics{};
  std::shared_ptr<const muon::conditions::v3::PlanarChannelMap> channel_map{};

  // Trigger assembly
  std::size_t expected_adms{3};
  std::size_t active_trigger_window{64};

  // Single stuck/hot strip detector (QUIET regime only; never triggers during EXCAVATING)
  double hot_strip_occupancy_frac{0.50};
  std::uint32_t hot_strip_hold_seconds{10};
  std::uint64_t hot_strip_min_triggers{5};

  // Rate anomaly hold duration (0 = derive from rate_bands.canary_duration_seconds, min 2 s)
  std::uint32_t rate_anomaly_hold_seconds{0};

  // Chip TEMP / VT drift detector
  std::uint64_t chip_baseline_samples{10};
  double temp_drift_threshold_raw{500.0};
  double vt_drift_threshold_raw{500.0};
  std::uint64_t chip_drift_min_samples{5};

  // Optional expected CR0/CR1 register words (if unset, latched from first observed frame per chip)
  std::optional<std::uint32_t> expected_cr0{};
  std::optional<std::uint32_t> expected_cr1{};

  // Per-alarm-key cooldown in detector seconds to prevent alarm storms
  std::uint32_t alert_cooldown_seconds{30};
};

// Strictly read-only Level-2 DQM analyzer implementing IDecodedFrameSink (ADR-017, core:ADR-003).
// Consumes DecodedBoardFrame identically in --mode live and --mode replay.
class DqmAnalyzer final : public muon::preprocess::IDecodedFrameSink {
 public:
  explicit DqmAnalyzer(DqmAnalyzerConfig config = {});
  ~DqmAnalyzer() override;

  DqmAnalyzer(const DqmAnalyzer&) = delete;
  DqmAnalyzer& operator=(const DqmAnalyzer&) = delete;

  // IDecodedFrameSink hot entry point.
  void OnDecodedFrame(const muon::preprocess::DecodedBoardFrame& frame) override;

  // Optional count of dropped raw stream chunks reported by the source/runner.
  void RecordDroppedChunks(std::uint64_t dropped) noexcept;

  // Flushes any open active triggers and open 1-second sliding buckets (call at end of replay/test).
  void Flush();

  // Thread-safe cold snapshot getters (used by TelemetryHarvester and IDqmServer).
  [[nodiscard]] DqmStatusSnapshot BuildStatusSnapshot() const;
  [[nodiscard]] std::vector<PlaneMetricsSnapshot> BuildPlaneSnapshots() const;
  [[nodiscard]] std::vector<ChipMetricsSnapshot> BuildChipSnapshots() const;
  [[nodiscard]] std::string RenderOpenMetrics() const;

  // Drains queued CloudEvents and regime transitions for TelemetryHarvester fan-out.
  [[nodiscard]] std::vector<DqmCloudEvent> DrainPendingEvents();
  [[nodiscard]] std::vector<RegimeTransition> DrainPendingRegimeTransitions();

  // Returns recent emitted CloudEvents (bounded history) for inspection/reporting.
  [[nodiscard]] std::vector<DqmCloudEvent> RecentEvents() const;

  // Registers an optional lightweight wakeup callback fired when a new event/transition is queued.
  void SetWakeCallback(std::function<void()> cb);

  // Builds a deterministic callback table binding this analyzer to any IDqmServer transport.
  [[nodiscard]] DqmServerCallbacks MakeServerCallbacks();

  // Direct read access to the underlying 4-scope muon::monitoring registry.
  [[nodiscard]] const muon::monitoring::MetricsRegistry& registry() const noexcept;
  [[nodiscard]] muon::monitoring::MetricsRegistry& registry() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Serializes a combined DQM report (status + planes + chips + recent events) to JSON.
[[nodiscard]] std::string BuildDqmReportJson(const DqmAnalyzer& analyzer, bool pretty = true);

}  // namespace muon::monitoring
