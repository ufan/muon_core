#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "muon/conditions/campaign_config.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/monitoring/dqm_server.hh"
#include "muon/monitoring/metrics_registry.hh"
#include "muon/preprocess/decoded_board_frame.hh"
#include "muon/preprocess/preprocess_runner.hh"

namespace muon::monitoring {

struct DqmAnalyzerConfig {
  std::string instance_id{"muon-dqm-0"};
  std::string mode{"live"};
  std::string campaign_id{"default"};
  muon::conditions::CampaignConfig campaign{muon::conditions::MakeDefaultLab3SigmaConfig()};
  std::optional<muon::conditions::ChannelMap> channel_map{};

  // Trigger assembly
  std::size_t expected_adms{3};
  std::size_t active_trigger_window{64};

  // Single stuck/hot strip detector (QUIET regime only; never triggers during EXCAVATING)
  double hot_strip_occupancy_frac{0.50};
  std::uint32_t hot_strip_hold_seconds{10};
  std::uint64_t hot_strip_min_triggers{5};

  // Rate anomaly hold duration (0 = derive from campaign.rate_bands.canary_duration_seconds, min 2 s)
  std::uint32_t rate_anomaly_hold_seconds{0};

  // Chip TEMP / VT drift detector
  std::uint64_t chip_baseline_samples{10};
  double temp_drift_threshold_raw{500.0};
  double vt_drift_threshold_raw{500.0};
  std::uint64_t chip_drift_min_samples{5};

  // Optional external IMU vibration RMS threshold (g); <= 0 disables vibration-only transition
  double external_vibration_threshold_g{0.0};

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

  // Ingests optional external IMU/TBM PLC hint for regime classification.
  void IngestExternalTelemetry(const ExternalTelemetryHint& hint);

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

  // Direct read access to the underlying 4-scope muon::mon registry.
  [[nodiscard]] const muon::mon::MetricsRegistry& registry() const noexcept;
  [[nodiscard]] muon::mon::MetricsRegistry& registry() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Serializes a combined DQM report (status + planes + chips + recent events) to JSON.
[[nodiscard]] std::string BuildDqmReportJson(const DqmAnalyzer& analyzer, bool pretty = true);

}  // namespace muon::monitoring
