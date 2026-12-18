#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <shared_mutex>
#include <string>

#include "muon/conditions/cached_iov_resolver.hh"
#include "muon/conditions/detector_alignment.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Pairs X & Y clusters per detector layer into detector-frame SpacePoint3Ds with
// cached `detector_alignment` IOV overlay (`alignment_mode = "full_3d" | "offset_only_2d" | "off"`),
// exact rotated 1D strip measurement projection angle (`kSpacePoint1DProjected`),
// XY charge-asymmetry ranking, and single-axis fallback candidates for 5-of-6 rescue.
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

  void OnConditionsReloaded(const muon::pipeline::ConditionsBundle& conds) override {
    if (conds.geometry) {
      std::unique_lock<std::shared_mutex> lk(geom_mu_);
      base_geom_ = conds.geometry;
      effective_base_geom_ = conds.geometry;
    }
    if (conds.conditions_store && !align_iov_resolver_.enabled()) {
      align_iov_resolver_.SetStore(conds.conditions_store);
    } else {
      align_iov_resolver_.Invalidate();
    }
  }

  [[nodiscard]] std::uint64_t iov_store_queries() const noexcept {
    return align_iov_resolver_.store_queries();
  }

 private:
  muon::edm::SlotId events_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId clusters_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId sp_slot_{muon::edm::kInvalidSlotId};
  mutable std::shared_mutex geom_mu_{};
  std::shared_ptr<const muon::conditions::DetectorGeometry> base_geom_{};
  std::shared_ptr<const muon::conditions::DetectorGeometry> effective_base_geom_{};
  muon::conditions::CachedIovResolver<muon::conditions::DetectorGeometry> align_iov_resolver_{};
  std::string alignment_mode_{"full_3d"};  // "full_3d" | "offset_only_2d" | "off"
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
