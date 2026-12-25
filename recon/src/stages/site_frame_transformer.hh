#pragma once

#include <array>

#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Transforms detector-frame SpacePoints and Tracks (`frame_id=0`) into station/world
// coordinates (`frame_id=2`) using v3 StationFrameChain from ConditionsSlice
// (or optional pipeline.tuning override_pose_deg fallback).
class SiteFrameTransformer final : public muon::pipeline::IStage {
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
  muon::edm::SlotId sp_in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tracks_in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId sp_out_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tracks_out_slot_{muon::edm::kInvalidSlotId};
  bool has_override_pose_deg_{false};
  std::array<double, 3> override_pose_deg_{{0.0, 0.0, 0.0}};
  bool transform_spacepoints_{true};
};

void RegisterSiteFrameTransformerStage();

}  // namespace muon::recon
