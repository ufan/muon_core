#include "stages/site_frame_transformer.hh"

#include <array>
#include <cmath>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/recon/track_fit_math.hh"
#include "v3_recon_helpers.hh"

namespace muon::recon {

using namespace muon::edm;
using namespace muon::pipeline;
using namespace muon::conditions::v3;

StageDescriptor SiteFrameTransformer::Describe() const {
  return {
      "SiteFrameTransformer",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Transforms detector-local SpacePoints & Tracks into world coordinate frame via v3 StationFrameChain",
      {
          {"spacepoints", "spacepoints", SpacePoint::kTypeName, false, false},
          {"tracks", "tracks", Track::kTypeName, true, false},
          {"spacepoints_world", "spacepoints.world", SpacePoint::kTypeName, false, true},
          {"tracks_world", "tracks.world", Track::kTypeName, true, true},
      },
  };
}

bool SiteFrameTransformer::Configure(const StageConfig& cfg,
                                     const ConditionsBundle& conds,
                                     const BatchSchema& schema,
                                     std::string& error_out) {
  const auto desc = Describe();
  sp_in_slot_ = ResolveConfiguredSlot(cfg, desc, "spacepoints", schema, false, error_out);
  tracks_in_slot_ = ResolveConfiguredSlot(cfg, desc, "tracks", schema, true, error_out);
  sp_out_slot_ =
      ResolveConfiguredSlot(cfg, desc, "spacepoints_world", schema, false, error_out);
  tracks_out_slot_ = ResolveConfiguredSlot(cfg, desc, "tracks_world", schema, true, error_out);
  has_override_pose_deg_ = conds.tuning.has_override_pose_deg;
  override_pose_deg_ = conds.tuning.override_pose_deg;
  transform_spacepoints_ = cfg.params.GetBool("transform_spacepoints", true);
  return tracks_in_slot_ != kInvalidSlotId && tracks_out_slot_ != kInvalidSlotId;
}

bool SiteFrameTransformer::Process(BatchFrame& frame,
                                   StageExecContext& ctx,
                                   std::string& /*error_out*/) {
  const auto* slice = detail::ResolveSlicePtr(frame, ctx);
  const auto chain = slice ? slice->GetDerived<StationFrameChain>() : nullptr;

  const bool use_override =
      has_override_pose_deg_ && (chain == nullptr || !chain->has_extrinsics);

  std::array<double, 9> mat{{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0}};
  std::array<double, 3> origin_mm{{0.0, 0.0, 0.0}};
  if (!use_override && chain != nullptr) {
    const auto& m = chain->T_site_from_det.matrix_4x4;
    mat = {{
        m[0], m[1], m[2],
        m[4], m[5], m[6],
        m[8], m[9], m[10],
    }};
    origin_mm = {{
        chain->T_site_from_det.t_m[0] * 1000.0,
        chain->T_site_from_det.t_m[1] * 1000.0,
        chain->T_site_from_det.t_m[2] * 1000.0,
    }};
  }
  const bool pure_xy_yaw =
      (std::fabs(mat[6]) < 1e-12 && std::fabs(mat[7]) < 1e-12 &&
       std::fabs(mat[8] - 1.0) < 1e-12);

  if (transform_spacepoints_ && sp_in_slot_ != kInvalidSlotId && sp_out_slot_ != kInvalidSlotId &&
      frame.SlotWritten(sp_in_slot_)) {
    const auto& sp_in = frame.ConstColumn<SpacePoint>(sp_in_slot_);
    auto& sp_out = frame.MutableColumn<SpacePoint>(sp_out_slot_);
    sp_out.clear_keep_capacity();
    sp_out.reserve(sp_in.size());

    auto transform_sp = [&](SpacePoint sp) {
      if (use_override) {
        ApplyEulerRotationAndTranslation(override_pose_deg_, origin_mm, sp.x_mm, sp.y_mm, sp.z_mm);
        RotateCovarianceEulerDeg(override_pose_deg_, sp);
        if ((sp.quality_flags & kSpacePoint1DProjected) != 0U) {
          if (override_pose_deg_[0] == 0.0 && override_pose_deg_[1] == 0.0) {
            sp.meas_angle_rad += static_cast<float>(override_pose_deg_[2] * (kPi / 180.0));
          } else {
            sp.quality_flags =
                static_cast<std::uint16_t>(sp.quality_flags & ~kSpacePoint1DProjected);
          }
        }
      } else if (chain != nullptr) {
        ApplyMatrixAndTranslation(mat.data(), origin_mm, sp.x_mm, sp.y_mm, sp.z_mm);
        RotateCovarianceMatrix(mat.data(), sp);
        if ((sp.quality_flags & kSpacePoint1DProjected) != 0U) {
          if (pure_xy_yaw) {
            sp.meas_angle_rad += static_cast<float>(std::atan2(mat[3], mat[0]));
          } else {
            sp.quality_flags =
                static_cast<std::uint16_t>(sp.quality_flags & ~kSpacePoint1DProjected);
          }
        }
      }
      sp_out.push_back(sp);
    };

    if (sp_in.EventCount() > 0U) {
      for (std::size_t ev_i = 0U; ev_i < sp_in.EventCount(); ++ev_i) {
        sp_out.begin_event();
        for (const auto& sp : sp_in.event_slice(ev_i)) {
          transform_sp(sp);
        }
        sp_out.end_event();
      }
    } else {
      for (const auto& sp : sp_in.rows()) {
        transform_sp(sp);
      }
    }
  }

  const auto& tr_in = frame.ConstColumn<Track>(tracks_in_slot_);
  auto& tr_out = frame.MutableColumn<Track>(tracks_out_slot_);
  tr_out.clear_keep_capacity();
  tr_out.reserve(tr_in.size());

  for (auto tr : tr_in.rows()) {
    tr.exposure_epoch_idx = frame.exposure_epoch_idx();
    if (use_override) {
      TransformTrackToWorldFrame(override_pose_deg_, origin_mm, tr, kTrackFrameWorld);
    } else if (chain != nullptr) {
      TransformTrackMatrixToWorldFrame(mat.data(), origin_mm, tr, kTrackFrameWorld);
    } else {
      tr.frame_id = kTrackFrameWorld;
    }
    tr_out.push_back(tr);
  }
  return true;
}

void RegisterSiteFrameTransformerStage() {
  StageRegistry::Instance().RegisterType<SiteFrameTransformer>();
}

}  // namespace muon::recon
