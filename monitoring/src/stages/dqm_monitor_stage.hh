#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>

#include "muon/monitoring/dqm_analyzer.hh"
#include "muon/monitoring/metrics_registry.hh"
#include "muon/pipeline/stage.hh"

namespace muon::monitoring {

// Streaming DQM telemetry reducer computing real plane occupancy, hit/cluster/track
// counters, and OpenMetrics custom gauges via DqmAnalyzer & MetricsRegistry.
class DqmMonitorStage final : public muon::pipeline::IStage {
 public:
  [[nodiscard]] muon::pipeline::StageDescriptor Describe() const override;

  [[nodiscard]] bool Configure(const muon::pipeline::StageConfig& cfg,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out) override;

  [[nodiscard]] bool Accumulate(const muon::edm::BatchFrame& frame,
                                muon::pipeline::StageExecContext& ctx,
                                std::string& error_out) override;

  [[nodiscard]] bool FinalizeRun(muon::edm::FrameLease& out_lease,
                                 muon::pipeline::StageExecContext& ctx,
                                 std::string& error_out) override;

 private:
  muon::edm::SlotId digis_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId diags_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId hits_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId clusters_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tracks_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  bool input_is_raw_{false};
  std::string openmetrics_path_{};
  std::unique_ptr<DqmAnalyzer> analyzer_{};
  muon::monitoring::AtomicCounter* pipe_hits_counter_{nullptr};
  muon::monitoring::AtomicCounter* pipe_clusters_counter_{nullptr};
  muon::monitoring::AtomicCounter* pipe_tracks_counter_{nullptr};
  muon::monitoring::AtomicGauge* track_rmse_gauge_{nullptr};
  muon::monitoring::AtomicGauge* cluster_charge_gauge_{nullptr};
  muon::monitoring::AtomicGauge* max_plane_occ_gauge_{nullptr};
  std::map<std::pair<std::int8_t, char>, std::uint64_t> plane_hits_{};
  std::map<std::pair<std::int8_t, char>, std::uint32_t> plane_strips_{};
  std::uint64_t frames_seen_{0};
  std::uint64_t rows_seen_{0};
  std::uint64_t hits_seen_{0};
  std::uint64_t clusters_seen_{0};
  std::uint64_t tracks_seen_{0};
  double track_rmse_sum_{0.0};
  double cluster_charge_sum_{0.0};
};

void RegisterDqmMonitorStage();

}  // namespace muon::monitoring
