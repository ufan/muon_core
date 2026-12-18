#include "stages/site_frame_transformer.hh"

#include <cmath>
#include <string_view>

#include <nlohmann/json.hpp>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/recon/track_fit_math.hh"

namespace muon::recon {
namespace {

bool ParseExtrinsicsPoseJson(std::string_view json_text,
                             SiteFrameTransformer::SitePose6Dof& pose_out,
                             std::string& error_out) {
  try {
    const auto j = nlohmann::json::parse(json_text);
    if (j.contains("site_pose_6dof") && j["site_pose_6dof"].is_object()) {
      const auto& p = j["site_pose_6dof"];
      pose_out.origin_mm = {
          p.value("x_m", 0.0) * 1000.0,
          p.value("y_m", 0.0) * 1000.0,
          p.value("z_m", 0.0) * 1000.0,
      };
      pose_out.rot_deg = {
          p.value("roll_deg", 0.0),
          p.value("pitch_deg", 0.0),
          p.value("yaw_deg", 0.0),
      };
      return true;
    }
    if (j.contains("site_rotation_deg") && j["site_rotation_deg"].is_array() &&
        j["site_rotation_deg"].size() == 3U) {
      pose_out.origin_mm = {0.0, 0.0, 0.0};
      if (j.contains("site_origin_mm") && j["site_origin_mm"].is_array() &&
          j["site_origin_mm"].size() == 3U) {
        pose_out.origin_mm = {
            j["site_origin_mm"][0].get<double>(),
            j["site_origin_mm"][1].get<double>(),
            j["site_origin_mm"][2].get<double>(),
        };
      }
      pose_out.rot_deg = {
          j["site_rotation_deg"][0].get<double>(),
          j["site_rotation_deg"][1].get<double>(),
          j["site_rotation_deg"][2].get<double>(),
      };
      return true;
    }
    error_out = "station_extrinsics JSON missing site_pose_6dof object";
    return false;
  } catch (const std::exception& ex) {
    error_out = std::string("station_extrinsics JSON parse error: ") + ex.what();
    return false;
  }
}

}  // namespace

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor SiteFrameTransformer::Describe() const {
  return {
      "SiteFrameTransformer",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Transforms detector-local SpacePoints & Tracks into world coordinate frame via cached station_extrinsics or DetectorGeometry",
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
  geom_ = conds.geometry;
  extrinsics_subsystem_ = cfg.params.GetString("extrinsics_subsystem", "station_extrinsics");
  extrinsics_tag_ = cfg.params.GetString("extrinsics_tag", "default");
  transform_spacepoints_ = cfg.params.GetBool("transform_spacepoints", true);
  pose_iov_resolver_.Reset();
  if (!conds.has_mount_rotation_deg) {
    pose_iov_resolver_.Configure(
        conds.conditions_store, extrinsics_subsystem_, extrinsics_tag_,
        [](const muon::conditions::BlobRecord& blob,
           const muon::conditions::IovRecord& /*iov*/,
           SitePose6Dof& parsed_out,
           std::string& perr) -> bool {
          return ParseExtrinsicsPoseJson(blob.bytes, parsed_out, perr);
        });
  }
  return tracks_in_slot_ != kInvalidSlotId && tracks_out_slot_ != kInvalidSlotId;
}

bool SiteFrameTransformer::ResolveSitePoseAt(std::uint64_t t0_ns,
                                             std::array<double, 3>& origin_mm_out,
                                             std::array<double, 3>& rot_deg_out,
                                             std::string& error_out) const {
  std::shared_ptr<const muon::conditions::DetectorGeometry> local_geom;
  {
    std::shared_lock<std::shared_mutex> lk(geom_mu_);
    local_geom = geom_;
  }
  if (local_geom) {
    origin_mm_out = local_geom->site_origin_mm();
    rot_deg_out = local_geom->site_rotation_deg();
  } else {
    origin_mm_out = {0.0, 0.0, 0.0};
    rot_deg_out = {0.0, 0.0, 0.0};
  }
  if (pose_iov_resolver_.enabled()) {
    std::shared_ptr<const SitePose6Dof> iov_pose;
    if (!pose_iov_resolver_.Resolve(static_cast<std::int64_t>(t0_ns), iov_pose, error_out)) {
      return false;
    }
    if (iov_pose) {
      origin_mm_out = iov_pose->origin_mm;
      rot_deg_out = iov_pose->rot_deg;
    }
  }
  return true;
}

bool SiteFrameTransformer::Process(BatchFrame& frame,
                                   StageExecContext& /*ctx*/,
                                   std::string& error_out) {
  if (transform_spacepoints_ && sp_in_slot_ != kInvalidSlotId && sp_out_slot_ != kInvalidSlotId &&
      frame.SlotWritten(sp_in_slot_)) {
    const auto& sp_in = frame.ConstColumn<SpacePoint>(sp_in_slot_);
    auto& sp_out = frame.MutableColumn<SpacePoint>(sp_out_slot_);
    sp_out.clear_keep_capacity();
    sp_out.reserve(sp_in.size());

    auto transform_sp = [&](SpacePoint sp) -> bool {
      std::array<double, 3> origin_mm{0.0, 0.0, 0.0};
      std::array<double, 3> rot_deg{0.0, 0.0, 0.0};
      const std::uint64_t ts = (sp.time_ns > 0U) ? sp.time_ns : frame.timestamp_ns();
      if (!ResolveSitePoseAt(ts, origin_mm, rot_deg, error_out)) {
        return false;
      }
      ApplyEulerRotationAndTranslation(rot_deg, origin_mm, sp.x_mm, sp.y_mm, sp.z_mm);
      RotateCovarianceEulerDeg(rot_deg, sp);
      if ((sp.quality_flags & kSpacePoint1DProjected) != 0U) {
        if (rot_deg[0] == 0.0 && rot_deg[1] == 0.0) {
          sp.meas_angle_rad += static_cast<float>(rot_deg[2] * (kPi / 180.0));
        } else {
          // Under 3D tilt/pitch out of XY plane, 1D strip plane normal is no longer purely 2D XY.
          sp.quality_flags =
              static_cast<std::uint16_t>(sp.quality_flags & ~kSpacePoint1DProjected);
        }
      }
      sp_out.push_back(sp);
      return true;
    };

    // Preserve CSR event_slice boundaries on spacepoints.world (HIGH-04).
    if (sp_in.EventCount() > 0U) {
      for (std::size_t ev_i = 0U; ev_i < sp_in.EventCount(); ++ev_i) {
        sp_out.begin_event();
        for (const auto& sp : sp_in.event_slice(ev_i)) {
          if (!transform_sp(sp)) return false;
        }
        sp_out.end_event();
      }
    } else {
      for (const auto& sp : sp_in.rows()) {
        if (!transform_sp(sp)) return false;
      }
    }
  }

  const auto& tr_in = frame.ConstColumn<Track>(tracks_in_slot_);
  auto& tr_out = frame.MutableColumn<Track>(tracks_out_slot_);
  tr_out.clear_keep_capacity();
  tr_out.reserve(tr_in.size());

  for (auto tr : tr_in.rows()) {
    std::array<double, 3> origin_mm{0.0, 0.0, 0.0};
    std::array<double, 3> rot_deg{0.0, 0.0, 0.0};
    const std::uint64_t ts = (tr.t0_ns > 0U) ? tr.t0_ns : frame.timestamp_ns();
    if (!ResolveSitePoseAt(ts, origin_mm, rot_deg, error_out)) {
      return false;
    }
    TransformTrackToWorldFrame(rot_deg, origin_mm, tr, kTrackFrameWorld);
    tr_out.push_back(tr);
  }
  return true;
}

void RegisterSiteFrameTransformerStage() {
  StageRegistry::Instance().RegisterType<SiteFrameTransformer>();
}

}  // namespace muon::recon
