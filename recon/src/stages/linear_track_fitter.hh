#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_set>

#include "muon/pipeline/stage.hh"
#include "muon/recon/track_quality_scorer.hh"

namespace muon::recon {

// Covariance-weighted 3D WLS track fitter with combinatorial layer matching,
// (N-1)-layer subset fallback when N > min_layers, and 5-of-6 missing-plane rescue.
class LinearTrackFitter final : public muon::pipeline::IStage {
 public:
  [[nodiscard]] muon::pipeline::StageDescriptor Describe() const override;

  [[nodiscard]] bool Configure(const muon::pipeline::StageConfig& cfg,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out) override;

  [[nodiscard]] bool Process(muon::edm::BatchFrame& frame,
                             muon::pipeline::StageExecContext& ctx,
                             std::string& error_out) override;

 private:
  muon::edm::SlotId events_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId sp_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tracks_slot_{muon::edm::kInvalidSlotId};
  bool has_explicit_min_layers_{false};
  bool has_explicit_fiducial_{false};
  std::size_t min_layers_{3U};
  std::size_t max_candidates_per_layer_{16U};
  std::size_t max_combinations_{4096U};
  bool allow_single_missing_plane_{true};
  bool exclude_dut_layers_{true};
  double max_rmse_mm_{10.0};
  double fiducial_half_width_mm_{215.0};
  double mcs_momentum_prior_gev_{3.0};
  std::unordered_set<std::int32_t> dut_chambers_{};
  std::unordered_set<std::int32_t> disabled_chambers_{};
  TrackWorkingPointEvaluator wp_eval_{};
};

void RegisterLinearTrackFitterStage();

}  // namespace muon::recon
