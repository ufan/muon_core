#pragma once

#include <cstddef>
#include <memory>

#include "muon/conditions/detector_geometry.hh"
#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Pairs X & Y clusters per detector layer into detector-frame SpacePoint3Ds with
// per-layer rotation/alignment, fiducial hitrange checks, symmetric 3x3 covariance,
// balanced diagonal pair prioritization, and optional 1D unmatched-cluster emission
// for 5-of-6 missing-plane track rescue.
// Registered as "PlanarSpacePointBuilder" and aliased as "LayerSpacePointBuilder".
class PlanarSpacePointBuilder final : public muon::pipeline::IStage {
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
  muon::edm::SlotId clusters_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId sp_slot_{muon::edm::kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::size_t max_pairs_per_layer_{64U};
  bool enforce_hitrange_{true};
  bool emit_single_axis_points_{true};
  double default_z_sigma_mm_{0.5};
};

void RegisterPlanarSpacePointBuilderStage();

}  // namespace muon::recon
