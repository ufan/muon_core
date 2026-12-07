#pragma once

#include <array>
#include <memory>
#include <string>

#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Transforms detector-frame SpacePoints and Tracks (`frame_id=0`) into station/world
// coordinates (`frame_id=2`) using "station_extrinsics" IOV from conditions_store
// (falling back to DetectorGeometry site origin & Euler rotation) WITHOUT double-applying
// per-layer alignment already handled in PlanarSpacePointBuilder.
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
  void ResolveSitePoseAt(std::uint64_t t0_ns,
                         std::array<double, 3>& origin_mm_out,
                         std::array<double, 3>& rot_deg_out) const;

  muon::edm::SlotId sp_in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tracks_in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId sp_out_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tracks_out_slot_{muon::edm::kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::shared_ptr<muon::conditions::SqliteConditionsStore> cond_store_{};
  std::string extrinsics_subsystem_{"station_extrinsics"};
  std::string extrinsics_tag_{"default"};
};

void RegisterSiteFrameTransformerStage();

}  // namespace muon::recon
