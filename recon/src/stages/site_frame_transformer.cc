#include "stages/site_frame_transformer.hh"

#include <cmath>
#include <optional>
#include <string_view>

#include <nlohmann/json.hpp>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/pipeline/stage_registry.hh"
#include "stages/track_fit_math.hh"

namespace muon::recon {
namespace {

bool ParseExtrinsicsPoseJson(std::string_view json_text,
                             std::array<double, 3>& origin_mm_out,
                             std::array<double, 3>& rot_deg_out) {
  try {
    const auto j = nlohmann::json::parse(json_text);
    if (j.contains("site_pose_6dof") && j["site_pose_6dof"].is_object()) {
      const auto& p = j["site_pose_6dof"];
      origin_mm_out = {
          p.value("x_m", 0.0) * 1000.0,
          p.value("y_m", 0.0) * 1000.0,
          p.value("z_m", 0.0) * 1000.0,
      };
      rot_deg_out = {
          p.value("roll_deg", 0.0),
          p.value("pitch_deg", 0.0),
          p.value("yaw_deg", 0.0),
      };
      return true;
    }
  } catch (...) {
  }
  return false;
}

}  // namespace

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor SiteFrameTransformer::Describe() const {
  return {
      "SiteFrameTransformer",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Transforms detector-local SpacePoints & Tracks into world coordinate frame via station_extrinsics or DetectorGeometry",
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
  cond_store_ = conds.conditions_store;
  extrinsics_subsystem_ = cfg.params.GetString("extrinsics_subsystem", "station_extrinsics");
  extrinsics_tag_ = cfg.params.GetString("extrinsics_tag", "default");
  return tracks_in_slot_ != kInvalidSlotId && tracks_out_slot_ != kInvalidSlotId;
}

void SiteFrameTransformer::ResolveSitePoseAt(std::uint64_t t0_ns,
                                             std::array<double, 3>& origin_mm_out,
                                             std::array<double, 3>& rot_deg_out) const {
  if (geom_) {
    origin_mm_out = geom_->site_origin_mm();
    rot_deg_out = geom_->site_rotation_deg();
  } else {
    origin_mm_out = {0.0, 0.0, 0.0};
    rot_deg_out = {0.0, 0.0, 0.0};
  }
  if (cond_store_ != nullptr && cond_store_->IsOpen()) {
    std::optional<muon::conditions::IovRecord> iov;
    std::string err;
    if (cond_store_->ResolveIovAt(extrinsics_subsystem_, extrinsics_tag_,
                                  static_cast<std::int64_t>(t0_ns), iov, err) &&
        iov.has_value()) {
      muon::conditions::BlobRecord blob;
      if (cond_store_->GetBlob(iov->blob_sha256, blob, err) && !blob.bytes.empty()) {
        const std::string_view sv(reinterpret_cast<const char*>(blob.bytes.data()),
                                  blob.bytes.size());
        (void)ParseExtrinsicsPoseJson(sv, origin_mm_out, rot_deg_out);
      }
    }
  }
}

bool SiteFrameTransformer::Process(BatchFrame& frame,
                                   StageExecContext& /*ctx*/,
                                   std::string& /*error_out*/) {
  if (sp_in_slot_ != kInvalidSlotId && sp_out_slot_ != kInvalidSlotId &&
      frame.SlotWritten(sp_in_slot_)) {
    const auto& sp_in = frame.ConstColumn<SpacePoint>(sp_in_slot_);
    auto& sp_out = frame.MutableColumn<SpacePoint>(sp_out_slot_);
    sp_out.clear_keep_capacity();
    sp_out.reserve(sp_in.size());
    for (auto sp : sp_in.rows()) {
      std::array<double, 3> origin_mm{0.0, 0.0, 0.0};
      std::array<double, 3> rot_deg{0.0, 0.0, 0.0};
      ResolveSitePoseAt((sp.time_ns > 0U) ? sp.time_ns : frame.timestamp_ns(), origin_mm, rot_deg);
      ApplyEulerRotationAndTranslation(rot_deg, origin_mm, sp.x_mm, sp.y_mm, sp.z_mm);
      RotateCovarianceEulerDeg(rot_deg, sp);
      sp_out.push_back(sp);
    }
  }

  const auto& tr_in = frame.ConstColumn<Track>(tracks_in_slot_);
  auto& tr_out = frame.MutableColumn<Track>(tracks_out_slot_);
  tr_out.clear_keep_capacity();
  tr_out.reserve(tr_in.size());

  for (auto tr : tr_in.rows()) {
    std::array<double, 3> origin_mm{0.0, 0.0, 0.0};
    std::array<double, 3> rot_deg{0.0, 0.0, 0.0};
    ResolveSitePoseAt((tr.t0_ns > 0U) ? tr.t0_ns : frame.timestamp_ns(), origin_mm, rot_deg);

    double ax = tr.x0_mm;
    double ay = tr.y0_mm;
    double az = tr.ref_z_mm;
    double bx = tr.x0_mm + tr.kx * 100.0;
    double by = tr.y0_mm + tr.ky * 100.0;
    double bz = tr.ref_z_mm + 100.0;
    ApplyEulerRotationAndTranslation(rot_deg, origin_mm, ax, ay, az);
    ApplyEulerRotationAndTranslation(rot_deg, origin_mm, bx, by, bz);

    const double dz = bz - az;
    if (std::abs(dz) > 1e-6) {
      tr.kx = (bx - ax) / dz;
      tr.ky = (by - ay) / dz;
      tr.ref_z_mm = 0.0;
      tr.x0_mm = ax - tr.kx * az;
      tr.y0_mm = ay - tr.ky * az;
    } else {
      tr.x0_mm = ax;
      tr.y0_mm = ay;
      tr.ref_z_mm = az;
    }
    const double norm = std::sqrt(tr.kx * tr.kx + tr.ky * tr.ky + 1.0);
    tr.dir_x = static_cast<float>(tr.kx / norm);
    tr.dir_y = static_cast<float>(tr.ky / norm);
    tr.dir_z = static_cast<float>(1.0 / norm);
    tr.theta_deg = std::atan(std::hypot(tr.kx, tr.ky)) * (180.0 / kPi);
    tr.phi_deg = std::atan2(tr.ky, tr.kx) * (180.0 / kPi);
    tr.frame_id = kTrackFrameWorld;
    tr_out.push_back(tr);
  }
  return true;
}

void RegisterSiteFrameTransformerStage() {
  StageRegistry::Instance().RegisterType<SiteFrameTransformer>();
}

}  // namespace muon::recon
