#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <shared_mutex>
#include <string>

#include "muon/conditions/cached_iov_resolver.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Transforms detector-frame SpacePoints and Tracks (`frame_id=0`) into station/world
// coordinates (`frame_id=2`) using cached "station_extrinsics" IOVs from conditions_store
// (falling back to DetectorGeometry site origin & Euler rotation) WITHOUT double-applying
// per-layer internal alignment already handled in PlanarSpacePointBuilder.
class SiteFrameTransformer final : public muon::pipeline::IStage {
 public:
  struct SitePose6Dof {
    std::array<double, 3> origin_mm{0.0, 0.0, 0.0};
    std::array<double, 3> rot_deg{0.0, 0.0, 0.0};
  };

  [[nodiscard]] muon::pipeline::StageDescriptor Describe() const override;

  [[nodiscard]] bool Configure(const muon::pipeline::StageConfig& cfg,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out) override;

  [[nodiscard]] bool Process(muon::edm::BatchFrame& frame,
                             muon::pipeline::StageExecContext& ctx,
                             std::string& error_out) override;

  void OnConditionsReloaded(const muon::pipeline::ConditionsBundle& conds) override {
    if (conds.geometry) {
      std::unique_lock<std::shared_mutex> lk(geom_mu_);
      geom_ = conds.geometry;
    }
    if (conds.conditions_store && !pose_iov_resolver_.enabled()) {
      pose_iov_resolver_.SetStore(conds.conditions_store);
    } else {
      pose_iov_resolver_.Invalidate();
    }
  }

  [[nodiscard]] std::uint64_t iov_store_queries() const noexcept {
    return pose_iov_resolver_.store_queries();
  }

 private:
  [[nodiscard]] bool ResolveSitePoseAt(std::uint64_t t0_ns,
                                       std::array<double, 3>& origin_mm_out,
                                       std::array<double, 3>& rot_deg_out,
                                       std::string& error_out) const;

  muon::edm::SlotId sp_in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tracks_in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId sp_out_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tracks_out_slot_{muon::edm::kInvalidSlotId};
  mutable std::shared_mutex geom_mu_{};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  muon::conditions::CachedIovResolver<SitePose6Dof> pose_iov_resolver_{};
  std::string extrinsics_subsystem_{"station_extrinsics"};
  std::string extrinsics_tag_{"default"};
  bool transform_spacepoints_{true};
};

void RegisterSiteFrameTransformerStage();

}  // namespace muon::recon
