#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>

#include "muon/conditions/detector_geometry.hh"
#include "muon/pipeline/stage.hh"
#include "muon/recon/track_quality_scorer.hh"

namespace muon::recon {

// Robust RANSAC + covariance-weighted 3D WLS track fitter supporting planar strips,
// TPC 3D hits, or hybrid SpacePoint3D streams.
class RansacWeightedTrackFitter final : public muon::pipeline::IStage {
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
  std::size_t min_layers_{3U};
  std::size_t max_iterations_{256U};
  double inlier_threshold_mm_{5.0};
  double max_rmse_mm_{10.0};
  double fiducial_half_width_mm_{215.0};
  bool allow_single_missing_plane_{true};
  std::uint64_t seed_{0x9E3779B97F4A7C15ULL};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::string scorer_name_{"analytic_baseline"};
  double scorer_threshold_{std::numeric_limits<double>::quiet_NaN()};
  std::unique_ptr<ITrackQualityScorer> scorer_{};
};

void RegisterRansacWeightedTrackFitterStage();

}  // namespace muon::recon
