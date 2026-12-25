#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>

#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Pairs X & Y clusters per detector layer into detector-frame SpacePoint3Ds using v3
// ConditionsSlice (`PlanarEffectiveGeometry`), exact rotated 1D strip measurement
// projection angles (`kSpacePoint1DProjected`), and single-axis rescue candidates.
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
  std::unordered_set<std::int32_t> disabled_chambers_{};
  std::string alignment_mode_{"full_3d"};  // "full_3d" | "offset_only_2d" | "base_survey_only" | "off"
  std::size_t max_pairs_per_layer_{64U};
  bool enforce_hitrange_{true};
  std::string clip_box_{"readout"};  // "readout" | "fiducial" | "calib_core"
  bool emit_single_axis_points_{true};
  bool emit_single_axis_with_2d_{true};
  bool veto_coherent_bursts_{true};
  double default_z_sigma_mm_{0.5};
};

void RegisterPlanarSpacePointBuilderStage();

}  // namespace muon::recon
